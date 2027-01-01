//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "edit/graph/color_grade_node_model.hpp"
#include "edit/runtime/compiled_grade_mask.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "region_requirements.hpp"
#include "scene_lowering.hpp"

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
      roots.push_back({FrameReadKind::CameraRgb,
                       plan.repair_reads.empty() ? plan.geometry_output : plan.sensor_linear_output,
                       plan.geometry_output.producer});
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

auto ExecutionPlan::RequiredRepairReads(const FrameReads& reads) const
    -> std::span<const RepairRead> {
  if (repair_reads.empty()) return {};
  // A camera observation can still need Geometry when the scene is already cached.
  bool reads_sensor = false;
  for (const auto index : reads.required_passes) {
    const auto kind = passes.at(index).kind;
    if (kind == GpuPassKind::GeometryResample) reads_sensor = true;
    if (reads_sensor && (kind == GpuPassKind::CameraToAp1 || kind == GpuPassKind::DisplayToAp1))
      return repair_reads;
  }
  return {};
}

auto compiler::ActiveLayerMode(const PipelineDocument& document, const NodeId& owner) -> LayerMode {
  const auto* mixer = dynamic_cast<const MixerNodeModel*>(document.Graph().FindNode(owner));
  if (!mixer || !mixer->Mode())
    throw std::runtime_error("Missing Layer mode on " + std::string{owner.Value()});
  return *mixer->Mode();
}

auto GraphCompiler::BindFrameReads(const ExecutionPlan& plan, const PipelineDocument& document,
                                   FrameObservations observations,
                                   const std::function<bool(const CompiledPassOutput&)>& bind)
    -> FrameReads {
  auto frame = compiler::ResolveReads(plan, document, observations, bind, nullptr);
  if (!plan.geometry.render_extent.Empty() && !plan.encode_geometry_resample &&
      std::ranges::any_of(frame.required_passes, [&](auto index) {
        return plan.passes[index].kind == GpuPassKind::GeometryResample;
      })) {
    frame.aliases.emplace(plan.geometry_output, plan.sensor_linear_output);
  }
  return frame;
}

auto compiler::ResolveReads(const ExecutionPlan& plan, const PipelineDocument& document,
                            FrameObservations                                     observations,
                            const std::function<bool(const CompiledPassOutput&)>& bind,
                            const ResolvedRenderGeometry* region) -> FrameReads {
  FrameReads frame;
  frame.decode_in_drt = observations.decode_in_drt;
  // A spatial prepass ends at the last missing reference. Only Post Clarity requires DRT.
  const auto* refs    = observations.references;
  const bool  prepass = refs && refs->reference_only;
  if (!prepass || refs->Builds(plan.drt.node_id))
    frame.roots.push_back({FrameReadKind::Display, plan.display_output, plan.drt.node_id});
  AddObservations(plan, observations, frame.roots);
  // Each root reads the same output rectangle on this request's grid. Symmetric expansion
  // makes the union at a shared value exactly the largest incoming margin.
  std::map<GraphValueId, std::uint32_t> needed;
  for (const auto& root : frame.roots) needed.try_emplace(root.source, 0U);
  frame.required_passes.reserve(plan.passes.size());

  // Definitions precede all readers. One backwards walk collects the union of required inputs.
  for (auto i = plan.passes.size(); i > 0; --i) {
    const auto&   pass     = plan.passes[i - 1];
    bool          required = false;
    std::uint32_t margin   = 0;
    for (const auto& output : pass.outputs) {
      const auto it = needed.find(output.value);
      if (it == needed.end()) continue;
      // A union cannot supply the intermediate expression requested by a relation probe.
      const bool relation =
          observations.probe && observations.probe->target == MaskCoverageTarget::Relation &&
          pass.kind == GpuPassKind::MaskUnion && observations.probe->grade_id == pass.owner;
      // The adjustment and contribution buffers belong to this frame. A dual write
      // needs a fresh scene destination whenever the contribution is required.
      const bool local =
          output.kind == CompiledValueKind::AdjustedGrade ||
          output.kind == CompiledValueKind::Contribution ||
          (pass.kind == GpuPassKind::GradeMix && needed.contains(pass.outputs.back().value));
      const bool cached = bind && !local && bind(output);
      if (relation) frame.cached_relation = cached;
      if (cached) frame.held.push_back(output.value);
      if (!cached || relation) {
        required = true;
        margin   = std::max(margin, it->second);
      }
      needed.erase(it);
    }
    bool reads_mask = true;
    if (pass.kind == GpuPassKind::PrimaryColorGrade || pass.kind == GpuPassKind::GradeAdjust) {
      // These reads occur inside the encoder, before the final mix.
      const bool observed =
          (prepass && refs->Builds(pass.owner)) ||
          (observations.histogram && observations.histogram->grade_id == pass.owner) ||
          (observations.sample &&
           observations.sample->stage == PipelineSampleStage::GradeHlsInput &&
           observations.sample->grade_id == pass.owner);
      if (!required && !observed) continue;
      const auto* grade =
          dynamic_cast<const ColorGradeNodeModel*>(document.Graph().FindNode(pass.owner));
      if (!grade) throw std::runtime_error("Missing Grade " + std::string{pass.owner.Value()});
      const bool alias = observations.bind_grade ? observations.bind_grade(pass.owner, required)
                                                 : grade->Mix() == 0.0f;
      reads_mask       = required && !alias;
      if (!required && observed && observations.bind_grade && !alias)
        frame.observation_writes.push_back(i - 1);
      if (required && !reads_mask) {
        frame.aliases.emplace(pass.outputs.at(0).value, compiler::ImageInput(pass));
      }
      if (observed && !reads_mask) frame.observation_only.push_back(i - 1);
      required   = observed || reads_mask;
    } else if (!required) {
      continue;
    }
    if (pass.kind == GpuPassKind::DiffusionFilter && frame.decode_in_drt) required = false;
    if (required) frame.required_passes.push_back(i - 1);
    const auto output_margin = margin;
    if (region && required) {
      ExpandRegion(pass, plan, document, *region, margin, frame.alignment);
      frame.margin = std::max(frame.margin, margin);
    }
    for (const auto& input : pass.inputs) {
      const bool mask = input.expected_kind == CompiledValueKind::Mask;
      if (mask && !reads_mask) continue;
      if (pass.kind == GpuPassKind::MaskUnion &&
          !MaskSourceIsEnabled(document, pass.owner, MaskId{std::string{input.port.Value()}})) {
        frame.disabled_masks.push_back(input.source);
        continue;
      }
      auto& support = needed[input.source];
      support       = std::max(support, mask ? output_margin : margin);
    }
  }
  if (!needed.empty()) {
    const auto& missing = needed.begin()->first;
    throw std::runtime_error("Missing frame producer " + std::string{missing.producer.Value()} +
                             "." + std::string{missing.output_port.Value()});
  }
  std::ranges::reverse(frame.required_passes);
  return frame;
}

}  // namespace altraw
