//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "edit/graph/color_grade_node_model.hpp"
#include "edit/runtime/graph_compiler.hpp"

namespace altraw {
namespace {

/// Preserve the same missing selection outcomes as the histogram, sample and coverage sinks.
void AddObservations(const ExecutionPlan& plan, FrameObservations observations,
                     std::vector<FrameRead>& roots) {
  if (const auto* histogram = observations.histogram) {
    if (const auto* grade = plan.FindGrade(histogram->grade_id)) {
      roots.push_back({FrameReadKind::CurveInput, grade->scene_input, grade->node_id});
    }
  }
  if (const auto* sample = observations.sample) {
    if (sample->stage == PipelineSampleStage::DevelopCameraRgb) {
      roots.push_back(
          {FrameReadKind::CameraRgb, plan.geometry_output, plan.geometry_output.producer});
    } else if (const auto* grade = plan.FindGrade(sample->grade_id)) {
      const auto kind = sample->stage == PipelineSampleStage::GradeInput ? FrameReadKind::GradeInput
                                                                         : FrameReadKind::HlsInput;
      roots.push_back({kind, grade->scene_input, grade->node_id});
    }
  }
  if (observations.thumbnails) {
    for (const auto& grade : plan.grade_nodes) {
      if (grade.mask_stack)
        roots.push_back({FrameReadKind::Thumbnail, grade.mask_output, grade.node_id});
    }
  }
  const auto* probe = observations.probe;
  if (!probe) return;
  if (!probe->Valid()) throw std::runtime_error("Conflicting mask coverage targets");
  const auto* grade = plan.FindGrade(probe->grade_id);
  if (!grade) return;
  if (probe->target == MaskCoverageTarget::Candidate) {
    roots.push_back({FrameReadKind::MaskCandidate, grade->scene_input, grade->node_id});
    roots.push_back({FrameReadKind::MaskCandidate, plan.geometry_output, grade->node_id});
    return;
  }
  if (!grade->mask_stack) return;
  if (probe->target == MaskCoverageTarget::Grade) {
    roots.push_back({FrameReadKind::MaskUnion, grade->mask_output, grade->node_id});
    return;
  }
  if (const auto* mask = grade->mask_stack->FindSource(probe->mask_id)) {
    roots.push_back({FrameReadKind::MaskLeaf, mask->effective_output, grade->node_id});
    if (probe->target == MaskCoverageTarget::Relation) {
      roots.push_back({FrameReadKind::MaskRelation, grade->mask_output, grade->node_id});
    }
  }
}

}  // namespace

auto GraphCompiler::BindFrameReads(const ExecutionPlan& plan, const PipelineDocument& document,
                                   FrameObservations observations) -> FrameReads {
  FrameReads frame;
  frame.roots.push_back({FrameReadKind::Display, plan.display_output, plan.drt.node_id});
  AddObservations(plan, observations, frame.roots);
  std::set<GraphValueId> needed;
  for (const auto& root : frame.roots) needed.insert(root.source);

  // Definitions precede all readers. One backwards walk collects the union of required inputs.
  for (auto i = plan.passes.size(); i > 0; --i) {
    const auto& pass     = plan.passes[i - 1];
    bool        required = false;
    for (const auto& output : pass.outputs) {
      if (needed.erase(output.value)) required = true;
    }
    bool reads_mask = true;
    if (pass.kind == GpuPassKind::PrimaryColorGrade) {
      // These reads occur inside the encoder, before the final mix.
      const bool observed = std::ranges::any_of(frame.roots, [&](const FrameRead& root) {
        return root.owner == pass.owner &&
               (root.kind == FrameReadKind::CurveInput || root.kind == FrameReadKind::HlsInput);
      });
      if (!required && !observed) continue;
      const auto* grade =
          dynamic_cast<const ColorGradeNodeModel*>(document.Graph().FindNode(pass.owner));
      if (!grade) throw std::runtime_error("Missing Grade " + std::string{pass.owner.Value()});
      reads_mask = required && grade->Mix() != 0.0f;
      required   = observed || reads_mask;
    } else if (!required) {
      continue;
    }
    if (required) frame.required_passes.push_back(i - 1);
    for (const auto& input : pass.inputs) {
      if (reads_mask || input.expected_kind != CompiledValueKind::Mask) needed.insert(input.source);
    }
  }
  if (!needed.empty()) {
    const auto& missing = *needed.begin();
    throw std::runtime_error("Missing frame producer " + std::string{missing.producer.Value()} +
                             "." + std::string{missing.output_port.Value()});
  }
  std::ranges::reverse(frame.required_passes);
  return frame;
}

}  // namespace altraw
