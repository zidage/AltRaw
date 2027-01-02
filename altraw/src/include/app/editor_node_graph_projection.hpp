//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "edit/graph/graph_ids.hpp"
#include "edit/graph/i_node_model.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/mask/mask_expression.hpp"
#include "edit/mask/mask_model.hpp"

namespace altraw {

/// Node categories exposed by the editor graph view.
enum class EditorNodeKind : std::uint8_t {
  Develop = 0,
  ColorGrade,
  Drt,
  ParallelMixer,
  LayerMixer,
};

/**
 * @brief Immutable Mask identity shown inside a Color Grade node card.
 *
 * The editor graph view receives identity, source category and expression order. Mask values
 * remain owned by the document and are read by the owning adjustment drawer.
 */
struct EditorNodeMaskProjection {
  MaskId         mask_id;
  MaskSourceKind source_kind                                               = MaskSourceKind::Radial;

  MaskOp         operation                                                 = MaskOp::Leaf;
  bool           operand_inverted                                          = false;
  std::string    opening;
  std::string    closing;

  auto           operator==(const EditorNodeMaskProjection&) const -> bool = default;
};

/**
 * @brief Immutable node-card data projected from a PipelineDocument.
 *
 * @param hidden Color Grade whose enabled bit is off; the compiler skips it.
 * @param detached Color Grade with no scene-image edge, outside the execution
 *        plan. Set by @ref EditorNodeGraphProjection::Build; a topology draft is
 *        incomplete while it exists and leaves the flag false.
 */
struct EditorNodeProjection {
  NodeId                                node_id;
  EditorNodeKind                        node_kind = EditorNodeKind::ColorGrade;
  std::string                           display_name;
  bool                                  deletion_protected = false;
  bool                                  hidden             = false;
  bool                                  detached           = false;
  std::vector<EditorNodeMaskProjection> masks;
  /// Mixer input IDs in saved order, independent of edge storage. Only Layer has a mode.
  std::vector<PortId>                   mixer_inputs;
  std::optional<LayerMode>              layer_mode;

  [[nodiscard]] auto                    IsMixer() const -> bool {
    return node_kind == EditorNodeKind::ParallelMixer || node_kind == EditorNodeKind::LayerMixer;
  }

  auto operator==(const EditorNodeProjection&) const -> bool = default;
};

/**
 * @brief Immutable scene-image edge data projected from a PipelineDocument.
 */
struct EditorNodeEdgeProjection {
  NodeId source_node_id;
  PortId source_port_id;
  NodeId destination_node_id;
  PortId destination_port_id;

  auto   operator==(const EditorNodeEdgeProjection&) const -> bool = default;
};

/**
 * @brief Complete value snapshot published across the editor boundary.
 *
 * No Qan objects or document-owned pointers are stored here. The session
 * value is stamped by the publisher and identifies the producing
 * image-load session.
 */
struct EditorNodeGraphSnapshot {
  std::uint64_t                         session_generation = 0;
  std::vector<EditorNodeProjection>     nodes;
  std::vector<EditorNodeEdgeProjection> edges;
  /// Document default Color Grade identity; empty when the document has none.
  NodeId                                default_grade_id;

  auto operator==(const EditorNodeGraphSnapshot&) const -> bool = default;
};

/**
 * @brief Immutable Mask sub-row projected inside one Mask Groups row.
 *
 * Rows are keyed by (NodeId, MaskId). Only the display fields the Mask Groups
 * panel needs are copied: source category, display name, enabled, and opacity.
 * Mask parameter values remain owned by the document and are edited through the
 * existing Mask page.
 */
struct EditorMaskGroupMaskRow {
  MaskOp         operation          = MaskOp::Leaf;
  bool           operand_inverted   = false;
  bool           deletion_protected = false;
  std::string    opening;
  std::string    closing;
  NodeId         node_id;
  MaskId         mask_id;
  MaskSourceKind source_kind = MaskSourceKind::Radial;
  std::string    display_name;
  bool           enabled                                                 = true;
  bool           invert                                                  = false;
  float          opacity                                                 = 1.0F;

  auto           operator==(const EditorMaskGroupMaskRow&) const -> bool = default;
};

/**
 * @brief Immutable Mask Groups row projected from one Color Grade.
 *
 * Group identity is the Color Grade NodeId; the display name matches the node
 * graph exactly. Every Color Grade produces a row, including grades with no
 * Masks: an empty @ref masks list means "no attached Mask", never a
 * transparent or black input. @ref enabled false means hidden; @ref detached
 * marks a Color Grade with no scene-image edge.
 */
struct EditorMaskGroupRow {
  NodeId                              node_id;
  std::string                         display_name;
  bool                                enabled            = true;
  bool                                detached           = false;
  bool                                deletion_protected = false;
  std::vector<EditorMaskGroupMaskRow> masks;

  auto                                operator==(const EditorMaskGroupRow&) const -> bool = default;
};

enum class EditorLayerRowKind { Drt, Mixer, Grade, Reference, Develop };

/// One downstream-first occurrence. The parent index and branch port identify its place
/// inside a group. References resolve to the same node without another Grade or mask payload.
struct EditorLayerRow {
  EditorLayerRowKind         kind;
  NodeId                     node_id;
  std::optional<std::size_t> parent;
  PortId                     branch_port;

  auto                       operator==(const EditorLayerRow&) const -> bool = default;
};

/// Each Grade has one editable row. Detached Grades follow the connected rows in storage order.
struct EditorMaskGroupSnapshot {
  std::vector<EditorMaskGroupRow> groups;
  std::vector<EditorLayerRow>     rows;

  auto operator==(const EditorMaskGroupSnapshot&) const -> bool = default;
};

/**
 * @brief Build the immutable Nodes-page projection for one document state.
 *
 * Nodes follow connected scene order across branches, then the detached
 * Color Grades in node storage order. Color Grade Masks follow their document
 * display order. Parameter values, mix, and Mask presentation metadata are
 * deliberately not part of this snapshot.
 */
class EditorNodeGraphProjection {
 public:
  /**
   * @brief Map a live model to Develop, Color Grade, a Mixer kind or DRT/Post.
   * @throws std::invalid_argument when @p node is not a supported Nodes-page type.
   */
  [[nodiscard]] static auto KindOf(const INodeModel& node) -> EditorNodeKind;

  /**
   * @brief Project identity, kind, name, ordered Mixer inputs and mode or Grade Mask rows.
   *
   * Mask rows keep document display order. The hidden flag is copied from the
   * Color Grade enabled bit. Parameter values, mix, and Mask presentation
   * metadata are omitted. Detached Color Grades are valid inputs; the detached
   * flag needs graph context and stays false here.
   *
   * @throws std::invalid_argument when @p node is an unsupported type or a Color
   *         Grade whose model cannot be read.
   */
  [[nodiscard]] static auto ProjectNode(const INodeModel& node) -> EditorNodeProjection;

  /**
   * @param document Valid PipelineDocument whose image backbone is projected.
   * @param session_generation Session value copied into the snapshot.
   * @param groups Optional Layers output. Built from the same validated traversal on success.
   * @return A snapshot containing copied node, Mask, and edge values: backbone
   *         nodes first, detached Color Grades last with @c detached set.
   * @throws std::invalid_argument when the document has no valid image backbone
   *         or contains an unsupported node.
   */
  [[nodiscard]] static auto Build(const PipelineDocument&  document,
                                  std::uint64_t            session_generation,
                                  EditorMaskGroupSnapshot* groups = nullptr)
      -> EditorNodeGraphSnapshot;

  /**
   * @brief Build the immutable Mask Groups projection for one document state.
   *
   * Walks the same validated Develop-to-DRT image backbone as @ref Build and
   * emits one row per backbone Color Grade in downstream-to-upstream display
   * order, then one row per detached Color Grade in storage order. Rows carry
   * the NodeId, the exact node display name, the grade enabled flag, the
   * detached flag, and ordered Mask sub-rows.
   *
   * @throws std::invalid_argument when the document has no valid image backbone
   *         or a backbone Color Grade model cannot be read.
   */
  [[nodiscard]] static auto BuildMaskGroups(const PipelineDocument& document)
      -> EditorMaskGroupSnapshot;
};

/// A binary operation replaces the incoming operator. Complement toggles the leaf.
/// Leaf moves the operand to the requested display index.
auto MakeMaskRowEdit(const PipelineDocument& document, const NodeId& node, const MaskId& mask,
                     MaskOp operation, int destination = -1) -> MaskExpressionEdit;

}  // namespace altraw
