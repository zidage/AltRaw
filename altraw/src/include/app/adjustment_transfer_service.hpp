//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "app/adjustment_transfer_package_builder.hpp"
#include "app/adjustment_transfer_types.hpp"
#include "app/document_transfer_planner.hpp"
#include "app/pipeline_service.hpp"
#include "app/project_service.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/pipeline_graph_snapshot.hpp"
#include "edit/history/commit_graph.hpp"
#include "edit/history/edit_commit_attribution.hpp"
#include "edit/runtime/lens/lens_calib_runtime.hpp"
#include "json.hpp"

namespace altraw {

/**
 * @brief Façade for Copy/Paste of transferable Color Grade, Mask, and DRT/Post data.
 *
 * Capture and JSON live in @ref CaptureDocumentTransfer. Adjustments create a new Version.
 * Explicit spot selection adds one repair batch, on the current Version for spots alone.
 */
class AdjustmentTransferService final {
 public:
  AdjustmentTransferService() = delete;

  /// Comparison data for one series. Release decoded pixels before inspecting the next file.
  struct SpotMapping {
    Extent2D                          extent;
    RectI                             active;
    int                               flip;
    std::uint64_t                     warp;
    std::string                       make, model;
    std::vector<std::uint8_t>         serial, orientation;
    std::optional<LensCalibGpuParams> lens;
    bool                              raster;

    /// Return the first incompatible property, or an empty string for a shared reference grid.
    [[nodiscard]] auto                Difference(const SpotMapping& other) const -> std::string;
  };

  /// Read full reference geometry off the UI thread. Throws on unreadable or invalid input.
  [[nodiscard]] static auto InspectSpots(const PipelineDocument& document, const image_path_t& path)
      -> SpotMapping;

  using Published = std::function<void(const PipelineGraphSnapshot&, const CommitGraph&)>;

  /// Recheck a target, append one edit to the chosen Version and publish through PersistHistory.
  /// Worker thread only. Throws before publication on incompatible mapping, search or write errors.
  static auto SyncSpots(PipelineMgmtService& service, sl_element_id_t target,
                        const image_path_t& path, const SpotMapping& source,
                        std::span<const DocumentTransferPlanner::Spot> spots,
                        const Published&                               published   = {},
                        const AdjustmentTransferPackage*               adjustments = nullptr)
      -> std::shared_ptr<const PipelineGraphSnapshot>;

  /// Create the repair-only parent for a root-relative Paste. Keep source data out of this edit.
  static auto               PasteParent(CommitGraph& graph, const PipelineDocument& root,
                                        const PipelineDocument* live = nullptr) -> head_commit_hash_t;

  /**
   * @brief Capture the transferable values on a serial path. Use CaptureGraph for Mixers.
   *
   * @param document Source pipeline DAG.
   */
  [[nodiscard]] static auto Capture(const PipelineDocument& document)
      -> AdjustmentTransferPackage;

  /// Inspect the source without copying values, allocating target IDs or accessing assets.
  [[nodiscard]] static auto CopySupport(const PipelineDocument& document) -> AdjustmentCopySupport;

  /// Capture every Grade and Mixer in one validated scene. Throws on an unsupported source.
  /// The caller retains the immutable package in the open project only.
  [[nodiscard]] static auto CaptureGraph(const PipelineDocument& document)
      -> AdjustmentTransferPackage;

  /**
   * @brief Parse a portable transfer document. Operator-list packages are rejected.
   */
  [[nodiscard]] static auto ImportPackage(const nlohmann::json& package_json)
      -> AdjustmentTransferPackage;

  /// Export portable serial values. Reject whole graphs and project-local Brush references.
  [[nodiscard]] static auto ExportPackage(const AdjustmentTransferPackage& package)
      -> nlohmann::json;

  /** @brief Hash of the canonical package without the fingerprint field. */
  [[nodiscard]] static auto PackageFingerprint(const AdjustmentTransferPackage& package)
      -> std::string;

  /**
   * @brief Paste as a new Version at the target image root.
   *
   * Validates and remaps before any graph mutation. Inserts one typed Paste
   * commit above the root or retained destination repairs. Sets the new Version active.
   * Does not mutate a live document; callers rebuild from the new head.
   *
   * @param graph Caller-owned commit graph.
   * @param root_document Target immutable root. Develop and geometry stay here.
   * @param package Validated transfer document.
   * @param version_display_name Requested Version label; uniquified if needed.
   * @param options Identity source.
   * @param attribution Author of the Paste commit; nullopt is the user. Only
   *        kEditCommitAuthorAgent can be stored.
   */
  [[nodiscard]] static auto PasteAsRootRelativeVersion(
      CommitGraph& graph, const PipelineDocument& root_document,
      const AdjustmentTransferPackage& package, std::string version_display_name,
      const DocumentTransferPasteOptions&  options     = {},
      std::optional<EditCommitAttribution> attribution = std::nullopt) -> AdjustmentPasteResult;
};

/// Project-local clipboard. The selected Version may change before paste. Hold its immutable
/// document to resolve the source grid on the worker. Only the chosen positions and radii
/// reach destination search. No package or preset serializes this selection.
struct CopiedSpots {
  sl_element_id_t                            element;
  std::shared_ptr<const PipelineDocument>    document;
  std::vector<DocumentTransferPlanner::Spot> spots;
  std::optional<AdjustmentTransferPackage>   adjustments;
};

/// One paste dialog's per-photo results. One worker at a time owns this object.
class SpotSync {
 public:
  enum class Status { Ready, Incompatible, Applied, Failed, Skipped };
  struct Target {
    Status      status = Status::Ready;
    std::string reason;
  };

  /// Inspect the whole selection without writing, excluding the source and duplicate IDs.
  SpotSync(ProjectService& project, PipelineMgmtService& service,
           std::shared_ptr<const CopiedSpots> source, std::span<const sl_element_id_t> targets);
  [[nodiscard]] auto Targets() const -> const auto& { return targets_; }

  /// After the initial paste, accept only failed destinations.
  /// Notify the caller of each successful write for thumbnail and history refresh.
  using Published = AdjustmentTransferService::Published;
  void Apply(ProjectService& project, PipelineMgmtService& service,
             std::span<const sl_element_id_t> targets, const Published& published);

 private:
  std::shared_ptr<const CopiedSpots>     source_;
  AdjustmentTransferService::SpotMapping mapping_;
  std::map<sl_element_id_t, Target>      targets_;
  bool                                   applied_ = false;
};

}  // namespace altraw
