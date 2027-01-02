//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/spatial_references.hpp"

#include <algorithm>
#include <stdexcept>

#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/runtime/local_tone_cache_ids.hpp"

namespace altraw {

void SpatialReferences::Resolve(
    const ExecutionPlan& plan, const PipelineDocument& document,
    const std::function<bool(const GraphValueId&, ImageExtent, unsigned)>& resident) {
  clarity.clear();
  tone.clear();
  needs_full_input      = false;
  const auto& g         = plan.geometry;
  const auto  grid      = SpatialReferenceExtent(g.edit_extent);
  const bool  canonical = plan.full_edit && grid == g.render_extent &&
                         g.edit_to_render.m[2] == 0.f && g.edit_to_render.m[5] == 0.f;
  const auto add_clarity = [&](const auto& node, const auto& type) {
    const auto* model = node.FindAdjustmentByType(type);
    if (!model) return;
    const auto params = MakeGradeNeighborParams(*model, AdjustmentBehavior::Clarity, g);
    if (!params.enabled) return;
    auto& ref = clarity[node.Id()];
    ref       = PlanClarityReference(params, g);
    ref.build = !resident(ClarityReferenceId(node.Id()), ref.Storage(), ref.source_detail);
    needs_full_input |= ref.build && !canonical;
  };
  for (auto index : plan.frame_reads.required_passes) {
    const auto& pass = plan.passes.at(index);
    if (pass.kind == GpuPassKind::Drt) {
      add_clarity(*document.Drt(), type_ids::Clarity());
      continue;
    }
    if (pass.kind != GpuPassKind::PrimaryColorGrade && pass.kind != GpuPassKind::GradeAdjust)
      continue;
    const auto* node =
        dynamic_cast<const ColorGradeNodeModel*>(document.Graph().FindNode(pass.owner));
    if (!node) throw std::runtime_error("Missing Grade for spatial reference");
    const auto& grade = *node;
    if (grade.Mix() == 0.f) continue;
    add_clarity(grade, type_ids::GradeClarity());
    const auto slider = [&](const auto& type, AdjustmentBehavior behavior) {
      const auto* op = grade.FindAdjustmentByType(type);
      return op ? MakeGradeRuntimeParams(*op, behavior).values[0] : 0.f;
    };
    if (!local_tone_mapping::ShouldRun(
            ScaledLocalToneShadow(slider(type_ids::Shadows(), AdjustmentBehavior::Shadows)),
            ScaledLocalToneHighlight(
                slider(type_ids::Highlights(), AdjustmentBehavior::Highlights))))
      continue;
    const auto mask = local_tone_mapping::ComputeMaskDimensions(
        g.full_reference_extent.width, g.full_reference_extent.height,
        local_tone_mapping::kReferenceMaskMaxLongEdge);
    const int                detail = std::max(mask.width, mask.height);
    LocalToneCanonicalLookup lookup;
    lookup.extent       = {static_cast<unsigned>(mask.width), static_cast<unsigned>(mask.height)};
    lookup.source_valid = resident(LocalToneSourceId(pass.owner), lookup.extent, detail);
    lookup.source_long_edge = lookup.source_valid ? detail : 0;
    lookup.result_valid =
        lookup.source_valid && resident(LocalToneResultId(pass.owner), lookup.extent, detail);
    needs_full_input |= !lookup.source_valid && !canonical;
    tone[pass.owner] = DecideLocalTone(true, lookup, canonical, detail, g.render_extent.width,
                                       g.render_extent.height, g);
  }
}

}  // namespace altraw
