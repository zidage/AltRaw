//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

/// @file adjustment_transfer_controller_test.cpp
/// @brief NM10.4 controller/coordinator tests against a real packed project:
///        the controller only routes commands and owns the copied package;
///        source inspection must not change the stored source history, and
///        the apply coordinator refreshes only successfully persisted targets.

#include "ui/alcedo_main/album_backend/adjustment_transfer_controller.hpp"

#include <gtest/gtest.h>

#include <QSignalSpy>
#include <array>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "app/adjustment_transfer_service.hpp"
#include "app/editor_pipeline_command_service.hpp"
#include "app/pipeline_service.hpp"
#include "edit/history/commit_graph.hpp"
#include "edit/history/commit_types.hpp"
#include "support/document_transfer_test_support.hpp"
#include "ui/album_backend_populated_project_fixture.hpp"
#include "ui/album_backend_test_fixture.hpp"
#include "ui/alcedo_main/album_backend/adjustment_transfer_apply_coordinator.hpp"
#include "ui/alcedo_main/album_backend/adjustment_transfer_dialog_model.hpp"
#include "ui/alcedo_main/album_backend/adjustment_transfer_list_models.hpp"
#include "ui/alcedo_main/album_backend/application_module_host.hpp"
#include "ui/alcedo_main/album_backend/interaction_policy_controller.hpp"
#include "ui/alcedo_main/album_backend/library_module.hpp"
#include "ui/alcedo_main/album_backend/project_module.hpp"
#include "ui/saved_project_invariants.hpp"
#include "vulkan/vulkan_test_device.hpp"

namespace altraw::ui::test {
namespace {

/// Stored source history and committed document that source inspection must never change.
struct SourceHistoryState {
  version_ref_id_t   active_version_id;
  head_commit_hash_t active_head;
  std::size_t        commit_count;
  std::size_t        version_count;
  nlohmann::json     image_edit_state_json;
  std::string        committed_document_json;
  std::uint64_t      history_rebuilds;
};

auto CaptureSourceHistory(sl_element_id_t source_id, PipelineMgmtService* service)
    -> SourceHistoryState {
  const auto         history   = service->LoadHistorySnapshot(source_id);
  const auto         committed = service->AcquireCommittedSnapshot(source_id);
  SourceHistoryState state{};
  state.active_version_id       = history.graph_->GetActiveVersionId();
  state.active_head             = history.graph_->GetActiveVersionRef().head_commit_hash;
  state.commit_count            = history.graph_->CommitCount();
  state.version_count           = history.graph_->GetAllVersionRefs().size();
  state.image_edit_state_json   = history.graph_->GetImageEditState().ToJSON();
  state.committed_document_json = CanonicalPipelineDocumentJson(committed->Document());
  state.history_rebuilds        = service->EditorPipelineHistoryRebuildCount();
  return state;
}

void ExpectSourceHistoryUnchanged(const SourceHistoryState& before,
                                  const SourceHistoryState& after) {
  EXPECT_EQ(after.active_version_id, before.active_version_id);
  EXPECT_EQ(HeadCommitHashToStorage(after.active_head),
            HeadCommitHashToStorage(before.active_head));
  EXPECT_EQ(after.commit_count, before.commit_count);
  EXPECT_EQ(after.version_count, before.version_count);
  EXPECT_EQ(after.image_edit_state_json, before.image_edit_state_json);
  EXPECT_EQ(after.committed_document_json, before.committed_document_json);
  EXPECT_EQ(after.history_rebuilds, before.history_rebuilds);
}

auto ItemRowForKey(const QAbstractItemModel* model, const QString& key) -> int {
  for (int row = 0; row < model->rowCount(); ++row) {
    if (model->data(model->index(row, 0), AdjustmentTransferItemListModel::ItemKeyRole)
            .toString() == key) {
      return row;
    }
  }
  return -1;
}

class AdjustmentTransferControllerTest : public ApplicationModuleHostTestFixture {
 protected:
  /// Checks the storage invariants of each project package that the test saved (#805).
  void TearDown() override {
    ExpectSavedProjectInvariants(temp_dir_);
    ApplicationModuleHostTestFixture::TearDown();
  }

  auto LoadTestProject(ApplicationModuleHost& backend, std::size_t image_count = 2)
      -> std::optional<PopulatedProject> {
    auto loaded = CreatePopulatedPackedProject(temp_dir_, {}, image_count);
    if (!loaded.has_value()) {
      return std::nullopt;
    }
    if (!LoadPackedProject(backend, loaded->packed_path_)) {
      return std::nullopt;
    }
    return loaded;
  }
};

// ============================================================================
// Copy: the controller prepares the dialog model and publishes the package;
// the stored source history is never changed in the process.
// ============================================================================

TEST_F(AdjustmentTransferControllerTest, CopyDoesNotSaveOrRenderSourceImage) {
  ApplicationModuleHost backend;
  auto                  loaded = LoadTestProject(backend, 2);
  ASSERT_TRUE(loaded.has_value());
  ASSERT_GE(loaded->images_.size(), 2u);
  const auto source   = loaded->images_.front();

  auto*      transfer = backend.adjustment_transfer();
  ASSERT_NE(transfer, nullptr);
  auto pipeline_service = backend.project()->handler().pipeline_service();
  ASSERT_TRUE(pipeline_service);

  const auto prepare = transfer->PrepareCopy(static_cast<uint>(source.file_id_));
  ASSERT_TRUE(prepare.value("success").toBool())
      << prepare.value("message").toString().toStdString();
  EXPECT_EQ(prepare.value("sourceTitle").toString(), QStringLiteral("album-delete-0.dng"));
  EXPECT_FALSE(prepare.value("activeVersionId").toString().isEmpty());
  // The routing result carries provenance only; rows live on the dialog model.
  EXPECT_FALSE(prepare.contains("adjustmentRows"));
  EXPECT_FALSE(prepare.contains("selectedKeys"));

  const auto before = CaptureSourceHistory(source.file_id_, pipeline_service.get());

  // A model command (focus + uncheck) and the Copy build must not touch the
  // stored source history, its checkpoint, its committed document, or the replay counter.
  auto*      model  = transfer->dialog_model();
  ASSERT_NE(model, nullptr);
  model->FocusNode(QStringLiteral("drt"));
  model->SetAllFocusedNodeItemsChecked(false);
  model->FocusNode(QStringLiteral("grade.primary"));

  const auto copy = transfer->CommitCopy();
  ASSERT_TRUE(copy.value("success").toBool()) << copy.value("message").toString().toStdString();
  EXPECT_TRUE(transfer->package_available());
  EXPECT_EQ(transfer->package_source_title(), QStringLiteral("album-delete-0.dng"));
  EXPECT_FALSE(transfer->package_source_version().isEmpty());
  EXPECT_FALSE(transfer->package_summary().isEmpty());

  const auto after = CaptureSourceHistory(source.file_id_, pipeline_service.get());
  ExpectSourceHistoryUnchanged(before, after);
}

TEST_F(AdjustmentTransferControllerTest, ClosingProjectClearsCopyAndPreparedSourceBeforeReopen) {
  ApplicationModuleHost backend;
  const auto            project = LoadTestProject(backend, 1);
  ASSERT_TRUE(project);
  auto*      transfer = backend.adjustment_transfer();
  const auto id       = static_cast<uint>(project->images_.front().file_id_);
  ASSERT_TRUE(transfer->PrepareCopy(id).value("success").toBool());
  ASSERT_TRUE(transfer->CommitCopy().value("success").toBool());
  ASSERT_TRUE(transfer->PrepareCopy(id).value("success").toBool());
  QSignalSpy changed(transfer, &AdjustmentTransferController::PackageChanged);
  ASSERT_TRUE(backend.project()->CloseProjectWithoutSaving());
  EXPECT_FALSE(changed.isEmpty());
  EXPECT_FALSE(transfer->package_available());
  EXPECT_TRUE(transfer->package_source_title().isEmpty());
  EXPECT_TRUE(transfer->package_source_version().isEmpty());
  EXPECT_TRUE(transfer->package_summary().isEmpty());
  EXPECT_FALSE(transfer->dialog_model()->has_source());
  EXPECT_FALSE(transfer->dialog_model()->can_copy());
  EXPECT_EQ(transfer->dialog_model()->versions()->rowCount(), 0);
  EXPECT_EQ(transfer->dialog_model()->nodes()->rowCount(), 0);
  EXPECT_EQ(transfer->dialog_model()->items()->rowCount(), 0);
  ASSERT_TRUE(LoadPackedProject(backend, project->packed_path_));
  EXPECT_FALSE(transfer->CommitCopy().value("success").toBool());
  EXPECT_FALSE(transfer->Paste({}, QStringLiteral("paste")).value("success").toBool());
  EXPECT_FALSE(transfer->PasteIntoEditor(nullptr).value("success").toBool());
  ASSERT_TRUE(transfer->PrepareCopy(id).value("success").toBool());
  EXPECT_TRUE(transfer->CommitCopy().value("success").toBool());
}

TEST_F(AdjustmentTransferControllerTest, CopyFailureKeepsPriorPackage) {
  ApplicationModuleHost backend;
  auto                  loaded = LoadTestProject(backend, 1);
  ASSERT_TRUE(loaded.has_value());
  const auto source   = loaded->images_.front();

  auto*      transfer = backend.adjustment_transfer();
  ASSERT_TRUE(transfer->PrepareCopy(static_cast<uint>(source.file_id_)).value("success").toBool());
  ASSERT_TRUE(transfer->CommitCopy().value("success").toBool());
  ASSERT_TRUE(transfer->package_available());
  const auto summary        = transfer->package_summary();
  const auto source_title   = transfer->package_source_title();
  const auto source_version = transfer->package_source_version();

  // A package build that fails validation must leave the published package,
  // its summary, and Paste availability untouched.
  auto*      model          = transfer->dialog_model();
  model->ClearAll();
  ASSERT_FALSE(model->can_copy());
  const auto failed = transfer->CommitCopy();
  EXPECT_FALSE(failed.value("success").toBool());
  EXPECT_FALSE(failed.value("message").toString().isEmpty());
  EXPECT_TRUE(transfer->package_available());
  EXPECT_EQ(transfer->package_summary(), summary);
  EXPECT_EQ(transfer->package_source_title(), source_title);
  EXPECT_EQ(transfer->package_source_version(), source_version);
}

TEST_F(AdjustmentTransferControllerTest, ControllerNoLongerOwnsTransferRowFormatting) {
  ApplicationModuleHost backend;
  auto                  loaded = LoadTestProject(backend, 1);
  ASSERT_TRUE(loaded.has_value());
  const auto source   = loaded->images_.front();

  auto*      transfer = backend.adjustment_transfer();
  ASSERT_TRUE(transfer->PrepareCopy(static_cast<uint>(source.file_id_)).value("success").toBool());

  // Rows come from the catalog-driven dialog model, keyed by stable identity —
  // not from a controller-owned spec array.
  auto* items = transfer->dialog_model()->items();
  ASSERT_NE(items, nullptr);
  const int exposure = ItemRowForKey(items, QStringLiteral("adj:grade.primary.exposure"));
  ASSERT_GE(exposure, 0);
  EXPECT_EQ(items->data(items->index(exposure, 0), AdjustmentTransferItemListModel::DisplayNameRole)
                .toString(),
            QStringLiteral("Exposure"));
  EXPECT_TRUE(items->data(items->index(exposure, 0), AdjustmentTransferItemListModel::CheckedRole)
                  .toBool());
}

// ============================================================================
// Paste: the coordinator owns per-target apply + refresh; a failed target is
// never written and never refreshed.
// ============================================================================

TEST_F(AdjustmentTransferControllerTest, MultiTargetCoordinatorRefreshesOnlySuccessfulTargets) {
  ApplicationModuleHost backend;
  auto                  loaded = LoadTestProject(backend, 2);
  ASSERT_TRUE(loaded.has_value());
  const auto source   = loaded->images_.at(0);
  const auto target   = loaded->images_.at(1);

  auto*      transfer = backend.adjustment_transfer();
  ASSERT_TRUE(transfer->PrepareCopy(static_cast<uint>(source.file_id_)).value("success").toBool());
  ASSERT_TRUE(transfer->CommitCopy().value("success").toBool());

  auto* coordinator = transfer->apply_coordinator();
  ASSERT_NE(coordinator, nullptr);
  QSignalSpy refreshed_spy(coordinator, &AdjustmentTransferApplyCoordinator::TargetRefreshed);

  const QVariantList targets{
      QVariantMap{{"elementId", static_cast<uint>(target.file_id_)},
                  {"imageId", static_cast<uint>(target.image_id_)}},
  };
  // Library targets paste on a worker thread; the result arrives on the owner
  // thread through PasteFinished while the task locks further pastes.
  QSignalSpy finished_spy(transfer, &AdjustmentTransferController::PasteFinished);
  auto       pipeline_service = backend.project()->handler().pipeline_service();
  ASSERT_TRUE(pipeline_service);
  const auto started = transfer->Paste(targets, QStringLiteral("paste"));
  ASSERT_TRUE(started.value("success").toBool()) << started.value("message").toString().toStdString();
  EXPECT_TRUE(started.value("pending").toBool());
  EXPECT_TRUE(transfer->paste_in_progress());
  EXPECT_FALSE(backend.interaction_policy()->CanPasteAdjustments());
  ASSERT_TRUE(finished_spy.wait(60000));
  const auto paste = finished_spy.front().front().toMap();
  EXPECT_EQ(paste.value("appliedCount").toInt(), 1);
  EXPECT_EQ(paste.value("failureCount").toInt(), 0);
  EXPECT_FALSE(transfer->paste_in_progress());
  EXPECT_TRUE(backend.interaction_policy()->CanPasteAdjustments());
  ASSERT_EQ(refreshed_spy.size(), 1);
  EXPECT_EQ(refreshed_spy.front().front().toUInt(), static_cast<uint>(target.file_id_));
  // Paste edits a private copy of the target history and persists it in one transaction.
  const auto pasted_state =
      pipeline_service->LoadHistorySnapshot(target.file_id_).graph_->GetImageEditState();

  // A package the planner rejects: an empty sparse package carries nothing
  // transferable, so the apply fails before any graph mutation.
  altraw::AdjustmentTransferPackage empty_package;
  ASSERT_TRUE(empty_package.Empty());
  const auto failed =
      coordinator->ApplyToTargets(empty_package, {target.file_id_}, QStringLiteral("fail-probe"));
  EXPECT_EQ(failed.value("appliedCount").toInt(), 0);
  EXPECT_EQ(failed.value("failureCount").toInt(), 1);
  const auto failures = failed.value("failures").toList();
  ASSERT_EQ(failures.size(), 1);
  EXPECT_FALSE(failures.front().toMap().value("message").toString().isEmpty());
  // The failed target received no HDR write, no thumbnail work, and no
  // TargetRefreshed emission — the spy still holds only the first success.
  EXPECT_EQ(refreshed_spy.size(), 1);
  // The failed paste wrote nothing: the stored history is still the first paste.
  const auto after_failure =
      pipeline_service->LoadHistorySnapshot(target.file_id_).graph_->GetImageEditState();
  EXPECT_EQ(after_failure.active_version_id, pasted_state.active_version_id);
  EXPECT_EQ(after_failure.materialized_head_commit_hash,
            pasted_state.materialized_head_commit_hash);

  // The pasted target gained a root-relative Version it did not have before.
  const auto target_history = pipeline_service->LoadHistorySnapshot(target.file_id_);
  ASSERT_NE(target_history.graph_, nullptr);
  bool found_pasted_version = false;
  for (const auto& kv : target_history.graph_->GetAllVersionRefs()) {
    if (kv.second.display_name == "Pasted Adjustments") {
      found_pasted_version = true;
      break;
    }
  }
  EXPECT_TRUE(found_pasted_version);
}

TEST_F(AdjustmentTransferControllerTest, MixedSelectionRetriesOnlyRequestedFailures) {
  const auto errors = vulkan::VulkanContext::ValidationErrorCount();
  vulkan::VulkanContext::Create(vulkan::test_support::OptionsOfThisRun());
  struct Cleanup {
    ~Cleanup() { vulkan::VulkanContext::Destroy(); }
  } cleanup;
  ApplicationModuleHost backend;
  ASSERT_TRUE(CreateTestProject(backend));
  auto paths = WritePngPhotos(temp_dir_ / "photos", "dust", 4, QSize(129, 129));
  paths.push_back(WritePngPhotos(temp_dir_ / "photos", "other", 1, QSize(100, 96)).at(0));
  ASSERT_TRUE(ImportAndWait(backend, paths));
  std::map<QString, uint> files;
  for (const auto& item : backend.library()->Thumbnails()) {
    const auto row                          = item.toMap();
    files[row.value("fileName").toString()] = row.value("elementId").toUInt();
  }
  ASSERT_EQ(files.size(), 5u);
  const auto source = files.at("dust0.png"), good = files.at("dust1.png"),
             busy = files.at("dust2.png"), later = files.at("dust3.png"),
             other   = files.at("other0.png");
  auto       service = backend.project()->handler().pipeline_service();
  const auto mapping = AdjustmentTransferService::InspectSpots(
      service->AcquireCommittedSnapshot(source)->Document(), paths[0]);
  const auto grade  = altraw::test::MakeExposureTransferPackage(1.25);
  const auto edited = AdjustmentTransferService::SyncSpots(
      *service, source, paths[0], mapping,
      std::array{DocumentTransferPlanner::Spot{{64.5f, 64.5f}, 3}}, {}, &grade);
  auto*      transfer = backend.adjustment_transfer();
  QSignalSpy finished(transfer, &AdjustmentTransferController::spotsFinished);
  QSignalSpy refreshed(transfer->apply_coordinator(),
                       &AdjustmentTransferApplyCoordinator::TargetRefreshed);
  ASSERT_TRUE(transfer->PrepareCopy(source).value("success").toBool());
  auto* model = transfer->dialog_model();
  EXPECT_FALSE(model->spotsSelected());
  model->ClearAll();
  model->SetNodeChecked("photo.spots", true);
  ASSERT_EQ(model->SelectedSpots().size(), 1u);
  model->SetNodeChecked(model->focused_node_id(), true);
  ASSERT_TRUE(transfer->CommitCopy().value("success").toBool());
  EXPECT_TRUE(transfer->spotsCopied());
  EXPECT_FALSE(transfer->package_available());
  const auto rows = transfer->package_summary();
  ASSERT_GT(rows.size(), 1);
  ASSERT_TRUE(transfer->PrepareCopy(good).value("success").toBool());
  model->ClearAll();
  EXPECT_FALSE(transfer->CommitCopy().value("success").toBool());
  ASSERT_EQ(transfer->package_summary(), rows);
  const auto before = CaptureSourceHistory(good, service.get());
  const auto run    = [&](bool inspect, const QVariantList& targets) {
    const auto error = transfer->syncSpots(inspect, targets);
    EXPECT_TRUE(error.isEmpty()) << error.toStdString();
    EXPECT_FALSE(backend.interaction_policy()->CanPasteAdjustments());
    if (!error.isEmpty() || !finished.wait(60000)) return QVariantMap{};
    return finished.takeFirst().front().toMap();
  };
  const auto inspect = run(true, {source, good, good, busy, later, other});
  const auto photos  = inspect.value("photos").toMap();
  ASSERT_EQ(photos.size(), 4) << inspect.value("message").toString().toStdString();
  EXPECT_FALSE(photos.value(QString::number(other)).toMap().value("ready").toBool());
  EXPECT_TRUE(refreshed.empty());
  const auto firstLease  = service->AcquireEditorLease(busy);
  const auto secondLease = service->AcquireEditorLease(later);
  const auto result      = run(false, {good, busy, later});
  EXPECT_EQ(result.value("failureCount").toInt(), 2);
  EXPECT_EQ(result.value("appliedCount").toInt(), 1);
  service->ReleaseEditorLease(busy);
  service->ReleaseEditorLease(later);
  const auto saved = service->AcquireCommittedSnapshot(good);
  ASSERT_EQ(saved->Document().Repairs().size(), 1u);
  EXPECT_TRUE(service->AcquireCommittedSnapshot(busy)->Document().Repairs().empty());
  const auto     mixed = CaptureSourceHistory(good, service.get());
  nlohmann::json exposure;
  std::string    error;
  const auto target = CompleteCurrentPanelParameterTarget(saved->Document(), "exposure", &error);
  ASSERT_TRUE(target) << error;
  ASSERT_TRUE(ReadEditorParameterJson(saved->Document(), *target, &exposure, &error)) << error;
  EXPECT_EQ(exposure.at("exposure_ev"), 1.25);
  EXPECT_EQ(mixed.version_count, before.version_count + 1);
  EXPECT_NE(mixed.active_version_id, before.active_version_id);
  EXPECT_EQ(CaptureSourceHistory(busy, service.get()).version_count, before.version_count);
  EXPECT_FALSE(run(false, {good}).value("message").toString().isEmpty());
  EXPECT_EQ(run(false, {busy}).value("appliedCount").toInt(), 1);
  EXPECT_EQ(service->AcquireCommittedSnapshot(good)->Head(), saved->Head());
  EXPECT_EQ(service->AcquireCommittedSnapshot(busy)->Document().Repairs().size(), 1u);
  EXPECT_TRUE(service->AcquireCommittedSnapshot(later)->Document().Repairs().empty());
  EXPECT_TRUE(service->AcquireCommittedSnapshot(other)->Document().Repairs().empty());
  EXPECT_EQ(service->AcquireCommittedSnapshot(source)->Head(), edited->Head());
  ASSERT_EQ(refreshed.size(), 2);
  EXPECT_EQ(refreshed.front().front().toUInt(), good);
  EXPECT_EQ(refreshed.back().front().toUInt(), busy);
  transfer->closeSpots();
  ASSERT_TRUE(transfer->PrepareCopy(source).value("success").toBool());
  model->ClearAll();
  model->SetNodeChecked("photo.spots", true);
  ASSERT_TRUE(transfer->CommitCopy().value("success").toBool());
  ASSERT_EQ(run(true, {good}).value("photos").toMap().size(), 1);
  ASSERT_EQ(run(false, {good}).value("appliedCount").toInt(), 1);
  EXPECT_EQ(service->AcquireCommittedSnapshot(good)->Document().Repairs().size(), 2u);
  EXPECT_EQ(CaptureSourceHistory(good, service.get()).active_version_id, mixed.active_version_id);
  EXPECT_EQ(vulkan::VulkanContext::ValidationErrorCount(), errors);
}

}  // namespace
}  // namespace altraw::ui::test
