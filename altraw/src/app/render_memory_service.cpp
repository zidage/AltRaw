//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/render_memory_service.hpp"

#include <algorithm>
#include <exception>
#include <limits>
#include <stdexcept>
#include <utility>

#include "edit/graph/develop_node_model.hpp"
#include "edit/runtime/input_memory.hpp"
#include "edit/runtime/vulkan/cold_export_memory.hpp"
#include "edit/runtime/vulkan/vulkan_memory_transfer.hpp"
#include "edit/runtime/vulkan/vulkan_renderer.hpp"
#include "vulkan/render_swap_limit.hpp"
#include "vulkan/vulkan_context.hpp"

namespace altraw {

auto RenderSwapLimit() -> std::optional<std::uint64_t> {
  return vulkan::SwapLimit(*vulkan::ProcessRenderHost());
}

void SetRenderSwapLimit(std::optional<std::uint64_t> bytes) {
  vulkan::SetSwapLimit(*vulkan::ProcessRenderHost(), bytes);
}

auto RenderUsesUnifiedMemory() -> bool {
  return vulkan::VulkanContext::IsCreated() &&
         vulkan::VulkanContext::Instance().RenderMemory().InspectDeviceLocal().unified;
}

namespace {

/// Overlapping counters (for example, the texture pool and its leases) must never be added.
auto Sum(std::uint64_t a, std::uint64_t b) -> std::uint64_t {
  if (b > std::numeric_limits<std::uint64_t>::max() - a)
    throw std::overflow_error("Editor memory byte count overflow");
  return a + b;
}

/// Classify completed storage. Scene buffers and transient slabs survive for reuse.
/// Leased textures, parameters and other backend allocations remain active.
void Measure(EditorMemoryReport& report, const VulkanRenderer& renderer,
             const PipelineGraphSnapshot& preview) {
  const auto& frame      = *renderer.LastFrameMemory();
  const auto& work       = renderer.Device().Workspace();
  const auto& backend    = work.Device();
  const auto  textures   = work.Textures().UsedBytes();
  const auto  leased     = work.Textures().LeasedBytes();
  const auto  scene      = work.SceneWork().CurrentBytes();
  const auto  scratch    = work.TransientBuffers().capacity_bytes();
  const auto  parameters = work.Parameters().capacity_bytes();
  const auto  reusable   = Sum(Sum(scene, scratch), backend.KeptMemoryBytes());
  const auto  pools      = Sum(Sum(reusable, textures), parameters);
  const auto  live       = backend.AllocationTotals().live_bytes;
  if (leased > textures || pools > live)
    throw std::logic_error("Workspace capacities exceed the renderer allocation count");
  report.interactive =
      InteractiveMemoryUsage{.extent               = frame.extent,
                             .request_id           = frame.request_id,
                             .device_bytes         = live,
                             .retained_bytes       = Sum(reusable, textures - leased),
                             .current_swap_bytes   = 0,
                             .last_frame_peak      = frame.peak,
                             .last_frame_swap_peak = frame.swap_peak,
                             .matches_preview      = frame.edit.lock() == preview.SharedDocument(),
                             .contributors         = {{"Leased textures", leased},
                                                      {"Idle textures", textures - leased},
                                                      {"Scene buffers", scene},
                                                      {"Transient buffers", scratch},
                                                      {"Parameters", parameters},
                                                      {"Kept blocks", backend.KeptMemoryBytes()},
                                                      {"Other device allocations", live - pools}}};
  // ReleaseBinding drops these pools. A VMA block may survive their release.
  report.projected_release = pools;
}

auto NodeFor(const InputMemoryPlan& trace, std::size_t event) -> std::optional<NodeId> {
  if (event >= trace.events.size()) return {};
  const auto step = trace.events[event].step;
  if (!step || *step >= trace.step_nodes.size() || trace.step_nodes[*step].Empty()) return {};
  return trace.step_nodes[*step];
}

/// Convert trace references to owned names before releasing the compiler output.
auto Row(const InputMemoryPlan& trace, const RenderStageMemory& row, bool fits)
    -> MemoryStageReport {
  MemoryStageReport result{std::string(row.stage),
                           NodeFor(trace, fits ? row.planned.event : row.without_swap.event),
                           row.without_swap, row.mandatory};
  if (fits)
    result.planned = PlannedMemoryPeaks{row.planned,  row.additional, row.host,
                                        row.swap,     row.staging,    row.bytes_out,
                                        row.bytes_in, row.combined,   row.device_at_combined};
  for (const auto index : row.peak_ranges) {
    const auto& range = trace.ranges.at(index);
    result.contributors.push_back({std::string(range.owner), range.capacity});
  }
  return result;
}

/// Keep diagnostics and lower bounds even if the planner proves the request cannot fit.
void DescribePlacement(FullResolutionMemory& full, const InputMemoryPlan& trace,
                       const RenderMemoryPlan& plan) {
  full.stage    = plan.stage;
  full.owner    = plan.owner;
  full.reason   = plan.reason;
  full.holder   = plan.holder;
  full.evidence = plan.evidence;
  full.status   = plan.status;
  if (!plan.reason.empty()) full.limiting_node = NodeFor(trace, plan.event);
  if (full.status == RenderPlacement::Unresolved) return;
  const bool fits =
      full.status == RenderPlacement::Fits || full.status == RenderPlacement::UsesSwap;
  if (!fits) full.deficit = plan.deficit;
  full.swap_witness = plan.swap_witness;
  for (const auto& stage : plan.stages) full.stages.push_back(Row(trace, stage, fits));
  full.peak        = Row(trace, plan.peak, fits);
  const auto event = fits ? plan.peak.planned.event : plan.peak.without_swap.event;
  full.peak->stage = trace.events.at(event).stage;
  for (const auto& stage : full.stages) {
    if (stage.stage == full.peak->stage) full.peak->contributors = stage.contributors;
  }
}

/// Bind a cold batch independently of the viewport, cached results and the export queue.
void Forecast(EditorMemoryReport& report, const PipelineExecutor& executor,
              const VulkanRenderer& renderer, const PipelineDocument& doc) {
  auto& full = report.full;
  if (const auto* drt = doc.Drt()) full.transform = drt->Params().Method();
  full.stage         = "Input";
  full.owner         = "Prepared pixels";
  const auto* source = renderer.SourceCache().FindFullSource(renderer.LastFrameMemory()->source);
  if (!source) throw std::runtime_error("Full-resolution source is absent from the editor cache");
  full.sensor                           = source->host_extent;
  const auto&                      work = renderer.Device().Workspace();
  std::optional<DraftRasterExtent> draft;
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  if (const auto* raster = work.CurrentBrushDraft())
    draft = DraftRasterExtent{raster->Key(), raster->RasterExtent()};
#endif
  const auto& denoise = executor.AiDenoiseSession();
  std::string version;
  if (doc.Develop() && doc.Develop()->Params().Params().ai_denoise &&
      source->CompileSource().kind == DevelopInputKind::BayerCfa) {
    full.stage = "AI Denoise";
    full.owner = "UtNet2 session";
    version    = denoise->InstalledModelVersion();
  }
  PipelineApplyRequest request;
  request.geometry.resolution.quality = RenderQuality::Export;
  request.role                        = ExecutorRole::Batch;
  request.require_host_output         = true;
  InputMemoryPlan trace;
  const auto placement = SelectColdExportMemory(!version.empty(), [&](ExportMemoryOptions options) {
    auto result =
        DescribeInputMemory(doc, *source, request, VulkanInputRequirements, denoise.get(), version,
                            0, false, &work.LutResources(), &work.MaskAssets(), draft, options);
    if (!result.plan) {
      trace = {};
      return RenderMemoryPlan{.mode   = options.mode,
                              .stage  = result.stage,
                              .owner  = result.owner,
                              .reason = std::move(result.reason)};
    }
    trace      = std::move(*result.plan);
    full.stage = "Placement";
    full.owner = "Device budget";
    if (trace.denoise && !full.provider_heap) {
      full.owner           = "UtNet2 session";
      full.provider_device = trace.denoise->device;
      auto& context        = vulkan::VulkanContext::Instance();
      auto& provider       = context.ProviderMemory(full.provider_device);
      full.provider_heap   = report.local_heap;
      if (&provider != &context.RenderMemory()) {
        full.provider_heap = static_cast<std::uint32_t>(report.heaps.size());
        report.heaps.push_back(provider.InspectDeviceLocal());
      }
    }
    return PlanVulkanSceneAtLimits(trace, report.heaps, {}, nullptr, full.provider_heap, true);
  });
  if (!trace.events.empty()) full.extent = trace.output;
  DescribePlacement(full, trace, placement);
}

}  // namespace

auto InspectEditorMemory(const PipelineExecutor& executor, const PipelineGraphSnapshot& preview,
                         image_id_t image, std::uint64_t session) -> EditorMemoryReport {
  EditorMemoryReport report{preview.ElementId(), image, session};
  const auto*        renderer = executor.InteractiveRenderer();
  if (!renderer || renderer->Binding() != RenderBindingKey::Of(preview) ||
      !renderer->LastFrameMemory() || renderer->LastFrameMemory()->image != image ||
      renderer->LastFrameMemory()->session != session) {
    report.measurement_error = "No completed editor frame for this photo";
    report.full.stage        = "Input";
    report.full.owner        = "Prepared pixels";
    report.full.reason       = report.measurement_error;
    return report;
  }
  try {
    Measure(report, *renderer, preview);
  } catch (const std::exception& error) {
    report.measurement_error = error.what();
  }
  try {
    auto& context     = vulkan::VulkanContext::Instance();
    report.local_heap = context.RenderMemory().LocalHeap();
    const VkPhysicalDeviceMemoryProperties* properties;
    vmaGetMemoryProperties(context.PipelineAllocator(), &properties);
    for (std::uint32_t i = 0; i < properties->memoryHeapCount; ++i)
      report.heaps.push_back(context.RenderMemory().Inspect(i));
    Forecast(report, executor, *renderer, preview.Document());
  } catch (const std::exception& error) {
    report.full.reason = error.what();
  }
  return report;
}
}  // namespace altraw
