//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/project_mask_asset_reader.hpp"

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "storage/store/storage_session.hpp"

namespace altraw {

ProjectMaskAssetReader::ProjectMaskAssetReader(std::shared_ptr<Storage> storage)
    : storage_(std::move(storage)) {}

auto ProjectMaskAssetReader::Read(const MaskAssetKey& key) const -> MaskAsset {
  if (!storage_) {
    throw std::runtime_error("Mask asset " + std::string{key.Value()} +
                             " cannot be read: the project has no storage");
  }
  auto  session = storage_->OpenSession();
  auto& store   = session.MaskAssets();
  return store.Read(key);
}

#ifdef ALCEDO_ENABLE_BRUSH_MASK
auto ProjectMaskAssetReader::BindPreview(std::shared_ptr<const PipelineGraphSnapshot> document,
                                         const BrushTransfer&                         transfer,
                                         const std::set<std::string>&                 states) const
    -> std::shared_ptr<const PipelineGraphSnapshot> {
  // Preview renderers read by remapped state key after the planner and its package go away.
  // Each raster owns only its selected pixels and rows for the lifetime of the frozen preview.
  struct Preview {
    std::shared_ptr<const PipelineGraphSnapshot>        document;
    std::map<std::string, std::shared_ptr<BrushRaster>> rasters;
  };
  auto preview      = std::make_shared<Preview>();
  preview->document = std::move(document);
  for (const auto& key : states) {
    auto raster   = std::make_shared<BrushRaster>();
    raster->state = DecodeBrushState(transfer.objects.at(key));
    std::set<MaskAssetKey> tiles;
    for (const auto& [y, row] :
         DecodeBrushIndex(BrushIndexKind::Rows, transfer.objects.at(raster->state.root))) {
      auto& columns = raster->rows[y];
      columns       = DecodeBrushIndex(BrushIndexKind::Columns, transfer.objects.at(row));
      for (const auto& [x, tile] : columns) tiles.emplace(tile);
    }
    for (const auto& tile : tiles) raster->tiles.push_back(*transfer.tiles.at(tile));
    preview->rasters.emplace(key, std::move(raster));
  }
  std::lock_guard lock(preview_mutex_);
  std::erase_if(previews_, [](const auto& entry) { return entry.second.expired(); });
  for (const auto& [key, raster] : preview->rasters) previews_[key] = raster;
  return {preview, preview->document.get()};
}

auto ProjectMaskAssetReader::ReadBrush(std::string_view key) const
    -> std::shared_ptr<const altraw::BrushRaster> {
  {
    std::lock_guard lock(preview_mutex_);
    if (auto it = previews_.find(key); it != previews_.end()) {
      if (auto raster = it->second.lock()) return raster;
      previews_.erase(it);
    }
  }
  if (!storage_) throw std::runtime_error("No project storage for Brush");
  auto session = storage_->OpenSession();
  if (!resident_ || resident_.use_count() != 1) {
    auto next = std::make_shared<BrushRaster>();
    tile_reads_ += session.Brushes().Checkout(key, *next);
    resident_ = std::move(next);
  } else {
    tile_reads_ += session.Brushes().Checkout(key, *resident_);
  }
  return resident_;
}
#endif

}  // namespace altraw
