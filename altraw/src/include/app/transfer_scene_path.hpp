//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdexcept>
#include <vector>

#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"

namespace altraw {

/// Whole-graph copies include disconnected Grades after the connected producers.
/// Serial selections and presets keep the original path and leave detached Grades local.
enum class TransferScope { Serial, WholeGraph };

/// Return borrowed Grade owners in producer order, then detached Grades in document order.
inline auto TransferGrades(const PipelineDocument& document, TransferScope scope)
    -> std::vector<const ColorGradeNodeModel*> {
  auto grades = ColorGradesOnImageBackbone(document);
  if (scope == TransferScope::WholeGraph) {
    for (const auto& id : document.Graph().DetachedColorGradeNodeIds()) {
      grades.push_back(static_cast<const ColorGradeNodeModel*>(document.Graph().FindNode(id)));
    }
  }
  return grades;
}

/// A serial package encodes one ordered list of Grades. Check both source and destination
/// before selecting values, allocating IDs or accessing assets. Detached Grades stay local.
inline void RequireSerialTransferPath(const PipelineDocument& document) {
  const auto& graph = document.Graph();
  const auto  path  = graph.ImageBackboneNodeIds();
  if (path.empty()) {
    throw std::runtime_error("Transfer requires a complete serial path from Develop to DRT");
  }
  for (std::size_t i = 1; i + 1 < path.size(); ++i) {
    if (graph.FindNode(path[i])->Type() != type_ids::ColorGradeNode()) {
      throw std::runtime_error("Transfer cannot encode this scene node");
    }
  }
}

}  // namespace altraw
