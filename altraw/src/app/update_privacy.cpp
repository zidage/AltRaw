//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/update_privacy.hpp"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QLockFile>
#include <QNetworkRequest>
#include <QSettings>
#include <QUrl>
#include <utility>

namespace altraw {
namespace {

// One value records the notice and both explicit choices together. A missing
// or unrecognized value grants no permission, even on a previously used profile.
constexpr auto kChoice  = "privacy/notice1";
constexpr auto kLastDay = "privacy/lastAttemptUtc";

int            Choice(QSettings& settings) {
  settings.sync();
  bool      ok    = false;
  const int value = settings.value(kChoice).toInt(&ok);
  return settings.status() == QSettings::NoError && ok && value >= 0 && value <= 3 ? value : -1;
}

QDate Today() { return QDateTime::currentDateTimeUtc().date(); }

}  // namespace

UpdatePrivacy::UpdatePrivacy(QString settings_file, QNetworkAccessManager& network)
    : settings_file_(std::move(settings_file)), network_(network) {
  startup_.setSingleShot(true);
  startup_.setInterval(700);
  connect(&startup_, &QTimer::timeout, this, [this] {
    QSettings settings(settings_file_, QSettings::IniFormat);
    const int choice = Choice(settings);
    if (automatic_ && choice >= 0 && (choice & 1)) emit automaticCheckRequested();
  });
}

UpdatePrivacy::~UpdatePrivacy() {
  if (report_) report_->abort();
}

void UpdatePrivacy::Start() {
  if (started_) return;
  started_ = true;
  QSettings settings(settings_file_, QSettings::IniFormat);
  const int choice = Choice(settings);
  needs_choice_    = choice < 0;
  automatic_       = !needs_choice_ && (choice & 1);
  statistics_      = !needs_choice_ && (choice & 2);
  emit changed();
  if (automatic_) startup_.start();
  if (statistics_) ReportActivity(Today());
}

bool UpdatePrivacy::Save(bool automatic, bool statistics) {
  if (!started_ || !QDir().mkpath(QFileInfo(settings_file_).absolutePath())) return false;
  {
    QLockFile lock(settings_file_ + ".write");
    if (!lock.tryLock(100)) return false;
    QSettings settings(settings_file_, QSettings::IniFormat);
    settings.setValue(kChoice, (automatic ? 1 : 0) | (statistics ? 2 : 0));
    settings.sync();
    if (settings.status() != QSettings::NoError) return false;
  }

  const bool first_choice = needs_choice_;
  const bool opt_in       = statistics && !statistics_;
  needs_choice_           = false;
  automatic_              = automatic;
  statistics_             = statistics;
  if (!automatic_) startup_.stop();
  if (first_choice && automatic_) startup_.start();
  if (!statistics_ && report_) report_->abort();
  emit changed();
  if (opt_in) ReportActivity(Today());
  return true;
}

void UpdatePrivacy::ReportActivity(QDate today) {
  if (!statistics_ || !today.isValid() || report_) return;

  // Two desktop instances can open the same profile before either POST finishes.
  // Reserve the UTC day on disk before sending. A lost response must not cause
  // the next start to increment a counter again.
  QLockFile lock(settings_file_ + ".write");
  if (!lock.tryLock(100)) {
    qWarning("Could not lock AltRaw usage preferences");
    return;
  }
  QSettings settings(settings_file_, QSettings::IniFormat);
  const int choice = Choice(settings);
  if (choice < 0 || !(choice & 2)) return;
  const auto last = QDate::fromString(settings.value(kLastDay).toString(), Qt::ISODate);
  if (last.isValid() && last >= today) return;

  QByteArray body = R"({"daily":true)";
  if (!last.isValid() || last < today.addDays(1 - today.dayOfWeek())) body += R"(,"weekly":true)";
  if (!last.isValid() || last.year() != today.year() || last.month() != today.month()) {
    body += R"(,"monthly":true)";
  }
  body += '}';
  settings.setValue(kLastDay, today.toString(Qt::ISODate));
  settings.sync();
  if (settings.status() != QSettings::NoError) {
    qWarning("Could not save the AltRaw usage reporting date");
    return;
  }

  QNetworkRequest request(QUrl(QStringLiteral("https://metrics.aoraw.org/v1/active")));
  request.setHeader(QNetworkRequest::ContentLengthHeader, body.size());
  request.setRawHeader("Content-Type", "application/json");
  request.setRawHeader("User-Agent", "AltRaw");
  request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
  request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
  request.setAttribute(QNetworkRequest::AuthenticationReuseAttribute, QNetworkRequest::Manual);
  request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                       QNetworkRequest::ManualRedirectPolicy);
  request.setTransferTimeout(10000);
  auto* reply = network_.post(request, body);
  report_     = reply;
  connect(reply, &QNetworkReply::finished, this, [this, reply] {
    report_.clear();
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (reply->error() != QNetworkReply::OperationCanceledError &&
        (status != 204 || reply->error() != QNetworkReply::NoError)) {
      qWarning("AltRaw usage count failed (HTTP %d, network error %d)", status,
               int(reply->error()));
    }
    reply->deleteLater();
  });
}

}  // namespace altraw
