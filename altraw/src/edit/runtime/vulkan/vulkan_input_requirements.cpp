//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <stdexcept>

#include "edit/runtime/input_memory.hpp"
#include "edit/runtime/vulkan/vulkan_allocation_layout.hpp"
#include "vulkan/vulkan_context.hpp"

namespace altraw {
auto VulkanInputRequirements(const InputAllocation& allocation) -> InputRequirements {
  const auto& context   = vulkan::VulkanContext::Instance();
  const auto& functions = context.PipelineDeviceFunctions();
  const auto& caps      = context.Capabilities();
  if (!caps.features.maintenance4 || !functions.vkGetDeviceBufferMemoryRequirements ||
      !functions.vkGetDeviceImageMemoryRequirements)
    throw std::runtime_error("Vulkan maintenance4 requirements unavailable");
  const auto                    device = context.PipelineQueue().device;
  VkMemoryDedicatedRequirements dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
  VkMemoryRequirements2         result{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
  result.pNext = &dedicated;
  VkFormat format = VK_FORMAT_UNDEFINED;
  switch (allocation.storage) {
    case InputStorage::Rgba32f:
      format = VK_FORMAT_R32G32B32A32_SFLOAT;
      break;
    case InputStorage::Rgba16f:
      format = VK_FORMAT_R16G16B16A16_SFLOAT;
      break;
    case InputStorage::R32f:
      format = VK_FORMAT_R32_SFLOAT;
      break;
    case InputStorage::R8:
      format = VK_FORMAT_R8_UNORM;
      break;
    default:
      break;
  }
  if (format != VK_FORMAT_UNDEFINED) {
    const auto extent = allocation.extent;
    if (extent.width > caps.limits.maxImageDimension2D ||
        extent.height > caps.limits.maxImageDimension2D)
      throw std::runtime_error("Develop image exceeds maxImageDimension2D");
    const auto                      image = RenderImageInfo(extent.width, extent.height, format);
    VkDeviceImageMemoryRequirements info{VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS};
    info.pCreateInfo = &image;
    functions.vkGetDeviceImageMemoryRequirements(device, &info, &result);
  } else {
    if (allocation.bytes > (caps.max_buffer_bytes & ~std::uint64_t{255}))
      throw std::runtime_error("Develop buffer exceeds maxBufferSize");
    auto buffer = RenderBufferInfo(allocation.bytes);
    if (allocation.storage == InputStorage::Upload) buffer.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (allocation.storage == InputStorage::Download)
      buffer.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkDeviceBufferMemoryRequirements info{VK_STRUCTURE_TYPE_DEVICE_BUFFER_MEMORY_REQUIREMENTS};
    info.pCreateInfo = &buffer;
    functions.vkGetDeviceBufferMemoryRequirements(device, &info, &result);
  }
  const auto& r = result.memoryRequirements;
  return {r.size, r.alignment, r.memoryTypeBits, dedicated.requiresDedicatedAllocation == VK_TRUE};
}
}  // namespace altraw
