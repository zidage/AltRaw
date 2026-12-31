//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <string_view>

#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/operators/models/operator_model_base.hpp"
#include "json.hpp"

namespace altraw {

enum class SkinRetouchMode : std::uint32_t { NeutralGray, FrequencySeparation };

/// One Color Grade's complete settings. Radius is in source pixels, other numbers are percentages.
struct SkinRetouchPayload {
  SkinRetouchMode    mode                  = SkinRetouchMode::NeutralGray;
  float              smoothing             = 0;
  float              texture               = 72;
  float              radius                = 8;
  float              hue_uniformity        = 0;
  float              saturation_uniformity = 0;
  float              shadow_softening      = 0;
  float              rosiness              = 0;
  float              brightness            = 0;

  /// Mode, texture and radius alone change no pixels.
  [[nodiscard]] auto Active() const -> bool {
    return smoothing != 0 || hue_uniformity != 0 || saturation_uniformity != 0 ||
           shadow_softening != 0 || rosiness != 0 || brightness != 0;
  }

  auto operator==(const SkinRetouchPayload&) const -> bool = default;
};

enum class SkinRetouchDirty : std::uint32_t {
  Mode                 = 1U,
  Smoothing            = 1U << 1,
  Texture              = 1U << 2,
  Radius               = 1U << 3,
  HueUniformity        = 1U << 4,
  SaturationUniformity = 1U << 5,
  ShadowSoftening      = 1U << 6,
  Rosiness             = 1U << 7,
  Brightness           = 1U << 8,
  All = Mode | Smoothing | Texture | Radius | HueUniformity | SaturationUniformity |
        ShadowSoftening | Rosiness | Brightness,
};

/// Parse a complete record. Reject missing, unknown or invalid fields before narrowing to float.
[[nodiscard]] auto          ParseSkinRetouch(const nlohmann::json& json) -> SkinRetouchPayload;

/// One supplied adjustment per grade. Only the exact defaults can be omitted on save.
class GradeSkinRetouchModel final
    : public OperatorModelBase<GradeSkinRetouchModel, SkinRetouchPayload, SkinRetouchDirty> {
 public:
  static auto TypeId() -> const OperatorTypeId& { return type_ids::GradeSkinRetouch(); }
  static constexpr std::string_view kInstanceSuffix = "grade_skin_retouch";

  /// Read a control under the model lock. Mode is its numeric index. Unknown keys throw.
  [[nodiscard]] auto                ControlValue(std::string_view key) const -> float;
  /// Change one field under the model lock. Invalid keys or values throw before mutation.
  void                              SetControlValue(std::string_view key, float value);

  /// Replace all fields under one lock. Invalid input throws before any value or stamp changes.
  void                              ApplyUpdate(const SkinRetouchPayload& values);
  [[nodiscard]] auto                IsDefault() const -> bool override;
  [[nodiscard]] auto                ToJson() const -> nlohmann::json override;
  void                              LoadJson(const nlohmann::json& json) override;
};

}  // namespace altraw
