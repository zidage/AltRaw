//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once
#include <QJsonObject>
#include <QObject>
#include <QProcess>
#include <QTemporaryDir>
#include <functional>

namespace altraw {
/// One isolated private interpreter. Set callbacks before Start on the session thread.
class ExtensionProcess final : public QObject {
 public:
  explicit ExtensionProcess(QObject* parent = nullptr);
  ~ExtensionProcess() override;
  /// Stage verified bytes in a private directory and start asynchronously.
  void        Start(const QByteArray& source, const QJsonObject& request);
  /// Answer one ordered SDK call.
  void        Send(const QJsonObject& message);
  /// Refuse further requests and kill the process. Ended becomes true after reaping.
  void        Stop(const QString& reason);
  bool        Ended() const { return ended_; }
  QString     Failure() const { return failure_; }
  QJsonObject Terminal() const { return terminal_; }
  std::function<void(const QJsonObject&)> dispatch;
  std::function<void(const QString&)>     diagnostic;

 private:
  void          Read();
  void          Diagnostics();
  QTemporaryDir dir_;
  QProcess      process_;
  QByteArray    buffer_;
  QJsonObject   terminal_;
  QString       failure_;
  int           sequence_  = 0;
  qsizetype     remaining_ = 65536;
  bool          ended_ = false, pending_ = false;
};
}  // namespace altraw
