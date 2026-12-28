//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/mixer_edit.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "app/pipeline_document_history.hpp"
#include "app/pipeline_history_applier.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/grade_owned_mask_support.hpp"
#include "edit/graph/pipeline_graph_commands.hpp"
#include "edit/mask/mask_expression.hpp"
#include "edit/mask/mask_model.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "support/mixer_edit_support.hpp"

namespace altraw {
namespace {

const NodeId kMix{"mix"};
using test::ImageEdge;
using test::MixerPorts;
using Direction = PipelineEditApplyDirection;
using Action    = ConnectedNodeAction;

const NodeId kPrimary{"grade.primary"};
const NodeId kDevelop{"develop"};
const NodeId kDrt{"drt"};
const PortId kImage{"image"};

/// Look up a named input without relying on edge storage order.
auto         Input(const PipelineDocument& doc, const NodeId& consumer, const PortId& port = kImage)
    -> PipelineSceneEdge {
  for (const auto& edge : doc.Graph().Edges())
    if (edge.to_node == consumer && edge.to_port == port) return ToPipelineSceneEdge(edge);
  throw std::runtime_error("missing input at " + std::string{consumer.Value()});
}

auto Mixer(const PipelineDocument& doc, const NodeId& id) -> const MixerNodeModel& {
  const auto* mixer = dynamic_cast<const MixerNodeModel*>(doc.Graph().FindNode(id));
  if (!mixer) throw std::runtime_error("missing Mixer");
  return *mixer;
}

/// Exercise both directions of the stored edit. Leave the document at the redone state.
auto Replay(PipelineDocument& doc, const MixerEdit& request) -> NodeId {
  const auto before   = doc.ToJson();
  auto       prepared = MakeMixerChange(doc, request);
  EXPECT_EQ(doc.ToJson(), before);
  const auto batch = PipelineEditBatch::FromJSON(
      MakeEditNodeGraphBatch(std::move(prepared.topology)).CanonicalJSON());
  EXPECT_EQ(batch.changes.size(), 1u);
  EXPECT_EQ(batch.operation_kind, PipelineEditOperationKind::EditNodeGraph);
  const auto apply = [&](Direction direction) {
    std::string error;
    if (!ApplyPipelineEditBatch(doc, batch, direction, &error)) throw std::runtime_error(error);
  };
  apply(Direction::Forward);
  const auto after = doc.ToJson();
  EXPECT_NE(before, after);
  apply(Direction::Inverse);
  EXPECT_EQ(doc.ToJson(), before);
  apply(Direction::Forward);
  EXPECT_EQ(doc.ToJson(), after);
  return prepared.inserted_grade;
}

TEST(SceneMixer, DuplicateOwnsNewAdjustmentAndMaskIdsAndRewritesGroupedOperands) {
  auto  doc   = CreateDefaultPipelineDocument();
  auto& owner = *doc.PrimaryGrade();
  owner.SetMix(0.625f);
  owner.SetEnabled(false);
  const auto* exposure = std::as_const(owner).FindAdjustmentByType(type_ids::Exposure());
  ASSERT_NE(exposure, nullptr);
  owner.InsertAdjustment(0, AdjustmentInstanceId{"extra"}, exposure->Clone());
  const MaskId radial{"spot"}, ai{"sky"};
  grade_mask_test::AddRadialMask(doc, radial);
  grade_mask_test::AddMask(owner, grade_mask_test::MakeAiSegmentationMask(ai));
  owner.SetMaskDeletionProtected(ai, true);
  owner.SetMaskExpression(
      {{MaskOp::Leaf, ai}, {MaskOp::Leaf, radial}, {MaskOp::Group}, {MaskOp::Subtract}});
  const auto before = doc.Freeze();
  const auto id     = Replay(doc, {kPrimary, DuplicateGrade{}});
  ASSERT_TRUE(doc.Graph().IsDetachedColorGrade(id));
  EXPECT_EQ(doc.Graph().Edges(), before->Graph().Edges());
  EXPECT_EQ(doc.DefaultGradeId(), kPrimary);
  EXPECT_EQ(doc.NextColorGradeNameNumber(), before->NextColorGradeNameNumber() + 1);
  const auto& source = *before->PrimaryGrade();
  const auto* copy =
      dynamic_cast<const ColorGradeNodeModel*>(std::as_const(doc).Graph().FindNode(id));
  ASSERT_NE(copy, nullptr);
  EXPECT_FALSE(copy->DeletionProtected());
  EXPECT_FALSE(copy->Enabled());
  EXPECT_EQ(copy->Mix(), 0.625f);
  EXPECT_NE(copy->DisplayName(), source.DisplayName());
  ASSERT_EQ(copy->AdjustmentCount(), source.AdjustmentCount());
  for (std::size_t i = 0; i < copy->AdjustmentCount(); ++i) {
    EXPECT_EQ(copy->AdjustmentAt(i).Type(), source.AdjustmentAt(i).Type());
    EXPECT_EQ(copy->AdjustmentAt(i).ToJson(), source.AdjustmentAt(i).ToJson());
    EXPECT_EQ(source.FindAdjustment(copy->AdjustmentIdAt(i)), nullptr);
    EXPECT_EQ(copy->FindAdjustment(copy->AdjustmentIdAt(i)), &copy->AdjustmentAt(i));
  }
  ASSERT_EQ(copy->MaskCount(), 2u);
  for (std::size_t i = 0; i < 2; ++i) {
    EXPECT_FALSE(source.FindMask(copy->MaskAt(i).id));
    auto expected = source.MaskAt(i);
    expected.id   = copy->MaskAt(i).id;
    EXPECT_EQ(MaskModelToJson(copy->MaskAt(i)), MaskModelToJson(expected));
  }
  EXPECT_EQ(copy->Expression(), (MaskExpression{{MaskOp::Leaf, copy->MaskAt(1).id},
                                                {MaskOp::Leaf, copy->MaskAt(0).id},
                                                {MaskOp::Group},
                                                {MaskOp::Subtract}}));
  EXPECT_EQ(std::as_const(doc).PrimaryGrade()->ToJson(), source.ToJson());
  EXPECT_THROW((void)MakeMixerChange(doc, {kDrt, DuplicateGrade{}}), std::invalid_argument);
  EXPECT_THROW((void)MakeMixerChange(doc, {id, DuplicateGrade{}, {ImageEdge("develop", "drt")}}),
               std::invalid_argument);
}

#ifdef ALCEDO_ENABLE_BRUSH_MASK
TEST(SceneMixer, DuplicateDetachedBrushSharesOnlyTheImmutableStrokeReference) {
  auto doc = CreateDefaultPipelineDocument();
  grade_mask_test::AddBrushMask(doc, MaskId{"brush"}, std::string(32, 'd'));
  const auto  first    = Replay(doc, {kPrimary, DuplicateGrade{}});
  const auto  next     = Replay(doc, {first, DuplicateGrade{}});
  auto&       copy     = dynamic_cast<ColorGradeNodeModel&>(*doc.Graph().FindNode(next));
  const auto& original = *std::as_const(doc).PrimaryGrade();
  ASSERT_EQ(copy.MaskCount(), 1u);
  const auto id = copy.MaskAt(0).id;
  EXPECT_NE(id, original.MaskAt(0).id);
  EXPECT_EQ(MaskSourceToJson(copy.MaskAt(0).source), MaskSourceToJson(original.MaskAt(0).source));
  copy.SetMaskOpacity(id, 0.5f);
  EXPECT_NE(copy.MaskAt(0).opacity, original.MaskAt(0).opacity);
  EXPECT_TRUE(copy.Expression().empty());
  EXPECT_TRUE(doc.Graph().IsDetachedColorGrade(next));
}
#endif

TEST(SceneMixer, OneAddCreatesTwoInputsAndUndoesInOneStep) {
  for (const auto action : {Action::Parallel, Action::Layer}) {
    auto doc = CreateDefaultPipelineDocument();
    doc.PrimaryGrade()->SetDisplayName("Sky");
    doc.PrimaryGrade()->SetMix(0.25f);
    doc.PrimaryGrade()->SetEnabled(false);
    const auto  original = doc.Freeze();
    const auto  sibling  = Replay(doc, MixerEdit::Insert(action, Input(doc, kDrt)));
    const auto& nodes    = doc.Graph().Nodes();
    ASSERT_EQ(nodes.size(), 5u);
    for (std::size_t i = 0; i < 3; ++i) EXPECT_EQ(nodes[i], original->Graph().Nodes()[i]);
    EXPECT_EQ(doc.DefaultGradeId(), kPrimary);
    EXPECT_EQ(doc.NextColorGradeNameNumber(), 3u);
    EXPECT_EQ(nodes[3]->Id(), sibling);
    auto clean = CreateCleanColorGradeNode(sibling);
    clean->SetDisplayName(DefaultColorGradeDisplayName(2));
    EXPECT_EQ(nodes[3]->ToJson(), clean->ToJson());
    const auto id = Input(doc, kDrt).from_node;
    EXPECT_EQ(nodes[4]->Id(), id);
    const auto& mixer = Mixer(doc, id);
    if (action == Action::Layer) {
      EXPECT_EQ(mixer.Mode(), LayerMode::Normal);
    } else {
      EXPECT_FALSE(mixer.Mode());
    }
    const auto ports = mixer.InputPorts();
    ASSERT_EQ(ports.size(), 2u);
    EXPECT_NE(ports[0].id, ports[1].id);
    EXPECT_EQ(Input(doc, id, ports[0].id).from_node, kPrimary);
    EXPECT_EQ(Input(doc, id, ports[1].id).from_node, sibling);
    EXPECT_EQ(Input(doc, kPrimary).from_node, kDevelop);
    EXPECT_EQ(Input(doc, sibling).from_node, kDevelop);
    EXPECT_EQ(doc.Graph().Edges().size(), 5u);
  }
}

TEST(SceneMixer, AddingAgainExtendsOnlyTheChosenGroup) {
  auto       doc    = CreateDefaultPipelineDocument();
  const auto second = Replay(doc, MixerEdit::Insert(Action::Layer, Input(doc, kDrt)));
  const auto outer  = Input(doc, kDrt).from_node;
  Replay(doc, {outer, SetLayerMode{LayerMode::Multiply}});
  const auto first_port  = Mixer(doc, outer).InputPorts()[0].id;
  const auto second_port = Mixer(doc, outer).InputPorts()[1].id;
  const auto other       = Input(doc, outer, second_port);
  EXPECT_EQ(other.from_node, second);
  const auto serial = Replay(doc, MixerEdit::Insert(Action::Serial, Input(doc, outer, first_port)));
  EXPECT_EQ(Input(doc, serial).from_node, kPrimary);
  EXPECT_EQ(Input(doc, outer, first_port).from_node, serial);
  const auto third = Replay(doc, MixerEdit::Insert(Action::Layer, Input(doc, outer, first_port)));
  EXPECT_EQ(Input(doc, third).from_node, kDevelop);
  EXPECT_EQ(Mixer(doc, outer).Mode(), LayerMode::Multiply);
  ASSERT_EQ(Mixer(doc, outer).InputPorts().size(), 3u);
  const auto third_port = Mixer(doc, outer).InputPorts()[2].id;
  EXPECT_EQ(Input(doc, outer, third_port).from_node, third);
  EXPECT_EQ(Input(doc, outer, second_port), other);
  const auto fourth =
      Replay(doc, MixerEdit::Insert(Action::Parallel, Input(doc, outer, first_port)));
  const auto inner = Input(doc, outer, first_port).from_node;
  ASSERT_NE(inner, outer);
  const auto& nested = Mixer(doc, inner);
  EXPECT_FALSE(nested.Mode());
  ASSERT_EQ(nested.InputPorts().size(), 2u);
  EXPECT_EQ(Input(doc, inner, nested.InputPorts()[0].id).from_node, serial);
  EXPECT_EQ(Input(doc, inner, nested.InputPorts()[1].id).from_node, fourth);
  EXPECT_EQ(Input(doc, fourth).from_node, kPrimary);
  EXPECT_EQ(Input(doc, serial).from_node, kPrimary);
  EXPECT_EQ(Input(doc, outer, second_port), other);
  EXPECT_EQ(Input(doc, outer, third_port).from_node, third);
  EXPECT_EQ(Mixer(doc, outer).Mode(), LayerMode::Multiply);
  EXPECT_EQ(Input(doc, kDrt).from_node, outer);

  const auto extra = Replay(doc, {inner, AddCleanMixerInput{}});
  EXPECT_EQ(Input(doc, extra).from_node, kPrimary);
  const auto ports = Mixer(doc, inner).InputPorts();
  ASSERT_EQ(ports.size(), 3u);
  EXPECT_EQ(Input(doc, inner, ports.back().id).from_node, extra);
  EXPECT_EQ(Mixer(doc, outer).InputPorts().size(), 3u);
  EXPECT_THROW((void)MakeMixerEdit(doc, {outer, AddMixerInput{serial}}), std::invalid_argument);
  EXPECT_THROW((void)MakeMixerEdit(doc, {inner, AddMixerInput{extra}}), std::invalid_argument);
}

TEST(SceneMixer, ExtendingADirectReferencePreservesItsOtherConsumer) {
  auto         doc = CreateDefaultPipelineDocument();
  const NodeId tip{"tip"};
  ASSERT_TRUE(AddCleanColorGrade(doc, kDrt, tip).empty());
  test::EditGroup(doc, {kMix,
                        CreateMixer{MixerKind::Parallel, {kPrimary, tip}},
                        {ImageEdge("tip", "drt")},
                        {ImageEdge("mix", "drt")}});
  const auto ports     = MixerPorts(doc);
  const auto reference = Input(doc, kMix, ports.front());
  const auto other     = Input(doc, tip);
  const auto added     = Replay(doc, MixerEdit::Insert(Action::Parallel, reference));
  EXPECT_EQ(Input(doc, kMix, ports.front()), reference);
  EXPECT_EQ(Input(doc, tip), other);
  EXPECT_EQ(Input(doc, added).from_node, kPrimary);
  EXPECT_EQ(Input(doc, kMix, ports.back()).from_node, tip);
  ASSERT_EQ(MixerPorts(doc).size(), 3u);
  EXPECT_EQ(Input(doc, kMix, MixerPorts(doc).back()).from_node, added);
  Replay(doc, {kMix, RemoveMixerInput{ports.front()}});
  EXPECT_EQ(Input(doc, tip), other);
  EXPECT_EQ(Input(doc, added).from_node, kPrimary);
  EXPECT_EQ(Input(doc, kPrimary).from_node, kDevelop);
}

TEST(SceneMixer, DisconnectedGradesStayIndependentAndPartialIslandsRejectInsertion) {
  auto         doc = CreateDefaultPipelineDocument();
  const NodeId detached{"detached"};
  doc.Graph().AddNode(CreateCleanColorGradeNode(detached));
  const auto original = doc.Freeze();
  Replay(doc, MixerEdit::Insert(Action::Serial, Input(doc, kDrt)));
  EXPECT_TRUE(doc.Graph().IsDetachedColorGrade(detached));
  EXPECT_EQ(std::as_const(doc).Graph().FindNode(detached), original->Graph().FindNode(detached));
  doc.Graph().Connect(kDevelop, kImage, detached, kImage);
  const auto before = doc.ToJson();
  EXPECT_THROW((void)MakeMixerEdit(doc, MixerEdit::Insert(Action::Serial, Input(doc, kDrt))),
               std::invalid_argument);
  EXPECT_EQ(doc.ToJson(), before);
}

TEST(SceneMixer, DevelopAndMixerOutputsSplitIntoTwoFreshGradesOnOneEdge) {
  auto doc = CreateDefaultPipelineDocument();
  test::EditGroup(doc, test::CreateGroup());
  const auto direct = Input(doc, kMix, MixerPorts(doc)[1]);
  for (const auto& edge : {Input(doc, kPrimary), Input(doc, kDrt)}) {
    const auto number   = doc.NextColorGradeNameNumber();
    const auto count    = doc.Graph().NodeCount();
    const auto selected = Replay(doc, MixerEdit::Insert(Action::Layer, edge));
    ASSERT_EQ(doc.Graph().NodeCount(), count + 3);
    const auto id    = Input(doc, edge.to_node, edge.to_port).from_node;
    const auto ports = Mixer(doc, id).InputPorts();
    ASSERT_EQ(ports.size(), 2u);
    for (std::size_t i = 0; i < 2; ++i) {
      const auto& grade = doc.Graph().Nodes()[count + i];
      EXPECT_EQ(Input(doc, grade->Id()).from_node, edge.from_node);
      EXPECT_EQ(grade->DisplayName(), DefaultColorGradeDisplayName(number + i));
      EXPECT_EQ(Input(doc, id, ports[i].id).from_node, grade->Id());
    }
    EXPECT_EQ(selected, doc.Graph().Nodes()[count + 1]->Id());
    EXPECT_EQ(doc.NextColorGradeNameNumber(), number + 2);
    EXPECT_EQ(Input(doc, kMix, direct.to_port), direct);
  }
}

TEST(SceneMixer, RemovedInputDetachesOnlyExclusiveGradesAndKeepsSharedReaders) {
  auto doc = CreateDefaultPipelineDocument();
  test::EditGroup(doc, test::CreateGroup());
  const auto shared    = Replay(doc, {kMix, AddCleanMixerInput{}});
  const auto branch    = MixerPorts(doc).back();
  const auto exclusive = Replay(doc, MixerEdit::Insert(Action::Serial, Input(doc, kMix, branch)));
  const auto tip       = Replay(doc, MixerEdit::Insert(Action::Serial, Input(doc, kMix, branch)));
  // A nested Mixer would be stranded if the outer input were dropped first.
  const auto nested    = Replay(doc, MixerEdit::Insert(Action::Layer, Input(doc, exclusive)));
  const auto join      = Input(doc, exclusive).from_node;
  const auto first     = Mixer(doc, join).InputPorts()[0].id;
  EXPECT_EQ(Input(doc, join, first).from_node, shared);
  EXPECT_THROW((void)MakeMixerEdit(doc, {kMix, RemoveMixerInput{branch}}), std::invalid_argument);
  Replay(doc, {join, RemoveMixer{}, {}, {{shared, kImage, exclusive, kImage}}});
  EXPECT_TRUE(doc.Graph().IsDetachedColorGrade(nested));
  const auto original = doc.Freeze();
  Replay(doc, {kMix, ReconnectMixerInput{branch, shared}});
  EXPECT_EQ(Input(doc, kMix, branch).from_node, shared);
  EXPECT_EQ(Input(doc, shared).from_node, kDevelop);
  EXPECT_TRUE(doc.Graph().IsDetachedColorGrade(exclusive));
  EXPECT_TRUE(doc.Graph().IsDetachedColorGrade(tip));
  Replay(doc, {kMix, RemoveMixerInput{branch}});
  EXPECT_TRUE(doc.Graph().IsDetachedColorGrade(shared));
  for (const auto& id : {exclusive, tip, shared, nested})
    EXPECT_EQ(std::as_const(doc).Graph().FindNode(id), original->Graph().FindNode(id));
  EXPECT_EQ(Input(doc, kPrimary).from_node, kDevelop);
}

TEST(SceneMixer, BypassRequiresEveryConsumerAndPreservesTheProtectedSurvivor) {
  auto       doc     = CreateDefaultPipelineDocument();
  const auto sibling = Replay(doc, MixerEdit::Insert(Action::Parallel, Input(doc, kDrt)));
  const auto inner   = Input(doc, kDrt).from_node;
  Replay(doc, MixerEdit::Insert(Action::Layer, Input(doc, kDrt)));
  const auto outer = Input(doc, kDrt).from_node;
  const auto ports = Mixer(doc, outer).InputPorts();
  const auto a     = Input(doc, outer, ports[0].id).from_node;
  const auto b     = Input(doc, outer, ports[1].id).from_node;
  MixerEdit  bypass{inner, RemoveMixer{}, {}, {{kPrimary, kImage, a, kImage}}};
  const auto before = doc.ToJson();
  EXPECT_THROW((void)MakeMixerEdit(doc, bypass), std::invalid_argument);
  EXPECT_EQ(doc.ToJson(), before);
  bypass.connect.push_back({kPrimary, kImage, b, kImage});
  Replay(doc, bypass);
  EXPECT_EQ(doc.Graph().FindNode(inner), nullptr);
  EXPECT_EQ(Input(doc, a).from_node, kPrimary);
  EXPECT_EQ(Input(doc, b).from_node, kPrimary);
  EXPECT_TRUE(doc.PrimaryGrade()->DeletionProtected());
  EXPECT_TRUE(doc.Graph().IsDetachedColorGrade(sibling));
  EXPECT_EQ(Input(doc, kDrt).from_node, outer);
}

TEST(SceneMixer, ExplicitNestedRemovalRestoresBothMixerIndicesAndTheEdgeBetweenThem) {
  auto       doc        = CreateDefaultPipelineDocument();
  const auto sibling    = Replay(doc, MixerEdit::Insert(Action::Parallel, Input(doc, kDrt)));
  const auto outer      = Input(doc, kDrt).from_node;
  const auto port       = Mixer(doc, outer).InputPorts()[0].id;
  const auto foreground = Replay(doc, MixerEdit::Insert(Action::Layer, Input(doc, outer, port)));
  const auto inner      = Input(doc, outer, port).from_node;
  MixerEdit  removal{outer, RemoveMixer{{inner}}, {}, {ImageEdge("grade.primary", "drt")}};
  const auto prepared = MakeMixerChange(doc, removal);
  ASSERT_EQ(prepared.topology.removed_nodes.size(), 2u);
  EXPECT_EQ(prepared.topology.removed_nodes[0].original_node_index, 4u);
  EXPECT_EQ(prepared.topology.removed_nodes[1].original_node_index, 6u);
  EXPECT_EQ(prepared.topology.disconnected_edges.size(), 7u);
  Replay(doc, removal);
  EXPECT_TRUE(doc.Graph().IsDetachedColorGrade(sibling));
  EXPECT_TRUE(doc.Graph().IsDetachedColorGrade(foreground));
  EXPECT_EQ(doc.Graph().NodeCount(), 5u);
  EXPECT_EQ(doc.Graph().Edges().size(), 2u);
  EXPECT_EQ(Input(doc, kDrt).from_node, kPrimary);
  EXPECT_EQ(Input(doc, kPrimary).from_node, kDevelop);
}

TEST(SceneMixer, ProtectedExclusiveBranchRejectsAutomaticAndExplicitDisconnection) {
  auto doc = CreateDefaultPipelineDocument();
  test::EditGroup(doc, test::CreateGroup());
  const auto before = doc.ToJson();
  MixerEdit  removal{kMix, RemoveMixer{}, {}, {ImageEdge("develop", "drt")}};
  EXPECT_THROW((void)MakeMixerEdit(doc, removal), std::invalid_argument);
  removal.disconnect.push_back(ImageEdge("develop", "grade.primary"));
  EXPECT_THROW((void)MakeMixerEdit(doc, removal), std::invalid_argument);
  std::get<RemoveMixer>(removal.operation).additional_mixers.push_back(kPrimary);
  EXPECT_THROW((void)MakeMixerEdit(doc, removal), std::invalid_argument);
  EXPECT_EQ(doc.ToJson(), before);
}

TEST(SceneMixer, ChangedPortsAndExhaustedSecondNameRejectTheWholeInsertion) {
  auto doc = CreateDefaultPipelineDocument();
  doc.SetNextColorGradeNameNumber(std::numeric_limits<std::uint64_t>::max() - 1);
  const auto before = doc.ToJson();
  const auto edge   = Input(doc, kPrimary);
  EXPECT_THROW((void)MakeMixerEdit(doc, MixerEdit::Insert(Action::Parallel, edge)),
               std::invalid_argument);
  for (const auto& changed :
       std::vector<PipelineSceneEdge>{{kDevelop, PortId{"wrong"}, kPrimary, kImage},
                                      {kDevelop, kImage, kPrimary, PortId{"wrong"}},
                                      {kDevelop, kImage, kDrt, kImage},
                                      {NodeId{"missing"}, kImage, kPrimary, kImage}}) {
    EXPECT_THROW((void)MakeMixerEdit(doc, MixerEdit::Insert(Action::Serial, changed)),
                 std::invalid_argument);
  }
  EXPECT_EQ(doc.ToJson(), before);
  EXPECT_EQ(doc.Graph().NodeCount(), 3u);
}

/// Each step must work after serialization, restore the before state and redo exactly.
void RoundTrip(PipelineDocument& document, const MixerEdit& edit) {
  const auto before   = document.ToJson();
  const auto revision = document.TopologyRevision();
  const auto batch    = PipelineEditBatch::FromJSON(MakeMixerEdit(document, edit).CanonicalJSON());
  EXPECT_EQ(document.ToJson(), before);
  EXPECT_EQ(document.TopologyRevision(), revision);
  ASSERT_EQ(batch.changes.size(), 1u);
  EXPECT_EQ(batch.operation_kind, PipelineEditOperationKind::EditNodeGraph);
  const auto& change = std::get<NodeGraphTopologyChange>(batch.changes.front());
  const auto  row    = ProjectPipelineEditHistory(batch);
  if (!change.inserted_nodes.empty() || !change.removed_nodes.empty()) {
    EXPECT_EQ(row.node_id, "mix");
    EXPECT_TRUE(row.node_display_name == "Layer Mixer" ||
                row.node_display_name == "Parallel Mixer");
    if (!change.inserted_nodes.empty())
      EXPECT_EQ(row.after_display_value, change.inserted_nodes.front().node);
    if (!change.removed_nodes.empty())
      EXPECT_EQ(row.before_display_value, change.removed_nodes.front().node);
  }
  std::string error;
  ASSERT_TRUE(ApplyPipelineEditBatch(document, batch, Direction::Forward, &error)) << error;
  const auto after = document.ToJson();
  EXPECT_NE(before, after);
  EXPECT_NE(document.TopologyRevision(), revision);
  ASSERT_TRUE(ApplyPipelineEditBatch(document, batch, Direction::Inverse, &error)) << error;
  EXPECT_EQ(document.ToJson(), before);
  ASSERT_TRUE(ApplyPipelineEditBatch(document, batch, Direction::Forward, &error)) << error;
  EXPECT_EQ(document.ToJson(), after);
}

auto AddBranch() -> MixerEdit {
  return {kMix, AddMixerInput{NodeId{"skin"}}, {}, {ImageEdge("develop", "skin")}};
}

TEST(SceneMixer, EveryGroupAndPortEditReplaysWithoutChangingTheDefaultGrade) {
  auto doc = CreateDefaultPipelineDocument();
  doc.Graph().AddNode(CreateCleanColorGradeNode(NodeId{"skin"}));
  doc.Graph().AddNode(CreateCleanColorGradeNode(NodeId{"eye"}));
  doc.SetNextColorGradeNameNumber(19);
  const auto original = doc.Freeze();
  RoundTrip(doc, test::CreateGroup());
  const auto first = MixerPorts(doc);
  ASSERT_EQ(first.size(), 2u);
  EXPECT_NE(first[0], first[1]);
  RoundTrip(doc, AddBranch());
  const auto added = MixerPorts(doc);
  ASSERT_EQ(added.size(), 3u);
  EXPECT_EQ(added[0], first[0]);
  EXPECT_EQ(added[1], first[1]);
  EXPECT_NE(added[2], first[0]);
  EXPECT_NE(added[2], first[1]);
  const std::vector<PortId> order{added[2], added[0], added[1]};
  const auto                before = doc.Freeze();
  RoundTrip(doc, {kMix, ReorderMixerInputs{order}});
  EXPECT_EQ(doc.Graph().Edges(), before->Graph().Edges());
  EXPECT_EQ(MixerPorts(*before), added);
  EXPECT_EQ(MixerPorts(doc), order);
  RoundTrip(doc, {kMix,
                  ReconnectMixerInput{order[0], NodeId{"eye"}},
                  {ImageEdge("develop", "skin")},
                  {ImageEdge("develop", "eye")}});
  EXPECT_EQ(MixerPorts(doc), order);
  EXPECT_TRUE(doc.Graph().IsDetachedColorGrade(NodeId{"skin"}));
  const auto& edges = doc.Graph().Edges();
  EXPECT_TRUE(std::any_of(edges.begin(), edges.end(), [&](const GraphEdge& edge) {
    return edge.from_node == NodeId{"eye"} && edge.to_node == kMix && edge.to_port == order[0];
  }));
  RoundTrip(doc, {kMix, ConvertMixer{MixerKind::Layer}});
  for (auto mode :
       {LayerMode::Color, LayerMode::Luminosity, LayerMode::Multiply, LayerMode::Add,
        LayerMode::Screen, LayerMode::SoftLight, LayerMode::Normal, LayerMode::Difference}) {
    RoundTrip(doc, {kMix, SetLayerMode{mode}});
    EXPECT_EQ(dynamic_cast<const MixerNodeModel&>(*doc.Graph().Nodes().back()).Mode(), mode);
  }
  RoundTrip(doc, {kMix, ConvertMixer{MixerKind::Parallel}});
  EXPECT_FALSE(doc.Graph().Nodes().back()->ToJson().contains("mode"));
  RoundTrip(doc, {kMix, ConvertMixer{MixerKind::Layer}});
  EXPECT_EQ(doc.Graph().Nodes().back()->ToJson().at("mode"), "normal");
  EXPECT_EQ(MixerPorts(doc), order);
  RoundTrip(doc, {kMix, RemoveMixerInput{order[0]}, {ImageEdge("develop", "eye")}});
  EXPECT_EQ(MixerPorts(doc), first);
  RoundTrip(doc, {kMix, RemoveMixer{}, {}, {ImageEdge("grade.primary", "drt")}});
  EXPECT_EQ(doc.ToJson(), original->ToJson());
  EXPECT_EQ(doc.Graph().Nodes(), original->Graph().Nodes());
}

TEST(SceneMixer, IndependentGradesAndNestedMixerRestoreTheSerialConnectionsOnRemoval) {
  auto doc = CreateDefaultPipelineDocument();
  ASSERT_TRUE(AddCleanColorGrade(doc, NodeId{"drt"}, NodeId{"skin"}).empty());
  const auto   serial = doc.Freeze();
  const NodeId inner{"inner"};
  const NodeId grade{"grade.primary"};
  const NodeId skin{"skin"};
  const NodeId develop{"develop"};
  test::EditGroup(doc, {inner,
                        CreateMixer{MixerKind::Layer, {grade, skin}},
                        {ImageEdge("grade.primary", "skin"), ImageEdge("skin", "drt")},
                        {ImageEdge("develop", "skin"), ImageEdge("inner", "drt")}});
  const auto pair = doc.Freeze();
  RoundTrip(doc, {kMix,
                  CreateMixer{MixerKind::Parallel, {inner, develop}},
                  {ImageEdge("inner", "drt")},
                  {ImageEdge("mix", "drt")}});
  EXPECT_THROW((void)MakeMixerEdit(doc, {kMix, AddMixerInput{skin}}), std::invalid_argument);
  RoundTrip(doc, {kMix, RemoveMixer{}, {}, {ImageEdge("inner", "drt")}});
  EXPECT_EQ(doc.ToJson(), pair->ToJson());
  test::EditGroup(doc, {inner,
                        RemoveMixer{},
                        {ImageEdge("develop", "skin")},
                        {ImageEdge("grade.primary", "skin"), ImageEdge("skin", "drt")}});
  EXPECT_EQ(doc.ToJson(), serial->ToJson());
}

TEST(SceneMixer, InvalidBindingsOrUnchangedOperationsCannotProduceABatch) {
  auto doc = CreateDefaultPipelineDocument();
  test::EditGroup(doc, test::CreateGroup());
  const auto original = doc.Freeze();
  const auto ports    = MixerPorts(doc);
  for (const auto& bad :
       std::vector<MixerEdit>{test::CreateGroup(),
                              {NodeId{"grade.primary"}, RemoveMixer{}},
                              {kMix, RemoveMixer{}},
                              {kMix, RemoveMixer{}, {}, {ImageEdge("develop", "drt")}},
                              {kMix, RemoveMixerInput{ports[0]}},
                              {kMix, AddMixerInput{NodeId{"develop"}}},
                              {kMix, AddMixerInput{kMix}},
                              {kMix, AddMixerInput{NodeId{"absent"}}},
                              {kMix, ReconnectMixerInput{ports[1], NodeId{"develop"}}},
                              {kMix, ReconnectMixerInput{PortId{"absent"}, NodeId{"develop"}}},
                              {kMix, ReorderMixerInputs{ports}},
                              {kMix, ReorderMixerInputs{{ports[0]}}},
                              {kMix, ReorderMixerInputs{{ports[0], ports[0]}}},
                              {kMix, ReorderMixerInputs{{ports[1], PortId{"foreign"}}}},
                              {kMix, ConvertMixer{MixerKind::Parallel}},
                              {kMix,
                               ConvertMixer{MixerKind::Layer},
                               {ImageEdge("mix", "drt")},
                               {ImageEdge("mix", "drt")}},
                              {kMix, SetLayerMode{LayerMode::Normal}}}) {
    EXPECT_THROW((void)MakeMixerEdit(doc, bad), std::invalid_argument);
    EXPECT_EQ(doc.Graph().Nodes(), original->Graph().Nodes());
    EXPECT_EQ(doc.ToJson(), original->ToJson());
    EXPECT_EQ(doc.TopologyRevision(), original->TopologyRevision());
  }
  test::EditGroup(doc, {kMix, ConvertMixer{MixerKind::Layer}});
  EXPECT_THROW((void)MakeMixerEdit(doc, {kMix, SetLayerMode{LayerMode::Normal}}),
               std::invalid_argument);
  EXPECT_THROW((void)MakeMixerEdit(doc, {kMix, SetLayerMode{static_cast<LayerMode>(99)}}),
               std::invalid_argument);
}

TEST(SceneMixer, FailedMixerEditRestoresEveryIndex) {
  auto doc = CreateDefaultPipelineDocument();
  doc.Graph().AddNode(CreateCleanColorGradeNode(NodeId{"skin"}));
  test::EditGroup(doc, test::CreateGroup());
  const auto ports = MixerPorts(doc);
  // Move the primary Grade's input to a new upstream Grade in the same edit as a port addition.
  doc.Graph().AddNode(CreateCleanColorGradeNode(NodeId{"base"}));
  auto add = AddBranch();
  add.disconnect.push_back(ImageEdge("develop", "grade.primary"));
  add.connect.push_back(ImageEdge("develop", "base"));
  add.connect.push_back(ImageEdge("base", "grade.primary"));
  const auto batch = MakeMixerEdit(doc, add);
  for (const auto direction : {Direction::Forward, Direction::Inverse}) {
    const auto                  original = doc.Freeze();
    std::string                 error;
    std::vector<std::string>    steps;
    PipelineHistoryApplyContext context;
    context.after_topology_step = [&](std::string_view step, std::size_t) {
      steps.emplace_back(step);
    };
    ASSERT_TRUE(ApplyPipelineEditBatch(doc, batch, direction, &error, context)) << error;
    const auto reverse = direction == Direction::Forward ? Direction::Inverse : Direction::Forward;
    ASSERT_TRUE(ApplyPipelineEditBatch(doc, batch, reverse, &error)) << error;
    for (const auto* step : {"disconnect", "remove_node", "insert_node", "connect", "validate"})
      EXPECT_NE(std::find(steps.begin(), steps.end(), step), steps.end());
    for (std::size_t fail = 0; fail < steps.size(); ++fail) {
      SCOPED_TRACE(steps[fail]);
      const auto  before          = doc.Freeze();
      std::size_t call            = 0;
      context.after_topology_step = [&](std::string_view step, std::size_t) {
        if (call++ == fail) throw std::runtime_error("injected " + std::string{step});
      };
      EXPECT_FALSE(ApplyPipelineEditBatch(doc, batch, direction, &error, context));
      EXPECT_EQ(error, "injected " + steps[fail]);
      EXPECT_EQ(doc.Graph().Nodes(), before->Graph().Nodes());
      EXPECT_EQ(doc.Graph().Edges(), before->Graph().Edges());
      EXPECT_EQ(doc.DefaultGradeId(), before->DefaultGradeId());
      EXPECT_EQ(doc.NextColorGradeNameNumber(), before->NextColorGradeNameNumber());
      EXPECT_EQ(doc.TopologyRevision(), before->TopologyRevision());
      EXPECT_EQ(doc.ToJson(), original->ToJson());
    }
    ASSERT_TRUE(ApplyPipelineEditBatch(doc, batch, direction, &error)) << error;
  }
  EXPECT_EQ(MixerPorts(doc), ports);
}

TEST(SceneMixer, StaleReplacementOrInvalidFinalEdgeLeavesTheCurrentMixerIntact) {
  auto doc = CreateDefaultPipelineDocument();
  test::EditGroup(doc, test::CreateGroup(MixerKind::Layer));
  auto batch = MakeMixerEdit(doc, {kMix, SetLayerMode{LayerMode::Screen}});
  test::EditGroup(doc, {kMix, SetLayerMode{LayerMode::Color}});
  const auto  before = doc.Freeze();
  std::string error;
  for (const auto direction : {Direction::Forward, Direction::Inverse}) {
    EXPECT_FALSE(ApplyPipelineEditBatch(doc, batch, direction, &error));
    EXPECT_NE(error.find("live graph"), std::string::npos);
    EXPECT_EQ(doc.Graph().Nodes(), before->Graph().Nodes());
  }
  batch = MakeMixerEdit(doc, {kMix, RemoveMixer{}, {}, {ImageEdge("grade.primary", "drt")}});
  std::get<NodeGraphTopologyChange>(batch.changes.front()).connected_edges.front().edge.to_port =
      PortId{"absent"};
  EXPECT_FALSE(ApplyPipelineEditBatch(doc, batch, Direction::Forward, &error));
  EXPECT_NE(error.find("absent"), std::string::npos) << error;
  EXPECT_EQ(doc.Graph().Nodes(), before->Graph().Nodes());
  EXPECT_EQ(doc.Graph().Edges(), before->Graph().Edges());
  EXPECT_EQ(doc.TopologyRevision(), before->TopologyRevision());
}

}  // namespace
}  // namespace altraw
