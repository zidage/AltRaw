//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once
#include <limits>
#include <stdexcept>

#include "edit/runtime/vulkan/vulkan_backend.hpp"

namespace altraw {
/// Creation flags shared by resource allocation and the Vulkan 1.3 requirements queries.
inline auto RenderBufferInfo(VkDeviceSize bytes) -> VkBufferCreateInfo {
  VkBufferCreateInfo buffer_info{};
  buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  buffer_info.size  = bytes;
  buffer_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                      VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                      VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  return buffer_info;
}

inline auto RenderImageInfo(std::uint32_t width, std::uint32_t height, VkFormat vk_format)
    -> VkImageCreateInfo {
  VkImageCreateInfo image_info{};
  image_info.sType       = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  image_info.imageType   = VK_IMAGE_TYPE_2D;
  image_info.format      = vk_format;
  image_info.extent      = {width, height, 1};
  image_info.mipLevels   = 1;
  image_info.arrayLayers = 1;
  image_info.samples     = VK_SAMPLE_COUNT_1_BIT;
  image_info.tiling      = VK_IMAGE_TILING_OPTIMAL;
  image_info.usage       = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  image_info.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
  image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  return image_info;
}

/// The extra capacity of a new allocation retained by an export queue.
inline auto KeptAllocationSize(VkDeviceSize bytes) -> VkDeviceSize {
  if (bytes < VulkanBackend::kKeptMemoryHeadroomMinBytes) return bytes;
  constexpr VkDeviceSize kMiB  = VkDeviceSize{1} << 20;
  const auto             extra = bytes / VulkanBackend::kKeptMemoryHeadroomDivisor + kMiB - 1;
  if (bytes > std::numeric_limits<VkDeviceSize>::max() - extra)
    throw std::overflow_error("Kept allocation size overflow");
  return (bytes + extra) / kMiB * kMiB;
}
}  // namespace altraw
