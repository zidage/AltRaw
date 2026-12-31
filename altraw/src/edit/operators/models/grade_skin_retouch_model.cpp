//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/operators/models/grade_skin_retouch_model.hpp"

#include <cmath>
#include <iterator>
#include <stdexcept>
#include <string>

namespace altraw {
namespace {

struct Field {
  const char* key;
  float SkinRetouchPayload::* member;
  SkinRetouchDirty            bit;
  double                      minimum = 0;
  double                      maximum = 100;

  /// Check the original numeric value, including JSON doubles just outside the limits.
  void                        Validate(double value) const {
    if (!std::isfinite(value) || value < minimum || value > maximum) {
      throw std::invalid_argument(std::string{"Skin Retouch: invalid "} + key);
    }
  }
};

constexpr Field kFields[] = {
    {"smoothing", &SkinRetouchPayload::smoothing, SkinRetouchDirty::Smoothing},
    {"texture", &SkinRetouchPayload::texture, SkinRetouchDirty::Texture},
    {"radius", &SkinRetouchPayload::radius, SkinRetouchDirty::Radius, 1.5, 64},
    {"hue_uniformity", &SkinRetouchPayload::hue_uniformity, SkinRetouchDirty::HueUniformity},
    {"saturation_uniformity", &SkinRetouchPayload::saturation_uniformity,
     SkinRetouchDirty::SaturationUniformity},
    {"shadow_softening", &SkinRetouchPayload::shadow_softening, SkinRetouchDirty::ShadowSoftening},
    {"rosiness", &SkinRetouchPayload::rosiness, SkinRetouchDirty::Rosiness},
    {"brightness", &SkinRetouchPayload::brightness, SkinRetouchDirty::Brightness, -100},
};

/// Stable names shared by checkpoints and edit history.
auto ModeName(SkinRetouchMode mode) -> const char* {
  switch (mode) {
    case SkinRetouchMode::NeutralGray:
      return "neutral_gray";
    case SkinRetouchMode::FrequencySeparation:
      return "frequency_separation";
  }
  throw std::invalid_argument("Skin Retouch: invalid mode");
}

}  // namespace

auto ParseSkinRetouch(const nlohmann::json& json) -> SkinRetouchPayload {
  if (!json.is_object() || json.size() != std::size(kFields) + 1 || !json.contains("mode")) {
    throw std::invalid_argument("Skin Retouch requires one mode and eight numeric fields");
  }
  SkinRetouchPayload values;
  const auto&        mode = json.at("mode");
  if (mode == ModeName(SkinRetouchMode::FrequencySeparation)) {
    values.mode = SkinRetouchMode::FrequencySeparation;
  } else if (mode != ModeName(SkinRetouchMode::NeutralGray)) {
    throw std::invalid_argument("Skin Retouch: invalid mode");
  }
  for (const auto& field : kFields) {
    const auto it = json.find(field.key);
    if (it == json.end() || !it->is_number()) {
      throw std::invalid_argument(std::string{"Skin Retouch requires a number for "} + field.key);
    }
    const double value = it->get<double>();
    field.Validate(value);
    values.*field.member = static_cast<float>(value);
  }
  return values;
}

void GradeSkinRetouchModel::ApplyUpdate(const SkinRetouchPayload& values) {
  ModeName(values.mode);
  for (const auto& field : kFields) field.Validate(values.*field.member);
  MutateWithDirtyFields([&](SkinRetouchPayload& current) {
    DirtyFieldMask changes;
    if (current.mode != values.mode) changes |= SkinRetouchDirty::Mode;
    for (const auto& field : kFields) {
      if (current.*field.member != values.*field.member) changes |= field.bit;
    }
    if (changes.Any()) current = values;
    return changes;
  });
}

auto GradeSkinRetouchModel::IsDefault() const -> bool {
  return Read([](const SkinRetouchPayload& values) { return values == SkinRetouchPayload{}; });
}

auto GradeSkinRetouchModel::ToJson() const -> nlohmann::json {
  return Read([](const SkinRetouchPayload& values) {
    nlohmann::json json{{"mode", ModeName(values.mode)}};
    for (const auto& field : kFields) json[field.key] = values.*field.member;
    return json;
  });
}

void GradeSkinRetouchModel::LoadJson(const nlohmann::json& json) {
  ApplyUpdate(ParseSkinRetouch(json));
}

}  // namespace altraw
