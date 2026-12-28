//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "app/adjustment_transfer_package_builder.hpp"
#include "app/adjustment_transfer_service.hpp"
#include "app/document_transfer.hpp"
#include "app/document_transfer_planner.hpp"
#include "app/pipeline_history_applier.hpp"
#include "edit/graph/pipeline_graph_commands.hpp"
#include "edit/history/commit_graph.hpp"
#include "edit/history/edit_commit.hpp"
#include "support/mixer_edit_support.hpp"
#include "support/scene_join.hpp"

namespace altraw {

TEST(DocumentTransferTest, MixerTransferFailsBeforeAssetWrites) {
  const auto serial    = CreateDefaultPipelineDocument();
  const auto package   = CaptureDocumentTransfer(serial);
  const auto selection = SelectAllTransferableItems(serial);
  for (auto kind : {MixerKind::Layer, MixerKind::Parallel}) {
    auto       doc     = CreateDefaultPipelineDocument();
    auto       graph   = CommitGraph::CreateEmpty(42);
    const auto version = graph.GetActiveVersionId();
    const auto append  = [&](const MixerEdit& edit) {
      auto        batch = MakeMixerEdit(doc, edit);
      std::string error;
      ASSERT_TRUE(ApplyPipelineEditBatch(doc, batch, PipelineEditApplyDirection::Forward, &error))
          << error;
      auto commit = EditCommit::MakePipelineEdit(
          graph.GetRootId(), graph.GetActiveVersionRef().head_commit_hash, std::move(batch));
      ASSERT_TRUE(graph.InsertCommit(commit));
      graph.MoveWorkingHead(version, commit.GetCommitHash());
    };
    append(test::CreateGroup(kind));
    append({NodeId{"mix"},
            ConvertMixer{kind == MixerKind::Layer ? MixerKind::Parallel : MixerKind::Layer}});
    const auto before = doc.Freeze();
    const auto head   = graph.GetActiveVersionRef().head_commit_hash;
    EXPECT_THROW((void)CaptureDocumentTransfer(doc), std::runtime_error);
    EXPECT_THROW((void)AdjustmentTransferPackageBuilder::Build(doc, selection), std::runtime_error);
    EXPECT_THROW((void)SelectPresetItems(doc), std::runtime_error);
    CountingTransferIdentitySource ids;
    EXPECT_THROW((void)DocumentTransferPlanner::Plan(package, doc, {.identity_source = &ids}),
                 std::runtime_error);
    const auto rejected = AdjustmentTransferService::PasteAsRootRelativeVersion(
        graph, serial, package, "Paste", {.identity_source = &ids});
    EXPECT_FALSE(rejected.pasted);
    EXPECT_NE(rejected.error.find("serial path"), std::string::npos) << rejected.error;
    EXPECT_EQ(graph.GetActiveVersionId(), version);
    EXPECT_EQ(graph.GetActiveVersionRef().head_commit_hash, head);
    EXPECT_EQ(graph.GetAllVersionRefs().size(), 1u);
    EXPECT_EQ(graph.CommitCount(), 2u);
    EXPECT_EQ(doc.Graph().Nodes(), before->Graph().Nodes());
    EXPECT_EQ(doc.ToJson(), before->ToJson());
    CountingTransferIdentitySource unused;
    EXPECT_EQ(ids.NextNodeId(), unused.NextNodeId());
    EXPECT_EQ(ids.NextMaskId(), unused.NextMaskId());
    append({NodeId{"mix"}, RemoveMixer{}, {}, {test::ImageEdge("grade.primary", "drt")}});
    EXPECT_EQ(doc.ToJson(), serial.ToJson());
    const auto accepted =
        AdjustmentTransferService::PasteAsRootRelativeVersion(graph, serial, package, "Paste");
    EXPECT_TRUE(accepted.pasted) << accepted.error;
  }
}

TEST(DocumentTransferTest, IncompleteTransferLeavesDestinationUnchanged) {
  auto                           source      = CreateDefaultPipelineDocument();
  const auto                     package     = CaptureDocumentTransfer(source);
  auto                           destination = test::JoinedDocument();
  const auto                     frozen      = destination.Freeze();
  auto                           graph       = CommitGraph::CreateEmpty(42);
  const auto                     active      = graph.GetActiveVersionId();
  const auto                     versions    = graph.GetAllVersionRefs().size();
  CountingTransferIdentitySource ids;
  const auto                     result = AdjustmentTransferService::PasteAsRootRelativeVersion(
      graph, destination, package, "Invalid transfer", {.identity_source = &ids});
  EXPECT_FALSE(result.pasted);
  EXPECT_NE(result.error.find("serial path"), std::string::npos);
  EXPECT_EQ(graph.GetActiveVersionId(), active);
  EXPECT_EQ(graph.GetAllVersionRefs().size(), versions);
  EXPECT_EQ(graph.CommitCount(), 0u);
  EXPECT_EQ(destination.Graph().Nodes(), frozen->Graph().Nodes());
  EXPECT_EQ(destination.Graph().Edges(), frozen->Graph().Edges());
  EXPECT_EQ(destination.DefaultGradeId(), frozen->DefaultGradeId());
  EXPECT_EQ(destination.NextColorGradeNameNumber(), frozen->NextColorGradeNameNumber());
  CountingTransferIdentitySource unused;
  EXPECT_EQ(ids.NextNodeId(), unused.NextNodeId());

  const auto partial = SelectAllTransferableItems(source);
  EXPECT_THROW((void)AdjustmentTransferPackageBuilder::Build(destination, partial),
               std::runtime_error);
  EXPECT_THROW((void)CaptureDocumentTransfer(destination), std::runtime_error);
  source.Graph().AddNode(CreateCleanColorGradeNode(NodeId{"open"}));
  source.Graph().Connect(NodeId{"develop"}, PortId{"image"}, NodeId{"open"}, PortId{"image"});
  EXPECT_THROW((void)CaptureDocumentTransfer(source), std::runtime_error);
}

TEST(DocumentTransferTest, ReorderedEdgesPasteOnceInProducerOrderAndKeepTheDestinationEndpoints) {
  auto source = CreateDefaultPipelineDocument();
  ASSERT_TRUE(AddCleanColorGrade(source, NodeId{"grade.primary"}, NodeId{"first"}).empty());
  auto json = source.ToJson();
  std::swap(json["edges"][0], json["edges"][2]);
  auto package = CaptureDocumentTransfer(PipelineDocument::FromJson(json));
  ASSERT_EQ(package.color_grades_.size(), 2u);
  EXPECT_EQ(package.color_grades_[0].source_node_id, NodeId{"first"});
  auto target = CreateDefaultPipelineDocument();
  target.Graph().AddNode(CreateCleanColorGradeNode(NodeId{"local"}));
  CountingTransferIdentitySource ids;
  const auto paste = DocumentTransferPlanner::Plan(package, target, {.identity_source = &ids});
  CountingTransferIdentitySource expected;
  const auto                     first  = expected.NextNodeId();
  const auto                     second = expected.NextNodeId();
  EXPECT_EQ(ids.NextNodeId(), expected.NextNodeId());
  std::string error;
  ASSERT_TRUE(
      ApplyPipelineEditBatch(target, paste.batch, PipelineEditApplyDirection::Forward, &error))
      << error;
  EXPECT_EQ(target.DefaultGradeId(), second);
  EXPECT_TRUE(target.Graph().IsDetachedColorGrade(NodeId{"local"}));
  EXPECT_EQ(target.Graph().ImageBackboneNodeIds(),
            (std::vector<NodeId>{NodeId{"develop"}, first, second, NodeId{"drt"}}));
  for (const auto& edge : target.Graph().Edges()) {
    EXPECT_EQ(edge.from_port, PortId{"image"});
    EXPECT_EQ(edge.to_port, PortId{"image"});
  }
}

}  // namespace altraw
