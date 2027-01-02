//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/vulkan/vulkan_develop_pass.hpp"
#include "edit/runtime/vulkan/vulkan_repair_pass.hpp"
#include "edit/runtime/vulkan/vulkan_repair_reads.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace altraw {
namespace {
using RepairSearch         = vulkan_workspace_test::VulkanWorkspaceFixture;
constexpr unsigned   kSize = 129;
constexpr Vector2    kCenter{64.5f, 64.5f};
constexpr std::array kDisc{kCenter};

/// Generate linear RGB around the proposed repair. Keep the source and Lens path real.
auto                 PhotoInput(auto pixel) -> PreparedRawInput {
  HostImagePlane plane{
                      .extent = {kSize, kSize}, .stride_bytes = kSize * 16, .format = HostPixelFormat::F32Rgba};
  auto data = std::make_shared<float[]>(kSize * kSize * 4);
  for (int y = 0; y < int(kSize); ++y) {
    for (int x = 0; x < int(kSize); ++x) {
      auto  rgb = pixel(x - 64, y - 64);
      auto* out = data.get() + (y * kSize + x) * 4;
      out[0]    = rgb;
      out[1]    = rgb * 0.75f;
      out[2]    = rgb * 0.5f;
      out[3]    = 1;
    }
  }
  plane.bytes =
      std::shared_ptr<const std::byte>(data, reinterpret_cast<const std::byte*>(data.get()));
  return RawInputLoader::FromDirectRgb(plane, gpu_dag_test::FullSensor(kSize, kSize));
}

struct SearchPhoto {
  PipelineDocument   document = CreateDefaultPipelineDocument();
  PreparedRawInput   input;
  VulkanRenderDevice device;
  explicit SearchPhoto(PreparedRawInput pixels) : input(std::move(pixels)) {
    gpu_dag_test::EnsureTestCameraProfile(document);
    device.BeginRender();
    const auto plan = GraphCompiler::Compile(document, input.CompileSource(), {});
    ExecuteVulkanDevelop(device, plan, input, document);
  }
  ~SearchPhoto() { device.CancelRender(); }
  auto Find(std::span<const Vector2> path = kDisc, float radius = 3, std::size_t position = 0)
      -> RepairSourceMatch {
    auto match = FindRepairSource(device, input, document, position, path, radius);
    EXPECT_GT(match.candidates, 0u);
    EXPECT_LE(match.candidates, 629u + 16 * 100);
    EXPECT_TRUE(std::isfinite(match.source.x) && std::isfinite(match.source.y));
    EXPECT_GE(match.source.x, 0);
    EXPECT_GE(match.source.y, 0);
    EXPECT_LT(match.source.x, input.full_reference_extent.width);
    EXPECT_LT(match.source.y, input.full_reference_extent.height);
    return match;
  }
};

TEST_F(RepairSearch, TiesUseStableCoordinates) {
  SearchPhoto sky(PhotoInput([](int, int) { return 0.5f; }));
  for (float radius : {3.f, 8.f, 16.f}) {
    const auto first = sky.Find(kDisc, radius);
    // The nearest axial source has room for both discs and the intact boundary.
    EXPECT_EQ(first.source.x, kCenter.x);
    EXPECT_EQ(first.source.y, kCenter.y - 2 * radius - 2);
    std::vector<double> times;
    for (int i = 0; i < 30; ++i) {
      const auto begin = std::chrono::steady_clock::now();
      const auto next  = sky.Find(kDisc, radius);
      times.push_back(
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin)
              .count());
      EXPECT_EQ(next.source, first.source);
      EXPECT_EQ(next.candidates, first.candidates);
    }
    std::ranges::sort(times);
    std::printf("radius %.0f candidates %u median %.3f ms p95 %.3f ms\n", radius, first.candidates,
                (times[14] + times[15]) / 2, times[28]);
  }
  EXPECT_EQ(sky.device.PassStats().repair_searches, 93u);
  EXPECT_EQ(sky.device.PassStats().repair_solves, 0u);
}

TEST_F(RepairSearch, DefectInteriorDoesNotSelectAnotherDefect) {
  // A cheek with low-contrast pore texture and two blemishes. The second blemish
  // occupies the source that wins on blank sky.
  Vector2 selected{};
  for (float defect : {0.f, 3.f}) {
    SearchPhoto portrait(PhotoInput([&](int x, int y) {
      if (x * x + y * y <= 4) return defect;
      if (x * x + (y + 8) * (y + 8) <= 4) return 0.f;
      return 0.52f + 0.004f * std::sin(1.3f * x + 1.9f * y);
    }));
    const auto  match = portrait.Find();
    const float dx = match.source.x - kCenter.x, dy = match.source.y - kCenter.y;
    EXPECT_GT(std::hypot(dx, dy + 8), 6);
    EXPECT_GT(std::hypot(dx, dy), 6);
    if (defect == 0)
      selected = match.source;
    else
      EXPECT_EQ(match.source, selected);
  }
}

TEST_F(RepairSearch, DarkSpotAtBrightHorizonKeepsEdgeAndRefinesToOnePixel) {
  SearchPhoto horizon(PhotoInput([](int x, int y) {
    if (x * x + y * y < 5) return 0.f;
    return y < -1 ? 1.6f : 0.2f;
  }));
  const auto  match = horizon.Find(kDisc, 4.5f);
  EXPECT_EQ(match.source.y, kCenter.y);
  EXPECT_EQ(match.source.x, kCenter.x - 10);
}

TEST_F(RepairSearch, OnlyEarlierWritesSupplyTextureOutsideTheCrop) {
  SearchPhoto sky(PhotoInput([](int x, int y) { return x == 32 && y == 0 ? 1.f : 0.5f; }));
  sky.document.Geometry().SetCropRect({0.45f, 0.48f, 0.1f, 0.1f});
  const auto            first = sky.Find().source;
  const RepairOperation mark{"mark", {first}, 1, {96.5f, 64.5f}, RepairMode::Clone, true};
  sky.document.SetRepairs(std::array{&mark});
  EXPECT_EQ(sky.Find().source, first);
  const auto next = sky.Find(kDisc, 3, 1).source;
  EXPECT_NE(next, first);
  EXPECT_EQ(sky.device.PassStats().repair_clones, 1u);
  EXPECT_EQ(sky.Find(kDisc, 3, 1).source, next);
  EXPECT_EQ(sky.device.PassStats().repair_hits, 1u);
}

TEST_F(RepairSearch, StrokeAvoidsEveryDabAndKeepsSupportOnOddDecodedGrid) {
  auto input                  = PhotoInput([](int, int) { return 0.4f; });
  input.full_reference_extent = {257, 255};
  SearchPhoto      photo(std::move(input));
  const std::array path{Vector2{1.25f, 127.5f}, Vector2{1.25f, 110.5f}, Vector2{1.25f, 144.5f}};
  const auto       match = photo.Find(path, 6);
  const RepairOperation op{"path",       {path.begin(), path.end()}, 6,
                           match.source, RepairMode::Heal,           true};
  photo.document.SetRepairs(std::array{&op});
  const auto plan = GraphCompiler::Compile(photo.document, photo.input.CompileSource(), {});
  ASSERT_EQ(plan.repair_reads.size(), 1u);
  const auto& read = plan.repair_reads.front();
  EXPECT_GT(read.source_fraction.x + read.source_fraction.y, 0);
  for (auto a : path)
    for (auto b : path)
      EXPECT_GT(std::hypot(a.x - b.x + match.source.x - path[0].x,
                           a.y - b.y + match.source.y - path[0].y),
                12);
  const auto       patches = ReadVulkanRepairPatches(photo.device, plan, read);
  const std::array jobs{VulkanRepairInput{op, read, patches}};
  const auto       result = SolveVulkanRepairs(photo.device, plan.geometry, jobs);
  ASSERT_EQ(result.size(), 1u);
  EXPECT_LE(std::ranges::max(result.front().residual), result.front().tolerance);
}

TEST_F(RepairSearch, PortraitUsesStableTextureOnTheFullSensorGrid) {
  const auto path = std::filesystem::path(TEST_IMG_PATH) / "raw/signature_edits/se245.arw";
  if (!std::filesystem::exists(path)) GTEST_SKIP() << "SE245 garden portrait is not installed";
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  ASSERT_TRUE(file);
  const auto length = file.tellg();
  ASSERT_GT(length, 0);
  std::vector<std::byte> encoded(static_cast<std::size_t>(length));
  ASSERT_TRUE(file.seekg(0).read(reinterpret_cast<char*>(encoded.data()), length));
  SearchPhoto portrait(RawInputLoader::LoadEncoded(encoded, DecodeRes::FULL));
  const auto  size = portrait.input.full_reference_extent;
  ASSERT_EQ(size, (Extent2D{3992, 5992}));
  // Reference pixels already include sensor orientation. Use the cheek box from Skin Retouch.
  const std::array cheek{Vector2{size.width * 386.f / 600, size.height * 341.f / 900}};
  const auto       first  = portrait.Find(cheek, 12);
  const auto       start  = std::chrono::steady_clock::now();
  const auto       second = portrait.Find(cheek, 12);
  const auto       elapsed =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
  EXPECT_EQ(first.source, second.source);
  EXPECT_EQ(first.candidates, second.candidates);
  const auto delta = std::hypot(first.source.x - cheek[0].x, first.source.y - cheek[0].y);
  EXPECT_GT(delta, 24);
  EXPECT_LE(delta, 96 * std::sqrt(2.f));
  const RepairOperation spot{"cheek", {cheek.front()}, 12, first.source, RepairMode::Heal, true};
  portrait.document.SetRepairs(std::array{&spot});
  const auto  plan = GraphCompiler::Compile(portrait.document, portrait.input.CompileSource(), {});
  const auto& read = plan.repair_reads.at(0);
  const auto  patches = ReadVulkanRepairPatches(portrait.device, plan, read);
  const std::array jobs{VulkanRepairInput{spot, read, patches}};
  const auto       result = SolveVulkanRepairs(portrait.device, plan.geometry, jobs);
  ASSERT_EQ(result.size(), 1u);
  const auto residual = std::ranges::max(result.front().residual);
  EXPECT_LE(residual, result.front().tolerance);
  std::printf(
      "Portrait %ux%u target %.2f,%.2f source %.2f,%.2f candidates %u %.3f ms residual %.8g\n",
      size.width, size.height, cheek[0].x, cheek[0].y, first.source.x, first.source.y,
      first.candidates, elapsed.count(), residual);
}

TEST_F(RepairSearch, InvalidRegionAndNonfiniteCandidatesReportFailure) {
  SearchPhoto sky(PhotoInput([](int, int) { return 0.5f; }));
  EXPECT_THROW(sky.Find({}, 3), std::invalid_argument);
  EXPECT_THROW(sky.Find(kDisc, -1), std::invalid_argument);
  EXPECT_THROW(sky.Find(std::array{Vector2{200, 200}}), std::runtime_error);
  EXPECT_THROW(sky.Find(kDisc, 60), std::runtime_error);
  EXPECT_TRUE(sky.document.Repairs().empty());
  SearchPhoto bad(PhotoInput([](int, int) { return std::numeric_limits<float>::quiet_NaN(); }));
  EXPECT_THROW(bad.Find(), std::runtime_error);
}

TEST_F(RepairSearch, RefusedStorageSubmitsNoSearch) {
  SearchPhoto sky(PhotoInput([](int, int) { return 0.5f; }));
  auto&       backend     = sky.device.Workspace().Device();
  const auto  submissions = backend.SubmitCount();
  backend.SetMemoryLimitBytes(1024);
  EXPECT_THROW(sky.Find(), std::runtime_error);
  EXPECT_EQ(backend.SubmitCount(), submissions);
  EXPECT_EQ(sky.device.PassStats().repair_searches, 0u);
}
}  // namespace
}  // namespace altraw
