//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/editor_node_graph_projection.hpp"

#include <gtest/gtest.h>

#include <stdexcept>
#include <string>
#include <utility>

#include "../support/landscape_layers.hpp"
#include "../support/mixer_edit_support.hpp"
#include "../support/scene_join.hpp"
#include "app/editor_adjustment_context.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/pipeline_graph_commands.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/operators/models/scalar_operator_model.hpp"

namespace altraw {
namespace {

auto MakeMask(MaskId id, MaskSource source) -> MaskModel {
  MaskModel mask;
  mask.id           = std::move(id);
  mask.display_name = "Mask";
  mask.source       = std::move(source);
  return mask;
}

}  // namespace

TEST(EditorNodeGraphProjection, MixerProjectionKeepsPortOrderWithoutGradeControls) {
  auto doc = CreateDefaultPipelineDocument();
  test::EditGroup(doc, test::CreateGroup());
  const NodeId id{"mix"};
  auto         order = test::MixerPorts(doc);
  ASSERT_EQ(order.size(), 2u);
  std::swap(order[0], order[1]);
  test::EditGroup(doc, {id, ReorderMixerInputs{order}});
  for (const auto kind : {EditorNodeKind::ParallelMixer, EditorNodeKind::LayerMixer}) {
    if (kind == EditorNodeKind::LayerMixer) {
      test::EditGroup(doc, {id, ConvertMixer{MixerKind::Layer}});
      test::EditGroup(doc, {id, SetLayerMode{LayerMode::Screen}});
    }
    const auto projection = EditorNodeGraphProjection::Build(doc, 91);
    ASSERT_EQ(projection.nodes.size(), 4u);
    const auto& row = projection.nodes.at(2);
    EXPECT_EQ(row.node_id, id);
    EXPECT_EQ(row.node_kind, kind);
    EXPECT_EQ(row.mixer_inputs, order);
    EXPECT_TRUE(row.masks.empty());
    if (kind == EditorNodeKind::LayerMixer) {
      EXPECT_EQ(row.layer_mode, LayerMode::Screen);
      EXPECT_EQ(row.display_name, "Layer Mixer");
    } else {
      EXPECT_FALSE(row.layer_mode);
      EXPECT_EQ(row.display_name, "Parallel Mixer");
    }
    const auto groups = EditorNodeGraphProjection::BuildMaskGroups(doc);
    ASSERT_EQ(groups.groups.size(), 1u);
    EXPECT_EQ(groups.groups.front().node_id, doc.DefaultGradeId());
    std::string error;
    const auto  panels = SupportedAdjustmentPanels(kind);
    ASSERT_EQ(panels.size(), 1u);
    EXPECT_EQ(panels.front(), kAdjustmentPanelMixer);
    EXPECT_EQ(DefaultAdjustmentPanel(kind), kAdjustmentPanelMixer);
    EXPECT_FALSE(FieldOwnerParameterTarget(doc, id, "exposure", &error));
    EXPECT_FALSE(CompleteSelectedNodeParameterTarget(doc, id, "contrast", &error));
    EXPECT_THROW((void)MakeMaskRowEdit(doc, id, MaskId{"test"}, MaskOp::Leaf),
                 std::invalid_argument);
    EXPECT_FALSE(doc.ValidateUserDeletion(id, MaskId{"test"}).empty());
  }
}

TEST(EditorNodeGraphProjection, MaskGroupsIncludeBothReadersAndShowTheirProducerOnce) {
  auto document = test::JoinedDocument();
  document.Graph().AddNode(CreateCleanColorGradeNode(NodeId{"local"}));
  const auto snapshot = EditorNodeGraphProjection::BuildMaskGroups(document);
  ASSERT_EQ(snapshot.groups.size(), 4u);
  EXPECT_EQ(snapshot.groups[0].node_id, NodeId{"right"});
  EXPECT_EQ(snapshot.groups[1].node_id, NodeId{"left"});
  EXPECT_EQ(snapshot.groups[2].node_id, NodeId{"grade.primary"});
  EXPECT_EQ(snapshot.groups[3].node_id, NodeId{"local"});
  EXPECT_TRUE(snapshot.groups[3].detached);
  EXPECT_THROW((void)EditorNodeGraphProjection::Build(document, 1), std::invalid_argument);
}

TEST(EditorNodeGraphProjection, ThreeInputsKeepOneEditableSplit) {
  auto doc = CreateDefaultPipelineDocument();
  test::AddLandscapeLayers(doc);
  const auto layers = EditorNodeGraphProjection::BuildMaskGroups(doc);
  ASSERT_EQ(layers.groups.size(), 6u);
  ASSERT_EQ(layers.rows.size(), 11u);
  EXPECT_EQ(layers.groups.back().display_name, "Balance");
  EXPECT_EQ(layers.rows[2].branch_port, PortId{"sky"});
  EXPECT_EQ(layers.rows[3].node_id, NodeId{"Sky"});
  EXPECT_EQ(layers.rows[4].branch_port, PortId{"land"});
  EXPECT_EQ(layers.rows[5].parent, 4u);
  EXPECT_EQ(layers.rows[6].branch_port, PortId{"lake"});
  EXPECT_EQ(layers.rows[8].kind, EditorLayerRowKind::Reference);
  EXPECT_EQ(layers.rows[8].branch_port, PortId{"direct"});
  EXPECT_EQ(layers.rows[8].node_id, layers.groups.back().node_id);
  EXPECT_EQ(layers.rows[9].kind, EditorLayerRowKind::Grade);
}

TEST(EditorNodeGraphProjection, NestedGroupsStopAtTheirSplit) {
  auto         doc = CreateDefaultPipelineDocument();
  const NodeId primary{"grade.primary"}, tip{"tip"}, outer{"outer"}, inner{"mix"}, local{"local"},
      drt{"drt"}, develop{"develop"};
  doc.PrimaryGrade()->SetEnabled(false);
  doc.PrimaryGrade()->AddMask(MakeMask(MaskId{"sky"}, RadialMaskSource{}), 0);
  ASSERT_TRUE(AddCleanColorGrade(doc, drt, tip).empty());
  test::EditGroup(doc, {inner,
                        CreateMixer{MixerKind::Parallel, {tip, primary}},
                        {test::ImageEdge("tip", "drt")},
                        {test::ImageEdge("mix", "drt")}});
  test::EditGroup(doc, {outer,
                        CreateMixer{MixerKind::Layer, {inner, develop}},
                        {test::ImageEdge("mix", "drt")},
                        {test::ImageEdge("outer", "drt")}});
  doc.Graph().AddNode(CreateCleanColorGradeNode(local));
  const auto              a = test::MixerPorts(doc);
  const auto              b = doc.Graph().FindNode(outer)->InputPorts();
  EditorMaskGroupSnapshot layers;
  const auto              nodes = EditorNodeGraphProjection::Build(doc, 11, &layers);
  using K                       = EditorLayerRowKind;
  EXPECT_EQ(layers.rows, (std::vector<EditorLayerRow>{{K::Drt, drt},
                                                      {K::Mixer, outer},
                                                      {K::Reference, develop, 1, b[1].id},
                                                      {K::Mixer, inner, 1, b[0].id},
                                                      {K::Grade, tip, 3, a[0]},
                                                      {K::Reference, primary, 3, a[1]},
                                                      {K::Grade, primary, 1, b[0].id},
                                                      {K::Develop, develop},
                                                      {K::Grade, local}}));
  ASSERT_EQ(layers.groups.size(), 3u);
  EXPECT_EQ(layers.groups[0].node_id, tip);
  EXPECT_EQ(layers.groups[1].node_id, primary);
  EXPECT_FALSE(layers.groups[1].enabled);
  ASSERT_EQ(layers.groups[1].masks.size(), 1u);
  EXPECT_EQ(layers.groups[1].masks.front().mask_id, MaskId{"sky"});
  EXPECT_TRUE(layers.groups[2].detached);
  EXPECT_EQ(nodes.nodes.size() + 2, layers.rows.size());
  EXPECT_EQ(layers, EditorNodeGraphProjection::BuildMaskGroups(doc));
}

TEST(EditorNodeGraphProjection, DefaultSnapshotContainsBackboneValuesAndEdges) {
  const auto document = CreateDefaultPipelineDocument();
  const auto snapshot = EditorNodeGraphProjection::Build(document, 7);

  EXPECT_EQ(snapshot.session_generation, 7u);
  ASSERT_EQ(snapshot.nodes.size(), 3u);
  EXPECT_EQ(snapshot.nodes[0].node_id, NodeId{"develop"});
  EXPECT_EQ(snapshot.nodes[0].node_kind, EditorNodeKind::Develop);
  EXPECT_EQ(snapshot.nodes[0].display_name, "Develop");
  EXPECT_EQ(snapshot.nodes[1].node_id, NodeId{"grade.primary"});
  EXPECT_EQ(snapshot.nodes[1].node_kind, EditorNodeKind::ColorGrade);
  EXPECT_EQ(snapshot.nodes[1].display_name, "Color Grade 1");
  EXPECT_TRUE(snapshot.nodes[1].masks.empty());
  EXPECT_EQ(snapshot.nodes[2].node_id, NodeId{"drt"});
  EXPECT_EQ(snapshot.nodes[2].node_kind, EditorNodeKind::Drt);
  EXPECT_EQ(snapshot.nodes[2].display_name, "DRT");

  ASSERT_EQ(snapshot.edges.size(), 2u);
  EXPECT_EQ(snapshot.edges[0].source_node_id, NodeId{"develop"});
  EXPECT_EQ(snapshot.edges[0].source_port_id, PortId{"image"});
  EXPECT_EQ(snapshot.edges[0].destination_node_id, NodeId{"grade.primary"});
  EXPECT_EQ(snapshot.edges[0].destination_port_id, PortId{"image"});
  EXPECT_EQ(snapshot.edges[1].source_node_id, NodeId{"grade.primary"});
  EXPECT_EQ(snapshot.edges[1].destination_node_id, NodeId{"drt"});
}

TEST(EditorNodeGraphProjection, MaskRowsFollowExpressionOrderAndKeepGroupBoundaries) {
  auto           doc   = CreateDefaultPipelineDocument();
  auto&          grade = *doc.PrimaryGrade();
  const MaskTerm a{MaskOp::Leaf, MaskId{"a"}}, b{MaskOp::Leaf, MaskId{"b"}},
      c{MaskOp::Leaf, MaskId{"c"}};
  for (const auto& term : {a, b, c})
    grade.AddMask(MakeMask(term.mask, RadialMaskSource{}), grade.MaskCount());
  const auto rows = [&] {
    return EditorNodeGraphProjection::BuildMaskGroups(doc).groups.front().masks;
  };
  EXPECT_EQ(rows()[0].operation, MaskOp::Leaf);
  EXPECT_EQ(rows()[1].operation, MaskOp::Add);
  grade.SetMaskExpression({a, c, b, {MaskOp::Add}, {MaskOp::Group}, {MaskOp::Subtract}});
  EXPECT_EQ(rows()[1].mask_id, c.mask);
  EXPECT_EQ(rows()[1].opening, "(");
  EXPECT_EQ(rows()[2].closing, ")");
  EXPECT_EQ(rows()[1].operation, MaskOp::Subtract);
  EXPECT_EQ(MakeMaskRowEdit(doc, grade.Id(), c.mask, MaskOp::Leaf, 2).replacement,
            (MaskExpression{a, b, c, {MaskOp::Add}, {MaskOp::Group}, {MaskOp::Subtract}}));
  const auto inverted = MakeMaskRowEdit(doc, grade.Id(), a.mask, MaskOp::Complement);
  grade.SetMaskExpression(inverted.replacement);
  EXPECT_TRUE(rows()[0].operand_inverted);
  EXPECT_FALSE(rows()[0].invert);
  grade.SetMaskExpression(MakeMaskRowEdit(doc, grade.Id(), a.mask, MaskOp::Complement).replacement);
  EXPECT_EQ(grade.Expression(), inverted.expected);
  EXPECT_THROW(MakeMaskRowEdit(doc, grade.Id(), a.mask, MaskOp::Leaf, 1), std::invalid_argument);
  grade.SetMaskExpression({a, b, {MaskOp::Subtract}, {MaskOp::Group}, c, {MaskOp::Add}});
  EXPECT_EQ(rows()[0].opening, "(");
  EXPECT_EQ(rows()[1].closing, ")");
  EXPECT_TRUE(rows()[2].closing.empty());
  grade.SetMaskExpression({a, b, {MaskOp::Subtract}, c, {MaskOp::Xor}});
  EXPECT_EQ(MakeMaskRowEdit(doc, grade.Id(), a.mask, MaskOp::Leaf, 2).replacement,
            (MaskExpression{b, c, {MaskOp::Xor}, a, {MaskOp::Subtract}}));
  EXPECT_EQ(MakeMaskRowEdit(doc, grade.Id(), c.mask, MaskOp::Leaf, 0).replacement,
            (MaskExpression{c, a, {MaskOp::Xor}, b, {MaskOp::Subtract}}));
}

TEST(EditorNodeGraphProjection, MaskProjectionPreservesDocumentDisplayOrderAndSourceKinds) {
  auto  document = CreateDefaultPipelineDocument();
  auto* grade    = document.PrimaryGrade();
  ASSERT_NE(grade, nullptr);
  grade->AddMask(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}), 0);
  grade->AddMask(MakeMask(MaskId{"mask.linear"}, LinearGradientMaskSource{}), 1);

  const auto snapshot = EditorNodeGraphProjection::Build(document, 1);
  ASSERT_EQ(snapshot.nodes.size(), 3u);
  const auto& masks = snapshot.nodes[1].masks;
  ASSERT_EQ(masks.size(), 2u);
  EXPECT_EQ(masks[0], (EditorNodeMaskProjection{MaskId{"mask.radial"}, MaskSourceKind::Radial}));
  EXPECT_EQ(masks[1], (EditorNodeMaskProjection{MaskId{"mask.linear"},
                                                MaskSourceKind::LinearGradient, MaskOp::Add}));
}

TEST(EditorNodeGraphProjection, ParameterChangeDoesNotChangeSnapshotValues) {
  auto       document = CreateDefaultPipelineDocument();
  const auto before   = EditorNodeGraphProjection::Build(document, 3);
  auto*      exposure = dynamic_cast<ExposureModel*>(
      document.PrimaryGrade()->FindAdjustmentByType(type_ids::Exposure()));
  ASSERT_NE(exposure, nullptr);
  exposure->SetValue(4.0f);

  const auto after = EditorNodeGraphProjection::Build(document, 3);
  EXPECT_EQ(after, before);
}

TEST(EditorNodeGraphProjection, TopologyChangeAppearsInNodeAndEdgeValues) {
  auto document = CreateDefaultPipelineDocument();
  ASSERT_TRUE(AddCleanColorGrade(document, NodeId{"drt"}, NodeId{"grade.second"}).empty());

  const auto snapshot = EditorNodeGraphProjection::Build(document, 2);
  ASSERT_EQ(snapshot.nodes.size(), 4u);
  EXPECT_EQ(snapshot.nodes[2].node_id, NodeId{"grade.second"});
  EXPECT_EQ(snapshot.nodes[2].display_name, "Color Grade 2");
  EXPECT_EQ(snapshot.edges.size(), 3u);
}

TEST(EditorNodeGraphProjection, ProjectNodeCopiesStoredMaskOrderForDetachedGrades) {
  const auto  document = CreateDefaultPipelineDocument();
  const auto* primary  = document.PrimaryGrade();
  ASSERT_NE(primary, nullptr);
  const auto from_build = EditorNodeGraphProjection::Build(document, 1).nodes[1];
  const auto from_node  = EditorNodeGraphProjection::ProjectNode(*primary);
  EXPECT_EQ(from_node, from_build);

  auto extra = CreateCleanColorGradeNode(NodeId{"grade.detached"});
  extra->AddMask(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}), 0);
  extra->AddMask(MakeMask(MaskId{"mask.linear"}, LinearGradientMaskSource{}), 1);
  const auto projected = EditorNodeGraphProjection::ProjectNode(*extra);
  EXPECT_EQ(projected.node_id, NodeId{"grade.detached"});
  EXPECT_EQ(projected.node_kind, EditorNodeKind::ColorGrade);
  ASSERT_EQ(projected.masks.size(), 2u);
  EXPECT_EQ(projected.masks[0].mask_id, MaskId{"mask.radial"});
  EXPECT_EQ(projected.masks[1].mask_id, MaskId{"mask.linear"});
}

TEST(EditorNodeGraphProjection, InvalidBackboneIsRejected) {
  EXPECT_THROW((void)EditorNodeGraphProjection::Build(PipelineDocument{}, 1),
               std::invalid_argument);
}

TEST(EditorNodeGraphProjection, MaskGroupsFollowBackboneDownstreamToUpstream) {
  auto document = CreateDefaultPipelineDocument();
  ASSERT_TRUE(AddCleanColorGrade(document, NodeId{"drt"}, NodeId{"grade.last"}).empty());
  ASSERT_TRUE(AddCleanColorGrade(document, NodeId{"grade.primary"}, NodeId{"grade.first"}).empty());

  const auto snapshot = EditorNodeGraphProjection::BuildMaskGroups(document);
  ASSERT_EQ(snapshot.groups.size(), 3u);
  EXPECT_EQ(snapshot.groups[0].node_id, NodeId{"grade.last"});
  EXPECT_EQ(snapshot.groups[1].node_id, NodeId{"grade.primary"});
  EXPECT_EQ(snapshot.groups[2].node_id, NodeId{"grade.first"});
}

TEST(EditorNodeGraphProjection, MaskGroupsIncludeGradesWithoutMasks) {
  auto document = CreateDefaultPipelineDocument();
  ASSERT_TRUE(AddCleanColorGrade(document, NodeId{"drt"}, NodeId{"grade.empty"}).empty());
  document.PrimaryGrade()->AddMask(MakeMask(MaskId{"mask.one"}, RadialMaskSource{}), 0);

  const auto snapshot = EditorNodeGraphProjection::BuildMaskGroups(document);
  ASSERT_EQ(snapshot.groups.size(), 2u);
  EXPECT_EQ(snapshot.groups[0].node_id, NodeId{"grade.empty"});
  EXPECT_TRUE(snapshot.groups[0].masks.empty());
  EXPECT_EQ(snapshot.groups[1].node_id, NodeId{"grade.primary"});
  ASSERT_EQ(snapshot.groups[1].masks.size(), 1u);
}

TEST(EditorNodeGraphProjection, MaskGroupsCarryExactNodeIdentityAndNames) {
  auto document = CreateDefaultPipelineDocument();
  ASSERT_TRUE(AddCleanColorGrade(document, NodeId{"drt"}, NodeId{"grade.b"}).empty());
  ASSERT_TRUE(RenameColorGrade(document, NodeId{"grade.primary"}, "Sky").empty());
  ASSERT_TRUE(RenameColorGrade(document, NodeId{"grade.b"}, "Sky").empty());
  ASSERT_TRUE(AddCleanColorGrade(document, NodeId{"grade.primary"}, NodeId{"grade.top"}).empty());

  const auto snapshot = EditorNodeGraphProjection::BuildMaskGroups(document);
  ASSERT_EQ(snapshot.groups.size(), 3u);
  // Order reverses the backbone, not names: the downstream grade sits on top
  // and the two grades sharing the display name keep their distinct NodeIds.
  EXPECT_EQ(snapshot.groups[0].node_id, NodeId{"grade.b"});
  EXPECT_EQ(snapshot.groups[0].display_name, "Sky");
  EXPECT_EQ(snapshot.groups[1].node_id, NodeId{"grade.primary"});
  EXPECT_EQ(snapshot.groups[1].display_name, "Sky");
  EXPECT_EQ(snapshot.groups[2].node_id, NodeId{"grade.top"});
  EXPECT_EQ(snapshot.groups[2].display_name, "Color Grade 3");
}

TEST(EditorNodeGraphProjection, MaskGroupRowsKeyMasksByNodeAndMaskId) {
  auto  document = CreateDefaultPipelineDocument();
  auto* grade    = document.PrimaryGrade();
  ASSERT_NE(grade, nullptr);
  auto radial         = MakeMask(MaskId{"mask.radial"}, RadialMaskSource{});
  radial.display_name = "Vignette";
  radial.enabled      = false;
  radial.opacity      = 0.45F;
  grade->AddMask(std::move(radial), 0);
  grade->AddMask(MakeMask(MaskId{"mask.linear"}, LinearGradientMaskSource{}), 1);
  ASSERT_TRUE(AddCleanColorGrade(document, NodeId{"drt"}, NodeId{"grade.two"}).empty());
  auto* second = dynamic_cast<ColorGradeNodeModel*>(document.Graph().FindNode(NodeId{"grade.two"}));
  ASSERT_NE(second, nullptr);
  auto linear    = MakeMask(MaskId{"mask.other"}, LinearGradientMaskSource{});
  linear.opacity = 0.8F;
  second->AddMask(std::move(linear), 0);

  const auto snapshot = EditorNodeGraphProjection::BuildMaskGroups(document);
  ASSERT_EQ(snapshot.groups.size(), 2u);
  ASSERT_EQ(snapshot.groups[0].masks.size(), 1u);
  EXPECT_EQ(snapshot.groups[0].masks[0].node_id, NodeId{"grade.two"});
  EXPECT_EQ(snapshot.groups[0].masks[0].mask_id, MaskId{"mask.other"});
  ASSERT_EQ(snapshot.groups[1].masks.size(), 2u);
  const auto& first = snapshot.groups[1].masks[0];
  EXPECT_EQ(first.node_id, NodeId{"grade.primary"});
  EXPECT_EQ(first.mask_id, MaskId{"mask.radial"});
  EXPECT_EQ(first.source_kind, MaskSourceKind::Radial);
  EXPECT_EQ(first.display_name, "Vignette");
  EXPECT_FALSE(first.enabled);
  EXPECT_FLOAT_EQ(first.opacity, 0.45F);
  const auto& second_row = snapshot.groups[1].masks[1];
  EXPECT_EQ(second_row.mask_id, MaskId{"mask.linear"});
  EXPECT_EQ(second_row.source_kind, MaskSourceKind::LinearGradient);
  EXPECT_TRUE(second_row.enabled);
  EXPECT_FLOAT_EQ(second_row.opacity, 1.0F);
}

TEST(EditorNodeGraphProjection, MaskGroupsReportGradeEnabledState) {
  auto document = CreateDefaultPipelineDocument();
  ASSERT_TRUE(SetColorGradeEnabled(document, NodeId{"grade.primary"}, false).empty());

  const auto snapshot = EditorNodeGraphProjection::BuildMaskGroups(document);
  ASSERT_EQ(snapshot.groups.size(), 1u);
  EXPECT_FALSE(snapshot.groups[0].enabled);
}

TEST(EditorNodeGraphProjection, MaskGroupsListDetachedGradesAfterBackboneGroups) {
  auto document = CreateDefaultPipelineDocument();
  ASSERT_TRUE(AddCleanColorGrade(document, NodeId{"drt"}, NodeId{"grade.b"}).empty());
  document.Graph().AddNode(CreateCleanColorGradeNode(NodeId{"grade.detached"}));

  const auto snapshot = EditorNodeGraphProjection::BuildMaskGroups(document);
  ASSERT_EQ(snapshot.groups.size(), 3u);
  EXPECT_EQ(snapshot.groups[0].node_id, NodeId{"grade.b"});
  EXPECT_FALSE(snapshot.groups[0].detached);
  EXPECT_EQ(snapshot.groups[1].node_id, NodeId{"grade.primary"});
  EXPECT_FALSE(snapshot.groups[1].detached);
  EXPECT_EQ(snapshot.groups[2].node_id, NodeId{"grade.detached"});
  EXPECT_TRUE(snapshot.groups[2].detached);
}

TEST(EditorNodeGraphProjection, SnapshotListsDetachedGradesAfterTheBackboneWithFlags) {
  auto document = CreateDefaultPipelineDocument();
  document.Graph().AddNode(CreateCleanColorGradeNode(NodeId{"grade.detached"}));
  ASSERT_TRUE(SetColorGradeEnabled(document, NodeId{"grade.primary"}, false).empty());

  const auto snapshot = EditorNodeGraphProjection::Build(document, 4);
  ASSERT_EQ(snapshot.nodes.size(), 4u);
  EXPECT_EQ(snapshot.nodes[0].node_id, NodeId{"develop"});
  EXPECT_EQ(snapshot.nodes[1].node_id, NodeId{"grade.primary"});
  EXPECT_TRUE(snapshot.nodes[1].hidden);
  EXPECT_FALSE(snapshot.nodes[1].detached);
  EXPECT_EQ(snapshot.nodes[2].node_id, NodeId{"drt"});
  EXPECT_FALSE(snapshot.nodes[2].detached);
  EXPECT_EQ(snapshot.nodes[3].node_id, NodeId{"grade.detached"});
  EXPECT_TRUE(snapshot.nodes[3].detached);
  EXPECT_FALSE(snapshot.nodes[3].hidden);
  // Detached grades have no edge; the backbone edges are unchanged.
  ASSERT_EQ(snapshot.edges.size(), 2u);
}

TEST(EditorNodeGraphProjection, HiddenStateIsPartOfTheNodeProjection) {
  auto       document = CreateDefaultPipelineDocument();
  const auto visible  = EditorNodeGraphProjection::Build(document, 1);
  ASSERT_TRUE(SetColorGradeEnabled(document, NodeId{"grade.primary"}, false).empty());
  const auto hidden = EditorNodeGraphProjection::Build(document, 1);
  EXPECT_NE(hidden.nodes[1], visible.nodes[1]);
  EXPECT_TRUE(hidden.nodes[1].hidden);
  EXPECT_EQ(hidden.edges, visible.edges);
}

TEST(EditorNodeGraphProjection, MaskGroupParameterEditsDoNotRebuildGroupRows) {
  auto       document = CreateDefaultPipelineDocument();
  const auto before   = EditorNodeGraphProjection::BuildMaskGroups(document);
  auto*      exposure = dynamic_cast<ExposureModel*>(
      document.PrimaryGrade()->FindAdjustmentByType(type_ids::Exposure()));
  ASSERT_NE(exposure, nullptr);
  exposure->SetValue(4.0f);

  const auto after = EditorNodeGraphProjection::BuildMaskGroups(document);
  EXPECT_EQ(after, before);
}

TEST(EditorNodeGraphProjection, MaskGroupsInvalidBackboneIsRejected) {
  EXPECT_THROW((void)EditorNodeGraphProjection::BuildMaskGroups(PipelineDocument{}),
               std::invalid_argument);
}

}  // namespace altraw
