//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"

namespace altraw::test {

/// Extend a default document with a direct input, a nested group and a serial sky branch.
inline void AddLandscapeLayers(PipelineDocument& doc) {
  auto& graph = doc.Graph();
  doc.PrimaryGrade()->SetDisplayName("Balance");
  const PortId image{"image"};
  graph.Disconnect(NodeId{"grade.primary"}, image, NodeId{"drt"}, image);
  for (auto name : {"Sky", "Cloud detail", "Landscape", "Ridge", "Lake"}) {
    auto grade = CreateCleanColorGradeNode(NodeId{name});
    grade->SetDisplayName(name);
    graph.AddNode(std::move(grade));
  }
  graph.AddNode(std::make_unique<MixerNodeModel>(
      NodeId{"inner"}, std::vector{PortId{"ridge"}, PortId{"lake"}}, std::nullopt));
  graph.AddNode(std::make_unique<MixerNodeModel>(
      NodeId{"outer"}, std::vector{PortId{"direct"}, PortId{"land"}, PortId{"sky"}},
      LayerMode::Normal));
  auto connect = [&](const char* from, const char* to, const char* port = "image") {
    graph.Connect(NodeId{from}, image, NodeId{to}, PortId{port});
  };
  connect("grade.primary", "Sky");
  connect("Sky", "Cloud detail");
  connect("grade.primary", "Landscape");
  connect("Landscape", "Ridge");
  connect("Landscape", "Lake");
  connect("Lake", "inner", "lake");
  connect("Ridge", "inner", "ridge");
  connect("Cloud detail", "outer", "sky");
  connect("inner", "outer", "land");
  connect("grade.primary", "outer", "direct");
  connect("outer", "drt");
}
}  // namespace altraw::test
