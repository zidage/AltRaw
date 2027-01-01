//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#ifdef HAVE_VULKAN

#include "edit/runtime/vulkan/vulkan_repair_reads.hpp"

#include <cstdint>
#include <stdexcept>

#include "edit/geometry/types.hpp"
#include "edit/runtime/texture_format.hpp"

namespace altraw {

auto ReadVulkanRepairPatches(VulkanRenderDevice& device, const ExecutionPlan& plan,
                             const RepairRead& read) -> VulkanRepairPatches {
  auto& workspace = device.Workspace();
  if (!workspace.IsRendering()) throw std::runtime_error("Repair reads require an open render");
  const auto* sensor = workspace.Images().Find(plan.sensor_linear_output);
  const auto  size   = plan.geometry.decoded_extent;
  if (!sensor || sensor->Empty() || sensor->Texture().Format() != TextureFormat::Rgba32f ||
      sensor->Texture().Width() != size.width || sensor->Texture().Height() != size.height)
    throw std::runtime_error("Repair reads require the post-Lens image on the decoded grid");

  for (const auto region : {read.target, read.source}) {
    if (region.x < 0 || region.y < 0 || region.width <= 0 || region.height <= 0 ||
        std::int64_t{region.x} + region.width > size.width ||
        std::int64_t{region.y} + region.height > size.height)
      throw std::runtime_error("Repair read outside the post-Lens image");
  }
  const auto acquire = [&](RectI region) {
    return workspace.Textures().Acquire({static_cast<std::uint32_t>(region.width),
                                         static_cast<std::uint32_t>(region.height),
                                         TextureFormat::Rgba32f});
  };
  VulkanRepairPatches patches{acquire(read.target), acquire(read.source)};
  auto&               backend = workspace.Device();
  backend.CopyTexture2DRegion(sensor->Texture(), read.target, patches.target.Texture(),
                              device.CommandContext());
  backend.CopyTexture2DRegion(sensor->Texture(), read.source, patches.source.Texture(),
                              device.CommandContext());
  return patches;
}

}  // namespace altraw

#endif  // HAVE_VULKAN
