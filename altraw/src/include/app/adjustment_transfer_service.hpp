//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <optional>
#include <string>

#include "app/adjustment_transfer_package_builder.hpp"
#include "app/adjustment_transfer_types.hpp"
#include "app/document_transfer_planner.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/history/commit_graph.hpp"
#include "edit/history/edit_commit_attribution.hpp"
#include "json.hpp"

namespace altraw {

/**
 * @brief Façade for Copy/Paste of transferable Color Grade, Mask, and DRT/Post data.
 *
 * Capture and JSON live in @ref CaptureDocumentTransfer. Paste builds one typed
 * batch and one root-relative Version. This type does not create merge commits.
 */
class AdjustmentTransferService final {
 public:
  AdjustmentTransferService() = delete;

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
   * commit whose first parent is the root. Sets the new Version active.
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

}  // namespace altraw
