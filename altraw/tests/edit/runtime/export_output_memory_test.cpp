//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>

#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/pipeline/pipeline_executor.hpp"
#include "edit/runtime/input_memory.hpp"
#include "edit/runtime/vulkan/vulkan_staging_buffers.hpp"
#include "io/image/export_recipe.hpp"
#include "renderer/pipeline_task.hpp"

namespace altraw {
namespace {
TEST(ExportOutputMemory, ResizeDoesNotShrinkTheRenderEstimate) {
  constexpr Extent2D full{640, 481};
  auto               doc = CreateDefaultPipelineDocument();
  gpu_dag_test::EnsureTestCameraProfile(doc);
  const auto input =
      RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(full.width, full.height),
                                    gpu_dag_test::FullSensor(full.width, full.height));
  PipelineTask task;
  task.pipeline_executor_                 = std::make_shared<PipelineExecutor>(ExecutorRole::Batch);
  task.options_.render_desc_.render_type_ = RenderType::FULL_RES_EXPORT;
  std::optional<InputBytes> previous;
  for (int edge : {80, 320}) {
    ExportRecipe recipe;
    recipe.resize_.mode_             = ExportResizeMode::LONG_EDGE_PIXELS;
    recipe.resize_.long_edge_pixels_ = edge;
    const auto size                  = ResolveExportResolution(recipe.resize_, {640, 481});
    ASSERT_TRUE(size.success_);
    EXPECT_EQ(size.pixels_.width_, edge);
    task.options_.render_desc_.max_edge_ = edge;
    task.options_.export_output_color_   = recipe.output_color_;
    const auto request                   = task.MakeApplyRequest();
    ASSERT_TRUE(request.require_host_output);
    const auto result = DescribeInputMemory(
        doc, input, request, [](const auto& a) { return InputRequirements{a.bytes, 1, 1}; },
        nullptr, {}, 0, false, DefaultLutResourceResolver().get());
    ASSERT_TRUE(result.plan) << result.owner << result.reason;
    const auto& p = *result.plan;
    EXPECT_EQ(p.render, full);
    EXPECT_EQ(p.output, full);
    EXPECT_TRUE(p.banded_download_bound);
    const auto& end = p.events.back();
    ASSERT_EQ(end.action, InputAction::Write);
    const auto& host = p.ranges.at(end.range.value());
    EXPECT_EQ(host.allocation.storage, InputStorage::Host);
    EXPECT_EQ(host.capacity, 640ULL * 481 * 16);
    std::uint64_t download = 0;
    for (const auto& range : p.ranges)
      if (range.allocation.storage == InputStorage::Download) download += range.capacity;
    EXPECT_EQ(download, 2 * VulkanStagingBuffers::kMinChunkBytes);
    EXPECT_GE(end.held.staging, download);
    EXPECT_GE(end.held.host, end.held.staging + host.capacity);
    const auto last = std::ranges::find_if(p.events, [](const auto& e) {
      return e.stage == "Download" && e.action == InputAction::LastUse;
    });
    ASSERT_NE(last, p.events.end());
    EXPECT_EQ(p.ranges.at(last->range.value()).owner, "Display");
    EXPECT_NE(std::find_if(last, p.events.end(),
                           [](const auto& e) { return e.action == InputAction::Complete; }),
              p.events.end());
    if (previous) {
      EXPECT_EQ(end.held.host, previous->host);
      EXPECT_EQ(end.held.device, previous->device);
    }
    previous = end.held;
  }
}
}  // namespace
}  // namespace altraw
