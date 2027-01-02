//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "ui/alcedo_main/album_backend/editor_brush_controls.hpp"

#include <QGuiApplication>
#include <QKeyEvent>
#include <QLineF>
#include <QSettings>
#include <algorithm>
#include <cmath>
#include <utility>

#include "edit/mask/ai_mask_recipe.hpp"
#include "edit/mask/brush_placement.hpp"
#include "edit/mask/brush_raster_encoding.hpp"

namespace altraw::ui {
using Command = EditorMaskCreationCommandKind;
using Kind    = BrushInput::Kind;

namespace {
constexpr auto kDiameterKey = "editor/brushDiameterPx";
constexpr auto kHardnessKey = "editor/brushHardnessPercent";
constexpr auto kFeatherKey  = "editor/brushFeatherPx";
}  // namespace

EditorBrushControls::EditorBrushControls(Mapping mapping, Submit submit, Edit edit, QObject* parent)
    : QObject(parent),
      mapping_(std::move(mapping)),
      submit_(std::move(submit)),
      edit_(std::move(edit)) {}

void EditorBrushControls::Activate(EditorSessionIdentity image, NodeId grade, MaskId mask,
                                   float feather) {
  const bool new_target =
      image_.image_id != image.image_id || grade_ != grade || (selected() && mask_ != mask);
  if (new_target) {
    cancelInput();
    mode_ = Action::Paint;
    error_.clear();
    retry_ = false;
  }
  image_ = image;
  grade_ = std::move(grade);
  mask_  = std::move(mask);
  if (action_ != Action::Feather) {
    // Selecting a saved mask loads its own value without changing the next mask's default.
    feather_ = selected() ? feather
                          : std::clamp(QSettings{}.value(kFeatherKey, 0).toDouble(), 0.,
                                       double(kAiMaskMaximumFeatherPx));
  }
  MappingChanged();
  emit changed();
}

void EditorBrushControls::Deactivate() {
  cancelInput();
  ResetKeys();
  grade_     = {};
  mask_      = {};
  reference_ = {};
  diameter_  = 0;
  strength_  = 100;
  help_      = false;
  radius_    = 0;
  emit cursorChanged();
}

void EditorBrushControls::MappingChanged() {
  if (grade_.Empty()) return;
  const auto view = mapping_();
  if (busy() && action_ != Action::Feather &&
      MaskEditGeometry::MappingChanged(press_mapping_, MaskEditGeometry::Identity(view)))
    cancelInput();
  const auto extent = view.geometry.full_reference_extent;
  if (!extent.Empty() && (extent.width != reference_.width || extent.height != reference_.height)) {
    reference_ = extent;
    hardness_  = std::clamp(QSettings{}.value(kHardnessKey, 100).toInt(), 0, 100);
    diameter_  = std::clamp(QSettings{}.value(kDiameterKey, defaultDiameter()).toDouble(), 1.,
                            maximumDiameter());
    emit changed();
  }
  UpdateCursor();
}

auto EditorBrushControls::defaultDiameter() const -> qreal {
  return std::max(1., std::round(2. * DefaultBrushRadiusReferencePixels(reference_)));
}

auto EditorBrushControls::maximumDiameter() const -> qreal {
  return std::max(1., double(std::min(reference_.width, reference_.height)));
}

void EditorBrushControls::setDiameter(qreal value) {
  if (!std::isfinite(value) || (busy() && action_ != Action::Size)) return;
  diameter_ = std::clamp(std::round(value), 1., maximumDiameter());
  if (action_ != Action::Size) QSettings{}.setValue(kDiameterKey, diameter_);
  UpdateCursor();
  emit changed();
}

void EditorBrushControls::setHardness(qreal value) {
  if (busy() || !std::isfinite(value)) return;
  const auto percent = std::clamp(std::round(value), 0., 100.);
  if (percent == hardness_) return;
  hardness_ = percent;
  QSettings{}.setValue(kHardnessKey, hardness_);
  emit changed();
}

void EditorBrushControls::setStrength(qreal value) {
  if (busy() || !std::isfinite(value)) return;
  strength_ = std::clamp(value, 1., 100.);
  emit changed();
}

void EditorBrushControls::setHelpOpen(bool open) {
  if (help_ == open) return;
  help_ = open;
  emit changed();
}

auto EditorBrushControls::EffectiveAction() const -> Action {
  if (busy() && action_ != Action::Feather) return action_;
  if (mode_ != Action::Move && (modifiers_ & size_key_)) return Action::Size;
  if (selected() && (modifiers_ & erase_key_)) return Action::Erase;
  return mode_;
}

auto EditorBrushControls::sizing() const -> bool { return EffectiveAction() == Action::Size; }

auto EditorBrushControls::temporaryErase() const -> bool {
  return busy() ? temporary_ : selected() && (modifiers_ & erase_key_) && !sizing();
}

auto EditorBrushControls::mode() const -> QString {
  auto effective = EffectiveAction();
  if (effective == Action::Size) effective = mode_;
  if (effective == Action::Move) return QStringLiteral("move");
  if (effective == Action::Erase) return QStringLiteral("erase");
  return QStringLiteral("paint");
}

void EditorBrushControls::UsePaintTip(qreal hardness, qreal flow) {
  if (busy() || !selected() || !std::isfinite(hardness) || !std::isfinite(flow)) return;
  hardness_ = std::clamp(std::round(hardness), 0., 100.);
  strength_ = std::clamp(flow, 1., 100.);
  setMode("paint");
}

void EditorBrushControls::setMode(const QString& mode) {
  if (busy() || (mode != "paint" && !selected())) return;
  if (mode == "paint")
    mode_ = Action::Paint;
  else if (mode == "erase")
    mode_ = Action::Erase;
  else if (mode == "move")
    mode_ = Action::Move;
  else
    return;
  UpdateCursor();
  emit changed();
}

void EditorBrushControls::Hover(QPointF point) {
  if (busy()) return;
  center_ = point;
  UpdateCursor();
}

/// Project a radius through the same inverse crop, rotation and DPR mapping as the dabs.
void EditorBrushControls::UpdateCursor() {
  radius_ = outer_radius_ = 0;
  const auto view         = mapping_();
  if (!pan() && EffectiveAction() != Action::Move && !grade_.Empty()) {
    if (const auto sample = MaskEditGeometry::MapItemToReference(view, center_, false)) {
      auto edge = sample->reference_pixels;
      edge.x += float(diameter_ / 2);
      if (auto item = MaskEditGeometry::MapReferenceToItem(view, edge)) {
        radius_             = QLineF(center_, *item).length();
        const auto   raster = CanonicalBrushRasterExtent(reference_);
        const double sigma  = feather_ * reference_.width / raster.width;
        outer_radius_       = radius_ * (1 + 4 * sigma / diameter_);
      }
    }
  }
  emit cursorChanged();
}

void EditorBrushControls::Observe(const EditorSessionResult& result) {
  if (result.identity.image_id != image_.image_id || !result.brush_input_rejected) return;
  error_  = QString::fromStdString(result.message);
  retry_  = result.brush_retry_available;
  action_ = Action::None;
  emit changed();
}

bool EditorBrushControls::Send(Kind kind, Vector2 point) {
  BrushInput input{kind, image_, grade_, {}, reference_, point};
  if (selected()) input.mask = mask_;
  input.mode        = action_ == Action::Erase ? BrushStrokeMode::Erase : BrushStrokeMode::Paint;
  input.radius      = float(diameter_ / 2);
  input.hardness        = float(hardness_ / 100);
  input.strength    = float(strength_ / 100);
  input.initial_feather = float(feather_);
  const auto result = submit_(std::move(input));
  if (result.kind == EditorSessionResultKind::Accepted) return true;
  error_  = QString::fromStdString(result.message);
  retry_  = result.brush_retry_available;
  action_ = Action::None;
  emit changed();
  return false;
}

void EditorBrushControls::resolveFailure(bool retry) {
  if (!retry_) return;
  if (!Send(retry ? Kind::Retry : Kind::DiscardFailed)) return;
  error_.clear();
  retry_ = false;
  emit changed();
}

/// Move and Feather edit only the source fields. They use the ordinary mask drag transaction.
bool EditorBrushControls::Transform(Command kind, Vector2 point) {
  EditorMaskCreationCommand command;
  command.kind                    = kind;
  command.node_id                 = grade_;
  command.mask_id                 = mask_;
  command.source_kind             = MaskSourceKind::Brush;
  command.identity                = pointer_;
  command.handle                  = action_ == Action::Move ? AnalyticMaskHandle::BrushPlacement
                                                            : AnalyticMaskHandle::BrushFeather;
  command.sample.reference_pixels = point;
  command.sample.brush_view_extent = reference_;
  command.sample.brush_feather_px = float(feather_);
  if (edit_(std::move(command))) return true;
  error_  = tr("Cannot edit this Brush mask.");
  action_ = Action::None;
  emit changed();
  return false;
}

void EditorBrushControls::beginFeather() {
  if (grade_.Empty() || busy() || retry_) return;
  action_        = Action::Feather;
  initial_value_ = feather_;
  if (!selected()) return;
  ++pointer_.sequence_id;
  Transform(Command::BeginMove);
}

void EditorBrushControls::updateFeather(qreal value) {
  if (action_ != Action::Feather || !std::isfinite(value)) return;
  feather_ = std::clamp(value, 0., double(kAiMaskMaximumFeatherPx));
  if (selected()) Transform(Command::Append);
  UpdateCursor();
  emit changed();
}

void EditorBrushControls::finishFeather() {
  if (action_ != Action::Feather) return;
  QSettings{}.setValue(kFeatherKey, feather_);
  FinishTransform();
}

void EditorBrushControls::FinishTransform() {
  if (selected()) Transform(Command::Finish);
  action_ = Action::None;
  UpdateCursor();
  emit changed();
}

void EditorBrushControls::step(bool adjust_hardness, int direction) {
  if (busy() || mode_ == Action::Move) return;
  if (adjust_hardness) {
    setHardness(hardness_ + 5 * direction);
  } else {
    setDiameter(diameter_ + direction * std::max(1., std::round(diameter_ * .1)));
  }
}

bool EditorBrushControls::Press(QPointF point) {
  if (pan()) return false;
  if (busy() || retry_ || grade_.Empty()) return true;
  const auto view   = mapping_();
  const auto sample = MaskEditGeometry::MapItemToReference(view, point, false);
  if (!sample || (!selected() && (modifiers_ & erase_key_) && !sizing())) return true;
  error_.clear();
  press_mapping_ = MaskEditGeometry::Identity(view);
  center_        = point;
  last_point_    = sample->reference_pixels;
  outside_       = false;
  temporary_     = temporaryErase();
  action_        = EffectiveAction();
  if (action_ == Action::Size) {
    initial_value_ = diameter_;
  } else if (action_ == Action::Move) {
    ++pointer_.sequence_id;
    Transform(Command::BeginMove, last_point_);
  } else {
    Send(Kind::BeginSelected, last_point_);
  }
  UpdateCursor();
  emit changed();
  return true;
}

void EditorBrushControls::Move(QPointF point, bool release) {
  if (!busy() || action_ == Action::Feather) return;
  const auto view = mapping_();
  if (MaskEditGeometry::MappingChanged(press_mapping_, MaskEditGeometry::Identity(view)))
    return cancelInput();
  if (action_ == Action::Size) {
    // A fixed logical distance doubles the diameter at every zoom and display scale.
    setDiameter(initial_value_ * std::exp2(std::clamp((point.x() - center_.x()) / 86., -20., 20.)));
  } else {
    center_           = point;
    const auto sample = MaskEditGeometry::MapItemToReference(view, point, true);
    if (!sample) return cancelInput();
    if (action_ == Action::Move) {
      if (!Transform(Command::Append, sample->reference_pixels)) return;
      if (release) return FinishTransform();
    } else {
      if (sample->inside_photograph) {
        if (outside_ && !Send(Kind::Resume, sample->reference_pixels))
          return;
        else if (!outside_ && !release && last_point_ != sample->reference_pixels &&
                 !Send(Kind::Append, sample->reference_pixels))
          return;
        last_point_ = sample->reference_pixels;
      }
      outside_ = !sample->inside_photograph;
      if (release) Send(Kind::Finish, last_point_);
    }
  }
  if (release) {
    if (action_ == Action::Size) QSettings{}.setValue(kDiameterKey, diameter_);
    action_ = Action::None;
    emit changed();
  }
  UpdateCursor();
}

void EditorBrushControls::cancelInput() {
  if (!busy()) return;
  if (action_ == Action::Move || action_ == Action::Feather) {
    if (action_ == Action::Feather) feather_ = initial_value_;
    if (selected()) Transform(Command::Cancel);
  } else if (action_ == Action::Size) {
    diameter_ = initial_value_;
  } else {
    Send(Kind::Cancel);
  }
  action_ = Action::None;
  UpdateCursor();
  emit changed();
}

void EditorBrushControls::bindWindow(QObject* window) {
  if (window_ == window) return;
  if (window_) {
    window_->removeEventFilter(this);
    cancelInput();
  }
  ResetKeys();
  window_ = window;
  if (window_) window_->installEventFilter(this);
}

void EditorBrushControls::setModifierKeys(int size_key, int erase_key) {
  size_key_  = size_key;
  erase_key_ = erase_key;
  UpdateCursor();
  emit changed();
}

void EditorBrushControls::setModifiers(int modifiers) {
  if (modifiers_ == modifiers) return;
  modifiers_ = modifiers;
  UpdateCursor();
  emit changed();
}

void EditorBrushControls::ResetKeys() {
  space_     = false;
  modifiers_ = 0;
  UpdateCursor();
  emit changed();
}

bool EditorBrushControls::eventFilter(QObject* watched, QEvent* event) {
  if (watched != window_ || grade_.Empty()) return false;
  if (event->type() == QEvent::WindowDeactivate || event->type() == QEvent::Hide) {
    ResetKeys();
    cancelInput();
    return false;
  }
  if (event->type() != QEvent::KeyPress && event->type() != QEvent::KeyRelease) return false;
  const auto* key   = static_cast<QKeyEvent*>(event);
  const bool  down  = event->type() == QEvent::KeyPress;
  auto*       focus = QGuiApplication::focusObject();
  if (focus && focus->property("readOnly").isValid() && down) return false;
  if (key->key() == Qt::Key_Space && !key->isAutoRepeat()) {
    space_ = down;
    UpdateCursor();
    emit changed();
    return true;
  }
  // A modifier's own event can describe the state before that key changed. Update the
  // stationary cursor too, without waiting for another pointer event.
  auto modifiers = key->modifiers();
  switch (key->key()) {
    case Qt::Key_Alt:
      modifiers.setFlag(Qt::AltModifier, down);
      break;
    case Qt::Key_Control:
      modifiers.setFlag(Qt::ControlModifier, down);
      break;
    case Qt::Key_Shift:
      modifiers.setFlag(Qt::ShiftModifier, down);
      break;
    case Qt::Key_Meta:
      modifiers.setFlag(Qt::MetaModifier, down);
      break;
    default:
      break;
  }
  setModifiers(int(modifiers));
  return false;
}
}  // namespace altraw::ui
