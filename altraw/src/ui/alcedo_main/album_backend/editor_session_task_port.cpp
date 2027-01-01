//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "ui/alcedo_main/album_backend/editor_session_task_port.hpp"

#include <QMetaObject>
#include <QObject>
#include <QThread>
#include <QVariantList>
#include <memory>
#include <utility>

#include "ui/alcedo_main/album_backend/background_task_controller.hpp"

namespace altraw::ui {

EditorSessionTaskPort::EditorSessionTaskPort(BackgroundTaskController* background_tasks)
    : background_tasks_(background_tasks) {}

void EditorSessionTaskPort::SetBackgroundTasks(BackgroundTaskController* background_tasks) {
  std::scoped_lock lock(mutex_);
  background_tasks_ = background_tasks;
}

auto EditorSessionTaskPort::BeginTask(const std::string& name, sl_element_id_t element_id)
    -> std::uint64_t {
  std::uint64_t             task_id = 0;
  BackgroundTaskController* tasks   = nullptr;
  {
    std::scoped_lock lock(mutex_);
    task_id = ++next_id_;
    tasks   = background_tasks_;
  }
  if (!tasks) {
    return task_id;
  }

  BackgroundTaskSnapshot snapshot;
  snapshot.kind_             = BackgroundTaskKind::EditorSave;
  snapshot.state_            = BackgroundTaskState::Running;
  // The internal task name "editor_save" is never user-facing; publish a
  // localized Editor Save title so the bar/popover never surface the key.
  snapshot.title_  = (name.empty() || name == "editor_save")
                         ? QObject::tr("Editor Save")
                         : QString::fromUtf8(name.c_str());
  snapshot.detail_ = QObject::tr("Saving editor changes");
  snapshot.progress_percent_ = -1;
  snapshot.cancelable_       = false;
  snapshot.shutdown_policy_  = BackgroundTaskShutdownPolicy::WaitForFinish;
  if (element_id != 0) {
    snapshot.affected_targets_ = QVariantList{static_cast<qulonglong>(element_id)};
  }
  const QString save_reason = QObject::tr("Saving editor changes");
  snapshot.locks_           = {
      {InteractionCapability::SelectEditorImage, 0, save_reason},
      {InteractionCapability::SwitchWorkspace, 0, save_reason},
      {InteractionCapability::CheckoutVersion, 0, save_reason},
      {InteractionCapability::PasteAdjustments, 0, save_reason},
  };
  auto ui_id   = std::make_shared<QString>();
  auto publish = [tasks, ui_id, snapshot = std::move(snapshot)] {
    *ui_id = tasks->RegisterTask(snapshot);
  };
  QMetaObject::invokeMethod(tasks, std::move(publish), Qt::AutoConnection);
  {
    std::scoped_lock lock(mutex_);
    active_tasks_.emplace(task_id, Registration{tasks, std::move(ui_id)});
  }
  return task_id;
}

void EditorSessionTaskPort::EndTask(std::uint64_t task_id, bool success,
                                    const std::string& message) {
  Registration registration;
  {
    std::scoped_lock lock(mutex_);
    auto             it = active_tasks_.find(task_id);
    if (it == active_tasks_.end()) return;
    registration = std::move(it->second);
    active_tasks_.erase(it);
  }
  auto* tasks = registration.tasks.data();
  if (!tasks) return;
  const auto& ui_id       = registration.ui_id;
  const auto final_state = success ? BackgroundTaskState::Succeeded : BackgroundTaskState::Failed;
  const auto detail      = QString::fromUtf8(message.c_str());
  auto        finish      = [tasks, ui_id, final_state, detail] {
    tasks->FinishTask(*ui_id, final_state, detail);
  };
  // A UI close can finish a worker save before the queued registration runs.
  if (QThread::currentThread() == tasks->thread() && !ui_id->isEmpty()) {
    finish();
  } else {
    QMetaObject::invokeMethod(tasks, std::move(finish), Qt::QueuedConnection);
  }
}

}  // namespace altraw::ui
