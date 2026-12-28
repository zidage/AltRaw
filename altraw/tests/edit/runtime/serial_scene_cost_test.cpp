//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "scene_cost_support.hpp"

namespace altraw::scene_cost {
namespace {

class SerialSceneCost : public vulkan_workspace_test::VulkanWorkspaceFixture {};

// Keep this caller buildable against the original serial compiler for paired measurements.
TEST_F(SerialSceneCost, DISABLED_ThreeGradesKeepTwoWorkBuffersDuringExposureChanges) {
  for (auto size : kSources) {
    const auto input = Input(size);
    auto       doc   = CreateDefaultPipelineDocument();
    gpu_dag_test::EnsureTestCameraProfile(doc);
    multi_grade_test::AddCleanGradesBeforeDrt(doc, {"first", "second"});
    Exposure(doc, NodeId{"first"}).SetValue(0.25f);
    Exposure(doc, NodeId{"second"}).SetValue(-0.25f);
    for (bool full : {false, true}) {
      Measure(
          "serial", size, doc, full,
          [&] { return GraphCompiler::CompileStatic(doc, input.CompileSource()); },
          [&](VulkanRenderDevice& device, const ExecutionPlan& plan) {
            const auto output = device.Execute(plan, input, doc);
            EXPECT_EQ(device.Workspace().SceneWork().MemberCount(), 2U);
            return output;
          });
    }
  }
}

}  // namespace
}  // namespace altraw::scene_cost
