//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#ifdef HAVE_VULKAN

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "edit/geometry/resolved_render_geometry.hpp"
#include "edit/graph/repair_operation.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/texture_pool.hpp"
#include "edit/runtime/vulkan/vulkan_backend.hpp"
#include "edit/runtime/vulkan/vulkan_render_device.hpp"
#include "edit/runtime/vulkan/vulkan_repair_reads.hpp"

namespace altraw {

/// Borrow one planned read and its immutable input leases for the duration of the solve.
struct VulkanRepairInput {
  const RepairOperation&     operation;
  const RepairRead&          read;
  const VulkanRepairPatches& patches;
  /// Optional sparse index and separate RGB plus coverage destination. Both live through solve.
  VkDeviceAddress            tiles  = 0;
  VkDeviceAddress            output = 0;
};

/// Own the entire target rectangle, including unchanged exterior texels.
/// Clone leaves the sweep count, residuals and tolerance at zero.
struct VulkanRepairResult {
  ResourceLease<VulkanBackend> image;
  std::uint32_t                sweeps = 0;
  std::array<float, 3>         residual{};
  float                        tolerance = 0;
};

inline constexpr std::uint32_t kRepairSweepLimit = 4096;

/// Run independent patches in input order on the render thread during an open render.
/// Wait for reduction words only. Return all leases together after finite output checks.
/// Throw on incomplete support, invalid arithmetic or nonconvergence. Cancel the render
/// on error. A smaller sweep limit permits testing the same failure path.
[[nodiscard]] auto             SolveVulkanRepairs(VulkanRenderDevice&                device,
                                                  const ResolvedRenderGeometry&      geometry,
                                                  std::span<const VulkanRepairInput> inputs,
                                                  std::uint32_t sweep_limit = kRepairSweepLimit)
    -> std::vector<VulkanRepairResult>;

}  // namespace altraw

#endif  // HAVE_VULKAN
