//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/graph/scene_topology.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>

#include "edit/graph/mixer_node_model.hpp"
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

using SceneInputs  = std::map<NodeId, std::vector<const GraphEdge*>>;
// For a Grade, the preceding output is its input. For a resolved Mixer it is its split.
using Predecessors = std::map<NodeId, GraphValueId>;

/// Resolve an inner group before any consumer. The two walks meet at the nearest common
/// output because each reduced path has one predecessor and strictly decreasing ranks.
auto ResolveGroup(const NodeId& id, const SceneInputs& inputs,
                  const std::map<NodeId, std::size_t>& ranks, Predecessors& previous)
    -> std::optional<GraphValidationError> {
  const auto& branches = inputs.at(id);
  const auto  error    = [&](const GraphEdge& edge, std::string reason) {
    return GraphValidationError{GraphValidationCode::BrokenImageBackbone,
                                "Mixer " + std::string{id.Value()} + "/" +
                                    std::string{edge.to_port.Value()} + ": " + reason,
                                id};
  };
  std::set<GraphValueId> tips;
  GraphValueId           split;
  for (const auto* edge : branches) {
    GraphValueId tip{edge->from_node, edge->from_port};
    if (!tips.insert(tip).second) return error(*edge, "repeated branch tip");
    if (tips.size() == 1) {
      split = std::move(tip);
      continue;
    }
    while (split != tip) {
      auto& later = ranks.at(split.producer) > ranks.at(tip.producer) ? split : tip;
      auto  it    = previous.find(later.producer);
      if (split.producer == tip.producer || it == previous.end()) {
        return error(*edge, "no unambiguous common output");
      }
      later = it->second;
    }
  }

  // Expand the original edges here. An input can reuse part of an inner group even when
  // the reduced paths do not intersect. Sharing inside just one branch is valid.
  std::map<NodeId, const GraphEdge*> owner;
  for (const auto* branch : branches) {
    std::vector<const GraphEdge*> pending{branch};
    while (!pending.empty()) {
      const auto* edge = pending.back();
      pending.pop_back();
      if (edge->from_node == split.producer && edge->from_port == split.output_port) continue;
      const auto [it, inserted] = owner.emplace(edge->from_node, branch);
      if (!inserted) {
        if (it->second != branch) {
          return error(*branch, "shares " + std::string{edge->from_node.Value()} +
                                    " after the split with " +
                                    std::string{it->second->to_port.Value()});
        }
        continue;
      }
      const auto upstream = inputs.find(edge->from_node);
      if (upstream == inputs.end()) return error(*branch, "path bypasses the split");
      pending.insert(pending.end(), upstream->second.begin(), upstream->second.end());
    }
  }
  previous.emplace(id, std::move(split));
  return std::nullopt;
}

/// Build traversal indices for this validation only. Keep the serial graph path unchanged.
auto ResolveGroups(const PipelineGraph& graph, Predecessors& previous)
    -> std::optional<GraphValidationError> {
  if (std::none_of(graph.Nodes().begin(), graph.Nodes().end(),
                   [](const auto& node) { return MixerNodeModel::IsMixer(node->Type().Text()); }))
    return std::nullopt;
  if (auto errors = graph.Validate(); !errors.empty()) return errors.front();
  SceneInputs inputs;
  for (const auto& node : graph.Nodes()) {
    VisitSceneInputs(graph, *node,
                     [&](const GraphEdge& edge) { inputs[node->Id()].push_back(&edge); });
  }
  std::map<NodeId, std::size_t> ranks;
  for (const auto& id : graph.TopologicalOrder()) {
    ranks.emplace(id, ranks.size());
    if (MixerNodeModel::IsMixer(graph.FindNode(id)->Type().Text())) {
      if (!inputs.contains(id) || inputs.at(id).size() < 2) {
        return GraphValidationError{GraphValidationCode::MissingRequiredInput,
                                    "Mixer " + std::string{id.Value()} + " requires two inputs",
                                    id};
      }
      if (auto error = ResolveGroup(id, inputs, ranks, previous)) return error;
    } else if (auto it = inputs.find(id); it != inputs.end() && it->second.size() == 1) {
      const auto& input = *it->second.front();
      previous.emplace(id, GraphValueId{input.from_node, input.from_port});
    }
  }
  return std::nullopt;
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

namespace {
auto CheckReachability(const PipelineGraph& graph) -> std::vector<GraphValidationError> {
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
}  // namespace

auto ValidateSceneTopology(const PipelineGraph& graph) -> std::vector<GraphValidationError> {
  if (auto errors = CheckReachability(graph); !errors.empty()) return errors;
  Predecessors previous;
  if (auto error = ResolveGroups(graph, previous)) return {*error};
  return {};
}

auto ResolveMixerSplit(const PipelineGraph& graph, const NodeId& mixer)
    -> std::variant<GraphValueId, GraphValidationError> {
  const auto* node = graph.FindNode(mixer);
  if (!node || !MixerNodeModel::IsMixer(node->Type().Text())) {
    return GraphValidationError{
        node ? GraphValidationCode::InvalidNodeValue : GraphValidationCode::UnknownNode,
        "Expected Mixer: " + std::string{mixer.Value()}, mixer};
  }
  Predecessors previous;
  if (auto error = ResolveGroups(graph, previous)) return *error;
  if (auto errors = CheckReachability(graph); !errors.empty()) return errors.front();
  return previous.at(mixer);
}

auto ConnectedSceneNodeIds(const PipelineGraph& graph) -> std::vector<NodeId> {
  return TraverseScene(graph).order;
}

auto TraverseScene(const PipelineGraph& graph) -> SceneTraversal {
  SceneTraversal scene;
  if (!graph.Validate().empty() || !CheckReachability(graph).empty() ||
      ResolveGroups(graph, scene.previous))
    return {};
  // Postorder gives a stable upstream-first order even when two inputs share a producer.
  std::vector<std::pair<const INodeModel*, bool>> stack;
  for (const auto& node : graph.Nodes()) {
    if (node->Type() == type_ids::DrtNode()) stack.emplace_back(node.get(), false);
  }
  std::set<NodeId>    seen;
  auto&               order = scene.order;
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
  return scene;
}

}  // namespace altraw
