//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "vulkan/vulkan_shared_frame_image.hpp"

#include <span>
#include <stdexcept>
#include <string>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// volk.h defines VK_NO_PROTOTYPES: the header gives the structures and the function types only.
#include <vulkan/vulkan_win32.h>
#elif defined(__linux__)
#include <unistd.h>
#endif

#include "vulkan/render_memory_manager.hpp"
#include "vulkan/vulkan_context.hpp"
#include "vulkan/vulkan_result.hpp"

#if defined(__APPLE__)
// After volk.h (vulkan_shared_frame_image.hpp): the VK_EXT_metal_objects structures.
#include <vulkan/vulkan_metal.h>
#endif

namespace altraw::vulkan {
namespace {

// The handle of the frame image memory that Qt Quick shares with the pipeline device.
#if defined(_WIN32)
constexpr auto kHandleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
#elif defined(__linux__)
constexpr auto kHandleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
#endif

auto FrameImageCreateInfo(std::uint32_t width, std::uint32_t height, const void* external)
    -> VkImageCreateInfo {
  VkImageCreateInfo info{};
  info.sType       = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  info.pNext       = external;
  info.imageType   = VK_IMAGE_TYPE_2D;
  info.format      = kFrameImageFormat;
  info.extent      = {width, height, 1};
  info.mipLevels   = 1;
  info.arrayLayers = 1;
  info.samples     = VK_SAMPLE_COUNT_1_BIT;
  info.tiling      = VK_IMAGE_TILING_OPTIMAL;
  info.usage       = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_SAMPLED_BIT;
  info.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
  info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  return info;
}

/// A dedicated viewport image bypasses VMA. Charge its physical allocation to the
/// enclosing render on this thread, just like a block allocated through VMA.
auto ReserveDisplayFrame(VulkanContext& context, VkDeviceSize bytes)
    -> RenderMemoryManager::Reservation {
  auto&                    manager = context.RenderMemory();
  VulkanBlockRequest       request("Display frame");
  const auto*              parent = request.Parent();
  const RenderMemoryDemand demand{manager.LocalHeap(), bytes};
  auto                     claim = manager.TryReserve(request.operation, std::span(&demand, 1),
                                  parent ? parent->frame.Pending() : nullptr);
  if (!claim.reservation) throw std::runtime_error(claim.Diagnostic());
  return std::move(claim.reservation);
}

/// Creates @ref VulkanSharedFrameImage::pipeline_image with @p create_next in its create info, and
/// binds it to a dedicated device-local allocation (memory priority 0.8 when the device has it).
/// On failure the caller destroys @p image.
void CreateBoundPipelineImage(VulkanContext& context, VulkanSharedFrameImage& image,
                              const void* create_next) {
  const auto&    pipeline        = context.PipelineDeviceFunctions();
  const VkDevice pipeline_device = context.PipelineQueue().device;
  const auto     create          = FrameImageCreateInfo(image.width, image.height, create_next);
  ThrowIfVulkanError(
      pipeline.vkCreateImage(pipeline_device, &create, nullptr, &image.pipeline_image),
      "vkCreateImage (frame image, pipeline device)");
  VkMemoryRequirements requirements{};
  pipeline.vkGetImageMemoryRequirements(pipeline_device, image.pipeline_image, &requirements);
  image.bytes = requirements.size;

  VkMemoryDedicatedAllocateInfo dedicated{};
  dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
  dedicated.image = image.pipeline_image;
  VkMemoryPriorityAllocateInfoEXT priority{};
  priority.sType    = VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT;
  priority.pNext    = &dedicated;
  priority.priority = 0.8F;
  VkMemoryAllocateInfo allocate{};
  allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  allocate.pNext = context.PipelineMemoryPriorityEnabled() ? static_cast<const void*>(&priority)
                                                           : static_cast<const void*>(&dedicated);
  allocate.allocationSize = requirements.size;
  allocate.memoryTypeIndex =
      context.FindMemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  auto claim = ReserveDisplayFrame(context, requirements.size);
  ThrowIfVulkanError(
      pipeline.vkAllocateMemory(pipeline_device, &allocate, nullptr, &image.pipeline_memory),
      "vkAllocateMemory (frame image, " + std::to_string(requirements.size) + " bytes)");
  image.charge = claim.Commit();
  ThrowIfVulkanError(
      pipeline.vkBindImageMemory(pipeline_device, image.pipeline_image, image.pipeline_memory, 0),
      "vkBindImageMemory (frame image, pipeline device)");
}

}  // namespace

auto CreateVulkanPipelineFrameImage(VulkanContext& context, std::uint32_t width,
                                    std::uint32_t height) -> VulkanSharedFrameImage {
  if (width == 0 || height == 0) {
    throw std::runtime_error("Vulkan frame image: the size is empty.");
  }
  VulkanSharedFrameImage image;
  image.width  = width;
  image.height = height;
  try {
    CreateBoundPipelineImage(context, image, nullptr);
  } catch (...) {
    DestroyVulkanSharedFrameImage(context, image);
    throw;
  }
  return image;
}

#if defined(_WIN32)
auto ImportDirect3DFrameImage(VulkanContext& context, void* texture_handle, std::uint32_t width,
                              std::uint32_t height) -> VulkanSharedFrameImage {
  if (!context.HasEditorDisplay()) {
    throw std::runtime_error("Vulkan frame image: the context has no editor display.");
  }
  if (width == 0 || height == 0) {
    throw std::runtime_error("Vulkan frame image: the size is empty.");
  }
  const auto&    pipeline          = context.PipelineDeviceFunctions();
  const VkDevice device            = context.PipelineQueue().device;
  const auto     handle_properties = reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(
      vkGetDeviceProcAddr(device, "vkGetMemoryWin32HandlePropertiesKHR"));
  if (handle_properties == nullptr) {
    throw std::runtime_error("Vulkan frame image: vkGetMemoryWin32HandlePropertiesKHR is absent.");
  }
  VulkanSharedFrameImage image;
  image.width  = width;
  image.height = height;
  try {
    VkExternalMemoryImageCreateInfo external{};
    external.sType       = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    external.handleTypes = kHandleType;
    const auto create    = FrameImageCreateInfo(width, height, &external);
    ThrowIfVulkanError(pipeline.vkCreateImage(device, &create, nullptr, &image.pipeline_image),
                       "vkCreateImage (Direct3D frame image)");
    VkMemoryRequirements requirements{};
    pipeline.vkGetImageMemoryRequirements(device, image.pipeline_image, &requirements);
    image.bytes = requirements.size;
    VkMemoryWin32HandlePropertiesKHR handle_info{};
    handle_info.sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR;
    ThrowIfVulkanError(handle_properties(device, kHandleType, texture_handle, &handle_info),
                       "vkGetMemoryWin32HandlePropertiesKHR (Direct3D frame image)");

    VkMemoryDedicatedAllocateInfo dedicated{};
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.image = image.pipeline_image;
    VkImportMemoryWin32HandleInfoKHR import_info{};
    import_info.sType      = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR;
    import_info.pNext      = &dedicated;
    import_info.handleType = kHandleType;
    import_info.handle     = texture_handle;
    VkMemoryAllocateInfo allocate{};
    allocate.sType          = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocate.pNext          = &import_info;
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex =
        context.FindMemoryType(requirements.memoryTypeBits & handle_info.memoryTypeBits,
                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    ThrowIfVulkanError(
        pipeline.vkAllocateMemory(device, &allocate, nullptr, &image.pipeline_memory),
        "vkAllocateMemory (Direct3D frame image, " + std::to_string(requirements.size) + " bytes)");
    ThrowIfVulkanError(
        pipeline.vkBindImageMemory(device, image.pipeline_image, image.pipeline_memory, 0),
        "vkBindImageMemory (Direct3D frame image)");
  } catch (...) {
    DestroyVulkanSharedFrameImage(context, image);
    throw;
  }
  return image;
}
#else
auto CreateVulkanSharedFrameImage(VulkanContext& context, std::uint32_t width, std::uint32_t height)
    -> VulkanSharedFrameImage {
  if (!context.HasEditorDisplay()) {
    throw std::runtime_error("Vulkan frame image: the context has no editor display.");
  }
  if (width == 0 || height == 0) {
    throw std::runtime_error("Vulkan frame image: the size is empty.");
  }
#if defined(__APPLE__)
  VulkanSharedFrameImage image;
  image.width  = width;
  image.height = height;
  try {
    // MoltenVK keeps the MTLTexture of an image exportable only when the create info asks for it.
    VkExportMetalObjectCreateInfoEXT export_texture{};
    export_texture.sType            = VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECT_CREATE_INFO_EXT;
    export_texture.exportObjectType = VK_EXPORT_METAL_OBJECT_TYPE_METAL_TEXTURE_BIT_EXT;
    CreateBoundPipelineImage(context, image, &export_texture);
    // MoltenVK creates the texture at the bind: the export comes after it.
    image.metal_texture = context.ExportMetalTexture(image.pipeline_image);
  } catch (...) {
    DestroyVulkanSharedFrameImage(context, image);
    throw;
  }
  return image;
#elif defined(__linux__)
  const auto&            pipeline        = context.PipelineDeviceFunctions();
  const auto&            display         = context.DisplayDeviceFunctions();
  const VkDevice         pipeline_device = context.PipelineQueue().device;
  const VkDevice         display_device  = context.DisplayQueue().device;
  VulkanSharedFrameImage image;
  image.width  = width;
  image.height = height;
  int handle   = -1;
  try {
    VkExternalMemoryImageCreateInfo external{};
    external.sType       = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    external.handleTypes = kHandleType;
    const auto create    = FrameImageCreateInfo(width, height, &external);

    ThrowIfVulkanError(
        pipeline.vkCreateImage(pipeline_device, &create, nullptr, &image.pipeline_image),
        "vkCreateImage (frame image, pipeline device)");
    VkMemoryRequirements requirements{};
    pipeline.vkGetImageMemoryRequirements(pipeline_device, image.pipeline_image, &requirements);
    image.bytes = requirements.size;

    VkMemoryDedicatedAllocateInfo dedicated{};
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.image = image.pipeline_image;
    VkMemoryPriorityAllocateInfoEXT priority{};
    priority.sType    = VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT;
    priority.pNext    = &dedicated;
    priority.priority = 0.8F;
    VkExportMemoryAllocateInfo export_info{};
    export_info.sType       = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
    export_info.pNext       = context.PipelineMemoryPriorityEnabled()
                                  ? static_cast<const void*>(&priority)
                                  : static_cast<const void*>(&dedicated);
    export_info.handleTypes = kHandleType;
    VkMemoryAllocateInfo allocate{};
    allocate.sType          = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocate.pNext          = &export_info;
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex =
        context.FindMemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    auto claim = ReserveDisplayFrame(context, requirements.size);
    ThrowIfVulkanError(
        pipeline.vkAllocateMemory(pipeline_device, &allocate, nullptr, &image.pipeline_memory),
        "vkAllocateMemory (frame image, " + std::to_string(requirements.size) + " bytes)");
    image.charge = claim.Commit();
    ThrowIfVulkanError(
        pipeline.vkBindImageMemory(pipeline_device, image.pipeline_image, image.pipeline_memory, 0),
        "vkBindImageMemory (frame image, pipeline device)");

    const auto get_handle = reinterpret_cast<PFN_vkGetMemoryFdKHR>(
        vkGetDeviceProcAddr(pipeline_device, "vkGetMemoryFdKHR"));
    if (get_handle == nullptr) {
      throw std::runtime_error("Vulkan frame image: vkGetMemoryFdKHR is absent.");
    }
    VkMemoryGetFdInfoKHR handle_info{};
    handle_info.sType      = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    handle_info.memory     = image.pipeline_memory;
    handle_info.handleType = kHandleType;
    ThrowIfVulkanError(get_handle(pipeline_device, &handle_info, &handle),
                       "vkGetMemoryFdKHR (frame image)");

    ThrowIfVulkanError(
        display.vkCreateImage(display_device, &create, nullptr, &image.display_image),
        "vkCreateImage (frame image, display device)");
    VkMemoryRequirements display_requirements{};
    display.vkGetImageMemoryRequirements(display_device, image.display_image,
                                         &display_requirements);
    VkMemoryDedicatedAllocateInfo display_dedicated{};
    display_dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    display_dedicated.image = image.display_image;
    VkImportMemoryFdInfoKHR import_info{};
    import_info.sType      = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
    import_info.pNext      = &display_dedicated;
    import_info.handleType = kHandleType;
    import_info.fd         = handle;
    VkMemoryAllocateInfo display_allocate{};
    display_allocate.sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    display_allocate.pNext           = &import_info;
    display_allocate.allocationSize  = display_requirements.size;
    display_allocate.memoryTypeIndex = context.FindMemoryType(display_requirements.memoryTypeBits,
                                                              VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    ThrowIfVulkanError(
        display.vkAllocateMemory(display_device, &display_allocate, nullptr, &image.display_memory),
        "vkAllocateMemory (frame image import, display device)");
    // An OPAQUE_FD import that succeeds takes the file descriptor: the application must not
    // close it.
    handle = -1;
    ThrowIfVulkanError(
        display.vkBindImageMemory(display_device, image.display_image, image.display_memory, 0),
        "vkBindImageMemory (frame image, display device)");
  } catch (...) {
    if (handle >= 0) {
      ::close(handle);
    }
    DestroyVulkanSharedFrameImage(context, image);
    throw;
  }
  return image;
#else
  throw std::runtime_error(
      "Vulkan frame image: the editor display is Windows, macOS, and Linux only.");
#endif
}
#endif

void DestroyVulkanSharedFrameImage(VulkanContext& context, VulkanSharedFrameImage& image) noexcept {
  const auto& pipeline = context.PipelineDeviceFunctions();
  const auto& display  = context.DisplayDeviceFunctions();
  if (image.display_image != VK_NULL_HANDLE) {
    display.vkDestroyImage(context.DisplayQueue().device, image.display_image, nullptr);
  }
  if (image.display_memory != VK_NULL_HANDLE) {
    display.vkFreeMemory(context.DisplayQueue().device, image.display_memory, nullptr);
  }
  if (image.pipeline_image != VK_NULL_HANDLE) {
    pipeline.vkDestroyImage(context.PipelineQueue().device, image.pipeline_image, nullptr);
  }
  if (image.pipeline_memory != VK_NULL_HANDLE) {
    pipeline.vkFreeMemory(context.PipelineQueue().device, image.pipeline_memory, nullptr);
  }
  image = {};
}

}  // namespace altraw::vulkan
