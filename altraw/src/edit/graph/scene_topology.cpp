//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/graph/scene_topology.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <utility>

#include "edit/operators/models/builtin_type_ids.hpp"

namespace altraw {
namespace {

using Neighbors = std::map<NodeId, std::vector<const NodeId*>>;

auto Reachable(const NodeId& start, const Neighbors& neighbors) -> std::set<NodeId> {
  std::set<NodeId>           seen;
  std::vector<const NodeId*> pending{&start};
  while (!pending.empty()) {
    const auto& current = *pending.back();
    pending.pop_back();
    if (!seen.insert(current).second) continue;
    if (const auto it = neighbors.find(current); it != neighbors.end()) {
      pending.insert(pending.end(), it->second.begin(), it->second.end());
    }
  }
  return seen;
}

}  // namespace

void VisitSceneInputs(const PipelineGraph& graph, const INodeModel& node,
                      const std::function<void(const GraphEdge&)>& visit) {
  for (const auto& port : node.InputPorts()) {
    if (port.data_type != PortDataType::SceneImage) continue;
    for (const auto& edge : graph.Edges()) {
      if (edge.to_node == node.Id() && edge.to_port == port.id) visit(edge);
    }
  }
}

auto ValidateSceneTopology(const PipelineGraph& graph) -> std::vector<GraphValidationError> {
  const INodeModel* develop = nullptr;
  const INodeModel* drt     = nullptr;
  Neighbors         upstream, downstream;
  for (const auto& node : graph.Nodes()) {
    if (node->Type() == type_ids::DevelopNode()) develop = node.get();
    if (node->Type() == type_ids::DrtNode()) drt = node.get();
    VisitSceneInputs(graph, *node, [&](const GraphEdge& edge) {
      upstream[edge.to_node].push_back(&edge.from_node);
      downstream[edge.from_node].push_back(&edge.to_node);
    });
  }
  if (!develop || !drt) {
    return {{GraphValidationCode::BrokenImageBackbone, "Scene requires Develop and DRT"}};
  }

  const auto                        from_develop = Reachable(develop->Id(), downstream);
  const auto                        to_drt       = Reachable(drt->Id(), upstream);
  std::vector<GraphValidationError> errors;
  for (const auto& node : graph.Nodes()) {
    const auto& id = node->Id();
    if (from_develop.contains(id) && to_drt.contains(id)) continue;
    if (graph.IsDetachedColorGrade(id)) continue;
    const auto code = node->Type() == type_ids::ColorGradeNode()
                          ? GraphValidationCode::ColorGradeNotOnImageBackbone
                          : GraphValidationCode::BrokenImageBackbone;
    errors.push_back({code, "No Develop to DRT path through " + std::string{id.Value()}, id});
  }
  return errors;
}

auto ConnectedSceneNodeIds(const PipelineGraph& graph) -> std::vector<NodeId> {
  if (!graph.Validate().empty() || !ValidateSceneTopology(graph).empty()) return {};
  // Postorder gives a stable upstream-first order even when two inputs share a producer.
  std::vector<std::pair<const INodeModel*, bool>> stack;
  for (const auto& node : graph.Nodes()) {
    if (node->Type() == type_ids::DrtNode()) stack.emplace_back(node.get(), false);
  }
  std::set<NodeId>    seen;
  std::vector<NodeId> order;
  while (!stack.empty()) {
    const auto [node, expanded] = stack.back();
    stack.pop_back();
    if (expanded) {
      order.push_back(node->Id());
      continue;
    }
    if (!seen.insert(node->Id()).second) continue;
    stack.emplace_back(node, true);
    const auto first = stack.size();
    VisitSceneInputs(graph, *node, [&](const GraphEdge& edge) {
      stack.emplace_back(graph.FindNode(edge.from_node), false);
    });
    std::reverse(stack.begin() + first, stack.end());
  }
  return order;
}

}  // namespace altraw
