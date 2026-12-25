//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/graph/mixer_node_model.hpp"

#include <gtest/gtest.h>

#include <array>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/scene_topology.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"

namespace altraw {
namespace {

TEST(SceneMixer, OnlyLayerHasAModeAndAllModesRoundTrip) {
  const std::array modes{std::pair{"normal", LayerMode::Normal},
                         std::pair{"color", LayerMode::Color},
                         std::pair{"luminosity", LayerMode::Luminosity},
                         std::pair{"multiply", LayerMode::Multiply},
                         std::pair{"add", LayerMode::Add},
                         std::pair{"screen", LayerMode::Screen},
                         std::pair{"soft_light", LayerMode::SoftLight},
                         std::pair{"difference", LayerMode::Difference}};
  nlohmann::json   json{
        {"id", "face"}, {"type", "alcedo.node.parallel_mixer"}, {"inputs", {"z", "a", "v"}}};
  const auto parallel = MixerNodeModel::FromJson(json);
  EXPECT_EQ(parallel->Type(), type_ids::ParallelMixerNode());
  EXPECT_EQ(parallel->DisplayName(), "Parallel Mixer");
  EXPECT_FALSE(parallel->Mode());
  EXPECT_EQ(parallel->ToJson(), json);
  json["mode"] = "normal";
  EXPECT_THROW((void)ReadSceneNode(json), std::runtime_error);
  json["type"] = "alcedo.node.layer_mixer";
  for (const auto& [key, mode] : modes) {
    SCOPED_TRACE(key);
    json["mode"]     = key;
    const auto layer = MixerNodeModel::FromJson(json);
    EXPECT_EQ(layer->Type(), type_ids::LayerMixerNode());
    EXPECT_EQ(layer->DisplayName(), "Layer Mixer");
    EXPECT_EQ(layer->Mode(), mode);
    EXPECT_EQ(layer->Clone()->ToJson(), json);
    const auto ports = layer->InputPorts();
    ASSERT_EQ(ports.size(), 3u);
    EXPECT_EQ(ports.data(), layer->InputPorts().data());
    for (std::size_t i = 0; i < ports.size(); ++i) {
      EXPECT_EQ(ports[i].id.Value(), json["inputs"][i].get<std::string>());
      EXPECT_EQ(ports[i].data_type, PortDataType::SceneImage);
      EXPECT_TRUE(ports[i].required);
    }
    ASSERT_EQ(layer->OutputPorts().size(), 1u);
    EXPECT_EQ(layer->OutputPorts()[0].id, PortId{"image"});
    EXPECT_EQ(layer->OutputPorts()[0].data_type, PortDataType::SceneImage);
  }
}

TEST(SceneMixer, InvalidModelValuesCannotCreatePortsOrSelectAnotherMode) {
  const std::vector<PortId> ports{PortId{"left"}, PortId{"right"}};
  EXPECT_THROW(MixerNodeModel(NodeId{}, ports, std::nullopt), std::invalid_argument);
  EXPECT_THROW(MixerNodeModel(NodeId{"m"}, ports, static_cast<LayerMode>(99)),
               std::invalid_argument);
  for (const auto* name : {"", "image", "mask", "left"}) {
    EXPECT_THROW(MixerNodeModel(NodeId{"m"}, {PortId{"left"}, PortId{name}}, LayerMode::Normal),
                 std::invalid_argument);
  }
}

/// A Grade can be the direct reference even when it is hidden. A downstream group may
/// use that first join as its own reference.
TEST(SceneMixer, DirectReferenceSurvivesVisibilityAndNestedJoins) {
  auto doc = CreateDefaultPipelineDocument();
  doc.PrimaryGrade()->SetEnabled(false);
  auto& graph = doc.Graph();
  graph.Disconnect(NodeId{"grade.primary"}, PortId{"image"}, NodeId{"drt"}, PortId{"image"});
  std::string reference = "grade.primary";
  for (const auto* id : {"first", "second"}) {
    const std::string tip = std::string{id} + ".tip";
    graph.AddNode(ColorGradeNodeModel::MakeDefault(NodeId{tip}));
    graph.AddNode(std::make_unique<MixerNodeModel>(
        NodeId{id}, std::vector<PortId>{PortId{"tip"}, PortId{"ref"}}, std::nullopt));
    graph.Connect(NodeId{reference}, PortId{"image"}, NodeId{tip}, PortId{"image"});
    graph.Connect(NodeId{reference}, PortId{"image"}, NodeId{id}, PortId{"ref"});
    graph.Connect(NodeId{tip}, PortId{"image"}, NodeId{id}, PortId{"tip"});
    reference = id;
  }
  graph.Connect(NodeId{"second"}, PortId{"image"}, NodeId{"drt"}, PortId{"image"});
  const auto  frozen = doc.Freeze();
  const auto& saved  = frozen->Graph();
  const auto* first  = saved.FindNode("first");
  ASSERT_NE(first, nullptr);
  EXPECT_EQ(std::as_const(graph).FindNode("first"), first);
  EXPECT_EQ(std::get<GraphValueId>(ResolveMixerSplit(saved, NodeId{"first"})),
            (GraphValueId{NodeId{"grade.primary"}, PortId{"image"}}));
  EXPECT_EQ(std::get<GraphValueId>(ResolveMixerSplit(saved, NodeId{"second"})),
            (GraphValueId{NodeId{"first"}, PortId{"image"}}));
  EXPECT_NE(graph.FindNode("first"), first);
  graph.RemoveNode(NodeId{"first"});
  EXPECT_EQ(saved.FindNode("first"), first);
  EXPECT_EQ(first->InputPorts()[0].id, PortId{"tip"});
  EXPECT_TRUE(saved.ValidateImageBackbone().empty());
  EXPECT_EQ(std::get<GraphValidationError>(ResolveMixerSplit(saved, NodeId{"missing"})).code,
            GraphValidationCode::UnknownNode);
  EXPECT_EQ(std::get<GraphValidationError>(ResolveMixerSplit(saved, NodeId{"grade.primary"})).code,
            GraphValidationCode::InvalidNodeValue);
  EXPECT_EQ(std::get<GraphValidationError>(ResolveMixerSplit(graph, NodeId{"second"})).code,
            GraphValidationCode::MissingRequiredInput);
}

}  // namespace
}  // namespace altraw
