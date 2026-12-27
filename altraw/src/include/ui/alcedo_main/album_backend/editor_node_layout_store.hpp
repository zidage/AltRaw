//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <QObject>
#include <QPointF>
#include <QString>
#include <cstdint>
#include <map>
#include <optional>
#include <set>

#include "app/editor_node_graph_projection.hpp"
#include "edit/graph/graph_ids.hpp"

namespace altraw::ui {

/**
 * @brief Identity of one Nodes-page local layout.
 *
 * Project, image, and Version identities are copied strings and integers. The
 * store never holds QObject, qan::Node, or QML item pointers.
 */
struct EditorNodeLayoutKey {
  QString     project_id;
  quint64     element_id = 0;
  quint64     image_id   = 0;
  QString     version_id;

  friend auto operator<(const EditorNodeLayoutKey& lhs, const EditorNodeLayoutKey& rhs) -> bool {
    if (lhs.project_id != rhs.project_id) {
      return lhs.project_id < rhs.project_id;
    }
    if (lhs.element_id != rhs.element_id) {
      return lhs.element_id < rhs.element_id;
    }
    if (lhs.image_id != rhs.image_id) {
      return lhs.image_id < rhs.image_id;
    }
    return lhs.version_id < rhs.version_id;
  }

  friend auto operator==(const EditorNodeLayoutKey& lhs, const EditorNodeLayoutKey& rhs) -> bool {
    return lhs.project_id == rhs.project_id && lhs.element_id == rhs.element_id &&
           lhs.image_id == rhs.image_id && lhs.version_id == rhs.version_id;
  }
};

/**
 * @brief Geometry used to compute the first backbone layout.
 *
 * The default EditorNodeLayoutStore constructor fills this from AppTheme.
 * Tests may pass an explicit struct. Do not copy DESIGN.md literals here;
 * AppTheme is the runtime source for graph and side-panel sizes.
 */
struct EditorNodeLayoutMetrics {
  int origin_x             = 0;
  int origin_y             = 0;
  int vertical_gap         = 0;
  int compact_width        = 66;
  int endpoint_width       = 96;
  int port_spacing         = 16;
  int row_gap              = 8;
  int node_width           = 0;
  int endpoint_height      = 0;
  int name_row_height      = 0;
  int drawer_header_height = 0;
  int mask_row_height      = 0;
  int divider_height       = 0;
  int panel_width_min      = 0;
  int panel_width_max      = 0;
  int panel_width_default  = 0;
};

/**
 * @brief Local UI values for one Nodes-page layout key.
 *
 * Node positions and Mask-drawer open flags are retained after a NodeId leaves
 * the live graph so Undo can restore the prior layout. This store does not
 * write PipelineDocument or history.
 */
struct EditorNodeLayoutValue {
  int                       preferred_panel_width = 0;
  QPointF                   view_position;
  qreal                     zoom = 1.0;
  NodeId                    selected_node_id;
  std::map<NodeId, QPointF> node_positions;
  std::map<NodeId, bool>    drawer_open;
  std::set<QString>         folded_mixers;
  qreal                     layer_scroll = 0;
  std::set<NodeId>          manual_positions;
  std::map<NodeId, qreal>   card_widths;
};

/**
 * @brief Owns Nodes-page local layout keyed by project, image, and Version.
 *
 * Threading: GUI thread only. Side effects: in-memory layout values. No history
 * commit and no photo render.
 */
class EditorNodeLayoutStore : public QObject {
  Q_OBJECT
  Q_PROPERTY(int preferredPanelWidth READ preferred_panel_width WRITE set_preferred_panel_width
                 NOTIFY LayoutChanged)
  Q_PROPERTY(qreal zoom READ zoom WRITE set_zoom NOTIFY LayoutChanged)
  Q_PROPERTY(QPointF viewPosition READ view_position WRITE set_view_position NOTIFY LayoutChanged)
  Q_PROPERTY(QString selectedNodeId READ selected_node_id_string WRITE set_selected_node_id_string
                 NOTIFY LayoutChanged)
  /// Advances whenever drawerOpen() may return a different value: a stored
  /// flag changed or activate() selected another key. QML bindings that call
  /// drawerOpen() read this property to re-evaluate. A property dependency is
  /// used because a QML Connections handler cannot be matched to the
  /// capitalized LayoutChanged / NodeHeightChanged signals in the compiled
  /// module, which left the Mask Groups cards stale.
  Q_PROPERTY(quint64 drawerRevision READ drawer_revision NOTIFY drawerStateChanged)

 public:
  explicit EditorNodeLayoutStore(QObject* parent = nullptr);
  explicit EditorNodeLayoutStore(EditorNodeLayoutMetrics metrics, QObject* parent = nullptr);

  /**
   * @brief Select the layout key used by the QML-facing getters and setters.
   *
   * A new key starts with default zoom 1, origin view position, default panel
   * width, and no stored node positions. Missing drawer flags read as open.
   */
  Q_INVOKABLE void    activate(const QString& project_id, quint64 element_id, quint64 image_id,
                               const QString& version_id);

  /// Remember the vertical offset across Layers Loader changes for this image and Version.
  Q_INVOKABLE qreal   layerScroll() const;
  Q_INVOKABLE void    setLayerScroll(qreal y);
  /// Mixer disclosure belongs to this occurrence in the current layout, independent of Nodes.
  Q_INVOKABLE bool    mixerFolded(const QString& path) const;
  Q_INVOKABLE void    setMixerFolded(const QString& path, bool folded);

  [[nodiscard]] auto  current_key() const -> EditorNodeLayoutKey { return current_key_; }
  [[nodiscard]] auto  metrics() const -> const EditorNodeLayoutMetrics& { return metrics_; }

  /// Per-layout panel width. The rail no longer reads it: since #1401 the Nodes and Mask Groups
  /// pages share the drag-resized width of the left panel (EditorWorkspaceRail.toolPanelWidth).
  [[nodiscard]] auto  preferred_panel_width() const -> int;
  void                set_preferred_panel_width(int width);

  [[nodiscard]] auto  zoom() const -> qreal;
  void                set_zoom(qreal zoom);

  [[nodiscard]] auto  view_position() const -> QPointF;
  void                set_view_position(QPointF position);

  [[nodiscard]] auto  selected_node_id() const -> NodeId;
  void                set_selected_node_id(NodeId node_id);
  [[nodiscard]] auto  selected_node_id_string() const -> QString;
  void                set_selected_node_id_string(const QString& node_id);

  /**
   * @brief Store a user-moved node position for the current key.
   *
   * Positions for a NodeId are kept even after that node leaves the snapshot.
   */
  Q_INVOKABLE void    setNodePosition(const QString& node_id, qreal x, qreal y);
  Q_INVOKABLE bool    hasNodePosition(const QString& node_id) const;
  Q_INVOKABLE QPointF nodePosition(const QString& node_id) const;

  /**
   * @brief Store Mask-drawer open state for the current key.
   *
   * Missing entries read as open. Remove and Undo do not erase this value.
   */
  Q_INVOKABLE void    setDrawerOpen(const QString& node_id, bool open);
  Q_INVOKABLE bool    drawerOpen(const QString& node_id) const;
  [[nodiscard]] auto  drawer_revision() const -> quint64 { return drawer_revision_; }

  [[nodiscard]] auto  NodePosition(const NodeId& node_id) const -> std::optional<QPointF>;
  [[nodiscard]] auto  DrawerOpen(const NodeId& node_id) const -> bool;
  void                SetNodePosition(const NodeId& node_id, QPointF position);
  void                SetDrawerOpen(const NodeId& node_id, bool open);

  /// Place automatic cards in input order and keep positions set by the user.
  void                EnsureDefaultPositions(const EditorNodeGraphSnapshot& snapshot);

  /**
   * @brief Place one unconnected draft node below the current vertical DAG.
   *
   * Align with DRT before the user connects the new card.
   * Existing stored positions are left unchanged. Multiple unconnected draft
   * nodes stack downward. Does not write PipelineDocument or history.
   * @param node_id Draft Color Grade that has no stored position yet.
   * @param snapshot Live or draft projection used for node heights and to fill
   *        missing backbone positions before measuring the lowest card.
   */
  void AssignStagingPosition(const NodeId& node_id, const EditorNodeGraphSnapshot& snapshot);

  /// Place a new card at the requested canvas point, skipping occupied rows.
  void PlaceNear(const NodeId& id, QPointF point, const EditorNodeGraphSnapshot& snapshot);

  /// Width assigned by the current layout, including the complete input dock.
  auto             CardWidth(const NodeId& id) const -> qreal;
  /// Board width after rail padding. A resize leaves manual positions intact.
  Q_INVOKABLE void setBoardWidth(qreal width);
  void ResolveVerticalOverlaps(const EditorNodeGraphSnapshot& snapshot);

  /**
   * @brief QML entry that copies defaults from an EditorNodeController snapshot.
   * @param controller EditorNodeController, or ignored when the type does not match.
   */
  Q_INVOKABLE void   ensureDefaultsFrom(QObject* controller);

  /**
   * @return Copied value for @p key, or a default-constructed value when absent.
   */
  [[nodiscard]] auto Value(const EditorNodeLayoutKey& key) const -> EditorNodeLayoutValue;

  /**
   * @brief Height of one node in the first deterministic layout.
   */
  [[nodiscard]] auto DefaultHeight(EditorNodeKind kind, int mask_count, bool drawer_open) const
      -> qreal;

 signals:
  void LayoutChanged();
  /**
   * @brief Emitted only when a stored value that changes a node's height
   *        (currently the drawer open flag) is written.
   *
   * Position and view writes do not raise this: an explicit SetNodePosition
   * (user drag) stays authoritative and must not be rewritten by overlap
   * resolution. Mask-count changes arrive through projection applies instead.
   */
  void NodeHeightChanged();
  /// drawerRevision NOTIFY; see the property.
  void drawerStateChanged();
  /// A different project, image or Version owns the displayed folds.
  void layerLayoutChanged();

 private:
  [[nodiscard]] auto      MutableCurrent() -> EditorNodeLayoutValue&;
  [[nodiscard]] auto      CurrentOrDefault() const -> EditorNodeLayoutValue;
  [[nodiscard]] auto      ClampPanelWidth(int width) const -> int;
  [[nodiscard]] auto      ClampZoom(qreal zoom) const -> qreal;

  qreal                   board_width_ = 0;
  EditorNodeLayoutMetrics metrics_{};
  quint64                 drawer_revision_ = 0;
  EditorNodeLayoutKey     current_key_{};
  std::map<EditorNodeLayoutKey, EditorNodeLayoutValue> values_;
};

[[nodiscard]] auto NodeIdToQString(const NodeId& node_id) -> QString;
[[nodiscard]] auto NodeIdFromQString(const QString& node_id) -> NodeId;

}  // namespace altraw::ui
