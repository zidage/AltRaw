//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

// MaskEvaluate, MaskUnion, the AI Mask coverage (Feather and Expand), and the coverage displays on
// the Vulkan backend (#1036, phase VK11): analytic, ranged, and AI Masks on the full frame, a crop
// and rotation, a region of interest, and a preview scale give an image of the render extent with
// partial coverage, and the Union is the maximum of its sources; the displays write R8 codes; two
// masked Grades give finite values. The shared checks against the independent references and the
// Vulkan rules of the passes are in vulkan_mask_harness_test.cpp.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "../graph/grade_owned_mask_support.hpp"
#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "ai_mask_gpu_coverage_test_support.hpp"
#include "ai_mask_raster_test_support.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/mask/ai_mask_recipe.hpp"
#include "edit/mask/mask_model.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/operators/models/grade_skin_retouch_model.hpp"
#include "edit/operators/models/scalar_operator_model.hpp"
#include "edit/runtime/frame_scene_binding.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/mask_coverage_display.hpp"
#include "edit/runtime/pass_kind.hpp"
#include "edit/runtime/result_representation.hpp"
#include "edit/runtime/texture_format.hpp"
#include "edit/runtime/vulkan/vulkan_mask_pass.hpp"
#include "edit/runtime/vulkan/vulkan_pass_encoder.hpp"
#include "mask_range_reference.hpp"
#include "mask_range_test_support.hpp"
#include "multi_grade_runtime_test_support.hpp"
#include "multi_mask_runtime_test_support.hpp"
#include "vulkan/vulkan_context.hpp"
#include "vulkan_mask_test_support.hpp"
#include "vulkan_pass_test_support.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace altraw {
namespace {

using namespace vulkan_pass_test;
using mask_range_reference::ScenePixel;
using namespace vulkan_mask_test;

/// The R8 images of one Mask render.
struct MaskRender {
  std::map<std::string, std::vector<std::uint8_t>> sources;  ///< by Mask id
  std::vector<std::uint8_t>                        union_r8;
  std::uint64_t                                    union_resource = 0;
  std::map<std::string, std::uint64_t>             source_resources;
};

/// MaskEvaluate of every enabled Mask and MaskUnion of each Grade through the pass encoders, with
/// @p scene (when not empty) as the Grade input of every Mask.
auto RenderMasks(VulkanRenderDevice& device, const ExecutionPlan& plan,
                 const PreparedRawInput& input, const PipelineDocument& document,
                 std::span<const ScenePixel> scene   = {},
                 SceneStorage                storage = SceneStorage::kCachedImage) -> MaskRender {
  using Backend = VulkanBackend;
  device.BeginRender();
  try {
    FrameSceneBinding binding = FrameSceneBinding::CachedImage(kRangeSceneId);
    if (!scene.empty()) {
      binding = UploadScene(device, scene, storage, plan.geometry.render_extent);
    }
    for (const auto& grade : plan.grade_nodes) {
      if (!grade.mask_stack.has_value()) {
        continue;
      }
      for (const auto& source : grade.mask_stack->sources) {
        if (MaskSourceIsEnabled(document, grade.node_id, source.mask_id)) {
          PassEncoder<Backend, GpuPassKind::MaskEvaluate>::Encode(device, plan, input, document,
                                                                  grade, source, binding);
        }
      }
      PassEncoder<Backend, GpuPassKind::MaskUnion>::Encode(device, plan, input, document, grade);
      device.Workspace().TransientBuffers().Reset();
    }
    device.EndRender();
    device.WaitIdle();
  } catch (...) {
    device.CancelRender();
    throw;
  }
  MaskRender  render;
  const auto& grade = *plan.FirstGrade();
  for (const auto& source : grade.mask_stack->sources) {
    if (MaskSourceIsEnabled(document, grade.node_id, source.mask_id)) {
      const std::string id{source.mask_id.Value()};
      render.sources[id] = DownloadR8(device, source.effective_output);
      render.source_resources[id] =
          device.Workspace().Images().Find(source.effective_output)->Texture().ResourceId();
    }
  }
  render.union_r8 = DownloadR8(device, grade.mask_output);
  render.union_resource =
      device.Workspace().Images().Find(grade.mask_output)->Texture().ResourceId();
  device.PublishResults();
  return render;
}

/// Expects an R8 image of @p width x @p height texels with at least one partial coverage code.
void ExpectR8Coverage(const std::string& label, std::span<const std::uint8_t> pixels,
                      std::uint32_t width, std::uint32_t height, bool require_partial = true) {
  ASSERT_EQ(pixels.size(), static_cast<std::size_t>(width) * height) << label;
  const auto partial = std::count_if(pixels.begin(), pixels.end(),
                                     [](std::uint8_t code) { return code != 0 && code != 255; });
  std::printf("%s: %zu texels, %zu partial\n", label.c_str(), pixels.size(),
              static_cast<std::size_t>(partial));
  if (require_partial) {
    EXPECT_GT(partial, 0) << label << ": the case has no partial coverage";
  }
}

/// The texelwise maximum of the source images: the Union.
auto MaximumOfSources(const MaskRender& render) -> std::vector<std::uint8_t> {
  std::vector<std::uint8_t> maximum;
  for (const auto& [id, pixels] : render.sources) {
    if (maximum.empty()) {
      maximum = pixels;
      continue;
    }
    for (std::size_t i = 0; i < pixels.size(); ++i) {
      maximum[i] = std::max(maximum[i], pixels[i]);
    }
  }
  return maximum;
}

/// Each source of @p render as a coverage of @p extent, and the Union as their maximum.
void ExpectMaskRender(const std::string& label, const MaskRender& render, Extent2D extent) {
  ASSERT_FALSE(render.sources.empty()) << label;
  for (const auto& [id, pixels] : render.sources) {
    ExpectR8Coverage(label + ", " + id, pixels, extent.width, extent.height);
  }
  ExpectR8Coverage(label + ", Union", render.union_r8, extent.width, extent.height, false);
  if (render.sources.size() >= 2) {
    EXPECT_EQ(render.union_r8, MaximumOfSources(render))
        << label << ": the Union is not the maximum of its sources";
  }
}

/// The scene of the range cases at @p extent: hue around the frame center, OkLab L along y,
/// chroma along x (the ramp and hue wheel of the shared range checks, at any size).
auto MakeRangeScene(Extent2D extent) -> std::vector<ScenePixel> {
  std::vector<ScenePixel> pixels;
  pixels.reserve(static_cast<std::size_t>(extent.width) * extent.height);
  for (std::uint32_t y = 0; y < extent.height; ++y) {
    for (std::uint32_t x = 0; x < extent.width; ++x) {
      const double u   = (x + 0.5) / extent.width - 0.5;
      const double v   = (y + 0.5) / extent.height - 0.5;
      const double hue = std::fmod(std::atan2(v, u) * 57.29577951308232 + 360.0, 360.0);
      pixels.push_back(mask_range_reference::PixelFromOkLch(
          0.08 + 0.84 * (y + 0.5) / extent.height, 0.005 + 0.16 * (x + 0.5) / extent.width, hue));
    }
  }
  return pixels;
}

class VulkanMaskTest : public vulkan_workspace_test::VulkanWorkspaceFixture {
 protected:
  /// The plan and the Vulkan render of one case.
  struct VulkanCase {
    ExecutionPlan plan;
    MaskRender    render;
  };

  /// Renders the Masks of @p document on Vulkan and checks each source and the Union.
  static auto RenderMaskCase(const std::string& label, const PipelineDocument& document,
                             const PreparedRawInput& input, const RenderRequest& request = {},
                             std::span<const ScenePixel> scene   = {},
                             SceneStorage                storage = SceneStorage::kCachedImage,
                             const std::shared_ptr<const MaskAssetReader>& reader = nullptr)
      -> VulkanCase {
    auto               plan = Compile(document, input, request);
    VulkanRenderDevice device;
    if (reader != nullptr) {
      device.Workspace().SetMaskAssets(reader);
    }
    auto render = RenderMasks(device, plan, input, document, scene, storage);
    ExpectMaskRender(label, render, plan.geometry.render_extent);
    return VulkanCase{std::move(plan), std::move(render)};
  }
};

TEST_F(VulkanMaskTest, AnalyticMasksCoverTheRenderExtent) {
  const auto input = MakeInput(203, 157);
  struct Case {
    const char*   name;
    RenderRequest request;
    bool          crop_and_rotate = false;
  };
  RenderRequest region;
  region.view.visible_rect_in_edit_space = NormalizedRect{0.2F, 0.1F, 0.5F, 0.7F};
  region.view.viewport_extent            = Extent2D{101, 110};
  RenderRequest preview;
  preview.resolution.render_scale = 0.5F;
  const std::vector<Case> cases   = {
      {"full frame", {}},
      {"crop and 30 degree rotation", {}, true},
      {"region of interest", region},
      {"render scale 0.5", preview},
  };
  for (const auto& c : cases) {
    auto document = MakeDocument();
    AddMask(document, mask_range_test::MakeSoftRadialMask("mask.radial"));
    AddMask(document, MakeRotatedRadial("mask.rotated"));
    AddMask(document, MakeDiagonalGradient("mask.gradient"));
    if (c.crop_and_rotate) {
      document.Geometry().SetCropRect({0.1F, 0.15F, 0.8F, 0.7F});
      document.Geometry().SetRotationDegrees(30.0F);
    }
    (void)RenderMaskCase(c.name, document, input, c.request);
  }
}

TEST_F(VulkanMaskTest, IncludeAndExcludePartitionTheSource) {
  const Extent2D extent{96, 72};
  const auto     input  = MakeInput(extent.width, extent.height);
  const auto     scene  = MakeRangeScene(extent);
  auto           doc    = MakeDocument();
  auto           source = mask_range_test::MakeSoftRadialMask("source");
  source.opacity        = 0.67f;
  AddMask(doc, source);
  for (bool hue : {true, false}) {
    const std::string axis    = hue ? "hue" : "light";
    auto              portion = source;
    portion.id                = MaskId{axis};
    if (hue)
      portion.color_range = ColorRangeModel{310, 45, 18, 0.06f};
    else
      portion.luminance_range = LuminanceRangeModel{0.3f, 0.6f, 0.12f};
    AddMask(doc, portion);
    portion.id         = MaskId{axis + ".excluded"};
    portion.range_mode = hue ? MaskRangeMode::ExcludeHue : MaskRangeMode::ExcludeLuminance;
    AddMask(doc, portion);
  }
  for (auto storage : {SceneStorage::kCachedImage, SceneStorage::kSceneWork}) {
    const auto  result  = RenderMaskCase("range partition", doc, input, {}, scene, storage);
    const auto& sources = result.render.sources;
    const auto& all     = sources.at("source");
    ASSERT_EQ(all.size(), scene.size());
    EXPECT_GT(mask_range_test::SpreadOf(all).zero, 0u);
    for (const std::string axis : {"hue", "light"}) {
      const auto& inside  = sources.at(axis);
      const auto& outside = sources.at(axis + ".excluded");
      ASSERT_EQ(inside.size(), all.size());
      ASSERT_EQ(outside.size(), all.size());
      bool transition = false;
      for (std::size_t p = 0; p < all.size(); ++p) {
        ASSERT_LE(std::abs(inside[p] + outside[p] - all[p]), 1) << axis << p;
        if (all[p] == 0) ASSERT_EQ(inside[p] + outside[p], 0);
        transition |= inside[p] > 5 && outside[p] > 5;
      }
      EXPECT_TRUE(transition);
    }
  }
}

TEST_F(VulkanMaskTest, JointExclusionKeepsDarkRedAndBrightBlue) {
  using mask_range_reference::PixelFromOkLch;
  const auto              input = MakeInput(80, 64);
  const std::array        patches{PixelFromOkLch(0.75, 0.09, 12),  PixelFromOkLch(0.4, 0.09, 355),
                           PixelFromOkLch(0.75, 0.09, 260), PixelFromOkLch(0.4, 0.09, 260),
                           PixelFromOkLch(0.75, 0.09, 355), PixelFromOkLch(0.75, 0.005, 12),
                           PixelFromOkLch(0.55, 0.09, 12),  PixelFromOkLch(0.85, 0.09, 12),
                           PixelFromOkLch(0.75, 0.09, 35),  PixelFromOkLch(0.75, 0.06, 12)};
  std::vector<ScenePixel> scene(80 * 64);
  for (std::size_t p = 0; p < scene.size(); ++p) scene[p] = patches[p % patches.size()];
  auto doc             = MakeDocument();
  auto mask            = mask_range_test::MakeFullCoverageMask("red");
  mask.color_range     = ColorRangeModel{330, 30, 10, 0.06f};
  mask.luminance_range = LuminanceRangeModel{0.6f, 0.8f, 0.1f};
  for (auto mode :
       {MaskRangeMode::Include, MaskRangeMode::ExcludeHue, MaskRangeMode::ExcludeLuminance,
        MaskRangeMode::ExcludeEach, MaskRangeMode::ExcludeOverlap}) {
    mask.range_mode = mode;
    mask.id         = MaskId{std::string{MaskRangeModeText(mode)}};
    AddMask(doc, mask);
  }
  VulkanRenderDevice device;
  const auto         plan          = Compile(doc, input);
  const auto         render        = RenderMasks(device, plan, input, doc, scene);
  const auto&        joint         = render.sources.at("exclude_overlap");
  const auto&        included      = render.sources.at("include");
  const auto&        outside_hue   = render.sources.at("exclude_hue");
  const auto&        outside_light = render.sources.at("exclude_luminance");
  const auto&        each          = render.sources.at("exclude_each");
  for (const auto& [name, pixels] : render.sources) {
    ASSERT_EQ(pixels.size(), scene.size()) << name;
  }
  EXPECT_EQ(included[0], 255);
  EXPECT_EQ(outside_light[1], 255);
  EXPECT_EQ(outside_hue[2], 255);
  EXPECT_EQ(each[3], 255);
  EXPECT_EQ(joint[0], 0);
  for (int p : {1, 2, 3, 5}) EXPECT_EQ(joint[p], 255);
  EXPECT_EQ(joint[4], 0);
  EXPECT_EQ(outside_hue[5], 255);
  for (int p : {6, 7, 8, 9}) {
    EXPECT_GT(joint[p], 10);
    EXPECT_LT(joint[p], 245);
  }
  for (std::size_t p = 0; p < scene.size(); ++p) {
    ASSERT_LE(std::abs(included[p] + joint[p] - 255), 1);
    ASSERT_LE(std::abs(included[p] + each[p] + outside_hue[p] + outside_light[p] - 255), 2);
  }
  for (const auto& [name, pixels] : render.sources) {
    doc.PrimaryGrade()->SetMaskInvert(MaskId{name}, true);
  }
  const auto inverted = RenderMasks(device, plan, input, doc, scene);
  ASSERT_EQ(inverted.union_r8.size(), scene.size());
  EXPECT_EQ(mask_range_test::SpreadOf(inverted.union_r8).zero, scene.size());
}

TEST_F(VulkanMaskTest, FullIntervalExclusionNeedsNoSceneButRestrictedExclusionRequiresIt) {
  const auto input = MakeInput(80, 64);
  auto       doc   = MakeDocument();
  for (auto mode : {MaskRangeMode::ExcludeHue, MaskRangeMode::ExcludeLuminance,
                    MaskRangeMode::ExcludeEach, MaskRangeMode::ExcludeOverlap}) {
    auto mask       = mask_range_test::MakeFullCoverageMask(std::string{MaskRangeModeText(mode)});
    mask.range_mode = mode;
    AddMask(doc, mask);
  }
  VulkanRenderDevice device;
  const auto         result = RenderMasks(device, Compile(doc, input), input, doc);
  EXPECT_EQ(mask_range_test::SpreadOf(result.union_r8).zero, 80u * 64u);
  doc.PrimaryGrade()->SetMaskColorRange(MaskId{"exclude_hue"}, ColorRangeModel{330, 30, 10});
  const auto plan = Compile(doc, input);
  EXPECT_THROW((void)RenderMasks(device, plan, input, doc), std::runtime_error);
}

TEST_F(VulkanMaskTest, RangedMasksCoverTheRenderExtent) {
  const Extent2D extent{96, 72};
  const auto     input      = MakeInput(extent.width, extent.height);
  const auto     scene      = MakeRangeScene(extent);
  auto           hue        = mask_range_test::MakeFullCoverageMask("mask.hue");
  hue.color_range           = ColorRangeModel{20.0F, 120.0F, 12.0F};
  auto wrapping             = mask_range_test::MakeFullCoverageMask("mask.wrapping_hue");
  wrapping.color_range      = ColorRangeModel{300.0F, 40.0F, 20.0F};
  auto luminance            = mask_range_test::MakeSoftRadialMask("mask.luminance");
  luminance.luminance_range = LuminanceRangeModel{0.3F, 0.7F, 0.1F};
  auto both                 = MakeRotatedRadial("mask.both");
  both.color_range          = ColorRangeModel{150.0F, 260.0F, 30.0F, 0.08F};
  both.luminance_range      = LuminanceRangeModel{0.2F, 0.8F, 0.15F};
  auto gradient             = MakeDiagonalGradient("mask.gradient_luminance");
  gradient.luminance_range  = LuminanceRangeModel{0.45F, 0.95F, 0.05F};
  for (const auto storage : {SceneStorage::kCachedImage, SceneStorage::kSceneWork}) {
    auto document = MakeDocument();
    for (const auto& mask : {hue, wrapping, luminance, both, gradient}) {
      AddMask(document, mask);
    }
    (void)RenderMaskCase(storage == SceneStorage::kCachedImage
                             ? "Grade input as a cached image"
                             : "Grade input as a scene-work member",
                         document, input, {}, scene, storage);
  }
}

TEST_F(VulkanMaskTest, AiMasksCoverTheRenderExtent) {
  const auto analysis = ai_mask_test::kAnalysisExtent;
  const auto asset    = ai_mask_test::MakeEllipseAsset(analysis, ai_mask_test::kAssetRect);
  const auto reader   = std::make_shared<ai_mask_test::InMemoryMaskAssetReader>();
  reader->Put(asset);
  struct Case {
    const char*          name;
    AiMaskEdgeAdjustment edge;
    float                render_scale    = 1.0F;
    bool                 crop_and_rotate = false;
    bool                 ranged          = false;
  };
  const std::vector<Case> cases = {
      {"no edge adjustment", {}},
      {"Feather 3", {3.0F, 0}},
      {"Expand +2", {0.0F, 2}},
      {"Expand -3", {0.0F, -3}},
      {"Feather 2.5 and Expand +4", {2.5F, 4}},
      {"Feather 2 at render scale 0.5", {2.0F, 0}, 0.5F},
      {"Expand +1 with crop and rotation", {0.0F, 1}, 1.0F, true},
      {"Feather 1.5 with a Hue Range and a Luminance Range", {1.5F, 0}, 1.0F, false, true},
  };
  const auto input = MakeInput(analysis.width, analysis.height);
  const auto scene = MakeRangeScene(analysis);
  for (const auto& c : cases) {
    auto document = MakeDocument();
    auto ai       = ai_mask_test::MakeAiMask(asset, analysis, "mask.ai", c.edge);
    if (c.ranged) {
      ai.color_range     = ColorRangeModel{200.0F, 330.0F, 25.0F};
      ai.luminance_range = LuminanceRangeModel{0.25F, 0.85F, 0.1F};
    }
    ai.invert  = c.ranged;
    ai.opacity = c.ranged ? 0.8F : 1.0F;
    AddMask(document, ai);
    AddMask(document, MakeRotatedRadial("mask.rotated"));
    if (c.crop_and_rotate) {
      document.Geometry().SetCropRect({0.1F, 0.15F, 0.8F, 0.7F});
      document.Geometry().SetRotationDegrees(30.0F);
    }
    RenderRequest request;
    request.resolution.render_scale = c.render_scale;
    (void)RenderMaskCase(
        c.name, document, input, request,
        c.ranged ? std::span<const ScenePixel>(scene) : std::span<const ScenePixel>{},
        SceneStorage::kCachedImage, reader);
  }
}

TEST_F(VulkanMaskTest, AiMaskFeatherAndExpandCoverageCoversItsExtent) {
  const auto                              analysis = ai_mask_test::kEdgeAnalysisExtent;
  const auto                              pixels   = ai_mask_test::MakeEdgeTestCandidate(analysis);
  const std::vector<AiMaskEdgeAdjustment> edges    = {
      {0.0F, 1}, {0.0F, 5}, {0.0F, -4}, {0.5F, 0}, {4.0F, 0}, {50.0F, 0}, {3.5F, 3}, {7.0F, -2},
  };
  for (const auto& edge : edges) {
    VulkanRenderDevice device;
    const auto         coverage =
        ai_mask_test::AcquireCandidateInCoverageWork(device, pixels, analysis, edge);
    const std::string label =
        "Feather " + std::to_string(edge.feather_px) + ", Expand " + std::to_string(edge.expand_px);
    const auto extent = coverage.descriptor.extent;
    EXPECT_GT(extent.width, 0U) << label;
    EXPECT_GT(extent.height, 0U) << label;
    ExpectR8Coverage(label, coverage.pixels, extent.width, extent.height);
  }
}

TEST_F(VulkanMaskTest, MaskUnionIsTheMaximumOfTheEnabledSourcesAndAliasesOneSource) {
  const auto input = MakeInput(151, 113);
  // Three enabled sources fold by maximum; a disabled source does not count.
  {
    auto document = MakeDocument();
    AddMask(document, mask_range_test::MakeSoftRadialMask("mask.radial"));
    AddMask(document, MakeRotatedRadial("mask.rotated"));
    AddMask(document, MakeDiagonalGradient("mask.gradient"));
    AddMask(document, MakeDiagonalGradient("mask.disabled"));
    document.PrimaryGrade()->SetMaskEnabled(MaskId{"mask.disabled"}, false);
    const auto rendered = RenderMaskCase("three enabled sources", document, input);
    EXPECT_EQ(rendered.render.sources.size(), 3U);
    // The independent reference of the shared mask checks (within its one code).
    multi_mask_test::ExpectR8WithinTolerance(
        rendered.render.union_r8,
        multi_mask_test::EvaluateEnabledUnionR8(document.PrimaryGrade()->Masks(),
                                                rendered.plan.geometry));
  }
  // One enabled source: the Union output is the source image.
  {
    auto document = MakeDocument();
    AddMask(document, MakeRotatedRadial("mask.rotated"));
    AddMask(document, MakeDiagonalGradient("mask.disabled"));
    document.PrimaryGrade()->SetMaskEnabled(MaskId{"mask.disabled"}, false);
    const auto         plan = Compile(document, input);
    VulkanRenderDevice device;
    const auto         render = RenderMasks(device, plan, input, document);
    EXPECT_EQ(render.union_resource, render.source_resources.at("mask.rotated"));
    EXPECT_EQ(render.union_r8, render.sources.at("mask.rotated"));
  }
  // No enabled source: zeros.
  {
    auto document = MakeDocument();
    AddMask(document, MakeRotatedRadial("mask.disabled"));
    document.PrimaryGrade()->SetMaskEnabled(MaskId{"mask.disabled"}, false);
    const auto         plan = Compile(document, input);
    VulkanRenderDevice device;
    const auto         vulkan = RenderMasks(device, plan, input, document);
    EXPECT_TRUE(vulkan.sources.empty());
    EXPECT_FALSE(vulkan.union_r8.empty());
    EXPECT_TRUE(std::all_of(vulkan.union_r8.begin(), vulkan.union_r8.end(),
                            [](std::uint8_t code) { return code == 0; }));
  }
}

TEST_F(VulkanMaskTest, CompositionPreservesCoverageRules) {
  std::printf("Mask composition on %s\n",
              vulkan::VulkanContext::Instance().Capabilities().name.c_str());
  constexpr std::uint32_t n     = 256;
  const auto              input = MakeInput(n, n);
  auto                    doc   = MakeDocument();
  const MaskTerm          a{MaskOp::Leaf, MaskId{"z"}}, b{MaskOp::Leaf, MaskId{"a"}};
  AddMask(doc, MakeRotatedRadial("z"));
  AddMask(doc, MakeDiagonalGradient("a"));
  auto*       grade    = doc.PrimaryGrade();
  const auto  plan     = Compile(doc, input);
  const auto& compiled = *plan.FirstGrade();
  auto        id       = [&](const MaskTerm& term) {
    return compiled.mask_stack->FindSource(term.mask)->effective_output;
  };
  VulkanRenderDevice        device;
  auto&                     ws = device.Workspace();
  std::vector<std::uint8_t> x(n * n), y(n * n);
  for (std::size_t i = 0; i < x.size(); ++i) {
    x[i] = static_cast<std::uint8_t>(i % n);
    y[i] = static_cast<std::uint8_t>(i / n);
  }
  // Publish each possible R8 pair once. Subsequent frames only read these textures.
  device.BeginRender();
  for (const auto& term : {a, b}) {
    auto& image = ws.AcquireImageForWrite(id(term), {n, n, TextureFormat::R8});
    ws.Device().UploadTexture2D(image.Texture(), std::as_bytes(std::span(term == a ? x : y)),
                                device.CommandContext());
    ws.Images().RecordUnpublished(id(term), 1, MakeExtentRepresentation({n, n}, TextureFormat::R8),
                                  device.CommandContext().SubmissionId());
  }
  device.EndRender();
  device.PublishResults();
  device.WaitIdle();
  const auto check = [&](MaskExpression expression, auto rule) {
    grade->SetMaskExpression(std::move(expression));
    device.BeginRender();
    const auto result = ExecuteVulkanMaskUnion(device, plan, doc, compiled);
    device.EndRender();
    device.WaitIdle();
    ASSERT_EQ(result.output, compiled.mask_output);
    const auto& image = ws.Images().Find(result.output)->Texture();
    ASSERT_EQ(image.Width(), n);
    ASSERT_EQ(image.Height(), n);
    EXPECT_EQ(image.Format(), TextureFormat::R8);
    const auto values = DownloadR8(device, result.output);
    ASSERT_EQ(values.size(), x.size());
    for (std::size_t i = 0; i < x.size(); ++i) {
      const float coverage = values[i] / 255.0f;
      if (!std::isfinite(coverage) || coverage < 0 || coverage > 1 ||
          values[i] != rule(x[i], y[i])) {
        FAIL() << "R8 inputs " << +x[i] << ", " << +y[i] << " gave " << +values[i];
      }
    }
    EXPECT_EQ(DownloadR8(device, id(a)), x);
    EXPECT_EQ(DownloadR8(device, id(b)), y);
    device.PublishResults();
  };
  const MaskTerm sub{MaskOp::Subtract}, inv{MaskOp::Complement}, off{MaskOp::Group, {}, false};
  check({a, b, {MaskOp::Add}}, [](int l, int r) { return std::max(l, r); });
  check({a, b, {MaskOp::Intersect}}, [](int l, int r) { return std::min(l, r); });
  check({a, b, sub}, [](int l, int r) { return std::min(l, 255 - r); });
  check({b, a, sub}, [](int l, int r) { return std::min(r, 255 - l); });
  check({a, b, {MaskOp::Xor}}, [](int l, int r) { return std::abs(l - r); });
  check({a, b, sub, inv}, [](int l, int r) { return 255 - std::min(l, 255 - r); });
  check({a, b, off, sub, inv}, [](int l, int) { return 255 - l; });
  check({a, b, sub, off, inv}, [](int, int) { return 0; });
  grade->SetMaskEnabled(a.mask, false);
  check({a, b, sub, inv}, [](int, int) { return 0; });
  for (const auto op : {MaskOp::Add, MaskOp::Intersect, MaskOp::Xor}) {
    check({a, b, {op}}, [](int, int r) { return r; });
  }
  check({a, b, inv, inv, {MaskOp::Add}}, [](int, int r) { return r; });
  grade->SetMaskEnabled(b.mask, false);
  check({a, b, {MaskOp::Xor}, inv}, [](int, int) { return 0; });
}

TEST_F(VulkanMaskTest, NestedOperationsReuseOnlyConsumedScratchAndPreserveParentheses) {
  auto           doc   = MakeDocument();
  const auto     input = MakeInput(83, 61);
  MaskExpression leaves;
  for (const auto* name : {"a", "b", "c", "d", "e", "f", "g", "h"}) {
    AddMask(doc, mask_range_test::MakeFullCoverageMask(name));
    leaves.push_back({MaskOp::Leaf, MaskId{name}});
    doc.PrimaryGrade()->SetMaskOpacity(leaves.back().mask, name[0] == 'c' ? 1.0f : 0.0f);
  }
  const auto         plan  = Compile(doc, input);
  const auto&        grade = *plan.FirstGrade();
  VulkanRenderDevice device;
  const auto         run = [&](MaskExpression expression, int expected, std::size_t peak) {
    doc.PrimaryGrade()->SetMaskExpression(std::move(expression));
    device.BeginRender();
    const auto result = ExecuteVulkanMask(device, plan, doc, grade);
    device.EndRender();
    device.WaitIdle();
    const auto codes = DownloadR8(device, result.output);
    ASSERT_EQ(codes.size(), 83u * 61);
    EXPECT_TRUE(
        std::all_of(codes.begin(), codes.end(), [=](auto value) { return value == expected; }));
    std::printf("Live R8 scratch images for eight leaves: %zu\n", result.peak_scratch_images);
    EXPECT_EQ(result.peak_scratch_images, peak);
    device.PublishResults();
  };
  const auto& [a, b, c, d, e, f, g, h] = std::array{leaves[0], leaves[1], leaves[2], leaves[3],
                                                    leaves[4], leaves[5], leaves[6], leaves[7]};
  const MaskTerm add{MaskOp::Add}, sub{MaskOp::Subtract}, group{MaskOp::Group};
  run({a, b, sub, group, c, add, d, add, e, add, f, add, g, add, h, add}, 255, 2);
  run({a, b, c, add, group, sub, d, add, e, add, f, add, g, add, h, add}, 0, 2);
  run({a, b, add, c, d, add, add, e, f, add, g, h, add, add, add}, 255, 4);
  // Zero opacity remains an active left operand, so complement selects the frame.
  run({a, b, c, add, d, add, e, add, f, add, g, add, h, add, sub, {MaskOp::Complement}}, 255, 2);
}

TEST_F(VulkanMaskTest, SavedCoverageDoesNotStartSegmentation) {
  const auto extent = ai_mask_test::kAnalysisExtent;
  const auto asset  = ai_mask_test::MakeEllipseAsset(extent, ai_mask_test::kAssetRect);
  auto       reader = std::make_shared<ai_mask_test::InMemoryMaskAssetReader>();
  reader->Put(asset);
  VulkanRenderDevice device;
  device.Workspace().SetMaskAssets(reader);
  auto doc = MakeDocument();
  AddMask(doc, ai_mask_test::MakeAiMask(asset, extent, "stored", AiMaskEdgeAdjustment{2.5f, 2}));
  const auto           input = MakeInput(extent.width, extent.height);
  PipelineApplyRequest request;
  request.role                        = ExecutorRole::Batch;
  request.geometry.resolution.quality = RenderQuality::Export;
  request.require_host_output         = true;
  const auto plan                     = Compile(doc, input, request.geometry);
  auto&      manager                  = vulkan::VulkanContext::Instance().RenderMemory();
  const auto usage                    = manager.InspectDeviceLocal();
  const auto free = usage.unified ? std::min(usage.headroom, usage.host_headroom) : usage.headroom;
  ASSERT_TRUE(free && *free > (256ULL << 20));
  auto       hold    = manager.ReserveLocal("Other work", *free - (256ULL << 20));
  const auto display = device.Execute(
      plan, input, doc, true, TransientAllocationPolicy::ExactRelease,
      ResultPersistenceScope::AllCurrentResults, nullptr, nullptr, nullptr, nullptr, &request);
  device.WaitIdle();
  const auto pixels = DownloadImage(device, display);
  EXPECT_EQ(pixels.size(), 4u * extent.width * extent.height);
  EXPECT_TRUE(std::ranges::all_of(pixels, [](float value) { return std::isfinite(value); }));
  EXPECT_GT(reader->ReadCount(), 0);
  EXPECT_EQ(manager.InspectDeviceLocal().external, 0u);
}

TEST_F(VulkanMaskTest, ComplementOfOneStoredAiMaskUsesSeparateStorage) {
  const auto extent = ai_mask_test::kAnalysisExtent;
  const auto asset  = ai_mask_test::MakeEllipseAsset(extent, ai_mask_test::kAssetRect);
  auto       reader = std::make_shared<ai_mask_test::InMemoryMaskAssetReader>();
  reader->Put(asset);
  VulkanRenderDevice device;
  device.Workspace().SetMaskAssets(reader);
  auto doc     = MakeDocument();
  auto mask    = ai_mask_test::MakeAiMask(asset, extent, "people", AiMaskEdgeAdjustment{2.5f, 2});
  mask.opacity = 0.6f;
  mask.invert  = true;
  AddMask(doc, mask);
  const auto     input = MakeInput(extent.width, extent.height);
  const auto     plan  = Compile(doc, input);
  const MaskTerm leaf{MaskOp::Leaf, mask.id};
  const MaskTerm inverse{MaskOp::Complement};
  doc.PrimaryGrade()->SetMaskExpression({leaf, inverse});
  const auto once = RenderMasks(device, plan, input, doc);
  EXPECT_NE(once.union_resource, once.source_resources.at("people"));
  const auto& source = once.sources.at("people");
  ASSERT_EQ(source.size(), once.union_r8.size());
  ExpectR8Coverage("AI", source, extent.width, extent.height);
  for (std::size_t i = 0; i < source.size(); ++i) ASSERT_EQ(source[i] + once.union_r8[i], 255);
  doc.PrimaryGrade()->SetMaskExpression({leaf, inverse, inverse});
  const auto twice = RenderMasks(device, plan, input, doc);
  EXPECT_EQ(twice.union_r8, source);
}

TEST_F(VulkanMaskTest, MissingOrWrongSizeInputLeavesCompositionUnpublished) {
  auto doc = MakeDocument();
  AddMask(doc, MakeRotatedRadial("a"));
  doc.PrimaryGrade()->SetMaskExpression({{MaskOp::Leaf, MaskId{"a"}}, {MaskOp::Complement}});
  const auto         input = MakeInput(48, 32);
  const auto         plan  = Compile(doc, input);
  const auto&        grade = *plan.FirstGrade();
  VulkanRenderDevice device;
  auto&              ws = device.Workspace();
  for (bool wrong_size : {false, true}) {
    device.BeginRender();
    if (wrong_size) {
      (void)ws.AcquireImageForWrite(grade.mask_stack->sources.front().effective_output,
                                    {47, 32, TextureFormat::R8});
    }
    EXPECT_THROW((void)ExecuteVulkanMaskUnion(device, plan, doc, grade), std::runtime_error);
    EXPECT_EQ(ws.Images().Find(grade.mask_output), nullptr);
    device.CancelRender();
    EXPECT_EQ(ws.Images().PublishedCount(), 0u);
  }
}

/// The red codes of an RGBA32F display image, after a check of green, blue, and alpha.
auto DownloadDisplayCodes(VulkanRenderDevice& device, const GraphValueId& id)
    -> std::vector<std::uint8_t> {
  const auto                values = DownloadImage(device, id);
  std::vector<std::uint8_t> codes;
  codes.reserve(values.size() / 4);
  for (std::size_t i = 0; i < values.size(); i += 4) {
    EXPECT_EQ(values[i + 1], 0.0F);
    EXPECT_EQ(values[i + 2], 0.0F);
    EXPECT_EQ(values[i + 3], 1.0F);
    const float code = values[i] * 255.0F;
    EXPECT_NEAR(code, std::round(code), 1.0e-3F) << "the display value is not an R8 code";
    codes.push_back(static_cast<std::uint8_t>(std::lround(code)));
  }
  return codes;
}

/// The three display writes of one render: the value display of a probed Mask, the coverage
/// display of a committed AI Mask, and the range probe display of a candidate.
struct DisplayRender {
  std::vector<std::uint8_t> value;
  std::vector<std::uint8_t> coverage;
  std::vector<std::uint8_t> candidate;
  std::vector<std::uint8_t> probed_mask;
};

auto RenderDisplays(VulkanRenderDevice& device, const ExecutionPlan& plan,
                    const PreparedRawInput& input, const PipelineDocument& document,
                    const AiSegmentationMaskSource& ai, const MaskModel& candidate,
                    const AiMaskCoveragePixels& candidate_pixels, std::span<const ScenePixel> scene)
    -> DisplayRender {
  using Backend = VulkanBackend;
  const GraphValueId kValueId{NodeId{"test.display"}, PortId{"value"}};
  const GraphValueId kCoverageId{NodeId{"test.display"}, PortId{"coverage"}};
  const GraphValueId kCandidateId{NodeId{"test.display"}, PortId{"candidate"}};
  const auto         extent    = plan.geometry.render_extent;
  const auto&        grade     = *plan.FirstGrade();
  auto&              workspace = device.Workspace();
  device.BeginRender();
  try {
    const auto  binding = UploadScene(device, scene, SceneStorage::kCachedImage, extent);
    const auto& source  = grade.mask_stack->sources.front();
    PassEncoder<Backend, GpuPassKind::MaskEvaluate>::Encode(device, plan, input, document, grade,
                                                            source, binding);
    const auto acquire = [&](const GraphValueId& id) -> auto& {
      return workspace
          .AcquireImageForWrite(id, {extent.width, extent.height, TextureFormat::Rgba32f})
          .Texture();
    };
    RecordMaskValueDisplay(device, workspace.Images().Find(source.effective_output)->Texture(),
                           acquire(kValueId));
    const auto coverage = workspace.AcquireAiMaskCoverage(ai, device.CommandContext());
    RecordMaskCoverageDisplay(device, *coverage,
                              MaskCoverageDisplayRequest{plan.geometry, true, 0.7F},
                              acquire(kCoverageId));
    const auto candidate_coverage = workspace.AcquireAiMaskCandidateCoverage(
        candidate_pixels, ai_mask_test::kAnalysisExtent, AiMaskEdgeAdjustment{1.5F, 1},
        device.CommandContext());
    RecordMaskCandidateRangeDisplay(device, plan, *candidate_coverage, candidate, binding,
                                    acquire(kCandidateId));
    device.EndRender();
    device.WaitIdle();
  } catch (...) {
    device.CancelRender();
    throw;
  }
  DisplayRender render;
  render.value       = DownloadDisplayCodes(device, kValueId);
  render.coverage    = DownloadDisplayCodes(device, kCoverageId);
  render.candidate   = DownloadDisplayCodes(device, kCandidateId);
  render.probed_mask = DownloadR8(device, grade.mask_stack->sources.front().effective_output);
  device.PublishResults();
  return render;
}

TEST_F(VulkanMaskTest, CoverageDisplaysWriteR8CodesAndTheValueDisplayIsTheProbedMask) {
  const auto analysis = ai_mask_test::kAnalysisExtent;
  const auto asset    = ai_mask_test::MakeEllipseAsset(analysis, ai_mask_test::kAssetRect);
  const auto reader   = std::make_shared<ai_mask_test::InMemoryMaskAssetReader>();
  reader->Put(asset);
  auto document  = MakeDocument();
  auto ai        = ai_mask_test::MakeAiMask(asset, analysis, "mask.ai", {2.0F, 1});
  ai.color_range = ColorRangeModel{40.0F, 180.0F, 15.0F};
  AddMask(document, ai);
  auto candidate            = ai_mask_test::MakeAiMask(asset, analysis, "mask.candidate");
  candidate.luminance_range = LuminanceRangeModel{0.3F, 0.9F, 0.1F};
  candidate.opacity         = 0.9F;
  const auto         candidate_pixels = ai_mask_test::MakeEdgeTestCandidate(analysis);
  const auto         input            = MakeInput(analysis.width, analysis.height);
  const auto         scene            = MakeRangeScene(analysis);
  const auto         plan             = Compile(document, input);
  const auto&        stored           = std::get<AiSegmentationMaskSource>(ai.source);

  VulkanRenderDevice device;
  device.Workspace().SetMaskAssets(reader);
  const auto vulkan =
      RenderDisplays(device, plan, input, document, stored, candidate, candidate_pixels, scene);
  const auto extent = plan.geometry.render_extent;
  ExpectR8Coverage("value display", vulkan.value, extent.width, extent.height);
  EXPECT_EQ(vulkan.value, vulkan.probed_mask) << "the value display is the probed R8 image";
  ExpectR8Coverage("coverage display", vulkan.coverage, extent.width, extent.height);
  ExpectR8Coverage("candidate range display", vulkan.candidate, extent.width, extent.height);
}

/// Develop, GeometryResample, CameraToAp1, then for each Grade its Masks on the running scene
/// binding, the Union, and the Grade, through the pass encoders (the order of PlanExecutor).
auto RenderMaskedGrades(VulkanRenderDevice& device, const ExecutionPlan& plan,
                        const PreparedRawInput& input, const PipelineDocument& document)
    -> std::vector<float> {
  using Backend = VulkanBackend;
  std::vector<float> output;
  device.BeginRender();
  try {
    PassEncoder<Backend, GpuPassKind::UploadRaw>::Encode(device, plan, input, document);
    PassEncoder<Backend, GpuPassKind::GeometryResample>::Encode(device, plan, input, document);
    PassEncoder<Backend, GpuPassKind::CameraToAp1>::Encode(device, plan, input, document);
    device.Workspace().EnsureSceneWorkImages(
        {plan.geometry.render_extent.width, plan.geometry.render_extent.height});
    FrameSceneBinding scene = FrameSceneBinding::CachedImage(plan.develop_output);
    for (const auto& grade : plan.grade_nodes) {
      if (grade.mask_stack.has_value()) {
        for (const auto& source : grade.mask_stack->sources) {
          if (MaskSourceIsEnabled(document, grade.node_id, source.mask_id)) {
            PassEncoder<Backend, GpuPassKind::MaskEvaluate>::Encode(device, plan, input, document,
                                                                    grade, source, scene);
          }
        }
        PassEncoder<Backend, GpuPassKind::MaskUnion>::Encode(device, plan, input, document, grade);
        device.Workspace().TransientBuffers().Reset();
      }
      scene = PassEncoder<Backend, GpuPassKind::PrimaryColorGrade>::Encode(
          device, plan, input, document, grade, scene,
          FrameSceneBinding::WorkImage(SingleInputScratch(scene)),
          BindAndScheduleGrade(
              device.Workspace().Parameters(),
              dynamic_cast<const ColorGradeNodeModel&>(*document.Graph().FindNode(grade.node_id)),
              grade, plan.geometry, "Mask test"));
    }
    device.EndRender();
    device.WaitIdle();
    output = DownloadScene(device, scene);
  } catch (...) {
    device.CancelRender();
    throw;
  }
  device.PublishResults();
  return output;
}

TEST_F(VulkanMaskTest, BodyOnlyRetouchChangesSkinWithoutFace) {
  constexpr auto extent = ai_mask_test::kAnalysisExtent;
  const auto     asset  = ai_mask_test::MakeEllipseAsset(extent, ai_mask_test::kAssetRect);
  auto           ai     = ai_mask_test::MakeAiMask(asset, extent, "body");
  auto&          source = std::get<AiSegmentationMaskSource>(ai.source);
  source.recipe.components.front().content = AiMaskTaskComponent{AiMaskTaskKind::BodySkin};
  source.model_set_id                      = "alcedo-ai-mask-v2";
  auto doc                                 = MakeDocument();
  AddMask(doc, std::move(ai));
  const auto         input  = MakeInput(extent.width, extent.height);
  const auto         reader = std::make_shared<ai_mask_test::InMemoryMaskAssetReader>();
  VulkanRenderDevice device;
  device.Workspace().SetMaskAssets(reader);
  auto& retouch = dynamic_cast<GradeSkinRetouchModel&>(
      *doc.PrimaryGrade()->FindAdjustmentByType(type_ids::GradeSkinRetouch()));
  retouch.ApplyUpdate({.smoothing = 70, .brightness = 45});
  const auto plan = Compile(doc, input);
  try {
    (void)RenderMaskedGrades(device, plan, input, doc);
    FAIL() << "A missing stored asset must stop the render";
  } catch (const std::runtime_error& ex) {
    EXPECT_NE(std::string(ex.what()).find(asset.key.Value()), std::string::npos) << ex.what();
  }
  reader->Put(asset);
  const auto after = RenderMaskedGrades(device, plan, input, doc);
  retouch.ApplyUpdate({});
  const auto before = RenderMaskedGrades(device, Compile(doc, input), input, doc);
  ExpectFiniteImage("body", after, extent.width, extent.height);
  ExpectInRange("body", after, -1, 1);
  ASSERT_EQ(before.size(), after.size());
  int changed = 0;
  for (unsigned y = 0; y < extent.height; ++y) {
    for (unsigned x = 0; x < extent.width; ++x) {
      const auto i = 4 * (y * extent.width + x);
      ASSERT_EQ(after[i + 3], before[i + 3]);
      for (unsigned c = 0; c < 3; ++c) {
        if (x < 18 || x >= 46 || y < 10 || y >= 32)
          ASSERT_EQ(after[i + c], before[i + c]);
        else if (std::abs(after[i + c] - before[i + c]) > 0.001f)
          ++changed;
      }
    }
  }
  EXPECT_GT(changed, 100);
}

TEST_F(VulkanMaskTest, NestedRelationSeparatesAnAbsentInputFromZeroCoverage) {
  auto doc = MakeDocument();
  for (const auto* name : {"outside", "inside", "selected"}) {
    AddMask(doc, mask_range_test::MakeFullCoverageMask(name));
  }
  auto&        grade = *doc.PrimaryGrade();
  const MaskId inside{"inside"}, selected{"selected"};
  grade.SetMaskOpacity(inside, 0.0f);
  grade.SetMaskOpacity(selected, 0.2f);
  const MaskExpression expression{{MaskOp::Leaf, MaskId{"outside"}},
                                  {MaskOp::Leaf, inside},
                                  {MaskOp::Leaf, selected},
                                  {MaskOp::Complement},
                                  {MaskOp::Intersect},
                                  {MaskOp::Group},
                                  {MaskOp::Subtract}};
  grade.SetMaskExpression(expression);
  const auto                             input = MakeInput(80, 64);
  const auto                             plan  = Compile(doc, input);
  VulkanRenderDevice                     device;
  MaskCoverageProbeRecord<VulkanBackend> record{
      {grade.Id(), selected, {}, MaskCoverageTarget::Relation}};
  const auto run = [&] {
    (void)device.Execute(plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
                         ResultPersistenceScope::AllCurrentResults, &record);
    device.WaitIdle();
  };
  for (const bool active : {true, false}) {
    if (!active) grade.SetMaskEnabled(inside, false);
    for (int i = 0; i < 2; ++i) {
      run();
      ASSERT_NE(record.target, nullptr);
      EXPECT_EQ(record.operation, MaskOp::Intersect);
      EXPECT_EQ(record.has_previous, active);
      std::vector<float> rgba(80 * 64 * 4);
      device.Workspace().Device().DownloadTexture2D(
          record.target->texture, std::as_writable_bytes(std::span(rgba)), device.CommandContext());
      EXPECT_NEAR(rgba[0], 0.8f, 0.001f);
      EXPECT_EQ(rgba[1], 0.0f);
      EXPECT_NEAR(rgba[2], active ? 1.0f : 0.2f, 0.001f);
    }
  }
  auto disabled       = expression;
  disabled[5].enabled = false;
  grade.SetMaskExpression(disabled);
  run();
  EXPECT_EQ(record.target, nullptr);
}

TEST_F(VulkanMaskTest, OnlyMissingOperationInputsUseScratchOnCacheHits) {
  auto doc = MakeDocument();
  for (const auto* name : {"a", "b", "c", "d"})
    AddMask(doc, mask_range_test::MakeFullCoverageMask(name));
  auto& grade = *doc.PrimaryGrade();
  grade.SetMaskExpression({{MaskOp::Leaf, MaskId{"a"}},
                           {MaskOp::Leaf, MaskId{"b"}},
                           {MaskOp::Intersect},
                           {MaskOp::Leaf, MaskId{"c"}},
                           {MaskOp::Subtract},
                           {MaskOp::Leaf, MaskId{"d"}},
                           {MaskOp::Subtract}});
  const auto input = MakeInput(80, 64);
  const auto plan  = Compile(doc, input);
  for (const bool show : {false, true}) {
    VulkanRenderDevice                     device;
    MaskCoverageProbeRecord<VulkanBackend> record{
        {grade.Id(), MaskId{"c"}, {}, MaskCoverageTarget::Relation}};
    for (const bool cached : {false, true}) {
      device.ResetPassStats();
      (void)device.Execute(plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
                           ResultPersistenceScope::AllCurrentResults, show ? &record : nullptr);
      device.WaitIdle();
      const auto& stats = device.PassStats();
      EXPECT_EQ(stats.mask_union_skip, cached ? 1u : 0u);
      EXPECT_EQ(stats.mask_composition_dispatches, cached ? (show ? 1u : 0u) : 3u);
      EXPECT_EQ(stats.mask_peak_scratch_images, cached ? (show ? 1u : 0u) : 2u);
      EXPECT_EQ(stats.mask_display_dispatches, show ? 1u : 0u);
    }
  }
}

TEST_F(VulkanMaskTest, SelectedRangeChangesInsideAnUnchangedUnion) {
  auto doc = MakeDocument();
  AddMask(doc, mask_range_test::MakeFullCoverageMask("z"));
  AddMask(doc, mask_range_test::MakeFullCoverageMask("a"));
  auto& grade = *doc.PrimaryGrade();
  grade.SetMaskOpacity(MaskId{"a"}, 0.6f);
  const auto                             input = MakeInput(80, 64);
  const auto                             plan  = Compile(doc, input);
  VulkanRenderDevice                     device;
  MaskCoverageProbeRecord<VulkanBackend> record{
      {grade.Id(), MaskId{"a"}, {}, MaskCoverageTarget::Relation}};
  const auto run = [&](bool show) {
    const auto before = device.PassStats();
    (void)device.Execute(plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
                         ResultPersistenceScope::AllCurrentResults, show ? &record : nullptr);
    device.WaitIdle();
    const auto after = device.PassStats();
    EXPECT_EQ(after.mask_display_dispatches - before.mask_display_dispatches, show ? 1u : 0u);
    EXPECT_EQ(after.mask_peak_scratch_images, 0u);
    EXPECT_EQ(after.mask_composition_dispatches - before.mask_composition_dispatches,
              after.mask_union_execute - before.mask_union_execute);
    if (!show || !record.target) return std::vector<float>{};
    EXPECT_TRUE(record.has_previous);
    EXPECT_EQ(record.operation, MaskOp::Add);
    std::vector<float> rgba(80 * 64 * 4);
    device.Workspace().Device().DownloadTexture2D(
        record.target->texture, std::as_writable_bytes(std::span(rgba)), device.CommandContext());
    for (std::size_t i = 0; i < rgba.size(); i += 4) {
      EXPECT_TRUE(std::isfinite(rgba[i]) && rgba[i] >= 0 && rgba[i] <= 1);
      EXPECT_EQ(rgba[i + 1], 0);
      EXPECT_EQ(rgba[i + 2], 1);
      EXPECT_EQ(rgba[i + 3], 1);
    }
    return rgba;
  };
  run(false);
  run(false);
  const auto before = run(true);
  ASSERT_FALSE(before.empty());
  EXPECT_NEAR(before.front(), 0.6f, 0.001f);
  grade.SetMaskLuminanceRange(MaskId{"a"}, LuminanceRangeModel{0.95f, 1.0f, 0.01f});
  const auto after = run(true);
  EXPECT_NE(before, after);
  EXPECT_EQ(after, run(true));
  grade.SetMaskRangeMode(MaskId{"a"}, MaskRangeMode::ExcludeLuminance);
  const auto excluded = run(true);
  ASSERT_EQ(after.size(), excluded.size());
  EXPECT_NE(excluded, after);
  for (std::size_t i = 0; i < after.size(); i += 4) {
    ASSERT_NEAR(excluded[i] + after[i], before[i], 1.0f / 255);
  }
  grade.SetMaskRangeMode(MaskId{"a"}, MaskRangeMode::Include);
  EXPECT_EQ(after, run(true));
}

TEST_F(VulkanMaskTest, ExposureUsesTheComposedSelectionInTheSamePlan) {
  auto  doc   = multi_grade_test::MakeIdentityGradeDocument();
  auto* grade = doc.PrimaryGrade();
  auto& exposure =
      multi_grade_test::GradeAdjustment<ExposureModel>(doc, grade->Id(), type_ids::Exposure());
  AddMask(doc, mask_range_test::MakeFullCoverageMask("full"));
  AddMask(doc, mask_range_test::MakeFullCoverageMask("zero"));
  grade->SetMaskOpacity(MaskId{"zero"}, 0.0f);
  const MaskTerm     full{MaskOp::Leaf, MaskId{"full"}}, zero{MaskOp::Leaf, MaskId{"zero"}};
  const auto         input = MakeInput(80, 64);
  const auto         plan  = Compile(doc, input);
  VulkanRenderDevice device;
  const auto         original = RenderMaskedGrades(device, plan, input, doc);
  exposure.SetValue(1.0f);
  grade->SetMaskExpression({zero, full, {MaskOp::Subtract}});
  const auto protected_pixels = RenderMaskedGrades(device, plan, input, doc);
  grade->SetMaskExpression({full, zero, {MaskOp::Subtract}});
  const auto exposed = RenderMaskedGrades(device, plan, input, doc);
  grade->SetMaskRangeMode(full.mask, MaskRangeMode::ExcludeLuminance);
  const auto excluded = RenderMaskedGrades(device, plan, input, doc);
  ExpectFiniteImage("excluded exposure", excluded, 80, 64);
  ASSERT_EQ(original.size(), excluded.size());
  ExpectFiniteImage("composed exposure", exposed, 80, 64);
  ASSERT_EQ(original.size(), protected_pixels.size());
  ASSERT_EQ(original.size(), exposed.size());
  bool changed = false;
  for (std::size_t i = 0; i < original.size(); ++i) {
    ASSERT_NEAR(original[i], protected_pixels[i], 1e-5f);
    ASSERT_NEAR(original[i], excluded[i], 1e-5f);
    changed |= std::abs(original[i] - exposed[i]) > 0.01f;
  }
  EXPECT_TRUE(changed);
}

TEST_F(VulkanMaskTest, MaskedGradesRenderFiniteValues) {
  // Two Grades: the second Grade's Hue Range reads the output of the first Grade (a scene-work
  // member), as in the product order.
  auto document = multi_grade_test::MakeIdentityGradeDocument();
  multi_grade_test::GradeAdjustment<ExposureModel>(document, document.PrimaryGrade()->Id(),
                                                   type_ids::Exposure())
      .SetValue(1.2F);
  AddMask(document, MakeRotatedRadial("mask.rotated"));
  AddMask(document, MakeDiagonalGradient("mask.gradient"));
  multi_grade_test::AddCleanGradesBeforeDrt(document, {"grade.b"});
  auto* second = multi_grade_test::GradeNode(document, "grade.b");
  ASSERT_NE(second, nullptr);
  multi_grade_test::GradeAdjustment<ExposureModel>(document, second->Id(), type_ids::Exposure())
      .SetValue(-0.8F);
  auto hue        = mask_range_test::MakeFullCoverageMask("mask.second_hue");
  hue.color_range = ColorRangeModel{0.0F, 140.0F, 30.0F};
  (void)grade_mask_test::AddMask(*second, hue);
  document.MarkTopologyChanged();

  const auto         input = MakeInput(160, 120);
  const auto         plan  = Compile(document, input);
  VulkanRenderDevice device;
  const auto         vulkan = RenderMaskedGrades(device, plan, input, document);
  ExpectFiniteImage("two masked Grades", vulkan, plan.geometry.render_extent.width,
                    plan.geometry.render_extent.height);
}

}  // namespace
}  // namespace altraw
