//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

// Issue 747: the switch between the Library and the editor on the production Main.qml. On a
// switch the UI thread changes visibility and queues commands only:
// - The toolbar return to the editor runs no database read on the UI thread. The editor list
//   check reads the position of the open photo on the query worker
//   (EditorPhotoList::RequestEditorListPosition).
// - The hidden workspace keeps its size while the collections sidebar folds, so it does not lay
//   out on every frame of the fold (WorkspaceHost.qml).
// Issue 751: the motion of the collections sidebar.
// - A workspace switch applies the sidebar state of the new workspace at once; the shown
//   workspace takes its final width once and fades in.
// - A manual toggle slides the sidebar at its full width; the shown workspace follows the
//   sidebar edge on every frame. The thumbnail cache size waits for the end of the fold; the
//   editor viewport keeps its size, is scaled to the slot, and renders once at the end.
// Issue 754: when the fold flag drops, the shown workspace already has its final width, so
//   the Library grid sets the cache size once, for that width.

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileInfo>
#include <QMetaObject>
#include <QPoint>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QTest>
#include <QVariant>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "../support/storage_test_access.hpp"
#include "app/editor_render_coordinator.hpp"
#include "app/editor_render_intent.hpp"
#include "app/pipeline_service.hpp"
#include "app/project_service.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/pipeline_graph_snapshot.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "sleeve/storage.hpp"
#include "support/harness_completing_pipeline_scheduler_port.hpp"
#include "ui/album_backend_populated_project_fixture.hpp"
#include "ui/alcedo_main/album_backend/editor_gpu_resource_release.hpp"
#include "ui/alcedo_main/album_backend/editor_photo_list.hpp"
#include "ui/alcedo_main/album_backend/editor_session_controller.hpp"
#include "ui/alcedo_main/album_backend/export_queue.hpp"
#include "ui/alcedo_main/album_backend/import_export.hpp"
#include "ui/alcedo_main/album_backend/library_module.hpp"
#include "ui/alcedo_main/album_backend/library_selection.hpp"
#include "ui/alcedo_main/album_backend/project_handler.hpp"
#include "ui/alcedo_main/album_backend/project_module.hpp"
#include "ui/alcedo_main/album_backend/search_controller.hpp"
#include "ui/alcedo_main/album_backend/workspace_router.hpp"
#include "ui/alcedo_main/app_theme.hpp"
#include "ui/alcedo_main/application_module_qml_types.hpp"
#include "ui/edit_viewer/frame_sink.hpp"
#include "ui/editor_rhi/editor_interaction_controller.hpp"
#include "ui/main_qml_test_fixture.hpp"
#include "vulkan/vulkan_context.hpp"

namespace altraw::ui::test {
namespace {

class EditorWorkspaceSwitchQmlTest : public MainQmlTestFixture {
 protected:
  static void SetUpTestSuite() { RegisterApplicationModuleTypes(); }
};

auto CenterOfItem(QQuickItem* item) -> QPoint {
  return item->mapToScene(QPointF(item->width() * 0.5, item->height() * 0.5)).toPoint();
}

/// Holds the project database lock on a helper thread, as a save, an import, or a page read
/// does, until Release or the destructor. The helper releases the lock after 30 s at the
/// latest, so a read on the UI thread fails the test instead of hanging it.
class DatabaseLockHold {
 public:
  explicit DatabaseLockHold(Database& database)
      : holder_([this, &database]() {
          auto             guard   = database.GetConnectionGuard();
          auto             db_lock = guard.Lock();
          std::unique_lock lock(mutex_);
          held_ = true;
          changed_.notify_all();
          changed_.wait_for(lock, std::chrono::seconds(30), [this]() { return release_; });
        }) {}
  ~DatabaseLockHold() { Release(); }
  DatabaseLockHold(const DatabaseLockHold&)            = delete;
  DatabaseLockHold& operator=(const DatabaseLockHold&) = delete;

  auto              WaitHeld() -> bool {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, std::chrono::seconds(10), [this]() { return held_; });
  }
  void Release() {
    {
      std::lock_guard lock(mutex_);
      release_ = true;
    }
    changed_.notify_all();
    if (holder_.joinable()) {
      holder_.join();
    }
  }

 private:
  std::mutex              mutex_;
  std::condition_variable changed_;
  bool                    held_    = false;
  bool                    release_ = false;
  std::thread             holder_;  // Last member: starts after the state above exists.
};

/// The QML warnings of the loaded window, one per line, without the warning that Qt's Material
/// Dialog.qml reports for every Main.qml load in this fixture (it fails the existing
/// EditorCheckpointQmlIntegrationTest cases too).
auto AppQmlWarnings(const LoadedMainWindow& loaded) -> QString {
  QStringList lines;
  for (const auto& warning : loaded.qml_warnings) {
    const QString text = warning.toString();
    if (!text.contains(QStringLiteral("Controls/Material/Dialog.qml"))) {
      lines.push_back(text);
    }
  }
  return lines.join(QLatin1Char('\n'));
}

auto WaitUntil(const std::function<bool()>& predicate, int timeoutMs = 15000) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    ProcessEvents(20);
  }
  return predicate();
}

// Exercise the production actions directly. No offscreen pointer or focus events are needed.
TEST_F(EditorWorkspaceSwitchQmlTest, ExportKeepsTheViewportAndLibraryQueueUntilEditingIsReady) {
  const auto raw   = std::filesystem::path(TEST_IMG_PATH) / "raw" / "om1.dng";
  const auto other = raw.parent_path() / "linear_dng" / "mfzoty.dng";
  if (!std::filesystem::is_regular_file(raw) || !std::filesystem::is_regular_file(other)) {
    GTEST_SKIP() << "Requires om1.dng and mfzoty.dng";
  }
  const auto folder = PathToQString(temp_dir_ / "export");
  ASSERT_TRUE(QDir().mkpath(folder));
  const auto old_format = QSettings::defaultFormat();
  QSettings::setDefaultFormat(QSettings::IniFormat);
  QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, PathToQString(temp_dir_));
  const auto       restore = qScopeGuard([old_format] { QSettings::setDefaultFormat(old_format); });
  std::atomic<int> restores{0};
  std::atomic<bool> refuse_interactive{false};
  auto             loaded = LoadMainWindow(false);
  ASSERT_NE(loaded, nullptr);
  ASSERT_NE(loaded->window, nullptr);
  auto& host = loaded->host;
  host.project()->SetRuntimeAcceleratorPreference(AcceleratorBackendPreference::Vulkan);
  ASSERT_TRUE(CreateTestProject(host));
  ASSERT_TRUE(ImportAndWait(host, {raw, other}));
  ASSERT_EQ(host.library()->model().count(), 2);

  // The offscreen window has no native Vulkan presentation. Observe the editor's requests
  // through its scheduler port. The export service renders the actual file on Vulkan.
  auto port = std::make_shared<altraw::test::HarnessCompletingPipelineSchedulerPort>();
  port->SetSinkResolver([&host] { return host.editor_session()->presentation_frame_sink(); });
  port->SetFrameProducer(
      [&restores, &refuse_interactive](IFrameSink*, const EditorRenderRequest& request) {
        if (refuse_interactive) {
          throw std::runtime_error(
              "Render placement refused at Sharpen / Rows: DeviceLimit, deficit 80 bytes");
        }
        if (request.intent.reason == EditorRenderReason::RestoreAfterExport) {
          EXPECT_FALSE(request.intent.present_frame);
          ++restores;
        }
        return true;
      });
  host.editor_render_coordinator()->SetPipelineSchedulerPort(std::move(port));
  auto* queue = host.export_queue();
  queue->AddTargets({host.library()->model().getItemAt(1)});
  const auto queued = queue->Targets();
  ASSERT_EQ(queued.size(), 1);
  const auto photo   = host.library()->model().getItemAt(0);
  const auto element = photo.value("elementId").toUInt();
  const auto image   = photo.value("imageId").toUInt();
  host.workspace_router()->OpenEditor(element, image);
  auto* session = host.editor_session();
  ASSERT_TRUE(WaitUntil([&] { return session->can_edit() && session->image_id() == image; }, 60000))
      << session->last_error().toStdString() << AppQmlWarnings(*loaded).toStdString();
  auto* action = loaded->window->findChild<QQuickItem*>("editorExportAction");
  auto* stack  = loaded->window->findChild<QQuickItem*>("editorAdjustmentStack");
  ASSERT_NE(action, nullptr);
  ASSERT_NE(stack, nullptr);
  ASSERT_TRUE(WaitUntil([&] {
    return action->isVisible() && action->isEnabled() && action->width() > 0;
  })) << AppQmlWarnings(*loaded).toStdString();
  EXPECT_EQ(stack->parentItem(), action->parentItem());
  EXPECT_EQ(stack->width(), action->width());
  EXPECT_LT(stack->y() + stack->height(), action->y());
  auto* sink = session->presentation_frame_sink();
  ASSERT_NE(sink, nullptr);
  auto* handler = host.import_export();
  handler->SaveExportFolder(folder);
  ASSERT_TRUE(QMetaObject::invokeMethod(action, "clicked"));
  auto* back = action->parentItem()->findChild<QQuickItem*>("editorExportBack");
  ASSERT_NE(back, nullptr) << AppQmlWarnings(*loaded).toStdString();
  ASSERT_TRUE(back->isVisible() && back->isEnabled());
  EXPECT_FALSE(stack->isEnabled());
  EXPECT_EQ(queue->Targets(), queued);
  ASSERT_TRUE(QMetaObject::invokeMethod(back, "clicked"));
  ASSERT_TRUE(stack->isEnabled());
  EXPECT_FALSE(handler->ExportInFlight());
  EXPECT_EQ(restores.load(), 0);

  ASSERT_TRUE(session->submitPatch("exposure", R"({"value":1.25})", true));
  ASSERT_TRUE(QMetaObject::invokeMethod(action, "clicked"));
  ASSERT_TRUE(action->isEnabled()) << AppQmlWarnings(*loaded).toStdString();
  // Inspect the same committed state that the service reads at enqueue, before the GPU work.
  bool    queued_latest_edit = false;
  QObject observer;
  QObject::connect(handler, &ImportExportHandler::ExportStateChanged, &observer, [&] {
    if (queued_latest_edit || !handler->EditorExportActive()) return;
    const auto& pipelines = host.project()->handler().pipeline_service();
    const auto  snapshot  = pipelines->AcquireCommittedSnapshot(element);
    const auto  exposure =
        snapshot->Document().PrimaryGrade()->FindAdjustmentByType(type_ids::Exposure());
    ASSERT_NE(exposure, nullptr);
    EXPECT_NEAR(exposure->ToJson().at("exposure_ev").get<double>(), 1.25, 1e-5);
    queued_latest_edit = true;
  });
  QSignalSpy finished(handler, &ImportExportHandler::ExportFinished);
  ASSERT_TRUE(QMetaObject::invokeMethod(action, "clicked"));
  ASSERT_TRUE(WaitUntil([&] { return !finished.empty(); }, 120000))
      << session->last_error().toStdString() << handler->ExportStatus().toStdString()
      << AppQmlWarnings(*loaded).toStdString();
  EXPECT_TRUE(queued_latest_edit);
  EXPECT_EQ(handler->ExportSucceeded(), 1) << handler->ExportErrorSummary().toStdString();
  const auto files = QDir(folder).entryList(QDir::Files);
  ASSERT_EQ(files.size(), 1);
  EXPECT_TRUE(
      files.front().startsWith(QFileInfo(photo.value("fileName").toString()).completeBaseName()));
  ASSERT_TRUE(
      WaitUntil([&] { return stack->isEnabled() && !handler->EditorRestorePending(); }, 60000));
  EXPECT_TRUE(handler->EditorRestoreError().isEmpty())
      << handler->EditorRestoreError().toStdString();
  EXPECT_EQ(restores.load(), 1);
  EXPECT_EQ(session->presentation_frame_sink(), sink);
  EXPECT_EQ(session->image_id(), image);
  EXPECT_TRUE(session->can_edit());
  EXPECT_EQ(queue->Targets(), queued);

  // The second photo is already queued. The unrelated entry must survive both runs.
  const auto batch_folder = PathToQString(temp_dir_ / "selection");
  ASSERT_TRUE(QDir().mkpath(batch_folder));
  handler->SaveExportFolder(batch_folder);
  queue->AddTargets(
      {QVariantMap{{"elementId", 90001}, {"imageId", 90002}, {"fileName", "unselected.dng"}}});
  const auto before = queue->Targets();
  ASSERT_EQ(before.size(), 2);
  auto* selection = host.library()->selection();
  selection->Replace(QVariantList{photo, host.library()->model().getItemAt(1)});
  const auto label = QCoreApplication::translate("EditorWorkspace", "Export %1 Files").arg(2);
  EXPECT_EQ(action->property("text").toString(), label);
  ASSERT_TRUE(QMetaObject::invokeMethod(action, "clicked"));
  EXPECT_EQ(action->property("text").toString(), label);
  EXPECT_EQ(queue->Targets(), before);
  back = action->parentItem()->findChild<QQuickItem*>("editorExportBack");
  ASSERT_NE(back, nullptr);
  ASSERT_TRUE(QMetaObject::invokeMethod(back, "clicked"));
  EXPECT_EQ(queue->Targets(), before);

  for (const bool cancel : {true, false}) {
    finished.clear();
    const auto previous_run = handler->ExportRunId();
    ASSERT_TRUE(QMetaObject::invokeMethod(action, "clicked"));
    ASSERT_TRUE(action->isEnabled());
    ASSERT_TRUE(QMetaObject::invokeMethod(action, "clicked"));
    ASSERT_TRUE(WaitUntil([&] { return handler->EditorExportActive(); }, 60000))
        << handler->ExportStatus().toStdString() << AppQmlWarnings(*loaded).toStdString();
    EXPECT_EQ(handler->ExportRunId(), previous_run + 1);
    EXPECT_EQ(handler->ExportTotal(), 2);
    EXPECT_EQ(queue->Targets().size(), 3);
    if (cancel) {
      back = action->parentItem()->findChild<QQuickItem*>("editorExportBack");
      ASSERT_NE(back, nullptr);
      ASSERT_TRUE(QMetaObject::invokeMethod(back, "clicked"));
    }
    ASSERT_TRUE(WaitUntil(
        [&] { return !finished.empty() && stack->isEnabled() && !handler->EditorRestorePending(); },
        120000))
        << handler->ExportStatus().toStdString() << AppQmlWarnings(*loaded).toStdString();
    EXPECT_EQ(handler->ExportFailed(), 0) << handler->ExportErrorSummary().toStdString();
    EXPECT_EQ(handler->ExportSucceeded(), cancel ? 0 : 2);
    EXPECT_EQ(handler->ExportSkipped(), cancel ? 2 : 0);
    EXPECT_EQ(QDir(batch_folder).entryList(QDir::Files).size(), cancel ? 0 : 2);
    EXPECT_EQ(restores.load(), cancel ? 2 : 3);
    EXPECT_EQ(session->presentation_frame_sink(), sink);
    EXPECT_TRUE(session->can_edit());
    if (cancel) {
      EXPECT_EQ(queue->Targets().size(), 3);
      const auto statuses = handler->ExportItemStatuses();
      ASSERT_EQ(statuses.size(), 2);
      for (const auto& status : statuses) EXPECT_EQ(status.toString(), "queued");
    }
  }
  EXPECT_EQ(queue->Targets(), QVariantList{before.back()});
  selection->Clear();
  EXPECT_EQ(action->property("text").toString(),
            QCoreApplication::translate("EditorWorkspace", "Export…"));

  // A single export with no room for the first image keeps its own failure row. The
  // interactive frame and the unrelated library queue stay available.
  auto&      manager = vulkan::VulkanContext::Instance().RenderMemory();
  const auto limits  = manager.InspectDeviceLocal();
  const auto room =
      limits.unified ? std::min(limits.headroom, limits.host_headroom) : limits.headroom;
  constexpr uint64_t margin = 8ULL << 20;
  ASSERT_TRUE(room && *room > margin);
  auto held = manager.ReserveLocal("Concurrent preview", *room - margin);
  finished.clear();
  ASSERT_TRUE(QMetaObject::invokeMethod(action, "clicked"));
  ASSERT_TRUE(QMetaObject::invokeMethod(action, "clicked"));
  ASSERT_TRUE(
      WaitUntil([&] { return !finished.empty() && !handler->EditorRestorePending(); }, 120000));
  held = {};
  ASSERT_EQ(handler->ExportFailed(), 1) << handler->ExportStatus().toStdString();
  EXPECT_TRUE(handler->EditorExportError().value("memoryError").toBool())
      << handler->ExportErrorSummary().toStdString();
  EXPECT_TRUE(handler->ExportItemErrors().isEmpty());
  EXPECT_EQ(queue->Targets(), QVariantList{before.back()});
  EXPECT_EQ(session->presentation_frame_sink(), sink);
  auto* alert = loaded->window->findChild<QQuickItem*>("editorRenderErrorAlert");
  ASSERT_NE(alert, nullptr);
  EXPECT_FALSE(alert->isVisible());
  auto* list = action->parentItem()->findChild<QQuickItem*>("exportQueueList");
  ASSERT_NE(list, nullptr) << AppQmlWarnings(*loaded).toStdString();
  ASSERT_TRUE(
      WaitUntil([&] { return list->property("currentItem").value<QQuickItem*>() != nullptr; }));
  auto* row    = list->property("currentItem").value<QQuickItem*>();
  auto* detail = row->findChild<QQuickItem*>("exportQueueDetail");
  ASSERT_NE(detail, nullptr);
  ASSERT_TRUE(WaitUntil([&] { return detail->isVisible() && detail->width() > 0; }))
      << AppQmlWarnings(*loaded).toStdString();
  EXPECT_EQ(detail->property("detail"), handler->EditorExportError().value("detail"));
  for (const auto* name : {"exportQueueFileName", "exportQueueStatus", "exportQueueExplanation"}) {
    auto* field = row->findChild<QQuickItem*>(name);
    ASSERT_NE(field, nullptr);
    EXPECT_NEAR(field->mapToItem(row, QPointF{}).x(), detail->mapToItem(row, QPointF{}).x(), 1)
        << name;
  }
  auto* summary = row->findChild<QQuickItem*>("exportQueueSummary");
  ASSERT_NE(summary, nullptr);
  ASSERT_TRUE(QMetaObject::invokeMethod(summary, "clicked"));
  EXPECT_FALSE(detail->isVisible());
  ASSERT_TRUE(QMetaObject::invokeMethod(summary, "clicked"));
  EXPECT_TRUE(detail->isVisible());
  back = action->parentItem()->findChild<QQuickItem*>("editorExportBack");
  ASSERT_NE(back, nullptr);
  ASSERT_TRUE(QMetaObject::invokeMethod(back, "clicked"));
  ASSERT_TRUE(WaitUntil([&] { return stack->isEnabled(); }));

  // Only a failure on the interactive port goes to the viewport. The next frame clears it.
  refuse_interactive = true;
  ASSERT_TRUE(session->submitPatch("exposure", R"({"value":0.75})", true));
  ASSERT_TRUE(WaitUntil([&] { return alert->isVisible(); }));
  EXPECT_FALSE(alert->property("message").toString().isEmpty());
  EXPECT_TRUE(alert->property("detail").toString().contains("Sharpen"));
  refuse_interactive = false;
  ASSERT_TRUE(session->submitPatch("exposure", R"({"value":0.5})", true));
  ASSERT_TRUE(WaitUntil([&] { return !alert->isVisible(); }));

  // The release can fail before any worker starts. Its synchronous resume must not close
  // the export page or change the status of an unselected entry.
  handler->SetExportGpuResourceRelease(
      {.release =
           [](EditorGpuResourceReleaseHooks::ReleaseCompletion done) {
             done(false,
                  "Render placement refused at Export / Release: HostLimit, deficit 8 bytes");
           },
       .resume = [handler] { handler->FinishEditorRestore({}); }});
  selection->Replace(QVariantList{photo, host.library()->model().getItemAt(1)});
  finished.clear();
  ASSERT_TRUE(QMetaObject::invokeMethod(action, "clicked"));
  ASSERT_TRUE(QMetaObject::invokeMethod(action, "clicked"));
  ASSERT_TRUE(WaitUntil([&] { return !finished.empty(); }));
  ASSERT_EQ(handler->ExportFailed(), 2);
  EXPECT_TRUE(handler->EditorExportError().isEmpty());
  EXPECT_EQ(handler->ExportItemErrors().size(), 2);
  for (const auto& status : handler->ExportItemStatuses()) EXPECT_EQ(status.toString(), "failed");
  EXPECT_EQ(queue->Targets().size(), 3);
  EXPECT_FALSE(alert->isVisible());
  auto* batch = action->parentItem()->findChild<QQuickItem*>("exportQueueList");
  ASSERT_NE(batch, nullptr);
  EXPECT_TRUE(
      WaitUntil([&] { return batch->isVisible() && batch->property("count").toInt() == 2; }));
  for (const auto& warning : loaded->qml_warnings) {
    const auto file = warning.url().fileName();
    EXPECT_FALSE(file == "EditorWorkspace.qml" || file == "ExportInspectorPanel.qml" ||
                 file == "RenderErrorDetail.qml" || file == "ShellSignals.qml" ||
                 file == "Main.qml")
        << warning.toString().toStdString();
  }
}

TEST_F(EditorWorkspaceSwitchQmlTest, OpeningPhotoOnNextLibraryPageRevealsItsFilmstripTile) {
  const auto populated = CreatePopulatedPackedProject(temp_dir_, {}, 1050);
  ASSERT_TRUE(populated.has_value());
  auto loaded = LoadMainWindowWithPackedProject(populated->packed_path_);
  ASSERT_NE(loaded, nullptr);
  ASSERT_NE(loaded->window, nullptr);
  auto* library = loaded->host.library();
  auto* router  = loaded->host.workspace_router();
  auto& photos  = library->editor_photos().model();
  ASSERT_TRUE(WaitForLibraryQuery(loaded->host));
  auto* workspace = loaded->window->findChild<QQuickItem*>(QStringLiteral("libraryWorkspace"));
  ASSERT_NE(workspace, nullptr);

  // The grid focuses the clicked photo before it opens the editor.
  const auto open = [&](int row) {
    const auto item = library->model().getItemAt(row);
    const uint id   = item.value(QStringLiteral("elementId")).toUInt();
    return id > 0 &&
           QMetaObject::invokeMethod(workspace, "focusLibraryItem", Q_ARG(QVariant, QVariant(item)),
                                     Q_ARG(QVariant, QVariant(row))) &&
           router->openEditor(id, item.value(QStringLiteral("imageId")).toUInt());
  };
  ASSERT_TRUE(open(25));
  ASSERT_TRUE(WaitUntil([&] { return photos.count() == 1000; }));
  auto* list = loaded->window->findChild<QQuickItem*>(QStringLiteral("editorFilmstripListView"));
  ASSERT_NE(list, nullptr);
  const auto editing_tile_visible = [&](int row) {
    QQuickItem* tile = nullptr;
    QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem*, tile),
                              Q_ARG(int, row));
    const auto left = list->property("contentX").toReal();
    return tile && tile->property("isEditing").toBool() && tile->x() >= left - 0.5 &&
           tile->x() + tile->width() <= left + list->width() + 0.5;
  };
  ASSERT_TRUE(WaitUntil([&] { return editing_tile_visible(25); }));

  router->OpenLibrary();
  library->LoadThumbnailsThroughIndex(1025);
  ASSERT_TRUE(WaitUntil([&] { return library->model().count() > 1025; }));
  ASSERT_EQ(photos.count(), 1000);
  ASSERT_TRUE(open(1025));
  ASSERT_TRUE(WaitUntil([&] { return editing_tile_visible(1025); }))
      << "Filmstrip rows: " << photos.count();
  EXPECT_EQ(photos.rowByElementId(router->element_id()), 1025);
  EXPECT_EQ(loaded->window->property("filmstripScrollTargetElementId").toUInt(), 0u);

  router->OpenLibrary();
  ASSERT_TRUE(open(25));
  EXPECT_TRUE(WaitUntil([&] { return editing_tile_visible(25); }));
}

// The grid reads one page ahead of the visible rows (#1552). Put the photo on the third
// search page so the return to the editor needs a position read even after that prefetch.
TEST_F(EditorWorkspaceSwitchQmlTest, ReturnToEditorDoesNotWaitForDatabaseLock) {
  ASSERT_TRUE(QCoreApplication::instance());
  constexpr int kTargetRow = 245;
  const auto    populated  = CreatePopulatedPackedProject(temp_dir_, {}, kTargetRow + 1);
  ASSERT_TRUE(populated.has_value());
  ASSERT_GT(populated->images_.size(), kTargetRow);

  auto loaded = LoadMainWindowWithPackedProject(populated->packed_path_);
  ASSERT_NE(loaded, nullptr);
  ASSERT_NE(loaded->window, nullptr);
  loaded->host.search()->ApplyFuzzySearch(QStringLiteral("album-delete"));
  ASSERT_TRUE(WaitForLibraryQuery(loaded->host));
  auto* library = loaded->host.library();
  auto& photos  = library->editor_photos();
  ASSERT_TRUE(WaitUntil([&] { return library->ShownCount() >= 2 * library->PageSize(); }));

  const auto target   = populated->images_[kTargetRow];
  const auto file_id  = static_cast<uint>(target.file_id_);
  const auto image_id = static_cast<uint>(target.image_id_);
  ASSERT_LT(library->model().rowByElementId(file_id), 0);
  auto* router  = loaded->host.workspace_router();
  auto* session = loaded->host.editor_session();
  QSignalSpy positions(&photos, &EditorPhotoList::editorListPositionReady);
  router->OpenEditor(file_id, image_id);
  ASSERT_TRUE(WaitUntil([&] { return !positions.empty(); }));
  ASSERT_EQ(positions.last().at(1).toUInt(), file_id);
  ASSERT_EQ(positions.last().at(2).toLongLong(), kTargetRow);
  router->OpenLibrary();
  ProcessEvents(500);
  ASSERT_EQ(router->workspace(), QStringLiteral("library"));
  ASSERT_EQ(session->last_element_id(), file_id);
  ASSERT_LT(library->model().rowByElementId(file_id), 0);
  ASSERT_LT(photos.model().rowByElementId(file_id), 0);
  positions.clear();

  DatabaseLockHold hold(
      StorageTestAccess::GetDatabase(*loaded->host.project()->handler().project()->GetStorage()));
  ASSERT_TRUE(hold.WaitHeld());

  auto* editor_nav = loaded->window->findChild<QQuickItem*>(QStringLiteral("editorNavButton"));
  ASSERT_NE(editor_nav, nullptr);
  QElapsedTimer timer;
  timer.start();
  QTest::mouseClick(loaded->window, Qt::LeftButton, Qt::NoModifier, CenterOfItem(editor_nav));
  const qint64 click_ms = timer.elapsed();
  ProcessEvents(300);
  const qint64 switch_ms = timer.elapsed();
  RecordProperty("click_ms", click_ms);
  RecordProperty("switch_ms", switch_ms);
  EXPECT_EQ(router->workspace(), QStringLiteral("editor"));
  EXPECT_LT(click_ms, 1000);
  EXPECT_LT(switch_ms, 3000);
  EXPECT_TRUE(positions.empty());

  hold.Release();
  ASSERT_TRUE(WaitUntil([&] { return !positions.empty(); }));
  EXPECT_EQ(positions.first().at(1).toUInt(), file_id);
  EXPECT_EQ(positions.first().at(2).toLongLong(), kTargetRow);
  EXPECT_TRUE(WaitUntil([&]() { return router->element_id() == file_id; }));
  ProcessEvents(300);
  EXPECT_EQ(router->workspace(), QStringLiteral("editor"));
  EXPECT_EQ(router->element_id(), file_id);
  EXPECT_EQ(router->image_id(), image_id);
  EXPECT_EQ(AppQmlWarnings(*loaded), QString());
}

// The collections sidebar folds when the editor opens and expands when the Library opens. The
// hidden workspace keeps its size; the shown workspace follows the host.
TEST_F(EditorWorkspaceSwitchQmlTest, HiddenWorkspaceKeepsItsSizeWhileSidebarFolds) {
  ASSERT_TRUE(QCoreApplication::instance());
  const auto populated = CreatePopulatedPackedProject(temp_dir_, {}, 2);
  ASSERT_TRUE(populated.has_value());
  auto loaded = LoadMainWindowWithPackedProject(populated->packed_path_);
  ASSERT_NE(loaded, nullptr);
  ASSERT_NE(loaded->window, nullptr);
  ProcessEvents(200);

  auto* host = loaded->window->findChild<QQuickItem*>(QStringLiteral("workspaceHost"));
  auto* library_loader =
      loaded->window->findChild<QQuickItem*>(QStringLiteral("libraryWorkspaceLoader"));
  auto* editor_loader =
      loaded->window->findChild<QQuickItem*>(QStringLiteral("editorWorkspaceLoader"));
  ASSERT_NE(host, nullptr);
  ASSERT_NE(library_loader, nullptr);
  ASSERT_NE(editor_loader, nullptr);
  const qreal library_width = library_loader->width();
  ASSERT_GT(library_width, 0.0);
  EXPECT_DOUBLE_EQ(library_width, host->width());

  // Every width change of the Library while it is hidden.
  int        library_width_changes = 0;
  const auto connection            = QObject::connect(library_loader, &QQuickItem::widthChanged,
                                                      [&]() { ++library_width_changes; });
  auto*      router                = loaded->host.workspace_router();
  router->OpenEditor(static_cast<uint>(populated->images_[0].file_id_),
                     static_cast<uint>(populated->images_[0].image_id_));
  ProcessEvents(800);
  ASSERT_EQ(router->workspace(), QStringLiteral("editor"));
  // The sidebar folded: the host is wider, the editor follows it, the Library does not.
  EXPECT_GT(host->width(), library_width);
  EXPECT_DOUBLE_EQ(editor_loader->width(), host->width());
  EXPECT_DOUBLE_EQ(library_loader->width(), library_width);
  EXPECT_EQ(library_width_changes, 0);
  QObject::disconnect(connection);

  // Shown again, the Library takes the host size, and the hidden editor keeps its own.
  const qreal editor_width = editor_loader->width();
  router->OpenLibrary();
  ProcessEvents(800);
  EXPECT_DOUBLE_EQ(library_loader->width(), host->width());
  EXPECT_DOUBLE_EQ(library_loader->width(), library_width);
  EXPECT_DOUBLE_EQ(editor_loader->width(), editor_width);
  EXPECT_EQ(AppQmlWarnings(*loaded), QString());
}

/// Turns Reduce Motion off for one test; the fixture turns it on for every load.
class MotionOn {
 public:
  MotionOn() { AppTheme::Instance().setReduceMotion(false); }
  ~MotionOn() { AppTheme::Instance().setReduceMotion(true); }
  MotionOn(const MotionOn&)            = delete;
  MotionOn& operator=(const MotionOn&) = delete;
};

auto IntProperty(QObject* object, const char* name) -> int {
  return object->property(name).toInt();
}

/// Runs a manual toggle of the collections sidebar with motion on, until the fold ends. While
/// the fold runs, @p during is called after each event pass. Returns the steps of the sidebar
/// edge (changes of collectionsSidebarReveal). The fold animation runs on its own clock: in a
/// debug build a frame can show two steps or none, so the steps are counted, not the frames.
auto RunManualSidebarToggle(QQuickWindow* window, const std::function<void()>& during) -> int {
  QSignalSpy edge_steps(window, SIGNAL(collectionsSidebarRevealChanged()));
  EXPECT_TRUE(edge_steps.isValid());
  QMetaObject::invokeMethod(window, "toggleCollectionsSidebar");
  EXPECT_TRUE(window->property("collectionsSidebarFolding").toBool());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (window->property("collectionsSidebarFolding").toBool() &&
         std::chrono::steady_clock::now() < deadline) {
    during();
    QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
  }
  EXPECT_FALSE(window->property("collectionsSidebarFolding").toBool());
  EXPECT_GE(edge_steps.count(), 1);
  return static_cast<int>(edge_steps.count());
}

// Issue 751: a workspace switch is a cut. The sidebar state of the new workspace applies at
// once, the shown workspace takes its final width once, in the same call as the route change,
// and it fades in (opacity and a short slide; its layout does not change).
TEST_F(EditorWorkspaceSwitchQmlTest, WorkspaceSwitchAppliesSidebarAtOnceAndFadesIn) {
  ASSERT_TRUE(QCoreApplication::instance());
  const auto populated = CreatePopulatedPackedProject(temp_dir_, {}, 2);
  ASSERT_TRUE(populated.has_value());
  auto loaded = LoadMainWindowWithPackedProject(populated->packed_path_);
  ASSERT_NE(loaded, nullptr);
  ASSERT_NE(loaded->window, nullptr);
  ProcessEvents(200);
  const MotionOn motion;

  auto* window         = loaded->window;
  auto* host           = window->findChild<QQuickItem*>(QStringLiteral("workspaceHost"));
  auto* library_loader = window->findChild<QQuickItem*>(QStringLiteral("libraryWorkspaceLoader"));
  auto* editor_loader  = window->findChild<QQuickItem*>(QStringLiteral("editorWorkspaceLoader"));
  ASSERT_NE(host, nullptr);
  ASSERT_NE(library_loader, nullptr);
  ASSERT_NE(editor_loader, nullptr);
  const qreal library_width = library_loader->width();
  ASSERT_DOUBLE_EQ(window->property("collectionsSidebarReveal").toDouble(), 1.0);

  int        host_width_changes   = 0;
  int        editor_width_changes = 0;
  const auto host_connection      = QObject::connect(host, &QQuickItem::widthChanged,
                                                     [&]() { ++host_width_changes; });
  const auto editor_connection    = QObject::connect(editor_loader, &QQuickItem::widthChanged,
                                                     [&]() { ++editor_width_changes; });
  auto*      router               = loaded->host.workspace_router();
  router->OpenEditor(static_cast<uint>(populated->images_[0].file_id_),
                     static_cast<uint>(populated->images_[0].image_id_));
  ASSERT_EQ(router->workspace(), QStringLiteral("editor"));
  // Before any event or frame: the sidebar is folded, the host and the editor have their final
  // width, and the fade has started.
  EXPECT_DOUBLE_EQ(window->property("collectionsSidebarReveal").toDouble(), 0.0);
  EXPECT_FALSE(window->property("collectionsSidebarFolding").toBool());
  EXPECT_EQ(host_width_changes, 1);
  EXPECT_EQ(editor_width_changes, 1);
  EXPECT_DOUBLE_EQ(editor_loader->width(), host->width());
  EXPECT_GT(host->width(), library_width);
  EXPECT_TRUE(host->property("revealRunning").toBool());
  EXPECT_LT(editor_loader->opacity(), 1.0);

  ProcessEvents(500);
  EXPECT_FALSE(host->property("revealRunning").toBool());
  EXPECT_DOUBLE_EQ(editor_loader->opacity(), 1.0);
  EXPECT_DOUBLE_EQ(editor_loader->x(), 0.0);
  EXPECT_EQ(host_width_changes, 1);
  EXPECT_EQ(editor_width_changes, 1);
  QObject::disconnect(host_connection);
  QObject::disconnect(editor_connection);

  // Back to the Library: the sidebar opens at once, and the Library is at the width it kept.
  int        library_width_changes = 0;
  const auto library_connection    = QObject::connect(library_loader, &QQuickItem::widthChanged,
                                                      [&]() { ++library_width_changes; });
  router->OpenLibrary();
  EXPECT_DOUBLE_EQ(window->property("collectionsSidebarReveal").toDouble(), 1.0);
  EXPECT_DOUBLE_EQ(library_loader->width(), host->width());
  EXPECT_DOUBLE_EQ(library_loader->width(), library_width);
  EXPECT_TRUE(host->property("revealRunning").toBool());
  ProcessEvents(500);
  QObject::disconnect(library_connection);
  EXPECT_EQ(library_width_changes, 0);
  EXPECT_DOUBLE_EQ(library_loader->opacity(), 1.0);
  EXPECT_DOUBLE_EQ(library_loader->x(), 0.0);
  EXPECT_EQ(AppQmlWarnings(*loaded), QString());
}

// Issue 751: a manual toggle in the Library. The sidebar slides at its full width (its content
// does not reflow), and the Library follows the sidebar edge with one width change per frame.
TEST_F(EditorWorkspaceSwitchQmlTest, LibraryFollowsManualSidebarToggle) {
  ASSERT_TRUE(QCoreApplication::instance());
  const auto populated = CreatePopulatedPackedProject(temp_dir_, {}, 24);
  ASSERT_TRUE(populated.has_value());
  auto loaded = LoadMainWindowWithPackedProject(populated->packed_path_);
  ASSERT_NE(loaded, nullptr);
  ASSERT_NE(loaded->window, nullptr);
  ProcessEvents(300);
  const MotionOn motion;

  auto* window         = loaded->window;
  auto* host           = window->findChild<QQuickItem*>(QStringLiteral("workspaceHost"));
  auto* library_loader = window->findChild<QQuickItem*>(QStringLiteral("libraryWorkspaceLoader"));
  auto* grid           = window->findChild<QQuickItem*>(QStringLiteral("libraryThumbnailGridView"));
  auto* sidebar        = window->findChild<QQuickItem*>(QStringLiteral("collectionsSidebar"));
  ASSERT_NE(host, nullptr);
  ASSERT_NE(library_loader, nullptr);
  ASSERT_NE(grid, nullptr);
  ASSERT_NE(sidebar, nullptr);
  const qreal open_width    = library_loader->width();
  const qreal sidebar_width = sidebar->width();
  ASSERT_GT(sidebar_width, 0.0);

  for (const bool expanded_after : {false, true}) {
    SCOPED_TRACE(expanded_after ? "open" : "fold");
    int        width_changes = 0;
    const auto connection    = QObject::connect(library_loader, &QQuickItem::widthChanged,
                                                [&]() { ++width_changes; });
    bool       panel_resized = false;
    const int  edge_steps    = RunManualSidebarToggle(window, [&]() {
      panel_resized = panel_resized || sidebar->width() != sidebar_width;
      EXPECT_DOUBLE_EQ(library_loader->width(), host->width());
    });
    QObject::disconnect(connection);
    EXPECT_EQ(window->property("collectionsSidebarExpanded").toBool(), expanded_after);
    EXPECT_FALSE(panel_resized);
    // Issue 754: the grid has its final width when the flag drops. The next layout passes keep
    // it.
    const qreal grid_width_at_end = grid->width();
    ProcessEvents(100);
    EXPECT_DOUBLE_EQ(grid->width(), grid_width_at_end);
    // The content follows the sidebar edge during the fold: its width changes once for each
    // step of the edge (the host sizes the loader directly) and at no other time.
    EXPECT_EQ(width_changes, edge_steps);
    EXPECT_DOUBLE_EQ(library_loader->width(), host->width());
    EXPECT_DOUBLE_EQ(sidebar->width(), sidebar_width);
  }
  EXPECT_DOUBLE_EQ(library_loader->width(), open_width);
  EXPECT_EQ(AppQmlWarnings(*loaded), QString());
}

// Issue 751: a manual toggle in the editor. The viewport slot follows the sidebar edge on every
// frame. The viewport item keeps its size and is scaled to the slot, so its render size
// (updatePresentationTargetSize) and its Resize render wait for the end of the fold and run
// once, at the slot size.
TEST_F(EditorWorkspaceSwitchQmlTest, EditorFollowsManualSidebarToggleAndRendersOnce) {
  ASSERT_TRUE(QCoreApplication::instance());
  const auto populated = CreatePopulatedPackedProject(temp_dir_, {}, 2);
  ASSERT_TRUE(populated.has_value());
  auto loaded = LoadMainWindowWithPackedProject(populated->packed_path_);
  ASSERT_NE(loaded, nullptr);
  ASSERT_NE(loaded->window, nullptr);
  ProcessEvents(200);
  auto* router = loaded->host.workspace_router();
  router->OpenEditor(static_cast<uint>(populated->images_[0].file_id_),
                     static_cast<uint>(populated->images_[0].image_id_));
  ProcessEvents(800);
  ASSERT_EQ(router->workspace(), QStringLiteral("editor"));
  const MotionOn motion;

  auto* window        = loaded->window;
  auto* editor_loader = window->findChild<QQuickItem*>(QStringLiteral("editorWorkspaceLoader"));
  auto* viewport_slot = window->findChild<QQuickItem*>(QStringLiteral("editorViewportSlot"));
  auto* viewport      = window->findChild<QQuickItem*>(QStringLiteral("editorViewportItem"));
  auto* interaction =
      window->findChild<editor_rhi::EditorInteractionController*>(
          QStringLiteral("editorInteractionController"));
  ASSERT_NE(editor_loader, nullptr);
  ASSERT_NE(viewport_slot, nullptr);
  ASSERT_NE(viewport, nullptr);
  ASSERT_NE(interaction, nullptr);

  for (const bool expanded_after : {true, false}) {
    SCOPED_TRACE(expanded_after ? "open" : "fold");
    int        viewport_width_changes = 0;
    int        resize_reports         = 0;
    const auto width_connection       = QObject::connect(viewport_slot, &QQuickItem::widthChanged,
                                                         [&]() { ++viewport_width_changes; });
    const auto resize_connection      = QObject::connect(
        interaction, &editor_rhi::EditorInteractionController::viewChangeReported,
        [&](int kind) {
          if (kind ==
              static_cast<int>(editor_rhi::EditorInteractionController::ViewChangeKind::Resize)) {
            ++resize_reports;
          }
        });
    const int   sizes_before   = IntProperty(viewport_slot, "presentationSizeUpdateCount");
    const qreal viewport_width = viewport->width();
    bool        size_in_fold   = false;
    bool        resize_in_fold = false;
    bool        item_resized   = false;
    const int   edge_steps     = RunManualSidebarToggle(window, [&]() {
      size_in_fold =
          size_in_fold || IntProperty(viewport_slot, "presentationSizeUpdateCount") != sizes_before;
      resize_in_fold = resize_in_fold || resize_reports > 0;
      item_resized   = item_resized || viewport->width() != viewport_width;
    });
    QObject::disconnect(width_connection);
    QObject::disconnect(resize_connection);
    EXPECT_EQ(window->property("collectionsSidebarExpanded").toBool(), expanded_after);
    EXPECT_FALSE(size_in_fold);
    EXPECT_FALSE(resize_in_fold);
    EXPECT_FALSE(item_resized);
    EXPECT_EQ(IntProperty(viewport_slot, "presentationSizeUpdateCount"), sizes_before + 1);
    EXPECT_EQ(resize_reports, 1);
    // The slot follows the edge at most once per step: its layouts can apply two steps in one
    // polish.
    EXPECT_GE(viewport_width_changes, 1);
    EXPECT_LE(viewport_width_changes, edge_steps);
    // After the fold the viewport and the view transform have the slot size, unscaled.
    EXPECT_DOUBLE_EQ(viewport->width(), viewport_slot->width());
    EXPECT_DOUBLE_EQ(viewport->scale(), 1.0);
    EXPECT_NEAR(interaction->viewportWidth(), viewport_slot->width(), 1.0);
  }
  EXPECT_EQ(AppQmlWarnings(*loaded), QString());
}


}  // namespace
}  // namespace altraw::ui::test
