//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/editor_node_graph_draft.hpp"

#include <algorithm>
#include <cstdint>
#include <random>
#include <set>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/scene_topology.hpp"

namespace altraw {
namespace {

auto MaxInsertedNameNumber(const std::map<NodeId, nlohmann::json>& inserted,
                           std::uint64_t                           base_number) -> std::uint64_t {
  std::uint64_t max_inserted = base_number;
  const auto    prefix       = std::string{"Color Grade "};
  for (const auto& [id, stored] : inserted) {
    (void)id;
    if (!stored.contains("display_name") || !stored.at("display_name").is_string()) {
      continue;
    }
    const auto name = stored.at("display_name").get<std::string>();
    if (name.rfind(prefix, 0) != 0) {
      continue;
    }
    try {
      const auto number = std::stoull(name.substr(prefix.size()));
      max_inserted      = std::max<std::uint64_t>(max_inserted, number + 1);
    } catch (...) {
    }
  }
  return max_inserted;
}

}  // namespace

auto EditorNodeGraphDraft::ImagePort() -> PortId { return PortId{"image"}; }

auto EditorNodeGraphDraft::EdgeKey(const EditorNodeEdgeProjection& edge) -> Binding {
  return {{edge.source_node_id, edge.source_port_id},
          {edge.destination_node_id, edge.destination_port_id}};
}

auto EditorNodeGraphDraft::EdgeKey(const PipelineSceneEdge& edge) -> Binding {
  return {{edge.from_node, edge.from_port}, {edge.to_node, edge.to_port}};
}

auto EditorNodeGraphDraft::ToSceneEdge(const EditorNodeEdgeProjection& edge) -> PipelineSceneEdge {
  return PipelineSceneEdge{edge.source_node_id, edge.source_port_id, edge.destination_node_id,
                           edge.destination_port_id};
}

auto EditorNodeGraphDraft::ToProjection(const PipelineSceneEdge& edge) -> EditorNodeEdgeProjection {
  return EditorNodeEdgeProjection{edge.from_node, edge.from_port, edge.to_node, edge.to_port};
}

template <class Map, class Key>
void EditorNodeGraphDraft::Remember(
    std::map<Key, std::optional<typename Map::mapped_type>>* prior, const Map& current,
    const Key& key) {
  if (prior->contains(key)) {
    return;
  }
  const auto it = current.find(key);
  if (it == current.end()) {
    prior->emplace(key, std::nullopt);
    return;
  }
  prior->emplace(key, it->second);
  if constexpr (std::is_same_v<typename Map::mapped_type, nlohmann::json>) {
    ++work_stats_.json_entry_copies;
  }
}

template <class Map, class Key>
void EditorNodeGraphDraft::RestoreMap(
    Map* current, const std::map<Key, std::optional<typename Map::mapped_type>>& prior) {
  for (const auto& [key, value] : prior) {
    if (!value.has_value()) {
      current->erase(key);
    } else {
      (*current)[key] = *value;
    }
  }
}

auto EditorNodeGraphDraft::FromDocument(const PipelineDocument& document)
    -> EditorNodeGraphDraft {
  EditorNodeGraphDraft draft;
  draft.base_default_grade_id_ = document.DefaultGradeId();
  draft.base_next_name_number_  = document.NextColorGradeNameNumber();
  draft.draft_next_name_number_ = draft.base_next_name_number_;
  const auto& graph             = document.Graph();
  draft.nodes_.reserve(graph.Nodes().size());
  for (std::size_t index = 0; index < graph.Nodes().size(); ++index) {
    const auto* node = graph.Nodes()[index].get();
    if (node == nullptr) {
      throw std::invalid_argument("Pipeline graph contains a null node");
    }
    auto projected = EditorNodeGraphProjection::ProjectNode(*node);
    draft.node_json_[projected.node_id]       = node->ToJson();
    draft.base_node_index_[projected.node_id] = index;
    draft.nodes_.push_back(std::move(projected));
  }
  draft.edges_.reserve(graph.Edges().size());
  draft.base_edges_.reserve(graph.Edges().size());
  for (std::size_t index = 0; index < graph.Edges().size(); ++index) {
    const auto& edge  = graph.Edges()[index];
    const auto  scene = PipelineSceneEdge{edge.from_node, edge.from_port, edge.to_node, edge.to_port};
    draft.base_edges_.push_back(scene);
    draft.base_edge_index_[EdgeKey(scene)] = index;
    draft.edges_.push_back(ToProjection(scene));
  }
  draft.RebuildIndexes();
  ++draft.work_stats_.validity_traversals;
  draft.submission_valid_ = draft.CheckConnections(nullptr, nullptr);
  return draft;
}

void EditorNodeGraphDraft::RebuildIndexes() {
  ++work_stats_.complete_index_rebuilds;
  node_index_.clear();
  outgoing_.clear();
  incoming_.clear();
  for (std::size_t index = 0; index < nodes_.size(); ++index) {
    const auto& id         = nodes_[index].node_id;
    node_index_[id]        = index;
    outgoing_.try_emplace(id);
    incoming_.try_emplace(id);
    work_stats_.index_entry_updates += 3;
  }
  for (const auto& edge : edges_) {
    if (edge.source_port_id != ImagePort() || !node_index_.contains(edge.source_node_id) ||
        !node_index_.contains(edge.destination_node_id)) {
      throw std::invalid_argument("Draft requires known scene endpoints and an image output");
    }
    const auto key = EdgeKey(edge);
    outgoing_.at(edge.source_node_id).insert(key.second);
    if (!incoming_.at(edge.destination_node_id)
             .emplace(edge.destination_port_id, key.first)
             .second) {
      throw std::invalid_argument("Draft input has more than one producer");
    }
    work_stats_.index_entry_updates += 2;
  }
}

auto EditorNodeGraphDraft::FindNode(const NodeId& node_id) const -> const EditorNodeProjection* {
  const auto it = node_index_.find(node_id);
  if (it == node_index_.end()) {
    return nullptr;
  }
  return &nodes_[it->second];
}

auto EditorNodeGraphDraft::NodeJson(const NodeId& node_id) const -> const nlohmann::json* {
  const auto it = node_json_.find(node_id);
  if (it == node_json_.end()) {
    return nullptr;
  }
  return &it->second;
}

auto EditorNodeGraphDraft::UnfinishedNodeIds() const -> std::vector<NodeId> {
  std::vector<NodeId> unfinished;
  if (!submission_valid_) (void)CheckConnections(&unfinished, nullptr);
  return unfinished;
}

auto EditorNodeGraphDraft::IsDetachedColorGrade(const EditorNodeProjection& node) const -> bool {
  return node.node_kind == EditorNodeKind::ColorGrade && outgoing_.at(node.node_id).empty() &&
         incoming_.at(node.node_id).empty();
}

auto EditorNodeGraphDraft::FindEdgeIndex(const Binding& key) const -> std::optional<std::size_t> {
  for (std::size_t index = 0; index < edges_.size(); ++index) {
    if (EdgeKey(edges_[index]) == key) {
      return index;
    }
  }
  return std::nullopt;
}

auto EditorNodeGraphDraft::MatchesBase(const PipelineDocument& document) const -> bool {
  const auto& graph = document.Graph();
  if (graph.Nodes().size() != base_node_index_.size() ||
      graph.Edges().size() != base_edges_.size() ||
      document.DefaultGradeId() != base_default_grade_id_ ||
      document.NextColorGradeNameNumber() != base_next_name_number_) {
    return false;
  }
  const bool changed = !DeltaEmpty();
  for (std::size_t index = 0; index < graph.Nodes().size(); ++index) {
    const auto* node = graph.Nodes()[index].get();
    if (node == nullptr) {
      return false;
    }
    const auto found = base_node_index_.find(node->Id());
    if (found == base_node_index_.end() || found->second != index) {
      return false;
    }
    // Compare with the bound payload. The draft can already have a different port order.
    if (dynamic_cast<const MixerNodeModel*>(node)) {
      const auto  removed = removed_.find(node->Id());
      const auto& base =
          removed == removed_.end() ? node_json_.at(node->Id()) : removed->second.json;
      const auto* projected = FindNode(node->Id());
      if (!projected || changed) {
        if (base != node->ToJson()) return false;
      } else if (projected->node_kind != EditorNodeGraphProjection::KindOf(*node) ||
                 !std::equal(projected->mixer_inputs.begin(), projected->mixer_inputs.end(),
                             node->InputPorts().begin(), node->InputPorts().end(),
                             [](const PortId& id, const auto& port) { return id == port.id; })) {
        return false;
      }
    } else if (const auto* projected = FindNode(node->Id());
               projected && projected->node_kind != EditorNodeGraphProjection::KindOf(*node)) {
      return false;
    }
  }
  for (std::size_t index = 0; index < graph.Edges().size(); ++index) {
    const auto& edge = graph.Edges()[index];
    if (!(base_edges_[index] ==
          PipelineSceneEdge{edge.from_node, edge.from_port, edge.to_node, edge.to_port})) {
      return false;
    }
  }
  return true;
}

void EditorNodeGraphDraft::BeginReversal() {
  reversal_                        = {};
  reversal_.valid                  = true;
  reversal_.prior_next_name_number = draft_next_name_number_;
  reversal_.prior_submission_valid = submission_valid_;
}

void EditorNodeGraphDraft::InsertNodeAt(std::size_t index, EditorNodeProjection node) {
  const auto id = node.node_id;
  nodes_.insert(nodes_.begin() + static_cast<std::ptrdiff_t>(index), std::move(node));
  ++work_stats_.node_entry_copies;
  for (auto& [nid, idx] : node_index_) {
    if (idx >= index) {
      ++idx;
      ++work_stats_.index_entry_updates;
    }
  }
  node_index_[id] = index;
  outgoing_.try_emplace(id);
  incoming_.try_emplace(id);
  work_stats_.index_entry_updates += 3;
}

void EditorNodeGraphDraft::EraseNodeAt(std::size_t index) {
  const auto id = nodes_[index].node_id;
  nodes_.erase(nodes_.begin() + static_cast<std::ptrdiff_t>(index));
  node_index_.erase(id);
  outgoing_.erase(id);
  incoming_.erase(id);
  for (auto& [nid, idx] : node_index_) {
    if (idx > index) {
      --idx;
      ++work_stats_.index_entry_updates;
    }
  }
}

void EditorNodeGraphDraft::InsertEdge(EditorNodeEdgeProjection edge) {
  InsertEdgeAt(edges_.size(), std::move(edge));
}

void EditorNodeGraphDraft::InsertEdgeAt(std::size_t index, EditorNodeEdgeProjection edge) {
  const auto key = EdgeKey(edge);
  outgoing_.at(edge.source_node_id).insert(key.second);
  incoming_.at(edge.destination_node_id).emplace(edge.destination_port_id, key.first);
  work_stats_.index_entry_updates += 2;
  ++work_stats_.edge_entry_copies;
  edges_.insert(edges_.begin() + static_cast<std::ptrdiff_t>(index), std::move(edge));
}

auto EditorNodeGraphDraft::RemoveEdgeByKey(const Binding& key) -> EditorNodeEdgeProjection {
  const auto index = FindEdgeIndex(key);
  if (!index.has_value()) {
    throw std::logic_error("Draft edge key is missing");
  }
  auto edge = edges_[*index];
  outgoing_.at(edge.source_node_id).erase(key.second);
  incoming_.at(edge.destination_node_id).erase(edge.destination_port_id);
  work_stats_.index_entry_updates += 2;
  ++work_stats_.edge_entry_copies;
  edges_.erase(edges_.begin() + static_cast<std::ptrdiff_t>(*index));
  return edge;
}

void EditorNodeGraphDraft::DisconnectDraftKeys(const std::vector<Binding>&   keys,
                                               EditorNodeGraphDraftMutation* mutation) {
  struct Pending {
    Binding     key;
    std::size_t index = 0;
  };
  std::vector<Pending> pending;
  pending.reserve(keys.size());
  for (const auto& key : keys) {
    const auto index = FindEdgeIndex(key);
    if (!index.has_value()) {
      continue;
    }
    pending.push_back(Pending{key, *index});
  }
  std::sort(pending.begin(), pending.end(),
            [](const Pending& lhs, const Pending& rhs) { return lhs.index > rhs.index; });
  for (const auto& item : pending) {
    auto edge = RemoveEdgeByKey(item.key);
    if (mutation != nullptr) {
      mutation->removed_edges.push_back(edge);
    }
    reversal_.removed_edge_indexes.push_back(item.index);
    reversal_.removed_edges.push_back(edge);
    Remember(&reversal_.prior_connected, connected_edge_, item.key);
    Remember(&reversal_.prior_disconnected, disconnected_, item.key);
    const auto connected = connected_edge_.find(item.key);
    if (connected != connected_edge_.end()) {
      connected_edge_.erase(connected);
    } else if (base_edge_index_.contains(item.key)) {
      disconnected_[item.key] =
          DisconnectedEdgeDelta{base_edge_index_.at(item.key), ToSceneEdge(edge)};
    }
  }
}

void EditorNodeGraphDraft::RestoreLastMutation() {
  if (!reversal_.valid) {
    return;
  }
  for (auto it = reversal_.added_edge_keys.rbegin(); it != reversal_.added_edge_keys.rend(); ++it) {
    (void)RemoveEdgeByKey(*it);
  }
  for (auto it = reversal_.added_node_ids.rbegin(); it != reversal_.added_node_ids.rend(); ++it) {
    const auto index = node_index_.at(*it);
    EraseNodeAt(index);
  }

  // Each removed index was captured on the list as it stood at the moment of
  // that removal, so reversing the removal order replays every insertion on
  // the same intermediate state it was captured against.
  for (std::size_t i = reversal_.removed_node_indexes.size(); i > 0; --i) {
    InsertNodeAt(reversal_.removed_node_indexes[i - 1], reversal_.removed_nodes[i - 1]);
  }
  for (std::size_t i = reversal_.removed_edge_indexes.size(); i > 0; --i) {
    InsertEdgeAt(reversal_.removed_edge_indexes[i - 1], reversal_.removed_edges[i - 1]);
  }

  for (auto& [id, prior] : reversal_.prior_mixers) {
    nodes_.at(node_index_.at(id)) = std::move(prior);
  }
  RestoreMap(&node_json_, reversal_.prior_node_json);
  RestoreMap(&inserted_json_, reversal_.prior_inserted_json);
  RestoreMap(&removed_, reversal_.prior_removed);
  RestoreMap(&disconnected_, reversal_.prior_disconnected);
  RestoreMap(&connected_edge_, reversal_.prior_connected);
  draft_next_name_number_ = reversal_.prior_next_name_number;
  submission_valid_       = reversal_.prior_submission_valid;
  reversal_               = {};
}

auto EditorNodeGraphDraft::DeltaEmpty() const -> bool {
  if (!inserted_json_.empty() || !removed_.empty() || !disconnected_.empty() ||
      !connected_edge_.empty() || draft_next_name_number_ != base_next_name_number_)
    return false;
  // A rewire can restore every original edge after the user changed the Layer order or mode.
  for (const auto& node : nodes_) {
    if (node.IsMixer() &&
        MixerNodeModel(node.node_id, node.mixer_inputs, node.layer_mode).ToJson() !=
            node_json_.at(node.node_id))
      return false;
  }
  return true;
}

auto EditorNodeGraphDraft::WouldCreateCycle(const NodeId& source_id,
                                            const NodeId& destination_id) const -> bool {
  // A path from destination to source cannot depend on the replaced incoming
  // edge or on a reader of the source.
  std::set<NodeId>    visited;
  std::vector<NodeId> stack{destination_id};
  while (!stack.empty()) {
    auto current = std::move(stack.back());
    stack.pop_back();
    if (current == source_id) return true;
    if (!visited.insert(current).second) continue;
    for (const auto& reader : outgoing_.at(current)) stack.push_back(reader.first);
  }
  return false;
}

auto EditorNodeGraphDraft::FinishMutation(EditorNodeGraphDraftMutation mutation)
    -> EditorNodeGraphDraftMutation {
  mutation.delta_empty      = DeltaEmpty();
  ++work_stats_.validity_traversals;
  mutation.submission_valid = CheckConnections(nullptr, &mutation.error);
  if (!mutation.error.empty()) {
    RestoreLastMutation();
    EditorNodeGraphDraftMutation rejected;
    rejected.error = std::move(mutation.error);
    return rejected;
  }
  submission_valid_         = mutation.submission_valid;
  mutation.succeeded        = true;
  return mutation;
}

auto EditorNodeGraphDraft::AddColorGrade(NodeId node_id) -> EditorNodeGraphDraftMutation {
  EditorNodeGraphDraftMutation result;
  if (node_id.Empty() || FindNode(node_id) != nullptr || removed_.contains(node_id)) {
    result.issue = NodeGraphDraftIssue::DuplicateColorGradeIdentity;
    result.error = "A Color Grade with that identity already exists";
    return result;
  }
  BeginReversal();
  auto model = CreateCleanColorGradeNode(node_id);
  model->SetDisplayName(DefaultColorGradeDisplayName(draft_next_name_number_));
  auto json      = model->ToJson();
  auto projected = EditorNodeGraphProjection::ProjectNode(*model);
  Remember(&reversal_.prior_node_json, node_json_, node_id);
  Remember(&reversal_.prior_inserted_json, inserted_json_, node_id);
  reversal_.added_node_ids.push_back(node_id);
  InsertNodeAt(nodes_.size(), projected);
  node_json_[node_id]     = json;
  inserted_json_[node_id] = json;
  work_stats_.json_entry_copies += 2;
  ++draft_next_name_number_;
  result.inserted_nodes.push_back(std::move(projected));
  return FinishMutation(std::move(result));
}

auto EditorNodeGraphDraft::RemoveColorGrade(const PipelineDocument& document, const NodeId& node_id)
    -> EditorNodeGraphDraftMutation {
  return RemoveColorGrades(document, std::vector<NodeId>{node_id});
}

auto EditorNodeGraphDraft::RemoveColorGrades(const PipelineDocument&    document,
                                             const std::vector<NodeId>& node_ids)
    -> EditorNodeGraphDraftMutation {
  EditorNodeGraphDraftMutation result;
  std::vector<NodeId>          ids;
  ids.reserve(node_ids.size());
  for (const auto& node_id : node_ids) {
    if (std::find(ids.begin(), ids.end(), node_id) == ids.end()) {
      ids.push_back(node_id);
    }
  }
  if (ids.empty()) {
    result.error = "No Color Grade is selected for deletion";
    return result;
  }
  for (const auto& node_id : ids) {
    const auto* node = FindNode(node_id);
    if (node == nullptr) {
      result.issue = NodeGraphDraftIssue::NodeNotInGraph;
      result.error = "That node is not in the current graph";
      return result;
    }
    if (node->node_kind != EditorNodeKind::ColorGrade && !node->IsMixer()) {
      result.issue = NodeGraphDraftIssue::OnlyColorGradeCanBeDeleted;
      result.error = "Only a Color Grade can be deleted";
      return result;
    }
    if (!inserted_json_.contains(node_id)) {
      const auto errors = document.ValidateUserDeletion(node_id);
      if (!errors.empty()) {
        result.error = errors.front().message;
        return result;
      }
    }
  }
  BeginReversal();
  for (const auto& node_id : ids) {
    const auto* node = FindNode(node_id);
    std::vector<Binding> remove_keys;
    for (const auto& reader : outgoing_.at(node_id)) {
      remove_keys.push_back({{node_id, ImagePort()}, reader});
    }
    for (const auto& [port, source] : incoming_.at(node_id)) {
      remove_keys.push_back({source, {node_id, port}});
    }
    DisconnectDraftKeys(remove_keys, &result);
    for (const auto& key : remove_keys) {
      if (key.second.first != node_id) RemoveMixerPort(key.second, result);
    }

    const auto node_pos = node_index_.at(node_id);
    const auto json     = node_json_.at(node_id);
    reversal_.removed_node_indexes.push_back(node_pos);
    reversal_.removed_nodes.push_back(*node);
    Remember(&reversal_.prior_node_json, node_json_, node_id);
    Remember(&reversal_.prior_inserted_json, inserted_json_, node_id);
    Remember(&reversal_.prior_removed, removed_, node_id);
    EraseNodeAt(node_pos);
    node_json_.erase(node_id);
    result.removed_node_ids.push_back(node_id);
    const auto inserted = inserted_json_.find(node_id);
    if (inserted != inserted_json_.end()) {
      inserted_json_.erase(inserted);
      draft_next_name_number_ =
          inserted_json_.empty() ? base_next_name_number_
                                 : MaxInsertedNameNumber(inserted_json_, base_next_name_number_);
    } else {
      removed_[node_id] = RemovedNodeDelta{base_node_index_.at(node_id), json};
      ++work_stats_.json_entry_copies;
    }
  }
  return FinishMutation(std::move(result));
}

auto EditorNodeGraphDraft::AddMixer(NodeId id, EditorNodeKind kind)
    -> EditorNodeGraphDraftMutation {
  EditorNodeGraphDraftMutation result;
  EditorNodeProjection         node;
  node.node_id   = id;
  node.node_kind = kind;
  if (!node.IsMixer() || id.Empty() || FindNode(id) || removed_.contains(id)) {
    result.error = "Invalid Mixer type or identity";
    return result;
  }
  const bool layer = kind == EditorNodeKind::LayerMixer;
  if (layer) node.layer_mode = LayerMode::Normal;
  node.display_name = layer ? "Layer Mixer" : "Parallel Mixer";
  BeginReversal();
  Remember(&reversal_.prior_node_json, node_json_, id);
  Remember(&reversal_.prior_inserted_json, inserted_json_, id);
  reversal_.added_node_ids.push_back(id);
  InsertNodeAt(nodes_.size(), node);
  // The draft owns the port list. Serialize only after all inputs have been connected.
  node_json_[id]     = nullptr;
  inserted_json_[id] = nullptr;
  result.inserted_nodes.push_back(std::move(node));
  return FinishMutation(std::move(result));
}

auto EditorNodeGraphDraft::EditMixer(const NodeId& id, EditorNodeKind kind,
                                     std::optional<LayerMode> mode, std::vector<PortId> order)
    -> EditorNodeGraphDraftMutation {
  EditorNodeGraphDraftMutation result;
  const auto*                  mixer = FindNode(id);
  if (!mixer || !mixer->IsMixer() ||
      kind != (mode ? EditorNodeKind::LayerMixer : EditorNodeKind::ParallelMixer) ||
      (mode && *mode > LayerMode::Difference) ||
      !std::is_permutation(order.begin(), order.end(), mixer->mixer_inputs.begin(),
                           mixer->mixer_inputs.end())) {
    result.error = "Invalid Mixer or input order";
    return result;
  }
  BeginReversal();
  reversal_.prior_mixers.emplace(id, *mixer);
  auto& node                  = nodes_.at(node_index_.at(id));
  node.node_kind              = kind;
  node.layer_mode             = mode;
  node.display_name           = mode ? "Layer Mixer" : "Parallel Mixer";
  node.mixer_inputs           = std::move(order);
  result.mixer_layout_changed = true;
  return FinishMutation(std::move(result));
}

void EditorNodeGraphDraft::RemoveMixerPort(const Input&                  input,
                                           EditorNodeGraphDraftMutation& result) {
  auto& node = nodes_.at(node_index_.at(input.first));
  if (!node.IsMixer()) return;
  reversal_.prior_mixers.try_emplace(input.first, node);
  std::erase(node.mixer_inputs, input.second);
  result.mixer_layout_changed = true;
}

auto EditorNodeGraphDraft::Disconnect(const EditorNodeEdgeProjection& edge)
    -> EditorNodeGraphDraftMutation {
  EditorNodeGraphDraftMutation result;
  const auto                   key = EdgeKey(edge);
  if (!FindEdgeIndex(key)) {
    result.error = "The selected connection has changed";
    return result;
  }
  BeginReversal();
  DisconnectDraftKeys({key}, &result);
  RemoveMixerPort(key.second, result);
  return FinishMutation(std::move(result));
}

auto EditorNodeGraphDraft::Wire(const NodeId& source, const NodeId& destination, PortId input,
                                std::optional<EditorNodeEdgeProjection> previous)
    -> EditorNodeGraphDraftMutation {
  const auto* target = FindNode(destination);
  const bool  append = target && target->IsMixer() && input.Empty();
  if (append) {
    std::random_device random;
    input = PortId{"in." + std::to_string(random()) + "." + std::to_string(random())};
  } else if (input.Empty()) {
    input = ImagePort();
  }
  return ConnectInput(source, destination, input, false, append, previous);
}

auto EditorNodeGraphDraft::Connect(const NodeId& source, const NodeId& destination)
    -> EditorNodeGraphDraftMutation {
  return ConnectInput(source, destination, ImagePort(), true);
}

auto EditorNodeGraphDraft::Connect(const NodeId& source, const NodeId& destination,
                                   const PortId& input) -> EditorNodeGraphDraftMutation {
  return ConnectInput(source, destination, input, false);
}

auto EditorNodeGraphDraft::ConnectInput(const NodeId& source_id, const NodeId& destination_id,
                                        const PortId& input, bool move_serial, bool append,
                                        std::optional<EditorNodeEdgeProjection> previous)
    -> EditorNodeGraphDraftMutation {
  using Issue = NodeGraphDraftIssue;
  auto reject = [](Issue issue, std::string message) {
    EditorNodeGraphDraftMutation result;
    result.issue = issue;
    result.error = std::move(message);
    return result;
  };
  const auto* source      = FindNode(source_id);
  const auto* destination = FindNode(destination_id);
  if (!source || !destination)
    return reject(Issue::NodeNotInGraph, "That node is not in the current graph");
  if (source_id == destination_id)
    return reject(Issue::SelfConnection, "A node cannot connect to itself");
  if (source->node_kind == EditorNodeKind::Drt)
    return reject(Issue::DrtHasNoOutgoingPort, "DRT/Post has no outgoing image port");
  if (destination->node_kind == EditorNodeKind::Develop)
    return reject(Issue::DevelopHasNoIncomingPort, "Develop has no incoming image port");
  const auto& ports  = destination->mixer_inputs;
  const auto  target = std::string{destination_id.Value()} + "/" + std::string{input.Value()};
  if (!destination->IsMixer()
          ? input != ImagePort()
          : (std::find(ports.begin(), ports.end(), input) == ports.end()) != append) {
    return reject(Issue::None, "Unknown input port: " + target);
  }
  const auto&                  bindings = incoming_.at(destination_id);
  EditorNodeGraphDraftMutation result;
  for (const auto& [port, producer] : bindings) {
    if (producer.producer != source_id) continue;
    if (port != input) return reject(Issue::None, "Mixer " + target + ": repeated branch tip");
    result.no_op = result.succeeded = true;
    result.delta_empty              = DeltaEmpty();
    result.submission_valid         = submission_valid_;
    return result;
  }
  if (WouldCreateCycle(source_id, destination_id))
    return reject(Issue::Cycle, "That connection would create a cycle");

  EditorNodeEdgeProjection proposed{source_id, ImagePort(), destination_id, input};
  std::vector<Binding>     remove_keys;
  if (previous) {
    if (previous->source_node_id != source_id || !FindEdgeIndex(EdgeKey(*previous)))
      return reject(Issue::None, "The selected connection has changed");
    remove_keys.push_back(EdgeKey(*previous));
  }
  const auto&              readers = outgoing_.at(source_id);
  if (move_serial && readers.size() == 1 && readers.begin()->second == ImagePort()) {
    remove_keys.push_back({{source_id, ImagePort()}, *readers.begin()});
  }
  if (const auto it = bindings.find(input); it != bindings.end()) {
    remove_keys.push_back({it->second, {destination_id, input}});
  }
  auto prior = std::move(reversal_);
  BeginReversal();
  DisconnectDraftKeys(remove_keys, &result);
  if (previous) RemoveMixerPort(EdgeKey(*previous).second, result);
  if (append) {
    auto& node = nodes_.at(node_index_.at(destination_id));
    reversal_.prior_mixers.try_emplace(destination_id, node);
    node.mixer_inputs.push_back(input);
    result.mixer_layout_changed = true;
  }

  const auto key = EdgeKey(proposed);
  Remember(&reversal_.prior_connected, connected_edge_, key);
  Remember(&reversal_.prior_disconnected, disconnected_, key);
  // A restored base edge is absent from the net delta. Keep the surviving base
  // edges in their original relative order, ahead of new edges.
  if (auto base = base_edge_index_.find(key); base != base_edge_index_.end()) {
    const auto pos = std::find_if(edges_.begin(), edges_.end(), [&](const auto& edge) {
      auto it = base_edge_index_.find(EdgeKey(edge));
      return it == base_edge_index_.end() || it->second > base->second;
    });
    InsertEdgeAt(pos - edges_.begin(), proposed);
  } else {
    InsertEdge(proposed);
  }
  reversal_.added_edge_keys.push_back(key);
  result.inserted_edges.push_back(proposed);
  const auto disconnected = disconnected_.find(key);
  if (disconnected != disconnected_.end()) {
    disconnected_.erase(disconnected);
  } else {
    connected_edge_[key] = ToSceneEdge(proposed);
  }
  auto finished = FinishMutation(std::move(result));
  if (!finished.succeeded) reversal_ = std::move(prior);
  return finished;
}

auto EditorNodeGraphDraft::CheckConnections(std::vector<NodeId>* unfinished,
                                            std::string*         error) const -> bool {
  // A reader is ready only after all declared inputs have reached it from Develop.
  std::map<NodeId, std::size_t>  remaining, ranks;
  std::vector<NodeId>            ready;
  SceneInputs                    inputs;
  std::map<NodeId, GraphValueId> previous;
  const auto                     image = ImagePort();
  std::size_t                    drts  = 0;
  for (const auto& node : nodes_) {
    const auto& id = node.node_id;
    if (IsDetachedColorGrade(node)) continue;
    if (node.node_kind == EditorNodeKind::Develop) {
      if (!incoming_.at(id).empty()) return false;
      ready.push_back(id);
      continue;
    }
    if (node.node_kind == EditorNodeKind::Drt) {
      ++drts;
      if (!outgoing_.at(id).empty()) return false;
    }
    const auto& bound = incoming_.at(id);
    auto        add   = [&](const PortId& port) {
      if (auto it = bound.find(port); it != bound.end()) {
        inputs[id].push_back({it->second.producer, it->second.output_port, it->first});
      }
    };
    if (node.mixer_inputs.empty())
      add(image);
    else
      for (const auto& port : node.mixer_inputs) add(port);
    if (inputs[id].size() != bound.size()) return false;
    remaining[id] = node.IsMixer() ? std::max<std::size_t>(2, node.mixer_inputs.size()) : 1;
  }
  if (ready.size() != 1 || drts != 1) return false;
  for (std::size_t i = 0; i < ready.size(); ++i) {
    const auto id = ready[i];
    ranks.emplace(id, i);
    if (i != 0) {
      const auto& incoming = inputs.at(id);
      if (incoming.size() == 1) {
        previous.emplace(id, GraphValueId{incoming.front().from_node, incoming.front().from_port});
      } else if (auto issue = ResolveSceneGroup(id, inputs, ranks, previous)) {
        if (error) *error = issue->message;
        if (unfinished) unfinished->push_back(id);
        return false;
      }
    }
    for (const auto& reader : outgoing_.at(id)) {
      if (--remaining.at(reader.first) == 0) ready.push_back(reader.first);
    }
  }
  // In a finite DAG with all inputs bound, every path ends at DRT iff no
  // other connected node has an unused output.
  const bool blocked  = ready.size() != remaining.size() + 1;
  bool       complete = true;
  for (const auto& node : nodes_) {
    if (IsDetachedColorGrade(node)) continue;
    if (blocked ? !ranks.contains(node.node_id)
                : node.node_kind != EditorNodeKind::Drt && outgoing_.at(node.node_id).empty()) {
      if (unfinished) unfinished->push_back(node.node_id);
      complete = false;
    }
  }
  return complete;
}

auto EditorNodeGraphDraft::MakeChange() const -> NodeGraphTopologyChange {
  NodeGraphTopologyChange change;
  change.before_next_color_grade_name_number = base_next_name_number_;
  change.after_next_color_grade_name_number  = draft_next_name_number_;
  if (removed_.contains(base_default_grade_id_)) {
    change.removed_default_grade_id = base_default_grade_id_;
  }
  std::map<NodeId, std::uint32_t> node_order;
  for (std::size_t index = 0; index < nodes_.size(); ++index) {
    node_order[nodes_[index].node_id] = static_cast<std::uint32_t>(index);
  }
  std::map<Binding, std::uint32_t> edge_order;
  for (std::size_t index = 0; index < edges_.size(); ++index) {
    edge_order[EdgeKey(edges_[index])] = static_cast<std::uint32_t>(index);
  }
  for (const auto& [id, json] : inserted_json_) {
    NodeGraphInsertedNode item;
    const auto&           node = *FindNode(id);
    item.node =
        node.IsMixer() ? MixerNodeModel(id, node.mixer_inputs, node.layer_mode).ToJson() : json;
    item.final_node_index = node_order.at(id);
    change.inserted_nodes.push_back(std::move(item));
  }
  for (const auto& node : nodes_) {
    const auto& id = node.node_id;
    if (!node.IsMixer() || inserted_json_.contains(id)) continue;
    auto updated = MixerNodeModel(id, node.mixer_inputs, node.layer_mode).ToJson();
    if (updated == node_json_.at(id)) continue;
    change.removed_nodes.push_back(
        {node_json_.at(id), static_cast<std::uint32_t>(base_node_index_.at(id))});
    change.inserted_nodes.push_back({std::move(updated), node_order.at(id)});
  }
  for (const auto& [id, record] : removed_) {
    NodeGraphRemovedNode item;
    item.node                = record.json;
    item.original_node_index = static_cast<std::uint32_t>(record.original_index);
    change.removed_nodes.push_back(std::move(item));
  }
  for (const auto& [key, record] : disconnected_) {
    NodeGraphDisconnectedEdge item;
    item.edge                = record.edge;
    item.original_edge_index = static_cast<std::uint32_t>(record.original_index);
    change.disconnected_edges.push_back(std::move(item));
  }
  for (const auto& [key, edge] : connected_edge_) {
    NodeGraphConnectedEdge item;
    item.edge             = edge;
    item.final_edge_index = edge_order.at(key);
    change.connected_edges.push_back(std::move(item));
  }
  return change;
}

auto EditorNodeGraphDraft::CurrentSnapshot() const -> EditorNodeGraphSnapshot {
  EditorNodeGraphSnapshot snapshot;
  snapshot.default_grade_id =
      removed_.contains(base_default_grade_id_) ? NodeId{} : base_default_grade_id_;
  snapshot.nodes = nodes_;
  for (auto& node : snapshot.nodes) node.detached = IsDetachedColorGrade(node);
  snapshot.edges = edges_;
  return snapshot;
}

}  // namespace altraw
