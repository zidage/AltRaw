//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/scene_memory.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <set>
#include <string>

#include "../graph/grade_owned_mask_support.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/operators/models/sharpen_model.hpp"
#include "edit/runtime/ai_mask_coverage_work.hpp"
#include "edit/runtime/compiled_mask_stack.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/render_memory_plan.hpp"
#include "edit/runtime/vulkan/vulkan_renderer.hpp"
#include "mixer_test_support.hpp"
#include "multi_grade_runtime_test_support.hpp"
#include "render_memory_test_support.hpp"

namespace altraw {
namespace {
using namespace mixer_test;
using enum InputAction;

auto Requirements(const InputAllocation& a) -> InputRequirements { return {a.bytes, 1, 1}; }

void Expose(PipelineDocument& doc, const std::string& id) {
  multi_grade_test::GradeAdjustment<ExposureModel>(doc, NodeId{id}, type_ids::Exposure())
      .SetValue(0.25f);
}

auto Mixer(int count, bool nested = false) -> PipelineDocument {
  Branches            b;
  std::vector<PortId> ports;
  for (int i = 0; i < count; ++i) {
    const auto name = "branch" + std::to_string(i);
    b.Grade(name.c_str()).SetMix(0.5f);
    Expose(b.doc, name);
    ports.emplace_back(name);
  }
  if (nested) b.Mixer("inner", {{"direct", "grade.primary"}, {"child", "branch0"}});
  b.doc.Graph().AddNode(std::make_unique<MixerNodeModel>(
      NodeId{"mix"}, std::move(ports), nested ? std::optional{LayerMode::Normal} : std::nullopt));
  for (int i = 0; i < count; ++i) {
    const auto name = "branch" + std::to_string(i);
    b.Connect(nested && !i ? "inner" : name.c_str(), "mix", name.c_str());
  }
  b.Connect("mix", "drt");
  return std::move(b.doc);
}

auto Entry(const InputMemoryPlan& p) -> const InputMemoryEvent& {
  const auto it = std::ranges::find(p.events, DisplayEntry, &InputMemoryEvent::action);
  if (it == p.events.end()) throw std::runtime_error("No display handoff");
  return *it;
}

auto Count(const InputMemoryPlan& p, std::string_view owner) {
  return std::ranges::count(p.ranges, owner, &InputRange::owner);
}

TEST(SceneMemory, FlatMixersReuseSlotsAtTwoFourAndEightInputs) {
  std::size_t slots = 0;
  for (auto n : {2, 4, 8}) {
    SCOPED_TRACE(n);
    auto       doc    = Mixer(n);
    const auto plan   = GraphCompiler::Compile(doc, kSource, {});
    const auto result = DescribeSceneMemory(plan, doc, {}, Requirements);
    ASSERT_TRUE(result.plan) << result.reason;
    const auto& p     = *result.plan;
    const auto& entry = Entry(p);
    if (!slots) slots = entry.scene_members;
    EXPECT_EQ(entry.scene_members, slots);
    EXPECT_EQ(entry.scene_bytes, slots * plan.scene_bytes);
    EXPECT_EQ(Count(p, "Mixer status"), 1);
    EXPECT_EQ(Count(p, "Mixer readback"), 1);
    std::map<std::size_t, std::size_t> owners;
    std::set<std::size_t>              reads;
    std::optional<std::size_t>         step;
    int                                reductions = 0, writes = 0;
    for (const auto& e : p.events) {
      if (e.step != step) {
        reads.clear();
        step = e.step;
      }
      if (e.action == Read && e.range && e.value) {
        if (owners.contains(*e.range)) EXPECT_EQ(owners.at(*e.range), *e.value);
        reads.insert(*e.range);
      }
      if (e.action != Bind || !e.member) continue;
      ASSERT_TRUE(e.range && e.value);
      EXPECT_FALSE(reads.contains(*e.range));
      owners[*e.range] = *e.value;
      ++writes;
      if (e.stage == "ParallelMix") {
        EXPECT_EQ(reads.size(), 3u);
        ++reductions;
      }
    }
    EXPECT_EQ(reductions, n - 1);
    EXPECT_EQ(owners.size(), slots);
    EXPECT_GT(writes, slots);
  }
}

TEST(SceneMemory, ColdNestedMemberStaysWarmOnlyWhenAffordable) {
  auto       doc  = Mixer(2, true);
  const auto plan = GraphCompiler::Compile(doc, kSource, {});
  const auto cold = DescribeSceneMemory(plan, doc, {}, Requirements);
  ASSERT_TRUE(cold.plan) << cold.reason;
  const auto          members = Entry(*cold.plan).scene_members;
  SceneMemoryBindings bindings;
  bindings.lease = [&](const auto& out) -> std::optional<std::uint64_t> {
    if (out.value == plan.develop_output) return 17;
    return {};
  };
  bindings.capacity = [&](SceneWorkMember m) {
    return static_cast<std::size_t>(m) < members ? plan.scene_bytes : 0;
  };
  const auto warm     = DescribeSceneMemory(plan, doc, {}, Requirements, bindings);
  bindings.keep_spare = false;
  const auto limited  = DescribeSceneMemory(plan, doc, {}, Requirements, bindings);
  ASSERT_TRUE(warm.plan && limited.plan) << warm.reason << limited.reason;
  EXPECT_EQ(Entry(*warm.plan).scene_members, members);
  EXPECT_EQ(Entry(*limited.plan).scene_members + 1, members);
  EXPECT_EQ(Entry(*warm.plan).held.device, Entry(*limited.plan).held.device + plan.scene_bytes);
  EXPECT_EQ(Count(*warm.plan, "Warm scene member"), members);
  EXPECT_EQ(Count(*warm.plan, "Published image"), 1);
}

TEST(SceneMemory, ProbeAndMaskAliasesKeepTheirLastReader) {
  Branches b;
  b.Grade("prefix");
  b.Grade("alias", "prefix").SetMix(0);
  auto& grade = b.Grade("masked", "alias");
  grade_mask_test::AddMask(grade, grade_mask_test::MakeRadialMask(MaskId{"leaf"}));
  b.Grade("other");
  b.Mixer("mix", {{"a", "masked"}, {"b", "other"}});
  b.Connect("mix", "drt");
  Expose(b.doc, "prefix");
  Expose(b.doc, "masked");
  const auto           plan = GraphCompiler::Compile(b.doc, kSource, {});
  const NodeId         id{"masked"};
  const auto           leaf = MaskSourceValue(id, MaskId{"leaf"});
  PipelineApplyRequest request;
  request.role                = ExecutorRole::Batch;
  request.mask_coverage_probe = MaskCoverageProbe{id, MaskId{"leaf"}};
  request.pipeline_point_sample =
      PipelinePointSampleRequest{PipelineSampleStage::GradeInput, id, 0.5f, 0.5f};
  SceneMemoryBindings bindings;
  bindings.lease = [&](const auto& out) -> std::optional<std::uint64_t> {
    if (out.value == leaf) return 41;
    return {};
  };
  const auto result = DescribeSceneMemory(plan, b.doc, request, Requirements, bindings);
  ASSERT_TRUE(result.plan) << result.reason;
  const auto& p = *result.plan;
  EXPECT_EQ(Count(p, "Published image"), 1);
  EXPECT_EQ(Count(p, "Mask coverage"), 0);
  EXPECT_EQ(Count(p, "Coverage display"), 1);
  EXPECT_EQ(Count(p, "Sample sums"), 1);
  EXPECT_EQ(Entry(p).scene_members, 2U);
  const auto alias = std::ranges::find(p.events, Alias, &InputMemoryEvent::action);
  ASSERT_NE(alias, p.events.end());
  ASSERT_TRUE(alias->range);
  EXPECT_EQ(p.ranges[*alias->range].owner, "Published image");
  const auto drt = std::ranges::find(p.events, DisplayEntry, &InputMemoryEvent::action);
  EXPECT_TRUE(std::any_of(drt, p.events.end(), [&](const auto& e) {
    return e.stage == "Observations" && e.action == Read && e.range == alias->range;
  }));
  EXPECT_FALSE(std::ranges::any_of(
      p.events, [&](const auto& e) { return e.action == Release && e.range == alias->range; }));
  EXPECT_EQ(p.events.back().scene_bytes, 0U);
}

TEST(SceneMemory, GradeScratchAndMaskFeatherRemainUntilCompletion) {
  auto  doc     = Mixer(2);
  auto& grade   = *multi_grade_test::GradeNode(doc, "branch0");
  auto  ai      = grade_mask_test::MakeAiSegmentationSource();
  ai.descriptor = AiMaskCandidateDescriptor(ai.analysis_extent);
  grade_mask_test::AddMask(grade, grade_mask_test::MakeAiSegmentationMask(MaskId{"face"}, ai));
  multi_grade_test::GradeAdjustment<GradeSharpenModel>(doc, grade.Id(), type_ids::GradeSharpen())
      .ApplyUpdate({.amount = 50.f, .radius = 2.f});
  PipelineApplyRequest request;
  request.role      = ExecutorRole::Batch;
  const auto plan   = GraphCompiler::Compile(doc, kSource, {});
  const auto result = DescribeSceneMemory(plan, doc, request, Requirements);
  ASSERT_TRUE(result.plan) << result.reason;
  const auto& p = *result.plan;
  EXPECT_EQ(Count(p, "Feather rows"), 1);
  EXPECT_EQ(Count(p, "Expand"), 1);
  for (auto name : {"Sharpen rows", "Feather weights"}) {
    const auto it = std::ranges::find(p.ranges, name, &InputRange::owner);
    ASSERT_NE(it, p.ranges.end()) << name;
    const auto id   = it - p.ranges.begin();
    bool       used = false, complete = false, released = false;
    for (const auto& e : p.events) {
      if (e.range == id && e.action == LastUse) used = true;
      if (used && e.action == Complete) complete = true;
      if (e.range == id && e.action == Release) {
        EXPECT_TRUE(complete);
        released = true;
      }
    }
    EXPECT_TRUE(released);
  }
}

TEST(SceneMemory, ColdInputContinuesThroughMixerAndReportsMissingMaskRequirements) {
  auto doc = Mixer(2);
  gpu_dag_test::EnsureTestCameraProfile(doc);
  const auto           input = RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(65, 48),
                                                             gpu_dag_test::FullSensor(65, 48));
  VulkanRenderer       renderer(ExecutorRole::Batch);
  PipelineApplyRequest request;
  request.role                        = ExecutorRole::Batch;
  request.geometry.resolution.quality = RenderQuality::Export;
  const auto result = renderer.InspectInputMemory(doc, input, request, {}, Requirements, true);
  ASSERT_TRUE(result.plan) << result.reason;
  const auto& p = *result.plan;
  EXPECT_EQ(Count(p, "AP1"), 1);
  EXPECT_EQ(Entry(p).scene_members, 1U);
  EXPECT_GT(Entry(p).held.retained, 0U);
  EXPECT_EQ(p.events.back().scene_members, 0U);
  const auto invalid = renderer.InspectInputMemory(
      doc, input, request, {},
      [](const auto& a) {
        return a.storage == InputStorage::R8 ? InputRequirements{} : Requirements(a);
      },
      true);
  EXPECT_FALSE(invalid.plan);
  EXPECT_EQ(invalid.owner, "Unused mask binding");
  EXPECT_FALSE(invalid.reason.empty());
}

TEST(SceneMemory, PlacementReplaysTheExportFromPreparedPixelsThroughReadback) {
  for (bool probe : {false, true}) {
    auto doc = Mixer(2, true);
    gpu_dag_test::EnsureTestCameraProfile(doc);
    const auto     input = RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(65, 48),
                                                         gpu_dag_test::FullSensor(65, 48));
    VulkanRenderer renderer(ExecutorRole::Batch);
    PipelineApplyRequest request;
    request.role                        = ExecutorRole::Batch;
    request.geometry.resolution.quality = RenderQuality::Export;
    request.require_host_output         = true;
    if (probe) {
      auto& grade = *multi_grade_test::GradeNode(doc, "branch0");
      grade_mask_test::AddMask(grade, grade_mask_test::MakeRadialMask(MaskId{"leaf"}));
      request.mask_coverage_probe = MaskCoverageProbe{NodeId{"branch0"}, MaskId{"leaf"}};
    }
    const auto description =
        renderer.InspectInputMemory(doc, input, request, {}, Requirements, true);
    ASSERT_TRUE(description.plan) << description.reason;
    const auto& trace = *description.plan;
    ASSERT_EQ(trace.events.back().stage, "Download");
    vulkan::test::SimulatedAdapter adapter(vulkan::RenderMemoryManager::CreateHost(1ULL << 24));
    constexpr std::uint64_t        capacity = 1ULL << 30;
    adapter.limits.heaps[0]                 = {capacity, capacity, 0, 0};
    adapter.limits.heaps[1]                 = {capacity, capacity, 0, 0, true};
    adapter.limits.host                     = {capacity, capacity, 0};
    std::array                usage{adapter.manager.Inspect(0), adapter.manager.Inspect(1)};
    const RenderMemoryRequest memory{trace, usage, [](const InputRange& r) {
                                       const auto kind    = r.allocation.storage;
                                       const bool staging = kind == InputStorage::Upload ||
                                                            kind == InputStorage::Download;
                                       return RenderBacking{staging ? 1u : 0u, r.capacity, true,
                                                            RenderCopyLayout{r.allocation.bytes}};
                                     }};
    const auto                p = PlanRenderMemory(memory);
    ASSERT_EQ(p.status, RenderPlacement::Fits) << p.reason << " at " << p.event << " " << p.owner;
    EXPECT_TRUE(p.actions.empty());
    EXPECT_EQ(p.peak.planned.bytes, trace.events[trace.device_peak].held.device);
    EXPECT_EQ(p.peak.host.bytes, trace.events[trace.host_peak].held.host);
    EXPECT_LT(p.peak.without_swap.bytes, p.peak.planned.bytes);
    usage[0].headroom = p.peak.without_swap.bytes;
    const auto lean   = PlanRenderMemory(memory);
    ASSERT_EQ(lean.status, RenderPlacement::Fits) << lean.reason << " at " << lean.event;
    EXPECT_FALSE(lean.actions.empty());
    EXPECT_EQ(lean.peak.planned.bytes, p.peak.without_swap.bytes);
    EXPECT_EQ(lean.peak.swap.bytes, 0);
    EXPECT_EQ(ReplayRenderMemory(memory, lean.actions).status, RenderPlacement::Fits);
    usage[0].headroom = p.peak.without_swap.bytes - 1;
    const auto tight  = PlanRenderMemory(memory);
    ASSERT_EQ(tight.status, RenderPlacement::UsesSwap)
        << tight.reason << " at " << tight.event << " " << tight.owner << " "
        << p.peak.mandatory.bytes << " / " << p.peak.without_swap.bytes;
    EXPECT_GT(tight.peak.bytes_out, 0);
    EXPECT_EQ(tight.peak.bytes_out, tight.peak.bytes_in);
    EXPECT_LE(tight.peak.planned.bytes, *usage[0].headroom);
    EXPECT_EQ(ReplayRenderMemory(memory, tight.actions).status, RenderPlacement::UsesSwap);
    const std::string label = probe ? "probe_" : "scene_";
    RecordProperty(label + "without_swap", std::to_string(p.peak.without_swap.bytes));
    RecordProperty(label + "mandatory", std::to_string(p.peak.mandatory.bytes));
    RecordProperty(label + "planned", std::to_string(tight.peak.planned.bytes));
    RecordProperty(label + "swap", std::to_string(tight.peak.swap.bytes));
    usage[0].headroom  = p.peak.mandatory.bytes - 1;
    const auto blocked = PlanRenderMemory(memory);
    EXPECT_EQ(blocked.status, RenderPlacement::DeviceLimit);
    EXPECT_EQ(blocked.evidence, PlacementEvidence::MandatorySet);
    EXPECT_EQ(blocked.deficit, 1);
    EXPECT_TRUE(blocked.actions.empty());
  }
}
}  // namespace
}  // namespace altraw
