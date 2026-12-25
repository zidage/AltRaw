//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <functional>
#include <variant>
#include <vector>

#include "edit/graph/graph_ids.hpp"
#include "edit/graph/graph_validation.hpp"
#include "edit/graph/pipeline_graph.hpp"

namespace altraw {

/// Visit connected scene inputs in declaration order. The callback must not mutate the graph.
/// Edge references remain valid until the graph changes.
void               VisitSceneInputs(const PipelineGraph& graph, const INodeModel& node,
                                    const std::function<void(const GraphEdge&)>& visit);

/// Check both directions of scene reachability. Use PipelineGraph::Validate for ports and cycles.
[[nodiscard]] auto ValidateSceneTopology(const PipelineGraph& graph)
    -> std::vector<GraphValidationError>;

/// Find the nearest common scene output before visibility changes. Returns the first graph
/// diagnostic for invalid edges, unreachable nodes, ambiguous joins or overlapping branches.
[[nodiscard]] auto ResolveMixerSplit(const PipelineGraph& graph, const NodeId& mixer)
    -> std::variant<GraphValueId, GraphValidationError>;

/// Walk upstream from DRT. Return each producer once before its readers, or empty for an invalid
/// graph.
[[nodiscard]] auto ConnectedSceneNodeIds(const PipelineGraph& graph) -> std::vector<NodeId>;

}  // namespace altraw
