//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "app/editor_mask_creation_controller.hpp"
#include "app/pipeline_document_history.hpp"
#include "edit/graph/graph_ids.hpp"
#include "edit/history/pipeline_edit_batch.hpp"
#include "edit/mask/mask_model.hpp"
#include "json.hpp"

namespace altraw {

/// Build one reversible interval reset on the owner thread. An already reset axis has no batch.
/// The mask must belong to the grade. Reject other field keys before any document write.
[[nodiscard]] inline auto MakeMaskRangeResetBatch(const NodeId& grade, const MaskModel& mask,
                                                  std::string_view key)
    -> std::optional<PipelineEditBatch> {
  const bool both = key == kMaskResetRanges;
  const auto mode = both ? MaskRangeMode::Include : ModeAfterRangeReset(mask.range_mode, key);
  std::optional<PipelineEditBatch> batch;
  const auto append = [&](std::string_view field, nlohmann::json before, nlohmann::json after) {
    if (!batch) {
      batch = MakeSetMaskFieldBatch(grade, mask.id, std::string{field}, std::move(before),
                                    std::move(after));
    } else {
      batch->changes.emplace_back(SetMaskFieldChange{grade, mask.id, std::string{field},
                                                     std::move(before), std::move(after)});
    }
  };
  if ((both || key == kMaskFieldLuminanceRange) && mask.luminance_range) {
    append(kMaskFieldLuminanceRange, LuminanceRangeToJson(mask.luminance_range), nullptr);
  }
  if ((both || key == kMaskFieldColorRange) && mask.color_range) {
    append(kMaskFieldColorRange, ColorRangeToJson(mask.color_range), nullptr);
  }
  if (mode != mask.range_mode) {
    append(kMaskFieldRangeMode, std::string{MaskRangeModeText(mask.range_mode)},
           std::string{MaskRangeModeText(mode)});
  }
  if (batch) batch->Validate();
  return batch;
}

}  // namespace altraw
