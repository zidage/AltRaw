//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "edit/runtime/content_key.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/runtime_invalidation.hpp"
#include "edit/runtime/texture_pool.hpp"
#include "ui/edit_viewer/frame_sink.hpp"

namespace altraw {

/// Render-thread owner of the small R8 outputs until the photo presentation succeeds.
template <class Backend>
class GradeThumbnailBatch {
 public:
  template <class Device>
  void Record(Device& device, const ExecutionPlan& plan, const GradeThumbnails& current) {
    if (std::ranges::none_of(plan.grade_nodes,
                             [](const auto& grade) { return grade.mask_stack.has_value(); })) {
      if (!current.empty()) images_ = std::make_shared<GradeThumbnails>();
      return;
    }
    // Execute already propagated upstream edits and resolved the LUTs for this workspace.
    const auto&       validity = device.Workspace().ResultInvalidation();
    const ImageExtent extent{plan.geometry.render_extent.width, plan.geometry.render_extent.height};
    images_         = std::make_shared<GradeThumbnails>();
    for (const auto& grade : plan.grade_nodes) {
      if (!grade.mask_stack) continue;
      const auto key =
          ContentHash{}
              .MixU64(validity.MakeImageRepresentation(grade.mask_output, extent, TextureFormat::R8)
                          .identity)
              .MixU64(validity.RequiredRevision(grade.mask_output))
              .Key()
              .hash;
      const auto found = std::ranges::find_if(current, [&](const GradeThumbnail& item) {
        return item.grade_id == grade.node_id && item.key == key;
      });
      if (found != current.end()) {
        images_->push_back(*found);
      } else {
        pending_.push_back({images_->size(), ReduceGradeThumbnail(device, grade.mask_output,
                                                                  plan.geometry.edit_extent)});
        images_->push_back({grade.node_id, key, {}});
      }
    }
    if (pending_.empty() && images_->size() == current.size()) images_.reset();
  }

  template <class Device>
  auto Download(Device& device) -> std::shared_ptr<const GradeThumbnails> {
    if (!images_) return {};
    for (const auto& item : pending_) {
      auto pixels =
          std::make_shared<std::vector<std::uint8_t>>(GradeThumbnail::size * GradeThumbnail::size);
      device.Workspace().Device().DownloadTexture2D(item.image.Texture(),
                                                    std::as_writable_bytes(std::span(*pixels)),
                                                    device.CommandContext());
      images_->at(item.index).pixels = std::move(pixels);
    }
    return std::move(images_);
  }

 private:
  struct Pending {
    std::size_t            index;
    ResourceLease<Backend> image;
  };
  std::vector<Pending>             pending_;
  std::shared_ptr<GradeThumbnails> images_;
};

}  // namespace altraw
