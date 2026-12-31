//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/mask/brush_spatial_index.hpp"

#include <gtest/gtest.h>

#include <array>
#include <stdexcept>

#include "edit/mask/brush_source_geometry.hpp"
#include "edit/mask/brush_stroke.hpp"
#include "edit/mask/mask_model.hpp"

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

TEST(BrushSpatialIndex, AppendingOnlyIndexesTheNewSpanInEachOverlappingBin) {
  BrushSpatialIndex index;
  index.Rebuild({}, {256, 256}, {512, 512});
  const StrokeId   id{"paint"};
  const std::array initial{BrushCanonicalSample{128, 128, 3, 1, 1}};
  const auto       first = index.Append(id, 0, 0, initial);
  ASSERT_EQ(first.size(), 4u);
  for (const auto& bin : first) EXPECT_TRUE(bin.first_visit);
  const std::array next{BrushCanonicalSample{128, 128, 3, 1, 1},
                        BrushCanonicalSample{129, 129, 4, 1, 1}};
  const auto       second = index.Append(id, 0, 1, next);
  ASSERT_EQ(second.size(), 4u);
  for (const auto& bin : second) {
    EXPECT_FALSE(bin.first_visit);
    EXPECT_EQ(bin.samples, (std::vector<std::uint32_t>{0, 1}));
  }
  const auto found = index.QueryLocal({60, 60, 8, 8});
  ASSERT_EQ(found.size(), 3u);
  for (std::size_t i = 0; i < found.size(); ++i) EXPECT_EQ(found[i].sample_begin, i);
  const std::array across{BrushCanonicalSample{256, 128, 4, 1, 1}};
  const auto       mixed = index.Append(id, 0, 3, across);
  ASSERT_EQ(mixed.size(), 4u);
  for (const auto& bin : mixed) EXPECT_EQ(bin.first_visit, bin.bounds.x == 128);
  index.Rebuild({}, {256, 256}, {512, 512});
  const auto restarted = index.Append(id, 0, 0, initial);
  ASSERT_EQ(restarted.size(), 4u);
  for (const auto& bin : restarted) EXPECT_TRUE(bin.first_visit);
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
