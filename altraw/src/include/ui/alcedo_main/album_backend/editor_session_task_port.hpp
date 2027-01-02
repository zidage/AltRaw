//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <QPointer>
#include <QString>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "app/editor_session_ports.hpp"
#include "ui/alcedo_main/album_backend/background_task_controller.hpp"

namespace altraw::ui {

/// Publishes the editor-save task and its navigation locks to the shared task
/// controller. It owns only task IDs and never coordinates save persistence.
class EditorSessionTaskPort final : public altraw::IEditorTaskPort {
 public:
  /// Construct a task port around the optional application task controller.
  explicit EditorSessionTaskPort(BackgroundTaskController* background_tasks = nullptr);

  /// Replace the task controller used for subsequent task registrations.
  void SetBackgroundTasks(BackgroundTaskController* background_tasks);
  /// Register one logical editor operation and return its local ID.
  auto BeginTask(const std::string& name, sl_element_id_t element_id) -> std::uint64_t override;
  /// Finish a previously registered logical editor operation.
  void EndTask(std::uint64_t task_id, bool success, const std::string& message) override;

 private:
  BackgroundTaskController*                  background_tasks_ = nullptr;
  mutable std::mutex                         mutex_;
  std::uint64_t                              next_id_ = 0;
  struct Registration {
    QPointer<BackgroundTaskController> tasks;
    // Only the registry thread accesses the string. Its queued calls can outlive this port.
    std::shared_ptr<QString>           ui_id;
  };
  std::unordered_map<std::uint64_t, Registration> active_tasks_;
};

}  // namespace altraw::ui
