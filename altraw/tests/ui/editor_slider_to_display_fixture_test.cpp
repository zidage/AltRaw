//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

/// @file editor_slider_to_display_fixture_test.cpp
/// @brief The slider-to-display fixture on the current editor: a drag of the Exposure slider
///        reaches the main display, and the fixture names the value that each frame shows (#1489).

// Read the Vulkan workspace before Qt defines its slots macro.
#ifdef HAVE_VULKAN
#include "edit/runtime/vulkan/vulkan_renderer.hpp"
#endif

#include <gtest/gtest.h>

#include <QDir>
#include <QObject>
#include <QScopeGuard>
#include <QtGlobal>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <optional>

#include "edit/input/ai_denoise_model_session.hpp"
#include "edit/pipeline/pipeline_executor.hpp"
#include "json.hpp"
#include "support/editor_slider_to_display_fixture.hpp"
#include "ui/alcedo_main/album_backend/editor_ai_denoise_control.hpp"
#include "ui/alcedo_main/album_backend/editor_session_controller.hpp"
#include "ui/alcedo_main/album_backend/editor_session_render_scheduler_port.hpp"
#include "ui/alcedo_main/album_backend/export_recipe_builder.hpp"
#include "ui/alcedo_main/album_backend/import_export.hpp"

namespace altraw::ui::test {
namespace {

/// Stops that the drag adds to the exposure of the opened image.
constexpr double kExposureDragStops = 1.0;
constexpr double kExposureTolerance = 1e-4;

class EditorSliderToDisplayFixtureTest : public EditorSliderToDisplayFixture {
 protected:
  void CheckEditorExport(bool denoise);

  /// Exposure of the working document in EV.
  auto DocumentExposure() -> double {
    nlohmann::json exposure;
    EXPECT_TRUE(DocumentParameter("exposure", &exposure));
    return exposure.value("exposure_ev", 0.0);
  }

  /// A drag of the Exposure slider that ends kExposureDragStops above the document value.
  auto DragExposureUp() -> SliderDragTrace {
    SliderDragPlan plan;
    plan.field_key = QStringLiteral("exposure");
    plan.to        = DocumentExposure() + kExposureDragStops;
    plan.steps     = 20;
    return DragSlider(plan);
  }
};

TEST_F(EditorSliderToDisplayFixtureTest, ReleasedExposureDragEndsOnAFrameOfTheFinalValue) {
  ASSERT_TRUE(OpenImage(0));
  const auto before = main_display().last_frame();
  ASSERT_TRUE(before.has_value());
  ASSERT_TRUE(before->pixels.valid);
  const double exposure_before = DocumentExposure();

  const auto   trace           = DragExposureUp();
  ASSERT_TRUE(WaitForIdle());

  // The slider started on the document value, and the release is the last write.
  EXPECT_NEAR(trace.start_value, exposure_before, kExposureTolerance);
  ASSERT_GE(trace.writes.size(), 2U);
  EXPECT_TRUE(trace.writes.back().release);
  EXPECT_NEAR(trace.FinalValue(), exposure_before + kExposureDragStops, kExposureTolerance);

  // The edit is in the working document.
  EXPECT_NEAR(DocumentExposure(), trace.FinalValue(), kExposureTolerance);

  // The drag put frames on the display, and each frame that shows a write of the drag shows a
  // value that is not older than the value of the frame before it.
  const auto frames = main_display().frames();
  ASSERT_GT(frames.size(), trace.main_frames_before);
  double last_shown  = trace.start_value;
  int    drag_frames = 0;
  for (std::size_t index = trace.main_frames_before; index < frames.size(); ++index) {
    const auto& frame = frames[index];
    EXPECT_GT(frame.width, 0);
    EXPECT_GT(frame.height, 0);
    ASSERT_TRUE(frame.pixels.valid) << "frame " << index;
    for (const float channel : frame.pixels.mean_rgb) {
      EXPECT_TRUE(std::isfinite(channel));
      EXPECT_GE(channel, 0.0F);
      EXPECT_LE(channel, 1.0F);
    }
    const auto shown = ShownValue(frame, trace);
    if (!shown.has_value()) {
      continue;
    }
    ++drag_frames;
    EXPECT_GE(*shown, last_shown) << "frame " << index;
    last_shown = *shown;
  }
  EXPECT_GT(drag_frames, 0);

  // The last frame shows the released value on the whole image, and one stop more exposure
  // makes the picture lighter.
  const auto& last  = frames.back();
  const auto  shown = ShownValue(last, trace);
  ASSERT_TRUE(shown.has_value());
  EXPECT_DOUBLE_EQ(*shown, trace.FinalValue());
  EXPECT_NE(last.role, FrameRole::DetailPatch);
  EXPECT_GT(last.pixels.MeanLevel(), before->pixels.MeanLevel());
  EXPECT_GT(MaxCellDifference(last.pixels, before->pixels), 0.0F);
}

// #1672. Exercise the editor, export service and real Vulkan scheduler without a Qt window.
TEST_F(EditorSliderToDisplayFixtureTest,
       EditorExportRestoresInteractionWithoutReplacingZoomedDetail) {
  CheckEditorExport(false);
}

TEST_F(EditorSliderToDisplayFixtureTest, EditorExportReusesDenoisedInputOnTheFirstSliderMove) {
  CheckEditorExport(true);
}

void EditorSliderToDisplayFixtureTest::CheckEditorExport(bool denoise) {
#ifdef HAVE_VULKAN
  const auto model = PipelineExecutor::ProcessAiDenoiseSession();
  if (denoise) {
    const auto assets = qEnvironmentVariable("ALCEDO_AI_DENOISE_TEST_ASSETS");
    if (assets.isEmpty() || !model->IsPlatformAvailable()) {
      GTEST_SKIP() << "Requires AI Denoise and ALCEDO_AI_DENOISE_TEST_ASSETS";
    }
    const auto graph =
        std::filesystem::path(assets.toStdWString()) / "utnet2_bayer_dark_loss_10k_fp16.onnx";
    ASSERT_TRUE(std::filesystem::is_regular_file(graph));
    model->SetGraphLocator([graph] { return AiDenoiseGraphLookup{graph, {}}; });
  }
  const auto clear_model = qScopeGuard([&] {
    if (denoise) model->SetGraphLocator({});
  });
  ASSERT_TRUE(OpenImage(0));
  if (denoise) {
    const auto runs = model->Stats().denoise_runs;
    nodes().SelectNodeForAdjustmentPanel(QStringLiteral("raw"));
    ASSERT_EQ(nodes().selected_node_kind(), QStringLiteral("develop"));
    ASSERT_EQ(host().editor_ai_denoise()->turnOn(), QStringLiteral("on"))
        << session()->last_error().toStdString();
    ASSERT_TRUE(WaitForIdle(std::chrono::minutes(5)));
    ASSERT_GT(model->Stats().denoise_runs, runs);
    nodes().SelectNodeForAdjustmentPanel(QStringLiteral("tone"));
    ASSERT_TRUE(WaitForIdle());
  }
  const auto executor = host().editor_session_scheduler()->interactive_executor();
  ASSERT_NE(executor, nullptr);
  auto* renderer = executor->DebugVulkanRenderer();
  ASSERT_NE(renderer, nullptr);

  SliderDragPlan plan;
  plan.field_key = QStringLiteral("exposure");
  plan.steps     = 1;
  plan.release   = false;
  plan.to        = DocumentExposure() + 0.25;
  auto before    = DragSlider(plan);
  ASSERT_TRUE(WaitForFrameAfter(main_display(), before.main_frames_before));
  ASSERT_FALSE(before.writes.empty());
  const auto first_before = main_display().frames().at(before.main_frames_before);
  ReleaseSlider(&before);
  session()->PersistCurrentImage();
  const auto wait = [](auto ready) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::minutes(3);
    while (!ready() && std::chrono::steady_clock::now() < end) ProcessEvents(10);
    return ready();
  };
  ASSERT_TRUE(wait([&] { return !session()->persist_in_flight(); }));
  ASSERT_TRUE(session()->last_error().isEmpty()) << session()->last_error().toStdString();
  ASSERT_TRUE(WaitForIdle());
  EXPECT_NEAR(DocumentExposure(), plan.to, kExposureTolerance);
  const auto initial_count = main_display().frame_count();
  ShowMainRegion(ImageRegion(0.3F, 0.3F, 0.25F, 1280));
  ASSERT_TRUE(WaitForFrameAfter(main_display(), initial_count));
  ASSERT_TRUE(WaitForIdle());
  ASSERT_EQ(main_display().last_frame()->role, FrameRole::DetailPatch);
  const auto count   = main_display().frame_count();
  auto*      handler = host().import_export();
  auto*      recipe  = host().export_recipe();
  auto       options = recipe->DefaultOptions();
  const auto folder  = PathToQString(temp_dir_ / "editor-export");
  options["out_dir"] = folder;
  using Clock        = std::chrono::steady_clock;
  std::optional<Clock::time_point> restoring;
  QObject                          observer;
  QObject::connect(session(), &EditorSessionController::RenderBusyChanged, &observer, [&] {
    if (session()->render_diagnostics().value("inflightReason") == "RestoreAfterExport") {
      restoring = Clock::now();
    }
  });
  QObject::connect(handler, &ImportExportHandler::ExportStateChanged, &observer, [&] {
    if (restoring && !handler->EditorRestorePending()) {
      std::cout << "observed_restore_ms="
                << std::chrono::duration<double, std::milli>(Clock::now() - *restoring).count()
                << '\n';
      restoring.reset();
    }
  });
  for (const bool cancel : {true, false}) {
    renderer->ResetStats();
    const auto runs  = model->Stats().denoise_runs;
    const auto start = std::chrono::steady_clock::now();
    const auto run   = recipe->StartEditorExport(
        options,
        {QVariantMap{{"elementId", session()->element_id()}, {"imageId", session()->image_id()}}});
    ASSERT_TRUE(run.value("started").toBool()) << run.value("message").toString().toStdString();
    ASSERT_TRUE(handler->EditorRestorePending());
    if (cancel) handler->CancelEditorExport();
    ASSERT_TRUE(
        wait([&] { return !handler->EditorRestorePending() && !handler->ExportInFlight(); }));
    EXPECT_TRUE(handler->EditorRestoreError().isEmpty())
        << handler->EditorRestoreError().toStdString();
    EXPECT_EQ(handler->ExportSucceeded(), cancel ? 0 : 1)
        << handler->ExportErrorSummary().toStdString();
    EXPECT_EQ(handler->ExportFailed(), 0);
    EXPECT_EQ(QDir(folder).entryList(QDir::Files).size(), cancel ? 0 : 1);
    EXPECT_EQ(main_display().frame_count(), count);
    EXPECT_GT(renderer->Resources().published_result_count, 0u);
    EXPECT_EQ(renderer->Stats().libraw_open_unpack_count, 0u);
    EXPECT_EQ(renderer->Stats().prepared_source_misses, 0u);
    // The exported file needs its own full-quality model run. The editor already owns its input.
    EXPECT_EQ(model->Stats().denoise_runs - runs, denoise && !cancel ? 1u : 0u);
    std::cout << "cancel=" << cancel << " export_and_restore_ms="
              << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                     .count()
              << " host_input_bytes=" << renderer->Resources().prepared_source_host_bytes
              << " restored_device_bytes=" << executor->DeviceResourceBytes() << '\n';
  }
  renderer->ResetStats();
  const auto runs = model->Stats().denoise_runs;
  plan.to += 0.25;
  auto after = DragSlider(plan);
  ASSERT_FALSE(after.writes.empty());
  ASSERT_TRUE(WaitForFrameAfter(main_display(), count));
  const auto first_after = main_display().frames().at(count);
  EXPECT_EQ(first_after.role, FrameRole::InteractivePrimary);
  EXPECT_EQ(renderer->Stats().libraw_open_unpack_count, 0u);
  EXPECT_EQ(renderer->Stats().pass.sensor_develop_execute, 0u);
  EXPECT_EQ(renderer->Stats().prepared_source_misses, 0u);
  EXPECT_EQ(model->Stats().denoise_runs, runs);
  EXPECT_GT(first_after.pixels.MeanLevel(), first_before.pixels.MeanLevel());
  std::cout << "first_slider_before_ms="
            << (first_before.displayed_ns - before.writes.front().begin_ns) / 1e6
            << " first_slider_after_ms="
            << (first_after.displayed_ns - after.writes.front().begin_ns) / 1e6 << '\n';
  ReleaseSlider(&after);
  EXPECT_TRUE(WaitForIdle());
#endif
}

TEST_F(EditorSliderToDisplayFixtureTest, MeasurementCoversTheFramesOfTheDrag) {
  ASSERT_TRUE(OpenImage(0));
  const auto trace = DragExposureUp();
  ASSERT_TRUE(WaitForIdle());

  const auto measurement = Measure(main_display(), trace.main_frames_before);

  ASSERT_GT(measurement.displayed_frames, 0U);
  EXPECT_EQ(measurement.recorded_frames, measurement.displayed_frames);
  ASSERT_GT(measurement.write_to_display.count, 0U);
  EXPECT_GT(measurement.write_to_display.median_ns, 0);
  EXPECT_GE(measurement.write_to_display.p95_ns, measurement.write_to_display.median_ns);
  std::uint64_t executed = 0;
  for (const auto& [kind, counts] : measurement.passes) {
    executed += counts.executed;
  }
  EXPECT_GT(executed, 0U);
  EXPECT_GT(measurement.peak_texture_bytes, 0U);

  std::cout << "[slider-to-display] frames=" << measurement.displayed_frames
            << " write_to_display_median_ms=" << measurement.write_to_display.median_ns * 1.0e-6
            << " p95_ms=" << measurement.write_to_display.p95_ns * 1.0e-6
            << " texture_allocations=" << measurement.texture_allocations
            << " peak_texture_mb=" << measurement.peak_texture_bytes / (1024.0 * 1024.0)
            << " peak_device_mb=" << measurement.peak_device_used_bytes / (1024.0 * 1024.0) << "\n";
  for (const auto& [kind, counts] : measurement.passes) {
    std::cout << "[slider-to-display]   " << kind << " executed=" << counts.executed
              << " reused=" << counts.reused << "\n";
  }
}

}  // namespace
}  // namespace altraw::ui::test
