//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "edit/geometry/types.hpp"
#include "edit/mask/brush_stroke.hpp"
#include "edit/mask/mask_asset.hpp"

namespace altraw {
using BrushBytes = std::vector<std::uint8_t>;
using BrushIndex = std::map<std::int32_t, std::string>;
enum class BrushIndexKind : std::uint8_t { Columns = 'C', Rows = 'R' };
inline constexpr std::size_t kMaxBrushObjectBytes = 25 * 1024 * 1024;

/// A selected release. Placement and Feather belong to the document.
struct BrushState {
  Extent2D      reference;
  Extent2D      raster;
  std::uint32_t side = 256;
  std::string   tip;
  std::string   root;
};

/// Signed tile slot and final full-size, unit-bounds pixels. All zero clears a slot.
struct BrushTile {
  std::int32_t x;
  std::int32_t y;
  MaskAsset    asset;
};

/// Selected sparse coverage. Equal tiles share one decoded asset.
struct BrushRaster {
  BrushState                         state;
  std::map<std::int32_t, BrushIndex> rows;
  std::vector<MaskAsset>             tiles;
};

/// Assemble the selected tiles on the canonical grid. Missing references are errors.
auto BrushRasterPixels(const BrushRaster& raster) -> BrushBytes;

/// Previous is empty only for the first stroke.
struct StoredBrushStroke {
  BrushStroke stroke;
  std::string previous;
};

/// Hash the complete typed record, including the version.
auto BrushObjectKey(std::span<const std::uint8_t> bytes) -> std::string;

/// Encode a validated immutable stroke. Throws on invalid fields or size.
auto EncodeBrushStroke(const BrushStroke& stroke, std::string_view previous) -> BrushBytes;
/// Check runs, counts and bounds before allocating samples.
auto DecodeBrushStroke(std::span<const std::uint8_t> bytes) -> StoredBrushStroke;
/// Validate the complete body without materializing the dabs. Return the previous tip.
auto PreviousBrushTip(std::span<const std::uint8_t> bytes) -> std::string;

/// Serialize sorted, signed positions and binary keys.
auto EncodeBrushIndex(BrushIndexKind kind, const BrushIndex& index) -> BrushBytes;
/// Reject duplicate or unordered positions, invalid sizes and wrong record types.
auto DecodeBrushIndex(BrushIndexKind kind, std::span<const std::uint8_t> bytes) -> BrushIndex;

/// Check the raster basis and encode a release.
auto EncodeBrushState(const BrushState& state) -> BrushBytes;
/// Reject unknown algorithms and inconsistent dimensions.
auto DecodeBrushState(std::span<const std::uint8_t> bytes) -> BrushState;
}  // namespace altraw
