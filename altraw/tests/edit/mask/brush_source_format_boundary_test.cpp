//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/editor_adjustment_types.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/history/pipeline_history_format.hpp"
#include "edit/mask/brush_raster_encoding.hpp"
#include "edit/mask/brush_stroke.hpp"
#include "edit/mask/mask_model.hpp"
#include "edit/runtime/content_key.hpp"
#include "grade_owned_mask_support.hpp"
#include "json.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace altraw {
namespace {

auto TestRoot(std::string_view name) -> std::filesystem::path {
  return std::filesystem::path{"build/tmp/brush_source_format_boundary"} / name;
}

auto ReadFileBytes(const std::filesystem::path& path) -> std::string {
  std::ifstream stream(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

auto PrimaryGradeJson(nlohmann::json& document_json) -> nlohmann::json& {
  for (auto& node : document_json.at("nodes")) {
    if (node.at("id") == "grade.primary") {
      return node;
    }
  }
  throw std::runtime_error("document JSON is missing grade.primary");
}

TEST(BrushSourceFormatBoundary, CurrentHistoryIdentitiesMatchPublishedConstants) {
  EXPECT_EQ(kProjectFileVersion, "0.17.0");
  EXPECT_EQ(kMinSupportedProjectFileVersion, "0.10.0");
  EXPECT_EQ(kMaxSupportedProjectFileVersion, "0.17.0");
  EXPECT_EQ(kPackedProjectFormatVersion, 7u);
  EXPECT_EQ(kPipelineDocumentFormatVersion, 7u);
  EXPECT_EQ(kImageEditSchemaVersion, 5u);
  EXPECT_EQ(kCommitFormatVersion, 5u);
  EXPECT_EQ(kChainFormatVersion, 5u);
  EXPECT_EQ(kPipelineEditBatchFormatVersion, 4u);
  EXPECT_EQ(kRootStateFormatVersion, 5u);
  EXPECT_EQ(kCheckpointStateFormatVersion, 5u);
  EXPECT_EQ(kMiniGitJournalRecordFormatVersion, 7u);
  EXPECT_EQ(kAdjustmentTransferSchema, "alcedo.adjustment_transfer.v7");
  EXPECT_EQ(kMaskAssetFormatVersion, 1u);
  EXPECT_EQ(kMaskAssetPackedR8FormatId, 1u);
  EXPECT_EQ(kMaximumRasterMaskAxis, 4096u);
  EXPECT_EQ(kBrushSourceFormatVersion, 2u);
  EXPECT_EQ(kBrushRasterAlgorithmVersion, 1u);
  EXPECT_EQ(kProjectMaskCacheFormatVersion, 1u);
  EXPECT_EQ(kBrushDabSpacingRadiusFraction, 0.25f);
  EXPECT_EQ(kMaskImplementationVersion, 4u);
  EXPECT_EQ(static_cast<std::uint8_t>(BrushStrokeMode::Paint), 0);
  EXPECT_EQ(static_cast<std::uint8_t>(BrushStrokeMode::Erase), 1);
}

TEST(BrushSourceFormatBoundary, RasterOnlyFormatIsRejectedBeforeCacheCleanup) {
  const auto root = TestRoot("raster_only_rejected");
  std::error_code ignored;
  std::filesystem::remove_all(root, ignored);
  std::filesystem::create_directories(root);
  auto json = CreateDefaultPipelineDocument().ToJson();
  PrimaryGradeJson(json)["masks"] = nlohmann::json::array(
      {nlohmann::json{{"id", "mask.brush"},
                      {"display_name", "Brush"},
                      {"enabled", true},
                      {"deletion_protected", false},
                      {"opacity", 1.0},
                      {"invert", false},
                      {"source",
                       {{"asset_key", "0123456789abcdef0123456789abcdef"},
                        {"feather_radius", 0.0},
                        {"height", 1},
                        {"kind", "brush"},
                        {"reference_bounds", nlohmann::json::array({0.0, 0.0, 1.0, 1.0})},
                        {"width", 1}}},
                      {"color_range", nullptr},
                      {"luminance_range", nullptr}}});
  const auto source_path = root / "pipeline.json";
  const auto cache_path  = root / "0123456789abcdef0123456789abcdef.r8mask";
  {
    std::ofstream stream(source_path, std::ios::binary | std::ios::trunc);
    stream << json.dump();
  }
  {
    std::ofstream stream(cache_path, std::ios::binary | std::ios::trunc);
    stream << "dummy-cache-bytes";
  }
  const auto source_before = ReadFileBytes(source_path);
  const auto cache_before  = ReadFileBytes(cache_path);
  EXPECT_THROW(
      {
        try {
          (void)PipelineDocument::FromJson(nlohmann::json::parse(source_before));
        } catch (const std::runtime_error& error) {
          EXPECT_NE(std::string{error.what()}.find("brush raster-only asset_key encoding is not supported"),
                    std::string::npos);
          throw;
        }
      },
      std::runtime_error);
  EXPECT_EQ(ReadFileBytes(source_path), source_before);
  EXPECT_EQ(ReadFileBytes(cache_path), cache_before);
  EXPECT_TRUE(std::filesystem::exists(cache_path));
  EXPECT_NE(source_before.find("asset_key"), std::string::npos);
}

TEST(BrushSourceFormatBoundary, UnsupportedPipelineDocumentFormatLeavesSourceFileUnchanged) {
  const auto root = TestRoot("unsupported_document");
  std::error_code ignored;
  std::filesystem::remove_all(root, ignored);
  std::filesystem::create_directories(root);
  auto json = CreateDefaultPipelineDocument().ToJson();
  json["format_version"] = 4;
  const auto path        = root / "pipeline.json";
  {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream << json.dump();
  }
  const auto before = ReadFileBytes(path);
  EXPECT_THROW((void)PipelineDocument::FromJson(nlohmann::json::parse(before)), std::runtime_error);
  EXPECT_EQ(ReadFileBytes(path), before);
  EXPECT_NE(before.find("\"format_version\":4"), std::string::npos);
}

TEST(BrushSourceFormatBoundary, UnknownBrushSourceKindIsRejectedWithoutDocumentMutation) {
  auto       document = CreateDefaultPipelineDocument();
  const auto before   = document.ToJson().dump();
  auto json = document.ToJson();
  PrimaryGradeJson(json)["masks"] = nlohmann::json::array(
      {nlohmann::json{{"id", "mask.bad"},
                      {"display_name", ""},
                      {"enabled", true},
                      {"deletion_protected", false},
                      {"opacity", 1.0},
                      {"invert", false},
                      {"source", {{"kind", "vector_path"}}},
                      {"color_range", nullptr},
                      {"luminance_range", nullptr}}});
  EXPECT_THROW((void)PipelineDocument::FromJson(json), std::runtime_error);
  EXPECT_EQ(document.ToJson().dump(), before);
}

TEST(BrushSourceFormatBoundary, OrdinaryAdjustmentPathStillRejectsMaskTargets) {
  EditorParameterTarget target;
  target.owner_kind = EditorParameterOwnerKind::ColorGradeMask;
  target.node_id    = NodeId{"grade.primary"};
  target.mask_id    = "mask.1";
  target.field_key  = "opacity";
  EXPECT_EQ(DescribeEditorParameterTargetError(target, "opacity"),
            "Mask parameter targets are rejected until NM3");
}

TEST(BrushSourceFormatBoundary, BrushDabCoverageQuantizesWithRoundHalfUpAndHardEdge) {
  EXPECT_EQ(QuantizeMaskCoverageToR8(0.0f), 0);
  EXPECT_EQ(QuantizeMaskCoverageToR8(1.0f), 255);
  EXPECT_EQ(QuantizeMaskCoverageToR8(0.5f), 128);
  EXPECT_THROW((void)QuantizeMaskCoverageToR8(std::numeric_limits<float>::quiet_NaN()),
               std::invalid_argument);
  EXPECT_FLOAT_EQ(BrushDabCoverage(0.0f, 10.0f, 1.0f, 1.0f), 1.0f);
  EXPECT_FLOAT_EQ(BrushDabCoverage(10.0f, 10.0f, 0.5f, 1.0f), 0.5f);
  EXPECT_FLOAT_EQ(BrushDabCoverage(10.01f, 10.0f, 1.0f, 1.0f), 0.0f);
  EXPECT_FLOAT_EQ(BrushDabCoverage(5.0f, 10.0f, 1.0f, 0.5f), 1.0f);
  EXPECT_FLOAT_EQ(BrushDabCoverage(7.5f, 10.0f, 1.0f, 0.5f), 0.5f);
  EXPECT_FLOAT_EQ(BrushDabCoverage(10.0f, 10.0f, 1.0f, 0.5f), 0.0f);
  EXPECT_EQ(PaintBrushR8(30, 200), 200);
  EXPECT_EQ(PaintBrushR8(90, 200), 200);
  EXPECT_EQ(EraseBrushR8(200, 255), 0);
  EXPECT_EQ(EraseBrushR8(200, 0), 200);
  BrushCanonicalSample invalid;
  invalid.radius = 0.0f;
  EXPECT_THROW(ValidateBrushCanonicalSample(invalid), std::invalid_argument);
  EXPECT_THROW((void)BrushDabCoverage(-1.0f, 10.0f, 1.0f, 1.0f), std::invalid_argument);
}

TEST(BrushSourceFormatBoundary, CanonicalBrushRasterExtentCapsLongEdgeAt4096) {
  EXPECT_EQ(CanonicalBrushRasterExtent({800, 600}), (Extent2D{800, 600}));
  EXPECT_EQ(CanonicalBrushRasterExtent({8000, 4000}), (Extent2D{4096, 2048}));
  EXPECT_EQ(CanonicalBrushRasterExtent({4097, 1}), (Extent2D{4096, 1}));
  EXPECT_TRUE(CanonicalBrushReferenceBounds().IsFullFrame());
  EXPECT_THROW((void)CanonicalBrushRasterExtent({}), std::invalid_argument);
  const auto center = CanonicalBrushTexelReferenceCenter(0, 0, {4096, 2048}, {8000, 4000});
  EXPECT_NEAR(center.x, 0.5f * 8000.0f / 4096.0f, 1.0e-5f);
  EXPECT_NEAR(center.y, 0.5f * 4000.0f / 2048.0f, 1.0e-5f);
}

TEST(BrushSourceFormatBoundary, BrushFeatherRadiusMatchesNativeTexelScale) {
  const Extent2D     raster{64, 32};
  const Extent2D     full{64, 32};
  const auto         bounds = CanonicalBrushReferenceBounds();
  EXPECT_FLOAT_EQ(BrushFeatherRadiusToSourceTexels(10.0f, raster, bounds, full), 10.0f);
  NormalizedRect half = bounds;
  half.w              = 0.5f;
  EXPECT_NEAR(BrushFeatherRadiusToSourceTexels(10.0f, raster, half, full), 15.0f, 1.0e-5f);
}

TEST(BrushSourceFormatBoundary, PackedR8BilinearSampleMatchesNativeCenterFilter) {
  const std::vector<std::uint8_t> pixels{0, 255};
  EXPECT_FLOAT_EQ(SamplePackedR8Bilinear(pixels, {2, 1}, 0.5f, 0.5f), 0.5f);
  EXPECT_FLOAT_EQ(SamplePackedR8Bilinear(pixels, {2, 1}, -0.1f, 0.5f), 0.0f);
}

}  // namespace
}  // namespace altraw
