//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <QObject>
#include <QSet>
#include <QString>
#include <QtGlobal>
#include <cstdint>
#include <functional>
#include <vector>

#include "ui/alcedo_main/album_backend/background_task_controller.hpp"

namespace altraw::ui {

/// The reason why `AgentControlOwner` did not give control to an agent.
enum class AgentControlRefusal : std::uint8_t {
  None,
  /// Another caller holds control.
  HeldByOtherAgent,
  /// The editor has user slider input that a Release or Cancel boundary has not sealed yet.
  UnsealedEditorInput,
};

/// Owner of agent control in the GUI session: the turn-taking state between the user and an
/// automation agent (CLI or MCP).
///
/// While an agent holds control, one running background task of the kind `AgentControl` holds
/// the global `UserStateChange` lock. The user-facing adapters read that lock and refuse user
/// state changes. The editor session admission does not read it, so the commands of the agent
/// still run. The agent task is pinned: the task island and the task dialog keep it, with the
/// activity of the agent (one entry per state-changing command and its note), until the user
/// dismisses it.
///
/// Canceling the task is **Stop**: admission stops immediately, work drains and the task finishes
/// as Canceled. The next state-changing command of the agent is refused with "stopped by user",
/// so the agent stops and asks the user. When the user tells the agent to continue, the agent
/// calls `control.acquire` again. That acquire resumes the stopped task of the same holder, so
/// the session keeps one task and one activity list. The user does not select anything in the
/// application to let the agent continue.
///
/// Only this owner changes the control state (`held`, `holder_name`, `stopped_by_user`), and it
/// is the only caller of `UpdateTask`, `FinishTask`, `ResumeTask`, and the activity calls for
/// its task. GUI thread only.
class AgentControlOwner final : public QObject {
  Q_OBJECT
  Q_PROPERTY(bool held READ held NOTIFY ControlChanged)
  Q_PROPERTY(bool stoppedByUser READ stopped_by_user NOTIFY ControlChanged)
  Q_PROPERTY(QString holderName READ holder_name NOTIFY ControlChanged)
  /// The id of the newest agent task, also after the task finished. Empty before the first
  /// acquire.
  Q_PROPERTY(QString taskId READ task_id NOTIFY ControlChanged)

 public:
  /// Returns true while the editor has user input that no Release or Cancel boundary sealed.
  using UnsealedInputReader = std::function<bool()>;
  /// Returns true while the caller of RequestAcquire still waits for the answer.
  using AcquireWaitCheck    = std::function<bool()>;
  using AcquireDone         = std::function<void(AgentControlRefusal)>;

  /// @p tasks must outlive this owner.
  explicit AgentControlOwner(BackgroundTaskController* tasks, QObject* parent = nullptr);

  /// Sets the reader of the editor pending input. Without a reader the editor has no unsealed
  /// input.
  void               SetUnsealedInputReader(UnsealedInputReader reader);

  [[nodiscard]] auto held() const -> bool { return held_; }
  /// True after the user stopped the agent, until an agent acquires control again.
  [[nodiscard]] auto stopped_by_user() const -> bool { return stopped_by_user_; }
  [[nodiscard]] auto holder_name() const -> QString { return holder_name_; }
  [[nodiscard]] auto task_id() const -> QString { return task_id_; }

  /// Gives control to @p holder_name. After a stop by the user, an acquire by the same holder
  /// resumes the stopped agent task while it is still in the task list; otherwise it registers
  /// a new agent task. The same caller can repeat acquisition with the same name.
  /// A display name alone grants no access. Refuses without a change when another holder holds
  /// control or the editor has unsealed input.
  auto TryAcquire(const QString& holder_name, const QString& caller = {}) -> AgentControlRefusal;
  /// TryAcquire, but when the editor has unsealed input, waits: RecheckPendingAcquires tries
  /// again until the acquire succeeds or is refused for another reason, or until @p still_waiting
  /// returns false (the caller stopped waiting, for example after its timeout). Calls @p done
  /// once with the outcome, never after @p still_waiting returned false.
  void RequestAcquire(const QString& holder_name, AcquireWaitCheck still_waiting, AcquireDone done,
                      const QString& caller = {});
  /// Tries the waiting acquires again. Call it when the editor pending input can have changed.
  void RecheckPendingAcquires();
  [[nodiscard]] auto pending_acquire_count() const -> std::size_t {
    return pending_acquires_.size();
  }

  /// The agent gives control back: the agent task finishes as Succeeded. Returns false and
  /// changes nothing when no agent holds control.
  auto    Release(const QString& caller = {}) -> bool;
  /// Current writer identity is private to the transport. Never include it in a task.
  bool    Owns(const QString& caller) const { return held_ && caller == caller_; }
  /// The session supplies its asynchronous work and cancellation hooks on the owner thread.
  void    SetBackgroundWork(std::function<bool()> busy, std::function<void()> cancel);
  bool    Busy() const;
  /// Drop a lost writer and defer handover until the admitted operation has ended.
  void    Disconnect(const QString& caller);
  /// A live connection that missed a write deadline needs explicit acquisition before writing
  /// again.
  void    WriteTimedOut(const QString& caller);
  void    WorkChanged();
  /// Only a running host command may open a child channel. Empty means refusal.
  QString StartChild(const QString& parent);
  /// The child cannot return control until its admitted requests and background work end.
  bool ChildDrained() const { return running_commands_.size() <= 1 && !(busy_ && busy_()); }
  void    EndChild(const QString& child);
  bool    MayWrite(const QString& caller, bool headless) const;
  bool    MayCancel(const QString& caller, bool headless) const {
    return MayContinue() && child_.isEmpty() &&
           (Owns(caller) || (headless && !held_ && AllowsImplicitWrite(caller)));
  }
  bool             MayContinue() const { return !draining_ && !stopped_by_user_ && !interrupted_; }
  /// Track a single implicit headless operation without creating a GUI task.
  quint64          BeginImplicit(const QString& caller);
  /// Stop: cancels the agent task. The task finishes as Canceled after pending writes end. No
  /// change when no agent holds control.
  Q_INVOKABLE void Stop();

  /// A state-changing agent command starts: the agent task gets an activity entry with
  /// @p summary and @p note (the reason that the agent gave, may be empty), and its detail
  /// shows @p summary. Returns a token for EndCommand, or 0 when no agent holds control.
  auto             BeginCommand(const QString& summary, const QString& note) -> quint64;
  /// The command of @p token ended: its activity entry shows @p succeeded, also when the user
  /// stopped the agent while it ran. The task detail shows the newest command that still runs,
  /// or the waiting text.
  void             EndCommand(quint64 token, bool succeeded);
  /// The task detail between commands.
  static auto      WaitingDetail() -> QString;

 signals:
  /// `held`, `holder_name`, or `stopped_by_user` changed. Emitted once per change.
  void ControlChanged();

 private:
  struct PendingAcquire {
    QString          holder_name_;
    QString          caller_;
    AcquireWaitCheck still_waiting_;
    AcquireDone      done_;
  };
  struct RunningCommand {
    quint64 token_ = 0;
    /// The agent task and the activity entry of the command.
    QString task_id_;
    quint64 activity_id_ = 0;
    QString summary_;
  };

  /// Only live sockets can need reacquisition. Disconnect removes the entry.
  QSet<QString>               require_acquire_;
  bool                        AllowsImplicitWrite(const QString& caller) const;
  void                        InterruptWriter(const QString& caller);
  QString                     caller_;
  QString                     child_;
  bool                        draining_    = false;
  bool                        interrupted_ = false;
  std::function<bool()>       busy_;
  std::function<void()>       cancel_;
  void                        StopByUser();
  void                        PublishTaskDetail();
  [[nodiscard]] auto          HasUnsealedInput() const -> bool;
  [[nodiscard]] auto          CancelCallback() -> std::function<void()>;

  BackgroundTaskController*   tasks_ = nullptr;
  UnsealedInputReader         unsealed_input_reader_;
  bool                        held_            = false;
  bool                        stopped_by_user_ = false;
  QString                     holder_name_;
  /// The holder that held control when the user stopped it. An acquire by this holder resumes
  /// the stopped task.
  QString                     stopped_holder_name_;
  QString                     task_id_;
  std::vector<PendingAcquire> pending_acquires_;
  std::vector<RunningCommand> running_commands_;
  quint64                     next_command_token_ = 0;
};

}  // namespace altraw::ui
