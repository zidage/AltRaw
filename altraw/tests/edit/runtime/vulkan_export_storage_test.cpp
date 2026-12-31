//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <opencv2/core.hpp>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/graph/pipeline_graph_snapshot.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/operators/models/grade_skin_retouch_model.hpp"
#include "edit/runtime/frame_allocations.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/scene_memory.hpp"
#include "edit/runtime/vulkan/vulkan_drt_pass.hpp"
#include "edit/runtime/vulkan/vulkan_film_print_pass.hpp"
#include "edit/runtime/vulkan/vulkan_memory_events.hpp"
#include "edit/runtime/vulkan/vulkan_memory_transfer.hpp"
#include "edit/runtime/vulkan/vulkan_renderer.hpp"
#include "export_serial_recipe.hpp"
#include "gpu/transient_buffer_arena.hpp"
#include "image/image_buffer.hpp"
#include "mixer_test_support.hpp"
#include "multi_grade_runtime_test_support.hpp"
#include "ui/edit_viewer/frame_sink.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace altraw {
namespace {
class ExportStorage : public vulkan_workspace_test::VulkanWorkspaceFixture {};

auto ExportRequest() -> PipelineApplyRequest {
  PipelineApplyRequest request;
  request.role                        = ExecutorRole::Batch;
  request.decode_res                  = DecodeRes::FULL;
  request.geometry.resolution.quality = RenderQuality::Export;
  request.require_host_output         = true;
  return request;
}

TEST_F(ExportStorage, RetouchRefusalPreservesTheEditForFullSizeExport) {
  constexpr unsigned w = 1536, h = 1024;
  auto               doc = CreateDefaultPipelineDocument();
  gpu_dag_test::EnsureTestCameraProfile(doc);
  auto& model = multi_grade_test::GradeAdjustment<GradeSkinRetouchModel>(
      doc, doc.PrimaryGrade()->Id(), type_ids::GradeSkinRetouch());
  model.ApplyUpdate({.smoothing = 60, .texture = 75, .radius = 10, .brightness = 15});
  auto request           = ExportRequest();
  request.prepared_input = std::make_shared<PreparedRawInput>(RawInputLoader::FromDirectRgb(
      gpu_dag_test::MakeF32RgbaPlane(w, h), gpu_dag_test::FullSensor(w, h)));
  const auto  snapshot = PipelineGraphSnapshot::Preview(doc.Freeze(), 1, PipelineLineageId::Next(),
                                                        transaction_chain_hash_t{});
  const auto& input    = *request.prepared_input;
  const auto  plan     = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
  VulkanRenderer renderer(ExecutorRole::Batch);
  auto&          ws      = renderer.Device().Workspace();
  auto&          backend = ws.Device();
  backend.SetMemoryLimitBytes(w * h * 4);
  try {
    (void)renderer.Render(*snapshot, nullptr, request);
    FAIL() << "A single plane exceeds this limit";
  } catch (const std::runtime_error& e) {
    EXPECT_NE(std::string(e.what()).find("DeviceLimit"), std::string::npos) << e.what();
    std::cout << "Retouch refusal " << e.what() << '\n';
  }
  EXPECT_EQ(backend.MallocCount(), 0u);
  EXPECT_EQ(backend.SubmitCount(), 0u);
  backend.SetMemoryLimitBytes(0);
  std::size_t      parameters = 0;
  const BoundScene bound(
      ws.Parameters(), plan, doc, nullptr, nullptr, nullptr, false,
      VulkanDrtSceneEncoding(doc) == SceneEncoding::AcesccAp1, [](const auto&) { return false; },
      &parameters);
  const auto  selected  = SelectVulkanExport(ws, bound, plan, doc, request, input);
  const auto& placement = selected.placement;
  ASSERT_EQ(placement.status, RenderPlacement::Fits) << placement.reason;
  EXPECT_EQ(placement.mode, RenderAllocationMode::QueueReuse);
  EXPECT_EQ(placement.peak.swap.bytes, 0u);
  std::size_t bytes = 0;
  for (const auto& event : selected.trace.events)
    if (event.plane && event.plane->owner.starts_with("Skin ")) bytes += event.plane->bytes;
  ASSERT_EQ(bytes, 4ULL * w * h * 3 * sizeof(float));
  const auto limit = backend.AllocationTotals().live_bytes + placement.peak.additional.bytes;
  const auto image = renderer.Render(*snapshot, nullptr, request);
  ASSERT_TRUE(image && image->cpu_data_valid_);
  const auto& pixels = image->GetCPUData();
  ASSERT_EQ(pixels.size(), cv::Size(w, h));
  ASSERT_EQ(pixels.type(), CV_32FC4);
  EXPECT_TRUE(cv::checkRange(pixels, true, nullptr, -0.1, 1.1));
  EXPECT_LE(backend.PeakLiveBytes(), limit);
  EXPECT_EQ(backend.FrameSwapPeak(), 0u);
  std::cout << "Retouch export scratch=" << bytes
            << " capacity=" << ws.TransientBuffers().peak_capacity_bytes() << " forecast=" << limit
            << " live=" << backend.PeakLiveBytes() << '\n';
}

TEST_F(ExportStorage, DelayedCompletionKeepsTheAllocationCharged) {
  VulkanRenderDevice device;
  auto&              backend = device.Workspace().Device();
  auto&              command = device.CommandContext();
  backend.SetKeepFreedMemory(true);
  const auto base         = backend.AllocationTotals().live_bytes;
  const auto requirements = VulkanInputRequirements({InputStorage::Buffer, 65536});
  const auto expected     = base + requirements.bytes;
  backend.SetMemoryLimitBytes(expected);
  device.BeginRender();
  {
    FrameAllocations<VulkanBackend> frame;
    frame.UseIndependent(backend);
    auto buffer = backend.CreateBuffer(65536);
    backend.FillBufferRange(buffer, 0, buffer.Bytes(), 42, command);
    buffer = {};
    ASSERT_TRUE(command.IsRecording());
    EXPECT_EQ(backend.RetiredResourceCount(), 1u);
    EXPECT_EQ(backend.AllocationTotals().live_bytes, expected);
    EXPECT_THROW((void)backend.CreateBuffer(65536), std::runtime_error);
    backend.SubmitRecording(command);
    ASSERT_EQ(command.SubmittedBatchCount(), 1u);
    EXPECT_EQ(backend.RetiredResourceCount(), 1u);
    EXPECT_EQ(backend.AllocationTotals().live_bytes, expected);
    EXPECT_THROW((void)backend.CreateBuffer(65536), std::runtime_error);
    EXPECT_EQ(backend.WaitCount(), 0u);
  }
  // Completing a previous allocation in queue mode must not turn it into a kept block.
  EXPECT_FALSE(backend.ManagedAllocations());
  backend.SynchronizeRecordedWork(command);
  EXPECT_EQ(backend.WaitCount(), 1u);
  EXPECT_EQ(backend.RetiredResourceCount(), 0u);
  EXPECT_EQ(backend.AllocationTotals().live_bytes, base);
  EXPECT_EQ(backend.KeptMemoryBytes(), 0u);
  EXPECT_EQ(backend.FreeCount(), 1u);
  EXPECT_FALSE(backend.CreateBuffer(65536).Empty());
  device.EndRender();
  device.WaitIdle();
}

constexpr unsigned kWidth = 1152, kHeight = 960;

/// RAW linearization sets opaque alpha. Supply a varying alpha at the actual Film input.
/// Start with an allocated destination. Film must retire it and acquire another one at FP6.
void               CheckFilmAlpha(const PipelineDocument& doc, const ExecutionPlan& plan,
                                  const PreparedRawInput& input) {
  VulkanRenderDevice device;
  auto&              ws      = device.Workspace();
  auto&              backend = ws.Device();
  backend.SetKeepFreedMemory(true);
  FrameAllocations<VulkanBackend> frame;
  frame.UseIndependent(backend);
  ws.TransientBuffers().SetAllocationPolicy(TransientAllocationPolicy::ExactRelease);
  device.CommandContext().SetExportSplit(true);
  device.BeginRender();
  ws.PrepareResultValidity(plan, doc, input);
  ws.EnsureSceneWorkImages({kWidth, kHeight});
  auto&              pool     = ws.SceneWork();
  constexpr auto     src      = SceneWorkMember::Member0;
  constexpr auto     dst      = SceneWorkMember::Member1;
  auto&              source   = pool.Member(src);
  const auto         original = source.ResourceId();
  const auto         prior    = pool.Member(dst).ResourceId();
  std::vector<float> pixels(kWidth * kHeight * 4, 0.18f);
  const auto         alpha = [](std::size_t i) { return static_cast<float>((i % 11) + 1) / 16; };
  for (std::size_t i = 0; i < kWidth * kHeight; ++i) pixels[4 * i + 3] = alpha(i);
  backend.UploadBufferRange(source.Storage(), 0, std::as_bytes(std::span(pixels)),
                                          device.CommandContext());
  RecordVulkanFilmPrint(device, plan, *doc.Drt(), std::nullopt, FrameSceneBinding::WorkImage(src),
                                      FrameSceneBinding::WorkImage(dst), kWidth, kHeight, 0.0f);
  EXPECT_EQ(pool.Resident(src).ResourceId(), original);
  EXPECT_NE(pool.Resident(dst).ResourceId(), prior);
  EXPECT_EQ(pool.AllocationCount(), 3u);
  std::ranges::fill(pixels, 0.0f);
  backend.DownloadBufferRange(pool.Resident(dst).Storage(), 0,
                                            std::as_writable_bytes(std::span(pixels)), device.CommandContext());
  device.EndRender();
  device.WaitIdle();
  for (std::size_t i = 0; i < kWidth * kHeight; ++i) ASSERT_EQ(pixels[4 * i + 3], alpha(i)) << i;
  EXPECT_TRUE(
      cv::checkRange(cv::Mat(kHeight, kWidth, CV_32FC4, pixels.data()), true, nullptr, -0.1, 1.1));
}

void CheckSerialExport(bool film) {
  auto doc = CreateDefaultPipelineDocument();
  gpu_dag_test::EnsureTestCameraProfile(doc);
  export_test::AddSerialExposures(doc, 8);
  export_test::SetOutputSharpen(doc);
  if (film) {
    DrtParameterUpdate update;
    update.method              = DrtMethod::FilmPrint;
    update.film_negative       = "kodak_5207";
    update.film_print_material = "kodak_2383";
    update.film_scene_light    = "reference";
    doc.Drt()->Params().ApplyUpdate(update);
  }
  const auto input = RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(kWidth, kHeight),
                                                   gpu_dag_test::FullSensor(kWidth, kHeight));
  const auto request = ExportRequest();
  const auto plan    = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
  VulkanRenderDevice device;
  auto&              ws      = device.Workspace();
  auto&              backend = ws.Device();
  backend.SetKeepFreedMemory(true);
  device.CommandContext().SetExportSplit(true);
  const auto trace =
      DescribePreparedFrame(plan, doc, input, request, VulkanInputRequirements, false, true,
                            *DefaultLutResourceResolver(), {}, RenderAllocationMode::Independent);
  ASSERT_TRUE(trace.plan) << trace.reason;
  const auto exact = PlanVulkanScene(*trace.plan, {});
  ASSERT_EQ(exact.status, RenderPlacement::Fits) << exact.reason;
  const auto limit = backend.AllocationTotals().live_bytes + exact.peak.additional.bytes;
  backend.SetMemoryLimitBytes(limit);
  std::size_t      parameters = 0;
  const BoundScene bound(
      ws.Parameters(), plan, doc, nullptr, nullptr, nullptr, false,
      VulkanDrtSceneEncoding(doc) == SceneEncoding::AcesccAp1, [](const auto&) { return false; },
      &parameters);
  EXPECT_GT(parameters, 0u);
  EXPECT_EQ(backend.MallocCount(), 0u);
  const auto selected = SelectVulkanExport(ws, bound, plan, doc, request, input);
  ASSERT_EQ(selected.placement.mode, RenderAllocationMode::Independent);
  ASSERT_EQ(selected.placement.status, RenderPlacement::Fits) << selected.placement.reason;
  ASSERT_TRUE(selected.placement.actions.empty());
  if (film) {
    const auto& events = selected.trace.events;
    const auto  first  = std::ranges::find_if(
        events, [](const auto& e) { return e.stage == "FP1" && e.action == InputAction::Read; });
    ASSERT_NE(first, events.end());
    ASSERT_TRUE(first->range);
    const auto last = std::find_if(first, events.end(), [&](const auto& e) {
      return e.stage == "FP6" && e.action == InputAction::Read && e.range == first->range;
    });
    ASSERT_NE(last, events.end());
    EXPECT_TRUE(std::none_of(first, last, [&](const auto& e) {
      return e.range == first->range && e.action == InputAction::Release;
    }));
    const auto write = std::find_if(last, events.end(), [](const auto& e) {
      return e.stage == "FP6" && e.action == InputAction::Write && e.member;
    });
    ASSERT_NE(write, events.end());
    ASSERT_TRUE(write->range);
    EXPECT_NE(write->range, first->range);
    EXPECT_TRUE(std::any_of(first, last, [&](const auto& e) {
      return e.stage == "FP6" && e.action == InputAction::Acquire && e.range == write->range;
    }));
  }
  std::array<VulkanMemoryEvent, 512> changes;
  VulkanMemoryEvents                 events(changes);
  {
    vulkan::VulkanBlockRequest      budget("Export");
    FrameAllocations<VulkanBackend> frame;
    const auto id = device.Execute(plan, input, doc, false, TransientAllocationPolicy::ExactRelease,
                                   ResultPersistenceScope::AllCurrentResults, nullptr, nullptr,
                                   nullptr, nullptr, &request, &frame);
    ASSERT_TRUE(backend.ManagedAllocations());
    EXPECT_EQ(backend.KeptMemoryBytes(), 0u);
    EXPECT_EQ(backend.FrameSwapPeak(), 0u);
    EXPECT_EQ(backend.KeptMemoryReuseCount(), 0u);
    EXPECT_EQ(ws.SceneWork().CurrentBytes(), 0u);
    EXPECT_GT(backend.FreeCount(), 0u);
    const auto host = FramePresenter<VulkanBackend>::Download(device, id);
    ASSERT_TRUE(host && host->cpu_data_valid_);
    const auto& pixels = host->GetCPUData();
    ASSERT_EQ(pixels.type(), CV_32FC4);
    ASSERT_EQ(pixels.size(), cv::Size(kWidth, kHeight));
    EXPECT_TRUE(cv::checkRange(pixels, true, nullptr, -0.1, 1.1));
    cv::Mat alpha;
    cv::extractChannel(pixels, alpha, 3);
    EXPECT_EQ(cv::countNonZero(alpha != 1.0f), 0);
    EXPECT_TRUE(backend.ManagedAllocations());
    device.WaitIdle();
    ws.ReleaseSessionResources();
  }
  EXPECT_FALSE(backend.ManagedAllocations());
  EXPECT_EQ(backend.RetiredResourceCount(), 0u);
  EXPECT_EQ(backend.KeptMemoryBytes(), 0u);
  ASSERT_LE(events.Count(), changes.size());
  const auto  local   = vulkan::VulkanContext::Instance().RenderMemory().LocalHeap();
  std::size_t counted = 0;
  for (std::size_t i = 0; i < events.Count(); ++i) {
    const auto& change = changes[i];
    if (change.kind != VulkanMemoryEvent::Kind::Allocate) continue;
    ++counted;
    EXPECT_TRUE(change.dedicated) << i;
    EXPECT_EQ(change.heap, local) << i;
    EXPECT_LE(change.live, limit);
  }
  EXPECT_EQ(counted, backend.MallocCount());
  EXPECT_EQ(backend.PeakLiveBytes(), limit);
  EXPECT_EQ(backend.MallocCount(),
            backend.FreeCount() + backend.AllocationTotals().live_allocations);
  EXPECT_EQ(vulkan::VulkanContext::Instance().RenderMemory().InspectDeviceLocal().pending, 0u);
  if (film) ASSERT_NO_FATAL_FAILURE(CheckFilmAlpha(doc, plan, input));
  std::cout << "Serial film=" << film << " bound=" << limit << " peak=" << backend.PeakLiveBytes()
            << " allocations=" << backend.MallocCount() << " frees=" << backend.FreeCount()
            << " waits=" << backend.WaitCount() << '\n';
}

TEST_F(ExportStorage, IndependentPlacementWithoutMovesUsesIndependentBlocks) {
  ASSERT_NO_FATAL_FAILURE(CheckSerialExport(false));
}

TEST_F(ExportStorage, FilmRetainsSceneAlphaThroughFp6) {
  ASSERT_NO_FATAL_FAILURE(CheckSerialExport(true));
}
/// Presentation runs after PlanExecutor returns. A failed mapping must preserve the first
/// error, discard the unpublished output and restore the previous allocation mode.
TEST_F(ExportStorage, FailedPresentationRestoresTheModeAfterExecution) {
  struct FailedMapping final : IFrameSink {
    explicit FailedMapping(VulkanBackend& device) : backend(device) {}
    VulkanBackend& backend;
    bool           independent = false;
    void           EnsureSize(int, int) override {}
    auto           MapResourceForWrite(FrameMemoryDomain) -> FrameWriteMapping override {
      independent = backend.ManagedAllocations();
      throw std::runtime_error("Mapping failed after execution");
    }
    void UnmapResource() override {}
    void NotifyFrameReady(const FrameCompletionSubmission&) override { ADD_FAILURE(); }
    auto GetWidth() const -> int override { return kWidth; }
    auto GetHeight() const -> int override { return kHeight; }
  };
  auto doc = CreateDefaultPipelineDocument();
  gpu_dag_test::EnsureTestCameraProfile(doc);
  export_test::AddSerialExposures(doc, 8);
  export_test::SetOutputSharpen(doc);
  auto request           = ExportRequest();
  request.prepared_input = std::make_shared<PreparedRawInput>(RawInputLoader::FromDirectRgb(
      gpu_dag_test::MakeF32RgbaPlane(kWidth, kHeight), gpu_dag_test::FullSensor(kWidth, kHeight)));
  const auto snapshot = PipelineGraphSnapshot::Preview(doc.Freeze(), 1, PipelineLineageId::Next(),
                                                       transaction_chain_hash_t{});
  VulkanRenderer renderer(ExecutorRole::Batch);
  auto&          ws      = renderer.Device().Workspace();
  auto&          backend = ws.Device();
  FailedMapping  sink(backend);
  request.sink      = &sink;
  const auto& input = *request.prepared_input;
  const auto  plan  = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
  const auto  trace =
      DescribePreparedFrame(plan, doc, input, request, VulkanInputRequirements, false, true,
                            *DefaultLutResourceResolver(), {}, RenderAllocationMode::Independent);
  ASSERT_TRUE(trace.plan) << trace.reason;
  const auto full = PlanVulkanScene(*trace.plan, {});
  ASSERT_EQ(full.status, RenderPlacement::Fits);
  backend.SetMemoryLimitBytes(full.peak.additional.bytes);
  try {
    (void)renderer.Render(*snapshot, nullptr, request);
    FAIL() << "Expected the mapping failure";
  } catch (const std::runtime_error& e) {
    EXPECT_STREQ(e.what(), "Mapping failed after execution");
  }
  EXPECT_TRUE(sink.independent);
  EXPECT_FALSE(backend.ManagedAllocations());
  EXPECT_EQ(ws.Images().UnpublishedWriteCount(), 0u);
  EXPECT_EQ(backend.KeptMemoryBytes(), 0u);
  EXPECT_EQ(backend.RetiredResourceCount(), 0u);
  EXPECT_EQ(vulkan::VulkanContext::Instance().RenderMemory().InspectDeviceLocal().pending, 0u);
}

/// Cancel a batch with a submitted download. The same renderer must accept a new export.
TEST_F(ExportStorage, CancelledExportRestoresQueueReuseForTheNextJob) {
  auto& manager = vulkan::VulkanContext::Instance().RenderMemory();
  if (manager.InspectDeviceLocal().unified) GTEST_SKIP() << "No transfer on a shared heap";
  mixer_test::Branches b;
  for (auto name : {"left", "right"}) {
    auto& grade = b.Grade(name);
    grade.SetMix(0.5f);
    multi_grade_test::GradeAdjustment<ExposureModel>(b.doc, grade.Id(), type_ids::Exposure())
        .SetValue(0.25f);
  }
  b.Mixer("inner", {{"base", "grade.primary"}, {"child", "left"}});
  b.Mixer("outer", {{"one", "inner"}, {"two", "right"}}, LayerMode::Normal);
  b.Connect("outer", "drt");
  gpu_dag_test::EnsureTestCameraProfile(b.doc);
  auto request           = ExportRequest();
  request.prepared_input = std::make_shared<PreparedRawInput>(RawInputLoader::FromDirectRgb(
      gpu_dag_test::MakeF32RgbaPlane(257, 35), gpu_dag_test::FullSensor(257, 35)));
  const auto& input      = *request.prepared_input;
  const auto  plan       = GraphCompiler::Compile(b.doc, input.CompileSource(), request.geometry);
  const auto  trace =
      DescribePreparedFrame(plan, b.doc, input, request, VulkanInputRequirements, false, true,
                            *DefaultLutResourceResolver(), {}, RenderAllocationMode::Independent);
  ASSERT_TRUE(trace.plan) << trace.reason;
  const auto full = PlanVulkanScene(*trace.plan, {});
  ASSERT_EQ(full.status, RenderPlacement::Fits);
  const auto limit = full.peak.without_swap.bytes - 1;
  ASSERT_EQ(PlanVulkanScene(*trace.plan, limit).status, RenderPlacement::UsesSwap);
  const auto snapshot = PipelineGraphSnapshot::Preview(b.doc.Freeze(), 1, PipelineLineageId::Next(),
                                                       transaction_chain_hash_t{});
  VulkanRenderer renderer(ExecutorRole::Batch);
  auto&          device  = renderer.Device();
  auto&          ws      = device.Workspace();
  auto&          backend = ws.Device();
  backend.SetMemoryLimitBytes(1);
  try {
    (void)renderer.Render(*snapshot, nullptr, request);
    FAIL() << "Expected refusal before the parameter buffer";
  } catch (const std::runtime_error& e) {
    EXPECT_NE(std::string(e.what()).find("DeviceLimit"), std::string::npos) << e.what();
  }
  EXPECT_EQ(backend.MallocCount(), 0u);
  EXPECT_EQ(backend.SubmitCount(), 0u);
  EXPECT_FALSE(backend.ManagedAllocations());
  backend.SetMemoryLimitBytes(limit);
  bool interrupted         = false;
  request.cancel_requested = [&] {
    interrupted =
        manager.InspectDeviceLocal().held_swap && device.CommandContext().SubmittedBatchCount();
    if (interrupted) EXPECT_TRUE(backend.ManagedAllocations());
    return interrupted;
  };
  try {
    (void)renderer.Render(*snapshot, nullptr, request);
    FAIL() << "Expected cancellation during download";
  } catch (const std::runtime_error& e) {
    EXPECT_STREQ(e.what(), "Render cancelled during Vulkan transfer");
  }
  ASSERT_TRUE(interrupted);
  EXPECT_FALSE(backend.ManagedAllocations());
  EXPECT_FALSE(ws.IsRendering());
  EXPECT_EQ(ws.Images().UnpublishedWriteCount(), 0u);
  EXPECT_EQ(ws.Images().PublishedCount(), 0u);
  EXPECT_EQ(backend.RetiredResourceCount(), 0u);
  EXPECT_EQ(device.CommandContext().SubmittedBatchCount(), 0u);
  const auto after = manager.InspectDeviceLocal();
  EXPECT_EQ(after.held_swap, 0u);
  EXPECT_EQ(after.pending, 0u);
  EXPECT_EQ(after.pending_host, 0u);
  backend.SetMemoryLimitBytes(0);
  request.cancel_requested = {};
  const auto one           = renderer.Render(*snapshot, nullptr, request);
  ASSERT_TRUE(one && one->cpu_data_valid_);
  EXPECT_GT(backend.KeptMemoryBytes(), 0u);
  backend.ResetCounters();
  const auto two = renderer.Render(*snapshot, nullptr, request);
  ASSERT_TRUE(two && two->cpu_data_valid_);
  EXPECT_GT(backend.KeptMemoryReuseCount(), 0u);
  EXPECT_EQ(two->GetCPUData().size(), cv::Size(257, 35));
  EXPECT_TRUE(cv::checkRange(two->GetCPUData(), true, nullptr, -0.1, 1.1));
  EXPECT_EQ(cv::norm(one->GetCPUData(), two->GetCPUData(), cv::NORM_INF), 0);
}
}  // namespace
}  // namespace altraw
