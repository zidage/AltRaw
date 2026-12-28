//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "edit/runtime/bound_scene.hpp"
#include "mixer_test_support.hpp"
#include "scene_cost_support.hpp"

namespace altraw::scene_cost {
namespace {

class MixerCost : public vulkan_workspace_test::VulkanWorkspaceFixture {};

auto Workload(int count, const std::string& kind) -> PipelineDocument {
  if (count == 0) {
    auto doc = CreateDefaultPipelineDocument();
    multi_grade_test::AddCleanGradesBeforeDrt(doc, {"first", "second"});
    Exposure(doc, NodeId{"first"}).SetValue(0.25f);
    Exposure(doc, NodeId{"second"}).SetValue(-0.25f);
    return doc;
  }
  mixer_test::Branches b;
  std::vector<PortId>  ports;
  for (int i = 0; i < count; ++i) {
    auto id = "branch" + std::to_string(i);
    b.Grade(id.c_str()).SetMix(0.5f);
    Exposure(b.doc, NodeId{id}).SetValue(i % 2 ? -0.25f : 0.25f);
    ports.emplace_back(id);
  }
  std::optional<LayerMode> mode;
  if (kind == "normal" || kind == "nested") mode = LayerMode::Normal;
  if (kind == "color") mode = LayerMode::Color;
  if (kind == "nested") {
    // Keep the number of adjusted leaves constant, even with only two branches.
    b.Mixer("inner", {{"original", "grade.primary"}, {"correction", "branch0"}});
  }
  b.doc.Graph().AddNode(std::make_unique<MixerNodeModel>(NodeId{"mix"}, std::move(ports), mode));
  for (int i = 0; i < count; ++i) {
    auto id = "branch" + std::to_string(i);
    b.Connect(i == 0 && kind == "nested" ? "inner" : id.c_str(), "mix", id.c_str());
  }
  b.Connect("mix", "drt");
  return std::move(b.doc);
}

// Rebind after timing. A warm exposure edit starts at the cached Develop image.
// Each pointwise Grade, contribution, reduction and display step records one dispatch.
void CheckWork(VulkanRenderDevice& device, const ExecutionPlan& plan, const PipelineDocument& doc,
               std::uint64_t dispatches, std::size_t cold_slots) {
  auto&            workspace = device.Workspace();
  const BoundScene bound(workspace.Parameters(), plan, doc, nullptr, nullptr, nullptr, true, true,
                         [&](const auto& output) { return output.value == plan.develop_output; });
  const auto&      work = bound.Work();
  EXPECT_EQ(dispatches, work.steps.size()) << DescribeFrameWork(plan, work);
  EXPECT_EQ(work.lease_bytes, plan.scene_bytes);
  const BoundScene cold(workspace.Parameters(), plan, doc, nullptr, nullptr, nullptr, true, true,
                        {});
  EXPECT_EQ(cold_slots, cold.SlotCount());
  const auto slots = std::max(cold.SlotCount(), bound.SlotCount());
  EXPECT_EQ(slots, workspace.SceneWork().MemberCount()) << DescribeFrameWork(plan, cold.Work());
  EXPECT_EQ(slots, workspace.SceneWork().AllocationCount());
  EXPECT_EQ(slots * plan.scene_bytes, workspace.SceneWork().CurrentBytes());
  if (plan.grade_nodes.size() == 3 && !plan.Contains(GpuPassKind::GradeMix)) {
    EXPECT_EQ(slots, 2U);
    EXPECT_EQ(dispatches, 4U);
  }
  EXPECT_EQ(work.reserved_bytes, work.work_slots.size() * plan.scene_bytes);
  std::size_t leaves = 0;
  for (std::size_t step = 0; step < work.steps.size(); ++step) {
    std::size_t live = 0;
    for (const auto& value : work.values) {
      if (value.kind == CompiledValueKind::Contribution && value.first <= step &&
          step <= value.last &&
          plan.passes.at(work.steps.at(value.first).pass).kind == GpuPassKind::GradeMix)
        ++live;
    }
    leaves = std::max(leaves, live);
  }
  EXPECT_LE(leaves, 2U);
  std::cout << "schedule slots=" << cold.SlotCount() << '/' << bound.SlotCount()
            << " reserved=" << work.reserved_bytes << " live=" << work.peak_live_bytes
            << " lease=" << work.lease_bytes << " leaves=" << leaves << std::endl;
}

TEST_F(MixerCost, MixerBranchCountsReportPeakStorage) {
#ifndef NDEBUG
  GTEST_SKIP() << "Use Release for the two full sensor workloads";
#endif
  for (auto size : kSources) {
    const auto input = Input(size);
    for (const std::string kind : {"serial", "parallel", "normal", "color", "nested"}) {
      for (int count : {0, 2, 4, 8}) {
        if ((count == 0) != (kind == "serial")) continue;
        auto doc = Workload(count, kind);
        gpu_dag_test::EnsureTestCameraProfile(doc);
        for (bool full : {false, true}) {
          Measure(
              kind + std::to_string(count), size, doc, full,
              [&] { return GraphCompiler::CompileStatic(doc, input.CompileSource()); },
              [&](VulkanRenderDevice& device, const ExecutionPlan& plan) {
                return device.Execute(plan, input, doc);
              },
              CheckWork);
          if (HasFailure()) return;
        }
      }
    }
  }
}

}  // namespace
}  // namespace altraw::scene_cost
