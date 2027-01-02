//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <QObject>
#include <QPointF>
#include <QPointer>
#include <QString>
#include <functional>
#include <optional>

#include "app/brush_edit_session.hpp"
#include "app/editor_mask_creation_controller.hpp"
#include "ui/edit_viewer/mask_edit_geometry.hpp"

namespace altraw::ui {

/// GUI-thread Brush tool. Only the press chooses the action. Movement and stroke points use
/// the displayed photograph's reference coordinates. The diameter drag uses logical pixels.
class EditorBrushControls final : public QObject {
  Q_OBJECT
  Q_PROPERTY(QString mode READ mode NOTIFY changed)
  Q_PROPERTY(bool sizing READ sizing NOTIFY changed)
  Q_PROPERTY(bool temporaryErase READ temporaryErase NOTIFY changed)
  Q_PROPERTY(bool pan READ pan NOTIFY changed)
  Q_PROPERTY(bool busy READ busy NOTIFY changed)
  Q_PROPERTY(bool selected READ selected NOTIFY changed)
  Q_PROPERTY(qreal diameter READ diameter WRITE setDiameter NOTIFY changed)
  Q_PROPERTY(qreal defaultDiameter READ defaultDiameter NOTIFY changed)
  Q_PROPERTY(qreal maximumDiameter READ maximumDiameter NOTIFY changed)
  Q_PROPERTY(qreal hardness READ hardness WRITE setHardness NOTIFY changed)
  Q_PROPERTY(qreal strength READ strength WRITE setStrength NOTIFY changed)
  Q_PROPERTY(qreal feather READ feather NOTIFY changed)
  Q_PROPERTY(QPointF center READ center NOTIFY cursorChanged)
  Q_PROPERTY(qreal radius READ radius NOTIFY cursorChanged)
  Q_PROPERTY(qreal outerRadius READ outerRadius NOTIFY cursorChanged)
  Q_PROPERTY(QString error READ error NOTIFY changed)
  Q_PROPERTY(bool retryAvailable READ retryAvailable NOTIFY changed)
  Q_PROPERTY(bool helpOpen READ helpOpen WRITE setHelpOpen NOTIFY changed)

 public:
  using Mapping = std::function<MaskEditViewMapping()>;
  using Submit  = std::function<EditorSessionResult(BrushInput)>;
  using Edit    = std::function<bool(EditorMaskCreationCommand)>;
  EditorBrushControls(Mapping mapping, Submit submit, Edit edit, QObject* parent = nullptr);
  /// Selection loads do not submit edits. Publication of the first release keeps the next stroke.
  void             Activate(EditorSessionIdentity image, NodeId grade, MaskId mask, float feather);
  void             Deactivate();
  void             MappingChanged();
  void             Observe(const EditorSessionResult& result);
  void             Hover(QPointF point);
  bool             Press(QPointF point);
  void             Move(QPointF point, bool release);
  Q_INVOKABLE void cancelInput();
  /// Select Paint for this tool session without changing the saved brush preference.
  void             UsePaintTip(qreal hardness, qreal flow);
  Q_INVOKABLE void setMode(const QString& mode);
  Q_INVOKABLE void beginFeather();
  Q_INVOKABLE void updateFeather(qreal value);
  Q_INVOKABLE void finishFeather();
  Q_INVOKABLE void step(bool adjust_hardness, int direction);
  Q_INVOKABLE void resolveFailure(bool retry);
  /// Observe modifier changes only on the window that displays this tool.
  Q_INVOKABLE void bindWindow(QObject* window);
  Q_INVOKABLE void setModifiers(int modifiers);
  Q_INVOKABLE void setModifierKeys(int size_key, int erase_key);

  auto             mode() const -> QString;
  auto             sizing() const -> bool;
  auto             temporaryErase() const -> bool;
  auto             pan() const -> bool { return space_ && !busy(); }
  auto             busy() const -> bool { return action_ != Action::None; }
  auto             selected() const -> bool { return !mask_.Empty(); }
  auto             diameter() const -> qreal { return diameter_; }
  auto             defaultDiameter() const -> qreal;
  auto             maximumDiameter() const -> qreal;
  auto             hardness() const -> qreal { return hardness_; }
  auto             strength() const -> qreal { return strength_; }
  auto             feather() const -> qreal { return feather_; }
  auto             center() const -> QPointF { return center_; }
  auto             radius() const -> qreal { return radius_; }
  auto             outerRadius() const -> qreal { return outer_radius_; }
  auto             error() const -> QString { return error_; }
  auto             retryAvailable() const -> bool { return retry_; }
  auto             helpOpen() const -> bool { return help_; }
  void             setHelpOpen(bool open);
  void             setDiameter(qreal diameter);
  void             setHardness(qreal hardness);
  void             setStrength(qreal strength);

 signals:
  void changed();
  void cursorChanged();

 protected:
  bool eventFilter(QObject* watched, QEvent* event) override;

 private:
  enum class Action { None, Paint, Erase, Size, Move, Feather };
  auto                    EffectiveAction() const -> Action;
  void                    UpdateCursor();
  bool                    Send(BrushInput::Kind kind, Vector2 point = {});
  bool                    Transform(EditorMaskCreationCommandKind kind, Vector2 point = {});
  void                    FinishTransform();
  void                    ResetKeys();

  Mapping                 mapping_;
  Submit                  submit_;
  Edit                    edit_;
  QPointer<QObject>       window_;
  EditorSessionIdentity   image_;
  NodeId                  grade_;
  MaskId                  mask_;
  Action                  mode_      = Action::Paint;
  Action                  action_    = Action::None;
  bool                    temporary_ = false;
  bool                    space_     = false;
  int                     modifiers_ = 0;
  int                     size_key_  = Qt::AltModifier;
  int                     erase_key_ = Qt::ControlModifier;
  bool                    retry_     = false;
  bool                    help_      = false;
  QString                 error_;
  Extent2D                reference_{};
  qreal                   diameter_      = 0;
  qreal                   hardness_      = 100;
  qreal                   strength_      = 100;
  qreal                   feather_       = 0;
  qreal                   initial_value_ = 0;
  QPointF                 center_;
  qreal                   radius_       = 0;
  qreal                   outer_radius_ = 0;
  Vector2                 last_point_{};
  bool                    outside_ = false;
  MaskPointerIdentity     pointer_{3, 1, 0};
  MaskEditMappingIdentity press_mapping_;
};
}  // namespace altraw::ui
