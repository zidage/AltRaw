//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "app/editor_image_render_port.hpp"
#include "app/editor_repair_input.hpp"
#include "app/editor_session_ports.hpp"
#include "app/mask_edit_history.hpp"
#include "edit/geometry/resolved_render_geometry.hpp"
#include "edit/geometry/types.hpp"
#include "edit/history/commit_types.hpp"
#include "edit/history/edit_commit_attribution.hpp"
#include "edit/history/pipeline_edit_batch.hpp"
#include "edit/input/prepared_raw_input.hpp"
#include "edit/runtime/vulkan/vulkan_render_device.hpp"

namespace altraw {

/// One owner-thread edit on a leased photo and Version. The history port and its lease must
/// outlive this session. Finish before switching photo or Version. An exception blocks exit
/// and leaves the applied prefix available for Undo, retry or Cancel.
class RepairEditSession {
 public:
  RepairEditSession(IEditorHistoryPort& history, EditorHistoryGuardHandle guard,
                    std::optional<EditCommitAttribution> attribution = {});
  RepairEditSession(const RepairEditSession&)                    = delete;
  auto operator=(const RepairEditSession&) -> RepairEditSession& = delete;

  /// Start a worker only after the preceding result reaches the working preview. The worker
  /// owns its inputs and returns a value. It must never call back into the session.
  using Release = std::function<std::future<RepairChange>()>;
  void               Enqueue(Release release);
  /// Run the job on the render worker after Lens. Return the accepted edit or propagate
  /// the search error through the future. The job never accesses the live session.
  using Search       = std::function<RepairChange(VulkanRenderDevice&, const PreparedRawInput&)>;
  using SubmitSearch = std::function<std::future<RepairChange>(Search)>;
  /// Submit against the exact photo frame. Notify the owner only after the future is ready.
  static auto Worker(IEditorImageRenderPort* port, image_id_t image, ImageLoadRequestId request,
                     std::function<void()> ready) -> SubmitSearch;
  /// Append an automatic Heal after all preceding releases have reached preview.
  void               EnqueueSpot(std::shared_ptr<const RepairDraft> draft, SubmitSearch submit);
  /// Explicitly replace only the source of the selected repair, keeping its mode and order.
  void               EnqueueFindSource(std::string id, SubmitSearch submit);
  /// Publish ready releases in order. Rethrow the first failure until explicitly discarded.
  void               Poll();
  /// Report the release currently being processed, including a failed search.
  [[nodiscard]] auto Notice(std::string error = {}) const -> RepairNotice;
  [[nodiscard]] bool Pending() const { return !pending_.empty(); }
  [[nodiscard]] bool Failed() const { return bool(failure_); }
  /// Discard the failed release and all input that depends on it. Keep earlier edits.
  void               DiscardPending();
  /// Drain prior releases, then preview one edit. Return false for an unchanged replacement.
  auto               Apply(RepairChange change) -> bool;
  /// Resolve a complete command on the owner. Wait for any requested search before returning.
  void               ApplyEdit(const RepairEdit& edit, const ResolvedRenderGeometry& geometry,
                               const SubmitSearch& submit);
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
  void QueueSearch(std::shared_ptr<const RepairDraft> draft, std::string id, SubmitSearch submit);
  void                     Drain(bool wait);
  auto                     Preview(RepairChange change) -> bool;
  void                     Edit(const IEditorHistoryPort::MaskDocumentOp& operation);
  auto                     Close(bool cancel) -> bool;

  IEditorHistoryPort&      history_;
  EditorHistoryGuardHandle guard_;
  std::optional<EditCommitAttribution> attribution_;
  version_ref_id_t         version_;
  MaskEditHistory<std::optional<PipelineEditBatch>> steps_;
  struct PendingRelease {
    Release                            run;
    std::shared_ptr<const RepairDraft> draft;
    std::string                        find_id;
  };
  std::deque<PendingRelease>                        pending_;
  std::future<RepairChange>                         running_;
  std::exception_ptr                                failure_;
  bool                                              open_ = true;
};
}  // namespace altraw
