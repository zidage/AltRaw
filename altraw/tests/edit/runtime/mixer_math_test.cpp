//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cmath>

#include "color/color_encoding_math.h"

namespace altraw {
namespace {

// Scalar examples in ACEScc. Coverage belongs to the contribution, never to scene alpha.
struct Change {
  float delta;
  float coverage;
};

auto Union(float a, float b) -> float { return a + (1 - a) * b; }

auto Grade(Change prior, float reference, float adjusted, float weight) -> Change {
  return {(1 - weight) * prior.delta + weight * (adjusted - reference),
          Union(prior.coverage, weight)};
}

auto Parallel(Change background, Change foreground) -> Change {
  return {background.delta + foreground.delta, Union(background.coverage, foreground.coverage)};
}

auto Normal(Change background, Change foreground) -> Change {
  return {(1 - foreground.coverage) * background.delta + foreground.delta,
          Union(background.coverage, foreground.coverage)};
}

TEST(MixerMath, TwoHalfStrengthCorrectionsDoNotSquareCoverage) {
  constexpr float r     = 0.4f;
  const auto      light = Grade({}, r, 0.6f, 0.5f);
  const auto      dark  = Grade({}, r, 0.3f, 0.5f);
  EXPECT_FLOAT_EQ(r + Parallel(light, dark).delta, 0.45f);
  EXPECT_FLOAT_EQ(r + Normal(light, dark).delta, 0.4f);
  EXPECT_FLOAT_EQ(r + Normal(dark, light).delta, 0.475f);
  EXPECT_FLOAT_EQ(Normal(light, dark).coverage, 0.75f);
}

TEST(MixerMath, SerialAndNormalAgreeWithWeightedColorsIncludingTinyCoverage) {
  for (const float r : {-0.2f, 0.4f, 1.2f}) {
    for (const float a : {0.f, 1e-8f, 0.5f, 1.f}) {
      for (const float c : {0.f, 1e-8f, 0.3f, 1.f}) {
        const auto bg     = Grade({}, r, 0.7f, a);
        const auto fg     = Grade({}, r, 0.1f, c);
        const auto serial = Grade(bg, r, 0.1f, c);
        EXPECT_NEAR(r + serial.delta, std::lerp(std::lerp(r, 0.7f, a), 0.1f, c), 1e-6f);
        const auto result  = Normal(bg, fg);
        const auto overlap = a * c * (0.1f - r);
        EXPECT_NEAR(result.delta, (1 - c) * bg.delta + (1 - a) * fg.delta + overlap, 1e-6f);
        EXPECT_FLOAT_EQ(result.coverage, serial.coverage);
        if (c > 0) EXPECT_GT(fg.coverage, 0.f);
      }
    }
  }
}

TEST(MixerMath, NestedGroupCountsSharedPrefixOnce) {
  constexpr float r      = 0.4f;
  const auto      prefix = Grade({}, r, 0.6f, 0.5f);
  const float     split  = r + prefix.delta;
  const auto      inner  = Parallel(Grade({}, split, 0.8f, 0.5f), Grade({}, split, 0.3f, 0.25f));
  const auto      outer  = Parallel(prefix, inner);
  EXPECT_FLOAT_EQ(r + outer.delta, 0.6f);
  EXPECT_FLOAT_EQ(outer.coverage, 0.8125f);
  EXPECT_NEAR(r + Grade(outer, r, 0.2f, 0.75f).delta, 0.3f, 1e-6f);
}

TEST(MixerMath, DisjointPortraitMasksStayLocalAndOverlappingSkinCorrectionsAdd) {
  const float r        = CeAcesccEncode(0.18f);
  const float brighter = CeAcesccEncode(0.36f);
  const auto  skin     = Grade({}, r, brighter, 1);
  const auto  eyes     = Grade({}, r, brighter, 1);
  const auto  outside  = Grade({}, r, brighter, 0);
  EXPECT_FLOAT_EQ(r + Parallel(outside, outside).delta, r);
  EXPECT_FLOAT_EQ(r + Parallel(skin, outside).delta, brighter);
  EXPECT_FLOAT_EQ(r + Parallel(outside, eyes).delta, brighter);
  const auto cheek = Grade({}, r, brighter, 1);
  EXPECT_NEAR(CeAcesccDecode(r + Parallel(skin, cheek).delta), 0.72f, 1e-5f);
  EXPECT_NEAR(CeAcesccDecode(r + Normal(skin, cheek).delta), 0.36f, 1e-5f);
  EXPECT_NEAR(Parallel(skin, Grade({}, r, CeAcesccEncode(0.09f), 1)).delta, 0.f, 1e-6f);
  EXPECT_FLOAT_EQ(Normal(skin, Grade({}, r, r, 1)).delta, 0.f);
  EXPECT_FLOAT_EQ(Normal(skin, outside).delta, skin.delta);
}

}  // namespace
}  // namespace altraw
