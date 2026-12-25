//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../../support/scene_join.hpp"
#include "../graph/grade_owned_mask_support.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/static_execution_plan_cache.hpp"

namespace altraw {
namespace {

using Pass = GpuPassKind;
using Kind = CompiledValueKind;
constexpr DevelopCompileSource kSource{DevelopInputKind::DirectRgb, {8, 8}, {8, 8}, {8, 8}};

auto Image(const char* id) -> GraphValueId { return {NodeId{id}, PortId{"image"}}; }

/// Construct the exact edges used by each test. Connect Mixer inputs in reverse storage order.
struct Branches {
  PipelineDocument doc = CreateDefaultPipelineDocument();

  Branches() {
    doc.Graph().Disconnect(NodeId{"grade.primary"}, PortId{"image"}, NodeId{"drt"},
                           PortId{"image"});
  }

  void Connect(const char* source, const char* target, const char* port = "image") {
    doc.Graph().Connect(NodeId{source}, PortId{"image"}, NodeId{target}, PortId{port});
  }

  auto Grade(const char* id, const char* source = "grade.primary") -> ColorGradeNodeModel& {
    doc.Graph().AddNode(CreateCleanColorGradeNode(NodeId{id}));
    Connect(source, id);
    return dynamic_cast<ColorGradeNodeModel&>(*doc.Graph().FindNode(id));
  }

  using Inputs = std::initializer_list<std::pair<const char*, const char*>>;
  void Mixer(const char* id, Inputs ports, std::optional<LayerMode> mode = {}) {
    std::vector<PortId> ids;
    for (const auto& port : ports) ids.emplace_back(port.first);
    doc.Graph().AddNode(std::make_unique<MixerNodeModel>(NodeId{id}, std::move(ids), mode));
    for (auto it = std::rbegin(ports); it != std::rend(ports); ++it)
      Connect(it->second, id, it->first);
  }

  auto Compile(const char* result) -> ExecutionPlan {
    Connect(result, "drt");
    return GraphCompiler::CompileStatic(*doc.Freeze(), kSource);
  }
};

auto Find(const ExecutionPlan& plan, Pass kind, const char* owner) -> const GpuPassDesc& {
  for (const auto& pass : plan.passes) {
    if (pass.kind == kind && pass.owner.Value() == owner) return pass;
  }
  throw std::runtime_error(std::string{GpuPassKindName(kind)} + " missing on " + owner);
}

TEST(MixerPlan, StablePortOrderForParallelAndSavedOrderForLayerFeedTheConnectedGrade) {
  for (const bool layer : {false, true}) {
    Branches b;
    b.Grade("skin");
    b.Grade("eyes");
    b.Grade("look");
    b.Mixer("group", {{"z", "skin"}, {"a", "eyes"}, {"reference", "look"}},
            layer ? std::optional{LayerMode::Color} : std::nullopt);
    b.Grade("last", "group");
    const auto plan = b.Compile("last");
    EXPECT_FALSE(plan.Contains(Pass::SceneJoin));
    const auto steps = plan.PassesOfKind(layer ? Pass::LayerMix : Pass::ParallelMix);
    ASSERT_EQ(steps.size(), 2U);
    EXPECT_EQ(steps[0]->inputs.at(0).source, Image("grade.primary"));
    EXPECT_EQ(steps[0]->inputs.at(1).port.Value(), layer ? "branch.z" : "branch.a");
    EXPECT_EQ(steps[0]->inputs.at(1).source.producer.Value(), layer ? "skin" : "eyes");
    EXPECT_EQ(steps[0]->inputs.at(2).source.producer.Value(), layer ? "eyes" : "look");
    EXPECT_EQ(steps[1]->inputs.at(1).source, steps[0]->outputs.at(0).value);
    EXPECT_EQ(steps[1]->inputs.at(2).source.producer.Value(), layer ? "look" : "skin");
    const auto& write = Find(plan, Pass::MixerScene, "group");
    EXPECT_EQ(write.inputs.at(1).source, steps[1]->outputs.at(0).value);
    EXPECT_EQ(write.outputs.at(0).value, Image("group"));
    EXPECT_EQ(Find(plan, Pass::PrimaryColorGrade, "last").inputs.at(0).source, Image("group"));
    EXPECT_EQ(plan.SceneInputForDrt(), Image("last"));
  }
}

TEST(MixerPlan, HiddenAndUnchangedInputsKeepDistinctParticipation) {
  Branches b;
  b.doc.PrimaryGrade()->SetEnabled(false);
  b.Grade("hidden").SetEnabled(false);
  b.Grade("zero").SetMix(0.f);
  b.Grade("identity");
  b.Mixer(
      "group",
      {{"direct", "grade.primary"}, {"off", "hidden"}, {"zero", "zero"}, {"unchanged", "identity"}},
      LayerMode::Normal);
  const auto plan = b.Compile("group");
  EXPECT_EQ(plan.SceneInputForDrt(), Image("group"));
  const auto steps = plan.PassesOfKind(Pass::LayerMix);
  ASSERT_EQ(steps.size(), 3U);
  EXPECT_EQ(steps[0]->inputs.at(0).source, plan.develop_output);
  EXPECT_EQ(steps[0]->inputs.at(1).source,
            Find(plan, Pass::DirectContribution, "grade.primary").outputs.at(0).value);
  EXPECT_EQ(steps[0]->inputs.at(2).source,
            Find(plan, Pass::EmptyContribution, "grade.primary").outputs.at(0).value);
  EXPECT_EQ(plan.FindGrade(NodeId{"hidden"}), nullptr);
  EXPECT_EQ(steps[1]->inputs.at(2).source, Find(plan, Pass::GradeMix, "zero").outputs.at(1).value);
  EXPECT_EQ(steps[2]->inputs.at(2).source,
            Find(plan, Pass::GradeMix, "identity").outputs.at(1).value);
  EXPECT_EQ(plan.PassesOfKind(Pass::GradeAdjust).size(), 2U);
  dynamic_cast<ColorGradeNodeModel&>(*b.doc.Graph().FindNode("zero")).SetMix(1.f);
  EXPECT_FALSE(GraphCompiler::NeedsRecompile(plan, b.doc, kSource));
  EXPECT_THROW((void)GraphCompiler::BindFrameReads(plan, b.doc), std::runtime_error);
}

TEST(MixerPlan, SerialChangesUseThePriorContributionAndTheSameRangeInputAsTheMask) {
  Branches b;
  b.Grade("look");
  b.Grade("hidden", "look").SetEnabled(false);
  auto& skin           = b.Grade("skin", "hidden");
  auto  mask           = grade_mask_test::MakeRadialMask(MaskId{"face"});
  mask.luminance_range = LuminanceRangeModel{0.1f, 0.7f};
  grade_mask_test::AddMask(skin, std::move(mask));
  b.Grade("other");
  b.Mixer("group", {{"a", "skin"}, {"b", "other"}});
  const auto  plan     = b.Compile("group");
  const auto& adjusted = Find(plan, Pass::GradeAdjust, "skin");
  const auto& mix      = Find(plan, Pass::GradeMix, "skin");
  const auto& first    = Find(plan, Pass::GradeMix, "look");
  EXPECT_EQ(adjusted.inputs.at(0).source, Image("look"));
  EXPECT_EQ(Find(plan, Pass::MaskEvaluate, "skin").inputs.at(1).source, Image("look"));
  EXPECT_EQ(adjusted.outputs.at(0).kind, Kind::AdjustedGrade);
  EXPECT_EQ(adjusted.parameters.size(), skin.AdjustmentCount());
  EXPECT_EQ(mix.inputs.at(0).source, Image("look"));
  EXPECT_EQ(mix.inputs.at(1).source, adjusted.outputs.at(0).value);
  EXPECT_EQ(mix.inputs.at(2).source, Image("grade.primary"));
  EXPECT_EQ(mix.inputs.at(3).source, first.outputs.at(1).value);
  EXPECT_EQ(mix.inputs.at(4).source, MaskUnionValue(NodeId{"skin"}));
  EXPECT_EQ(mix.outputs.at(0).value, Image("skin"));
  EXPECT_EQ(mix.outputs.at(1).kind, Kind::Contribution);
  EXPECT_EQ(Find(plan, Pass::ParallelMix, "group").inputs.at(1).source, mix.outputs.at(1).value);
}

TEST(MixerPlan, InnerGroupChangesReferenceOnlyWhenItsSplitDiffers) {
  for (const bool prefix : {false, true}) {
    Branches b;
    if (prefix) b.Grade("prefix");
    const auto* split = prefix ? "prefix" : "grade.primary";
    b.Grade("a", split);
    b.Grade("b", split);
    b.Mixer("inner", {{"p", "a"}, {"q", "b"}});
    b.Grade("after", "inner");
    b.Grade("c");
    b.Mixer("outer", {{"one", "after"}, {"two", "c"}}, LayerMode::Normal);
    const auto  plan  = b.Compile("outer");
    const auto& sum   = Find(plan, Pass::ParallelMix, "inner");
    const auto& after = Find(plan, Pass::GradeMix, "after");
    EXPECT_EQ(sum.inputs.at(0).source, Image(split));
    EXPECT_EQ(after.inputs.at(0).source, Image("inner"));
    EXPECT_EQ(after.inputs.at(2).source, Image("grade.primary"));
    EXPECT_EQ(plan.PassesOfKind(Pass::MixerScene).size(), 2U);
    EXPECT_EQ(plan.Contains(Pass::RebaseContribution), prefix);
    if (prefix) {
      const auto& rebase = Find(plan, Pass::RebaseContribution, "inner");
      EXPECT_EQ(rebase.inputs.at(0).source, Image("grade.primary"));
      EXPECT_EQ(rebase.inputs.at(1).source, Image("prefix"));
      EXPECT_EQ(rebase.inputs.at(2).source,
                Find(plan, Pass::GradeMix, "prefix").outputs.at(1).value);
      EXPECT_EQ(rebase.inputs.at(3).source, sum.outputs.at(0).value);
      EXPECT_EQ(after.inputs.at(3).source, rebase.outputs.at(0).value);
    } else {
      EXPECT_EQ(after.inputs.at(3).source, sum.outputs.at(0).value);
    }
    EXPECT_EQ(Find(plan, Pass::LayerMix, "outer").inputs.at(1).source, after.outputs.at(1).value);
    EXPECT_EQ(Find(plan, Pass::DiffusionFilter, "drt").inputs.at(0).source, Image("outer"));
  }
}

TEST(MixerPlan, TwoReferencesShareTheAdjustmentAndWriteOnlyOneOrdinaryScene) {
  Branches b;
  b.Grade("prefix");
  b.Grade("shared", "prefix");
  b.Grade("near", "prefix");
  b.Grade("far");
  b.Mixer("local", {{"x", "shared"}, {"y", "near"}});
  b.Mixer("wide", {{"x", "shared"}, {"y", "far"}});
  // Observe both groups without adding them together. A product Mixer forbids that overlap.
  b.doc.Graph().AddNode(std::make_unique<test::SceneJoin>(false));
  b.Connect("local", "join", "base");
  b.Connect("wide", "join", "layer");
  b.doc.Graph().Connect(NodeId{"join"}, PortId{"result"}, NodeId{"drt"}, PortId{"image"});
  const std::array observers{SceneOperation{OperatorTypeId{"test.join"}, Pass::SceneJoin}};
  const auto       plan   = GraphCompiler::CompileStatic(*b.doc.Freeze(), kSource, 0, observers);
  const auto&      adjust = Find(plan, Pass::GradeAdjust, "shared");
  const auto&      mix    = Find(plan, Pass::GradeMix, "shared");
  const auto&      extra  = Find(plan, Pass::GradeContribution, "shared");
  EXPECT_EQ(mix.inputs.at(1).source, adjust.outputs.at(0).value);
  EXPECT_EQ(extra.inputs.at(1).source, adjust.outputs.at(0).value);
  EXPECT_EQ(RemainingValueConsumers(plan).Remaining(adjust.outputs.at(0).value), 2U);
  EXPECT_EQ(mix.inputs.at(2).source, Image("grade.primary"));
  EXPECT_EQ(extra.inputs.at(2).source, Image("prefix"));
  EXPECT_EQ(mix.outputs.at(0).value, Image("shared"));
  ASSERT_EQ(extra.outputs.size(), 1U);
  EXPECT_EQ(Find(plan, Pass::ParallelMix, "local").inputs.at(1).source, extra.outputs.at(0).value);
  EXPECT_EQ(Find(plan, Pass::ParallelMix, "wide").inputs.at(1).source, mix.outputs.at(1).value);
}

auto Pair(std::optional<LayerMode> mode, bool reverse = false) -> PipelineDocument {
  Branches b;
  b.Grade("a");
  b.Grade("b");
  if (reverse)
    b.Mixer("group", {{"y", "b"}, {"x", "a"}}, mode);
  else
    b.Mixer("group", {{"x", "a"}, {"y", "b"}}, mode);
  b.Connect("group", "drt");
  return std::move(b.doc);
}

TEST(MixerPlan, ModeValuesStayOnTheFrozenOwnerWhileOrderKindAndEdgesChangeTheKey) {
  StaticExecutionPlanCache cache;
  const auto               doc   = Pair(LayerMode::Normal).Freeze();
  const auto               first = cache.GetOrCompile(*doc, kSource);
  for (const auto mode :
       {LayerMode::Normal, LayerMode::Color, LayerMode::Luminosity, LayerMode::Multiply,
        LayerMode::Add, LayerMode::Screen, LayerMode::SoftLight, LayerMode::Difference}) {
    const auto frozen = Pair(mode).Freeze();
    EXPECT_EQ(dynamic_cast<const MixerNodeModel&>(*frozen->Graph().FindNode("group")).Mode(), mode);
    const auto hit = cache.GetOrCompile(*frozen, kSource);
    EXPECT_EQ(first.static_key, hit.static_key);
    EXPECT_TRUE(hit.Contains(Pass::LayerMix));
  }
  EXPECT_EQ(cache.GetStats().hits, 8U);
  EXPECT_EQ(cache.EntryCount(), 1U);
  const auto reversed = cache.GetOrCompile(*Pair(LayerMode::Normal, true).Freeze(), kSource);
  EXPECT_NE(reversed.static_key, first.static_key);
  EXPECT_EQ(Find(reversed, Pass::LayerMix, "group").inputs.at(1).source.producer, NodeId{"b"});
  const auto parallel = cache.GetOrCompile(*Pair({}).Freeze(), kSource);
  EXPECT_NE(parallel.static_key, first.static_key);
  EXPECT_TRUE(parallel.Contains(Pass::ParallelMix));
  auto  swapped = Pair(LayerMode::Normal);
  auto& graph   = swapped.Graph();
  graph.Disconnect(NodeId{"a"}, PortId{"image"}, NodeId{"group"}, PortId{"x"});
  graph.Disconnect(NodeId{"b"}, PortId{"image"}, NodeId{"group"}, PortId{"y"});
  graph.Connect(NodeId{"a"}, PortId{"image"}, NodeId{"group"}, PortId{"y"});
  graph.Connect(NodeId{"b"}, PortId{"image"}, NodeId{"group"}, PortId{"x"});
  const auto reconnected = cache.GetOrCompile(*swapped.Freeze(), kSource);
  EXPECT_NE(reconnected.static_key, first.static_key);
  EXPECT_EQ(Find(reconnected, Pass::LayerMix, "group").inputs.at(1).source.producer, NodeId{"b"});
  EXPECT_EQ(cache.EntryCount(), 4U);
}

TEST(MixerPlan, ADirectInputCannotInitializeASerialBranchOrRenameItsReference) {
  Branches b;
  b.Grade("skin");
  b.Mixer("group", {{"direct", "grade.primary"}, {"skin", "skin"}}, LayerMode::Normal);
  auto       plan   = b.Compile("group");
  // Define the direct value first, so a failure cannot come from reading it too early.
  const auto direct = plan.passes.begin() + plan.IndexOf(Pass::DirectContribution);
  const auto first  = plan.passes.begin() + plan.IndexOf(Pass::GradeAdjust);
  ASSERT_LT(first, direct);
  std::rotate(first, direct, direct + 1);
  ValidateExecutionPlan(plan);
  auto& mix = plan.passes.at(plan.IndexOf(Pass::GradeMix));
  mix.inputs.at(3).source =
      Find(plan, Pass::DirectContribution, "grade.primary").outputs.at(0).value;
  EXPECT_THROW(ValidateExecutionPlan(plan), std::runtime_error);
  mix.inputs.at(3).source =
      Find(plan, Pass::EmptyContribution, "grade.primary").outputs.at(0).value;
  mix.outputs.at(1).value.output_port = PortId{"runtime.change.develop"};
  auto& layer                         = plan.passes.at(plan.IndexOf(Pass::LayerMix));
  layer.inputs.at(2).source           = mix.outputs.at(1).value;
  EXPECT_THROW(ValidateExecutionPlan(plan), std::runtime_error);
}

TEST(MixerPlan, InvalidContributionCannotReplaceCompiledPlan) {
  StaticExecutionPlanCache cache;
  const auto               valid = Pair({}).Freeze();
  auto                     plan  = cache.GetOrCompile(*valid, kSource);
  auto&                    sum   = plan.passes.at(plan.IndexOf(Pass::ParallelMix));
  // Both values are RGBA32F. Even changing the claimed type must not bypass the operation.
  std::swap(sum.inputs[0].source, sum.inputs[1].source);
  EXPECT_THROW(ValidateExecutionPlan(plan), std::runtime_error);
  std::swap(sum.inputs[0].expected_kind, sum.inputs[1].expected_kind);
  try {
    ValidateExecutionPlan(plan);
    FAIL() << "Accepted a change as the reference";
  } catch (const std::runtime_error& e) {
    for (const auto* word : {"ParallelMix", "group", "reference"})
      EXPECT_NE(std::string{e.what()}.find(word), std::string::npos);
  }
  auto broken = Pair({});
  broken.Graph().Disconnect(NodeId{"b"}, PortId{"image"}, NodeId{"group"}, PortId{"y"});
  EXPECT_THROW((void)cache.GetOrCompile(*broken.Freeze(), kSource), std::runtime_error);
  EXPECT_EQ(cache.GetStats().hits, 0U);
  EXPECT_EQ(cache.EntryCount(), 1U);
  const auto retained = cache.GetOrCompile(*valid, kSource);
  EXPECT_EQ(cache.GetStats().hits, 1U);
  EXPECT_EQ(Find(retained, Pass::ParallelMix, "group").inputs.at(0).source, Image("grade.primary"));
  ValidateExecutionPlan(retained);
}

TEST(MixerPlan, RejectsMissingReadsWrongReferencesRepeatedOutputsAndCrossGradeAdjustments) {
  const auto doc     = Pair(LayerMode::Normal).Freeze();
  const auto rejects = [&](auto mutate) {
    auto  plan = GraphCompiler::CompileStatic(*doc, kSource);
    auto& mix  = plan.passes.at(plan.IndexOf(Pass::GradeMix));
    auto& step = plan.passes.at(plan.IndexOf(Pass::LayerMix));
    mutate(plan, mix, step);
    EXPECT_THROW(ValidateExecutionPlan(plan), std::runtime_error);
  };
  rejects([](auto&, auto& mix, auto&) { mix.inputs.erase(mix.inputs.begin() + 2); });
  rejects([](auto& plan, auto& mix, auto&) { mix.inputs[2].source = plan.develop_output; });
  rejects([](auto& plan, auto&, auto& step) { step.inputs[0].source = plan.develop_output; });
  rejects([](auto&, auto& mix, auto&) { mix.outputs[1] = mix.outputs[0]; });
  rejects([](auto& plan, auto&, auto&) {
    auto& pass            = plan.passes.at(plan.IndexOf(Pass::GradeAdjust));
    pass.parameters.at(0) = AdjustmentInstanceId{"other"};
  });
  rejects([](auto& plan, auto& mix, auto&) {
    for (auto& pass : plan.passes)
      if (pass.kind == Pass::GradeMix && pass.owner != mix.owner) pass.inputs[1] = mix.inputs[1];
  });
  rejects([](auto&, auto&, auto& step) { step.kind = step.instance.kind = Pass::SceneJoin; });
  rejects([](auto&, auto&, auto& step) { step.inputs[1].port = PortId{"accumulator"}; });
  rejects([](auto& plan, auto&, auto& step) {
    auto& final            = plan.passes.at(plan.IndexOf(Pass::MixerScene));
    final.inputs[1].source = step.inputs[1].source;
  });
}

}  // namespace
}  // namespace altraw
