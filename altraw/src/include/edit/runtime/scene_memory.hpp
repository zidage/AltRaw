//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <functional>
#include <optional>
#include <string_view>

#include "edit/geometry/types.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/input_memory.hpp"
#include "edit/runtime/scene_work_member.hpp"

namespace altraw {

/// Read-only facts for an isolated scene inspection on the render thread. The caller owns
/// the validated leases and completed pool. Identical texture handles denote one allocation.
struct SceneMemoryBindings {
  std::function<std::optional<std::uint64_t>(const CompiledPassOutput&)> lease;
  std::function<std::size_t(SceneWorkMember)>                            capacity;
  bool                                                                   keep_spare = true;
  const MaskAssetReader*                                                 masks      = nullptr;
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  // The workspace owns this raster before the scene starts. No stored asset exists for its key.
  std::function<std::optional<Extent2D>(std::string_view)> brush_draft;
#endif
};

/// Inspect the scene of a geometry-bound plan, including AP1 and required leases. Includes display
/// and requested readback. Excludes Develop scratch. No live slot, parameter arena or cache binding
/// changes. Use DescribeInputMemory with a resolver for the continuous cold input and scene trace.
[[nodiscard]] auto DescribeSceneMemory(
    const ExecutionPlan& plan, const PipelineDocument& document,
    const PipelineApplyRequest& request, const InputRequirementQuery& query,
    const SceneMemoryBindings& bindings  = {},
    const LutResourceResolver& resources = *DefaultLutResourceResolver()) -> InputMemoryResult;
}  // namespace altraw
