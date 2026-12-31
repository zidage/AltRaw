//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>

#include "edit/runtime/basic_render_workspace.hpp"
#include "edit/runtime/bound_scene.hpp"
#include "edit/runtime/frame_allocations.hpp"
#include "edit/runtime/frame_memory_usage.hpp"
#include "edit/runtime/render_memory_plan.hpp"
#include "edit/runtime/vulkan/vulkan_backend.hpp"
#include "edit/runtime/vulkan/vulkan_swap_range.hpp"

namespace altraw {

/// Resolve transfer and heap requirements on the active device. Inspect only, no reservations.
[[nodiscard]] auto PlanVulkanScene(const InputMemoryPlan&       trace,
                                   std::optional<std::uint64_t> growth,
                                   const VulkanBackend* device = nullptr) -> RenderMemoryPlan;

/// Inspect against the exact limits returned to the editor. Never reads a second budget.
[[nodiscard]] auto PlanVulkanSceneAtLimits(const InputMemoryPlan&                     trace,
                                           std::span<const vulkan::RenderMemoryUsage> heaps,
                                           std::optional<std::uint64_t>               growth,
                                           const VulkanBackend*         device        = nullptr,
                                           std::optional<std::uint32_t> provider_heap = {},
                                           bool collect_stage_ranges = false) -> RenderMemoryPlan;

/// Inspect the prepared frame before reserving it. After a release the planner must
/// sample the heaps again and cannot reuse any of the returned blocks.
template <class Device, class Inspect>
[[nodiscard]] auto PlanWithKeptMemory(Device& device, Inspect inspect) -> RenderMemoryPlan {
  auto plan = inspect();
  // Fits can include actions to return idle blocks. Those actions switch to
  // managed allocations, which cannot reuse blocks from a previous export.
  if (plan.status == RenderPlacement::Unresolved ||
      (plan.status == RenderPlacement::Fits && plan.actions.empty()))
    return plan;
  // On the first photo the completed AI Denoise session can be the only cache.
  if (!device.KeptMemoryBytes() && !device.KeepsMemoryOutsideTheDevice()) return plan;
  device.ReleaseKeptMemory();
  return inspect();
}

/// Inspect one batch export synchronously. The callback rebuilds the bound trace and reads the
/// current heaps on each call. It must keep only the trace of its last inspection. Never submit
/// work or reserve a frame here. Missing evidence stops selection without a second policy.
template <class Device, class Inspect>
[[nodiscard]] auto SelectExportMemory(Device& device, Inspect inspect) -> RenderMemoryPlan {
  auto plan = PlanWithKeptMemory(device, [&] { return inspect(RenderAllocationMode::QueueReuse); });
  if (plan.status == RenderPlacement::Unresolved ||
      (plan.status == RenderPlacement::Fits && plan.actions.empty()))
    return plan;
  return inspect(RenderAllocationMode::Independent);
}

/// The action indices and peak contributors refer only to this bound request's selected trace.
struct VulkanExportPlacement {
  InputMemoryPlan  trace;
  RenderMemoryPlan placement;
};

/// Select and validate a prepared export on the render thread before reservation. May return
/// completed queue storage through its owner. A refusal contains no executable actions.
[[nodiscard]] auto SelectVulkanExport(BasicRenderWorkspace<VulkanBackend>& workspace,
                                      const BoundScene& bound, const ExecutionPlan& plan,
                                      const PipelineDocument&     document,
                                      const PipelineApplyRequest& request,
                                      const PreparedRawInput&     input) -> VulkanExportPlacement;

/// Single render-thread execution of a replayed placement. The workspace, recording, bound
/// scene and cancellation callback outlive the moves. Advance before each encoder and once
/// before observations. On error the caller cancels the render without publishing its writes.
class VulkanMemoryTransfer {
 public:
  using Workspace = BasicRenderWorkspace<VulkanBackend>;
  VulkanMemoryTransfer(Workspace& workspace, VulkanCommandContext& command, const BoundScene& bound,
                       const ExecutionPlan& plan, const PipelineDocument& document,
                       const PipelineApplyRequest& request, const PreparedRawInput& input,
                       FrameAllocations<VulkanBackend>& allocations);
  /// Take ownership of an inspected trace for this binding. Plan against current limits.
  VulkanMemoryTransfer(Workspace& workspace, VulkanCommandContext& command, const BoundScene& bound,
                       InputMemoryPlan trace, const PipelineApplyRequest& request);
  VulkanMemoryTransfer(const VulkanMemoryTransfer&)                                  = delete;
  auto               operator=(const VulkanMemoryTransfer&) -> VulkanMemoryTransfer& = delete;

  /// Revalidate the selected export after existing completion and owner releases.
  /// The current bindings and any saved transfers remain intact on success.
  void               Recheck(ExportBoundary boundary);
  /// True only at a split. Finish pending Mixer status reads before Advance.
  [[nodiscard]] auto Due(std::size_t position) const -> bool;
  void               Advance(std::size_t position);
  [[nodiscard]] auto Placement() const -> const RenderMemoryPlan& { return placement_; }

 private:
  /// Validate the selected plan and reserve it once, before changing the allocation policy.
  void                            Reserve(FrameAllocations<VulkanBackend>& allocations);
  FrameAllocations<VulkanBackend> local_allocations_;
  struct Saved {
    std::shared_ptr<VulkanSwapRange> ram;
    std::uint64_t                    handle = 0;
  };
  void       Apply(const RenderMemoryAction& action);
  void       CheckCancellation() const;
  void       Copy(const InputAllocation& allocation, const std::shared_ptr<VulkanSwapRange>& ram,
                  VulkanBackend::Buffer* buffer, VulkanBackend::Texture2D* mask, bool download);
  auto       MaskHandle(const RenderMemoryAction& action) const -> std::uint64_t;
  Workspace& workspace_;
  VulkanCommandContext&        command_;
  const BoundScene&            bound_;
  InputMemoryPlan              trace_;
  const std::function<bool()>& cancelled_;
  std::shared_ptr<FrameMemoryUsage> usage_;
  RenderMemoryPlan             placement_;
  std::size_t                  next_ = 0;
  std::size_t                       boundary_ = 0;
  std::map<std::size_t, Saved> saved_;
};

}  // namespace altraw
