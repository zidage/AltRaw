//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/vulkan/vulkan_repair_reads.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/geometry/render_request.hpp"
#include "edit/geometry/types.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/repair_operation.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/texture_format.hpp"
#include "edit/runtime/vulkan/vulkan_backend.hpp"
#include "edit/runtime/vulkan/vulkan_develop_pass.hpp"
#include "edit/runtime/vulkan/vulkan_render_device.hpp"
#include "vulkan_pass_test_support.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace altraw {
namespace {

using VulkanRepairReads         = vulkan_workspace_test::VulkanWorkspaceFixture;

constexpr std::uint32_t kWidth  = 96;
constexpr std::uint32_t kHeight = 64;

auto                    RepairPhoto() -> PipelineDocument {
  auto doc = CreateDefaultPipelineDocument();
  gpu_dag_test::EnsureTestCameraProfile(doc);
  const RepairOperation spot{"spot", {{14.5f, 12.5f}}, 3, {78.75f, 51.25f}, RepairMode::Heal, true};
  doc.SetRepairs(std::array{&spot});
  doc.Geometry().SetCropRect({0, 0, 0.4f, 0.4f});
  return doc;
}

/// Check every channel against the same render's post-Lens texture, including the apron.
void ExpectRegion(VulkanRenderDevice& device, const VulkanBackend::Texture2D& patch, RectI region,
                  std::span<const float> sensor) {
  ASSERT_EQ(sensor.size(), kWidth * kHeight * 4U);
  ASSERT_EQ(patch.Width(), static_cast<std::uint32_t>(region.width));
  ASSERT_EQ(patch.Height(), static_cast<std::uint32_t>(region.height));
  ASSERT_EQ(patch.Format(), TextureFormat::Rgba32f);
  std::vector<float> pixels(patch.Width() * patch.Height() * 4U);
  device.Workspace().Device().DownloadTexture2D(patch, std::as_writable_bytes(std::span{pixels}),
                                                device.CommandContext());
  vulkan_pass_test::ExpectFiniteImage("patch", pixels, patch.Width(), patch.Height());
  vulkan_pass_test::ExpectInRange("patch", pixels, -4.0f, 4.0f);
  for (int y = 0; y < region.height; ++y) {
    for (int x = 0; x < region.width; ++x) {
      const auto offset = ((y + region.y) * kWidth + x + region.x) * 4U;
      for (unsigned c = 0; c < 4; ++c) {
        ASSERT_EQ(pixels[(y * patch.Width() + x) * 4U + c], sensor[offset + c])
            << "texel " << x << ", " << y << " channel " << c;
      }
    }
  }
}

TEST_F(VulkanRepairReads, PostLensPatchesKeepEveryChannelAcrossCropAndScale) {
  const auto doc   = RepairPhoto();
  const auto input = RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(kWidth, kHeight),
                                                   gpu_dag_test::FullSensor(kWidth, kHeight));
  RenderRequest request;
  request.resolution.render_scale = 0.63f;
  const auto plan                 = GraphCompiler::Compile(doc, input.CompileSource(), request);
  const auto reads                = plan.RequiredRepairReads(plan.frame_reads);
  ASSERT_EQ(reads.size(), 1U);
  const auto& read = reads.front();
  EXPECT_EQ(read.target, (RectI{10, 8, 9, 9}));
  EXPECT_EQ(read.source, (RectI{74, 46, 10, 10}));
  EXPECT_EQ(read.source_fraction, (Vector2{0.25f, 0.75f}));
  EXPECT_FALSE(plan.geometry.required_decoded_region.Contains(78, 51));

  VulkanRenderDevice device;
  auto&              workspace = device.Workspace();
  auto&              backend   = workspace.Device();
  device.BeginRender();
  ExecuteVulkanDevelop(device, plan, input, doc);
  const auto submits = backend.SubmitCount();
  const auto leased  = workspace.Textures().LeasedBytes();
  {
    const auto patches = ReadVulkanRepairPatches(device, plan, read);
    EXPECT_EQ(backend.SubmitCount(), submits);
    EXPECT_EQ(workspace.Textures().LeasedBytes(), leased + (81U + 100U) * 16U);
    EXPECT_EQ(workspace.Images().Find(plan.geometry_output), nullptr);
    EXPECT_EQ(workspace.Images().Find(plan.develop_output), nullptr);
    device.EndRender();
    device.WaitIdle();
    const auto sensor = vulkan_pass_test::DownloadImage(device, plan.sensor_linear_output);
    ASSERT_EQ(sensor.size(), kWidth * kHeight * 4U);
    EXPECT_LT(sensor[0], sensor[(kWidth - 1) * 4]);
    ExpectRegion(device, patches.target.Texture(), read.target, sensor);
    ExpectRegion(device, patches.source.Texture(), read.source, sensor);
  }
  EXPECT_EQ(workspace.Textures().LeasedBytes(), leased);
}

auto GridPlan() -> ExecutionPlan {
  constexpr Extent2D size{kWidth, kHeight};
  return GraphCompiler::Compile(RepairPhoto(), {DevelopInputKind::DirectRgb, size, size, size}, {});
}

TEST_F(VulkanRepairReads, FractionalSourceKeepsNegativeAndHdrTexelsAndLeavesSensorIntact) {
  const auto         plan = GridPlan();
  const auto&        read = plan.repair_reads.at(0);
  VulkanRenderDevice device;
  device.BeginRender();
  auto&      workspace = device.Workspace();
  auto&      sensor    = workspace.AcquireImageForWrite(plan.sensor_linear_output,
                                                        {kWidth, kHeight, TextureFormat::Rgba32f});
  const auto ramp      = vulkan_workspace_test::RampRgba32f(kWidth, kHeight, 0.00026f);
  workspace.Device().UploadTexture2D(sensor.Texture(), std::as_bytes(std::span{ramp}),
                                     device.CommandContext());
  const auto patches = ReadVulkanRepairPatches(device, plan, read);
  device.EndRender();
  device.WaitIdle();
  const auto result = vulkan_pass_test::DownloadImage(device, plan.sensor_linear_output);
  ASSERT_EQ(result, ramp);
  EXPECT_LT(result[(read.target.y * kWidth + read.target.x) * 4], 0);
  EXPECT_GT(result[(read.source.y * kWidth + read.source.x) * 4], 1);
  ExpectRegion(device, patches.target.Texture(), read.target, result);
  ExpectRegion(device, patches.source.Texture(), read.source, result);
}

TEST_F(VulkanRepairReads, InvalidInputRejectsBothReadsBeforeAllocation) {
  const auto         plan = GridPlan();
  const auto&        read = plan.repair_reads.at(0);
  VulkanRenderDevice device;
  auto&              workspace = device.Workspace();
  auto&              pool      = workspace.Textures();
  EXPECT_THROW((void)ReadVulkanRepairPatches(device, plan, read), std::runtime_error);
  device.BeginRender();
  const auto before = pool.AllocationCount();
  EXPECT_THROW((void)ReadVulkanRepairPatches(device, plan, read), std::runtime_error);
  EXPECT_EQ(pool.AllocationCount(), before);
  (void)workspace.AcquireImageForWrite(plan.sensor_linear_output,
                                       {kWidth, kHeight, TextureFormat::Rgba32f});
  const auto       count = pool.AllocationCount();
  const auto       bytes = pool.LeasedBytes();
  const RepairRead invalid{0, read.target, {5, 2, std::numeric_limits<int>::max(), 2}, {}};
  EXPECT_THROW((void)ReadVulkanRepairPatches(device, plan, invalid), std::runtime_error);
  EXPECT_EQ(pool.AllocationCount(), count);
  EXPECT_EQ(pool.LeasedBytes(), bytes);
  device.CancelRender();
}

TEST_F(VulkanRepairReads, FailedSecondAllocationReleasesFirstPatch) {
  const auto         plan = GridPlan();
  VulkanRenderDevice device;
  device.BeginRender();
  auto& workspace = device.Workspace();
  (void)workspace.AcquireImageForWrite(plan.sensor_linear_output,
                                       {kWidth, kHeight, TextureFormat::Rgba32f});
  const auto count = workspace.Textures().AllocationCount();
  const auto bytes = workspace.Textures().LeasedBytes();
  workspace.Device().FailTextureAllocationAfter(1);
  try {
    (void)ReadVulkanRepairPatches(device, plan, plan.repair_reads.at(0));
    FAIL() << "Expected a failed source allocation";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string(error.what()).find("injected failure"), std::string::npos);
  }
  EXPECT_EQ(workspace.Textures().AllocationCount(), count + 1);
  EXPECT_EQ(workspace.Textures().LeasedBytes(), bytes);
  EXPECT_NE(workspace.Images().Find(plan.sensor_linear_output), nullptr);
  device.CancelRender();
}

}  // namespace
}  // namespace altraw
