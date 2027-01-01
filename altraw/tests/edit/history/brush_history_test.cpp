//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "app/editor_mask_creation_controller.hpp"
#include "app/editor_mini_git_materializer.hpp"
#include "app/editor_save_checkpoint_coordinator.hpp"
#include "app/project_mask_asset_reader.hpp"
#include "app/project_service.hpp"
#include "app/repair_edit_session.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/repair_operation.hpp"
#include "edit/history/mini_git_working_history.hpp"
#include "edit/mask/brush_state.hpp"
#include "json.hpp"
#include "storage/mapper/duckorm/duckdb_orm.hpp"
#include "support/editor_history_port_test_reads.hpp"
#include "support/storage_test_access.hpp"
#include "support/test_temp_directory.hpp"
#include "ui/alcedo_main/album_backend/editor_session_history_port.hpp"
#include "ui/alcedo_main/album_backend/editor_session_pipeline_port.hpp"
#include "utils/clock/time_provider.hpp"

namespace altraw::ui {
namespace {
class StopAfterCheckpoint final : public IJournalTruncationHook {
 public:
  auto OnBeforeTruncate(const std::filesystem::path&, std::string* error) -> bool override {
    *error = "Interrupted after database commit";
    return false;
  }
};

class BrushHistoryTest : public ::testing::Test {
 protected:
  void SetUp() override {
    TimeProvider::Refresh();
    pipeline_->SetServices({[this] { return service_; }, {}});
    history_.SetServices({[this](sl_element_id_t) { return path_; }});
    history_.SetPipelinePort(pipeline_);
    Open(true);
  }
  void TearDown() override { history_.Release(guard_); }
  void Open(bool create = false) {
    history_.Release(guard_);
    service_.reset();
    project_.reset();
    project_ = std::make_unique<ProjectService>(
        dir_ / "project.db", dir_ / "project.json",
        create ? ProjectOpenMode::kCreateNew : ProjectOpenMode::kLoadExisting);
    service_ = std::make_shared<PipelineMgmtService>(project_->GetStorage());
    if (create) {
      service_->InitializeImageRoot(52, CreateDefaultPipelineDocument(), nullptr);
      project_->SaveProject(dir_ / "project.json");
    }
    guard_ = history_.Acquire(52, &error_);
    ASSERT_TRUE(guard_.valid) << error_;
  }

  auto Head() { return test::EditorWorkingHead(history_, 52); }
  auto Key() {
    auto        preview = test::EditorWorkingPreview(*pipeline_, 52);
    const auto& grade =
        dynamic_cast<const ColorGradeNodeModel&>(*preview->Document().Graph().FindNode(grade_));
    return grade.MaskCount() ? std::get<BrushMaskSource>(grade.MaskAt(0).source).state_key
                             : std::string{};
  }

  auto Store(std::uint8_t value, bool two = false) {
    std::vector<BrushTile> tiles;
    for (int y = 0; y < (two ? 2 : 1); ++y) {
      auto& tile                   = tiles.emplace_back(BrushTile{0, y, {}});
      tile.asset.descriptor.extent = {256, 256};
      tile.asset.pixels.assign(256 * 256, y ? 201 : value);
      tile.asset.key = MakeMaskAssetKey(tile.asset.descriptor, tile.asset.pixels);
    }
    auto stroke =
        MakeBrushStroke(StrokeId{std::to_string(value)}, BrushStrokeMode::Paint, {{1, 2, 3, 1, 1}});
    return service_->PutBrushStroke(Key(), {512, 512}, stroke, tiles, 256).value();
  }

  auto Publish(const std::string& key) -> bool {
    return history_.WithWorkingDocument(
        guard_,
        [&](PipelineDocument& document, MiniGitWorkingHistory& history,
            const IEditorHistoryPort::MaskSettle& settle, bool*, std::string* error) {
          controller_.Bind(document, history);
          controller_.SetSettlePublisher(settle);
          auto result = controller_.CommitBrushSource(grade_, mask_, {key}, {52, 520});
          controller_.SetSettlePublisher({});
          if (!result.committed) {
            *error = result.error;
            return false;
          }
          mask_ = result.mask_id;
          return true;
        },
        &error_);
  }

  void RemoveObject(const std::string& key) {
    auto guard = StorageTestAccess::GetDatabase(*project_->GetStorage()).GetConnectionGuard();
    auto lock  = guard.Lock();
    duckorm::execute(guard.conn_, {"DELETE FROM BrushObject WHERE object_key=?", {key}});
  }

  test::TestTempDirectory                    dir_;
  std::filesystem::path                      path_ = dir_ / "52.mini-git.wal";
  std::unique_ptr<ProjectService>            project_;
  std::shared_ptr<PipelineMgmtService>       service_;
  std::shared_ptr<EditorSessionPipelinePort> pipeline_ =
      std::make_shared<EditorSessionPipelinePort>();
  EditorSessionHistoryPort     history_;
  EditorHistoryGuardHandle     guard_;
  EditorMaskCreationController controller_;
  std::optional<MaskId>        mask_;
  NodeId                       grade_{"grade.primary"};
  std::string                  error_;
};

TEST_F(BrushHistoryTest, BrushSavePreservesRepairHistoryAfterPhotoUndo) {
  RepairEditSession edit(history_, guard_);
  edit.Apply({0, {}, RepairOperation{"dust", {{12, 13}}, 2, {22, 23}, RepairMode::Heal, true}});
  ASSERT_TRUE(edit.Finish());
  ASSERT_TRUE(history_.Undo(guard_, &error_)) << error_;
  const auto key = Store(1);
  ASSERT_TRUE(Publish(key)) << error_;
  const auto meta = dir_ / "project.json";
  project_->SaveProject(meta);
  auto saved = nlohmann::json::parse(std::ifstream(meta));
  EXPECT_GT(saved.at("data_summary").at("tables").at("BrushObject").at("rows").get<int>(), 0);
  EXPECT_EQ(saved.at("project_file_version"), "0.20.0");
  Open();
  EXPECT_EQ(Key(), key);
  EXPECT_TRUE(test::EditorWorkingPreview(*pipeline_, 52)->Document().Repairs().empty());
  EXPECT_EQ(test::EditorHistoryGraph(history_, 52)->CommitCount(), 2u);
}

TEST_F(BrushHistoryTest, CheckoutReadsOnlyChangedTilesWhenWarm) {
  auto first = Store(1, true);
  ASSERT_TRUE(Publish(first)) << error_;
  auto second = Store(2);
  ASSERT_TRUE(Publish(second)) << error_;
  auto&      reader  = dynamic_cast<const ProjectMaskAssetReader&>(*service_->MaskAssets());
  const auto initial = reader.BrushTileReads();
  EXPECT_EQ(reader.ReadBrush(second)->tiles.size(), 2u);
  const auto before = reader.BrushTileReads();
  EXPECT_EQ(before, initial);
  ASSERT_TRUE(history_.Undo(guard_, &error_)) << error_;
  EXPECT_EQ(Key(), first);
  EXPECT_EQ(reader.BrushTileReads() - before, 1u);
  ASSERT_TRUE(history_.Redo(guard_, &error_)) << error_;
  EXPECT_EQ(Key(), second);
  EXPECT_EQ(reader.BrushTileReads() - before, 2u);
}

TEST_F(BrushHistoryTest, BranchAfterUndoSharesUntouchedRows) {
  auto first = Store(1, true);
  ASSERT_TRUE(Publish(first));
  const auto base = Head();
  ASSERT_TRUE(base);
  const auto original = test::EditorHistoryGraph(history_, 52)->GetActiveVersionId();
  auto       second   = Store(2);
  ASSERT_TRUE(Publish(second));
  Open();
  version_ref_id_t branch;
  ASSERT_TRUE(history_.BranchFromCommitAndCheckout(guard_, *Head(), "Copy", &branch, &error_))
      << error_;
  ASSERT_TRUE(history_.Undo(guard_, &error_)) << error_;
  EXPECT_EQ(Head(), base);
  auto other = Store(3);
  ASSERT_TRUE(Publish(other)) << error_;
  Open();
  EXPECT_EQ(Key(), other);
  {
    auto       session = project_->GetStorage()->OpenSession();
    auto&      store   = session.Brushes();
    const auto left    = store.ReadRaster(second);
    const auto right   = store.ReadRaster(other);
    EXPECT_EQ(left.rows.at(1), right.rows.at(1));
    EXPECT_NE(left.rows.at(0), right.rows.at(0));
    EXPECT_EQ(store.ReadStroke(right.state.tip).previous, store.ReadRaster(first).state.tip);
  }
  ASSERT_TRUE(history_.CheckoutVersion(guard_, original, &error_)) << error_;
  EXPECT_EQ(Key(), second);
  ASSERT_TRUE(history_.CheckoutVersion(guard_, branch, &error_)) << error_;
  EXPECT_EQ(Key(), other);
}

TEST_F(BrushHistoryTest, ObjectCommitAloneDoesNotMoveTheReopenedHead) {
  auto first = Store(1);
  ASSERT_TRUE(Publish(first));
  auto second = Store(2);
  EXPECT_EQ(service_->CollectUnreferencedMaskAssets(path_.parent_path()), 0u);
  EXPECT_FALSE(service_->MaskAssets()->ReadBrush(second)->tiles.empty());
  Open();
  EXPECT_EQ(Key(), first);
  ASSERT_TRUE(history_.Undo(guard_, &error_));
  EXPECT_FALSE(Head());
}

TEST_F(BrushHistoryTest, InterruptedAppendKeepsTheLastCompleteRelease) {
  auto first = Store(1);
  ASSERT_TRUE(Publish(first));
  auto       prior  = Head();
  const auto offset = std::filesystem::file_size(path_);
  ASSERT_TRUE(Publish(Store(2)));
  const auto size = std::filesystem::file_size(path_);
  ASSERT_GT(size, offset);
  std::filesystem::resize_file(path_, offset + (size - offset) / 2);
  Open();
  EXPECT_EQ(Key(), first);
  EXPECT_EQ(Head(), prior);
  EXPECT_EQ(std::filesystem::file_size(path_), 0u);
  ASSERT_TRUE(Publish(Store(3)));
  const auto next = Head();
  Open();
  EXPECT_EQ(Head(), next);
}

TEST_F(BrushHistoryTest, JournalFailureRestoresSourceHeadAndSelection) {
  auto first = Store(1);
  ASSERT_TRUE(Publish(first));
  auto       prior  = Head();
  auto       next   = Store(2);
  const auto backup = dir_ / "saved.wal";
  std::filesystem::rename(path_, backup);
  std::filesystem::create_directory(path_);
  EXPECT_FALSE(Publish(next));
  EXPECT_EQ(Key(), first);
  EXPECT_EQ(Head(), prior);
  EXPECT_EQ(controller_.selected_mask_id(), *mask_);
  std::filesystem::remove(path_);
  std::filesystem::rename(backup, path_);
  ASSERT_TRUE(Publish(next));
  Open();
  EXPECT_EQ(Key(), next);
}

TEST_F(BrushHistoryTest, InterruptedCheckpointReopensWithoutDuplicatingAStroke) {
  auto first = Store(1);
  ASSERT_TRUE(Publish(first));
  const auto offset = std::filesystem::file_size(path_);
  auto       second = Store(2);
  ASSERT_TRUE(Publish(second));
  const auto prior   = Head();
  auto       capture = history_.CaptureSaveCheckpoint(guard_, &error_);
  ASSERT_TRUE(capture) << error_;
  ASSERT_EQ(capture->journal_records.size(), 2u);
  const auto& checkpoint = capture->materialization.image_state.serialized_pipeline_state;
  ASSERT_TRUE(checkpoint);
  std::cout << "Add bytes " << offset << ", replace bytes "
            << std::filesystem::file_size(path_) - offset << ", checkpoint JSON bytes "
            << checkpoint->dump().size() << '\n';
  {
    auto                      coordinator = std::make_shared<EditorSaveCheckpointCoordinator>();
    EditorMiniGitMaterializer save(project_->GetStorage(), coordinator);
    StopAfterCheckpoint       stop;
    save.SetTruncationHook(&stop);
    auto       lock   = coordinator->AcquireBlocking(52);
    const auto result = save.Materialize(*capture, &error_);
    ASSERT_TRUE(result.database_committed) << error_;
    EXPECT_FALSE(result.materialized);
    EXPECT_GT(std::filesystem::file_size(path_), offset);
  }
  Open();
  EXPECT_EQ(Key(), second);
  EXPECT_EQ(Head(), prior);
  EXPECT_EQ(std::filesystem::file_size(path_), 0u);
  ASSERT_TRUE(history_.Undo(guard_, &error_));
  EXPECT_EQ(Key(), first);
  ASSERT_TRUE(history_.Undo(guard_, &error_));
  EXPECT_FALSE(Head());
}

TEST_F(BrushHistoryTest, MissingReleaseCannotCreateAMaskOrJournalEntry) {
  EXPECT_FALSE(Publish(std::string(32, 'a')));
  EXPECT_TRUE(Key().empty());
  EXPECT_FALSE(Head());
  EXPECT_FALSE(std::filesystem::exists(path_));
}

TEST_F(BrushHistoryTest, FailedJournalReplacementKeepsTheCompleteFile) {
  auto first = Store(1);
  ASSERT_TRUE(Publish(first));
  auto second = Store(2);
  ASSERT_TRUE(Publish(second));
  const auto     prior = Head();
  const auto     size  = std::filesystem::file_size(path_);
  MiniGitJournal journal(path_);
  ASSERT_TRUE(journal.Load(&error_));
  auto replacement = path_;
  replacement += ".rewrite";
  std::filesystem::create_directory(replacement);
  ASSERT_FALSE(journal.TruncateThroughSequence(1, &error_));
  EXPECT_EQ(journal.records().size(), 2u);
  EXPECT_EQ(std::filesystem::file_size(path_), size);
  Open();
  EXPECT_EQ(Key(), second);
  EXPECT_EQ(Head(), prior);
  ASSERT_TRUE(history_.Undo(guard_, &error_));
  EXPECT_EQ(Key(), first);
}

TEST_F(BrushHistoryTest, MissingTargetStopsUndoBeforeJournalAppend) {
  auto first = Store(1);
  ASSERT_TRUE(Publish(first));
  auto second = Store(2);
  ASSERT_TRUE(Publish(second));
  const auto prior = Head();
  const auto size  = std::filesystem::file_size(path_);
  RemoveObject(first);
  EXPECT_FALSE(history_.Undo(guard_, &error_));
  EXPECT_NE(error_.find(first), std::string::npos);
  EXPECT_EQ(Key(), second);
  EXPECT_EQ(Head(), prior);
  EXPECT_EQ(std::filesystem::file_size(path_), size);
}

TEST_F(BrushHistoryTest, MissingJournalObjectPreventsRecoveryAndKeepsTheLog) {
  auto first = Store(1);
  ASSERT_TRUE(Publish(first));
  const auto size = std::filesystem::file_size(path_);
  history_.Release(guard_);
  guard_ = {};
  RemoveObject(first);
  auto result = history_.Acquire(52, &error_);
  EXPECT_FALSE(result.valid);
  EXPECT_NE(error_.find(first), std::string::npos);
  EXPECT_EQ(std::filesystem::file_size(path_), size);
  EXPECT_FALSE(project_->GetStorage()
                   ->OpenSession()
                   .CommitGraph()
                   .LoadGraph(52)
                   ->GetActiveVersionRef()
                   .head_commit_hash);
}
}  // namespace
}  // namespace altraw::ui
