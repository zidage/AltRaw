//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "ai_mask_raster_test_support.hpp"
#include "edit/mask/brush_canonical_sampler.hpp"
#include "edit/mask/brush_placement.hpp"
#include "edit/mask/mask_model.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/runtime/brush_draft.hpp"
#include "edit/runtime/brush_preview.hpp"
#include "edit/runtime/grade_thumbnails.hpp"
#include "edit/runtime/result_content_key.hpp"
#include "edit/runtime/vulkan/vulkan_mask_pass.hpp"
#include "edit/runtime/vulkan/vulkan_pass_encoder.hpp"
#include "multi_grade_runtime_test_support.hpp"
#include "vulkan_mask_test_support.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace altraw {
namespace {
using namespace vulkan_mask_test;
using Draft          = BrushDraft<VulkanBackend>;
using Read           = MaskCoverageRead<VulkanBackend>;
constexpr auto paint = BrushStrokeMode::Paint;
constexpr auto erase = BrushStrokeMode::Erase;

class BrushVulkanTest : public vulkan_workspace_test::VulkanWorkspaceFixture {
 protected:
  void SetUp() override {
    VulkanWorkspaceFixture::SetUp();
    device_ = std::make_unique<VulkanRenderDevice>();
  }
  void TearDown() override {
    device_.reset();
    VulkanWorkspaceFixture::TearDown();
  }
  auto Start(Extent2D extent = {512, 512}, const std::string& key = {}) -> Draft& {
    device_->BeginCoverageWork();
    return device_->Workspace().BeginBrushDraft(extent, key, device_->CommandContext());
  }
  void Wait() {
    device_->EndCoverageWork();
    device_->WaitIdle();
  }
  void Add(Draft& draft, BrushStrokeMode mode,
           std::initializer_list<BrushCanonicalSample> samples) {
    ASSERT_TRUE(draft.Append(device_->CommandContext(), mode, samples));
  }
  auto Coverage(const Draft& draft, float sigma = 0) -> Read {
    return device_->Workspace().AcquireBrushCoverage({draft.Key(), {}, sigma},
                                                     device_->CommandContext());
  }
  auto Pixels(const VulkanBackend::Texture2D& texture) -> BrushBytes {
    EXPECT_EQ(texture.Format(), TextureFormat::R8);
    BrushBytes bytes(texture.Width() * texture.Height());
    device_->Workspace().Device().DownloadTexture2D(
        texture, std::as_writable_bytes(std::span(bytes)), device_->CommandContext());
    return bytes;
  }
  auto Download(const Read& image) -> BrushBytes {
    EXPECT_EQ(image->descriptor.extent,
              (Extent2D{image->texture.Width(), image->texture.Height()}));
    return Pixels(image->texture);
  }
  std::unique_ptr<VulkanRenderDevice> device_;
};

TEST_F(BrushVulkanTest, SplitBatchesKeepPaintEraseOrder) {
  auto& context = device_->CommandContext();
  auto  run     = [&](bool split) {
    auto&            draft = Start();
    const std::array samples{BrushCanonicalSample{15, 15, 8, 0.3f, 1},
                             BrushCanonicalSample{16, 16, 6, 1, 0.5f}};
    const auto       before = draft.Counts().upload_bytes;
    if (split) {
      Add(draft, paint, {samples[0]});
      Add(draft, paint, {samples[1]});
    } else
      EXPECT_TRUE(draft.Append(context, paint, samples));
    auto first = draft.Seal(context);
    EXPECT_THROW((void)first.Tiles(), std::runtime_error);
    Add(draft, erase, {{16, 16, 2, 1, 1}});
    auto second = draft.Seal(context);
    Add(draft, paint, {{16, 16, 1, 0.5f, 1}});
    auto third = draft.Seal(context);
    Wait();
    EXPECT_EQ(draft.Counts().stamp_dispatches, split ? 4u : 3u);
    EXPECT_EQ(draft.Counts().samples, 4u);
    EXPECT_EQ(draft.Counts().readback_bytes, 3u * 256 * 256);
    EXPECT_LT(draft.Counts().upload_bytes - before, 256u);
    auto a = first.Tiles(), b = second.Tiles(), c = third.Tiles();
    EXPECT_EQ(a.size(), 1u);
    EXPECT_EQ(b.size(), 1u);
    EXPECT_EQ(c.size(), 1u);
    constexpr int center = 16 * 256 + 16;
    EXPECT_GT(a.at(0).asset.pixels[center], c.at(0).asset.pixels[center]);
    EXPECT_GT(c.at(0).asset.pixels[center], b.at(0).asset.pixels[center]);
    device_->Workspace().DiscardBrushDraft();
    return std::array{a.at(0).asset.key, b.at(0).asset.key, c.at(0).asset.key};
  };
  const auto split = run(true);
  EXPECT_EQ(split, run(false));
}

TEST_F(BrushVulkanTest, RetracingUsesTheStrongestDabUntilReleaseEvenAcrossDisplayGrids) {
  auto&                      draft   = Start({128, 64});
  auto&                      context = device_->CommandContext();
  const BrushCanonicalSample left{60.5f, 32.5f, 16, .3f, 0};
  const BrushCanonicalSample right{68.5f, 32.5f, 16, .3f, 0};
  Add(draft, paint, {left, left});
  const auto first = draft.Seal(context);
  Add(draft, paint, {left});
  auto held = Coverage(draft);
  Add(draft, paint, {right, left, right});
  const auto second = draft.Seal(context);
  auto       live   = Coverage(draft);
  Wait();
  const auto before = Download(held);
  const auto after  = Download(live);
  ASSERT_EQ(after.size(), 128u * 64);
  ASSERT_EQ(before.size(), after.size());
  const auto first_tiles  = first.Tiles();
  const auto second_tiles = second.Tiles();
  ASSERT_EQ(first_tiles.size(), 1u);
  ASSERT_EQ(second_tiles.size(), 1u);
  for (int x = 0; x < 128; ++x) {
    const auto tip = [x](int center) {
      return .3f * std::max(0.f, 1 - std::abs(x - center) / 16.f);
    };
    const float a = tip(60), b = tip(68);
    const auto  i = 32 * 128 + x;
    EXPECT_NEAR(first_tiles[0].asset.pixels[32 * 256 + x] / 255.f, a, .002f) << x;
    EXPECT_NEAR(before[i] / 255.f, a + (1 - a) * a, .004f) << x;
    EXPECT_NEAR(after[i] / 255.f, a + (1 - a) * std::max(a, b), .004f) << x;
    EXPECT_EQ(after[i], second_tiles[0].asset.pixels[32 * 256 + x]) << x;
  }
  held.reset();
  live.reset();
  device_->BeginCoverageWork();
  Add(draft, paint, {left});
  const auto third = Coverage(draft);
  Wait();
  EXPECT_NEAR(Download(third).at(32 * 128 + 60) / 255.f, .657f, .004f);
}

TEST_F(BrushVulkanTest, OnePercentReachesFullCoverageAndFullStrengthKeepsItsSoftEdge) {
  auto&                      draft = Start({32, 32});
  const BrushCanonicalSample weak{8.5f, 8.5f, 2, .01f, 1};
  const BrushCanonicalSample soft{24.5f, 8.5f, 4, 1, 0};
  for (int pass = 0; pass < 255; ++pass) {
    Add(draft, paint, {weak, soft, {8.5f, 24.5f, 2, 0, 1}});
    draft.EndStroke();
    if (pass % 16 == 15) {
      Wait();
      device_->BeginCoverageWork();
    }
  }
  const auto full = Coverage(draft);
  Add(draft, erase, {{8.5f, 8.5f, 2, .3f, 1}, {8.5f, 8.5f, 2, .3f, 1}});
  const auto erased = Coverage(draft);
  Wait();
  const auto pixels = Download(full);
  ASSERT_EQ(pixels.size(), 32u * 32);
  EXPECT_EQ(pixels[8 * 32 + 8], 255);
  EXPECT_EQ(pixels[8 * 32 + 24], 255);
  EXPECT_NEAR(pixels[8 * 32 + 26] / 255.f, .5f, .002f);
  EXPECT_EQ(pixels[24 * 32 + 8], 0);
  EXPECT_NEAR(Download(erased).at(8 * 32 + 8) / 255.f, .7f, .002f);
}

TEST_F(BrushVulkanTest, WindingPathSkipsInterior) {
  auto&                 draft = Start();
  BrushCanonicalSampler sampler;
  sampler.BeginStroke(paint, {25, 25}, {}, 6, 1, 1);
  sampler.AppendReference({25, 470});
  sampler.AppendReference({470, 470});
  sampler.AppendReference({470, 25});
  const auto samples = sampler.FinishStroke();
  ASSERT_TRUE(draft.Append(device_->CommandContext(), paint, samples));
  auto result = Coverage(draft);
  Wait();
  EXPECT_EQ(draft.Counts().bins, 22u);
  EXPECT_EQ(draft.Counts().stamp_dispatches, 1u);
  EXPECT_EQ(draft.Counts().samples, samples.size());
  const auto pixels = Download(result);
  EXPECT_GT(pixels[25 + 200 * 512], 0);
  EXPECT_EQ(pixels[200 + 200 * 512], 0);
}

TEST_F(BrushVulkanTest, ZeroFeatherPreservesPartialCoverage) {
  auto& draft = Start({307, 273});
  Add(draft, paint, {{306.5f, 272.5f, 0.3f, 0.12f, 1}});
  auto       release  = draft.Seal(device_->CommandContext());
  const auto raw      = Coverage(draft);
  const auto repeated = Coverage(draft, DefaultBrushFeatherReferencePixels({307, 273}));
  EXPECT_EQ(raw, repeated);
  Wait();
  const auto pixels = Download(raw);
  ASSERT_EQ(pixels.size(), 307u * 273);
  EXPECT_GT(pixels.back(), 0);
  EXPECT_LT(pixels.back(), 255);
  EXPECT_EQ(std::count_if(pixels.begin(), pixels.end(), [](auto v) { return v != 0; }), 1);
  EXPECT_EQ(draft.Counts().feather_dispatches, 0u);
  EXPECT_EQ(draft.Counts().readback_bytes, 51u * 17);
  auto tiles = release.Tiles();
  ASSERT_EQ(tiles.size(), 1u);
  EXPECT_EQ(tiles.front().asset.pixels[16 * 256 + 50], pixels.back());
  EXPECT_EQ(tiles.front().asset.pixels.back(), 0);
}

TEST_F(BrushVulkanTest, SoftTipsKeepTheSameRadialProfileAcrossSizesAndTileBoundaries) {
  // Align the center with a texel and cross both 64-texel bins and 256-texel storage tiles.
  constexpr int side = 2048, center = 1024;
  for (int diameter : {100, 500, 1000, 1500}) {
    SCOPED_TRACE(diameter);
    const int                  radius = diameter / 2;
    auto&                      draft  = Start({side, side});
    const BrushCanonicalSample soft{center + .5f, center + .5f, float(radius), 1, .4f};
    Add(draft, paint, {soft});
    auto first = Coverage(draft);
    Wait();
    const auto pixels = Download(first);
    ASSERT_EQ(pixels.size(), side * side);
    first.reset();
    device_->BeginCoverageWork();
    Add(draft, paint, {{soft.local_x, soft.local_y, soft.radius, 1, 1}});
    auto hard = Coverage(draft);
    Add(draft, erase, {soft});
    auto erased = Coverage(draft);
    Wait();
    const auto disk = Download(hard);
    const auto gap  = Download(erased);
    ASSERT_EQ(disk.size(), pixels.size());
    ASSERT_EQ(gap.size(), pixels.size());
    for (int d = 0; d <= radius + 1; ++d) {
      const int   i      = center * side + center + d;
      const float linear = std::clamp((radius - d) / (.6f * radius), 0.f, 1.f);
      EXPECT_NEAR(pixels[i] / 255.f, linear, .002f) << d;
      EXPECT_EQ(pixels[i], pixels[center + (center - d) * side]);
      EXPECT_EQ(disk[i], d <= radius ? 255 : 0);
      EXPECT_EQ(gap[i] + pixels[i], disk[i]);
    }
    EXPECT_EQ(draft.Counts().feather_dispatches, 0u);
    device_->Workspace().DiscardBrushDraft();
  }
}

TEST_F(BrushVulkanTest, LargeSoftTipsUseTheSameBinsAndUploadsAsHardTips) {
  using Clock = std::chrono::steady_clock;
  auto& draft = Start({4096, 2731});
  Wait();
  for (int diameter : {1000, 1500}) {
    const auto measure = [&](float hardness) {
      std::vector<int> times;
      const auto       before = draft.Counts();
      for (int i = 0; i < 35; ++i) {
        const auto start = Clock::now();
        device_->BeginCoverageWork();
        Add(draft, i % 2 ? erase : paint, {{2048, 1365, diameter / 2.f, 1, hardness}});
        auto read = Coverage(draft);
        Wait();
        if (i >= 4)
          times.push_back(static_cast<int>(
              std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count()));
      }
      std::ranges::sort(times);
      const auto prefix = std::to_string(diameter) + (hardness == 0 ? "_soft" : "_hard");
      RecordProperty("diameter_" + prefix + "_p50_us", times[15]);
      RecordProperty("diameter_" + prefix + "_p95_us", times[29]);
      const auto& after = draft.Counts();
      EXPECT_EQ(after.stamp_dispatches - before.stamp_dispatches, 35u);
      EXPECT_EQ(after.feather_dispatches, 0u);
      EXPECT_EQ(after.readback_bytes, 0u);
      return std::pair{after.bins - before.bins, after.upload_bytes - before.upload_bytes};
    };
    const auto hard = measure(1);
    EXPECT_GT(hard.first, 0u);
    EXPECT_EQ(hard, measure(0));
  }
}

TEST_F(BrushVulkanTest, FeatherCrossesFourTileCorners) {
  auto&       draft = Start();
  const float sigma = 2.25f;
  Add(draft, paint, {{260, 260, 3, 1, 1}, {80, 80, 7, 1, 1}});
  auto first = Coverage(draft, sigma);
  Wait();
  const auto previous = Download(first);
  device_->BeginCoverageWork();
  Add(draft, paint, {{253, 253, 2, 1, 1}, {0.5f, 0.5f, 3, 1, 1}});
  auto regional = Coverage(draft, sigma);
  auto raw      = Coverage(draft);
  Wait();
  const auto result = Download(regional);
  EXPECT_EQ(previous, Download(first));
  ASSERT_EQ(result.size(), 512u * 512);
  for (int y : {255, 256})
    for (int x : {255, 256}) EXPECT_GT(result[y * 512 + x], previous[y * 512 + x]);
  EXPECT_EQ(result[80 * 512 + 80], previous[80 * 512 + 80]);
  EXPECT_GT(result.front(), 0);
  EXPECT_GT(draft.Counts().feather_texels, 512u * 512);
  EXPECT_LT(draft.Counts().feather_texels, 512u * 512 + 2 * 100 * 100);
  auto pixels = std::make_shared<const BrushBytes>(Download(raw));
  device_->BeginCoverageWork();
  auto full = device_->Workspace().AcquireAiMaskCandidateCoverage(pixels, {512, 512}, {sigma, 0},
                                                                  device_->CommandContext());
  Wait();
  EXPECT_EQ(result, Download(full));
}

TEST_F(BrushVulkanTest, BothSourcesShareGaussianFeather) {
  auto& draft = Start({128, 128});
  Add(draft, paint, {{64, 64, 32, 0.4f, 1}});
  Add(draft, erase, {{64, 64, 1, 1, 1}});
  const auto raw  = Coverage(draft);
  const auto soft = Coverage(draft, 1.75f);
  Wait();
  auto  bytes     = std::make_shared<const BrushBytes>(Download(raw));
  auto& workspace = device_->Workspace();
  ASSERT_EQ(workspace.MaskCoverage().WorkTextureCount(), 1u);
  device_->BeginCoverageWork();
  auto ai       = workspace.AcquireAiMaskCandidateCoverage(bytes, {128, 128}, {1.75f, 0},
                                                           device_->CommandContext());
  auto expanded = workspace.AcquireAiMaskCandidateCoverage(bytes, {128, 128}, {1.75f, 3},
                                                           device_->CommandContext());
  Wait();
  auto result = Download(soft);
  EXPECT_EQ(result, Download(ai));
  EXPECT_GT(result[64 * 128 + 64], bytes->at(64 * 128 + 64));
  EXPECT_LT(result[64 * 128 + 64], result[64 * 128 + 75]);
  EXPECT_GT(Download(expanded)[64 * 128 + 64], result[64 * 128 + 64]);
  EXPECT_EQ(workspace.MaskCoverage().WorkTextureCount(), 3u);
}

TEST_F(BrushVulkanTest, FeatherEditWritesNoRawTiles) {
  auto& draft = Start();
  Add(draft, paint, {{64, 64, 20, 1, 1}});
  auto&      ctx     = device_->CommandContext();
  const auto release = draft.Seal(ctx);
  const auto raw     = Coverage(draft);
  auto       before  = Coverage(draft, 1.5f);
  Wait();
  const auto count = draft.Counts();
  ASSERT_EQ(release.Tiles().size(), 1u);
  device_->BeginCoverageWork();
  const auto after = Coverage(draft, 6.25f);
  const auto same  = Coverage(draft, 6.25f);
  EXPECT_EQ(same, after);
  EXPECT_EQ(Coverage(draft), raw);
  auto edit = draft.Seal(ctx);
  Wait();
  EXPECT_TRUE(edit.Tiles().empty());
  EXPECT_EQ(count.stamp_dispatches, draft.Counts().stamp_dispatches);
  EXPECT_EQ(count.readback_bytes, draft.Counts().readback_bytes);
  EXPECT_NE(Download(before), Download(after));
}

TEST_F(BrushVulkanTest, ImageExitReleasesDraftAfterLastRead) {
  auto& draft = Start();
  Add(draft, paint, {{64, 64, 20, 1, 1}});
  auto old = Coverage(draft);
  Wait();
  device_->BeginCoverageWork();
  Add(draft, erase, {{64, 64, 20, 1, 1}});
  auto current = Coverage(draft);
  Wait();
  EXPECT_NE(Download(old), Download(current));
  std::weak_ptr prior  = old;
  std::weak_ptr latest = current;
  device_->Workspace().ReleaseSessionResources();
  EXPECT_EQ(device_->Workspace().CurrentBrushDraft(), nullptr);
  EXPECT_FALSE(prior.expired());
  old.reset();
  current.reset();
  EXPECT_TRUE(prior.expired());
  EXPECT_TRUE(latest.expired());
}

TEST_F(BrushVulkanTest, ReaderPressureLeavesTheNextSpanUnconsumed) {
  auto& draft = Start();
  Add(draft, paint, {{12, 12, 4, 1, 1}});
  auto first = Coverage(draft);
  Wait();
  device_->BeginCoverageWork();
  Add(draft, paint, {{300, 300, 4, 1, 1}});
  auto second = Coverage(draft);
  Wait();
  device_->BeginCoverageWork();
  const std::array next{BrushCanonicalSample{12, 12, 4, 1, 1}};
  const auto       key = draft.Key();
  EXPECT_FALSE(draft.Append(device_->CommandContext(), erase, next));
  EXPECT_EQ(draft.Key(), key);
  EXPECT_EQ(draft.Counts().samples, 2u);
  first.reset();
  ASSERT_TRUE(draft.Append(device_->CommandContext(), erase, next));
  auto final = Coverage(draft);
  Wait();
  const auto old = Download(second), current = Download(final);
  EXPECT_GT(old[12 * 512 + 12], current[12 * 512 + 12]);
  EXPECT_GT(current[300 * 512 + 300], 0);
  EXPECT_EQ(old[300 * 512 + 300], current[300 * 512 + 300]);
  EXPECT_EQ(draft.Counts().samples, 3u);
}

/// Exercise the project read boundary with a missing referenced slot and a reused raster.
class RasterReader final : public MaskAssetReader {
 public:
  auto Read(const MaskAssetKey&) const -> MaskAsset override {
    throw std::runtime_error("Unexpected AI read");
  }
  auto ReadBrush(std::string_view key) const -> std::shared_ptr<const BrushRaster> override {
    ++reads;
    BrushRaster raster;
    raster.state = {{1024, 512}, {1024, 512}, 128, std::string(key), std::string(32, 'f')};
    MaskAsset tile;
    tile.descriptor.extent = {128, 128};
    tile.pixels.assign(128 * 128, 110);
    tile.key          = MakeMaskAssetKey(tile.descriptor, tile.pixels);
    raster.rows[1][1] = std::string(tile.key.Value());
    if (key.front() != 'b')
      raster.tiles.push_back(std::move(tile));
    else
      raster.state.root = std::string(32, 'd');
    return std::make_shared<const BrushRaster>(std::move(raster));
  }
  mutable int reads = 0;
};

TEST_F(BrushVulkanTest, ColdLoadAndWarmFeatherKeepTheStoredPixelsOnFailure) {
  auto  reader    = std::make_shared<RasterReader>();
  auto& workspace = device_->Workspace();
  workspace.SetMaskAssets(reader);
  auto&           context = device_->CommandContext();
  BrushMaskSource source{std::string(32, 'a')};
  device_->BeginCoverageWork();
  auto original = workspace.AcquireBrushCoverage(source, context);
  Wait();
  const auto before = Download(original);
  ASSERT_EQ(before.size(), 1024u * 512);
  EXPECT_GT(before[128 * 1024 + 128], 0);
  EXPECT_EQ(before.front(), 0);
  device_->BeginCoverageWork();
  auto broken = BrushMaskSource{std::string(32, 'b')};
  EXPECT_THROW((void)workspace.AcquireBrushCoverage(broken, context), std::runtime_error);
  device_->CancelCoverageWork();
  EXPECT_EQ(Download(original), before);
  device_->BeginCoverageWork();
  source.feather_radius = 1.25f;
  auto soft             = workspace.AcquireBrushCoverage(source, context);
  Wait();
  EXPECT_NE(Download(soft), before);
  EXPECT_EQ(reader->reads, 2);
  EXPECT_EQ(workspace.MaskCoverage().UploadCount(), 1u);
  device_->BeginCoverageWork();
  const auto same = workspace.AcquireBrushCoverage({std::string(32, 'c'), {}, 1.25f}, context);
  Wait();
  EXPECT_EQ(same, soft);
  source.state_key    = std::string(32, 'c');
  auto&      draft    = Start({1024, 512}, source.state_key);
  const auto uploaded = draft.Counts().upload_bytes;
  Add(draft, erase, {{200, 200, 4, 1, 1}});
  const auto sealed = draft.Seal(context);
  auto       result = Coverage(draft);
  Wait();
  EXPECT_EQ(reader->reads, 3);
  EXPECT_EQ(draft.Counts().upload_bytes - uploaded, 40u);
  EXPECT_EQ(draft.Counts().bins, 1u);
  EXPECT_EQ(draft.Counts().readback_bytes, 128u * 128);
  ASSERT_EQ(sealed.Tiles().size(), 1u);
  const auto after = Download(result);
  EXPECT_LT(after[200 * 1024 + 200], before[200 * 1024 + 200]);
  EXPECT_EQ(after[128 * 1024 + 128], before[128 * 1024 + 128]);
  EXPECT_EQ(Download(original), before);
}

TEST_F(BrushVulkanTest, DefaultFeatherKeepsAWeakMouseStrokeVisible) {
  // First drag of Balabit Mouse Dynamics Challenge user12 session 0032069206,
  // relative to (650, 130). Preserve the repeated release position.
  BrushCanonicalSampler sampler;
  sampler.BeginStroke(paint, {28, 26}, {}, 1, 0.125f, 1);
  for (auto p :
       std::array<Vector2, 6>{{{62, 41}, {155, 82}, {173, 89}, {201, 97}, {209, 98}, {209, 98}}})
    sampler.AppendReference(p);
  const auto     samples = sampler.FinishStroke();
  const Extent2D extent{256, 128};
  auto&          draft = Start(extent);
  ASSERT_TRUE(draft.Append(device_->CommandContext(), paint, samples));
  auto normal = Coverage(draft, DefaultBrushFeatherReferencePixels(extent));
  auto soft   = Coverage(draft, 2.0f);
  Wait();
  const auto weak = Download(normal), blurred = Download(soft);
  ASSERT_EQ(weak.size(), 256u * 128);
  const auto peak      = std::ranges::max(weak);
  const auto soft_peak = std::ranges::max(blurred);
  EXPECT_GT(soft_peak, 0);
  EXPECT_LT(soft_peak, peak);
  EXPECT_LT(peak, 255);
  EXPECT_GT(weak[26 * 256 + 28], 0);
  EXPECT_GT(weak[98 * 256 + 209], 0);
  RecordProperty("sample_count", static_cast<int>(samples.size()));
  RecordProperty("peak", static_cast<int>(peak));
  RecordProperty("soft_peak", static_cast<int>(soft_peak));
}

TEST_F(BrushVulkanTest, FailedStampDiscardsOnlyTheDraft) {
  auto& draft = Start();
  Add(draft, paint, {{64, 64, 20, 1, 1}});
  auto old = Coverage(draft);
  Wait();
  const auto before = Download(old);
  device_->BeginCoverageWork();
  device_->Workspace().Device().FailNextUpload();
  EXPECT_THROW(Add(draft, erase, {{64, 64, 20, 1, 1}}), std::runtime_error);
  device_->CancelCoverageWork();
  EXPECT_EQ(device_->Workspace().CurrentBrushDraft(), nullptr);
  EXPECT_EQ(before, Download(old));
}

TEST_F(BrushVulkanTest, FirstUnreleasedDabShowsFeatheredRelationCoverage) {
  auto& draft = Start({128, 128});
  Add(draft, paint, {{64, 64, 24, 1, 1}});
  Wait();
  auto      doc   = multi_grade_test::MakeIdentityGradeDocument();
  auto&     grade = *doc.PrimaryGrade();
  MaskModel mask;
  mask.id           = BrushPreview::DraftId();
  mask.display_name = "Brush";
  mask.source       = BrushMaskSource{draft.Key(), {}, 4.f};
  grade.AddMask(std::move(mask), 0);
  const auto                             input = MakeInput(128, 128);
  const auto                             plan  = Compile(doc, input);
  MaskCoverageProbeRecord<VulkanBackend> probe{
      {grade.Id(), BrushPreview::DraftId(), {}, MaskCoverageTarget::Relation}};
  (void)device_->Execute(plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
                         ResultPersistenceScope::AllCurrentResults, &probe);
  device_->WaitIdle();
  ASSERT_NE(probe.target, nullptr);
  const auto& texture = probe.target->texture;
  ASSERT_EQ(texture.Width(), 128u);
  ASSERT_EQ(texture.Height(), 128u);
  std::vector<float> pixels(128 * 128 * 4);
  device_->Workspace().Device().DownloadTexture2D(
      texture, std::as_writable_bytes(std::span(pixels)), device_->CommandContext());
  ASSERT_TRUE(
      std::ranges::all_of(pixels, [](float v) { return std::isfinite(v) && v >= 0 && v <= 1; }));
  const auto coverage = [&](int x) { return pixels[4 * (64 * 128 + x)]; };
  EXPECT_GT(coverage(64), 0.98f);
  EXPECT_GT(coverage(88), 0.1f);
  EXPECT_LT(coverage(88), 0.9f);
  EXPECT_LT(coverage(112), 0.01f);
}

TEST_F(BrushVulkanTest, ErasingAnAiSubtractionRestoresOnlyTheErasedPartOfTheGrade) {
  constexpr Extent2D extent{128, 128};
  auto&              draft = Start(extent);
  Add(draft, paint, {{64, 64, 28, 1, 1}});
  Wait();
  auto       doc    = multi_grade_test::MakeIdentityGradeDocument();
  auto&      grade  = *doc.PrimaryGrade();
  const auto asset  = ai_mask_test::MakeEllipseAsset(extent, {0, 0, 128, 128});
  auto       reader = std::make_shared<ai_mask_test::InMemoryMaskAssetReader>();
  reader->Put(asset);
  device_->Workspace().SetMaskAssets(reader);
  const MaskId brush{"brush"}, ai{"ai"};
  AddMask(doc, ai_mask_test::MakeAiMask(asset, extent, "ai"));
  grade_mask_test::AddBrushMask(doc, brush, draft.Key());
  grade.SetMaskExpression({{MaskOp::Leaf, ai}, {MaskOp::Leaf, brush}, {MaskOp::Subtract}});
  const auto input = MakeInput(128, 128);
  const auto check = [&](bool erased) {
    const auto                             plan = Compile(doc, input);
    MaskCoverageProbeRecord<VulkanBackend> probe{{grade.Id(), brush, {}, MaskCoverageTarget::Leaf}};
    (void)device_->Execute(plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
                           ResultPersistenceScope::AllCurrentResults, &probe);
    device_->WaitIdle();
    ASSERT_NE(probe.target, nullptr);
    std::vector<float> display(128 * 128 * 4);
    device_->Workspace().Device().DownloadTexture2D(probe.target->texture,
                                                    std::as_writable_bytes(std::span(display)),
                                                    device_->CommandContext());
    ASSERT_TRUE(std::ranges::all_of(display, [](float v) { return std::isfinite(v); }));
    const auto combined = DownloadR8(*device_, plan.FirstGrade()->mask_output);
    ASSERT_EQ(combined.size(), 128 * 128);
    constexpr int center = 64 * 128 + 64, edge = 64 * 128 + 80;
    EXPECT_NEAR(display[4 * center], erased ? 0.f : 1.f, 0.003f);
    EXPECT_NEAR(display[4 * edge], 1.f, 0.003f);
    EXPECT_EQ(combined[center], erased ? 255 : 0);
    EXPECT_EQ(combined[edge], 0);
  };
  check(false);
  device_->BeginCoverageWork();
  Add(draft, erase, {{64, 64, 8, 1, 1}});
  Wait();
  grade.ReplaceMaskSource(brush, BrushMaskSource{draft.Key()});
  check(true);
}

TEST_F(BrushVulkanTest, BrushMinusAiUsesSelectedOperand) {
  constexpr Extent2D extent{128, 128};
  auto&              draft = Start(extent);
  Add(draft, paint, {{64, 64, 55, 1, 1}});
  Wait();
  auto       doc    = multi_grade_test::MakeIdentityGradeDocument();
  auto&      grade  = *doc.PrimaryGrade();
  const auto asset  = ai_mask_test::MakeEllipseAsset(extent, {40, 40, 48, 48});
  auto       reader = std::make_shared<ai_mask_test::InMemoryMaskAssetReader>();
  reader->Put(asset);
  device_->Workspace().SetMaskAssets(reader);
  const MaskId brush{"brush"}, ai{"ai"};
  grade_mask_test::AddBrushMask(doc, brush, draft.Key());
  grade.SetMaskOpacity(brush, 0.5f);
  AddMask(doc, ai_mask_test::MakeAiMask(asset, extent, "ai"));
  grade.SetMaskExpression(
      {{MaskOp::Leaf, brush}, {MaskOp::Leaf, ai}, {MaskOp::Subtract}, {MaskOp::Group}});
  auto& exposure =
      multi_grade_test::GradeAdjustment<ExposureModel>(doc, grade.Id(), type_ids::Exposure());
  const auto input = MakeInput(128, 128);
  const auto plan  = Compile(doc, input);
  const auto run   = [&](MaskCoverageProbeRecord<VulkanBackend>* probe) {
    auto id = device_->Execute(plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
                                 ResultPersistenceScope::AllCurrentResults, probe);
    device_->WaitIdle();
    auto* image = device_->Workspace().Images().Find(id);
    if (!image) throw std::runtime_error("Missing photo output");
    std::vector<float> pixels(128 * 128 * 4);
    device_->Workspace().Device().DownloadTexture2D(
        image->Texture(), std::as_writable_bytes(std::span(pixels)), device_->CommandContext());
    EXPECT_TRUE(std::ranges::all_of(pixels, [](float value) { return std::isfinite(value); }));
    return pixels;
  };
  const auto original = run(nullptr);
  exposure.SetValue(1);
  const auto                             photo = run(nullptr);
  MaskCoverageProbeRecord<VulkanBackend> probe{{grade.Id(), brush, {}, MaskCoverageTarget::Leaf}};
  EXPECT_EQ(photo, run(&probe));
  ASSERT_NE(probe.target, nullptr);
  std::vector<float> display(128 * 128 * 4);
  device_->Workspace().Device().DownloadTexture2D(
      probe.target->texture, std::as_writable_bytes(std::span(display)), device_->CommandContext());
  constexpr int center = 64 * 128 + 64, rim = 64 * 128 + 24;
  EXPECT_NEAR(display[4 * center], 0.5f, 0.003f);
  EXPECT_NEAR(display[4 * rim], 0.5f, 0.003f);
  auto combined = DownloadR8(*device_, plan.FirstGrade()->mask_output);
  ASSERT_EQ(combined.size(), 128 * 128);
  EXPECT_EQ(combined[center], 0);
  EXPECT_NEAR(combined[rim] / 255.0f, 0.5f, 0.003f);
  EXPECT_NEAR(original[4 * center], photo[4 * center], 1e-5f);
  EXPECT_GT(std::abs(photo[4 * rim] - original[4 * rim]), 1e-4f);
  GradeThumbnailBatch<VulkanBackend> batch;
  batch.Record(*device_, plan, {});
  auto thumbs = batch.Download(*device_);
  ASSERT_TRUE(thumbs);
  ASSERT_EQ(thumbs->size(), 1u);
  const auto&    thumbnail = *thumbs->front().pixels;
  constexpr auto side      = GradeThumbnail::size;
  ASSERT_EQ(thumbnail.size(), side * side);
  EXPECT_GT(thumbnail[side / 2 * side + side / 5], thumbnail[side / 2 * side + side / 2]);
  grade.SetMaskInvert(brush, true);
  (void)run(&probe);
  const auto inverted = DownloadR8(*device_, plan.FirstGrade()->mask_output);
  ASSERT_EQ(inverted.size(), combined.size());
  EXPECT_EQ(inverted[rim], 0);
  EXPECT_NEAR(inverted.front() / 255.0f, 0.5f, 0.003f);
  grade.SetMaskInvert(brush, false);
  grade.SetMaskLuminanceRange(brush, LuminanceRangeModel{0.95f, 1, 0.01f});
  (void)run(&probe);
  auto ranged = DownloadR8(*device_, plan.FirstGrade()->mask_output);
  EXPECT_LT(ranged[rim], combined[rim]);
  EXPECT_EQ(reader->ReadCount(), 1);
}

TEST_F(BrushVulkanTest, NewDabsChangeThePhotoWithoutASelectionProbe) {
  auto& draft = Start({128, 128});
  Add(draft, paint, {{30, 64, 10, 1, 1}});
  Wait();
  auto         doc = MakeDocument();
  const MaskId id{"brush"};
  grade_mask_test::AddBrushMask(doc, id, draft.Key());
  auto& grade = *doc.PrimaryGrade();
  multi_grade_test::GradeAdjustment<ExposureModel>(doc, grade.Id(), type_ids::Exposure())
      .SetValue(1);
  const auto input      = MakeInput(128, 128);
  const auto plan       = Compile(doc, input);
  using Clock           = std::chrono::steady_clock;
  const auto elapsed_us = [](Clock::time_point start) {
    return static_cast<int>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
  };
  int        photo_us = 0;
  const auto photo    = [&] {
    const auto start  = Clock::now();
    const auto output = device_->Execute(plan, input, doc);
    device_->WaitIdle();
    photo_us    = elapsed_us(start);
    auto* image = device_->Workspace().Images().Find(output);
    if (!image) throw std::runtime_error("Missing photo output");
    std::vector<float> pixels(128 * 128 * 4);
    device_->Workspace().Device().DownloadTexture2D(
        image->Texture(), std::as_writable_bytes(std::span(pixels)), device_->CommandContext());
    return pixels;
  };
  const auto before = photo();
  const auto start  = Clock::now();
  device_->BeginCoverageWork();
  Add(draft, paint, {{90, 64, 10, 1, 1}});
  Wait();
  RecordProperty("coverage_us", elapsed_us(start));
  grade.ReplaceMaskSource(id, BrushMaskSource{draft.Key()});
  const auto after = photo();
  RecordProperty("photo_us", photo_us);
  EXPECT_GT(std::abs(before[4 * (64 * 128 + 90)] - after[4 * (64 * 128 + 90)]), 1e-4f);
  EXPECT_EQ(before[4 * (64 * 128 + 30)], after[4 * (64 * 128 + 30)]);
  EXPECT_EQ(device_->PassStats().mask_display_dispatches, 0u);
}

TEST_F(BrushVulkanTest, UnrelatedGradeDoesNotRehashSamples) {
  auto& draft = Start({128, 128});
  Add(draft, paint, {{32, 64, 15, 1, 1}});
  Wait();
  auto         doc = MakeDocument();
  const MaskId id{"paint"};
  grade_mask_test::AddBrushMask(doc, id, draft.Key());
  const auto input  = MakeInput(128, 128);
  auto&      grade  = *doc.PrimaryGrade();
  const auto plan   = Compile(doc, input);
  const auto mask   = plan.FirstGrade()->mask_output;
  const auto key    = BuildFrameResultContentKeys(plan, input, doc).values.at(mask);
  const auto counts = draft.Counts();
  (void)device_->Execute(plan, input, doc);
  device_->WaitIdle();
  const auto before = DownloadR8(*device_, mask);
  multi_grade_test::GradeAdjustment<ExposureModel>(doc, grade.Id(), type_ids::Exposure())
      .SetValue(1);
  EXPECT_EQ(key, BuildFrameResultContentKeys(plan, input, doc).values.at(mask));
  (void)device_->Execute(plan, input, doc);
  device_->WaitIdle();
  EXPECT_EQ(before, DownloadR8(*device_, mask));
  grade.SetBrushTranslation({grade.Id(), id, {}, {32, 0}, grade.MaskContentRevision(id)});
  EXPECT_NE(key, BuildFrameResultContentKeys(plan, input, doc).values.at(mask));
  (void)device_->Execute(plan, input, doc);
  device_->WaitIdle();
  const auto shifted = DownloadR8(*device_, mask);
  EXPECT_EQ(shifted[64 * 128 + 64], before[64 * 128 + 32]);
  EXPECT_LT(shifted[64 * 128 + 32], before[64 * 128 + 32]);
  RenderRequest detail;
  detail.view.visible_rect_in_edit_space = {0.25f, 0.25f, 0.5f, 0.5f};
  detail.view.viewport_extent            = {64, 64};
  const auto zoom                        = Compile(doc, input, detail);
  (void)device_->Execute(zoom, input, doc);
  device_->WaitIdle();
  const auto cropped = DownloadR8(*device_, mask);
  ASSERT_EQ(cropped.size(), 64 * 64);
  EXPECT_EQ(cropped[32 * 64 + 32], shifted[64 * 128 + 64]);
  EXPECT_LT(cropped.front(), cropped[32 * 64 + 32]);
  EXPECT_EQ(counts.hashed_samples, 1u);
  EXPECT_EQ(counts.hashed_samples, draft.Counts().hashed_samples);
  EXPECT_EQ(counts.samples, draft.Counts().samples);
  EXPECT_EQ(counts.upload_bytes, draft.Counts().upload_bytes);
  EXPECT_EQ(counts.readback_bytes, draft.Counts().readback_bytes);
}
}  // namespace
}  // namespace altraw
