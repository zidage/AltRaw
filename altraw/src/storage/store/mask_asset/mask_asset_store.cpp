//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "storage/store/mask_asset/mask_asset_store.hpp"

#include <zlib.h>
#ifdef ALCEDO_ENABLE_BRUSH_MASK
#include "storage/store/brush/brush_store.hpp"
#endif

#include <algorithm>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "storage/mapper/duckorm/duckdb_expr.hpp"
#include "storage/mapper/duckorm/duckdb_orm.hpp"
#include "storage/mapper/duckorm/duckdb_statement.hpp"

namespace altraw {
namespace {

constexpr std::size_t kBatchSize = 32;
constexpr const char* kInsert =
    "INSERT INTO MaskAsset (asset_key, format_version, width, height, bounds_x, bounds_y, "
    "bounds_w, bounds_h, pixel_byte_count, codec, data) VALUES ";

constexpr const char* kListKeysSql = "SELECT asset_key FROM MaskAsset ORDER BY asset_key;";

constexpr const char* kDeleteSql   = "DELETE FROM MaskAsset WHERE asset_key = ?;";

/// Column order of the batched read.
struct MaskAssetRow {
  std::string               key;
  std::int32_t              format_version   = 0;
  std::int32_t              width            = 0;
  std::int32_t              height           = 0;
  float                     bounds_x         = 0.0F;
  float                     bounds_y         = 0.0F;
  float                     bounds_w         = 0.0F;
  float                     bounds_h         = 0.0F;
  std::int64_t              pixel_byte_count = 0;
  std::string               codec;
  std::vector<std::uint8_t> data;

  using Columns =
      duckorm::RowColumns<&MaskAssetRow::key, &MaskAssetRow::format_version, &MaskAssetRow::width,
                          &MaskAssetRow::height, &MaskAssetRow::bounds_x, &MaskAssetRow::bounds_y,
                          &MaskAssetRow::bounds_w, &MaskAssetRow::bounds_h,
                          &MaskAssetRow::pixel_byte_count, &MaskAssetRow::codec,
                          &MaskAssetRow::data>;
};

struct MaskAssetKeyRow {
  std::string asset_key;

  using Columns = duckorm::RowColumns<&MaskAssetKeyRow::asset_key>;
};

[[noreturn]] void FailCorrupt(const MaskAssetKey& key, std::string_view reason) {
  throw std::runtime_error("Mask asset " + std::string{key.Value()} +
                           " is corrupt: " + std::string{reason});
}

auto Compress(std::span<const std::uint8_t> pixels) -> std::vector<std::uint8_t> {
  if (pixels.size() > std::numeric_limits<uLong>::max()) {
    throw std::runtime_error("MaskAssetStore: the raster is too large for zlib");
  }
  const auto                source_size = static_cast<uLong>(pixels.size());
  uLongf                    packed_size = compressBound(source_size);
  std::vector<std::uint8_t> packed(packed_size);
  const int                 status =
      compress2(packed.data(), &packed_size, pixels.data(), source_size, Z_DEFAULT_COMPRESSION);
  if (status != Z_OK) {
    throw std::runtime_error("MaskAssetStore: zlib compression failed with status " +
                             std::to_string(status));
  }
  packed.resize(packed_size);
  return packed;
}

void ValidateInput(const MaskAsset& asset) {
  try {
    ValidateMaskAsset(asset);
  } catch (const std::exception& error) {
    throw std::runtime_error(std::string{"MaskAssetStore: invalid Mask asset: "} + error.what());
  }
  if (MakeMaskAssetKey(asset.descriptor, asset.pixels) != asset.key) {
    throw std::runtime_error("MaskAssetStore: Mask asset key " + std::string{asset.key.Value()} +
                             " does not match its pixels");
  }
}

void AppendAsset(duckorm::SqlFragment& put, const MaskAsset& asset) {
  const auto& bounds = asset.descriptor.reference_bounds;
  if (!put.binds_.empty()) put.sql_ += ",";
  put.sql_ += "(?,?,?,?,?,?,?,?,?,?,?)";
  put.binds_.emplace_back(std::string{asset.key.Value()});
  put.binds_.emplace_back(static_cast<std::int64_t>(kMaskAssetFormatVersion));
  put.binds_.emplace_back(static_cast<std::int64_t>(asset.descriptor.extent.width));
  put.binds_.emplace_back(static_cast<std::int64_t>(asset.descriptor.extent.height));
  for (float f : {bounds.x, bounds.y, bounds.w, bounds.h})
    put.binds_.emplace_back(static_cast<double>(f));
  put.binds_.emplace_back(static_cast<std::int64_t>(asset.pixels.size()));
  put.binds_.emplace_back(std::string{kMaskAssetZlibCodec});
  put.binds_.emplace_back(Compress(asset.pixels));
}

auto DecodeAsset(const MaskAssetRow& row) -> MaskAsset {
  const MaskAssetKey key{row.key};
  if (row.format_version != static_cast<std::int32_t>(kMaskAssetFormatVersion)) {
    FailCorrupt(key, "unsupported format version");
  }
  if (row.codec != kMaskAssetZlibCodec) {
    FailCorrupt(key, "unsupported codec");
  }
  const auto width      = row.width;
  const auto height     = row.height;
  const auto byte_count = row.pixel_byte_count;
  if (width < 1 || height < 1 || width > static_cast<std::int32_t>(kMaximumRasterMaskAxis) ||
      height > static_cast<std::int32_t>(kMaximumRasterMaskAxis) ||
      byte_count != static_cast<std::int64_t>(width) * height) {
    FailCorrupt(key, "dimensions do not match the byte count");
  }
  MaskAsset asset;
  asset.key = key;
  asset.descriptor.extent =
      Extent2D{static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height)};
  asset.descriptor.reference_bounds =
      NormalizedRect{row.bounds_x, row.bounds_y, row.bounds_w, row.bounds_h};
  asset.pixels.resize(static_cast<std::size_t>(byte_count));
  uLongf    pixel_size = static_cast<uLongf>(asset.pixels.size());
  uLong     packed_size = static_cast<uLong>(row.data.size());
  const int status = uncompress2(asset.pixels.data(), &pixel_size, row.data.data(), &packed_size);
  if (status == Z_OK && packed_size != row.data.size())
    FailCorrupt(key, "trailing compressed data");
  if (status != Z_OK) {
    FailCorrupt(key, "zlib data cannot be inflated (status " + std::to_string(status) + ")");
  }
  if (pixel_size != asset.pixels.size()) {
    FailCorrupt(key, "byte count mismatch");
  }
  try {
    ValidateMaskAssetPixels(asset.descriptor, asset.pixels);
  } catch (const std::invalid_argument& e) {
    FailCorrupt(key, e.what());
  }
  if (MakeMaskAssetKey(asset.descriptor, asset.pixels) != key) {
    FailCorrupt(key, "key mismatch");
  }
  return asset;
}

auto ReadExisting(duckdb_connection conn, std::span<const MaskAssetKey> keys)
    -> std::vector<MaskAsset> {
  // Reject an oversized stream before DuckORM copies the BLOB.
  const auto max_size =
      compressBound(static_cast<uLong>(kMaximumRasterMaskAxis) * kMaximumRasterMaskAxis);
  duckorm::SqlFragment sql{
      "SELECT asset_key,format_version,width,height,bounds_x,bounds_y,bounds_w,bounds_h,"
      "pixel_byte_count,codec,CASE WHEN octet_length(data)<=? THEN data ELSE ''::BLOB END "
      "FROM MaskAsset WHERE asset_key IN (",
      {static_cast<std::int64_t>(max_size)}};
  for (const auto& key : keys) {
    if (sql.binds_.size() > 1) sql.sql_ += ",";
    sql.append(duckorm::expr::param(std::string{key.Value()}));
  }
  sql.sql_ += ")";
  std::vector<MaskAsset> result;
  for (const auto& row : duckorm::query<MaskAssetRow>(conn, sql))
    result.push_back(DecodeAsset(row));
  return result;
}
}  // namespace

auto MaskAssetStore::Put(const MaskAsset& asset) -> bool {
  ValidateInput(asset);
  duckorm::SqlFragment put{kInsert, {}};
  AppendAsset(put, asset);
  put.sql_ += " ON CONFLICT (asset_key) DO NOTHING";
  if (duckorm::execute_count(conn_, put)) return true;
  (void)Read(asset.key);
  return false;
}

void MaskAssetStore::PutMany(std::span<const MaskAsset* const> assets) {
  while (!assets.empty()) {
    const auto batch = assets.first(std::min(assets.size(), kBatchSize));
    assets           = assets.subspan(batch.size());
    std::map<MaskAssetKey, const MaskAsset*> missing;
    std::vector<MaskAssetKey>                keys;
    for (const auto* asset : batch) {
      if (!asset) throw std::invalid_argument("Missing Mask asset input");
      ValidateInput(*asset);
      if (missing.emplace(asset->key, asset).second) keys.push_back(asset->key);
    }
    for (const auto& asset : ReadExisting(conn_, keys)) {
      const auto& input = *missing.at(asset.key);
      if (input.descriptor != asset.descriptor || input.pixels != asset.pixels)
        FailCorrupt(asset.key, "conflicting asset");
      missing.erase(asset.key);
    }
    if (missing.empty()) continue;
    duckorm::SqlFragment put{kInsert, {}};
    for (const auto& [key, asset] : missing) AppendAsset(put, *asset);
    duckorm::execute(conn_, put);
  }
}

auto MaskAssetStore::ReadMany(std::span<const MaskAssetKey> keys) -> std::vector<MaskAsset> {
  std::vector<MaskAsset> assets;
  while (!keys.empty()) {
    const auto batch = keys.first(std::min(keys.size(), kBatchSize));
    keys             = keys.subspan(batch.size());
    std::set<MaskAssetKey> missing(batch.begin(), batch.end());
    for (auto& asset : ReadExisting(conn_, batch)) {
      missing.erase(asset.key);
      assets.push_back(std::move(asset));
    }
    if (!missing.empty())
      throw std::runtime_error("Mask asset " + std::string{missing.begin()->Value()} +
                               " is missing from the project");
  }
  return assets;
}

auto MaskAssetStore::Read(const MaskAssetKey& key) -> MaskAsset {
  return std::move(ReadMany({&key, 1}).front());
}

auto MaskAssetStore::ListKeys() -> std::vector<MaskAssetKey> {
  auto rows = duckorm::query<MaskAssetKeyRow>(conn_, duckorm::SqlFragment{kListKeysSql, {}});
  std::vector<MaskAssetKey> keys;
  keys.reserve(rows.size());
  for (auto& row : rows) {
    keys.emplace_back(std::move(row.asset_key));
  }
  return keys;
}

auto MaskAssetStore::DeleteKeysNotIn(const std::set<MaskAssetKey>& keep) -> std::size_t {
  duckorm::Transaction transaction(conn_);
  const auto           count = DeleteOtherAssets(keep);
  transaction.commit();
  return count;
}

auto MaskAssetStore::CheckReferences(const MaskReferences& references, bool cleanup)
    -> std::size_t {
  for (const auto& key : references.ai) (void)Read(key);
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  BrushStore             brushes(conn_, *this);
  std::set<MaskAssetKey> tiles;
  const auto             live = brushes.Trace(references.brush, tiles);
#endif
  if (!cleanup) return 0;
  duckorm::Transaction transaction(conn_);
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  brushes.DeleteUnreferenced(live);
  tiles.insert(references.ai.begin(), references.ai.end());
  const auto count = DeleteOtherAssets(tiles);
#else
  const auto count = DeleteOtherAssets(references.ai);
#endif
  transaction.commit();
  return count;
}

auto MaskAssetStore::DeleteOtherAssets(const std::set<MaskAssetKey>& keep) -> std::size_t {
  std::vector<MaskAssetKey> remove;
  for (auto& key : ListKeys()) {
    if (!keep.contains(key)) {
      remove.push_back(std::move(key));
    }
  }
  if (remove.empty()) {
    return 0;
  }
  duckorm::Statement   statement(conn_, kDeleteSql);
  for (const auto& key : remove) {
    statement.Bind(1, key.Value());
    (void)statement.Execute();
  }
  return remove.size();
}

}  // namespace altraw
