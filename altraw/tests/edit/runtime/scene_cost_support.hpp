//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/vulkan/vulkan_pass_encoder.hpp"
#include "multi_grade_runtime_test_support.hpp"
#include "vulkan/vulkan_api_counters.hpp"
#include "vulkan_pass_test_support.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace altraw::scene_cost {

using Clock = std::chrono::steady_clock;
inline constexpr std::array kSources{Extent2D{6000, 4000}, Extent2D{8256, 5504}};

/// Use every source pixel, including for the 1:1 inspection request.
inline auto                 Input(Extent2D size) -> PreparedRawInput {
  return RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(size.width, size.height),
                                                       gpu_dag_test::FullSensor(size.width, size.height));
}

inline auto Exposure(PipelineDocument& doc, const NodeId& id) -> ExposureModel& {
  return multi_grade_test::GradeAdjustment<ExposureModel>(doc, id, type_ids::Exposure());
}

inline auto Milliseconds(Clock::time_point start) -> double {
  return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

/// Report the median and nearest-rank p95 of the 30 changes after warm-up.
inline void Report(const char* label, std::vector<double>& samples) {
  std::ranges::sort(samples);
  ASSERT_EQ(samples.size(), 30U);
  std::cout << ' ' << label << '=' << (samples[14] + samples[15]) / 2 << '/' << samples[28];
}

/// Use the same source, drag and request on both revisions. Time through the fence.
/// Read back the final image separately, after all device and allocation measurements.
template <class Compile, class Render>
void Measure(const std::string& name, Extent2D size, PipelineDocument& doc, bool full,
             Compile compile, Render render,
             void (*inspect)(VulkanRenderDevice&, const ExecutionPlan&, const PipelineDocument&,
                             std::uint64_t, std::size_t, bool) = nullptr) {
  SCOPED_TRACE(name);
  VulkanRenderDevice device;
  auto&              workspace = device.Workspace();
  auto&              backend   = workspace.Device();
  auto&              command   = device.CommandContext();
  auto&              slider    = Exposure(doc, NodeId{"grade.primary"});
  RenderRequest      request;
  if (!full) request.view.visible_rect_in_edit_space = {0.25f, 0.25f, 0.5f, 0.5f};
  const auto          start      = Clock::now();
  auto                plan       = compile();
  const double        compile_ms = Milliseconds(start);
  std::vector<double> times, bindings, gpu;
  std::uint64_t       dispatches = 0, hits = 0, allocated = 0;
  std::uint64_t       warm_allocations = 0, warm_buffers = 0, warm_images = 0;
  std::size_t         peak            = 0;
  std::size_t         cold_slots      = 0;
  std::size_t         peak_slots      = 0;
  bool                spare_pressure  = false;
  double              cold            = 0;
  std::uint64_t       cold_dispatches = 0;
  std::cout << "scene " << name << " input=" << size.width << 'x' << size.height << " full=" << full
            << std::endl;
  for (int frame = 0; frame < 36; ++frame) {
    slider.SetValue(0.1f + 0.01f * frame);
    device.ResetPassStats();
    command.SetPreviewTimingRequest(frame + 1);
    if (inspect && frame && !backend.CanKeepSceneSpare(plan.scene_bytes)) spare_pressure = true;
    const auto before = vulkan::ReadVulkanApiCounters();
    const auto begin  = Clock::now();
    GraphCompiler::BindFrameGeometry(plan, doc, request);
    const auto bind_ms = Milliseconds(begin);
    const auto result  = render(device, plan);
    device.WaitIdle();
    const auto elapsed = Milliseconds(begin);
    const auto delta   = vulkan::VulkanApiCounterDelta(before, vulkan::ReadVulkanApiCounters());
    allocated += delta.memory_bytes;
    peak = std::max(peak, backend.PeakLiveBytes());
    const auto members = workspace.SceneWork().MemberCount();
    peak_slots         = std::max(peak_slots, members);
    EXPECT_EQ(workspace.SceneWork().CurrentBytes(), members * plan.scene_bytes);
    ASSERT_EQ(result, plan.display_output);
    ASSERT_EQ(device.PassStats().drt_execute, 1U);
    ASSERT_EQ(device.PassStats().primary_grade_execute, plan.grade_nodes.size());
    ASSERT_GT(delta.dispatches, 0U);
    if (frame == 0) {
      cold            = elapsed;
      cold_dispatches = delta.dispatches;
      cold_slots      = workspace.SceneWork().MemberCount();
    } else if (frame >= 6) {
      warm_allocations += delta.memory_allocations;
      warm_buffers += delta.buffer_creations;
      warm_images += delta.image_creations;
      if (inspect) {
        ASSERT_GT(command.PreviewTimings().pipeline_batches, 0U);
        ASSERT_GT(command.PreviewTimings().pipeline_ms, 0.0);
      }
      times.push_back(elapsed);
      bindings.push_back(bind_ms);
      gpu.push_back(command.PreviewTimings().pipeline_ms);
      if (frame == 6) {
        dispatches = delta.dispatches;
        hits       = device.PassStats().result_content_hits;
      }
      EXPECT_EQ(delta.dispatches, dispatches);
      EXPECT_EQ(device.PassStats().result_content_hits, hits);
      EXPECT_GT(hits, 0U);
    }
  }
  const auto extent    = plan.geometry.render_extent;
  const auto resources = workspace.CaptureResourceSnapshot();
  const auto requested = full ? size : Extent2D{size.width / 2, size.height / 2};
  EXPECT_EQ(plan.output_geometry.render_extent, requested);
  ASSERT_GE(extent.width, requested.width);
  ASSERT_GE(extent.height, requested.height);
  EXPECT_EQ(resources.scene_work_peak_used_bytes,
            peak_slots * extent.width * extent.height * 16ULL);
  std::cout << "cost " << name << " width=" << size.width << " actual=" << extent.width << 'x'
            << extent.height << " compile=" << compile_ms << " cold=" << cold;
  Report("frame", times);
  Report("bind", bindings);
  Report("gpu", gpu);
  std::cout << " dispatch=" << cold_dispatches << '/' << dispatches
            << " slots=" << resources.scene_work_member_count
            << " work=" << resources.scene_work_peak_used_bytes << " peak=" << peak
            << " allocated=" << allocated
            << " scratch=" << workspace.TransientBuffers().peak_capacity_bytes()
            << " warm_allocations=" << warm_allocations << '/' << warm_buffers << '/' << warm_images
            << " leases=" << resources.texture_leased_bytes << " hits=" << hits << std::endl;
  if (inspect) inspect(device, plan, doc, dispatches, cold_slots, spare_pressure);
  const auto pixels = vulkan_pass_test::DownloadImage(device, plan.display_output);
  vulkan_pass_test::ExpectFiniteImage(name, pixels, extent.width, extent.height);
  vulkan_pass_test::ExpectInRange(name, pixels, -0.1f, 1.1f);
  ASSERT_EQ(pixels.size(), static_cast<std::size_t>(extent.width) * extent.height * 4);
  EXPECT_GT(std::abs(pixels.front() - pixels[pixels.size() - 4]), 0.001f);
}

}  // namespace altraw::scene_cost
