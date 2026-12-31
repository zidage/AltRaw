//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <OpenImageIO/imageio.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <opencv2/core.hpp>
#include <string>
#include <string_view>
#include <vector>

#include "../edit/runtime/mixer_test_support.hpp"
#include "../edit/runtime/multi_grade_runtime_test_support.hpp"
#include "app/export_service.hpp"
#include "app/pipeline_service.hpp"
#include "app/project_service.hpp"
#include "edit/graph/pipeline_graph_snapshot.hpp"
#include "support/default_document_render_backend.hpp"
#include "support/raw_import_pipeline_fixture.hpp"
#include "support/test_temp_directory.hpp"
#include "utils/clock/time_provider.hpp"
#include "vulkan/vulkan_api_counters.hpp"
#include "vulkan/vulkan_context.hpp"
#include "vulkan/vulkan_test_fault.hpp"

namespace altraw {
namespace {
using namespace std::chrono_literals;

TEST(ExportTransfer, CancelledTransferLeavesNoPublishedImageOrFile) {
  TimeProvider::Refresh();
  auto& manager = vulkan::VulkanContext::InstanceOrCreate(
                      vulkan::VulkanInitializationOptions::FromEnvironment())
                      .RenderMemory();
  if (manager.InspectDeviceLocal().unified) GTEST_SKIP() << "No discrete swap on a shared heap";
  test::TestTempDirectory dir;
  ProjectService          project(dir / "project.db", dir / "project.json");
  auto                    pipelines = std::make_shared<PipelineMgmtService>(project.GetStorage(),
                                                                            test::kDefaultDocumentRenderBackend);
  const auto              source    = dir / "chart.tif";
  constexpr int           side      = 2048;
  auto                    chart     = OIIO::ImageOutput::create(source.string());
  ASSERT_TRUE(chart);
  ASSERT_TRUE(chart->open(source.string(), OIIO::ImageSpec(side, side, 3, OIIO::TypeDesc::UINT8)));
  const cv::Mat rgb(side, side, CV_8UC3, cv::Scalar(80, 120, 180));
  ASSERT_TRUE(chart->write_image(OIIO::TypeDesc::UINT8, rgb.data));
  ASSERT_TRUE(chart->close());
  const auto [element, image] = raw_import_test::ImportRawFile(project, pipelines, source);
  ASSERT_NE(element, 0u);
  auto                 lease = pipelines->AcquireEditorLease(element);
  mixer_test::Branches b;
  b.doc = ClonePipelineDocument(*lease.document_);
  b.doc.Graph().Disconnect(NodeId{"grade.primary"}, PortId{"image"}, NodeId{"drt"},
                           PortId{"image"});
  for (auto name : {"left", "right"}) {
    auto& grade = b.Grade(name);
    grade.SetMix(0.5f);
    multi_grade_test::GradeAdjustment<ExposureModel>(b.doc, grade.Id(), type_ids::Exposure())
        .SetValue(0.25f);
  }
  b.Mixer("inner", {{"base", "grade.primary"}, {"child", "left"}});
  b.Mixer("outer", {{"one", "inner"}, {"two", "right"}}, LayerMode::Normal);
  b.Connect("outer", "drt");
  const auto head = lease.graph_.GetActiveVersionRef().head_commit_hash;
  pipelines->PublishCommitted(
      PipelineGraphSnapshot::Committed(b.doc.Freeze(), element, PipelineLineageId::Next(), head,
                                       lease.graph_.ChainHashForHead(head)));
  const auto folder = dir / "exports";
  ASSERT_TRUE(std::filesystem::create_directory(folder));
  const auto    path = folder / "output.tif";
  ExportService service(project.GetSleeveService(), project.GetImagePoolService(), pipelines);
  enum class Stop { Cancel, RestoreFailure, None };
  for (const auto stop : {Stop::Cancel, Stop::RestoreFailure, Stop::None}) {
    SCOPED_TRACE(static_cast<int>(stop));
    ExportTask task{};
    task.sleeve_id_            = element;
    task.image_id_             = image;
    task.options_.export_path_ = path;
    task.options_.format_      = ImageFormatType::TIFF;
    task.recipe_               = ExportRecipe::FromLegacyOptions(task.options_);
    // Allow four scene planes and scratch, but not the fifth plane of the nested Mixer.
    const auto         room    = manager.InspectDeviceLocal().headroom;
    constexpr uint64_t limit   = 360ULL << 20;
    ASSERT_TRUE(room && *room > limit);
    auto              other = manager.ReserveLocal("Concurrent preview", *room - limit);
    std::atomic<bool> interrupted{false};
    uint64_t          first_submit = 0;
    bool              saw_swap     = false;
    task.cancel_requested_         = [&] {
      if (interrupted) return stop == Stop::Cancel;
      if (!manager.InspectDeviceLocal().held_swap) return false;
      const auto counters = vulkan::ReadVulkanApiCounters();
      if (!saw_swap) {
        saw_swap     = true;
        first_submit = counters.submits;
      }
      // The next transfer after the intervening Mixer restores the only saved plane.
      const auto* stage = vulkan::VulkanBlockRequest::CurrentStage();
      if (stop == Stop::RestoreFailure && stage &&
          std::string_view(stage) == "Export / Swap restore") {
        vulkan::SetVulkanTestFault(ErrorCategory::DeviceLost, 1);
        interrupted = true;
        return false;
      }
      if (stop == Stop::Cancel && counters.submits > first_submit) {
        interrupted = true;
        return true;
      }
      return false;
    };
    service.EnqueueExportTask(task);
    std::promise<std::shared_ptr<std::vector<ExportResult>>> done;
    auto                                                     future = done.get_future();
    int            starts = 0, finishes = 0, downloaded = 0;
    ExportProgress progress;
    service.ExportAll(
        [&](const ExportProgress& p) {
          if (p.task_started_) ++starts;
          if (p.task_finished_) {
            ++finishes;
            progress = p;
          }
        },
        [&](auto results) { done.set_value(results); }, [&] { ++downloaded; });
    ASSERT_EQ(future.wait_for(120s), std::future_status::ready);
    const auto results = future.get();
    vulkan::ClearVulkanTestFault();
    ASSERT_EQ(results->size(), 1u);
    const auto& result = results->front();
    ASSERT_TRUE(saw_swap) << result.message_;
    EXPECT_EQ(starts, 1);
    EXPECT_EQ(finishes, 1);
    EXPECT_EQ(progress.completed_, 1u);
    EXPECT_EQ(progress.task_failed_stage_, result.failed_stage_);
    EXPECT_EQ(progress.task_message_, result.message_);
    EXPECT_EQ(progress.failed_, stop == Stop::RestoreFailure ? 1u : 0u);
    EXPECT_EQ(result.success_, stop == Stop::None) << result.message_;
    EXPECT_EQ(downloaded, stop == Stop::None ? 1 : 0);
    if (stop == Stop::None) {
      auto file = OIIO::ImageInput::open(path.string());
      ASSERT_TRUE(file);
      EXPECT_EQ(file->spec().width, side);
      EXPECT_EQ(file->spec().height, side);
      cv::Mat pixels(side, side, CV_32FC3);
      ASSERT_TRUE(file->read_image(0, 0, 0, 3, OIIO::TypeDesc::FLOAT, pixels.data));
      EXPECT_TRUE(cv::checkRange(pixels, true, nullptr, 0, 1.001));
    } else {
      EXPECT_TRUE(interrupted);
      EXPECT_TRUE(std::filesystem::is_empty(folder));
      if (stop == Stop::Cancel) {
        EXPECT_EQ(result.failed_stage_, "cancelled") << result.message_;
        EXPECT_TRUE(result.message_.empty());
      } else {
        EXPECT_EQ(result.failed_stage_, "render");
        EXPECT_NE(result.message_.find("VK_ERROR_DEVICE_LOST"), std::string::npos)
            << result.message_;
      }
    }
    other            = {};
    const auto usage = manager.InspectDeviceLocal();
    EXPECT_EQ(usage.pending, 0u);
    EXPECT_EQ(usage.pending_host, 0u);
    EXPECT_EQ(usage.pending_swap, 0u);
    EXPECT_EQ(usage.held_swap, 0u);
  }
  pipelines->ReleaseEditorLease(element);
}
}  // namespace
}  // namespace altraw
