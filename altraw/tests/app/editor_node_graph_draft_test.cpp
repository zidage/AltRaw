//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/editor_node_graph_draft.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <variant>
#include <vector>

#include "../support/mixer_edit_support.hpp"
#include "app/pipeline_document_history.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/graph_validation.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/pipeline_graph_commands.hpp"
#include "edit/history/pipeline_edit_batch.hpp"
#include "edit/mask/mask_model.hpp"

namespace {

using altraw::AddCleanColorGrade;
using altraw::ApplyNodeGraphTopologyChange;
using altraw::ClonePipelineDocument;
using altraw::ColorGradeNodeModel;
using altraw::CreateDefaultPipelineDocument;
using altraw::EditorNodeGraphDraft;
using altraw::MaskId;
using altraw::MaskModel;
using altraw::NodeGraphDraftIssue;
using altraw::NodeId;
using altraw::PipelineDocument;
using altraw::PipelineEditApplyDirection;
using altraw::PortId;
using altraw::RadialMaskSource;

auto MakeMask(const std::string& id, float center) -> MaskModel {
  MaskModel mask;
  mask.id           = MaskId{id};
  mask.display_name = "Mask";
  RadialMaskSource radial;
  radial.center_x = center;
  mask.source     = std::move(radial);
  return mask;
}

auto DocumentWithGrades(int grade_count, int masks_per_grade) -> PipelineDocument {
  auto document = CreateDefaultPipelineDocument();
  auto fill     = [&](ColorGradeNodeModel* grade, const std::string& prefix) {
    if (grade == nullptr) {
      return;
    }
    for (int mask = 0; mask < masks_per_grade; ++mask) {
      grade->AddMask(MakeMask(prefix + "." + std::to_string(mask), 0.1f * static_cast<float>(mask)),
                     static_cast<std::size_t>(mask));
    }
  };
  fill(document.PrimaryGrade(), "mask.primary");
  for (int extra = 0; extra < grade_count - 1; ++extra) {
    const auto id = NodeId{"grade.g" + std::to_string(extra)};
    EXPECT_TRUE(AddCleanColorGrade(document, NodeId{"drt"}, id).empty());
    fill(dynamic_cast<ColorGradeNodeModel*>(document.Graph().FindNode(id)),
         "mask.g" + std::to_string(extra));
  }
  return document;
}

void ExpectNoWholeDraftCopy(const EditorNodeGraphDraft& draft) {
  EXPECT_EQ(draft.work_stats().complete_state_copies, 0);
  EXPECT_EQ(draft.work_stats().complete_index_rebuilds, 0);
}

TEST(EditorNodeGraphDraft, ManualMixerWiringPreservesReadersAndRemovesOnlyTheDeletedInput) {
  for (const auto kind :
       {altraw::EditorNodeKind::ParallelMixer, altraw::EditorNodeKind::LayerMixer}) {
    auto         doc = CreateDefaultPipelineDocument();
    const NodeId develop{"develop"}, primary{"grade.primary"}, a{"a"}, b{"b"}, mix{"mix"},
        drt{"drt"};
    auto draft = EditorNodeGraphDraft::FromDocument(doc);
    ASSERT_TRUE(draft.AddColorGrade(a).succeeded);
    ASSERT_TRUE(draft.AddColorGrade(b).succeeded);
    ASSERT_TRUE(draft.AddMixer(mix, kind).succeeded);
    EXPECT_EQ(draft.Edges().size(), 2u);
    EXPECT_FALSE(draft.SubmissionValid());
    ASSERT_TRUE(draft.Wire(develop, a, {}).removed_edges.empty());
    ASSERT_TRUE(draft.Wire(develop, b, {}).removed_edges.empty());
    for (const auto& id : {primary, a, b}) ASSERT_TRUE(draft.Wire(id, mix, {}).succeeded);
    EXPECT_FALSE(draft.Wire(a, mix, {}).succeeded);
    EXPECT_FALSE(draft.Wire(mix, a, {}).succeeded);
    ASSERT_TRUE(draft.Wire(mix, drt, {}).submission_valid);
    ASSERT_TRUE(
        ApplyNodeGraphTopologyChange(doc, draft.MakeChange(), PipelineEditApplyDirection::Forward)
            .empty());
    const auto before = doc.ToJson();
    const auto ports  = altraw::test::MixerPorts(doc);
    ASSERT_EQ(ports.size(), 3u);
    for (const auto& id : {a, b}) {
      auto edit = EditorNodeGraphDraft::FromDocument(doc);
      ASSERT_TRUE(edit.RemoveColorGrade(doc, id).submission_valid);
      ASSERT_TRUE(edit.MatchesBase(doc));
      const auto change = edit.MakeChange();
      const auto encoded =
          altraw::PipelineEditBatch::Make(altraw::PipelineEditOperationKind::EditNodeGraph,
                                          {change}, "history.operation.edit_node_graph")
              .CanonicalJSON();
      const auto decoded = altraw::PipelineEditBatch::FromJSON(encoded);
      ASSERT_EQ(std::get<altraw::NodeGraphTopologyChange>(decoded.changes.front()), change);
      ASSERT_TRUE(
          ApplyNodeGraphTopologyChange(doc, change, PipelineEditApplyDirection::Forward).empty());
      EXPECT_EQ(altraw::test::MixerPorts(doc),
                (std::vector<PortId>{ports[0], ports[id == a ? 2 : 1]}));
      ASSERT_TRUE(
          ApplyNodeGraphTopologyChange(doc, change, PipelineEditApplyDirection::Inverse).empty());
      EXPECT_EQ(doc.ToJson(), before);
      edit.RestoreLastMutation();
      EXPECT_TRUE(edit.DeltaEmpty());
      EXPECT_EQ(edit.FindNode(mix)->mixer_inputs, ports);
    }
  }
}

TEST(EditorNodeGraphDraft, ReturningAWireToItsOriginalTargetKeepsTheDraftLayerMode) {
  auto doc = CreateDefaultPipelineDocument();
  altraw::test::EditGroup(doc, altraw::test::CreateGroup(altraw::MixerKind::Layer));
  auto         draft = EditorNodeGraphDraft::FromDocument(doc);
  const NodeId mix{"mix"}, drt{"drt"};
  const auto   ports = draft.FindNode(mix)->mixer_inputs;
  ASSERT_TRUE(draft.Disconnect({mix, PortId{"image"}, drt, PortId{"image"}}).succeeded);
  ASSERT_TRUE(
      draft.EditMixer(mix, altraw::EditorNodeKind::LayerMixer, altraw::LayerMode::Color, ports)
          .succeeded);
  ASSERT_TRUE(draft.Wire(mix, drt, {}).submission_valid);
  EXPECT_FALSE(draft.DeltaEmpty());
  const auto change = draft.MakeChange();
  EXPECT_TRUE(change.connected_edges.empty());
  EXPECT_TRUE(change.disconnected_edges.empty());
  ASSERT_TRUE(
      ApplyNodeGraphTopologyChange(doc, change, PipelineEditApplyDirection::Forward).empty());
  EXPECT_EQ(doc.Graph().FindNode(mix)->ToJson()["mode"], "color");
}

TEST(EditorNodeGraphDraft, MovingAWireToANestedMixerPreservesBothGroupsAndUndo) {
  auto doc = CreateDefaultPipelineDocument();
  altraw::test::EditGroup(doc, altraw::test::CreateGroup());
  const NodeId mix{"mix"}, outer{"outer"}, develop{"develop"}, drt{"drt"}, a{"branch"};
  auto         draft = EditorNodeGraphDraft::FromDocument(doc);
  ASSERT_TRUE(draft.AddMixer(outer, altraw::EditorNodeKind::LayerMixer).succeeded);
  ASSERT_TRUE(draft.AddColorGrade(a).succeeded);
  const altraw::EditorNodeEdgeProjection old{mix, PortId{"image"}, drt, PortId{"image"}};
  ASSERT_TRUE(draft.Wire(mix, outer, {}, old).succeeded);
  EXPECT_FALSE(draft.Disconnect(old).succeeded);
  ASSERT_TRUE(draft.Wire(develop, a, {}).succeeded);
  ASSERT_TRUE(draft.Wire(a, outer, {}).succeeded);
  ASSERT_TRUE(draft.Wire(outer, drt, {}).submission_valid);
  const auto before = doc.ToJson();
  const auto change = draft.MakeChange();
  ASSERT_TRUE(
      ApplyNodeGraphTopologyChange(doc, change, PipelineEditApplyDirection::Forward).empty());
  EXPECT_EQ(doc.Graph().FindNode(outer)->InputPorts().size(), 2u);
  EXPECT_EQ(doc.Graph().FindNode(mix)->InputPorts().size(), 2u);
  ASSERT_TRUE(
      ApplyNodeGraphTopologyChange(doc, change, PipelineEditApplyDirection::Inverse).empty());
  EXPECT_EQ(doc.ToJson(), before);
}

TEST(EditorNodeGraphDraft, SingleInputRemainsEditableUntilAnotherBranchConnects) {
  auto doc = CreateDefaultPipelineDocument();
  altraw::test::EditGroup(doc, altraw::test::CreateGroup());
  const NodeId                           mix{"mix"}, develop{"develop"};
  auto                                   draft = EditorNodeGraphDraft::FromDocument(doc);
  const auto                             ports = draft.FindNode(mix)->mixer_inputs;
  const altraw::EditorNodeEdgeProjection edge{develop, PortId{"image"}, mix, ports.back()};
  ASSERT_TRUE(draft.Disconnect(edge).succeeded);
  EXPECT_FALSE(draft.SubmissionValid());
  EXPECT_FALSE(draft.Disconnect(edge).succeeded);
  ASSERT_EQ(draft.FindNode(mix)->mixer_inputs.size(), 1u);
  ASSERT_TRUE(draft.Wire(develop, mix, {}).submission_valid);
  EXPECT_EQ(draft.FindNode(mix)->mixer_inputs.front(), ports.front());
  ASSERT_TRUE(
      ApplyNodeGraphTopologyChange(doc, draft.MakeChange(), PipelineEditApplyDirection::Forward)
          .empty());
}

TEST(EditorNodeGraphDraft, ReconnectKeepsTheOtherReaders) {
  auto doc = CreateDefaultPipelineDocument();
  altraw::test::EditGroup(doc, altraw::test::CreateGroup());
  const NodeId develop{"develop"}, primary{"grade.primary"}, mix{"mix"}, tip{"tip"};
  const auto   ports  = altraw::test::MixerPorts(doc);
  const auto   before = doc.ToJson();
  auto         draft  = EditorNodeGraphDraft::FromDocument(doc);
  ASSERT_TRUE(draft.SubmissionValid());
  EXPECT_TRUE(draft.UnfinishedNodeIds().empty());
  draft.ResetWorkStats();
  ASSERT_TRUE(draft.AddColorGrade(tip).succeeded);
  const auto start = draft.Connect(develop, tip);
  ASSERT_TRUE(start.succeeded);
  EXPECT_TRUE(start.removed_edges.empty());
  EXPECT_FALSE(start.submission_valid);
  EXPECT_EQ(draft.UnfinishedNodeIds(), std::vector<NodeId>{tip});
  const auto prior   = draft.Edges();
  const auto connect = draft.Connect(tip, mix, ports[1]);
  ASSERT_TRUE(connect.succeeded) << connect.error;
  ASSERT_TRUE(connect.submission_valid);
  ASSERT_EQ(connect.removed_edges.size(), 1u);
  EXPECT_EQ(connect.removed_edges[0].source_node_id, develop);
  EXPECT_EQ(connect.removed_edges[0].destination_port_id, ports[1]);
  EXPECT_TRUE(draft.Connect(tip, mix, ports[1]).no_op);
  const auto edges = draft.Edges();
  EXPECT_FALSE(draft.Connect(primary, mix, ports[1]).succeeded);
  EXPECT_FALSE(draft.Connect(primary, mix, PortId{"obsolete"}).succeeded);
  EXPECT_FALSE(draft.Connect(primary, mix).succeeded);
  EXPECT_EQ(draft.Connect(mix, primary).issue, NodeGraphDraftIssue::Cycle);
  EXPECT_EQ(draft.Edges(), edges);
  EXPECT_TRUE(draft.SubmissionValid());
  const auto change = draft.MakeChange();
  ASSERT_EQ(change.disconnected_edges.size(), 1u);
  EXPECT_EQ(change.disconnected_edges.front().edge.to_port, ports[1]);
  ASSERT_TRUE(
      ApplyNodeGraphTopologyChange(doc, change, PipelineEditApplyDirection::Forward).empty());
  EXPECT_EQ(altraw::EditorNodeGraphProjection::Build(doc, 1).edges, edges);
  ASSERT_TRUE(
      ApplyNodeGraphTopologyChange(doc, change, PipelineEditApplyDirection::Inverse).empty());
  EXPECT_EQ(doc.ToJson(), before);
  draft.RestoreLastMutation();
  EXPECT_EQ(draft.Edges(), prior);
  EXPECT_FALSE(draft.SubmissionValid());
  EXPECT_TRUE(draft.MakeChange().disconnected_edges.empty());
  ASSERT_TRUE(draft.RemoveColorGrade(doc, tip).delta_empty);
  EXPECT_TRUE(draft.SubmissionValid());
  ExpectNoWholeDraftCopy(draft);
}

TEST(EditorNodeGraphDraft, RebindingOnePortPreservesTheProducersSerialReaderAndOriginalIndices) {
  auto         doc = CreateDefaultPipelineDocument();
  const NodeId develop{"develop"}, primary{"grade.primary"}, tip{"tip"}, mix{"mix"}, drt{"drt"};
  ASSERT_TRUE(AddCleanColorGrade(doc, drt, tip).empty());
  altraw::test::EditGroup(doc, {mix,
                                altraw::CreateMixer{altraw::MixerKind::Parallel, {tip, develop}},
                                {altraw::test::ImageEdge("tip", "drt")},
                                {altraw::test::ImageEdge("mix", "drt")}});
  const auto ports    = altraw::test::MixerPorts(doc);
  auto       draft    = EditorNodeGraphDraft::FromDocument(doc);
  const auto original = draft.Edges();
  const auto change   = draft.Connect(primary, mix, ports[1]);
  ASSERT_TRUE(change.submission_valid);
  ASSERT_EQ(change.removed_edges.size(), 1u);
  EXPECT_EQ(change.removed_edges[0].source_node_id, develop);
  EXPECT_EQ(change.removed_edges[0].destination_port_id, ports[1]);
  EXPECT_EQ(draft.Edges().size(), original.size());
  ASSERT_TRUE(draft.Connect(develop, mix, ports[1]).delta_empty);
  EXPECT_EQ(draft.Edges(), original);
  ASSERT_TRUE(draft.Connect(primary, mix, ports[1]).submission_valid);
  const auto serial = draft.Connect(develop, tip, PortId{"image"});
  ASSERT_TRUE(serial.submission_valid);
  EXPECT_EQ(serial.removed_edges.size(), 1u);
  ASSERT_TRUE(draft.Connect(primary, tip, PortId{"image"}).submission_valid);
  const auto delta = draft.MakeChange();
  ASSERT_EQ(delta.connected_edges.size(), 1u);
  ASSERT_TRUE(
      ApplyNodeGraphTopologyChange(doc, delta, PipelineEditApplyDirection::Forward).empty());
  EXPECT_EQ(draft.Edges(), altraw::EditorNodeGraphProjection::Build(doc, 1).edges);
}

TEST(EditorNodeGraphDraft, RemovingASplitRestoresEveryReaderAndBlockedInput) {
  auto         doc = CreateDefaultPipelineDocument();
  const NodeId primary{"grade.primary"}, tip{"tip"}, mix{"mix"}, drt{"drt"};
  doc.PrimaryGrade()->SetDeletionProtected(false);
  ASSERT_TRUE(AddCleanColorGrade(doc, drt, tip).empty());
  altraw::test::EditGroup(doc, {mix,
                                altraw::CreateMixer{altraw::MixerKind::Layer, {tip, primary}},
                                {altraw::test::ImageEdge("tip", "drt")},
                                {altraw::test::ImageEdge("mix", "drt")}});
  auto       draft    = EditorNodeGraphDraft::FromDocument(doc);
  const auto original = draft.CurrentSnapshot();
  const auto removal  = draft.RemoveColorGrade(doc, primary);
  ASSERT_TRUE(removal.succeeded);
  EXPECT_EQ(removal.removed_edges.size(), 3u);
  EXPECT_FALSE(removal.submission_valid);
  EXPECT_EQ(draft.UnfinishedNodeIds(), (std::vector<NodeId>{drt, tip, mix}));
  draft.RestoreLastMutation();
  EXPECT_EQ(draft.CurrentSnapshot(), original);
  EXPECT_TRUE(draft.DeltaEmpty());
  EXPECT_TRUE(draft.SubmissionValid());
  EXPECT_TRUE(draft.UnfinishedNodeIds().empty());
  const auto ports = altraw::test::MixerPorts(doc);
  altraw::test::EditGroup(doc, {mix, altraw::SetLayerMode{altraw::LayerMode::Screen}});
  EXPECT_TRUE(draft.MatchesBase(doc));
  altraw::test::EditGroup(doc, {mix, altraw::ReorderMixerInputs{{ports[1], ports[0]}}});
  EXPECT_FALSE(draft.MatchesBase(doc));
}

TEST(EditorNodeGraphDraft, OverlappingBranchesRejectOnlyTheLastChange) {
  auto doc = CreateDefaultPipelineDocument();
  altraw::test::EditGroup(doc, altraw::test::CreateGroup());
  const NodeId primary{"grade.primary"}, mix{"mix"}, outer{"outer"}, develop{"develop"};
  altraw::test::EditGroup(doc, {outer,
                                altraw::CreateMixer{altraw::MixerKind::Parallel, {mix, develop}},
                                {altraw::test::ImageEdge("mix", "drt")},
                                {altraw::test::ImageEdge("outer", "drt")}});
  auto draft = EditorNodeGraphDraft::FromDocument(doc);
  ASSERT_TRUE(draft.AddColorGrade(NodeId{"local"}).succeeded);
  const auto prior = draft.CurrentSnapshot();
  const auto bad   = draft.Connect(primary, outer, doc.Graph().FindNode(outer)->InputPorts()[1].id);
  EXPECT_FALSE(bad.succeeded);
  EXPECT_NE(bad.error.find("shares grade.primary"), std::string::npos);
  EXPECT_EQ(draft.CurrentSnapshot(), prior);
  EXPECT_TRUE(draft.SubmissionValid());
  draft.RestoreLastMutation();
  EXPECT_TRUE(draft.DeltaEmpty());
  EXPECT_EQ(draft.Nodes().size(), doc.Graph().NodeCount());
}

TEST(EditorNodeGraphDraft, FirstConstructionCopiesTheCompleteProjectionOnce) {
  const auto document = CreateDefaultPipelineDocument();
  auto       draft    = EditorNodeGraphDraft::FromDocument(document);
  EXPECT_TRUE(draft.MatchesBase(document));
  EXPECT_EQ(draft.Nodes().size(), 3u);
  EXPECT_EQ(draft.Edges().size(), 2u);
  EXPECT_TRUE(draft.DeltaEmpty());
  EXPECT_TRUE(draft.SubmissionValid());
}

TEST(EditorNodeGraphDraft, AddInsertsOneDisconnectedGradeWithoutConsumingTheProductCounter) {
  auto document = CreateDefaultPipelineDocument();
  auto draft    = EditorNodeGraphDraft::FromDocument(document);
  const auto* ptr = &draft;
  auto        add = draft.AddColorGrade(NodeId{"grade.extra"});
  ASSERT_TRUE(add.succeeded);
  // A Color Grade without any edge is detached, which is a valid document state.
  EXPECT_TRUE(add.submission_valid);
  EXPECT_FALSE(add.delta_empty);
  EXPECT_EQ(&draft, ptr);
  EXPECT_EQ(draft.Nodes().size(), 4u);
  EXPECT_EQ(draft.Edges().size(), 2u);
  EXPECT_EQ(draft.FindNode(NodeId{"grade.extra"})->display_name, "Color Grade 2");
  EXPECT_EQ(document.NextColorGradeNameNumber(), 2u);
  EXPECT_TRUE(draft.MatchesBase(document));
}

TEST(EditorNodeGraphDraft, ExclusivePortConnectReplacesOnlyTheRequestedPorts) {
  auto document = CreateDefaultPipelineDocument();
  auto draft    = EditorNodeGraphDraft::FromDocument(document);
  ASSERT_TRUE(draft.AddColorGrade(NodeId{"grade.d"}).succeeded);

  auto first = draft.Connect(NodeId{"develop"}, NodeId{"grade.d"});
  ASSERT_TRUE(first.succeeded);
  EXPECT_EQ(first.removed_edges.size(), 1u);
  EXPECT_EQ(first.inserted_edges.size(), 1u);
  EXPECT_FALSE(first.submission_valid);
  EXPECT_EQ(draft.Edges().size(), 2u);
  EXPECT_EQ(draft.Edges()[0].source_node_id, NodeId{"grade.primary"});
  EXPECT_EQ(draft.Edges()[0].destination_node_id, NodeId{"drt"});
  EXPECT_EQ(draft.Edges()[1].source_node_id, NodeId{"develop"});
  EXPECT_EQ(draft.Edges()[1].destination_node_id, NodeId{"grade.d"});

  auto second = draft.Connect(NodeId{"grade.d"}, NodeId{"drt"});
  ASSERT_TRUE(second.succeeded);
  // grade.primary lost both edges: it is detached and the draft is complete.
  EXPECT_TRUE(second.submission_valid);
  EXPECT_TRUE(draft.UnfinishedNodeIds().empty());
  bool primary_on_path = false;
  for (const auto& edge : draft.Edges()) {
    if (edge.source_node_id == NodeId{"grade.primary"} ||
        edge.destination_node_id == NodeId{"grade.primary"}) {
      primary_on_path = true;
    }
  }
  EXPECT_FALSE(primary_on_path);
}

TEST(EditorNodeGraphDraft, ReconnectingTheDetachedGradeMakesTheDraftSubmittable) {
  auto document = CreateDefaultPipelineDocument();
  auto draft    = EditorNodeGraphDraft::FromDocument(document);
  ASSERT_TRUE(draft.AddColorGrade(NodeId{"grade.d"}).succeeded);
  ASSERT_TRUE(draft.Connect(NodeId{"develop"}, NodeId{"grade.d"}).succeeded);
  ASSERT_TRUE(draft.Connect(NodeId{"grade.d"}, NodeId{"drt"}).succeeded);
  // grade.primary is detached here, which is complete.
  ASSERT_TRUE(draft.SubmissionValid());

  auto reconnect = draft.Connect(NodeId{"grade.d"}, NodeId{"grade.primary"});
  ASSERT_TRUE(reconnect.succeeded);
  // grade.primary now has only its incoming edge: half connected.
  EXPECT_FALSE(reconnect.submission_valid);
  auto finish = draft.Connect(NodeId{"grade.primary"}, NodeId{"drt"});
  ASSERT_TRUE(finish.succeeded);
  EXPECT_TRUE(finish.submission_valid);
  EXPECT_FALSE(finish.delta_empty);
  const auto change = draft.MakeChange();
  EXPECT_EQ(change.inserted_nodes.size(), 1u);
  EXPECT_TRUE(change.removed_nodes.empty());
}

TEST(EditorNodeGraphDraft, DeletingTheBypassedDetachedGradeKeepsThePathValid) {
  auto document = CreateDefaultPipelineDocument();
  document.PrimaryGrade()->SetDeletionProtected(false);
  auto draft    = EditorNodeGraphDraft::FromDocument(document);
  ASSERT_TRUE(draft.AddColorGrade(NodeId{"grade.d"}).succeeded);
  ASSERT_TRUE(draft.Connect(NodeId{"develop"}, NodeId{"grade.d"}).succeeded);
  ASSERT_TRUE(draft.Connect(NodeId{"grade.d"}, NodeId{"drt"}).succeeded);
  // grade.primary is bypassed and detached, which is complete.
  ASSERT_TRUE(draft.SubmissionValid());
  auto remove = draft.RemoveColorGrade(document, NodeId{"grade.primary"});
  ASSERT_TRUE(remove.succeeded);
  EXPECT_TRUE(remove.submission_valid);
  EXPECT_EQ(draft.FindNode(NodeId{"grade.primary"}), nullptr);
}

TEST(EditorNodeGraphDraft, ReturningToTheBaseEmptiesTheDelta) {
  auto document = CreateDefaultPipelineDocument();
  auto draft    = EditorNodeGraphDraft::FromDocument(document);
  ASSERT_TRUE(draft.AddColorGrade(NodeId{"grade.d"}).succeeded);
  auto remove = draft.RemoveColorGrade(document, NodeId{"grade.d"});
  ASSERT_TRUE(remove.succeeded);
  EXPECT_TRUE(remove.delta_empty);
  EXPECT_TRUE(draft.DeltaEmpty());
  EXPECT_TRUE(draft.SubmissionValid());
  EXPECT_EQ(draft.NextColorGradeNameNumber(), 2u);
}

TEST(EditorNodeGraphDraft, UnsupportedConnectLeavesValuesIndexesAndDeltaUnchanged) {
  auto document = CreateDefaultPipelineDocument();
  auto draft    = EditorNodeGraphDraft::FromDocument(document);
  ASSERT_TRUE(draft.AddColorGrade(NodeId{"grade.d"}).succeeded);
  const auto before_nodes = draft.Nodes();
  const auto before_edges = draft.Edges();
  const auto before_delta = draft.DeltaEmpty();

  auto self = draft.Connect(NodeId{"grade.d"}, NodeId{"grade.d"});
  EXPECT_FALSE(self.succeeded);
  EXPECT_EQ(self.issue, NodeGraphDraftIssue::SelfConnection);
  EXPECT_EQ(self.error, "A node cannot connect to itself");

  auto into_develop = draft.Connect(NodeId{"grade.d"}, NodeId{"develop"});
  EXPECT_FALSE(into_develop.succeeded);
  EXPECT_EQ(into_develop.issue, NodeGraphDraftIssue::DevelopHasNoIncomingPort);
  EXPECT_EQ(into_develop.error, "Develop has no incoming image port");

  auto from_drt = draft.Connect(NodeId{"drt"}, NodeId{"grade.d"});
  EXPECT_FALSE(from_drt.succeeded);
  EXPECT_EQ(from_drt.issue, NodeGraphDraftIssue::DrtHasNoOutgoingPort);
  EXPECT_EQ(from_drt.error, "DRT/Post has no outgoing image port");

  EXPECT_EQ(draft.Nodes().size(), before_nodes.size());
  EXPECT_EQ(draft.Edges().size(), before_edges.size());
  EXPECT_EQ(draft.DeltaEmpty(), before_delta);
}

TEST(EditorNodeGraphDraft, RestoreLastMutationReversesAnAdmittedConnect) {
  auto document = CreateDefaultPipelineDocument();
  auto draft    = EditorNodeGraphDraft::FromDocument(document);
  ASSERT_TRUE(draft.AddColorGrade(NodeId{"grade.d"}).succeeded);
  ASSERT_TRUE(draft.Connect(NodeId{"develop"}, NodeId{"grade.d"}).succeeded);
  EXPECT_TRUE(draft.HasLastMutation());
  draft.RestoreLastMutation();
  EXPECT_EQ(draft.Edges().size(), 2u);
  EXPECT_EQ(draft.Edges()[0].source_node_id, NodeId{"develop"});
  EXPECT_EQ(draft.Edges()[0].destination_node_id, NodeId{"grade.primary"});
}

TEST(EditorNodeGraphDraft, AddDeleteConnectReversalRestoresExactCounterOrderAndJson) {
  auto  document = CreateDefaultPipelineDocument();
  auto* grade    = document.PrimaryGrade();
  ASSERT_NE(grade, nullptr);
  grade->SetDeletionProtected(false);
  grade->AddMask(MakeMask("mask.keep", 0.4f), 0);
  auto       draft       = EditorNodeGraphDraft::FromDocument(document);
  const auto json_before = *draft.NodeJson(NodeId{"grade.primary"});
  const auto nodes_before = draft.Nodes();
  const auto edges_before = draft.Edges();
  const auto counter      = draft.NextColorGradeNameNumber();
  draft.ResetWorkStats();

  ASSERT_TRUE(draft.AddColorGrade(NodeId{"grade.d"}).succeeded);
  ExpectNoWholeDraftCopy(draft);
  draft.RestoreLastMutation();
  EXPECT_EQ(draft.FindNode(NodeId{"grade.d"}), nullptr);
  EXPECT_EQ(draft.NextColorGradeNameNumber(), counter);
  EXPECT_EQ(draft.Nodes(), nodes_before);
  EXPECT_EQ(draft.Edges(), edges_before);

  ASSERT_TRUE(draft.AddColorGrade(NodeId{"grade.d"}).succeeded);
  ASSERT_TRUE(draft.Connect(NodeId{"develop"}, NodeId{"grade.d"}).succeeded);
  draft.RestoreLastMutation();
  EXPECT_EQ(draft.Edges()[0].source_node_id, NodeId{"develop"});
  EXPECT_EQ(draft.Edges()[0].destination_node_id, NodeId{"grade.primary"});
  EXPECT_NE(draft.FindNode(NodeId{"grade.d"}), nullptr);

  ASSERT_TRUE(draft.Connect(NodeId{"develop"}, NodeId{"grade.d"}).succeeded);
  ASSERT_TRUE(draft.RemoveColorGrade(document, NodeId{"grade.primary"}).succeeded);
  EXPECT_EQ(draft.FindNode(NodeId{"grade.primary"}), nullptr);
  draft.RestoreLastMutation();
  EXPECT_NE(draft.FindNode(NodeId{"grade.primary"}), nullptr);
  EXPECT_EQ(*draft.NodeJson(NodeId{"grade.primary"}), json_before);
  EXPECT_EQ(draft.FindNode(NodeId{"grade.d"})->display_name, "Color Grade 2");
  ExpectNoWholeDraftCopy(draft);
}

TEST(EditorNodeGraphDraft, NetCancellationRestoresBaseWithoutWholeDraftCopy) {
  auto document = CreateDefaultPipelineDocument();
  auto draft    = EditorNodeGraphDraft::FromDocument(document);
  draft.ResetWorkStats();
  ASSERT_TRUE(draft.AddColorGrade(NodeId{"grade.d"}).succeeded);
  auto remove = draft.RemoveColorGrade(document, NodeId{"grade.d"});
  ASSERT_TRUE(remove.succeeded);
  EXPECT_TRUE(remove.delta_empty);
  EXPECT_TRUE(draft.DeltaEmpty());
  EXPECT_TRUE(draft.SubmissionValid());
  EXPECT_EQ(draft.Nodes().size(), 3u);
  ExpectNoWholeDraftCopy(draft);
}

TEST(EditorNodeGraphDraft, MultipleDetachedGradesKeepIndependentNodesAndEdges) {
  auto document = CreateDefaultPipelineDocument();
  auto draft    = EditorNodeGraphDraft::FromDocument(document);
  draft.ResetWorkStats();
  ASSERT_TRUE(draft.AddColorGrade(NodeId{"grade.a"}).succeeded);
  ASSERT_TRUE(draft.AddColorGrade(NodeId{"grade.b"}).succeeded);
  EXPECT_EQ(draft.Nodes().size(), 5u);
  EXPECT_EQ(draft.Edges().size(), 2u);
  EXPECT_NE(draft.FindNode(NodeId{"grade.a"}), nullptr);
  EXPECT_NE(draft.FindNode(NodeId{"grade.b"}), nullptr);
  EXPECT_EQ(draft.FindNode(NodeId{"grade.a"})->display_name, "Color Grade 2");
  EXPECT_EQ(draft.FindNode(NodeId{"grade.b"})->display_name, "Color Grade 3");
  draft.RestoreLastMutation();
  EXPECT_EQ(draft.FindNode(NodeId{"grade.b"}), nullptr);
  EXPECT_NE(draft.FindNode(NodeId{"grade.a"}), nullptr);
  EXPECT_EQ(draft.Edges().size(), 2u);
  ExpectNoWholeDraftCopy(draft);
}

TEST(EditorNodeGraphDraft, RejectedConnectRetainsCachedSubmissionValidity) {
  auto document = CreateDefaultPipelineDocument();
  auto draft    = EditorNodeGraphDraft::FromDocument(document);
  draft.ResetWorkStats();
  ASSERT_TRUE(draft.AddColorGrade(NodeId{"grade.d"}).succeeded);
  // grade.primary keeps only its outgoing edge: half connected.
  ASSERT_TRUE(draft.Connect(NodeId{"develop"}, NodeId{"grade.d"}).succeeded);
  EXPECT_FALSE(draft.SubmissionValid());
  const auto traversals = draft.work_stats().validity_traversals;
  EXPECT_GE(traversals, 1);
  auto self = draft.Connect(NodeId{"grade.d"}, NodeId{"grade.d"});
  EXPECT_FALSE(self.succeeded);
  EXPECT_EQ(draft.work_stats().validity_traversals, traversals);
  EXPECT_FALSE(draft.SubmissionValid());
}

TEST(EditorNodeGraphDraft, SerializedDraftChangeMatchesInPlaceForwardAndInverse) {
  auto document = CreateDefaultPipelineDocument();
  auto draft    = EditorNodeGraphDraft::FromDocument(document);
  ASSERT_TRUE(draft.AddColorGrade(NodeId{"grade.d"}).succeeded);
  ASSERT_TRUE(draft.Connect(NodeId{"develop"}, NodeId{"grade.d"}).succeeded);
  ASSERT_TRUE(draft.Connect(NodeId{"grade.d"}, NodeId{"grade.primary"}).succeeded);
  ASSERT_TRUE(draft.Connect(NodeId{"grade.primary"}, NodeId{"drt"}).succeeded);
  ASSERT_TRUE(draft.SubmissionValid());
  const auto change      = draft.MakeChange();
  const auto before_json = document.ToJson().dump();
  auto       forward     = ClonePipelineDocument(document);
  ASSERT_TRUE(ApplyNodeGraphTopologyChange(forward, change, PipelineEditApplyDirection::Forward)
                  .empty());
  EXPECT_NE(forward.Graph().FindNode(NodeId{"grade.d"}), nullptr);
  ASSERT_TRUE(ApplyNodeGraphTopologyChange(forward, change, PipelineEditApplyDirection::Inverse)
                  .empty());
  EXPECT_EQ(forward.ToJson().dump(), before_json);
  EXPECT_EQ(forward.NextColorGradeNameNumber(), document.NextColorGradeNameNumber());
}

TEST(EditorNodeGraphDraft, ThirtyTwoGradeGraphRepeatedConnectStaysBounded) {
  auto document = DocumentWithGrades(32, 8);
  EXPECT_EQ(document.Graph().NodeCount(), 34u);
  auto draft = EditorNodeGraphDraft::FromDocument(document);
  EXPECT_TRUE(draft.SubmissionValid());
  draft.ResetWorkStats();
  ASSERT_TRUE(draft.AddColorGrade(NodeId{"grade.extra"}).succeeded);
  const NodeId develop{"develop"};
  const NodeId extra{"grade.extra"};
  const NodeId primary{"grade.primary"};
  for (int step = 0; step < 50; ++step) {
    ASSERT_TRUE(draft.Connect(develop, extra).succeeded) << step;
    ASSERT_TRUE(draft.Connect(develop, primary).succeeded) << step;
  }
  ExpectNoWholeDraftCopy(draft);
  EXPECT_EQ(draft.work_stats().validity_traversals, 101);
  EXPECT_LT(draft.work_stats().node_entry_copies, 8);
  EXPECT_LT(draft.work_stats().edge_entry_copies, 400);
}

TEST(EditorNodeGraphDraft, UnfinishedNodeIdsIsEmptyForACompleteDraft) {
  auto document = DocumentWithGrades(3, 0);
  auto draft    = EditorNodeGraphDraft::FromDocument(document);
  EXPECT_TRUE(draft.SubmissionValid());
  EXPECT_TRUE(draft.UnfinishedNodeIds().empty());
}

TEST(EditorNodeGraphDraft, UnfinishedNodeIdsListsHalfConnectedNodesAndSkipsDetachedGrades) {
  auto document = CreateDefaultPipelineDocument();
  auto draft    = EditorNodeGraphDraft::FromDocument(document);
  ASSERT_TRUE(draft.AddColorGrade(NodeId{"grade.new"}).succeeded);

  // A detached Color Grade is complete: nothing to locate.
  EXPECT_TRUE(draft.SubmissionValid());
  EXPECT_TRUE(draft.UnfinishedNodeIds().empty());

  // Wiring the new node after Develop leaves grade.primary and DRT past the break.
  ASSERT_TRUE(draft.Connect(NodeId{"develop"}, NodeId{"grade.new"}).succeeded);
  auto unfinished = draft.UnfinishedNodeIds();
  ASSERT_EQ(unfinished.size(), 2u);
  EXPECT_EQ(unfinished[0], NodeId{"grade.primary"});
  EXPECT_EQ(unfinished[1], NodeId{"drt"});

  // Completing the chain reconnects every node; the draft is submittable.
  ASSERT_TRUE(draft.Connect(NodeId{"grade.new"}, NodeId{"grade.primary"}).succeeded);
  EXPECT_TRUE(draft.SubmissionValid());
  EXPECT_TRUE(draft.UnfinishedNodeIds().empty());
}

TEST(EditorNodeGraphDraft, DetachAndReconnectRoundTripKeepsParametersAndMasks) {
  auto  document = DocumentWithGrades(3, 0);
  auto* grade =
      dynamic_cast<ColorGradeNodeModel*>(document.Graph().FindNode(NodeId{"grade.g0"}));
  ASSERT_NE(grade, nullptr);
  grade->AddMask(MakeMask("mask.kept", 0.4f), 0);
  grade->SetMix(0.25f);
  const auto grade_json = grade->ToJson();
  const auto backbone   = document.Graph().ImageBackboneNodeIds();
  ASSERT_EQ(backbone.size(), 5u);
  const auto before_g0 = backbone[1];
  const auto after_g0  = backbone[3];
  ASSERT_EQ(backbone[2], NodeId{"grade.g0"});

  // Wiring the neighbours together detaches grade.g0 in one exclusive-port connect.
  auto detach_draft = EditorNodeGraphDraft::FromDocument(document);
  const auto detach = detach_draft.Connect(before_g0, after_g0);
  ASSERT_TRUE(detach.succeeded);
  EXPECT_TRUE(detach.submission_valid);
  ASSERT_TRUE(ApplyNodeGraphTopologyChange(document, detach_draft.MakeChange(),
                                           PipelineEditApplyDirection::Forward).empty());
  ASSERT_TRUE(document.Graph().IsDetachedColorGrade(NodeId{"grade.g0"}));
  EXPECT_TRUE(document.Graph().ValidateImageBackbone().empty());

  auto reconnect_draft = EditorNodeGraphDraft::FromDocument(document);
  ASSERT_TRUE(reconnect_draft.SubmissionValid());
  ASSERT_TRUE(reconnect_draft.Connect(before_g0, NodeId{"grade.g0"}).succeeded);
  EXPECT_FALSE(reconnect_draft.SubmissionValid());
  ASSERT_TRUE(reconnect_draft.Connect(NodeId{"grade.g0"}, after_g0).succeeded);
  ASSERT_TRUE(reconnect_draft.SubmissionValid());
  ASSERT_TRUE(ApplyNodeGraphTopologyChange(document, reconnect_draft.MakeChange(),
                                           PipelineEditApplyDirection::Forward).empty());

  EXPECT_EQ(document.Graph().ImageBackboneNodeIds(), backbone);
  const auto* restored =
      dynamic_cast<const ColorGradeNodeModel*>(document.Graph().FindNode(NodeId{"grade.g0"}));
  ASSERT_NE(restored, nullptr);
  EXPECT_EQ(restored->ToJson(), grade_json);
}

TEST(EditorNodeGraphDraft, LiveDeletionProtectionPreservesDraftAndPriorReversal) {
  for (const bool protect_grade : {false, true}) {
    auto document = CreateDefaultPipelineDocument();
    auto* grade = document.PrimaryGrade();
    grade->SetDeletionProtected(false);
    grade->AddMask(MakeMask("mask.attached", 0.4f), 0);
    auto draft = EditorNodeGraphDraft::FromDocument(document);
    ASSERT_TRUE(draft.AddColorGrade(NodeId{"grade.transient"}).succeeded);
    // Change the lock after construction: admission must read the live owner,
    // not draft JSON. Only the Grade itself can be locked; a Mask never blocks
    // its owner's deletion.
    grade->SetDeletionProtected(protect_grade);
    const auto document_before = document.ToJson();
    const auto nodes_before = draft.Nodes();
    const auto edges_before = draft.Edges();
    const auto counter_before = draft.NextColorGradeNameNumber();
    const auto removed = draft.RemoveColorGrade(document, grade->Id());
    EXPECT_EQ(document.ToJson(), document_before);
    if (!protect_grade) {
      EXPECT_TRUE(removed.succeeded);
      EXPECT_EQ(draft.FindNode(grade->Id()), nullptr);
      continue;
    }
    EXPECT_FALSE(removed.succeeded);
    EXPECT_NE(removed.error.find(std::string{grade->Id().Value()}), std::string::npos);
    EXPECT_EQ(draft.Nodes(), nodes_before);
    EXPECT_EQ(draft.Edges(), edges_before);
    EXPECT_EQ(draft.NextColorGradeNameNumber(), counter_before);
    // The transient grade is detached, so the cached validity stays complete.
    EXPECT_TRUE(draft.SubmissionValid());
    EXPECT_TRUE(draft.MakeChange().removed_nodes.empty());
    // Rejection must not overwrite the previous successful operation's reversal.
    draft.RestoreLastMutation();
    EXPECT_TRUE(draft.DeltaEmpty());
    EXPECT_TRUE(draft.SubmissionValid());
    EXPECT_EQ(draft.FindNode(NodeId{"grade.transient"}), nullptr);
  }
}

TEST(EditorNodeGraphDraft, RemoveColorGradesUsesOneReversalAndReturnsOneMutation) {
  auto document = DocumentWithGrades(3, 0);
  auto draft    = EditorNodeGraphDraft::FromDocument(document);
  const auto nodes_before = draft.Nodes();
  const auto edges_before = draft.Edges();

  auto mutation =
      draft.RemoveColorGrades(document, {NodeId{"grade.g0"}, NodeId{"grade.g1"}});
  ASSERT_TRUE(mutation.succeeded);
  ASSERT_EQ(mutation.removed_node_ids.size(), 2u);
  EXPECT_EQ(mutation.removed_node_ids[0], NodeId{"grade.g0"});
  EXPECT_EQ(mutation.removed_node_ids[1], NodeId{"grade.g1"});
  // g0->g1, g1->drt, and primary->g0 all leave with the two nodes.
  EXPECT_EQ(mutation.removed_edges.size(), 3u);
  EXPECT_EQ(draft.Nodes().size(), 3u);
  EXPECT_EQ(draft.Edges().size(), 1u);
  EXPECT_EQ(draft.FindNode(NodeId{"grade.g0"}), nullptr);
  EXPECT_EQ(draft.FindNode(NodeId{"grade.g1"}), nullptr);
  EXPECT_FALSE(mutation.submission_valid);
  EXPECT_FALSE(draft.SubmissionValid());

  // The whole batch replays through exactly one reversal record.
  ASSERT_TRUE(draft.HasLastMutation());
  draft.RestoreLastMutation();
  EXPECT_EQ(draft.Nodes(), nodes_before);
  EXPECT_EQ(draft.Edges(), edges_before);
  EXPECT_TRUE(draft.DeltaEmpty());
  EXPECT_TRUE(draft.SubmissionValid());
  EXPECT_FALSE(draft.HasLastMutation());
}

TEST(EditorNodeGraphDraft, ProtectedNodeInMultiDeleteLeavesDraftUnchanged) {
  auto document = DocumentWithGrades(2, 0);
  auto draft    = EditorNodeGraphDraft::FromDocument(document);
  const auto nodes_before = draft.Nodes();
  const auto edges_before = draft.Edges();

  // grade.primary is deletion-protected by the default document.
  auto mutation =
      draft.RemoveColorGrades(document, {NodeId{"grade.primary"}, NodeId{"grade.g0"}});
  EXPECT_FALSE(mutation.succeeded);
  EXPECT_FALSE(mutation.error.empty());
  EXPECT_EQ(draft.Nodes(), nodes_before);
  EXPECT_EQ(draft.Edges(), edges_before);
  EXPECT_TRUE(draft.DeltaEmpty());
  EXPECT_TRUE(draft.SubmissionValid());
  EXPECT_FALSE(draft.HasLastMutation());
}

TEST(EditorNodeGraphDraft, MaskProtectionFlagDoesNotBlockMultiDelete) {
  // Masks can no longer be locked: a persisted legacy flag on a Mask is inert
  // and must not reject the owning Grade's deletion.
  auto  document = DocumentWithGrades(3, 0);
  auto* grade =
      dynamic_cast<ColorGradeNodeModel*>(document.Graph().FindNode(NodeId{"grade.g0"}));
  ASSERT_NE(grade, nullptr);
  grade->AddMask(MakeMask("mask.legacy_locked", 0.4f), 0);
  grade->SetMaskDeletionProtected(MaskId{"mask.legacy_locked"}, true);
  auto draft = EditorNodeGraphDraft::FromDocument(document);

  auto mutation =
      draft.RemoveColorGrades(document, {NodeId{"grade.g0"}, NodeId{"grade.g1"}});
  ASSERT_TRUE(mutation.succeeded);
  EXPECT_EQ(mutation.removed_node_ids.size(), 2u);
  EXPECT_EQ(draft.FindNode(NodeId{"grade.g0"}), nullptr);
  EXPECT_EQ(draft.FindNode(NodeId{"grade.g1"}), nullptr);
}

TEST(EditorNodeGraphDraft, OrdinaryMaskOwnerDeletesThroughMultiDelete) {
  auto  document = DocumentWithGrades(3, 0);
  auto* grade =
      dynamic_cast<ColorGradeNodeModel*>(document.Graph().FindNode(NodeId{"grade.g0"}));
  ASSERT_NE(grade, nullptr);
  grade->AddMask(MakeMask("mask.plain", 0.4f), 0);
  auto draft = EditorNodeGraphDraft::FromDocument(document);

  auto mutation =
      draft.RemoveColorGrades(document, {NodeId{"grade.g0"}, NodeId{"grade.g1"}});
  ASSERT_TRUE(mutation.succeeded);
  EXPECT_EQ(mutation.removed_node_ids.size(), 2u);
  EXPECT_EQ(draft.FindNode(NodeId{"grade.g0"}), nullptr);
  EXPECT_EQ(draft.FindNode(NodeId{"grade.g1"}), nullptr);
}

TEST(EditorNodeGraphDraft, DevelopOrDrtInMultiDeleteLeavesDraftUnchanged) {
  auto document = DocumentWithGrades(3, 0);
  auto draft    = EditorNodeGraphDraft::FromDocument(document);
  const auto nodes_before = draft.Nodes();
  const auto edges_before = draft.Edges();

  auto mixed =
      draft.RemoveColorGrades(document, {NodeId{"grade.g0"}, NodeId{"develop"}});
  EXPECT_FALSE(mixed.succeeded);
  EXPECT_EQ(mixed.issue, NodeGraphDraftIssue::OnlyColorGradeCanBeDeleted);

  auto endpoint = draft.RemoveColorGrades(document, {NodeId{"drt"}});
  EXPECT_FALSE(endpoint.succeeded);
  EXPECT_EQ(endpoint.issue, NodeGraphDraftIssue::OnlyColorGradeCanBeDeleted);

  EXPECT_EQ(draft.Nodes(), nodes_before);
  EXPECT_EQ(draft.Edges(), edges_before);
  EXPECT_TRUE(draft.DeltaEmpty());
  EXPECT_TRUE(draft.SubmissionValid());
  EXPECT_FALSE(draft.HasLastMutation());
}

TEST(EditorNodeGraphDraft, RestoreLastMutationRestoresEveryNodeAndEdgeFromMultiDelete) {
  auto document = DocumentWithGrades(5, 0);
  auto draft    = EditorNodeGraphDraft::FromDocument(document);
  const auto nodes_before = draft.Nodes();
  const auto edges_before = draft.Edges();

  // A non-monotonic removal order proves indexes captured mid-batch replay on
  // the same intermediate state they were recorded against.
  auto mutation = draft.RemoveColorGrades(
      document, {NodeId{"grade.g3"}, NodeId{"grade.g0"}, NodeId{"grade.g2"}});
  ASSERT_TRUE(mutation.succeeded);
  EXPECT_EQ(mutation.removed_node_ids.size(), 3u);
  EXPECT_EQ(mutation.removed_edges.size(), 5u);
  EXPECT_EQ(draft.Nodes().size(), 4u);

  draft.RestoreLastMutation();
  EXPECT_EQ(draft.Nodes(), nodes_before);
  EXPECT_EQ(draft.Edges(), edges_before);
  EXPECT_TRUE(draft.DeltaEmpty());
  EXPECT_TRUE(draft.SubmissionValid());
}

TEST(EditorNodeGraphDraft, MultiDeleteMayRemainIncompleteUntilOneReconnectMakesItValid) {
  auto document = DocumentWithGrades(3, 0);
  auto draft    = EditorNodeGraphDraft::FromDocument(document);

  auto mutation =
      draft.RemoveColorGrades(document, {NodeId{"grade.g0"}, NodeId{"grade.g1"}});
  ASSERT_TRUE(mutation.succeeded);
  EXPECT_FALSE(draft.SubmissionValid());
  // Surviving neighbors are not auto-connected: DRT stays detached until the
  // user wires the remaining chain.
  EXPECT_EQ(draft.Edges().size(), 1u);

  ASSERT_TRUE(draft.Connect(NodeId{"grade.primary"}, NodeId{"drt"}).succeeded);
  EXPECT_TRUE(draft.SubmissionValid());
  const auto change = draft.MakeChange();
  EXPECT_EQ(change.removed_nodes.size(), 2u);
}

}  // namespace
