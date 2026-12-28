//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "../../support/scene_join.hpp"
#include "../graph/grade_owned_mask_support.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/result_content_key.hpp"
#include "edit/runtime/static_execution_plan_cache.hpp"

namespace altraw {
namespace {

const DevelopCompileSource kSource{DevelopInputKind::DirectRgb, {8, 8}, {8, 8}, {8, 8}};
const GraphValueId         kShared{NodeId{"grade.primary"}, PortId{"image"}};
const GraphValueId         kLeft{NodeId{"left"}, PortId{"image"}};
const GraphValueId         kRight{NodeId{"right"}, PortId{"image"}};
const GraphValueId         kJoined{NodeId{"join"}, PortId{"result"}};

auto                       CompileJoin(const PipelineDocument& document) -> ExecutionPlan {
  const std::array operations{SceneOperation{OperatorTypeId{"test.join"}, GpuPassKind::SceneJoin}};
  return GraphCompiler::CompileStatic(*document.Freeze(), kSource, 0, operations);
}

auto JoinPass(const ExecutionPlan& plan) -> const GpuPassDesc& {
  return plan.passes.at(plan.IndexOf(GpuPassKind::SceneJoin));
}

auto MaskedBranches() -> PipelineDocument {
  auto document = test::JoinedDocument();
  for (const auto& id : {kLeft.producer, kRight.producer}) {
    auto& grade = dynamic_cast<ColorGradeNodeModel&>(*document.Graph().FindNode(id));
    auto  mask  = grade_mask_test::MakeRadialMask(MaskId{"range"});
    mask.luminance_range =
        id == kLeft.producer ? LuminanceRangeModel{0.1f, 0.4f} : LuminanceRangeModel{0.6f, 0.9f};
    grade_mask_test::AddMask(grade, std::move(mask));
  }
  return document;
}

TEST(GpuDagBranchJoinPlan, BothBranchesReadTheSameProducer) {
  const auto plan = CompileJoin(MaskedBranches());
  ASSERT_EQ(plan.grade_nodes.size(), 3U);
  EXPECT_EQ(plan.PassesOfKind(GpuPassKind::PrimaryColorGrade).size(), 3U);
  EXPECT_EQ(plan.PassesOfKind(GpuPassKind::MaskEvaluate).size(), 2U);
  EXPECT_EQ(RemainingValueConsumers(plan).Remaining(kShared), 4U);
  for (const auto& id : {kLeft.producer, kRight.producer}) {
    const auto* grade = plan.FindGrade(id);
    ASSERT_NE(grade, nullptr);
    EXPECT_EQ(grade->scene_input, kShared);
    ASSERT_TRUE(grade->mask_stack);
    ASSERT_EQ(grade->mask_stack->sources.size(), 1U);
    EXPECT_EQ(grade->mask_stack->sources.front().range_input, kShared);
    for (const auto& pass : plan.passes) {
      if (pass.owner != id) continue;
      if (pass.kind == GpuPassKind::PrimaryColorGrade) {
        ASSERT_EQ(pass.inputs.size(), 2U);
        EXPECT_EQ(pass.inputs[0].port, PortId{"image"});
        EXPECT_EQ(pass.inputs[0].source, kShared);
        EXPECT_EQ(pass.inputs[1].source, MaskUnionValue(id));
        ASSERT_EQ(pass.parameters.size(), grade->adjustments.size());
        for (std::size_t i = 0; i < pass.parameters.size(); ++i) {
          EXPECT_EQ(pass.parameters[i], grade->adjustments[i].instance_id);
        }
      } else if (pass.kind == GpuPassKind::MaskEvaluate) {
        ASSERT_EQ(pass.inputs.size(), 2U);
        EXPECT_EQ(pass.inputs[0].source, plan.geometry_output);
        EXPECT_EQ(pass.inputs[1].port, PortId{"range"});
        EXPECT_EQ(pass.inputs[1].source, kShared);
      }
    }
  }
}

TEST(GpuDagBranchJoinPlan, DrtReadsTheJoinPort) {
  for (const bool reverse : {false, true}) {
    auto document = test::JoinedDocument(reverse);
    for (const bool reorder : {false, true}) {
      if (reorder) {
        auto& graph = document.Graph();
        graph.RemoveNode(kRight.producer);
        graph.AddNode(CreateCleanColorGradeNode(kRight.producer));
        graph.Connect(kShared.producer, kShared.output_port, kRight.producer, PortId{"image"});
        graph.Connect(kRight.producer, kRight.output_port, kJoined.producer, PortId{"layer"});
      }
      auto        plan = CompileJoin(document);
      const auto& join = JoinPass(plan);
      ASSERT_EQ(join.inputs.size(), 2U);
      EXPECT_EQ(join.inputs[0].port, PortId{reverse ? "layer" : "base"});
      EXPECT_EQ(join.inputs[0].source, reverse ? kRight : kLeft);
      EXPECT_EQ(join.inputs[1].port, PortId{reverse ? "base" : "layer"});
      EXPECT_EQ(join.inputs[1].source, reverse ? kLeft : kRight);
      EXPECT_EQ(join.outputs.at(0).value, kJoined);
      EXPECT_EQ(plan.drt.scene_input, kJoined);
      const auto& diffusion = plan.passes.at(plan.IndexOf(GpuPassKind::DiffusionFilter));
      EXPECT_EQ(diffusion.inputs.at(0).source, kJoined);
      std::ranges::reverse(plan.grade_nodes);
      EXPECT_EQ(plan.SceneInputForDrt(), kJoined);
      ValidateExecutionPlan(plan);
    }
  }
}

TEST(GpuDagBranchJoinPlan, DisabledReaderResolvesOnlyItsOwnPorts) {
  auto  document = MaskedBranches();
  auto& graph    = document.Graph();
  graph.Connect(kLeft.producer, kLeft.output_port, kJoined.producer, PortId{"extra"});
  dynamic_cast<ColorGradeNodeModel&>(*graph.FindNode(kLeft.producer)).SetEnabled(false);
  const auto  plan = CompileJoin(document);
  const auto& join = JoinPass(plan);
  ASSERT_EQ(join.inputs.size(), 3U);
  EXPECT_EQ(join.inputs[0].source, kShared);
  EXPECT_EQ(join.inputs[1].source, kRight);
  EXPECT_EQ(join.inputs[2].source, kShared);
  EXPECT_EQ(join.inputs[2].port, PortId{"extra"});
  EXPECT_EQ(plan.FindGrade(kLeft.producer), nullptr);
  EXPECT_EQ(plan.PassesOfKind(GpuPassKind::MaskEvaluate).size(), 1U);
  EXPECT_EQ(RemainingValueConsumers(plan).Remaining(kShared), 4U);
}

TEST(GpuDagBranchJoinPlan, UnregisteredJoinCannotReplaceACachedPlan) {
  StaticExecutionPlanCache cache;
  const auto               document = CreateDefaultPipelineDocument();
  const auto               valid    = cache.GetOrCompile(document, kSource);
  const auto               joined   = test::JoinedDocument();
  EXPECT_EQ(CompileJoin(joined).SceneInputForDrt(), kJoined);
  try {
    (void)cache.GetOrCompile(joined, kSource);
    FAIL() << "The product compiler accepted a test operation";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string{error.what()}.find("test.join"), std::string::npos);
  }
  EXPECT_EQ(cache.EntryCount(), 1U);
  EXPECT_EQ(cache.GetOrCompile(document, kSource).SceneInputForDrt(), valid.SceneInputForDrt());
  EXPECT_EQ(cache.GetStats().hits, 1U);
}

auto RequiresPass(const ExecutionPlan& plan, const FrameReads& frame, GpuPassKind kind,
                  const NodeId& owner) -> bool {
  return std::ranges::any_of(frame.required_passes, [&](std::size_t index) {
    const auto& pass = plan.passes.at(index);
    return pass.kind == kind && pass.owner == owner;
  });
}

TEST(GpuDagBranchJoinPlan, ProbeKeepsAnOtherwiseUnusedResult) {
  auto  document = MaskedBranches();
  auto& grade    = dynamic_cast<ColorGradeNodeModel&>(*document.Graph().FindNode(kLeft.producer));
  grade.SetMix(0.0f);
  const auto plan    = CompileJoin(document);
  const auto display = GraphCompiler::BindFrameReads(plan, document);
  ASSERT_EQ(display.roots.size(), 1U);
  EXPECT_EQ(display.roots.front().source, plan.display_output);
  EXPECT_FALSE(RequiresPass(plan, display, GpuPassKind::MaskEvaluate, kLeft.producer));
  EXPECT_FALSE(RequiresPass(plan, display, GpuPassKind::PrimaryColorGrade, kLeft.producer));
  EXPECT_TRUE(RequiresPass(plan, display, GpuPassKind::PrimaryColorGrade, kRight.producer));
  const MaskCoverageProbe          probe{kLeft.producer, MaskId{"range"}};
  const PipelinePointSampleRequest sample{PipelineSampleStage::GradeHlsInput, kLeft.producer};
  const auto                       observed =
      GraphCompiler::BindFrameReads(plan, document, {.sample = &sample, .probe = &probe});
  ASSERT_EQ(observed.roots.size(), 3U);
  EXPECT_EQ(observed.roots[1].kind, FrameReadKind::HlsInput);
  EXPECT_EQ(observed.roots[1].source, kShared);
  EXPECT_EQ(observed.roots[1].owner, kLeft.producer);
  EXPECT_EQ(observed.roots[2].kind, FrameReadKind::MaskLeaf);
  EXPECT_EQ(observed.roots[2].source, MaskSourceValue(kLeft.producer, probe.mask_id));
  EXPECT_TRUE(RequiresPass(plan, observed, GpuPassKind::MaskEvaluate, kLeft.producer));
  EXPECT_TRUE(RequiresPass(plan, observed, GpuPassKind::PrimaryColorGrade, kLeft.producer));
  EXPECT_FALSE(RequiresPass(plan, observed, GpuPassKind::MaskUnion, kLeft.producer));
  EXPECT_EQ(GraphCompiler::BindFrameReads(plan, document).required_passes, display.required_passes);
  EXPECT_TRUE(plan.frame_reads.roots.empty());
  grade.SetMix(0.5f);
  const auto mixed = GraphCompiler::BindFrameReads(plan, document);
  EXPECT_EQ(mixed.required_passes.size(), plan.passes.size());
  EXPECT_TRUE(std::ranges::is_sorted(mixed.required_passes));
}

TEST(GpuDagBranchJoinPlan, HistogramSampleAndThumbnailKeepSeparateOwners) {
  auto document = MaskedBranches();
  dynamic_cast<ColorGradeNodeModel&>(*document.Graph().FindNode(kRight.producer)).SetMix(0.0f);
  const auto                       plan = CompileJoin(document);
  const CurveInputHistogramRequest histogram{kRight.producer};
  PipelinePointSampleRequest       sample{PipelineSampleStage::GradeInput, kLeft.producer};
  const auto                       frame = GraphCompiler::BindFrameReads(
      plan, document, {.histogram = &histogram, .sample = &sample, .thumbnails = true});
  ASSERT_EQ(frame.roots.size(), 5U);
  EXPECT_EQ(frame.roots[1].kind, FrameReadKind::CurveInput);
  EXPECT_EQ(frame.roots[1].source, kShared);
  EXPECT_EQ(frame.roots[1].owner, kRight.producer);
  EXPECT_EQ(frame.roots[2].kind, FrameReadKind::GradeInput);
  EXPECT_EQ(frame.roots[2].source, kShared);
  EXPECT_EQ(frame.roots[2].owner, kLeft.producer);
  EXPECT_EQ(frame.roots[3].source, MaskUnionValue(kLeft.producer));
  EXPECT_EQ(frame.roots[4].source, MaskUnionValue(kRight.producer));
  EXPECT_TRUE(RequiresPass(plan, frame, GpuPassKind::MaskUnion, kRight.producer));
  EXPECT_TRUE(RequiresPass(plan, frame, GpuPassKind::PrimaryColorGrade, kRight.producer));
  sample.stage      = PipelineSampleStage::DevelopCameraRgb;
  const auto camera = GraphCompiler::BindFrameReads(plan, document, {.sample = &sample});
  ASSERT_EQ(camera.roots.size(), 2U);
  EXPECT_EQ(camera.roots.back().source, plan.geometry_output);
  EXPECT_FALSE(RequiresPass(plan, camera, GpuPassKind::MaskUnion, kRight.producer));
}

TEST(GpuDagBranchJoinPlan, MaskAndDrtCannotReadAnotherValidScene) {
  auto  plan               = CompileJoin(MaskedBranches());
  auto& mask               = plan.passes.at(plan.IndexOf(GpuPassKind::MaskEvaluate));
  mask.inputs.at(1).source = plan.develop_output;
  try {
    ValidateExecutionPlan(plan);
    FAIL() << "Mask accepted a different range input";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string{error.what()}.find("left"), std::string::npos);
    EXPECT_NE(std::string{error.what()}.find("range"), std::string::npos);
  }
  mask.inputs.at(1).source      = kShared;
  auto& diffusion               = plan.passes.at(plan.IndexOf(GpuPassKind::DiffusionFilter));
  diffusion.inputs.at(0).source = kRight;
  EXPECT_THROW(ValidateExecutionPlan(plan), std::runtime_error);
  diffusion.inputs.at(0).source = kJoined;
  auto& join                    = plan.passes.at(plan.IndexOf(GpuPassKind::SceneJoin));
  join.inputs.at(1) = {PortId{"layer"}, plan.geometry_output, CompiledValueKind::SourceRgb};
  EXPECT_THROW(ValidateExecutionPlan(plan), std::runtime_error);
  join.inputs.at(1)      = {PortId{"layer"}, kRight, CompiledValueKind::SceneImage};
  join.inputs.at(1).port = join.inputs.at(0).port;
  EXPECT_THROW(ValidateExecutionPlan(plan), std::runtime_error);
}

TEST(GpuDagBranchJoinPlan, MaskRelationAndCandidateReadTheirOwnBranch) {
  auto document = MaskedBranches();
  dynamic_cast<ColorGradeNodeModel&>(*document.Graph().FindNode(kLeft.producer)).SetMix(0.0f);
  const auto        plan = CompileJoin(document);
  MaskCoverageProbe probe{kLeft.producer, MaskId{"range"}};
  probe.target        = MaskCoverageTarget::Relation;
  const auto relation = GraphCompiler::BindFrameReads(plan, document, {.probe = &probe});
  ASSERT_EQ(relation.roots.size(), 3U);
  EXPECT_EQ(relation.roots[1].source, MaskSourceValue(kLeft.producer, probe.mask_id));
  EXPECT_EQ(relation.roots[2].source, MaskUnionValue(kLeft.producer));
  EXPECT_TRUE(RequiresPass(plan, relation, GpuPassKind::MaskUnion, kLeft.producer));
  probe.mask_id       = {};
  probe.target        = MaskCoverageTarget::Grade;
  const auto coverage = GraphCompiler::BindFrameReads(plan, document, {.probe = &probe});
  ASSERT_EQ(coverage.roots.size(), 2U);
  EXPECT_EQ(coverage.roots[1].source, MaskUnionValue(kLeft.producer));
  probe.target = MaskCoverageTarget::Candidate;
  EXPECT_THROW((void)GraphCompiler::BindFrameReads(plan, document, {.probe = &probe}),
               std::runtime_error);
  probe.candidate.emplace();
  const auto candidate = GraphCompiler::BindFrameReads(plan, document, {.probe = &probe});
  ASSERT_EQ(candidate.roots.size(), 3U);
  EXPECT_EQ(candidate.roots[1].source, kShared);
  EXPECT_EQ(candidate.roots[2].source, plan.geometry_output);
  EXPECT_FALSE(RequiresPass(plan, candidate, GpuPassKind::MaskUnion, kLeft.producer));
}

TEST(GpuDagBranchJoinPlan, SharedInputSurvivesBothBranchReaders) {
  auto document = test::JoinedDocument();
  document.PrimaryGrade()->SetEnabled(false);
  const auto              plan = CompileJoin(document);
  RemainingValueConsumers remaining(plan);

  EXPECT_EQ(remaining.Remaining(plan.develop_output), 2U);
  remaining.Consume(plan.develop_output);
  EXPECT_EQ(remaining.Remaining(plan.develop_output), 1U);
  EXPECT_FALSE(remaining.Exhausted(plan.develop_output));
  remaining.Consume(plan.develop_output);
  EXPECT_TRUE(remaining.Exhausted(plan.develop_output));
  EXPECT_THROW(remaining.Consume(plan.develop_output), std::runtime_error);

  RemainingValueConsumers join_readers(plan);
  EXPECT_EQ(join_readers.Remaining(kLeft), 1U);
  EXPECT_EQ(join_readers.Remaining(kRight), 1U);
  join_readers.Consume(kLeft);
  EXPECT_TRUE(join_readers.Exhausted(kLeft));
  EXPECT_FALSE(join_readers.Exhausted(kRight));
}

TEST(GpuDagBranchJoinPlan, JoinInputsFollowPortBindings) {
  const auto                         plan = CompileJoin(test::JoinedDocument());
  std::map<GraphValueId, ContentKey> produced;
  produced[kLeft]  = ContentKey{11};
  produced[kRight] = ContentKey{22};

  const auto& join = JoinPass(plan);
  ASSERT_EQ(join.inputs.size(), 2U);
  const auto in_plan_order = HashBoundInputs(join.inputs, produced);

  std::vector<CompiledPassInput> reversed = {join.inputs.back(), join.inputs.front()};
  EXPECT_EQ(HashBoundInputs(reversed, produced), in_plan_order);

  std::vector<CompiledPassInput> swapped = join.inputs;
  swapped.front().source                 = kRight;
  swapped.back().source                  = kLeft;
  EXPECT_NE(HashBoundInputs(swapped, produced), in_plan_order);
}

TEST(GpuDagBranchJoinPlan, BranchEditPreservesSiblingResult) {
  std::map<GraphValueId, ContentKey> produced;
  produced[kShared] = ContentKey{100};

  const auto plan   = CompileJoin(test::JoinedDocument());
  const auto grades = plan.PassesOfKind(GpuPassKind::PrimaryColorGrade);
  ASSERT_EQ(grades.size(), 3U);
  const auto& a_inputs = grades[1]->inputs;
  const auto& b_inputs = grades[2]->inputs;
  ContentHash a_params;
  a_params.MixU32(1);
  ContentHash b_params;
  b_params.MixU32(2);
  ContentHash a_out;
  a_out.MixKey(HashBoundInputs(a_inputs, produced));
  a_out.MixKey(a_params.Key());
  ContentHash b_out;
  b_out.MixKey(HashBoundInputs(b_inputs, produced));
  b_out.MixKey(b_params.Key());
  produced[kLeft]      = a_out.Key();
  produced[kRight]     = b_out.Key();

  const auto  join_key = HashBoundInputs(JoinPass(plan).inputs, produced);

  ContentHash a_edited;
  a_edited.MixU32(3);
  ContentHash a_out_edited;
  a_out_edited.MixKey(HashBoundInputs(a_inputs, produced));
  a_out_edited.MixKey(a_edited.Key());
  auto edited_produced     = produced;
  edited_produced[kLeft]   = a_out_edited.Key();
  EXPECT_EQ(edited_produced[kRight], produced[kRight]);
  EXPECT_NE(HashBoundInputs(JoinPass(plan).inputs, edited_produced), join_key);
}

}  // namespace
}  // namespace altraw
