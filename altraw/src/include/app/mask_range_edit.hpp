//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "app/editor_mask_creation_controller.hpp"
#include "app/pipeline_document_history.hpp"
#include "edit/graph/graph_ids.hpp"
#include "edit/history/pipeline_edit_batch.hpp"
#include "edit/mask/mask_model.hpp"

namespace altraw {

/// Build one reversible interval reset on the owner thread. An already reset axis has no batch.
/// The mask must belong to the grade. Reject other field keys before any document write.
[[nodiscard]] inline auto MakeMaskRangeResetBatch(const NodeId& grade, const MaskModel& mask,
                                                  std::string_view key)
    -> std::optional<PipelineEditBatch> {
  const auto mode   = ModeAfterRangeReset(mask.range_mode, key);
  const auto before = key == kMaskFieldColorRange ? ColorRangeToJson(mask.color_range)
                                                  : LuminanceRangeToJson(mask.luminance_range);
  if (before.is_null()) {
    if (mode == mask.range_mode) return std::nullopt;
    return MakeSetMaskFieldBatch(grade, mask.id, std::string{kMaskFieldRangeMode},
                                 std::string{MaskRangeModeText(mask.range_mode)},
                                 std::string{MaskRangeModeText(mode)});
  }
  auto batch = MakeSetMaskFieldBatch(grade, mask.id, std::string{key}, before, nullptr);
  if (mode != mask.range_mode) {
    batch.changes.emplace_back(SetMaskFieldChange{grade, mask.id, std::string{kMaskFieldRangeMode},
                                                  std::string{MaskRangeModeText(mask.range_mode)},
                                                  std::string{MaskRangeModeText(mode)}});
    batch.Validate();
  }
  return batch;
}

}  // namespace altraw
