//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/graph/pipeline_graph.hpp"

#include <algorithm>
#include <map>
#include <queue>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

#include "edit/graph/copy_on_write.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/graph/scene_topology.hpp"
#include "edit/graph/topology_position.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"

namespace altraw {

void PipelineGraph::AddNode(std::unique_ptr<INodeModel> node) {
  if (node == nullptr || node->Id().Empty()) {
    throw std::invalid_argument("AddNode requires a node with an ID");
  }
  if (std::as_const(*this).FindNode(node->Id()) != nullptr) {
    throw std::invalid_argument("Duplicate node id: " + std::string{node->Id().Value()});
  }
  nodes_.push_back(std::move(node));
}

void PipelineGraph::Connect(NodeId from_node, PortId from_port, NodeId to_node, PortId to_port) {
  edges_.push_back(GraphEdge{std::move(from_node), std::move(from_port), std::move(to_node),
                             std::move(to_port)});
}

void PipelineGraph::Disconnect(const NodeId& from_node, const PortId& from_port,
                                 const NodeId& to_node, const PortId& to_port) {
  const auto it = std::find_if(edges_.begin(), edges_.end(), [&](const GraphEdge& edge) {
    return edge.from_node == from_node && edge.from_port == from_port && edge.to_node == to_node &&
           edge.to_port == to_port;
  });
  if (it != edges_.end()) {
    edges_.erase(it);
  }
}

void PipelineGraph::RemoveNode(const NodeId& id) {
  if (std::as_const(*this).FindNode(id) == nullptr) {
    throw std::invalid_argument("Unknown node: " + std::string{id.Value()});
  }
  edges_.erase(std::remove_if(edges_.begin(), edges_.end(),
                              [&id](const GraphEdge& edge) {
                                return edge.from_node == id || edge.to_node == id;
                              }),
               edges_.end());
  nodes_.erase(std::remove_if(nodes_.begin(), nodes_.end(),
                              [&id](const std::shared_ptr<const INodeModel>& node) {
                                return node->Id() == id;
                              }),
               nodes_.end());
}

auto PipelineGraph::NodeIndex(const NodeId& id) const -> std::size_t {
  for (std::size_t index = 0; index < nodes_.size(); ++index) {
    if (nodes_[index]->Id() == id) {
      return index;
    }
  }
  return nodes_.size();
}

auto PipelineGraph::FindNode(const NodeId& id) -> INodeModel* {
  const auto index = NodeIndex(id);
  if (index == nodes_.size()) {
    return nullptr;
  }
  return &UnshareForWrite(nodes_[index], [](const INodeModel& node) { return node.Clone(); });
}

auto PipelineGraph::ApplyBackboneEdit(const std::vector<GraphEdge>& disconnected,
                                      std::vector<GraphEdge>        connected,
                                      std::unique_ptr<INodeModel> inserted, const NodeId& removed)
    -> std::vector<GraphValidationError> {
  const auto& graph = std::as_const(*this);
  if ((inserted && (!removed.Empty() || graph.FindNode(inserted->Id()))) ||
      (!removed.Empty() && !graph.FindNode(removed))) {
    throw std::invalid_argument("Invalid backbone node insertion/removal");
  }
  for (const auto& edge : disconnected) {
    if (std::count(edges_.begin(), edges_.end(), edge) != 1) {
      return {{GraphValidationCode::BrokenImageBackbone, "Expected one exact edge to disconnect",
               edge.to_node}};
    }
  }
  std::vector<std::pair<std::size_t, GraphEdge>> retained;
  for (std::size_t i = 0; i < edges_.size(); ++i) {
    const auto& edge = edges_[i];
    if ((!removed.Empty() && (edge.from_node == removed || edge.to_node == removed)) ||
        std::any_of(disconnected.begin(), disconnected.end(),
                    [&](const auto& other) { return edge == other; })) {
      retained.emplace_back(i, edge);
    }
  }
  // Reserve both forward and restoration capacity before changing any live state.
  edges_.reserve(edges_.size() + connected.size());
  nodes_.reserve(nodes_.size() + (inserted ? 1 : 0));
  const auto                  removed_index = static_cast<std::size_t>(std::distance(
      nodes_.begin(), std::find_if(nodes_.begin(), nodes_.end(),
                                                    [&](const auto& node) { return node->Id() == removed; })));
  std::shared_ptr<const INodeModel> retained_node;
  std::shared_ptr<const INodeModel> new_node   = std::move(inserted);
  const bool                        has_insert = new_node != nullptr;
  for (auto it = retained.rbegin(); it != retained.rend(); ++it) {
    edges_.erase(edges_.begin() + it->first);
  }
  const auto kept_edge_count = edges_.size();
  for (auto& edge : connected) edges_.push_back(std::move(edge));
  if (has_insert) nodes_.push_back(std::move(new_node));
  if (!removed.Empty()) {
    retained_node = std::move(nodes_[removed_index]);
    nodes_.erase(nodes_.begin() + removed_index);
  }
  const auto restore = [&] {
    edges_.resize(kept_edge_count);
    for (auto& [index, edge] : retained) {
      edges_.insert(edges_.begin() + index, std::move(edge));
    }
    if (has_insert) nodes_.pop_back();
    if (retained_node) {
      nodes_.insert(nodes_.begin() + removed_index, std::move(retained_node));
    }
  };
  try {
    auto errors   = Validate();
    auto backbone = ValidateImageBackbone();
    errors.insert(errors.end(), backbone.begin(), backbone.end());
    if (!errors.empty()) restore();
    return errors;
  } catch (...) {
    restore();
    throw;
  }
}

auto PipelineGraph::CheckTopologyDelta(const std::vector<TopologyNodeRemoval>&   removed,
                                       std::vector<TopologyNodeInsertion>        inserted,
                                       const std::vector<TopologyEdgeRemoval>&   disconnected,
                                       const std::vector<TopologyEdgeInsertion>& connected) const
    -> std::vector<GraphValidationError> {
  PipelineGraph candidate(*this);
  return candidate.ApplyTopologyDelta(removed, std::move(inserted), disconnected, connected);
}

auto PipelineGraph::ApplyTopologyDelta(const std::vector<TopologyNodeRemoval>&   removed_nodes,
                                       std::vector<TopologyNodeInsertion>        inserted_nodes,
                                       const std::vector<TopologyEdgeRemoval>&   disconnected_edges,
                                       const std::vector<TopologyEdgeInsertion>& connected_edges,
                                       TopologyDeltaStepHook                     after_step,
                                       std::vector<std::shared_ptr<const INodeModel>>* discarded_nodes)
    -> std::vector<GraphValidationError> {
  auto error = [](std::string message) {
    return std::vector<GraphValidationError>{
        {GraphValidationCode::InvalidNodeValue, std::move(message)}};
  };
  auto matches = [](const GraphEdge& lhs, const GraphEdge& rhs) { return lhs == rhs; };

  std::vector<char> remove_node(nodes_.size(), 0);
  for (const auto& removal : removed_nodes) {
    if (removal.original_index >= nodes_.size() || nodes_[removal.original_index] == nullptr ||
        nodes_[removal.original_index]->Id() != removal.id) {
      return error("Topology delta removed node does not match the live graph");
    }
    if (remove_node[removal.original_index] != 0) {
      return error("Topology delta removes the same node index twice");
    }
    remove_node[removal.original_index] = 1;
  }

  std::vector<char> remove_edge(edges_.size(), 0);
  for (const auto& removal : disconnected_edges) {
    if (removal.original_index >= edges_.size() ||
        !matches(edges_[removal.original_index], removal.edge)) {
      return error("Topology delta disconnected edge does not match the live graph");
    }
    if (remove_edge[removal.original_index] != 0) {
      return error("Topology delta disconnects the same edge index twice");
    }
    remove_edge[removal.original_index] = 1;
  }

  std::set<NodeId> inserted_ids;
  for (const auto& insertion : inserted_nodes) {
    if (insertion.node == nullptr) {
      return error("Topology delta inserted node is null");
    }
    const auto& id = insertion.node->Id();
    if (id.Empty() || !inserted_ids.insert(id).second) return error("Invalid inserted node ID");
    bool        replacing_removed = false;
    for (const auto& removal : removed_nodes) {
      if (removal.id == id) {
        const auto* before =
            dynamic_cast<const MixerNodeModel*>(nodes_[removal.original_index].get());
        const auto* after = dynamic_cast<const MixerNodeModel*>(insertion.node.get());
        if (!before || !after ||
            !RetainsMixerPosition(
                removal.original_index, insertion.final_index, removed_nodes, inserted_nodes,
                [](const auto& item) { return std::pair{item.original_index, item.id}; },
                [](const auto& item) {
                  return std::pair{item.final_index, item.node ? item.node->Id() : NodeId{}};
                }) ||
            before->ToJson() == after->ToJson()) {
          return error("Only a changed Mixer can replace a node at its original index");
        }
        replacing_removed = true;
        break;
      }
    }
    if (!replacing_removed && std::as_const(*this).FindNode(id) != nullptr) {
      return error("Topology delta inserted NodeId already exists");
    }
  }

  const auto remaining_edge_count = edges_.size() - disconnected_edges.size();
  const auto remaining_node_count = nodes_.size() - removed_nodes.size();
  for (const auto& insertion : connected_edges) {
    const bool exists = std::any_of(edges_.begin(), edges_.end(), [&](const GraphEdge& edge) {
      return matches(edge, insertion.edge);
    });
    const bool disconnecting =
        std::any_of(disconnected_edges.begin(), disconnected_edges.end(),
                    [&](const TopologyEdgeRemoval& item) { return matches(item.edge, insertion.edge); });
    if (exists && !disconnecting) {
      return error("Topology delta connected edge already exists");
    }
  }

  auto sorted_disconnected = disconnected_edges;
  std::sort(sorted_disconnected.begin(), sorted_disconnected.end(),
            [](const auto& lhs, const auto& rhs) { return lhs.original_index > rhs.original_index; });
  auto sorted_removed = removed_nodes;
  std::sort(sorted_removed.begin(), sorted_removed.end(),
            [](const auto& lhs, const auto& rhs) { return lhs.original_index > rhs.original_index; });
  auto sorted_inserted = std::move(inserted_nodes);
  std::sort(sorted_inserted.begin(), sorted_inserted.end(),
            [](const auto& lhs, const auto& rhs) { return lhs.final_index < rhs.final_index; });
  auto sorted_connected = connected_edges;
  std::sort(sorted_connected.begin(), sorted_connected.end(),
            [](const auto& lhs, const auto& rhs) { return lhs.final_index < rhs.final_index; });

  const auto invalid_indices = [](const auto& items, std::size_t kept) {
    for (std::size_t i = 0; i < items.size(); ++i) {
      if (items[i].final_index > kept + i ||
          (i && items[i].final_index == items[i - 1].final_index))
        return true;
    }
    return false;
  };
  if (invalid_indices(sorted_inserted, remaining_node_count) ||
      invalid_indices(sorted_connected, remaining_edge_count)) {
    return error("Topology delta requires distinct final indices within the result");
  }

  nodes_.reserve(nodes_.size() + sorted_inserted.size());
  edges_.reserve(edges_.size() + sorted_connected.size());
  std::vector<std::pair<std::size_t, GraphEdge>> held_edges;
  held_edges.reserve(sorted_disconnected.size());
  std::vector<std::pair<std::size_t, std::shared_ptr<const INodeModel>>> held_nodes;
  held_nodes.reserve(sorted_removed.size());
  std::vector<std::size_t> inserted_at;
  inserted_at.reserve(sorted_inserted.size());
  std::vector<std::size_t> connected_at;
  connected_at.reserve(sorted_connected.size());

  auto restore = [&] {
    for (auto it = connected_at.rbegin(); it != connected_at.rend(); ++it) {
      if (*it < edges_.size()) {
        edges_.erase(edges_.begin() + static_cast<std::ptrdiff_t>(*it));
      }
    }
    for (auto it = inserted_at.rbegin(); it != inserted_at.rend(); ++it) {
      if (*it < nodes_.size()) {
        nodes_.erase(nodes_.begin() + static_cast<std::ptrdiff_t>(*it));
      }
    }
    std::sort(held_nodes.begin(), held_nodes.end(),
              [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
    for (auto& [index, node] : held_nodes) {
      nodes_.insert(nodes_.begin() + static_cast<std::ptrdiff_t>(index), std::move(node));
    }
    std::sort(held_edges.begin(), held_edges.end(),
              [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
    for (auto& [index, edge] : held_edges) {
      edges_.insert(edges_.begin() + static_cast<std::ptrdiff_t>(index), std::move(edge));
    }
  };

  auto run_step = [&](std::string_view step, std::size_t index) {
    if (after_step) {
      after_step(step, index);
    }
  };

  try {
    for (const auto& removal : sorted_disconnected) {
      held_edges.emplace_back(removal.original_index, edges_[removal.original_index]);
      edges_.erase(edges_.begin() + static_cast<std::ptrdiff_t>(removal.original_index));
      run_step("disconnect", removal.original_index);
    }
    for (const auto& removal : sorted_removed) {
      held_nodes.emplace_back(removal.original_index, std::move(nodes_[removal.original_index]));
      nodes_.erase(nodes_.begin() + static_cast<std::ptrdiff_t>(removal.original_index));
      run_step("remove_node", removal.original_index);
    }
    for (auto& insertion : sorted_inserted) {
      nodes_.insert(nodes_.begin() + static_cast<std::ptrdiff_t>(insertion.final_index),
                    std::move(insertion.node));
      inserted_at.push_back(insertion.final_index);
      run_step("insert_node", insertion.final_index);
    }
    for (auto& insertion : sorted_connected) {
      edges_.insert(edges_.begin() + static_cast<std::ptrdiff_t>(insertion.final_index),
                    std::move(insertion.edge));
      connected_at.push_back(insertion.final_index);
      run_step("connect", insertion.final_index);
    }

    auto errors   = Validate();
    auto backbone = ValidateImageBackbone();
    errors.insert(errors.end(), backbone.begin(), backbone.end());
    run_step("validate", 0);
    if (!errors.empty()) {
      restore();
      return errors;
    }
    if (discarded_nodes != nullptr) {
      discarded_nodes->clear();
      discarded_nodes->reserve(held_nodes.size());
      for (auto& [index, node] : held_nodes) {
        discarded_nodes->push_back(std::move(node));
      }
    }
    return {};
  } catch (...) {
    restore();
    throw;
  }
}

auto PipelineGraph::FindNode(const NodeId& id) const -> const INodeModel* {
  const auto index = NodeIndex(id);
  return index == nodes_.size() ? nullptr : nodes_[index].get();
}

auto PipelineGraph::FindNode(std::string_view id) -> INodeModel* {
  return FindNode(NodeId{std::string{id}});
}

auto PipelineGraph::FindNode(std::string_view id) const -> const INodeModel* {
  return FindNode(NodeId{std::string{id}});
}

auto PipelineGraph::FindPort(const INodeModel& node, const PortId& id, bool input) const
    -> const PortDescriptor* {
  const auto ports = input ? node.InputPorts() : node.OutputPorts();
  for (const auto& port : ports) {
    if (port.id == id) {
      return &port;
    }
  }
  return nullptr;
}

namespace {
auto SortNodes(const PipelineGraph& graph) -> std::vector<NodeId> {
  std::map<NodeId, std::size_t>                degree;
  std::map<NodeId, std::vector<const NodeId*>> readers;
  for (const auto& node : graph.Nodes()) degree.emplace(node->Id(), 0);
  for (const auto& edge : graph.Edges()) {
    if (!degree.contains(edge.from_node) || !degree.contains(edge.to_node)) continue;
    readers[edge.from_node].push_back(&edge.to_node);
    ++degree.at(edge.to_node);
  }
  std::queue<NodeId> ready;
  for (const auto& node : graph.Nodes()) {
    if (!degree.at(node->Id())) ready.push(node->Id());
  }
  std::vector<NodeId> order;
  while (!ready.empty()) {
    order.push_back(ready.front());
    ready.pop();
    for (const auto* next : readers[order.back()]) {
      if (--degree.at(*next) == 0) ready.push(*next);
    }
  }
  return order;
}
}  // namespace

auto PipelineGraph::Validate() const -> std::vector<GraphValidationError> {
  std::vector<GraphValidationError> errors;
  int develop_count = 0;
  int drt_count     = 0;
  for (const auto& node : nodes_) {
    if (node->Type() == type_ids::DevelopNode()) {
      ++develop_count;
    }
    if (node->Type() == type_ids::DrtNode()) {
      ++drt_count;
    }
  }
  if (develop_count == 0) {
    errors.push_back({GraphValidationCode::MissingDevelopEndpoint, "Graph needs one Develop node"});
  } else if (develop_count > 1) {
    errors.push_back(
        {GraphValidationCode::MultipleDevelopEndpoints, "Graph has more than one Develop node"});
  }
  if (drt_count == 0) {
    errors.push_back({GraphValidationCode::MissingDrtEndpoint, "Graph needs one DRT node"});
  } else if (drt_count > 1) {
    errors.push_back({GraphValidationCode::MultipleDrtEndpoints, "Graph has more than one DRT node"});
  }

  std::map<std::pair<NodeId, PortId>, int> incoming_count;
  for (const auto& edge : edges_) {
    const auto* from = FindNode(edge.from_node);
    const auto* to   = FindNode(edge.to_node);
    if (from == nullptr) {
      errors.push_back({GraphValidationCode::UnknownNode,
                        "Unknown from node: " + std::string{edge.from_node.Value()} + "." +
                            std::string{edge.from_port.Value()} + " for " +
                            std::string{edge.to_node.Value()} + "." +
                            std::string{edge.to_port.Value()},
                        edge.to_node});
      continue;
    }
    if (to == nullptr) {
      errors.push_back({GraphValidationCode::UnknownNode,
                        "Unknown to node: " + std::string{edge.to_node.Value()}});
      continue;
    }
    const auto* from_port = FindPort(*from, edge.from_port, false);
    const auto* to_port   = FindPort(*to, edge.to_port, true);
    if (from_port == nullptr) {
      errors.push_back({GraphValidationCode::UnknownPort,
                        "Unknown output port: " + std::string{edge.from_node.Value()} + "." +
                            std::string{edge.from_port.Value()} + " for " +
                            std::string{edge.to_node.Value()} + "/" +
                            std::string{edge.to_port.Value()},
                        edge.from_node});
      continue;
    }
    if (to_port == nullptr) {
      errors.push_back({GraphValidationCode::UnknownPort,
                        "Unknown input port: " + std::string{edge.to_node.Value()} + "." +
                            std::string{edge.to_port.Value()},
                        edge.to_node});
      continue;
    }
    if (from_port->data_type != to_port->data_type) {
      errors.push_back({GraphValidationCode::PortTypeMismatch,
                        "Port type mismatch: " + std::string{from->Id().Value()} + "." +
                            std::string{from_port->id.Value()} + " -> " +
                            std::string{to->Id().Value()} + "." + std::string{to_port->id.Value()},
                        edge.to_node});
    }
    ++incoming_count[{edge.to_node, edge.to_port}];
  }

  for (const auto& node : nodes_) {
    for (const auto& port : node->InputPorts()) {
      const std::string key = std::string{node->Id().Value()} + "/" + std::string{port.id.Value()};
      const int         count = incoming_count[{node->Id(), port.id}];
      if (port.required && count == 0 && !IsDetachedColorGrade(node->Id())) {
        errors.push_back({GraphValidationCode::MissingRequiredInput,
                          "Missing required input: " + key, node->Id()});
      }
      if (count > 1) {
        errors.push_back(
            {GraphValidationCode::MultipleInputsOnPort, "Multiple inputs on " + key, node->Id()});
      }
    }
  }

  const auto order = SortNodes(*this);
  if (order.size() != nodes_.size()) {
    // Readers downstream of the cycle can also remain unsorted. Report blocked inputs.
    const std::set<NodeId> sorted(order.begin(), order.end());
    std::string            message = "PipelineGraph contains a cycle blocking";
    for (const auto& edge : edges_) {
      if (!sorted.contains(edge.from_node) && !sorted.contains(edge.to_node)) {
        message +=
            " " + std::string{edge.to_node.Value()} + "/" + std::string{edge.to_port.Value()};
      }
    }
    errors.push_back({GraphValidationCode::Cycle, std::move(message)});
  }
  return errors;
}

auto PipelineGraph::IsDetachedColorGrade(const NodeId& id) const -> bool {
  const auto* node = FindNode(id);
  if (node == nullptr || node->Type() != type_ids::ColorGradeNode()) {
    return false;
  }
  return std::none_of(edges_.begin(), edges_.end(), [&](const GraphEdge& edge) {
    return edge.from_node == id || edge.to_node == id;
  });
}

auto PipelineGraph::DetachedColorGradeNodeIds() const -> std::vector<NodeId> {
  std::vector<NodeId> ids;
  for (const auto& node : nodes_) {
    if (IsDetachedColorGrade(node->Id())) {
      ids.push_back(node->Id());
    }
  }
  return ids;
}

auto PipelineGraph::ImageBackboneNodeIds() const -> std::vector<NodeId> {
  auto order = ConnectedSceneNodeIds(*this);
  // In a connected DAG, a split or a join needs at least one extra edge.
  if (order.size() != edges_.size() + 1) return {};
  return order;
}

auto PipelineGraph::ValidateImageBackbone() const -> std::vector<GraphValidationError> {
  return ValidateSceneTopology(*this);
}

auto PipelineGraph::TopologicalOrder() const -> std::vector<NodeId> {
  if (!Validate().empty()) throw std::runtime_error("TopologicalOrder requires a valid graph");
  return SortNodes(*this);
}

}  // namespace altraw
