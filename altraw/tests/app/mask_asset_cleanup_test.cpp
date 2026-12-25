//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "app/pipeline_history_applier.hpp"
#include "app/project_service.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/history/mini_git_working_history.hpp"
#include "edit/mask/mask_model.hpp"
#include "pipeline_mapper_fixture.hpp"
#include "sleeve/storage.hpp"

namespace altraw {
/// 4 x 4 asset whose pixels all equal @p value; another value gives another key.
auto MakeCleanupMaskAsset(std::uint8_t value) -> MaskAsset {
  MaskAsset asset;
  asset.descriptor.extent           = {4, 4};
  asset.descriptor.reference_bounds = NormalizedRect{0.25f, 0.25f, 0.5f, 0.5f};
  asset.pixels.assign(16, value);
  asset.key = MakeMaskAssetKey(asset.descriptor, asset.pixels);
  return asset;
}

auto MakeAiMaskOf(const MaskAsset& asset, std::string id) -> MaskModel {
  AiSegmentationMaskSource source;
  source.asset_key       = asset.key;
  source.descriptor      = asset.descriptor;
  source.analysis_extent = {64, 48};
  source.recipe.components.push_back({AiMaskComponentOperation::Add, AiMaskTaskComponent{}});
  source.model_set_id         = "sam2.1-tiny";
  source.geometry_fingerprint = std::string(32, '0');
  MaskModel mask;
  mask.id           = MaskId{std::move(id)};
  mask.display_name = "AI Mask";
  mask.source       = std::move(source);
  return mask;
}

auto AddStoredMaskBatch(const MaskModel& mask) -> PipelineEditBatch {
  AddMaskChange change;
  change.node_id = NodeId{"grade.primary"};
  change.mask_id = mask.id;
  change.mask    = MaskModelToJson(mask);
  return PipelineEditBatch::Make(PipelineEditOperationKind::AddMask, {change},
                                 "history.operation.add_mask");
}

auto RemoveAiMaskBatch(const MaskModel& mask) -> PipelineEditBatch {
  RemoveMaskChange change = {};
  change.node_id          = NodeId{"grade.primary"};
  change.mask_id          = mask.id;
  change.mask             = MaskModelToJson(mask);
  return PipelineEditBatch::Make(PipelineEditOperationKind::RemoveMask, {change},
                                 "history.operation.remove_mask");
}

auto ReadMaskAssetError(PipelineMgmtService& pipelines, const MaskAssetKey& key) -> std::string {
  try {
    (void)pipelines.ReadMaskAsset(key);
  } catch (const std::runtime_error& error) {
    return error.what();
  }
  return {};
}

auto CleanupJournalDirectory(const test::TestTempDirectory& temp_dir, std::string_view name)
    -> std::filesystem::path {
  return temp_dir / std::string{name};
}

// SM6.1 R2: the executors of a project read its stored assets through MaskAssets().
TEST_F(PipelineMapperTests, MaskAssetsReaderReadsStoredAssetAndReportsMissingKey) {
  ProjectService      project(db_path_, meta_path_);
  PipelineMgmtService pipelines(project.GetStorage());
  const auto          asset = MakeCleanupMaskAsset(7);
  pipelines.PutMaskAsset(asset);

  const auto& reader = pipelines.MaskAssets();
  ASSERT_NE(reader, nullptr);
  const auto read = reader->Read(asset.key);
  EXPECT_EQ(read.key, asset.key);
  EXPECT_EQ(read.descriptor, asset.descriptor);
  EXPECT_EQ(read.pixels, asset.pixels);

  const auto missing = MakeCleanupMaskAsset(8);
  try {
    (void)reader->Read(missing.key);
    FAIL() << "a missing asset was read";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string{error.what()}.find("is missing from the project"), std::string::npos)
        << error.what();
  }
}

// SM5.1 M11: an asset that the root, the checkpoint, a reachable commit, or only an editor journal
// record refers to stays after the clean-close cleanup.
TEST_F(PipelineMapperTests, CleanupKeepsAssetsOfReachableHistory) {
  ProjectService      project(db_path_, meta_path_);
  PipelineMgmtService pipelines(project.GetStorage());
  const auto          root_asset    = MakeCleanupMaskAsset(1);
  const auto          commit_asset  = MakeCleanupMaskAsset(2);
  const auto          head_asset    = MakeCleanupMaskAsset(3);
  const auto          journal_asset = MakeCleanupMaskAsset(4);
  for (const auto* asset : {&root_asset, &commit_asset, &head_asset, &journal_asset}) {
    pipelines.PutMaskAsset(*asset);
  }

  // The import root (and its first checkpoint) holds an AI Mask.
  auto root_document = CreateDefaultPipelineDocument();
  root_document.PrimaryGrade()->AddMask(MakeAiMaskOf(root_asset, "mask.root"), 0);
  pipelines.InitializeImageRoot(821, std::move(root_document), nullptr);

  // Only commits refer to commit_asset (added, then removed); the head checkpoint and the last
  // commit refer to head_asset.
  InitializeDefaultRoot(pipelines, 822);
  auto       lease          = pipelines.AcquireEditorLease(822);
  const auto expected_state = lease.graph_.GetImageEditState();
  const auto commit_mask    = MakeAiMaskOf(commit_asset, "mask.commit");
  (void)CommitOnLease(lease, AddStoredMaskBatch(commit_mask));
  (void)CommitOnLease(lease, RemoveAiMaskBatch(commit_mask));
  (void)CommitOnLease(lease, AddStoredMaskBatch(MakeAiMaskOf(head_asset, "mask.head")));
  std::string error;
  ASSERT_TRUE(
      pipelines.PersistEditorHistory(lease.graph_, expected_state, *lease.document_, &error))
      << error;
  const auto root_id = lease.graph_.GetRootId();
  pipelines.ReleaseEditorLease(822);

  // An edit that only the editor journal holds.
  const auto journal_directory =
      CleanupJournalDirectory(temp_dir_, "mask_asset_cleanup_keep_journal");
  {
    MiniGitJournal       journal(journal_directory / "image-822.mini-git.wal");
    MiniGitJournalRecord record;
    record.kind        = MiniGitJournalRecordKind::kEditCommit;
    record.edit_commit = EditCommit::MakePipelineEdit(
        root_id, std::nullopt, AddStoredMaskBatch(MakeAiMaskOf(journal_asset, "mask.journal")));
    ASSERT_TRUE(journal.Append(record, &error)) << error;
  }

  EXPECT_EQ(pipelines.CollectUnreachableEditCommits(), 0u);
  EXPECT_EQ(pipelines.CollectUnreferencedMaskAssets(journal_directory), 0u);
  for (const auto* asset : {&root_asset, &commit_asset, &head_asset, &journal_asset}) {
    EXPECT_EQ(pipelines.ReadMaskAsset(asset->key).pixels, asset->pixels);
  }

  // Without the journal, its asset has no reference left.
  EXPECT_EQ(pipelines.CollectUnreferencedMaskAssets(journal_directory / "missing"), 1u);
  EXPECT_EQ(
      ReadMaskAssetError(pipelines, journal_asset.key),
      "Mask asset " + std::string{journal_asset.key.Value()} + " is missing from the project");
  EXPECT_EQ(pipelines.ReadMaskAsset(commit_asset.key).pixels, commit_asset.pixels);
  std::error_code ec;
  std::filesystem::remove_all(journal_directory, ec);
}

// SM5.1 M11: an orphan row and the asset of a commit that commit cleanup deleted are removed.
TEST_F(PipelineMapperTests, CleanupRemovesUnreferencedAssets) {
  ProjectService      project(db_path_, meta_path_);
  PipelineMgmtService pipelines(project.GetStorage());
  const auto          orphan_asset      = MakeCleanupMaskAsset(5);
  const auto          unreachable_asset = MakeCleanupMaskAsset(6);
  const auto          kept_asset        = MakeCleanupMaskAsset(7);
  for (const auto* asset : {&orphan_asset, &unreachable_asset, &kept_asset}) {
    pipelines.PutMaskAsset(*asset);
  }

  InitializeDefaultRoot(pipelines, 831);
  auto       lease          = pipelines.AcquireEditorLease(831);
  const auto expected_state = lease.graph_.GetImageEditState();
  const auto abandoned      = AddStoredMaskBatch(MakeAiMaskOf(unreachable_asset, "mask.abandoned"));
  (void)CommitOnLease(lease, abandoned);
  // Undo to the root and commit another edit: the first commit leaves every Version head path.
  std::string error;
  ASSERT_TRUE(ApplyPipelineEditBatch(*lease.document_, abandoned,
                                     PipelineEditApplyDirection::Inverse, &error))
      << error;
  lease.graph_.MoveWorkingHead(lease.graph_.GetActiveVersionId(), std::nullopt);
  (void)CommitOnLease(lease, AddStoredMaskBatch(MakeAiMaskOf(kept_asset, "mask.kept")));
  ASSERT_TRUE(
      pipelines.PersistEditorHistory(lease.graph_, expected_state, *lease.document_, &error))
      << error;
  pipelines.ReleaseEditorLease(831);

  const auto journal_directory =
      CleanupJournalDirectory(temp_dir_, "mask_asset_cleanup_remove_journal");
  EXPECT_EQ(pipelines.CollectUnreachableEditCommits(), 1u);
  EXPECT_EQ(pipelines.CollectUnreferencedMaskAssets(journal_directory), 2u);
  for (const auto* asset : {&orphan_asset, &unreachable_asset}) {
    EXPECT_EQ(ReadMaskAssetError(pipelines, asset->key),
              "Mask asset " + std::string{asset->key.Value()} + " is missing from the project");
  }
  EXPECT_EQ(pipelines.ReadMaskAsset(kept_asset.key).pixels, kept_asset.pixels);
  EXPECT_EQ(pipelines.CollectUnreferencedMaskAssets(journal_directory), 0u);
}

#ifdef ALCEDO_ENABLE_BRUSH_MASK
TEST_F(PipelineMapperTests, CleanupKeepsJournalOnlyBrushAndAiTiles) {
  ProjectService      project(db_path_, meta_path_);
  PipelineMgmtService pipelines(project.GetStorage());
  InitializeDefaultRoot(pipelines, 832);
  auto       lease     = pipelines.AcquireEditorLease(832);
  const auto directory = CleanupJournalDirectory(temp_dir_, "brush_journal");
  const auto shared    = MakeCleanupMaskAsset(4);
  BrushTile  tile{0, 0, {}};
  tile.asset.descriptor.extent = {128, 128};
  tile.asset.pixels.assign(128 * 128, 42);
  tile.asset.key    = MakeMaskAssetKey(tile.asset.descriptor, tile.asset.pixels);
  const auto stroke = MakeBrushStroke(StrokeId{"a"}, BrushStrokeMode::Paint, {{4, 8, 3, 1, 1}});
  const auto save   = [&](std::string_view parent) {
    return project.GetStorage()
        ->OpenSession()
        .Brushes()
        .PutStroke(parent, {128, 128}, stroke, {&tile, 1}, 128)
        .value();
  };
  const auto first     = save("");
  const auto ai_tile   = tile.asset;
  tile.asset.pixels[0] = 100;
  tile.asset.key       = MakeMaskAssetKey(tile.asset.descriptor, tile.asset.pixels);
  const auto second    = save(first);
  pipelines.PutMaskAsset(shared);
  EXPECT_EQ(pipelines.CollectUnreferencedMaskAssets(directory), 0u);
  EXPECT_EQ(project.GetStorage()->OpenSession().Brushes().ReadRaster(second).tiles.size(), 1u);
  auto ai                                                       = MakeAiMaskOf(ai_tile, "mask.ai");
  std::get<AiSegmentationMaskSource>(ai.source).analysis_extent = {128, 128};
  auto root                                                     = CreateDefaultPipelineDocument();
  root.PrimaryGrade()->AddMask(ai, 0);
  pipelines.InitializeImageRoot(833, std::move(root), nullptr);
  ReplaceMaskSourceChange replace;
  replace.node_id       = NodeId{"grade.primary"};
  replace.mask_id       = MaskId{"mask.brush"};
  replace.before_source = MaskSourceToJson(BrushMaskSource{first});
  replace.after_source  = MaskSourceToJson(BrushMaskSource{second});
  const auto batch      = PipelineEditBatch::Make(PipelineEditOperationKind::ReplaceMaskSource,
                                                  {replace}, "history.operation.replace_mask_source");
  {
    MiniGitJournal journal(directory / "image-832.mini-git.wal");
    std::string    error;
    for (const auto& edit : {batch, AddStoredMaskBatch(MakeAiMaskOf(shared, "journal.ai"))}) {
      MiniGitJournalRecord record;
      record.edit_commit =
          EditCommit::MakePipelineEdit(lease.graph_.GetRootId(), std::nullopt, edit);
      ASSERT_TRUE(journal.Append(record, &error)) << error;
    }
  }
  pipelines.ReleaseEditorLease(832);
  pipelines.PutMaskAsset(MakeCleanupMaskAsset(9));
  EXPECT_EQ(pipelines.CollectUnreferencedMaskAssets(directory), 1u);
  EXPECT_EQ(pipelines.ReadMaskAsset(shared.key).pixels, shared.pixels);
  EXPECT_EQ(project.GetStorage()->OpenSession().Brushes().ReadRaster(first).tiles.front().pixels,
            ai_tile.pixels);
  EXPECT_EQ(project.GetStorage()->OpenSession().Brushes().ReadRaster(second).tiles.front().pixels,
            tile.asset.pixels);
  std::filesystem::remove(directory / "image-832.mini-git.wal");
  EXPECT_EQ(pipelines.CollectUnreferencedMaskAssets(directory), 2u);
  EXPECT_EQ(pipelines.ReadMaskAsset(ai_tile.key).pixels, ai_tile.pixels);
  EXPECT_THROW(project.GetStorage()->OpenSession().Brushes().ReadRaster(first), std::runtime_error);
  EXPECT_THROW(project.GetStorage()->OpenSession().Brushes().ReadRaster(second),
               std::runtime_error);
}

TEST_F(PipelineMapperTests, ActiveEditorKeepsRedoUntilTheLeaseEnds) {
  ProjectService      project(db_path_, meta_path_);
  PipelineMgmtService pipelines(project.GetStorage());
  InitializeDefaultRoot(pipelines, 836);
  auto       lease    = pipelines.AcquireEditorLease(836);
  const auto expected = lease.graph_.GetImageEditState();
  const auto asset    = MakeCleanupMaskAsset(7);
  pipelines.PutMaskAsset(asset);
  const auto batch   = AddStoredMaskBatch(MakeAiMaskOf(asset, "mask.redo"));
  const auto hash    = CommitOnLease(lease, batch);
  auto       graph   = std::make_shared<CommitGraph>(std::move(lease.graph_));
  auto       journal = std::make_shared<MiniGitJournal>(temp_dir_ / "moves.mini-git.wal");
  MiniGitWorkingHistory history(graph, journal);
  ASSERT_TRUE(history.Undo().moved);
  ASSERT_EQ(history.redo_count(), 1u);
  std::string error;
  ASSERT_TRUE(
      ApplyPipelineEditBatch(*lease.document_, batch, PipelineEditApplyDirection::Inverse, &error))
      << error;
  ASSERT_TRUE(pipelines.PersistEditorHistory(*graph, expected, *lease.document_, &error)) << error;
  EXPECT_EQ(pipelines.CollectUnreachableEditCommits(), 0u);
  EXPECT_EQ(pipelines.CollectUnreferencedMaskAssets(temp_dir_ / "missing"), 0u);
  EXPECT_EQ(pipelines.ReadMaskAsset(asset.key).pixels, asset.pixels);
  ASSERT_TRUE(history.Redo().moved);
  EXPECT_EQ(history.working_head(), hash);
  pipelines.ReleaseEditorLease(836);
  EXPECT_EQ(pipelines.CollectUnreachableEditCommits(), 1u);
  EXPECT_EQ(pipelines.CollectUnreferencedMaskAssets(temp_dir_ / "missing"), 1u);
}

TEST_F(PipelineMapperTests, MissingLiveBrushStatePreventsDeletion) {
  ProjectService      project(db_path_, meta_path_);
  PipelineMgmtService pipelines(project.GetStorage());
  const auto          orphan = MakeCleanupMaskAsset(6);
  pipelines.PutMaskAsset(orphan);
  auto      root = CreateDefaultPipelineDocument();
  MaskModel mask;
  mask.id     = MaskId{"mask.brush"};
  mask.source = BrushMaskSource{std::string(32, 'a')};
  root.PrimaryGrade()->AddMask(mask, 0);
  pipelines.InitializeImageRoot(834, std::move(root), nullptr);
  EXPECT_THROW(pipelines.CollectUnreferencedMaskAssets(temp_dir_ / "missing"), std::runtime_error);
  EXPECT_EQ(pipelines.ReadMaskAsset(orphan.key).pixels, orphan.pixels);
}

TEST_F(PipelineMapperTests, BrushProjectReopensWithVersionAndRetainedBranch) {
  std::string key;
  {
    ProjectService      project(db_path_, meta_path_);
    PipelineMgmtService pipelines(project.GetStorage());
    InitializeDefaultRoot(pipelines, 835);
    auto       lease    = pipelines.AcquireEditorLease(835);
    const auto expected = lease.graph_.GetImageEditState();
    BrushTile  tile{-1, 2, {}};
    tile.asset.descriptor.extent = {256, 256};
    tile.asset.pixels.assign(256 * 256, 42);
    tile.asset.key    = MakeMaskAssetKey(tile.asset.descriptor, tile.asset.pixels);
    const auto stroke = MakeBrushStroke(StrokeId{"a"}, BrushStrokeMode::Paint, {{4, 8, 3, 1, 1}});
    key               = project.GetStorage()
              ->OpenSession()
              .Brushes()
              .PutStroke("", {300, 300}, stroke, {&tile, 1})
              .value();
    MaskModel mask;
    mask.id        = MaskId{"mask.brush"};
    mask.source    = BrushMaskSource{key};
    const auto add = AddStoredMaskBatch(mask);
    (void)CommitOnLease(lease, add);
    const auto active = lease.graph_.GetActiveVersionId();
    (void)lease.graph_.CreateVersionRefAtActiveHead("Kept");
    std::string error;
    ASSERT_TRUE(
        ApplyPipelineEditBatch(*lease.document_, add, PipelineEditApplyDirection::Inverse, &error))
        << error;
    lease.graph_.MoveWorkingHead(active, std::nullopt);
    ASSERT_TRUE(pipelines.PersistEditorHistory(lease.graph_, expected, *lease.document_, &error))
        << error;
    pipelines.ReleaseEditorLease(835);
    EXPECT_EQ(pipelines.CollectUnreachableEditCommits(), 0u);
    EXPECT_EQ(pipelines.CollectUnreferencedMaskAssets(temp_dir_ / "missing"), 0u);
    project.SaveProject(meta_path_);
  }
  std::ifstream input(meta_path_);
  EXPECT_EQ(nlohmann::json::parse(input).at("project_file_version"), "0.18.0");
  ProjectService reopened(db_path_, meta_path_);
  EXPECT_TRUE(reopened.GetStorage()->OpenSession().Brushes().ReadRaster(key).rows.contains(2));
}
#endif
}  // namespace altraw
