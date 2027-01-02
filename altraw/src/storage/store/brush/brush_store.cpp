//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "storage/store/brush/brush_store.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

#include "storage/mapper/duckorm/duckdb_expr.hpp"
#include "storage/mapper/duckorm/duckdb_orm.hpp"
#include "storage/mapper/duckorm/duckdb_statement.hpp"

namespace altraw {
namespace {
struct ObjectRow {
  BrushBytes data;
  using Columns = duckorm::RowColumns<&ObjectRow::data>;
};

struct KeyRow {
  std::string key;
  using Columns = duckorm::RowColumns<&KeyRow::key>;
};

auto EmptyTile(const MaskAsset& asset) -> bool {
  return std::ranges::all_of(asset.pixels, [](auto v) { return v == 0; });
}

void CheckDescriptor(const MaskAsset& asset, std::uint32_t side) {
  if (asset.descriptor != MaskAssetDescriptor{{side, side}, {}})
    throw std::runtime_error("Invalid Brush tile descriptor");
}

void CheckStoredTile(const MaskAsset& asset, std::uint32_t side) {
  CheckDescriptor(asset, side);
  if (EmptyTile(asset)) throw std::runtime_error("Brush index refers to an empty tile");
}
}  // namespace

auto BrushStore::ReadObject(std::string_view key) -> BrushBytes {
  auto row = duckorm::query_one<ObjectRow>(
      conn_, {"SELECT data FROM BrushObject WHERE object_key=? AND octet_length(data)<=?",
              {std::string(key), static_cast<std::int64_t>(kMaxBrushObjectBytes)}});
  if (!row || BrushObjectKey(row->data) != key)
    throw std::runtime_error("Missing or corrupt Brush object " + std::string(key));
  return std::move(row->data);
}

auto BrushStore::PutObject(BrushBytes bytes) -> std::string {
  auto                 key = BrushObjectKey(bytes);
  duckorm::SqlFragment sql{"INSERT INTO BrushObject VALUES (?,?) ON CONFLICT DO NOTHING", {}};
  sql.binds_.emplace_back(key);
  sql.binds_.emplace_back(std::move(bytes));
  if (!duckorm::execute_count(conn_, sql) &&
      ReadObject(key) != std::get<BrushBytes>(sql.binds_.back()))
    throw std::runtime_error("Conflicting Brush object " + key);
  return key;
}

auto BrushStore::PutEmpty(Extent2D reference) -> std::string {
  duckorm::Transaction transaction(conn_);
  BrushState           state{reference, CanonicalBrushRasterExtent(reference)};
  state.root     = PutObject(EncodeBrushIndex(BrushIndexKind::Rows, {}));
  const auto key = PutObject(EncodeBrushState(state));
  transaction.commit();
  return key;
}

auto BrushStore::PutStroke(std::string_view parent, Extent2D reference, const BrushStroke& stroke,
                           std::span<const BrushTile> changes, std::uint32_t side)
    -> std::optional<std::string> {
  BrushState state{reference, CanonicalBrushRasterExtent(reference), side, {}, {}};
  if (side != 128 && side != 256 && side != 512)
    throw std::invalid_argument("Invalid Brush tile size");
  BrushIndex rows;
  if (!parent.empty()) {
    state = DecodeBrushState(ReadObject(parent));
    if (state.reference != reference || state.side != side)
      throw std::runtime_error("Brush basis changed");
    // Validate the direct link without traversing the history of the selected branch.
    if (!state.tip.empty()) (void)PreviousBrushTip(ReadObject(state.tip));
    rows = DecodeBrushIndex(BrushIndexKind::Rows, ReadObject(state.root));
  }
  std::map<std::int32_t, std::map<std::int32_t, const MaskAsset*>> updates;
  for (const auto& tile : changes) {
    CheckDescriptor(tile.asset, side);
    if (!updates[tile.y].emplace(tile.x, &tile.asset).second)
      throw std::invalid_argument("Duplicate Brush tile position");
  }

  std::vector<const MaskAsset*> added;
  bool                          changed = false;
  std::vector<MaskAssetKey>     unchanged;
  duckorm::Transaction          transaction(conn_);
  for (const auto& [y, line] : updates) {
    BrushIndex columns;
    if (auto it = rows.find(y); it != rows.end())
      columns = DecodeBrushIndex(BrushIndexKind::Columns, ReadObject(it->second));
    bool dirty = false;
    for (const auto& [x, asset] : line) {
      if (EmptyTile(*asset)) {
        if (MakeMaskAssetKey(asset->descriptor, asset->pixels) != asset->key)
          throw std::runtime_error("Invalid cleared Brush tile");
        if (columns.erase(x)) dirty = true;
      } else {
        const auto found = columns.find(x);
        if (found != columns.end() && found->second == asset->key.Value()) {
          if (MakeMaskAssetKey(asset->descriptor, asset->pixels) != asset->key)
            throw std::runtime_error("Invalid unchanged Brush tile");
          unchanged.push_back(asset->key);
          continue;
        }
        columns[x] = asset->key.Value();
        added.push_back(asset);
        dirty = true;
      }
    }
    if (!dirty) continue;
    changed = true;
    if (columns.empty())
      rows.erase(y);
    else
      rows[y] = PutObject(EncodeBrushIndex(BrushIndexKind::Columns, columns));
  }
  for (std::span<const MaskAssetKey> pending{unchanged}; !pending.empty();) {
    const auto part = pending.first(std::min<std::size_t>(32, pending.size()));
    (void)assets_.ReadMany(part);
    pending = pending.subspan(part.size());
  }
  if (!changed) return std::nullopt;
  state.tip = PutObject(EncodeBrushStroke(stroke, state.tip));
  assets_.PutMany(added);
  state.root = PutObject(EncodeBrushIndex(BrushIndexKind::Rows, rows));
  auto key   = PutObject(EncodeBrushState(state));
  transaction.commit();
  return key;
}

auto BrushStore::ReadStroke(std::string_view tip) -> StoredBrushStroke {
  return DecodeBrushStroke(ReadObject(tip));
}

auto BrushStore::ReadRaster(std::string_view key) -> BrushRaster {
  BrushRaster result;
  Checkout(key, result);
  return result;
}

auto BrushStore::Reference(std::string_view key) -> Extent2D {
  return DecodeBrushState(ReadObject(key)).reference;
}

auto BrushStore::CoverageRoot(std::string_view key) -> std::string {
  if (key.empty()) return BrushObjectKey(EncodeBrushIndex(BrushIndexKind::Rows, {}));
  return DecodeBrushState(ReadObject(key)).root;
}

void BrushStore::CheckTip(std::string_view key) {
  const auto state = DecodeBrushState(ReadObject(key));
  if (!state.tip.empty())
    (void)PreviousBrushTip(ReadObject(state.tip));
  else
    (void)DecodeBrushIndex(BrushIndexKind::Rows, ReadObject(state.root));
}

auto BrushStore::Checkout(std::string_view key, BrushRaster& resident) -> std::size_t {
  BrushRaster result;
  result.state    = DecodeBrushState(ReadObject(key));
  const auto rows = DecodeBrushIndex(BrushIndexKind::Rows, ReadObject(result.state.root));
  std::set<MaskAssetKey> unique;
  for (const auto& [y, row] : rows) {
    auto& columns = result.rows[y];
    columns       = DecodeBrushIndex(BrushIndexKind::Columns, ReadObject(row));
    for (const auto& [x, tile] : columns) unique.emplace(tile);
  }
  std::vector<MaskAsset*> reused;
  if (resident.state.side == result.state.side) {
    for (auto& asset : resident.tiles)
      if (unique.erase(asset.key)) reused.push_back(&asset);
  }
  const std::vector<MaskAssetKey> keys(unique.begin(), unique.end());
  result.tiles = assets_.ReadMany(keys);
  for (const auto& asset : result.tiles) CheckStoredTile(asset, result.state.side);
  result.tiles.reserve(result.tiles.size() + reused.size());
  for (auto* asset : reused) result.tiles.push_back(std::move(*asset));
  resident = std::move(result);
  return keys.size();
}

auto BrushStore::Trace(const std::set<std::string>& states, std::set<MaskAssetKey>& assets)
    -> std::set<std::string> {
  std::set<std::string>                                           live;
  std::set<std::string>                                           tips;
  std::map<std::pair<BrushIndexKind, std::string>, std::uint32_t> indexes;
  std::map<MaskAssetKey, std::uint32_t>                           tiles;
  for (const auto& key : states) {
    auto state = DecodeBrushState(ReadObject(key));
    live.insert(key);
    while (!state.tip.empty() && tips.insert(state.tip).second) {
      live.insert(state.tip);
      state.tip = PreviousBrushTip(ReadObject(state.tip));
    }
    const auto visit = [&](BrushIndexKind kind, const std::string& index) {
      const auto [it, inserted] = indexes.emplace(std::pair{kind, index}, state.side);
      if (it->second != state.side) throw std::runtime_error("Inconsistent Brush tile size");
      live.insert(index);
      return inserted;
    };
    if (!visit(BrushIndexKind::Rows, state.root)) continue;
    const auto rows = DecodeBrushIndex(BrushIndexKind::Rows, ReadObject(state.root));
    for (const auto& [y, row] : rows) {
      if (!visit(BrushIndexKind::Columns, row)) continue;
      const auto columns = DecodeBrushIndex(BrushIndexKind::Columns, ReadObject(row));
      for (const auto& [x, tile] : columns) {
        auto [it, inserted] = tiles.emplace(MaskAssetKey{tile}, state.side);
        if (it->second != state.side) throw std::runtime_error("Inconsistent Brush asset size");
      }
    }
  }
  std::vector<MaskAssetKey> batch;
  for (const auto& [tile, side] : tiles) {
    batch.push_back(tile);
    if (batch.size() == 32 || tile == tiles.rbegin()->first) {
      for (const auto& asset : assets_.ReadMany(batch)) CheckStoredTile(asset, tiles.at(asset.key));
      assets.insert(batch.begin(), batch.end());
      batch.clear();
    }
  }
  return live;
}

void BrushStore::DeleteUnreferenced(const std::set<std::string>& live) {
  duckorm::Statement remove(conn_, "DELETE FROM BrushObject WHERE object_key=?");
  for (const auto& row :
       duckorm::query<KeyRow>(conn_, duckorm::expr::raw("SELECT object_key FROM BrushObject"))) {
    if (live.contains(row.key)) continue;
    remove.Bind(1, row.key);
    (void)remove.Execute();
  }
}
}  // namespace altraw
