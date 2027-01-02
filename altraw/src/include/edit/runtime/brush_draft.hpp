//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "edit/mask/brush_spatial_index.hpp"
#include "edit/mask/brush_state.hpp"
#include "edit/runtime/mask_coverage_texture_cache.hpp"

namespace altraw {

/// Counts submitted stamp inputs, Gaussian passes and packed release downloads.
struct BrushWorkCounts {
  std::size_t samples            = 0;
  std::size_t hashed_samples     = 0;
  std::size_t bins               = 0;
  std::size_t stamp_dispatches   = 0;
  std::size_t upload_bytes       = 0;
  std::size_t readback_bytes     = 0;
  std::size_t feather_dispatches = 0, feather_texels = 0;
};

/// A release owns only the affected raw bytes. The next stroke can change the same slots.
template <class Backend>
class BrushRelease {
 public:
  struct Tile {
    RectI                                             bounds;
    std::shared_ptr<typename Backend::QueuedDownload> download;
  };
  BrushRelease(std::uint32_t side, std::vector<Tile> tiles)
      : side_(side), tiles_(std::move(tiles)) {}
  /// After the queue wait, pad edge slots and compute their project keys. Throws before completion.
  [[nodiscard]] auto Tiles() const -> std::vector<BrushTile>;

 private:
  std::uint32_t     side_;
  std::vector<Tile> tiles_;
};

/// Render-thread owner of one open Brush. Only a new dab span is binned at each append.
/// Two grids keep the previous read immutable. A busy pair applies back pressure to the caller.
/// All methods record into the workspace's open submission. Discard the draft on failure.
template <class Backend>
class BrushDraft {
 public:
  using Context = typename Backend::CommandContext;
  using Image   = MaskCoverageImage<Backend>;
  using Read    = MaskCoverageRead<Backend>;
  /// Start from a committed raw read or an empty canonical raster.
  BrushDraft(Backend& backend, MaskCoverageTextureCache<Backend>& cache, Context& context,
             Extent2D reference, const std::string& parent, const Read& raw);
  /// False leaves the input unconsumed. Retry after releasing reads of a prior submission.
  [[nodiscard]] auto Append(Context& context, BrushStrokeMode mode,
                            std::span<const BrushCanonicalSample> samples) -> bool;
  /// Forget the completed stroke's bins and tiles without downloading them. The next stroke uses
  /// the current coverage.
  void               EndStroke();
  /// Record independent tile downloads and start a fresh set of touched tiles.
  [[nodiscard]] auto Seal(Context& context) -> BrushRelease<Backend>;
  /// Return an immutable read of the current raw or filtered grid.
  auto               Acquire(Context& context, float sigma) -> Read;
  /// Content key for the render-only document. Never publish this key to history.
  auto               Key() const -> const std::string& { return key_; }
  [[nodiscard]] auto RasterExtent() const -> Extent2D { return extent_; }
  auto               Counts() const -> const BrushWorkCounts& { return counts_; }
  /// Tile side inherited from the selected project state.
  auto               TileSide() const -> std::uint32_t { return side_; }
  auto               LastWrite() const -> std::uint64_t { return written_; }

 private:
  using Regions = std::map<std::pair<int, int>, RectI>;
  struct Grid {
    std::shared_ptr<Image> image;
    Regions                dirty;
    float                  sigma = -1;
    std::uint64_t          read  = 0;
  };
  auto                               Allocate() -> std::shared_ptr<Image>;
  Backend&                           backend_;
  MaskCoverageTextureCache<Backend>& cache_;
  Extent2D                           reference_, extent_;
  std::uint32_t                      side_;
  std::string                        key_;
  std::array<Grid, 2>                raw_, filtered_;
  /// Each bin needs its pre-stroke R8 values while later spans update either display grid.
  /// The first visit writes the bin on the GPU. No data survives as input to the next stroke.
  typename Backend::Texture2D        stroke_base_;
  std::size_t                        current_ = 0;
  BrushSpatialIndex                  index_;
  std::set<std::pair<int, int>>      tiles_;
  std::uint64_t                      written_ = 0;
  BrushWorkCounts                    counts_;
};
}  // namespace altraw
