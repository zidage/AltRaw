//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <QObject>
#include <QProcess>
#include <QString>
#include <QTemporaryDir>
#include <QTimer>
#include <memory>

namespace altraw {

/// Owns the application pip preference and one explicit, asynchronous mirror check.
/// Use on the application thread. Construction does no I/O with the interpreter or mirror.
class PythonActionsRuntime final : public QObject {
  Q_OBJECT
  Q_PROPERTY(bool checking READ checking NOTIFY changed)
  Q_PROPERTY(bool verified READ verified NOTIFY changed)
  Q_PROPERTY(QString error READ error NOTIFY changed)
  Q_PROPERTY(QString defaultIndex READ defaultIndex CONSTANT)

 public:
  explicit PythonActionsRuntime(QObject* parent = nullptr);
  ~PythonActionsRuntime() override;

  /// Absolute executable in this install. Never resolve Python from the environment.
  static auto         Interpreter() -> QString;
  static auto         defaultIndex() -> QString;
  /// Read the application preference, including edits from another window.
  Q_INVOKABLE QString savedIndex() const;
  /// Reject invalid input before touching the saved URL. The default removes the override.
  Q_INVOKABLE bool    saveIndex(const QString& url);
  /// Download the locked wheels for the saved URL. Refuse concurrent checks.
  Q_INVOKABLE void    check();

  auto                checking() const -> bool { return temporary_ != nullptr; }
  auto                verified() const -> bool { return verified_; }
  auto                error() const -> QString { return error_; }

 signals:
  void changed();

 private:
  void                           DownloadWheel();
  void                           Finish(QString error);

  std::unique_ptr<QTemporaryDir> temporary_;
  QProcess                       process_;
  QTimer                         deadline_;
  QString                        index_;
  QString                        error_;
  int                            wheel_    = 0;
  bool                           verified_ = false;
};
}  // namespace altraw
