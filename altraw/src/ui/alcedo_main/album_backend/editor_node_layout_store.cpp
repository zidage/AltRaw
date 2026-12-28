//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "ui/alcedo_main/album_backend/editor_node_layout_store.hpp"

#include <QRectF>
#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

#include "ui/alcedo_main/album_backend/editor_node_controller.hpp"
#include "ui/alcedo_main/app_theme.hpp"

namespace altraw::ui {
namespace {

constexpr qreal kMinZoom = 0.1;
constexpr qreal kMaxZoom = 8.0;

auto            MetricsFromAppTheme() -> EditorNodeLayoutMetrics {
  const auto&             theme = AppTheme::Instance();
  EditorNodeLayoutMetrics metrics;
  metrics.origin_x             = theme.graphNodeOriginX();
  metrics.origin_y             = theme.graphNodeOriginY();
  metrics.vertical_gap         = theme.graphNodeVerticalGap();
  metrics.compact_width        = theme.graphCompactWidth();
  metrics.endpoint_width       = theme.graphEndpointWidth();
  metrics.port_spacing         = theme.graphPortHitSize();
  metrics.row_gap              = theme.spaceSm();
  metrics.node_width           = theme.graphNodeWidth();
  metrics.endpoint_height      = theme.graphEndpointHeight();
  metrics.name_row_height      = theme.lineHeightSection() + theme.graphNameRowHeight();
  metrics.divider_height       = theme.graphNameRowDividerHeight();
  metrics.drawer_header_height = theme.graphMaskDrawerHeaderHeight();
  metrics.mask_row_height      = theme.graphMaskRowHeight();
  metrics.panel_width_min      = theme.editorSidePanelWidthMin();
  metrics.panel_width_max      = theme.editorSidePanelWidthMax();
  metrics.panel_width_default  = theme.editorSidePanelWidth();
  return metrics;
}

}  // namespace

auto NodeIdToQString(const NodeId& node_id) -> QString {
  const auto value = node_id.Value();
  return QString::fromUtf8(value.data(), static_cast<qsizetype>(value.size()));
}

auto NodeIdFromQString(const QString& node_id) -> NodeId { return NodeId{node_id.toStdString()}; }

EditorNodeLayoutStore::EditorNodeLayoutStore(QObject* parent)
    : EditorNodeLayoutStore(MetricsFromAppTheme(), parent) {}

EditorNodeLayoutStore::EditorNodeLayoutStore(EditorNodeLayoutMetrics metrics, QObject* parent)
    : QObject(parent), metrics_(metrics) {}

void EditorNodeLayoutStore::activate(const QString& project_id, quint64 element_id,
                                     quint64 image_id, const QString& version_id) {
  EditorNodeLayoutKey key;
  key.project_id = project_id;
  key.element_id = element_id;
  key.image_id   = image_id;
  key.version_id = version_id;
  if (key == current_key_) {
    return;
  }
  current_key_ = key;
  emit layerLayoutChanged();
  ++drawer_revision_;
  emit LayoutChanged();
  emit drawerStateChanged();
}

auto EditorNodeLayoutStore::ClampPanelWidth(int width) const -> int {
  return std::clamp(width, metrics_.panel_width_min, metrics_.panel_width_max);
}

auto EditorNodeLayoutStore::ClampZoom(qreal zoom) const -> qreal {
  if (!std::isfinite(zoom)) {
    return 1.0;
  }
  return std::clamp(zoom, kMinZoom, kMaxZoom);
}

auto EditorNodeLayoutStore::MutableCurrent() -> EditorNodeLayoutValue& {
  auto it = values_.find(current_key_);
  if (it == values_.end()) {
    EditorNodeLayoutValue value;
    value.preferred_panel_width = metrics_.panel_width_default;
    value.zoom                  = 1.0;
    it                          = values_.emplace(current_key_, std::move(value)).first;
  }
  return it->second;
}

auto EditorNodeLayoutStore::CurrentOrDefault() const -> EditorNodeLayoutValue {
  const auto it = values_.find(current_key_);
  if (it == values_.end()) {
    EditorNodeLayoutValue value;
    value.preferred_panel_width = metrics_.panel_width_default;
    value.zoom                  = 1.0;
    return value;
  }
  return it->second;
}

auto EditorNodeLayoutStore::preferred_panel_width() const -> int {
  return CurrentOrDefault().preferred_panel_width;
}

void EditorNodeLayoutStore::set_preferred_panel_width(int width) {
  const int clamped = ClampPanelWidth(width);
  auto&     value   = MutableCurrent();
  if (value.preferred_panel_width == clamped) {
    return;
  }
  value.preferred_panel_width = clamped;
  emit LayoutChanged();
}

auto EditorNodeLayoutStore::zoom() const -> qreal { return CurrentOrDefault().zoom; }

void EditorNodeLayoutStore::set_zoom(qreal zoom) {
  const qreal clamped = ClampZoom(zoom);
  auto&       value   = MutableCurrent();
  if (qFuzzyCompare(value.zoom, clamped)) {
    return;
  }
  value.zoom = clamped;
  emit LayoutChanged();
}

auto EditorNodeLayoutStore::view_position() const -> QPointF {
  return CurrentOrDefault().view_position;
}

void EditorNodeLayoutStore::set_view_position(QPointF position) {
  auto& value = MutableCurrent();
  if (value.view_position == position) {
    return;
  }
  value.view_position = position;
  emit LayoutChanged();
}

auto EditorNodeLayoutStore::selected_node_id() const -> NodeId {
  return CurrentOrDefault().selected_node_id;
}

void EditorNodeLayoutStore::set_selected_node_id(NodeId node_id) {
  auto& value = MutableCurrent();
  if (value.selected_node_id == node_id) {
    return;
  }
  value.selected_node_id = std::move(node_id);
  emit LayoutChanged();
}

auto EditorNodeLayoutStore::selected_node_id_string() const -> QString {
  return NodeIdToQString(selected_node_id());
}

void EditorNodeLayoutStore::set_selected_node_id_string(const QString& node_id) {
  set_selected_node_id(NodeIdFromQString(node_id));
}

void EditorNodeLayoutStore::setNodePosition(const QString& node_id, qreal x, qreal y) {
  SetNodePosition(NodeIdFromQString(node_id), QPointF(x, y));
}

bool EditorNodeLayoutStore::hasNodePosition(const QString& node_id) const {
  return NodePosition(NodeIdFromQString(node_id)).has_value();
}

QPointF EditorNodeLayoutStore::nodePosition(const QString& node_id) const {
  return NodePosition(NodeIdFromQString(node_id)).value_or(QPointF());
}

void EditorNodeLayoutStore::setDrawerOpen(const QString& node_id, bool open) {
  SetDrawerOpen(NodeIdFromQString(node_id), open);
}

qreal EditorNodeLayoutStore::layerScroll() const {
  const auto it = values_.find(current_key_);
  return it == values_.end() ? 0 : it->second.layer_scroll;
}

void EditorNodeLayoutStore::setLayerScroll(qreal y) {
  MutableCurrent().layer_scroll = std::max(qreal{0}, y);
}

bool EditorNodeLayoutStore::mixerFolded(const QString& path) const {
  const auto it = values_.find(current_key_);
  return it != values_.end() && it->second.folded_mixers.contains(path);
}

void EditorNodeLayoutStore::setMixerFolded(const QString& path, bool folded) {
  auto& paths = MutableCurrent().folded_mixers;
  if (folded)
    paths.insert(path);
  else
    paths.erase(path);
}

bool EditorNodeLayoutStore::drawerOpen(const QString& node_id) const {
  return DrawerOpen(NodeIdFromQString(node_id));
}

auto EditorNodeLayoutStore::NodePosition(const NodeId& node_id) const -> std::optional<QPointF> {
  const auto it = values_.find(current_key_);
  if (it == values_.end()) {
    return std::nullopt;
  }
  const auto pos = it->second.node_positions.find(node_id);
  if (pos == it->second.node_positions.end()) {
    return std::nullopt;
  }
  return pos->second;
}

auto EditorNodeLayoutStore::DrawerOpen(const NodeId& node_id) const -> bool {
  const auto it = values_.find(current_key_);
  if (it == values_.end()) {
    return true;
  }
  const auto flag = it->second.drawer_open.find(node_id);
  if (flag == it->second.drawer_open.end()) {
    return true;
  }
  return flag->second;
}

void EditorNodeLayoutStore::SetNodePosition(const NodeId& node_id, QPointF position) {
  if (node_id.Empty()) {
    return;
  }
  auto& value = MutableCurrent();
  value.manual_positions.insert(node_id);
  auto  it    = value.node_positions.find(node_id);
  if (it != value.node_positions.end() && it->second == position) {
    return;
  }
  value.node_positions[node_id] = position;
  emit LayoutChanged();
}

void EditorNodeLayoutStore::SetDrawerOpen(const NodeId& node_id, bool open) {
  if (node_id.Empty()) {
    return;
  }
  auto& value = MutableCurrent();
  auto  it    = value.drawer_open.find(node_id);
  if (it != value.drawer_open.end() && it->second == open) {
    return;
  }
  value.drawer_open[node_id] = open;
  ++drawer_revision_;
  emit LayoutChanged();
  emit NodeHeightChanged();
  emit drawerStateChanged();
}

auto EditorNodeLayoutStore::DefaultHeight(EditorNodeKind kind, int mask_count,
                                          bool drawer_open) const -> qreal {
  if (kind == EditorNodeKind::ParallelMixer || kind == EditorNodeKind::LayerMixer ||
      (kind == EditorNodeKind::ColorGrade && mask_count == 0))
    return metrics_.name_row_height;
  if (kind != EditorNodeKind::ColorGrade) {
    return static_cast<qreal>(metrics_.endpoint_height);
  }
  qreal height = static_cast<qreal>(metrics_.name_row_height + metrics_.divider_height +
                                    metrics_.drawer_header_height);
  if (drawer_open) {
    height += static_cast<qreal>(std::max(0, mask_count) * metrics_.mask_row_height) +
              AppTheme::Instance().spaceXs();
  }
  return height;
}

auto EditorNodeLayoutStore::CardWidth(const NodeId& id) const -> qreal {
  const auto it = values_.find(current_key_);
  if (it != values_.end()) {
    const auto width = it->second.card_widths.find(id);
    if (width != it->second.card_widths.end()) return width->second;
  }
  return metrics_.node_width;
}

void EditorNodeLayoutStore::setBoardWidth(qreal width) {
  if (!std::isfinite(width) || width <= 0 || board_width_ == width) return;
  board_width_ = width;
  emit NodeHeightChanged();
}

void EditorNodeLayoutStore::EnsureDefaultPositions(const EditorNodeGraphSnapshot& snapshot) {
  // Walk each producer once. A shared output belongs above its readers, so it
  // does not consume a second lane when another input uses the same source.
  struct Placement {
    const EditorNodeProjection* node = nullptr;
    std::vector<Placement*>     inputs;
    std::vector<Placement*>     readers;
    int                         rank   = -1;
    int                         lanes  = 1;
    qreal                       center = 0;
    bool                        placed = false;
  };
  auto& value = MutableCurrent();
  std::map<NodeId, Placement> items;
  for (const auto& n : snapshot.nodes) items[n.node_id].node = &n;
  for (const auto& e : snapshot.edges) {
    auto& src = items.at(e.source_node_id);
    auto& dst = items.at(e.destination_node_id);
    src.readers.push_back(&dst);
    if (dst.node->mixer_inputs.empty()) {
      dst.inputs.push_back(&src);
    } else {
      const auto& ports = dst.node->mixer_inputs;
      const auto  i     = std::find(ports.begin(), ports.end(), e.destination_port_id);
      if (i == ports.end()) continue;
      dst.inputs.resize(ports.size());
      dst.inputs[i - ports.begin()] = &src;
    }
  }
  std::vector<qreal> heights;
  auto               measure = [&](auto&& self, Placement& item) -> void {
    if (item.rank >= 0) return;
    item.rank = 0;
    int lanes = 0;
    for (auto* input : item.inputs) {
      if (!input) {
        ++lanes;
        continue;
      }
      self(self, *input);
      item.rank = std::max(item.rank, input->rank + 1);
      lanes += input->readers.size() > 1 ? 1 : input->lanes;
    }
    item.lanes = std::max(1, lanes);
    if (item.rank >= heights.size()) heights.resize(item.rank + 1);
    const auto& n      = *item.node;
    heights[item.rank] = std::max(
        heights[item.rank],
        DefaultHeight(n.node_kind, static_cast<int>(n.masks.size()), DrawerOpen(n.node_id)));
  };
  int lanes = 1;
  for (auto& [id, item] : items) {
    measure(measure, item);
    lanes = std::max(lanes, item.lanes);
  }
  const qreal board =
      board_width_ > 0 ? board_width_ : value.preferred_panel_width - 2 * metrics_.row_gap;
  const qreal gap    = metrics_.row_gap;
  const qreal width  = std::clamp(std::floor((board - gap * (lanes + 1)) / lanes),
                                  qreal(metrics_.compact_width), qreal(metrics_.node_width));
  const qreal pitch  = width + gap;
  const qreal center = std::max(board / 2, (lanes * pitch - gap) / 2);
  auto        place  = [&](auto&& self, Placement& item, qreal x) -> void {
    if (item.placed) return;
    item.placed = true;
    item.center = x;
    qreal left  = x - pitch * item.lanes / 2;
    for (auto* input : item.inputs) {
      if (input && input->readers.size() == 1) {
        self(self, *input, left + pitch * input->lanes / 2);
        left += pitch * input->lanes;
      } else {
        left += pitch;
      }
    }
  };
  qreal side = center + (lanes + 1) * pitch / 2;
  for (const auto& n : snapshot.nodes) {
    auto& item = items.at(n.node_id);
    if (n.node_kind == EditorNodeKind::Drt) place(place, item, center);
  }
  // Walk the remaining splits downstream first. Center each shared producer
  // on the extent of the branches that actually read it.
  std::vector<Placement*> order;
  for (const auto& n : snapshot.nodes) order.push_back(&items.at(n.node_id));
  std::stable_sort(order.begin(), order.end(), [](auto a, auto b) { return a->rank > b->rank; });
  for (auto* item : order) {
    if (item->placed) continue;
    if (item->readers.empty()) {
      place(place, *item, side + (item->lanes - 1) * pitch / 2);
      side += pitch * item->lanes;
    } else {
      const auto [low, high] =
          std::minmax_element(item->readers.begin(), item->readers.end(),
                              [](auto a, auto b) { return a->center < b->center; });
      place(place, *item, ((*low)->center + (*high)->center) / 2);
    }
  }
  qreal top = metrics_.origin_y;
  for (auto& height : heights) {
    const auto next = top + height + metrics_.vertical_gap;
    height          = top;
    top             = next;
  }
  bool wrote = false;
  for (const auto& [id, item] : items) {
    const auto& n = *item.node;
    const bool  endpoint =
        n.node_kind == EditorNodeKind::Develop || n.node_kind == EditorNodeKind::Drt;
    const qreal base =
        endpoint ? metrics_.endpoint_width
                 : (item.lanes > 1 || item.readers.size() > 1 ? metrics_.node_width : width);
    const qreal w = std::max(base, qreal(n.mixer_inputs.size() * metrics_.port_spacing + gap));
    value.card_widths[id] = w;
    if (value.manual_positions.contains(id)) continue;
    QPointF pos(std::round(item.center - w / 2), heights[item.rank]);
    if (!value.node_positions.contains(id) || value.node_positions.at(id) != pos) {
      value.node_positions[id] = pos;
      wrote                    = true;
    }
  }
  if (wrote) emit LayoutChanged();
}

void EditorNodeLayoutStore::PlaceNear(const NodeId& id, QPointF point,
                                      const EditorNodeGraphSnapshot& snapshot) {
  EnsureDefaultPositions(snapshot);
  const auto height = DefaultHeight(EditorNodeKind::ColorGrade, 0, false);
  QRectF     card(point, QSizeF(CardWidth(id), height));
  for (;;) {
    const auto y = card.y();
    for (const auto& node : snapshot.nodes) {
      const auto pos = NodePosition(node.node_id);
      if (!pos || node.node_id == id) continue;
      QRectF other(*pos, QSizeF(CardWidth(node.node_id),
                                DefaultHeight(node.node_kind, int(node.masks.size()),
                                              DrawerOpen(node.node_id))));
      if (card.intersects(other)) card.moveTop(other.bottom() + metrics_.vertical_gap);
    }
    if (card.y() == y) break;
  }
  SetNodePosition(id, card.topLeft());
}

void EditorNodeLayoutStore::AssignStagingPosition(const NodeId&                  node_id,
                                                  const EditorNodeGraphSnapshot& snapshot) {
  if (node_id.Empty()) {
    return;
  }
  auto& value = MutableCurrent();
  if (value.node_positions.find(node_id) != value.node_positions.end()) {
    return;
  }
  EnsureDefaultPositions(snapshot);

  qreal column_x = metrics_.origin_x;
  for (const auto& node : snapshot.nodes) {
    if (node.node_kind == EditorNodeKind::Drt) {
      column_x = value.node_positions.at(node.node_id).x();
      break;
    }
  }
  const qreal gap       = static_cast<qreal>(metrics_.vertical_gap);
  qreal       staging_y = static_cast<qreal>(metrics_.origin_y);
  auto        height_of = [this, &snapshot](const NodeId& id) -> qreal {
    for (const auto& node : snapshot.nodes) {
      if (node.node_id == id) {
        return DefaultHeight(node.node_kind, static_cast<int>(node.masks.size()), DrawerOpen(id));
      }
    }
    return DefaultHeight(EditorNodeKind::ColorGrade, 0, DrawerOpen(id));
  };
  for (const auto& [id, position] : value.node_positions) {
    if (id == node_id) {
      continue;
    }
    staging_y = std::max(staging_y, position.y() + height_of(id) + gap);
  }
  value.node_positions[node_id] = QPointF(column_x, staging_y);
  value.manual_positions.insert(node_id);
  emit LayoutChanged();
}

void EditorNodeLayoutStore::ResolveVerticalOverlaps(const EditorNodeGraphSnapshot& snapshot) {
  EnsureDefaultPositions(snapshot);
}

void EditorNodeLayoutStore::ensureDefaultsFrom(QObject* controller) {
  auto* nodes = qobject_cast<EditorNodeController*>(controller);
  if (nodes == nullptr || !nodes->has_snapshot()) {
    return;
  }
  EnsureDefaultPositions(nodes->snapshot());
}

auto EditorNodeLayoutStore::Value(const EditorNodeLayoutKey& key) const -> EditorNodeLayoutValue {
  const auto it = values_.find(key);
  if (it == values_.end()) {
    EditorNodeLayoutValue value;
    value.preferred_panel_width = metrics_.panel_width_default;
    value.zoom                  = 1.0;
    return value;
  }
  return it->second;
}

}  // namespace altraw::ui
