//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

#include "edit/geometry/resolved_render_geometry.hpp"
#include "ui/edit_viewer/frame_sink.hpp"

#ifdef HAVE_VULKAN
#include "vulkan/vulkan_present_target.hpp"
#include "vulkan/vulkan_shared_frame_image.hpp"
#endif

namespace altraw::automation {

/// Presentation target of the headless host. It replaces the QML viewport so that the editor
/// session can present frames and reach Interactive without a window.
///
/// Vulkan writes into an RGBA16F frame image of the pipeline device
/// (`CreateVulkanPipelineFrameImage`, #1292). Render workers call the sink; the GUI thread reads
/// the size and the frame count. A mutex guards the buffers.
class HeadlessFrameSink final : public IFrameSink {
 public:
  HeadlessFrameSink() = default;
  ~HeadlessFrameSink() override;

  HeadlessFrameSink(const HeadlessFrameSink&)                    = delete;
  auto operator=(const HeadlessFrameSink&) -> HeadlessFrameSink& = delete;

  void EnsureSize(int width, int height) override;
  /// `HostVisible` gets the host buffer.
  /// `VulkanDevice` gets the Vulkan frame image (`FrameWriteTargetType::VulkanImage`). An empty
  /// mapping means that the sink cannot serve the domain; the renderer then fails with its own
  /// error.
  auto MapResourceForWrite(FrameMemoryDomain preferred_domain = FrameMemoryDomain::HostVisible)
      -> FrameWriteMapping override;
  void               UnmapResource() override {}
  void               NotifyFrameReady(const FrameCompletionSubmission& submission) override;

  [[nodiscard]] auto GetWidth() const -> int override;
  [[nodiscard]] auto GetHeight() const -> int override;

  /// Retain the last presented mapping for source validation after the render worker returns.
  [[nodiscard]] auto presented_geometry() const -> ResolvedRenderGeometry;

  /// Number of frames that the renderer completed into this sink.
  [[nodiscard]] auto ready_frame_count() const -> std::uint64_t {
    return ready_frame_count_.load(std::memory_order_acquire);
  }

 private:
  void               ReleaseVulkanImage();

  mutable std::mutex mutex_;
  int                width_  = 0;
  int                height_ = 0;
  std::vector<float> host_pixels_;
  ResolvedRenderGeometry presented_geometry_{};
#ifdef HAVE_VULKAN
  /// The frame image and the target that a `VulkanDevice` mapping points to. The present copy
  /// waits for its submission, so the image is free when the size changes.
  vulkan::VulkanSharedFrameImage vulkan_image_;
  vulkan::VulkanPresentTarget    vulkan_target_;
#endif
  std::atomic<std::uint64_t> ready_frame_count_ = 0;
};

}  // namespace altraw::automation
