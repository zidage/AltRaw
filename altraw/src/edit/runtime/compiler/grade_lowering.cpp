//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "edit/graph/adjustment_ownership.hpp"
#include "edit/mask/mask_model.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "scene_lowering.hpp"

namespace altraw::compiler {
auto CompileAdjustmentAlgorithm(const OperatorTypeId& type) -> CompiledAdjustmentAlgorithm {
  if (type == type_ids::Shadows() || type == type_ids::Highlights()) {
    return CompiledAdjustmentAlgorithm::LocalLaplacian;
  }
  if (type == type_ids::GradeSkinRetouch() || type == type_ids::Clarity() ||
      type == type_ids::GradeClarity() || type == type_ids::Sharpen() ||
      type == type_ids::GradeSharpen() || type == type_ids::Halation() ||
      type == type_ids::FilmGrain()) {
    return CompiledAdjustmentAlgorithm::Neighborhood;
  }
  return CompiledAdjustmentAlgorithm::Pointwise;
}

namespace {
auto StageKindFor(CompiledAdjustmentAlgorithm algorithm) -> CompiledGradeStageKind {
  switch (algorithm) {
    case CompiledAdjustmentAlgorithm::LocalLaplacian:
      return CompiledGradeStageKind::LocalLaplacian;
    case CompiledAdjustmentAlgorithm::Neighborhood:
      return CompiledGradeStageKind::Neighborhood;
    case CompiledAdjustmentAlgorithm::Pointwise:
      return CompiledGradeStageKind::Pointwise;
  }
  return CompiledGradeStageKind::Pointwise;
}

void AppendGradeStage(CompiledGradeNode& grade, CompiledAdjustmentAlgorithm algorithm) {
  const auto kind  = StageKindFor(algorithm);
  const auto index = static_cast<std::uint32_t>(grade.adjustments.size() - 1);
  if (!grade.stages.empty()) {
    auto& last = grade.stages.back();
    if (last.kind == kind && kind != CompiledGradeStageKind::Neighborhood) {
      ++last.count;
      return;
    }
  }
  grade.stages.push_back(CompiledGradeStage{kind, index, 1});
}

auto CompileGradeOwnedMaskStack(const ColorGradeNodeModel& grade, GraphValueId scene_input,
                                ExecutionPlan& plan) -> std::optional<CompiledMaskStack> {
  if (grade.MaskCount() == 0) {
    return std::nullopt;
  }

  CompiledMaskStack stack;
  stack.owner_node_id = grade.Id();
  stack.union_output  = MaskUnionValue(grade.Id());
  stack.sources.reserve(grade.MaskCount());
  for (const auto& mask : grade.Masks()) {
    CompiledMaskSource compiled;
    compiled.owner_node_id    = grade.Id();
    compiled.mask_id          = mask.id;
    compiled.source_kind      = GetMaskSourceKind(mask.source);
    compiled.source_output    = MaskSourceValue(grade.Id(), mask.id);
    compiled.effective_output = compiled.source_output;
    compiled.range_input      = scene_input;
    stack.sources.push_back(std::move(compiled));
  }
  std::sort(stack.sources.begin(), stack.sources.end(),
            [](const CompiledMaskSource& lhs, const CompiledMaskSource& rhs) {
              return lhs.mask_id < rhs.mask_id;
            });

  std::vector<CompiledPassInput> union_inputs;
  union_inputs.reserve(stack.sources.size());
  for (const auto& compiled : stack.sources) {
    PushPass(plan, GpuPassKind::MaskEvaluate, grade.Id(),
             {{PortId{"image"}, plan.geometry_output, CompiledValueKind::SourceRgb},
              {PortId{"range"}, compiled.range_input, CompiledValueKind::SceneImage}},
             {{compiled.source_output, CompiledValueKind::Mask}}, {}, compiled.mask_id);
    union_inputs.push_back({PortId{std::string{compiled.mask_id.Value()}},
                            compiled.effective_output, CompiledValueKind::Mask});
  }
  PushPass(plan, GpuPassKind::MaskUnion, grade.Id(), std::move(union_inputs),
           {{stack.union_output, CompiledValueKind::Mask}});
  return stack;
}

}  // namespace

auto LowerGrade(const ColorGradeNodeModel& grade, const GraphValueId& scene_input,
                ExecutionPlan& plan, bool separate_mix) -> CompiledGradeNode {
  CompiledGradeNode compiled;
  compiled.node_id      = grade.Id();
  compiled.scene_input  = scene_input;
  compiled.scene_output = GraphValueId{grade.Id(), PortId{"image"}};
  compiled.mask_stack   = CompileGradeOwnedMaskStack(grade, scene_input, plan);
  if (compiled.mask_stack.has_value()) {
    compiled.mask_output = compiled.mask_stack->union_output;
  }

  // Fixed stage order: Detail, Basic Tone pointwise stage, the Local Laplacian stage, then the
  // Color pointwise stage. Stored document order never selects execution order.
  std::vector<OperatorTypeId> document_types;
  document_types.reserve(grade.AdjustmentCount());
  for (std::size_t index = 0; index < grade.AdjustmentCount(); ++index) {
    document_types.push_back(grade.AdjustmentAt(index).Type());
  }
  const auto                        compile_order = ColorGradeCompileIndexOrder(document_types);

  std::vector<AdjustmentInstanceId> parameters;
  parameters.reserve(grade.AdjustmentCount());
  compiled.adjustments.reserve(grade.AdjustmentCount());
  for (const auto index : compile_order) {
    const auto& type = grade.AdjustmentAt(index).Type();
    RequireAdjustmentOwner(type, AdjustmentParameterOwner::ColorGrade, "GraphCompiler Color Grade");
    const auto algorithm = CompileAdjustmentAlgorithm(type);
    const auto instance  = grade.AdjustmentIdAt(index);
    compiled.adjustments.push_back({instance, type, algorithm});
    AppendGradeStage(compiled, algorithm);
    parameters.push_back(instance);
  }

  std::vector<CompiledPassInput> inputs{
      {PortId{"image"}, compiled.scene_input, CompiledValueKind::SceneImage}};
  if (separate_mix) {
    // Range selection still reads the Grade input. Only the mix consumes its mask.
    compiled.adjusted_output = GraphValueId{grade.Id(), PortId{"runtime.adjusted"}};
    PushPass(plan, GpuPassKind::GradeAdjust, grade.Id(), std::move(inputs),
             {{*compiled.adjusted_output, CompiledValueKind::AdjustedGrade}},
             std::move(parameters));
    return compiled;
  }
  if (compiled.mask_stack.has_value()) {
    inputs.push_back({PortId{"mask"}, compiled.mask_output, CompiledValueKind::Mask});
  }
  PushPass(plan, GpuPassKind::PrimaryColorGrade, grade.Id(), std::move(inputs),
           {{compiled.scene_output, CompiledValueKind::SceneImage}}, std::move(parameters));
  return compiled;
}

}  // namespace altraw::compiler
