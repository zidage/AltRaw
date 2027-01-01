//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string_view>
#include <vector>

#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/operators/models/clarity_model.hpp"
#include "edit/operators/models/scalar_operator_model.hpp"
#include "edit/operators/models/sharpen_model.hpp"
#include "edit/runtime/scene_memory.hpp"
#include "edit/runtime/vulkan/vulkan_film_print_layout.h"
#include "edit/runtime/vulkan/vulkan_pass_encoder.hpp"
#include "edit/runtime/vulkan/vulkan_renderer.hpp"
#include "ui/edit_viewer/frame_sink.hpp"
#include "vulkan_film_print_test_support.hpp"

namespace altraw {
namespace {
using namespace vulkan_film_print_test;
using enum InputAction;

class DisplayMemory : public testing::Test {
 protected:
  void SetUp() override {
    if (!std::filesystem::exists(FilmPrintResourceDirectory() / "manifest.json"))
      GTEST_SKIP() << "Film stock bundle is missing";
  }
};

auto Requirements(const InputAllocation& a) -> InputRequirements { return {a.bytes, 1, 1}; }

auto Plan(const PipelineDocument& doc, Extent2D size = {192, 128}) -> ExecutionPlan {
  return GraphCompiler::Compile(doc, {DevelopInputKind::DirectRgb, size, size, size}, {});
}

template <class Model>
auto Post(PipelineDocument& doc, const OperatorTypeId& type) -> Model& {
  return dynamic_cast<Model&>(*doc.Drt()->FindAdjustmentByType(type));
}

void Enable(PipelineDocument& doc, int count) {
  if (count >= 1) Post<SharpenModel>(doc, type_ids::Sharpen()).SetAmount(60.f);
  if (count >= 2) Post<ClarityModel>(doc, type_ids::Clarity()).SetValue(40.f);
  if (count >= 3) Post<HalationModel>(doc, type_ids::Halation()).SetValue(40.f);
  if (count >= 4) Post<FilmGrainModel>(doc, type_ids::FilmGrain()).SetValue(1.f);
}

auto Count(const InputMemoryPlan& p, std::string_view owner) {
  return std::ranges::count(p.ranges, owner, &InputRange::owner);
}

auto RangeId(const InputMemoryPlan& p, std::string_view owner) -> std::size_t {
  auto it = std::ranges::find(p.ranges, owner, &InputRange::owner);
  if (it == p.ranges.end()) throw std::runtime_error("Missing " + std::string(owner));
  return it - p.ranges.begin();
}

auto Event(const InputMemoryPlan& p, InputAction action, std::string_view owner) {
  const auto id = RangeId(p, owner);
  auto       it = std::ranges::find_if(
      p.events, [&](const auto& e) { return e.action == action && e.range == id; });
  if (it == p.events.end()) throw std::runtime_error("Missing event for " + std::string(owner));
  return it;
}

TEST_F(DisplayMemory, OddAndEvenPostCountsEndOnDisplay) {
  for (auto method : {DrtMethod::Aldrt, DrtMethod::Aces20}) {
    for (int count = 0; count <= 4; ++count) {
      SCOPED_TRACE(count);
      auto doc = CreateDefaultPipelineDocument();
      doc.Drt()->Params().ApplyUpdate({.method = method});
      Enable(doc, count);
      const auto result = DescribeSceneMemory(Plan(doc), doc, {}, Requirements);
      ASSERT_TRUE(result.plan) << result.owner << result.reason;
      const auto& p       = *result.plan;
      const auto  display = RangeId(p, "Display");
      EXPECT_EQ(Count(p, "Display"), 1);
      EXPECT_EQ(Count(p, "Post work"), count ? 1 : 0);
      std::vector<std::size_t> targets;
      for (const auto& e : p.events) {
        if (e.action == Write && (e.range == display || e.member)) {
          EXPECT_EQ(e.member.has_value(), (count - targets.size()) % 2 != 0);
          targets.push_back(e.range.value());
        }
      }
      ASSERT_EQ(targets.size(), count + 1);
      EXPECT_EQ(targets.back(), display);
      for (std::size_t i = 1; i < targets.size(); ++i) EXPECT_NE(targets[i - 1], targets[i]);
      if (count % 2) EXPECT_LT(Event(p, Write, "Post work"), Event(p, Acquire, "Display"));
      const auto sharpen = std::ranges::find_if(
          p.events, [](const auto& e) { return e.plane && e.plane->owner == "Sharpen rows"; });
      ASSERT_EQ(sharpen != p.events.end(), count >= 1);
      if (count >= 2) {
        EXPECT_EQ(sharpen->range, RangeId(p, "Clarity"));
        EXPECT_EQ(sharpen->plane->offset, 0U);
        EXPECT_EQ(Count(p, "Sharpen rows"), 0);
      }
      for (const auto& e : p.events)
        if (e.plane) {
          EXPECT_LE(e.plane->offset + e.plane->bytes,
                    p.ranges.at(e.range.value()).allocation.bytes);
        }
      EXPECT_EQ(Count(p, "Clarity") > 0, count >= 2);
      EXPECT_EQ(Count(p, "Horizontal blur"), count >= 3);
      EXPECT_EQ(Count(p, "Post grain"), count >= 4);
    }
  }
}

TEST_F(DisplayMemory, FilmPlanesOverlapOnlyAtTheirActualExtents) {
  PipelineApplyRequest request;
  request.role = ExecutorRole::Batch;
  for (const Extent2D full : {Extent2D{640, 301}, Extent2D{4200, 301}}) {
    auto doc = FilmDocument("kodak_portra_400");
    doc.Drt()->Params().ApplyUpdate({.film_enlarger_flare = 0.1f});
    Enable(doc, 1);
    const auto plan  = Plan(doc, full);
    const auto image = ImagePlaneOf(plan, doc);
    ASSERT_EQ(image.inhibitor_half_size, full.width == 4200);
    const auto result = DescribeSceneMemory(plan, doc, request, Requirements);
    ASSERT_TRUE(result.plan) << result.owner << result.reason;
    const auto& p      = *result.plan;
    const auto  verify = [&](std::string_view owner, Extent2D extent) {
      const auto& plane = p.ranges.at(RangeId(p, owner)).allocation;
      EXPECT_EQ(plane.extent, extent) << owner;
      const auto bytes = std::uint64_t{extent.width} * extent.height * ALCEDO_VK_FP_TEXEL_BYTES;
      EXPECT_EQ(plane.bytes, (bytes + 255) / 256 * 256) << owner;
    };
    verify("Exposure", full);
    verify("Spread rows", full);
    const auto work = Event(p, Acquire, "Post work");
    EXPECT_EQ(work->stage, "FP6");
    EXPECT_LT(work, Event(p, Release, "Exposure"));
    EXPECT_LT(Event(p, Release, "Exposure"), Event(p, Acquire, "Display"));
    const auto release = Event(p, Release, "Spread rows");
    if (image.inhibitor_half_size) {
      const Extent2D half{image.inhibitor_extent.width, image.inhibitor_extent.height};
      verify("Reduced inhibitor", half);
      verify("Inhibitor rows", half);
      EXPECT_LT(release, Event(p, Acquire, "Reduced inhibitor"));
      EXPECT_LT(image.flare_extent.width, image.canvas_extent.width);
    } else {
      EXPECT_EQ(Count(p, "Reduced inhibitor"), 0);
      EXPECT_EQ(Count(p, "Inhibitor rows"), 0);
      EXPECT_GT(release, work);
    }
    const auto& flare = p.ranges.at(RangeId(p, "Film flare")).allocation;
    EXPECT_EQ(flare.bytes, 16ULL * image.flare_extent.width * image.flare_extent.height);
  }
}

TEST_F(DisplayMemory, FilmGrainAndHalationAreNotChargedTwice) {
  auto doc = FilmDocument();
  Enable(doc, 4);
  const auto before = SharedFilmPrintTables().Stats();
  const auto result = DescribeSceneMemory(Plan(doc), doc, {}, Requirements);
  ASSERT_TRUE(result.plan) << result.reason;
  const auto& p = *result.plan;
  EXPECT_EQ(Count(p, "Negative grain"), 1);
  EXPECT_EQ(Count(p, "Film halation"), 1);
  EXPECT_EQ(Count(p, "Horizontal blur"), 0);
  EXPECT_EQ(Count(p, "Post grain"), 0);
  EXPECT_EQ(Count(p, "Print LUT"), 1);
  EXPECT_EQ(Count(p, "Film tables"), 1);
  EXPECT_EQ(SharedFilmPrintTables().Stats().kept_bytes, before.kept_bytes);
  EXPECT_EQ(SharedFilmPrintTables().Stats().compose_builds, before.compose_builds);
}

TEST_F(DisplayMemory, DisjointStagePeaksUseTheLargerPeak) {
  auto doc = FilmDocument();
  Enable(doc, 2);
  PipelineApplyRequest request;
  request.role      = ExecutorRole::Batch;
  const auto result = DescribeSceneMemory(Plan(doc, {1200, 800}), doc, request, Requirements);
  ASSERT_TRUE(result.plan) << result.reason;
  const auto& p       = *result.plan;
  const auto  release = Event(p, Release, "Exposure");
  const auto  post    = Event(p, Acquire, "Sharpen rows");
  EXPECT_LT(release, post);
  const auto handoff = Event(p, Write, "Display");
  EXPECT_EQ(handoff->stage, "FP6");
  EXPECT_LT(handoff, release);
  EXPECT_GT(Event(p, Read, "Display"), release);
  EXPECT_EQ(Event(p, Read, "Display")->stage, "Clarity");
  EXPECT_EQ(Event(p, Write, "Post work")->stage, "Clarity");
  EXPECT_GT(Event(p, Read, "Post work"), Event(p, Write, "Post work"));
  std::uint64_t film = 0, detail = 0;
  for (const auto& e : p.events) {
    auto& peak = e.stage.starts_with("FP") ? film : detail;
    peak       = std::max(peak, e.held.device);
  }
  EXPECT_GT(film, 0U);
  EXPECT_GT(detail, 0U);
  EXPECT_EQ(p.events.at(p.device_peak).held.device, std::max(film, detail));
  EXPECT_LT(p.events.at(p.device_peak).held.device, film + detail);
  EXPECT_EQ(
      p.events.at(p.device_peak).held.device,
      std::ranges::max(p.events, {}, [](const auto& e) { return e.held.device; }).held.device);
}

TEST_F(DisplayMemory, MissingPrivatePlaneStopsBeforeReadback) {
  auto                 doc = FilmDocument();
  PipelineApplyRequest request;
  request.require_host_output = true;
  request.role                = ExecutorRole::Batch;
  bool       download         = false;
  const auto result = DescribeSceneMemory(Plan(doc), doc, request, [&](const InputAllocation& a) {
    if (a.storage == InputStorage::Download) download = true;
    if (a.storage == InputStorage::Buffer && a.extent.width == 192) return InputRequirements{};
    return Requirements(a);
  });
  EXPECT_FALSE(result.plan);
  EXPECT_EQ(result.stage, "FP1");
  EXPECT_EQ(result.owner, "Exposure");
  EXPECT_FALSE(download);
}

TEST_F(DisplayMemory, AutomaticScanReturnsHostPixelsBeforeTheFinalScanUpload) {
  for (bool automatic : {false, true}) {
    auto                 doc = ScanDocument("kodak_5207", automatic ? "neutral" : "off");
    PipelineApplyRequest request;
    request.require_host_output         = true;
    request.role                        = ExecutorRole::Batch;
    request.geometry.resolution.quality = RenderQuality::Export;
    const auto result = DescribeSceneMemory(Plan(doc), doc, request, Requirements);
    ASSERT_TRUE(result.plan) << result.reason;
    const auto& p = *result.plan;
    EXPECT_EQ(Count(p, "Prescan rows"), automatic);
    EXPECT_EQ(Count(p, "Prescan windows"), automatic);
    EXPECT_EQ(Count(p, "Scan parameters"), 1);
    EXPECT_EQ(Count(p, "Download staging"), 2);
    if (automatic) {
      EXPECT_LT(Event(p, Release, "Prescan pixels"), Event(p, Acquire, "Scan parameters"));
      EXPECT_EQ(p.ranges.at(RangeId(p, "Prescan rows")).allocation.extent.height, 128U);
    }
  }
}

TEST_F(DisplayMemory, NegativeGradeIncludesReducedSoftAmountsAndTheFinalSceneRead) {
  auto                 doc = FilmDocument(NegativeGradeStock(), "cine_look");
  PipelineApplyRequest request;
  request.role     = ExecutorRole::Batch;
  const auto plan  = Plan(doc, {4200, 301});
  const auto image = ImagePlaneOf(plan, doc);
  ASSERT_TRUE(image.inhibitor_half_size);
  const auto result = DescribeSceneMemory(plan, doc, request, Requirements);
  ASSERT_TRUE(result.plan) << result.reason;
  const auto& p = *result.plan;
  for (auto name : {"Reduced amounts", "Soft rows", "Soft amounts"}) {
    const auto& a = p.ranges.at(RangeId(p, name)).allocation;
    EXPECT_EQ(a.extent.width, image.inhibitor_extent.width);
    EXPECT_EQ(a.extent.height, image.inhibitor_extent.height);
  }
  const auto first = std::ranges::find_if(
      p.events, [](const auto& e) { return e.stage == "FP1" && e.action == Read; });
  ASSERT_NE(first, p.events.end());
  EXPECT_TRUE(std::ranges::any_of(p.events, [&](const auto& e) {
    return e.stage == "FP6" && e.action == Read && e.range == first->range;
  }));
}

TEST(DisplayReadback, ARegionCopiesOnlyTheRequestedPixelsAfterTheLastPostWrite) {
  auto doc = CreateDefaultPipelineDocument();
  Enable(doc, 1);
  PipelineApplyRequest request;
  request.require_host_output                      = true;
  request.geometry.view.visible_rect_in_edit_space = NormalizedRect{0.25F, 0.0F, 0.5F, 1.0F};
  request.geometry.view.viewport_extent            = Extent2D{320, 480};
  const Extent2D full{640, 480};
  const auto     plan = GraphCompiler::Compile(doc, {DevelopInputKind::DirectRgb, full, full, full},
                                               request.geometry);
  const auto     result = DescribeSceneMemory(plan, doc, request, Requirements);
  ASSERT_TRUE(result.plan) << result.reason;
  const auto& p = *result.plan;
  ASSERT_GT(p.render.width, p.output.width);
  EXPECT_FALSE(p.banded_download_bound);
  EXPECT_LT(Event(p, Write, "Display"), Event(p, Write, "Output region"));
  EXPECT_LT(Event(p, LastUse, "Display"), Event(p, LastUse, "Output region"));
  EXPECT_LT(Event(p, LastUse, "Output region"), Event(p, Write, "Output pixels"));
  EXPECT_EQ(p.ranges.at(RangeId(p, "Output pixels")).capacity,
            16ULL * p.output.width * p.output.height);
  EXPECT_EQ(Count(p, "Download staging"), 1);

  struct Viewport final : IFrameSink {
    void EnsureSize(int, int) override {}
    auto MapResourceForWrite(FrameMemoryDomain) -> FrameWriteMapping override { return {}; }
    void UnmapResource() override {}
    void NotifyFrameReady(const FrameCompletionSubmission&) override {}
    int  GetWidth() const override { return width; }
    int  width = 320;
    int  GetHeight() const override { return 480; }
  } viewport;
  request.sink = &viewport;
  for (bool download : {false, true}) {
    SCOPED_TRACE(download);
    request.require_host_output = download;
    const auto presented        = DescribeSceneMemory(plan, doc, request, Requirements);
    ASSERT_TRUE(presented.plan) << presented.reason;
    const auto& frame = *presented.plan;
    EXPECT_EQ(Count(frame, "Display frame"), 0);
    EXPECT_EQ(Count(frame, "Output region"), 1);
    EXPECT_EQ(frame.ranges.at(RangeId(frame, "Output region")).capacity, 320ULL * 480 * 16);
    EXPECT_LT(Event(frame, Write, "Output region"), Event(frame, LastUse, "Output region"));
    EXPECT_EQ(Count(frame, "Output pixels"), download ? 1 : 0);
    EXPECT_EQ(Count(frame, "Download staging"), download ? 1 : 0);
  }
  viewport.width              = 160;
  request.require_host_output = false;
  const auto resized          = DescribeSceneMemory(plan, doc, request, Requirements);
  ASSERT_TRUE(resized.plan) << resized.reason;
  EXPECT_EQ(Count(*resized.plan, "Display frame"), 1);
  EXPECT_EQ(resized.plan->ranges.at(RangeId(*resized.plan, "Display frame")).capacity,
            320ULL * 480 * 8);
}

TEST(DisplayReadback, LargeExportBoundsRetainedBandsAndRejectsMissingStaging) {
  auto                 doc  = CreateDefaultPipelineDocument();
  const auto           plan = Plan(doc, {8256, 5504});
  PipelineApplyRequest request;
  request.require_host_output         = true;
  request.role                        = ExecutorRole::Batch;
  request.geometry.resolution.quality = RenderQuality::Export;
  const auto result                   = DescribeSceneMemory(plan, doc, request, Requirements);
  ASSERT_TRUE(result.plan) << result.reason;
  const auto& p = *result.plan;
  EXPECT_TRUE(p.banded_download_bound);
  EXPECT_GT(Count(p, "Retained download bands"), 0);
  EXPECT_EQ(p.ranges.at(RangeId(p, "Output pixels")).capacity, 727056384ULL);
  EXPECT_EQ(p.events.at(p.host_peak).stage, "Download");
  for (const auto& r : p.ranges)
    if (r.allocation.storage == InputStorage::Download) EXPECT_LE(r.allocation.bytes, 50ULL << 20);
  const auto invalid = DescribeSceneMemory(plan, doc, request, [](const auto& a) {
    return a.storage == InputStorage::Download ? InputRequirements{} : Requirements(a);
  });
  EXPECT_FALSE(invalid.plan);
  EXPECT_EQ(invalid.stage, "Download");
  EXPECT_EQ(invalid.owner, "Download staging");
}

TEST_F(VulkanFilmPrintTest, ColdOutputAllocationsMatchTheDisplayTrace) {
  for (int pass = 0; pass < 4; ++pass) {
    SCOPED_TRACE(pass);
    auto doc = pass == 3 ? ScanDocument("kodak_5207", "neutral") : FilmDocument();
    if (pass < 2)
      doc.Drt()->Params().ApplyUpdate({.method = pass ? DrtMethod::Aces20 : DrtMethod::Aldrt});
    if (pass != 0) Enable(doc, pass == 2 ? 1 : 4);
    if (pass == 1) doc.Drt()->Params().ApplyDiffusionStrength(0.5f);
    gpu_dag_test::EnsureTestCameraProfile(doc);
    constexpr unsigned   w = 256, h = 192;
    const auto           input = RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(w, h),
                                                               gpu_dag_test::FullSensor(w, h));
    PipelineApplyRequest request;
    request.require_host_output         = true;
    request.role                        = ExecutorRole::Batch;
    request.geometry.resolution.quality = RenderQuality::Export;
    const auto         plan = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
    VulkanRenderDevice device;
    auto&              backend = device.Workspace().Device();
    backend.SetKeepFreedMemory(true);
    device.CommandContext().SetExportSplit(true);
    const auto result = DescribeInputMemory(doc, input, request, VulkanInputRequirements, nullptr,
                                            {}, 0, false, DefaultLutResourceResolver().get());
    ASSERT_TRUE(result.plan) << result.owner << result.reason;
    EXPECT_EQ(backend.BufferCreateCount() + backend.TextureCreateCount() + backend.SubmitCount() +
                  backend.DeviceToHostCopyCount(),
              0U);
    const auto& p = *result.plan;
    const auto  output =
        device.Execute(plan, input, doc, false, TransientAllocationPolicy::ExactRelease);
    const auto pixels = DownloadImage(device, output);
    ExpectFiniteImage("Output", pixels, w, h);
    ExpectInRange("Output", pixels, -0.1f, 1.1f);
    std::uint64_t buffers = 0, images = 0, staging = 0, tables = 0;
    for (const auto& range : p.ranges) {
      const auto& a = range.allocation;
      if (a.storage == InputStorage::Buffer)
        ++buffers;
      else if (a.storage == InputStorage::Upload || a.storage == InputStorage::Download)
        staging += range.count;
      else if (a.storage != InputStorage::Host)
        ++images;
      if (a.cache_priority) tables += a.bytes;
    }
    const auto peak = p.events.at(p.device_peak).held.device;
    std::printf(
        "Display %d: %llu/%llu bytes, %llu/%llu buffers, %llu/%llu images, %llu/%llu staging, "
        "%llu/%llu tables\n",
        pass, peak, backend.PeakLiveBytes(), buffers, backend.BufferCreateCount(), images,
        backend.TextureCreateCount(), staging, device.CommandContext().StagingBufferCreateCount(),
        tables, backend.LutUploadBytes());
    EXPECT_EQ(Count(p, "Scatter"), pass == 1);
    EXPECT_EQ(buffers, backend.BufferCreateCount());
    EXPECT_EQ(images, backend.TextureCreateCount());
    EXPECT_EQ(peak, backend.PeakLiveBytes());
    EXPECT_EQ(tables, backend.LutUploadBytes());
    EXPECT_GE(staging, device.CommandContext().StagingBufferCreateCount());
    EXPECT_EQ(backend.DeviceToHostCopyCount(), pass == 3 ? 2 : 1);
  }
}
}  // namespace
}  // namespace altraw
