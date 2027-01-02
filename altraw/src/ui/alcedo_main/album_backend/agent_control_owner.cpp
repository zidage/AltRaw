//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "ui/alcedo_main/album_backend/agent_control_owner.hpp"

#include <QMetaObject>
#include <QPointer>
#include <QUuid>
#include <algorithm>
#include <utility>

#include "ui/alcedo_main/i18n.hpp"

namespace altraw::ui {

AgentControlOwner::AgentControlOwner(BackgroundTaskController* tasks, QObject* parent)
    : QObject(parent), tasks_(tasks) {}

void AgentControlOwner::SetUnsealedInputReader(UnsealedInputReader reader) {
  unsealed_input_reader_ = std::move(reader);
}

auto AgentControlOwner::HasUnsealedInput() const -> bool {
  return unsealed_input_reader_ && unsealed_input_reader_();
}

auto AgentControlOwner::CancelCallback() -> std::function<void()> {
  // The task registry calls the cancel callback inside CancelTask, before CancelTask returns.
  // StopByUser changes the control state at once and finishes the task after CancelTask.
  QPointer<AgentControlOwner> self = this;
  return [self]() {
    if (self != nullptr) {
      self->StopByUser();
    }
  };
}

void AgentControlOwner::SetBackgroundWork(std::function<bool()> busy,
                                          std::function<void()> cancel) {
  busy_   = std::move(busy);
  cancel_ = std::move(cancel);
}

bool AgentControlOwner::Busy() const {
  return !running_commands_.empty() || !child_.isEmpty() || (busy_ && busy_());
}

bool AgentControlOwner::AllowsImplicitWrite(const QString& caller) const {
  // The initiating connection can still cancel its task after the start command replied.
  return !caller.startsWith("cli:") && !caller.startsWith("child:") &&
         !require_acquire_.contains(caller) && (caller_.isEmpty() || caller == caller_ || !Busy());
}

bool AgentControlOwner::MayWrite(const QString& caller, bool headless) const {
  if (draining_ || stopped_by_user_ || interrupted_ || (busy_ && busy_())) return false;
  if (!child_.isEmpty()) return caller == child_ && running_commands_.size() == 1;
  if (!running_commands_.empty()) return false;
  return held_ ? Owns(caller) : headless && AllowsImplicitWrite(caller);
}

QString AgentControlOwner::StartChild(const QString& parent) {
  if (!MayContinue() || caller_ != parent || !child_.isEmpty() || running_commands_.size() != 1 ||
      (busy_ && busy_()))
    return {};
  child_ = "child:" + QUuid::createUuid().toString();
  return child_;
}

void AgentControlOwner::EndChild(const QString& child) {
  if (child != child_ || child.isEmpty()) return;
  child_.clear();
  WorkChanged();
}

quint64 AgentControlOwner::BeginImplicit(const QString& caller) {
  if (running_commands_.empty()) caller_ = caller;
  running_commands_.push_back({++next_command_token_, {}, 0, {}});
  return next_command_token_;
}

void AgentControlOwner::Disconnect(const QString& caller) {
  require_acquire_.remove(caller);
  InterruptWriter(caller);
}

void AgentControlOwner::WriteTimedOut(const QString& caller) {
  if (caller.startsWith("socket:")) require_acquire_.insert(caller);
  InterruptWriter(caller);
}

void AgentControlOwner::InterruptWriter(const QString& caller) {
  if (caller == child_ && !child_.isEmpty()) {
    // The action still owns the channel until its admitted command drains.
    interrupted_ = true;
    return;
  }
  if (caller != caller_ || (!held_ && running_commands_.empty())) return;
  interrupted_ = true;
  if (held_) {
    held_ = false;
    holder_name_.clear();
    draining_ = true;
    emit ControlChanged();
  }
  if (cancel_) cancel_();
  WorkChanged();
}

void AgentControlOwner::WorkChanged() {
  if (Busy()) return;
  if (!held_) caller_.clear();
  interrupted_ = false;
  if (!draining_) return;
  draining_ = false;
  tasks_->FinishTask(task_id_, BackgroundTaskState::Canceled,
                     stopped_by_user_ ? Tr("Stopped. Tell the agent to continue.")
                                      : Tr("Control returned to you."));
}

auto AgentControlOwner::TryAcquire(const QString& holder_name, const QString& caller)
    -> AgentControlRefusal {
  if (Busy() || draining_ || caller.startsWith("child:"))
    return AgentControlRefusal::HeldByOtherAgent;
  if (held_) {
    return Owns(caller) && holder_name == holder_name_ ? AgentControlRefusal::None
                                                       : AgentControlRefusal::HeldByOtherAgent;
  }
  if (HasUnsealedInput()) {
    return AgentControlRefusal::UnsealedEditorInput;
  }

  require_acquire_.remove(caller);
  caller_            = caller;
  held_        = true;
  holder_name_ = holder_name;
  // The user told the agent to continue: the stopped session continues in its own task. The
  // user can have dismissed that task, or another holder acquires; then a new task starts.
  const bool resumed = stopped_by_user_ && holder_name == stopped_holder_name_ &&
                       tasks_->ResumeTask(task_id_, WaitingDetail(), CancelCallback());
  stopped_by_user_ = false;
  stopped_holder_name_.clear();
  if (resumed) {
    (void)tasks_->AppendTaskActivity(task_id_, Tr("The agent continued."), QString(),
                                     BackgroundTaskActivityState::Succeeded);
  } else {
    BackgroundTaskSnapshot snapshot;
    snapshot.kind_             = BackgroundTaskKind::AgentControl;
    snapshot.state_            = BackgroundTaskState::Running;
    snapshot.title_            = holder_name;
    snapshot.detail_           = WaitingDetail();
    snapshot.progress_percent_ = -1;
    snapshot.cancelable_       = true;
    snapshot.shutdown_policy_  = BackgroundTaskShutdownPolicy::CancelAndWait;
    snapshot.pinned_           = true;
    snapshot.locks_.push_back(InteractionLock{InteractionCapability::UserStateChange, 0,
                                              Tr("An agent controls the session.")});
    task_id_ = tasks_->RegisterTask(snapshot, CancelCallback());
    (void)tasks_->AppendTaskActivity(task_id_, Tr("The agent took control."), QString(),
                                     BackgroundTaskActivityState::Succeeded);
  }
  emit ControlChanged();
  return AgentControlRefusal::None;
}

void AgentControlOwner::RequestAcquire(const QString& holder_name, AcquireWaitCheck still_waiting,
                                       AcquireDone done, const QString& caller) {
  std::erase_if(pending_acquires_,
                [](const PendingAcquire& p) { return p.still_waiting_ && !p.still_waiting_(); });
  if (!pending_acquires_.empty()) {
    done(AgentControlRefusal::HeldByOtherAgent);
    return;
  }
  const AgentControlRefusal refusal = TryAcquire(holder_name, caller);
  if (refusal != AgentControlRefusal::UnsealedEditorInput) {
    done(refusal);
    return;
  }
  pending_acquires_.push_back(
      PendingAcquire{holder_name, caller, std::move(still_waiting), std::move(done)});
}

void AgentControlOwner::RecheckPendingAcquires() {
  // A done callback can start another request, so the list is taken first.
  std::vector<PendingAcquire> pending = std::move(pending_acquires_);
  pending_acquires_.clear();
  for (auto& request : pending) {
    if (request.still_waiting_ && !request.still_waiting_()) {
      continue;
    }
    const AgentControlRefusal refusal = TryAcquire(request.holder_name_, request.caller_);
    if (refusal == AgentControlRefusal::UnsealedEditorInput) {
      pending_acquires_.push_back(std::move(request));
      continue;
    }
    request.done_(refusal);
  }
}

auto AgentControlOwner::Release(const QString& caller) -> bool {
  if (!Owns(caller) || Busy()) {
    return false;
  }
  held_ = false;
  caller_.clear();
  holder_name_.clear();
  (void)tasks_->AppendTaskActivity(task_id_, Tr("The agent gave control back to you."), QString(),
                                   BackgroundTaskActivityState::Succeeded);
  tasks_->FinishTask(task_id_, BackgroundTaskState::Succeeded, Tr("Control returned to you."));
  emit ControlChanged();
  return true;
}

void AgentControlOwner::Stop() {
  if (held_) {
    (void)tasks_->CancelTask(task_id_);
  }
}

void AgentControlOwner::StopByUser() {
  if (!held_) {
    return;
  }
  if (caller_.startsWith("socket:")) require_acquire_.insert(caller_);
  held_                = false;
  stopped_by_user_     = true;
  draining_            = true;
  stopped_holder_name_ = holder_name_;
  holder_name_.clear();
  (void)tasks_->AppendTaskActivity(task_id_, Tr("You stopped the agent."), QString(),
                                   BackgroundTaskActivityState::Succeeded);
  // FinishTask drops the cancel callback that is running now, so it runs after CancelTask.
  if (cancel_) cancel_();
  QMetaObject::invokeMethod(this, &AgentControlOwner::WorkChanged, Qt::QueuedConnection);
  emit ControlChanged();
}

auto AgentControlOwner::BeginCommand(const QString& summary, const QString& note) -> quint64 {
  if (!held_) {
    return 0;
  }
  const quint64 token = ++next_command_token_;
  const quint64 activity_id =
      tasks_->AppendTaskActivity(task_id_, summary, note, BackgroundTaskActivityState::Running);
  running_commands_.push_back(RunningCommand{token, task_id_, activity_id, summary});
  PublishTaskDetail();
  return token;
}

void AgentControlOwner::EndCommand(quint64 token, bool succeeded) {
  const auto found =
      std::find_if(running_commands_.begin(), running_commands_.end(),
                   [token](const RunningCommand& command) { return command.token_ == token; });
  if (found == running_commands_.end()) {
    return;
  }
  if (!found->task_id_.isEmpty())
    tasks_->FinishTaskActivity(
        found->task_id_, found->activity_id_,
        succeeded ? BackgroundTaskActivityState::Succeeded : BackgroundTaskActivityState::Failed);
  if (found == running_commands_.begin()) child_.clear();
  running_commands_.erase(found);
  WorkChanged();
  PublishTaskDetail();
}

auto AgentControlOwner::WaitingDetail() -> QString { return Tr("Waiting for the next command"); }

void AgentControlOwner::PublishTaskDetail() {
  if (!held_) {
    return;
  }
  QString detail = WaitingDetail();
  for (auto it = running_commands_.rbegin(); it != running_commands_.rend(); ++it) {
    if (it->task_id_ == task_id_) {
      detail = it->summary_;
      break;
    }
  }
  tasks_->UpdateTask(task_id_, holder_name_, detail, -1);
}

}  // namespace altraw::ui
