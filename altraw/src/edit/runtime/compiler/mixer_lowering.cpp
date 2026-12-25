//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "mixer_lowering.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "scene_lowering.hpp"

namespace altraw::compiler {
namespace {
using Kind = CompiledValueKind;

/// One public scene output per producer makes the original split ID a unique suffix.
auto ChangeId(const NodeId& owner, const GraphValueId& split) -> GraphValueId {
  return {owner, PortId{"runtime.change." + std::string{split.producer.Value()}}};
}
}  // namespace

MixerLowering::MixerLowering(const PipelineGraph& graph, const SceneTraversal& scene,
                             const std::map<GraphValueId, GraphValueId>& resolved,
                             ExecutionPlan&                              plan)
    : graph_(graph), scene_(scene), resolved_(resolved), plan_(plan) {
  if (scene.previous.empty()) return;
  for (const auto& id : scene.order) {
    const auto* mixer = dynamic_cast<const MixerNodeModel*>(graph.FindNode(id));
    if (!mixer) continue;
    const auto& split = scene.previous.at(id);
    VisitSceneInputs(graph, *mixer, [&](const GraphEdge& edge) {
      GraphValueId tip{edge.from_node, edge.from_port};
      while (tip != split) {
        if (!changes_[tip.producer].try_emplace(split).second) break;
        // An inner group is one step from its own split. Never recount its branches.
        tip = scene.previous.at(tip.producer);
      }
    });
  }
}

auto MixerLowering::Participates(const NodeId& id) const -> bool { return changes_.contains(id); }

auto MixerLowering::Initial(const GraphValueId& reference, bool direct) -> GraphValueId {
  auto& values              = direct ? direct_ : empty_;
  const auto [it, inserted] = values.try_emplace(reference);
  if (inserted) {
    it->second = {reference.producer, PortId{direct ? "runtime.direct" : "runtime.empty"}};
    PushPass(plan_, direct ? GpuPassKind::DirectContribution : GpuPassKind::EmptyContribution,
             reference.producer, {{PortId{"reference"}, resolved_.at(reference), Kind::SceneImage}},
             {{it->second, Kind::Contribution}});
  }
  return it->second;
}

auto MixerLowering::Prior(const NodeId& id, const GraphValueId& reference) -> GraphValueId {
  const auto& previous = scene_.previous.at(id);
  if (previous == reference) return Initial(reference, false);
  return changes_.at(previous.producer).at(reference);
}

void MixerLowering::SkipGrade(const NodeId& id) {
  if (!Participates(id)) return;
  for (auto& [reference, output] : changes_.at(id)) output = Prior(id, reference);
}

void MixerLowering::MixGrade(const CompiledGradeNode& grade) {
  if (!Participates(grade.node_id)) return;
  bool write_scene = true;
  for (auto& [reference, output] : changes_.at(grade.node_id)) {
    output = ChangeId(grade.node_id, reference);
    std::vector<CompiledPassInput> reads{
        {PortId{"image"}, grade.scene_input, Kind::SceneImage},
        {PortId{"adjusted"}, {grade.node_id, PortId{"runtime.adjusted"}}, Kind::AdjustedGrade},
        {PortId{"reference"}, resolved_.at(reference), Kind::SceneImage},
        {PortId{"prior"}, Prior(grade.node_id, reference), Kind::Contribution}};
    if (grade.mask_stack) reads.push_back({PortId{"mask"}, grade.mask_output, Kind::Mask});
    std::vector<CompiledPassOutput> writes;
    if (write_scene) writes.push_back({grade.scene_output, Kind::SceneImage});
    writes.push_back({output, Kind::Contribution});
    PushPass(plan_, write_scene ? GpuPassKind::GradeMix : GpuPassKind::GradeContribution,
             grade.node_id, std::move(reads), std::move(writes));
    write_scene = false;
  }
}

void MixerLowering::LowerMixer(const MixerNodeModel& mixer) {
  const auto&             id    = mixer.Id();
  const auto&             split = scene_.previous.at(id);
  const CompiledPassInput reference{PortId{"reference"}, resolved_.at(split), Kind::SceneImage};
  std::vector<const GraphEdge*> branches;
  VisitSceneInputs(graph_, mixer, [&](const GraphEdge& edge) { branches.push_back(&edge); });
  if (!mixer.Mode()) {
    std::sort(branches.begin(), branches.end(),
              [](const auto* a, const auto* b) { return a->to_port < b->to_port; });
  }

  // Prefix opaque document ports so that even a port named "reference" stays distinct.
  const auto branch = [&](const GraphEdge& edge) -> CompiledPassInput {
    const GraphValueId tip{edge.from_node, edge.from_port};
    const auto value = tip == split ? Initial(split, true) : changes_.at(tip.producer).at(split);
    return {PortId{"branch." + std::string{edge.to_port.Value()}}, value, Kind::Contribution};
  };
  auto accumulated = branch(*branches.at(0));
  for (std::size_t i = 1; i < branches.size(); ++i) {
    const auto         next = branch(*branches[i]);
    const GraphValueId result{id,
                              PortId{"runtime.step." + std::string{branches[i]->to_port.Value()}}};
    PushPass(plan_, mixer.Mode() ? GpuPassKind::LayerMix : GpuPassKind::ParallelMix, id,
             {reference, accumulated, next}, {{result, Kind::Contribution}});
    accumulated = {PortId{"accumulator"}, result, Kind::Contribution};
  }
  PushPass(plan_, GpuPassKind::MixerScene, id, {reference, accumulated},
           {{{id, PortId{"image"}}, Kind::SceneImage}});

  if (!Participates(id)) return;
  for (auto& [outer, output] : changes_.at(id)) {
    if (outer == split) {
      output = accumulated.source;
      continue;
    }
    output = ChangeId(id, outer);
    PushPass(plan_, GpuPassKind::RebaseContribution, id,
             {{PortId{"reference"}, resolved_.at(outer), Kind::SceneImage},
              {PortId{"split"}, reference.source, Kind::SceneImage},
              {PortId{"prior"}, Prior(id, outer), Kind::Contribution},
              {PortId{"inner"}, accumulated.source, Kind::Contribution}},
             {{output, Kind::Contribution}});
  }
}

}  // namespace altraw::compiler
