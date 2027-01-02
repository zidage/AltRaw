//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <QAbstractListModel>
#include <QPointer>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "app/editor_repair_input.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/mask/brush_canonical_sampler.hpp"
#include "ui/edit_viewer/mask_edit_geometry.hpp"
#include "ui/editor_rhi/editor_overlay_item.hpp"

namespace altraw::ui {
/// GUI owner of pointer input and selection. Rows borrow the immutable published photo
/// until the next owner notification. No row owns a second copy of the saved repairs.
class EditorRepairControls final : public QAbstractListModel {
  Q_OBJECT
  Q_PROPERTY(int count READ count NOTIFY changed)
  Q_PROPERTY(bool picking READ picking NOTIFY changed)
  Q_PROPERTY(bool active READ active NOTIFY changed)
  Q_PROPERTY(int radius READ radius WRITE setRadius NOTIFY changed)
  Q_PROPERTY(int selected READ selected NOTIFY changed)
  Q_PROPERTY(bool waiting READ waiting NOTIFY changed)
  Q_PROPERTY(bool failed READ failed NOTIFY changed)
  Q_PROPERTY(QString error READ error NOTIFY changed)
  Q_PROPERTY(QPointF target READ target NOTIFY guidesChanged)
  Q_PROPERTY(int nearby READ nearby NOTIFY guidesChanged)
  Q_PROPERTY(int resizing READ resizing NOTIFY guidesChanged)
  Q_PROPERTY(int pointerShape READ pointerShape NOTIFY guidesChanged)
  Q_PROPERTY(bool clone READ clone NOTIFY changed)
  Q_PROPERTY(bool enabledRepair READ enabledRepair NOTIFY changed)
 public:
  using Submit  = std::function<EditorSessionResult(EditorRepairInput)>;
  using Photo   = std::function<std::shared_ptr<const PipelineDocument>()>;
  using Mapping = std::function<MaskEditViewMapping()>;
  EditorRepairControls(Submit submit, Photo photo, Mapping mapping, QObject* parent = nullptr);
  int                    rowCount(const QModelIndex& parent = {}) const override;
  QVariant               data(const QModelIndex& index, int role) const override;
  QHash<int, QByteArray> roleNames() const override;
  int                    count() const { return rowCount(); }
  bool                   picking() const { return picking_; }
  bool                   active() const { return notice_.open; }
  int                    radius() const { return radius_; }
  int                    selected() const { return selected_; }
  bool                   waiting() const { return notice_.waiting; }
  bool                   failed() const { return waiting() && !notice_.error.empty(); }
  QString                error() const { return QString::fromStdString(notice_.error); }
  QPointF                target() const { return target_; }
  int                    nearby() const { return nearby_; }
  int                    resizing() const { return drag_ == Drag::Resize ? resize_radius_ : 0; }
  int                    pointerShape() const;
  bool                   clone() const;
  bool                   enabledRepair() const;

  /// Open the current photo. Only the session owner can confirm entry or exit.
  Q_INVOKABLE void       open(uint element, uint image);
  Q_INVOKABLE void       finish();
  Q_INVOKABLE void       escape();
  Q_INVOKABLE void       setRadius(int pixels);
  Q_INVOKABLE void       select(int index);
  /// Highlight a list row on the photograph without moving the view or changing selection.
  Q_INVOKABLE void       previewRow(int index, bool hovered);
  Q_INVOKABLE void       selectAt(QPointF point);
  Q_INVOKABLE void       toggle(int index);
  Q_INVOKABLE void       remove(int index);
  Q_INVOKABLE void       setClone(bool clone);
  Q_INVOKABLE void       findSource();
  Q_INVOKABLE void       discard();
  Q_INVOKABLE void       pickSource();
  Q_INVOKABLE void       nudgeSource(const QString& direction);
  Q_INVOKABLE void       confirmSource();
  Q_INVOKABLE void       sourceAt(QPointF point);
  Q_INVOKABLE void       bindOverlay(QObject* overlay);
  /// Coordinates are logical pixels of the viewport item. Capture the radius at press.
  Q_INVOKABLE void       press(QPointF point, bool manual);
  Q_INVOKABLE void       move(QPointF point, bool release);
  Q_INVOKABLE void       hover(QPointF point);
  Q_INVOKABLE void       cancelInput();
 signals:
  void changed();
  void guidesChanged();
  void closed();
  void menuRequested(QPointF scenePoint);
  void centerRequested(QPointF uv);
  void refused(QString reason);

 private:
  using Kind = EditorRepairInput::Kind;
  enum class Drag { None, Paint, Source, Target, Resize };
  struct Hit {
    int  row    = -1;
    Drag action = Drag::None;
  };
  auto    HitTest(const MaskEditViewMapping& view, QPointF point) const -> Hit;
  void    Observe(RepairNotice notice);
  void    Send(EditorRepairInput input);
  void    Draw();
  void    Place(int row, const RepairOperation* old, std::string id, std::vector<Vector2> path,
                float radius, Vector2 source, RepairMode mode, bool enabled);
  void    Replace(int row, Vector2 source, Vector2 delta, RepairMode mode, bool enabled,
                  std::optional<float> radius = {});
  auto    Rows() const -> std::span<const RepairOperation>;
  Submit  submit_;
  Photo   photo_;
  Mapping mapping_;
  QPointer<editor_rhi::EditorOverlayItem> overlay_;
  EditorSessionIdentity                   image_;
  RepairNotice                            notice_;
  std::shared_ptr<const PipelineDocument> document_;
  BrushCanonicalSampler                   sampler_;
  MaskEditMappingIdentity                 press_view_;
  Drag                                    drag_ = Drag::None;
  Drag                                    hover_action_ = Drag::None;
  int                                     preview_ = -1, nearby_ = -1, resize_radius_ = 0;
  Vector2                                 start_{}, delta_{};
  bool                                    outside_ = false, picking_ = false, opening_ = false;
  int                                     selected_ = -1, radius_ = 24;
  QPointF                                 target_;
  std::optional<QPointF>                  cursor_;
};
}  // namespace altraw::ui
