//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <duckdb.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "edit/mask/brush_state.hpp"
#include "edit/mask/brush_transfer.hpp"
#include "storage/store/mask_asset/mask_asset_store.hpp"

namespace altraw {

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
  /// Reuse verified tiles of an exclusively held raster. Return the number of new asset reads.
  /// A failed read leaves the previous raster intact.
  auto Checkout(std::string_view key, BrushRaster& resident) -> std::size_t;
  /// Read the coordinate basis without loading tiles or stroke bodies.
  auto Reference(std::string_view key) -> Extent2D;
  /// Read only the raster index key. An absent mask has the empty row index.
  auto CoverageRoot(std::string_view key) -> std::string;
  /// Check a directly referenced tip without replaying previous samples.
  void CheckTip(std::string_view key);
  /// Read and verify one immutable stroke for editing.
  auto ReadStroke(std::string_view tip) -> StoredBrushStroke;

  /// Collect all selected dependencies under this session's lock.
  auto Collect(const std::set<std::string>& states) -> BrushTransfer;
  /// Store a complete transfer in one transaction. Conflicting records abort the write.
  void Import(const BrushTransfer& transfer, const std::set<std::string>& states);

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
