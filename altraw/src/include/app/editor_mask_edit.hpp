//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <optional>
#include <string>
#include <vector>

#include "app/editor_mask_creation_controller.hpp"
#include "app/editor_session_ports.hpp"
#include "edit/geometry/types.hpp"
#include "edit/graph/graph_ids.hpp"
#include "edit/mask/mask_expression.hpp"
#include "edit/mask/mask_id.hpp"
#include "edit/mask/mask_model.hpp"
#include "json.hpp"

#ifdef ALCEDO_ENABLE_BRUSH_MASK
#include "app/brush_edit_session.hpp"
#endif

namespace altraw {

/// One complete, selection-independent request. Only requested fields travel to the owner.
/// The owner resolves the current mask and the expression again before applying the changes.
struct EditorMaskEdit {
  enum class Action { Add, Update, Remove, Operation, Move };
  Action                    action;
  NodeId                    grade;
  MaskId                    mask;
  std::optional<MaskSource> geometry;
  nlohmann::json            fields      = nlohmann::json::object();
  MaskOp                    operation   = MaskOp::Leaf;
  int                       destination = -1;
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  bool                    empty_brush = false;
  Extent2D                reference{};
  std::vector<BrushInput> strokes;
#endif
};

/// Apply on the session thread with the live history document. A refusal leaves no open input.
auto ApplyEditorMaskEdit(const EditorMaskEdit& edit, PipelineDocument& document,
                         MiniGitWorkingHistory&                history,
                         const IEditorHistoryPort::MaskSettle& settle, IEditorMaskAssetPort* assets,
                         EditorSessionIdentity image) -> EditorMaskCreationResult;

}  // namespace altraw
