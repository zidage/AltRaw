//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <stdexcept>
#include <string>
#include <utility>

#include "edit/graph/pipeline_document.hpp"
#include "edit/history/pipeline_edit_batch.hpp"
#include "json.hpp"

namespace altraw {
namespace {

auto GraphBatch(const NodeGraphTopologyChange& change) -> PipelineEditBatch {
  return PipelineEditBatch::Make(PipelineEditOperationKind::EditNodeGraph, {change},
                                 "history.operation.edit_node_graph");
}

TEST(SceneMixer, TopologyBatchesPreserveBothKindsAndRejectMalformedStoredNodes) {
  for (const bool layer : {false, true}) {
    nlohmann::json mixer{{"id", "face"},
                         {"type", layer ? "alcedo.node.layer_mixer" : "alcedo.node.parallel_mixer"},
                         {"inputs", {"z.look", "a.skin"}}};
    if (layer) mixer["mode"] = "difference";
    for (const bool insert : {false, true}) {
      NodeGraphTopologyChange change;
      if (insert)
        change.inserted_nodes.push_back({mixer, 3});
      else
        change.removed_nodes.push_back({mixer, 3});
      auto       encoded = GraphBatch(change).CanonicalJSON();
      const auto bytes   = encoded.dump();
      const auto decoded = PipelineEditBatch::FromJSON(nlohmann::json::parse(bytes));
      EXPECT_EQ(decoded.CanonicalJSON().dump(), bytes);
      EXPECT_EQ(std::get<NodeGraphTopologyChange>(decoded.changes.at(0)), change);
      auto& node = encoded["changes"][0][insert ? "inserted_nodes" : "removed_nodes"][0]["node"];
      EXPECT_EQ(node, mixer);
      for (const auto* field : {"masks", "adjustments", "display_name", "mix", "mode"}) {
        node        = mixer;
        node[field] = "bogus";
        EXPECT_THROW((void)PipelineEditBatch::FromJSON(encoded), std::exception);
      }
      node           = mixer;
      node["inputs"] = {"same", "same"};
      EXPECT_THROW((void)PipelineEditBatch::FromJSON(encoded), std::exception);
      node = CreateDefaultPipelineDocument().Develop()->ToJson();
      EXPECT_THROW((void)PipelineEditBatch::FromJSON(encoded), std::runtime_error);
      node         = mixer;
      node["type"] = "unknown";
      EXPECT_THROW((void)PipelineEditBatch::FromJSON(encoded), std::runtime_error);
    }
    NodeGraphTopologyChange removal;
    removal.removed_nodes.push_back({mixer, 3});
    removal.removed_default_grade_id = NodeId{"face"};
    EXPECT_THROW((void)GraphBatch(removal), std::runtime_error);
  }
}

TEST(SceneMixer, ReplacementRequiresTwoDifferentMixerValuesAtTheSameIndex) {
  const nlohmann::json parallel{
      {"id", "face"}, {"type", "alcedo.node.parallel_mixer"}, {"inputs", {"left", "right"}}};
  const nlohmann::json    layer{{"id", "face"},
                                {"type", "alcedo.node.layer_mixer"},
                                {"inputs", {"left", "right"}},
                                {"mode", "normal"}};
  NodeGraphTopologyChange change;
  change.removed_nodes.push_back({parallel, 3});
  change.inserted_nodes.push_back({layer, 3});
  auto       encoded = GraphBatch(change).CanonicalJSON();
  const auto decoded = PipelineEditBatch::FromJSON(encoded);
  EXPECT_EQ(std::get<NodeGraphTopologyChange>(decoded.changes.front()), change);
  auto& item               = encoded["changes"][0]["inserted_nodes"][0];
  item["final_node_index"] = 4;
  EXPECT_THROW((void)PipelineEditBatch::FromJSON(encoded), std::runtime_error);
  item["final_node_index"] = 3;
  item["node"]             = parallel;
  EXPECT_THROW((void)PipelineEditBatch::FromJSON(encoded), std::runtime_error);
  auto  grade  = CreateDefaultPipelineDocument().PrimaryGrade()->ToJson();
  auto& before = change.removed_nodes.front().node;
  auto& after  = change.inserted_nodes.front().node;
  before       = grade;
  after["id"]  = grade.at("id");
  EXPECT_THROW((void)GraphBatch(change), std::runtime_error);
  std::swap(before, after);
  EXPECT_THROW((void)GraphBatch(change), std::runtime_error);
  before                = grade;
  after["display_name"] = "Another name";
  EXPECT_THROW((void)GraphBatch(change), std::runtime_error);
}

TEST(SceneMixer, GradeOnlyOperationsRejectMixerBeforeReadingGradeFields) {
  AddColorGradeChange add;
  add.node_id        = NodeId{"face"};
  add.predecessor_id = NodeId{"grade.primary"};
  add.successor_id   = NodeId{"drt"};
  add.incoming_edge  = {add.predecessor_id, PortId{"image"}, add.node_id, PortId{"image"}};
  add.outgoing_edge  = {add.node_id, PortId{"image"}, add.successor_id, PortId{"image"}};
  add.node = {{"id", "face"}, {"type", "alcedo.node.parallel_mixer"}, {"inputs", {"a", "b"}}};
  try {
    (void)PipelineEditBatch::Make(PipelineEditOperationKind::AddColorGrade, {add}, "add");
    FAIL() << "Grade insertion accepted a Mixer";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string{error.what()}.find("expected Color Grade type"), std::string::npos);
  }
}

}  // namespace
}  // namespace altraw
