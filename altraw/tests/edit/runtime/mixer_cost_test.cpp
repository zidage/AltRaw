//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../graph/grade_owned_mask_support.hpp"
#include "edit/runtime/bound_scene.hpp"
#include "edit/runtime/vulkan/vulkan_memory_events.hpp"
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

#ifdef ALTRAW_MEASURE_MIXER_COST
// Rebind after timing. A warm exposure edit starts at the cached Develop image.
// Each pointwise Grade, contribution, reduction and display step records one dispatch.
void CheckWork(VulkanRenderDevice& device, const ExecutionPlan& plan, const PipelineDocument& doc,
               std::uint64_t dispatches, std::size_t cold_slots, bool spare_pressure) {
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
  const auto retained = spare_pressure ? bound.SlotCount() : slots;
  EXPECT_EQ(retained, workspace.SceneWork().MemberCount()) << DescribeFrameWork(plan, cold.Work());
  EXPECT_EQ(slots, workspace.SceneWork().AllocationCount());
  EXPECT_EQ(slots * plan.scene_bytes, workspace.SceneWork().PeakBytes());
  EXPECT_EQ(retained * plan.scene_bytes, workspace.SceneWork().CurrentBytes());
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
#endif

/// Cycle through the same set of views and masks. Check every frame against the capacity
/// reached during warm-up. Repeating a view must not spill any managed value.
TEST_F(MixerCost, InteractiveEditsDoNotAccumulateCopies) {
  auto doc = Workload(2, "nested");
  gpu_dag_test::EnsureTestCameraProfile(doc);
  for (auto id : {"branch0", "branch1"})
    grade_mask_test::AddMask(*multi_grade_test::GradeNode(doc, id),
                             grade_mask_test::MakeRadialMask(MaskId{id}));
  doc.MarkTopologyChanged();
  const auto         input = Input({129, 97});
  auto               plan  = GraphCompiler::Compile(doc, input.CompileSource(), {});
  VulkanRenderDevice device;
  auto&              ws       = device.Workspace();
  auto&              backend  = ws.Device();
  std::size_t        capacity = 0, members = 0;
  std::uint64_t      allocations = 0, waits = 0;
  const auto         start = Clock::now();
  for (int i = 0; i < 1000; ++i) {
    SCOPED_TRACE(i);
    const auto id = i % 2 ? "branch0" : "branch1";
    Exposure(doc, NodeId{id}).SetValue(0.05f * (1 + (i / 2) % 5));
    PipelineApplyRequest request;
    if (i % 4 >= 2) request.geometry.view.visible_rect_in_edit_space = {0.25f, 0.25f, 0.5f, 0.5f};
    request.geometry.resolution.max_edge = i % 8 >= 4 ? 48 : 0;
    request.mask_coverage_probe          = MaskCoverageProbe{NodeId{id}, MaskId{id}};
    MaskCoverageProbeRecord<VulkanBackend> probe{*request.mask_coverage_probe};
    GraphCompiler::BindFrameGeometry(plan, doc, request.geometry, {.probe = &probe.probe});
    std::array<VulkanMemoryEvent, 256> events;
    VulkanMemoryEvents                 record(events);
    backend.ResetCounters();
    backend.ResetPeakBytes();
    const auto output = device.Execute(
        plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
        ResultPersistenceScope::AllCurrentResults, &probe, nullptr, nullptr, nullptr, &request);
    device.WaitIdle();
    ASSERT_NE(probe.target, nullptr);
    ASSERT_EQ(output, plan.display_output);
    ASSERT_LE(record.Count(), events.size());
    for (std::size_t j = 0; j < record.Count(); ++j)
      ASSERT_TRUE(events[j].kind != VulkanMemoryEvent::Kind::Download &&
                  events[j].kind != VulkanMemoryEvent::Kind::Restore);
    ASSERT_EQ(backend.FrameSwapPeak(), 0u);
    ASSERT_EQ(device.CommandContext().SubmittedBatchCount(), 0u);
    if (i < 40) {
      capacity = std::max(capacity, backend.PeakLiveBytes());
      members  = std::max(members, ws.SceneWork().MemberCount());
    } else {
      ASSERT_LE(backend.PeakLiveBytes(), capacity);
      ASSERT_LE(ws.SceneWork().MemberCount(), members);
      allocations += backend.BufferCreateCount() + backend.TextureCreateCount();
      waits += backend.WaitCount();
    }
  }
  std::cout << "1000 frames capacity=" << capacity << " members=" << members
            << " warm creations=" << allocations << " waits=" << waits
            << " ms=" << Milliseconds(start) << '\n';
  ws.ReleaseSessionResources();
  EXPECT_EQ(ws.SceneWork().CurrentBytes(), 0u);
  EXPECT_EQ(ws.Images().PublishedCount(), 0u);
}

TEST_F(MixerCost, MixerBranchCountsReportPeakStorage) {
#ifndef ALTRAW_MEASURE_MIXER_COST
  GTEST_SKIP() << "Use Release for the two full sensor workloads";
#else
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
#endif
}

}  // namespace
}  // namespace altraw::scene_cost
