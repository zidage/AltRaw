//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <duckdb.h>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "edit/mask/brush_state.hpp"
#include "storage/store/mask_asset/mask_asset_store.hpp"

namespace altraw {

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

/// Immutable project objects on the connection and lock of a StorageSession.
class BrushStore {
 public:
  BrushStore(duckdb_connection conn, MaskAssetStore& assets) : conn_(conn), assets_(assets) {}

  /// Commit one effective release. Empty parent starts a mask. No change returns nullopt.
  /// Throws on malformed input, failed reuse or SQL failure and rolls back the release.
  auto PutStroke(std::string_view parent, Extent2D reference, const BrushStroke& stroke,
                 std::span<const BrushTile> changes, std::uint32_t side = 256)
      -> std::optional<std::string>;

  /// Read the selected index and its verified pixels without loading a stroke body.
  auto ReadRaster(std::string_view key) -> BrushRaster;
  /// Read and verify one immutable stroke for editing.
  auto ReadStroke(std::string_view tip) -> StoredBrushStroke;

  /// Validate live state graphs and add their referenced tiles to the shared asset set.
  auto Trace(const std::set<std::string>& states, std::set<MaskAssetKey>& assets)
      -> std::set<std::string>;
  /// Delete unreachable objects in the caller's transaction after Trace succeeds.
  void DeleteUnreferenced(const std::set<std::string>& live);

 private:
  auto              ReadObject(std::string_view key) -> BrushBytes;
  auto              PutObject(BrushBytes bytes) -> std::string;
  duckdb_connection conn_;
  MaskAssetStore&   assets_;
};
}  // namespace altraw
