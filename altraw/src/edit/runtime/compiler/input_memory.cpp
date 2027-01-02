//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/input_memory.hpp"

#include <algorithm>
#include <limits>
#include <span>
#include <stdexcept>
#include <utility>

#include "decoders/processor/nn/utnet2_specs.hpp"
#include "decoders/processor/operators/gpu/vulkan_highlight_reconstruct.hpp"
#include "decoders/processor/operators/gpu/vulkan_lmmse_demosaic.hpp"
#include "edit/graph/develop_color_transform.hpp"
#include "edit/input/ai_denoise_input.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/runtime/bound_scene.hpp"
#include "edit/runtime/camera_color_gpu_params.hpp"
#include "edit/runtime/develop_ai_denoise.hpp"
#include "edit/runtime/develop_demosaic.hpp"
#include "edit/runtime/dng_profile_gpu_data.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/lens/lens_calibration_resolver.hpp"
#include "edit/runtime/lens/vulkan/vulkan_lens_calib.hpp"
#include "edit/runtime/parameter_arena.hpp"
#include "edit/runtime/raster_develop_params.hpp"
#include "edit/runtime/result_persistence.hpp"
#include "edit/runtime/vulkan/vulkan_allocation_layout.hpp"
#include "edit/runtime/vulkan/vulkan_develop_layout.hpp"
#include "edit/runtime/vulkan/vulkan_drt_pass.hpp"
#include "edit/runtime/vulkan/vulkan_staging_buffers.hpp"
#include "edit/runtime/vulkan/vulkan_submission_split.hpp"
#include "scene_memory.hpp"
#include "vulkan/render_memory_manager.hpp"

namespace altraw {
namespace {
using namespace memory;

/// Account for the session once, including a larger previously resident arena.
auto Denoise(InputTrace& t, const PreparedRawInput& cfa, const DenoiseModelSession* session,
             std::string_view version, bool keep, Bytes kept_bytes, Id raw, bool interactive,
             bool release_session) -> PreparedRawInput {
  t.stage = "AI Denoise";
  t.owner = "UtNet2 session";
  if (!session) throw std::runtime_error("Missing AI Denoise provider");
  DenoiseRunMemory memory;
  memory.keep_held_tile_size = keep;
  if (keep) memory.reserve_bytes = Add(kept_bytes, vulkan::kDeviceReserveBytes);
  t.plan.denoise        = session->InspectRun(version, memory);
  const auto& run       = *t.plan.denoise;
  t.owner               = "Packed Bayer";
  const auto     mosaic = DenoiseMosaicLayout(cfa);
  const Extent2D packed{static_cast<std::uint32_t>(mosaic.width),
                        static_cast<std::uint32_t>(mosaic.height)};
  auto           output = RawInputLoader::DenoisedLayout(cfa);
  const auto     input  = t.Allocate("Packed Bayer", Size(packed, 16), Host);
  t.Event(Read, raw);
  const auto model  = t.Allocate("UtNet2 session", std::max(run.held_bytes, run.tile.device_bytes),
                                 Provider, {}, run.reuse);
  const auto planes = t.Allocate("Denoise RGB", Size(packed, 48), Host);
  const auto side   = static_cast<std::uint32_t>(run.tile.tile_size);
  constexpr auto alignment = nn::UtNet2Spec::kSizeAlignment;
  if (packed.width < alignment || packed.height < alignment)
    throw std::runtime_error("Packed Bayer input is smaller than one aligned tile");
  const auto tile =
      t.Allocate("Tile input",
                 Size({std::min(side, static_cast<std::uint32_t>(Align(packed.width, alignment))),
                       std::min(side, static_cast<std::uint32_t>(Align(packed.height, alignment)))},
                      16),
                 Host);
  t.Event(Read, input);
  t.Event(Read, tile);
  t.Event(Read, model);
  t.Event(Complete);
  t.Drop(tile);
  t.Drop(input);
  t.Allocate("Denoised RGBA", output.pixels.ByteCount(), Host);
  t.Drop(planes);
  if (keep && !release_session)
    t.Event(Retain, model);
  else
    t.Drop(model);
  if (!interactive) t.Drop(raw);
  return output;
}

/// Trace the selected demosaic, including the point at which its destination first exists.
auto Sensor(InputTrace& t, const ExecutionPlan& plan, const PreparedRawInput& input,
            const PipelineDocument& doc, bool weights_loaded) -> Id {
  using namespace develop_layout;
  namespace raw            = vulkan::raw;
  const auto extent        = input.host_extent;
  const auto [w, h]        = extent;
  const auto kind          = plan.source.kind;
  const auto [method, hlr] = doc.Develop()->Params().Read([&](const DevelopPayload& params) {
    return std::pair{ResolveDevelopDemosaicMethod(params, plan.source),
                     params.highlights_reconstruct};
  });
  const auto crop          = CropOrFull(input, w, h);
  const auto output        = [&] {
    return t.Image(input.dng_warp_rectilinear ? "Unwarped sensor" : "Sensor",
                   plan.source.develop_output_extent);
  };
  const auto highlight = [&](RectI area) {
    t.owner = "Highlight reconstruction";
    if (area.width <= 0 || area.height <= 0 || static_cast<unsigned>(area.width) > w ||
        static_cast<unsigned>(area.height) > h)
      throw std::runtime_error("Invalid highlight extent");
    return t.Allocate(t.owner, raw::HighlightScratchBytes(area.width, area.height));
  };
  const auto bytes = input.pixels.ByteCount();
  t.stage          = "Sensor upload";
  if (kind == DevelopInputKind::Raster) {
    t.owner           = "Raster linearization";
    const auto raster = RequireRasterInput(doc, "Input memory");
    RequireRasterPixelsMatchDescription(input, raster.source_color_, "Input memory");
    const auto packed =
        PackRasterLinearize(ResolveEffectiveRasterDescription(raster), input.pixels.format);
    const auto source    = t.Allocate("Raster samples", bytes);
    const auto constants = t.Allocate("Raster parameters", packed.size() * sizeof(float));
    const auto linear    = t.Allocate("Linear raster", Size(extent, 16));
    t.Stage(bytes);
    t.Stage(packed.size() * sizeof(float));
    t.Event(Read, source);
    const auto id = output();
    t.Retire(linear);
    t.Retire(constants);
    t.Retire(source);
    return id;
  }
  if (kind == DevelopInputKind::DirectRgb || kind == DevelopInputKind::DenoisedRgb) {
    const auto source = t.Allocate("RGB samples", bytes);
    t.Stage(bytes);
    t.Event(Read, source);
    if (hlr && input.rgb_linearization) t.Retire(highlight(crop));
    const auto id = output();
    t.Retire(source);
    return id;
  }

  const auto plane = Size(extent, 4);
  if (method == RawDemosaicMethod::Lmmse) {
    const auto code      = raw::LmmseCfaCodeBytes(w, h);
    const auto diff      = raw::LmmseDifferenceBytes(w, h);
    const auto cfa       = t.Allocate("Bayer codes", code);
    const auto constants = t.Allocate("CFA parameters", raw::kToLinearRefParameterBytes);
    t.Stage(bytes);
    t.Stage(raw::kToLinearRefParameterBytes);
    t.stage = "LMMSE";
    t.Event(Read, cfa);
    const auto difference = t.Allocate("LMMSE differences", diff);
    if (!hlr) {
      const auto id = output();
      t.Retire(difference);
      t.Retire(constants);
      t.Retire(cfa);
      return id;
    }
    const auto red   = t.Allocate("Red", plane);
    const auto green = t.Allocate("Green", plane);
    const auto blue  = t.Allocate("Blue", plane);
    t.Retire(cfa);
    t.Retire(difference);
    if (Add(code, diff) >= kStageScratchBytes) t.Finish();
    t.stage       = "Highlight reconstruction";
    const auto id = output();
    t.Retire(highlight(crop));
    t.Retire(blue);
    t.Retire(green);
    t.Retire(red);
    t.Retire(constants);
    return id;
  }

  std::optional<NeuralRequest> neural;
  if (method == RawDemosaicMethod::NeuralEngine) {
    t.owner                 = "DemosaicNet weights";
    neural                  = RequireNeuralRequest(input);
    const auto weight_bytes = VulkanDemosaicNet::PackedWeightBytes(neural->variant);
    const auto weights      = t.Allocate(t.owner, weight_bytes, Buffer, {}, weights_loaded);
    if (!weights_loaded) t.Stage(weight_bytes);
    t.Event(Read, weights);
  }
  const auto cfa       = t.Allocate("CFA samples", bytes);
  const auto linear    = t.Allocate("Linear CFA", plane);
  const auto constants = t.Allocate("CFA parameters", kCfaParameters);
  t.Stage(bytes);
  t.Stage(raw::kToLinearRefParameterBytes);
  t.Retire(cfa);
  if (neural) {
    t.stage       = "DemosaicNet";
    const auto& g = neural->geometry;
    const auto  target =
        hlr ? t.Allocate("Neural canvas", Size({static_cast<unsigned>(g.aligned_width),
                                                 static_cast<unsigned>(g.aligned_height)},
                                                16))
             : output();
    const auto slot = VulkanDemosaicNet::ActivationSlotBytes(neural->variant);
    const auto a    = t.Allocate("Activation A", slot);
    const auto b    = t.Allocate("Activation B", slot);
    t.Event(Read, linear);
    t.Retire(linear);
    Id id = target;
    if (hlr) {
      t.Retire(highlight(input.neural_output_crop));
      id = output();
      t.Retire(target);
    }
    t.Retire(constants);
    t.Event(LastUse, a);
    t.Event(LastUse, b);
    // The device releases the two activation slots only after the sensor wait.
    t.activations = {a, b};
    return id;
  }
  t.stage          = "X-Trans";
  const auto green = t.Allocate("X-Trans green", plane);
  const auto rgba  = t.Allocate("X-Trans RGBA", Size(extent, 16));
  t.Stage(raw::kXTransParameterBytes);
  t.Retire(linear);
  t.Retire(green);
  if (Add(plane, plane) >= kStageScratchBytes) t.Finish();
  const auto id = output();
  if (hlr) t.Retire(highlight(crop));
  t.Retire(rgba);
  t.Retire(constants);
  return id;
}

auto Lens(InputTrace& t, const ExecutionPlan& plan, const PreparedRawInput& input,
          const PipelineDocument& doc, Id sensor) -> Id {
  using namespace develop_layout;
  const auto extent = plan.source.develop_output_extent;
  if ((input.dng_warp_rectilinear || plan.Contains(GpuPassKind::Lens)) &&
      Size(extent, 16) >= kStageScratchBytes)
    t.Finish();
  if (input.dng_warp_rectilinear) {
    t.stage           = "DNG warp";
    const auto warped = t.Image("Sensor", extent);
    t.Event(Read, sensor);
    // The unwarped lease remains in the workspace through scene execution.
    t.Event(Retain, sensor);
    sensor = warped;
  }
  if (plan.Contains(GpuPassKind::Lens)) {
    t.stage                = "Lens";
    t.owner                = "Lens calibration";
    const auto calibration = doc.Develop()->Params().Read([&](const DevelopPayload& params) {
      return LensCalibrationResolver::Resolve(params, input.color_context, extent,
                                              dng::CorrectionsOf(input.dng_warp_rectilinear));
    });
    if (calibration) {
      const auto steps =
          vulkan::lens::ResolveLensCalibrationSteps(*calibration, extent.width, extent.height);
      if (steps.Any()) {
        if (steps.warp) t.Retire(t.Image("Lens warp", extent));
        if (steps.rectangle_crop)
          t.Retire(t.Image("Lens crop", {static_cast<unsigned>(steps.rectangle_crop->width),
                                         static_cast<unsigned>(steps.rectangle_crop->height)}));
        t.Retire(t.Allocate("Lens parameters", vulkan::lens::kLensCalibParameterBytes));
        if (steps.vignetting || steps.warp) t.Stage(vulkan::lens::kLensCalibParameterBytes);
        t.Event(Read, sensor);
      }
    }
  }
  t.Finish();
  for (const auto id : t.activations) t.Drop(id);
  return sensor;
}

void TraceDevelop(InputTrace& t, const PipelineDocument& doc, const PreparedRawInput& input,
                  const PipelineApplyRequest& request, bool weights_loaded,
                  const LutResourceResolver* through_scene, const SceneMemoryBindings& bindings,
                  const ExecutionPlan& plan, bool report_nodes = false) {
  t.stage = "Develop";
  t.owner           = "Frame geometry";
  const auto& point = request.pipeline_point_sample;
  const auto& curve = request.curve_input_histogram;
  const auto* probe = request.mask_coverage_probe ? &*request.mask_coverage_probe : nullptr;
  t.plan.decoded = plan.source.develop_output_extent;
  t.plan.render  = plan.geometry.render_extent;
  t.plan.output  = plan.output_geometry.render_extent;
  doc.Develop()->Params().Read(
      [&](const DevelopPayload& params) { RequireDevelopInputForAiDenoise(params, plan.source); });
  const bool exact       = request.role == ExecutorRole::Batch;
  const bool raster      = plan.Contains(GpuPassKind::DisplayToAp1);
  const auto persistence = ResultPersistenceScopeForRole(request.submission.metadata.frame_role);
  const bool sample      = point && point->stage == PipelineSampleStage::DevelopCameraRgb;
  const bool fused       = CombineGeometryAndCamera(
      raster, plan.encode_geometry_resample, exact,
      PersistsGraphValue(persistence, plan.geometry_output, plan.sensor_linear_output), sample);
  ParameterStorage                         storage{t};
  ParameterArena<ParameterStorage>         arena(storage);
  std::optional<CurveInputHistogramRecord> histogram;
  std::optional<PipelinePointSampleRecord> record;
  if (curve) histogram.emplace(CurveInputHistogramRecord{curve->grade_id, curve->with_map});
  if (point) record = PipelinePointSampleRecord::Of(*point);
  const BoundScene bound(
      arena, plan, doc, histogram ? &*histogram : nullptr, record ? &*record : nullptr, probe,
      !exact && persistence == ResultPersistenceScope::AllCurrentResults,
      VulkanDrtSceneEncoding(doc) == SceneEncoding::AcesccAp1, [](const auto&) { return false; });
  const auto decoded = Sensor(t, plan, input, doc, weights_loaded);
  const auto sensor  = Lens(t, plan, input, doc, decoded);
  t.plan.boundaries.geometry = t.plan.events.size();
  t.stage            = "Geometry";
  if (!fused) TraceRepairs(t, plan, doc, bindings);
  Id geometry        = sensor;
  if (!fused) {
    if (plan.encode_geometry_resample) {
      geometry = t.Image("Geometry", t.plan.render);
      t.Event(Read, sensor);
    } else
      t.Event(Alias, sensor);
    if (sample) {
      t.Allocate("Sample order", sizeof(std::uint32_t));
      t.Allocate("Sample sums", kPipelinePointSampleSumCount * sizeof(float));
      if (!plan.repair_reads.empty()) {
        t.Event(Read, sensor);
        if (!IsIdentityResample(plan.geometry)) t.Image("Original camera sample", t.plan.render);
      } else
        t.Event(Read, geometry);
    }
    if (exact && plan.encode_geometry_resample) {
      t.Event(LastUse, sensor);
      t.Finish();
      // ReleaseConsumedImage drops the lease. The pool still owns the texture until
      // ReleaseUnleased.
      t.Event(Retain, sensor);
    }
  }
  storage.recording = (!fused && plan.encode_geometry_resample && !exact) ||
                      (sample && (!exact || !plan.encode_geometry_resample));
  t.plan.boundaries.color = t.plan.events.size();
  if (fused) TraceRepairs(t, plan, doc, bindings);
  t.stage = raster ? "DisplayToAp1" : "CameraToAp1";
  if (!fused) t.plan.ap1 = t.Image("AP1", t.plan.render);
  t.owner = "Color parameters";
  ParameterStorage::CommandContext context;
  if (raster) {
    arena.BindOrWritePackedSlot({doc.Develop()->Id(), kDevelopDisplayToAp1Slot},
                                DirtyFieldMask{DevelopDirty::Input}, DisplayToAp1ArenaBlock{});
    arena.UploadDirty(context);
  } else {
    arena.BindOrWritePackedSlot({doc.Develop()->Id(), kDevelopCameraColorSlot},
                                DirtyFieldMask{DevelopDirty::WhiteBalance}, CameraColorGpuParams{});
    arena.UploadDirty(context);
    t.owner                = "DNG profile";
    const auto table_bytes = doc.Develop()->Params().Read([](const DevelopPayload& params) {
      const auto resolved = ResolveDevelopColorTransform(params);
      if (!resolved.ok)
        throw std::runtime_error(ColorTransformFailureMessage(params, resolved.error));
      return PackDngProfileGpuData(params, resolved.transform).size() * sizeof(float);
    });
    const auto table       = t.Allocate(t.owner, table_bytes);
    t.Stage(table_bytes);
    t.Event(Read, table);
  }
  if (fused) t.plan.ap1 = t.Image("AP1", t.plan.render);
  t.Event(Read, geometry);
  t.Event(LastUse, geometry);
  if (exact) {
    t.Finish();
    if (geometry != sensor) t.Drop(geometry);
    t.Drop(sensor);
  } else {
    t.Event(Retain, sensor);
    if (geometry != sensor) t.Event(Retain, geometry);
  }
  t.plan.boundaries.scene = t.plan.events.size();
  t.stage = "Scene input";
  t.Event(Read, t.plan.ap1);
  if (through_scene) {
    storage.recording          = !exact;
    if (report_nodes) {
      for (const auto& step : bound.Work().steps)
        t.plan.step_nodes.push_back(plan.passes.at(step.pass).owner);
    }
    TraceScene(t, plan, bound, doc, request, *through_scene, bindings, arena);
  }
}

void Develop(InputTrace& t, const PipelineDocument& doc, const PreparedRawInput& input,
             const PipelineApplyRequest& request, bool weights_loaded,
             const LutResourceResolver* through_scene, const MaskAssetReader* masks,
             std::optional<DraftRasterExtent> draft) {
  t.stage = "Develop";
  t.owner = "Frame geometry";
  auto plan =
      GraphCompiler::CompileStatic(doc, input.CompileSource(), VulkanBackend::kCapabilityVersion);
  const auto& point = request.pipeline_point_sample;
  const auto& curve = request.curve_input_histogram;
  const auto* probe = request.mask_coverage_probe ? &*request.mask_coverage_probe : nullptr;
  GraphCompiler::BindFrameGeometry(plan, doc, request.geometry,
                                   {curve ? &*curve : nullptr, point ? &*point : nullptr, probe});
  plan.output_color_override = request.output_color;
  SceneMemoryBindings bindings{.masks = masks};
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  if (draft)
    bindings.brush_draft = [&](std::string_view key) -> std::optional<Extent2D> {
      if (key == draft->key) return draft->extent;
      return {};
    };
#endif
  TraceDevelop(t, doc, input, request, weights_loaded, through_scene, bindings, plan, true);
}
}  // namespace

auto DescribePreparedFrame(const ExecutionPlan& plan, const PipelineDocument& doc,
                           const PreparedRawInput& input, const PipelineApplyRequest& request,
                           const InputRequirementQuery& query, bool weights_loaded, bool keep,
                           const LutResourceResolver& resources,
                           const SceneMemoryBindings& bindings, RenderAllocationMode mode)
    -> InputMemoryResult {
  const bool banded = request.role == ExecutorRole::Batch &&
                      request.geometry.resolution.quality == RenderQuality::Export;
  InputTrace trace(query, keep && (!banded || mode == RenderAllocationMode::QueueReuse), banded);
  try {
    trace.plan.sensor = input.host_extent;
    // Preparation and any denoise run have finished. Their current memory is already in usage.
    TraceDevelop(trace, doc, input, request, weights_loaded, &resources, bindings, plan);
    return {.plan = std::move(trace.plan)};
  } catch (const std::exception& error) {
    return {.stage = trace.stage, .owner = trace.owner, .reason = error.what()};
  }
}

auto DescribeInputMemory(const PipelineDocument& doc, const PreparedRawInput& input,
                         const PipelineApplyRequest& request, const InputRequirementQuery& query,
                         const DenoiseModelSession* denoise, std::string_view version,
                         Bytes kept_bytes, bool weights_loaded,
                         const LutResourceResolver* through_scene, const MaskAssetReader* masks,
                         std::optional<DraftRasterExtent> draft, ExportMemoryOptions options)
    -> InputMemoryResult {
  const bool interactive = request.role == ExecutorRole::Interactive;
  const bool keep = !interactive && request.geometry.resolution.quality == RenderQuality::Export;
  InputTrace t(query, keep && options.mode == RenderAllocationMode::QueueReuse, keep);
  try {
    if (!doc.Develop()) throw std::runtime_error("Missing Develop");
    const auto extent = input.host_extent;
    t.plan.sensor     = extent;
    if (request.prepared_input && request.prepared_input.get() != &input)
      throw std::runtime_error("Prepared input differs from request");
    const auto size   = Size(extent, HostPixelFormatBytesPerPixel(input.pixels.format));
    const bool raster = input.input_kind == RawInputKind::RasterRgb;
    if (input.input_kind == RawInputKind::Unsupported || input.pixels.extent != extent ||
        input.pixels.ByteCount() != size || extent.width > INT32_MAX || extent.height > INT32_MAX ||
        (raster && input.pixels.format == HostPixelFormat::U16Cfa) ||
        (!raster && input.pixels.format != (input.input_kind == RawInputKind::BayerRaw
                                                ? HostPixelFormat::U16Cfa
                                                : HostPixelFormat::F32Rgba)))
      throw std::runtime_error("Invalid packed input layout");
    if (!(raster && !input.downsample_passes) &&
        input.downsample_passes != DecodeResToDownsamplePasses(request.decode_res))
      throw std::runtime_error("Input and request resolution differ");
    // All RAW branches can require RGBA at the input resolution.
    (void)Size(extent, 16);
    const auto raw     = t.Allocate("Prepared pixels", size, Host);
    const auto enabled = doc.Develop()->Params().Read(
        [](const DevelopPayload& params) { return params.ai_denoise.has_value(); });
    if (enabled && request.decode_res == DecodeRes::FULL && !request.prepared_input &&
        input.CompileSource().kind == DevelopInputKind::BayerCfa) {
      const auto output = Denoise(t, input, denoise, version, keep, kept_bytes, raw, interactive,
                                  options.release_completed_session);
      Develop(t, doc, output, request, false, through_scene, masks, draft);
    } else {
      Develop(t, doc, input, request, weights_loaded, through_scene, masks, draft);
    }
    return {.plan = std::move(t.plan)};
  } catch (const std::exception& error) {
    return {.stage = t.stage, .owner = t.owner, .reason = error.what()};
  }
}
}  // namespace altraw
