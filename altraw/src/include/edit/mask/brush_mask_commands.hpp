//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>

#include "edit/geometry/types.hpp"
#include "edit/graph/graph_ids.hpp"
#include "edit/mask/mask_id.hpp"

namespace altraw {

/**
 * @brief Replace Brush placement_translation with an exact after value.
 *
 * @p before must equal the current translation. The operation does not rewrite
 * or copy canonical samples. Unchanged after equal to current is a no-op.
 */
struct SetBrushTranslationCommand {
  NodeId  node_id;
  MaskId  mask_id;
  Vector2 before{};
  Vector2 after{};
  std::uint64_t expected_revision = 0;
};

}  // namespace altraw
