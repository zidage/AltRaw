//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/mixer_edit.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "app/pipeline_history_applier.hpp"
#include "edit/graph/pipeline_graph_commands.hpp"
#include "support/mixer_edit_support.hpp"

namespace altraw {
namespace {

const NodeId kMix{"mix"};
using test::ImageEdge;
using test::MixerPorts;
using Direction = PipelineEditApplyDirection;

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
