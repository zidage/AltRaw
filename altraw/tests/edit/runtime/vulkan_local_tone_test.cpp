//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

// The Local Laplacian stage of the Color Grade (Shadows, Highlights) on the Vulkan backend
// (#1036, phase VK10): the full frame, a region of interest, a slider edit, the mix, the mask, and
// the curve input histogram give finite values and change the image; the canonical planes, the
// steady state, the recording rule, and the failures of the pass.

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../graph/grade_owned_mask_support.hpp"
#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "curve_input_histogram_test_support.hpp"
#include "edit/graph/adjustment_ownership.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/mask/mask_model.hpp"
#include "edit/operators/models/scalar_operator_model.hpp"
#include "edit/runtime/curve_input_histogram.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/local_tone_cache_ids.hpp"
#include "edit/runtime/local_tone_mapping.hpp"
#include "edit/runtime/local_tone_plan.hpp"
#include "edit/runtime/texture_format.hpp"
#include "edit/runtime/vulkan/vulkan_develop_pass.hpp"
#include "edit/runtime/vulkan/vulkan_geometry_camera_pass.hpp"
#include "edit/runtime/vulkan/vulkan_local_tone_pass.hpp"
#include "edit/runtime/vulkan/vulkan_pass_encoder.hpp"
#include "edit/runtime/vulkan/vulkan_primary_grade_pass.hpp"
#include "multi_grade_runtime_test_support.hpp"
#include "vulkan_pass_test_support.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace altraw {
namespace {

using namespace vulkan_pass_test;

constexpr std::uint32_t kWidth  = 256;
constexpr std::uint32_t kHeight = 192;

/// Scene-linear camera RGB with large tonal regions and fine detail: a slow gradient from 2^-8
/// to 2^2, a bright window, a dark block, a texture of 12 % on every texel, and hues that change
/// along y. The Local Laplacian stage needs large regions to move and detail to keep.
auto                    MakeTonePlane(std::uint32_t width, std::uint32_t height) -> HostImagePlane {
  HostImagePlane plane;
  plane.extent       = {width, height};
  plane.stride_bytes = width * 16U;
  plane.format       = HostPixelFormat::F32Rgba;
  auto  storage = std::shared_ptr<std::byte>(new std::byte[plane.ByteCount()],
                                                                [](std::byte* pointer) { delete[] pointer; });
  auto* pixels  = reinterpret_cast<float*>(storage.get());
  for (std::uint32_t y = 0; y < height; ++y) {
    const float v   = static_cast<float>(y) / static_cast<float>(height - 1);
    const float hue = 6.2831853F * v;
    for (std::uint32_t x = 0; x < width; ++x) {
      const float u    = static_cast<float>(x) / static_cast<float>(width - 1);
      float       stop = -8.0F + 7.0F * u + 3.0F * v;
      if (u > 0.55F && u < 0.85F && v > 0.15F && v < 0.45F) {
        stop = 2.0F;  // a bright window
      } else if (u > 0.1F && u < 0.35F && v > 0.6F && v < 0.9F) {
        stop = -7.0F;  // a dark block
      }
      const float texture = 1.0F + 0.12F * std::sin(0.9F * static_cast<float>(x)) *
                                       std::cos(0.7F * static_cast<float>(y));
      const float level = std::exp2(stop) * texture;
      const auto  index = (static_cast<std::size_t>(y) * width + x) * 4;
      pixels[index + 0] = level * (1.0F + 0.35F * std::cos(hue));
      pixels[index + 1] = level * (1.0F + 0.35F * std::cos(hue - 2.0943951F));
      pixels[index + 2] = level * (1.0F + 0.35F * std::cos(hue + 2.0943951F));
      pixels[index + 3] = 1.0F;
    }
  }
  plane.bytes = std::const_pointer_cast<const std::byte>(storage);
  return plane;
}

auto MakeToneInput(std::uint32_t width = kWidth, std::uint32_t height = kHeight)
    -> PreparedRawInput {
  return RawInputLoader::FromDirectRgb(MakeTonePlane(width, height),
                                       gpu_dag_test::FullSensor(width, height));
}

auto Compile(const PipelineDocument& document, const PreparedRawInput& input,
             const RenderRequest& request = RenderRequest{}) -> ExecutionPlan {
  return GraphCompiler::Compile(document, input.CompileSource(), request);
}

/// The left-center half of the frame at its own pixel size: a region of interest.
auto RegionRequest(std::uint32_t width, std::uint32_t height) -> RenderRequest {
  RenderRequest request;
  request.view.visible_rect_in_edit_space = NormalizedRect{0.25F, 0.0F, 0.5F, 1.0F};
  request.view.viewport_extent            = Extent2D{width / 2, height};
  return request;
}

/// An R8 mask with a ramp along x and a step along y: coverage 0, partial, and 1.
auto MakeMaskBytes(std::uint32_t width, std::uint32_t height) -> std::vector<std::byte> {
  std::vector<std::byte> bytes(static_cast<std::size_t>(width) * height);
  for (std::uint32_t y = 0; y < height; ++y) {
    for (std::uint32_t x = 0; x < width; ++x) {
      const auto ramp = static_cast<std::uint32_t>(255U * x / (width - 1));
      bytes[static_cast<std::size_t>(y) * width + x] =
          static_cast<std::byte>(y < height / 4 ? 0U : (y >= 3 * height / 4 ? 255U : ramp));
    }
  }
  return bytes;
}

auto IdentityDocument() -> PipelineDocument {
  return multi_grade_test::MakeIdentityGradeDocument();
}

void SetShadows(PipelineDocument& document, float value) {
  multi_grade_test::GradeAdjustment<ShadowsModel>(document, document.PrimaryGrade()->Id(),
                                                  type_ids::Shadows())
      .SetValue(value);
}

void SetHighlights(PipelineDocument& document, float value) {
  multi_grade_test::GradeAdjustment<HighlightsModel>(document, document.PrimaryGrade()->Id(),
                                                     type_ids::Highlights())
      .SetValue(value);
}

/// Removes the color adjustments of the primary Grade, so the Local Laplacian stage is its last
/// write.
void RemoveColorAdjustments(PipelineDocument& document) {
  auto* grade = document.PrimaryGrade();
  ASSERT_NE(grade, nullptr);
  for (const auto& type : ColorGradeCompileOrder()) {
    if (ColorGradeCompileGroupOf(type) != ColorGradeCompileGroup::Color) {
      continue;
    }
    const auto* id = grade->FindAdjustmentIdByType(type);
    ASSERT_NE(id, nullptr) << type.Text();
    grade->RemoveAdjustment(AdjustmentInstanceId{*id});
  }
}

/// Adds a radial mask to the primary Grade; the render gives its output as an R8 image, so the
/// case holds the mask fixed (VulkanMaskTest checks MaskEvaluate).
void AddMask(PipelineDocument& document) {
  MaskModel mask;
  mask.id     = MaskId{"mask.radial"};
  mask.source = RadialMaskSource{};
  (void)grade_mask_test::AddMask(*document.PrimaryGrade(), std::move(mask));
  document.MarkTopologyChanged();
}

/// The images and the Grade outcome of one render.
struct ToneRender {
  std::vector<float>       input;
  std::vector<float>       output;
  VulkanPrimaryGradeResult result{};
};

/// Develop, GeometryResample, CameraToAp1, then every Color Grade on @p device; publishes the
/// results. With @p mask, the mask output of the first Grade is that R8 image.
auto Render(VulkanRenderDevice& device, const ExecutionPlan& plan, const PreparedRawInput& input,
            const PipelineDocument& document, const std::vector<std::byte>* mask = nullptr,
            CurveInputHistogramRecord* histogram = nullptr) -> ToneRender {
  ToneRender render;
  device.BeginRender();
  try {
    ExecuteVulkanDevelop(device, plan, input, document);
    ExecuteVulkanGeometryResample(device, plan);
    ExecuteVulkanCameraColor(device, plan, document);
    if (mask != nullptr) {
      const auto& extent = plan.geometry.render_extent;
      auto&       lease  = device.Workspace().AcquireImageForWrite(
          plan.FirstGrade()->mask_output, {extent.width, extent.height, TextureFormat::R8});
      device.Workspace().Device().UploadTexture2D(lease.Texture(), *mask, device.CommandContext());
    }
    render.result = ExecuteVulkanPrimaryGrade(device, plan, input, document, histogram);
    device.EndRender();
    device.WaitIdle();
  } catch (...) {
    device.CancelRender();
    throw;
  }
  render.input  = DownloadImage(device, plan.develop_output);
  render.output = DownloadScene(device, render.result.output_binding);
  device.PublishResults();
  return render;
}

/// The largest absolute change of the output from the input: a case tests the stage, not an
/// alias of the input.
auto LargestChange(const ToneRender& render) -> double {
  double change = 0.0;
  for (std::size_t i = 0; i < render.output.size(); ++i) {
    change = std::max(change, std::abs(static_cast<double>(render.output[i]) - render.input[i]));
  }
  return change;
}

/// Expects the output of @p render finite, of the render extent of @p plan.
void ExpectFiniteOutput(const std::string& label, const ToneRender& render,
                        const ExecutionPlan& plan) {
  ExpectFiniteImage(label, render.output, plan.geometry.render_extent.width,
                    plan.geometry.render_extent.height);
}

class VulkanLocalToneTest : public vulkan_workspace_test::VulkanWorkspaceFixture {};

template <class Exposure>
auto MakeExposureInput(std::uint32_t width, std::uint32_t height, Exposure exposure)
    -> PreparedRawInput {
  HostImagePlane plane;
  plane.extent       = {width, height};
  plane.stride_bytes = width * 4U * sizeof(float);
  plane.format       = HostPixelFormat::F32Rgba;
  auto  storage      = std::shared_ptr<std::byte>(new std::byte[plane.ByteCount()],
                                                  [](std::byte* p) { delete[] p; });
  auto* pixels       = reinterpret_cast<float*>(storage.get());
  for (std::uint32_t y = 0; y < height; ++y) {
    for (std::uint32_t x = 0; x < width; ++x) {
      const auto index = (static_cast<std::size_t>(y) * width + x) * 4;
      std::fill_n(pixels + index, 3, 0.18F * std::exp2(exposure(x, y)));
      pixels[index + 3] = 1.0F;
    }
  }
  plane.bytes = std::move(storage);
  return RawInputLoader::FromDirectRgb(plane, gpu_dag_test::FullSensor(width, height));
}

TEST_F(VulkanLocalToneTest, FlatTonesReceiveTheFullSliderAdjustmentAtEachSample) {
  // Center the four patches on LLF sample gammas. The Laplacian is zero here,
  // so the full requested adjustment is the sample target minus its gamma.
  constexpr std::uint32_t patch   = 512;
  constexpr std::uint32_t height  = 64;
  constexpr std::uint32_t width   = 4 * patch;
  const auto              neutral = local_tone_mapping::BuildSamples(0.0F, 0.0F);
  const auto              sample  = [](std::uint32_t x) { return 2U + 2U * (x / patch); };
  ASSERT_GT(neutral.size(), sample(width - 1));
  std::vector<float> pixels(width * height * 4U, 1.0F);
  for (std::uint32_t i = 0; i < width * height; ++i) {
    std::fill_n(pixels.data() + 4 * i, 3, neutral[sample(i % width)].gamma);
  }
  const auto         input    = MakeToneInput(width, height);
  auto               document = IdentityDocument();
  VulkanRenderDevice device;
  auto&              workspace = device.Workspace();
  const auto         work      = FrameSceneBinding::WorkImage(SceneWorkMember::Member0);
  for (const auto& [shadows, highlights] :
       {std::pair{25.0F, 0.0F}, std::pair{50.0F, 0.0F}, std::pair{100.0F, 0.0F},
        std::pair{150.0F, 0.0F}, std::pair{0.0F, -25.0F}, std::pair{0.0F, -50.0F},
        std::pair{0.0F, -100.0F}, std::pair{0.0F, -150.0F}, std::pair{150.0F, -150.0F},
        std::pair{-100.0F, 0.0F}, std::pair{0.0F, 100.0F}}) {
    SCOPED_TRACE(::testing::Message() << shadows << ", " << highlights);
    SetShadows(document, shadows);
    SetHighlights(document, highlights);
    const auto plan = Compile(document, input);
    device.BeginRender();
    workspace.PrepareResultValidity(plan, document, input);
    workspace.EnsureSceneWorkImages({width, height});
    auto& member = workspace.SceneWork().Member(work.member);
    workspace.Device().UploadBufferRange(member.Storage(), 0, std::as_bytes(std::span(pixels)),
                                         device.CommandContext());
    const auto result = ExecuteVulkanLocalTone(
        device, work, work, FrameSceneBinding::CachedImage(plan.develop_output),
        document.PrimaryGrade()->Id(), shadows, highlights, plan.geometry, 1.0F, nullptr);
    device.EndRender();
    device.WaitIdle();
    EXPECT_TRUE(result.rebuilt_reference);
    const auto output = DownloadScene(device, work);
    device.PublishResults();
    ExpectFiniteImage("flat tones", output, width, height);
    ASSERT_EQ(output.size(), pixels.size());
    const auto samples = local_tone_mapping::BuildSamples(ClampedLocalToneShadow(shadows),
                                                          ClampedLocalToneHighlight(highlights));
    for (std::uint32_t x = patch / 2; x < width; x += patch) {
      const auto  i     = (width * (height / 2) + x) * 4 + 1;
      const auto& tone  = samples[sample(x)];
      const float delta = output[i] - pixels[i];
      EXPECT_NEAR(delta, tone.target - tone.gamma, 0.001F * local_tone_mapping::kAcesccCodePerEv);
    }
  }
}

// A sloping silhouette and a one-pixel rail against a uniform sky (#1656).
auto DarkSubject(std::uint32_t x, std::uint32_t y, std::uint32_t width) -> bool {
  return x < width / 3 + y / 3 || x == 3 * width / 4;
}

TEST_F(VulkanLocalToneTest, StrongAdjustmentsKeepBothSidesOfBacklitContoursUniform) {
  constexpr std::uint32_t height = 161;
  // Native guide size and two different alignments at the 2048-pixel limit.
  for (const auto width : {769U, 3071U, 4097U}) {
    for (const bool use_curve : {false, true}) {
      for (const auto shadows : {true, false}) {
        SCOPED_TRACE(::testing::Message()
                     << width << " curve " << use_curve << " shadows " << shadows);
        const auto    input = MakeExposureInput(width, height, [=](auto x, auto y) {
          return DarkSubject(x, y, width) ? (shadows ? -6.0F : -2.0F) : (shadows ? -0.5F : 4.0F);
        });
        // Change only the RGB curve between the two looks.
        RawImportLook look;
        look.exposure_ev = 0.0F;
        look.saturation  = 1.0F;
        auto document    = CreateDefaultPipelineDocument(look);
        gpu_dag_test::EnsureTestCameraProfile(document);
        if (!use_curve) {
          multi_grade_test::ResetGradeLookToIdentity(*document.PrimaryGrade());
        }
        VulkanRenderDevice device;
        const auto         before = Render(device, Compile(document, input), input, document);
        SetShadows(document, shadows ? 150.0F : 0.0F);
        SetHighlights(document, shadows ? 0.0F : -150.0F);
        const auto plan  = Compile(document, input);
        const auto after = Render(device, plan, input, document);
        ExpectFiniteOutput("backlit contour", after, plan);
        ASSERT_EQ(after.output.size(), static_cast<std::size_t>(width) * height * 4);
        ASSERT_EQ(before.output.size(), after.output.size());
        const auto delta = [&](std::uint32_t x, std::uint32_t y) {
          const auto index = (static_cast<std::size_t>(y) * width + x) * 4 + 1;
          return (after.output[index] - before.output[index]) /
                 local_tone_mapping::kAcesccCodePerEv;
        };
        // Compare the adjustment at every pixel with the same tone far from the edge.
        const float dark = delta(4, height / 2);
        const float sky  = delta(width - 5, height / 2);
        EXPECT_GT(shadows ? dark : -sky, 1.0F);
        if (!shadows) {
          EXPECT_NEAR(dark, 0.0F, 0.001F);
        }
        float max_rim = 0.0F;
        for (std::uint32_t y = 0; y < height; ++y) {
          for (std::uint32_t x = 0; x < width; ++x) {
            const float flat = DarkSubject(x, y, width) ? dark : sky;
            max_rim          = std::max(max_rim, std::abs(delta(x, y) - flat));
          }
        }
        EXPECT_LT(max_rim, 0.05F);
      }
    }
  }
}

TEST_F(VulkanLocalToneTest, ShadowLiftPreservesDarkContrastBesideABrightBackground) {
  constexpr std::uint32_t width  = 1536;
  constexpr std::uint32_t height = 64;
  constexpr std::uint32_t edge   = 1024;
  for (const auto period : {8U, 32U, 64U, 128U}) {
    SCOPED_TRACE(period);
    const auto input    = MakeExposureInput(width, height, [=](auto x, auto) {
      return x < edge ? -3.5F + std::sin(6.2831853F * static_cast<float>(x % period) / period)
                         : 2.0F;
    });
    auto       document = IdentityDocument();
    SetShadows(document, 150.0F);
    VulkanRenderDevice device;
    const auto         plan  = Compile(document, input);
    const auto         after = Render(device, plan, input, document);
    ExpectFiniteOutput("shadow contrast", after, plan);
    ASSERT_EQ(after.output.size(), width * height * 4U);
    // Compare equal phases on the same row, at and away from the silhouette.
    const auto contrast = [&](std::uint32_t start) {
      const auto peak = (width * (height / 2) + start + period / 4) * 4 + 1;
      return (after.output[peak] - after.output[peak + 2 * period]) /
             local_tone_mapping::kAcesccCodePerEv;
    };
    const float inside   = contrast(256);
    const float adjacent = contrast(edge - period);
    EXPECT_GT(inside, 1.7F);
    EXPECT_NEAR(adjacent, inside, 0.05F * inside);
  }
}

TEST_F(VulkanLocalToneTest, ShadowLiftLimitsSpillOutsideASoftBacklitEdge) {
  constexpr std::uint32_t width      = 1536;
  constexpr std::uint32_t height     = 81;
  constexpr std::uint32_t transition = 8;
  // Interpolate scene light over eight pixels, varying the alignment with the pyramid by row.
  const auto              edge       = [](std::uint32_t y) { return 700U + y / 3; };
  const auto              input      = MakeExposureInput(width, height, [=](auto x, auto y) {
    const float t =
        std::clamp((static_cast<float>(x) - edge(y) + 1) / (1 + transition), 0.0F, 1.0F);
    return std::log2(std::lerp(std::exp2(-6.0F), std::exp2(-0.5F), t));
  });
  auto                    document   = IdentityDocument();
  SetShadows(document, 150.0F);
  VulkanRenderDevice device;
  const auto         plan  = Compile(document, input);
  const auto         after = Render(device, plan, input, document);
  ExpectFiniteOutput("soft contour", after, plan);
  ASSERT_EQ(after.output.size(), width * height * 4U);
  float max_rim = 0.0F;
  for (std::uint32_t y = 0; y < height; ++y) {
    const auto level = [&](std::uint32_t x) { return after.output[(y * width + x) * 4 + 1]; };
    for (std::uint32_t x = 0; x < width; ++x) {
      if (x >= edge(y) && x < edge(y) + transition) {
        continue;
      }
      const float flat = x < edge(y) ? level(0) : level(width - 1);
      max_rim          = std::max(max_rim, std::abs(level(x) - flat));
    }
  }
  EXPECT_LT(max_rim / local_tone_mapping::kAcesccCodePerEv, 0.15F);
}

TEST_F(VulkanLocalToneTest, ShadowsAndHighlightsChangeTheImageWithFiniteValues) {
  struct Case {
    const char*   name;
    float         shadows;
    float         highlights;
    std::uint32_t width;
    std::uint32_t height;
  };
  const std::vector<Case> cases = {
      {"Shadows +80", 80.0F, 0.0F, kWidth, kHeight},
      {"Shadows -60", -60.0F, 0.0F, kWidth, kHeight},
      {"Highlights -100", 0.0F, -100.0F, kWidth, kHeight},
      {"Highlights +50", 0.0F, 50.0F, kWidth, kHeight},
      {"Shadows +150, Highlights -150 (the slider ends)", 150.0F, -150.0F, kWidth, kHeight},
      {"Shadows +45, Highlights -70 on 203 x 157", 45.0F, -70.0F, 203, 157},
  };
  for (const auto& c : cases) {
    const auto input    = MakeToneInput(c.width, c.height);
    auto       document = IdentityDocument();
    SetShadows(document, c.shadows);
    SetHighlights(document, c.highlights);
    const auto         plan = Compile(document, input);
    VulkanRenderDevice vulkan_device;
    const auto         vulkan = Render(vulkan_device, plan, input, document);
    EXPECT_EQ(vulkan.result.local_tone_pass_count, 1U) << c.name;
    EXPECT_TRUE(vulkan.result.local_tone_rebuilt_reference) << c.name;
    EXPECT_FALSE(vulkan.result.local_tone_sampled_canonical_reference) << c.name;
    EXPECT_GT(vulkan.result.local_tone_transient_bytes, 0U) << c.name;
    ExpectFiniteOutput(c.name, vulkan, plan);
    EXPECT_GT(LargestChange(vulkan), 1.0e-2) << c.name << ": the stage left its input";
  }
}

TEST_F(VulkanLocalToneTest, RegionOfInterestSamplesTheCanonicalPlanesOrBuildsItsOwn) {
  const auto input    = MakeToneInput();
  auto       document = IdentityDocument();
  SetShadows(document, 75.0F);
  SetHighlights(document, -40.0F);
  const auto full_plan   = Compile(document, input);
  const auto region_plan = Compile(document, input, RegionRequest(kWidth, kHeight));
  ASSERT_EQ(region_plan.geometry.render_extent.width, kWidth / 2);
  ASSERT_NE(region_plan.geometry.render_extent.width,
            region_plan.geometry.full_reference_extent.width);

  // After a full frame, the region samples the canonical planes of the full frame.
  {
    VulkanRenderDevice vulkan_device;
    const auto         vulkan_full = Render(vulkan_device, full_plan, input, document);
    ASSERT_TRUE(vulkan_full.result.local_tone_rebuilt_reference);
    const auto vulkan = Render(vulkan_device, region_plan, input, document);
    EXPECT_FALSE(vulkan.result.local_tone_rebuilt_reference);
    EXPECT_TRUE(vulkan.result.local_tone_sampled_canonical_reference);
    EXPECT_EQ(vulkan.result.local_tone_reference_resource_id,
              vulkan_full.result.local_tone_reference_resource_id);
    ExpectFiniteOutput("region after a full frame", vulkan, region_plan);
    EXPECT_GT(LargestChange(vulkan), 1.0e-2);
  }
  // Without a canonical plane, the region builds planes of its own and keeps none.
  {
    VulkanRenderDevice vulkan_device;
    const auto         vulkan = Render(vulkan_device, region_plan, input, document);
    EXPECT_TRUE(vulkan.result.local_tone_rebuilt_reference);
    EXPECT_FALSE(vulkan.result.local_tone_sampled_canonical_reference);
    EXPECT_EQ(vulkan.result.local_tone_reference_resource_id, 0U);
    EXPECT_EQ(
        vulkan_device.Workspace().Images().Find(LocalToneSourceId(document.PrimaryGrade()->Id())),
        nullptr);
    ExpectFiniteOutput("region without a canonical plane", vulkan, region_plan);
    EXPECT_GT(LargestChange(vulkan), 1.0e-2);
  }
}

TEST_F(VulkanLocalToneTest, ColdRegionAndLargerBaseUseOneFullToneSource) {
  const auto input = MakeToneInput();
  auto       doc   = IdentityDocument();
  SetShadows(doc, 75.f);
  SetHighlights(doc, -40.f);
  VulkanRenderDevice device;
  const auto&        stats  = device.PassStats();
  const auto         render = [&](const RenderRequest& request, FrameRole role) {
    const auto plan = Compile(doc, input, request);
    const auto id = device.Execute(plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
                                           ResultPersistenceScopeForRole(role));
    device.WaitIdle();
    auto       pixels = DownloadImage(device, id);
    const auto extent = plan.geometry.render_extent;
    ExpectFiniteImage("tone", pixels, extent.width, extent.height);
    ExpectInRange("tone", pixels, -.1f, 1.1f);
    return pixels;
  };
  const auto roi  = RegionRequest(kWidth, kHeight);
  const auto cold = render(roi, FrameRole::DetailPatch);
  EXPECT_EQ(stats.tone_source_builds, 1);
  EXPECT_EQ(stats.tone_samples, 1);
  render({}, FrameRole::QualityBase);
  EXPECT_EQ(render(roi, FrameRole::DetailPatch), cold);
  SetHighlights(doc, -65.f);
  render(roi, FrameRole::DetailPatch);
  EXPECT_EQ(stats.tone_source_builds, 1);
  EXPECT_EQ(stats.tone_result_builds, 2);
  EXPECT_EQ(stats.clarity_builds, 0);
}

TEST_F(VulkanLocalToneTest, SliderEditReusesTheCanonicalSource) {
  const auto input    = MakeToneInput();
  auto       document = IdentityDocument();
  SetShadows(document, 25.0F);
  VulkanRenderDevice vulkan_device;
  const auto         first = Render(vulkan_device, Compile(document, input), input, document);
  const auto  grade_id   = document.PrimaryGrade()->Id();
  const auto& images     = vulkan_device.Workspace().Images();
  const auto  source_rev = images.PublishedRevision(LocalToneSourceId(grade_id));
  const auto  result_rev = images.PublishedRevision(LocalToneResultId(grade_id));
  ASSERT_TRUE(first.result.local_tone_rebuilt_reference);
  ASSERT_NE(source_rev, 0U);

  SetShadows(document, 70.0F);
  const auto plan   = Compile(document, input);
  const auto vulkan = Render(vulkan_device, plan, input, document);
  EXPECT_TRUE(vulkan.result.local_tone_rebuilt_reference);
  EXPECT_FALSE(vulkan.result.local_tone_sampled_canonical_reference);
  EXPECT_EQ(vulkan.result.local_tone_reference_resource_id,
            first.result.local_tone_reference_resource_id);
  EXPECT_EQ(images.PublishedRevision(LocalToneSourceId(grade_id)), source_rev);
  EXPECT_NE(images.PublishedRevision(LocalToneResultId(grade_id)), result_rev);
  ExpectFiniteOutput("Shadows 25 -> 70", vulkan, plan);
  EXPECT_GT(LargestChange(vulkan), 1.0e-2);
}

TEST_F(VulkanLocalToneTest, MixAndMaskRenderFiniteValuesAndTheHistogramReadsTheUnmixedStage) {
  const auto input = MakeToneInput();
  {
    auto document = IdentityDocument();
    SetShadows(document, 90.0F);
    document.PrimaryGrade()->SetMix(0.6F);
    const auto         plan = Compile(document, input);
    VulkanRenderDevice vulkan_device;
    const auto         vulkan = Render(vulkan_device, plan, input, document);
    ExpectFiniteOutput("mix 0.6", vulkan, plan);
    EXPECT_GT(LargestChange(vulkan), 1.0e-2);
  }
  {
    auto document = IdentityDocument();
    SetHighlights(document, -120.0F);
    document.PrimaryGrade()->SetMix(0.8F);
    AddMask(document);
    const auto plan = Compile(document, input);
    ASSERT_NE(plan.FirstGrade(), nullptr);
    ASSERT_TRUE(plan.FirstGrade()->mask_stack.has_value());
    const auto         bytes = MakeMaskBytes(kWidth, kHeight);
    VulkanRenderDevice vulkan_device;
    const auto         vulkan = Render(vulkan_device, plan, input, document, &bytes);
    ExpectFiniteOutput("mix 0.8 with a mask", vulkan, plan);
    EXPECT_GT(LargestChange(vulkan), 1.0e-2);
  }
  {
    // A final Local Laplacian stage with a histogram writes the unmixed output, which the
    // histogram reads, and mixes in a pass without commands.
    auto document = IdentityDocument();
    RemoveColorAdjustments(document);
    SetShadows(document, 60.0F);
    VulkanRenderDevice vulkan_device;
    const auto         unmixed = Render(vulkan_device, Compile(document, input), input, document);
    document.PrimaryGrade()->SetMix(0.5F);
    const auto                plan  = Compile(document, input);
    const auto                plain = Render(vulkan_device, plan, input, document);
    CurveInputHistogramRecord record{document.PrimaryGrade()->Id()};
    const auto vulkan = Render(vulkan_device, plan, input, document, nullptr, &record);
    ASSERT_TRUE(record.recorded);
    EXPECT_EQ(vulkan.result.local_tone_pass_count, 1U);
    EXPECT_EQ(vulkan.result.pointwise_dispatch_count, plain.result.pointwise_dispatch_count + 1U);
    ExpectEqualToReference("the histogram render against the render without it", plain.output,
                           vulkan.output, kWidth, Uniform(1.0e-6), "the render without it");
    struct Rgb {
      float r = 0.0F;
      float g = 0.0F;
      float b = 0.0F;
    };
    std::vector<Rgb> stage(unmixed.output.size() / 4);
    for (std::size_t i = 0; i < stage.size(); ++i) {
      stage[i] = {unmixed.output[i * 4], unmixed.output[i * 4 + 1], unmixed.output[i * 4 + 2]};
    }
    EXPECT_EQ(ReadCurveInputHistogramCounts(vulkan_device, record.grade_id),
              curve_histogram_test::ReferenceCounts(stage, kWidth, kHeight));
    ExpectFiniteOutput("mix 0.5 with a histogram", vulkan, plan);
  }
}

TEST_F(VulkanLocalToneTest, CanonicalPlanesArePublishedOnlyAfterTheRender) {
  const auto input    = MakeToneInput();
  auto       document = IdentityDocument();
  SetShadows(document, 55.0F);
  const auto         plan     = Compile(document, input);
  const auto         grade_id = document.PrimaryGrade()->Id();
  const auto         source   = LocalToneSourceId(grade_id);
  const auto         result   = LocalToneResultId(grade_id);
  VulkanRenderDevice device;
  auto&              workspace = device.Workspace();

  // A cancelled render publishes nothing.
  device.BeginRender();
  ExecuteVulkanDevelop(device, plan, input, document);
  ExecuteVulkanGeometryResample(device, plan);
  ExecuteVulkanCameraColor(device, plan, document);
  const auto cancelled = ExecuteVulkanPrimaryGrade(device, plan, input, document);
  EXPECT_TRUE(cancelled.local_tone_rebuilt_reference);
  EXPECT_EQ(workspace.Images().PublishedRevision(source), 0U);
  device.CancelRender();
  EXPECT_EQ(workspace.Images().PublishedRevision(source), 0U);
  EXPECT_EQ(workspace.Images().PublishedRevision(result), 0U);

  const auto rendered = Render(device, plan, input, document);
  ASSERT_TRUE(rendered.result.local_tone_rebuilt_reference);
  for (const auto& id : {source, result}) {
    const auto* image = workspace.Images().Find(id);
    ASSERT_NE(image, nullptr);
    EXPECT_EQ(image->Texture().Format(), TextureFormat::R32f);
    const auto canonical = local_tone_mapping::ComputeMaskDimensions(
        static_cast<int>(kWidth), static_cast<int>(kHeight),
        local_tone_mapping::kReferenceMaskMaxLongEdge);
    EXPECT_EQ(image->Texture().Width(), static_cast<std::uint32_t>(canonical.width));
    EXPECT_EQ(image->Texture().Height(), static_cast<std::uint32_t>(canonical.height));
    EXPECT_NE(workspace.Images().PublishedRevision(id), 0U);
    EXPECT_EQ(workspace.Images().PublishedRevision(id),
              workspace.ResultInvalidation().RequiredRevision(id));
  }
  EXPECT_EQ(workspace.Images().PublishedAuxiliary(source), std::max(kWidth, kHeight));
  // The pyramid levels above level 0 are transient: no cached image, no node value.
  EXPECT_EQ(workspace.Images().Find(LocalToneLevelId(grade_id, "source", 1)), nullptr);
  EXPECT_EQ(workspace.Values().Find(LocalToneLevelId(grade_id, "remap_a", 0)), nullptr);
  EXPECT_EQ(rendered.result.local_tone_reference_resource_id,
            workspace.Images().Find(source)->Texture().ResourceId());
}

TEST_F(VulkanLocalToneTest, StableRenderSamplesTheCanonicalPlanesAndCreatesNoResource) {
  const auto input    = MakeToneInput();
  auto       document = IdentityDocument();
  SetShadows(document, 60.0F);
  const auto         plan = Compile(document, input);
  VulkanRenderDevice device;
  const auto         first = Render(device, plan, input, document);
  ASSERT_TRUE(first.result.local_tone_rebuilt_reference);

  // The second render: the Grade alone is counted (the Develop pass has scratch of its own).
  auto& backend = device.Workspace().Device();
  device.BeginRender();
  ExecuteVulkanDevelop(device, plan, input, document);
  ExecuteVulkanGeometryResample(device, plan);
  ExecuteVulkanCameraColor(device, plan, document);
  backend.ResetCounters();
  const auto second = ExecuteVulkanPrimaryGrade(device, plan, input, document);
  EXPECT_EQ(backend.BufferCreateCount(), 0U);
  EXPECT_EQ(backend.TextureCreateCount(), 0U);
  device.EndRender();
  device.WaitIdle();
  const auto output = DownloadScene(device, second.output_binding);
  device.PublishResults();
  EXPECT_FALSE(second.local_tone_rebuilt_reference);
  EXPECT_TRUE(second.local_tone_sampled_canonical_reference);
  EXPECT_EQ(second.local_tone_reference_resource_id, first.result.local_tone_reference_resource_id);
  // The sample of the canonical planes equals the render that built them.
  ExpectEqualToReference("the canonical sample against the rebuild", first.output, output, kWidth,
                         Uniform(0.0), "the first render");
}

TEST_F(VulkanLocalToneTest, LocalToneRecordsIntoTheOpenRecordingWithoutASubmission) {
  const auto input    = MakeToneInput();
  auto       document = IdentityDocument();
  SetShadows(document, 60.0F);
  SetHighlights(document, -60.0F);
  const auto         plan = Compile(document, input);
  VulkanRenderDevice device;
  auto&              backend = device.Workspace().Device();
  device.BeginRender();
  ExecuteVulkanDevelop(device, plan, input, document);
  ExecuteVulkanGeometryResample(device, plan);
  ExecuteVulkanCameraColor(device, plan, document);
  // PlanExecutor prepares the scene-work members before the first Grade.
  device.Workspace().EnsureSceneWorkImages(
      {plan.geometry.render_extent.width, plan.geometry.render_extent.height});
  backend.ResetCounters();
  const auto binding = PassEncoder<VulkanBackend, GpuPassKind::PrimaryColorGrade>::Encode(
      device, plan, input, document, *plan.FirstGrade(),
      FrameSceneBinding::CachedImage(plan.develop_output),
      FrameSceneBinding::WorkImage(SceneWorkMember::Member0),
      BindAndScheduleGrade(device.Workspace().Parameters(), *document.PrimaryGrade(),
                           *plan.FirstGrade(), plan.geometry, "Grade test"));
  EXPECT_TRUE(binding.IsWorkImage());
  EXPECT_EQ(backend.SubmitCount(), 0U);
  EXPECT_EQ(backend.WaitCount(), 0U);
  device.EndRender();
  device.WaitIdle();
  EXPECT_EQ(backend.SubmitCount(), 1U);
  device.PublishResults();
}

TEST_F(VulkanLocalToneTest, InvalidRequestsFailAndPublishNothing) {
  const auto input    = MakeToneInput();
  auto       document = IdentityDocument();
  SetShadows(document, 60.0F);
  const auto         plan     = Compile(document, input);
  const auto         grade_id = document.PrimaryGrade()->Id();
  VulkanRenderDevice device;
  const auto         scene = FrameSceneBinding::CachedImage(plan.develop_output);
  const auto         work  = FrameSceneBinding::WorkImage(SceneWorkMember::Member0);
  // Outside BeginRender.
  EXPECT_THROW((void)ExecuteVulkanLocalTone(device, work, work, scene, grade_id, 60.0F, 0.0F,
                                            plan.geometry, 1.0F, nullptr),
               std::runtime_error);
  // The working binding is not the adjusted scene-work member.
  device.BeginRender();
  ExecuteVulkanDevelop(device, plan, input, document);
  ExecuteVulkanGeometryResample(device, plan);
  ExecuteVulkanCameraColor(device, plan, document);
  device.Workspace().PrepareResultValidity(plan, document, input);
  device.Workspace().EnsureSceneWorkImages(
      {plan.geometry.render_extent.width, plan.geometry.render_extent.height});
  try {
    (void)ExecuteVulkanLocalTone(device, scene, work, scene, grade_id, 60.0F, 0.0F, plan.geometry,
                                 1.0F, nullptr);
    ADD_FAILURE() << "a cached input as the working image did not fail";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string(error.what()).find("in-place scene work member"), std::string::npos)
        << error.what();
  }
  device.CancelRender();

  // A Grade with a mask whose output the render does not have.
  auto masked = IdentityDocument();
  SetShadows(masked, 60.0F);
  masked.PrimaryGrade()->SetMix(0.5F);
  AddMask(masked);
  VulkanRenderDevice masked_device;
  try {
    (void)Render(masked_device, Compile(masked, input), input, masked);
    ADD_FAILURE() << "a missing mask did not fail";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string(error.what()).find("mask output is missing"), std::string::npos)
        << error.what();
  }
  EXPECT_EQ(masked_device.Workspace().Images().PublishedRevision(
                LocalToneSourceId(masked.PrimaryGrade()->Id())),
            0U);
  EXPECT_EQ(masked_device.Workspace().Images().PublishedRevision(
                LocalToneResultId(masked.PrimaryGrade()->Id())),
            0U);
}

}  // namespace
}  // namespace altraw
