//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/runtime_invalidation.hpp"

#include <algorithm>
#include <cstdint>
#include <set>

#include "compiler/scene_lowering.hpp"
#include "edit/graph/adjustment_ownership.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/develop_node_model.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/operators/models/dirty_field_mask.hpp"
#include "edit/runtime/compiled_mask_stack.hpp"
#include "edit/runtime/content_key.hpp"
#include "edit/runtime/diffusion_filter_plan.hpp"
#include "edit/runtime/film_print_plan.hpp"
#include "edit/runtime/grade_lut.hpp"
#include "edit/runtime/result_content_key.hpp"
#include "edit/runtime/skin_retouch_cache.hpp"

namespace altraw {
namespace {

auto SensorFieldMask() -> DirtyFieldMask {
  return DirtyFieldMask{static_cast<std::uint64_t>(DevelopDirty::Demosaic) |
                        static_cast<std::uint64_t>(DevelopDirty::Highlights) |
                        static_cast<std::uint64_t>(DevelopDirty::Lens) |
                        static_cast<std::uint64_t>(DevelopDirty::Input) |
                        static_cast<std::uint64_t>(DevelopDirty::Denoise)};
}

/**
 * @brief First value that a changed adjustment @p id of @p compiled invalidates.
 *
 * Compiled order is Skin Retouch, Clarity, Sharpen, Basic Tone, Local Laplacian and Color
 * (ColorGradeCompileOrder). A Basic Tone adjustment changes the canonical LLF
 * source, a Shadows or Highlights adjustment the LLF result, and a Color adjustment
 * (Curve through LMT) only the Grade output, so the LLF maps stay valid. An instance
 * missing from the compiled list invalidates the complete detail chain.
 */
auto AdjustmentChangeOrigin(const CompiledGradeNode& compiled, const AdjustmentInstanceId& id)
    -> GraphValueId {
  for (const auto& adjustment : compiled.adjustments) {
    if (adjustment.instance_id != id) {
      continue;
    }
    if (adjustment.type == type_ids::GradeSkinRetouch()) return SkinCache{}.Id(compiled.node_id, 2);
    if (adjustment.type == type_ids::GradeClarity()) return ClarityReferenceId(compiled.node_id);
    if (adjustment.algorithm == CompiledAdjustmentAlgorithm::LocalLaplacian) {
      return LocalToneResultId(compiled.node_id);
    }
    if (ColorGradeCompileGroupOf(adjustment.type) == ColorGradeCompileGroup::Color) {
      return compiled.adjusted_output.value_or(compiled.scene_output);
    }
    return LocalToneSourceId(compiled.node_id);
  }
  return ClarityReferenceId(compiled.node_id);
}

auto IsLocalTonePort(const GraphValueId& id) -> bool {
  const auto port = id.output_port.Value();
  return port == kLocalToneSourcePort || port == kLocalToneResultPort;
}

}  // namespace

void RuntimeInvalidationState::AddEdge(const GraphValueId& from, const GraphValueId& to) {
  if (from == to) {
    return;
  }
  auto& dests = outgoing_[from];
  if (std::find(dests.begin(), dests.end(), to) == dests.end()) {
    dests.push_back(to);
  }
}

auto RuntimeInvalidationState::Ensure(const GraphValueId& id) -> Record& { return records_[id]; }

void RuntimeInvalidationState::BindCompiledPlan(const ExecutionPlan& plan) {
  if (bound_plan_ == plan.static_key && !outgoing_.empty()) return;
  outgoing_.clear();
  bound_plan_       = plan.static_key;
  bindings_changed_ = true;
  sensor_output_    = plan.sensor_linear_output;
  display_output_   = plan.display_output;

  for (const auto& pass : plan.passes) {
    for (const auto& input : pass.inputs) {
      for (const auto& output : pass.outputs) AddEdge(input.source, output.value);
    }
    // The encoder owns these intermediate results. Each reads the same input as its pass.
    if (pass.kind == GpuPassKind::PrimaryColorGrade || pass.kind == GpuPassKind::GradeAdjust) {
      const auto source = LocalToneSourceId(pass.owner);
      const auto result = LocalToneResultId(pass.owner);
      const auto clarity = ClarityReferenceId(pass.owner);
      const auto input   = compiler::ImageInput(pass);
      for (const bool grid : {false, true}) {
        const SkinCache cache{.grid = grid};
        const auto      adjusted = cache.Id(pass.owner, 2);
        for (unsigned i : {0U, 1U}) {
          const auto scale = cache.Id(pass.owner, i);
          AddEdge(input, scale);
          AddEdge(scale, adjusted);
        }
        AddEdge(adjusted, clarity);
      }
      AddEdge(clarity, source);
      AddEdge(source, result);
      AddEdge(result, pass.outputs.at(0).value);
    } else if (pass.kind == GpuPassKind::DiffusionFilter) {
      const auto scatter = DiffusionScatterId(pass.owner);
      AddEdge(compiler::ImageInput(pass), scatter);
      AddEdge(scatter, pass.outputs.at(0).value);
    } else if (pass.kind == GpuPassKind::Drt) {
      AddEdge(compiler::ImageInput(pass), ClarityReferenceId(pass.owner));
      AddEdge(ClarityReferenceId(pass.owner), plan.display_output);
      for (const auto& result :
           {FilmHalationResultId(pass.owner), FilmFlareResultId(pass.owner),
            FilmLoupeFlareResultId(pass.owner), FilmScanPrescanResultId(pass.owner)}) {
        AddEdge(compiler::ImageInput(pass), result);
        AddEdge(result, plan.display_output);
      }
    }
  }
}

void RuntimeInvalidationState::InvalidateFrom(const GraphValueId& id) {
  if (RequiredRevision(id) == change_version_) return;
  std::vector<GraphValueId> stack{id};
  while (!stack.empty()) {
    const auto current = stack.back();
    stack.pop_back();
    auto& record = Ensure(current);
    if (record.required == change_version_) {
      continue;
    }
    record.required = change_version_;
    const auto it   = outgoing_.find(current);
    if (it == outgoing_.end()) {
      continue;
    }
    for (const auto& dest : it->second) {
      stack.push_back(dest);
    }
  }
}

void RuntimeInvalidationState::CollectDevelopChanges(const ExecutionPlan& plan,
                                                     const PipelineDocument& document,
                                                     std::vector<GraphValueId>& origins) {
  const auto* develop = document.Develop();
  if (develop == nullptr) {
    return;
  }
  const auto repairs = HashRepairs(document.Repairs()).hash;
  if (std::exchange(last_repairs_, repairs) != repairs) origins.push_back(plan.geometry_output);
  const auto sensor_revision = develop->Params().FieldsRevision(SensorFieldMask());
  const auto white_balance_revision =
      develop->Params().FieldsRevision(DirtyFieldMask{DevelopDirty::WhiteBalance});
  if (sensor_revision != last_sensor_revision_) {
    origins.push_back(plan.sensor_linear_output);
    last_sensor_revision_ = sensor_revision;
  }
  if (white_balance_revision != last_white_balance_revision_) {
    origins.push_back(plan.develop_output);
    last_white_balance_revision_ = white_balance_revision;
  }
}

void RuntimeInvalidationState::CollectGradeChanges(const ExecutionPlan&       plan,
                                                   const PipelineDocument&    document,
                                                   const LutResourceResolver& lut_resources,
                                                   std::vector<GraphValueId>& origins) {
  std::set<NodeId> changed_mix;
  for (const auto& compiled : plan.grade_nodes) {
    const auto* grade =
        dynamic_cast<const ColorGradeNodeModel*>(document.Graph().FindNode(compiled.node_id));
    if (grade == nullptr) {
      continue;
    }
    if (ObserveRevision(last_mix_revision_, compiled.node_id, grade->MixRevision())) {
      origins.push_back(compiled.scene_output);
      if (compiled.adjusted_output) changed_mix.insert(compiled.node_id);
    }
    // The LMT is a Color adjustment after the Local Laplacian stage, so a changed LUT
    // resource invalidates the Grade output and keeps the LLF maps.
    const auto lut_identity = GradeLutResourceIdentity(*grade, lut_resources);
    if (ObserveRevision(last_lut_identity_, compiled.node_id, lut_identity)) {
      origins.push_back(compiled.adjusted_output.value_or(compiled.scene_output));
    }
    for (std::size_t index = 0; index < grade->AdjustmentCount(); ++index) {
      const AdjustmentKey key{compiled.node_id, grade->AdjustmentIdAt(index)};
      if (!ObserveRevision(last_adjustment_revision_, key, grade->AdjustmentAt(index).Revision())) {
        continue;
      }
      const auto origin = AdjustmentChangeOrigin(compiled, key.instance);
      origins.push_back(origin);
      if (origin.output_port.Value() == kSkinViewPorts[2])
        origins.push_back(SkinCache{.grid = true}.Id(compiled.node_id, 2));
    }
    if (!compiled.mask_stack.has_value()) {
      continue;
    }
    auto& expression = last_expression_revision_[compiled.node_id];
    if (expression != grade->ExpressionRevision()) {
      origins.push_back(compiled.mask_output);
      expression = grade->ExpressionRevision();
    }
    for (const auto& source : compiled.mask_stack->sources) {
      MaskKey key{compiled.node_id, source.mask_id};
      const auto revision = grade->MaskContentRevision(source.mask_id);
      auto& last          = last_mask_revision_[key];
      if (revision != last) {
        origins.push_back(source.effective_output);
        last = revision;
      }
    }
  }
  // Mix affects every reference of a Grade, but never its pre-Mix adjustment.
  // The first reduction feeds every later step, including nested consumers.
  for (const auto& pass : plan.passes) {
    if ((pass.kind == GpuPassKind::GradeMix || pass.kind == GpuPassKind::GradeContribution) &&
        changed_mix.contains(pass.owner))
      origins.push_back(pass.outputs.back().value);
    if (pass.kind != GpuPassKind::LayerMix || pass.inputs.at(1).port.Value() == "accumulator")
      continue;
    const auto mode           = compiler::ActiveLayerMode(document, pass.owner);
    const auto [it, inserted] = last_layer_mode_.try_emplace(pass.owner, mode);
    if (inserted || std::exchange(it->second, mode) != mode)
      origins.push_back(pass.outputs.front().value);
  }
}

void RuntimeInvalidationState::CollectDrtChanges(const ExecutionPlan&       plan,
                                                 const PipelineDocument&    document,
                                                 std::vector<GraphValueId>& origins) {
  const auto* drt = document.Drt();
  if (drt == nullptr) {
    return;
  }
  bool       changed  = false;
  const auto revision = drt->Params().Revision();
  if (revision != last_drt_revision_) {
    changed            = true;
    last_drt_revision_ = revision;
    origins.push_back(ClarityReferenceId(drt->Id()));
  }
  const auto diffusion_revision =
      drt->Params().FieldsRevision(DirtyFieldMask{DrtDirty::Diffusion});
  if (diffusion_revision != last_diffusion_revision_) {
    origins.push_back(DiffusionScatterId(plan.drt.node_id));
    last_diffusion_revision_ = diffusion_revision;
  }
  // The Halation result is the blurred exposure. The flare result is the blurred transmittance of
  // the amounts after Halation, and the loupe flare result of a reversal film is the blurred
  // display light of these amounts. Each strength scales its result later, at the mix and in the
  // display stage, so a change of the flare slider changes no result. The prescan of Negative Scan
  // is the scan density of the amounts after Halation, so it reads the scanner and no rendering
  // setting.
  const auto film_exposure_revision =
      drt->Params().FieldsRevision(DirtyFieldMask{DrtDirty::FilmExposure});
  if (film_exposure_revision != last_film_exposure_revision_) {
    origins.push_back(FilmHalationResultId(plan.drt.node_id));
    origins.push_back(FilmFlareResultId(plan.drt.node_id));
    origins.push_back(FilmLoupeFlareResultId(plan.drt.node_id));
    origins.push_back(FilmScanPrescanResultId(plan.drt.node_id));
    last_film_exposure_revision_ = film_exposure_revision;
  }
  const auto film_halation_revision =
      drt->Params().FieldsRevision(DirtyFieldMask{DrtDirty::FilmHalation});
  if (film_halation_revision != last_film_halation_revision_) {
    origins.push_back(FilmFlareResultId(plan.drt.node_id));
    origins.push_back(FilmLoupeFlareResultId(plan.drt.node_id));
    origins.push_back(FilmScanPrescanResultId(plan.drt.node_id));
    last_film_halation_revision_ = film_halation_revision;
  }
  const auto film_scanner_revision =
      drt->Params().FieldsRevision(DirtyFieldMask{DrtDirty::FilmScanner});
  if (film_scanner_revision != last_film_scanner_revision_) {
    origins.push_back(FilmScanPrescanResultId(plan.drt.node_id));
    last_film_scanner_revision_ = film_scanner_revision;
  }
  for (std::size_t index = 0; index < drt->AdjustmentCount(); ++index) {
    const AdjustmentKey key{drt->Id(), drt->AdjustmentIdAt(index)};
    if (ObserveRevision(last_adjustment_revision_, key, drt->AdjustmentAt(index).Revision())) {
      changed = true;
      if (drt->AdjustmentAt(index).Type() == type_ids::Clarity())
        origins.push_back(ClarityReferenceId(drt->Id()));
    }
  }
  if (changed) {
    origins.push_back(plan.display_output);
  }
}

void RuntimeInvalidationState::CollectStructureChanges(const ExecutionPlan& plan,
                                                       std::vector<GraphValueId>& origins) {
  if (!bindings_changed_) return;
  std::map<GraphValueId, std::uint64_t> current;
  for (const auto& pass : plan.passes) {
    ContentHash binding;
    binding.MixU32(static_cast<std::uint32_t>(pass.kind));
    for (const auto& input : pass.inputs) {
      // Include the declared order even if the producers and the set of ports stayed the same.
      binding.MixText(input.port.Value())
          .MixText(input.source.producer.Value())
          .MixText(input.source.output_port.Value());
    }
    for (const auto& parameter : pass.parameters) binding.MixText(parameter.Value());
    const auto changed = [&](const GraphValueId& id, std::uint64_t key) {
      current.emplace(id, key);
      const auto old = last_bindings_.find(id);
      if (old != last_bindings_.end() && old->second == key) return false;
      origins.push_back(id);
      return true;
    };
    for (const auto& output : pass.outputs) {
      if (changed(output.value, binding.Key().hash) && pass.kind == GpuPassKind::DiffusionFilter) {
        origins.push_back(DiffusionScatterId(pass.owner));
      }
    }
    if (pass.kind == GpuPassKind::PrimaryColorGrade || pass.kind == GpuPassKind::GradeAdjust) {
      // A mask enters only the final Mix. Its membership cannot change the LLF input.
      const auto& scene = compiler::ImageInput(pass);
      const auto  key   = ContentHash{}
                           .MixText(scene.producer.Value())
                           .MixText(scene.output_port.Value())
                           .Key()
                           .hash;
      for (const bool grid : {false, true})
        for (unsigned i : {0U, 1U}) changed(SkinCache{.grid = grid}.Id(pass.owner, i), key);
    }
  }
  // Only a changed topology can remove a parameter slot. Ordinary frames update stamps in place.
  const auto absent = [&](const auto& entry) { return !plan.FindGrade(entry.first); };
  std::erase_if(last_layer_mode_, [&](const auto& entry) {
    return std::ranges::none_of(plan.passes, [&](const auto& pass) {
      return pass.kind == GpuPassKind::LayerMix && pass.owner == entry.first;
    });
  });
  std::erase_if(last_mix_revision_, absent);
  std::erase_if(last_lut_identity_, absent);
  std::erase_if(last_expression_revision_, absent);
  std::erase_if(last_mask_revision_, [&](const auto& entry) {
    return !current.contains(MaskSourceValue(entry.first.grade, entry.first.mask));
  });
  std::erase_if(last_adjustment_revision_, [&](const auto& entry) {
    const auto& key   = entry.first;
    const auto* grade = plan.FindGrade(key.owner);
    if (!grade && key.owner != plan.drt.node_id) return true;
    const auto& list = grade ? grade->adjustments : plan.drt.post_adjustments;
    return std::ranges::none_of(list,
                                [&](const auto& item) { return item.instance_id == key.instance; });
  });
  last_bindings_    = std::move(current);
  bindings_changed_ = false;
}

void RuntimeInvalidationState::CollectAndPropagate(const ExecutionPlan&       plan,
                                                   const PipelineDocument&    document,
                                                   const PreparedRawInput&    input,
                                                   const LutResourceResolver& lut_resources) {
  BindCompiledPlan(plan);
  CaptureFrameRepresentations(plan, input);

  std::vector<GraphValueId> origins;
  CollectStructureChanges(plan, origins);
  CollectDevelopChanges(plan, document, origins);
  CollectGradeChanges(plan, document, lut_resources, origins);
  CollectDrtChanges(plan, document, origins);

  if (origins.empty()) {
    return;
  }
  // A thumbnail can outlive its workspace. Use the existing process-wide allocator so a
  // different workspace cannot issue the same revision for a different mask.
  change_version_ = NextParameterRevision();
  for (const auto& origin : origins) {
    InvalidateFrom(origin);
  }
}

void RuntimeInvalidationState::CaptureFrameRepresentations(const ExecutionPlan& plan,
                                                           const PreparedRawInput& input) {
  sensor_identity_    = HashSensorSourceIdentity(input).hash;
  canonical_identity_ = HashCanonicalReferenceIdentity(plan, input).hash;
  frame_identity_     = HashFrameImageIdentity(plan, input, document_epoch_).hash;
  display_identity_   = frame_identity_;
  post_identity_      = canonical_identity_;
  if (const auto& profile = plan.output_color_override) {
    post_identity_ = ContentHash{}
                         .MixU64(canonical_identity_)
                         .MixU32(static_cast<std::uint32_t>(profile->encoding_space))
                         .MixU32(static_cast<std::uint32_t>(profile->encoding_eotf))
                         .MixF32(profile->peak_luminance)
                         .Key()
                         .hash;
    display_identity_ = ContentHash{}
                            .MixU64(frame_identity_)
                            .MixU32(static_cast<std::uint32_t>(profile->encoding_space))
                            .MixU32(static_cast<std::uint32_t>(profile->encoding_eotf))
                            .MixF32(profile->peak_luminance)
                            .Key()
                            .hash;
  }
}

void RuntimeInvalidationState::AdvanceDocumentEpoch() {
  ++document_epoch_;
  change_version_ = NextParameterRevision();
  for (auto& [id, record] : records_) {
    (void)id;
    record.required = change_version_;
  }
  ClearLastSeenRevisions();
}

void RuntimeInvalidationState::ClearLastSeenRevisions() {
  last_repairs_ = 0;
  last_expression_revision_.clear();
  last_mask_revision_.clear();
  last_adjustment_revision_.clear();
  last_mix_revision_.clear();
  last_layer_mode_.clear();
  last_lut_identity_.clear();
  last_sensor_revision_        = kNoParameterRevision;
  last_white_balance_revision_ = kNoParameterRevision;
  last_drt_revision_           = kNoParameterRevision;
  last_diffusion_revision_     = kNoParameterRevision;
  last_film_exposure_revision_ = kNoParameterRevision;
  last_film_halation_revision_ = kNoParameterRevision;
  last_film_scanner_revision_  = kNoParameterRevision;
}

void RuntimeInvalidationState::Clear() {
  outgoing_.clear();
  records_.clear();
  ClearLastSeenRevisions();
  last_bindings_.clear();
  bindings_changed_   = false;
  display_identity_   = 0;
  bound_plan_         = {};
  document_epoch_     = 1;
  change_version_     = 0;
  sensor_identity_    = 0;
  frame_identity_     = 0;
  canonical_identity_ = 0;
  post_identity_      = 0;
}

auto RuntimeInvalidationState::RequiredRevision(const GraphValueId& id) const -> RuntimeRevision {
  const auto it = records_.find(id);
  return it == records_.end() ? 0 : it->second.required;
}

auto RuntimeInvalidationState::CompletedRevision(const GraphValueId& id) const -> RuntimeRevision {
  const auto it = records_.find(id);
  return it == records_.end() ? 0 : it->second.completed;
}

auto RuntimeInvalidationState::PublishedRepresentation(const GraphValueId& id) const
    -> ResultRepresentation {
  const auto it = records_.find(id);
  return it == records_.end() ? ResultRepresentation{} : it->second.published;
}

auto RuntimeInvalidationState::IsSatisfied(const GraphValueId& id,
                                           const ResultRepresentation& needed) const -> bool {
  const auto it = records_.find(id);
  if (it == records_.end()) {
    return false;
  }
  const auto& record = it->second;
  return record.completed != 0 && record.completed == record.required &&
         RepresentationSatisfies(record.published, needed);
}

auto RuntimeInvalidationState::HasCurrentRevision(const GraphValueId& id,
                                                  RuntimeRevision published_revision) const
    -> bool {
  return published_revision != 0 && RequiredRevision(id) == published_revision;
}

auto RuntimeInvalidationState::MakeImageRepresentation(const GraphValueId& id, ImageExtent extent,
                                                       TextureFormat format,
                                                       std::uint32_t source_detail) const
    -> ResultRepresentation {
  ResultRepresentation repr;
  repr.document_epoch = document_epoch_;
  repr.extent         = extent;
  repr.format         = format;
  repr.source_detail  = source_detail;
  if (id == sensor_output_) {
    repr.identity = sensor_identity_;
  } else if (id == display_output_) {
    repr.identity = display_identity_;
  } else if (id.output_port.Value() == kClarityPort) {
    repr.identity = id.producer == display_output_.producer ? post_identity_ : canonical_identity_;
  } else if (id.output_port.Value().starts_with("skin.grid.") || IsLocalTonePort(id) ||
             IsDiffusionScatterPort(id) || IsFilmPrintResultPort(id)) {
    repr.identity = canonical_identity_;
  } else {
    repr.identity = frame_identity_;
  }
  return repr;
}

void RuntimeInvalidationState::MarkCompleted(const GraphValueId& id,
                                             const ResultRepresentation& representation) {
  auto& record     = Ensure(id);
  record.completed = record.required;
  record.published = representation;
}

auto RuntimeInvalidationState::Downstream(const GraphValueId& id) const
    -> std::vector<GraphValueId> {
  const auto it = outgoing_.find(id);
  return it == outgoing_.end() ? std::vector<GraphValueId>{} : it->second;
}

}  // namespace altraw
