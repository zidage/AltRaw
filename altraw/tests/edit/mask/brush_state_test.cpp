//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/mask/brush_state.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>

#include "edit/mask/brush_canonical_sampler.hpp"

namespace altraw {
namespace {

TEST(BrushState, EventBatchesPreserveEndpoints) {
  const std::vector<Vector2> points{{-7, 4}, {5, 6}, {10, 30}, {22, 33}, {17, 12}, {-8, 4}};
  BrushCanonicalSampler      sampler;
  sampler.BeginStroke(BrushStrokeMode::Paint, points.front(), {}, 7, 1, 1);
  std::vector<BrushCanonicalSample> sent;
  for (std::size_t i = 1; i < points.size(); ++i) {
    sampler.AppendReference(points[i]);
    if (i % 2 == 0) {
      auto batch = sampler.DraftSamples().subspan(sent.size());
      sent.insert(sent.end(), batch.begin(), batch.end());
    }
  }
  auto all = sampler.FinishStroke();
  sent.insert(sent.end(), all.begin() + sent.size(), all.end());
  ASSERT_EQ(all, sent);
  BrushCanonicalSampler uninterrupted;
  uninterrupted.BeginStroke(BrushStrokeMode::Paint, points.front(), {}, 7, 1, 1);
  for (const auto& point : std::span{points}.subspan(1)) uninterrupted.AppendReference(point);
  EXPECT_EQ(uninterrupted.FinishStroke(), sent);
  const auto stroke  = MakeBrushStroke(StrokeId{"a"}, BrushStrokeMode::Paint, std::move(sent));
  auto       decoded = DecodeBrushStroke(EncodeBrushStroke(stroke, {}));
  EXPECT_EQ(*decoded.stroke.samples, all);
  EXPECT_EQ(all.front().local_x, points.front().x);
  EXPECT_EQ(all.front().local_y, points.front().y);
  EXPECT_EQ(all.back().local_x, points.back().x);
  EXPECT_EQ(all.back().local_y, points.back().y);
}

TEST(BrushState, ParameterChangesAndSignedZeroRoundTripExactly) {
  const auto        stroke = MakeBrushStroke(StrokeId{"a"}, BrushStrokeMode::Erase,
                                             {{-2, 3, 1, 0.5f, 1},
                                              {-0.0f, 3, 1, 0.5f, 1},
                                              {8, 3, 4, 0.0f, -0.0f},
                                              {12, 3, 4, -0.0f, 0.0f}});
  const std::string previous(32, 'c');
  const auto        bytes   = EncodeBrushStroke(stroke, previous);
  const auto        decoded = DecodeBrushStroke(bytes);
  EXPECT_EQ(decoded.stroke, stroke);
  EXPECT_EQ(decoded.previous, previous);
  EXPECT_EQ(PreviousBrushTip(bytes), previous);
  EXPECT_EQ(EncodeBrushStroke(decoded.stroke, decoded.previous), bytes);
  for (std::size_t i = 0; i < bytes.size(); ++i)
    EXPECT_THROW(DecodeBrushStroke(std::span{bytes}.first(i)), std::runtime_error);
}

TEST(BrushState, InvalidCountRejectsBeforeAllocation) {
  auto bytes = EncodeBrushStroke(
      MakeBrushStroke(StrokeId{"a"}, BrushStrokeMode::Paint, {{1, 2, 3, 1, 1}}), {});
  for (auto offset : {5, 9, 13, 29, 33, 45}) {
    auto bad = bytes;
    std::fill_n(bad.begin() + offset, 4, 0xff);
    EXPECT_THROW(DecodeBrushStroke(bad), std::runtime_error);
  }
  bytes[13] ^= 1;
  EXPECT_THROW(DecodeBrushStroke(bytes), std::runtime_error);
}

TEST(BrushState, SignedIndexRejectsDuplicateUnorderedOrWrongKind) {
  const std::string key(32, 'a');
  const BrushIndex  index{{-2, key}, {1, key}};
  constexpr auto    columns = BrushIndexKind::Columns;
  auto              bytes   = EncodeBrushIndex(columns, index);
  EXPECT_EQ(DecodeBrushIndex(columns, bytes), index);
  EXPECT_THROW(DecodeBrushIndex(BrushIndexKind::Rows, bytes), std::runtime_error);
  std::swap_ranges(bytes.begin() + 6, bytes.begin() + 26, bytes.begin() + 26);
  EXPECT_THROW(DecodeBrushIndex(columns, bytes), std::runtime_error);
  std::copy_n(bytes.begin() + 6, 4, bytes.begin() + 26);
  EXPECT_THROW(DecodeBrushIndex(columns, bytes), std::runtime_error);
  EXPECT_THROW(EncodeBrushIndex(columns, {}), std::runtime_error);
}

TEST(BrushState, RejectsUnsupportedBasisAlgorithmKeyAndExtraBytes) {
  BrushState state{{8192, 4096}, {4096, 2048}, 256, std::string(32, 'a'), std::string(32, 'b')};
  const auto bytes = EncodeBrushState(state);
  EXPECT_EQ(EncodeBrushState(DecodeBrushState(bytes)), bytes);
  for (int offset : {0, 1, 10, 18, 22}) {
    auto bad = bytes;
    bad[offset] ^= 1;
    EXPECT_NE(BrushObjectKey(bad), BrushObjectKey(bytes));
    EXPECT_THROW(DecodeBrushState(bad), std::runtime_error);
  }
  auto extra = bytes;
  extra.push_back(0);
  EXPECT_THROW(DecodeBrushState(extra), std::runtime_error);
  state.tip[0] = 'G';
  EXPECT_THROW(EncodeBrushState(state), std::runtime_error);
}
}  // namespace
}  // namespace altraw
