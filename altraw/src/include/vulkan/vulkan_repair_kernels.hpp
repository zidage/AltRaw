//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <volk.h>

#include <array>
#include <cstdint>

#include "vulkan/vulkan_compute_pipeline_cache.hpp"

namespace altraw::vulkan::repair_kernels {

/// Scalar layouts shared with repair.slang. The iterative kernels use one grid per Z slice.
struct Grid {
  VkDeviceAddress coverage, correction, status;
  std::uint32_t   width, height;
  float           relaxation;
  std::uint32_t   reserved = 0;
};
struct Patch {
  Grid            grid;
  VkDeviceAddress points;
  std::uint32_t   count;
  float           radius;
  std::uint32_t   x, y, image_width, image_height;
  float           scale_x, scale_y, fraction_x, fraction_y;
  VkDeviceAddress tiles, output;
  std::uint32_t   source_x, source_y, before, reserved = 0;
};
struct Solve {
  VkDeviceAddress grids;
  std::uint32_t   color;
  std::uint32_t   reserved = 0;
};
struct Status {
  std::uint32_t        error, boundary;
  float                magnitude;
  std::array<float, 3> residual;
};
static_assert(sizeof(Grid) == 40 && sizeof(Patch) == 120 && sizeof(Solve) == 16 &&
              sizeof(Status) == 24);

/// The search reads the sensor and earlier patches directly. Offsets include every
/// fractional tap required by the eventual solve on this grid.
struct Search {
  VkDeviceAddress points, mask, candidates, tiles;
  std::uint32_t   count;
  float           radius;
  std::uint32_t   x, y, width, height, image_width, image_height;
  float           scale_x, scale_y;
};
struct Candidate {
  std::int32_t x, y;
  float        fraction_x, fraction_y, distance, score;
};
static_assert(sizeof(Search) == 72 && sizeof(Candidate) == 24);

/// Keep the image descriptors out of the inner loop.
enum Pass { Coverage, Difference, Sweep, Residual, Composite, Outline, Score };
[[nodiscard]] inline auto AllDescriptors() -> std::array<VulkanKernelDescriptor, 7> {
  constexpr auto image = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  return {{{"repair_coverage", {}, sizeof(Patch), {}},
           {"repair_difference", {{0, image}, {1, image}}, sizeof(Patch), {}},
           {"repair_sweep", {}, sizeof(Solve), {}},
           {"repair_residual", {}, sizeof(Solve), {}},
           {"repair_composite", {{0, image}, {1, image}, {2, image}}, sizeof(Patch), {}},
           {"repair_outline", {}, sizeof(Search), {}},
           {"repair_score", {{0, image}}, sizeof(Search), {}}}};
}

}  // namespace altraw::vulkan::repair_kernels
