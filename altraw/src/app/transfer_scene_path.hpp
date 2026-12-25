//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdexcept>

#include "edit/graph/pipeline_document.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"

namespace altraw {

/// A transfer package encodes one ordered list of Grades. Check both source and destination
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
