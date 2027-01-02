//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <vector>

#include "edit/graph/repair_operation.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/graph_compiler.hpp"

namespace altraw::compiler {

/// Clip a proposed path to the decoded grid and include the valid one-texel boundary.
auto RepairTargetRegion(std::span<const Vector2> path, float radius,
                        const ResolvedRenderGeometry& geometry) -> RectI;

/// Select complete post-Lens reads for the padded frame. Reject unsupported source
/// regions before publishing the frame or allocating any textures.
auto PlanRepairReads(std::span<const RepairOperation> repairs,
                     const ResolvedRenderGeometry&    geometry) -> std::vector<RepairRead>;

/// Resolve required inputs once, including neighborhood support only for a region request.
auto ResolveReads(const ExecutionPlan& plan, const PipelineDocument& document,
                  FrameObservations                                     observations,
                  const std::function<bool(const CompiledPassOutput&)>& bind,
                  const ResolvedRenderGeometry*                         region) -> FrameReads;

/// Add the support of the operations before a pass output. Throw on missing models or overflow.
void ExpandRegion(const GpuPassDesc& pass, const ExecutionPlan& plan,
                  const PipelineDocument& document, const ResolvedRenderGeometry& geometry,
                  std::uint32_t& margin, std::uint32_t& alignment);

}  // namespace altraw::compiler
