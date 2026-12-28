//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/execution_plan.hpp"

#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace altraw {
namespace {

auto DescribeValue(const GraphValueId& id) -> std::string {
  return std::string{id.producer.Value()} + "." + std::string{id.output_port.Value()};
}

auto DescribePass(const GpuPassDesc& pass) -> std::string {
  return std::string{GpuPassKindName(pass.kind)} + " owner=" + std::string{pass.owner.Value()} +
         " ordinal=" + std::to_string(pass.instance.ordinal);
}

}  // namespace

void ValidateExecutionPlan(const ExecutionPlan& plan) {
  struct Definition {
    const GpuPassDesc* pass;
    CompiledValueKind  kind;
  };
  std::set<PassInstanceId> seen_instances;
  std::map<GraphValueId, Definition> defined;
  for (const auto& pass : plan.passes) {
    if (pass.kind != pass.instance.kind) {
      throw std::runtime_error("ExecutionPlan: pass kind does not match instance kind for " +
                               DescribePass(pass));
    }
    if (pass.owner != pass.instance.owner) {
      throw std::runtime_error("ExecutionPlan: pass owner does not match instance owner for " +
                               DescribePass(pass));
    }
    if (!seen_instances.insert(pass.instance).second) {
      throw std::runtime_error("ExecutionPlan: duplicate pass instance for " + DescribePass(pass));
    }

    std::set<PortId> ports;
    for (const auto& input : pass.inputs) {
      const auto fail = [&](const char* reason) {
        throw std::runtime_error("ExecutionPlan: " + std::string{reason} + " for " +
                                 DescribeValue(input.source) + " at " + DescribePass(pass) +
                                 " port=" + std::string{input.port.Value()});
      };
      if (input.port.Empty() || !ports.insert(input.port).second) fail("invalid input port");
      const auto found = defined.find(input.source);
      if (found == defined.end()) fail("missing producer");
      if (found->second.kind != input.expected_kind) fail("invalid input type");
      if (pass.kind == GpuPassKind::SceneJoin &&
          input.expected_kind != CompiledValueKind::SceneImage) {
        fail("join requires ACEScc AP1");
      }
    }
    if (pass.kind == GpuPassKind::SceneJoin &&
        (pass.inputs.size() < 2 || pass.outputs.size() != 1 ||
         pass.outputs.front().kind != CompiledValueKind::SceneImage)) {
      throw std::runtime_error("ExecutionPlan: invalid scene join for " + DescribePass(pass));
    }
    if (pass.outputs.empty())
      throw std::runtime_error("ExecutionPlan: no output for " + DescribePass(pass));
    for (const auto& output : pass.outputs) {
      if (output.value.producer != pass.owner || output.value.output_port.Empty() ||
          !defined.emplace(output.value, Definition{&pass, output.kind}).second) {
        throw std::runtime_error("ExecutionPlan: invalid or duplicate definition of " +
                                 DescribeValue(output.value) + " in " + DescribePass(pass));
      }
    }
  }

  const auto producer = [&](const GraphValueId& value, GpuPassKind kind,
                            CompiledValueKind type) -> const GpuPassDesc& {
    const auto it = defined.find(value);
    if (it != defined.end() && it->second.pass->kind == kind && it->second.kind == type) {
      return *it->second.pass;
    }
    throw std::runtime_error("ExecutionPlan: invalid producer of " + DescribeValue(value));
  };
  const auto require_read = [](const GpuPassDesc& pass, const PortId& port,
                               const GraphValueId& value, CompiledValueKind type) {
    for (const auto& input : pass.inputs) {
      if (input.port == port && input.source == value && input.expected_kind == type) return;
    }
    throw std::runtime_error("ExecutionPlan: expected " + DescribeValue(value) + " at " +
                             DescribePass(pass) + " port=" + std::string{port.Value()});
  };
  const PortId image{"image"};
  const auto&  diffusion =
      producer(plan.drt.scene_linear, GpuPassKind::DiffusionFilter, CompiledValueKind::LinearAp1);
  require_read(diffusion, image, plan.SceneInputForDrt(), CompiledValueKind::SceneImage);
  const auto& drt =
      producer(plan.display_output, GpuPassKind::Drt, CompiledValueKind::DisplayImage);
  require_read(drt, image, plan.drt.scene_linear, CompiledValueKind::LinearAp1);
  if (drt.inputs.size() != 1 || diffusion.inputs.size() != 1 ||
      plan.display_output != plan.drt.display_output || drt.owner != plan.drt.node_id ||
      diffusion.owner != plan.drt.node_id) {
    throw std::runtime_error("ExecutionPlan: invalid display binding " +
                             DescribeValue(plan.display_output));
  }
  for (const auto& grade : plan.grade_nodes) {
    const auto& pass =
        producer(grade.scene_output, GpuPassKind::PrimaryColorGrade, CompiledValueKind::SceneImage);
    require_read(pass, image, grade.scene_input, CompiledValueKind::SceneImage);
    if (pass.owner != grade.node_id || pass.inputs.size() != (grade.mask_stack ? 2U : 1U)) {
      throw std::runtime_error("ExecutionPlan: invalid Grade bindings for " +
                               DescribeValue(grade.scene_output));
    }
    if (!grade.mask_stack.has_value()) {
      continue;
    }
    const auto& stack = *grade.mask_stack;
    if (stack.owner_node_id != grade.node_id) {
      throw std::runtime_error("ExecutionPlan: Mask stack owner does not match Color Grade " +
                               std::string{grade.node_id.Value()});
    }
    if (stack.sources.empty()) {
      throw std::runtime_error("ExecutionPlan: compiled Mask stack has no sources for " +
                               std::string{grade.node_id.Value()});
    }
    if (stack.union_output != grade.mask_output) {
      throw std::runtime_error(
          "ExecutionPlan: Mask Union output does not match Grade mask output for " +
          DescribeValue(grade.mask_output));
    }
    require_read(pass, PortId{"mask"}, grade.mask_output, CompiledValueKind::Mask);
    const auto& combine =
        producer(stack.union_output, GpuPassKind::MaskUnion, CompiledValueKind::Mask);
    if (combine.owner != grade.node_id || combine.inputs.size() != stack.sources.size()) {
      throw std::runtime_error("ExecutionPlan: wrong Mask inputs for " +
                               DescribeValue(stack.union_output));
    }
    for (std::size_t index = 0; index < stack.sources.size(); ++index) {
      const auto& source = stack.sources[index];
      if (source.owner_node_id != grade.node_id) {
        throw std::runtime_error("ExecutionPlan: Mask source owner is not the Color Grade for " +
                                 DescribeValue(grade.mask_output));
      }
      if (source.mask_id.Empty()) {
        throw std::runtime_error("ExecutionPlan: compiled Mask source has an empty MaskId for " +
                                 DescribeValue(grade.mask_output));
      }
      if (index > 0 && !(stack.sources[index - 1].mask_id < source.mask_id)) {
        throw std::runtime_error("ExecutionPlan: Mask sources are not sorted by MaskId for " +
                                 DescribeValue(grade.mask_output));
      }
      if (source.range_input != grade.scene_input) {
        throw std::runtime_error(
            "ExecutionPlan: Mask range input is not the owning Grade scene input for " +
            DescribeValue(grade.mask_output));
      }
      const auto& evaluate =
          producer(source.effective_output, GpuPassKind::MaskEvaluate, CompiledValueKind::Mask);
      if (evaluate.inputs.size() != 2 || evaluate.owner != grade.node_id ||
          evaluate.instance.mask_id != source.mask_id ||
          source.source_output != source.effective_output) {
        throw std::runtime_error("ExecutionPlan: wrong Mask producer for " +
                                 DescribeValue(source.effective_output));
      }
      require_read(evaluate, image, plan.geometry_output, CompiledValueKind::SourceRgb);
      require_read(evaluate, PortId{"range"}, grade.scene_input, CompiledValueKind::SceneImage);
      require_read(combine, PortId{std::string{source.mask_id.Value()}}, source.effective_output,
                   CompiledValueKind::Mask);
    }
  }
}

auto CollectParameterSlotKeys(const ExecutionPlan& plan) -> std::vector<ParameterSlotKey> {
  std::vector<ParameterSlotKey> keys;
  for (const auto& grade : plan.grade_nodes) {
    for (const auto& adjustment : grade.adjustments) {
      keys.push_back(ParameterSlotKey{grade.node_id, adjustment.instance_id});
    }
  }
  for (const auto& adjustment : plan.drt.post_adjustments) {
    keys.push_back(ParameterSlotKey{plan.drt.node_id, adjustment.instance_id});
  }
  return keys;
}

RemainingValueConsumers::RemainingValueConsumers(const ExecutionPlan& plan) {
  for (const auto& pass : plan.passes) {
    for (const auto& input : pass.inputs) {
      ++remaining_[input.source];
    }
  }
}

void RemainingValueConsumers::Consume(const GraphValueId& id) {
  const auto it = remaining_.find(id);
  if (it == remaining_.end() || it->second == 0) {
    throw std::runtime_error("RemainingValueConsumers: no remaining consumer for " +
                             std::string{id.producer.Value()} + "." +
                             std::string{id.output_port.Value()});
  }
  --it->second;
}

auto RemainingValueConsumers::Remaining(const GraphValueId& id) const -> std::uint32_t {
  const auto it = remaining_.find(id);
  return it == remaining_.end() ? 0 : it->second;
}

auto RemainingValueConsumers::Exhausted(const GraphValueId& id) const -> bool {
  const auto it = remaining_.find(id);
  return it != remaining_.end() && it->second == 0;
}

}  // namespace altraw
