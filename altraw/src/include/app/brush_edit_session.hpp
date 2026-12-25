//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "app/editor_session_types.hpp"
#include "edit/geometry/types.hpp"
#include "edit/graph/graph_ids.hpp"
#include "edit/mask/brush_state.hpp"
#include "edit/mask/mask_id.hpp"
#include "edit/mask/mask_model.hpp"
#include "edit/runtime/brush_preview.hpp"
#include "edit/runtime/mask_asset_reader.hpp"

namespace altraw {

/// Both operations bind the project at tool activation. Writes run on the storage worker.
struct BrushProject {
  std::shared_ptr<const MaskAssetReader> reader;
  std::function<std::optional<std::string>(std::string_view, Extent2D, const BrushStroke&,
                                           std::span<const BrushTile>, std::uint32_t)>
      put;
};

/// Open targets one image and grade until Close. Positions are full reference pixels.
/// Finish includes the release point. Cancel discards only unfinished input.
struct BrushInput {
  /// BeginSelected opens the armed or selected Brush on the owner if needed.
  enum class Kind {
    Open,
    BeginSelected,
    Begin,
    Append,
    Resume,
    Finish,
    Cancel,
    Retry,
    DiscardFailed,
    Flush,
    Close
  };
  Kind                  kind;
  EditorSessionIdentity image;
  NodeId                grade;
  std::optional<MaskId> mask;
  Extent2D              reference{};
  Vector2               point{};
  BrushStrokeMode       mode     = BrushStrokeMode::Paint;
  float                 radius   = 1;
  float                 strength = 1;
  float                 hardness = 1;
  float                 initial_feather = 0;
};

/// One editor-owner tool. The render worker owns the mutable Vulkan draft. The storage worker
/// writes only the next release. The owner publishes it before scheduling its successor.
class BrushEditSession {
 public:
  using Publish =
      std::function<MaskId(const std::optional<MaskId>&, const BrushMaskSource&, std::uint64_t)>;
  /// The completion callback posts a nonblocking Poll to the editor owner.
  BrushEditSession(BrushProject project, Extent2D reference, std::optional<MaskId> mask,
                   BrushMaskSource source, Publish publish, std::function<void()> notify);
  ~BrushEditSession();
  /// Accept ordered points on the owner. Failures keep the released input for explicit retry.
  void Apply(const BrushInput& input, std::uint64_t operation);
  /// Read the unpublished spans for the interactive renderer.
  auto Preview() const -> std::shared_ptr<const BrushPreviewDabs>;
  auto PreviewFrame(std::shared_ptr<const PipelineGraphSnapshot> photo, NodeId grade) const
      -> std::shared_ptr<const BrushPreview>;
  /// True when a storage or journal failure requires Retry or DiscardFailed.
  auto Failed() const -> bool;
  /// Publish completed releases, or wait for all released work at a document boundary.
  void Poll(bool wait);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
}  // namespace altraw
