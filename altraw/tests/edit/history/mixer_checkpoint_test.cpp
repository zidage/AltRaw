//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <exception>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/scene_topology.hpp"
#include "edit/history/edit_commit.hpp"
#include "edit/history/pipeline_document_checkpoint.hpp"
#include "json.hpp"
#include "type/hash_type.hpp"

namespace altraw {
namespace {
using Json = nlohmann::json;

auto Edge(const char* from, const char* to, const char* input = "image") -> Json {
  return {{"from", {from, "image"}}, {"to", {to, input}}};
}

/// The inner split is the primary Grade. The outer split is Develop. Store consumers
/// first and reverse the two inputs in edge storage relative to their declarations.
auto NestedScene() -> Json {
  auto  scene = CreateDefaultPipelineDocument().ToJson();
  auto& nodes = scene["nodes"];
  nodes.push_back({{"id", "outer"},
                   {"type", "alcedo.node.layer_mixer"},
                   {"inputs", {"z.look", "a.skin"}},
                   {"mode", "soft_light"}});
  nodes.push_back(
      {{"id", "inner"}, {"type", "alcedo.node.parallel_mixer"}, {"inputs", {"z.eye", "a.face"}}});
  for (const auto* id : {"eye", "face", "look"}) {
    nodes.push_back(ColorGradeNodeModel::MakeDefault(NodeId{id})->ToJson());
  }
  scene["next_color_grade_name_number"] = 17;
  scene["edges"]                        = {Edge("outer", "drt"),
                                           Edge("inner", "outer", "a.skin"),
                                           Edge("look", "outer", "z.look"),
                                           Edge("face", "inner", "a.face"),
                                           Edge("eye", "inner", "z.eye"),
                                           Edge("grade.primary", "eye"),
                                           Edge("grade.primary", "face"),
                                           Edge("develop", "grade.primary"),
                                           Edge("develop", "look")};
  return scene;
}

auto Checkpoint(const PipelineDocument& doc) -> Json {
  const auto root = ComputeRootId(42, doc, std::nullopt);
  return EncodePipelineDocumentCheckpoint(root, std::nullopt, ComputeRootChainHash(root), doc);
}

TEST(SceneMixer, ReopenPreservesPortIdentityAndOrder) {
  auto scene = NestedScene();
  for (int i = 0; i < 3; ++i) {
    auto& edges = scene["edges"];
    std::rotate(edges.begin(), edges.begin() + 1, edges.end());
    const auto original = PipelineDocument::FromJson(scene);
    const auto stored   = Checkpoint(original);
    const auto opened   = DecodePipelineDocumentCheckpoint(Json::parse(stored.dump()));
    const auto frozen   = opened.document.Freeze();
    EXPECT_EQ(frozen->ToJson().dump(), scene.dump());
    EXPECT_EQ(ClonePipelineDocument(*frozen).ToJson(), scene);
    EXPECT_EQ(Checkpoint(*frozen).dump(), stored.dump());
    EXPECT_EQ(frozen->NextColorGradeNameNumber(), 17u);
    EXPECT_EQ(frozen->DefaultGradeId(), NodeId{"grade.primary"});
    ASSERT_NE(frozen->PrimaryGrade(), nullptr);
    EXPECT_EQ(frozen->PrimaryGrade()->Id(), frozen->DefaultGradeId());
    const auto& graph = frozen->Graph();
    const auto* layer = dynamic_cast<const MixerNodeModel*>(graph.FindNode("outer"));
    ASSERT_NE(layer, nullptr);
    EXPECT_EQ(layer->Mode(), LayerMode::SoftLight);
    EXPECT_EQ(layer->InputPorts()[0].id, PortId{"z.look"});
    EXPECT_EQ(layer->InputPorts()[1].id, PortId{"a.skin"});
    std::vector<NodeId> producers;
    VisitSceneInputs(graph, *layer,
                     [&](const GraphEdge& edge) { producers.push_back(edge.from_node); });
    EXPECT_EQ(producers, (std::vector<NodeId>{NodeId{"look"}, NodeId{"inner"}}));
    EXPECT_EQ(std::get<GraphValueId>(ResolveMixerSplit(graph, NodeId{"inner"})),
              (GraphValueId{NodeId{"grade.primary"}, PortId{"image"}}));
    EXPECT_EQ(std::get<GraphValueId>(ResolveMixerSplit(graph, NodeId{"outer"})),
              (GraphValueId{NodeId{"develop"}, PortId{"image"}}));
    EXPECT_EQ(ColorGradesOnImageBackbone(*frozen).size(), 4u);
  }
}

TEST(SceneMixer, PrimaryLookupUsesDeclaredInputOrderWhenNoGradeHasTheDefaultName) {
  auto scene                = NestedScene();
  scene["nodes"][1]["id"]   = "base";
  scene["default_grade_id"] = nullptr;
  scene["edges"][5]         = Edge("base", "eye");
  scene["edges"][6]         = Edge("base", "face");
  scene["edges"][7]         = Edge("develop", "base");
  scene["nodes"][3]["inputs"].push_back("third");
  scene["edges"].push_back(Edge("develop", "outer", "third"));
  const auto doc = PipelineDocument::FromJson(scene);
  ASSERT_NE(doc.PrimaryGrade(), nullptr);
  EXPECT_EQ(doc.PrimaryGrade()->Id(), NodeId{"look"});
  EXPECT_TRUE(doc.DefaultGradeId().Empty());
  EXPECT_EQ(std::get<GraphValueId>(ResolveMixerSplit(doc.Graph(), NodeId{"outer"})),
            (GraphValueId{NodeId{"develop"}, PortId{"image"}}));
  std::swap(scene["nodes"][3]["inputs"][0], scene["nodes"][3]["inputs"][1]);
  const auto reordered = PipelineDocument::FromJson(scene);
  ASSERT_NE(reordered.PrimaryGrade(), nullptr);
  EXPECT_EQ(reordered.PrimaryGrade()->Id(), NodeId{"base"});
  EXPECT_NE(ComputeRootId(42, doc, std::nullopt), ComputeRootId(42, reordered, std::nullopt));
}

TEST(SceneMixer, InvalidMixerCannotReplaceDocument) {
  const auto valid      = NestedScene();
  auto       live       = PipelineDocument::FromJson(valid);
  const auto saved      = Checkpoint(live);
  auto       checkpoint = DecodePipelineDocumentCheckpoint(saved);
  const auto reject     = [&](const char* diagnostic, auto corrupt) {
    SCOPED_TRACE(diagnostic);
    auto candidate = saved;
    corrupt(candidate["pipeline_document"]);
    const auto check = [&](auto read) {
      try {
        read();
        FAIL() << "Accepted invalid scene";
      } catch (const std::exception& e) {
        EXPECT_NE(std::string{e.what()}.find(diagnostic), std::string::npos) << e.what();
      }
    };
    check([&] { live = PipelineDocument::FromJson(candidate["pipeline_document"]); });
    check([&] { checkpoint = DecodePipelineDocumentCheckpoint(candidate); });
    EXPECT_EQ(live.ToJson(), valid);
    EXPECT_EQ(
        EncodePipelineDocumentCheckpoint(checkpoint.root_id, checkpoint.head_commit_hash,
                                             checkpoint.transaction_chain_hash, checkpoint.document),
        saved);
  };
  for (const auto* field :
       {"masks", "mix", "adjustments", "enabled", "display_name", "outputs", "unknown"}) {
    reject(field, [&](Json& j) { j["nodes"][3][field] = nullptr; });
  }
  reject("mode", [](Json& j) { j["nodes"][3].erase("mode"); });
  reject("mode", [](Json& j) { j["nodes"][3]["mode"] = "Normal"; });
  reject("mode", [](Json& j) { j["nodes"][3]["mode"] = 1; });
  reject("mode", [](Json& j) { j["nodes"][4]["mode"] = "color"; });
  reject("type", [](Json& j) { j["nodes"][3]["type"] = "alcedo.node.unknown"; });
  reject("inputs", [](Json& j) { j["nodes"][3].erase("inputs"); });
  reject("inputs", [](Json& j) { j["nodes"][3]["inputs"] = "left"; });
  reject("inputs", [](Json& j) { j["nodes"][3]["inputs"] = {"single"}; });
  reject("inputs[1]", [](Json& j) { j["nodes"][3]["inputs"][1] = ""; });
  reject("inputs[1]", [](Json& j) { j["nodes"][3]["inputs"][1] = 4; });
  reject("z.look", [](Json& j) { j["nodes"][3]["inputs"][1] = "z.look"; });
  reject("grade.primary", [](Json& j) { j["nodes"][3]["id"] = "grade.primary"; });
  reject("outer", [](Json& j) { j["default_grade_id"] = "outer"; });
  reject("outer/a.skin", [](Json& j) { j["edges"].erase(1); });
  reject("outer/a.skin", [](Json& j) { j["edges"].push_back(Edge("face", "outer", "a.skin")); });
  reject("outer.bad", [](Json& j) { j["edges"][1]["to"][1] = "bad"; });
  reject("outer/a.skin", [](Json& j) { j["edges"][1]["from"][1] = "mask"; });
  reject("outer/a.skin", [](Json& j) { j["edges"][1]["from"][1] = "unknown"; });
  reject("inner/z.eye", [](Json& j) { j["edges"][5] = Edge("outer", "eye"); });
  reject("outer", [](Json& j) {
    j["edges"][0] = Edge("inner", "drt");
    j["edges"][2] = Edge("develop", "outer", "z.look");
    j["edges"].erase(8);
  });
  reject("repeated branch tip", [](Json& j) {
    j["edges"][2] = Edge("inner", "outer", "z.look");
    j["edges"].erase(8);
  });
  // An inner branch cannot also be the other tip of its parent.
  reject("shares eye", [](Json& j) {
    j["edges"][2] = Edge("eye", "outer", "z.look");
    j["edges"].erase(8);
  });
  // A third branch changes the nearest common output. Two siblings now share a Grade after it.
  reject("shares grade.primary", [](Json& j) {
    j["nodes"][4]["inputs"].push_back("extra");
    j["edges"].push_back(Edge("develop", "inner", "extra"));
  });
}

TEST(SceneMixer, SerialDocumentsKeepCanonicalBytes) {
  // Captured from the serial reader and writer before Mixer support.
  const auto doc     = CreateDefaultPipelineDocument();
  const auto encoded = EncodePipelineRootState(42, doc, std::nullopt);
  const auto root    = DecodePipelineRootState(Json::parse(encoded.dump()));
  EXPECT_EQ(EncodePipelineRootState(root.element_id, root.document, root.raw_color_context).dump(),
            encoded.dump());
  const auto id = ComputeRootId(root.element_id, root.document, root.raw_color_context);
  EXPECT_EQ(id.ToString(), "1b587aee33d01c2daf191a77973ef635");
  const auto cp = Checkpoint(root.document).dump();
  EXPECT_EQ(Hash128::Compute(cp.data(), cp.size()).ToString(), "1c8cfb1ac7a03ac51952fe830c6f4629");
  const auto opened = DecodePipelineDocumentCheckpoint(Json::parse(cp));
  EXPECT_EQ(opened.root_id, id);
  EXPECT_EQ(Checkpoint(opened.document).dump(), cp);
}

}  // namespace
}  // namespace altraw
