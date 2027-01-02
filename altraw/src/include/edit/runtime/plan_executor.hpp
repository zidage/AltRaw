//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <exception>
#include <functional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "edit/graph/pipeline_document.hpp"
#include "edit/input/prepared_raw_input.hpp"
#include "edit/runtime/bound_scene.hpp"
#include "edit/runtime/compiled_grade_mask.hpp"
#include "edit/runtime/curve_input_histogram.hpp"
#include "edit/runtime/develop_ai_denoise.hpp"
#include "edit/runtime/develop_demosaic.hpp"
#include "edit/runtime/develop_transient.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/frame_allocations.hpp"
#include "edit/runtime/frame_scene_binding.hpp"
#include "edit/runtime/gpu_node_pass_stats.hpp"
#include "edit/runtime/gpu_work_sample.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/mask_coverage_probe_record.hpp"
#include "edit/runtime/mixer_dispatch.hpp"
#include "edit/runtime/pass_encoder.hpp"
#include "edit/runtime/pass_kind.hpp"
#include "edit/runtime/pipeline_apply_request.hpp"
#include "edit/runtime/pipeline_point_sample.hpp"
#ifdef HAVE_VULKAN
#include <optional>
#include <type_traits>

#include "edit/runtime/vulkan/vulkan_memory_transfer.hpp"
#endif
#include "edit/runtime/render_cancelled.hpp"
#include "edit/runtime/render_progress.hpp"
#include "edit/runtime/result_persistence.hpp"
#include "edit/runtime/runtime_invalidation.hpp"
#include "edit/runtime/spatial_references.hpp"
#include "edit/runtime/texture_format.hpp"
#include "gpu/transient_allocation_policy.hpp"
#include "utils/diagnostics/preview_performance.hpp"

namespace altraw {

/**
 * @brief Shared validity skip, encode, cancel, and publish flow for one plan.
 *
 * A cache hit supplies only the requested value. A failed encode cancels the
 * incomplete submission and does not publish new revisions. There is no
 * CPU or alternate-backend substitute.
 *
 * @tparam Backend Render backend whose PassEncoder specializations perform GPU work.
 */
template <class Backend>
class PlanExecutor {
 public:
  /**
   * @brief Execute compiled passes that miss the result cache.
   *
   * @param allocations Optional frame scope. Without it the mode lasts through execution and
   * cancellation.
   * @param device Interactive or batch device that owns workspace and stats.
   * @param publish_on_success When true, publishes unpublished writes after EndRender.
   *        Product present paths pass false and publish after the sink succeeds.
   * @param persistence Which published results this task may look up or replace.
   *        QualityBase uses @ref ResultPersistenceScope::SensorDevelopOnly.
   * @param probe Optional Mask coverage probe (Mask ranges plan D8). When the R8
   *        `effective_output` of the probed Mask is bound (executed or a valid result), the
   *        render also records RecordMaskValueDisplay into a coverage display target and sets
   *        `probe->target`. A probe with a candidate (#604) records the candidate of the probed
   *        Grade with RecordMaskCandidateRangeDisplay instead. The probe changes no result key
   *        and no photo pass.
   * @param histogram Optional curve input histogram (issue #888). The grade pass of the Grade
   *        with `histogram->grade_id` also records the histogram of its curve input and sets
   *        `recorded`. It changes no result key and no photo pixel.
   * @param progress Optional receiver of the Develop groups (AI Denoise plan, DN14): each group
   *        (Sensor, Lens and geometry, Color, each Color Grade, Display) is reported when it
   *        starts, also when its result is valid and it records nothing. The Sensor group ends
   *        with a wait for the device; the later groups wait only with ExactRelease.
   * @param point_sample Optional pipeline point sample (issue #1457). DevelopCameraRgb records
   *        the square of `geometry:scene_source` after GeometryResample (or its valid result) and
   *        before ExactRelease releases it. GradeInput reads the retained input. GradeHlsInput
   *        runs inside the named Grade. Sets `recorded`; when the plan has no
   *        such Grade, `recorded` stays false. It changes no result key and no photo pixel.
   * @param join Optional encoder for a registered operation. It receives the declared port
   *        order and a distinct destination. The caller owns its resources through completion.
   * @param request Live request for memory planning and cancellation, borrowed through recording.
   * @return Display GraphValueId of the compiled plan.
   * @throws std::exception from encode, upload, or submit after CancelRender.
   */
  template <class Device>
  static auto Execute(
      Device& device, const ExecutionPlan& plan, const PreparedRawInput& input,
      const PipelineDocument& document, bool publish_on_success,
      TransientAllocationPolicy         transient_policy = TransientAllocationPolicy::SessionPacked,
      ResultPersistenceScope            persistence = ResultPersistenceScope::AllCurrentResults,
      MaskCoverageProbeRecord<Backend>* probe       = nullptr,
      CurveInputHistogramRecord* histogram = nullptr, RenderProgressReporter* progress = nullptr,
      PipelinePointSampleRecord*                           point_sample = nullptr,
      const std::function<void(Device&, const GpuPassDesc&, std::span<const FrameSceneBinding>,
                               const FrameSceneBinding&)>& join         = {},
      const PipelineApplyRequest*                          request      = nullptr,
      FrameAllocations<Backend>* allocations = nullptr, bool reference_only = false)
      -> GraphValueId {
    FrameAllocations<Backend> recording;
    try {
      const int  grade_count = static_cast<int>(plan.grade_nodes.size());
      const int  group_count = DevelopGroupCount(grade_count);
      const auto report_group = [&](DevelopGroup group, int index, int grade_index = 0) {
        if (progress != nullptr) {
          progress->DevelopGroupStarted(group, index, group_count, grade_index,
                                        group == DevelopGroup::ColorGrade ? grade_count : 0);
        }
      };
      if (probe != nullptr) {
        if (!probe->probe.Valid()) throw std::runtime_error("Conflicting mask coverage targets");
        probe->target = nullptr;
        probe->operation    = MaskOp::Leaf;
        probe->has_previous = false;
      }
      if (histogram != nullptr) {
        histogram->recorded     = false;
        histogram->sample_count = 0;
      }
      if (point_sample != nullptr) {
        point_sample->recorded = false;
      }
      auto&      workspace = device.Workspace();
      const bool exact_release =
          transient_policy == TransientAllocationPolicy::ExactRelease;
      if constexpr (requires(Backend& backend, const ExecutionPlan& compiled) {
                      backend.WarmUpPlan(compiled);
                    }) {
        workspace.Device().WarmUpPlan(plan);
      }
      auto& invalidation = workspace.ResultInvalidation();
      invalidation.CollectAndPropagate(plan, document, input, workspace.LutResources());
      SpatialReferences references;
#ifdef HAVE_VULKAN
      if constexpr (std::is_same_v<Backend, VulkanBackend>) {
        // A full batch render evaluates every level directly, including for export.
        if (!exact_release || !plan.full_edit) {
          references = PrepareReferences(device, plan, input, document, request, join);
        }
      }
#endif
      workspace.TransientBuffers().SetAllocationPolicy(transient_policy);
      device.BeginRender();
      const SpatialReferences* frame_references = nullptr;
      if constexpr (requires { workspace.References(); }) {
        references.reference_only = reference_only;
        workspace.References() = std::move(references);
        frame_references          = &workspace.References();
      }
      workspace.SetResultPersistence(persistence, plan.sensor_linear_output);
      workspace.AlignParameterLayout(plan.static_key.topology_hash);
      workspace.PrepareCollectedResults(plan, document);
      const ImageExtent sensor_extent{plan.source.develop_output_extent.width,
                                      plan.source.develop_output_extent.height};
      const ImageExtent geometry_extent{plan.geometry.render_extent.width,
                                        plan.geometry.render_extent.height};
      const auto completed     = workspace.Device().CompletedSubmission();
      auto&      stats         = device.PassStats();
      const auto hits_before      = workspace.Images().ContentHitCount();
      const auto misses_before    = workspace.Images().ContentMissCount();
      const auto lookups_before   = workspace.Images().LookupCount();
      const auto revision_before  = workspace.Images().RevisionMissCount();
      const auto represent_before = workspace.Images().RepresentationMissCount();
      const auto publishes_before = workspace.Images().PersistentPublishCount();

      const bool        raster           = plan.Contains(GpuPassKind::DisplayToAp1);
      const bool        geometry_with_color = CombineGeometryAndCamera(
          raster, plan.encode_geometry_resample, exact_release,
          workspace.PersistsResult(plan.geometry_output),
          point_sample && point_sample->stage == PipelineSampleStage::DevelopCameraRgb);
      const bool retain_masks =
          !exact_release && persistence == ResultPersistenceScope::AllCurrentResults;
      const bool decode_in_drt =
          PassEncoder<Backend, GpuPassKind::DiffusionFilter>::DecodeInDrt(document);
      // The export trace includes the parameter buffer. Creating it here would spend the
      // queue budget before placement and charge the same bytes a second time.
      const bool defer_parameters = request && request->role == ExecutorRole::Batch &&
                                    request->geometry.resolution.quality == RenderQuality::Export;
      std::size_t      parameter_bytes = 0;
      const BoundScene bound(
          workspace.Parameters(), plan, document, histogram, point_sample,
          probe ? &probe->probe : nullptr, retain_masks, decode_in_drt,
          [&](const CompiledPassOutput& output) {
            const auto& id   = output.value;
            const bool  mask = output.kind == CompiledValueKind::Mask;
            if (!BoundScene::CanBind(plan, output, geometry_with_color)) return false;
            return BindOrMiss(workspace, invalidation, id,
                              id == plan.sensor_linear_output ? sensor_extent : geometry_extent,
                              completed, stats, mask ? TextureFormat::R8 : kResultFormat);
          },
          defer_parameters ? &parameter_bytes : nullptr, frame_references);
      if (!join && bound.Runs(plan, GpuPassKind::SceneJoin))
        throw std::runtime_error("Missing scene join encoder");
      // BeginRender waited for the previous submission. Return incompatible storage before
      // placement reads heap usage and the application limit. Scene writes still allocate lazily.
      if (bound.Writes(plan.sensor_linear_output)) {
        workspace.ReleaseStalePublishedImagesAndIdleTextures(plan.sensor_linear_output);
        workspace.TransientBuffers().ReleaseDeviceMemory();
      }
      workspace.EnsureSceneWorkImages(geometry_extent);
      auto& pool       = workspace.SceneWork();
      bool  keep_spare = !exact_release;
      if constexpr (requires { workspace.Device().CanKeepSceneSpare(plan.scene_bytes); }) {
        if (keep_spare && pool.Capacity(SceneWorkMember{bound.SlotCount()}))
          keep_spare = workspace.Device().CanKeepSceneSpare(plan.scene_bytes);
      }
      pool.Trim(bound.SlotCount() + keep_spare);
#ifdef HAVE_VULKAN
      std::optional<VulkanMemoryTransfer> moves;
      if constexpr (std::is_same_v<Backend, VulkanBackend>) {
        if (request)
          moves.emplace(workspace, device.CommandContext(), bound, plan, document, *request, input,
                        allocations ? *allocations : recording);
      }
#endif
      if (parameter_bytes) workspace.Parameters().Reserve(parameter_bytes);
      report_group(DevelopGroup::Sensor, 0);
      bool sensor_developed = false;
      {
        const auto develop_kind = plan.Contains(GpuPassKind::UploadRgb)
                                      ? diag::PreviewPassKind::UploadRgb
                                      : diag::PreviewPassKind::UploadRaw;
        diag::PreviewPassInterval develop_pass(plan.sensor_linear_output.producer.Value(),
                                               develop_kind);
        // A render that needs the AI Denoise model and has no denoised input reports the error;
        // it never renders the photo without the noise reduction (plan section 1.4).
        if (const auto* develop_node = document.Develop(); develop_node != nullptr) {
          RequireDevelopInputForAiDenoise(develop_node->Params().Params(), plan.source);
        }
        if (!bound.Writes(plan.sensor_linear_output)) {
          develop_pass.SetState(diag::PreviewExecutionState::Skipped);
          ++stats.sensor_develop_skip;
        } else {
          const auto* develop_node = document.Develop();
          const auto  develop_method =
              develop_node == nullptr
                  ? RawDemosaicMethod::Legacy
                  : ResolveDevelopDemosaicMethod(develop_node->Params().Params(), plan.source);
          const bool highlights_reconstruct =
              develop_node != nullptr && develop_node->Params().Params().highlights_reconstruct;
          const auto h2d_before = workspace.Device().HostToDeviceBytes();
          {
            GpuWorkSample<Device> gpu(device);
            try {
              if (plan.Contains(GpuPassKind::UploadRgb)) {
                PassEncoder<Backend, GpuPassKind::UploadRgb>::Encode(device, plan, input, document);
              } else {
                PassEncoder<Backend, GpuPassKind::UploadRaw>::Encode(device, plan, input, document);
              }
            } catch (const std::exception& ex) {
              const std::string_view what = ex.what();
              if (what.find("TransientBufferArena") == std::string_view::npos) {
                throw;
              }
              throw std::runtime_error(DescribeDevelopTransientFailure(
                  plan.source, RawDemosaicMethodToString(develop_method), highlights_reconstruct,
                  ex.what()));
            }
          }
          stats.source_h2d_bytes += workspace.Device().HostToDeviceBytes() - h2d_before;
          ++stats.source_h2d_count;
          Record(device, invalidation, plan.sensor_linear_output, sensor_extent);
          ++stats.sensor_develop_execute;
          sensor_developed = true;
          // Develop intermediates are not a cache. Finish remaining recorded work so
          // backend-owned scratch can be destroyed before Geometry allocates display textures.
          {
            diag::PreviewCpuInterval wait(diag::PreviewCpuStage::Wait);
            workspace.Device().SynchronizeRecordedWork(device.CommandContext());
          }
        }
      }
      if constexpr (requires(Device& d) { d.ReleaseNeuralDemosaicWorkspace(); }) {
        device.ReleaseNeuralDemosaicWorkspace();
      }
      workspace.TransientBuffers().Reset();
      if (sensor_developed) {
        // Only Develop scratch is freed. A render that reuses the developed image keeps the slabs
        // of the later stages: taking them from the driver again for each slider step cost the
        // Vulkan preview about 8 ms, while Windows cleared the new memory (#1269).
        workspace.TransientBuffers().ReleaseDeviceMemory();
      }

#ifdef HAVE_VULKAN
      const auto recheck = [&](ExportBoundary boundary) {
        if (moves) moves->Recheck(boundary);
      };
      recheck(ExportBoundary::Geometry);
#endif
      report_group(DevelopGroup::LensAndGeometry, 1);
      if (!geometry_with_color) {
        diag::PreviewPassInterval geometry_pass(plan.geometry_output.producer.Value(),
                                                diag::PreviewPassKind::GeometryResample);
        if (!bound.Runs(plan, GpuPassKind::GeometryResample)) {
          geometry_pass.SetState(diag::PreviewExecutionState::Skipped);
          ++stats.geometry_skip;
        } else {
          GpuWorkSample<Device> gpu(device);
          PassEncoder<Backend, GpuPassKind::GeometryResample>::Encode(device, plan, input,
                                                                      document);
          Record(device, invalidation, plan.geometry_output, geometry_extent);
          ++stats.geometry_execute;
        }
      }
      // White balance samples original camera RGB on the render grid before releasing Lens.
      if (point_sample != nullptr && point_sample->stage == PipelineSampleStage::DevelopCameraRgb) {
        const auto camera =
            plan.repair_reads.empty() ? plan.geometry_output : OriginalCameraImage(device, plan);
        RecordPipelinePointSample(device, FrameSceneBinding::CachedImage(camera), {},
                                  *point_sample);
        if (camera != plan.geometry_output && camera != plan.sensor_linear_output)
          workspace.ReleaseConsumedImage(camera);
      }
      if (exact_release && plan.encode_geometry_resample && !geometry_with_color) {
        workspace.Device().SynchronizeRecordedWork(device.CommandContext());
        workspace.ReleaseConsumedImage(plan.sensor_linear_output);
      }

#ifdef HAVE_VULKAN
      recheck(ExportBoundary::Color);
#endif
      report_group(DevelopGroup::Color, 2);
      {
        // CameraToAp1 for RAW input, DisplayToAp1 for raster input; both write develop_output.
        diag::PreviewPassInterval camera_pass(
            plan.develop_output.producer.Value(),
            raster ? diag::PreviewPassKind::DisplayToAp1 : diag::PreviewPassKind::CameraToAp1);
        if (!bound.Writes(plan.develop_output)) {
          camera_pass.SetState(diag::PreviewExecutionState::Skipped);
          ++(raster ? stats.display_to_ap1_skip : stats.camera_color_skip);
        } else {
          GpuWorkSample<Device> gpu(device);
          if (raster) {
            PassEncoder<Backend, GpuPassKind::DisplayToAp1>::Encode(device, plan, input, document);
          } else if (geometry_with_color) {
            PassEncoder<Backend, GpuPassKind::CameraToAp1>::EncodeWithGeometry(device, plan,
                                                                               document, input);
            ++stats.geometry_execute;
          } else {
            PassEncoder<Backend, GpuPassKind::CameraToAp1>::Encode(device, plan, input, document);
          }
          Record(device, invalidation, plan.develop_output, geometry_extent);
          ++(raster ? stats.display_to_ap1_execute : stats.camera_color_execute);
        }
      }
      if (exact_release) {
        workspace.Device().SynchronizeRecordedWork(device.CommandContext());
        workspace.ReleaseConsumedImage(plan.geometry_output);
        if (!plan.encode_geometry_resample || geometry_with_color) {
          workspace.ReleaseConsumedImage(plan.sensor_linear_output);
        }
      }

      if (exact_release) {
        // The images that the stages above gave back have no reader (#1615): their memory goes
        // back to the device before the scene-work images come.
        workspace.Textures().ReleaseUnleased();
      }
#ifdef HAVE_VULKAN
      recheck(ExportBoundary::Scene);
#endif
      const auto& work         = bound.Work();
      const auto& steps        = work.steps;
      int         grade_index  = 0;
      const auto  report_grade = [&] {
        report_group(DevelopGroup::ColorGrade, 3 + grade_index, grade_index);
        ++grade_index;
      };
      const auto report_display = [&] {
        while (grade_index < grade_count) report_grade();
        report_group(DevelopGroup::Display, group_count - 1);
      };
      const bool             display_valid = !bound.Writes(plan.display_output);
      std::set<GraphValueId> held;
      std::set<NodeId>       scheduled;
      for (const auto& value : work.values)
        if (value.leased && value.resource.format == WorkFormat::R8) held.insert(value.id);
      for (const auto& step : steps) {
        const auto& pass = plan.passes[step.pass];
        if (pass.kind == GpuPassKind::PrimaryColorGrade || pass.kind == GpuPassKind::GradeAdjust)
          scheduled.insert(pass.owner);
      }
      for (const auto& grade : plan.grade_nodes) {
        if (!scheduled.contains(grade.node_id)) {
          diag::PreviewPassInterval interval(grade.node_id.Value(),
                                             diag::PreviewPassKind::PrimaryColorGrade);
          interval.SetState(bound.Aliased(grade.node_id) ? diag::PreviewExecutionState::Aliased
                                                         : diag::PreviewExecutionState::Skipped);
          ++stats.primary_grade_skip;
        }
        if (!grade.mask_stack) continue;
        for (const auto& source : grade.mask_stack->sources) {
          if (!held.contains(source.effective_output)) continue;
          diag::PreviewPassInterval interval(grade.node_id.Value(),
                                             diag::PreviewPassKind::MaskEvaluate, 0,
                                             source.mask_id.Value());
          interval.SetState(diag::PreviewExecutionState::Skipped);
          ++stats.mask_skip;
        }
        if (held.contains(grade.mask_output) &&
            !(bound.CachedRelation() && probe && probe->probe.grade_id == grade.node_id)) {
          diag::PreviewPassInterval interval(grade.node_id.Value(),
                                             diag::PreviewPassKind::MaskUnion);
          interval.SetState(diag::PreviewExecutionState::Skipped);
          ++stats.mask_union_skip;
        }
      }
      if (!grade_count) ++stats.primary_grade_skip;
      MixerDispatch<Backend> mixers;
      const auto             advance = [&](std::size_t position) {
#ifdef HAVE_VULKAN
        if (moves && moves->Due(position)) {
          mixers.Complete(device, plan);
          moves->Advance(position);
        }
#endif
      };
      bool                   retired = false;
      for (std::size_t position = 0; position < steps.size(); ++position) {
        advance(position);
        const auto& step  = steps[position];
        const auto& pass  = plan.passes[step.pass];
        const auto* grade = plan.FindGrade(pass.owner);
        if (!grade &&
            (pass.kind == GpuPassKind::PrimaryColorGrade || pass.kind == GpuPassKind::GradeAdjust ||
             pass.kind == GpuPassKind::MaskEvaluate || pass.kind == GpuPassKind::MaskUnion))
          throw std::runtime_error("Missing Grade for " + std::string{pass.owner.Value()});
        const bool requested = probe && probe->probe.grade_id == pass.owner;
        if (retired) {
          for (auto write : step.writes)
            if (work.values[write].resource.storage == WorkStorage::Buffer)
              pool.PrepareWrite(bound.Member(write));
        }
        switch (pass.kind) {
          case GpuPassKind::MaskEvaluate: {
            if (!MaskSourceIsEnabled(document, pass.owner, pass.instance.mask_id)) continue;
            const auto* source = RequireMaskStack(*grade).FindSource(pass.instance.mask_id);
            if (!source) throw std::runtime_error("Missing compiled mask source");
            diag::PreviewPassInterval interval(pass.owner.Value(),
                                               diag::PreviewPassKind::MaskEvaluate, 0,
                                               source->mask_id.Value());
            GpuWorkSample<Device>     gpu(device);
            PassEncoder<Backend, GpuPassKind::MaskEvaluate>::Encode(
                device, plan, input, document, *grade, *source, bound.Input(pass, step, "range"));
            Record(device, invalidation, source->effective_output, geometry_extent,
                   TextureFormat::R8);
            ++stats.mask_execute;
            break;
          }
          case GpuPassKind::MaskUnion: {
            diag::PreviewPassInterval interval(pass.owner.Value(),
                                               diag::PreviewPassKind::MaskUnion);
            auto*                     relation =
                requested && probe->probe.target == MaskCoverageTarget::Relation ? probe : nullptr;
            // A cached union still needs the selected intermediate expression.
            const bool            cached = relation && bound.CachedRelation();
            GpuWorkSample<Device> gpu(device);
            const auto            result = PassEncoder<Backend, GpuPassKind::MaskUnion>::Encode(
                device, plan, input, document, *grade, relation, cached);
            stats.mask_composition_dispatches += result.dispatches;
            stats.mask_peak_scratch_images =
                std::max<std::uint64_t>(stats.mask_peak_scratch_images, result.peak_scratch_images);
            if (cached) {
              interval.SetState(diag::PreviewExecutionState::Skipped);
              ++stats.mask_union_skip;
            } else {
              Record(device, invalidation, grade->mask_output, geometry_extent, TextureFormat::R8);
              ++stats.mask_union_execute;
            }
            if (!exact_release) workspace.TransientBuffers().Reset();
            break;
          }
          case GpuPassKind::GradeAdjust:
          case GpuPassKind::PrimaryColorGrade: {
            if (grade_index < grade_count) report_grade();
            diag::PreviewPassInterval interval(pass.owner.Value(),
                                               diag::PreviewPassKind::PrimaryColorGrade);
            GpuWorkSample<Device>     gpu(device);
            const auto                scene = bound.Input(pass, step);
            const auto                dest  = bound.Destination(step, scene);
            const auto                encode = pass.kind == GpuPassKind::GradeAdjust
                                                   ? PassEncoder<Backend, GpuPassKind::GradeAdjust>::Encode
                                                   : PassEncoder<Backend, GpuPassKind::PrimaryColorGrade>::Encode;
            const auto                output =
                encode(device, plan, input, document, *grade, scene, dest, bound.Grade(pass.owner),
                       histogram && histogram->grade_id == pass.owner ? histogram : nullptr,
                       point_sample && point_sample->stage == PipelineSampleStage::GradeHlsInput &&
                               point_sample->ReadsGrade(pass.owner)
                           ? point_sample
                           : nullptr);
            if (output != dest) throw std::runtime_error("Unexpected Grade output binding");
            ++stats.primary_grade_execute;
            break;
          }
          case GpuPassKind::SceneJoin: {
            std::vector<FrameSceneBinding> inputs;
            for (const auto read : step.reads) inputs.push_back(bound.Scene(read.value));
            const auto dest = bound.Scene(step.writes.at(0));
            if (!dest.IsWorkImage() || std::ranges::find(inputs, dest) != inputs.end())
              throw std::runtime_error("Invalid scene join destination");
            GpuWorkSample<Device> gpu(device);
            join(device, pass, inputs, dest);
            break;
          }
          case GpuPassKind::DiffusionFilter: {
            diag::PreviewPassInterval interval(pass.owner.Value(),
                                               diag::PreviewPassKind::DiffusionFilter);
            GpuWorkSample<Device> gpu(device);
            const auto                scene = bound.Input(pass, step);
            const auto                dest  = bound.Destination(step, scene);
            if (PassEncoder<Backend, GpuPassKind::DiffusionFilter>::Encode(
                    device, plan, input, document, scene, dest.member) != dest)
              throw std::runtime_error("Unexpected diffusion output binding");
            ++stats.diffusion_filter_execute;
            break;
          }
          case GpuPassKind::Drt: {
            report_display();
            const auto            live = bound.DisplayInputs(position);
            const SceneWorkMember scratch{
                static_cast<std::size_t>(std::ranges::find(live, false) - live.begin())};
            const auto before = pool.MemberCount();
            if (exact_release) {
              if (!mixers.Complete(device, plan))
                workspace.Device().SynchronizeRecordedWork(device.CommandContext());
              pool.ReleaseExcept(live);
              retired = true;
              pool.PrepareWrite(scratch);
              workspace.Textures().ReleaseUnleased();
              workspace.TransientBuffers().Reset();
            }
#ifdef HAVE_VULKAN
            recheck(ExportBoundary::Display);
#endif
            stats.drt_entry_scene_members   = pool.MemberCount();
            stats.drt_entry_scene_bytes     = pool.CurrentBytes();
            stats.drt_entry_retired_members = before - pool.MemberCount();
            diag::PreviewPassInterval interval(pass.owner.Value(), diag::PreviewPassKind::Drt);
            GpuWorkSample<Device>     gpu(device);
            PassEncoder<Backend, GpuPassKind::Drt>::Encode(device, plan, input, document,
                                                           bound.Input(pass, step), scratch);
            Record(device, invalidation, plan.display_output, geometry_extent);
            ++stats.drt_execute;
            break;
          }
          default: {
            if (!IsMixerPass(pass.kind)) continue;  // Develop owns earlier steps.
            GpuWorkSample<Device> gpu(device);
            mixers.Encode(device, plan, document, bound, step);
            break;
          }
        }
        // Returning an unpublished texture lease does not destroy its storage. The next
        // dispatch on this queue waits for all earlier accesses before it can reuse it.
        for (const auto index : step.last_reads) {
          const auto& value = work.values[index];
          if (value.resource.storage == WorkStorage::Image &&
              (exact_release || !workspace.PersistsResult(value.id)))
            workspace.ReleaseConsumedImage(value.id);
        }
      }
      advance(steps.size());
      if (display_valid) {
        report_display();
        diag::PreviewPassInterval interval(plan.drt.node_id.Value(), diag::PreviewPassKind::Drt);
        interval.SetState(diag::PreviewExecutionState::Skipped);
        ++stats.drt_skip;
      }
      if (display_valid || decode_in_drt) {
        diag::PreviewPassInterval interval(plan.drt.node_id.Value(),
                                           diag::PreviewPassKind::DiffusionFilter);
        interval.SetState(display_valid ? diag::PreviewExecutionState::Skipped
                                        : diag::PreviewExecutionState::Aliased);
        ++stats.diffusion_filter_skip;
      }
      if (bound.Sample())
        RecordPipelinePointSample(device, bound.Scene(*bound.Sample()), {}, *point_sample);
      if (bound.Candidate())
        RecordProbedCandidate(device, plan, *probe->probe.candidate,
                              bound.Scene(*bound.Candidate()), *probe);
      if (probe) {
        if (const auto* grade = plan.FindGrade(probe->probe.grade_id); grade && grade->mask_stack) {
          if (probe->probe.target == MaskCoverageTarget::Grade)
            RecordProbedMask(device, plan, grade->mask_output, *probe);
          if (probe->probe.target == MaskCoverageTarget::Leaf) {
            if (const auto* source = grade->mask_stack->FindSource(probe->probe.mask_id);
                source && MaskSourceIsEnabled(document, grade->node_id, source->mask_id))
              RecordProbedMask(device, plan, source->effective_output, *probe);
          }
        }
      }
      const bool mixers_completed = mixers.Complete(device, plan);
      // The driver may lower the budget after a large scene allocation. No scene member
      // has a reader after the observations. Return these buffers before the presenter
      // allocates the visible crop if another image no longer fits.
      if constexpr (requires { workspace.Device().CanKeepSceneSpare(plan.scene_bytes); }) {
        if (!exact_release && !display_valid && request && request->sink &&
            plan.geometry.render_extent != plan.output_geometry.render_extent &&
            pool.MemberCount() && !workspace.Device().CanKeepSceneSpare(plan.scene_bytes)) {
          if (!mixers_completed)
            workspace.Device().SynchronizeRecordedWork(device.CommandContext());
          pool.Trim(0);
        }
      }
      if (exact_release) {
        if (!mixers_completed) workspace.Device().SynchronizeRecordedWork(device.CommandContext());
        workspace.TransientBuffers().Reset();
        // Observed roots remain live past the last scheduled step.
        workspace.ReleaseConsumedImage(plan.develop_output);
        workspace.SceneWork().Release();
        workspace.Textures().ReleaseUnleased();
      }

#ifdef HAVE_VULKAN
      recheck(ExportBoundary::Readback);
#endif
      if (probe && probe->target) ++stats.mask_display_dispatches;
      stats.result_content_hits += workspace.Images().ContentHitCount() - hits_before;
      stats.result_content_misses += workspace.Images().ContentMissCount() - misses_before;
      stats.result_revision_misses += workspace.Images().RevisionMissCount() - revision_before;
      stats.result_representation_misses +=
          workspace.Images().RepresentationMissCount() - represent_before;
      stats.persistent_result_lookups += workspace.Images().LookupCount() - lookups_before;
      device.EndRender();
      if (publish_on_success) {
        device.PublishResults();
        stats.persistent_result_publishes +=
            workspace.Images().PersistentPublishCount() - publishes_before;
        invalidation.CompleteMatchingImages(workspace.Images());
      }
      return plan.display_output;
    } catch (const std::exception& ex) {
      device.CancelRender();
      if constexpr (requires(Device& d) { d.ReleaseNeuralDemosaicWorkspace(); }) {
        device.ReleaseNeuralDemosaicWorkspace();
      }
      if (!dynamic_cast<const RenderCancelled*>(&ex)) device.ReportError(ex.what());
      throw;
    } catch (...) {
      device.CancelRender();
      if constexpr (requires(Device& d) { d.ReleaseNeuralDemosaicWorkspace(); }) {
        device.ReleaseNeuralDemosaicWorkspace();
      }
      device.ReportError("DAG execution failed with an unknown error");
      throw;
    }
  }

 private:
  /// Run the same graph on a full edit grid only when a required input is missing.
  /// This recording owns a separate reservation. Its writes become visible together
  /// after completion. It never presents or replaces viewport-sized results.
  template <class Device, class Join>
  static auto PrepareReferences(Device& device, const ExecutionPlan& plan,
                                const PreparedRawInput& input, const PipelineDocument& document,
                                const PipelineApplyRequest* request, const Join& join)
      -> SpatialReferences {
    auto&             workspace = device.Workspace();
    auto&             validity  = workspace.ResultInvalidation();
    SpatialReferences refs;
    bool              waited   = false;
    const auto        resident = [&](const GraphValueId& id, ImageExtent extent, unsigned detail) {
      if (!waited) {
        device.WaitIdle();
        waited = true;
      }
      const auto needed = validity.MakeImageRepresentation(id, extent, TextureFormat::R32f, detail);
      return workspace.Images().FindValidResult(id, validity.RequiredRevision(id), needed,
                                                       workspace.Device().CompletedSubmission());
    };
    refs.Resolve(plan, document, resident);
    if (!refs.needs_full_input) return refs;

    auto build                          = MakeQualityBaseApplyRequest({}, plan.document_geometry);
    build.geometry.resolution.max_edge  = 0;
    build.geometry.view.viewport_extent = SpatialReferenceExtent(plan.geometry.edit_extent);
    build.geometry.resolution.quality   = plan.geometry.filter == TextureFilter::Bicubic
                                              ? RenderQuality::Export
                                              : RenderQuality::Preview;
    build.output_color                  = plan.output_color_override;
    if (request) build.cancel_requested = request->cancel_requested;
    // Keep the compiled passes, including caller-supplied scene operations. The prepass
    // needs independent geometry and read bindings while the original region stays bound.
    ExecutionPlan full = plan;
    GraphCompiler::BindFrameGeometry(full, document, build.geometry);
    full.output_color_override = build.output_color;
    if (full.geometry.render_extent != build.geometry.view.viewport_extent || !full.full_edit ||
        full.geometry.edit_to_render.m[2] != 0.f || full.geometry.edit_to_render.m[5] != 0.f)
      throw std::runtime_error("Incomplete spatial reference grid");
    Execute(device, full, input, document, false, TransientAllocationPolicy::SessionPacked,
            ResultPersistenceScope::SensorDevelopOnly, nullptr, nullptr, nullptr, nullptr, join,
            request ? &build : nullptr, nullptr, true);
    device.WaitIdle();
    if (build.cancel_requested && build.cancel_requested()) {
      workspace.Images().DiscardUnpublished();
      throw RenderCancelled("Cancelled spatial reference build");
    }
    device.PublishResults();
    validity.CompleteMatchingImages(workspace.Images());
    workspace.Images().DiscardUnpublished();
    validity.CollectAndPropagate(plan, document, input, workspace.LutResources());
    refs.Resolve(plan, document, resident);
    if (refs.needs_full_input) throw std::runtime_error("Missing full-frame spatial reference");
    return refs;
  }

  static constexpr TextureFormat kResultFormat = TextureFormat::Rgba32f;

  template <class Workspace>
  static auto BindOrMiss(Workspace& images_owner, RuntimeInvalidationState& invalidation,
                         const GraphValueId& id, ImageExtent extent, std::uint64_t completed,
                         GpuNodePassStats& stats, TextureFormat format = kResultFormat) -> bool {
    if (!images_owner.PersistsResult(id)) {
      ++stats.result_policy_bypass;
      return false;
    }
    const auto required = invalidation.RequiredRevision(id);
    const auto needed   = invalidation.MakeImageRepresentation(id, extent, format);
    return images_owner.Images().BindValidResult(id, required, needed, completed) != nullptr;
  }

  /// Display write of the probed Mask: its bound R8 on the render grid into a coverage display
  /// target of the render extent, in the same submission as the photo passes.
  template <class Device>
  static void RecordProbedMask(Device& device, const ExecutionPlan& plan,
                               const GraphValueId&               effective_output,
                               MaskCoverageProbeRecord<Backend>& probe) {
    auto& workspace = device.Workspace();
    auto* mask      = workspace.Images().Find(effective_output);
    if (mask == nullptr || mask->Empty()) {
      throw std::runtime_error("Mask coverage probe: Mask " +
                               std::string{probe.probe.mask_id.Value()} +
                               " has no bound coverage image");
    }
    auto& target = workspace.AcquireMaskCoverageDisplayTarget(plan.geometry.render_extent,
                                                              device.CommandContext());
    RecordMaskValueDisplay(device, mask->Texture(), target.texture);
    probe.target = &target;
  }

  /// Display write of the probed candidate of a new AI Mask (#604): its raster MaskEvaluate with
  /// the probe ranges on the Grade input @p scene, straight into a coverage display target of the
  /// render extent. No R8 image is bound, so no result, key, or photo pass changes.
  template <class Device>
  static void RecordProbedCandidate(Device& device, const ExecutionPlan& plan,
                                    const MaskCoverageProbeCandidate& candidate,
                                    const FrameSceneBinding&          scene,
                                    MaskCoverageProbeRecord<Backend>& probe) {
    auto&      workspace = device.Workspace();
    const auto coverage  = workspace.AcquireAiMaskCandidateCoverage(
        candidate.selection.pixels, candidate.selection.analysis_extent, candidate.selection.edge,
        device.CommandContext());
    auto& target = workspace.AcquireMaskCoverageDisplayTarget(plan.geometry.render_extent,
                                                              device.CommandContext());
    RecordMaskCandidateRangeDisplay(device, plan, *coverage, ProbeCandidateMaskModel(candidate),
                                    scene, target.texture);
    probe.target = &target;
  }

  template <class Device>
  static void Record(Device& device, RuntimeInvalidationState& invalidation, const GraphValueId& id,
                     ImageExtent extent, TextureFormat format = kResultFormat) {
    const auto required = invalidation.RequiredRevision(id);
    const auto needed   = invalidation.MakeImageRepresentation(id, extent, format);
    device.Workspace().Images().RecordUnpublished(id, required, needed,
                                                  device.CommandContext().SubmissionId());
  }
};

}  // namespace altraw
