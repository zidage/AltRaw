//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/mask/brush_source_geometry.hpp"
#include "edit/mask/brush_spatial_index.hpp"
#include "edit/mask/brush_stroke.hpp"
#include "edit/mask/mask_model.hpp"

#include <gtest/gtest.h>

#include <stdexcept>

namespace altraw {
namespace {

TEST(BrushSpatialIndex, WindingStrokeDoesNotMarkInteriorTiles) {
  const Extent2D raster{80, 80};
  const Extent2D full{80, 80};
  BrushSpatialIndex index(16);
  const auto stroke = MakeBrushStroke(
      StrokeId{"u"}, BrushStrokeMode::Paint,
      {{8.0f, 8.0f, 3.0f, 1.0f, 1.0f},
       {8.0f, 72.0f, 3.0f, 1.0f, 1.0f},
       {72.0f, 72.0f, 3.0f, 1.0f, 1.0f}});
  index.Rebuild(std::span{&stroke, 1}, raster, full);
  ASSERT_EQ(index.Spans().size(), 3u);
  for (const auto& span : index.Spans()) {
    EXPECT_FALSE(span.stroke_id.Empty());
    EXPECT_EQ(span.sample_end, span.sample_begin + 1);
    EXPECT_FALSE(RectIEmpty(span.local_bounds));
  }
  const auto interior = index.QueryLocal({32, 8, 16, 16});
  EXPECT_TRUE(interior.empty());
  const auto corner = index.QueryLocal({0, 0, 16, 16});
  ASSERT_EQ(corner.size(), 1u);
  EXPECT_EQ(corner.front().sample_begin, 0u);
}

TEST(BrushSpatialIndex, TranslationQueryUsesLocalIndexWithoutRebuild) {
  const Extent2D raster{64, 32};
  const Extent2D full{64, 32};
  BrushSpatialIndex index(16);
  const auto stroke = MakeBrushStroke(StrokeId{"a"}, BrushStrokeMode::Paint,
                                      {{8.0f, 8.0f, 4.0f, 1.0f, 1.0f}});
  index.Rebuild(std::span{&stroke, 1}, raster, full);
  const auto local = index.QueryLocal({0, 0, 16, 16});
  ASSERT_EQ(local.size(), 1u);
  const Vector2 translation{16.0f, 0.0f};
  const auto moved = index.QueryOutput({16, 0, 16, 16}, translation);
  ASSERT_EQ(moved.size(), 1u);
  EXPECT_EQ(moved.front().stroke_id, local.front().stroke_id);
  EXPECT_EQ(moved.front().local_bounds, local.front().local_bounds);
  const auto unmoved = index.QueryOutput({0, 0, 16, 16}, translation);
  EXPECT_TRUE(unmoved.empty());
}

TEST(BrushSpatialIndex, RejectsZeroTileSizeEmptyRasterAndInvalidStroke) {
  EXPECT_THROW(BrushSpatialIndex{0}, std::runtime_error);
  BrushSpatialIndex index(8);
  EXPECT_THROW(index.Rebuild({}, {}, {16, 16}), std::runtime_error);
  const std::vector<BrushStroke> invalid(1);
  EXPECT_THROW(index.Rebuild(invalid, {16, 16}, {16, 16}), std::runtime_error);
}

}  // namespace
}  // namespace altraw
