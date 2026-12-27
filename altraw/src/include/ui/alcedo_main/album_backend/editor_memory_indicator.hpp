//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantMap>
#include <functional>
#include <memory>
#include <optional>

#include "app/render_memory_service.hpp"
#include "edit/runtime/frame_memory_usage.hpp"
#include "ui/alcedo_main/album_backend/background_task_controller.hpp"
#include "ui/alcedo_main/album_backend/editor_session_controller.hpp"
#include "ui/alcedo_main/album_backend/editor_session_render_scheduler_port.hpp"
#include "ui/alcedo_main/album_backend/workspace_router.hpp"

namespace altraw::ui {
/// GUI owner of the last accepted inspection. Workers post values and never wait for the GUI.
class EditorMemoryIndicator final : public QObject {
  Q_OBJECT
  Q_PROPERTY(int severity READ Severity NOTIFY Changed)
  Q_PROPERTY(QString reason READ Reason NOTIFY Changed)
  Q_PROPERTY(QVariantMap reading READ Reading NOTIFY Changed)
 public:
  using Submit  = std::function<bool(EditorMemoryCompletion)>;
  using Preview = std::shared_ptr<const PipelineGraphSnapshot>;
  explicit EditorMemoryIndicator(Submit submit);
  /// Bind once. Owners outlive inspection and stop publishing at shutdown.
  void             Bind(EditorSessionController& session, EditorSessionRenderSchedulerPort& port,
                        WorkspaceRouter& router, BackgroundTaskController& tasks);
  /// Observe a replacement or settled frame on the GUI thread. An empty key leaves the editor.
  void             Observe(QString key, Preview preview, bool busy, bool ready);
  void             Shutdown();
  /// Discard inspection of the previous swap limit, including an answer still in transit.
  void             SwapLimitChanged();
  /// Opening the readout refreshes it once. Pointer movement does no work.
  Q_INVOKABLE void inspect(bool open);
  int              Severity() const;
  QString          Reason() const;
  QVariantMap      Reading() const;
 signals:
  void Changed();
  void PhotoChanged();

 private:
  void                  Refresh();
  void                  Receive(std::optional<EditorMemoryReport> report);
  void                  Sample();
  Submit                submit_;
  std::function<void()> sync_;
  std::function<std::shared_ptr<const FrameMemoryUsage>()> live_;
  QTimer                                                   settle_, sample_;
  QString                                                  key_;
  std::weak_ptr<const PipelineGraphSnapshot>               preview_;
  std::optional<EditorMemoryReport>                        report_;
  std::uint64_t                                            device_ = 0, swap_ = 0;
  bool ready_ = false, busy_ = false, open_ = false, pending_ = false, again_ = false,
       withdrawn_ = false;
};
}  // namespace altraw::ui
