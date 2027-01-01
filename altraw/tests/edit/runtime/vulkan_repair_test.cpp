//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <numbers>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "edit/geometry/types.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/repair_operation.hpp"
#include "edit/runtime/develop_compile_source.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/texture_format.hpp"
#include "edit/runtime/vulkan/vulkan_render_device.hpp"
#include "edit/runtime/vulkan/vulkan_repair_pass.hpp"
#include "edit/runtime/vulkan/vulkan_repair_reads.hpp"
#include "vulkan_pass_test_support.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace altraw {
namespace {

using VulkanRepair = vulkan_workspace_test::VulkanWorkspaceFixture;
using Pixel        = std::array<float, 4>;

/// Use the frame planner and both actual post-Lens copies, including the extra fractional taps.
auto Plan(std::span<const RepairOperation> operations, Extent2D size, Extent2D reference = {})
    -> ExecutionPlan {
  auto                                doc = CreateDefaultPipelineDocument();
  std::vector<const RepairOperation*> order;
  for (const auto& op : operations) order.push_back(&op);
  doc.SetRepairs(order);
  return GraphCompiler::Compile(
      doc, {DevelopInputKind::DirectRgb, size, size, reference.Empty() ? size : reference}, {});
}

auto Upload(VulkanRenderDevice& device, const ExecutionPlan& plan, auto pixel)
    -> std::vector<Pixel> {
  const auto         size = plan.geometry.decoded_extent;
  std::vector<Pixel> pixels;
  pixels.reserve(size.width * size.height);
  for (unsigned y = 0; y < size.height; ++y)
    for (unsigned x = 0; x < size.width; ++x) pixels.push_back(pixel(x, y));
  auto& workspace = device.Workspace();
  auto& sensor    = workspace.AcquireImageForWrite(plan.sensor_linear_output,
                                                   {size.width, size.height, TextureFormat::Rgba32f});
  workspace.Device().UploadTexture2D(sensor.Texture(), std::as_bytes(std::span{pixels}),
                                     device.CommandContext());
  return pixels;
}

auto Download(VulkanRenderDevice& device, const VulkanRepairResult& result, RectI region)
    -> std::vector<Pixel> {
  const auto& texture = result.image.Texture();
  EXPECT_EQ(texture.Width(), static_cast<unsigned>(region.width));
  EXPECT_EQ(texture.Height(), static_cast<unsigned>(region.height));
  EXPECT_EQ(texture.Format(), TextureFormat::Rgba32f);
  std::vector<Pixel> pixels(texture.Width() * texture.Height());
  auto               bytes = std::as_writable_bytes(std::span{pixels});
  device.Workspace().Device().DownloadTexture2D(texture, bytes, device.CommandContext());
  std::vector<float> channels;
  for (const auto& pixel : pixels) channels.insert(channels.end(), pixel.begin(), pixel.end());
  vulkan_pass_test::ExpectFiniteImage("repair", channels, texture.Width(), texture.Height());
  vulkan_pass_test::ExpectInRange("repair", channels, -8, 8);
  return pixels;
}

auto SolveOne(VulkanRenderDevice& device, const ExecutionPlan& plan, const RepairOperation& op,
              const VulkanRepairPatches& patches, unsigned limit = kRepairSweepLimit)
    -> VulkanRepairResult {
  const VulkanRepairInput input{op, plan.repair_reads.at(0), patches};
  auto                    results = SolveVulkanRepairs(device, plan.geometry, {&input, 1}, limit);
  return std::move(results.at(0));
}

/// Nonconstant harmonic field in green and blue. Red sets the scale of the boundary.
/// The center defect is larger than any boundary difference and must not set the tolerance.
auto Field(unsigned x, unsigned y) -> Pixel {
  if (x >= 320) return {-1.5f, -0.25f, 2.0f, 0.1f};
  if (x == 150 && y == 150) return {7, -6, 4, 0.5f};
  return {0.5f, -0.25f + (float(x) - 150) / 256, 2.25f + (float(y) - 150) / 512, 0.5f};
}

TEST_F(VulkanRepair, DiscAndStrokeResidualsMeetBoundaryScaledLimit) {
  VulkanRenderDevice device;
  device.BeginRender();
  for (auto radius : {2, 12, 32, 128, 18, 1}) {
    std::vector<Vector2> path{{150.5f, 150.5f}};
    if (radius == 18 || radius == 1) {
      for (int i = 1; i <= 96; ++i)
        path.push_back({150.5f + i, 150.5f + std::abs(i - 48) * 0.5f - 24});
    }
    const RepairOperation op{"measure",        std::move(path),  float(radius),
                             {470.5f, 150.5f}, RepairMode::Heal, true};
    const auto            plan = Plan({&op, 1}, {640, 300});
    const auto&           read = plan.repair_reads.at(0);
    Upload(device, plan, Field);
    const auto patches = ReadVulkanRepairPatches(device, plan, read);
    device.Workspace().Device().SynchronizeRecordedWork(device.CommandContext());
    using Clock       = std::chrono::steady_clock;
    const auto start  = Clock::now();
    auto       result = SolveOne(device, plan, op, patches);
    const auto first  = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    std::array<double, 5> times{};
    for (auto& elapsed : times) {
      result.image.Release();
      const auto begin = Clock::now();
      result           = SolveOne(device, plan, op, patches);
      elapsed          = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    }
    std::ranges::sort(times);
    const auto& r = result.residual;
    std::printf(
        "radius=%d points=%zu sweeps=%u residual=%.8g,%.8g,%.8g tolerance=%.8g first_ms=%.3f "
        "median_ms=%.3f\n",
        radius, op.Target().size(), result.sweeps, r[0], r[1], r[2], result.tolerance, first,
        times[2]);
    EXPECT_EQ(result.tolerance, 2e-5f);
    EXPECT_GT(result.sweeps, 0U);
    EXPECT_LE(result.sweeps, kRepairSweepLimit);
    for (float value : r) {
      EXPECT_GE(value, 0);
      EXPECT_LE(value, result.tolerance);
    }
    const auto box    = read.target;
    const auto pixels = Download(device, result, box);
    const auto center = (150 - box.y) * box.width + 150 - box.x;
    EXPECT_NEAR(pixels.at(center)[0], 0.5f, 0.005f);
    EXPECT_NEAR(pixels.at(center)[1], -0.25f, 0.005f);
    EXPECT_NEAR(pixels.at(center)[2], 2.25f, 0.005f);
    // Independently check the discrete equation on the fully covered inner disc.
    if (op.Target().size() == 1) {
      for (int y = 1; y < box.height - 1; ++y)
        for (int x = 1; x < box.width - 1; ++x) {
          if (std::hypot(x + box.x - 150, y + box.y - 150) > radius - 2) continue;
          const int i = y * box.width + x;
          for (int c = 0; c < 3; ++c) {
            const float laplace =
                4 * pixels[i][c] - (pixels[i - 1][c] + pixels[i + 1][c] + pixels[i - box.width][c] +
                                    pixels[i + box.width][c]);
            ASSERT_LE(std::abs(laplace), result.tolerance + 2e-6f);
          }
        }
    }
  }
  device.EndRender();
  device.WaitIdle();
}

/// Repeat a textured source on the left with an RGB offset, then damage only the interior.
auto Texture(unsigned x, unsigned y) -> Pixel {
  const auto u = x % 64;
  Pixel      p{float(u % 5) / 8 - 2, 3 + float((u + y) % 7) / 8, float(y % 3) / 4,
          x < 64 ? y / 64.f : 1.0f};
  if (x >= 64) return p;
  if (std::hypot(float(u) - 24, float(y) - 24) < 5) return {6, -4, 5, p[3]};
  return {p[0] + 0.5f, p[1] - 0.25f, p[2] + 0.125f, p[3]};
}

TEST_F(VulkanRepair, ConstantOffsetKeepsSourceGradients) {
  const RepairOperation op{"texture", {{24.5f, 24.5f}}, 8, {88.5f, 24.5f}, RepairMode::Heal, true};
  const auto            plan = Plan({&op, 1}, {128, 64});
  const auto&           read = plan.repair_reads.at(0);
  VulkanRenderDevice    device;
  device.BeginRender();
  Upload(device, plan, Texture);
  const auto patches = ReadVulkanRepairPatches(device, plan, read);
  const auto result  = SolveOne(device, plan, op, patches);
  EXPECT_EQ(result.tolerance, 1e-5f);
  const auto pixels = Download(device, result, read.target);
  for (int y = 19; y <= 29; ++y)
    for (int x = 19; x <= 29; ++x) {
      const auto& p = pixels.at((y - read.target.y) * read.target.width + x - read.target.x);
      const auto  s = Texture(x + 64, y);
      EXPECT_NEAR(p[0] - s[0], 0.5f, 5e-5f);
      EXPECT_NEAR(p[1] - s[1], -0.25f, 5e-5f);
      EXPECT_NEAR(p[2] - s[2], 0.125f, 5e-5f);
    }
  device.EndRender();
  device.WaitIdle();
}

TEST_F(VulkanRepair, ExteriorAndAlphaStayUnchanged) {
  const RepairOperation op{"exterior", {{24.5f, 24.5f}}, 8, {88.5f, 24.5f}, RepairMode::Heal, true};
  const auto            plan = Plan({&op, 1}, {128, 64});
  const auto&           read = plan.repair_reads.at(0);
  VulkanRenderDevice    device;
  device.BeginRender();
  const auto before  = Upload(device, plan, Texture);
  const auto patches = ReadVulkanRepairPatches(device, plan, read);
  const auto result  = SolveOne(device, plan, op, patches);
  EXPECT_NE(result.image.Handle(), patches.target.Handle());
  EXPECT_NE(result.image.Handle(), patches.source.Handle());
  const auto box    = read.target;
  const auto pixels = Download(device, result, box);
  for (int y = box.y; y < box.Y1(); ++y)
    for (int x = box.x; x < box.X1(); ++x) {
      const auto& pixel    = pixels.at((y - box.y) * box.width + x - box.x);
      const auto& original = before.at(y * 128 + x);
      ASSERT_EQ(pixel[3], original[3]);
      if (std::hypot(x - 24, y - 24) > 9) ASSERT_EQ(pixel, original);
      if (x == 24 && y == 24) EXPECT_LT(pixel[0], 0);
    }
  device.EndRender();
  device.WaitIdle();
  const auto sensor = vulkan_pass_test::DownloadImage(device, plan.sensor_linear_output);
  ASSERT_EQ(sensor.size(), before.size() * 4);
  for (std::size_t i = 0; i < before.size(); ++i)
    for (int c = 0; c < 4; ++c) ASSERT_EQ(sensor[4 * i + c], before[i][c]);
}

TEST_F(VulkanRepair, CloneUsesTheChosenSource) {
  // The decoded pixel spans two reference pixels on each axis.
  const RepairOperation op{"fraction", {{41, 41}}, 8, {169.5f, 42.5f}, RepairMode::Clone, true};
  const auto            plan = Plan({&op, 1}, {128, 64}, {256, 128});
  const auto&           read = plan.repair_reads.at(0);
  ASSERT_EQ(read.source_fraction, (Vector2{0.25f, 0.75f}));
  VulkanRenderDevice device;
  device.BeginRender();
  Upload(device, plan, [](unsigned x, unsigned y) -> Pixel {
    if (x < 64) return {0, 0, 0, 0.125f};
    return {float(x - 64) / 8, -float(y) / 8, 2, 1};
  });
  const auto patches = ReadVulkanRepairPatches(device, plan, read);
  const auto reads   = device.Workspace().Device().DeviceToHostCopyCount();
  const auto result  = SolveOne(device, plan, op, patches);
  EXPECT_EQ(device.Workspace().Device().DeviceToHostCopyCount(), reads + 1);
  EXPECT_EQ(result.sweeps, 0U);
  EXPECT_EQ(result.tolerance, 0);
  const auto box    = read.target;
  const auto pixels = Download(device, result, box);
  const auto at     = [&](int x) { return pixels.at((20 - box.y) * box.width + x - box.x); };
  EXPECT_EQ(at(20), (Pixel{20.25f / 8, -20.75f / 8, 2, 0.125f}));
  EXPECT_EQ(at(23)[2], 2);
  EXPECT_NEAR(at(24)[2], 1, 0.05f);
  EXPECT_EQ(at(25), (Pixel{0, 0, 0, 0.125f}));
  device.EndRender();
  device.WaitIdle();
}

TEST_F(VulkanRepair, RetracingKeepsTheUnionAndTheGap) {
  const Vector2         a{20.5f, 20.5f}, b{21.25f, 20.5f}, c{36.5f, 20.5f};
  const RepairOperation op{"union", {a, b, c}, 4, {84.5f, 20.5f}, RepairMode::Clone, true};
  const RepairOperation repeat{"repeat",       {a, b, c, b, a},   4,
                               {84.5f, 20.5f}, RepairMode::Clone, true};
  const auto            plan = Plan({&op, 1}, {128, 64});
  const auto&           read = plan.repair_reads.at(0);
  VulkanRenderDevice    device;
  device.BeginRender();
  Upload(device, plan,
         [](unsigned x, unsigned) -> Pixel { return {x >= 64 ? 1.f : 0.f, 0, 0, 1}; });
  const auto patches = ReadVulkanRepairPatches(device, plan, read);
  const auto first   = Download(device, SolveOne(device, plan, op, patches), read.target);
  const auto second  = Download(device, SolveOne(device, plan, repeat, patches), read.target);
  EXPECT_EQ(first, second);
  const auto at = [&](int x) {
    return first.at((20 - read.target.y) * read.target.width + x - read.target.x)[0];
  };
  EXPECT_NEAR(at(16), 0.5f, 0.03f);
  EXPECT_EQ(at(24), 1);
  EXPECT_NEAR(at(25), 0.25f, 0.03f);
  EXPECT_EQ(at(28), 0);
  EXPECT_EQ(at(36), 1);
  device.EndRender();
  device.WaitIdle();
}

TEST_F(VulkanRepair, ImageCornersCountOnlyPhysicalNeighbors) {
  VulkanRenderDevice device;
  device.BeginRender();
  for (int x : {0, 63})
    for (int y : {0, 63}) {
      const RepairOperation op{"corner",       {{x + 0.5f, y + 0.5f}}, 6,
                               {32.5f, 32.5f}, RepairMode::Heal,       true};
      const auto            plan = Plan({&op, 1}, {64, 64});
      const auto&           read = plan.repair_reads.at(0);
      Upload(device, plan, [&](int u, int v) -> Pixel {
        if (u == x && v == y) return {-7, 3, 1, 0.25f};
        return {std::hypot(u - 32, v - 32) < 15 ? -1.f : 2.f, 0, 0, 1};
      });
      const auto  patches = ReadVulkanRepairPatches(device, plan, read);
      const auto  result  = SolveOne(device, plan, op, patches);
      const auto  box     = read.target;
      const auto  pixels  = Download(device, result, box);
      const auto& corner  = pixels.at((y - box.y) * box.width + x - box.x);
      EXPECT_NEAR(corner[0], 2, 0.0005f);
      EXPECT_EQ(corner[3], 0.25f);
      EXPECT_EQ(result.tolerance, 3e-5f);
    }
  device.EndRender();
  device.WaitIdle();
}

TEST_F(VulkanRepair, IndependentGridsFinishInDifferentGroupsWithCloneInTheBatch) {
  const std::array operations{
      RepairOperation{"small", {{42.5f, 50.5f}}, 2, {362.5f, 50.5f}, RepairMode::Heal, true},
      RepairOperation{"copy", {{88.5f, 50.5f}}, 4, {408.5f, 50.5f}, RepairMode::Clone, true},
      RepairOperation{"wide", {{150.5f, 150.5f}}, 32, {470.5f, 150.5f}, RepairMode::Heal, true}};
  const auto         plan = Plan(operations, {640, 300});
  VulkanRenderDevice device;
  device.BeginRender();
  Upload(device, plan, Field);
  std::vector<VulkanRepairPatches> patches;
  std::vector<VulkanRepairInput>   batch;
  for (const auto& read : plan.repair_reads)
    patches.push_back(ReadVulkanRepairPatches(device, plan, read));
  ASSERT_EQ(patches.size(), operations.size());
  for (std::size_t i = 0; i < patches.size(); ++i)
    batch.push_back({operations[i], plan.repair_reads[i], patches[i]});
  const auto results = SolveVulkanRepairs(device, plan.geometry, batch);
  ASSERT_EQ(results.size(), 3U);
  EXPECT_GT(results[0].sweeps, 0U);
  EXPECT_EQ(results[1].sweeps, 0U);
  EXPECT_GT(results[2].sweeps, results[0].sweeps);
  for (std::size_t i = 0; i < results.size(); ++i) {
    const auto pixels = Download(device, results[i], batch[i].read.target);
    EXPECT_NEAR(pixels.at(pixels.size() / 2)[0], i == 1 ? -1.5f : 0.5f, 0.001f);
  }
  device.EndRender();
  device.WaitIdle();
}

/// A failed solve must return the specific error, release all output leases and keep both reads.
void ExpectFailure(VulkanRenderDevice& device, const ExecutionPlan& plan,
                   std::span<const VulkanRepairInput> inputs, const std::string& message,
                   unsigned limit = kRepairSweepLimit) {
  const auto leased = device.Workspace().Textures().LeasedBytes();
  try {
    (void)SolveVulkanRepairs(device, plan.geometry, inputs, limit);
    FAIL() << "Expected " << message;
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string(error.what()).find(message), std::string::npos) << error.what();
  }
  EXPECT_EQ(device.Workspace().Textures().LeasedBytes(), leased);
  EXPECT_NE(device.Workspace().Images().Find(plan.sensor_linear_output), nullptr);
  device.CancelRender();
}

TEST_F(VulkanRepair, UnconvergedSolveReportsFailure) {
  const RepairOperation op{"wide",           {{150.5f, 150.5f}}, 32,
                           {470.5f, 150.5f}, RepairMode::Heal,   true};
  const auto            plan = Plan({&op, 1}, {640, 300});
  VulkanRenderDevice    device;
  device.BeginRender();
  Upload(device, plan, Field);
  const auto&      read    = plan.repair_reads.at(0);
  const auto       patches = ReadVulkanRepairPatches(device, plan, read);
  const std::array batch{VulkanRepairInput{op, read, patches}};
  ExpectFailure(device, plan, batch, "wide: did not converge after 1 sweep", 1);
}

TEST_F(VulkanRepair, FullImageWithoutExteriorFailsBeforeIteration) {
  const RepairOperation op{"entire", {{4, 4}}, 16, {4, 4}, RepairMode::Heal, true};
  const auto            plan = Plan({&op, 1}, {8, 8});
  VulkanRenderDevice    device;
  device.BeginRender();
  Upload(device, plan, Texture);
  const auto&      read    = plan.repair_reads.at(0);
  const auto       patches = ReadVulkanRepairPatches(device, plan, read);
  const std::array batch{VulkanRepairInput{op, read, patches}};
  ExpectFailure(device, plan, batch, "entire: missing exterior boundary");
}

TEST_F(VulkanRepair, HealUsesTheLastSupportedPixelAtFractionalSourceEdges) {
  VulkanRenderDevice device;
  device.BeginRender();
  for (const auto source : {Vector2{0.75f, 0.75f}, Vector2{63.25f, 63.25f}}) {
    const RepairOperation op{"edge", {{32.5f, 32.5f}}, 6, source, RepairMode::Heal, true};
    const auto            plan = Plan({&op, 1}, {64, 64});
    const auto&           read = plan.repair_reads.at(0);
    ASSERT_TRUE(read.target.Contains(32, 32));
    EXPECT_EQ(read.source.width, read.target.width + 1);
    EXPECT_EQ(read.source.height, read.target.height + 1);
    const auto  before  = Upload(device, plan, [](unsigned x, unsigned y) {
      return Pixel{x == 32 && y == 32 ? 4.f : 0.5f, 0.25f, 0.75f, 0.8f};
    });
    const auto  patches = ReadVulkanRepairPatches(device, plan, read);
    const auto  result  = SolveOne(device, plan, op, patches);
    const auto  pixels  = Download(device, result, read.target);
    const auto& center  = pixels.at((32 - read.target.y) * read.target.width + 32 - read.target.x);
    EXPECT_NEAR(center[0], before[32 * 64 + 31][0], 1e-5f);
    EXPECT_EQ(center[3], before[32 * 64 + 32][3]);
    EXPECT_GT(result.sweeps, 0U);
  }
  device.EndRender();
  device.WaitIdle();
}

TEST_F(VulkanRepair, MissingApronInsideImageIsNotAnImageEdge) {
  const RepairOperation op{"short", {{24.5f, 24.5f}}, 8, {88.5f, 24.5f}, RepairMode::Heal, true};
  auto                  plan = Plan({&op, 1}, {128, 64});
  VulkanRenderDevice    device;
  device.BeginRender();
  Upload(device, plan, Texture);
  auto& read = plan.repair_reads.at(0);
  --read.target.width;
  --read.source.width;
  const auto       patches = ReadVulkanRepairPatches(device, plan, read);
  const std::array batch{VulkanRepairInput{op, read, patches}};
  ExpectFailure(device, plan, batch, "short: missing target boundary");
}

TEST_F(VulkanRepair, NonfiniteCompositeDiscardsEveryOutput) {
  const std::array operations{
      RepairOperation{"valid", {{8.5f, 8.5f}}, 3, {72.5f, 8.5f}, RepairMode::Clone, true},
      RepairOperation{"invalid", {{24.5f, 24.5f}}, 8, {88.5f, 24.5f}, RepairMode::Heal, true}};
  const auto         plan = Plan(operations, {128, 64});
  VulkanRenderDevice device;
  device.BeginRender();
  Upload(device, plan, [](unsigned x, unsigned y) {
    auto pixel = Texture(x, y);
    if (x == 88 && y == 24) pixel[2] = std::numeric_limits<float>::quiet_NaN();
    return pixel;
  });
  const auto&      a      = plan.repair_reads.at(0);
  const auto&      b      = plan.repair_reads.at(1);
  const auto       first  = ReadVulkanRepairPatches(device, plan, a);
  const auto       second = ReadVulkanRepairPatches(device, plan, b);
  const std::array batch{VulkanRepairInput{operations[0], a, first},
                         VulkanRepairInput{operations[1], b, second}};
  ExpectFailure(device, plan, batch, "invalid: nonfinite repair value");
}

TEST_F(VulkanRepair, SubpixelDiscKeepsPartialWeight) {
  const RepairOperation op{"tiny",         {{24.5f, 24.5f}},  0.03125f,
                           {88.5f, 24.5f}, RepairMode::Clone, true};
  const auto            plan = Plan({&op, 1}, {128, 64});
  const auto&           read = plan.repair_reads.at(0);
  VulkanRenderDevice    device;
  device.BeginRender();
  Upload(device, plan,
         [](unsigned x, unsigned) -> Pixel { return {x >= 64 ? 1.f : 0.f, 0, 0, 1}; });
  const auto patches = ReadVulkanRepairPatches(device, plan, read);
  const auto pixels  = Download(device, SolveOne(device, plan, op, patches), read.target);
  ASSERT_EQ(pixels.size(), 9U);
  EXPECT_NEAR(pixels[4][0], std::numbers::pi_v<float> * op.Radius() * op.Radius(), 0.0002f);
  EXPECT_EQ(pixels[3][0], 0);
  device.EndRender();
  device.WaitIdle();
}

TEST_F(VulkanRepair, MissingFractionalTapRejectsBeforeDispatch) {
  const RepairOperation op{"tap", {{24.5f, 24.5f}}, 8, {88.75f, 24.5f}, RepairMode::Clone, true};
  auto                  plan = Plan({&op, 1}, {128, 64});
  auto&                 read = plan.repair_reads.at(0);
  --read.source.width;
  VulkanRenderDevice device;
  device.BeginRender();
  Upload(device, plan, Texture);
  const auto       patches = ReadVulkanRepairPatches(device, plan, read);
  const auto       count   = device.Workspace().Device().BufferCreateCount();
  const std::array batch{VulkanRepairInput{op, read, patches}};
  ExpectFailure(device, plan, batch, "tap: invalid patch or missing source tap");
  EXPECT_EQ(device.Workspace().Device().BufferCreateCount(), count);
}

TEST_F(VulkanRepair, NonfiniteBoundaryStopsBeforeSweeps) {
  const RepairOperation op{"edge", {{24.5f, 24.5f}}, 8, {88.5f, 24.5f}, RepairMode::Heal, true};
  const auto            plan = Plan({&op, 1}, {128, 64});
  const auto&           read = plan.repair_reads.at(0);
  VulkanRenderDevice    device;
  device.BeginRender();
  Upload(device, plan, [](unsigned x, unsigned y) {
    auto pixel = Texture(x, y);
    if (x == 33 && y == 24) pixel[1] = std::numeric_limits<float>::infinity();
    return pixel;
  });
  const auto       patches = ReadVulkanRepairPatches(device, plan, read);
  const auto       reads   = device.Workspace().Device().DeviceToHostCopyCount();
  const std::array batch{VulkanRepairInput{op, read, patches}};
  ExpectFailure(device, plan, batch, "edge: nonfinite repair value");
  EXPECT_EQ(device.Workspace().Device().DeviceToHostCopyCount(), reads + 1);
}

}  // namespace
}  // namespace altraw
