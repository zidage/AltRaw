//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/result_content_key.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "compiler/scene_lowering.hpp"
#include "edit/graph/adjustment_ownership.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/develop_node_model.hpp"
#include "edit/graph/drt_node_model.hpp"
#ifdef ALCEDO_ENABLE_BRUSH_MASK
#include "edit/mask/brush_raster_encoding.hpp"
#endif
#include "edit/mask/mask_model.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/runtime/compiled_mask_stack.hpp"
#include "edit/runtime/diffusion_filter_plan.hpp"
#include "edit/runtime/film_print_plan.hpp"
#include "edit/runtime/local_tone_cache_ids.hpp"

namespace altraw {
namespace {

auto MixExtent(ContentHash& hash, Extent2D extent) -> void {
  hash.MixU32(extent.width);
  hash.MixU32(extent.height);
}

auto MixRect(ContentHash& hash, RectI rect) -> void {
  hash.MixI32(rect.x);
  hash.MixI32(rect.y);
  hash.MixI32(rect.width);
  hash.MixI32(rect.height);
}

auto MixMatrix(ContentHash& hash, const Matrix3x3& matrix) -> void {
  for (float value : matrix.m) {
    hash.MixF32(value);
  }
}

auto MixPreparedSource(ContentHash& hash, const PreparedSourceKey& key) -> void {
  hash.MixU64(key.encoded_content_hash);
  hash.MixU64(key.encoded_byte_count);
  hash.MixU32(static_cast<std::uint32_t>(key.input_kind));
  hash.MixU64(key.cfa_hash);
  hash.MixU64(key.dng_warp_hash);
  hash.MixU32(key.downsample_passes);
  MixRect(hash, key.sensor_active_area);
  hash.MixI32(key.orientation_flip);
  hash.MixU32(key.preparation_version);
  // Only an AI Denoise input has a model hash, so the keys of every other input stay as before.
  if (key.denoise_hash != 0) {
    hash.MixU64(key.denoise_hash);
  }
}

auto MixLinearization(ContentHash& hash, const RawLinearizationParams& linearization) -> void {
  for (float value : linearization.black_level) {
    hash.MixF32(value);
  }
  for (float value : linearization.white_level) {
    hash.MixF32(value);
  }
  for (float value : linearization.cam_mul) {
    hash.MixF32(value);
  }
  hash.MixI32(linearization.apply_as_shot_wb);
  hash.MixI32(linearization.black_tile_width);
  hash.MixI32(linearization.black_tile_height);
  for (float value : linearization.pattern_black) {
    hash.MixF32(value);
  }
}

auto MixSensorDevelopParams(ContentHash& hash, const DevelopPayload& params) -> void {
  hash.MixText(params.demosaic_method);
  hash.MixBool(params.highlights_reconstruct);
  hash.MixBool(params.lens_enabled);
  hash.MixBool(params.apply_vignetting);
  hash.MixBool(params.apply_distortion);
  hash.MixBool(params.apply_tca);
  hash.MixBool(params.apply_crop);
  hash.MixBool(params.auto_scale);
  hash.MixBool(params.use_user_scale);
  hash.MixF32(params.user_scale);
  hash.MixBool(params.projection_enabled);
  hash.MixText(params.target_projection);
  hash.MixText(params.lens_profile_db_path);
  hash.MixText(params.lens_maker);
  hash.MixText(params.lens_model);
  if (params.input) hash.MixText(params.input->profile_override_);
  // The switch only: the render uses the installed model, whose version is in the prepared source
  // (D10). Nothing is mixed while it is off, so the keys of those documents stay as before.
  if (params.ai_denoise.has_value()) {
    hash.MixText("ai_denoise");
  }
}

auto MixCameraColorParams(ContentHash& hash, const DevelopPayload& params) -> void {
  hash.MixBool(params.use_camera_wb);
  hash.MixF32(params.user_wb);
  hash.MixText(params.wb_mode);
  hash.MixF32(params.custom_cct);
  hash.MixF32(params.custom_tint);
  hash.MixF32(params.as_shot_cct);
  hash.MixF32(params.as_shot_tint);
  const auto& profile = params.camera_profile;
  hash.MixU64(profile.dng_profile.Fingerprint().value_or(0));
  hash.MixBool(profile.color_matrices_valid);
  hash.MixBool(profile.forward_matrices_valid);
  hash.MixBool(profile.as_shot_neutral_valid);
  hash.MixBool(profile.calibration_illuminants_valid);
  for (double value : profile.color_matrix_1) {
    hash.MixF64(value);
  }
  for (double value : profile.color_matrix_2) {
    hash.MixF64(value);
  }
  for (double value : profile.forward_matrix_1) {
    hash.MixF64(value);
  }
  for (double value : profile.forward_matrix_2) {
    hash.MixF64(value);
  }
  for (double value : profile.as_shot_neutral) {
    hash.MixF64(value);
  }
  for (float value : profile.cam_mul) {
    hash.MixF32(value);
  }
  hash.MixF64(profile.color_matrix_1_cct);
  hash.MixF64(profile.color_matrix_2_cct);
  // The fingerprint covers the complete DCP content. Without a reference nothing is mixed, so the
  // keys of a document without a DCP selection stay as before.
  if (params.camera_profile_file.has_value()) {
    hash.MixText("camera_profile_file");
    hash.MixU64(params.camera_profile_file->fingerprint);
    // The merged tables of a DNG source also hold its calibration, which the DNG fingerprint
    // does not cover.
    if (const auto& tables = params.camera_profile_file->source_tables; tables) {
      hash.MixText("source_tables");
      hash.MixU64(tables->fingerprint);
    }
  }
}

auto MixDrtPost(ContentHash& hash, const DrtNodeModel& drt) -> void {
  hash.MixU64(drt.AdjustmentCount());
  for (std::size_t index = 0; index < drt.AdjustmentCount(); ++index) {
    hash.MixText(drt.AdjustmentIdAt(index).Value());
    hash.MixText(drt.AdjustmentAt(index).Type().Text());
    hash.MixText(drt.AdjustmentAt(index).ToJson().dump());
  }
}

auto FilmUvTableKey(const FilmPrintParams& film) -> ContentKey {
  ContentHash hash;
  hash.MixText("film_print.uv_table");
  hash.MixText(film.negative);
  hash.MixText(film.scene_light);
  hash.MixU32(kFilmPrintImplementationVersion);
  return hash.Key();
}

auto FilmPrintTableKey(const FilmPrintParams& film) -> ContentKey {
  ContentHash hash;
  hash.MixText("film_print.print_table");
  hash.MixText(film.negative);
  hash.MixText(film.print_material);
  hash.MixText(film.scene_light);
  hash.MixU32(kFilmPrintImplementationVersion);
  return hash.Key();
}

auto MixNormalizedRect(ContentHash& hash, NormalizedRect rect) -> void {
  hash.MixF32(rect.x);
  hash.MixF32(rect.y);
  hash.MixF32(rect.w);
  hash.MixF32(rect.h);
}

auto MixMaskSourceModel(ContentHash& hash, const MaskModel& model,
                        const NodeId& owner_id) -> void {
  hash.MixText(owner_id.Value());
  hash.MixText(model.id.Value());
  hash.MixBool(model.enabled);
  hash.MixF32(model.opacity);
  hash.MixBool(model.invert);
  hash.MixU32(static_cast<std::uint32_t>(GetMaskSourceKind(model.source)));
  hash.MixU32(static_cast<std::uint32_t>(model.range_mode));
  hash.MixBool(model.color_range.has_value());
  if (model.color_range.has_value()) {
    hash.MixF32(model.color_range->hue_start);
    hash.MixF32(model.color_range->hue_end);
    hash.MixF32(model.color_range->softness);
    hash.MixF32(model.color_range->min_chroma);
  }
  hash.MixBool(model.luminance_range.has_value());
  if (model.luminance_range.has_value()) {
    hash.MixF32(model.luminance_range->low);
    hash.MixF32(model.luminance_range->high);
    hash.MixF32(model.luminance_range->softness);
  }
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  if (const auto* brush = std::get_if<BrushMaskSource>(&model.source)) {
    // A saved state or a scoped draft already identifies its input. Never visit stroke bodies.
    hash.MixU32(kBrushRasterAlgorithmVersion);
    hash.MixText(brush->state_key);
    hash.MixF32(brush->feather_radius);
    hash.MixF32(brush->placement_translation.x);
    hash.MixF32(brush->placement_translation.y);
    return;
  }
#endif
  if (const auto* radial = std::get_if<RadialMaskSource>(&model.source)) {
    hash.MixF32(radial->center_x);
    hash.MixF32(radial->center_y);
    hash.MixF32(radial->major_radius);
    hash.MixF32(radial->minor_radius);
    hash.MixF32(radial->rotation);
    hash.MixF32(radial->inner_feather);
    hash.MixF32(radial->outer_feather);
    return;
  }
  if (const auto* gradient = std::get_if<LinearGradientMaskSource>(&model.source)) {
    hash.MixF32(gradient->origin_x);
    hash.MixF32(gradient->origin_y);
    hash.MixF32(gradient->normal_x);
    hash.MixF32(gradient->normal_y);
    hash.MixF32(gradient->transition_distance);
    hash.MixF32(gradient->start_value);
    hash.MixF32(gradient->end_value);
    return;
  }
  if (const auto* ai = std::get_if<AiSegmentationMaskSource>(&model.source)) {
    // The stored coverage and the edge change set the pixels; the recipe, the model set, and the
    // fingerprint only describe how the coverage was made.
    hash.MixText(ai->asset_key.Value());
    hash.MixU32(ai->descriptor.extent.width);
    hash.MixU32(ai->descriptor.extent.height);
    MixNormalizedRect(hash, ai->descriptor.reference_bounds);
    hash.MixF32(ai->edge.feather_px);
    hash.MixI32(ai->edge.expand_px);
    return;
  }
  throw std::runtime_error("MixMaskSourceModel: Mask source kind " +
                           std::string{MaskSourceKindText(GetMaskSourceKind(model.source))} +
                           " has no content key");
}

/// Preserve the original hash stream for implicit Add.
void MixMaskExpression(ContentHash& hash, const MaskExpression& expression) {
  if (expression.empty()) return;
  hash.MixText("mask.expression");
  hash.MixU64(expression.size());
  for (const auto& term : expression) {
    hash.MixU32(static_cast<std::uint32_t>(term.op));
    hash.MixText(term.mask.Value());
    hash.MixU32(term.enabled ? 1U : 0U);
  }
}

}  // namespace

auto AllDisabledMaskUnionKey() -> ContentKey {
  ContentHash hash;
  hash.MixText("mask.union.all_disabled");
  hash.MixU32(kMaskImplementationVersion);
  return hash.Key();
}

auto HashPreparedSourceKey(const PreparedSourceKey& key) -> ContentKey {
  ContentHash hash;
  MixPreparedSource(hash, key);
  return hash.Key();
}

auto HashLinearizationParams(const RawLinearizationParams& linearization) -> ContentKey {
  ContentHash hash;
  MixLinearization(hash, linearization);
  return hash.Key();
}

auto HashSensorSourceIdentity(const PreparedRawInput& input) -> ContentKey {
  ContentHash hash;
  MixPreparedSource(hash, input.source_key);
  MixLinearization(hash, input.linearization);
  hash.MixU32(static_cast<std::uint32_t>(input.input_kind));
  hash.MixU32(kSensorDevelopImplementationVersion);
  return hash.Key();
}

auto HashRepairs(std::span<const RepairOperation> operations) -> ContentKey {
  ContentHash hash;
  bool        active = false;
  for (const auto& op : operations) {
    if (!op.Enabled()) continue;
    active = true;
    hash.MixText(op.Id())
        .MixU32(static_cast<std::uint32_t>(op.Mode()))
        .MixF32(op.Radius())
        .MixF32(op.Source().x)
        .MixF32(op.Source().y)
        .MixU64(op.Target().size());
    for (auto p : op.Target()) hash.MixF32(p.x).MixF32(p.y);
  }
  return active ? hash.Key() : ContentKey{};
}

auto HashRepairInput(const ExecutionPlan& plan, const PreparedRawInput& input,
                     const PipelineDocument& document) -> ContentKey {
  ContentHash hash;
  hash.MixKey(HashSensorSourceIdentity(input));
  document.Develop()->Params().Read(
      [&](const DevelopPayload& p) { MixSensorDevelopParams(hash, p); });
  MixExtent(hash, plan.geometry.decoded_extent);
  MixMatrix(hash, plan.geometry.decoded_to_reference);
  return hash.Key();
}

auto HashCanonicalReferenceIdentity(const ExecutionPlan& plan, const PreparedRawInput& input)
    -> ContentKey {
  ContentHash hash;
  hash.MixKey(HashSensorSourceIdentity(input));
  MixExtent(hash, plan.geometry.full_reference_extent);
  MixExtent(hash, plan.geometry.edit_extent);
  MixExtent(hash, plan.geometry.decoded_extent);
  MixMatrix(hash, plan.geometry.decoded_to_reference);
  MixMatrix(hash, plan.geometry.reference_to_edit);
  MixExtent(hash, plan.source.host_extent);
  MixExtent(hash, plan.source.develop_output_extent);
  MixExtent(hash, plan.source.full_reference_extent);
  hash.MixU32(static_cast<std::uint32_t>(plan.source.kind));
  hash.MixU32(plan.source.downsample_passes);
  MixRect(hash, plan.source.sensor_active_area);
  hash.MixU32(kLlfReferenceImplementationVersion);
  hash.MixU32(kGeometryImplementationVersion);
  return hash.Key();
}

auto HashFrameImageIdentity(const ExecutionPlan& plan, const PreparedRawInput& input,
                            RuntimeRevision document_epoch) -> ContentKey {
  ContentHash hash;
  hash.MixKey(HashSensorSourceIdentity(input));
  hash.MixKey(HashResolvedRenderGeometry(plan.geometry));
  hash.MixU64(document_epoch);
  hash.MixU32(plan.static_key.backend_capability_version);
  hash.MixU32(kCameraColorImplementationVersion);
  hash.MixU32(kPrimaryGradeImplementationVersion);
  hash.MixU32(kDrtImplementationVersion);
  hash.MixU32(kMaskImplementationVersion);
  return hash.Key();
}

auto HashBoundInputs(std::span<const CompiledPassInput>        inputs,
                     const std::map<GraphValueId, ContentKey>& produced) -> ContentKey {
  ContentHash hash;
  hash.MixU64(inputs.size());
  const auto mix = [&](const CompiledPassInput& input) {
    hash.MixText(input.port.Value());
    const auto it = produced.find(input.source);
    if (it == produced.end()) {
      throw std::runtime_error("HashBoundInputs: missing producer key for " +
                               std::string{input.source.producer.Value()} + "." +
                               std::string{input.source.output_port.Value()});
    }
    hash.MixKey(it->second);
  };
  const auto by_port = [](const auto& a, const auto& b) { return a.port < b.port; };
  if (std::is_sorted(inputs.begin(), inputs.end(), by_port)) {
    for (const auto& input : inputs) mix(input);
  } else {
    std::vector<const CompiledPassInput*> ordered;
    ordered.reserve(inputs.size());
    for (const auto& input : inputs) ordered.push_back(&input);
    std::sort(ordered.begin(), ordered.end(), [&](auto a, auto b) { return by_port(*a, *b); });
    for (const auto* input : ordered) mix(*input);
  }
  return hash.Key();
}

auto HashResolvedRenderGeometry(const ResolvedRenderGeometry& geometry) -> ContentKey {
  ContentHash hash;
  MixExtent(hash, geometry.decoded_extent);
  MixExtent(hash, geometry.full_reference_extent);
  MixExtent(hash, geometry.edit_extent);
  MixExtent(hash, geometry.render_extent);
  MixMatrix(hash, geometry.decoded_to_reference);
  MixMatrix(hash, geometry.reference_to_edit);
  MixMatrix(hash, geometry.edit_to_render);
  MixMatrix(hash, geometry.reference_to_render);
  MixMatrix(hash, geometry.render_to_reference);
  MixMatrix(hash, geometry.render_to_decoded);
  MixRect(hash, geometry.required_decoded_region);
  MixRect(hash, geometry.required_reference_region);
  hash.MixU32(static_cast<std::uint32_t>(geometry.filter));
  hash.MixU32(geometry.gpu_data.decoded_width);
  hash.MixU32(geometry.gpu_data.decoded_height);
  hash.MixU32(geometry.gpu_data.render_width);
  hash.MixU32(geometry.gpu_data.render_height);
  hash.MixU32(geometry.gpu_data.filter);
  for (float value : geometry.gpu_data.render_to_decoded) {
    hash.MixF32(value);
  }
  for (float value : geometry.gpu_data.border_rgba) {
    hash.MixF32(value);
  }
  hash.MixU32(kGeometryImplementationVersion);
  return hash.Key();
}

namespace {

/// Hash each adjustment once, at its compiled position. The two LLF reads precede the mask and Mix.
void GradeKeys(const GpuPassDesc& pass, const ColorGradeNodeModel& grade,
               FrameResultContentKeys& keys) {
  const auto  scene = keys.values.at(compiler::ImageInput(pass));
  ContentHash detail, tone, color;
  detail.MixKey(scene).MixText(grade.Id().Value()).MixU32(kLlfReferenceImplementationVersion);
  for (const auto& id : pass.parameters) {
    const auto* model = grade.FindAdjustment(id);
    if (!model) throw std::runtime_error("Missing Grade adjustment " + std::string{id.Value()});
    const auto group = ColorGradeCompileGroupOf(model->Type());
    auto&      hash  = group == ColorGradeCompileGroup::Color       ? color
                       : group == ColorGradeCompileGroup::LocalTone ? tone
                                                                    : detail;
    hash.MixText(id.Value()).MixText(model->Type().Text()).MixText(model->ToJson().dump());
    if (model->Type() == type_ids::GradeClarity())
      keys.values[ClarityReferenceId(pass.owner)] = detail.Key();
  }
  keys.values[LocalToneSourceId(pass.owner)] = detail.Key();
  const auto result                          = tone.MixKey(detail.Key()).Key();
  keys.values[LocalToneResultId(pass.owner)] = result;
  if (pass.kind == GpuPassKind::GradeAdjust) {
    keys.values[pass.outputs.front().value] = color.MixText("grade.adjusted")
                                                  .MixKey(result)
                                                  .MixU32(kPrimaryGradeImplementationVersion)
                                                  .Key();
    return;
  }
  keys.values[pass.outputs.at(0).value] =
      grade.Mix() == 0.0f ? scene
                          : color.MixKey(result)
                                .MixKey(HashBoundInputs(pass.inputs, keys.values))
                                .MixF32(grade.Mix())
                                .MixU32(kPrimaryGradeImplementationVersion)
                                .Key();
}

/// Lowering orders Parallel inputs by stable port ID and Layer inputs by saved position.
/// Keep that order even for two otherwise identical inputs. Include the original split
/// identity because a hidden split can forward the same image as its predecessor.
void MixerKeys(const GpuPassDesc& pass, const PipelineDocument& document,
               FrameResultContentKeys& keys) {
  ContentHash hash;
  hash.MixText(GpuPassKindName(pass.kind)).MixText(pass.owner.Value());
  if (pass.kind == GpuPassKind::LayerMix)
    hash.MixU32(static_cast<std::uint32_t>(compiler::ActiveLayerMode(document, pass.owner)));
  const bool grade_mix =
      pass.kind == GpuPassKind::GradeMix || pass.kind == GpuPassKind::GradeContribution;
  if (grade_mix) {
    const auto* grade =
        dynamic_cast<const ColorGradeNodeModel*>(document.Graph().FindNode(pass.owner));
    if (!grade) throw std::runtime_error("Missing Mixer Grade " + std::string{pass.owner.Value()});
    hash.MixF32(grade->Mix());
  }
  for (const auto& input : pass.inputs) {
    hash.MixText(input.port.Value())
        .MixText(input.source.producer.Value())
        .MixText(input.source.output_port.Value())
        .MixKey(keys.values.at(input.source));
  }
  for (const auto& output : pass.outputs)
    keys.values[output.value] =
        ContentHash{}.MixKey(hash.Key()).MixText(output.value.output_port.Value()).Key();
}

/// MaskEvaluate binds the geometry and its own Grade input. Union inputs are compiled by MaskId.
void MaskKeys(const GpuPassDesc& pass, const ColorGradeNodeModel& grade,
              FrameResultContentKeys& keys) {
  ContentHash hash;
  hash.MixU32(kMaskImplementationVersion);
  const auto& output = pass.outputs.at(0).value;
  if (pass.kind == GpuPassKind::MaskEvaluate) {
    const auto* mask = grade.FindMask(pass.instance.mask_id);
    if (!mask)
      throw std::runtime_error("Missing Mask " + std::string{pass.instance.mask_id.Value()});
    hash.MixKey(HashBoundInputs(pass.inputs, keys.values));
    MixMaskSourceModel(hash, *mask, pass.owner);
    keys.values[output] = hash.Key();
    return;
  }
  if (pass.inputs.size() != grade.MaskCount())
    throw std::runtime_error("Mask stack membership changed");
  MixMaskExpression(hash, grade.Expression());
  bool enabled = false;
  for (const auto& input : pass.inputs) {
    const auto* mask = grade.FindMask(MaskId{std::string{input.port.Value()}});
    if (!mask) throw std::runtime_error("Missing mask union input");
    if (!mask->enabled) continue;
    enabled = true;
    hash.MixText(input.port.Value()).MixKey(keys.values.at(input.source));
  }
  keys.values[output] =
      !enabled && grade.Expression().empty() ? AllDisabledMaskUnionKey() : hash.Key();
}

/// Canonical film reads share the diffused input. Flare strength and scan rendering are downstream.
void FilmKeys(const DrtNodeModel& drt, ContentKey linear, FrameResultContentKeys& keys) {
  drt.Params().Read([&](const DrtPayload& params) {
    const auto& film      = params.film_print;
    keys.film_uv_table    = FilmUvTableKey(film);
    keys.film_print_table = FilmPrintTableKey(film);
    ContentHash exposure;
    exposure.MixKey(linear)
        .MixKey(keys.film_uv_table)
        .MixKey(keys.film_print_table)
        .MixU32(static_cast<std::uint32_t>(params.film_format))
        .MixF32(film.light_spread);
    keys.values[FilmHalationResultId(drt.Id())] = exposure.Key();
    exposure.MixF32(film.halation);
    keys.values[FilmFlareResultId(drt.Id())] =
        ContentHash{}.MixText("flare").MixKey(exposure.Key()).Key();
    keys.values[FilmLoupeFlareResultId(drt.Id())] =
        ContentHash{}.MixText("loupe").MixKey(exposure.Key()).Key();
    const auto& scan                               = film.scan;
    keys.values[FilmScanPrescanResultId(drt.Id())] = exposure.MixText(scan.scanner_light)
                                                         .MixF32(scan.scanner_red_nm)
                                                         .MixF32(scan.scanner_green_nm)
                                                         .MixF32(scan.scanner_blue_nm)
                                                         .MixF32(scan.scanner_width_nm)
                                                         .Key();
  });
}

/// Walk canonical inputs once. Only frame-sized outputs acquire the viewport mapping afterwards.
/// Stop at the requested local tone stage when the caller needs only its reference.
auto CanonicalKeys(const ExecutionPlan& plan, const PreparedRawInput& input,
                   const PipelineDocument& document, const NodeId* target)
    -> FrameResultContentKeys {
  FrameResultContentKeys keys;
  const auto*            develop = document.Develop();
  const auto*            drt     = document.Drt();
  if (!develop || !drt) throw std::runtime_error("Missing Develop or DRT");
  ContentHash sensor, camera;
  sensor.MixKey(HashSensorSourceIdentity(input));
  develop->Params().Read([&](const DevelopPayload& params) {
    MixSensorDevelopParams(sensor, params);
    MixCameraColorParams(camera, params);
  });
  keys.sensor_linear                     = sensor.Key();
  keys.values[plan.sensor_linear_output] = keys.sensor_linear;
  for (const auto& pass : plan.passes) {
    const auto& output = pass.outputs.at(0).value;
    switch (pass.kind) {
      case GpuPassKind::GeometryResample:
        keys.values[output] = ContentHash{}
                                  .MixKey(HashBoundInputs(pass.inputs, keys.values))
                                  .MixKey(HashCanonicalReferenceIdentity(plan, input))
                                  .Key();
        if (auto repairs = HashRepairs(document.Repairs()); !repairs.Empty())
          keys.values[output] = ContentHash{}.MixKey(keys.values[output]).MixKey(repairs).Key();
        break;
      case GpuPassKind::CameraToAp1:
      case GpuPassKind::DisplayToAp1:
        keys.develop_image = camera.MixKey(HashBoundInputs(pass.inputs, keys.values))
                                 .MixU32(static_cast<std::uint32_t>(pass.kind))
                                 .MixU32(kCameraColorImplementationVersion)
                                 .Key();
        keys.values[output] = keys.develop_image;
        break;
      case GpuPassKind::MaskEvaluate:
      case GpuPassKind::MaskUnion:
      case GpuPassKind::GradeAdjust:
      case GpuPassKind::PrimaryColorGrade: {
        const auto* grade =
            dynamic_cast<const ColorGradeNodeModel*>(document.Graph().FindNode(pass.owner));
        if (!grade)
          throw std::runtime_error("Missing Color Grade " + std::string{pass.owner.Value()});
        if (pass.kind == GpuPassKind::MaskEvaluate || pass.kind == GpuPassKind::MaskUnion) {
          MaskKeys(pass, *grade, keys);
        } else {
          GradeKeys(pass, *grade, keys);
          if (target && *target == pass.owner) return keys;
        }
        break;
      }
      case GpuPassKind::GradeMix:
      case GpuPassKind::GradeContribution:
      case GpuPassKind::EmptyContribution:
      case GpuPassKind::DirectContribution:
      case GpuPassKind::RebaseContribution:
      case GpuPassKind::ParallelMix:
      case GpuPassKind::LayerMix:
      case GpuPassKind::MixerScene:
        MixerKeys(pass, document, keys);
        break;
      case GpuPassKind::SceneJoin: {
        ContentHash join;
        join.MixText("scene.join").MixKey(HashBoundInputs(pass.inputs, keys.values));
        for (const auto& port : pass.inputs) join.MixText(port.port.Value());
        keys.values[output] = join.Key();
        break;
      }
      case GpuPassKind::DiffusionFilter: {
        ContentHash scatter;
        scatter.MixKey(HashBoundInputs(pass.inputs, keys.values))
            .MixF32(drt->Params().DiffusionStrength())
            .MixU32(kDrtImplementationVersion);
        keys.values[DiffusionScatterId(pass.owner)] = scatter.Key();
        keys.values[output]                         = scatter.MixText("linear").Key();
        break;
      }
      case GpuPassKind::Drt: {
        ContentHash display;
        const auto  linear = HashBoundInputs(pass.inputs, keys.values);
        display.MixKey(linear)
            .MixText(drt->Params().ToJson().dump())
            .MixU32(kDrtImplementationVersion);
        if (drt->Params().Method() == DrtMethod::FilmPrint) {
          FilmKeys(*drt, linear, keys);
          display.MixKey(keys.film_uv_table).MixKey(keys.film_print_table);
        }
        if (const auto& profile = plan.output_color_override) {
          display.MixU32(static_cast<std::uint32_t>(profile->encoding_space))
              .MixU32(static_cast<std::uint32_t>(profile->encoding_eotf))
              .MixF32(profile->peak_luminance);
        }
        keys.values[plan.drt.scene_output] = display.Key();
        if (const auto* clarity = drt->FindAdjustmentByType(type_ids::Clarity()))
          keys.values[ClarityReferenceId(pass.owner)] =
              ContentHash{}.MixKey(display.Key()).MixText(clarity->ToJson().dump()).Key();
        MixDrtPost(display, *drt);
        keys.values[plan.display_output] = display.Key();
        break;
      }
      default:
        // The sensor encoder owns all private Develop intermediates through Lens.
        break;
    }
  }
  if (target) throw std::runtime_error("Missing compiled Grade " + std::string{target->Value()});
  return keys;
}

}  // namespace

auto BuildFrameResultContentKeys(const ExecutionPlan& plan, const PreparedRawInput& input,
                                 const PipelineDocument& document) -> FrameResultContentKeys {
  auto keys            = CanonicalKeys(plan, input, document, nullptr);
  keys.sensor_extent   = {plan.source.develop_output_extent.width,
                          plan.source.develop_output_extent.height};
  keys.geometry_extent = {plan.geometry.render_extent.width, plan.geometry.render_extent.height};
  const auto grid      = HashResolvedRenderGeometry(plan.geometry);
  const auto disabled  = AllDisabledMaskUnionKey();
  for (const auto& pass : plan.passes) {
    for (const auto& output : pass.outputs) {
      if (output.kind == CompiledValueKind::DevelopIntermediate ||
          output.value == plan.sensor_linear_output)
        continue;
      auto& key = keys.values.at(output.value);
      if (pass.kind == GpuPassKind::MaskUnion && key == disabled) continue;
      key = ContentHash{}.MixKey(key).MixKey(grid).Key();
    }
  }
  keys.geometry_scene_source = keys.values.at(plan.geometry_output);
  keys.develop_image         = keys.values.at(plan.develop_output);
  keys.drt_display           = keys.values.at(plan.display_output);
  keys.primary_grade =
      plan.FirstGrade() ? keys.values.at(plan.FirstGrade()->scene_output) : keys.develop_image;
  for (const auto& grade : plan.grade_nodes) {
    if (grade.mask_stack) {
      keys.mask = keys.values.at(grade.mask_output);
      break;
    }
  }
  return keys;
}

auto HashLlfReferenceKey(const ExecutionPlan& plan, const PreparedRawInput& input,
                         const PipelineDocument& document, const NodeId& grade_id) -> ContentKey {
  return CanonicalKeys(plan, input, document, &grade_id).values.at(LocalToneResultId(grade_id));
}

auto HashLlfReferenceKey(const ExecutionPlan& plan, const PreparedRawInput& input,
                         const PipelineDocument& document) -> ContentKey {
  if (const auto* grade = plan.FirstGrade())
    return HashLlfReferenceKey(plan, input, document, grade->node_id);
  return CanonicalKeys(plan, input, document, nullptr).develop_image;
}

auto HashLlfSourceKey(const ExecutionPlan& plan, const PreparedRawInput& input,
                      const PipelineDocument& document, const NodeId& grade_id) -> ContentKey {
  return CanonicalKeys(plan, input, document, &grade_id).values.at(LocalToneSourceId(grade_id));
}

auto HashLlfSourceKey(const ExecutionPlan& plan, const PreparedRawInput& input,
                      const PipelineDocument& document) -> ContentKey {
  if (const auto* grade = plan.FirstGrade())
    return HashLlfSourceKey(plan, input, document, grade->node_id);
  return CanonicalKeys(plan, input, document, nullptr).develop_image;
}

}  // namespace altraw
