//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "edit/geometry/types.hpp"
#include "edit/graph/graph_ids.hpp"
#include "edit/graph/pipeline_graph_snapshot.hpp"
#include "edit/mask/brush_state.hpp"
#include "edit/mask/mask_id.hpp"

namespace altraw {
/// Each frame can skip any number of intermediate requests. Follow the new spans back to
/// the last one consumed by the display device. The release worker reads the same samples.
struct BrushPreviewDabs {
  std::shared_ptr<const BrushPreviewDabs> previous;
  BrushStrokeMode                         mode;
  std::vector<BrushCanonicalSample>       samples;
  bool                                    starts_stroke = false;  ///< Survives skipped frames.
};

/// Render the unpublished spans against the photo selected at submission. A release can add
/// the first row before dispatch, so a later document would apply the same correction twice.
struct BrushPreview {
  /// This row exists only in the working copy that the display worker renders.
  static auto DraftId() -> MaskId { return MaskId{"mask.brush.preview"}; }
  std::shared_ptr<const PipelineGraphSnapshot> photo;
  NodeId                                       grade;
  std::optional<MaskId>                        mask;
  Extent2D                                     reference;
  std::string                                  parent;
  std::shared_ptr<const BrushPreviewDabs>      last;
  float                                        initial_feather = 0;
};
}  // namespace altraw
