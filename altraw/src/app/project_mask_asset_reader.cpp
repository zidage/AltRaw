//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/project_mask_asset_reader.hpp"

#include <stdexcept>
#include <string>
#include <utility>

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
auto ProjectMaskAssetReader::ReadBrush(std::string_view key) const
    -> std::shared_ptr<const altraw::BrushRaster> {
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
