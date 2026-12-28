//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "app/adjustment_transfer_package_builder.hpp"
#include "app/adjustment_transfer_service.hpp"
#include "app/document_transfer.hpp"
#include "app/document_transfer_planner.hpp"
#include "app/pipeline_history_applier.hpp"
#include "edit/graph/grade_owned_mask_support.hpp"
#include "edit/graph/pipeline_graph_commands.hpp"
#include "edit/history/commit_graph.hpp"
#include "edit/history/edit_commit.hpp"
#include "support/landscape_layers.hpp"
#include "support/mixer_edit_support.hpp"
#include "support/scene_join.hpp"

namespace altraw {

TEST(DocumentTransferTest, GraphCopyPreservesEveryReaderAndOrderedMixerInput) {
  auto doc = CreateDefaultPipelineDocument();
  test::AddLandscapeLayers(doc);
  doc.Graph().AddNode(CreateCleanColorGradeNode(NodeId{"unused"}));
  test::EditGroup(doc, {NodeId{"outer"}, SetLayerMode{LayerMode::SoftLight}});
  test::EditGroup(doc, {NodeId{"outer"},
                        ReorderMixerInputs{{PortId{"sky"}, PortId{"direct"}, PortId{"land"}}}});
  const auto before  = doc.Freeze();
  const auto support = AdjustmentTransferService::CopySupport(doc);
  EXPECT_FALSE(support.serial);
  ASSERT_TRUE(support.graph_error.empty()) << support.graph_error;
  const auto package = AdjustmentTransferService::CaptureGraph(doc);
  ASSERT_TRUE(package.scene_);
  const auto& scene = *package.scene_;
  EXPECT_EQ(scene.develop, NodeId{"develop"});
  EXPECT_EQ(scene.drt, NodeId{"drt"});
  EXPECT_EQ(scene.edges, before->Graph().Edges());
  EXPECT_EQ(scene.next_grade_number, before->NextColorGradeNameNumber());
  ASSERT_EQ(scene.order.size(), before->Graph().NodeCount());
  for (std::size_t i = 0; i < scene.order.size(); ++i)
    EXPECT_EQ(scene.order[i], before->Graph().Nodes()[i]->Id());
  ASSERT_EQ(scene.mixers.size(), 2u);
  EXPECT_EQ(scene.mixers[0]->Id(), NodeId{"inner"});
  EXPECT_FALSE(scene.mixers[0]->Mode());
  EXPECT_EQ(scene.mixers[1]->Id(), NodeId{"outer"});
  EXPECT_EQ(scene.mixers[1]->Mode(), LayerMode::SoftLight);
  const auto ports = scene.mixers[1]->InputPorts();
  ASSERT_EQ(ports.size(), 3u);
  EXPECT_EQ(ports[0].id, PortId{"sky"});
  EXPECT_EQ(ports[1].id, PortId{"direct"});
  EXPECT_EQ(ports[2].id, PortId{"land"});
  EXPECT_EQ(package.default_grade_id_, doc.DefaultGradeId());
  ASSERT_EQ(package.color_grades_.size(), 7u);
  EXPECT_EQ(package.color_grades_.back().source_node_id, NodeId{"unused"});
  EXPECT_EQ(before->ToJson(), doc.ToJson());
  EXPECT_EQ(before->Graph().Nodes(), doc.Graph().Nodes());
  EXPECT_THROW((void)ExportDocumentTransfer(package), std::runtime_error);
  EXPECT_EQ(AdjustmentTransferService::CaptureGraph(doc).fingerprint_, package.fingerprint_);
  test::EditGroup(doc, {NodeId{"outer"}, SetLayerMode{LayerMode::Screen}});
  const auto changed = AdjustmentTransferService::CaptureGraph(doc);
  EXPECT_NE(changed.fingerprint_, package.fingerprint_);
  EXPECT_EQ(scene.mixers[1]->Mode(), LayerMode::SoftLight);
  test::EditGroup(doc, {NodeId{"outer"},
                        ReorderMixerInputs{{PortId{"direct"}, PortId{"sky"}, PortId{"land"}}}});
  EXPECT_NE(AdjustmentTransferService::CaptureGraph(doc).fingerprint_, changed.fingerprint_);
  EXPECT_EQ(AdjustmentTransferService::PackageFingerprint(package), package.fingerprint_);
}

TEST(DocumentTransferTest, GraphCaptureRejectsUnknownJoinsAndIncompletePaths) {
  auto joined = test::JoinedDocument();
  EXPECT_FALSE(AdjustmentTransferService::CopySupport(joined).graph_error.empty());
  EXPECT_THROW((void)AdjustmentTransferService::CaptureGraph(joined), std::runtime_error);
  auto doc = CreateDefaultPipelineDocument();
  doc.Graph().AddNode(CreateCleanColorGradeNode(NodeId{"open"}));
  doc.Graph().Connect(NodeId{"develop"}, PortId{"image"}, NodeId{"open"}, PortId{"image"});
  EXPECT_FALSE(AdjustmentTransferService::CopySupport(doc).graph_error.empty());
  EXPECT_THROW((void)AdjustmentTransferService::CaptureGraph(doc), std::runtime_error);
}

TEST(DocumentTransferTest, GraphPasteRemapsNestedBindingsAndRestoresExactRootOnUndo) {
  auto source = CreateDefaultPipelineDocument();
  test::AddLandscapeLayers(source);
  source.Graph().AddNode(CreateCleanColorGradeNode(NodeId{"spare"}));
  source.SetNextColorGradeNameNumber(28);
  source.Geometry().SetRotationDegrees(11);
  test::EditGroup(source, {NodeId{"outer"}, SetLayerMode{LayerMode::SoftLight}});
  test::EditGroup(source, {NodeId{"outer"},
                           ReorderMixerInputs{{PortId{"sky"}, PortId{"direct"}, PortId{"land"}}}});
  const auto package = AdjustmentTransferService::CaptureGraph(source);
  auto       root    = CreateDefaultPipelineDocument();
  test::EditGroup(root, test::CreateGroup());
  const auto                     before = root.ToJson();
  CountingTransferIdentitySource ids;
  const auto plan = DocumentTransferPlanner::Plan(package, root, {.identity_source = &ids});
  ASSERT_EQ(root.ToJson(), before);
  ASSERT_TRUE(plan.package.scene_);
  EXPECT_EQ(plan.package.fingerprint_, DocumentTransferFingerprint(plan.package));
  EXPECT_EQ(plan.batch.operation_kind, PipelineEditOperationKind::Paste);
  const auto  batch = PipelineEditBatch::FromJSON(plan.batch.CanonicalJSON());
  std::string error;
  ASSERT_TRUE(ApplyPipelineEditBatch(root, batch, PipelineEditApplyDirection::Forward, &error))
      << error;
  const auto pasted = root.ToJson();
  EXPECT_EQ(root.Geometry().ToJson(), source.Geometry().ToJson());
  EXPECT_EQ(root.NextColorGradeNameNumber(), 28u);
  EXPECT_EQ(root.DefaultGradeId(), plan.package.default_grade_id_);
  EXPECT_NE(root.DefaultGradeId(), source.DefaultGradeId());
  std::map<NodeId, NodeId> mapped;
  const auto&              original = *package.scene_;
  const auto&              target   = *plan.package.scene_;
  ASSERT_EQ(original.order.size(), target.order.size());
  ASSERT_EQ(root.Graph().NodeCount(), original.order.size());
  EXPECT_EQ(AdjustmentTransferService::CaptureGraph(root).fingerprint_, plan.package.fingerprint_);
  for (std::size_t i = 0; i < target.order.size(); ++i)
    EXPECT_EQ(root.Graph().Nodes()[i]->Id(), target.order[i]);
  mapped.emplace(original.develop, target.develop);
  mapped.emplace(original.drt, target.drt);
  std::size_t index = 2;
  for (const auto& id : original.order) {
    if (id == original.develop || id == original.drt) continue;
    const auto& next = target.order.at(index++);
    ASSERT_TRUE(mapped.emplace(id, next).second);
    EXPECT_EQ(source.Graph().FindNode(next), nullptr);
    const auto* node = root.Graph().FindNode(next);
    ASSERT_NE(node, nullptr);
    EXPECT_EQ(node->DisplayName(), source.Graph().FindNode(id)->DisplayName());
  }
  EXPECT_TRUE(root.Graph().IsDetachedColorGrade(mapped.at(NodeId{"spare"})));
  EXPECT_EQ(root.DefaultGradeId(), mapped.at(source.DefaultGradeId()));
  for (const auto& mixer : original.mixers) {
    auto        expected = mixer->ToJson();
    const auto& id       = mapped.at(mixer->Id());
    expected["id"]       = id.Value();
    EXPECT_EQ(root.Graph().FindNode(id)->ToJson(), expected);
  }
  ASSERT_EQ(root.Graph().Edges().size(), original.edges.size());
  for (std::size_t i = 0; i < original.edges.size(); ++i) {
    auto expected      = original.edges[i];
    expected.from_node = mapped.at(expected.from_node);
    expected.to_node   = mapped.at(expected.to_node);
    EXPECT_EQ(root.Graph().Edges()[i], expected);
  }
  ASSERT_TRUE(ApplyPipelineEditBatch(root, batch, PipelineEditApplyDirection::Inverse, &error))
      << error;
  EXPECT_EQ(root.ToJson(), before);
  PipelineHistoryApplyContext fail;
  fail.after_topology_step = [](std::string_view step, std::size_t index) {
    if (step == "connect" && index == 3) throw std::runtime_error("interrupted connection");
  };
  EXPECT_FALSE(
      ApplyPipelineEditBatch(root, batch, PipelineEditApplyDirection::Forward, &error, fail));
  EXPECT_NE(error.find("interrupted connection"), std::string::npos) << error;
  EXPECT_EQ(root.ToJson(), before);
  ASSERT_TRUE(ApplyPipelineEditBatch(root, batch, PipelineEditApplyDirection::Forward, &error))
      << error;
  EXPECT_EQ(root.ToJson(), pasted);
  EXPECT_EQ(package.fingerprint_, AdjustmentTransferService::CaptureGraph(source).fingerprint_);
}

TEST(DocumentTransferTest, GraphPasteKeepsRepeatedAdjustmentsAndLocalMaskOperands) {
  auto source = CreateDefaultPipelineDocument();
  grade_mask_test::AddRadialMask(source, MaskId{"radial"});
  grade_mask_test::AddLinearGradientMask(source, MaskId{"gradient"});
  auto* grade = source.PrimaryGrade();
  grade->SetEnabled(false);
  grade->SetMix(0.42f);
  grade->SetMaskDeletionProtected(MaskId{"radial"}, true);
  grade->SetMaskExpression({{MaskOp::Leaf, MaskId{"gradient"}},
                            {MaskOp::Leaf, MaskId{"radial"}},
                            {MaskOp::Group},
                            {MaskOp::Subtract}});
  grade->InsertAdjustment(1, AdjustmentInstanceId{"extra"}, grade->AdjustmentAt(0).Clone());
  test::EditGroup(source, test::CreateGroup());
  const auto  package = AdjustmentTransferService::CaptureGraph(source);
  auto        root    = CreateDefaultPipelineDocument();
  const auto  plan    = DocumentTransferPlanner::Plan(package, root);
  std::string error;
  ASSERT_TRUE(ApplyPipelineEditBatch(root, plan.batch, PipelineEditApplyDirection::Forward, &error))
      << error;
  const auto* next = root.PrimaryGrade();
  ASSERT_NE(next, nullptr);
  const auto& original = *source.PrimaryGrade();
  EXPECT_FALSE(next->Enabled());
  EXPECT_FLOAT_EQ(next->Mix(), .42f);
  ASSERT_EQ(next->AdjustmentCount(), original.AdjustmentCount());
  EXPECT_NE(next->AdjustmentIdAt(0), next->AdjustmentIdAt(1));
  for (std::size_t i = 0; i < original.AdjustmentCount(); ++i) {
    EXPECT_NE(next->AdjustmentIdAt(i), original.AdjustmentIdAt(i));
    EXPECT_EQ(next->AdjustmentAt(i).Type(), original.AdjustmentAt(i).Type());
    EXPECT_EQ(next->AdjustmentAt(i).ToJson(), original.AdjustmentAt(i).ToJson());
  }
  ASSERT_EQ(next->MaskCount(), 2u);
  for (std::size_t i = 0; i < 2; ++i) {
    auto expected = original.MaskAt(i);
    EXPECT_NE(expected.id, next->MaskAt(i).id);
    expected.id = next->MaskAt(i).id;
    EXPECT_EQ(MaskModelToJson(next->MaskAt(i)), MaskModelToJson(expected));
  }
  auto expression    = original.Expression();
  expression[0].mask = next->MaskAt(1).id;
  expression[1].mask = next->MaskAt(0).id;
  EXPECT_EQ(next->Expression(), expression);
}

TEST(DocumentTransferTest, InvalidGraphOrIdCollisionCreatesNoVersionAndValidPasteRecovers) {
  auto source = CreateDefaultPipelineDocument();
  test::EditGroup(source, test::CreateGroup());
  source.SetDefaultGradeId(NodeId{});
  const auto package = AdjustmentTransferService::CaptureGraph(source);
  auto       graph   = CommitGraph::CreateEmpty(42);
  const auto version = graph.GetActiveVersionId();
  auto       root    = CreateDefaultPipelineDocument();
  const auto reject  = [&](const AdjustmentTransferPackage& invalid) {
    CountingTransferIdentitySource ids;
    const auto                     result = AdjustmentTransferService::PasteAsRootRelativeVersion(
        graph, root, invalid, "Invalid", {.identity_source = &ids});
    EXPECT_FALSE(result.pasted);
    EXPECT_FALSE(result.error.empty());
    EXPECT_EQ(graph.GetAllVersionRefs().size(), 1u);
    EXPECT_EQ(graph.GetActiveVersionId(), version);
    EXPECT_FALSE(graph.GetActiveVersionRef().head_commit_hash);
    EXPECT_EQ(graph.CommitCount(), 0u);
  };
  auto invalid = package;
  invalid.scene_->edges.pop_back();
  reject(invalid);
  invalid = package;
  invalid.scene_->order.pop_back();
  reject(invalid);
  invalid                               = package;
  invalid.scene_->edges.front().to_port = PortId{"missing"};
  reject(invalid);
  invalid = package;
  invalid.scene_->mixers.front().reset();
  reject(invalid);
  root.Graph().AddNode(CreateCleanColorGradeNode(NodeId{"grade.t2"}));
  reject(package);
  const auto result =
      AdjustmentTransferService::PasteAsRootRelativeVersion(graph, root, package, "Branches");
  ASSERT_TRUE(result.pasted) << result.error;
  EXPECT_EQ(graph.CommitCount(), 1u);
  EXPECT_EQ(graph.GetAllVersionRefs().size(), 2u);
  std::string error;
  const auto  replay = ReplayPipelineDocumentFromRoot(
      root, FirstParentCommitsForHead(graph, result.new_head), &error);
  ASSERT_TRUE(replay) << error;
  EXPECT_TRUE(replay->DefaultGradeId().Empty());
  EXPECT_TRUE(replay->Graph().ImageBackboneNodeIds().empty());
  EXPECT_EQ(replay->Graph().Edges().size(), source.Graph().Edges().size());
  EXPECT_FALSE(AdjustmentTransferService::PasteAsRootRelativeVersion(
                   graph, root, CaptureDocumentTransfer(root), "Serial")
                   .pasted);
  EXPECT_EQ(graph.GetActiveVersionId(), result.new_version_id);
  EXPECT_EQ(graph.GetAllVersionRefs().size(), 2u);
  EXPECT_TRUE(
      AdjustmentTransferService::PasteAsRootRelativeVersion(graph, root, package, "Again").pasted);
  EXPECT_EQ(graph.GetAllVersionRefs().size(), 3u);
}

TEST(DocumentTransferTest, SerialMixerTransferFailsBeforeAssetWrites) {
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
