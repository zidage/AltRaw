//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <utility>

#include "app/ai_mask_coverage_composition.hpp"
#include "app/ai_mask_edit_session.hpp"
#include "app/ai_mask_segmentation_service.hpp"
#include "app/ai_sidecar_runtime_service.hpp"
#include "edit/mask/ai_mask_recipe.hpp"
#include "sidecar_client/dto/segmentation.hpp"
#include "sidecar_client/segmentation_client.hpp"
#include "support/test_temp_directory.hpp"
#include "vulkan/vulkan_context.hpp"

namespace altraw {
namespace {

/// The asymmetric portrait input of the Rust comparison with Lite.
auto PortraitInput() -> SegmentationRgb8Image {
  SegmentationRgb8Image image{173, 307};
  image.pixels.reserve(image.width * image.height * 3);
  for (unsigned y = 0; y < image.height; ++y) {
    for (unsigned x = 0; x < image.width; ++x) {
      image.pixels.push_back(static_cast<uint8_t>(x + 2 * y));
      image.pixels.push_back(static_cast<uint8_t>(x / 17 * 31 + y));
      image.pixels.push_back(static_cast<uint8_t>(3 * x - y));
    }
  }
  return image;
}

TEST(AiSidecarRuntimeServiceLiveTest, PortraitProviderFeedsOneSessionAndReusesCachedImage) {
  const auto* binary = std::getenv("ALCEDO_SEMANTIC_LIVE_RUNTIME_PATH");
  const auto* models = std::getenv("ALTRAW_PORTRAIT_MODELS");
  if (!binary || !models) {
    GTEST_SKIP() << "Set ALCEDO_SEMANTIC_LIVE_RUNTIME_PATH and ALTRAW_PORTRAIT_MODELS.";
  }
  vulkan::VulkanContext::InstanceOrCreate({});
  const test::TestTempDirectory temp;
  AiSidecarRuntimeService       runtime;
  AiSidecarRuntimeOptions       options;
  options.runtime_binary     = binary;
  options.model_root         = temp.Path();
  options.require_model_info = false;
  options.startup_timeout    = std::chrono::seconds(60);
  auto lease                 = runtime.AcquireLease();
  ASSERT_TRUE(lease);
  ASSERT_TRUE(runtime.StartAndWait(options)) << runtime.Status().message;
  const auto process = runtime.Status();
  ASSERT_FALSE(process.memory.expired());
  AiMaskSegmentationService service(std::move(lease),
                                    sidecar_client::MakeGrpcSegmentationClient(process.endpoint),
                                    {}, process.memory.lock());
  const auto                loaded = service.LoadModels(models);
  ASSERT_TRUE(loaded.ok) << loaded.error;
  const auto status = service.Status();
  ASSERT_EQ(status.model_set_id, "alcedo-ai-mask-v2");
  ASSERT_TRUE(status.models.empty());
  const auto input   = PortraitInput();
  const auto started = service.StartImage(input, "portrait");
  ASSERT_TRUE(started.status.ok) << started.status.error;
  AiMaskSessionImage image{
      {input.width, input.height}, status.model_set_id, "0123456789abcdef0123456789abcdef"};
  image.guide =
      std::make_shared<AiMaskCoverageGuide>(MakeAiMaskCoverageGuide(image.extent, input.pixels));
  AiMaskEditSession session(service, image);
  using enum AiMaskTaskKind;
  for (auto task : {Skin, FaceSkin, BodySkin, Hair, Clothes}) {
    const auto result = session.AddTask(task, AiMaskComponentOperation::Add);
    EXPECT_EQ(result.status, task == Skin || task == BodySkin ? AiMaskStepStatus::Applied
                                                              : AiMaskStepStatus::NotFound)
        << result.message;
  }
  const auto resident = service.Status();
  ASSERT_EQ(resident.models.size(), 1u);
  EXPECT_EQ(resident.models.front().role, "selfie_multiclass");
  EXPECT_EQ(resident.cached_image_count, 1u);
  ASSERT_EQ(session.Recipe().components.size(), 2u);
  const auto [asset, source] = session.PrepareCommit();
  EXPECT_TRUE(
      std::ranges::any_of(asset.pixels, [](auto value) { return value > 0 && value < 255; }));
  ASSERT_TRUE(service.StartCachedImage("portrait").from_cache);
  const auto cached = service.RunTask(SegmentationTask::kSkin, {});
  EXPECT_TRUE(cached.status.ok && cached.found);
  EXPECT_EQ(cached.model_ms, 0);
  ASSERT_TRUE(service.Close().ok);
  AiMaskEditSession reopened(service, image, source, asset);
  EXPECT_TRUE(std::ranges::equal(reopened.Coverage(), session.Coverage()));
}

}  // namespace
}  // namespace altraw
