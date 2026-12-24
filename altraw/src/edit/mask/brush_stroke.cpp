//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/mask/brush_stroke.hpp"

#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>

namespace altraw {
namespace {

[[noreturn]] void FailStroke(std::string_view message) {
  throw std::runtime_error(std::string{message});
}

void ValidateSampleEncoding(const BrushCanonicalSample& sample) {
  try {
    ValidateBrushCanonicalSample(sample);
  } catch (const std::invalid_argument& ex) {
    FailStroke(ex.what());
  }
}

}  // namespace

auto operator==(const BrushStroke& lhs, const BrushStroke& rhs) -> bool {
  if (lhs.id != rhs.id || lhs.mode != rhs.mode) {
    return false;
  }
  const auto lhs_empty = lhs.samples == nullptr || lhs.samples->empty();
  const auto rhs_empty = rhs.samples == nullptr || rhs.samples->empty();
  if (lhs_empty && rhs_empty) {
    return true;
  }
  if (lhs_empty || rhs_empty) {
    return false;
  }
  return *lhs.samples == *rhs.samples;
}

void ValidateBrushStroke(const BrushStroke& stroke) {
  if (stroke.id.Empty()) {
    FailStroke("StrokeId must not be empty");
  }
  if (stroke.mode != BrushStrokeMode::Paint && stroke.mode != BrushStrokeMode::Erase) {
    FailStroke("stroke mode must be paint or erase");
  }
  if (stroke.samples == nullptr || stroke.samples->empty()) {
    FailStroke("stroke samples must not be empty");
  }
  for (const auto& sample : *stroke.samples) {
    ValidateSampleEncoding(sample);
  }
}

void ValidateBrushStrokeList(std::span<const BrushStroke> strokes) {
  std::unordered_set<std::string> seen;
  seen.reserve(strokes.size());
  for (const auto& stroke : strokes) {
    ValidateBrushStroke(stroke);
    if (!seen.insert(std::string{stroke.id.Value()}).second) {
      FailStroke("Duplicate StrokeId: " + std::string{stroke.id.Value()});
    }
  }
}

auto MakeBrushStroke(StrokeId id, BrushStrokeMode mode, std::vector<BrushCanonicalSample> samples)
    -> BrushStroke {
  BrushStroke stroke;
  stroke.id   = std::move(id);
  stroke.mode = mode;
  if (samples.empty()) {
    FailStroke("stroke samples must not be empty");
  }
  for (const auto& sample : samples) {
    ValidateSampleEncoding(sample);
  }
  stroke.samples = std::make_shared<const std::vector<BrushCanonicalSample>>(std::move(samples));
  ValidateBrushStroke(stroke);
  return stroke;
}

}  // namespace altraw
