//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/graph/repair_operation.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace altraw {
namespace {
using Json = nlohmann::json;

/// Check numeric range before narrowing JSON numbers to reference coordinates.
auto ReadScalar(const Json& value) -> float {
  if (!value.is_number()) {
    throw std::runtime_error("Repair coordinates and radius must be numbers");
  }
  const auto number = value.get<double>();
  if (!std::isfinite(number) || std::abs(number) > std::numeric_limits<float>::max()) {
    throw std::runtime_error("Repair number is outside the finite float range");
  }
  return static_cast<float>(number);
}

auto ReadPoint(const Json& value) -> Vector2 {
  if (!value.is_array() || value.size() != 2) {
    throw std::runtime_error("Repair point requires two coordinates");
  }
  return {ReadScalar(value[0]), ReadScalar(value[1])};
}

auto ReadMode(const Json& value) -> RepairMode {
  if (value == "heal") return RepairMode::Heal;
  if (value == "clone") return RepairMode::Clone;
  throw std::runtime_error("Unknown repair mode");
}

/// Allow clipping at the photo edges. Both untranslated and translated bounds must fit
/// RectI with a one-pixel boundary. Only resolved image geometry can establish support.
auto CheckedAxis(double low, double high, double radius, double offset) -> std::size_t {
  const double   first = std::floor(low + offset - radius) - 1;
  const double   end   = std::ceil(high + offset + radius) + 1;
  constexpr auto limit = std::numeric_limits<std::int32_t>::max();
  if (first < std::numeric_limits<std::int32_t>::min() || end > limit || end - first > limit) {
    throw std::runtime_error("Repair bounds exceed the reference coordinate range");
  }
  return static_cast<std::size_t>(end - first);
}

void ValidateExtent(std::span<const Vector2> target, float radius, Vector2 source) {
  if (!std::isfinite(radius) || radius <= 0) {
    throw std::runtime_error("Repair radius must be finite and positive");
  }
  if (!std::isfinite(source.x) || !std::isfinite(source.y) || source.x < 0 || source.y < 0) {
    throw std::runtime_error("Repair source requires finite nonnegative coordinates");
  }
  Vector2 low  = target.front();
  Vector2 high = low;
  for (const auto point : target) {
    if (!std::isfinite(point.x) || !std::isfinite(point.y)) {
      throw std::runtime_error("Repair target coordinates must be finite");
    }
    low.x  = std::min(low.x, point.x);
    low.y  = std::min(low.y, point.y);
    high.x = std::max(high.x, point.x);
    high.y = std::max(high.y, point.y);
  }
  for (const auto anchor : {target.front(), source}) {
    const auto width  = CheckedAxis(low.x, high.x, radius, double(anchor.x) - target.front().x);
    const auto height = CheckedAxis(low.y, high.y, radius, double(anchor.y) - target.front().y);
    if (width > std::numeric_limits<std::size_t>::max() / (4 * sizeof(float)) / height) {
      throw std::runtime_error("Repair RGBA patch byte count overflows");
    }
  }
}

void CheckCount(std::size_t count, std::size_t remaining) {
  if (count == 0 || count > remaining) {
    throw std::runtime_error("Invalid repair target point count");
  }
}

}  // namespace

RepairOperation::RepairOperation(std::string id, std::vector<Vector2> target, float radius,
                                 Vector2 source, RepairMode mode, bool enabled)
    : id_(std::move(id)), radius_(radius), source_(source), mode_(mode), enabled_(enabled) {
  if (id_.empty() || (mode != RepairMode::Heal && mode != RepairMode::Clone)) {
    throw std::runtime_error("Repair requires a nonempty ID and a known mode");
  }
  CheckCount(target.size(), kMaxRepairPoints);
  ValidateExtent(target, radius, source);
  target_ = std::make_shared<const std::vector<Vector2>>(std::move(target));
}

auto RepairOperation::FromSamples(std::string id, std::span<const BrushCanonicalSample> samples,
                                  Vector2 source, RepairMode mode) -> RepairOperation {
  CheckCount(samples.size(), kMaxRepairPoints);
  const float          radius = samples.front().radius;
  std::vector<Vector2> target;
  target.reserve(samples.size());
  for (const auto& sample : samples) {
    if (sample.radius != radius || sample.strength != 1 || sample.hardness != 1) {
      throw std::runtime_error("Repair samples require one radius and unit strength and hardness");
    }
    target.push_back({sample.local_x, sample.local_y});
  }
  return {std::move(id), std::move(target), radius, source, mode, true};
}

auto RepairOperation::ToJson() const -> Json {
  auto target = Json::array();
  for (const auto point : Target()) {
    target.push_back(Json::array({point.x, point.y}));
  }
  return {{"id", id_},
          {"target", std::move(target)},
          {"radius", radius_},
          {"source", {source_.x, source_.y}},
          {"mode", mode_ == RepairMode::Heal ? "heal" : "clone"},
          {"enabled", enabled_}};
}

auto RepairOperation::operator==(const RepairOperation& other) const -> bool {
  return id_ == other.id_ && radius_ == other.radius_ && source_ == other.source_ &&
         mode_ == other.mode_ && enabled_ == other.enabled_ &&
         (target_ == other.target_ || *target_ == *other.target_);
}

auto RepairOperation::FromJson(const Json& item, std::size_t remaining) -> RepairOperation {
  if (!item.is_object() || item.size() != 6 || !item.contains("id") || !item["id"].is_string() ||
      !item.contains("enabled") || !item["enabled"].is_boolean() || !item.contains("target") ||
      !item["target"].is_array() || !item.contains("source") || !item.contains("mode") ||
      !item.contains("radius")) {
    throw std::runtime_error("Invalid repair record");
  }
  const auto& id   = item["id"].get_ref<const std::string&>();
  const auto& path = item["target"];
  CheckCount(path.size(), remaining);
  std::vector<Vector2> target;
  target.reserve(path.size());
  for (const auto& point : path) {
    target.push_back(ReadPoint(point));
  }
  return RepairOperation(id, std::move(target), ReadScalar(item["radius"]),
                         ReadPoint(item["source"]), ReadMode(item["mode"]),
                         item["enabled"].get<bool>());
}

auto ReadRepairs(const Json& value) -> std::shared_ptr<const std::vector<RepairOperation>> {
  if (!value.is_array() || value.size() > kMaxRepairOperations) {
    throw std::runtime_error("Expected a bounded array of repairs");
  }
  if (value.empty()) return {};

  std::vector<RepairOperation> repairs;
  repairs.reserve(value.size());
  std::unordered_set<std::string_view> ids;
  std::size_t                          remaining = kMaxRepairPoints;
  for (const auto& item : value) {
    auto repair = RepairOperation::FromJson(item, remaining);
    remaining -= repair.Target().size();
    repairs.push_back(std::move(repair));
    if (!ids.insert(repairs.back().Id()).second) {
      throw std::runtime_error("Duplicate repair ID: " + std::string(repairs.back().Id()));
    }
  }
  return std::make_shared<const std::vector<RepairOperation>>(std::move(repairs));
}

}  // namespace altraw
