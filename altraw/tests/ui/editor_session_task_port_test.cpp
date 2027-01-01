//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "ui/alcedo_main/album_backend/editor_session_task_port.hpp"

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QEvent>
#include <QThread>
#include <thread>
#include <vector>

#include "ui/alcedo_main/album_backend/background_task_controller.hpp"

namespace altraw::ui {
namespace {

TEST(EditorSessionTaskPortTest, RegistersEditorSaveLocksAndFinishesTask) {
  BackgroundTaskController tasks;
  EditorSessionTaskPort    port(&tasks);

  const auto               task_id = port.BeginTask("editor_save", 42);
  ASSERT_NE(task_id, 0u);
  ASSERT_EQ(tasks.RunningCount(), 1);

  const auto locks = tasks.ActiveLocks();
  ASSERT_EQ(locks.size(), 4u);
  EXPECT_EQ(locks[0].lock_.capability_, InteractionCapability::SelectEditorImage);
  EXPECT_EQ(locks[1].lock_.capability_, InteractionCapability::SwitchWorkspace);
  EXPECT_EQ(locks[2].lock_.capability_, InteractionCapability::CheckoutVersion);
  EXPECT_EQ(locks[3].lock_.capability_, InteractionCapability::PasteAdjustments);

  port.EndTask(task_id, true, "checkpoint finished");
  EXPECT_EQ(tasks.RunningCount(), 0);
  EXPECT_TRUE(tasks.ActiveLocks().empty());
  ASSERT_EQ(tasks.Tasks().size(), 1);
  EXPECT_EQ(tasks.Tasks().first().toMap().value("state").toString(), QStringLiteral("succeeded"));
}

TEST(EditorSessionTaskPortTest, MissingControllerStillReturnsLocalTaskId) {
  EditorSessionTaskPort port;
  const auto            task_id = port.BeginTask("editor_save", 42);

  EXPECT_NE(task_id, 0u);
  EXPECT_NO_THROW(port.EndTask(task_id, false, "failed"));
}

TEST(EditorSessionTaskPortTest, ChangingRegistryDoesNotFinishAnUnrelatedSave) {
  BackgroundTaskController first, second;
  EditorSessionTaskPort    port(&first);
  const auto               a = port.BeginTask("editor_save", 1);
  port.SetBackgroundTasks(&second);
  const auto b = port.BeginTask("editor_save", 2);
  port.EndTask(a, true, "saved");
  EXPECT_EQ(first.RunningCount(), 0);
  EXPECT_EQ(second.RunningCount(), 1);
  port.EndTask(b, true, "saved");
  EXPECT_EQ(second.RunningCount(), 0);
}

TEST(EditorSessionTaskPortTest, WorkerSavesPublishOnTheRegistryThreadInOrder) {
  int                      argc   = 1;
  char                     name[] = "task-port";
  char*                    argv[] = {name, nullptr};
  QCoreApplication         app(argc, argv);
  BackgroundTaskController tasks;
  std::vector<int>         running;
  QObject::connect(
      &tasks, &BackgroundTaskController::TasksChanged, &tasks,
      [&] {
        EXPECT_EQ(QThread::currentThread(), tasks.thread());
        running.push_back(tasks.RunningCount());
        EXPECT_FALSE(tasks.Tasks().isEmpty());
      },
      Qt::DirectConnection);
  {
    EditorSessionTaskPort port(&tasks);
    std::uint64_t         second = 0;
    // Save and close may both finish while the UI is still reading the prior task list.
    std::thread           owner([&] {
      const auto first = port.BeginTask("editor_save", 42);
      port.EndTask(first, true, "saved");
      second = port.BeginTask("editor_save", 43);
    });
    owner.join();
    EXPECT_TRUE(tasks.Tasks().isEmpty());
    port.EndTask(second, false, "write failed");
  }
  QCoreApplication::sendPostedEvents(&tasks, QEvent::MetaCall);
  EXPECT_EQ(running, (std::vector<int>{1, 0, 1, 0}));
  EXPECT_TRUE(tasks.ActiveLocks().empty());
  const auto rows = tasks.Tasks();
  ASSERT_EQ(rows.size(), 2);
  EXPECT_EQ(rows.first().toMap().value("state").toString(), "succeeded");
  EXPECT_EQ(rows.last().toMap().value("state").toString(), "failed");
  EXPECT_EQ(rows.last().toMap().value("detail").toString(), "write failed");
}

TEST(EditorSessionTaskPortTest, EditorSaveTaskUsesUserFacingTitleAndShowsTerminalFailureDetail) {
  BackgroundTaskController tasks;
  EditorSessionTaskPort    port(&tasks);

  const auto task_id = port.BeginTask("editor_save", 42);
  ASSERT_NE(task_id, 0u);
  ASSERT_EQ(tasks.Tasks().size(), 1);
  const auto running = tasks.Tasks().first().toMap();
  // The internal "editor_save" key must never reach QML; the title is localized.
  EXPECT_EQ(running.value("title").toString(), QStringLiteral("Editor Save"));
  EXPECT_NE(running.value("title").toString(), QStringLiteral("editor_save"));
  EXPECT_EQ(running.value("kind").toString(), QStringLiteral("editorSave"));

  const QString backend_error = QStringLiteral("DuckDB materialize failed: disk full");
  port.EndTask(task_id, false, backend_error.toStdString());
  ASSERT_EQ(tasks.Tasks().size(), 1);
  const auto failed = tasks.Tasks().first().toMap();
  EXPECT_EQ(failed.value("state").toString(), QStringLiteral("failed"));
  // The terminal failure detail is the exact backend message, shown in the bar.
  EXPECT_EQ(failed.value("detail").toString(), backend_error);
}

}  // namespace
}  // namespace altraw::ui
