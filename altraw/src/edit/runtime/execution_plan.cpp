//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/execution_plan.hpp"

#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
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

/// Follow the reference and the corresponding ordinary scene independently of byte layout.
/// A contribution from a different split cannot be used as a prefix, even at equal extent.
class MixerBindings {
 public:
  /// Check one pass in producer order. All views expire with this validation call.
  void Check(const ExecutionPlan& plan, const GpuPassDesc& pass) {
    using K         = CompiledValueKind;
    using P         = GpuPassKind;
    const auto fail = [&](std::string_view port) {
      throw std::runtime_error("ExecutionPlan: invalid binding at " + DescribePass(pass) +
                               " port=" + std::string{port});
    };
    const auto read = [&](std::size_t index, std::string_view name, K kind) -> const GraphValueId& {
      if (index >= pass.inputs.size() || pass.inputs[index].port.Value() != name ||
          pass.inputs[index].expected_kind != kind)
        fail(name);
      return pass.inputs[index].source;
    };
    const auto shape = [&](std::size_t inputs, std::size_t outputs) {
      if (pass.inputs.size() != inputs || pass.outputs.size() != outputs || pass.in_place_input ||
          !pass.instance.mask_id.Empty() || pass.adjustment ||
          (pass.kind != P::GradeAdjust && !pass.parameters.empty()))
        fail("inputs/outputs");
    };
    const auto output = [&](std::size_t i, std::string_view port, K kind) {
      const auto& out = pass.outputs.at(i);
      if (out.kind != kind || out.value.output_port.Value() != port) fail(port);
    };
    const auto change = [&](std::size_t index, std::string_view name,
                            const GraphValueId& reference) -> const Origin& {
      const auto& value = read(index, name, K::Contribution);
      const auto  it    = origins_.find(value);
      if (it == origins_.end() || it->second.reference != reference) fail(name);
      return it->second;
    };
    const auto define = [&](const GraphValueId& reference, const GraphValueId& scene,
                            const NodeId& split_owner) {
      const auto& out = pass.outputs.back();
      if (out.kind != K::Contribution) fail(out.value.output_port.Value());
      origins_.emplace(out.value, Origin{reference, scene, split_owner, pass.kind});
    };
    const auto prefix = [&](std::size_t index, const GraphValueId& reference,
                            const GraphValueId& scene) -> const NodeId& {
      const auto& prior = change(index, "prior", reference);
      if (prior.scene != scene || prior.kind == P::DirectContribution) fail("prior");
      return prior.split_owner;
    };

    switch (pass.kind) {
      case P::GradeAdjust:
      case P::GradeMix:
      case P::GradeContribution: {
        const auto* grade = plan.FindGrade(pass.owner);
        if (!grade || read(0, "image", K::SceneImage) != grade->scene_input) fail("image");
        if (pass.kind == P::GradeAdjust) {
          shape(1, 1);
          if (grade->adjusted_output != pass.outputs.front().value) fail("runtime.adjusted");
          output(0, "runtime.adjusted", K::AdjustedGrade);
          if (pass.parameters.size() != grade->adjustments.size()) fail("parameters");
          for (std::size_t i = 0; i < pass.parameters.size(); ++i) {
            if (pass.parameters[i] != grade->adjustments[i].instance_id) fail("parameters");
          }
          return;
        }
        const auto& u = read(1, "adjusted", K::AdjustedGrade);
        if (u.producer != pass.owner || u.output_port.Value() != "runtime.adjusted")
          fail("adjusted");
        const auto& reference = read(2, "reference", K::SceneImage);
        const auto& owner     = prefix(3, reference, grade->scene_input);
        if (grade->mask_stack && read(4, "mask", K::Mask) != grade->mask_output) fail("mask");
        const bool mix = pass.kind == P::GradeMix;
        shape(grade->mask_stack ? 5 : 4, mix ? 2 : 1);
        if (mix) output(0, "image", K::SceneImage);
        output(mix ? 1 : 0, "runtime.change." + std::string{owner.Value()}, K::Contribution);
        define(reference, grade->scene_output, owner);
        return;
      }
      case P::EmptyContribution:
      case P::DirectContribution: {
        const auto& reference = read(0, "reference", K::SceneImage);
        shape(1, 1);
        output(0, pass.kind == P::DirectContribution ? "runtime.direct" : "runtime.empty",
               K::Contribution);
        define(reference, reference, pass.owner);
        return;
      }
      case P::RebaseContribution: {
        const auto& reference = read(0, "reference", K::SceneImage);
        const auto& split     = read(1, "split", K::SceneImage);
        const auto& owner     = prefix(2, reference, split);
        const auto& inner     = change(3, "inner", split);
        const auto  it        = reductions_.find(pass.owner);
        if (it == reductions_.end() || !it->second.finished ||
            pass.inputs[3].source != it->second.last)
          fail("inner");
        shape(4, 1);
        output(0, "runtime.change." + std::string{owner.Value()}, K::Contribution);
        define(reference, inner.scene, owner);
        return;
      }
      case P::ParallelMix:
      case P::LayerMix: {
        const auto& reference = read(0, "reference", K::SceneImage);
        shape(3, 1);
        auto&      reduction = reductions_[pass.owner];
        const auto branch    = [&](std::size_t i) -> const NodeId& {
          auto port = pass.inputs[i].port.Value();
          if (!port.starts_with("branch.") || port.size() == 7) fail(port);
          const auto& source = change(i, port, reference);
          if (pass.kind == P::ParallelMix && port <= reduction.previous) fail(port);
          if (!reduction.ports.insert(port).second) fail(port);
          reduction.previous = port;
          return source.split_owner;
        };
        const bool  first = reduction.ports.empty();
        const auto& owner = first ? branch(1) : change(1, "accumulator", reference).split_owner;
        if (first) {
          reduction.kind = pass.kind;
        } else {
          if (reduction.finished || reduction.kind != pass.kind ||
              pass.inputs[1].source != reduction.last)
            fail("accumulator");
        }
        if (branch(2) != owner) fail(pass.inputs[2].port.Value());
        output(0, "runtime.step." + std::string{reduction.previous.substr(7)}, K::Contribution);
        reduction.last = pass.outputs[0].value;
        define(reference, {pass.owner, PortId{"image"}}, owner);
        return;
      }
      case P::MixerScene: {
        const auto& reference = read(0, "reference", K::SceneImage);
        change(1, "accumulator", reference);
        const auto it = reductions_.find(pass.owner);
        if (it == reductions_.end() || it->second.last != pass.inputs[1].source)
          fail("accumulator");
        shape(2, 1);
        output(0, "image", K::SceneImage);
        it->second.finished = true;
        return;
      }
      default:
        for (const auto& input : pass.inputs) {
          if (input.expected_kind == K::AdjustedGrade || input.expected_kind == K::Contribution)
            fail(input.port.Value());
        }
        for (const auto& out : pass.outputs) {
          if (out.kind == K::AdjustedGrade || out.kind == K::Contribution)
            fail(out.value.output_port.Value());
        }
    }
  }

  /// Every reduction must end in a public scene, even if only its change has readers.
  void CheckFinalWrites() const {
    for (const auto& [owner, reduction] : reductions_) {
      if (!reduction.finished)
        throw std::runtime_error("ExecutionPlan: missing MixerScene " + std::string{owner.Value()} +
                                 "/image");
    }
  }

 private:
  struct Origin {
    GraphValueId reference;
    GraphValueId scene;
    NodeId       split_owner;
    GpuPassKind  kind;
  };
  struct Reduction {
    GpuPassKind                kind = GpuPassKind::ParallelMix;
    GraphValueId               last;
    std::set<std::string_view> ports;
    std::string_view           previous;
    bool                       finished = false;
  };
  std::map<GraphValueId, Origin> origins_;
  std::map<NodeId, Reduction>    reductions_;
};

}  // namespace

void ValidateExecutionPlan(const ExecutionPlan& plan) {
  struct Definition {
    const GpuPassDesc* pass;
    CompiledValueKind  kind;
  };
  MixerBindings                      mixers;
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
    mixers.Check(plan, pass);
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

  mixers.CheckFinalWrites();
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
    const auto definition = defined.find(grade.scene_output);
    const bool separate =
        definition != defined.end() && definition->second.pass->kind == GpuPassKind::GradeMix;
    const auto& pass = producer(grade.scene_output,
                                separate ? GpuPassKind::GradeMix : GpuPassKind::PrimaryColorGrade,
                                CompiledValueKind::SceneImage);
    require_read(pass, image, grade.scene_input, CompiledValueKind::SceneImage);
    if (pass.owner != grade.node_id ||
        pass.inputs.size() != (separate ? 4U : 1U) + (grade.mask_stack ? 1U : 0U)) {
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

auto ExecutionPlan::RepairIndexWords() const -> std::size_t {
  if (repair_reads.empty()) return 0;
  const auto tiles   = [](std::uint64_t n) { return (n + kRepairTileSize - 1) / kRepairTileSize; };
  const auto size    = geometry.decoded_extent;
  auto       words   = tiles(size.width) * tiles(size.height);
  constexpr auto max = std::numeric_limits<std::uint32_t>::max() / sizeof(std::uint32_t);
  for (const auto& read : repair_reads) {
    const auto r = read.target;
    const auto count =
        (tiles(r.X1()) - r.x / kRepairTileSize) * (tiles(r.Y1()) - r.y / kRepairTileSize);
    if (words > max || count > (max - words) / 8)
      throw std::overflow_error("Repair tile index exceeds addressable range");
    words += count * 8;
  }
  return words;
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
