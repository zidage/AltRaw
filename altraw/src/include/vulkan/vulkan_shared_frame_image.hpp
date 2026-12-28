//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>

// clang-format off
#include <volk.h>
// clang-format on

#include "vulkan/vulkan_context.hpp"

namespace altraw::vulkan {

/// The format of a frame image. A display has 8 or 10 bits for each channel, and the values
/// are display-encoded: the 11-bit precision of a half float is above both, with values outside
/// [0, 1] kept. The image has half the memory and the transfer of the RGBA32F render result.
/// Vulkan requires sampling, linear filtering, and blits of this format on every device.
inline constexpr VkFormat kFrameImageFormat = VK_FORMAT_R16G16B16A16_SFLOAT;

/**
 * @brief One RGBA16F frame image of the editor viewport (plan section 4.2).
 *
 * Windows (#1653): the pipeline image only, on the memory of a Direct3D 11 texture of Qt Quick
 * (`ImportDirect3DFrameImage`, zero copy).
 *
 * macOS (phase VK24): the pipeline image only, with a dedicated allocation, and its Metal texture
 * (`VK_EXT_metal_objects`), which Qt Quick on Metal imports (zero copy).
 *
 * Linux (phase VK18): an image of the pipeline device and an image of the display device on the
 * same memory. The pipeline image has a dedicated allocation exported as
 * `VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT`; the display image has the same create info and
 * is bound to the imported memory (zero copy). @ref display_image and @ref display_memory are empty
 * on the other platforms.
 *
 * The images have the format @ref kFrameImageFormat, `TRANSFER_DST`, `TRANSFER_SRC`, and `SAMPLED`
 * usage and start in `VK_IMAGE_LAYOUT_UNDEFINED`.
 */
struct VulkanSharedFrameImage {
  VkImage        pipeline_image  = VK_NULL_HANDLE;
  VkDeviceMemory pipeline_memory = VK_NULL_HANDLE;
  VkImage        display_image   = VK_NULL_HANDLE;
  VkDeviceMemory display_memory  = VK_NULL_HANDLE;
  /// macOS: the `id<MTLTexture>` of @ref pipeline_image (not retained; valid with the image).
  void*          metal_texture   = nullptr;
  std::uint32_t  width           = 0;
  std::uint32_t  height          = 0;
  VkDeviceSize   bytes           = 0;
  RenderMemoryManager::Allocation charge;
};

#if defined(_WIN32)
/**
 * @brief Imports a Direct3D 11 texture of Qt Quick as a frame image of the pipeline device (#1653).
 *
 * @param texture_handle The NT handle of `IDXGIResource1::CreateSharedHandle` of a texture of
 *        @p width x @p height, one mip level, and `DXGI_FORMAT_R16G16B16A16_FLOAT`. The caller
 *        closes the handle after the call. The image keeps the memory of the texture alive.
 * @pre `context.HasEditorDisplay()`, and the texture is on the adapter with the LUID of
 *      `VulkanContext::Capabilities()`.
 * @throws std::runtime_error Without the editor display or for an empty size. @throws VulkanError
 *         When a Vulkan call fails; every object that the call created is destroyed.
 */
[[nodiscard]] auto ImportDirect3DFrameImage(VulkanContext& context, void* texture_handle,
                                            std::uint32_t width, std::uint32_t height)
    -> VulkanSharedFrameImage;
#else
/**
 * @brief Creates a frame image of @p width x @p height for the editor display of @p context
 * (macOS and Linux).
 *
 * The pipeline allocation has memory priority 0.8 when the device has `VK_EXT_memory_priority`
 * (plan section 4.2: the frame image ring).
 * @pre `context.HasEditorDisplay()`.
 * @throws std::runtime_error Without the editor display. @throws VulkanError When a Vulkan call
 *         fails; every object that the call created is destroyed.
 */
[[nodiscard]] auto CreateVulkanSharedFrameImage(VulkanContext& context, std::uint32_t width,
                                                std::uint32_t height) -> VulkanSharedFrameImage;
#endif

/**
 * @brief Creates a frame image of @p width x @p height on the pipeline device only, for a frame
 * target that no display reads: the headless automation host (#1292). The image has the usage and
 * the start layout of the images of the display, a dedicated device-local allocation, no
 * external memory, and no Metal texture. @ref VulkanSharedFrameImage::display_image stays empty.
 * The context needs no editor display.
 * @throws std::runtime_error For an empty size. @throws VulkanError When a Vulkan call fails;
 *         every object that the call created is destroyed.
 */
[[nodiscard]] auto CreateVulkanPipelineFrameImage(VulkanContext& context, std::uint32_t width,
                                                  std::uint32_t height) -> VulkanSharedFrameImage;

/// Destroys the images and the allocations of @p image. @pre No device and no Metal command
/// buffer uses them.
void DestroyVulkanSharedFrameImage(VulkanContext& context, VulkanSharedFrameImage& image) noexcept;

}  // namespace altraw::vulkan
