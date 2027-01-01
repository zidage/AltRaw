//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <optional>

#include "app/editor_session_ports.hpp"
#include "app/mask_edit_history.hpp"
#include "edit/history/commit_types.hpp"
#include "edit/history/pipeline_edit_batch.hpp"

namespace altraw {

/// One owner-thread edit on a leased photo and Version. The history port and its lease must
/// outlive this session. Finish before switching photo or Version. An exception blocks exit
/// and leaves the applied prefix available for Undo, retry or Cancel.
class RepairEditSession {
 public:
  RepairEditSession(IEditorHistoryPort& history, EditorHistoryGuardHandle guard);
  RepairEditSession(const RepairEditSession&)                    = delete;
  auto operator=(const RepairEditSession&) -> RepairEditSession& = delete;

  /// Start a worker only after the preceding result reaches the working preview. The worker
  /// owns its inputs and returns a value. It must never call back into the session.
  using Release = std::function<std::future<RepairChange>()>;
  void               Enqueue(Release release);
  /// Publish ready releases in order. Rethrow the first failure until explicitly discarded.
  void               Poll();
  /// Discard the failed release and all input that depends on it. Keep earlier edits.
  void               DiscardPending();
  /// Drain prior releases, then preview one edit. Return false for an unchanged replacement.
  auto               Apply(RepairChange change) -> bool;
  /// Drain releases before moving the local cursor. Return false at either history limit.
  auto               Step(bool undo) -> bool;
  [[nodiscard]] auto CanUndo() const -> bool { return open_ && steps_.CanUndo(); }
  [[nodiscard]] auto CanRedo() const -> bool { return open_ && steps_.CanRedo(); }
  [[nodiscard]] auto Open() const -> bool { return open_; }
  /// Drain accepted releases and publish at most one photo edit. Return true for a new commit.
  auto               Finish() -> bool;
  /// Run the owner's photo or Version transition only after a successful Finish, including
  /// a net-zero exit. A write failure leaves this session open and the old lease in place.
  void               FinishAndSwitch(const std::function<void()>& transition);
  /// Drop outstanding results and reverse only the applied prefix without writing history.
  void               Cancel();

 private:
  void                     CheckOpen() const;
  void                     Drain(bool wait);
  auto                     Preview(RepairChange change) -> bool;
  void                     Edit(const IEditorHistoryPort::MaskDocumentOp& operation);
  auto                     Close(bool cancel) -> bool;

  IEditorHistoryPort&      history_;
  EditorHistoryGuardHandle guard_;
  version_ref_id_t         version_;
  MaskEditHistory<std::optional<PipelineEditBatch>> steps_;
  std::deque<Release>                               pending_;
  std::future<RepairChange>                         running_;
  std::exception_ptr                                failure_;
  bool                                              open_ = true;
};
}  // namespace altraw
