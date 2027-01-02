//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/vulkan/vulkan_memory_transfer.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "../graph/grade_owned_mask_support.hpp"
#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/runtime/frame_memory_usage.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/scene_memory.hpp"
#include "edit/runtime/vulkan/vulkan_drt_pass.hpp"
#include "edit/runtime/vulkan/vulkan_pass_encoder.hpp"
#include "edit/runtime/vulkan/vulkan_scene_view.hpp"
#include "export_serial_recipe.hpp"
#include "mixer_test_support.hpp"
#include "multi_grade_runtime_test_support.hpp"
#include "utils/diagnostics/error_record.hpp"
#include "vulkan/vulkan_test_fault.hpp"
#include "vulkan_pass_test_support.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace altraw {
namespace {
using namespace vulkan_pass_test;
using enum InputAction;
constexpr unsigned kWidth = 257, kHeight = 35;

class VulkanMoves : public vulkan_workspace_test::VulkanWorkspaceFixture {};

auto Input() -> PreparedRawInput {
  return RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(kWidth, kHeight),
                                       gpu_dag_test::FullSensor(kWidth, kHeight));
}

auto Branches(bool mask) -> PipelineDocument {
  mixer_test::Branches b;
  for (const char* name : {"left", "right"}) {
    auto& grade = b.Grade(name);
    grade.SetMix(0.5f);
    multi_grade_test::GradeAdjustment<ExposureModel>(b.doc, NodeId{name}, type_ids::Exposure())
        .SetValue(0.25f);
    if (mask && name[0] == 'l')
      grade_mask_test::AddMask(grade, grade_mask_test::MakeRadialMask(MaskId{"leaf"}));
  }
  b.Mixer("inner", {{"direct", "grade.primary"}, {"child", "left"}});
  b.Mixer("outer", {{"one", "inner"}, {"two", "right"}}, LayerMode::Normal);
  b.Connect("outer", "drt");
  gpu_dag_test::EnsureTestCameraProfile(b.doc);
  return std::move(b.doc);
}

auto Limits() { return vulkan::VulkanContext::Instance().RenderMemory().InspectDeviceLocal(); }

/// An independent operation occupies the available space between the producer and its
/// next two reads. Use real allocation sizes and a compiled value on the live device.
struct Gap {
  VulkanRenderDevice     device;
  VulkanRenderWorkspace& ws      = device.Workspace();
  VulkanBackend&         backend = ws.Device();
  VulkanCommandContext&  command = device.CommandContext();
  PipelineApplyRequest   request;
  PipelineDocument       doc;
  ExecutionPlan          plan;
  BoundScene             bound;
  InputMemoryPlan        trace;
  std::size_t            value = 0;
  std::uint64_t          capacity;

  explicit Gap(bool mask = false)
      : doc(Branches(mask)),
        plan(GraphCompiler::Compile(doc, Input().CompileSource(), {})),
        bound(ws.Parameters(), plan, doc, nullptr, nullptr, nullptr, false, false,
              [](const auto&) { return false; }) {
    device.BeginRender();
    ws.EnsureSceneWorkImages({kWidth, kHeight});
    const auto& values = bound.Work().values;
    for (; value < values.size(); ++value) {
      const auto& v = values[value];
      if (mask ? v.resource.format == WorkFormat::R8
               : v.kind == CompiledValueKind::Contribution && v.slot)
        break;
    }
    const auto&           v = values.at(value);
    const InputAllocation allocation{mask ? InputStorage::R8 : InputStorage::Buffer, v.bytes,
                                     mask ? Extent2D{kWidth, kHeight} : Extent2D{}};
    const auto            req = VulkanInputRequirements(allocation);
    capacity                  = req.bytes;
    const InputAllocation scratch{InputStorage::Buffer, capacity};
    const auto            other = VulkanInputRequirements(scratch);
    backend.SetMemoryLimitBytes(backend.AllocationTotals().live_bytes + 2 * other.bytes);
    trace.ranges = {{"producer", allocation, req, req.bytes, 0},
                    {"scratch", scratch, other, other.bytes, 1},
                    {"later use", scratch, other, other.bytes, 2}};
    trace.events = {{"produce", Acquire, 0, {}, 0},     {"produce", Bind, 0, {}, 0, value},
                    {"scratch", Acquire, 1, {}, 1},     {"scratch", Acquire, 2, {}, 1},
                    {"scratch", Complete, {}, {}, 1},   {"scratch", Release, 1, {}, 1},
                    {"consume", Read, 0, {}, 2, value}, {"consume", Read, 0, {}, 3, value}};
    trace.events[1].movable = true;
  }
  ~Gap() { device.CancelRender(); }

  auto Member() const { return bound.Member(value); }
  auto Buffer() -> VulkanBackend::Buffer& { return ws.SceneWork().Member(Member()).Storage(); }
};

TEST_F(VulkanMoves, RestoredBufferUsesItsNewDeviceAddress) {
  if (Limits().unified) GTEST_SKIP() << "Unified memory cannot relieve pressure by copying";
  Gap                  g;
  g.request.memory_usage = std::make_shared<FrameMemoryUsage>();
  VulkanMemoryTransfer moves(g.ws, g.command, g.bound, std::move(g.trace), g.request);
  ASSERT_EQ(moves.Placement().status, RenderPlacement::UsesSwap);
  g.backend.BeginFrameMeasurement(g.request.memory_usage);
  ASSERT_GT(g.request.memory_usage->device.load(), 0U);
  const auto binding = FrameSceneBinding::WorkImage(g.Member());
  const auto pixels  = vulkan_workspace_test::RampRgba32f(kWidth, kHeight, 0.0001f);
  g.backend.UploadBufferRange(g.Buffer(), 0, std::as_bytes(std::span(pixels)), g.command);
  const auto address = VulkanBindScene(g.device, binding).buffer;
  ASSERT_TRUE(moves.Due(1));
  moves.Advance(1);
  EXPECT_EQ(g.ws.SceneWork().CurrentBytes(), 0U);
  EXPECT_THROW((void)VulkanBindScene(g.device, binding), std::runtime_error);
  EXPECT_EQ(Limits().held_swap, moves.Placement().peak.swap.bytes);
  EXPECT_EQ(g.request.memory_usage->swap.load(), Limits().held_swap);
  EXPECT_EQ(g.request.memory_usage->device.load(), g.backend.AllocationTotals().live_bytes);
  // Occupy the released capacity with a different use, then return half before restoring.
  auto scratch = g.backend.CreateBuffer(g.capacity);
  g.backend.FillBufferRange(scratch, 0, g.capacity, 0xffffffff, g.command);
  auto temporary = g.backend.CreateBuffer(g.capacity);
  temporary.Reset();
  moves.Advance(2);
  EXPECT_EQ(Limits().held_swap, 0U);
  EXPECT_EQ(g.request.memory_usage->swap.load(), 0U);
  EXPECT_EQ(g.request.memory_usage->device.load(), g.backend.AllocationTotals().live_bytes);
  for (int i = 0; i < 2; ++i) {
    const auto view = VulkanBindScene(g.device, binding);
    EXPECT_NE(view.buffer, address);
    EXPECT_NE(view.buffer, scratch.DeviceAddress());
    EXPECT_EQ(view.buffer, g.Buffer().DeviceAddress());
    std::vector<float> result(pixels.size());
    g.backend.DownloadBufferRange(g.Buffer(), 0, std::as_writable_bytes(std::span(result)),
                                  g.command);
    ExpectFiniteImage("restored branch", result, kWidth, kHeight);
    ExpectInRange("restored branch", result, -4, 1);
    EXPECT_TRUE(
        std::ranges::equal(std::as_bytes(std::span(result)), std::as_bytes(std::span(pixels))));
  }
  EXPECT_EQ(g.command.SubmittedBatchCount(), 0U);
  std::printf("Buffer swap %llu bytes, address %llu -> %llu\n", moves.Placement().peak.swap.bytes,
              address, g.Buffer().DeviceAddress());
}

TEST_F(VulkanMoves, R8RowsSurvivePaddedChunkBoundaries) {
  if (Limits().unified) GTEST_SKIP() << "Unified memory cannot relieve pressure by copying";
  Gap g(true);
  g.command.SetExportSplit(true);
  VulkanMemoryTransfer   moves(g.ws, g.command, g.bound, std::move(g.trace), g.request);
  const auto&            id = g.bound.Work().values[g.value].id;
  const GraphValueId     alias{NodeId{"alias"}, PortId{"mask"}};
  auto&                  mask = g.ws.AcquireImageForWrite(id, {kWidth, kHeight, TextureFormat::R8});
  auto&                  other = g.ws.Images().AliasTextureFrom(g.ws.Textures(), alias, id);
  const auto             old   = mask.Texture().ResourceId();
  std::vector<std::byte> pixels(kWidth * kHeight);
  for (std::size_t i = 0; i < pixels.size(); ++i)
    pixels[i] = std::byte((i * 17 + i / kWidth) % 256);
  g.backend.UploadTexture2D(mask.Texture(), pixels, g.command);
  moves.Advance(1);
  EXPECT_THROW((void)other.Texture(), std::runtime_error);
  EXPECT_EQ(g.ws.Textures().LeasedBytes(), 0U);
  const auto held = Limits().held_swap;
  EXPECT_GE(held, 260u * kHeight);
  EXPECT_EQ(held, moves.Placement().peak.swap.bytes);
  EXPECT_EQ(moves.Placement().peak.bytes_out, pixels.size());
  moves.Advance(2);
  EXPECT_EQ(other.Handle(), mask.Handle());
  EXPECT_EQ(other.Texture().Native(), mask.Texture().Native());
  EXPECT_NE(other.Texture().ResourceId(), old);
  EXPECT_EQ(g.ws.Textures().LeasedBytes(), pixels.size());
  EXPECT_EQ(Limits().held_swap, 0U);
  EXPECT_GE(g.command.SplitSubmissionMilliseconds().size(), 4u);
  std::vector<std::byte> actual(pixels.size());
  g.backend.DownloadTexture2D(other.Texture(), actual, g.command);
  EXPECT_EQ(actual, pixels);
  std::printf("R8 swap %llu bytes for %zu pixels\n", held, pixels.size());
}

/// A single band in each direction has a check before the action, before recording,
/// after submission and after its fence. Cancel at each check on a fresh workspace.
TEST_F(VulkanMoves, CancellationAtEveryBoundaryReturnsToIdle) {
  if (Limits().unified) GTEST_SKIP() << "No transfer on unified memory";
  for (unsigned stop = 1; stop <= 8; ++stop) {
    SCOPED_TRACE(stop);
    unsigned checks = 0;
    {
      Gap g;
      g.request.cancel_requested = [&] {
        ++checks;
        if (checks != stop) return false;
        EXPECT_EQ(g.command.SubmittedBatchCount(), stop % 4 == 3 ? 1u : 0u);
        EXPECT_EQ(Limits().held_swap != 0, stop != 1);
        return true;
      };
      try {
        VulkanMemoryTransfer moves(g.ws, g.command, g.bound, std::move(g.trace), g.request);
        g.backend.FillBufferRange(g.Buffer(), 0, g.Buffer().Bytes(), 0, g.command);
        moves.Advance(1);
        moves.Advance(2);
        FAIL() << "Missing cancellation check";
      } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "Render cancelled during Vulkan transfer");
        EXPECT_EQ(checks, stop);
      }
      g.device.CancelRender();
      EXPECT_FALSE(g.ws.IsRendering());
      EXPECT_FALSE(g.command.IsRecording());
      EXPECT_EQ(g.command.SubmittedBatchCount(), 0u);
      EXPECT_EQ(g.ws.Images().UnpublishedWriteCount(), 0u);
      EXPECT_EQ(g.ws.Textures().LeasedBytes(), 0u);
      EXPECT_EQ(g.ws.SceneWork().CurrentBytes(), 0u);
      EXPECT_EQ(g.backend.RetiredResourceCount(), 0u);
      EXPECT_EQ(Limits().held_swap, 0u);
    }
    const auto usage = Limits();
    EXPECT_EQ(usage.pending, 0u);
    EXPECT_EQ(usage.pending_host, 0u);
    EXPECT_EQ(usage.pending_swap, 0u);
    EXPECT_EQ(usage.held_swap, 0u);
  }
}

TEST_F(VulkanMoves, PendingDownloadPreventsEarlyReuse) {
  if (Limits().unified) GTEST_SKIP() << "Unified memory cannot relieve pressure by copying";
  Gap             g;
  bool            pending    = false;
  VkDeviceAddress address    = 0;
  g.request.cancel_requested = [&] {
    if (!pending && g.command.SubmittedBatchCount()) {
      pending = true;
      EXPECT_EQ(g.Buffer().DeviceAddress(), address);
      EXPECT_EQ(g.ws.SceneWork().MemberCount(), 1u);
      EXPECT_GT(Limits().held_swap, 0u);
    }
    return false;
  };
  VulkanMemoryTransfer moves(g.ws, g.command, g.bound, std::move(g.trace), g.request);
  address = g.Buffer().DeviceAddress();
  g.backend.FillBufferRange(g.Buffer(), 0, g.Buffer().Bytes(), 0, g.command);
  moves.Advance(1);
  EXPECT_TRUE(pending);
  EXPECT_EQ(g.command.SubmittedBatchCount(), 0u);
  EXPECT_EQ(g.ws.SceneWork().MemberCount(), 0u);
  moves.Advance(2);
  EXPECT_EQ(Limits().held_swap, 0u);
}

TEST_F(VulkanMoves, LaterSwapClaimStopsTheDownloadBeforeItReleasesTheSource) {
  if (Limits().unified) GTEST_SKIP() << "Unified memory cannot relieve pressure by copying";
  Gap                  g;
  g.request.memory_usage = std::make_shared<FrameMemoryUsage>();
  VulkanMemoryTransfer moves(g.ws, g.command, g.bound, std::move(g.trace), g.request);
  const auto           address = g.Buffer().DeviceAddress();
  g.backend.FillBufferRange(g.Buffer(), 0, g.Buffer().Bytes(), 0, g.command);
  g.backend.SynchronizeRecordedWork(g.command);
  const auto       submissions = g.backend.SubmitCount();
  const auto       available   = Limits().swap_headroom.value();
  const std::array claim{vulkan::RenderMemoryDemand{{}, available, 1, vulkan::HostUse::Swap}};
  auto hold = vulkan::VulkanContext::Instance().RenderMemory().TryReserve("parallel render", claim);
  ASSERT_TRUE(hold.reservation);
  try {
    moves.Advance(1);
    FAIL() << "The transfer exceeded the available RAM";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string(error.what()).find("parallel render"), std::string::npos) << error.what();
  }
  EXPECT_EQ(g.Buffer().DeviceAddress(), address);
  EXPECT_EQ(g.backend.SubmitCount(), submissions);
  EXPECT_EQ(g.request.memory_usage->swap.load(), 0U);
  EXPECT_EQ(Limits().held_swap, 0u);
  EXPECT_EQ(Limits().pending_swap, available);
}

TEST_F(VulkanMoves, ExternalLeaseRejectsTheMaskMoveAndKeepsTheImageReadable) {
  if (Limits().unified) GTEST_SKIP() << "Unified memory cannot relieve pressure by copying";
  Gap         g(true);
  const auto& id       = g.bound.Work().values[g.value].id;
  auto&       source   = g.ws.AcquireImageForWrite(id, {kWidth, kHeight, TextureFormat::R8});
  auto        held     = g.ws.Textures().DuplicateLease(source.Handle());
  const auto  original = held.Texture().ResourceId();
  const std::vector<std::byte> pixels(kWidth * kHeight, std::byte{93});
  g.backend.UploadTexture2D(source.Texture(), pixels, g.command);
  g.backend.SynchronizeRecordedWork(g.command);
  const auto before = g.backend.SubmitCount();
  g.backend.SetMemoryLimitBytes(g.backend.AllocationTotals().live_bytes + 2 * g.capacity);
  {
    VulkanMemoryTransfer moves(g.ws, g.command, g.bound, std::move(g.trace), g.request);
    EXPECT_THROW(moves.Advance(1), std::runtime_error);
    EXPECT_EQ(g.backend.SubmitCount(), before);
  }
  g.device.CancelRender();
  EXPECT_EQ(held.Texture().ResourceId(), original);
  std::vector<std::byte> actual(pixels.size());
  g.backend.DownloadTexture2D(held.Texture(), actual, g.command);
  EXPECT_EQ(actual, pixels);
  EXPECT_EQ(Limits().held_swap, 0U);
}

TEST_F(VulkanMoves, LostDeviceDuringTheCopyDiscardsTheRecordingAndReleasesTheClaims) {
  if (Limits().unified) GTEST_SKIP() << "Unified memory cannot relieve pressure by copying";
  Gap        g;
  const auto start = Limits();
  {
    VulkanMemoryTransfer moves(g.ws, g.command, g.bound, std::move(g.trace), g.request);
    g.backend.FillBufferRange(g.Buffer(), 0, g.Buffer().Bytes(), 0, g.command);
    g.backend.SynchronizeRecordedWork(g.command);
    vulkan::SetVulkanTestFault(ErrorCategory::DeviceLost, 1);
    try {
      moves.Advance(1);
      ADD_FAILURE() << "The injected submission error was lost";
    } catch (const std::exception& e) {
      EXPECT_EQ(ErrorRecordFromException(e).category, ErrorCategory::DeviceLost) << e.what();
    }
    vulkan::ClearVulkanTestFault();
    EXPECT_FALSE(g.command.IsRecording());
    EXPECT_EQ(g.command.SubmittedBatchCount(), 0u);
    EXPECT_EQ(g.ws.SceneWork().MemberCount(), 1u);
  }
  g.device.CancelRender();
  EXPECT_EQ(Limits().held_swap, start.held_swap);
  EXPECT_EQ(Limits().committed, start.committed);
}

TEST_F(VulkanMoves, PartialMaskUploadNeverExposesAReplacementOrLeavesAnIdleAllocation) {
  if (Limits().unified) GTEST_SKIP() << "Unified memory cannot relieve pressure by copying";
  Gap        g(true);
  const auto start           = Limits();
  bool       uploading       = false;
  g.request.cancel_requested = [&] { return uploading && g.command.SubmittedBatchCount() > 0; };
  g.command.SetExportSplit(true);
  {
    VulkanMemoryTransfer moves(g.ws, g.command, g.bound, std::move(g.trace), g.request);
    const auto&          id   = g.bound.Work().values[g.value].id;
    auto&                mask = g.ws.AcquireImageForWrite(id, {kWidth, kHeight, TextureFormat::R8});
    const std::vector<std::byte> pixels(kWidth * kHeight, std::byte{37});
    g.backend.UploadTexture2D(mask.Texture(), pixels, g.command);
    moves.Advance(1);
    uploading = true;
    EXPECT_THROW(moves.Advance(2), std::runtime_error);
    EXPECT_EQ(g.command.SubmittedBatchCount(), 1u);
    EXPECT_THROW((void)mask.Texture(), std::runtime_error);
  }
  EXPECT_GT(Limits().held_swap, 0U);
  g.device.CancelRender();
  EXPECT_EQ(g.ws.Images().UnpublishedWriteCount(), 0u);
  EXPECT_EQ(g.ws.Textures().UsedBytes(), 0U);
  EXPECT_EQ(Limits().held_swap, start.held_swap);
  EXPECT_EQ(Limits().committed, start.committed);
}

TEST_F(VulkanMoves, UnifiedMemoryNeverCopiesToCreateDeviceHeadroom) {
  Gap        g;
  const auto plan = PlanVulkanScene(g.trace, g.backend.GrowthLimit());
  if (Limits().unified) {
    EXPECT_EQ(plan.status, RenderPlacement::DeviceLimit) << plan.reason;
    EXPECT_TRUE(plan.actions.empty());
  } else {
    EXPECT_EQ(plan.status, RenderPlacement::UsesSwap) << plan.reason;
    EXPECT_EQ(plan.actions.size(), 2u);
  }
  EXPECT_EQ(Limits().held_swap, 0u);
  EXPECT_EQ(g.backend.SubmitCount(), 0u);
}

TEST_F(VulkanMoves, TransferFailureReturnsBothReservations) {
  if (Limits().unified) GTEST_SKIP() << "Unified memory cannot relieve pressure by copying";
  for (int fail = 1; fail <= 8; ++fail) {
    SCOPED_TRACE(fail);
    Gap        g;
    const auto start           = Limits();
    int        calls           = 0;
    g.request.cancel_requested = [&] {
      if (++calls != fail) return false;
      if (fail % 2) throw std::runtime_error("Injected transfer failure");
      return true;
    };
    const auto run = [&] {
      VulkanMemoryTransfer moves(g.ws, g.command, g.bound, std::move(g.trace), g.request);
      g.backend.FillBufferRange(g.Buffer(), 0, g.Buffer().Bytes(), 0, g.command);
      moves.Advance(1);
      moves.Advance(2);
    };
    EXPECT_THROW(run(), std::runtime_error);
    EXPECT_EQ(calls, fail);
    if (fail >= 5) EXPECT_THROW((void)g.Buffer(), std::runtime_error);
    if (g.command.SubmittedBatchCount()) EXPECT_GT(Limits().held_swap, 0U);
    g.device.CancelRender();
    EXPECT_EQ(g.command.SubmittedBatchCount(), 0U);
    EXPECT_EQ(g.ws.SceneWork().CurrentBytes(), 0U);
    EXPECT_EQ(g.ws.Images().UnpublishedWriteCount(), 0U);
    const auto after = Limits();
    EXPECT_EQ(after.committed, start.committed);
    EXPECT_EQ(after.pending, start.pending);
    EXPECT_EQ(after.held_swap, start.held_swap);
    EXPECT_EQ(after.pending_swap, start.pending_swap);
  }
}

TEST_F(VulkanMoves, RestoreRefusesNewGrowthAtTheLimitAndReleasesRam) {
  if (Limits().unified) GTEST_SKIP() << "Unified memory cannot relieve pressure by copying";
  Gap        g;
  const auto start = Limits();
  {
    VulkanMemoryTransfer moves(g.ws, g.command, g.bound, std::move(g.trace), g.request);
    g.backend.FillBufferRange(g.Buffer(), 0, g.Buffer().Bytes(), 0, g.command);
    moves.Advance(1);
    const auto count = g.backend.BufferCreateCount();
    g.backend.SetMemoryLimitBytes(1);
    EXPECT_THROW(moves.Advance(2), std::runtime_error);
    EXPECT_EQ(g.backend.BufferCreateCount(), count);
    EXPECT_GT(Limits().held_swap, 0U);
  }
  g.device.CancelRender();
  EXPECT_EQ(Limits().committed, start.committed);
  EXPECT_EQ(Limits().held_swap, start.held_swap);
}

/// Inspect the same bound frame against the active adapter before any recording or reservation.
TEST_F(VulkanMoves, BoundExportRebuildsIndependentRequirementsAfterQueuePressure) {
  auto doc = CreateDefaultPipelineDocument();
  gpu_dag_test::EnsureTestCameraProfile(doc);
  export_test::AddSerialExposures(doc, 8);
  export_test::SetOutputSharpen(doc);
  const auto input = RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(1152, 960),
                                                   gpu_dag_test::FullSensor(1152, 960));
  PipelineApplyRequest request;
  request.role                        = ExecutorRole::Batch;
  request.require_host_output         = true;
  request.geometry.resolution.quality = RenderQuality::Export;
  const auto         plan = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
  VulkanRenderDevice device;
  auto&              ws      = device.Workspace();
  auto&              backend = ws.Device();
  backend.SetKeepFreedMemory(true);
  const BoundScene bound(ws.Parameters(), plan, doc, nullptr, nullptr, nullptr, false,
                         VulkanDrtSceneEncoding(doc) == SceneEncoding::AcesccAp1,
                         [](const auto&) { return false; });
  const auto select = [&] { return SelectVulkanExport(ws, bound, plan, doc, request, input); };
  const auto cold   = select();
  ASSERT_EQ(cold.placement.status, RenderPlacement::Fits) << cold.placement.reason;
  ASSERT_EQ(cold.placement.mode, RenderAllocationMode::QueueReuse);
  const auto independent =
      DescribePreparedFrame(plan, doc, input, request, VulkanInputRequirements, false, true,
                            *DefaultLutResourceResolver(), {}, RenderAllocationMode::Independent);
  ASSERT_TRUE(independent.plan) << independent.reason;
  const auto exact = PlanVulkanScene(*independent.plan, {}, &backend);
  ASSERT_EQ(exact.status, RenderPlacement::Fits) << exact.reason;
  ASSERT_LT(exact.peak.additional.bytes, cold.placement.peak.additional.bytes);
  bool released = false;
  backend.KeepMemoryOutsideTheDevice([&] { released = true; });
  EXPECT_EQ(select().placement.mode, RenderAllocationMode::QueueReuse);
  EXPECT_FALSE(released);
  const auto base = backend.AllocationTotals().live_bytes;
  backend.SetMemoryLimitBytes(base + exact.peak.additional.bytes);
  const auto selected = select();
  EXPECT_TRUE(released);
  EXPECT_EQ(selected.trace.mode, RenderAllocationMode::Independent);
  EXPECT_EQ(selected.placement.mode, selected.trace.mode);
  EXPECT_EQ(selected.placement.status, RenderPlacement::Fits) << selected.placement.reason;
  EXPECT_EQ(selected.placement.peak.additional.bytes, exact.peak.additional.bytes);
  EXPECT_TRUE(selected.placement.actions.empty());
  EXPECT_TRUE(selected.trace.banded_upload_bound && selected.trace.banded_download_bound);
  backend.SetMemoryLimitBytes(base + 1);
  const auto refused = select();
  EXPECT_EQ(refused.placement.status, RenderPlacement::DeviceLimit);
  EXPECT_TRUE(refused.placement.actions.empty());
  EXPECT_GT(refused.placement.deficit, 0u);
  EXPECT_EQ(backend.SubmitCount(), 0u);
  EXPECT_EQ(backend.AllocationTotals().live_bytes, base);
  EXPECT_EQ(vulkan::VulkanContext::Instance().RenderMemory().InspectDeviceLocal().pending, 0u);
  std::cout << "Serial queue/independent growth " << cold.placement.peak.additional.bytes << '/'
            << exact.peak.additional.bytes << '\n';
}

TEST_F(VulkanMoves, OneKeptBlockCanFundOnlyOneCompatibleQueueAllocation) {
  VulkanRenderDevice device;
  auto&              backend = device.Workspace().Device();
  backend.SetKeepFreedMemory(true);
  const InputAllocation allocation{InputStorage::Buffer, 1u << 20};
  const auto            req = VulkanInputRequirements(allocation);
  ASSERT_FALSE(req.dedicated);
  backend.CreateBuffer(allocation.bytes).Reset();
  const auto kept = backend.KeptMemoryBytes();
  ASSERT_GE(kept, req.bytes);

  InputMemoryPlan trace;
  trace.mode = RenderAllocationMode::QueueReuse;
  for (std::size_t id : {0u, 1u}) {
    trace.ranges.push_back({"Work", allocation, req, req.bytes, id});
    trace.events.push_back({"Grade", Acquire, id, {}, id});
  }
  const auto inspect = [&] { return PlanVulkanScene(trace, {}, &backend); };
  const auto warm    = inspect();
  ASSERT_EQ(warm.status, RenderPlacement::Fits) << warm.reason;
  EXPECT_EQ(warm.peak.additional.bytes, req.bytes);
  for (auto& range : trace.ranges) range.allocation.cache_priority = true;
  EXPECT_EQ(inspect().peak.additional.bytes, req.bytes * 2);
  for (auto& range : trace.ranges) range.allocation.cache_priority = false;
  trace.mode = RenderAllocationMode::Independent;
  EXPECT_EQ(inspect().peak.additional.bytes, req.bytes * 2);
  EXPECT_EQ(backend.KeptMemoryBytes(), kept);
  EXPECT_EQ(backend.KeptMemoryReuseCount(), 0u);
  trace.mode = RenderAllocationMode::QueueReuse;
  backend.ReleaseKeptMemory();
  EXPECT_EQ(inspect().peak.additional.bytes, req.bytes * 2);
  EXPECT_EQ(backend.KeptMemoryBytes(), 0u);
}

TEST_F(VulkanMoves, PanReclaimsIdleImagesWithoutDiscardingTheSensorOrAPresentationLease) {
  const auto           input = Input();
  const auto           doc   = Branches(false);
  VulkanRenderDevice   device;
  auto&                ws      = device.Workspace();
  auto&                backend = ws.Device();
  PipelineApplyRequest request;
  request.submission.metadata.frame_role = FrameRole::DetailPatch;
  const auto render                      = [&](float x) {
    request.geometry.view.visible_rect_in_edit_space = {x, 0.f, 0.5f, 1.f};
    const auto plan   = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
    const auto output = device.Execute(
        plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
        ResultPersistenceScope::AllCurrentResults, nullptr, nullptr, nullptr, nullptr, &request);
    device.WaitIdle();
    auto       pixels = DownloadImage(device, output);
    const auto size   = plan.geometry.render_extent;
    ExpectFiniteImage("pan", pixels, size.width, size.height);
    ExpectInRange("pan", pixels, -0.1f, 1.1f);
    return pixels;
  };
  const auto left = render(0);
  const auto plan = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
  ASSERT_NE(ws.Images().Find(plan.display_output), nullptr);
  auto       held  = ws.Textures().DuplicateLease(ws.Images().Find(plan.display_output)->Handle());
  // Only one more full image fits. The previous Geometry and AP1 are idle after the pan.
  const auto bytes = VulkanInputRequirements(
                         {InputStorage::Rgba32f, plan.scene_bytes, plan.geometry.render_extent})
                         .bytes;
  const auto limit = backend.AllocationTotals().live_bytes + bytes + bytes / 2;
  backend.SetMemoryLimitBytes(limit);
  backend.ResetPeakBytes();
  const auto right = render(0.5f);
  EXPECT_NE(left, right);
  EXPECT_EQ(render(0), left);
  EXPECT_EQ(device.PassStats().sensor_develop_execute, 1u);
  EXPECT_EQ(device.PassStats().geometry_execute, 3u);
  EXPECT_LE(backend.PeakLiveBytes(), limit);
  std::vector<float> presented(left.size());
  backend.DownloadTexture2D(held.Texture(), std::as_writable_bytes(std::span(presented)),
                            device.CommandContext());
  EXPECT_EQ(presented, left);
}

TEST_F(VulkanMoves, UnchangedFrameAddsNoCopyOrWait) {
  VulkanRenderDevice   device;
  auto&                backend = device.Workspace().Device();
  const auto           doc     = Branches(true);
  const auto           input   = Input();
  const auto           plan    = GraphCompiler::Compile(doc, input.CompileSource(), {});
  PipelineApplyRequest request;
  const auto           render = [&] {
    return device.Execute(plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
                                    ResultPersistenceScope::AllCurrentResults, nullptr, nullptr, nullptr,
                                    nullptr, &request);
  };
  const auto display = render();
  device.WaitIdle();
  const auto id = device.Workspace().Images().Find(display)->Handle();
  backend.ResetCounters();
  device.ResetPassStats();
  EXPECT_EQ(render(), display);
  EXPECT_EQ(device.PassStats().drt_skip, 1U);
  EXPECT_EQ(backend.WaitCount(), 0U);
  EXPECT_EQ(backend.SubmitCount(), 0U);
  EXPECT_EQ(backend.HostToDeviceCopyCount(), 0U);
  EXPECT_EQ(backend.DeviceToHostCopyCount(), 0U);
  EXPECT_EQ(device.Workspace().Images().Find(display)->Handle(), id);
}

TEST_F(VulkanMoves, CancelledMixerTransferKeepsThePreviousDisplayLease) {
  if (Limits().unified) GTEST_SKIP() << "Unified memory cannot relieve pressure by copying";
  const auto         input = Input();
  const auto         doc   = Branches(false);
  VulkanRenderDevice device;
  auto&              ws       = device.Workspace();
  auto&              backend  = ws.Device();
  auto               original = CreateDefaultPipelineDocument();
  gpu_dag_test::EnsureTestCameraProfile(original);
  const auto previous = GraphCompiler::Compile(original, input.CompileSource(), {});
  const auto id       = device.Execute(previous, input, original);
  device.WaitIdle();
  const auto expected = DownloadImage(device, id);
  auto       held     = ws.Textures().DuplicateLease(ws.Images().Find(id)->Handle());
  // Only the display lease survives. The next scene has the cold placement used below.
  ws.ReleaseSessionResources();
  PipelineApplyRequest request;
  request.role                        = ExecutorRole::Batch;
  request.geometry.resolution.quality = RenderQuality::Export;
  const auto plan  = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
  const auto trace = DescribePreparedFrame(plan, doc, input, request, VulkanInputRequirements,
                                           false, false, *DefaultLutResourceResolver(), {});
  ASSERT_TRUE(trace.plan) << trace.reason;
  const auto full = PlanVulkanScene(*trace.plan, {});
  ASSERT_EQ(full.status, RenderPlacement::Fits);
  backend.SetMemoryLimitBytes(backend.AllocationTotals().live_bytes + full.peak.without_swap.bytes -
                              1);
  bool interrupted         = false;
  request.cancel_requested = [&] {
    interrupted = Limits().held_swap && device.CommandContext().SubmittedBatchCount();
    return interrupted;
  };
  EXPECT_THROW((void)device.Execute(plan, input, doc, true, TransientAllocationPolicy::ExactRelease,
                                    ResultPersistenceScope::AllCurrentResults, nullptr, nullptr,
                                    nullptr, nullptr, &request),
               std::runtime_error);
  EXPECT_TRUE(interrupted);
  EXPECT_EQ(ws.Images().UnpublishedWriteCount(), 0u);
  EXPECT_EQ(Limits().held_swap, 0u);
  EXPECT_EQ(device.CommandContext().SubmittedBatchCount(), 0u);
  EXPECT_FALSE(ws.IsRendering());
  std::vector<float> actual(expected.size());
  backend.DownloadTexture2D(held.Texture(), std::as_writable_bytes(std::span(actual)),
                            device.CommandContext());
  EXPECT_EQ(actual, expected);
}

TEST_F(VulkanMoves, DelayedMaskConsumerReadsTheRestoredCoverageAfterDisplay) {
  if (Limits().unified) GTEST_SKIP() << "Unified memory cannot relieve pressure by copying";
  const auto           input = Input();
  const auto           doc   = Branches(true);
  PipelineApplyRequest request;
  request.role                        = ExecutorRole::Batch;
  request.geometry.resolution.quality = RenderQuality::Export;
  request.mask_coverage_probe         = MaskCoverageProbe{NodeId{"left"}, MaskId{"leaf"}};
  MaskCoverageProbeRecord<VulkanBackend> probe{*request.mask_coverage_probe};
  auto plan = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
  GraphCompiler::BindFrameGeometry(plan, doc, request.geometry, {.probe = &probe.probe});
  const auto trace = DescribePreparedFrame(plan, doc, input, request, VulkanInputRequirements,
                                           false, false, *DefaultLutResourceResolver(), {});
  ASSERT_TRUE(trace.plan) << trace.reason;
  const auto full = PlanVulkanScene(*trace.plan, {});
  ASSERT_EQ(full.status, RenderPlacement::Fits);
  const auto limit = full.peak.without_swap.bytes - 1;
  const auto tight = PlanVulkanScene(*trace.plan, limit);
  ASSERT_EQ(tight.status, RenderPlacement::UsesSwap) << tight.reason;
  ASSERT_EQ(tight.peak.bytes_out, kWidth * kHeight);
  VulkanRenderDevice device;
  auto&              backend = device.Workspace().Device();
  backend.SetMemoryLimitBytes(limit);
  std::uint64_t peak       = 0;
  request.cancel_requested = [&] {
    peak = std::max(peak, Limits().held_swap);
    return false;
  };
  device.CommandContext().SetExportSplit(true);
  (void)device.Execute(plan, input, doc, false, TransientAllocationPolicy::ExactRelease,
                       ResultPersistenceScope::AllCurrentResults, &probe, nullptr, nullptr, nullptr,
                       &request);
  device.WaitIdle();
  EXPECT_EQ(peak, tight.peak.swap.bytes);
  EXPECT_EQ(Limits().held_swap, 0u);
  ASSERT_NE(probe.target, nullptr);
  std::vector<float> pixels(kWidth * kHeight * 4);
  backend.DownloadTexture2D(probe.target->texture, std::as_writable_bytes(std::span(pixels)),
                            device.CommandContext());
  ExpectFiniteImage("delayed mask", pixels, kWidth, kHeight);
  ExpectInRange("delayed mask", pixels, 0, 1);
  float low = 1, high = 0;
  for (std::size_t i = 0; i < pixels.size(); i += 4) {
    low  = std::min(low, pixels[i]);
    high = std::max(high, pixels[i]);
  }
  EXPECT_GT(high, low);
  std::printf("Mask limit %llu, planned %llu, managed %zu, peak swap %llu\n", limit,
              tight.peak.planned.bytes, backend.PeakLiveBytes(), peak);
}

TEST_F(VulkanMoves, NestedMixerCompletesAfterPlannedTransfers) {
  if (Limits().unified) GTEST_SKIP() << "Unified memory cannot relieve pressure by copying";
  const auto           doc   = Branches(false);
  const auto           input = Input();
  PipelineApplyRequest request;
  request.role                        = ExecutorRole::Batch;
  request.geometry.resolution.quality = RenderQuality::Export;
  const auto plan   = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
  const auto result = DescribePreparedFrame(plan, doc, input, request, VulkanInputRequirements,
                                            false, false, *DefaultLutResourceResolver(), {});
  ASSERT_TRUE(result.plan) << result.reason;
  const auto full = PlanVulkanScene(*result.plan, {});
  ASSERT_EQ(full.status, RenderPlacement::Fits) << full.reason;
  const auto limit = full.peak.without_swap.bytes - 1;
  const auto tight = PlanVulkanScene(*result.plan, limit);
  ASSERT_EQ(tight.status, RenderPlacement::UsesSwap)
      << tight.reason << " peak " << limit << " mandatory " << full.peak.mandatory.bytes;
  std::uint64_t peak       = 0;
  request.cancel_requested = [&] {
    peak = std::max(peak, Limits().held_swap);
    return false;
  };
  VulkanRenderDevice device;
  auto&              ws      = device.Workspace();
  auto&              backend = ws.Device();
  backend.SetMemoryLimitBytes(limit);
  device.CommandContext().SetExportSplit(true);
  const auto output = device.Execute(
      plan, input, doc, false, TransientAllocationPolicy::ExactRelease,
      ResultPersistenceScope::AllCurrentResults, nullptr, nullptr, nullptr, nullptr, &request);
  device.WaitIdle();
  EXPECT_GT(peak, 0u);
  EXPECT_LE(backend.PeakLiveBytes(), limit);
  EXPECT_EQ(backend.PeakLiveBytes(), tight.peak.planned.bytes);
  EXPECT_EQ(peak, tight.peak.swap.bytes);
  EXPECT_EQ(Limits().held_swap, 0u);
  EXPECT_EQ(ws.SceneWork().CurrentBytes(), 0u);
  EXPECT_EQ(ws.Images().PublishedCount(), 0u);
  auto pixels = DownloadImage(device, output);
  ExpectFiniteImage("transferred Mixer", pixels, kWidth, kHeight);
  ExpectInRange("transferred Mixer", pixels, -0.1f, 1.1f);
  std::printf("Mixer limit %llu, planned %llu, managed %zu, peak swap %llu\n", limit,
              tight.peak.planned.bytes, backend.PeakLiveBytes(), peak);
}
}  // namespace
}  // namespace altraw
