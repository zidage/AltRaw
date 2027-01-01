//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#include "app/adjustment_transfer_types.hpp"
#include "app/editor_comparison_types.hpp"
#include "app/editor_render_intent.hpp"
#include "app/editor_session_render_controller.hpp"
#include "app/editor_session_request_ids.hpp"
#include "app/editor_session_types.hpp"
#include "edit/graph/graph_ids.hpp"
#include "edit/history/commit_types.hpp"
#include "edit/history/edit_commit_attribution.hpp"
#include "edit/history/pipeline_edit_batch.hpp"

namespace altraw {

/// Stable identifier assigned when a user command enters the session queue.
struct EditorSessionOperationId {
  std::uint64_t   command_id  = 0;
  sl_element_id_t element_id  = 0;
  image_id_t      image_id    = 0;

  [[nodiscard]] auto valid() const -> bool { return command_id != 0; }
};

/// User mutations accepted by EditorSessionCommandQueue.
enum class EditorSessionCommandKind : std::uint8_t {
  OpenImage = 0,
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  BrushInput,
#endif
  SelectImage,
  CloseEditor,
  Shutdown,
  PreviewAdjustment,
  CommitAdjustment,
  EditMask,
  Undo,
  Redo,
  MoveHead,
  DiscardChanges,
  CheckoutVersion,
  CreateRootVersion,
  BranchVersion,
  RenameVersion,
  RemoveVersion,
  ApplyPaste,
  RetrySave,
  DiscardAndContinue,
  CancelPendingNavigation,
  RequestViewChange,
  /// Show a region of the working document in a presentation target other than the editor
  /// target, or change that region (#1489).
  ShowDetailRegion,
  /// Forget the region of such a target and cancel its renders.
  CloseDetailRegion,
  SetPresentationTarget,
  SetPresentationSize,
  SetGeometryOverlay,
  /// The bound viewport was suspended (minimized/hidden) or resumed.
  SetPresentationSuspended,
  /// An export released the editor GPU resources, or ended.
  SetSuspendedForGpuRelease,
  SetAdjustmentProjectionNode,
  RenameColorGrade,
  SetColorGradeDeletionProtected,
  /// Show or hide one Color Grade as one history commit that renders.
  SetColorGradeEnabled,
  SetColorGradeMix,
  EditNodeGraph,
  /// Mask Groups: insert one clean Color Grade at the top of the backbone.
  InsertColorGradeAtTop,
  /// Mask Groups: remove one Color Grade and bridge its backbone neighbors.
  RemoveColorGradeAndBridge,
  PersistCurrent,
  /// Open the editor comparison: capture the working values and render the default pair.
  OpenComparison,
  /// Select the kind and both sources of the open comparison and render the new pair.
  SelectComparisonSources,
  /// Render the selected pair of the open comparison again.
  RetryComparison,
  /// Close the open comparison and release its documents and images.
  CloseComparison,
  /// Render Root and the working values of the open image to host pixels for a client.
  RenderPreviewImages,
  /// Render the AI Mask analysis image of the open image, or give only its image key.
  RenderAiMaskAnalysisImage,
  /// Render the LUT browser preview of one LUT on the import root of the open image.
  RenderLutPreview,
  /// Render the preset browser preview of one preset on the import root of the open image.
  RenderPresetPreview,
  /// Open an AI Mask edit session on a Color Grade: acquire the AiMaskEdit lease.
  OpenAiMaskEdit,
  /// Store the asset of the open AI Mask edit and publish one AddMask or ReplaceMaskSource.
  CommitAiMaskEdit,
  /// End the open AI Mask edit without a change.
  CancelAiMaskEdit,
  /// Present the current coverage of the AI Mask edit session (SM8.7).
  UpdateAiMaskCandidateCoverage,
  /// Select one committed AI Mask as the coverage preview and present it.
  SelectMaskCoveragePreview,
  /// Forget and hide the coverage preview.
  ClearMaskCoveragePreview,
  /// Present the newest coverage request again after a failed presentation.
  RetryMaskCoveragePreview,
  /// Present the newest coverage request again after the viewport lost the displayed coverage.
  PresentMaskCoverageAgain,
  /// Show the coverage of one Mask from the photo renders (Mask ranges D8).
  ShowMaskRangeCoverage,
  /// Hide the range probe coverage.
  HideMaskRangeCoverage,
  /// Count the curve input of one Color Grade in the editor renders (issue #888).
  ShowCurveInputHistogram,
  /// Stop the curve input histogram.
  HideCurveInputHistogram,
  /// Sample one point of one pipeline value in the next editor render (issue #1457).
  SamplePipelinePoint,
  RepairInput,
};

/// Worker messages that are delivered back to the session owner.
enum class EditorSessionCompletionKind : std::uint8_t {
  ImageStateLoaded = 0,
  JournalCommitFinished,
  MaterializationFinished,
  RenderResult,
  ThumbnailRefreshFinished,
  PipelineSnapshotBuilt,
  WorkerRequestFailed,
  NavigationFinished,
  /// A history save checkpoint (Rename/Remove/Paste publication or a
  /// dirty-journal flush before a retained transfer) reached its terminal
  /// outcome. Carries success, session generation, last journal sequence, and
  /// the operation that started the checkpoint.
  SaveCheckpointFinished,
};

/// State of the session command admission policy.
enum class EditorSessionQueueState : std::uint8_t {
  Accepting = 0,
  ShuttingDown,
  Stopped,
};

/// Fully typed user command. The queue stamps `operation.command_id`
/// before reduction; all other fields are immutable command input.
struct EditorSessionCommand {
  EditorSessionOperationId                operation{};
  EditorSessionCommandKind                kind              = EditorSessionCommandKind::OpenImage;
  sl_element_id_t                         element_id        = 0;
  image_id_t                              image_id          = 0;
  EditorAdjustmentPatch                   patch{};
  EditorRenderReason                      view_reason = EditorRenderReason::ZoomPan;
  std::optional<ViewportRenderRegion>     view_region;
  /// RequestViewChange during a comparison: the region of the B target (slot 1).
  std::optional<ViewportRenderRegion>     comparison_view_region;
  version_ref_id_t                        version_id{};
  commit_hash_t                           commit_id{};
  AdjustmentTransferPackage               transfer_package{};
  std::string                             text;
  /// Author of a Paste or node edit. An absent value identifies a user edit.
  std::optional<EditCommitAttribution>    attribution;
  bool                                    persist_changes = true;
  /// Presentation binding for SetPresentationTarget / SetPresentationSize /
  /// SetGeometryOverlay, and the region target of ShowDetailRegion / CloseDetailRegion.
  /// Unused by other command kinds.
  PresentationSinkId                      presentation_sink_id = 0;
  int                                     presentation_width   = 0;
  int                                     presentation_height  = 0;
  bool                                    geometry_overlay_active = false;
  /// SetPresentationSuspended only.
  bool                                    presentation_suspended  = false;
  /// SetSuspendedForGpuRelease only.
  bool                                    suspended_for_gpu_release = false;
  NodeId                                  node_id;
  /// Desired deletion-only protection for SetColorGradeDeletionProtected.
  bool                                    deletion_protected = false;
  /// Desired visibility for SetColorGradeEnabled.
  bool                                    node_enabled       = true;
  /// InsertColorGradeAtTop only: the backbone node the caller expects directly
  /// before DRT/Post. Re-verified on the owner thread so a queued request can
  /// never insert above a predecessor that changed after submission.
  NodeId                                  expected_predecessor_id;
  NodeGraphTopologyChange                 topology_change{};
  /// OpenComparison / SelectComparisonSources: comparison kind and sources.
  EditorComparisonKind                    comparison_kind = EditorComparisonKind::BeforeAfter;
  EditorComparisonSource                  comparison_a    = EditorComparisonSource::Root();
  EditorComparisonSource                  comparison_b    = EditorComparisonSource::Current();
  /// CloseComparison: refresh the current document with @ref view_region after the close.
  bool                                    comparison_refresh = false;
};

/// Typed worker completion. Payload-specific values are kept as
/// immutable fields so the worker never needs a callback into session code.
struct EditorSessionCompletion {
  EditorSessionCompletionKind  kind = EditorSessionCompletionKind::WorkerRequestFailed;
  EditorSessionOperationId     operation{};
  std::uint64_t                request_id         = 0;
  std::uint64_t                task_id            = 0;
  ImageLoadRequestId           image_load_request{};
  sl_element_id_t              element_id         = 0;
  image_id_t                   image_id           = 0;
  bool                         success            = false;
  bool                         durable            = false;
  bool                         materialized       = false;
  std::optional<std::uint64_t> last_journal_sequence;
  EditorRenderResult           render_result{};
  EditorRenderEvent            render_event{};
  bool                         navigation_success = false;
  bool                         retained_image     = false;
  /// NavigationFinished: the render a Version action routed (NavigationCompletion).
  std::optional<std::uint64_t> navigation_render_request_id;
  std::string                  message;
};

/// Delivery port for the thread that owns the editor session reducer.
class IEditorSessionCommandExecutor {
 public:
  virtual ~IEditorSessionCommandExecutor()                    = default;

  /// Post work to the owning thread. Implementations must never invoke `task`
  /// inline from this method.
  virtual void               Post(std::function<void()> task) = 0;

  /// True when the caller is already running on the owning thread.
  [[nodiscard]] virtual auto IsOwnerThread() const -> bool    = 0;

  /// Stop accepting work and wait for in-flight tasks to finish. Executors
  /// with a dedicated worker thread must join it here; executors that only
  /// run when explicitly driven keep the default no-op. Idempotent.
  virtual void               Shutdown() {}
};

/// Deterministic executor used by unit and integration tests. Posted work runs
/// only when `DrainOne` or `DrainAll` is called from the owner thread.
class EditorSessionManualCommandExecutor final : public IEditorSessionCommandExecutor {
 public:
  EditorSessionManualCommandExecutor();

  void               Post(std::function<void()> task) override;
  [[nodiscard]] auto IsOwnerThread() const -> bool override;

  /// Run one posted task and return false when no task is pending.
  auto               DrainOne() -> bool;
  /// Run all currently posted work, including work posted by a drained task.
  void               DrainAll();
  [[nodiscard]] auto pending() const -> std::size_t;

 private:
  mutable std::mutex                mutex_;
  std::queue<std::function<void()>> pending_;
  std::thread::id                   owner_thread_;
};

/// Production session-owner executor. A dedicated thread runs admitted work in
/// admission order. `Stop` lets the thread finish the posted work and exit;
/// destruction joins.
class EditorSessionThreadedCommandExecutor final : public IEditorSessionCommandExecutor {
 public:
  EditorSessionThreadedCommandExecutor();
  ~EditorSessionThreadedCommandExecutor() override;

  EditorSessionThreadedCommandExecutor(const EditorSessionThreadedCommandExecutor&) = delete;
  auto operator=(const EditorSessionThreadedCommandExecutor&)
      -> EditorSessionThreadedCommandExecutor&                                      = delete;

  void               Post(std::function<void()> task) override;
  [[nodiscard]] auto IsOwnerThread() const -> bool override;
  /// Stops the worker and joins it. Safe to call from any thread except the
  /// worker itself; tasks that were posted before still run.
  void               Shutdown() override;

  /// Stop waiting for future work. The thread runs every posted task, then
  /// exits. Tasks posted after the thread exits are discarded with the executor.
  void               Stop();

 private:
  void                              Run();

  mutable std::mutex            mutex_;
  std::condition_variable       cv_;
  std::queue<std::function<void()>> pending_;
  bool                          stopping_      = false;
  // Initialized before thread_: Run() stores the worker id on the new thread, and a later
  // member initializer would overwrite it, leaving no thread as the owner.
  std::atomic<std::thread::id>  owner_thread_{};
  std::thread                   thread_;
};

/// Serialized actor queue for editor-session command reduction and completion
/// delivery. The reducer runs on the executor owner thread and never holds the
/// queue mutex while invoking user code.
class EditorSessionCommandQueue final {
 public:
  using CommandHandler = std::function<void(EditorSessionCommand)>;
  using Task           = std::function<void()>;

  struct Submission {
    EditorSessionOperationId operation{};
    bool                     accepted = false;
    bool                     executed = false;
  };

  explicit EditorSessionCommandQueue(
      std::shared_ptr<IEditorSessionCommandExecutor> executor = nullptr);
  ~EditorSessionCommandQueue();

  EditorSessionCommandQueue(const EditorSessionCommandQueue&)            = delete;
  EditorSessionCommandQueue& operator=(const EditorSessionCommandQueue&) = delete;

  /// Admit one user command and reduce it in queue order. An owner-thread
  /// submission may execute before this method returns; a nested submission is
  /// retained until the active reduction returns.
  auto               Submit(EditorSessionCommand command, CommandHandler handler) -> Submission;

  /// Allocate a command id from the same sequence as Submit without queueing a command. Input
  /// that the pending-input queue admits synchronously uses it so its boundary has an id that
  /// the results of the later consume carry. Returns 0 once the queue stops accepting.
  auto                       ReserveCommandId() -> std::uint64_t;

  /// Post a completion to the owner thread. Unlike Submit, this path never
  /// runs the task inline, including when called from the owner thread.
  void               PostCompletion(Task task);

  /// @ref PostCompletion for a caller that can outlive this queue. The tasks of a stopped queue
  /// are dropped.
  [[nodiscard]] auto         CompletionPoster() const -> std::function<void(Task)>;

  /// Stop admitting user commands while allowing already-posted completion
  /// work to finish during shutdown.
  void               BeginShutdown();

  /// Stop the queue and discard work that has not started.
  void               Stop();

  [[nodiscard]] auto state() const -> EditorSessionQueueState;
  [[nodiscard]] auto pending() const -> std::size_t;
  [[nodiscard]] auto IsOwnerThread() const -> bool;
  [[nodiscard]] auto executor() const -> const std::shared_ptr<IEditorSessionCommandExecutor>& {
    return executor_;
  }

 private:
  struct SharedState;

  static void EnqueueAndDrain(const std::shared_ptr<SharedState>& state, Task task);

  std::shared_ptr<IEditorSessionCommandExecutor> executor_;
  std::shared_ptr<SharedState>                   state_;
};

}  // namespace altraw
