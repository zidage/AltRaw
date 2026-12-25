//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "scene_lowering.hpp"

#include <algorithm>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>

#include "edit/graph/adjustment_ownership.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/graph/scene_topology.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "mixer_lowering.hpp"

namespace altraw::compiler {
auto ImageInput(const GpuPassDesc& pass) -> const GraphValueId& {
  for (const auto& input : pass.inputs) {
    if (input.port.Value() == "image") return input.source;
  }
  throw std::runtime_error("Missing image input on " + std::string{pass.owner.Value()});
}

static auto NextOrdinal(const ExecutionPlan& plan, GpuPassKind kind) -> std::uint32_t {
  std::uint32_t ordinal = 0;
  for (const auto& pass : plan.passes) {
    if (pass.kind == kind) {
      ++ordinal;
    }
  }
  return ordinal;
}

void PushPass(ExecutionPlan& plan, GpuPassKind kind, NodeId owner,
              std::vector<CompiledPassInput> inputs, std::vector<CompiledPassOutput> outputs,
              std::vector<AdjustmentInstanceId> parameters, MaskId mask_id) {
  const auto ordinal = NextOrdinal(plan, kind);
  plan.passes.push_back(MakeGpuPass(kind, std::move(owner), ordinal, std::move(inputs),
                                    std::move(outputs), {}, std::move(parameters),
                                    std::move(mask_id)));
}

namespace {
auto CompileDrt(const DrtNodeModel& drt, GraphValueId scene_input, ExecutionPlan& plan)
    -> CompiledDrtNode {
  CompiledDrtNode compiled;
  compiled.node_id        = drt.Id();
  compiled.scene_input    = scene_input;
  compiled.scene_linear   = GraphValueId{drt.Id(), PortId{"runtime.scene_linear"}};
  compiled.scene_output   = GraphValueId{drt.Id(), PortId{"runtime.display_base"}};
  compiled.display_output = GraphValueId{drt.Id(), PortId{"display"}};

  std::vector<OperatorTypeId>       drt_types;
  std::vector<AdjustmentInstanceId> parameters;
  drt_types.reserve(drt.AdjustmentCount());
  parameters.reserve(drt.AdjustmentCount());
  compiled.post_adjustments.reserve(drt.AdjustmentCount());
  compiled.steps.push_back(CompiledDrtStep{CompiledDrtStepKind::DisplayTransform,
                                           {},
                                           OperatorTypeId{},
                                           compiled.scene_linear,
                                           compiled.scene_output});
  GraphValueId step_input = compiled.scene_output;
  for (std::size_t index = 0; index < drt.AdjustmentCount(); ++index) {
    const auto& type = drt.AdjustmentAt(index).Type();
    drt_types.push_back(type);
    const auto algorithm = CompileAdjustmentAlgorithm(type);
    if (algorithm != CompiledAdjustmentAlgorithm::Neighborhood) {
      throw std::runtime_error(
          "GraphCompiler: DRT/Post adjustment is not a neighborhood operation");
    }
    const auto instance = drt.AdjustmentIdAt(index);
    compiled.post_adjustments.push_back({instance, type, algorithm});
    parameters.push_back(instance);
    const GraphValueId step_output{drt.Id(), PortId{"runtime.post." + std::to_string(index)}};
    compiled.steps.push_back(CompiledDrtStep{CompiledDrtStepKind::Neighborhood, instance, type,
                                             step_input, step_output});
    step_input = step_output;
  }
  RequireCompleteDrtPostTypes(drt_types, "GraphCompiler DRT");
  if (compiled.steps.size() >= 2) {
    compiled.steps.back().output = compiled.display_output;
  }

  // Always compiled: strength 0 still decodes ACEScc to linear, so a strength edit never
  // recompiles and the DRT never repeats the transfer-function decode.
  PushPass(plan, GpuPassKind::DiffusionFilter, drt.Id(),
           {{PortId{"image"}, compiled.scene_input, CompiledValueKind::SceneImage}},
           {{compiled.scene_linear, CompiledValueKind::LinearAp1}});
  PushPass(plan, GpuPassKind::Drt, drt.Id(),
           {{PortId{"image"}, compiled.scene_linear, CompiledValueKind::LinearAp1}},
           {{compiled.scene_output, CompiledValueKind::DisplayImage},
            {compiled.display_output, CompiledValueKind::DisplayImage}},
           std::move(parameters));
  return compiled;
}

/// Bind each input in its declared position. A hidden Grade has already resolved to its input.
auto ResolveInputs(const PipelineGraph& graph, const INodeModel& node,
                   const std::map<GraphValueId, GraphValueId>& resolved)
    -> std::vector<CompiledPassInput> {
  std::vector<CompiledPassInput> inputs;
  VisitSceneInputs(graph, node, [&](const GraphEdge& edge) {
    const auto it = resolved.find({edge.from_node, edge.from_port});
    if (it == resolved.end()) {
      throw std::runtime_error(
          "GraphCompiler: missing producer " + std::string{edge.from_node.Value()} + "." +
          std::string{edge.from_port.Value()} + " for " + std::string{edge.to_node.Value()} + "." +
          std::string{edge.to_port.Value()});
    }
    inputs.push_back({edge.to_port, it->second, CompiledValueKind::SceneImage});
  });
  return inputs;
}

auto OperationFor(const INodeModel& node, std::span<const SceneOperation> operations)
    -> GpuPassKind {
  if (node.Type() == type_ids::ColorGradeNode()) return GpuPassKind::PrimaryColorGrade;
  if (node.Type() == type_ids::DrtNode()) return GpuPassKind::Drt;
  if (MixerNodeModel::IsMixer(node.Type().Text())) return GpuPassKind::MixerScene;
  for (const auto& operation : operations) {
    if (operation.type == node.Type() && operation.kind == GpuPassKind::SceneJoin) {
      return operation.kind;
    }
  }
  throw std::runtime_error("GraphCompiler: unsupported operation " +
                           std::string{node.Type().Text()} + " on " +
                           std::string{node.Id().Value()});
}

}  // namespace

auto SceneOrder(const PipelineDocument& document) -> SceneTraversal {
  const auto& graph = document.Graph();
  auto        scene = TraverseScene(graph);
  if (scene.order.empty()) {
    // Only the failed path needs the detailed graph diagnostic.
    auto errors = graph.Validate();
    if (errors.empty()) errors = ValidateSceneTopology(graph);
    throw std::runtime_error(
        "GraphCompiler: " + (errors.empty() ? std::string{"empty scene"} : errors.front().message));
  }
  if (!document.Develop() || !document.Drt()) {
    throw std::runtime_error("GraphCompiler: missing Develop or DRT endpoint");
  }
  return scene;
}

void LowerScene(const PipelineDocument& document, ExecutionPlan& plan, const SceneTraversal& scene,
                std::span<const SceneOperation> operations) {
  const auto&                          graph = document.Graph();
  std::map<GraphValueId, GraphValueId> resolved{{plan.develop_output, plan.develop_output}};
  MixerLowering                        mixers(graph, scene, resolved, plan);
  for (const auto& id : scene.order) {
    if (id == plan.develop_output.producer) continue;
    const auto& node   = *graph.FindNode(id);
    const auto  kind   = OperationFor(node, operations);
    if (kind == GpuPassKind::MixerScene) {
      const auto* mixer = dynamic_cast<const MixerNodeModel*>(&node);
      if (!mixer)
        throw std::runtime_error("GraphCompiler: invalid Mixer " + std::string{id.Value()});
      mixers.LowerMixer(*mixer);
      const GraphValueId output{id, mixer->OutputPorts().front().id};
      resolved.emplace(output, output);
      continue;
    }
    auto inputs = ResolveInputs(graph, node, resolved);
    if (kind == GpuPassKind::Drt) {
      plan.drt            = CompileDrt(*document.Drt(), inputs.at(0).source, plan);
      plan.display_output = plan.drt.display_output;
      continue;
    }
    const auto outputs = node.OutputPorts();
    if (outputs.size() != 1 || outputs.front().data_type != PortDataType::SceneImage ||
        std::ranges::any_of(node.InputPorts(), [](const auto& port) {
          return port.data_type != PortDataType::SceneImage;
        })) {
      throw std::runtime_error("GraphCompiler: unsupported scene ports on " +
                               std::string{id.Value()});
    }
    const GraphValueId output{id, outputs.front().id};
    if (kind == GpuPassKind::PrimaryColorGrade) {
      const auto* grade = dynamic_cast<const ColorGradeNodeModel*>(&node);
      if (!grade)
        throw std::runtime_error("GraphCompiler: invalid Grade " + std::string{id.Value()});
      const auto& input = inputs.at(0).source;
      if (!grade->Enabled()) {
        mixers.SkipGrade(id);
        resolved.emplace(output, input);
        continue;
      }
      plan.grade_nodes.push_back(LowerGrade(*grade, input, plan, mixers.Participates(id)));
      mixers.MixGrade(plan.grade_nodes.back());
    } else {
      PushPass(plan, kind, id, std::move(inputs), {{output, CompiledValueKind::SceneImage}});
    }
    resolved.emplace(output, output);
  }
}

}  // namespace altraw::compiler
