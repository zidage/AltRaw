//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "edit/geometry/types.hpp"
#include "edit/mask/brush_raster_encoding.hpp"
#include "json.hpp"

namespace altraw {

enum class RepairMode { Heal, Clone };

/// Bound the number of operations and the combined target storage before allocating paths.
inline constexpr std::size_t kMaxRepairOperations = 65536;
inline constexpr std::size_t kMaxRepairPoints     = 1 << 20;

/// One repair in full-image reference pixels. Copies share the immutable target path.
/// The source corresponds to the first target point. All other points use the same offset.
class RepairOperation {
 public:
  /// Take ownership of a nonempty path. Reject invalid identity, mode or reference bounds.
  RepairOperation(std::string id, std::vector<Vector2> target, float radius, Vector2 source,
                  RepairMode mode, bool enabled);

  /// Convert untranslated Paint samples with constant radius and unit strength and hardness.
  /// Reject inconsistent samples before constructing the repair. Retain only their positions.
  [[nodiscard]] static auto FromSamples(std::string                           id,
                                        std::span<const BrushCanonicalSample> samples,
                                        Vector2 source, RepairMode mode) -> RepairOperation;

  [[nodiscard]] auto        Id() const -> std::string_view { return id_; }
  [[nodiscard]] auto        Target() const -> std::span<const Vector2> { return *target_; }
  [[nodiscard]] auto        Radius() const -> float { return radius_; }
  [[nodiscard]] auto        Source() const -> Vector2 { return source_; }
  [[nodiscard]] auto        Mode() const -> RepairMode { return mode_; }
  [[nodiscard]] auto        Enabled() const -> bool { return enabled_; }

  /// Compare all saved values, including the ordered points of independently decoded paths.
  [[nodiscard]] auto        operator==(const RepairOperation& other) const -> bool;

  /// Decode one operation within the remaining document point budget.
  [[nodiscard]] static auto FromJson(const nlohmann::json& item,
                                     std::size_t remaining = kMaxRepairPoints) -> RepairOperation;

  /// Encode the chosen source and ordered positions without any Brush or search state.
  [[nodiscard]] auto        ToJson() const -> nlohmann::json;

 private:
  std::string                                 id_;
  std::shared_ptr<const std::vector<Vector2>> target_;
  float                                       radius_;
  Vector2                                     source_;
  RepairMode                                  mode_;
  bool                                        enabled_;
};

/// Read the complete array in evaluation order. Throw on malformed data or repeated IDs.
/// The returned immutable list can be shared by the document and its frozen readers.
[[nodiscard]] auto ReadRepairs(const nlohmann::json& value)
    -> std::shared_ptr<const std::vector<RepairOperation>>;

}  // namespace altraw
