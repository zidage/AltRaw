//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#ifdef HAVE_VULKAN

#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/texture_pool.hpp"
#include "edit/runtime/vulkan/vulkan_backend.hpp"
#include "edit/runtime/vulkan/vulkan_render_device.hpp"

namespace altraw {

/// Two unconverted RGBA32F regions. Keep both pool leases through the last recorded use.
struct VulkanRepairPatches {
  ResourceLease<VulkanBackend> target;
  ResourceLease<VulkanBackend> source;
};

/// Record both reads from the immutable post-Lens texture during an open render.
/// Use a read from this frame's plan. No submission or wait. On failure the caller
/// cancels the recording and no patch lease escapes.
[[nodiscard]] auto ReadVulkanRepairPatches(VulkanRenderDevice& device, const ExecutionPlan& plan,
                                           const RepairRead& read) -> VulkanRepairPatches;

}  // namespace altraw

#endif  // HAVE_VULKAN
