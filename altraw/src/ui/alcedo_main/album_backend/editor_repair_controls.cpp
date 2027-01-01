//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "ui/alcedo_main/album_backend/editor_repair_controls.hpp"

#include <QLineF>
#include <QPainterPath>
#include <QSettings>
#include <QUuid>
#include <QVector2D>
#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

#include "edit/graph/repair_operation.hpp"
#include "edit/runtime/repair_placement.hpp"
#include "ui/edit_viewer/mask_overlay_geometry.hpp"
#include "ui/editor_rhi/editor_interaction_controller.hpp"

namespace altraw::ui {
namespace {
constexpr auto preference = "editor/spotHealing/radius";
enum Role { Shape = Qt::UserRole + 1, Clone, Visible, Size };
// Use the same round caps and straight segments as the displayed stroke.
float DistanceToPath(std::span<const Vector2> path, Vector2 point) {
  const QVector2D p(point.x, point.y);
  QVector2D       a(path.front().x, path.front().y);
  float           distance = (p - a).lengthSquared();
  for (const auto& v : path.subspan(1)) {
    const QVector2D b(v.x, v.y), ab = b - a;
    const float     d = ab.lengthSquared();
    if (d > 0) {
      const float t = std::clamp(QVector2D::dotProduct(p - a, ab) / d, 0.f, 1.f);
      distance      = std::min(distance, (p - a - t * ab).lengthSquared());
    }
    a = b;
  }
  return std::sqrt(distance);
}
}  // namespace
EditorRepairControls::EditorRepairControls(Submit submit, Photo photo, Mapping mapping,
                                           QObject* parent)
    : QAbstractListModel(parent),
      submit_(std::move(submit)),
      photo_(std::move(photo)),
      mapping_(std::move(mapping)) {
  radius_ = std::clamp(QSettings().value(preference, 24).toInt(), 1, 128);
}

auto EditorRepairControls::Rows() const -> std::span<const RepairOperation> {
  return document_ ? document_->Repairs() : std::span<const RepairOperation>{};
}
int EditorRepairControls::rowCount(const QModelIndex& parent) const {
  return parent.isValid() ? 0 : int(Rows().size());
}
QHash<int, QByteArray> EditorRepairControls::roleNames() const {
  return {{Shape, "stroke"}, {Clone, "cloned"}, {Visible, "applied"}, {Size, "pixels"}};
}
QVariant EditorRepairControls::data(const QModelIndex& index, int role) const {
  if (!index.isValid() || index.row() >= rowCount()) return {};
  const auto& op = Rows()[index.row()];
  switch (role) {
    case Shape:
      return op.Target().size() > 1;
    case Clone:
      return op.Mode() == RepairMode::Clone;
    case Visible:
      return op.Enabled();
    case Size:
      return op.Radius();
    default:
      return {};
  }
}
bool EditorRepairControls::clone() const {
  return selected_ >= 0 && Rows()[selected_].Mode() == RepairMode::Clone;
}
bool EditorRepairControls::enabledRepair() const {
  return selected_ >= 0 && Rows()[selected_].Enabled();
}

void EditorRepairControls::Send(EditorRepairInput input) {
  input.image       = image_;
  const auto result = submit_(std::move(input));
  if (result.kind == EditorSessionResultKind::Rejected && !result.message.empty()) {
    opening_ = false;
    emit refused(QString::fromStdString(result.message));
  }
}

void EditorRepairControls::open(uint element, uint image) {
  if (active() || opening_) return;
  image_   = {element, image};
  opening_ = true;
  EditorRepairInput input{Kind::Open};
  input.observe = [self = QPointer(this)](RepairNotice notice) {
    if (self)
      QMetaObject::invokeMethod(
          self,
          [self, notice = std::move(notice)]() mutable {
            if (self) self->Observe(std::move(notice));
          },
          Qt::QueuedConnection);
  };
  Send(std::move(input));
}

void EditorRepairControls::Observe(RepairNotice notice) {
  opening_            = false;
  const bool was_open = active();
  auto       doc      = notice.open ? photo_() : nullptr;
  const auto old_rows = Rows();
  const auto rows     = doc ? doc->Repairs() : std::span<const RepairOperation>{};
  bool       reset    = rows.data() != old_rows.data() || rows.size() != old_rows.size();
  if (reset) {
    preview_ = -1;
    beginResetModel();
  }
  if (rows.size() > old_rows.size())
    selected_ = int(rows.size()) - 1;
  else if (selected_ >= 0) {
    const auto it = std::ranges::find(rows, old_rows[selected_].Id(), &RepairOperation::Id);
    selected_ =
        it == rows.end() ? std::min(selected_, int(rows.size()) - 1) : int(it - rows.begin());
  }
  document_ = std::move(doc);
  notice_   = std::move(notice);
  if (!notice_.draft && selected_ < 0) picking_ = false;
  if (reset) endResetModel();
  if (!active()) {
    selected_ = -1;
    cursor_.reset();
    cancelInput();
    if (was_open) emit closed();
    if (!notice_.error.empty()) emit refused(error());
  }
  Draw();
  emit changed();
}

void EditorRepairControls::finish() {
  if (active() && !failed() && drag_ == Drag::None) Send({Kind::Finish});
}
void EditorRepairControls::escape() {
  if (drag_ != Drag::None || picking_)
    cancelInput();
  else
    finish();
}
void EditorRepairControls::setRadius(int pixels) {
  pixels = std::clamp(pixels, 1, 128);
  if (radius_ == pixels) return;
  radius_ = pixels;
  QSettings().setValue(preference, pixels);
  Draw();
  emit changed();
}
void EditorRepairControls::select(int index) {
  if (waiting() || index < 0 || index >= rowCount() || drag_ != Drag::None) return;
  selected_ = index;
  preview_         = -1;
  picking_         = false;
  const auto view  = mapping_();
  const auto point = MaskEditGeometry::MapReferenceToItem(view, Rows()[index].Target().front());
  if (point &&
      !QRectF(0, 0, view.widget.widget_width, view.widget.widget_height).contains(*point)) {
    if (auto sample = MaskEditGeometry::MapItemToReference(view, *point, false))
      emit centerRequested({sample->photograph_uv.x, sample->photograph_uv.y});
  }
  Draw();
  emit changed();
}

void EditorRepairControls::Replace(int row, Vector2 source, Vector2 delta, RepairMode mode,
                                   bool enabled, std::optional<float> radius) {
  const auto&          old = Rows()[row];
  std::vector<Vector2> path(old.Target().begin(), old.Target().end());
  for (auto& p : path) {
    p.x += delta.x;
    p.y += delta.y;
  }
  Place(row, &old, std::string(old.Id()), std::move(path), radius.value_or(old.Radius()), source,
        mode, enabled);
}

void EditorRepairControls::Place(int row, const RepairOperation* old, std::string id,
                                 std::vector<Vector2> path, float radius, Vector2 source,
                                 RepairMode mode, bool enabled) {
  EditorRepairInput input{Kind::Change};
  input.change.position = row;
  if (old) input.change.before = *old;
  try {
    input.change.after.emplace(std::move(id), std::move(path), radius, source, mode, enabled);
    if (enabled) compiler::ValidateRepairPlacement(*input.change.after, mapping_().geometry);
  } catch (const std::exception& ex) {
    emit refused(QString::fromUtf8(ex.what()));
    return;
  }
  if (failed()) Send({Kind::Discard});
  Send(std::move(input));
}
void EditorRepairControls::toggle(int row) {
  if (row < 0 || row >= rowCount() || waiting()) return;
  const auto& op = Rows()[row];
  Replace(row, op.Source(), {}, op.Mode(), !op.Enabled());
}
void EditorRepairControls::remove(int row) {
  if (row < 0 || row >= rowCount() || waiting()) return;
  EditorRepairInput input{Kind::Change};
  input.change = {std::uint32_t(row), Rows()[row], {}};
  Send(std::move(input));
}
void EditorRepairControls::setClone(bool value) {
  if (selected_ < 0 || waiting()) return;
  const auto& op = Rows()[selected_];
  Replace(selected_, op.Source(), {}, value ? RepairMode::Clone : RepairMode::Heal, op.Enabled());
}
void EditorRepairControls::findSource() {
  if (failed()) {
    Send({Kind::Discard});
    if (notice_.draft)
      Send({Kind::Spot, {}, notice_.draft});
    else
      Send({Kind::Find, {}, {}, notice_.find_id});
  } else if (!waiting() && selected_ >= 0) {
    Send({Kind::Find, {}, {}, std::string(Rows()[selected_].Id())});
  }
}
void EditorRepairControls::discard() {
  if (failed()) Send({Kind::Discard});
}
void EditorRepairControls::pickSource() {
  if (!notice_.draft && selected_ < 0) return;
  preview_ = -1;
  picking_ = true;
  cursor_  = notice_.draft
                 ? std::optional<QPointF>(target_)
                 : MaskEditGeometry::MapReferenceToItem(mapping_(), Rows()[selected_].Source());
  Draw();
  emit changed();
}
void EditorRepairControls::nudgeSource(const QString& direction) {
  if (!picking_ || !cursor_) return;
  *cursor_ += QPointF((direction == "Right") - (direction == "Left"),
                      (direction == "Down") - (direction == "Up"));
  Draw();
}
void EditorRepairControls::confirmSource() {
  if (picking_ && cursor_) sourceAt(*cursor_);
}
void EditorRepairControls::sourceAt(QPointF point) {
  if (!active() || (waiting() && !failed())) return;
  const auto mapped = MaskEditGeometry::MapItemToReference(mapping_(), point, false);
  if (!mapped) return;
  picking_          = false;
  const auto source = mapped->reference_pixels;
  emit       changed();
  if (notice_.draft) {
    const auto& d = *notice_.draft;
    Place(rowCount(), nullptr, d.id, d.path, d.radius, source, RepairMode::Heal, true);
  } else if (selected_ >= 0) {
    const auto& op = Rows()[selected_];
    Replace(selected_, source, {}, op.Mode(), op.Enabled());
  }
}

void EditorRepairControls::bindOverlay(QObject* overlay) {
  if (overlay_) disconnect(overlay_, nullptr, this, nullptr);
  overlay_ = qobject_cast<editor_rhi::EditorOverlayItem*>(overlay);
  if (overlay_)
    connect(overlay_, &editor_rhi::EditorOverlayItem::GeometryRevisionChanged, this, [this] {
      if (!active()) return;
      if (drag_ != Drag::None &&
          MaskEditGeometry::MappingChanged(press_view_, MaskEditGeometry::Identity(mapping_())))
        cancelInput();
      else
        Draw();
    });
  Draw();
}
void EditorRepairControls::previewRow(int index, bool hovered) {
  if (waiting() || drag_ != Drag::None || picking_ || (!hovered && preview_ != index)) return;
  preview_ = hovered && index >= 0 && index < rowCount() ? index : -1;
  Draw();
}

auto EditorRepairControls::HitTest(const MaskEditViewMapping& view, QPointF point) const -> Hit {
  const auto sample = MaskEditGeometry::MapItemToReference(view, point, false);
  if (!sample || waiting() || picking_) return {};
  const auto p    = sample->reference_pixels;
  const auto edge = MaskEditGeometry::MapReferenceToItem(view, {p.x + 1, p.y});
  if (!edge) return {};
  const double scale = QLineF(*edge, point).length();
  if (scale <= 0) return {};
  constexpr auto hit = kMaskOverlayHandleRadiusLogicalPx + 1;
  Hit            result;
  double         nearest = 2 * kMaskOverlayHandleHitRadiusLogicalPx;
  if (selected_ >= 0) {
    const auto& op = Rows()[selected_];
    auto        s  = op.Source();
    nearest        = std::hypot(s.x - p.x, s.y - p.y) * scale;
    if (nearest <= hit)
      result = {selected_, Drag::Source};
    else
      nearest = 2 * kMaskOverlayHandleHitRadiusLogicalPx;
  }
  for (int i = rowCount() - 1; i >= 0; --i) {
    const auto a        = Rows()[i].Target().front();
    const auto distance = std::hypot(a.x - p.x, a.y - p.y) * scale;
    if (distance < nearest) {
      result  = {i, distance <= hit ? Drag::Target : Drag::None};
      nearest = distance;
    }
  }
  if (selected_ >= 0 && result.action != Drag::Source) {
    const auto& op  = Rows()[selected_];
    const float d   = DistanceToPath(op.Target(), p);
    const auto  gap = std::abs(d - op.Radius()) * scale;
    if (gap <= kMaskOverlayHandleRadiusLogicalPx && gap < nearest) return {selected_, Drag::Resize};
  }
  return result;
}

int EditorRepairControls::pointerShape() const {
  const auto action = drag_ == Drag::None ? hover_action_ : drag_;
  if (action == Drag::Resize) return Qt::SizeHorCursor;
  if (action == Drag::Target || action == Drag::Source) return Qt::SizeAllCursor;
  return Qt::BlankCursor;
}

void EditorRepairControls::selectAt(QPointF point) {
  const auto hit = HitTest(mapping_(), point);
  if (hit.action == Drag::Target) select(hit.row);
}

void EditorRepairControls::hover(QPointF point) {
  cursor_ = point;
  if (active() && drag_ == Drag::None) Draw();
}
void EditorRepairControls::press(QPointF point, bool manual) {
  if (!active() || drag_ != Drag::None) return;
  if (manual || picking_) {
    sourceAt(point);
    return;
  }
  if (failed()) return;
  const auto view = mapping_();
  const auto p    = MaskEditGeometry::MapItemToReference(view, point, false);
  if (!p) return;
  press_view_ = MaskEditGeometry::Identity(view);
  start_      = p->reference_pixels;
  delta_      = {};
  cursor_     = point;
  preview_       = -1;
  const auto hit = HitTest(view, point);
  if (hit.action != Drag::None) {
    selected_      = hit.row;
    drag_          = hit.action;
    resize_radius_ = qRound(Rows()[selected_].Radius());
    Draw();
    emit changed();
    return;
  }
  drag_    = Drag::Paint;
  outside_ = false;
  sampler_.BeginStroke(BrushStrokeMode::Paint, start_, {}, float(radius_), 1, 1);
  Draw();
}
void EditorRepairControls::move(QPointF point, bool release) {
  if (drag_ == Drag::None) return;
  const auto view = mapping_();
  if (MaskEditGeometry::MappingChanged(press_view_, MaskEditGeometry::Identity(view)))
    return cancelInput();
  cursor_      = point;
  const auto p = MaskEditGeometry::MapItemToReference(view, point, false);
  if (drag_ == Drag::Paint) {
    if (p) {
      if (outside_)
        sampler_.ResumeReference(p->reference_pixels);
      else
        sampler_.AppendReference(p->reference_pixels);
    }
    outside_ = !p;
    if (release) {
      auto samples  = sampler_.FinishStroke();
      auto draft    = std::make_shared<RepairDraft>();
      draft->id     = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
      draft->radius = samples.front().radius;
      draft->path.reserve(samples.size());
      for (auto& d : samples) draft->path.push_back({d.local_x, d.local_y});
      drag_ = Drag::None;
      Send({Kind::Spot, {}, std::move(draft)});
      return;
    }
  } else {
    if (p) delta_ = {p->reference_pixels.x - start_.x, p->reference_pixels.y - start_.y};
    if (p && drag_ == Drag::Resize && selected_ >= 0)
      resize_radius_ = std::clamp(
          qRound(DistanceToPath(Rows()[selected_].Target(), p->reference_pixels)), 1, 128);
    if (release) {
      if (p && selected_ >= 0 && delta_ != Vector2{}) {
        const auto& op     = Rows()[selected_];
        auto        source = op.Source();
        if (drag_ == Drag::Source) {
          source.x += delta_.x;
          source.y += delta_.y;
        }
        Replace(selected_, source, drag_ == Drag::Target ? delta_ : Vector2{}, op.Mode(),
                op.Enabled(),
                drag_ == Drag::Resize ? std::optional<float>(resize_radius_) : std::nullopt);
      }
      drag_ = Drag::None;
    }
  }
  Draw();
}
void EditorRepairControls::cancelInput() {
  drag_    = Drag::None;
  picking_ = false;
  sampler_.CancelStroke();
  Draw();
  emit changed();
}

/// Reuse the retained overlay strokes for discs and the round outline of a sampled path.
void EditorRepairControls::Draw() {
  MaskOverlayDisplay display;
  if (!active()) {
    if (overlay_) overlay_->setRepairOverlayDisplay({});
    return;
  }
  const auto view    = mapping_();
  const auto project = [&](Vector2 p) { return MaskEditGeometry::MapReferenceToItem(view, p); };
  const auto scale   = [&](Vector2 p, float radius) {
    const auto center = project(p), edge = project({p.x + radius, p.y});
    return center && edge ? QLineF(*center, *edge).length() : 0.;
  };
  display.mode        = MaskOverlayMode::Existing;
  display.source_kind = MaskOverlaySourceKind::Repair;
  if (overlay_) display.clip_rect = overlay_->boundingRect();
  const auto outline = [&](const QPainterPath& shape, bool dashed) {
    for (const auto& polygon : shape.toSubpathPolygons())
      display.selected_contours.push_back({{polygon.begin(), polygon.end()}, dashed});
  };
  const int  shown = preview_ >= 0 ? preview_ : selected_;
  const auto draw = [&](auto samples, float radius, auto pos, std::optional<Vector2> source) {
    if (samples.empty()) return;
    auto p      = pos(samples.front());
    auto center = project(p);
    if (!center) return;
    if (shown == selected_ || notice_.draft) target_ = *center;
    const auto   r = scale(p, radius);
    QPainterPath path;
    path.moveTo(*center);
    for (const auto& d : samples)
      if (auto q = project(pos(d))) path.lineTo(*q);
    QPainterPath shape;
    if (path.isEmpty())
      shape.addEllipse(*center, r, r);
    else {
      QPainterPathStroker pen;
      pen.setWidth(2 * r);
      pen.setJoinStyle(Qt::RoundJoin);
      pen.setCapStyle(Qt::RoundCap);
      shape = pen.createStroke(path);
    }
    outline(shape, false);
    using Id = MaskOverlayHandleId;
    display.handles.push_back({Id::RepairTarget, *center});
    if (source) {
      auto item = project(*source);
      if (!item) return;
      display.handles.push_back({Id::RepairSource, *item, MaskOverlayHandleShape::Ring});
      outline(shape.translated(*item - *center), true);
      QLineF line(*center, *item);
      if (line.length() > 2 * r) {
        auto inset = r / line.length();
        display.selected_guides.push_back({Id::None, line.pointAt(inset), line.pointAt(1 - inset)});
      }
    }
  };
  if (sampler_.IsOpen()) {
    auto samples = sampler_.DraftSamples();
    draw(samples, samples.front().radius, [](auto d) { return Vector2{d.local_x, d.local_y}; }, {});
  } else if (notice_.draft) {
    draw(std::span(notice_.draft->path), notice_.draft->radius, [](Vector2 p) { return p; }, {});
  } else if (shown >= 0) {
    const auto& op     = Rows()[shown];
    auto        source = op.Source();
    if (drag_ == Drag::Source) {
      source.x += delta_.x;
      source.y += delta_.y;
    }
    draw(
        op.Target(), resizing() ? float(resizing()) : op.Radius(),
        [&](Vector2 p) {
          if (drag_ == Drag::Target) {
            p.x += delta_.x;
            p.y += delta_.y;
          }
          return p;
        },
        source);
  }
  nearby_       = -1;
  hover_action_ = Drag::None;
  if (cursor_ && drag_ == Drag::None && cursor_->x() >= 0 && cursor_->y() >= 0) {
    const auto hit = HitTest(view, *cursor_);
    nearby_        = hit.row;
    hover_action_  = hit.action;
    if (nearby_ >= 0 && nearby_ != shown) {
      if (auto pos = project(Rows()[nearby_].Target().front()))
        display.handles.push_back({MaskOverlayHandleId::RepairTarget, *pos});
    }
  }
  // A zoomed photograph can extend past the viewport, including the hover exit point.
  if (hover_action_ == Drag::None && cursor_ && display.clip_rect.contains(*cursor_) &&
      drag_ == Drag::None && (!failed() || picking_)) {
    if (auto sample = MaskEditGeometry::MapItemToReference(view, *cursor_, false)) {
      auto         r = scale(sample->reference_pixels,
                     picking_ ? (notice_.draft ? notice_.draft->radius : Rows()[selected_].Radius())
                                      : float(radius_));
      QPainterPath tip;
      tip.addEllipse(*cursor_, r, r);
      outline(tip, false);
    }
  }
  if (overlay_) overlay_->setRepairOverlayDisplay(std::move(display));
  emit guidesChanged();
}
}  // namespace altraw::ui
