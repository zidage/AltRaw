//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

#include "app/ai_mask_coverage_composition.hpp"
#include "app/ai_mask_edit_session.hpp"
#include "app/ai_mask_segmentation_service.hpp"
#include "edit/mask/ai_mask_recipe.hpp"
#include "edit/mask/mask_model.hpp"
#include "json.hpp"
#include "sidecar_client/dto/segmentation.hpp"
#include "sleeve/storage.hpp"
#include "support/test_temp_directory.hpp"

namespace altraw {
namespace {
using enum AiMaskComponentOperation;
using enum AiMaskTaskKind;

struct PortraitCase {
  AiMaskTaskKind   kind;
  SegmentationTask request;
  const char*      key;
};
constexpr std::array kPortraits{PortraitCase{Skin, SegmentationTask::kSkin, "skin"},
                                PortraitCase{FaceSkin, SegmentationTask::kFaceSkin, "face_skin"},
                                PortraitCase{BodySkin, SegmentationTask::kBodySkin, "body_skin"},
                                PortraitCase{Hair, SegmentationTask::kHair, "hair"},
                                PortraitCase{Clothes, SegmentationTask::kClothes, "clothes"}};

/// Asymmetric rectangle on the native grid. The left and right halves have distinct alpha.
auto                 PortraitGrid() -> SegmentationTaskResult {
  SegmentationTaskResult grid;
  grid.status.ok  = true;
  grid.found      = true;
  grid.mask_kind  = SegmentationTaskMaskKind::kAlpha;
  grid.mask_box   = {0, 0, 1, 1};
  grid.mask_width = grid.mask_height = 256;
  grid.alpha_values.resize(256 * 256);
  for (int y = 64; y < 192; ++y) {
    for (int x = 32; x < 160; ++x) {
      grid.alpha_values[y * 256 + x] = x < 96 ? 0.25f : 0.75f;
    }
  }
  return grid;
}

class PortraitRunner final : public IAiMaskSegmentationRunner {
 public:
  auto Decode(const SegmentationPrompt&) -> SegmentationDecodeResult override {
    ADD_FAILURE() << "Unexpected prompt";
    return {};
  }
  auto RunTask(SegmentationTask task, std::optional<uint32_t> person)
      -> SegmentationTaskResult override {
    EXPECT_FALSE(person.has_value());
    calls.push_back(task);
    return reply;
  }
  SegmentationTaskResult        reply = PortraitGrid();
  std::vector<SegmentationTask> calls;
};

auto ImageForPortrait(Extent2D extent = {256, 256}) -> AiMaskSessionImage {
  return {extent, "alcedo-ai-mask-v2", "0123456789abcdef0123456789abcdef"};
}

TEST(AiMaskEditSessionTest, PortraitGridPreservesSoftEdges) {
  for (const Extent2D extent : {Extent2D{1024, 384}, Extent2D{384, 1024}}) {
    auto                      image = ImageForPortrait(extent);
    std::vector<std::uint8_t> rgb(extent.width * extent.height * 3, 0);
    const auto                edge = extent.width * 3 / 8;
    for (unsigned y = 0; y < extent.height; ++y) {
      std::fill(rgb.begin() + (y * extent.width + edge) * 3,
                rgb.begin() + (y + 1) * extent.width * 3, 255);
    }
    image.guide = std::make_shared<AiMaskCoverageGuide>(MakeAiMaskCoverageGuide(extent, rgb));
    for (const auto& [kind, request, key] : kPortraits) {
      SCOPED_TRACE(key);
      PortraitRunner    runner;
      AiMaskEditSession session(runner, image);
      ASSERT_EQ(session.AddTask(kind, Add).status, AiMaskStepStatus::Applied);
      ASSERT_EQ(runner.calls, std::vector{request});
      const auto pixels = session.Coverage();
      ASSERT_EQ(pixels.size(), extent.width * extent.height);
      const auto center = extent.width * (extent.height / 2);
      EXPECT_EQ(pixels[center + extent.width / 4], 64);
      EXPECT_EQ(pixels[center + extent.width / 2], 191);
      EXPECT_EQ(pixels[center + extent.width * 3 / 4], 0);
      EXPECT_EQ(pixels[extent.width * (extent.height / 8) + extent.width / 2], 0);
      // The guide separates the two regions across the long upsampled axis.
      if (extent.width == 1024) {
        EXPECT_LT(pixels[center + edge - 2], 85);
        EXPECT_GT(pixels[center + edge + 1], 170);
      }
    }
  }
}

TEST(AiMaskEditSessionTest, PortraitRecipeReopensWithoutInference) {
  test::TestTempDirectory temp;
  const auto              path = temp / "portrait.db";
  PortraitRunner          runner;
  AiMaskEditSession       session(runner, ImageForPortrait());
  for (const auto& [kind, request, key] : kPortraits) {
    SCOPED_TRACE(key);
    ASSERT_EQ(session.AddTask(kind, kind == Clothes ? Subtract : Add).status,
              AiMaskStepStatus::Applied);
    EXPECT_EQ(runner.calls.back(), request);
  }
  const auto inside = 100 * 256 + 128;
  EXPECT_EQ(session.Coverage()[inside], 64);
  ASSERT_TRUE(session.Undo());
  EXPECT_EQ(session.Coverage()[inside], 191);
  ASSERT_TRUE(session.Redo());
  EXPECT_EQ(session.Coverage()[inside], 64);
  ASSERT_EQ(session.SetEdgeAdjustment({2.5f, -3}).status, AiMaskStepStatus::Applied);
  EXPECT_EQ(runner.calls.size(), 5u);
  const auto [asset, source] = session.PrepareCommit();
  EXPECT_EQ(source.edge, (AiMaskEdgeAdjustment{2.5f, -3}));
  EXPECT_EQ(source.model_set_id, "alcedo-ai-mask-v2");
  EXPECT_EQ(asset.pixels.size(), asset.descriptor.extent.width * asset.descriptor.extent.height);
  const auto& bounds = asset.descriptor.reference_bounds;
  // Locate the nonzero region independently of the interpolation kernel width.
  unsigned    left = 256, top = 256, right = 0, bottom = 0;
  for (unsigned i = 0; i < session.Coverage().size(); ++i) {
    if (session.Coverage()[i] == 0) continue;
    left   = std::min(left, i % 256);
    right  = std::max(right, i % 256);
    top    = std::min(top, i / 256);
    bottom = std::max(bottom, i / 256);
  }
  EXPECT_EQ(bounds.x, (left - 1) / 256.f);
  EXPECT_EQ(bounds.y, (top - 1) / 256.f);
  EXPECT_EQ(bounds.w, (right - left + 3) / 256.f);
  EXPECT_EQ(bounds.h, (bottom - top + 3) / 256.f);
  EXPECT_EQ(asset.descriptor.extent, (Extent2D{right - left + 3, bottom - top + 3}));
  const auto recipe = AiMaskRecipeToJson(source.recipe);
  ASSERT_EQ(recipe.size(), kPortraits.size());
  for (unsigned i = 0; i < recipe.size(); ++i) {
    EXPECT_EQ(recipe[i].at("task"), kPortraits[i].key);
    EXPECT_EQ(recipe[i].size(), 2u);
  }
  const auto encoded = MaskSourceToJson(source).dump();
  {
    Storage storage(path);
    ASSERT_TRUE(storage.OpenSession().MaskAssets().Put(asset));
  }
  Storage    reopened(path);
  const auto restored =
      std::get<AiSegmentationMaskSource>(MaskSourceFromJson(nlohmann::json::parse(encoded)));
  EXPECT_EQ(restored, source);
  auto image         = ImageForPortrait();
  image.model_set_id = "alcedo-ai-mask-v1";
  PortraitRunner    offline;
  AiMaskEditSession edit(offline, image, restored,
                         reopened.OpenSession().MaskAssets().Read(restored.asset_key));
  EXPECT_TRUE(std::ranges::equal(edit.Coverage(), session.Coverage()));
  EXPECT_EQ(edit.PrepareCommit().first.pixels, asset.pixels);
  EXPECT_EQ(edit.PrepareCommit().second, source);
  EXPECT_EQ(edit.AddTask(Subject, Add).status, AiMaskStepStatus::UpdateRequired);
  EXPECT_EQ(edit.SetEdgeAdjustment({1.f, 1}).status, AiMaskStepStatus::Applied);
  EXPECT_TRUE(edit.Undo());
  EXPECT_EQ(edit.PrepareCommit().second, source);
  EXPECT_TRUE(offline.calls.empty());
}

TEST(AiMaskEditSessionTest, InvalidPortraitReplyKeepsPreviewAndRedoUntilExplicitRetry) {
  PortraitRunner    runner;
  AiMaskEditSession session(runner, ImageForPortrait());
  ASSERT_EQ(session.AddTask(Skin, Add).status, AiMaskStepStatus::Applied);
  ASSERT_EQ(session.SetEdgeAdjustment({1, 1}).status, AiMaskStepStatus::Applied);
  ASSERT_TRUE(session.Undo());
  const auto before = session.PrepareCommit();
  const auto reject = [&](AiMaskStepStatus status = AiMaskStepStatus::Failed) {
    const auto count = runner.calls.size();
    EXPECT_EQ(session.AddTask(Hair, Subtract).status, status);
    EXPECT_EQ(runner.calls.size(), count + 1);
    EXPECT_TRUE(session.CanRedo());
    EXPECT_EQ(session.PrepareCommit().second, before.second);
    EXPECT_EQ(session.PrepareCommit().first.pixels, before.first.pixels);
    runner.reply = PortraitGrid();
  };
  runner.reply.status.ok = false;
  reject();
  runner.reply           = {};
  runner.reply.status.ok = true;
  reject(AiMaskStepStatus::NotFound);
  runner.reply.mask_width  = 128;
  runner.reply.mask_height = 512;
  reject();
  runner.reply.mask_box.x0 = 1;
  runner.reply.mask_box.x1 = 0;
  reject();
  runner.reply.alpha_values.pop_back();
  reject();
  runner.reply.mask_kind = SegmentationTaskMaskKind::kNone;
  reject();
  runner.reply.people.emplace_back();
  reject();
  for (const float invalid : {-0.01f, 1.01f, std::numeric_limits<float>::quiet_NaN(),
                              std::numeric_limits<float>::infinity()}) {
    runner.reply.alpha_values.back() = invalid;
    reject();
  }
  std::ranges::fill(runner.reply.alpha_values, 0.49f);
  reject();
  runner.reply.alpha_values[100 * 256 + 128] = 0.5f;
  ASSERT_EQ(session.AddTask(Hair, Subtract).status, AiMaskStepStatus::Applied);
  EXPECT_FALSE(session.CanRedo());
  EXPECT_NE(session.PrepareCommit().first.key, before.first.key);
}

TEST(AiMaskEditSessionTest, PortraitTaskFailureKeepsSelection) {
  PortraitRunner    runner;
  AiMaskEditSession session(runner, ImageForPortrait());
  ASSERT_EQ(session.AddTask(Skin, Add).status, AiMaskStepStatus::Applied);
  ASSERT_EQ(session.SetEdgeAdjustment({2.5f, -3}).status, AiMaskStepStatus::Applied);
  const auto before         = session.PrepareCommit();
  const auto count          = session.StateCount();
  runner.reply.status.ok    = false;
  runner.reply.status.error = "Permission denied reading portrait model";
  const auto failed         = session.AddTask(FaceSkin, Subtract);
  EXPECT_EQ(failed.status, AiMaskStepStatus::Failed);
  EXPECT_NE(failed.message.find("Permission denied"), std::string::npos);
  EXPECT_EQ(session.StateCount(), count);
  EXPECT_EQ(session.PrepareCommit().second, before.second);
  EXPECT_EQ(session.PrepareCommit().first.pixels, before.first.pixels);
  ASSERT_EQ(runner.calls.size(), 2u);
  runner.reply = PortraitGrid();
  ASSERT_EQ(session.AddTask(FaceSkin, Subtract).status, AiMaskStepStatus::Applied);
  EXPECT_EQ(runner.calls, (std::vector{SegmentationTask::kSkin, SegmentationTask::kFaceSkin,
                                       SegmentationTask::kFaceSkin}));
  EXPECT_EQ(session.StateCount(), count + 1);
  EXPECT_NE(session.PrepareCommit().first.key, before.first.key);
  ASSERT_TRUE(session.Undo());
  EXPECT_EQ(session.PrepareCommit().second, before.second);
}

TEST(AiMaskEditSessionTest, PortraitRequiresUpdateOnlyForNewTasksOnVersionOne) {
  PortraitRunner runner;
  auto           image = ImageForPortrait();
  image.model_set_id   = "alcedo-ai-mask-v1";
  AiMaskEditSession session(runner, image);
  ASSERT_EQ(session.AddTask(Subject, Add).status, AiMaskStepStatus::Applied);
  const auto previous = session.PrepareCommit().second;
  for (const auto& item : kPortraits) {
    EXPECT_EQ(session.AddTask(item.kind, Add).status, AiMaskStepStatus::UpdateRequired);
    EXPECT_EQ(session.PrepareCommit().second, previous);
  }
  EXPECT_EQ(runner.calls.size(), 1u);
  EXPECT_EQ(session.AddTask(Sky, Add).status, AiMaskStepStatus::Applied);
  EXPECT_EQ(runner.calls.size(), 2u);
}

TEST(AiMaskEditSessionTest, UnknownTasksAndPortraitPersonTogglesFailBeforeMutation) {
  PortraitRunner    runner;
  AiMaskEditSession session(runner, ImageForPortrait());
  EXPECT_EQ(session.AddTask(static_cast<AiMaskTaskKind>(255), Add).status,
            AiMaskStepStatus::Rejected);
  EXPECT_EQ(session.AddTask(Skin, static_cast<AiMaskComponentOperation>(255)).status,
            AiMaskStepStatus::Rejected);
  EXPECT_EQ(session.TogglePerson(0).status, AiMaskStepStatus::Rejected);
  EXPECT_TRUE(runner.calls.empty());
  EXPECT_FALSE(session.CanUndo());
  for (const auto& item : kPortraits) {
    nlohmann::json data   = {{{"operation", "add"}, {"task", item.key}}};
    auto           recipe = AiMaskRecipeFromJson(data);
    EXPECT_EQ(AiMaskRecipeToJson(recipe), data);
    data[0]["person_toggles"] = nlohmann::json::array();
    EXPECT_THROW((void)AiMaskRecipeFromJson(data), std::runtime_error);
    data[0].erase("person_toggles");
    data[0]["task"] = "unknown";
    EXPECT_THROW((void)AiMaskRecipeFromJson(data), std::runtime_error);
    std::get<AiMaskTaskComponent>(recipe.components.front().content).person_toggles.emplace_back();
    EXPECT_THROW((void)AiMaskRecipeToJson(recipe), std::runtime_error);
  }
}

}  // namespace
}  // namespace altraw
