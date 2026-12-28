//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/vulkan/vulkan_swap_range.hpp"

#include <array>
#include <stdexcept>
#include <string>
#include <utility>

#include "vulkan/vulkan_context.hpp"
#include "vulkan/vulkan_result.hpp"

namespace altraw {
namespace {
auto SwapBufferInfo(VkDeviceSize size) -> VkBufferCreateInfo {
  VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  info.size  = size;
  info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  return info;
}
}  // namespace

auto VulkanSwapRequirements(std::uint64_t bytes, std::uint32_t width)
    -> std::optional<VulkanSwapLayout> {
  const auto& context   = vulkan::VulkanContext::Instance();
  const auto& caps      = context.Capabilities();
  const auto& functions = context.PipelineDeviceFunctions();
  if (!bytes || !caps.features.maintenance4 || !functions.vkGetDeviceBufferMemoryRequirements)
    return {};
  const auto pitch = (std::uint64_t{width} + 3) & ~std::uint64_t{3};
  if (width) {
    if (bytes % width || pitch > UINT32_MAX || bytes / width > UINT64_MAX / pitch) return {};
    bytes = bytes / width * pitch;
  }
  if (bytes > caps.max_buffer_bytes) return {};
  const auto                       buffer = SwapBufferInfo(bytes);
  VkDeviceBufferMemoryRequirements info{VK_STRUCTURE_TYPE_DEVICE_BUFFER_MEMORY_REQUIREMENTS};
  info.pCreateInfo = &buffer;
  VkMemoryRequirements2 requirements{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
  functions.vkGetDeviceBufferMemoryRequirements(context.PipelineQueue().device, &info,
                                                &requirements);
  const auto&                             r = requirements.memoryRequirements;
  const VkPhysicalDeviceMemoryProperties* memory;
  vmaGetMemoryProperties(context.PipelineAllocator(), &memory);
  for (std::uint32_t i = 0; i < memory->memoryTypeCount; ++i) {
    const auto& type = memory->memoryTypes[i];
    if ((r.memoryTypeBits & (1u << i)) &&
        (type.propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
        !(memory->memoryHeaps[type.heapIndex].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT))
      return VulkanSwapLayout{bytes, r.size, type.heapIndex, i, static_cast<std::uint32_t>(pitch)};
  }
  return {};
}

auto VulkanPlacementFor(std::uint32_t bits, bool staging) -> VulkanMemoryPlacement {
  const auto              allocator = vulkan::VulkanContext::Instance().PipelineAllocator();
  VmaAllocationCreateInfo info{};
  info.requiredFlags =
      staging ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  std::uint32_t type;
  if (vmaFindMemoryTypeIndex(allocator, bits, &info, &type) != VK_SUCCESS)
    throw std::runtime_error("Missing compatible Vulkan memory type");
  const VkPhysicalDeviceMemoryProperties* memory;
  vmaGetMemoryProperties(allocator, &memory);
  return {type, memory->memoryTypes[type].heapIndex};
}

auto ReserveRenderAllocation(const char* owner, std::uint32_t heap, VkDeviceSize bytes, bool swap)
    -> vulkan::RenderMemoryManager::Reservation {
  using namespace vulkan;
  const std::array demand{RenderMemoryDemand{heap, bytes, 1, swap ? HostUse::Swap : HostUse::None}};
  auto             result = VulkanContext::Instance().RenderMemory().TryReserve(owner, demand);
  if (!result.reservation) {
    const auto reason = [&]() -> std::string {
      switch (result.status) {
        case MemoryStatus::Busy:
          return "busy with " + result.holder;
        case MemoryStatus::HostLimit:
          return "RAM limit";
        case MemoryStatus::SwapLimit:
          return "swap limit";
        case MemoryStatus::DeviceLimit:
          return "device limit";
        default:
          return "unknown budget";
      }
    }();
    throw std::runtime_error(std::string(owner) + ": " + reason + " on heap " +
                             std::to_string(heap) + ", deficit " + std::to_string(result.deficit) +
                             " bytes");
  }
  return std::move(result.reservation);
}

VulkanSwapRange::VulkanSwapRange(const VulkanSwapLayout& layout)
    : allocator_(vulkan::VulkanContext::Instance().PipelineAllocator()), pitch_(layout.pitch) {
  auto reservation = ReserveRenderAllocation("Vulkan swap", layout.heap, layout.capacity, true);
  if (layout.type >= VK_MAX_MEMORY_TYPES) throw std::invalid_argument("Invalid swap memory type");
  const auto              buffer = SwapBufferInfo(layout.size);
  VmaAllocationCreateInfo allocation{};
  allocation.flags          = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
  allocation.memoryTypeBits = 1u << layout.type;
  allocation.requiredFlags  = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  VmaAllocationInfo info{};
  vulkan::ThrowIfVulkanError(
      vmaCreateBuffer(allocator_, &buffer, &allocation, &buffer_, &allocation_, &info),
      "vmaCreateBuffer (swap)");
  if (info.size != layout.capacity || info.memoryType != layout.type) {
    vmaDestroyBuffer(allocator_, buffer_, allocation_);
    throw std::runtime_error("Vulkan swap allocation differs from the planned layout");
  }
  charge_ = reservation.Commit();
}

VulkanSwapRange::~VulkanSwapRange() { vmaDestroyBuffer(allocator_, buffer_, allocation_); }
}  // namespace altraw
