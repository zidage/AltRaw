//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/pipeline_document_history.hpp"

#include <algorithm>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#include "app/editor_adjustment_context.hpp"
#include "app/editor_parameter_write.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/pipeline_graph_commands.hpp"
#include "edit/history/edit_commit.hpp"
#include "edit/mask/mask_model.hpp"
#include "edit/operators/models/i_operator_model.hpp"

namespace altraw {
namespace {

[[noreturn]] void Fail(std::string message) { throw std::runtime_error(std::move(message)); }

auto OwnerKindFromEditor(EditorParameterOwnerKind kind) -> PipelineParameterOwnerKind {
  switch (kind) {
    case EditorParameterOwnerKind::Document:
      return PipelineParameterOwnerKind::Document;
    case EditorParameterOwnerKind::Develop:
      return PipelineParameterOwnerKind::Develop;
    case EditorParameterOwnerKind::ColorGrade:
      return PipelineParameterOwnerKind::ColorGrade;
    case EditorParameterOwnerKind::ColorGradeMask:
      return PipelineParameterOwnerKind::ColorGradeMask;
    case EditorParameterOwnerKind::DrtPost:
      return PipelineParameterOwnerKind::DrtPost;
    case EditorParameterOwnerKind::Unspecified:
      break;
  }
  Fail("Editor parameter target requires owner_kind");
}

auto OwnerKindToEditor(PipelineParameterOwnerKind kind) -> EditorParameterOwnerKind {
  switch (kind) {
    case PipelineParameterOwnerKind::Document:
      return EditorParameterOwnerKind::Document;
    case PipelineParameterOwnerKind::Develop:
      return EditorParameterOwnerKind::Develop;
    case PipelineParameterOwnerKind::ColorGrade:
      return EditorParameterOwnerKind::ColorGrade;
    case PipelineParameterOwnerKind::ColorGradeMask:
      return EditorParameterOwnerKind::ColorGradeMask;
    case PipelineParameterOwnerKind::DrtPost:
      return EditorParameterOwnerKind::DrtPost;
  }
  Fail("Pipeline parameter owner_kind is not supported");
}

auto ImagePort() -> PortId { return PortId{"image"}; }

}  // namespace

auto ToPipelineParameterTarget(const EditorParameterTarget& target) -> PipelineParameterTarget {
  const auto target_error = DescribeEditorParameterTargetError(target, target.field_key);
  if (!target_error.empty() && target.owner_kind != EditorParameterOwnerKind::ColorGradeMask) {
    Fail(target_error);
  }
  if (target.owner_kind == EditorParameterOwnerKind::Unspecified) {
    Fail("Editor parameter target requires owner_kind");
  }
  PipelineParameterTarget stored;
  stored.owner_kind             = OwnerKindFromEditor(target.owner_kind);
  stored.node_id                = target.node_id;
  stored.adjustment_instance_id = target.adjustment_instance_id;
  stored.mask_id                = MaskId{target.mask_id};
  stored.field_key              = target.field_key;
  return stored;
}

auto ToEditorParameterTarget(const PipelineParameterTarget& target) -> EditorParameterTarget {
  EditorParameterTarget editor;
  editor.owner_kind             = OwnerKindToEditor(target.owner_kind);
  editor.node_id                = target.node_id;
  editor.adjustment_instance_id = target.adjustment_instance_id;
  editor.mask_id                = std::string{target.mask_id.Value()};
  editor.field_key              = target.field_key;
  return editor;
}

auto ToGraphEdge(const PipelineSceneEdge& edge) -> GraphEdge {
  return GraphEdge{edge.from_node, edge.from_port, edge.to_node, edge.to_port};
}

auto ToPipelineSceneEdge(const GraphEdge& edge) -> PipelineSceneEdge {
  return PipelineSceneEdge{edge.from_node, edge.from_port, edge.to_node, edge.to_port};
}

auto PresentationKeyForOperation(PipelineEditOperationKind kind) -> std::string {
  return "history.operation." + std::string{PipelineEditOperationKindText(kind)};
}

auto RenderReasonForBatch(const PipelineEditBatch& batch) -> std::optional<EditorRenderReason> {
  bool pixel_change = false;
  for (const auto& change : batch.changes) {
    if (std::holds_alternative<RenameColorGradeChange>(change) ||
        std::holds_alternative<SetNodeDeletionProtectionChange>(change)) continue;
    if (const auto* field = std::get_if<SetMaskFieldChange>(&change);
        field && (field->field_key == "deletion_protected" || field->field_key == "display_name")) {
      continue;
    }
    pixel_change = true;
  }
  if (!pixel_change) return std::nullopt;
  switch (batch.operation_kind) {
    case PipelineEditOperationKind::RenameColorGrade:
    case PipelineEditOperationKind::SetNodeDeletionProtection:
      return std::nullopt;
    case PipelineEditOperationKind::AddColorGrade:
    case PipelineEditOperationKind::RemoveColorGrade:
    case PipelineEditOperationKind::ReconnectColorGrade:
    case PipelineEditOperationKind::EditNodeGraph:
      return EditorRenderReason::GraphTopologyChanged;
    case PipelineEditOperationKind::AddMask:
    case PipelineEditOperationKind::RemoveMask:
    case PipelineEditOperationKind::ReplaceMaskSource:
    case PipelineEditOperationKind::SetMaskExpression:
    case PipelineEditOperationKind::SetMaskField:
      return EditorRenderReason::SettledMaskEdit;
    case PipelineEditOperationKind::EditRepairs:
    case PipelineEditOperationKind::SetParameter:
    case PipelineEditOperationKind::SetNodeEnabled:
    case PipelineEditOperationKind::SetNodeMix:
      return EditorRenderReason::SettledAdjustment;
    case PipelineEditOperationKind::Paste:
      return EditorRenderReason::PastedPipelineDocument;
  }
  return EditorRenderReason::SettledAdjustment;
}

auto RenderReasonForHeadMove(const std::vector<EditCommit>& commits)
    -> std::optional<EditorRenderReason> {
  bool pixel_changing = false;
  for (const auto& commit : commits) {
    if (!IsPipelineEditBatchJson(commit.GetPayloadJSON())) {
      pixel_changing = true;
      break;
    }
    const auto batch = PipelineEditBatch::FromJSON(commit.GetPayloadJSON());
    if (RenderReasonForBatch(batch).has_value()) {
      pixel_changing = true;
      break;
    }
  }
  if (!pixel_changing) {
    return std::nullopt;
  }
  return EditorRenderReason::UndoRedo;
}

auto MakeGradeFieldBatch(const PipelineDocument& document, const NodeId& id,
                         const std::vector<GradeFieldWrite>& writes)
    -> std::optional<PipelineEditBatch> {
  const auto* grade = dynamic_cast<const ColorGradeNodeModel*>(document.Graph().FindNode(id));
  if (!grade || writes.empty()) throw std::invalid_argument("Expected fields of one Color Grade");

  // Several controls can modify the same adjustment. Validate them together on one private
  // model per affected adjustment so a later rejection cannot expose any earlier write.
  struct PendingAdjustment {
    EditorParameterTarget           target;
    const IOperatorModel*           original;
    std::unique_ptr<IOperatorModel> edited;
  };
  std::vector<PendingAdjustment> pending;
  for (const auto& change : writes) {
    std::string error;
    auto        target = CompleteSelectedNodeParameterTarget(document, id, change.field, &error);
    if (!target) throw std::invalid_argument(error);
    if (target->owner_kind != EditorParameterOwnerKind::ColorGrade || target->node_id != id)
      throw std::invalid_argument("The named Grade does not own " + change.field);
    const auto* model = grade->FindAdjustment(target->adjustment_instance_id);
    if (!model) throw std::invalid_argument("Missing adjustment for " + change.field);
    auto  found = std::ranges::find(pending, model, &PendingAdjustment::original);
    auto& item =
        found == pending.end()
            ? pending.emplace_back(PendingAdjustment{std::move(*target), model, model->Clone()})
            : *found;
    ApplyColorGradeWrite(*item.edited, change.field, change.write);
  }
  std::optional<PipelineEditBatch> batch;
  for (const auto& item : pending) {
    auto before = item.original->ToJson();
    auto after  = item.edited->ToJson();
    if (before == after) continue;
    if (!batch) {
      batch = MakeSetParameterBatch(item.target, std::move(before), std::move(after), true, true,
                                    std::string(grade->DisplayName()));
    } else {
      AppendSetParameterChange(*batch, item.target, std::move(before), std::move(after));
    }
  }
  return batch;
}

auto MakeSetParameterBatch(const EditorParameterTarget& target, nlohmann::json before_value,
                           nlohmann::json after_value, bool before_enabled, bool after_enabled,
                           std::string node_display_name) -> PipelineEditBatch {
  SetParameterChange change;
  change.target         = ToPipelineParameterTarget(target);
  change.before_value   = std::move(before_value);
  change.after_value    = std::move(after_value);
  change.before_enabled = before_enabled;
  change.after_enabled  = after_enabled;
  nlohmann::json args{{"field_key", target.field_key},
                      {"node_display_name", std::move(node_display_name)},
                      {"node_id", std::string{target.node_id.Value()}}};
  return PipelineEditBatch::Make(PipelineEditOperationKind::SetParameter, {std::move(change)},
                                 PresentationKeyForOperation(PipelineEditOperationKind::SetParameter),
                                 std::move(args));
}

void AppendSetParameterChange(PipelineEditBatch& batch, const EditorParameterTarget& target,
                              nlohmann::json before_value, nlohmann::json after_value) {
  SetParameterChange change;
  change.target         = ToPipelineParameterTarget(target);
  change.before_value   = std::move(before_value);
  change.after_value    = std::move(after_value);
  change.before_enabled = true;
  change.after_enabled  = true;
  batch.changes.emplace_back(std::move(change));
  batch.Validate();
}

auto CaptureAddColorGradeChange(const PipelineDocument& document, const NodeId& before_node_id,
                                const NodeId& new_id) -> AddColorGradeChange {
  if (new_id.Empty()) {
    Fail("AddColorGrade requires a NodeId");
  }
  if (document.Graph().FindNode(new_id) != nullptr) {
    Fail("AddColorGrade duplicate node id: " + std::string{new_id.Value()});
  }
  const auto* incoming = FindSceneImagePredecessor(document.Graph(), before_node_id);
  if (incoming == nullptr) {
    Fail("AddColorGrade insert point has no scene-image predecessor");
  }
  const auto next_name_number = document.NextColorGradeNameNumber();
  if (next_name_number == std::numeric_limits<std::uint64_t>::max()) {
    Fail("AddColorGrade display-name number is exhausted");
  }
  auto node = CreateCleanColorGradeNode(new_id);
  node->SetDisplayName(DefaultColorGradeDisplayName(next_name_number));
  AddColorGradeChange change;
  change.node_id         = new_id;
  change.node            = node->ToJson();
  change.before_next_color_grade_name_number = next_name_number;
  change.after_next_color_grade_name_number  = next_name_number + 1;
  change.predecessor_id  = incoming->from_node;
  change.successor_id    = before_node_id;
  change.incoming_edge   = PipelineSceneEdge{incoming->from_node, incoming->from_port, new_id,
                                             ImagePort()};
  change.outgoing_edge   = PipelineSceneEdge{new_id, ImagePort(), before_node_id, incoming->to_port};
  return change;
}

auto CaptureAddColorGradeAtTopChange(const PipelineDocument& document, const NodeId& new_id,
                                     const NodeId& expected_predecessor_id) -> AddColorGradeChange {
  const auto* drt   = document.Drt();
  const auto* input = drt ? FindSceneImagePredecessor(document.Graph(), drt->Id()) : nullptr;
  if (!input) Fail("AddColorGrade requires one DRT input");
  if (input->from_node != expected_predecessor_id) {
    Fail("The Mask Groups insertion point changed since the request was issued");
  }
  return CaptureAddColorGradeChange(document, drt->Id(), new_id);
}

auto MakeAddColorGradeBatch(AddColorGradeChange change) -> PipelineEditBatch {
  nlohmann::json args{{"node_id", std::string{change.node_id.Value()}}};
  if (change.node.contains("display_name") && change.node.at("display_name").is_string()) {
    args["node_display_name"] = change.node.at("display_name").get<std::string>();
  }
  return PipelineEditBatch::Make(PipelineEditOperationKind::AddColorGrade, {std::move(change)},
                                 PresentationKeyForOperation(PipelineEditOperationKind::AddColorGrade),
                                 std::move(args));
}

auto CaptureRemoveColorGradeChange(const PipelineDocument& document, const NodeId& node_id)
    -> RemoveColorGradeChange {
  const auto* grade = dynamic_cast<const ColorGradeNodeModel*>(document.Graph().FindNode(node_id));
  if (grade == nullptr) {
    Fail("RemoveColorGrade requires a Color Grade");
  }
  const auto* incoming = FindSceneImagePredecessor(document.Graph(), node_id);
  const auto* outgoing = FindSceneImageSuccessor(document.Graph(), node_id);
  if (incoming == nullptr || outgoing == nullptr) {
    Fail("RemoveColorGrade requires a scene-image edge pair");
  }
  RemoveColorGradeChange change;
  change.node_id                = node_id;
  change.was_default_grade      = document.DefaultGradeId() == node_id;
  change.node                   = grade->ToJson();
  change.predecessor_id         = incoming->from_node;
  change.successor_id           = outgoing->to_node;
  change.removed_incoming_edge  = ToPipelineSceneEdge(*incoming);
  change.removed_outgoing_edge  = ToPipelineSceneEdge(*outgoing);
  change.bridge_edge = PipelineSceneEdge{incoming->from_node, incoming->from_port, outgoing->to_node,
                                         outgoing->to_port};
  return change;
}

auto MakeRemoveColorGradeBatch(RemoveColorGradeChange change) -> PipelineEditBatch {
  nlohmann::json args{{"node_id", std::string{change.node_id.Value()}}};
  if (change.node.contains("display_name") && change.node.at("display_name").is_string()) {
    args["node_display_name"] = change.node.at("display_name").get<std::string>();
  }
  return PipelineEditBatch::Make(PipelineEditOperationKind::RemoveColorGrade, {std::move(change)},
                                 PresentationKeyForOperation(PipelineEditOperationKind::RemoveColorGrade),
                                 std::move(args));
}

auto CaptureReconnectColorGradeChange(const PipelineDocument& document, const NodeId& node_id,
                                      const NodeId& new_predecessor_id,
                                      const NodeId& new_successor_id) -> ReconnectColorGradeChange {
  const auto* incoming = FindSceneImagePredecessor(document.Graph(), node_id);
  const auto* outgoing = FindSceneImageSuccessor(document.Graph(), node_id);
  if (incoming == nullptr || outgoing == nullptr) {
    Fail("ReconnectColorGrade requires a scene-image edge pair");
  }
  const auto* destination =
      FindSceneImageEdge(document.Graph(), new_predecessor_id, new_successor_id);
  if (!destination || new_predecessor_id == node_id || new_successor_id == node_id) {
    Fail("ReconnectColorGrade requires one unambiguous destination edge");
  }
  ReconnectColorGradeChange change;
  change.node_id               = node_id;
  change.before_predecessor_id = incoming->from_node;
  change.before_successor_id   = outgoing->to_node;
  change.after_predecessor_id  = new_predecessor_id;
  change.after_successor_id    = new_successor_id;
  change.before_incoming_edge  = ToPipelineSceneEdge(*incoming);
  change.before_outgoing_edge  = ToPipelineSceneEdge(*outgoing);
  change.after_incoming_edge =
      PipelineSceneEdge{new_predecessor_id, destination->from_port, node_id, ImagePort()};
  change.after_outgoing_edge =
      PipelineSceneEdge{node_id, ImagePort(), new_successor_id, destination->to_port};
  return change;
}

auto MakeReconnectColorGradeBatch(ReconnectColorGradeChange change) -> PipelineEditBatch {
  nlohmann::json args{{"node_id", std::string{change.node_id.Value()}}};
  return PipelineEditBatch::Make(
      PipelineEditOperationKind::ReconnectColorGrade, {std::move(change)},
      PresentationKeyForOperation(PipelineEditOperationKind::ReconnectColorGrade), std::move(args));
}

auto MakeRenameColorGradeBatch(const NodeId& node_id, std::string before_name, std::string after_name)
    -> PipelineEditBatch {
  RenameColorGradeChange change;
  change.node_id             = node_id;
  change.before_display_name = std::move(before_name);
  change.after_display_name  = std::move(after_name);
  nlohmann::json args{{"node_display_name", change.after_display_name},
                      {"node_id", std::string{node_id.Value()}}};
  return PipelineEditBatch::Make(PipelineEditOperationKind::RenameColorGrade, {std::move(change)},
                                 PresentationKeyForOperation(PipelineEditOperationKind::RenameColorGrade),
                                 std::move(args));
}

auto MakeSetNodeEnabledBatch(const NodeId& node_id, PipelineEditNodeKind node_kind,
                             bool before_enabled, bool after_enabled,
                             std::string_view node_display_name) -> PipelineEditBatch {
  SetNodeEnabledChange change;
  change.node_id        = node_id;
  change.node_kind      = node_kind;
  change.before_enabled = before_enabled;
  change.after_enabled  = after_enabled;
  nlohmann::json args{{"node_id", std::string{node_id.Value()}}};
  if (!node_display_name.empty()) {
    args["node_display_name"] = std::string{node_display_name};
  }
  return PipelineEditBatch::Make(PipelineEditOperationKind::SetNodeEnabled, {std::move(change)},
                                 PresentationKeyForOperation(PipelineEditOperationKind::SetNodeEnabled),
                                 std::move(args));
}

auto MakeSetNodeMixBatch(const NodeId& node_id, float before_mix, float after_mix)
    -> PipelineEditBatch {
  SetNodeMixChange change;
  change.node_id    = node_id;
  change.before_mix = before_mix;
  change.after_mix  = after_mix;
  nlohmann::json args{{"node_id", std::string{node_id.Value()}}};
  return PipelineEditBatch::Make(PipelineEditOperationKind::SetNodeMix, {std::move(change)},
                                 PresentationKeyForOperation(PipelineEditOperationKind::SetNodeMix),
                                 std::move(args));
}

namespace {
/// Keep every intermediate grade valid in either direction, including the last deletion.
/// Only the settled batch is published. Old implicit lists still encode one change.
auto MembershipChanges(PipelineEditChange member, const NodeId& node, const MaskExpression& before,
                       MaskExpression after) -> std::vector<PipelineEditChange> {
  std::vector<PipelineEditChange> changes;
  if (!before.empty()) changes.emplace_back(SetMaskExpressionChange{node, before, {}});
  changes.push_back(std::move(member));
  if (!after.empty()) changes.emplace_back(SetMaskExpressionChange{node, {}, std::move(after)});
  return changes;
}
}  // namespace

auto MakeAddMaskBatch(const NodeId& node_id, MaskId mask_id, nlohmann::json mask,
                      std::uint32_t display_index, const MaskExpression& before)
    -> PipelineEditBatch {
  AddMaskChange change;
  change.node_id       = node_id;
  change.mask_id       = std::move(mask_id);
  change.mask          = std::move(mask);
  change.display_index = display_index;
  nlohmann::json args{{"node_id", std::string{node_id.Value()}},
                      {"mask_id", std::string{change.mask_id.Value()}}};
  if (change.mask.contains("display_name") && change.mask.at("display_name").is_string()) {
    args["mask_display_name"] = change.mask.at("display_name").get<std::string>();
  }
  auto after = AppendMaskOperand(before, change.mask_id);
  return PipelineEditBatch::Make(
      PipelineEditOperationKind::AddMask,
      MembershipChanges(std::move(change), node_id, before, std::move(after)),
      PresentationKeyForOperation(PipelineEditOperationKind::AddMask), std::move(args));
}

auto MakeRemoveMaskBatch(const NodeId& node_id, MaskId mask_id, nlohmann::json mask,
                         std::uint32_t display_index, const MaskExpression& before,
                         const MaskExpressionEdit& replacement) -> PipelineEditBatch {
  RemoveMaskChange change;
  change.node_id       = node_id;
  change.mask_id       = std::move(mask_id);
  change.mask          = std::move(mask);
  change.display_index = display_index;
  nlohmann::json args{{"node_id", std::string{node_id.Value()}},
                      {"mask_id", std::string{change.mask_id.Value()}}};
  if (change.mask.contains("display_name") && change.mask.at("display_name").is_string()) {
    args["mask_display_name"] = change.mask.at("display_name").get<std::string>();
  }
  auto after = RemoveMaskOperand(before, change.mask_id, replacement);
  return PipelineEditBatch::Make(
      PipelineEditOperationKind::RemoveMask,
      MembershipChanges(std::move(change), node_id, before, std::move(after)),
      PresentationKeyForOperation(PipelineEditOperationKind::RemoveMask), std::move(args));
}

auto MakeReplaceMaskSourceBatch(const NodeId& node_id, const MaskId& mask_id,
                                nlohmann::json before_source, nlohmann::json after_source)
    -> PipelineEditBatch {
  ReplaceMaskSourceChange change;
  change.node_id       = node_id;
  change.mask_id       = mask_id;
  change.before_source = std::move(before_source);
  change.after_source  = std::move(after_source);
  nlohmann::json args{{"node_id", std::string{node_id.Value()}},
                      {"mask_id", std::string{mask_id.Value()}}};
  return PipelineEditBatch::Make(
      PipelineEditOperationKind::ReplaceMaskSource, {std::move(change)},
      PresentationKeyForOperation(PipelineEditOperationKind::ReplaceMaskSource), std::move(args));
}

auto MakeSetMaskFieldBatch(const NodeId& node_id, const MaskId& mask_id, std::string field_key,
                           nlohmann::json before_value, nlohmann::json after_value)
    -> PipelineEditBatch {
  SetMaskFieldChange change;
  change.node_id      = node_id;
  change.mask_id      = mask_id;
  change.field_key    = std::move(field_key);
  change.before_value = std::move(before_value);
  change.after_value  = std::move(after_value);
  nlohmann::json args{{"field_key", change.field_key},
                      {"node_id", std::string{node_id.Value()}},
                      {"mask_id", std::string{mask_id.Value()}}};
  return PipelineEditBatch::Make(PipelineEditOperationKind::SetMaskField, {std::move(change)},
                                 PresentationKeyForOperation(PipelineEditOperationKind::SetMaskField),
                                 std::move(args));
}

auto MakePasteBatch(std::vector<PipelineEditChange> changes) -> PipelineEditBatch {
  return PipelineEditBatch::Make(PipelineEditOperationKind::Paste, std::move(changes),
                                 PresentationKeyForOperation(PipelineEditOperationKind::Paste));
}

auto MakeEditNodeGraphBatch(NodeGraphTopologyChange change) -> PipelineEditBatch {
  nlohmann::json args = nlohmann::json::object();
  if (!change.inserted_nodes.empty() || !change.removed_nodes.empty()) {
    const auto& node = change.inserted_nodes.empty() ? change.removed_nodes.front().node
                                                     : change.inserted_nodes.front().node;
    args["node_display_name"] =
        node.contains("display_name")
            ? node.at("display_name")
            : nlohmann::json(std::string{ReadSceneNode(node)->DisplayName()});
  }
  return PipelineEditBatch::Make(
      PipelineEditOperationKind::EditNodeGraph, {std::move(change)},
      PresentationKeyForOperation(PipelineEditOperationKind::EditNodeGraph), std::move(args));
}

namespace {

auto OriginalEdgeIndex(const PipelineGraph& graph, const PipelineSceneEdge& edge) -> std::uint32_t {
  const auto& edges = graph.Edges();
  const auto  it    = std::find(edges.begin(), edges.end(), ToGraphEdge(edge));
  if (it == edges.end()) Fail("Grade edit requires the original edge");
  return static_cast<std::uint32_t>(it - edges.begin());
}

}  // namespace

auto MakeGradeInsertionBatch(const PipelineDocument& document, AddColorGradeChange add)
    -> PipelineEditBatch {
  const auto&             graph = document.Graph();
  const PipelineSceneEdge original{add.predecessor_id, add.incoming_edge.from_port,
                                   add.successor_id, add.outgoing_edge.to_port};
  const auto              index = OriginalEdgeIndex(graph, original);
  NodeGraphTopologyChange change;
  change.before_next_color_grade_name_number = add.before_next_color_grade_name_number;
  change.after_next_color_grade_name_number  = add.after_next_color_grade_name_number;
  change.inserted_nodes.push_back(
      {std::move(add.node), static_cast<std::uint32_t>(graph.NodeCount())});
  change.disconnected_edges.push_back({original, index});
  change.connected_edges.push_back({std::move(add.incoming_edge), index});
  change.connected_edges.push_back({std::move(add.outgoing_edge), index + 1});
  auto batch             = MakeEditNodeGraphBatch(std::move(change));
  batch.presentation_key = PresentationKeyForOperation(PipelineEditOperationKind::AddColorGrade);
  batch.presentation_args["node_id"] = add.node_id.Value();
  return batch;
}

auto MakeGradeRemovalBatch(const PipelineDocument& document, const NodeId& id)
    -> PipelineEditBatch {
  auto        remove = CaptureRemoveColorGradeChange(document, id);
  const auto& graph  = document.Graph();
  const auto& nodes  = graph.Nodes();
  const auto  it =
      std::find_if(nodes.begin(), nodes.end(), [&](const auto& n) { return n->Id() == id; });
  const auto              in  = OriginalEdgeIndex(graph, remove.removed_incoming_edge);
  const auto              out = OriginalEdgeIndex(graph, remove.removed_outgoing_edge);
  NodeGraphTopologyChange change;
  change.before_next_color_grade_name_number = document.NextColorGradeNameNumber();
  change.after_next_color_grade_name_number  = document.NextColorGradeNameNumber();
  if (remove.was_default_grade) change.removed_default_grade_id = id;
  change.removed_nodes.push_back(
      {std::move(remove.node), static_cast<std::uint32_t>(it - nodes.begin())});
  change.disconnected_edges.push_back({std::move(remove.removed_incoming_edge), in});
  change.disconnected_edges.push_back({std::move(remove.removed_outgoing_edge), out});
  change.connected_edges.push_back({std::move(remove.bridge_edge), std::min(in, out)});
  auto batch             = MakeEditNodeGraphBatch(std::move(change));
  batch.presentation_key = PresentationKeyForOperation(PipelineEditOperationKind::RemoveColorGrade);
  batch.presentation_args["node_id"] = id.Value();
  return batch;
}

namespace {
auto NodeIdFromStoredJson(const nlohmann::json& node) -> NodeId {
  return NodeId{node.at("id").get<std::string>()};
}

auto StoredNodeMatchesLive(const PipelineGraph& graph, std::size_t index, const nlohmann::json& node)
    -> bool {
  if (index >= graph.Nodes().size() || graph.Nodes()[index] == nullptr) {
    return false;
  }
  const auto* live = graph.Nodes()[index].get();
  return live->Id() == NodeIdFromStoredJson(node) && live->ToJson().dump() == node.dump();
}

auto InsertedFromStored(const std::vector<NodeGraphInsertedNode>& nodes)
    -> std::vector<TopologyNodeInsertion> {
  std::vector<TopologyNodeInsertion> inserted;
  inserted.reserve(nodes.size());
  for (const auto& item : nodes) {
    TopologyNodeInsertion insertion;
    insertion.node        = ReadSceneNode(item.node);
    insertion.final_index = item.final_node_index;
    inserted.push_back(std::move(insertion));
  }
  return inserted;
}

auto InsertedFromStored(const std::vector<NodeGraphRemovedNode>& nodes)
    -> std::vector<TopologyNodeInsertion> {
  std::vector<TopologyNodeInsertion> inserted;
  inserted.reserve(nodes.size());
  for (const auto& item : nodes) {
    TopologyNodeInsertion insertion;
    insertion.node        = ReadSceneNode(item.node);
    insertion.final_index = item.original_node_index;
    inserted.push_back(std::move(insertion));
  }
  return inserted;
}

}  // namespace

auto ApplyNodeGraphTopologyChange(PipelineDocument& document, const NodeGraphTopologyChange& change,
                                  PipelineEditApplyDirection direction,
                                  TopologyDeltaStepHook after_step)
    -> std::vector<GraphValidationError> {
  auto error = [](std::string message) {
    return std::vector<GraphValidationError>{
        {GraphValidationCode::InvalidNodeValue, std::move(message)}};
  };

  const bool forward = direction == PipelineEditApplyDirection::Forward;
  const auto expected_counter = forward ? change.before_next_color_grade_name_number
                                        : change.after_next_color_grade_name_number;
  const auto next_counter     = forward ? change.after_next_color_grade_name_number
                                        : change.before_next_color_grade_name_number;
  if (document.NextColorGradeNameNumber() != expected_counter) {
    return error("NodeGraphTopologyChange expected the stored name-counter value");
  }
  const auto& removed_default = change.removed_default_grade_id;
  if (!removed_default.Empty()) {
    if (forward ? document.DefaultGradeId() != removed_default
                : !document.DefaultGradeId().Empty()) {
      return error("NodeGraphTopologyChange default identity does not match the stored value");
    }
    if (std::none_of(change.removed_nodes.begin(), change.removed_nodes.end(),
                     [&](const auto& item) {
                       return NodeIdFromStoredJson(item.node) == removed_default;
                     })) {
      return error("NodeGraphTopologyChange default identity must name a removed Grade");
    }
  } else if (forward && !document.DefaultGradeId().Empty() &&
             std::any_of(change.removed_nodes.begin(), change.removed_nodes.end(),
                         [&](const auto& item) {
                           return NodeIdFromStoredJson(item.node) == document.DefaultGradeId();
                         })) {
    return error("NodeGraphTopologyChange must record removal of the default Grade identity");
  }

  std::vector<TopologyNodeRemoval>   removed;
  std::vector<TopologyNodeInsertion> inserted;
  std::vector<TopologyEdgeRemoval>   disconnected;
  std::vector<TopologyEdgeInsertion> connected;
  try {
    if (forward) {
      for (const auto& item : change.removed_nodes) {
        if (!StoredNodeMatchesLive(document.Graph(), item.original_node_index, item.node)) {
          return error("NodeGraphTopologyChange removed node does not match the live graph");
        }
        removed.push_back(
            TopologyNodeRemoval{NodeIdFromStoredJson(item.node), item.original_node_index});
      }
      inserted = InsertedFromStored(change.inserted_nodes);
      for (const auto& item : change.disconnected_edges) {
        disconnected.push_back(
            TopologyEdgeRemoval{ToGraphEdge(item.edge), item.original_edge_index});
      }
      for (const auto& item : change.connected_edges) {
        connected.push_back(TopologyEdgeInsertion{ToGraphEdge(item.edge), item.final_edge_index});
      }
    } else {
      for (const auto& item : change.inserted_nodes) {
        if (!StoredNodeMatchesLive(document.Graph(), item.final_node_index, item.node)) {
          return error("NodeGraphTopologyChange inserted node does not match the live graph");
        }
        removed.push_back(
            TopologyNodeRemoval{NodeIdFromStoredJson(item.node), item.final_node_index});
      }
      inserted = InsertedFromStored(change.removed_nodes);
      for (const auto& item : change.connected_edges) {
        disconnected.push_back(TopologyEdgeRemoval{ToGraphEdge(item.edge), item.final_edge_index});
      }
      for (const auto& item : change.disconnected_edges) {
        connected.push_back(
            TopologyEdgeInsertion{ToGraphEdge(item.edge), item.original_edge_index});
      }
    }
  } catch (const std::exception& ex) {
    return error(ex.what());
  }

  // Prepare the only potentially allocating default-ID update before mutating the graph.
  NodeId     next_default  = forward ? NodeId{} : removed_default;
  const auto prior_counter = document.NextColorGradeNameNumber();
  try {
    document.SetNextColorGradeNameNumber(next_counter);
    if (after_step) {
      after_step("counter", 0);
    }
    auto errors = document.Graph().ApplyTopologyDelta(removed, std::move(inserted), disconnected,
                                                      connected, after_step);
    if (!errors.empty()) {
      document.SetNextColorGradeNameNumber(prior_counter);
      return errors;
    }
    if (!removed_default.Empty()) {
      document.SetDefaultGradeId(std::move(next_default));
    }
    document.MarkTopologyChanged();
    return {};
  } catch (...) {
    document.SetNextColorGradeNameNumber(prior_counter);
    throw;
  }
}

auto PublishTypedPipelineEdit(MiniGitWorkingHistory& history, const PipelineEditBatch& batch)
    -> MiniGitEditAppendResult {
  return history.PublishPreparedEdit(history.PrepareAppendEdit(batch));
}

}  // namespace altraw
