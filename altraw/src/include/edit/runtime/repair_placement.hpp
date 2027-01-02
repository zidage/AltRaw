//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include "edit/geometry/resolved_render_geometry.hpp"
#include "edit/graph/repair_operation.hpp"

namespace altraw::compiler {
/// Check a manual edit against the same source support as the solve before changing history.
void ValidateRepairPlacement(const RepairOperation& repair, const ResolvedRenderGeometry& geometry);
}  // namespace altraw::compiler
