//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/render_memory_service.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <future>
#include <iostream>
#include <memory>
#include <numeric>
#include <opencv2/core.hpp>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "app/editor_working_document.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/grade_owned_mask_support.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/operators/models/sharpen_model.hpp"
#include "edit/runtime/film/film_print_resources.hpp"
#include "edit/runtime/input_memory.hpp"
#include "edit/runtime/vulkan/cold_export_memory.hpp"
#include "edit/runtime/vulkan/vulkan_memory_transfer.hpp"
#include "edit/runtime/vulkan/vulkan_renderer.hpp"
#include "image/raster_color_description.hpp"
#include "renderer/pipeline_task.hpp"
#include "support/default_document_render_backend.hpp"
#include "support/editor_lease_test_support.hpp"
#include "ui/alcedo_main/album_backend/editor_session_history_port.hpp"
#include "ui/alcedo_main/album_backend/editor_session_render_scheduler_port.hpp"
#include "vulkan/vulkan_context.hpp"

// Include Qt after the Vulkan headers. Its slots macro also matches an activation field.
#include <QBuffer>
#include <QImage>

namespace altraw {
namespace {
using namespace std::chrono_literals;

auto Pixels(int width = 640, int height = 480) -> std::shared_ptr<ImageBuffer> {
  QImage photo(width, height, QImage::Format_RGB32);
  photo.fill(qRgb(152, 88, 42));
  QBuffer buffer;
  if (!buffer.open(QIODevice::WriteOnly) || !photo.save(&buffer, "PNG"))
    throw std::runtime_error("PNG encoding failed");
  const auto& bytes = buffer.data();
  return std::make_shared<ImageBuffer>(std::vector<std::uint8_t>(bytes.begin(), bytes.end()));
}

auto Document(ImageBuffer& input) -> PipelineDocument {
  auto document = CreateDefaultRasterPipelineDocument(ResolveRasterColorDescription(
      std::as_bytes(std::span(input.GetBuffer())), RasterFileKind::Png));
  document.PrimaryGrade()
      ->FindAdjustmentByType(type_ids::Exposure())
      ->LoadJson(nlohmann::json{{"exposure_ev", 0.5f}});
  return document;
}

auto Total(const std::vector<MemoryContributor>& rows) -> std::uint64_t {
  return std::accumulate(rows.begin(), rows.end(), std::uint64_t{0},
                         [](auto sum, const auto& item) { return sum + item.bytes; });
}

auto Stage(const FullResolutionMemory& report, std::string_view name) -> bool {
  return std::ranges::any_of(report.stages, [&](const auto& row) { return row.stage == name; });
}

class EditorMemory : public ::testing::Test {
 protected:
  std::shared_ptr<ImageBuffer> input = Pixels();
  EditorWorkingDocument        working{22, std::make_shared<PipelineDocument>(Document(*input))};
  std::shared_ptr<PipelineExecutor> editor =
      test::MakeDefaultDocumentRenderExecutor(ExecutorRole::Interactive);
  std::uint64_t id = 0;

  /// Complete a real interactive frame and inspect its live, unpublished-to-storage document.
  auto          Frame(const PipelineGraphSnapshot& preview, RenderRequest geometry = {},
                      FrameRole role = FrameRole::InteractivePrimary) -> EditorMemoryReport {
    PipelineApplyRequest request;
    request.require_host_output  = true;
    request.geometry             = geometry;
    auto& meta                   = request.submission.metadata;
    meta.image_identity          = 11;
    meta.session_epoch           = 7;
    meta.frame_role              = role;
    meta.presentation_request_id = ++id;
    const auto  frame            = editor->ApplyImage(preview, input, request);
    const auto& pixels           = frame.pixels->GetCPUData();
    EXPECT_EQ(pixels.cols, frame.geometry.render_extent.width);
    EXPECT_EQ(pixels.rows, frame.geometry.render_extent.height);
    EXPECT_TRUE(cv::checkRange(pixels, true, nullptr, -0.001, 1.001));
    auto report = InspectEditorMemory(*editor, preview, 11, 7);
    EXPECT_TRUE(report.interactive) << report.measurement_error;
    if (report.interactive) {
      EXPECT_EQ(report.interactive->extent, frame.geometry.render_extent);
      EXPECT_EQ(report.interactive->request_id, id);
      EXPECT_TRUE(report.interactive->matches_preview);
    }
    return report;
  }
};

TEST(EditorMemoryPlacement, DenoiseUsesItsOwnAdapterBudget) {
  InputMemoryPlan trace;
  trace.ranges.push_back({"UtNet2", {InputStorage::Provider, 32}, {32, 1, 0}, 32, 0});
  trace.events.push_back({"AI Denoise", InputAction::Acquire, 0});
  std::array<vulkan::RenderMemoryUsage, 2> heaps{};
  heaps[0].headroom  = 64;
  heaps[1].headroom  = 31;
  const auto blocked = PlanVulkanSceneAtLimits(trace, heaps, {}, nullptr, 1);
  EXPECT_EQ(blocked.status, RenderPlacement::DeviceLimit) << blocked.reason;
  EXPECT_EQ(blocked.deficit, 1u);
  EXPECT_EQ(PlanVulkanSceneAtLimits(trace, heaps, {}, nullptr, 0).status, RenderPlacement::Fits);
  EXPECT_EQ(PlanVulkanSceneAtLimits(trace, heaps, {}).status, RenderPlacement::Unresolved);
}

TEST_F(EditorMemory, QueryDoesNotAllocateEvictOrSubmit) {
  const auto preview = working.CurrentPreview();
  const auto first   = Frame(*preview);
  ASSERT_TRUE(first.full.peak) << first.full.reason;
  auto&       renderer = *editor->DebugVulkanRenderer();
  const auto& device   = renderer.Device().Workspace().Device();
  const auto  counters = [&] {
    const auto& cache = renderer.SourceCache();
    const auto  stats = renderer.Stats();
    const auto  usage = vulkan::VulkanContext::Instance().RenderMemory().InspectDeviceLocal();
    return std::tuple(
        device.MallocCount(), device.FreeCount(), device.SubmitCount(), device.WaitCount(),
        device.HostToDeviceBytes(), device.DeviceToHostCopyCount(), device.TextureCreateCount(),
        device.BufferCreateCount(), renderer.DebugQueueIdentity(),
        renderer.Resources().session_value_ids, cache.EntryCount(), cache.HostBytesUsed(),
        stats.prepared_source_hits, stats.prepared_source_misses, stats.libraw_open_unpack_count,
        stats.plan_compile_count, cache.GetStats().denoise_runs,
        editor->AiDenoiseSession()->IsSessionLoaded(), usage.committed, usage.pending,
        usage.pending_host, usage.held_swap, usage.pending_swap,
        DocumentRevisionFingerprint(preview->Document()));
  };
  const auto before = counters();
  const auto report = InspectEditorMemory(*editor, *preview, 11, 7);
  EXPECT_EQ(counters(), before);
  EXPECT_EQ(working.CurrentPreview(), preview);
  EXPECT_FALSE(preview->IsCommitted());
  EXPECT_EQ(editor->DebugVulkanBatchRenderer(), nullptr);
  EXPECT_EQ(report.full.status, RenderPlacement::Fits) << report.full.reason;
  ASSERT_TRUE(report.full.peak && report.full.peak->planned);
  EXPECT_TRUE(Stage(report.full, "Download"));
  EXPECT_EQ(report.full.peak->planned->device.bytes, Total(report.full.peak->contributors));
  EXPECT_GT(report.full.peak->planned->staging.bytes, 0u);
  for (const auto& row : report.full.stages) {
    ASSERT_TRUE(row.planned);
    EXPECT_EQ(Total(row.contributors), row.planned->device.bytes) << row.stage;
  }
  ASSERT_LT(report.local_heap, report.heaps.size());
  const auto& budget = report.heaps[report.local_heap];
  EXPECT_TRUE(budget.headroom);
  EXPECT_TRUE(budget.swap_headroom);
  EXPECT_LE(*budget.swap_headroom, budget.swap_policy);
  if (budget.unified) EXPECT_EQ(*budget.swap_headroom, 0u);
}

TEST_F(EditorMemory, ColdForecastUsesTheSelectedAllocationPolicyWithoutEviction) {
  // The full-size buffers cross the queue padding threshold.
  input              = Pixels(1600, 1200);
  const auto initial = working.CurrentPreview();
  ASSERT_TRUE(Frame(*initial).interactive);
  auto* drt = working.Document().Drt();
  dynamic_cast<SharpenModel&>(*drt->FindAdjustmentByType(type_ids::Sharpen())).SetAmount(60.f);
  const auto  preview  = working.PublishPreview();
  const auto& renderer = *editor->InteractiveRenderer();
  const auto& cache    = renderer.SourceCache();
  const auto* source   = cache.FindFullSource(renderer.LastFrameMemory()->source);
  ASSERT_NE(source, nullptr);
  const auto& work     = renderer.Device().Workspace();
  const auto& device   = work.Device();
  auto&       manager  = vulkan::VulkanContext::Instance().RenderMemory();
  const auto  counters = [&] {
    const auto usage = manager.InspectDeviceLocal();
    return std::tuple(device.MallocCount(), device.FreeCount(), device.SubmitCount(),
                       device.WaitCount(), device.KeptMemoryBytes(), work.Textures().UsedBytes(),
                       work.SceneWork().CurrentBytes(), cache.EntryCount(), cache.HostBytesUsed(),
                       editor->AiDenoiseSession()->IsSessionLoaded(), usage.pending,
                       usage.pending_host);
  };
  PipelineApplyRequest request;
  request.geometry.resolution.quality = RenderQuality::Export;
  request.role                        = ExecutorRole::Batch;
  request.require_host_output         = true;
  const auto describe = [&](ExportMemoryOptions options, const InputRequirementQuery& query) {
    return DescribeInputMemory(preview->Document(), *source, request, query,
                               editor->AiDenoiseSession().get(), {}, 0, false, &work.LutResources(),
                               &work.MaskAssets(), {}, options);
  };
  std::uint64_t queue_peak = 0;
  const auto    check      = [&](RenderAllocationMode mode, RenderPlacement status) {
    const auto before = counters();
    const auto report = InspectEditorMemory(*editor, *preview, 11, 7);
    EXPECT_EQ(counters(), before);
    ASSERT_EQ(cache.FindFullSource(renderer.LastFrameMemory()->source), source);
    const auto input_plan = describe({mode}, VulkanInputRequirements);
    ASSERT_TRUE(input_plan.plan) << input_plan.reason;
    const auto& trace    = *input_plan.plan;
    const auto  expected = PlanVulkanSceneAtLimits(trace, report.heaps, {}, nullptr, {}, true);
    ASSERT_EQ(expected.status, status) << expected.reason;
    ASSERT_EQ(report.full.status, status) << report.full.reason;
    ASSERT_TRUE(report.full.peak);
    EXPECT_EQ(report.full.extent, trace.output);
    EXPECT_EQ(report.full.peak->without_swap.bytes, expected.peak.without_swap.bytes);
    EXPECT_EQ(report.full.peak->stage, trace.events.at(expected.peak.without_swap.event).stage);
    EXPECT_EQ(Total(report.full.peak->contributors), expected.peak.without_swap.bytes);
    if (status == RenderPlacement::Fits) {
      queue_peak = expected.peak.without_swap.bytes;
      ASSERT_TRUE(report.full.peak->planned);
      EXPECT_EQ(report.full.peak->planned->device.bytes, expected.peak.planned.bytes);
    } else {
      EXPECT_LT(expected.peak.without_swap.bytes, queue_peak);
      EXPECT_EQ(report.full.holder, "Concurrent export");
      EXPECT_EQ(report.full.deficit, expected.deficit);
      EXPECT_FALSE(report.full.peak->planned);
    }
  };
  check(RenderAllocationMode::QueueReuse, RenderPlacement::Fits);
  {
    const auto usage = manager.InspectDeviceLocal();
    const auto free =
        usage.unified ? std::min(usage.headroom, usage.host_headroom) : usage.headroom;
    ASSERT_TRUE(free && *free > (1u << 20));
    auto claim = manager.ReserveLocal("Concurrent export", *free - (1u << 20));
    check(RenderAllocationMode::Independent, RenderPlacement::Busy);
  }
  const auto before  = counters();
  int        calls   = 0;
  const auto missing = SelectColdExportMemory(true, [&](ExportMemoryOptions options) {
    ++calls;
    EXPECT_FALSE(options.release_completed_session);
    const auto result =
        describe(options, [](const InputAllocation&) { return InputRequirements{}; });
    EXPECT_FALSE(result.plan);
    return RenderMemoryPlan{.stage = result.stage, .owner = result.owner, .reason = result.reason};
  });
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(missing.status, RenderPlacement::Unresolved);
  EXPECT_EQ(missing.reason, "Missing allocation requirements");
  EXPECT_EQ(counters(), before);
  check(RenderAllocationMode::QueueReuse, RenderPlacement::Fits);
}

TEST_F(EditorMemory, ProcessSwapLimitChangesInspectionWithoutAnotherFrame) {
  const auto previous = RenderSwapLimit();
  const auto preview  = working.PublishPreview();
  const auto before   = Frame(*preview);
  ASSERT_TRUE(before.interactive);
  SetRenderSwapLimit(0);
  const auto after = InspectEditorMemory(*editor, *preview, 11, 7);
  SetRenderSwapLimit(previous);
  ASSERT_LT(after.local_heap, after.heaps.size());
  const auto& heap = after.heaps[after.local_heap];
  EXPECT_EQ(heap.configured_swap, 0U);
  EXPECT_EQ(heap.swap_headroom, 0U);
  EXPECT_EQ(RenderUsesUnifiedMemory(), heap.unified);
  ASSERT_TRUE(after.interactive);
  EXPECT_EQ(after.interactive->request_id, before.interactive->request_id);
  EXPECT_TRUE(after.interactive->matches_preview);
  EXPECT_EQ(RenderSwapLimit(), previous);
}

TEST_F(EditorMemory, ZoomChangesOnlyInteractiveGeometry) {
  working.Document().Geometry().SetCropRect({0.25f, 0.25f, 0.5f, 0.5f});
  const auto    preview = working.PublishPreview();
  const auto    first   = Frame(*preview);
  RenderRequest view;
  view.view.visible_rect_in_edit_space = {0.25f, 0.25f, 0.5f, 0.5f};
  view.view.viewport_extent            = {80, 60};
  const auto zoom                      = Frame(*preview, view);
  ASSERT_TRUE(first.interactive && zoom.interactive);
  EXPECT_LT(zoom.interactive->extent.width, first.interactive->extent.width);
  EXPECT_EQ(zoom.full.sensor, (Extent2D{640, 480}));
  EXPECT_EQ(zoom.full.extent, (Extent2D{320, 240}));
  EXPECT_EQ(first.full.extent, zoom.full.extent);
  ASSERT_TRUE(first.full.peak && zoom.full.peak) << zoom.full.reason;
  EXPECT_EQ(first.full.peak->without_swap.bytes, zoom.full.peak->without_swap.bytes);
}

TEST_F(EditorMemory, MeasuredUsageDiffersFromPeakAndRetainedBytes) {
  const auto    preview = working.CurrentPreview();
  const auto    cold    = Frame(*preview, {}, FrameRole::QualityBase);
  RenderRequest view;
  view.resolution.max_edge = 128;
  const auto warm          = Frame(*preview, view, FrameRole::QualityBase);
  ASSERT_TRUE(cold.interactive && warm.interactive);
  const auto& used   = *warm.interactive;
  const auto& device = editor->InteractiveRenderer()->Device().Workspace().Device();
  EXPECT_EQ(used.device_bytes, device.AllocationTotals().live_bytes);
  EXPECT_EQ(used.device_bytes, Total(used.contributors));
  EXPECT_EQ(used.current_swap_bytes, 0u);
  EXPECT_EQ(used.LastFramePlacement(), RenderPlacement::Fits);
  ASSERT_TRUE(warm.full.peak && warm.full.peak->planned);
  const auto& budget = warm.heaps.at(warm.local_heap);
  std::cout << "cold peak " << cold.interactive->last_frame_peak << ", warm peak "
            << used.last_frame_peak << ", live " << used.device_bytes << ", retained "
            << used.retained_bytes << ", full " << warm.full.peak->planned->device.bytes << " at "
            << warm.full.peak->stage << ", headroom " << budget.headroom.value() << ", swap "
            << budget.swap_headroom.value() << '\n';
  EXPECT_GT(used.retained_bytes, 0u);
  EXPECT_LT(used.retained_bytes, used.device_bytes);
  EXPECT_GT(used.last_frame_peak, used.device_bytes);
  EXPECT_GT(cold.interactive->last_frame_peak, used.last_frame_peak);
  EXPECT_LT(used.extent.width, cold.interactive->extent.width);
  EXPECT_GT(*warm.projected_release, 0u);
}

TEST_F(EditorMemory, FailedForecastLeavesInteractiveUsageAvailable) {
  const auto initial   = working.CurrentPreview();
  const auto completed = Frame(*initial);
  ASSERT_TRUE(completed.interactive && completed.full.peak);
  auto& cache = editor->DebugVulkanRenderer()->SourceCache();
  cache.SetHostByteBudget(1);
  const auto report = InspectEditorMemory(*editor, *initial, 11, 7);
  ASSERT_TRUE(report.interactive);
  EXPECT_EQ(report.interactive->last_frame_peak, completed.interactive->last_frame_peak);
  EXPECT_EQ(report.interactive->device_bytes, completed.interactive->device_bytes);
  EXPECT_EQ(report.full.status, RenderPlacement::Unresolved);
  EXPECT_EQ(report.full.owner, "Prepared pixels");
  EXPECT_FALSE(report.full.reason.empty());
  EXPECT_FALSE(report.full.peak);
  EXPECT_FALSE(report.full.extent);
  EXPECT_EQ(cache.EntryCount(), 0u);
  EXPECT_EQ(working.CurrentPreview(), initial);
  cache.SetHostByteBudget(0);
  EXPECT_TRUE(Frame(*initial).full.peak);
}

TEST_F(EditorMemory, ForecastDoesNotAuthorizeOrPreventExport) {
  const auto preview  = working.CurrentPreview();
  const auto forecast = Frame(*preview);
  ASSERT_EQ(forecast.full.status, RenderPlacement::Fits) << forecast.full.reason;
  auto         batch = test::MakeDefaultDocumentRenderExecutor(ExecutorRole::Batch);
  PipelineTask task;
  task.pipeline_executor_                 = batch;
  task.options_.render_desc_.render_type_ = RenderType::FULL_RES_EXPORT;
  auto&      manager                      = vulkan::VulkanContext::Instance().RenderMemory();
  const auto usage                        = manager.InspectDeviceLocal();
  const auto free = usage.unified ? std::min(usage.headroom, usage.host_headroom) : usage.headroom;
  ASSERT_TRUE(free && *free > (1u << 20));
  {
    auto claim = manager.ReserveLocal("Other render", *free - (1u << 20));
    try {
      (void)batch->ApplyImage(*preview, input, task.MakeApplyRequest());
      FAIL() << "The earlier estimate allowed a render under pressure";
    } catch (const std::exception& error) {
      EXPECT_NE(std::string(error.what()).find("Busy"), std::string::npos) << error.what();
    }
    const auto blocked = InspectEditorMemory(*editor, *preview, 11, 7);
    EXPECT_EQ(blocked.full.status, RenderPlacement::Busy) << blocked.full.reason;
    EXPECT_EQ(blocked.full.holder, "Other render");
    ASSERT_TRUE(blocked.full.peak);
    EXPECT_FALSE(blocked.full.peak->planned);
    EXPECT_GT(blocked.full.peak->without_swap.bytes, 0u);
    EXPECT_GT(blocked.full.deficit.value_or(0), 0u);
  }
  const auto  image  = batch->ApplyImage(*preview, input, task.MakeApplyRequest());
  const auto& pixels = image.pixels->GetCPUData();
  EXPECT_EQ(pixels.size(), cv::Size(640, 480));
  EXPECT_TRUE(cv::checkRange(pixels, true, nullptr, -0.001, 1.001));
  EXPECT_EQ(manager.InspectDeviceLocal().pending, 0u);
}

TEST_F(EditorMemory, UncommittedGradeChangesBothReports) {
  auto pipeline = std::make_shared<ui::EditorSessionPipelinePort>();
  pipeline->SetServices({{}, [&](sl_element_id_t element) {
                           return test::MakeInMemoryEditorLease(element, Document(*input));
                         }});
  const auto dir = std::filesystem::path("build/tmp/editor_memory_history");
  std::filesystem::create_directories(dir);
  const auto path =
      dir / (std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".wal");
  ui::EditorSessionHistoryPort history;
  history.SetServices({[&](sl_element_id_t) { return path; }});
  history.SetPipelinePort(pipeline);
  std::string error;
  const auto  guard = history.Acquire(22, &error);
  ASSERT_TRUE(guard.valid) << error;
  const auto original = pipeline->CurrentPreview(22);
  ASSERT_TRUE(original);
  const auto before = Frame(*original);
  ASSERT_TRUE(history.AddMask(guard, original->Document().DefaultGradeId(),
                              grade_mask_test::MakeRadialMask(MaskId{"subject"}), 0, &error))
      << error;
  const auto edit = pipeline->CurrentPreview(22);
  ASSERT_FALSE(edit->IsCommitted());
  const auto changed = Frame(*edit);
  ASSERT_TRUE(history.Undo(guard, &error)) << error;
  const auto undone = Frame(*pipeline->CurrentPreview(22));
  ASSERT_TRUE(history.Redo(guard, &error)) << error;
  const auto redone = Frame(*pipeline->CurrentPreview(22));
  history.ReleaseDiscardingUnmaterialized(guard);
  std::filesystem::remove(path);
  ASSERT_TRUE(before.interactive && changed.interactive && undone.interactive &&
              redone.interactive);
  ASSERT_TRUE(before.full.peak && changed.full.peak && undone.full.peak && redone.full.peak)
      << changed.full.reason;
  EXPECT_GT(changed.interactive->device_bytes, before.interactive->device_bytes);
  EXPECT_GT(changed.full.peak->without_swap.bytes, before.full.peak->without_swap.bytes);
  EXPECT_EQ(before.full.peak->without_swap.bytes, undone.full.peak->without_swap.bytes);
  EXPECT_EQ(changed.full.peak->without_swap.bytes, redone.full.peak->without_swap.bytes);
  EXPECT_LT(undone.interactive->request_id, redone.interactive->request_id);
}

TEST_F(EditorMemory, LiveFilmPrintAndPostUseTheDocumentOutputWithoutAnotherFrame) {
  if (!std::filesystem::exists(FilmPrintResourceDirectory() / "manifest.json"))
    GTEST_SKIP() << "Film stock bundle is missing";
  const auto initial = working.CurrentPreview();
  const auto frame   = Frame(*initial);
  ASSERT_TRUE(frame.interactive);
  auto*              drt = working.Document().Drt();
  DrtParameterUpdate update;
  update.method              = DrtMethod::FilmPrint;
  update.encoding_space      = DrtColorSpace::Rec709;
  update.encoding_eotf       = DrtEotf::SrgbPiecewise;
  update.film_negative       = "kodak_5207";
  update.film_print_material = "kodak_2383";
  update.film_scene_light    = "reference";
  drt->Params().ApplyUpdate(update);
  dynamic_cast<SharpenModel&>(*drt->FindAdjustmentByType(type_ids::Sharpen())).SetAmount(60.f);
  const auto live   = working.PublishPreview();
  const auto report = InspectEditorMemory(*editor, *live, 11, 7);
  ASSERT_TRUE(report.interactive);
  EXPECT_FALSE(report.interactive->matches_preview);
  EXPECT_EQ(report.interactive->request_id, frame.interactive->request_id);
  EXPECT_EQ(report.full.transform, DrtMethod::FilmPrint);
  ASSERT_TRUE(report.full.peak) << report.full.reason;
  EXPECT_TRUE(Stage(report.full, "FP1"));
  EXPECT_TRUE(Stage(report.full, "FP6"));
  const auto sharpen = std::ranges::find(report.full.stages, "Sharpen", &MemoryStageReport::stage);
  ASSERT_NE(sharpen, report.full.stages.end());
  EXPECT_EQ(sharpen->peak_node, drt->Id());
  EXPECT_TRUE(Stage(report.full, "Download"));
}

class HeadlessTarget final : public IFrameSink {
 public:
  void EnsureSize(int, int) override {}
  auto MapResourceForWrite(FrameMemoryDomain) -> FrameWriteMapping override { return {}; }
  void UnmapResource() override {}
  void NotifyFrameReady(const FrameCompletionSubmission&) override {}
  int  GetWidth() const override { return 640; }
  int  GetHeight() const override { return 480; }
};

TEST(EditorMemoryWorker, SwitchingPhotosDoesNotReuseThePreviousReport) {
  const auto input    = Pixels();
  auto       pipeline = std::make_shared<ui::EditorSessionPipelinePort>();
  pipeline->SetServices({{}, [&](sl_element_id_t element) {
                           return test::MakeInMemoryEditorLease(element, Document(*input));
                         }});
  std::string error;
  auto        first = pipeline->AcquireLease(22, &error);
  ASSERT_TRUE(first) << error;
  auto second = pipeline->AcquireLease(23, &error);
  ASSERT_TRUE(second) << error;
  auto           worker = std::make_shared<PipelineScheduler>(1);
  HeadlessTarget sink;
  auto           registry = std::make_shared<ui::PresentationRegistry>();
  ASSERT_TRUE(registry->Register(1, ui::PresentationTarget{.frame_sink = &sink}));
  ui::EditorSessionRenderSchedulerPort port(worker);
  port.SetPipelinePort(pipeline);
  port.SetPresentationRegistry(registry);
  const auto select = [&](std::uint64_t epoch, sl_element_id_t element, image_id_t image) {
    auto info         = std::make_shared<Image>(image);
    info->image_path_ = "memory.png";
    port.InstallSessionContext({epoch, element, image, 1, info, input});
  };
  const auto render = [&](std::uint64_t epoch, sl_element_id_t element, image_id_t image,
                          std::promise<void>* resume = nullptr) {
    EditorRenderRequest frame;
    frame.request_id                   = epoch;
    frame.intent.element_id            = element;
    frame.intent.image_id              = image;
    frame.intent.image_load_request_id = ImageLoadRequestId{epoch};
    frame.intent.quality               = EditorRenderQuality::Interactive;
    frame.intent.presentation_sink_id  = 1;
    frame.intent.present_frame         = false;
    auto       done                    = std::make_shared<std::promise<std::string>>();
    auto       ready                   = done->get_future();
    const auto job                     = port.Schedule(
        frame, [done](bool ok, std::string message) { done->set_value(ok ? "" : message); });
    if (resume) resume->set_value();
    ASSERT_NE(job, 0u);
    ASSERT_EQ(ready.wait_for(60s), std::future_status::ready);
    EXPECT_EQ(ready.get(), "");
  };
  const auto query = [&] {
    auto       done   = std::make_shared<std::promise<std::optional<EditorMemoryReport>>>();
    auto       ready  = done->get_future();
    const auto caller = std::this_thread::get_id();
    EXPECT_TRUE(port.ScheduleMemoryInspection([done, caller](auto report) {
      EXPECT_NE(caller, std::this_thread::get_id());
      done->set_value(std::move(report));
    }));
    return ready;
  };
  select(7, 22, 11);
  render(7, 22, 11);
  const auto before = query().get();
  ASSERT_TRUE(before && before->interactive && before->full.peak);
  EXPECT_EQ(before->image, 11);
  EXPECT_EQ(before->interactive->request_id, 7u);

  std::promise<void> next;
  worker->ScheduleWork([wait = next.get_future().share()] { wait.wait(); });
  auto inspecting = query();
  render(7, 22, 11, &next);
  const auto during = inspecting.get();
  ASSERT_TRUE(during && during->interactive);
  EXPECT_EQ(during->pending_request, 7u);

  // Force the selection change between acceptance and the worker's read.
  std::promise<void> resume;
  worker->ScheduleWork([wait = resume.get_future().share()] { wait.wait(); });
  auto queued = query();
  select(8, 23, 12);
  resume.set_value();
  EXPECT_FALSE(queued.get());
  const auto pending = query().get();
  ASSERT_TRUE(pending);
  EXPECT_FALSE(pending->interactive);
  EXPECT_FALSE(pending->full.peak);
  render(8, 23, 12);
  const auto after = query().get();
  ASSERT_TRUE(after && after->interactive && after->full.peak);
  EXPECT_EQ(after->image, 12);
  EXPECT_EQ(after->session, 8u);
  EXPECT_EQ(after->interactive->request_id, 8u);
  port.ClearSessionContext();
  EXPECT_FALSE(port.ScheduleMemoryInspection([](auto) {}));
}

}  // namespace
}  // namespace altraw
