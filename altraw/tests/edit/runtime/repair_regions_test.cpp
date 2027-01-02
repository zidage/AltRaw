//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstddef>
#include <initializer_list>
#include <stdexcept>
#include <vector>

#include "edit/geometry/render_request.hpp"
#include "edit/geometry/types.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/repair_operation.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/operators/models/sharpen_model.hpp"
#include "edit/runtime/develop_compile_source.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/pipeline_point_sample.hpp"
#include "edit/runtime/repair_placement.hpp"

namespace altraw {
namespace {

constexpr Extent2D             kSize{1024, 1024};
constexpr DevelopCompileSource kGrid{DevelopInputKind::DirectRgb, kSize, kSize, kSize};

auto                           View() -> RenderRequest {
  RenderRequest request;
  request.view.visible_rect_in_edit_space = {0.25f, 0.25f, 0.125f, 0.125f};
  return request;
}

auto Photo(std::initializer_list<RepairOperation> repairs) -> PipelineDocument {
  auto                                document = CreateDefaultPipelineDocument();
  std::vector<const RepairOperation*> order;
  for (const auto& repair : repairs) order.push_back(&repair);
  document.SetRepairs(order);
  return document;
}

TEST(RepairRegions, DistantSourceKeepsSmallReadRegions) {
  const auto empty = GraphCompiler::Compile(Photo({}), kGrid, View());
  for (const float x : {320.5f, 960.5f}) {
    const auto doc  = Photo({{"spot", {{280.5f, 310.5f}}, 4, {x, 300.5f}, RepairMode::Heal, true}});
    const auto plan = GraphCompiler::Compile(doc, kGrid, View());
    const auto reads = plan.RequiredRepairReads(plan.frame_reads);
    ASSERT_EQ(reads.size(), 1U);
    EXPECT_EQ(reads.front().target, (RectI{275, 305, 11, 11}));
    EXPECT_EQ(reads.front().source, (RectI{static_cast<int>(x) - 5, 295, 11, 11}));
    EXPECT_EQ(plan.geometry.required_decoded_region, empty.geometry.required_decoded_region);
    EXPECT_EQ(plan.frame_reads.margin, empty.frame_reads.margin);
    EXPECT_EQ(plan.output_region, empty.output_region);
    EXPECT_EQ(plan.scene_bytes, empty.scene_bytes);
  }
}

TEST(RepairRegions, EarlierOffscreenRepairFeedsVisibleSource) {
  // The visible repair reads x = 797..803. Only its boundary needs the write at 797.
  const auto doc =
      Photo({{"unrelated", {{540.5f, 300.5f}}, 1, {0, 0}, RepairMode::Heal, true},
             {"first", {{660.5f, 300.5f}}, 2, {975.5f, 500.5f}, RepairMode::Clone, true},
             {"disabled", {{800.5f, 300.5f}}, 1, {0, 0}, RepairMode::Heal, false},
             {"second", {{797.5f, 300.5f}}, 0.4f, {660.5f, 300.5f}, RepairMode::Heal, true},
             {"visible", {{300.5f, 300.5f}}, 2, {800.5f, 300.5f}, RepairMode::Heal, true},
             {"later", {{800.5f, 300.5f}}, 2, {0, 0}, RepairMode::Heal, true}});
  const auto  plan  = GraphCompiler::Compile(doc, kGrid, View());
  const auto& reads = plan.repair_reads;
  ASSERT_EQ(reads.size(), 3U);
  EXPECT_EQ(reads[0].operation_index, 1U);
  EXPECT_EQ(reads[1].operation_index, 3U);
  EXPECT_EQ(reads[2].operation_index, 4U);
  EXPECT_EQ(reads[0].source, (RectI{972, 497, 7, 7}));
  EXPECT_TRUE(reads[1].source.Contains(660, 300));
  EXPECT_EQ(reads[2].source, (RectI{797, 297, 7, 7}));
  EXPECT_FALSE(plan.geometry.required_decoded_region.Contains(797, 300));
}

TEST(RepairRegions, VisibleStrokeKeepsEarlierWriteAtItsOffscreenTargetBoundary) {
  const auto doc =
      Photo({{"first", {{602.5f, 300.5f}}, 0.25f, {750.5f, 300.5f}, RepairMode::Heal, true},
             {"stroke",
              {{300.5f, 300.5f}, {600.5f, 300.5f}},
              1,
              {300.5f, 500.5f},
              RepairMode::Clone,
              true}});
  const auto plan = GraphCompiler::Compile(doc, kGrid, View());
  ASSERT_EQ(plan.repair_reads.size(), 2U);
  EXPECT_EQ(plan.repair_reads[0].operation_index, 0U);
  EXPECT_EQ(plan.repair_reads[1].target, (RectI{298, 298, 305, 5}));
  EXPECT_EQ(plan.repair_reads[1].source, (RectI{298, 498, 305, 5}));
}

TEST(RepairRegions, GapBetweenDabsDoesNotRequireAnInvisibleSource) {
  const auto doc  = Photo({{"gap", {{120, 300}, {600, 300}}, 4, {0, 0}, RepairMode::Heal, true},
                           {"disabled", {{300, 300}}, 4, {0, 0}, RepairMode::Heal, false}});
  auto       plan = GraphCompiler::Compile(doc, kGrid, View());
  EXPECT_TRUE(plan.repair_reads.empty());
  auto moved                              = View();
  moved.view.visible_rect_in_edit_space.x = 0.5f;
  GraphCompiler::BindFrameGeometry(plan, doc, moved);
  ASSERT_EQ(plan.repair_reads.size(), 1U);
  EXPECT_EQ(plan.repair_reads.front().source.y, 0);
  EXPECT_EQ(plan.repair_reads.front().target.y, 300);
}

TEST(RepairRegions, RotatedCropKeepsReferenceCenters) {
  constexpr Extent2D         reference{1001, 799};
  constexpr Extent2D         decoded{421, 313};
  const DevelopCompileSource grid{DevelopInputKind::Raster, decoded, decoded, reference};
  const Vector2              target{500.5f, 399.5f};
  const Vector2              source{102.25f, 680.75f};
  auto                       doc  = Photo({{"spot", {target}, 12, source, RepairMode::Heal, true}});
  const auto                 full = GraphCompiler::Compile(doc, grid, {});
  doc.Geometry().SetCropRect({0.4f, 0.4f, 0.2f, 0.2f});
  doc.Geometry().SetRotationDegrees(27);
  RenderRequest request;
  request.resolution.render_scale = 0.63f;
  const auto plan                 = GraphCompiler::Compile(doc, grid, request);
  ASSERT_EQ(full.repair_reads.size(), 1U);
  ASSERT_EQ(plan.RequiredRepairReads(plan.frame_reads).size(), 1U);
  const auto& read = plan.repair_reads.front();
  EXPECT_EQ(read.target, full.repair_reads.front().target);
  EXPECT_EQ(read.source, full.repair_reads.front().source);
  EXPECT_EQ(read.target, (RectI{204, 150, 13, 13}));
  EXPECT_EQ(read.source.width, read.target.width + 1);
  EXPECT_EQ(read.source.height, read.target.height + 1);
  EXPECT_FALSE(plan.geometry.required_decoded_region.Contains(read.source.x, read.source.y));
  const auto    center = TransformPoint(InvertAffine(plan.geometry.decoded_to_reference), target);
  const Vector2 aligned{center.x - read.target.x + read.source.x + read.source_fraction.x,
                        center.y - read.target.y + read.source.y + read.source_fraction.y};
  const auto    actual = TransformPoint(plan.geometry.decoded_to_reference, aligned);
  EXPECT_NEAR(actual.x, source.x, 0.0001f);
  EXPECT_NEAR(actual.y, source.y, 0.0001f);
  EXPECT_EQ(doc.Repairs().front().Source(), source);
}

TEST(RepairRegions, ClippedStrokeAtCornerTranslatesOnlyValidNeighbors) {
  const auto doc =
      Photo({{"corner",
              {{-2.5f, 0.5f}, {0.5f, 0.5f}, {3.5f, 2.5f}},
              2,
              {97.5f, 200.5f},
              RepairMode::Heal,
              true},
             {"outside", {{-1.5f, -1.5f}}, 2, {0, 0}, RepairMode::Heal, true},
             {"opposite", {{1023.5f, 1023.5f}}, 1, {30.5f, 30.5f}, RepairMode::Clone, true}});
  const auto plan = GraphCompiler::Compile(doc, kGrid, {});
  ASSERT_EQ(plan.repair_reads.size(), 2U);
  EXPECT_EQ(plan.repair_reads[0].target, (RectI{0, 0, 7, 6}));
  EXPECT_EQ(plan.repair_reads[0].source, (RectI{100, 200, 7, 6}));
  EXPECT_EQ(plan.repair_reads[1].target, (RectI{1021, 1021, 3, 3}));
  EXPECT_EQ(plan.repair_reads[1].source, (RectI{28, 28, 3, 3}));
}

TEST(RepairRegions, SharpenSupportFindsRepairWithoutChangingMargin) {
  auto doc  = Photo({{"spot", {{250.5f, 300.5f}}, 1, {900.5f, 900.5f}, RepairMode::Heal, true}});
  auto plan = GraphCompiler::Compile(doc, kGrid, View());
  EXPECT_TRUE(plan.repair_reads.empty());
  auto* sharpen = dynamic_cast<GradeSharpenModel*>(
      doc.PrimaryGrade()->FindAdjustmentByType(type_ids::GradeSharpen()));
  ASSERT_NE(sharpen, nullptr);
  sharpen->ApplyUpdate({.amount = 50.0f, .radius = 2.0f});
  GraphCompiler::BindFrameGeometry(plan, doc, View());
  ASSERT_EQ(plan.repair_reads.size(), 1U);
  EXPECT_EQ(plan.frame_reads.margin, 8U);
  EXPECT_EQ(plan.output_region, (RectI{8, 8, 128, 128}));
  EXPECT_EQ(plan.geometry.render_extent, (Extent2D{144, 144}));
  doc.SetRepairs({});
  GraphCompiler::BindFrameGeometry(plan, doc, View());
  EXPECT_TRUE(plan.repair_reads.empty());
  EXPECT_EQ(plan.frame_reads.margin, 8U);
}

TEST(RepairRegions, FilterTapsOutsideVisibleRectangleSelectEarlierTexels) {
  // Separate the rows so neither repair supplies a boundary texel of the other.
  const auto doc =
      Photo({{"cubic", {{254.5f, 330.5f}}, 0.25f, {750, 330}, RepairMode::Heal, true},
             {"linear", {{255.5f, 300.5f}}, 0.25f, {850, 300}, RepairMode::Heal, true}});
  auto request = View();
  request.view.visible_rect_in_edit_space.w -= 0.5f / 1024;
  const auto preview = GraphCompiler::Compile(doc, kGrid, request);
  ASSERT_EQ(preview.repair_reads.size(), 1U);
  EXPECT_EQ(preview.repair_reads[0].operation_index, 1U);
  request.resolution.quality = RenderQuality::Export;
  const auto output          = GraphCompiler::Compile(doc, kGrid, request);
  ASSERT_EQ(output.repair_reads.size(), 2U);
  EXPECT_EQ(output.repair_reads[0].operation_index, 0U);
}

TEST(RepairRegions, FractionalSourceKeepsOnlyCompleteTapsAndManualPlacementStaysStrict) {
  const auto doc =
      Photo({{"bad-edge", {{300.5f, 300.5f}}, 2, {1020.75f, 300.5f}, RepairMode::Heal, true},
             {"ok", {{750.5f, 750.5f}}, 3, {900.5f, 900.5f}, RepairMode::Heal, true}});
  auto previous                            = View();
  previous.view.visible_rect_in_edit_space = {0.6875f, 0.6875f, 0.125f, 0.125f};
  auto plan                                = GraphCompiler::Compile(doc, kGrid, previous);
  ASSERT_EQ(plan.repair_reads.size(), 1U);
  EXPECT_EQ(plan.repair_reads.front().operation_index, 1U);
  GraphCompiler::BindFrameGeometry(plan, doc, {});
  ASSERT_EQ(plan.repair_reads.size(), 2U);
  const auto& read = plan.repair_reads.front();
  EXPECT_EQ(read.target, (RectI{297, 297, 6, 7}));
  EXPECT_EQ(read.source, (RectI{1017, 297, 7, 7}));
  EXPECT_EQ(read.source_fraction.x, 0.25f);
  EXPECT_THROW(compiler::ValidateRepairPlacement(doc.Repairs().front(), plan.geometry),
               std::runtime_error);
}

TEST(RepairRegions, DecodeChangesKeepTheStrokeOffsetAndRestoreTheFullSource) {
  const auto doc =
      Photo({{"edge", {{4206, 650}, {4455, 1197}}, 13, {4235, 593}, RepairMode::Heal, true}});
  constexpr Extent2D full{4498, 6742}, bayer{4490, 6734}, thumb{1116, 1678};
  for (const auto grid : {DevelopCompileSource{DevelopInputKind::DenoisedRgb, full, full, full},
                          DevelopCompileSource{DevelopInputKind::BayerCfa, bayer, bayer, bayer},
                          DevelopCompileSource{DevelopInputKind::BayerCfa, thumb, thumb, bayer},
                          DevelopCompileSource{DevelopInputKind::DenoisedRgb, full, full, full}}) {
    const auto plan = GraphCompiler::Compile(doc, grid, {});
    ASSERT_EQ(plan.repair_reads.size(), 1U);
    const auto& read = plan.repair_reads.front();
    EXPECT_EQ(read.source.X1(), grid.develop_output_extent.width);
    EXPECT_EQ(read.target.X1(), grid.develop_output_extent == thumb  ? 1108
                                : grid.develop_output_extent == full ? 4469
                                                                     : 4461);
    const auto& scale = plan.geometry.decoded_to_reference.m;
    EXPECT_NEAR((read.source.x - read.target.x + read.source_fraction.x) * scale[0], 29, 1e-4);
    EXPECT_NEAR((read.source.y - read.target.y + read.source_fraction.y) * scale[4], -57, 1e-4);
    EXPECT_EQ(doc.Repairs().front().Source(), (Vector2{4235, 593}));
  }
}

TEST(RepairRegions, MissingSourcesAndClippedDabsCreateNoReadsOrDependencies) {
  const auto doc =
      Photo({{"outside", {{300, 300}}, 2, {2000, 300}, RepairMode::Heal, true},
             {"boundary-only", {{300, 300}}, 2, {1026, 300}, RepairMode::Clone, true},
             {"offscreen", {{800, 300}, {300, 300}}, 4, {200.5f, 300}, RepairMode::Heal, true},
             {"visible", {{320, 300}}, 2, {300, 300}, RepairMode::Clone, true}});
  const auto view = GraphCompiler::Compile(doc, kGrid, View());
  ASSERT_EQ(view.repair_reads.size(), 1U);
  EXPECT_EQ(view.repair_reads[0].operation_index, 3U);
  const auto full = GraphCompiler::Compile(doc, kGrid, {});
  ASSERT_EQ(full.repair_reads.size(), 2U);
  EXPECT_EQ(full.repair_reads[0].operation_index, 2U);
  EXPECT_EQ(full.repair_reads[0].source.x, 0);
  EXPECT_EQ(full.repair_reads[0].target.x, 600);
  EXPECT_EQ(full.repair_reads[0].source_fraction.x, 0.5f);
  EXPECT_EQ(full.repair_reads[1].batch_begin, 0U);
}

TEST(RepairRegions, LargeDecodedPatchRejectsOverflowBeforeAllocatingPixels) {
  constexpr Extent2D         size{1500000000, 1500000000};
  constexpr Extent2D         reference{3000, 3000};
  const DevelopCompileSource grid{DevelopInputKind::DirectRgb, size, size, reference};
  const auto doc = Photo({{"large", {{1500, 1500}}, 1300, {1500, 1500}, RepairMode::Heal, true}});
  EXPECT_THROW((void)GraphCompiler::Compile(doc, grid, {}), std::overflow_error);
}

TEST(RepairRegions, CacheHitWithOnlyCameraObservationSkipsSceneRepairs) {
  const auto doc  = Photo({{"spot", {{300, 300}}, 2, {800, 300}, RepairMode::Heal, true}});
  const auto plan = GraphCompiler::Compile(doc, kGrid, View());
  PipelinePointSampleRequest sample;
  sample.stage     = PipelineSampleStage::DevelopCameraRgb;
  const auto reads = GraphCompiler::BindFrameReads(
      plan, doc, {.sample = &sample},
      [&](const CompiledPassOutput& output) { return output.value == plan.develop_output; });
  EXPECT_FALSE(reads.required_passes.empty());
  EXPECT_TRUE(plan.RequiredRepairReads(reads).empty());
  const auto fresh = GraphCompiler::BindFrameReads(plan, doc);
  ASSERT_EQ(plan.RequiredRepairReads(fresh).size(), 1U);
  EXPECT_EQ(plan.RequiredRepairReads(fresh).data(), plan.repair_reads.data());
}

}  // namespace
}  // namespace altraw
