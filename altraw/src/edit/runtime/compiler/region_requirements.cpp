//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "region_requirements.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

#include "edit/geometry/render_geometry_resolver.hpp"
#include "edit/geometry/source_geometry.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/runtime/adjustment_runtime.hpp"
#include "edit/runtime/clarity_pyramid_plan.hpp"
#include "edit/runtime/graph_compiler.hpp"

namespace altraw {
namespace {

/**
 * @brief User geometry that this frame binds. RotatedUncroppedSource keeps the document rotation,
 *        uses a full-frame crop, and frames the bounding box of the rotated source.
 *        ReferenceSource uses a full-frame crop and no rotation. The document is not changed.
 */
auto ImageParamsForRequest(const PipelineDocument& document, DocumentGeometryUse use)
    -> ImageGeometryParams {
  ImageGeometryParams params;
  if (use == DocumentGeometryUse::ReferenceSource) {
    return params;
  }
  params.rotation_degrees = document.Geometry().RotationDegrees();
  if (use == DocumentGeometryUse::RotatedUncroppedSource) {
    params.output_frame = GeometryOutputFrame::RotatedSourceBounds;
    return params;
  }
  params.crop_rect = document.Geometry().CropRect();
  return params;
}

/// Adds the support and the grid alignment of one neighborhood adjustment, or nothing
/// when it is disabled.
void AddAdjustmentReach(const IOperatorModel& model, const OperatorTypeId& type,
                        const ResolvedRenderGeometry& geometry, std::uint32_t& margin,
                        std::uint32_t& alignment) {
  const auto behavior = ResolveAdjustmentBehavior(type);
  // Film Grain makes its noise from reference coordinates and reads no other image pixel.
  if (behavior == AdjustmentBehavior::FilmGrain) {
    return;
  }
  const auto params = MakeGradeNeighborParams(model, behavior, geometry);
  if (params.enabled == 0U) {
    return;
  }
  const auto clarity = behavior == AdjustmentBehavior::Clarity;
  const auto ref     = clarity ? PlanClarityReference(params, geometry) : ClarityReference{};
  const auto radius  = clarity ? ref.support : NeighborhoodSupportRadius(params);
  if (radius > (1U << 30) - margin)
    throw std::overflow_error("Region support exceeds pixel coordinates");
  margin += radius;
  alignment = std::max(alignment, clarity ? ref.alignment : NeighborhoodGridAlignment(params));
}

}  // namespace

void compiler::ExpandRegion(const GpuPassDesc& pass, const ExecutionPlan& plan,
                            const PipelineDocument&       document,
                            const ResolvedRenderGeometry& geometry, std::uint32_t& margin,
                            std::uint32_t& alignment) {
  const auto expand = [&](const auto& node, const auto& adjustments) {
    for (const auto& compiled : adjustments) {
      if (compiled.algorithm != CompiledAdjustmentAlgorithm::Neighborhood) continue;
      const auto* model = node.FindAdjustment(compiled.instance_id);
      if (!model)
        throw std::runtime_error("Missing neighborhood adjustment " +
                                 std::string{compiled.instance_id.Value()});
      AddAdjustmentReach(*model, compiled.type, geometry, margin, alignment);
    }
  };
  if (pass.kind == GpuPassKind::PrimaryColorGrade || pass.kind == GpuPassKind::GradeAdjust) {
    const auto* grade =
        dynamic_cast<const ColorGradeNodeModel*>(document.Graph().FindNode(pass.owner));
    const auto* compiled = plan.FindGrade(pass.owner);
    if (!grade || !compiled) throw std::runtime_error("Missing neighborhood Grade");
    if (grade->Mix() != 0.0f) expand(*grade, compiled->adjustments);
  } else if (pass.kind == GpuPassKind::Drt) {
    const auto* drt = document.Drt();
    if (!drt) throw std::runtime_error("Missing DRT");
    expand(*drt, plan.drt.post_adjustments);
  }
}

void GraphCompiler::BindFrameGeometry(ExecutionPlan& plan, const PipelineDocument& document,
                                      const RenderRequest& request,
                                      FrameObservations    observations) {
  const auto geom_source =
      MakeSourceGeometry(plan.source.develop_output_extent, plan.source.full_reference_extent,
                         plan.source.sensor_active_area, plan.source.downsample_passes);
  const auto output =
      ResolveRenderGeometry(geom_source, ImageParamsForRequest(document, request.document_geometry),
                            request.view, request.resolution, request.footprint);
  auto reads = compiler::ResolveReads(
      plan, document, observations, {},
      request.view.visible_rect_in_edit_space.IsFullFrame() ? nullptr : &output);
  // A radius drag within one power of two keeps the same grid and cached Develop result.
  const auto margin = reads.margin == 0 ? 0U : std::bit_ceil(std::max(reads.margin, 8U));
  auto       padded = PadRenderGeometry(output, margin, request.footprint, reads.alignment);
  const auto extent = padded.geometry.render_extent;
  const auto pixels = static_cast<std::uint64_t>(extent.width) * extent.height;
  if (!pixels || pixels > std::numeric_limits<std::size_t>::max() / 16) {
    throw std::overflow_error("Invalid scene work image size");
  }
  // Resolve the neighborhood first. A distant source never enlarges the scene work images.
  plan.repair_reads             = compiler::PlanRepairReads(document.Repairs(), padded.geometry);
  const bool resample = !plan.repair_reads.empty() || !IsIdentityResample(padded.geometry);
  if (!resample) reads.aliases.emplace(plan.geometry_output, plan.sensor_linear_output);
  for (auto& root : reads.roots)
    if (root.kind == FrameReadKind::CameraRgb)
      root.source = plan.repair_reads.empty() ? plan.geometry_output : plan.sensor_linear_output;
  plan.full_edit                = request.view.visible_rect_in_edit_space.IsFullFrame();
  plan.document_geometry        = request.document_geometry;
  plan.output_geometry          = output;
  plan.geometry                 = std::move(padded.geometry);
  plan.output_region            = padded.output_region;
  plan.encode_geometry_resample = resample;
  plan.mask_bytes               = static_cast<std::size_t>(pixels);
  plan.scene_bytes              = plan.mask_bytes * 16;
  plan.frame_reads              = std::move(reads);
}

}  // namespace altraw
