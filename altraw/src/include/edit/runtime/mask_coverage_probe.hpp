//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <optional>

#include "edit/graph/graph_ids.hpp"
#include "edit/mask/mask_id.hpp"
#include "edit/mask/mask_model.hpp"
#include "edit/runtime/mask_coverage_selection.hpp"

namespace altraw {

/**
 * @brief The Mask candidate of a new AI Mask edit and the ranges set during that edit (#604).
 *
 * The candidate is not a Mask of the document yet. Its range coverage is the raster MaskEvaluate
 * of @p selection with the ranges on the Grade input, with the invert and opacity of a new Mask
 * (false, 1): the coverage that the Mask has after the commit.
 */
struct MaskCoverageProbeCandidate {
  MaskCoverageCandidateSelection     selection;
  std::optional<LuminanceRangeModel> luminance_range;
  std::optional<ColorRangeModel>     color_range;
  MaskRangeMode                      range_mode                    = MaskRangeMode::Include;

  auto operator==(const MaskCoverageProbeCandidate&) const -> bool = default;
};

/// The Mask fields of @p candidate that MaskEvaluate reads: its ranges, no invert, opacity 1.
[[nodiscard]] inline auto ProbeCandidateMaskModel(const MaskCoverageProbeCandidate& candidate)
    -> MaskModel {
  MaskModel mask;
  mask.luminance_range = candidate.luminance_range;
  mask.color_range     = candidate.color_range;
  mask.range_mode      = candidate.range_mode;
  return mask;
}

/// A leaf reads effective coverage. A candidate belongs to the active AI edit.
/// A relation reads the selected operand, its local input when needed and the final grade.
/// A grade reads only the final coverage. No target enters the document or photo result keys.
enum class MaskCoverageTarget : std::uint8_t { Leaf, Candidate, Relation, Grade };

struct MaskCoverageProbe {
  NodeId                                    grade_id;
  MaskId                                    mask_id;
  std::optional<MaskCoverageProbeCandidate> candidate;

  MaskCoverageTarget target = candidate ? MaskCoverageTarget::Candidate : MaskCoverageTarget::Leaf;

  [[nodiscard]] auto Valid() const -> bool {
    return !grade_id.Empty() &&
           (candidate.has_value() == (target == MaskCoverageTarget::Candidate)) &&
           (mask_id.Empty() == (candidate.has_value() || target == MaskCoverageTarget::Grade));
  }

  auto operator==(const MaskCoverageProbe& other) const -> bool = default;
};

/// What a render with a @ref MaskCoverageProbe did with the coverage channel.
enum class MaskCoverageProbeOutcome : std::uint8_t {
  /// The render request has no probe.
  NotRequested = 0,
  /// The coverage frame waits for the viewport and replaces the displayed coverage.
  Published,
  /// The render did not evaluate the probed Mask (the Mask or its Grade is disabled, removed, or
  /// not in the plan). The coverage channel was cleared, so no older coverage stays displayed.
  NotEvaluated,
  /// The viewport changed to another image session first; nothing was published.
  DiscardedForImageChange,
};

}  // namespace altraw
