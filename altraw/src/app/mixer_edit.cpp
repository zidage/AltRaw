//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/mixer_edit.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

#include "app/pipeline_document_history.hpp"
#include "edit/graph/adjustment_ownership.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/pipeline_graph.hpp"
#include "edit/graph/pipeline_graph_commands.hpp"
#include "edit/graph/scene_topology.hpp"
#include "edit/mask/mask_expression.hpp"
#include "edit/mask/mask_id.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"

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

/// Allocate once during preparation. Replay uses only the IDs stored in the change.
auto FreshId(const char* prefix) -> std::string {
  std::random_device random;
  return prefix + std::to_string(random()) + "." + std::to_string(random());
}

/// Same-photo copies retain immutable Brush and AI assets. The new Grade owns every
/// adjustment and mask, including the leaf identities in nested expressions.
auto CopyGrade(const ColorGradeNodeModel& source, const NodeId& id)
    -> std::unique_ptr<ColorGradeNodeModel> {
  auto copy = std::make_unique<ColorGradeNodeModel>(id);
  copy->SetEnabled(source.Enabled());
  copy->SetMix(source.Mix());
  for (std::size_t i = 0; i < source.AdjustmentCount(); ++i) {
    const auto& model    = source.AdjustmentAt(i);
    auto        instance = MakeAdjustmentInstanceId(id, model.Type());
    if (source.AdjustmentIdAt(i) != MakeAdjustmentInstanceId(source.Id(), model.Type()))
      instance = AdjustmentInstanceId{FreshId("adjustment.")};
    copy->InsertAdjustment(i, std::move(instance), model.Clone());
  }
  std::map<MaskId, MaskId> masks;
  for (auto mask : source.Masks()) {
    const MaskId next{FreshId("mask.")};
    masks.emplace(mask.id, next);
    mask.id = next;
    copy->AddMask(std::move(mask), copy->MaskCount());
  }
  auto expression = source.Expression();
  for (auto& term : expression) {
    if (term.op == MaskOp::Leaf) term.mask = masks.at(term.mask);
  }
  copy->SetMaskExpression(std::move(expression));
  return copy;
}

/// Construct only the changed bindings and the before/after values needed for replay.
class MixerChangeBuilder {
 public:
  MixerChangeBuilder(const PipelineDocument& document, const MixerEdit& edit)
      : document_(document),
        graph_(document.Graph()),
        edit_(edit),
        mixer_id_(edit.id),
        prefix_("Node " + std::string{edit.id.Value()} + ": ") {
    change_.before_next_color_grade_name_number = document.NextColorGradeNameNumber();
    change_.after_next_color_grade_name_number  = document.NextColorGradeNameNumber();
  }

  auto Build() -> MixerChange {
    const auto* node = graph_.FindNode(edit_.id);
    if (std::holds_alternative<RewireScene>(edit_.operation)) {
      if (edit_.connect.empty() && edit_.disconnect.empty()) Fail("expected connection changes");
    } else if (std::holds_alternative<AddDetachedGrade>(edit_.operation)) {
      RequireSingleTarget();
      AppendGrade();
    } else if (std::holds_alternative<DuplicateGrade>(edit_.operation)) {
      RequireSingleTarget();
      const auto* grade = dynamic_cast<const ColorGradeNodeModel*>(node);
      if (!grade) Fail("expected an existing Color Grade");
      AppendGrade(std::nullopt, grade);
    } else if (const auto* move = std::get_if<MoveSerialGrade>(&edit_.operation)) {
      RequireSingleTarget();
      MoveGrade(move->target);
    } else if (const auto* insert = std::get_if<InsertConnectedNode>(&edit_.operation)) {
      InsertOnEdge(*insert);
    } else if (const auto* create = std::get_if<CreateMixer>(&edit_.operation)) {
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
    if (std::holds_alternative<RemoveMixer>(edit_.operation) ||
        std::holds_alternative<RemoveMixerInput>(edit_.operation) ||
        std::holds_alternative<ReconnectMixerInput>(edit_.operation)) {
      DetachUnusedInputs();
    }
    // Append new bindings after the retained edges. Undo puts each removed edge back at its index.
    auto index = graph_.Edges().size() - change_.disconnected_edges.size();
    for (auto& item : change_.connected_edges)
      item.final_edge_index = static_cast<std::uint32_t>(index++);
    CheckBindings();
    return {std::move(change_), std::move(inserted_grade_)};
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
    PortId port{FreshId("in.")};
    inputs_.push_back(port);
    Connect({producer, PortId{"image"}, mixer_id_, std::move(port)});
  }

  void Insert(std::uint32_t index) {
    MixerNodeModel next(mixer_id_, std::move(inputs_), mode_);
    change_.inserted_nodes.push_back({next.ToJson(), index});
  }

  /// Stop at a split or Mixer. The last Grade may feed a named Mixer input.
  void MoveGrade(const NodeId& target) {
    const auto reaches = [&](NodeId from, const NodeId& to) {
      while (dynamic_cast<const ColorGradeNodeModel*>(graph_.FindNode(from))) {
        const auto* next = FindSceneImageSuccessor(graph_, from);
        if (!next) return false;
        if (from == to) return true;
        from = next->to_node;
      }
      return false;
    };
    const auto& id    = edit_.id;
    const bool  after = reaches(id, target);
    const auto* in    = FindSceneImagePredecessor(graph_, id);
    const auto* out   = FindSceneImageSuccessor(graph_, id);
    const auto* slot =
        after ? FindSceneImageSuccessor(graph_, target) : FindSceneImagePredecessor(graph_, target);
    if (id == target || !in || !out || !slot || (!after && !reaches(target, id)))
      Fail("Choose two Grades in one serial branch");
    Disconnect(*in);
    Disconnect(*out);
    Disconnect(*slot);
    Connect({in->from_node, in->from_port, out->to_node, out->to_port});
    Connect({slot->from_node, slot->from_port, id, in->to_port});
    Connect({id, out->from_port, slot->to_node, slot->to_port});
  }

  /// Reserve a name in this delta only. New Grades follow all existing node positions.
  auto AppendGrade(std::optional<GraphValueId> source    = std::nullopt,
                   const ColorGradeNodeModel*  duplicate = nullptr) -> NodeId {
    auto& number = change_.after_next_color_grade_name_number;
    if (number == std::numeric_limits<std::uint64_t>::max())
      Fail("Color Grade display-name number is exhausted");
    inserted_grade_ = NodeId{FreshId("grade.")};
    auto grade      = duplicate ? CopyGrade(*duplicate, inserted_grade_)
                                : CreateCleanColorGradeNode(inserted_grade_);
    grade->SetDisplayName(DefaultColorGradeDisplayName(number++));
    const auto index = graph_.NodeCount() + change_.inserted_nodes.size();
    change_.inserted_nodes.push_back({grade->ToJson(), static_cast<std::uint32_t>(index)});
    if (source) Connect({source->producer, source->output_port, inserted_grade_, PortId{"image"}});
    return inserted_grade_;
  }

  /// Keep the Mixer at its original position and preserve every existing input and mode.
  void Extend(const MixerNodeModel& mixer, const SceneTraversal& scene) {
    const auto split = scene.previous.find(mixer.Id());
    if (split == scene.previous.end()) Fail("cannot resolve the Mixer split");
    mixer_id_          = mixer.Id();
    const auto sibling = AppendGrade(split->second);
    const auto index   = RecordRemoval(mixer);
    mode_              = mixer.Mode();
    for (const auto& port : mixer.InputPorts()) inputs_.push_back(port.id);
    Add(sibling);
    Insert(index);
  }

  /// Resolve all four endpoints before allocating IDs, even when extension retains the edge.
  void InsertOnEdge(const InsertConnectedNode& request) {
    RequireSingleTarget();
    const GraphEdge target{edit_.id, request.output, request.consumer, request.input};
    if (std::find(graph_.Edges().begin(), graph_.Edges().end(), target) == graph_.Edges().end())
      Fail("connection changed at " + std::string{target.to_node.Value()} + "." +
           std::string{target.to_port.Value()});
    const auto scene = TraverseScene(graph_);
    if (scene.order.empty()) Fail("connected insertion requires a complete scene");
    const GraphValueId source{target.from_node, target.from_port};
    switch (request.action) {
      case ConnectedNodeAction::Serial:
        Disconnect(target);
        Connect({AppendGrade(source), PortId{"image"}, target.to_node, target.to_port});
        return;
      case ConnectedNodeAction::Parallel:
        break;
      case ConnectedNodeAction::Layer:
        mode_ = LayerMode::Normal;
        break;
      default:
        Fail("unknown insertion action");
    }

    const auto*  node  = graph_.FindNode(target.from_node);
    const bool   grade = node->Type() == type_ids::ColorGradeNode();
    GraphValueId split = source;
    if (grade) {
      const auto* consumer = dynamic_cast<const MixerNodeModel*>(graph_.FindNode(target.to_node));
      if (consumer && consumer->Mode().has_value() == mode_.has_value())
        return Extend(*consumer, scene);
      VisitSceneInputs(graph_, *node,
                       [&](const GraphEdge& input) { split = {input.from_node, input.from_port}; });
    } else if (node->Type() != type_ids::DevelopNode() &&
               !dynamic_cast<const MixerNodeModel*>(node)) {
      Fail("expected a Grade, Develop or Mixer output");
    }
    Disconnect(target);
    mixer_id_ = NodeId{FreshId("mixer.")};
    Add(grade ? target.from_node : AppendGrade(split));
    Add(AppendGrade(split));
    Insert(static_cast<std::uint32_t>(graph_.NodeCount() + change_.inserted_nodes.size()));
    Connect({mixer_id_, PortId{"image"}, target.to_node, target.to_port});
  }

  void RequireSingleTarget() const {
    if (!edit_.disconnect.empty() || !edit_.connect.empty())
      Fail("connected insertion does not accept other connection changes");
  }

  /// Capture the exact payload and index for inverse replay before replacing or removing a Mixer.
  auto RecordRemoval(const MixerNodeModel& mixer) -> std::uint32_t {
    const auto& nodes = graph_.Nodes();
    const auto  it    = std::find_if(nodes.begin(), nodes.end(),
                                     [&](const auto& node) { return node.get() == &mixer; });
    const auto  index = static_cast<std::uint32_t>(it - nodes.begin());
    change_.removed_nodes.push_back({mixer.ToJson(), index});
    return index;
  }

  auto Binding(const PortId& port) const -> const GraphEdge& {
    for (const auto& edge : graph_.Edges()) {
      if (edge.to_node == edit_.id && edge.to_port == port) return edge;
    }
    Fail("unknown input " + std::string{port.Value()});
  }

  /// Remove each selected Mixer once, including shared edges within the selection.
  void Remove(const RemoveMixer& removal) {
    removed_mixers_.insert(edit_.id);
    for (const auto& id : removal.additional_mixers) {
      if (!removed_mixers_.insert(id).second) Fail("duplicate Mixer in selection");
      const auto* mixer = dynamic_cast<const MixerNodeModel*>(graph_.FindNode(id));
      if (!mixer) Fail("expected an existing Mixer " + std::string{id.Value()});
      RecordRemoval(*mixer);
    }
    for (const auto& edge : graph_.Edges()) {
      if (removed_mixers_.contains(edge.to_node)) {
        Disconnect(edge);
      } else if (removed_mixers_.contains(edge.from_node)) {
        if (std::none_of(edit_.connect.begin(), edit_.connect.end(), [&](const auto& replacement) {
              return replacement.to_node == edge.to_node && replacement.to_port == edge.to_port;
            }))
          Fail("missing replacement for " + std::string{edge.to_node.Value()} + "." +
               std::string{edge.to_port.Value()});
        Disconnect(edge);
      }
    }
  }

  /// Follow lost inputs upstream until another reader (including a bypass) uses the output.
  /// Only disconnect exclusive Grades. A Mixer cannot exist without a path to DRT.
  void DetachUnusedInputs() {
    std::map<NodeId, std::size_t>      readers;
    std::map<NodeId, const GraphEdge*> incoming;
    std::vector<NodeId>                pending;
    for (const auto& edge : graph_.Edges()) {
      ++readers[edge.from_node];
      incoming.emplace(edge.to_node, &edge);
    }
    for (const auto& item : change_.disconnected_edges) {
      --readers.at(item.edge.from_node);
      incoming.erase(item.edge.to_node);
      if (!removed_mixers_.contains(item.edge.from_node) &&
          (item.edge.to_node == edit_.id || removed_mixers_.contains(item.edge.to_node)))
        pending.push_back(item.edge.from_node);
    }
    for (const auto& item : change_.connected_edges) ++readers[item.edge.from_node];
    while (!pending.empty()) {
      const auto id = std::move(pending.back());
      pending.pop_back();
      if (readers.at(id) != 0) continue;
      const auto* node = graph_.FindNode(id);
      if (dynamic_cast<const MixerNodeModel*>(node))
        Fail("would disconnect Mixer " + std::string{id.Value()});
      if (!dynamic_cast<const ColorGradeNodeModel*>(node)) continue;
      if (const auto errors = document_.ValidateUserDeletion(id); !errors.empty())
        Fail(errors.front().message);
      const auto input = incoming.find(id);
      if (input == incoming.end()) continue;
      const auto& edge = *input->second;
      incoming.erase(input);
      Disconnect(edge);
      if (--readers.at(edge.from_node) == 0) pending.push_back(edge.from_node);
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
    if (std::holds_alternative<AddCleanMixerInput>(op)) {
      RequireSingleTarget();
      return Extend(mixer, TraverseScene(graph_));
    }
    const auto index = RecordRemoval(mixer);
    if (const auto* removal = std::get_if<RemoveMixer>(&op)) return Remove(*removal);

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
    for (const auto& item : change_.removed_nodes) {
      NodeId id{item.node.at("id").get<std::string>()};
      if (const auto errors = document_.ValidateUserDeletion(id); !errors.empty())
        Fail(errors.front().message);
      removed.push_back({std::move(id), item.original_node_index});
    }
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

  const PipelineDocument&  document_;
  const PipelineGraph&     graph_;
  const MixerEdit&         edit_;
  NodeId                   mixer_id_;
  NodeId                   inserted_grade_;
  std::set<NodeId>         removed_mixers_;
  const std::string        prefix_;
  NodeGraphTopologyChange  change_;
  std::vector<PortId>      inputs_;
  std::optional<LayerMode> mode_;
};

}  // namespace

auto MakeMixerChange(const PipelineDocument& document, const MixerEdit& edit) -> MixerChange {
  return MixerChangeBuilder(document, edit).Build();
}

auto MakeMixerEdit(const PipelineDocument& document, const MixerEdit& edit) -> PipelineEditBatch {
  return MakeEditNodeGraphBatch(MakeMixerChange(document, edit).topology);
}

}  // namespace altraw
