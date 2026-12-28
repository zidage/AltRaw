//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <stdexcept>
#include <vector>

#include "../../support/scene_join.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/pipeline_graph_commands.hpp"
#include "edit/graph/scene_topology.hpp"

namespace altraw {

namespace {

auto HasCode(const std::vector<GraphValidationError>& errors, GraphValidationCode code) -> bool {
  for (const auto& error : errors) {
    if (error.code == code) {
      return true;
    }
  }
  return false;
}

}  // namespace

TEST(GpuDagModelGraph, PipelineGraphRejectsCycle) {
  auto document = CreateDefaultPipelineDocument();
  document.Graph().AddNode(ColorGradeNodeModel::MakeDefault(NodeId{"grade.b"}));
  document.Graph().Connect(NodeId{"grade.primary"}, PortId{"image"}, NodeId{"grade.b"},
                           PortId{"image"});
  document.Graph().Connect(NodeId{"grade.b"}, PortId{"image"}, NodeId{"grade.primary"},
                           PortId{"image"});
  const auto errors = document.Graph().Validate();
  EXPECT_TRUE(HasCode(errors, GraphValidationCode::Cycle));
  EXPECT_THROW(
      {
        const auto order = document.Graph().TopologicalOrder();
        (void)order;
      },
      std::runtime_error);
}

TEST(GpuDagModelGraph, PipelineGraphRejectsDisplayImageConnectedToSceneInput) {
  auto document = CreateDefaultPipelineDocument();
  document.Graph().Connect(NodeId{"drt"}, PortId{"display"}, NodeId{"grade.primary"},
                           PortId{"image"});
  const auto errors = document.Graph().Validate();
  EXPECT_TRUE(HasCode(errors, GraphValidationCode::PortTypeMismatch));
}

TEST(GpuDagModelGraph, PipelineGraphRejectsUnknownMaskPortOnColorGrade) {
  auto document = CreateDefaultPipelineDocument();
  document.Graph().Connect(NodeId{"develop"}, PortId{"image"}, NodeId{"grade.primary"},
                           PortId{"mask"});
  const auto errors = document.Graph().Validate();
  EXPECT_TRUE(HasCode(errors, GraphValidationCode::UnknownPort));
}

TEST(GpuDagModelGraph, DefaultDocumentSatisfiesImageBackbone) {
  const auto document = CreateDefaultPipelineDocument();
  EXPECT_TRUE(document.Graph().Validate().empty());
  EXPECT_TRUE(document.Graph().ValidateImageBackbone().empty());
  const auto path = document.Graph().ImageBackboneNodeIds();
  ASSERT_EQ(path.size(), 3u);
  EXPECT_EQ(path[0], NodeId{"develop"});
  EXPECT_EQ(path[1], NodeId{"grade.primary"});
  EXPECT_EQ(path[2], NodeId{"drt"});
}

TEST(GpuDagModelGraph, DetachedColorGradeWithNoEdgeIsValidAndOffTheBackbone) {
  auto document = CreateDefaultPipelineDocument();
  document.Graph().AddNode(ColorGradeNodeModel::MakeDefault(NodeId{"grade.off"}));
  EXPECT_TRUE(document.Graph().Validate().empty());
  EXPECT_TRUE(document.Graph().ValidateImageBackbone().empty());
  EXPECT_TRUE(document.Graph().IsDetachedColorGrade(NodeId{"grade.off"}));
  EXPECT_FALSE(document.Graph().IsDetachedColorGrade(NodeId{"grade.primary"}));
  EXPECT_FALSE(document.Graph().IsDetachedColorGrade(NodeId{"develop"}));
  EXPECT_EQ(document.Graph().DetachedColorGradeNodeIds(), std::vector<NodeId>{NodeId{"grade.off"}});
  EXPECT_EQ(document.Graph().ImageBackboneNodeIds(),
            (std::vector<NodeId>{NodeId{"develop"}, NodeId{"grade.primary"}, NodeId{"drt"}}));
}

TEST(GpuDagModelGraph, HalfConnectedColorGradesStayInvalid) {
  auto document = CreateDefaultPipelineDocument();
  document.Graph().AddNode(ColorGradeNodeModel::MakeDefault(NodeId{"grade.half"}));
  // grade.primary keeps only its incoming edge; grade.half gets only an outgoing edge.
  document.Graph().Disconnect(NodeId{"grade.primary"}, PortId{"image"}, NodeId{"drt"},
                              PortId{"image"});
  document.Graph().Connect(NodeId{"grade.half"}, PortId{"image"}, NodeId{"drt"}, PortId{"image"});
  EXPECT_FALSE(document.Graph().IsDetachedColorGrade(NodeId{"grade.half"}));
  EXPECT_FALSE(document.Graph().IsDetachedColorGrade(NodeId{"grade.primary"}));
  EXPECT_TRUE(document.Graph().DetachedColorGradeNodeIds().empty());
  EXPECT_TRUE(HasCode(document.Graph().Validate(), GraphValidationCode::MissingRequiredInput));
  EXPECT_TRUE(HasCode(document.Graph().ValidateImageBackbone(),
                      GraphValidationCode::BrokenImageBackbone));
}

TEST(GpuDagModelGraph, ConnectedColorGradeOffTheBackboneIsReported) {
  auto document = CreateDefaultPipelineDocument();
  document.Graph().AddNode(ColorGradeNodeModel::MakeDefault(NodeId{"grade.loop"}));
  // An edge on the node itself keeps it off the Develop-to-DRT path without detaching it.
  document.Graph().Connect(NodeId{"grade.loop"}, PortId{"image"}, NodeId{"grade.loop"},
                           PortId{"image"});
  EXPECT_FALSE(document.Graph().IsDetachedColorGrade(NodeId{"grade.loop"}));
  EXPECT_TRUE(HasCode(document.Graph().ValidateImageBackbone(),
                      GraphValidationCode::ColorGradeNotOnImageBackbone));
}

TEST(GpuDagModelGraph, OpenBranchReportsTheReaderThatCannotReachDrt) {
  auto document = CreateDefaultPipelineDocument();
  document.Graph().AddNode(ColorGradeNodeModel::MakeDefault(NodeId{"grade.b"}));
  document.Graph().Connect(NodeId{"grade.primary"}, PortId{"image"}, NodeId{"grade.b"},
                           PortId{"image"});
  EXPECT_TRUE(document.Graph().Validate().empty());
  const auto errors = document.Graph().ValidateImageBackbone();
  ASSERT_EQ(errors.size(), 1u);
  EXPECT_EQ(errors.front().code, GraphValidationCode::ColorGradeNotOnImageBackbone);
  EXPECT_EQ(errors.front().node_id, NodeId{"grade.b"});
}

TEST(GpuDagModelGraph, SharedOutputAcceptsDistinctReaders) {
  for (const bool reverse : {false, true}) {
    const auto  document = test::JoinedDocument(reverse);
    const auto& graph    = document.Graph();
    ASSERT_TRUE(graph.Validate().empty());
    EXPECT_TRUE(ValidateSceneTopology(graph).empty());
    EXPECT_TRUE(graph.ImageBackboneNodeIds().empty());
    const NodeId first{reverse ? "right" : "left"}, second{reverse ? "left" : "right"};
    EXPECT_EQ(ConnectedSceneNodeIds(graph),
              (std::vector<NodeId>{NodeId{"develop"}, NodeId{"grade.primary"}, first, second,
                                   NodeId{"join"}, NodeId{"drt"}}));
    const auto grades = ColorGradesOnImageBackbone(document);
    ASSERT_EQ(grades.size(), 3u);
    EXPECT_EQ(grades[1]->Id(), first);
    EXPECT_EQ(grades[2]->Id(), second);
    std::vector<GraphEdge> inputs;
    VisitSceneInputs(graph, *graph.FindNode("join"),
                     [&](const GraphEdge& edge) { inputs.push_back(edge); });
    ASSERT_EQ(inputs.size(), 2u);
    EXPECT_EQ(inputs[0].from_node, first);
    EXPECT_EQ(inputs[0].to_port, PortId{reverse ? "layer" : "base"});
    EXPECT_EQ(inputs[1].from_node, second);
    EXPECT_THROW((void)document.ToJson(), std::runtime_error);
  }
}

TEST(GpuDagModelGraph, RepeatedProducerOnTwoPortsIsValidButNodeOnlyMoveIsAmbiguous) {
  auto         document = test::JoinedDocument();
  auto&        graph    = document.Graph();
  const NodeId left{"left"}, join{"join"};
  graph.Connect(left, PortId{"image"}, join, PortId{"extra"});
  ASSERT_TRUE(graph.Validate().empty());
  ASSERT_TRUE(ValidateSceneTopology(graph).empty());
  const auto edges    = graph.Edges();
  const auto revision = document.TopologyRevision();
  EXPECT_EQ(FindSceneImageEdge(graph, left, join), nullptr);
  EXPECT_FALSE(ReconnectColorGrade(document, NodeId{"right"}, left, join).empty());
  EXPECT_FALSE(RemoveColorGradeAndBridge(document, left).empty());
  EXPECT_FALSE(AddCleanColorGrade(document, join, NodeId{"new"}).empty());
  EXPECT_EQ(graph.Edges(), edges);
  EXPECT_EQ(document.TopologyRevision(), revision);
  graph.Connect(NodeId{"right"}, PortId{"image"}, join, PortId{"extra"});
  EXPECT_TRUE(HasCode(graph.Validate(), GraphValidationCode::MultipleInputsOnPort));
}

TEST(GpuDagModelGraph, MoveKeepsTheNamedDestinationAndTheOtherBranch) {
  auto         document = test::JoinedDocument();
  const auto&  graph    = document.Graph();
  const auto   frozen   = document.Freeze();
  const NodeId drt{"drt"}, join{"join"}, moved{"moved"}, left{"left"};
  ASSERT_TRUE(AddCleanColorGrade(document, drt, moved).empty());
  ASSERT_TRUE(ReconnectColorGrade(document, moved, left, join).empty());
  const auto* input = FindSceneImagePredecessor(graph, drt);
  ASSERT_NE(input, nullptr);
  EXPECT_EQ(input->from_port, PortId{"result"});
  const auto* output = FindSceneImageSuccessor(graph, moved);
  ASSERT_NE(output, nullptr);
  EXPECT_EQ(output->to_port, PortId{"base"});
  const auto* sibling = FindSceneImageSuccessor(graph, NodeId{"right"});
  ASSERT_NE(sibling, nullptr);
  EXPECT_EQ(sibling->to_port, PortId{"layer"});
  EXPECT_EQ(graph.FindNode("right"), frozen->Graph().FindNode("right"));
  EXPECT_EQ(frozen->Graph().FindNode(moved), nullptr);
}

TEST(GpuDagModelGraph, InvalidPortLeavesGraphUnchanged) {
  auto       document = test::JoinedDocument();
  auto&      graph    = document.Graph();
  const auto frozen   = document.Freeze();
  auto       invalid  = graph.Edges().back();
  invalid.to_port     = PortId{"missing"};
  const auto errors   = graph.ApplyTopologyDelta(
      {}, {}, {{graph.Edges().back(), graph.Edges().size() - 1}}, {{invalid, 0}});
  ASSERT_FALSE(errors.empty());
  EXPECT_EQ(errors.front().code, GraphValidationCode::UnknownPort);
  EXPECT_EQ(errors.front().node_id, NodeId{"join"});
  EXPECT_NE(errors.front().message.find("missing"), std::string::npos);
  EXPECT_EQ(graph.Edges(), frozen->Graph().Edges());
  EXPECT_EQ(graph.Nodes(), frozen->Graph().Nodes());
}

TEST(GpuDagModelGraph, DisconnectedIslandCannotBecomeAnImplicitPrimaryGrade) {
  auto document = CreateDefaultPipelineDocument();
  ASSERT_TRUE(RemoveColorGradeAndBridge(document, NodeId{"grade.primary"}).empty());
  auto& graph = document.Graph();
  graph.AddNode(CreateCleanColorGradeNode(NodeId{"unused"}));
  EXPECT_EQ(document.PrimaryGrade(), nullptr);
  ASSERT_TRUE(AddCleanColorGrade(document, NodeId{"drt"}, NodeId{"connected"}).empty());
  ASSERT_NE(document.PrimaryGrade(), nullptr);
  EXPECT_EQ(document.PrimaryGrade()->Id(), NodeId{"connected"});
  const auto json = document.ToJson();
  EXPECT_EQ(PipelineDocument::FromJson(json).ToJson(), json);
  graph.AddNode(CreateCleanColorGradeNode(NodeId{"island"}));
  graph.Connect(NodeId{"unused"}, PortId{"image"}, NodeId{"island"}, PortId{"image"});
  EXPECT_TRUE(
      HasCode(ValidateSceneTopology(graph), GraphValidationCode::ColorGradeNotOnImageBackbone));
  EXPECT_THROW((void)PipelineDocument::FromJson(document.ToJson()), std::runtime_error);
}

TEST(GpuDagModelGraph, DocumentReaderRejectsUnknownNodeTypePortAndOversizedVersion) {
  const auto original         = CreateDefaultPipelineDocument().ToJson();
  auto       invalid          = original;
  invalid["nodes"][1]["type"] = "unknown.join";
  EXPECT_THROW((void)PipelineDocument::FromJson(invalid), std::runtime_error);
  invalid                        = original;
  invalid["edges"][0]["from"][1] = "unknown";
  EXPECT_THROW((void)PipelineDocument::FromJson(invalid), std::runtime_error);
  invalid                   = original;
  invalid["format_version"] = (1ULL << 32) + kPipelineDocumentFormatVersion;
  EXPECT_THROW((void)PipelineDocument::FromJson(invalid), std::runtime_error);
}

}  // namespace altraw
