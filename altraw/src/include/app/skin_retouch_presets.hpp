//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <cstddef>

#include "edit/operators/models/grade_skin_retouch_model.hpp"

namespace altraw {

/// Starting values for one grade. Documents and history store the values, never a preset index.
struct SkinRetouchPreset {
  const char*        name;
  SkinRetouchPayload values;
};

inline constexpr std::array<SkinRetouchPreset, 4> kSkinRetouchPresets = {{
    {"None", {}},
    {"Natural",
     {.smoothing             = 35,
      .texture               = 90,
      .hue_uniformity        = 8,
      .saturation_uniformity = 6,
      .shadow_softening      = 4}},
    {"Soft",
     {.mode                  = SkinRetouchMode::FrequencySeparation,
      .smoothing             = 85,
      .texture               = 35,
      .radius                = 12,
      .hue_uniformity        = 12,
      .saturation_uniformity = 10,
      .shadow_softening      = 8}},
    {"Even Skin Tone",
     {.radius = 12, .hue_uniformity = 32, .saturation_uniformity = 25, .shadow_softening = 8}},
}};

/// The index past the last preset denotes Custom. It cannot be applied as a preset.
[[nodiscard]] inline auto SkinRetouchPresetIndex(const SkinRetouchPayload& values) -> std::size_t {
  for (std::size_t i = 0; i < kSkinRetouchPresets.size(); ++i) {
    if (kSkinRetouchPresets[i].values == values) return i;
  }
  return kSkinRetouchPresets.size();
}

[[nodiscard]] inline auto SkinRetouchPresetName(const SkinRetouchPayload& values) -> const char* {
  const auto i = SkinRetouchPresetIndex(values);
  return i < kSkinRetouchPresets.size() ? kSkinRetouchPresets[i].name : "Custom";
}

}  // namespace altraw
