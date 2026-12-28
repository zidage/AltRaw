//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/mixer_edit.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>

#include "app/pipeline_document_history.hpp"
#include "edit/graph/pipeline_graph.hpp"

namespace altraw {
namespace {

auto InitialMode(MixerKind kind) -> std::optional<LayerMode> {
  switch (kind) {
    case MixerKind::Parallel:
      return std::nullopt;
    case MixerKind::Layer:
      return LayerMode::Normal;
  }
  throw std::invalid_argument("Unknown Mixer kind");
}

/// Construct only the changed bindings and the before/after values needed for replay.
class MixerChangeBuilder {
 public:
  MixerChangeBuilder(const PipelineDocument& document, const MixerEdit& edit)
      : graph_(document.Graph()),
        edit_(edit),
        prefix_("Mixer " + std::string{edit.id.Value()} + ": ") {
    change_.before_next_color_grade_name_number = document.NextColorGradeNameNumber();
    change_.after_next_color_grade_name_number  = document.NextColorGradeNameNumber();
  }

  auto Build() -> PipelineEditBatch {
    const auto* node = graph_.FindNode(edit_.id);
    if (const auto* create = std::get_if<CreateMixer>(&edit_.operation)) {
      if (node) Fail("node ID already exists");
      mode_ = InitialMode(create->kind);
      for (const auto& producer : create->producers) Add(producer);
      Insert(static_cast<std::uint32_t>(graph_.NodeCount()));
    } else {
      const auto* mixer = dynamic_cast<const MixerNodeModel*>(node);
      if (!mixer) Fail("expected an existing Mixer");
      EditExisting(*mixer);
    }
    for (const auto& edge : edit_.disconnect) {
      if (edge.to_node == edit_.id)
        Fail("use an input operation for " + std::string{edge.to_port.Value()});
      Disconnect(ToGraphEdge(edge));
    }
    for (const auto& edge : edit_.connect) {
      if (edge.to_node == edit_.id)
        Fail("use an input operation for " + std::string{edge.to_port.Value()});
      Connect(edge);
    }
    // Append new bindings after the retained edges. Undo puts each removed edge back at its index.
    auto index = graph_.Edges().size() - change_.disconnected_edges.size();
    for (auto& item : change_.connected_edges)
      item.final_edge_index = static_cast<std::uint32_t>(index++);
    CheckBindings();
    return MakeEditNodeGraphBatch(std::move(change_));
  }

 private:
  [[noreturn]] void Fail(const std::string& reason) const {
    throw std::invalid_argument(prefix_ + reason);
  }

  void Disconnect(const GraphEdge& edge) {
    const auto& edges = graph_.Edges();
    const auto  it    = std::find(edges.begin(), edges.end(), edge);
    if (it == edges.end()) Fail("missing edge to " + std::string{edge.to_port.Value()});
    const auto index = static_cast<std::uint32_t>(it - edges.begin());
    if (std::any_of(change_.disconnected_edges.begin(), change_.disconnected_edges.end(),
                    [index](const auto& item) { return item.original_edge_index == index; })) {
      Fail("duplicate disconnection at " + std::string{edge.to_port.Value()});
    }
    change_.disconnected_edges.push_back({ToPipelineSceneEdge(edge), index});
  }

  void Connect(PipelineSceneEdge edge) { change_.connected_edges.push_back({std::move(edge), 0}); }

  void Add(const NodeId& producer) {
    std::random_device random;
    PortId             port{"in." + std::to_string(random()) + "." + std::to_string(random())};
    inputs_.push_back(port);
    Connect({producer, PortId{"image"}, edit_.id, std::move(port)});
  }

  void Insert(std::uint32_t index) {
    MixerNodeModel next(edit_.id, std::move(inputs_), mode_);
    change_.inserted_nodes.push_back({next.ToJson(), index});
  }

  auto Binding(const PortId& port) const -> const GraphEdge& {
    for (const auto& edge : graph_.Edges()) {
      if (edge.to_node == edit_.id && edge.to_port == port) return edge;
    }
    Fail("unknown input " + std::string{port.Value()});
  }

  void Remove() {
    for (const auto& edge : graph_.Edges()) {
      if (edge.from_node == edit_.id) {
        if (std::none_of(edit_.connect.begin(), edit_.connect.end(), [&](const auto& replacement) {
              return replacement.to_node == edge.to_node && replacement.to_port == edge.to_port;
            }))
          Fail("missing replacement for " + std::string{edge.to_node.Value()} + "." +
               std::string{edge.to_port.Value()});
      }
      if (edge.to_node == edit_.id || edge.from_node == edit_.id) Disconnect(edge);
    }
  }

  void EditExisting(const MixerNodeModel& mixer) {
    const auto& op = edit_.operation;
    if (const auto* reconnect = std::get_if<ReconnectMixerInput>(&op)) {
      const auto& current = Binding(reconnect->port);
      if (current.from_node == reconnect->producer)
        Fail("unchanged producer at " + std::string{reconnect->port.Value()});
      Disconnect(current);
      Connect({reconnect->producer, PortId{"image"}, edit_.id, reconnect->port});
      return;
    }
    const auto& nodes = graph_.Nodes();
    const auto  it    = std::find_if(nodes.begin(), nodes.end(),
                                     [&](const auto& node) { return node.get() == &mixer; });
    const auto  index = static_cast<std::uint32_t>(it - nodes.begin());
    change_.removed_nodes.push_back({mixer.ToJson(), index});
    if (std::holds_alternative<RemoveMixer>(op)) return Remove();

    if ((!edit_.disconnect.empty() || !edit_.connect.empty()) &&
        (std::holds_alternative<ReorderMixerInputs>(op) ||
         std::holds_alternative<ConvertMixer>(op) || std::holds_alternative<SetLayerMode>(op))) {
      Fail("reorder, conversion and mode changes must preserve connections");
    }
    mode_ = mixer.Mode();
    for (const auto& port : mixer.InputPorts()) inputs_.push_back(port.id);
    if (const auto* add = std::get_if<AddMixerInput>(&op)) {
      Add(add->producer);
    } else if (const auto* remove = std::get_if<RemoveMixerInput>(&op)) {
      Disconnect(Binding(remove->port));
      std::erase(inputs_, remove->port);
    } else if (const auto* reorder = std::get_if<ReorderMixerInputs>(&op)) {
      if (!std::is_permutation(inputs_.begin(), inputs_.end(), reorder->order.begin(),
                               reorder->order.end())) {
        Fail("expected a complete input permutation");
      }
      inputs_ = reorder->order;
    } else if (const auto* convert = std::get_if<ConvertMixer>(&op)) {
      const auto requested = InitialMode(convert->kind);
      if (requested.has_value() == mode_.has_value()) Fail("unchanged Mixer kind");
      mode_ = requested;
    } else if (const auto* set = std::get_if<SetLayerMode>(&op)) {
      if (!mode_) Fail("Parallel has no mode");
      mode_ = set->mode;
    }
    Insert(index);
  }

  /// Use the same endpoint, reachability and split checks as live replay.
  void CheckBindings() const {
    std::vector<TopologyNodeRemoval>   removed;
    std::vector<TopologyNodeInsertion> inserted;
    std::vector<TopologyEdgeRemoval>   disconnected;
    std::vector<TopologyEdgeInsertion> connected;
    for (const auto& item : change_.removed_nodes)
      removed.push_back({edit_.id, item.original_node_index});
    for (const auto& item : change_.inserted_nodes)
      inserted.push_back({ReadSceneNode(item.node), item.final_node_index});
    for (const auto& item : change_.disconnected_edges)
      disconnected.push_back({ToGraphEdge(item.edge), item.original_edge_index});
    for (const auto& item : change_.connected_edges)
      connected.push_back({ToGraphEdge(item.edge), item.final_edge_index});
    const auto errors =
        graph_.CheckTopologyDelta(removed, std::move(inserted), disconnected, connected);
    if (!errors.empty()) Fail(errors.front().message);
  }

  const PipelineGraph&     graph_;
  const MixerEdit&         edit_;
  const std::string        prefix_;
  NodeGraphTopologyChange  change_;
  std::vector<PortId>      inputs_;
  std::optional<LayerMode> mode_;
};

}  // namespace

auto MakeMixerEdit(const PipelineDocument& document, const MixerEdit& edit) -> PipelineEditBatch {
  return MixerChangeBuilder(document, edit).Build();
}

}  // namespace altraw
