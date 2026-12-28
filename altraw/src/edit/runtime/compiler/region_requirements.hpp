//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <functional>

#include "edit/runtime/graph_compiler.hpp"

namespace altraw::compiler {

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
