//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <memory>
#ifdef ALCEDO_ENABLE_BRUSH_MASK
#include <map>
#include <mutex>
#include <set>
#include <string>

#include "edit/graph/pipeline_graph_snapshot.hpp"
#include "edit/mask/brush_transfer.hpp"
#endif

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
  auto ReadBrush(std::string_view key) const -> std::shared_ptr<const altraw::BrushRaster> override;

  /// Pin private preset rasters to the returned document. No preview object enters the database.
  auto BindPreview(std::shared_ptr<const PipelineGraphSnapshot> document,
                   const BrushTransfer& transfer, const std::set<std::string>& states) const
      -> std::shared_ptr<const PipelineGraphSnapshot>;

  /// Number of unique Brush tiles fetched from the project across all calls.
  auto BrushTileReads() const -> std::size_t { return tile_reads_.load(); }
#endif
 private:
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  mutable std::mutex                                                           preview_mutex_;
  mutable std::map<std::string, std::weak_ptr<const BrushRaster>, std::less<>> previews_;
  // The storage session serializes replacement. Renderers keep immutable reads until upload.
  mutable std::shared_ptr<BrushRaster> resident_;
  mutable std::atomic<std::size_t>     tile_reads_{0};
#endif
  std::shared_ptr<Storage> storage_;
};

}  // namespace altraw
