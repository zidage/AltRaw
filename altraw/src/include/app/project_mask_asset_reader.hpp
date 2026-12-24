//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>

#include "edit/mask/mask_asset.hpp"
#include "edit/runtime/mask_asset_reader.hpp"
#include "sleeve/storage.hpp"

namespace altraw {

/**
 * @brief Reads the Mask assets of one project database for its renderers.
 *
 * Each read takes the database connection guard and its lock for the call, as
 * PipelineMgmtService::ReadMaskAsset does, so render threads can read at the same time as other
 * project operations.
 */
class ProjectMaskAssetReader final : public MaskAssetReader {
 public:
  /// @param storage Project storage. A null storage makes each read fail.
  explicit ProjectMaskAssetReader(std::shared_ptr<Storage> storage);

  /**
   * @throws std::runtime_error "Mask asset <key> is missing from the project" or "Mask asset
   *         <key> is corrupt: <reason>".
   */
  [[nodiscard]] auto Read(const MaskAssetKey& key) const -> MaskAsset override;

#ifdef ALCEDO_ENABLE_BRUSH_MASK
  /// Resolve the verified raster of a Brush state in this project.
  auto ReadBrush(std::string_view key) const -> altraw::BrushRaster override;
#endif

 private:
  std::shared_ptr<Storage> storage_;
};

}  // namespace altraw
