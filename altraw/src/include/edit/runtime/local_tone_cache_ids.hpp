//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <string>

#include "edit/graph/graph_ids.hpp"

namespace altraw {

inline constexpr char     kLocalToneResultPort[] = "local_tone.result.0";

inline constexpr char     kLocalToneSourcePort[] = "local_tone.source.0";

inline constexpr char     kClarityPort[]         = "clarity.correction_gain";

/// Each Grade and the DRT own one Clarity adjustment, before their respective mixes.
[[nodiscard]] inline auto ClarityReferenceId(const NodeId& owner) -> GraphValueId {
  return {owner, PortId{kClarityPort}};
}

/**
 * @brief Graph value for the current canonical LLF source plane of @p grade_id.
 *
 * Matches each GPU backend's `local_tone.source.0` storage.
 */
[[nodiscard]] inline auto LocalToneSourceId(const NodeId& grade_id) -> GraphValueId {
  return {grade_id, PortId{kLocalToneSourcePort}};
}

/**
 * @brief Graph value for the current canonical LLF result plane of @p grade_id.
 *
 * Matches each GPU backend's `local_tone.result.0` storage.
 */
[[nodiscard]] inline auto LocalToneResultId(const NodeId& grade_id) -> GraphValueId {
  return {grade_id, PortId{kLocalToneResultPort}};
}

[[nodiscard]] inline auto LocalToneLevelId(const NodeId& grade_id, const char* family, int level)
    -> GraphValueId {
  return {grade_id, PortId{std::string{"local_tone."} + family + "." + std::to_string(level)}};
}

}  // namespace altraw
