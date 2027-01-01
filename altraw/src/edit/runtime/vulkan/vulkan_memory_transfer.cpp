//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/vulkan/vulkan_memory_transfer.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "decoders/processor/nn/vulkan_demosaicnet.hpp"
#include "edit/runtime/adjustment_runtime.hpp"
#include "edit/runtime/content_key.hpp"
#include "edit/runtime/render_cancelled.hpp"
#include "edit/runtime/result_content_key.hpp"
#include "edit/runtime/scene_memory.hpp"
#include "edit/runtime/skin_retouch_cache.hpp"
#include "edit/runtime/vulkan/vulkan_allocation_layout.hpp"
#include "edit/runtime/vulkan/vulkan_memory_events.hpp"
#include "edit/runtime/vulkan/vulkan_repair_index.hpp"
#include "edit/runtime/vulkan/vulkan_submission_split.hpp"
#include "vulkan/vulkan_context.hpp"

namespace altraw {
namespace {
using enum RenderMove;

auto SwapLayout(const InputAllocation& a) -> std::optional<VulkanSwapLayout> {
  if (a.storage == InputStorage::Buffer) {
    constexpr auto flags = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if ((RenderBufferInfo(a.bytes).usage & flags) != flags) return {};
    return VulkanSwapRequirements(a.bytes);
  }
  if (a.storage != InputStorage::R8 || !a.extent.width ||
      std::uint64_t{a.extent.width} * a.extent.height != a.bytes)
    return {};
  const auto     image = RenderImageInfo(a.extent.width, a.extent.height, VK_FORMAT_R8_UNORM);
  constexpr auto usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  constexpr auto features =
      VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT;
  const auto& caps = vulkan::VulkanContext::Instance().Capabilities();
  if ((image.usage & usage) != usage || (caps.FormatFeatures(image.format) & features) != features)
    return {};
  return VulkanSwapRequirements(a.bytes, a.extent.width);
}

// The full-grid reference recording has a separate identity from the inspector and main
// view. Keep the exact geometry in the key even when two grids have the same dimensions.
void PlanSkinReuse(VulkanMemoryTransfer::Workspace& workspace, const BoundScene& bound,
                   const ExecutionPlan& plan, const PipelineApplyRequest& request) {
  auto& decisions = workspace.References().skin;
  decisions.clear();
  if (request.role != ExecutorRole::Interactive) return;
  const bool grid = workspace.References().reference_only;
  if (!grid && request.submission.metadata.frame_role == FrameRole::QualityBase) return;
  auto&      images   = workspace.Images();
  auto&      validity = workspace.ResultInvalidation();
  const auto extent   = plan.geometry.render_extent;
  const auto done     = workspace.Device().CompletedSubmission();
  for (const auto& step : bound.Work().steps) {
    const auto& pass = plan.passes[step.pass];
    if (pass.kind != GpuPassKind::PrimaryColorGrade && pass.kind != GpuPassKind::GradeAdjust)
      continue;
    const auto& schedule = bound.Grade(pass.owner);
    if (schedule.alias_to_input || schedule.ops.empty()) continue;
    const auto& first = schedule.ops.front();
    if (first.kind != CompiledGradeStageKind::Neighborhood ||
        static_cast<AdjustmentBehavior>(first.neighbor.behavior) != AdjustmentBehavior::SkinRetouch)
      continue;
    auto& cache      = decisions[pass.owner];
    cache.grid       = grid;
    cache.filter_key = ContentHash{}
                           .MixKey(HashResolvedRenderGeometry(plan.geometry))
                           .MixF32(first.neighbor.sigma_x)
                           .Key()
                           .hash;
    const auto valid = [&](unsigned index) {
      const auto id     = cache.Id(pass.owner, index);
      const auto needed = validity.MakeImageRepresentation(id, {extent.width, extent.height},
                                                           TextureFormat::Rgba32f);
      return images.PublishedAuxiliary(id) == cache.filter_key &&
             images.FindValidResult(id, validity.RequiredRevision(id), needed, done);
    };
    cache.action = valid(2)               ? SkinReuse::Read
                   : valid(0) && valid(1) ? SkinReuse::Apply
                                          : SkinReuse::Build;
  }
  // The previous submission has completed. Release obsolete planes before memory admission.
  images.DropStalePublished([&](const GraphValueId& id, auto revision, const auto&) {
    const auto& ports = grid ? kSkinGridPorts : kSkinViewPorts;
    const auto  it    = std::ranges::find(ports, id.output_port.Value());
    if (it == ports.end()) return true;
    const auto choice = workspace.References().Skin(id.producer).action;
    if (choice == SkinReuse::None) return validity.HasCurrentRevision(id, revision);
    return choice == SkinReuse::Read || (choice == SkinReuse::Apply && it != ports.begin() + 2);
  });
}

/// Reuse the executor's cache decisions. No lookup here can change the active binding.
auto InspectScene(VulkanMemoryTransfer::Workspace& workspace, const BoundScene& bound,
                  const ExecutionPlan& plan, const PipelineDocument& document,
                  const PipelineApplyRequest& request, const PreparedRawInput& input,
                  RenderAllocationMode mode = RenderAllocationMode::QueueReuse)
    -> InputMemoryResult {
  SceneMemoryBindings bindings;
  bindings.references = &workspace.References();
  if (!plan.repair_reads.empty()) {
    const auto key           = HashRepairInput(plan, input, document);
    bindings.resident_repair = [&, key](const RepairRead& read) {
      return ResidentRepair(workspace, document.Repairs()[read.operation_index], read, key);
    };
  }
  bindings.masks = &workspace.MaskAssets();
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  bindings.brush_draft = [&](std::string_view key) -> std::optional<Extent2D> {
    const auto* draft = workspace.CurrentBrushDraft();
    if (draft && draft->Key() == key) return draft->RasterExtent();
    return {};
  };
#endif
  bindings.slab_capacity = [&](std::size_t index) {
    return workspace.TransientBuffers().SlabCapacity(index);
  };
  bindings.capacity = [&](SceneWorkMember member) {
    return workspace.SceneWork().Capacity(member);
  };
  bindings.lease = [&](const CompiledPassOutput& output) -> std::optional<std::uint64_t> {
    for (const auto& v : bound.Work().values) {
      if (v.leased && v.id == output.value) {
        auto* lease = workspace.Images().Find(v.id);
        if (!lease) throw std::runtime_error("Missing bound image during memory planning");
        return lease->Handle();
      }
    }
    return {};
  };
  // Cold frames include all Develop scratch and the upload. A warm render uses the
  // actual compiled leases, including the unpublished brush raster.
  if (bound.Writes(plan.sensor_linear_output) &&
      std::ranges::none_of(bound.Work().values, [](const auto& v) { return v.leased; })) {
    const auto* models = static_cast<const VulkanDemosaicNetModels*>(
        workspace.Device().GetAttachment(VulkanBackend::AttachmentSlot::NeuralDemosaicModels));
    const auto variant = input.cfa_pattern.kind == RawCfaKind::XTrans6x6
                             ? VulkanDemosaicNetVariant::XTrans
                             : VulkanDemosaicNetVariant::Bayer;
    return DescribePreparedFrame(plan, document, input, request, VulkanInputRequirements,
                                 models && models->IsLoaded(variant),
                                 workspace.Device().KeepsFreedMemory(), workspace.LutResources(),
                                 bindings, mode);
  }
  return DescribeSceneMemory(plan, document, request, VulkanInputRequirements, bindings,
                             workspace.LutResources(), mode);
}

/// The transfer constructor reports incomplete requirements before any frame reservation.
auto RequireTrace(InputMemoryResult result) -> InputMemoryPlan {
  if (!result.plan)
    throw std::runtime_error("Render placement refused at " + std::string(result.stage) + " / " +
                             std::string(result.owner) + ": Unresolved, " + result.reason);
  return std::move(*result.plan);
}
/// Advance can only act on unpublished members of this recording, before a step or observations.
void ValidateBindings(const InputMemoryPlan& trace, const RenderMemoryPlan& placement,
                      const BoundScene& bound) {
  for (const auto& a : placement.actions) {
    const auto& event = trace.events.at(a.before);
    if (!event.step || *event.step > bound.Work().steps.size())
      throw std::runtime_error("Transfer outside the bound scene");
    if (!a.value || *a.value >= bound.Work().values.size())
      throw std::runtime_error("Missing transfer binding");
    const auto& value      = bound.Work().values[*a.value];
    const auto& allocation = trace.ranges.at(a.range).allocation;
    const bool  buffer     = allocation.storage == InputStorage::Buffer;
    if (value.leased || value.bytes != allocation.bytes ||
        (buffer
             ? value.resource.storage != WorkStorage::Buffer || !value.slot
             : allocation.storage != InputStorage::R8 || value.resource.format != WorkFormat::R8 ||
                   value.resource.extent != allocation.extent))
      throw std::runtime_error("Incompatible scene transfer binding");
    if (buffer) {
      const auto member = static_cast<std::size_t>(bound.Member(*a.value));
      if (a.move == Reacquire && event.member != member)
        throw std::runtime_error("Different scene member at lazy write");
    }
  }
}
}  // namespace

auto SelectVulkanExport(BasicRenderWorkspace<VulkanBackend>& workspace, const BoundScene& bound,
                        const ExecutionPlan& plan, const PipelineDocument& document,
                        const PipelineApplyRequest& request, const PreparedRawInput& input)
    -> VulkanExportPlacement {
  auto& device = workspace.Device();
  if (request.role != ExecutorRole::Batch ||
      request.geometry.resolution.quality != RenderQuality::Export || !device.KeepsFreedMemory())
    throw std::invalid_argument("Expected a batch export with queue retention");
  VulkanExportPlacement selected;
  selected.placement = SelectExportMemory(device, [&](RenderAllocationMode mode) {
    auto result = InspectScene(workspace, bound, plan, document, request, input, mode);
    if (!result.plan) {
      selected.trace      = {};
      selected.trace.mode = mode;
      return RenderMemoryPlan{.mode   = mode,
                              .stage  = result.stage,
                              .owner  = result.owner,
                              .reason = std::move(result.reason)};
    }
    selected.trace = std::move(*result.plan);
    auto placement = PlanVulkanScene(selected.trace, device.GrowthLimit(), &device);
    ValidateBindings(selected.trace, placement, bound);
    return placement;
  });
  return selected;
}

auto PlanVulkanScene(const InputMemoryPlan& trace, std::optional<std::uint64_t> growth,
                     const VulkanBackend* device) -> RenderMemoryPlan {
  auto&                                   context = vulkan::VulkanContext::Instance();
  const VkPhysicalDeviceMemoryProperties* memory;
  vmaGetMemoryProperties(context.PipelineAllocator(), &memory);
  std::vector<vulkan::RenderMemoryUsage> heaps;
  for (std::uint32_t i = 0; i < memory->memoryHeapCount; ++i)
    heaps.push_back(context.RenderMemory().Inspect(i));
  return PlanVulkanSceneAtLimits(trace, heaps, growth, device);
}

auto PlanVulkanSceneAtLimits(const InputMemoryPlan&                     trace,
                             std::span<const vulkan::RenderMemoryUsage> heaps,
                             std::optional<std::uint64_t> growth, const VulkanBackend* device,
                             std::optional<std::uint32_t> provider_heap, bool collect_stage_ranges)
    -> RenderMemoryPlan {
  std::vector<bool> movable(trace.ranges.size());
  for (const auto& e : trace.events)
    if (e.movable && e.range) movable.at(*e.range) = true;
  std::unordered_set<VmaAllocation> used;
  std::vector<bool>                 reused(trace.ranges.size());
  if (trace.mode != RenderAllocationMode::Independent && device && device->KeptMemoryBytes()) {
    for (const auto& e : trace.events) {
      if (e.action != InputAction::Acquire || !e.range) continue;
      const auto& r    = trace.ranges[*e.range];
      const auto& req  = r.requirements;
      const auto  kind = r.allocation.storage;
      if (!req.bytes || !req.alignment || !req.memory_types || req.dedicated ||
          kind == InputStorage::Upload || kind == InputStorage::Download)
        continue;
      reused[r.backing] =
          device->MatchKept({req.bytes, req.alignment, req.memory_types},
                            r.allocation.cache_priority ? VulkanBackend::kCachePriority
                                                        : VulkanBackend::kWorkingSetPriority,
                            used);
    }
  }
  const auto resolve = [&](const InputRange& r) {
    const auto    kind      = r.allocation.storage;
    if (kind == InputStorage::Provider) {
      return RenderBacking{provider_heap, r.capacity};
    }
    const auto    staging   = kind == InputStorage::Upload || kind == InputStorage::Download;
    const auto    placement = VulkanPlacementFor(r.requirements.memory_types, staging);
    const auto    index     = static_cast<std::size_t>(&r - trace.ranges.data());
    RenderBacking backing{placement.heap, reused[r.backing] ? 0 : r.capacity, movable[index]};
    if (backing.releasable && placement.heap < heaps.size() && !heaps[placement.heap].unified) {
      if (const auto layout = SwapLayout(r.allocation))
        backing.copy = RenderCopyLayout{layout->capacity, 0, layout->heap};
    }
    return backing;
  };
  return PlanRenderMemory({.trace                = trace,
                           .heaps                = heaps,
                           .resolve              = resolve,
                           .device_growth_limit  = growth,
                           .collect_stage_ranges = collect_stage_ranges});
}

VulkanMemoryTransfer::VulkanMemoryTransfer(Workspace& workspace, VulkanCommandContext& command,
                                           const BoundScene& bound, const ExecutionPlan& plan,
                                           const PipelineDocument&          document,
                                           const PipelineApplyRequest&      request,
                                           const PreparedRawInput&          input,
                                           FrameAllocations<VulkanBackend>& allocations)
    : workspace_(workspace),
      command_(command),
      bound_(bound),
      cancelled_(request.cancel_requested),
      usage_(request.memory_usage) {
  auto& device = workspace.Device();
  if (request.role == ExecutorRole::Batch &&
      request.geometry.resolution.quality == RenderQuality::Export && device.KeepsFreedMemory()) {
    auto selected = SelectVulkanExport(workspace, bound, plan, document, request, input);
    trace_        = std::move(selected.trace);
    placement_    = std::move(selected.placement);
    Reserve(allocations);
  } else {
    PlanSkinReuse(workspace, bound, plan, request);
    const auto inspect = [&] {
      trace_ = RequireTrace(InspectScene(workspace, bound, plan, document, request, input));
      return PlanWithKeptMemory(
          device, [&] { return PlanVulkanScene(trace_, device.GrowthLimit(), &device); });
    };
    const bool detail = request.role == ExecutorRole::Interactive &&
                        request.submission.metadata.frame_role == FrameRole::DetailPatch &&
                        !device.KeepsFreedMemory();
    // The driver can lower the budget during a large allocation. Prefer a placement
    // with room for one scene image when this frame needs a new one. This is a target
    // for comparing valid placements, never a reason to refuse the frame.
    const auto detail_target = [&]() -> std::optional<std::uint64_t> {
      if (!detail || placement_.status != RenderPlacement::Fits ||
          placement_.peak.additional.bytes < plan.scene_bytes)
        return {};
      const auto room =
          vulkan::VulkanContext::Instance().RenderMemory().InspectDeviceLocal().headroom;
      if (!room || *room <= plan.scene_bytes) return {};
      const auto target = *room - plan.scene_bytes;
      if (target >= placement_.peak.additional.bytes) return {};
      return target;
    };
    placement_              = inspect();
    auto       target       = detail_target();
    // A pan can leave idle textures of the same size. A retained scene buffer also pins
    // its allocation across steps where a new buffer could move to RAM. Before admission,
    // return only completed frame storage and measure the resulting limits again.
    auto&      textures     = workspace.Textures();
    auto&      pool         = workspace.SceneWork();
    const bool idle_scratch = std::ranges::count(trace_.retained_slab_used, false) != 0;
    // Even a plan that fits can require a synchronized release. Reclaim unused
    // slabs before scheduling that wait or a transfer to host memory.
    if (request.role == ExecutorRole::Interactive &&
        (placement_.status == RenderPlacement::DeviceLimit || target ||
         (idle_scratch && !placement_.actions.empty())) &&
        (pool.MemberCount() || textures.UsedBytes() > textures.LeasedBytes() || idle_scratch)) {
      if (idle_scratch) workspace.TransientBuffers().ReleaseExcept(trace_.retained_slab_used);
      textures.ReleaseUnused();
      pool.Trim(0);
      placement_ = inspect();
      target     = detail_target();
    }
    // Compare retention with transient storage before submitting any work. Never require
    // a transfer to keep optional filter results.
    auto& skin = workspace.References().skin;
    if (request.role == ExecutorRole::Interactive &&
        (placement_.status == RenderPlacement::DeviceLimit ||
         placement_.status == RenderPlacement::UsesSwap || target)) {
      const auto keep = [](const GraphValueId& id, auto, const auto&...) {
        return !id.output_port.Value().starts_with("skin.");
      };
      workspace.Images().DropStalePublished(keep);
      workspace.Images().DropStaleSetAside(keep);
      skin.clear();
      textures.ReleaseUnused();
      placement_ = inspect();
      target     = detail_target();
    }
    if (target) {
      auto compact = PlanVulkanScene(trace_, target, &device);
      if (compact.status == RenderPlacement::Fits || compact.status == RenderPlacement::UsesSwap)
        placement_ = std::move(compact);
    }
    ValidateBindings(trace_, placement_, bound_);
    Reserve(allocations);
    // A viewport can change size on every frame. A shared VMA block can grow by more than
    // the planned image and keep that growth after the next resize. Keep the same policy
    // through the final crop. The workspace still reuses compatible images and slabs.
    if (detail) allocations.UseIndependent(device);
  }
}

VulkanMemoryTransfer::VulkanMemoryTransfer(Workspace& workspace, VulkanCommandContext& command,
                                           const BoundScene& bound, InputMemoryPlan trace,
                                           const PipelineApplyRequest& request)
    : workspace_(workspace),
      command_(command),
      bound_(bound),
      trace_(std::move(trace)),
      cancelled_(request.cancel_requested),
      usage_(request.memory_usage),
      placement_(PlanWithKeptMemory(workspace.Device(), [&] {
        return PlanVulkanScene(trace_, workspace.Device().GrowthLimit(), &workspace.Device());
      })) {
  ValidateBindings(trace_, placement_, bound_);
  Reserve(local_allocations_);
}

void VulkanMemoryTransfer::Reserve(FrameAllocations<VulkanBackend>& allocations) {
  if (placement_.status != RenderPlacement::UsesSwap &&
      placement_.status != RenderPlacement::Fits) {
    using enum RenderPlacement;
    const auto  status = placement_.status;
    const char* cause  = status == Busy          ? "Busy"
                         : status == DeviceLimit ? "DeviceLimit"
                         : status == HostLimit   ? "HostLimit"
                         : status == SwapLimit   ? "SwapLimit"
                                                 : "Unresolved";
    throw std::runtime_error("Render placement refused at " + std::string(placement_.stage) +
                             " / " + std::string(placement_.owner) + ": " + cause + ", " +
                             placement_.reason + ", deficit " + std::to_string(placement_.deficit) +
                             " bytes" +
                             (placement_.holder.empty() ? "" : " held by " + placement_.holder));
  }
  const auto& peak = placement_.peak;
  workspace_.Device().SetFrameSwapPeak(peak.swap.bytes);
  vulkan::VulkanBlockRequest::ReserveFrame(peak.additional.bytes, peak.host.bytes, peak.swap.bytes);
  if (placement_.mode == RenderAllocationMode::Independent || !placement_.actions.empty())
    allocations.UseIndependent(workspace_.Device());
}

void VulkanMemoryTransfer::Recheck(ExportBoundary boundary) {
  if (boundary_ == placement_.remaining.size()) return;
  const auto& need = placement_.remaining[boundary_];
  if (need.boundary != boundary) return;
  const auto stage = [&] {
    switch (boundary) {
      case ExportBoundary::Geometry:
        return "Export / Geometry";
      case ExportBoundary::Color:
        return "Export / Camera conversion";
      case ExportBoundary::Scene:
        return "Export / Scene";
      case ExportBoundary::Transfer:
        return placement_.actions.at(next_).move == Download ? "Export / Swap download"
                                                             : "Export / Swap restore";
      case ExportBoundary::Released:
        return "Export / Scene";
      case ExportBoundary::Display:
        return "Export / Display";
      case ExportBoundary::Readback:
        return "Export / Download";
    }
    throw std::logic_error("Unknown export boundary");
  }();
  vulkan::VulkanBlockRequest::RecheckFrame(stage, need.device, need.host, need.swap);
  ++boundary_;
}

auto VulkanMemoryTransfer::Due(std::size_t position) const -> bool {
  return next_ < placement_.actions.size() &&
         trace_.events[placement_.actions[next_].before].step == position;
}

void VulkanMemoryTransfer::CheckCancellation() const {
  if (cancelled_ && cancelled_()) throw RenderCancelled("Render cancelled during Vulkan transfer");
}

void VulkanMemoryTransfer::Advance(std::size_t position) {
  if (!Due(position)) return;
  workspace_.Device().SynchronizeRecordedWork(command_);
  while (Due(position)) {
    const auto& action = placement_.actions[next_];
    if (action.move == Download || action.move == Restore) Recheck(ExportBoundary::Transfer);
    CheckCancellation();
    Apply(action);
    if (action.move != Reacquire) Recheck(ExportBoundary::Released);
    ++next_;
  }
}

/// The original leaf can already have given its lease to the union. Resolve the surviving
/// frame-local alias of this physical range, never a published cache entry.
auto VulkanMemoryTransfer::MaskHandle(const RenderMemoryAction& action) const -> std::uint64_t {
  const auto& images = workspace_.Images();
  for (auto i = action.before; i > 0; --i) {
    const auto& e = trace_.events[i - 1];
    if (e.range != action.range) continue;
    if (e.action == InputAction::Reuse) break;
    if (e.action != InputAction::Bind || !e.value) continue;
    if (const auto handle = images.UnpublishedHandle(bound_.Work().values.at(*e.value).id))
      return handle;
  }
  throw std::runtime_error("Missing unpublished mask for swap");
}

void VulkanMemoryTransfer::Apply(const RenderMemoryAction& action) {
  auto&       pool       = workspace_.SceneWork();
  auto&       textures   = workspace_.Textures();
  const auto& allocation = trace_.ranges.at(action.range).allocation;
  const bool  buffer     = allocation.storage == InputStorage::Buffer;
  if (action.move == ReleaseIdle || action.move == Reacquire) {
    // Managed blocks bypass queue retention. A discarded allocation already returned by
    // its owner needs no second free. Its next write acquires new storage lazily.
    if (action.value && buffer) {
      const auto member = bound_.Member(*action.value);
      if (action.move == ReleaseIdle)
        pool.ReleaseMember(member);
      else
        pool.PrepareWrite(member);
    } else if (action.move == ReleaseIdle) {
      textures.ReleaseUnleased();
    }
    return;
  }
  const auto value = action.value.value();
  if (action.move == Download) {
    const auto layout = SwapLayout(allocation);
    if (!layout) throw std::runtime_error("Unavailable Vulkan swap layout");
    auto [it, inserted] = saved_.try_emplace(action.range);
    if (!inserted) throw std::logic_error("Duplicate Vulkan download");
    auto& saved = it->second;
    if (!buffer) {
      saved.handle = MaskHandle(action);
      textures.CheckMovableMask(saved.handle, workspace_.Images().UnpublishedAliases(saved.handle));
    }
    saved.ram = std::make_shared<VulkanSwapRange>(*layout, usage_);
    if (buffer) {
      const auto member = bound_.Member(value);
      Copy(allocation, saved.ram, &pool.Resident(member).Storage(), nullptr, true);
      pool.ReleaseMember(member);
    } else {
      Copy(allocation, saved.ram, nullptr, &textures.TextureAt(saved.handle), true);
      textures.SuspendMask(saved.handle, workspace_.Images().UnpublishedAliases(saved.handle));
    }
  } else {
    const auto& saved = saved_.at(action.range);
    if (buffer) {
      const auto member = bound_.Member(value);
      pool.Restore(member, [&](auto& image) {
        Copy(allocation, saved.ram, &image.Storage(), nullptr, false);
      });
    } else {
      textures.RestoreMask(
          saved.handle, [&](auto& image) { Copy(allocation, saved.ram, nullptr, &image, false); });
    }
    saved_.erase(action.range);
  }
}

/// The pipeline queue owns both resources. Each bounded submission ends at a fence.
/// Only the device accesses RAM, so there are no CPU cache ranges to flush or invalidate.
void VulkanMemoryTransfer::Copy(const InputAllocation&                  allocation,
                                const std::shared_ptr<VulkanSwapRange>& ram,
                                VulkanBackend::Buffer* buffer, VulkanBackend::Texture2D* mask,
                                bool download) {
  const auto& vk      = vulkan::VulkanContext::Instance().PipelineDeviceFunctions();
  auto&       backend = workspace_.Device();
  const auto  width   = allocation.extent.width;
  const auto  height  = allocation.extent.height;
  if (mask && (mask->Format() != TextureFormat::R8 || mask->Width() != width ||
               mask->Height() != height || ram->Pitch() < width))
    throw std::runtime_error("Swap mask extent or format changed");
  if (buffer && (buffer->Empty() || buffer->Bytes() < allocation.bytes))
    throw std::runtime_error("Swap source exceeds the scene buffer");

  constexpr std::uint64_t unit    = kVulkanUploadBandBytes;
  const auto              stride  = mask ? std::uint64_t{ram->Pitch()} : 1;
  const auto              quantum = mask ? kVulkanDownloadBandRows : unit;
  const auto              total   = mask ? height : allocation.bytes;
  const auto              limit   = std::max<std::uint64_t>(1, 4 * unit / (quantum * stride));
  const VulkanBandKey     key{download ? VulkanBandKind::Download : VulkanBandKind::Upload,
                          mask ? stride : unit / kVulkanDownloadBandRows, mask ? 1u : 2u};
  for (std::uint64_t at = 0; at < total;) {
    CheckCancellation();
    const auto units = std::min(limit, (total - at - 1) / quantum + 1);
    const auto band  = command_.PlanBand(backend, key, static_cast<std::uint32_t>(units));
    const auto count = std::min(total - at, quantum * band.units);
    const auto cmd   = backend.BeginCommand(command_);
    command_.HoldSwap(ram);
    if (mask) backend.PrepareImage(*mask, command_);
    command_.BeginBand(cmd);
    if (mask) {
      VkBufferImageCopy region{};
      region.bufferOffset     = at * stride;
      region.bufferRowLength  = ram->Pitch();
      region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      region.imageOffset.y    = static_cast<std::int32_t>(at);
      region.imageExtent      = {width, static_cast<std::uint32_t>(count), 1};
      if (download)
        vk.vkCmdCopyImageToBuffer(cmd, mask->Native(), VK_IMAGE_LAYOUT_GENERAL, ram->Native(), 1,
                                  &region);
      else
        vk.vkCmdCopyBufferToImage(cmd, ram->Native(), mask->Native(), VK_IMAGE_LAYOUT_GENERAL, 1,
                                  &region);
    } else {
      const VkBufferCopy region{at, at, count};
      vk.vkCmdCopyBuffer(cmd, download ? buffer->Native() : ram->Native(),
                         download ? ram->Native() : buffer->Native(), 1, &region);
    }
    command_.NoteWrite();
    command_.EndBand(backend, cmd, key, band, false, download ? "Swap download" : "Swap restore");
    backend.SubmitRecording(command_);
    CheckCancellation();
    backend.SynchronizeRecordedWork(command_);
    VulkanMemoryEvents::Record(
        download ? VulkanMemoryEvent::Kind::Download : VulkanMemoryEvent::Kind::Restore,
        mask ? count * width : count, backend.AllocationTotals().live_bytes);
    CheckCancellation();
    at += count;
  }
}
}  // namespace altraw
