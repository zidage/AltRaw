//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <volk.h>

#include <array>
#include <cstdint>

#include "vulkan/vulkan_compute_pipeline_cache.hpp"

namespace altraw::vulkan::mixer_kernels {

inline constexpr char kInitial[] = "mixer_initial";
inline constexpr char kGrade[]   = "mixer_grade";
inline constexpr char kCombine[] = "mixer_combine";
inline constexpr char kScene[]   = "mixer_scene";

/// Scalar layout of MixerPush in mixer.slang. A zero scene address selects the image binding.
struct MixerPush {
  VkDeviceAddress reference = 0, original = 0, adjusted = 0, prior = 0, next = 0;
  VkDeviceAddress destination = 0, scene = 0, error = 0;
  std::uint32_t   width, height, operation, mode = 8;
  float           weight   = 0;
  std::uint32_t   has_mask = 0;
};
static_assert(sizeof(MixerPush) == 88);

/// The reference, original and mask images share one layout across all Mixer passes.
[[nodiscard]] inline auto Descriptor(const char* kernel) -> VulkanKernelDescriptor {
  return {kernel,
          {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
           {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
           {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}},
          sizeof(MixerPush),
          {}};
}

[[nodiscard]] inline auto AllDescriptors() -> std::array<VulkanKernelDescriptor, 4> {
  return {Descriptor(kInitial), Descriptor(kGrade), Descriptor(kCombine), Descriptor(kScene)};
}

}  // namespace altraw::vulkan::mixer_kernels
