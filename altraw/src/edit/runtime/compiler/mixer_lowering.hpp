//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <map>

#include "edit/graph/mixer_node_model.hpp"
#include "edit/graph/scene_topology.hpp"
#include "edit/runtime/execution_plan.hpp"

namespace altraw::compiler {

/// One compilation. The graph, traversal and resolved scene bindings outlive this object.
/// A producer can feed multiple groups. Only its change depends on the original split.
class MixerLowering {
 public:
  /// Collect the required (producer, split) pairs before visibility aliases any outputs.
  MixerLowering(const PipelineGraph& graph, const SceneTraversal& scene,
                const std::map<GraphValueId, GraphValueId>& resolved, ExecutionPlan& plan);

  /// True when the Grade must expose its adjustment before the final mix.
  [[nodiscard]] auto Participates(const NodeId& id) const -> bool;
  /// Forward earlier changes through a hidden Grade without adding coverage.
  void               SkipGrade(const NodeId& id);
  /// Write the ordinary scene once and one contribution per distinct split.
  void               MixGrade(const CompiledGradeNode& grade);
  /// Reduce in stable port or Layer order, then expose one scene and any outer changes.
  void               LowerMixer(const MixerNodeModel& mixer);

 private:
  /// Read a completed branch prefix, starting at zero coverage at the split.
  auto                  Prior(const NodeId& id, const GraphValueId& reference) -> GraphValueId;
  /// Define a constant change once per split. Only a direct input has full coverage.
  auto                  Initial(const GraphValueId& reference, bool direct) -> GraphValueId;

  const PipelineGraph&  graph_;
  const SceneTraversal& scene_;
  const std::map<GraphValueId, GraphValueId>&            resolved_;
  ExecutionPlan&                                         plan_;
  std::map<NodeId, std::map<GraphValueId, GraphValueId>> changes_;
  std::map<GraphValueId, GraphValueId>                   empty_;
  std::map<GraphValueId, GraphValueId>                   direct_;
};

}  // namespace altraw::compiler
