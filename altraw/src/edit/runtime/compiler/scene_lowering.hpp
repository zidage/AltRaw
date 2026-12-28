//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <span>
#include <vector>

#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/scene_topology.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/graph_compiler.hpp"

namespace altraw::compiler {

/// Compile and validate the document with the key already computed for this lookup.
auto CompilePlan(const PipelineDocument& document, const StaticPlanKey& key,
                 std::span<const SceneOperation> operations) -> ExecutionPlan;

/// Read the mode from this frame's immutable Layer owner. Reject a missing or converted node.
auto ActiveLayerMode(const PipelineDocument& document, const NodeId& owner) -> LayerMode;

/// Return the image port of a Grade or display operation. Throw if its binding is absent.
auto ImageInput(const GpuPassDesc& pass) -> const GraphValueId&;

/// Append one pass with a unique ordinal within its operation family.
void PushPass(ExecutionPlan& plan, GpuPassKind kind, NodeId owner,
              std::vector<CompiledPassInput> inputs, std::vector<CompiledPassOutput> outputs,
              std::vector<AdjustmentInstanceId> parameters = {}, MaskId mask_id = {});

/// Select the same algorithm for Grade and DRT adjustments of the same type.
auto CompileAdjustmentAlgorithm(const OperatorTypeId& type) -> CompiledAdjustmentAlgorithm;

/// Emit mask and adjustment reads from one resolved ACEScc input. With separate_mix,
/// write only the adjusted value here. MixerLowering supplies the ordinary scene.
auto LowerGrade(const ColorGradeNodeModel& grade, const GraphValueId& scene_input,
                ExecutionPlan& plan, bool separate_mix) -> CompiledGradeNode;

/// Return the validated producer order or throw with the graph owner's diagnostic.
auto SceneOrder(const PipelineDocument& document) -> SceneTraversal;

/// Lower the validated scene once in declared port order. Throws on unsupported operations.
void LowerScene(const PipelineDocument& document, ExecutionPlan& plan, const SceneTraversal& scene,
                std::span<const SceneOperation> operations);

}  // namespace altraw::compiler
