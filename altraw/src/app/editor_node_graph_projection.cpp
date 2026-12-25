//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/editor_node_graph_projection.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <utility>

#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/graph/scene_topology.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"

namespace altraw {
namespace {

auto ContainsNode(const std::vector<NodeId>& ids, const NodeId& id) -> bool {
  return std::find(ids.begin(), ids.end(), id) != ids.end();
}

}  // namespace

auto EditorNodeGraphProjection::KindOf(const INodeModel& node) -> EditorNodeKind {
  if (node.Type() == type_ids::DevelopNode()) {
    return EditorNodeKind::Develop;
  }
  if (node.Type() == type_ids::ColorGradeNode()) {
    return EditorNodeKind::ColorGrade;
  }
  if (node.Type() == type_ids::DrtNode()) {
    return EditorNodeKind::Drt;
  }
  if (node.Type() == type_ids::ParallelMixerNode()) return EditorNodeKind::ParallelMixer;
  if (node.Type() == type_ids::LayerMixerNode()) return EditorNodeKind::LayerMixer;
  throw std::invalid_argument("Unsupported Nodes-page node type: " +
                              std::string{node.Type().Text()});
}

auto EditorNodeGraphProjection::ProjectNode(const INodeModel& node) -> EditorNodeProjection {
  EditorNodeProjection projected;
  projected.node_id      = node.Id();
  projected.node_kind    = KindOf(node);
  projected.display_name = std::string{node.DisplayName()};
  if (const auto* mixer = dynamic_cast<const MixerNodeModel*>(&node)) {
    for (const auto& port : mixer->InputPorts()) projected.mixer_inputs.push_back(port.id);
    projected.layer_mode = mixer->Mode();
  }
  if (projected.node_kind != EditorNodeKind::ColorGrade) {
    return projected;
  }
  const auto* grade = dynamic_cast<const ColorGradeNodeModel*>(&node);
  if (grade == nullptr) {
    throw std::invalid_argument("Color Grade type has an invalid model");
  }
  projected.deletion_protected = grade->DeletionProtected();
  projected.hidden             = !grade->Enabled();
  projected.masks.reserve(grade->MaskCount());
  for (const auto& mask : grade->Masks()) {
    projected.masks.push_back({mask.id, GetMaskSourceKind(mask.source)});
  }
  return projected;
}

auto EditorNodeGraphProjection::Build(const PipelineDocument& document,
                                      std::uint64_t session_generation) -> EditorNodeGraphSnapshot {
  const auto backbone = ConnectedSceneNodeIds(document.Graph());
  if (backbone.empty()) {
    throw std::invalid_argument("EditorNodeGraphProjection requires a valid image backbone");
  }

  const auto detached = document.Graph().DetachedColorGradeNodeIds();

  EditorNodeGraphSnapshot snapshot;
  snapshot.session_generation = session_generation;
  snapshot.nodes.reserve(backbone.size() + detached.size());

  for (const auto& node_id : backbone) {
    const auto* node = document.Graph().FindNode(node_id);
    if (node == nullptr) {
      throw std::invalid_argument(
          "EditorNodeGraphProjection image backbone contains an unknown node");
    }

    snapshot.nodes.push_back(ProjectNode(*node));
  }
  for (const auto& node_id : detached) {
    auto projected     = ProjectNode(*document.Graph().FindNode(node_id));
    projected.detached = true;
    snapshot.nodes.push_back(std::move(projected));
  }

  // Reachability already checked every endpoint. Preserve the original edge indices.
  snapshot.edges.reserve(document.Graph().Edges().size());
  for (const auto& edge : document.Graph().Edges()) {
    snapshot.edges.push_back({edge.from_node, edge.from_port, edge.to_node, edge.to_port});
  }
  snapshot.default_grade_id = document.DefaultGradeId();
  return snapshot;
}

namespace {
struct OperandPosition {
  std::size_t leaf;
  std::size_t end;
  std::size_t incoming;
  std::string opening;
  std::string closing;
};

auto OrderedTerms(const ColorGradeNodeModel& grade) -> MaskExpression {
  if (!grade.Expression().empty()) return grade.Expression();
  MaskExpression terms;
  for (const auto& mask : grade.Masks()) {
    terms.push_back({MaskOp::Leaf, mask.id});
    if (terms.size() > 1) terms.push_back({MaskOp::Add});
  }
  return terms;
}

// The first leaf of a right subtree carries its incoming operator. Parentheses
// distinguish right subtrees from the ordinary left-to-right accumulation.
auto LocateOperands(const MaskExpression& terms) -> std::vector<OperandPosition> {
  std::vector<OperandPosition> rows;
  std::vector<std::size_t>     stack;
  for (std::size_t i = 0; i < terms.size(); ++i) {
    const auto op = terms[i].op;
    if (op == MaskOp::Leaf) {
      stack.push_back(rows.size());
      rows.push_back({i, i + 1, terms.size(), {}, {}});
      continue;
    }
    const auto first = stack.back();
    auto&      row   = rows[first];
    if (op == MaskOp::Complement && row.end == i) {
      ++row.end;
      continue;
    }
    const bool unary = op == MaskOp::Group || op == MaskOp::Complement;
    if (unary || (first + 1 < rows.size() && terms[i - 1].op != MaskOp::Group)) {
      row.opening.insert(0, op == MaskOp::Complement                   ? "¬("
                            : op == MaskOp::Group && !terms[i].enabled ? "⊘("
                                                                       : "(");
      rows.back().closing += ")";
    }
    if (!unary) {
      row.incoming = i;
      stack.pop_back();
    }
  }
  return rows;
}
}  // namespace

auto MakeMaskRowEdit(const PipelineDocument& document, const NodeId& node, const MaskId& mask,
                     MaskOp operation, int destination) -> MaskExpressionEdit {
  const auto* grade = dynamic_cast<const ColorGradeNodeModel*>(document.Graph().FindNode(node));
  if (!grade) throw std::invalid_argument("Select a Color Grade");
  MaskExpressionEdit edit;
  edit.expected     = OrderedTerms(*grade);
  const auto& terms = edit.expected;
  const auto  rows  = LocateOperands(terms);
  const auto  it    = std::find_if(rows.begin(), rows.end(),
                                   [&](const auto& row) { return terms[row.leaf].mask == mask; });
  if (it == rows.end()) throw std::invalid_argument("Mask is no longer in this group");
  auto& next = edit.replacement;
  next       = terms;
  if (operation == MaskOp::Complement) {
    if (it->end > it->leaf + 1)
      next.erase(next.begin() + it->end - 1);
    else
      next.insert(next.begin() + it->end, MaskTerm{MaskOp::Complement});
  } else if (operation == MaskOp::Leaf) {
    const auto from = static_cast<int>(it - rows.begin());
    if (destination < 0 || destination >= static_cast<int>(rows.size()))
      throw std::invalid_argument("Move within the Mask Group");
    const int lo = std::min(from, destination), hi = std::max(from, destination);
    for (int i = lo; i < hi; ++i) {
      if (!rows[i].closing.empty() || !rows[i + 1].opening.empty())
        throw std::invalid_argument("Cannot move a mask across a group boundary");
    }
    // The incoming operation of a subtree belongs to the entire subtree.
    const bool starts_group = lo == 0 || !rows[lo].opening.empty();
    const auto source_at    = [&](int i) {
      return i == destination ? from : i + (from < destination ? 1 : -1);
    };
    for (int i = lo + (starts_group ? 1 : 0); i <= hi; ++i) {
      int source = source_at(i);
      if (starts_group && source == lo) source = source_at(lo);
      next[rows[i].incoming] = terms[rows[source].incoming];
    }
    // Replace from the end so earlier indices survive variable-length complements.
    for (int i = hi; i >= lo; --i) {
      const int  source = source_at(i);
      const auto pos    = next.erase(next.begin() + rows[i].leaf, next.begin() + rows[i].end);
      next.insert(pos, terms.begin() + rows[source].leaf, terms.begin() + rows[source].end);
    }
  } else {
    if (operation < MaskOp::Add || operation > MaskOp::Xor || it == rows.begin())
      throw std::invalid_argument("The first mask starts the selection");
    next[it->incoming].op = operation;
  }
  ValidateMaskExpression(next, grade->Masks());
  return edit;
}

auto EditorNodeGraphProjection::BuildMaskGroups(const PipelineDocument& document)
    -> EditorMaskGroupSnapshot {
  const auto backbone = ConnectedSceneNodeIds(document.Graph());
  if (backbone.empty()) {
    throw std::invalid_argument("EditorMaskGroupProjection requires a valid image backbone");
  }

  // Downstream-first backbone order, then detached groups in storage order.
  std::vector<NodeId> group_ids(backbone.rbegin(), backbone.rend());
  const auto          detached = document.Graph().DetachedColorGradeNodeIds();
  group_ids.insert(group_ids.end(), detached.begin(), detached.end());

  EditorMaskGroupSnapshot snapshot;
  snapshot.groups.reserve(group_ids.size());

  for (const auto& node_id : group_ids) {
    const auto* node = document.Graph().FindNode(node_id);
    if (node == nullptr) {
      throw std::invalid_argument(
          "EditorMaskGroupProjection image backbone contains an unknown node");
    }
    if (node->Type() != type_ids::ColorGradeNode()) {
      continue;
    }
    const auto* grade = dynamic_cast<const ColorGradeNodeModel*>(node);
    if (grade == nullptr) {
      throw std::invalid_argument("Color Grade type has an invalid model");
    }
    EditorMaskGroupRow group;
    group.node_id            = node_id;
    group.display_name       = std::string{node->DisplayName()};
    group.enabled            = grade->Enabled();
    group.detached           = !ContainsNode(backbone, node_id);
    group.deletion_protected = grade->DeletionProtected();
    group.masks.reserve(grade->MaskCount());
    const auto terms = OrderedTerms(*grade);
    for (const auto& pos : LocateOperands(terms)) {
      const auto&            mask = *grade->FindMask(terms[pos.leaf].mask);
      EditorMaskGroupMaskRow row;
      row.operation          = pos.incoming == terms.size() ? MaskOp::Leaf : terms[pos.incoming].op;
      row.operand_inverted   = (pos.end - pos.leaf - 1) % 2 != 0;
      row.opening            = pos.opening;
      row.closing            = pos.closing;
      row.node_id            = node_id;
      row.mask_id            = mask.id;
      row.source_kind        = GetMaskSourceKind(mask.source);
      row.display_name       = mask.display_name;
      row.enabled            = mask.enabled;
      row.deletion_protected = mask.deletion_protected;
      row.invert             = mask.invert;
      row.opacity            = mask.opacity;
      group.masks.push_back(std::move(row));
    }
    snapshot.groups.push_back(std::move(group));
  }
  return snapshot;
}

}  // namespace altraw
