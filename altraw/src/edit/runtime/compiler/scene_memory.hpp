//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include "edit/runtime/bound_scene.hpp"
#include "edit/runtime/scene_memory.hpp"
#include "memory_trace.hpp"

namespace altraw::memory {
/// Budget selected patches before Geometry. Existing entries require no device growth.
void TraceRepairs(InputTrace& trace, const ExecutionPlan& plan, const PipelineDocument& document,
                  const SceneMemoryBindings& bindings);

/// Camera observations read original pixels, including when repairs changed Geometry.
void TraceCameraSample(InputTrace& trace, const ExecutionPlan& plan);

/// Continue from the prepared AP1 range, preserving pending uploads and retained backing.
void TraceScene(InputTrace& trace, const ExecutionPlan& plan, const BoundScene& bound,
                const PipelineDocument& document, const PipelineApplyRequest& request,
                const LutResourceResolver& resources, const SceneMemoryBindings& bindings,
                ParameterArena<ParameterStorage>& arena);
}  // namespace altraw::memory
