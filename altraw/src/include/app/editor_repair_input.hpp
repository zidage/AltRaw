//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "app/editor_session_types.hpp"
#include "edit/geometry/types.hpp"
#include "edit/graph/repair_operation.hpp"
#include "edit/history/pipeline_edit_batch.hpp"

namespace altraw {
/// One requested change. The owner resolves omitted fields against the preceding edits.
struct RepairEdit {
  enum class Action { Add, Update, Remove, FindSource };
  Action                    action;
  std::string               id;
  std::vector<Vector2>      points;
  std::optional<float>      radius;
  std::optional<Vector2>    source;
  std::optional<RepairMode> mode;
  std::optional<bool>       enabled;
};

/// The owner keeps the uncommitted stroke available for a manual source or retry.
/// The render worker may finish reading it after cancellation.
struct RepairDraft {
  std::string          id;
  std::vector<Vector2> path;
  float                radius;
};

/// Owner notification. A pending release keeps its immutable target alive for the overlay.
/// Read accepted rows from the working document. A failed write has no failed search.
struct RepairNotice {
  bool                               open    = false;
  bool                               waiting = false;
  std::shared_ptr<const RepairDraft> draft;
  std::string                        find_id;
  std::string                        error;
};

/// One command for the current photo. Open installs the observer until Finish or Cancel.
struct EditorRepairInput {
  enum class Kind { Open, Spot, Find, Change, Discard, Finish, Cancel, Undo, Redo, Poll };
  Kind                               kind;
  EditorSessionIdentity              image;
  std::shared_ptr<const RepairDraft> draft;
  std::string                        id;
  RepairChange                       change;
  std::function<void(RepairNotice)>  observe;
};
}  // namespace altraw
