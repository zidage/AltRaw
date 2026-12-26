//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>

#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/operators/models/scalar_operator_model.hpp"
#include "edit/operators/models/sharpen_model.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/scene_memory.hpp"
#include "edit/runtime/vulkan/vulkan_pass_encoder.hpp"
#include "mixer_test_support.hpp"
#include "multi_grade_runtime_test_support.hpp"
#include "vulkan/vulkan_context.hpp"
#include "vulkan_film_print_test_support.hpp"
#include "vulkan_pass_test_support.hpp"

namespace altraw {
namespace {
using namespace vulkan_film_print_test;
using namespace vulkan_pass_test;

TEST_F(VulkanFilmPrintTest, ExportRetiresDeadMembersBeforeFilmPrint) {
  constexpr unsigned kWidth = 65, kHeight = 48;
  const auto input = RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(kWidth, kHeight),
                                                   gpu_dag_test::FullSensor(kWidth, kHeight));
  auto       doc   = mixer_test::Pair(LayerMode::Normal);
  gpu_dag_test::EnsureTestCameraProfile(doc);
  multi_grade_test::GradeAdjustment<ExposureModel>(doc, NodeId{"a"}, type_ids::Exposure())
      .SetValue(0.5f);
  multi_grade_test::GradeAdjustment<ExposureModel>(doc, NodeId{"b"}, type_ids::Exposure())
      .SetValue(-0.5f);
  doc.Drt()->Params().ApplyUpdate({.method = DrtMethod::FilmPrint});
  auto& sharpen =
      dynamic_cast<SharpenModel&>(*doc.Drt()->FindAdjustmentByType(type_ids::Sharpen()));
  sharpen.SetAmount(50.f);
  sharpen.SetRadius(2.f);
  PipelineApplyRequest request;
  request.role                        = ExecutorRole::Batch;
  request.geometry.resolution.quality = RenderQuality::Export;
  const auto         plan = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
  VulkanRenderDevice device;
  auto&              ws      = device.Workspace();
  auto&              backend = ws.Device();
  auto&              manager = vulkan::VulkanContext::Instance().RenderMemory();
  backend.SetKeepFreedMemory(true);
  const auto initial   = manager.DeviceLocalBudget();
  const auto predicted = DescribeSceneMemory(plan, doc, request, VulkanInputRequirements);
  ASSERT_TRUE(predicted.plan) << predicted.reason;
  EXPECT_EQ(manager.DeviceLocalBudget().allocator_bytes, initial.allocator_bytes);
  EXPECT_EQ(backend.SubmitCount(), 0U);
  const auto& events = predicted.plan->events;
  const auto  entry =
      std::ranges::find(events, InputAction::DisplayEntry, &InputMemoryEvent::action);
  ASSERT_NE(entry, events.end());
  EXPECT_EQ(entry->scene_members, 1U);
  EXPECT_EQ(entry->scene_bytes, plan.scene_bytes);
  const auto peak = std::ranges::max(events, {}, &InputMemoryEvent::scene_members).scene_members;
  ASSERT_GT(peak, 1U);
  const auto display =
      device.Execute(plan, input, doc, false, TransientAllocationPolicy::ExactRelease);
  device.WaitIdle();
  const auto& stats = device.PassStats();
  EXPECT_EQ(stats.drt_entry_scene_members, entry->scene_members);
  EXPECT_EQ(stats.drt_entry_scene_bytes, entry->scene_bytes);
  EXPECT_EQ(stats.drt_entry_retired_members, peak - 1);
  EXPECT_EQ(ws.SceneWork().MemberCount(), 0U);
  EXPECT_EQ(ws.SceneWork().AllocationCount(), peak + 1);
  const auto pixels = DownloadImage(device, display);
  ExpectFiniteImage("Film Print after Mixer", pixels, kWidth, kHeight);
  ExpectInRange("Film Print after Mixer", pixels, -0.1f, 1.1f);
  const auto kept = backend.KeptMemoryBytes();
  ASSERT_GE(kept, plan.scene_bytes);
  const auto before = manager.DeviceLocalBudget();
  const auto reuse  = backend.KeptMemoryReuseCount();
  {
    auto image = backend.CreateSceneWorkImage(kWidth, kHeight);
    EXPECT_EQ(image.Bytes(), plan.scene_bytes);
    EXPECT_EQ(backend.KeptMemoryReuseCount(), reuse + 1);
    EXPECT_EQ(manager.DeviceLocalBudget().allocator_bytes, before.allocator_bytes);
    EXPECT_EQ(manager.DeviceLocalBudget().block_bytes, before.block_bytes);
  }
  backend.ReleaseKeptMemory();
  const auto after = manager.DeviceLocalBudget();
  EXPECT_EQ(before.allocator_bytes - after.allocator_bytes, kept);
  EXPECT_LE(after.block_bytes, before.block_bytes);
  std::printf("Film Print pool %zu -> %zu bytes, returned %zu VMA bytes, blocks %llu -> %llu\n",
              peak * plan.scene_bytes, entry->scene_bytes, kept, before.block_bytes,
              after.block_bytes);
}

}  // namespace
}  // namespace altraw
