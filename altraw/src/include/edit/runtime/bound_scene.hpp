//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "edit/graph/adjustment_ownership.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/runtime/frame_scene_binding.hpp"
#include "edit/runtime/frame_work.hpp"
#include "edit/runtime/grade_schedule.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/mask_coverage_probe.hpp"
#include "edit/runtime/parameter_arena.hpp"

namespace altraw {

/// One recording's parameter decisions and physical bindings. The plan and workspace outlive
/// this object. No GPU work image is acquired until an encoder uses its assigned slot.
/// For an export, pass the address of the required parameter size. This binds host slots
/// only. The caller must reserve that size on the device after placement, before encoding.
class BoundScene {
 public:
  template <class Backend>
  BoundScene(ParameterArena<Backend>& arena, const ExecutionPlan& plan,
             const PipelineDocument& document, const CurveInputHistogramRecord* histogram,
             const PipelinePointSampleRecord* sample, const MaskCoverageProbe* probe,
             bool retain_masks, bool decode_in_drt,
             const std::function<bool(const CompiledPassOutput&)>& bind,
             std::size_t*             deferred_parameter_bytes = nullptr,
             const SpatialReferences* references               = nullptr) {
    std::size_t bytes = 0;
    for (const auto& grade : plan.grade_nodes) {
      for (const auto& adjustment : grade.adjustments) {
        const auto behavior = TryResolveAdjustmentBehavior(adjustment.type);
        const auto size = (behavior ? GradeRuntimeParamBytes(*behavior) : kGradeRuntimeParamBytes) +
                          ParameterArena<Backend>::kSlotAlignment;
        if (bytes > std::numeric_limits<std::uint32_t>::max() - size)
          throw std::overflow_error("Grade parameters exceed 32-bit offsets");
        bytes += size;
      }
    }
    // Bind only Grades that survived cache lookup. Reserve once before the first binding.
    const auto bind_grade = [&](const NodeId& id, bool needs_output) {
      if (grades_.empty()) arena.ReserveHost(bytes);
      const auto* grade = plan.FindGrade(id);
      const auto* model = dynamic_cast<const ColorGradeNodeModel*>(document.Graph().FindNode(id));
      if (!model || !grade) throw std::runtime_error("Missing compiled Grade");
      if (grade->adjusted_output && !std::isfinite(model->Mix()))
        throw std::runtime_error("Invalid Grade Mix on " + std::string{id.Value()});
      auto& schedule =
          grades_
              .emplace(id, BindAndScheduleGrade(arena, *model, *grade, plan.geometry, "BoundScene"))
              .first->second;
      if (grade->adjusted_output) schedule.skip_final_mix = true;
      if (!needs_output && !schedule.alias_to_input) {
        // The sampling kernels apply Basic Tone and Curve themselves unless Local Laplacian
        // supplies the adjusted image. Stop at the last stage they actually read.
        while (!schedule.ops.empty() &&
               schedule.ops.back().kind == CompiledGradeStageKind::Pointwise)
          schedule.ops.pop_back();
        schedule.skip_final_mix  = true;
        schedule.alias_to_input  = schedule.ops.empty();
        schedule.gpu_write_count = schedule.ops.size();
      }
      return schedule.alias_to_input;
    };

    CurveInputHistogramRequest curve;
    PipelinePointSampleRequest point;
    if (histogram) curve.grade_id = histogram->grade_id;
    if (sample) {
      point.grade_id = sample->grade_id;
      point.stage    = sample->stage;
    }
    retain_masks |= std::ranges::any_of(plan.frame_reads.roots, [](const FrameRead& root) {
      return root.kind == FrameReadKind::Thumbnail;
    });
    const auto reads =
        GraphCompiler::BindFrameReads(plan, document,
                                      {histogram ? &curve : nullptr, sample ? &point : nullptr,
                                       probe, retain_masks, bind_grade, decode_in_drt, references},
                                      bind);
    cached_relation_ = reads.cached_relation;
    work_ = ScheduleFrameWork(plan, reads);
    for (const auto& slot : work_.work_slots) {
      if (slot.storage == WorkStorage::Buffer) {
        if (slot.format != WorkFormat::Rgba32f || slot.extent != plan.geometry.render_extent)
          throw std::runtime_error("Invalid scene buffer format or extent");
        slots_.push_back(SceneWorkMember{count_++});
      } else {
        slots_.emplace_back();
      }
    }
    for (std::size_t i = 0; i < reads.roots.size(); ++i) {
      const auto kind = reads.roots[i].kind;
      if (kind == FrameReadKind::GradeInput) sample_ = work_.root_values[i];
      if (kind == FrameReadKind::MaskCandidate && reads.roots[i].source != plan.geometry_output)
        candidate_ = work_.root_values[i];
    }
    if (deferred_parameter_bytes)
      *deferred_parameter_bytes = grades_.empty() ? 0 : bytes;
    else if (!grades_.empty())
      arena.Reserve(bytes);
  }

  /// Only outputs with a persistent image representation can replace scheduled work.
  static auto CanBind(const ExecutionPlan& plan, const CompiledPassOutput& output,
                      bool geometry_with_color) -> bool {
    const auto& id = output.value;
    return output.kind == CompiledValueKind::Mask || id == plan.sensor_linear_output ||
           id == plan.develop_output || id == plan.display_output ||
           (id == plan.geometry_output && !geometry_with_color);
  }

  /// The final union is already bound. Record only the selected operands.
  auto CachedRelation() const -> bool { return cached_relation_; }
  auto Work() const -> const FrameWork& { return work_; }
  auto SlotCount() const -> std::size_t { return count_; }
  /// True when a requested Grade only forwards its input.
  auto Aliased(const NodeId& id) const -> bool {
    const auto it = grades_.find(id);
    return it != grades_.end() && it->second.alias_to_input;
  }
  auto Grade(const NodeId& id) const -> const GradeSchedule& { return grades_.at(id); }
  auto Writes(const GraphValueId& id) const -> bool {
    return std::ranges::any_of(work_.values,
                               [&](const WorkValue& v) { return !v.leased && v.id == id; });
  }
  auto Runs(const ExecutionPlan& plan, GpuPassKind kind) const -> bool {
    return std::ranges::any_of(
        work_.steps, [&](const WorkStep& step) { return plan.passes[step.pass].kind == kind; });
  }

  /// Resolve a materialized intermediate of the requested type. Never expose coverage as alpha.
  auto Intermediate(std::size_t index, CompiledValueKind kind) const -> SceneWorkMember {
    const auto& value = work_.values.at(index);
    if ((kind != CompiledValueKind::AdjustedGrade && kind != CompiledValueKind::Contribution) ||
        value.kind != kind || !value.slot || value.resource.storage != WorkStorage::Buffer)
      throw std::runtime_error("Invalid Mixer intermediate binding");
    return slots_.at(*value.slot);
  }

  /// Read U from its own buffer, or from the Grade input for an inactive adjustment.
  auto AdjustedInput(const GpuPassDesc& pass, const WorkStep& step) const -> FrameSceneBinding {
    for (const auto read : step.reads) {
      if (pass.inputs.at(read.input).expected_kind != CompiledValueKind::AdjustedGrade) continue;
      if (Aliased(pass.owner)) return Scene(read.value);
      return FrameSceneBinding::WorkImage(
          Intermediate(read.value, CompiledValueKind::AdjustedGrade));
    }
    throw std::runtime_error("Missing adjusted Grade input");
  }

  /// Map only ordinary RGBA32F images. Textures stay with the graph image cache.
  auto Scene(std::size_t index) const -> FrameSceneBinding {
    const auto& value = work_.values.at(index);
    if (value.kind == CompiledValueKind::Contribution ||
        value.kind == CompiledValueKind::AdjustedGrade)
      throw std::runtime_error("Mixer intermediate used as a scene");
    if (value.resource.storage == WorkStorage::Image &&
        value.resource.format == WorkFormat::Rgba32f)
      return FrameSceneBinding::CachedImage(value.id);
    if (!value.slot || value.resource.storage != WorkStorage::Buffer)
      throw std::runtime_error("Missing scene buffer binding");
    return FrameSceneBinding::WorkImage(slots_.at(*value.slot));
  }

  auto Input(const GpuPassDesc& pass, const WorkStep& step, std::string_view port = "image") const
      -> FrameSceneBinding {
    for (auto read : step.reads)
      if (pass.inputs.at(read.input).port.Value() == port) return Scene(read.value);
    throw std::runtime_error("Missing input " + std::string{port} + " on " +
                             std::string{pass.owner.Value()});
  }

  /// A Grade that runs only for an aliased observation has no write.
  auto Destination(const WorkStep& step, const FrameSceneBinding& input) const
      -> FrameSceneBinding {
    if (step.writes.empty()) return input;
    const auto index = step.writes.at(0);
    const auto dest =
        work_.values.at(index).kind == CompiledValueKind::AdjustedGrade
            ? FrameSceneBinding::WorkImage(Intermediate(index, CompiledValueKind::AdjustedGrade))
            : Scene(index);
    if (!dest.IsWorkImage() || dest == input) throw std::runtime_error("Invalid scene destination");
    return dest;
  }

  /// A display pass can precede an independent observation. Protect every overlapping slot.
  auto DisplayInputs(std::size_t position) const -> std::vector<bool> {
    std::vector<bool> busy(count_ + 1);
    for (const auto& v : work_.values)
      if (v.resource.storage == WorkStorage::Buffer && v.first <= position && position <= v.last)
        busy.at(static_cast<std::size_t>(slots_.at(v.slot.value()))) = true;
    return busy;
  }

  /// Resolve the physical member for a scheduled work buffer, including contributions.
  auto Member(std::size_t value) const -> SceneWorkMember {
    return slots_.at(work_.values.at(value).slot.value());
  }

  auto Sample() const -> std::optional<std::size_t> { return sample_; }
  auto Candidate() const -> std::optional<std::size_t> { return candidate_; }

 private:
  bool                            cached_relation_ = false;
  FrameWork                       work_;
  std::map<NodeId, GradeSchedule> grades_;
  std::vector<SceneWorkMember>    slots_;
  std::size_t                     count_ = 0;
  std::optional<std::size_t>      sample_;
  std::optional<std::size_t>      candidate_;
};

}  // namespace altraw
