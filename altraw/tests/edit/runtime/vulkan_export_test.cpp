//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

// The export of the Vulkan backend through PipelineExecutor (#1036, phase VK17): the host
// download, the Vulkan renderer, and the export split of plan section 4.2; and the memory that an
// export queue keeps (#1283, #1287).

#ifndef HAVE_VULKAN
#error "VulkanExportTest needs HAVE_VULKAN"
#endif

#include <gtest/gtest.h>
#include <libraw/libraw.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <opencv2/core.hpp>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef ALCEDO_ENABLE_BRUSH_MASK
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/runtime/brush_preview.hpp"
#endif
#include "../../ai_denoise/ai_denoise_test_support.hpp"
#include "../graph/grade_owned_mask_support.hpp"
#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/graph/develop_color_transform.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/pipeline_graph_commands.hpp"
#include "edit/graph/pipeline_graph_snapshot.hpp"
#include "edit/graph/repair_operation.hpp"
#include "edit/input/ai_denoise_model_session.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/pipeline/pipeline_accelerator.hpp"
#include "edit/pipeline/pipeline_executor.hpp"
#include "edit/runtime/executor_role.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/input_memory.hpp"
#include "edit/runtime/pipeline_apply_request.hpp"
#include "edit/runtime/render_memory_plan.hpp"
#include "edit/runtime/scene_memory.hpp"
#include "edit/runtime/vulkan/vulkan_drt_pass.hpp"
#include "edit/runtime/vulkan/vulkan_memory_events.hpp"
#include "edit/runtime/vulkan/vulkan_memory_transfer.hpp"
#include "edit/runtime/vulkan/vulkan_pass_encoder.hpp"
#include "edit/runtime/vulkan/vulkan_renderer.hpp"
#include "edit/runtime/vulkan/vulkan_submission_split.hpp"
#include "export_serial_recipe.hpp"
#include "image/image_buffer.hpp"
#include "image/metadata_extractor.hpp"
#include "mixer_test_support.hpp"
#include "multi_grade_runtime_test_support.hpp"
#include "vulkan/vulkan_context.hpp"
#include "vulkan_pass_test_support.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace altraw {
namespace {

auto ReadBytes(const std::filesystem::path& path) -> std::vector<std::uint8_t> {
  std::ifstream stream(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

/// The encoded RAW and a Default document with the camera profile of the file.
struct ExportInput {
  std::shared_ptr<ImageBuffer>      encoded;
  std::shared_ptr<PipelineDocument> document;
};

auto LoadExportInput(const std::filesystem::path& relative) -> ExportInput {
  const auto path = std::filesystem::path(TEST_IMG_PATH) / relative;
  if (!std::filesystem::exists(path)) {
    throw std::runtime_error("missing test RAW " + path.string());
  }
  auto bytes = ReadBytes(path);
  auto raw   = std::make_unique<LibRaw>();
  if (raw->open_buffer(bytes.data(), bytes.size()) != LIBRAW_SUCCESS) {
    throw std::runtime_error("LibRaw cannot open " + path.string());
  }
  RawRuntimeColorContext imported;
  MetadataExtractor::PopulateRuntimeContextFromOpenLibRaw(*raw, imported);
  auto document = std::make_shared<PipelineDocument>(CreateDefaultPipelineDocument());
  BindImportedCameraProfile(*document, imported);
  return {std::make_shared<ImageBuffer>(std::move(bytes)), std::move(document)};
}

/// Exposure, Contrast, Shadows, Highlights, and Saturation: the point, curve, and local tone
/// stages of the Color Grade.
void ApplyEdits(PipelineDocument& document) {
  auto* grade = document.PrimaryGrade();
  ASSERT_NE(grade, nullptr);
  const auto set = [&](const OperatorTypeId& type, const char* key, double value) {
    auto* adjustment = grade->FindAdjustmentByType(type);
    ASSERT_NE(adjustment, nullptr) << key;
    adjustment->LoadJson({{key, value}});
  };
  set(type_ids::Exposure(), "exposure_ev", 0.4);
  set(type_ids::Contrast(), "contrast", 20.0);
  set(type_ids::Shadows(), "shadows", 40.0);
  set(type_ids::Highlights(), "highlights", -30.0);
  set(type_ids::Saturation(), "saturation", 15.0);
}

void SetDemosaicMethod(PipelineDocument& document, const char* method) {
  auto payload            = document.Develop()->Params().Params();
  payload.demosaic_method = method;
  document.Develop()->Params().ReplaceParams(std::move(payload));
}

auto MakeExportRequest() -> PipelineApplyRequest {
  PipelineApplyRequest request;
  request.role                         = ExecutorRole::Batch;
  request.decode_res                   = DecodeRes::FULL;
  request.geometry.resolution.max_edge = 0;
  request.geometry.resolution.quality  = RenderQuality::Export;
  request.require_host_output          = true;
  return request;
}

auto Render(PipelineExecutor& executor, const ExportInput& input,
            const PipelineApplyRequest& request) -> cv::Mat {
  std::unique_lock lock(executor.GetRenderLock());
  const auto       snapshot = PipelineGraphSnapshot::Preview(
      input.document->Freeze(), 1, PipelineLineageId::Next(), transaction_chain_hash_t{});
  const auto result = executor.ApplyImage(*snapshot, input.encoded, request);
  if (!result.pixels || !result.pixels->cpu_data_valid_) {
    throw std::runtime_error("the render has no host pixels");
  }
  return result.pixels->GetCPUData().clone();
}

/// The largest absolute difference of two RGBA float images of the same size; infinity for NaN.
auto LargestDifference(const cv::Mat& a, const cv::Mat& b) -> double {
  double largest = 0.0;
  for (int y = 0; y < a.rows; ++y) {
    const auto* row_a = a.ptr<cv::Vec4f>(y);
    const auto* row_b = b.ptr<cv::Vec4f>(y);
    for (int x = 0; x < a.cols; ++x) {
      for (int c = 0; c < 4; ++c) {
        const double d =
            std::abs(static_cast<double>(row_a[x][c]) - static_cast<double>(row_b[x][c]));
        if (std::isnan(d)) {
          return INFINITY;
        }
        largest = std::max(largest, d);
      }
    }
  }
  return largest;
}

using EventKind = VulkanMemoryEvent::Kind;

struct Change {
  std::size_t event, range;
  EventKind   kind;
};

/// Resolve transfer and release actions before the event which consumes their result.
auto ExpectedChanges(const InputMemoryPlan& t, const RenderMemoryPlan& p) -> std::vector<Change> {
  std::vector<Change> changes;
  std::vector<bool>   resident(t.ranges.size());
  auto                change = [&](std::size_t index, std::size_t id, bool acquire) {
    const auto& r = t.ranges[id];
    if (r.allocation.storage == InputStorage::Upload ||
        r.allocation.storage == InputStorage::Download ||
        r.allocation.storage == InputStorage::Host || resident[r.backing] == acquire)
      return;
    resident[r.backing] = acquire;
    changes.push_back({index, id, acquire ? EventKind::Allocate : EventKind::Release});
  };
  std::size_t cursor = 0;
  for (std::size_t i = 0; i < t.events.size(); ++i) {
    while (cursor < p.actions.size() && p.actions[cursor].before == i) {
      const auto& a = p.actions[cursor++];
      change(i, a.range, a.move == RenderMove::Restore || a.move == RenderMove::Reacquire);
    }
    const auto& e = t.events[i];
    if (!e.range) continue;
    if (e.action == InputAction::Acquire || e.action == InputAction::Reuse)
      change(i, *e.range, true);
    if (e.action == InputAction::Release) change(i, *e.range, false);
  }
  return changes;
}

/// The destruction order within a completed batch is immaterial. Match each actual change
/// once, without crossing the next change of direction, and check the live count at each step.
void Reconcile(const InputMemoryPlan& t, const RenderMemoryPlan& p,
               std::span<const VulkanMemoryEvent> events) {
  auto          changes = ExpectedChanges(t, p);
  std::uint64_t held = 0, staging = 0, peak = 0, out = 0, in = 0;
  std::size_t   cursor = 0;
  for (const auto& e : events) {
    if (e.kind == EventKind::Stage || e.kind == EventKind::FreeStage) {
      if (e.kind == EventKind::Stage)
        staging += e.bytes;
      else {
        ASSERT_GE(staging, e.bytes);
        staging -= e.bytes;
      }
      peak = std::max(peak, staging);
      ASSERT_LE(peak, p.peak.staging.bytes);
      continue;
    }
    if (e.kind == EventKind::Download || e.kind == EventKind::Restore) {
      (e.kind == EventKind::Download ? out : in) += e.bytes;
    } else {
      ASSERT_LT(cursor, changes.size()) << "Unexpected change " << int(e.kind) << " " << e.bytes;
      const auto& expected = changes[cursor];
      auto        j        = cursor;
      while (j < changes.size() && changes[j].kind == e.kind &&
             t.ranges[changes[j].range].capacity != e.bytes)
        ++j;
      if (j == changes.size() || changes[j].kind != e.kind) {
        for (const auto& c : changes)
          std::cout << c.event << ' ' << t.events[c.event].stage << ' ' << t.ranges[c.range].owner
                    << ' ' << int(c.kind) << ' ' << t.ranges[c.range].capacity << '\n';
        for (const auto& a : events)
          std::cout << "actual " << int(a.kind) << ' ' << a.bytes << ' ' << a.live << '\n';
        FAIL() << "Change " << cursor << " near " << expected.event << " "
               << t.events[expected.event].stage << " / " << t.ranges[expected.range].owner
               << " expected " << t.ranges[expected.range].capacity << " actual " << e.bytes;
      }
      std::swap(changes[cursor], changes[j]);
      const auto bytes = t.ranges[changes[cursor++].range].capacity;
      if (e.kind == EventKind::Allocate)
        held += bytes;
      else {
        ASSERT_GE(held, bytes);
        held -= bytes;
      }
    }
    ASSERT_EQ(e.live, held) << "change " << cursor;
    ASSERT_LE(held, p.peak.planned.bytes);
  }
  ASSERT_EQ(cursor, changes.size()) << "Missed change at " << changes[cursor].event;
  EXPECT_EQ(out, p.peak.bytes_out);
  EXPECT_EQ(in, p.peak.bytes_in);
  std::cout << "managed changes=" << cursor << " staging=" << peak << " out/in=" << out << '/' << in
            << '\n';
}

/// Keep the queue's physical allocations through the second export. Every allocation on
/// the warm path must fit the growth predicted from the compatible blocks still held.
void MeasureKeptQueue() {
  auto doc = mixer_test::Pair(LayerMode::Normal);
  gpu_dag_test::EnsureTestCameraProfile(doc);
  const auto input   = RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(257, 129),
                                                     gpu_dag_test::FullSensor(257, 129));
  auto       request = MakeExportRequest();
  const auto plan    = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
  const auto trace   = DescribePreparedFrame(plan, doc, input, request, VulkanInputRequirements,
                                             false, true, *DefaultLutResourceResolver(), {});
  ASSERT_TRUE(trace.plan) << trace.reason;
  std::array<VulkanMemoryEvent, 256> events;
  VulkanMemoryEvents                 record(events);
  std::uint64_t                      held = 0, peak = 0;
  std::size_t                        cursor = 0;
  const auto                         check  = [&](std::uint64_t limit) {
    ASSERT_LE(record.Count(), events.size());
    for (; cursor < record.Count(); ++cursor) {
      const auto& e = events[cursor];
      if (e.kind == EventKind::Stage || e.kind == EventKind::FreeStage) continue;
      if (e.kind == EventKind::Allocate)
        held += e.bytes;
      else {
        ASSERT_EQ(e.kind, EventKind::Release);
        ASSERT_GE(held, e.bytes);
        held -= e.bytes;
      }
      ASSERT_EQ(held, e.live) << "queue change " << cursor;
      ASSERT_LE(held, limit) << "queue change " << cursor << " bytes " << e.bytes;
      peak = std::max(peak, held);
    }
  };
  {
    VulkanRenderDevice device;
    auto&              ws      = device.Workspace();
    auto&              backend = ws.Device();
    device.CommandContext().SetExportSplit(true);
    for (int frame = 0; frame < 2; ++frame) {
      backend.SetKeepFreedMemory(true);
      backend.ResetCounters();
      backend.ResetPeakBytes();
      const auto p = PlanVulkanScene(*trace.plan, {}, &backend);
      ASSERT_EQ(p.status, RenderPlacement::Fits) << p.reason;
      const auto limit = held + p.peak.additional.bytes;
      peak             = held;
      const auto id    = device.Execute(
          plan, input, doc, false, TransientAllocationPolicy::ExactRelease,
          ResultPersistenceScope::AllCurrentResults, nullptr, nullptr, nullptr, nullptr, &request);
      device.WaitIdle();
      const auto pixels = vulkan_pass_test::DownloadImage(device, id);
      vulkan_pass_test::ExpectFiniteImage("Kept export", pixels, 257, 129);
      vulkan_pass_test::ExpectInRange("Kept export", pixels, -0.1f, 1.1f);
      ws.ReleaseSessionResources();
      ASSERT_NO_FATAL_FAILURE(check(limit));
      EXPECT_EQ(peak, backend.PeakLiveBytes());
      EXPECT_EQ(held, backend.AllocationTotals().live_bytes);
      std::cout << "Queue frame=" << frame << " bound=" << limit << " peak=" << peak
                << " allocations=" << backend.MallocCount()
                << " reuse=" << backend.KeptMemoryReuseCount() << " waits=" << backend.WaitCount()
                << '\n';
      if (frame) {
        EXPECT_GT(backend.KeptMemoryReuseCount(), 0u);
        EXPECT_EQ(backend.MallocCount(), 0u);
      }
    }
    backend.ReleaseKeptMemory();
    EXPECT_EQ(backend.KeptMemoryBytes(), 0u);
  }
  ASSERT_NO_FATAL_FAILURE(check(held));
  EXPECT_EQ(held, 0u);
}

struct Output {
  std::vector<float> display, coverage;
};

/// Run the real queue with a nested masked Mixer. Keep the cold and transferred executions
/// independent so no lease, LUT upload or cached result can hide a missing operation.
void MeasureExport(bool film, bool tight, Output& result) {
  using namespace vulkan_pass_test;
  constexpr unsigned   w = 769, h = 385;
  mixer_test::Branches b;
  for (auto name : {"left", "right"}) {
    auto& grade = b.Grade(name);
    grade.SetMix(0.5f);
    multi_grade_test::GradeAdjustment<ExposureModel>(b.doc, grade.Id(), type_ids::Exposure())
        .SetValue(name[0] == 'l' ? 0.75f : -0.25f);
    if (name[0] == 'l')
      grade_mask_test::AddMask(grade, grade_mask_test::MakeRadialMask(MaskId{"leaf"}));
  }
  b.Mixer("inner", {{"base", "grade.primary"}, {"child", "left"}});
  b.Mixer("outer", {{"one", "inner"}, {"two", "right"}}, LayerMode::Normal);
  b.Connect("outer", "drt");
  if (film) {
    DrtParameterUpdate update;
    update.method              = DrtMethod::FilmPrint;
    update.film_negative       = "kodak_5207";
    update.film_print_material = "kodak_2383";
    update.film_scene_light    = "reference";
    b.doc.Drt()->Params().ApplyUpdate(update);
  }
  gpu_dag_test::EnsureTestCameraProfile(b.doc);
  const auto input            = RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(w, h),
                                                              gpu_dag_test::FullSensor(w, h));
  auto       request          = MakeExportRequest();
  request.mask_coverage_probe = MaskCoverageProbe{NodeId{"left"}, MaskId{"leaf"}};
  MaskCoverageProbeRecord<VulkanBackend> probe{*request.mask_coverage_probe};
  auto plan = GraphCompiler::Compile(b.doc, input.CompileSource(), request.geometry);
  GraphCompiler::BindFrameGeometry(plan, b.doc, request.geometry, {.probe = &probe.probe});
  VulkanRenderDevice device;
  auto&              ws      = device.Workspace();
  auto&              backend = ws.Device();
  auto&              manager = vulkan::VulkanContext::Instance().RenderMemory();
  const auto         before  = manager.InspectDeviceLocal();
  device.CommandContext().SetExportSplit(true);
  using Clock      = std::chrono::steady_clock;
  const auto start = Clock::now();
  const auto description =
      DescribePreparedFrame(plan, b.doc, input, request, VulkanInputRequirements, false, false,
                            *DefaultLutResourceResolver(), {});
  ASSERT_TRUE(description.plan) << description.reason;
  const auto& t         = *description.plan;
  const auto  described = Clock::now();
  if (tight) {
    const auto full = PlanVulkanScene(t, {});
    ASSERT_EQ(full.status, RenderPlacement::Fits) << full.reason;
    backend.SetMemoryLimitBytes(full.peak.without_swap.bytes - 1);
  }
  const auto planning = Clock::now();
  const auto p        = PlanVulkanScene(t, backend.GrowthLimit());
  const auto estimate =
      std::chrono::duration<double, std::milli>(described - start + (Clock::now() - planning))
          .count();
  if (tight && before.unified) {
    EXPECT_EQ(p.status, RenderPlacement::DeviceLimit);
    EXPECT_TRUE(p.actions.empty());
    try {
      (void)device.Execute(plan, input, b.doc, false, TransientAllocationPolicy::ExactRelease,
                           ResultPersistenceScope::AllCurrentResults, &probe, nullptr, nullptr,
                           nullptr, &request);
      FAIL() << "Shared memory cannot make room for a copy";
    } catch (const std::runtime_error& error) {
      EXPECT_NE(std::string(error.what()).find("DeviceLimit"), std::string::npos) << error.what();
    }
    EXPECT_EQ(backend.SubmitCount(), 0u);
    EXPECT_EQ(manager.InspectDeviceLocal().held_swap, 0u);
    return;
  }
  ASSERT_EQ(p.status, tight ? RenderPlacement::UsesSwap : RenderPlacement::Fits)
      << p.reason << " at " << p.stage << " " << p.owner;
  std::uint64_t swap = 0, ram = before.held_host;
  request.cancel_requested = [&] {
    const auto usage = manager.InspectDeviceLocal();
    swap             = std::max(swap, usage.held_swap);
    ram              = std::max(ram, usage.held_host);
    return false;
  };
  std::array<VulkanMemoryEvent, 512> events;
  VulkanMemoryEvents                 record(events);
  const auto                         begin = Clock::now();
  const auto id = device.Execute(plan, input, b.doc, false, TransientAllocationPolicy::ExactRelease,
                                 ResultPersistenceScope::AllCurrentResults, &probe, nullptr,
                                 nullptr, nullptr, &request);
  device.WaitIdle();
  result.display     = DownloadImage(device, id);
  const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
  ASSERT_LE(record.Count(), events.size());
  const auto after = manager.InspectDeviceLocal();
  std::cout << "Film=" << film << " tight=" << tight << " estimate_ms=" << estimate
            << " render_ms=" << elapsed << " waits=" << backend.WaitCount()
            << " planned/actual=" << p.peak.planned.bytes << '/' << backend.PeakLiveBytes()
            << " RAM bound=" << p.peak.host.bytes << " sampled RAM=" << ram - before.held_host
            << " swap=" << swap << " usage=" << before.heap.usage.value() << '/'
            << after.heap.usage.value() << " budget=" << before.heap.budget.value()
            << " headroom=" << before.headroom.value() << " at "
            << t.events[p.peak.planned.event].stage << '\n';
  std::cout << "Peak contributors";
  std::uint64_t total = 0;
  for (auto index : p.peak_ranges) {
    const auto& range = t.ranges.at(index);
    std::cout << " [" << range.owner << ' ' << range.capacity << ']';
    total += range.capacity;
  }
  std::cout << '\n';
  ASSERT_EQ(total, p.peak.planned.bytes);
  ASSERT_NO_FATAL_FAILURE(Reconcile(t, p, std::span(events).first(record.Count())));
  EXPECT_EQ(backend.PeakLiveBytes(), p.peak.planned.bytes);
  EXPECT_EQ(swap, p.peak.swap.bytes);
  EXPECT_EQ(after.held_swap, 0u);
  EXPECT_EQ(ws.SceneWork().CurrentBytes(), 0u);
  EXPECT_EQ(backend.RetiredResourceCount(), 0u);
  ASSERT_NE(probe.target, nullptr);
  result.coverage.resize(w * h * 4);
  backend.DownloadTexture2D(probe.target->texture,
                            std::as_writable_bytes(std::span(result.coverage)),
                            device.CommandContext());
  ExpectFiniteImage("Coverage", result.coverage, w, h);
  ExpectInRange("Coverage", result.coverage, 0, 1);
  ExpectFiniteImage("Display", result.display, w, h);
  ExpectInRange("Display", result.display, -0.1f, 1.1f);
  ASSERT_EQ(result.display.size(), w * h * 4u);
  float low = 1, high = 0;
  for (std::size_t i = 0; i < result.display.size(); i += 4) {
    ASSERT_FLOAT_EQ(result.display[i + 3], 1.f);
    low  = std::min(low, result.coverage[i]);
    high = std::max(high, result.coverage[i]);
  }
  EXPECT_GT(high - low, 0.1f);
}

class VulkanExportTest : public vulkan_workspace_test::VulkanWorkspaceFixture {};

#ifdef ALCEDO_ENABLE_BRUSH_MASK
TEST_F(VulkanExportTest, UnreleasedBrushChangesTheRawPhotoWithoutTintAndCancelRestoresIt) {
  auto input = LoadExportInput("raw/street/_DSC0155.NEF");
  ApplyEdits(*input.document);
  PipelineExecutor     executor(ExecutorRole::Interactive);
  PipelineApplyRequest request;
  request.role                         = ExecutorRole::Interactive;
  request.decode_res                   = DecodeRes::FULL;
  request.geometry.resolution.max_edge = 1024;
  request.geometry.resolution.quality  = RenderQuality::Preview;
  request.require_host_output          = true;
  const auto photo                     = PipelineGraphSnapshot::Preview(
      input.document->Freeze(), 1, PipelineLineageId::Next(), transaction_chain_hash_t{});
  const auto initial = executor.ApplyImage(*photo, input.encoded, request);
  const auto extent  = initial.geometry.full_reference_extent;
  ASSERT_FALSE(extent.Empty());
  const auto original = initial.pixels->GetCPUData().clone();
  ASSERT_EQ(original.type(), CV_32FC4);
  ASSERT_TRUE(cv::checkRange(original));
  auto render = [&](const std::shared_ptr<const BrushPreview>& preview) {
    auto frame = photo;
    executor.PrepareBrushPreview(preview, frame);
    auto output = executor.ApplyImage(*frame, input.encoded, request);
    auto pixels = output.pixels->GetCPUData().clone();
    EXPECT_EQ(pixels.size(), original.size());
    EXPECT_EQ(pixels.type(), CV_32FC4);
    EXPECT_TRUE(cv::checkRange(pixels));
    return pixels;
  };
  const float x = extent.width / 2.f, y = extent.height / 2.f;
  const float radius = std::min(x, y) / 2;
  auto        dabs   = std::make_shared<BrushPreviewDabs>();
  dabs->mode         = BrushStrokeMode::Paint;
  dabs->samples.push_back({x, y, radius, 1, 1});
  const auto grade = input.document->PrimaryGrade()->Id();
  auto       show  = [&](std::shared_ptr<const BrushPreviewDabs> span) {
    return render(std::make_shared<BrushPreview>(
        BrushPreview{photo, grade, std::nullopt, extent, {}, std::move(span)}));
  };
  const auto pass = [&](float strength, bool start,
                        std::shared_ptr<const BrushPreviewDabs> previous = {}) {
    return std::make_shared<BrushPreviewDabs>(
        std::move(previous), BrushStrokeMode::Paint,
        std::vector<BrushCanonicalSample>{{x, y, radius, strength, 1}}, start);
  };
  const auto first    = pass(.3f, true);
  const auto retraced = pass(.3f, false, first);
  const auto lifted   = pass(.3f, true, retraced);
  const auto once     = show(first);
  EXPECT_LT(LargestDifference(once, show(retraced)), 1e-5);
  const auto twice = show(lifted);
  EXPECT_GT(LargestDifference(once, twice), .001);
  EXPECT_LT(LargestDifference(twice, show(pass(.51f, true))), 1e-5);
  // A frame that skipped the first two requests must reproduce the same strokes.
  EXPECT_LT(LargestDifference(twice, show(lifted)), 1e-5);
  EXPECT_LT(LargestDifference(original, render(nullptr)), 1e-5);
  const auto painted = show(dabs);
  EXPECT_GT(LargestDifference(painted, original), 0.001);
  auto erase      = std::make_shared<BrushPreviewDabs>();
  erase->previous = dabs;
  erase->starts_stroke = true;
  erase->mode     = BrushStrokeMode::Erase;
  erase->samples.push_back({x, y, radius / 2, 1, 1});
  const auto erased = show(erase);
  EXPECT_GT(LargestDifference(painted, erased), 0.001);
  EXPECT_LT(LargestDifference(erased, show(erase)), 1e-5);
  EXPECT_LT(LargestDifference(original, render(nullptr)), 1e-5);
  EXPECT_EQ(photo->Document().PrimaryGrade()->MaskCount(), 0u);
}
#endif

/// Use camera margins and native Vulkan heap readings. DenoisedLayout describes the prepared
/// plane only. This inspection does not run inference or allocate full-size device images.
TEST_F(VulkanExportTest, LargeCameraExportReportsTheBoundPeakOrTheLiveLimit) {
  const auto path = "raw/camera/fuji/gfx100s/DSCF0224.RAF";
  if (!std::filesystem::exists(std::filesystem::path(TEST_IMG_PATH) / path))
    GTEST_SKIP() << "Missing GFX 100S sample";
  auto  photo = LoadExportInput(path);
  auto& doc   = *photo.document;
  SetDemosaicMethod(doc, "lmmse");
  export_test::AddSerialExposures(doc, 8);
  export_test::SetOutputSharpen(doc);
  const auto raw = RawInputLoader::LoadEncoded(std::as_bytes(std::span(photo.encoded->GetBuffer())),
                                               DecodeRes::FULL);
  const auto denoised = RawInputLoader::DenoisedLayout(raw);
  const auto request  = MakeExportRequest();
  for (const auto* input : {&raw, &denoised}) {
    if (input == &denoised)
      doc.Develop()->Params().ApplyAiDenoiseUpdate(DevelopAiDenoise{std::string(64, 'c')});
    VulkanRenderDevice device;
    auto&              ws = device.Workspace();
    ws.Device().SetKeepFreedMemory(true);
    const auto       plan = GraphCompiler::Compile(doc, input->CompileSource(), request.geometry);
    const BoundScene bound(ws.Parameters(), plan, doc, nullptr, nullptr, nullptr, false,
                           VulkanDrtSceneEncoding(doc) == SceneEncoding::AcesccAp1,
                           [](const auto&) { return false; });
    const auto       selected = SelectVulkanExport(ws, bound, plan, doc, request, *input);
    const auto&      p        = selected.placement;
    const auto&      trace    = selected.trace;
    EXPECT_EQ(p.mode, trace.mode);
    EXPECT_EQ(trace.output, plan.output_geometry.render_extent);
    EXPECT_GE(trace.output.width * trace.output.height, 100000000u);
    EXPECT_TRUE(p.actions.empty());
    const auto peak = trace.events.at(trace.device_peak).held.device;
    if (p.status == RenderPlacement::Fits) {
      EXPECT_EQ(p.peak.planned.bytes, peak);
      EXPECT_EQ(p.evidence, PlacementEvidence::Replayed);
    } else {
      EXPECT_TRUE(p.status == RenderPlacement::DeviceLimit ||
                  p.status == RenderPlacement::HostLimit)
          << p.reason;
      EXPECT_GT(p.deficit, 0u);
      EXPECT_FALSE(p.owner.empty());
    }
    std::cout << "GFX " << (input == &raw ? "LMMSE" : "denoised layout") << " "
              << trace.output.width << "x" << trace.output.height
              << " independent=" << (p.mode == RenderAllocationMode::Independent)
              << " peak=" << peak << " deficit=" << p.deficit << " " << p.stage << " " << p.reason
              << '\n';
    EXPECT_EQ(ws.Device().SubmitCount(), 0u);
  }
}

TEST_F(VulkanExportTest, ManagedPeakStaysWithinTheEstimate) {
  ASSERT_NO_FATAL_FAILURE(MeasureKeptQueue());
  Output cold, moved;
  ASSERT_NO_FATAL_FAILURE(MeasureExport(false, false, cold));
  ASSERT_NO_FATAL_FAILURE(MeasureExport(false, true, moved));
  if (!vulkan::VulkanContext::Instance().RenderMemory().InspectDeviceLocal().unified)
    EXPECT_EQ(moved.display, cold.display);
}

TEST_F(VulkanExportTest, TransferredRenderPreservesMixerAndFilmInvariants) {
  Output cold, moved;
  ASSERT_NO_FATAL_FAILURE(MeasureExport(true, false, cold));
  ASSERT_NO_FATAL_FAILURE(MeasureExport(true, true, moved));
  if (vulkan::VulkanContext::Instance().RenderMemory().InspectDeviceLocal().unified) return;
  ASSERT_EQ(moved.display.size(), cold.display.size());
  EXPECT_EQ(moved.coverage, cold.coverage);
  for (std::size_t i = 0; i < cold.display.size(); ++i)
    ASSERT_NEAR(moved.display[i], cold.display[i], 1.e-5f) << i;
}

TEST_F(VulkanExportTest, CropOutsideSourceSurvivesFullExport) {
  auto             input = LoadExportInput("raw/street/_DSC0155.NEF");
  PipelineExecutor executor(ExecutorRole::Batch);
  executor.SetAcceleratorBackendPreference(AcceleratorBackendPreference::Vulkan);
  const auto request = MakeExportRequest();
  input.document->Geometry().SetCropRect({0.25f, 0.25f, 0.5f, 0.5f});
  const auto original = Render(executor, input, request);
  ASSERT_EQ(original.type(), CV_32FC4);
  ASSERT_TRUE(cv::checkRange(original));
  ASSERT_GT(original.cols, 2900);
  ASSERT_GT(original.rows, 1900);
  // Each disc straddles one side of the central half. All four sources lie outside it.
  const auto x = static_cast<float>(original.cols), y = static_cast<float>(original.rows);
  const RepairOperation left{"l", {{x / 2, y}}, 16, {x / 4, y}, RepairMode::Heal, true};
  const RepairOperation right{"r", {{1.5f * x, y}}, 16, {1.75f * x, y}, RepairMode::Heal, true};
  const RepairOperation top{"t", {{x, y / 2}}, 16, {x, y / 4}, RepairMode::Heal, true};
  const RepairOperation bottom{"b", {{x, 1.5f * y}}, 16, {x, 1.75f * y}, RepairMode::Heal, true};
  input.document->SetRepairs(std::array{&left, &right, &top, &bottom});
  const auto repaired = Render(executor, input, request);
  ASSERT_EQ(repaired.size(), original.size());
  ASSERT_EQ(repaired.type(), CV_32FC4);
  ASSERT_TRUE(cv::checkRange(repaired, true, nullptr, -0.1, 1.1));
  const int w = original.cols, h = original.rows;
  for (cv::Rect edge : {cv::Rect(0, h / 2 - 20, 20, 40), cv::Rect(w - 20, h / 2 - 20, 20, 40),
                        cv::Rect(w / 2 - 20, 0, 40, 20), cv::Rect(w / 2 - 20, h - 20, 40, 20)})
    EXPECT_GT(LargestDifference(original(edge), repaired(edge)), 1e-4) << edge;
  const cv::Rect inside(24, 24, w - 48, h - 48);
  EXPECT_LT(LargestDifference(original(inside), repaired(inside)), 2e-5);
}

TEST_F(VulkanExportTest, BayerExportWithoutASavedMethodUsesLmmse) {
  // #1282: the export resolves the Bayer default of the Vulkan backend, as the editor does.
  auto defaulted = LoadExportInput("raw/street/_DSC0155.NEF");
  ASSERT_EQ(defaulted.document->Develop()->Params().Params().demosaic_method, "default");
  auto lmmse = LoadExportInput("raw/street/_DSC0155.NEF");
  SetDemosaicMethod(*lmmse.document, "lmmse");

  PipelineExecutor vulkan(ExecutorRole::Batch);
  vulkan.SetAcceleratorBackendPreference(AcceleratorBackendPreference::Vulkan);
  const cv::Mat defaulted_pixels = Render(vulkan, defaulted, MakeExportRequest());
  const cv::Mat lmmse_pixels     = Render(vulkan, lmmse, MakeExportRequest());
  ASSERT_EQ(defaulted_pixels.size(), lmmse_pixels.size());
  EXPECT_EQ(LargestDifference(lmmse_pixels, defaulted_pixels), 0.0);
}

// Plan section 4.2 (VX3): no export submission above 8 ms of measured GPU time, the first export
// of the size included (its work of no known time runs one unit first). On Iris Xe (vendor
// 0x8086) the cost of a row of the highlight reconstruction kernels grows up to 2.7 times along
// the image inside one submission (phase VK17 record), so the limit there is twice the budget;
// the test prints the measured values of each device.
TEST_F(VulkanExportTest, FullResolutionExportStaysInTheSubmissionBudget) {
  const auto input = LoadExportInput("raw/camera/nikon/z8/DSC_2230.NEF");
  ApplyEdits(*input.document);
  ASSERT_FALSE(HasFatalFailure());
  const bool       intel    = vulkan::VulkanContext::Instance().Capabilities().vendor_id == 0x8086;
  const double     limit_ms = (intel ? 2.0 : 1.0) * VulkanSubmissionSplit::kBudgetNs * 1.0e-6;
  PipelineExecutor executor(ExecutorRole::Batch);
  executor.SetAcceleratorBackendPreference(AcceleratorBackendPreference::Vulkan);
  for (int run = 0; run < 3; ++run) {
    const cv::Mat pixels      = Render(executor, input, MakeExportRequest());
    auto&         context     = executor.DebugVulkanBatchRenderer()->Device().CommandContext();
    const auto    submissions = context.SplitSubmissionMilliseconds();
    ASSERT_FALSE(submissions.empty());
    const auto largest = std::max_element(submissions.begin(), submissions.end());
    double     total   = 0.0;
    for (const double ms : submissions) {
      total += ms;
    }
    std::printf("[split] run %d %dx%d: %zu submissions, largest %.3f ms (#%zu), sum %.1f ms\n", run,
                pixels.cols, pixels.rows, submissions.size(), *largest,
                static_cast<std::size_t>(largest - submissions.begin()), total);
    for (std::size_t i = 0; i < submissions.size(); ++i) {
      EXPECT_LE(submissions[i], limit_ms) << "run " << run << " submission " << i;
    }
  }
}

// A thumbnail (batch, preview quality) and a preview have no split: their work goes to the queue
// without timestamps and without a wait between submissions.
TEST_F(VulkanExportTest, ThumbnailRenderIsNotSplit) {
  const auto       input   = LoadExportInput("raw/street/_DSC0155.NEF");
  auto             request = MakeExportRequest();
  PipelineExecutor executor(ExecutorRole::Batch);
  executor.SetAcceleratorBackendPreference(AcceleratorBackendPreference::Vulkan);
  (void)Render(executor, input, request);
  auto& context = executor.DebugVulkanBatchRenderer()->Device().CommandContext();
  EXPECT_TRUE(context.ExportSplitEnabled());

  request.geometry.resolution.max_edge = 512;
  request.geometry.resolution.quality  = RenderQuality::Preview;
  const cv::Mat thumbnail              = Render(executor, input, request);
  EXPECT_EQ(std::max(thumbnail.cols, thumbnail.rows), 512);
  EXPECT_FALSE(context.ExportSplitEnabled());
  // Turning the split on cleared the times; a render without it adds none.
  const auto before = context.SplitSubmissionMilliseconds().size();
  (void)Render(executor, input, request);
  EXPECT_EQ(context.SplitSubmissionMilliseconds().size(), before);
}

// #1283: an export keeps the device memory it gives back, the next export of the same size takes
// it instead of new memory, and the release of the binding at the end of the queue gives it back.
// A render of another quality gives it back at its start.
TEST_F(VulkanExportTest, QueueReusesCompatibleBlocksAndReturnsThemAtEnd) {
  const auto       input = LoadExportInput("raw/street/_DSC0155.NEF");
  PipelineExecutor executor(ExecutorRole::Batch);
  executor.SetAcceleratorBackendPreference(AcceleratorBackendPreference::Vulkan);
  const cv::Mat first   = Render(executor, input, MakeExportRequest());
  auto&         backend = executor.DebugVulkanBatchRenderer()->Device().Workspace().Device();
  EXPECT_TRUE(backend.KeepsFreedMemory());
  auto&      manager  = vulkan::VulkanContext::Instance().RenderMemory();
  const auto retained = manager.InspectDeviceLocal();
  EXPECT_EQ(retained.pending, 0u);
  EXPECT_GT(retained.committed, 0u);
  const auto kept = backend.KeptMemoryBytes();
  EXPECT_GT(kept, std::size_t{0});

  // The first export allocated its memory (the device was created for it).
  const auto first_allocations = backend.MallocCount();
  backend.ResetCounters();
  const cv::Mat second = Render(executor, input, MakeExportRequest());
  std::printf(
      "[keep] kept %zu bytes; first export %llu allocations; second export %llu "
      "allocations, %llu reuses\n",
      kept, static_cast<unsigned long long>(first_allocations),
      static_cast<unsigned long long>(backend.MallocCount()),
      static_cast<unsigned long long>(backend.KeptMemoryReuseCount()));
  EXPECT_GT(backend.KeptMemoryReuseCount(), 0U);
  EXPECT_LT(backend.MallocCount() * 4, first_allocations);
  ASSERT_EQ(first.size(), second.size());
  EXPECT_EQ(cv::norm(first, second, cv::NORM_INF), 0.0);
  EXPECT_EQ(manager.InspectDeviceLocal().pending, 0u);
  auto resized                         = MakeExportRequest();
  resized.geometry.resolution.max_edge = 768;
  const auto smaller                   = Render(executor, input, resized);
  EXPECT_LT(smaller.total(), first.total());
  EXPECT_EQ(manager.InspectDeviceLocal().pending_host, 0u);

  {
    std::unique_lock lock(executor.GetRenderLock());
    executor.ReleaseBinding();
  }
  EXPECT_EQ(backend.KeptMemoryBytes(), 0U);

  (void)Render(executor, input, MakeExportRequest());
  EXPECT_GT(backend.KeptMemoryBytes(), std::size_t{0});
  auto thumbnail                         = MakeExportRequest();
  thumbnail.geometry.resolution.max_edge = 512;
  thumbnail.geometry.resolution.quality  = RenderQuality::Preview;
  (void)Render(executor, input, thumbnail);
  EXPECT_FALSE(backend.KeepsFreedMemory());
  EXPECT_EQ(backend.KeptMemoryBytes(), 0U);
}

// #1615: an export gives its transients back at their last use. The memory of an export with the
// film print, Sharpen in each Color Grade, and DRT/Post Sharpen is the same for one Color Grade and
// for three, and the arena holds nothing after the render.
TEST_F(VulkanExportTest, ExportMemoryDoesNotGrowWithTheCountOfColorGrades) {
  struct Peak {
    std::size_t used  = 0;
    std::size_t arena = 0;
  };
  const auto export_peak = [](int grades) -> Peak {
    const auto           input = LoadExportInput("raw/street/_DSC0155.NEF");
    auto&                document = *input.document;
    const nlohmann::json sharpen{{"amount", 40.0}, {"radius", 3.0}};
    document.PrimaryGrade()->FindAdjustmentByType(type_ids::GradeSharpen())->LoadJson(sharpen);
    for (int index = 1; index < grades; ++index) {
      const NodeId id{"grade.test" + std::to_string(index)};
      EXPECT_TRUE(AddCleanColorGrade(document, document.Drt()->Id(), id).empty());
      auto* grade = dynamic_cast<ColorGradeNodeModel*>(document.Graph().FindNode(id));
      if (grade == nullptr) {
        throw std::runtime_error("the added Color Grade is missing");
      }
      grade->FindAdjustmentByType(type_ids::Exposure())->LoadJson({{"exposure_ev", 0.05}});
      grade->FindAdjustmentByType(type_ids::GradeSharpen())->LoadJson(sharpen);
    }
    document.Drt()->FindAdjustmentByType(type_ids::Sharpen())->LoadJson(sharpen);
    DrtParameterUpdate update;
    update.method              = DrtMethod::FilmPrint;
    update.film_negative       = "kodak_portra_400";
    update.film_print_material = "kodak_2383";
    document.Drt()->Params().ApplyUpdate(std::move(update));

    PipelineExecutor executor(ExecutorRole::Batch);
    executor.SetAcceleratorBackendPreference(AcceleratorBackendPreference::Vulkan);
    (void)Render(executor, input, MakeExportRequest());
    auto& workspace = executor.DebugVulkanBatchRenderer()->Device().Workspace();
    EXPECT_EQ(workspace.TransientBuffers().capacity_bytes(), 0U) << grades << " Color Grades";
    return {workspace.Device().PeakUsedBytes(), workspace.TransientBuffers().peak_capacity_bytes()};
  };
  const Peak one   = export_peak(1);
  const Peak three = export_peak(3);
  std::printf("[export memory] 1 Color Grade: used %zu arena %zu; 3 Color Grades: used %zu arena "
              "%zu bytes\n",
              one.used, one.arena, three.used, three.arena);
  ASSERT_GT(one.arena, std::size_t{0});
  EXPECT_EQ(three.arena, one.arena);
  EXPECT_LE(three.used, one.used + one.used / 20);
}

// #1287: an export keeps the AI Denoise session for the next export of its queue as kept memory of
// the device, and the end of the queue (the release of the binding) gives it back. An export that
// creates the session gives back the kept memory of the device first. A render that is not an
// export gives the session back after its run (#1271). The model runs on a test platform.
class VulkanExportAiDenoiseTest : public vulkan_workspace_test::VulkanWorkspaceFixture {};

TEST_F(VulkanExportAiDenoiseTest, ExportKeepsTheSessionForTheNextExportOfItsQueue) {
  const ai_denoise_test::TestModelFolder folder("vulkan_export_session");
  const auto record  = std::make_shared<ai_denoise_test::TestPlatformRecord>();
  const auto session = ai_denoise_test::MakeTestModelSession(record, folder);
  auto       document = std::make_shared<PipelineDocument>(CreateDefaultPipelineDocument());
  gpu_dag_test::EnsureTestCameraProfile(*document);
  document->Develop()->Params().ApplyAiDenoiseUpdate(DevelopAiDenoise{std::string(64, 'c')});
  const auto snapshot = PipelineGraphSnapshot::Preview(
      document->Freeze(), 1, PipelineLineageId::Next(), transaction_chain_hash_t{});
  const auto image  = std::make_shared<ImageBuffer>(std::vector<std::uint8_t>(256, 7));
  const auto unpack = [](std::span<const std::byte>, DecodeRes) {
    return ai_denoise_test::MakeBayerInput(96, 64, ai_denoise_test::BayerPattern("RGGB"));
  };
  const auto render = [&](VulkanRenderer& renderer, const PipelineApplyRequest& request) {
    const auto pixels = renderer.Render(*snapshot, image, request);
    EXPECT_TRUE(pixels && pixels->cpu_data_valid_);
  };

  VulkanRenderer renderer(ExecutorRole::Batch, unpack, nullptr, nullptr, session);
  render(renderer, MakeExportRequest());
  auto& backend = renderer.Device().Workspace().Device();
  EXPECT_TRUE(session->IsSessionLoaded());
  EXPECT_TRUE(backend.KeepsMemoryOutsideTheDevice());
  render(renderer, MakeExportRequest());
  EXPECT_EQ(session->Stats().denoise_runs, 2U);
  EXPECT_EQ(record->sessions_created.load(), 1);

  // The editor gave the session back: the next export creates it with no kept device memory.
  session->Release();
  ASSERT_GT(backend.KeptMemoryBytes(), std::size_t{0});
  backend.ResetCounters();
  render(renderer, MakeExportRequest());
  EXPECT_EQ(record->sessions_created.load(), 2);
  const auto allocations_with_new_session = backend.MallocCount();
  EXPECT_GT(allocations_with_new_session, 0U);
  // With the session loaded, the next export takes the kept memory.
  backend.ResetCounters();
  render(renderer, MakeExportRequest());
  EXPECT_EQ(record->sessions_created.load(), 2);
  EXPECT_LT(backend.MallocCount(), allocations_with_new_session);

  renderer.ReleaseBinding();
  EXPECT_FALSE(session->IsSessionLoaded());
  EXPECT_FALSE(backend.KeepsMemoryOutsideTheDevice());

  // A render of another quality gives it back after its run.
  render(renderer, MakeExportRequest());
  EXPECT_TRUE(session->IsSessionLoaded());
  auto preview                         = MakeExportRequest();
  preview.geometry.resolution.max_edge = 512;
  preview.geometry.resolution.quality  = RenderQuality::Preview;
  render(renderer, preview);
  EXPECT_FALSE(session->IsSessionLoaded());
  EXPECT_FALSE(backend.KeepsMemoryOutsideTheDevice());

  // The editor gives it back after its run.
  VulkanRenderer editor(ExecutorRole::Interactive, unpack, nullptr, nullptr, session);
  auto           interactive = MakeExportRequest();
  interactive.role           = ExecutorRole::Interactive;
  interactive.geometry.resolution.quality = RenderQuality::Preview;
  const auto runs = session->Stats().denoise_runs;
  render(editor, interactive);
  EXPECT_EQ(session->Stats().denoise_runs, runs + 1);
  EXPECT_FALSE(session->IsSessionLoaded());
}

// From phase VK18 a Vulkan render presents into the Vulkan frame image of the sink. A sink without
// one fails the render with that error: no frame is published, and no host or other backend path
// presents in its place (decision B8).
TEST_F(VulkanExportTest, RenderWithASinkWithoutAVulkanFrameImageFails) {
  class NullSink final : public IFrameSink {
   public:
    void EnsureSize(int, int) override {}
    auto MapResourceForWrite(FrameMemoryDomain domain) -> FrameWriteMapping override {
      requested_domain = domain;
      return {};
    }
    void UnmapResource() override {}
    void NotifyFrameReady(const FrameCompletionSubmission&) override { ++frames_ready; }
    auto GetWidth() const -> int override { return 0; }
    auto GetHeight() const -> int override { return 0; }

    FrameMemoryDomain requested_domain = FrameMemoryDomain::HostVisible;
    int               frames_ready     = 0;
  } sink;
  const auto       input = LoadExportInput("raw/street/_DSC0155.NEF");
  PipelineExecutor executor(ExecutorRole::Interactive);
  executor.SetAcceleratorBackendPreference(AcceleratorBackendPreference::Vulkan);
  PipelineApplyRequest request;
  request.role                         = ExecutorRole::Interactive;
  request.geometry.resolution.max_edge = 1024;
  request.sink                         = &sink;
  std::unique_lock lock(executor.GetRenderLock());
  const auto       snapshot = PipelineGraphSnapshot::Preview(
      input.document->Freeze(), 1, PipelineLineageId::Next(), transaction_chain_hash_t{});
  try {
    (void)executor.Apply(*snapshot, input.encoded, request);
    FAIL() << "a Vulkan render into a sink without a Vulkan frame image did not fail";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string(error.what()).find("Vulkan RGBA16F frame image"), std::string::npos)
        << error.what();
  }
  EXPECT_EQ(sink.requested_domain, FrameMemoryDomain::VulkanDevice);
  EXPECT_EQ(sink.frames_ready, 0);
}

// A slider step renders the photo again with the Develop result from the cache. The stages after
// Develop reuse their transient slabs: taking new device memory from the driver for each step cost
// the editor preview about 8 ms, while Windows cleared the memory (#1269).
TEST_F(VulkanExportTest, PreviewThatReusesTheDevelopCreatesNoBuffer) {
  auto input = LoadExportInput("raw/street/_DSC0155.NEF");
  ApplyEdits(*input.document);
  VulkanRenderer       renderer(ExecutorRole::Interactive);
  PipelineApplyRequest request;
  request.role                         = ExecutorRole::Interactive;
  request.decode_res                   = DecodeRes::FULL;
  request.geometry.resolution.max_edge = 1024;
  request.geometry.resolution.quality  = RenderQuality::Preview;
  request.require_host_output          = true;
  const auto lineage                   = PipelineLineageId::Next();
  const auto render                    = [&] {
    const auto snapshot = PipelineGraphSnapshot::Preview(input.document->Freeze(), 1, lineage,
                                                                            transaction_chain_hash_t{});
    (void)renderer.Render(*snapshot, input.encoded, request);
  };
  render();
  ASSERT_GT(renderer.Resources().transient_slab_count, 0U);

  input.document->PrimaryGrade()
      ->FindAdjustmentByType(type_ids::Exposure())
      ->LoadJson({{"exposure_ev", -0.3}});
  auto& backend = renderer.Device().Workspace().Device();
  backend.ResetCounters();
  const auto before = renderer.Stats().pass;
  render();
  const auto after = renderer.Stats().pass;
  ASSERT_EQ(after.sensor_develop_execute, before.sensor_develop_execute);
  ASSERT_GT(after.sensor_develop_skip, before.sensor_develop_skip);
  EXPECT_EQ(backend.BufferCreateCount(), 0U);
}

TEST_F(VulkanExportTest, DevelopRewriteGivesBackTheOldDevelopResultFirst) {
  // #1271: a Develop that replaces its result needs the memory of the old one for its own
  // full-resolution images, so the old result goes before the first allocation of the rewrite.
  auto input = LoadExportInput("raw/street/_DSC0155.NEF");
  VulkanRenderer       renderer(ExecutorRole::Interactive);
  PipelineApplyRequest request;
  request.role                         = ExecutorRole::Interactive;
  request.decode_res                   = DecodeRes::FULL;
  request.geometry.resolution.max_edge = 1024;
  request.geometry.resolution.quality  = RenderQuality::Preview;
  request.require_host_output          = true;
  const auto lineage                   = PipelineLineageId::Next();
  const auto render                    = [&] {
    const auto snapshot = PipelineGraphSnapshot::Preview(input.document->Freeze(), 1, lineage,
                                                         transaction_chain_hash_t{});
    (void)renderer.Render(*snapshot, input.encoded, request);
  };
  auto&      images          = renderer.Device().Workspace().Images();
  const auto develop_results = [&] {
    const auto ids = images.CurrentValueIds();
    return std::count_if(ids.begin(), ids.end(), [&](const GraphValueId& id) {
      return id.producer == input.document->Develop()->Id();
    });
  };
  render();
  ASSERT_GT(develop_results(), 0);

  auto develop                   = input.document->Develop()->Params().Params();
  develop.highlights_reconstruct = !develop.highlights_reconstruct;
  input.document->Develop()->Params().ReplaceParams(develop);
  auto& backend = renderer.Device().Workspace().Device();
  backend.FailNextUpload();
  EXPECT_THROW(render(), std::runtime_error);
  renderer.Device().WaitIdle();
  EXPECT_EQ(develop_results(), 0) << "the failed rewrite found the old result already given back";

  const auto before = renderer.Stats().pass;
  render();
  EXPECT_EQ(renderer.Stats().pass.sensor_develop_execute, before.sensor_develop_execute + 1U);
  EXPECT_GT(develop_results(), 0);
}

}  // namespace
}  // namespace altraw
