//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/static_execution_plan_cache.hpp"

#include <gtest/gtest.h>

#include <array>
#include <limits>
#include <stdexcept>

#include "../../support/scene_join.hpp"
#include "../graph/grade_owned_mask_support.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/operators/models/clarity_model.hpp"
#include "edit/operators/models/scalar_operator_model.hpp"
#include "edit/operators/models/sharpen_model.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "multi_grade_runtime_test_support.hpp"

namespace altraw {
namespace {

auto MakePrepared(DecodeRes decode_res = DecodeRes::FULL) -> PreparedRawInput {
  const auto pattern = gpu_dag_test::MakeRggbPattern();
  return RawInputLoader::FromUnpackedCfa(
      gpu_dag_test::MakeU16CfaPlane(64, 64, pattern), pattern, gpu_dag_test::DefaultLinearization(),
      gpu_dag_test::FullSensor(64, 64), decode_res);
}

TEST(GpuDagGraphCompiler, GraphCompilerNeedsRecompileIsFalseForUnchangedTopologyAndSourceLayout) {
  auto       document = CreateDefaultPipelineDocument();
  const auto prepared = MakePrepared();
  const auto plan     = GraphCompiler::CompileStatic(document, prepared.CompileSource());

  auto* exposure = dynamic_cast<ExposureModel*>(
      document.PrimaryGrade()->FindAdjustmentByType(type_ids::Exposure()));
  ASSERT_NE(exposure, nullptr);
  exposure->SetValue(0.75f);

  auto develop = document.Develop()->Params().Params();
  develop.wb_mode    = "custom";
  develop.custom_cct = 4200.0f;
  document.Develop()->Params().ReplaceParams(develop);

  auto drt = document.Drt()->Params().Params();
  drt.peak_luminance = 200.0f;
  document.Drt()->Params().ReplaceParams(drt);
  document.Geometry().SetCropRect({0.1f, 0.1f, 0.8f, 0.8f});
  document.Geometry().SetRotationDegrees(15.0f);

  EXPECT_FALSE(GraphCompiler::NeedsRecompile(plan, document, prepared.CompileSource()));
  EXPECT_EQ(plan.static_key, GraphCompiler::MakeStaticPlanKey(document, prepared.CompileSource()));
}

TEST(GpuDagGraphCompiler, GraphCompilerKeepsStaticPlanWhenStoredAdjustmentOrderChanges) {
  auto       document = CreateDefaultPipelineDocument();
  const auto prepared = MakePrepared();
  const auto plan     = GraphCompiler::CompileStatic(document, prepared.CompileSource());
  auto*      grade    = document.PrimaryGrade();
  grade->MoveAdjustment(grade->AdjustmentIdAt(0), grade->AdjustmentCount() - 1);

  // The fixed compile order makes stored adjustment order non-semantic: the
  // compiled stage sequence, parameter layout, and static plan are unchanged.
  EXPECT_FALSE(GraphCompiler::NeedsRecompile(plan, document, prepared.CompileSource()));
  EXPECT_EQ(plan.static_key, GraphCompiler::MakeStaticPlanKey(document, prepared.CompileSource()));
}

TEST(GpuDagGraphCompiler, GraphCompilerNeedsRecompileIsTrueWhenSourceExtentChanges) {
  auto       document = CreateDefaultPipelineDocument();
  const auto full     = MakePrepared(DecodeRes::FULL);
  const auto half     = MakePrepared(DecodeRes::HALF);
  const auto plan     = GraphCompiler::CompileStatic(document, full.CompileSource());

  EXPECT_TRUE(GraphCompiler::NeedsRecompile(plan, document, half.CompileSource()));
}

TEST(GpuDagGraphCompiler, GraphCompilerCompileDoesNotBakeViewportIntoStaticPlanKey) {
  auto           document = CreateDefaultPipelineDocument();
  const auto     prepared = MakePrepared();
  RenderRequest  preview;
  RenderRequest  viewport;
  viewport.view.visible_rect_in_edit_space = {0.25f, 0.25f, 0.5f, 0.5f};
  viewport.view.viewport_extent            = {48, 32};
  viewport.resolution.quality              = RenderQuality::Export;

  const auto preview_plan  = GraphCompiler::Compile(document, prepared.CompileSource(), preview);
  auto       viewport_plan = GraphCompiler::CompileStatic(document, prepared.CompileSource());
  const auto static_key    = viewport_plan.static_key;
  GraphCompiler::BindFrameGeometry(viewport_plan, document, viewport);

  EXPECT_EQ(preview_plan.static_key, viewport_plan.static_key);
  EXPECT_EQ(viewport_plan.static_key, static_key);
  EXPECT_NE(preview_plan.geometry.render_extent.width, viewport_plan.geometry.render_extent.width);
  EXPECT_FALSE(GraphCompiler::NeedsRecompile(preview_plan, document, prepared.CompileSource()));
}

TEST(GpuDagGraphCompiler, GraphCompilerBindsFrameGeometryWithoutChangingStaticPlanKey) {
  auto       document = CreateDefaultPipelineDocument();
  const auto prepared = MakePrepared();
  auto       plan     = GraphCompiler::CompileStatic(document, prepared.CompileSource());
  EXPECT_EQ(plan.geometry.render_extent.width, 0U);

  RenderRequest request;
  request.view.viewport_extent = {40, 30};
  const auto key_before        = plan.static_key;
  GraphCompiler::BindFrameGeometry(plan, document, request);
  EXPECT_EQ(plan.static_key, key_before);
  EXPECT_GT(plan.geometry.render_extent.width, 0U);
}

TEST(GpuDagGraphCompiler, ParameterAndViewportEditsKeepStaticPlan) {
  auto                      document = CreateDefaultPipelineDocument();
  const auto                prepared = MakePrepared();
  StaticExecutionPlanCache  cache;
  (void)cache.GetOrCompile(document, prepared.CompileSource());

  auto* exposure = dynamic_cast<ExposureModel*>(
      document.PrimaryGrade()->FindAdjustmentByType(type_ids::Exposure()));
  ASSERT_NE(exposure, nullptr);
  exposure->SetValue(-0.5f);
  auto drt = document.Drt()->Params().Params();
  drt.peak_luminance = 160.0f;
  document.Drt()->Params().ReplaceParams(drt);

  auto plan = cache.GetOrCompile(document, prepared.CompileSource());
  RenderRequest request;
  request.view.viewport_extent = {64, 48};
  GraphCompiler::BindFrameGeometry(plan, document, request);

  EXPECT_EQ(cache.GetStats().compiles, 1U);
  EXPECT_EQ(cache.GetStats().hits, 1U);
  EXPECT_EQ(cache.GetStats().misses, 1U);
  EXPECT_FALSE(GraphCompiler::NeedsRecompile(plan, document, prepared.CompileSource()));
}

TEST(GpuDagGraphCompiler, StaticExecutionPlanCacheRecompilesWhenMaskTopologyChanges) {
  auto                     document = CreateDefaultPipelineDocument();
  const auto               prepared = MakePrepared();
  StaticExecutionPlanCache cache;
  const auto               first = cache.GetOrCompile(document, prepared.CompileSource());
  ASSERT_NE(first.FirstGrade(), nullptr);
  EXPECT_FALSE(first.FirstGrade()->mask_stack.has_value());

  grade_mask_test::AddRadialMask(document, MaskId{"mask.radial"});
  const auto second = cache.GetOrCompile(document, prepared.CompileSource());

  EXPECT_EQ(cache.GetStats().compiles, 2U);
  EXPECT_EQ(cache.GetStats().misses, 2U);
  ASSERT_NE(second.FirstGrade(), nullptr);
  EXPECT_TRUE(second.FirstGrade()->mask_stack.has_value());
  EXPECT_TRUE(GraphCompiler::NeedsRecompile(first, document, prepared.CompileSource()));
}

TEST(GpuDagGraphCompiler, StaticExecutionPlanCacheRecompilesWhenSourceLayoutChanges) {
  auto                     document = CreateDefaultPipelineDocument();
  StaticExecutionPlanCache cache;
  (void)cache.GetOrCompile(document, MakePrepared(DecodeRes::FULL).CompileSource());
  (void)cache.GetOrCompile(document, MakePrepared(DecodeRes::HALF).CompileSource());
  EXPECT_EQ(cache.GetStats().compiles, 2U);
  EXPECT_EQ(cache.EntryCount(), 2U);
}

TEST(GpuDagGraphCompiler, StaticExecutionPlanCacheExposesHitMissAndCompileCounts) {
  auto                     document = CreateDefaultPipelineDocument();
  const auto               prepared = MakePrepared();
  StaticExecutionPlanCache cache(3);
  (void)cache.GetOrCompile(document, prepared.CompileSource());
  (void)cache.GetOrCompile(document, prepared.CompileSource());
  (void)cache.GetOrCompile(document, prepared.CompileSource());

  EXPECT_EQ(cache.GetStats().misses, 1U);
  EXPECT_EQ(cache.GetStats().hits, 2U);
  EXPECT_EQ(cache.GetStats().compiles, 1U);
  EXPECT_EQ(cache.BackendCapabilityVersion(), 3U);
}

constexpr DevelopCompileSource kGrid{
    DevelopInputKind::DirectRgb, {1024, 1024}, {1024, 1024}, {1024, 1024}};

TEST(GpuDagGraphCompiler, SharedRegionTakesTheUnion) {
  auto         doc = test::JoinedDocument();
  const NodeId left{"left"}, right{"right"};
  auto&        a =
      multi_grade_test::GradeAdjustment<GradeSharpenModel>(doc, left, type_ids::GradeSharpen());
  auto& b =
      multi_grade_test::GradeAdjustment<GradeSharpenModel>(doc, right, type_ids::GradeSharpen());
  // Three sigma plus the two-pixel apron gives supports of 8 and 32 at native resolution.
  a.ApplyUpdate({.amount = 50.0f, .radius = 2.0f});
  b.ApplyUpdate({.amount = 50.0f, .radius = 10.0f});
  const std::array ops{SceneOperation{OperatorTypeId{"test.join"}, GpuPassKind::SceneJoin}};
  auto             plan = GraphCompiler::CompileStatic(doc, kGrid, 0, ops);
  RenderRequest    request;
  request.view.visible_rect_in_edit_space = {0.25f, 0.25f, 0.25f, 0.25f};
  GraphCompiler::BindFrameGeometry(plan, doc, request);
  EXPECT_EQ(plan.frame_reads.margin, 32U);
  EXPECT_EQ(plan.output_region, (RectI{32, 32, 256, 256}));
  EXPECT_EQ(plan.geometry.render_extent, (Extent2D{320, 320}));
  EXPECT_EQ(plan.scene_bytes, 320U * 320U * 16U);
  EXPECT_EQ(plan.mask_bytes, 320U * 320U);
  b.SetRadius(9.0f);
  GraphCompiler::BindFrameGeometry(plan, doc, request);
  EXPECT_EQ(plan.frame_reads.margin, 29U);
  EXPECT_EQ(plan.output_region.x, 32);
  EXPECT_FALSE(GraphCompiler::NeedsRecompile(plan, doc, kGrid));
  auto& branch = *multi_grade_test::GradeNode(doc, "right");
  branch.SetMix(0.0f);
  GraphCompiler::BindFrameGeometry(plan, doc, request);
  EXPECT_EQ(plan.frame_reads.margin, 8U);
  EXPECT_EQ(plan.frame_reads.aliases.at(plan.FindGrade(right)->scene_output),
            plan.FindGrade(left)->scene_input);
  branch.SetMix(1.0f);
  b.SetRadius(10.0f);
  auto&        graph = doc.Graph();
  const PortId image{"image"};
  graph.Disconnect(NodeId{"grade.primary"}, image, right, image);
  graph.Connect(left, image, right, image);
  ASSERT_TRUE(GraphCompiler::NeedsRecompile(plan, doc, kGrid));
  plan = GraphCompiler::CompileStatic(doc, kGrid, 0, ops);
  GraphCompiler::BindFrameGeometry(plan, doc, request);
  EXPECT_EQ(plan.frame_reads.margin, 40U);
  EXPECT_EQ(plan.output_region, (RectI{64, 64, 256, 256}));
  EXPECT_EQ(plan.geometry.render_extent, (Extent2D{384, 384}));
  EXPECT_TRUE(plan.frame_reads.aliases.empty());
}

TEST(GpuDagGraphCompiler, CroppedRegionKeepsPyramidGridAndClipsAtBorders) {
  auto                     doc = CreateDefaultPipelineDocument();
  StaticExecutionPlanCache cache;
  auto                     plan = cache.GetOrCompile(doc, kGrid);
  doc.Geometry().SetCropRect({0.25f, 0.25f, 0.5f, 0.5f});
  auto& clarity = multi_grade_test::GradeAdjustment<GradeClarityModel>(
      doc, doc.PrimaryGrade()->Id(), type_ids::GradeClarity());
  clarity.SetValue(40.0f);
  RenderRequest request;
  request.view.visible_rect_in_edit_space = {201.0f / 512, 147.0f / 512, 64.0f / 512, 48.0f / 512};
  GraphCompiler::BindFrameGeometry(plan, doc, request);
  const auto alignment = plan.frame_reads.alignment;
  ASSERT_GT(alignment, 1U);
  EXPECT_EQ((201 - plan.output_region.x) % alignment, 0U);
  EXPECT_EQ((147 - plan.output_region.y) % alignment, 0U);
  EXPECT_EQ(plan.output_geometry.render_extent, (Extent2D{64, 48}));
  EXPECT_EQ(plan.geometry.edit_extent, (Extent2D{512, 512}));
  request.view.visible_rect_in_edit_space = {0, 0.75f, 0.25f, 0.25f};
  GraphCompiler::BindFrameGeometry(plan, doc, request);
  EXPECT_EQ(plan.output_region.x, 0);
  EXPECT_EQ(plan.output_region.y + plan.output_region.height, plan.geometry.render_extent.height);
  EXPECT_EQ(plan.geometry.required_reference_region.x, 256);
  request.view               = {};
  request.resolution.quality = RenderQuality::Export;
  auto full                  = cache.GetOrCompile(doc, kGrid);
  EXPECT_TRUE(full.frame_reads.roots.empty());
  EXPECT_EQ(full.scene_bytes, 0U);
  GraphCompiler::BindFrameGeometry(full, doc, request);
  EXPECT_EQ(full.output_region, (RectI{0, 0, 512, 512}));
  EXPECT_EQ(full.geometry.filter, TextureFilter::Bicubic);
  EXPECT_EQ(full.scene_bytes, 512U * 512U * 16U);
  EXPECT_EQ(cache.GetStats().compiles, 1U);
  EXPECT_EQ(cache.GetStats().hits, 1U);
}

TEST(GpuDagGraphCompiler, InvalidExtentOrMissingInputKeepsPreviousFrameBinding) {
  const auto    doc  = CreateDefaultPipelineDocument();
  auto          plan = GraphCompiler::Compile(doc, kGrid, {});
  RenderRequest request;
  request.view.viewport_extent = {UINT32_MAX, 2};
  EXPECT_THROW(GraphCompiler::BindFrameGeometry(plan, doc, request), std::overflow_error);
  EXPECT_EQ(plan.output_region, (RectI{0, 0, 1024, 1024}));
  auto& input                  = plan.passes.back().inputs.front();
  input.source.producer        = NodeId{"missing"};
  request.view.viewport_extent = {20, 10};
  EXPECT_THROW(GraphCompiler::BindFrameGeometry(plan, doc, request), std::runtime_error);
  EXPECT_EQ(plan.geometry.render_extent, (Extent2D{1024, 1024}));
  EXPECT_EQ(plan.scene_bytes, 1024U * 1024U * 16U);
}

}  // namespace
}  // namespace altraw
