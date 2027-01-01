//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <bit>
#include <cstddef>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "edit/runtime/pass_kind.hpp"
#include "work_planning.hpp"

namespace altraw::compiler {
namespace {

/// Use the padded grid except for the sensor image before resampling.
auto Layout(const ExecutionPlan& plan, const CompiledPassOutput& output, bool leased)
    -> WorkResource {
  WorkResource resource;
  resource.extent = plan.geometry.render_extent;
  // DRT/Post chooses the destination of its first write inside the encoder. Only the
  // final display result crosses the pass boundary.
  if (output.kind == CompiledValueKind::DevelopIntermediate ||
      output.value == plan.drt.scene_output) {
    resource.storage = WorkStorage::EncoderPrivate;
    return resource;
  }
  if (output.kind == CompiledValueKind::Mask) resource.format = WorkFormat::R8;
  if (output.value == plan.sensor_linear_output)
    resource.extent = plan.source.develop_output_extent;
  if (leased || output.kind == CompiledValueKind::Mask ||
      output.kind == CompiledValueKind::SourceRgb || output.value == plan.develop_output ||
      output.kind == CompiledValueKind::DisplayImage)
    resource.storage = WorkStorage::Image;
  if (leased) resource.access = WorkAccess::ReadOnly;
  return resource;
}

/// Include tail padding once. Encoder-private planes belong to the scratch estimate.
auto Capacity(const WorkResource& resource) -> std::size_t {
  if (resource.storage == WorkStorage::EncoderPrivate) return 0;
  const auto alignment = resource.alignment;
  if (resource.extent.Empty() || !std::has_single_bit(alignment))
    throw std::runtime_error("Invalid work extent or alignment");
  const auto pixels = static_cast<std::uint64_t>(resource.extent.width) * resource.extent.height;
  const auto stride = resource.format == WorkFormat::R8 ? 1U : 16U;
  if (pixels > std::numeric_limits<std::size_t>::max() / stride)
    throw std::overflow_error("Work image size overflow");
  return AddBytes(static_cast<std::size_t>(pixels) * stride, alignment - 1) & ~(alignment - 1);
}

auto Name(const GraphValueId& id) -> std::string {
  return std::string{id.producer.Value()} + "." + std::string{id.output_port.Value()};
}

/// Bind each name to one materialized owner. Compress alias chains without recursion.
class Definitions {
 public:
  Definitions(const ExecutionPlan& plan, const FrameReads& reads, const WorkResources& resources,
              BoundWork& bound)
      : bound_(bound) {
    for (const auto& pass : plan.passes) {
      for (const auto& output : pass.outputs) {
        if (!names_.try_emplace(output.value, &output, &pass).second)
          throw std::runtime_error("Duplicate work definition " + Name(output.value));
      }
    }
    const auto define = [&](const GraphValueId& id, std::optional<std::size_t> writer) {
      auto& entry = Lookup(id);
      if (entry.owner || reads.aliases.contains(id))
        throw std::runtime_error("Conflicting work write " + Name(id));
      const auto  layout   = Layout(plan, *entry.output, !writer);
      const auto  it       = resources.find(id);
      const auto& resource = it == resources.end() ? layout : it->second;
      if (IsMixerPass(entry.pass->kind) &&
          (resource.storage != layout.storage ||
           (!writer && entry.output->kind != CompiledValueKind::SceneImage)))
        throw std::runtime_error("Invalid Mixer storage " + Name(id));
      if (resource.extent != layout.extent || resource.format != layout.format ||
          (resource.storage == WorkStorage::EncoderPrivate) !=
              (layout.storage == WorkStorage::EncoderPrivate) ||
          (writer && resource.access == WorkAccess::ReadOnly) ||
          (!writer && resource.storage == WorkStorage::EncoderPrivate))
        throw std::runtime_error("Incompatible work binding " + Name(id));
      const auto index = bound.work.values.size();
      entry.owner      = index;
      auto& value      = bound.work.values.emplace_back(id, resource, entry.output->kind,
                                                        Capacity(resource), !writer);
      bound.uses.push_back({writer, {}});
      if (writer) {
        bound.work.steps[*writer].writes.push_back(index);
      } else {
        value.resource.access  = WorkAccess::ReadOnly;
        bound.work.lease_bytes = AddBytes(bound.work.lease_bytes, value.bytes);
      }
    };
    for (const auto& id : reads.held) define(id, {});
    std::vector<bool> observed(plan.passes.size());
    for (auto index : reads.observation_only) {
      const auto kind = plan.passes.at(index).kind;
      if (kind != GpuPassKind::PrimaryColorGrade && kind != GpuPassKind::GradeAdjust)
        throw std::runtime_error("Invalid observation pass");
      observed[index] = true;
    }
    std::vector<bool> selected(plan.passes.size());
    bound.work.steps.reserve(reads.required_passes.size());
    for (auto index : reads.required_passes) {
      const auto& pass = plan.passes.at(index);
      if (IsMixerPass(pass.kind) && pass.in_place_input)
        throw std::runtime_error("Unsafe Mixer overwrite on " + std::string{pass.owner.Value()});
      if (selected[index] || pass.outputs.empty())
        throw std::runtime_error("Invalid required pass " + std::string{pass.owner.Value()});
      selected[index] = true;
      const auto step = bound.work.steps.size();
      bound.work.steps.push_back({index});
      if (observed[index] &&
          std::ranges::find(reads.observation_writes, index) == reads.observation_writes.end())
        continue;
      for (const auto& output : pass.outputs) {
        if (reads.cached_relation && pass.kind == GpuPassKind::MaskUnion &&
            std::ranges::find(reads.held, output.value) != reads.held.end())
          continue;
        if (!reads.aliases.contains(output.value)) define(output.value, step);
      }
    }
    for (const auto& [id, source] : reads.aliases) {
      if (id == plan.geometry_output && !plan.repair_reads.empty())
        throw std::runtime_error("Repaired Geometry cannot alias the sensor image");
      auto& alias = Lookup(id);
      auto& input = Lookup(source);
      // Only an inactive adjustment can use an ordinary scene for U. Its mix still
      // writes coverage, even for an identity Grade with no color change.
      const bool adjustment = alias.pass->kind == GpuPassKind::GradeAdjust &&
                              alias.output->kind == CompiledValueKind::AdjustedGrade &&
                              input.output->kind == CompiledValueKind::SceneImage;
      if ((!adjustment &&
           (IsMixerPass(alias.pass->kind) || alias.output->kind != input.output->kind)) ||
          std::ranges::find(alias.pass->inputs, source, &CompiledPassInput::source) ==
              alias.pass->inputs.end())
        throw std::runtime_error("Incompatible alias " + Name(id));
      alias.source = &input;
    }
    for (const auto& [id, source] : reads.aliases) Resolve(id);
    BindRoots(plan, reads);
    for (std::size_t i = 0; i < bound.work.steps.size(); ++i)
      BindInputs(plan, reads, i, observed[bound.work.steps[i].pass]);
  }

 private:
  struct Entry {
    const CompiledPassOutput*  output;
    const GpuPassDesc*         pass;
    std::optional<std::size_t> owner;
    Entry*                     source = nullptr;
  };

  /// Curve and HLS measurements finish inside the Grade. Its ordinary input edge already
  /// accounts for that read. Other sinks can consume their values after the scheduled passes.
  void BindRoots(const ExecutionPlan& plan, const FrameReads& reads) {
    auto& work = bound_.work;
    work.root_values.reserve(reads.roots.size());
    for (const auto& root : reads.roots) {
      const auto owner = Resolve(root.source);
      if (work.values[owner].resource.storage == WorkStorage::EncoderPrivate)
        throw std::runtime_error("Cannot retain private output " + Name(root.source));
      work.root_values.push_back(owner);
      if (root.kind != FrameReadKind::CurveInput && root.kind != FrameReadKind::HlsInput) {
        work.values[owner].retained = true;
        continue;
      }
      const bool scheduled = std::ranges::any_of(work.steps, [&](const WorkStep& step) {
        const auto& pass = plan.passes[step.pass];
        return (pass.kind == GpuPassKind::PrimaryColorGrade ||
                pass.kind == GpuPassKind::GradeAdjust) &&
               pass.owner == root.owner && std::ranges::any_of(pass.inputs, [&](const auto& input) {
                 return input.port.Value() == "image" && input.source == root.source;
               });
      });
      if (!scheduled)
        throw std::runtime_error("Missing observation on " + std::string{root.owner.Value()});
    }
  }

  auto Lookup(const GraphValueId& id) -> Entry& {
    auto it = names_.find(id);
    if (it == names_.end()) throw std::runtime_error("Missing work value " + Name(id));
    return it->second;
  }

  auto Resolve(const GraphValueId& id) -> std::size_t {
    auto*       first   = &Lookup(id);
    auto*       current = first;
    std::size_t hops    = 0;
    while (!current->owner) {
      if (!current->source) throw std::runtime_error("Unbound work read " + Name(id));
      if (++hops > names_.size()) throw std::runtime_error("Cyclic work alias " + Name(id));
      current = current->source;
    }
    for (; first != current; first = first->source) first->owner = current->owner;
    return *current->owner;
  }

  /// Only a single declared port may overwrite its input. A second read can require old pixels.
  void BindInputs(const ExecutionPlan& plan, const FrameReads& reads, std::size_t index,
                  bool observation) {
    auto&       step = bound_.work.steps[index];
    const auto& pass = plan.passes[step.pass];
    step.reads.reserve(pass.inputs.size());
    for (std::size_t i = 0; i < pass.inputs.size(); ++i) {
      const auto& input = pass.inputs[i];
      if (observation && input.expected_kind == CompiledValueKind::Mask) continue;
      if (pass.kind == GpuPassKind::MaskUnion &&
          std::ranges::find(reads.disabled_masks, input.source) != reads.disabled_masks.end())
        continue;
      const bool decode = reads.decode_in_drt && pass.kind == GpuPassKind::Drt &&
                          input.source == plan.drt.scene_linear;
      const auto& source = decode ? plan.drt.scene_input : input.source;
      const auto  owner  = Resolve(source);
      const auto& entry  = Lookup(source);
      if (entry.output->kind != (decode ? CompiledValueKind::SceneImage : input.expected_kind) ||
          input.source == plan.drt.scene_output)
        throw std::runtime_error("Work input type mismatch " + Name(input.source));
      step.reads.push_back({i, owner});
      bound_.uses[owner].readers.push_back(index);
      if (input.port == pass.in_place_input) step.replaceable = owner;
    }
    if (!pass.in_place_input || observation) return;
    if (!step.replaceable || step.writes.size() != 1)
      throw std::runtime_error("Invalid in-place port on " + std::string{pass.owner.Value()});
    const auto& input  = bound_.work.values[*step.replaceable];
    const auto& output = bound_.work.values[step.writes.front()];
    if (input.leased || input.retained || input.resource != output.resource ||
        input.resource.storage == WorkStorage::EncoderPrivate ||
        std::ranges::count(step.reads, *step.replaceable, &WorkRead::value) != 1)
      step.replaceable.reset();
  }

  BoundWork&                    bound_;
  std::map<GraphValueId, Entry> names_;
};
}  // namespace

auto BindWork(const ExecutionPlan& plan, const FrameReads& reads, const WorkResources& resources)
    -> BoundWork {
  BoundWork   bound;
  Definitions definitions(plan, reads, resources, bound);
  return bound;
}

auto AnalyzeUses(const ExecutionPlan& plan, BoundWork&& bound, std::span<const std::size_t> order)
    -> FrameWork {
  auto& work = bound.work;
  if (order.size() != work.steps.size()) throw std::runtime_error("Incomplete work order");
  const auto               end = order.size();
  std::vector<std::size_t> positions(plan.passes.size(), end);
  for (std::size_t i = 0; i < end; ++i) positions[work.steps[i].pass] = i;
  std::vector<WorkStep> ordered;
  ordered.reserve(end);
  for (auto pass : order) {
    auto& index = positions.at(pass);
    if (index == end) throw std::runtime_error("Unexpected or repeated scheduled pass");
    ordered.push_back(std::move(work.steps[index]));
    index = end;
  }
  work.steps = std::move(ordered);
  for (auto& value : work.values) {
    if (!value.leased) value.first = end;
    if (value.retained || value.leased) value.last = end;
    if (value.retained && !value.leased)
      work.retained_bytes = AddBytes(work.retained_bytes, value.bytes);
  }
  for (std::size_t i = 0; i < end; ++i) {
    auto& step = work.steps[i];
    for (auto read : step.reads) {
      auto& value = work.values[read.value];
      if (!value.leased && value.first >= i)
        throw std::runtime_error("Read before definition " + Name(value.id));
      value.last = std::max(value.last, i);
    }
    for (auto write : step.writes) {
      auto& value = work.values[write];
      value.first = i;
      value.last  = std::max(value.last, i);
    }
  }
  return std::move(work);
}
}  // namespace altraw::compiler
