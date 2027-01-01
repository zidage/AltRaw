//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <volk.h>

#include <cstdint>

#include "vulkan/vulkan_compute_pipeline_cache.hpp"

namespace altraw::vulkan::skin_retouch {

enum class Pass { Horizontal, Vertical, Apply };
inline constexpr std::uint32_t kTile       = 8;
inline constexpr std::uint32_t kPixelBytes = 3 * sizeof(float);

/// Two packed linear AP1 planes. Only the working scene retains alpha.
struct Scales {
  VkDeviceAddress small_scale;
  VkDeviceAddress large_scale;
};

/// Scalar layout shared by all three kernels. A zero source selects the cached image.
struct Push {
  VkDeviceAddress source;
  VkDeviceAddress destination;
  VkDeviceAddress values;
  Scales          rows;
  Scales          filtered;
  std::uint32_t   width;
  std::uint32_t   height;
  float           radius;
  std::uint32_t   cache = 0;
};
static_assert(sizeof(Push) == 72);

/// Bind the two filtered images and adjusted image only on the passes that use them.
[[nodiscard]] inline auto Descriptor(Pass pass) -> const VulkanKernelDescriptor& {
  static const VulkanKernelDescriptor descriptors[] = {
      {"skin_filter_h", {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}}, sizeof(Push), {}},
      {"skin_filter_v",
       {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}},
       sizeof(Push),
       {}},
      {"skin_retouch",
       {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}},
       sizeof(Push),
       {}}};
  return descriptors[static_cast<unsigned>(pass)];
}

/// Use the same placement and last readers in the memory forecast and the recording.
/// Allocate the vertical outputs first so the arena can release both rows after the vertical pass.
template <class Arena, class Allocate, class Dispatch, class Release>
void Run(Arena& arena, Allocate allocate, Dispatch dispatch, Release release, bool cache = false,
         bool reuse = false) {
  if (reuse) {
    dispatch(Pass::Apply, Scales{}, Scales{});
    return;
  }
  const auto   start = arena.CaptureMark();
  const Scales filtered = cache ? Scales{} : Scales{allocate("Skin small"), allocate("Skin large")};
  const auto   vertical = arena.CaptureMark();
  const Scales rows{allocate("Skin small rows"), allocate("Skin large rows")};
  dispatch(Pass::Horizontal, rows, filtered);
  dispatch(Pass::Vertical, rows, filtered);
  release(vertical);
  dispatch(Pass::Apply, Scales{}, filtered);
  if (!cache) release(start);
}

}  // namespace altraw::vulkan::skin_retouch
