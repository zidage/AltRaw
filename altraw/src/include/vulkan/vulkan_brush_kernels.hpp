//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <volk.h>

#include <cstdint>

#include "vulkan/vulkan_compute_pipeline_cache.hpp"

namespace altraw::vulkan::brush_kernels {
/// Bin records index ordered dab numbers in the same buffer.
struct StampPush {
  VkDeviceAddress samples;
  VkDeviceAddress bins;
  std::uint32_t   width, height;
  float           reference_width, reference_height;
  std::uint32_t   erase;
  std::uint32_t   padding = 0;
};
static_assert(sizeof(StampPush) == 40);

inline auto StampDescriptor() -> VulkanKernelDescriptor {
  return {"brush_stamp_r8",
          {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}},
          sizeof(StampPush),
          {}};
}
}  // namespace altraw::vulkan::brush_kernels
