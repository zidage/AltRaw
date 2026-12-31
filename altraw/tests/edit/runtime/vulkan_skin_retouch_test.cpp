//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <numbers>
#include <span>
#include <vector>

#include "edit/geometry/resolved_render_geometry.hpp"
#include "edit/operators/models/grade_skin_retouch_model.hpp"
#include "edit/runtime/grade_parameter_slot.hpp"
#include "edit/runtime/vulkan/vulkan_neighbor_dispatch.hpp"
#include "mask_range_reference.hpp"
#include "vulkan_pass_test_support.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace altraw {
namespace {
using namespace vulkan_pass_test;
using mask_range_reference::AcesccDecode;
using mask_range_reference::AcesccEncode;
using mask_range_reference::PixelFromOkLch;
using mask_range_reference::SceneOkLab;
using mask_range_reference::ScenePixel;
using ImagePixels         = std::vector<ScenePixel>;
constexpr unsigned kWidth = 192, kHeight = 51;
constexpr auto     kNeutral   = SkinRetouchMode::NeutralGray;
constexpr auto     kFrequency = SkinRetouchMode::FrequencySeparation;

class VulkanSkinRetouchTest : public vulkan_workspace_test::VulkanWorkspaceFixture {};

/// Use a scene work buffer directly to keep fractional alpha and the specified AP1 colors.
auto Filter(const ImagePixels& pixels, const SkinRetouchPayload& settings, bool in_place = false)
    -> ImagePixels {
  static_assert(sizeof(ScenePixel) == 4 * sizeof(float));
  VulkanRenderDevice device;
  auto&              workspace = device.Workspace();
  device.BeginRender();
  workspace.EnsureSceneWorkImages({kWidth, kHeight});
  const auto src = FrameSceneBinding::WorkImage(SceneWorkMember::Member0);
  const auto dst = in_place ? src : FrameSceneBinding::WorkImage(SceneWorkMember::Member1);
  workspace.Device().UploadBufferRange(workspace.SceneWork().Member(src.member).Storage(), 0,
                                       std::as_bytes(std::span(pixels)), device.CommandContext());
  GradeSkinRetouchModel model;
  model.ApplyUpdate(settings);
  const ParameterSlotKey key{NodeId{"grade"}, AdjustmentInstanceId{"retouch"}};
  auto&                  arena    = workspace.Parameters();
  constexpr auto         behavior = AdjustmentBehavior::SkinRetouch;
  BindOrRefreshGradeRuntimeSlot(arena, key, model, behavior);
  arena.UploadDirty(device.CommandContext());
  NeighborWork work;
  work.params       = MakeGradeNeighborParams(model, behavior, ResolvedRenderGeometry{});
  work.fused_offset = arena.Binding(key).offset;
  VulkanNeighborOps::ExecuteSkinRetouch(device, src, dst, work, kWidth, kHeight);
  device.EndRender();
  device.WaitIdle();
  const auto rgba = DownloadScene(device, dst);
  ExpectFiniteImage("Skin Retouch", rgba, kWidth, kHeight);
  ExpectInRange("Skin Retouch", rgba, -1, 1);
  ImagePixels result;
  result.reserve(pixels.size());
  for (std::size_t i = 0; i < rgba.size(); i += 4) {
    EXPECT_EQ(rgba[i + 3], pixels[i / 4].a);
    result.push_back({rgba[i], rgba[i + 1], rgba[i + 2], rgba[i + 3]});
  }
  return result;
}

auto Linear(double r, double g, double b, float alpha) -> ScenePixel {
  return {float(AcesccEncode(r)), float(AcesccEncode(g)), float(AcesccEncode(b)), alpha};
}

// The center 144 columns contain whole cycles of all three signals, beyond the filter support.
auto Wave(unsigned x, unsigned period) -> double {
  return std::cos(2 * std::numbers::pi * x / period);
}

auto Amplitude(const ImagePixels& image, unsigned period) -> double {
  double sum = 0;
  for (unsigned x = 24; x < 168; ++x) {
    sum += AcesccDecode(image[kHeight / 2 * kWidth + x].g) * Wave(x, period);
  }
  return sum / 144;
}

TEST_F(VulkanSkinRetouchTest, RetouchReducesMiddleBandAndKeepsFineDetail) {
  ImagePixels input;
  for (unsigned y = 0; y < kHeight; ++y) {
    for (unsigned x = 0; x < kWidth; ++x) {
      const double g = 0.25 + 0.015 * Wave(x, 144) + 0.014 * Wave(x, 18) + 0.005 * Wave(x, 2);
      input.push_back(Linear(1.55 * g, g, 0.72 * g, float(y) / kHeight));
    }
  }
  const auto smoothed = Filter(input, {kNeutral, 100, 100, 6.5F});
  const auto retained = [&](unsigned period) {
    return Amplitude(smoothed, period) / Amplitude(input, period);
  };
  std::printf("Retouch broad %.6f middle %.6f fine %.6f\n", retained(144), retained(18),
              retained(2));
  EXPECT_NEAR(retained(144), 1, 0.05);
  EXPECT_LT(std::abs(retained(18)), 0.85);
  EXPECT_NEAR(retained(2), 1, 0.10);
  const auto   half   = Filter(input, {kNeutral, 50, 100, 6.5F});
  const double change = Amplitude(input, 18) - Amplitude(smoothed, 18);
  EXPECT_NEAR((Amplitude(input, 18) - Amplitude(half, 18)) / change, 0.25, 0.001);
  const auto kept = Filter(input, {kFrequency, 100, 100, 6.5F});
  ASSERT_EQ(kept.size(), input.size());
  for (std::size_t i = 0; i < input.size(); ++i) {
    ASSERT_EQ(kept[i].r, input[i].r);
    ASSERT_EQ(kept[i].g, input[i].g);
    ASSERT_EQ(kept[i].b, input[i].b);
  }
  const auto softened = Filter(input, {kFrequency, 100, 0, 6.5F});
  EXPECT_LT(std::abs(Amplitude(softened, 2) / Amplitude(input, 2)), 0.3);
}

TEST_F(VulkanSkinRetouchTest, BothModesPreserveSceneRangeAlphaAndEdgesInPlace) {
  ImagePixels input;
  for (unsigned y = 0; y < kHeight; ++y) {
    for (unsigned x = 0; x < kWidth; ++x) {
      const float alpha = (x % 17) / 16.0F;
      if (x < 64)
        input.push_back(Linear(0.32, 0.18, 0.11, alpha));
      else if (x < 128)
        input.push_back(Linear(-0.08, 0.24, 2.5, alpha));
      else
        input.push_back(Linear(2, 2, 2, alpha));
    }
  }
  for (auto mode : {kNeutral, kFrequency}) {
    const auto smooth   = Filter(input, {mode, 100, 0, 8});
    // A fractional tap can straddle the step. Bound the linear change by the step height
    // in the same channel. Away from the support a constant field must remain bit-exact.
    double     leakage  = 0;
    const auto channels = [](ScenePixel c) { return std::array{c.r, c.g, c.b}; };
    for (std::size_t i = 0; i < input.size(); ++i) {
      const unsigned x    = i % kWidth;
      const unsigned edge = x < 96 ? 64 : 128;
      if (x + 18 < edge || x >= edge + 18) {
        ASSERT_EQ(channels(smooth[i]), channels(input[i]));
        continue;
      }
      for (unsigned c = 0; c < 3; ++c) {
        const auto step =
            AcesccDecode(channels(input[edge])[c]) - AcesccDecode(channels(input[edge - 1])[c]);
        const auto change =
            AcesccDecode(channels(smooth[i])[c]) - AcesccDecode(channels(input[i])[c]);
        leakage = std::max(leakage, std::abs(change / step));
      }
    }
    std::printf("Retouch maximum edge fraction %.8f\n", leakage);
    EXPECT_LT(leakage, 0.01);
    const SkinRetouchPayload settings{mode, 100, 20, 8, 90, 90, 50, 50, 40};
    const auto               adjusted = Filter(input, settings);
    const auto               aliased  = Filter(input, settings, true);
    EXPECT_GT(adjusted[32].r, input[32].r);
    EXPECT_LT(AcesccDecode(adjusted[96].r), 0);
    EXPECT_GT(AcesccDecode(adjusted[96].b), 1);
    EXPECT_GT(AcesccDecode(adjusted[160].g), 2);
    for (std::size_t i = 0; i < input.size(); ++i) {
      ASSERT_EQ(aliased[i].r, adjusted[i].r);
      ASSERT_EQ(aliased[i].g, adjusted[i].g);
      ASSERT_EQ(aliased[i].b, adjusted[i].b);
    }
  }
}

TEST_F(VulkanSkinRetouchTest, HueUsesTheShortArcAndColorControlsWorkWithoutSmoothing) {
  const auto center = kWidth * (kHeight / 2) + kWidth / 2;
  for (auto mode : {kNeutral, kFrequency}) {
    ImagePixels input(kWidth * kHeight, PixelFromOkLch(0.55, 0.06, 188));
    input[center]      = PixelFromOkLch(0.55, 0.09, 172);
    const auto hue     = Filter(input, {.mode = mode, .hue_uniformity = 100});
    const auto shifted = SceneOkLab(hue[center]);
    const auto angle   = mask_range_reference::HueDegrees(shifted);
    EXPECT_GT(angle, 173);
    EXPECT_LT(angle, 188);
    EXPECT_NEAR(mask_range_reference::Chroma(shifted), 0.09, 0.0001);
    const auto saturation = Filter(input, {.mode = mode, .saturation_uniformity = 100});
    EXPECT_LT(mask_range_reference::Chroma(SceneOkLab(saturation[center])), 0.085);
    const auto shadows = Filter(input, {.mode = mode, .shadow_softening = 100});
    EXPECT_GT(SceneOkLab(shadows[center])[0], 0.56);
    const auto rosy = Filter(input, {.mode = mode, .rosiness = 100});
    EXPECT_GT(SceneOkLab(rosy[center])[1], SceneOkLab(input[center])[1] + 0.01);
    const auto darker = Filter(input, {.mode = mode, .brightness = -100});
    EXPECT_LT(SceneOkLab(darker[center])[0], 0.52);
    input[center]   = Linear(0.18, 0.18, 0.18, 0.3F);
    const auto gray = Filter(input, {.mode = mode, .hue_uniformity = 100});
    EXPECT_EQ(gray[center].r, input[center].r);
    EXPECT_EQ(gray[center].g, input[center].g);
    EXPECT_EQ(gray[center].b, input[center].b);
  }
}

}  // namespace
}  // namespace altraw
