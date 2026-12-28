//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <span>

#include "app/brush_edit_session.hpp"

namespace altraw {

/// Submit mapped input on the session owner. A pointer event has one operation ID. A complete
/// stroke list numbers its events consecutively for storage errors. The caller owns the tool
/// and decides when to drain releases. Return whether the viewport needs a new preview.
inline auto SubmitBrushInput(BrushEditSession& tool, std::span<const BrushInput> inputs,
                             std::uint64_t first_operation) -> bool {
  const auto before = tool.Preview();
  for (const auto& input : inputs) tool.Apply(input, first_operation++);
  return before != tool.Preview();
}

}  // namespace altraw
