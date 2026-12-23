//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <QDate>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>

namespace altraw {

// Only the desktop entry point starts network activity. Constructing the module
// for headless use or for a QML test must not read or change the user's choices.
class UpdatePrivacy final : public QObject {
  Q_OBJECT
  Q_PROPERTY(bool needsChoice READ needs_choice NOTIFY changed)
  Q_PROPERTY(bool automaticChecks READ automatic_checks NOTIFY changed)
  Q_PROPERTY(bool usageStatistics READ usage_statistics NOTIFY changed)

 public:
  UpdatePrivacy(QString settings_file, QNetworkAccessManager& network);
  ~UpdatePrivacy() override;

  void             Start();
  void             ReportActivity(QDate today);
  Q_INVOKABLE bool Save(bool automatic, bool statistics);

  bool             needs_choice() const { return needs_choice_; }
  bool             automatic_checks() const { return automatic_; }
  bool             usage_statistics() const { return statistics_; }

 signals:
  void changed();
  void automaticCheckRequested();

 private:
  QString                 settings_file_;
  QNetworkAccessManager&  network_;
  QPointer<QNetworkReply> report_;
  QTimer                  startup_;
  bool                    started_      = false;
  bool                    needs_choice_ = false;
  bool                    automatic_    = false;
  bool                    statistics_   = false;
};

}  // namespace altraw
