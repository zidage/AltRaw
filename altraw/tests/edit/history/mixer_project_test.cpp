//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <QString>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "../../support/test_temp_directory.hpp"
#include "app/editor_mini_git_journal_recovery.hpp"
#include "app/pipeline_root_state.hpp"
#include "app/pipeline_service.hpp"
#include "app/project_package_backend.hpp"
#include "app/project_service.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/history/commit_graph.hpp"
#include "edit/history/mini_git_working_history.hpp"
#include "edit/history/pipeline_document_checkpoint.hpp"
#include "edit/history/pipeline_edit_batch.hpp"
#include "json.hpp"
#include "storage/store/storage_maintenance.hpp"
#include "storage/store/storage_session.hpp"
#include "utils/clock/time_provider.hpp"

namespace altraw {
namespace {

auto ProjectVersion(const std::filesystem::path& path) -> std::string {
  const auto metadata = nlohmann::json::parse(std::ifstream(path));
  EXPECT_EQ(metadata.at("project_file_version"), metadata.at("project_file_max_supported_version"));
  return metadata.at("project_file_version").get<std::string>();
}

auto MixerInsertion() -> PipelineEditBatch {
  NodeGraphTopologyChange change;
  change.inserted_nodes.push_back(
      {MixerNodeModel(NodeId{"mix"}, {PortId{"a"}, PortId{"b"}}, LayerMode::Normal).ToJson(), 3});
  change.disconnected_edges.push_back(
      {{NodeId{"grade.primary"}, PortId{"image"}, NodeId{"drt"}, PortId{"image"}}, 1});
  change.connected_edges = {
      {{NodeId{"develop"}, PortId{"image"}, NodeId{"mix"}, PortId{"a"}}, 1},
      {{NodeId{"grade.primary"}, PortId{"image"}, NodeId{"mix"}, PortId{"b"}}, 2},
      {{NodeId{"mix"}, PortId{"image"}, NodeId{"drt"}, PortId{"image"}}, 3}};
  return PipelineEditBatch::Make(PipelineEditOperationKind::EditNodeGraph, {change},
                                 "history.operation.edit_node_graph");
}

auto ParallelDocument() -> PipelineDocument {
  auto doc = CreateDefaultPipelineDocument();
  BindWorkingSpaceDevelopData(doc);
  auto& graph = doc.Graph();
  graph.Disconnect(NodeId{"grade.primary"}, PortId{"image"}, NodeId{"drt"}, PortId{"image"});
  graph.AddNode(std::make_unique<MixerNodeModel>(
      NodeId{"mix"}, std::vector<PortId>{PortId{"a"}, PortId{"b"}}, std::nullopt));
  graph.Connect(NodeId{"develop"}, PortId{"image"}, NodeId{"mix"}, PortId{"a"});
  graph.Connect(NodeId{"grade.primary"}, PortId{"image"}, NodeId{"mix"}, PortId{"b"});
  graph.Connect(NodeId{"mix"}, PortId{"image"}, NodeId{"drt"}, PortId{"image"});
  return doc;
}

TEST(SceneMixer, MixerRootRequiresNewReaderThroughWorkspaceAndPackageReopen) {
  TimeProvider::Refresh();
  test::TestTempDirectory temp;
  const auto              meta     = temp / "project.json";
  const auto              db       = temp / "project.db";
  const auto              snapshot = temp / "snapshot.db";
  const auto              staged   = temp / "staged.json";
  const auto              doc      = ParallelDocument();
  {
    ProjectService project(db, meta, ProjectOpenMode::kCreateNew);
    project.SaveProject(meta);
    const auto storage = project.GetStorage();
    auto       serial  = CreateDefaultPipelineDocument();
    serial.PrimaryGrade()->SetDisplayName("alcedo.node.parallel_mixer");
    storage->OpenSession().CommitGraph().CreateRootPipelinePersisted(41, serial);
    EXPECT_EQ(ProjectVersion(meta), "0.17.0");
    storage->OpenSession().CommitGraph().CreateRootPipelinePersisted(42, doc);
    EXPECT_EQ(ProjectVersion(meta), "0.19.0");
  }
  {
    ProjectService project(db, meta, ProjectOpenMode::kLoadExisting);
    project.SaveProject(meta);
    EXPECT_EQ(ProjectVersion(meta), "0.19.0");
    project.GetStorage()->Maintenance().WriteSnapshot(snapshot);
    project.WritePackageMetadata(staged, snapshot);
    EXPECT_EQ(ProjectVersion(staged), "0.19.0");
  }
  const auto packed = temp / "project.alcd";
  QString    error;
  ASSERT_TRUE(project_pack::WritePackedProject(packed, staged, snapshot, &error))
      << error.toStdString();
  std::filesystem::path opened_db, opened_meta;
  ASSERT_TRUE(project_pack::UnpackProjectToWorkspace(
      packed, temp / "opened", QStringLiteral("Mixer"), &opened_db, &opened_meta, &error))
      << error.toStdString();
  EXPECT_EQ(ProjectVersion(opened_meta), "0.19.0");
  ProjectService      reopened(opened_db, opened_meta, ProjectOpenMode::kLoadExisting);
  PipelineMgmtService service(reopened.GetStorage(), AcceleratorBackendPreference::Vulkan);
  auto                lease = service.AcquireEditorLease(42);
  EXPECT_EQ(lease.document_->ToJson(), doc.ToJson());
  EXPECT_EQ(lease.graph_.GetRootId(), ComputeRootId(42, doc, std::nullopt));
  service.ReleaseEditorLease(42);
}

TEST(SceneMixer, JournalRequiresNewReaderBeforeFirstByteAndSurvivesRecovery) {
  TimeProvider::Refresh();
  test::TestTempDirectory temp;
  const auto              meta  = temp / "project.json";
  const auto              db    = temp / "project.db";
  const auto              wal   = temp / "editor-journal" / "image-42.mini-git.wal";
  const auto              batch = MixerInsertion();
  {
    ProjectService project(db, meta, ProjectOpenMode::kCreateNew);
    project.SaveProject(meta);
    const auto          storage = project.GetStorage();
    PipelineMgmtService service(storage, AcceleratorBackendPreference::Vulkan);
    auto                graph = std::make_shared<CommitGraph>(
        storage->OpenSession().CommitGraph().CreateRootPipelinePersisted(
            42, CreateDefaultPipelineDocument()));
    auto journal = std::make_shared<MiniGitJournal>(wal, [&](ProjectFeature feature) {
      service.RequireProjectFeature(feature);
      EXPECT_EQ(ProjectVersion(meta), "0.19.0");
      EXPECT_FALSE(std::filesystem::exists(wal));
    });
    MiniGitWorkingHistory history(graph, journal);
    ASSERT_EQ(ProjectVersion(meta), "0.17.0");
    const auto result = history.AppendEdit(batch);
    ASSERT_TRUE(result.committed) << result.error;
    EXPECT_EQ(ProjectVersion(meta), "0.19.0");
    EXPECT_GT(std::filesystem::file_size(wal), 0u);
  }
  ProjectService reopened(db, meta, ProjectOpenMode::kLoadExisting);
  const auto     storage = reopened.GetStorage();
  std::string    error;
  const auto     recovery = EditorMiniGitJournalRecovery(storage).Recover(42, wal, &error);
  ASSERT_TRUE(recovery.accepted) << error;
  EXPECT_FALSE(recovery.materialized);
  MiniGitJournal journal(wal);
  ASSERT_TRUE(journal.Load(&error)) << error;
  const auto records = journal.records();
  ASSERT_EQ(records.size(), 1u);
  ASSERT_TRUE(records.front().edit_commit);
  EXPECT_EQ(records.front().edit_commit->GetPayloadJSON(), batch.CanonicalJSON());
  EXPECT_EQ(storage->OpenSession().CommitGraph().CountCommits(), 0u);
}

TEST(SceneMixer, MissingMetadataStopsRootCommitAndJournalWithoutMovingHead) {
  TimeProvider::Refresh();
  test::TestTempDirectory temp;
  const auto              meta = temp / "project.json";
  const auto              wal  = temp / "image-42.mini-git.wal";
  ProjectService          project(temp / "project.db", meta, ProjectOpenMode::kCreateNew);
  project.SaveProject(meta);
  const auto storage = project.GetStorage();
  auto       graph   = std::make_shared<CommitGraph>(
      storage->OpenSession().CommitGraph().CreateRootPipelinePersisted(
          42, CreateDefaultPipelineDocument()));
  const auto batch    = MixerInsertion();
  const auto old_head = graph->GetActiveVersionRef().head_commit_hash;
  std::filesystem::rename(meta, temp / "old.json");
  auto journal = std::make_shared<MiniGitJournal>(
      wal, [&](ProjectFeature feature) { storage->RequireProjectFeature(feature); });
  MiniGitWorkingHistory history(graph, journal);
  const auto            failed = history.AppendEdit(batch);
  EXPECT_FALSE(failed.committed);
  EXPECT_NE(failed.error.find("metadata"), std::string::npos) << failed.error;
  EXPECT_FALSE(std::filesystem::exists(wal));
  EXPECT_TRUE(journal->records().empty());
  EXPECT_EQ(graph->GetActiveVersionRef().head_commit_hash, old_head);
  EXPECT_THROW(
      storage->OpenSession().CommitGraph().CreateRootPipelinePersisted(43, ParallelDocument()),
      std::runtime_error);
  EXPECT_FALSE(storage->OpenSession().CommitGraph().GetImageEditState(43));
  MiniGitWorkingHistory memory(graph, std::make_shared<MiniGitJournal>());
  ASSERT_TRUE(memory.AppendEdit(batch).committed);
  const auto capture = graph->CaptureMaterializationClearingSerializedPipelineState();
  EXPECT_THROW(storage->OpenSession().CommitGraph().Materialize(capture), std::runtime_error);
  EXPECT_EQ(storage->OpenSession().CommitGraph().CountCommits(), 0u);
  std::ofstream(meta) << "null";
  EXPECT_THROW(storage->OpenSession().CommitGraph().Materialize(capture), std::runtime_error);
  EXPECT_TRUE(nlohmann::json::parse(std::ifstream(meta)).is_null());
  EXPECT_EQ(storage->OpenSession().CommitGraph().CountCommits(), 0u);
  std::filesystem::remove(meta);
  std::filesystem::rename(temp / "old.json", meta);
  storage->OpenSession().CommitGraph().Materialize(capture);
  EXPECT_EQ(ProjectVersion(meta), "0.19.0");
  const auto reloaded = storage->OpenSession().CommitGraph().LoadGraph(42);
  ASSERT_TRUE(reloaded);
  EXPECT_EQ(reloaded->GetActiveVersionRef().head_commit_hash,
            graph->GetActiveVersionRef().head_commit_hash);
  EXPECT_EQ(storage->OpenSession().CommitGraph().CountCommits(), 1u);
}

}  // namespace
}  // namespace altraw
