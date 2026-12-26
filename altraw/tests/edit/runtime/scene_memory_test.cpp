//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/scene_memory.hpp"

#include <gtest/gtest.h>

#include <algorithm>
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
#include "edit/runtime/vulkan/vulkan_renderer.hpp"
#include "mixer_test_support.hpp"
#include "multi_grade_runtime_test_support.hpp"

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
}  // namespace
}  // namespace altraw
