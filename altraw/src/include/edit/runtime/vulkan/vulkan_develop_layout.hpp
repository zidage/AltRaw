//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>

#include "decoders/processor/nn/demosaicnet_preprocess_common.hpp"
#include "decoders/processor/nn/demosaicnet_specs.hpp"
#include "decoders/processor/nn/vulkan_demosaicnet.hpp"
#include "decoders/processor/operators/gpu/vulkan_raw_encode.hpp"
#include "edit/input/prepared_raw_input.hpp"

namespace altraw::develop_layout {
/// The parameter records of one Develop share one buffer; each record starts at a multiple of this.
inline constexpr std::size_t kParameterRecordAlignment = 256;

inline constexpr auto        AlignUp(std::size_t value, std::size_t alignment) -> std::size_t {
  return (value + alignment - 1) / alignment * alignment;
}

inline constexpr auto kXTransOffset =
    AlignUp(vulkan::raw::kToLinearRefParameterBytes, kParameterRecordAlignment);
inline constexpr auto kCfaParameters =
    kXTransOffset + AlignUp(vulkan::raw::kXTransParameterBytes, kParameterRecordAlignment);

/// The scratch size from which a stage completes the recorded work before the next stage.
inline constexpr std::size_t kStageScratchBytes = std::size_t{256} << 20;

inline auto CropOrFull(const PreparedRawInput& input, std::uint32_t width, std::uint32_t height)
    -> RectI {
  if (input.demosaic_output_crop.width > 0 && input.demosaic_output_crop.height > 0) {
    return input.demosaic_output_crop;
  }
  return RectI{0, 0, static_cast<std::int32_t>(width), static_cast<std::int32_t>(height)};
}

inline auto PlaneBytes(std::uint32_t width, std::uint32_t height) -> std::size_t {
  return static_cast<std::size_t>(width) * height * sizeof(float);
}

/// The Neural Engine demosaic of a CFA input: the aligned lattice and the model variant.
struct NeuralRequest {
  NeuralAlignedGeometry    geometry;
  VulkanDemosaicNetVariant variant = VulkanDemosaicNetVariant::Bayer;
};

/// The checks of the Neural Engine method (the OpenCL `EncodeNeural` checks, before a command).
inline auto RequireNeuralRequest(const PreparedRawInput& input) -> NeuralRequest {
  const bool xtrans = input.cfa_pattern.kind == RawCfaKind::XTrans6x6;
  const int  min_spatial =
      xtrans ? DemosaicNetXTransSpec::kMinSpatial : DemosaicNetBayerSpec::kMinSpatial;
  std::string error;
  const auto  geometry =
      ComputeNeuralAlignedGeometry(input.cfa_pattern, static_cast<int>(input.host_extent.width),
                                   static_cast<int>(input.host_extent.height), min_spatial, &error);
  if (!geometry.has_value()) {
    throw std::runtime_error("ExecuteVulkanDevelop: Neural Engine preprocess failed: " + error);
  }
  const RectI crop = input.neural_output_crop;
  if (crop.width <= 0 || crop.height <= 0 || crop.x < 0 || crop.y < 0 ||
      crop.x > geometry->aligned_width - crop.width ||
      crop.y > geometry->aligned_height - crop.height) {
    throw std::runtime_error(
        "ExecuteVulkanDevelop: Neural Engine output crop is outside the aligned CFA");
  }
  return {.geometry = *geometry,
          .variant  = xtrans ? VulkanDemosaicNetVariant::XTrans : VulkanDemosaicNetVariant::Bayer};
}

}  // namespace altraw::develop_layout
