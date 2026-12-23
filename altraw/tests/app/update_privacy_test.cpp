//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/update_privacy.hpp"

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QDateTime>
#include <QEventLoop>
#include <QIODevice>
#include <QLockFile>
#include <QNetworkRequest>
#include <QSettings>
#include <QTemporaryDir>
#include <QTimer>

namespace altraw {
namespace {

class PendingReply final : public QNetworkReply {
 public:
  void finishWithStatus(int status) {
    setAttribute(QNetworkRequest::HttpStatusCodeAttribute, status);
    setFinished(true);
    emit finished();
  }

  void abort() override {
    setError(OperationCanceledError, "Canceled");
    setFinished(true);
    emit finished();
  }
  qint64 readData(char*, qint64) override { return -1; }
};

class CaptureNetwork final : public QNetworkAccessManager {
 public:
  int                    posts = 0;
  QByteArray             body;
  QPointer<PendingReply> pending;

 protected:
  QNetworkReply* createRequest(Operation op, const QNetworkRequest& request,
                               QIODevice* data) override {
    EXPECT_EQ(op, PostOperation);
    EXPECT_EQ(request.url(), QUrl("https://metrics.aoraw.org/v1/active"));
    EXPECT_EQ(request.rawHeader("Content-Type"), "application/json");
    EXPECT_EQ(request.rawHeader("User-Agent"), "AltRaw");
    EXPECT_FALSE(request.hasRawHeader("Cookie"));
    EXPECT_FALSE(request.hasRawHeader("Authorization"));
    EXPECT_FALSE(request.hasRawHeader("Origin"));
    EXPECT_EQ(request.attribute(QNetworkRequest::AuthenticationReuseAttribute).toInt(),
              QNetworkRequest::Manual);
    EXPECT_EQ(request.attribute(QNetworkRequest::CookieSaveControlAttribute).toInt(),
              QNetworkRequest::Manual);
    EXPECT_EQ(request.attribute(QNetworkRequest::RedirectPolicyAttribute).toInt(),
              QNetworkRequest::ManualRedirectPolicy);
    EXPECT_EQ(request.attribute(QNetworkRequest::CookieLoadControlAttribute).toInt(),
              QNetworkRequest::Manual);
    body = data->readAll();
    EXPECT_EQ(request.header(QNetworkRequest::ContentLengthHeader).toLongLong(), body.size());
    ++posts;
    pending = new PendingReply;
    pending->setParent(this);
    return pending;
  }
};

class UpdatePrivacyTest : public testing::Test {
 protected:
  static void SetUpTestSuite() {
    static int              argc   = 1;
    static char             name[] = "UpdatePrivacyTest";
    static char*            argv[] = {name, nullptr};
    static QCoreApplication app(argc, argv);
  }
  void WaitForStartup() {
    QEventLoop loop;
    QTimer::singleShot(850, &loop, &QEventLoop::quit);
    loop.exec();
  }
  QTemporaryDir  dir;
  QString        path = dir.filePath("privacy.ini");
  CaptureNetwork network;
};

TEST_F(UpdatePrivacyTest, FirstStartAndUpgradeWaitForConsentAndRememberBothRefusals) {
  for (const bool existing : {false, true}) {
    const auto file = dir.filePath(existing ? "existing.ini" : "fresh.ini");
    if (existing)
      QSettings(file, QSettings::IniFormat).setValue("updates/stable/highestTrustedSequence", 3021);
    int           checks = 0;
    UpdatePrivacy initial(file, network);
    QObject::connect(&initial, &UpdatePrivacy::automaticCheckRequested, [&] { ++checks; });
    initial.Start();
    EXPECT_TRUE(initial.needs_choice());
    EXPECT_FALSE(initial.automatic_checks());
    EXPECT_FALSE(initial.usage_statistics());
    WaitForStartup();
    EXPECT_EQ(checks, 0);
    EXPECT_EQ(network.posts, 0);
    UpdatePrivacy dismissed(file, network);
    dismissed.Start();
    EXPECT_TRUE(dismissed.needs_choice());
    ASSERT_TRUE(initial.Save(false, false));
    UpdatePrivacy next(file, network);
    next.Start();
    EXPECT_FALSE(next.needs_choice());
    EXPECT_FALSE(next.automatic_checks());
    EXPECT_FALSE(next.usage_statistics());
  }
}

TEST_F(UpdatePrivacyTest, StartupChecksOnceUnlessDisabledBeforeTheTimerFires) {
  int           checks = 0;
  UpdatePrivacy initial(path, network);
  QObject::connect(&initial, &UpdatePrivacy::automaticCheckRequested, [&] { ++checks; });
  initial.Start();
  ASSERT_TRUE(initial.Save(true, false));
  WaitForStartup();
  EXPECT_EQ(checks, 1);
  UpdatePrivacy next(path, network);
  QObject::connect(&next, &UpdatePrivacy::automaticCheckRequested, [&] { ++checks; });
  next.Start();
  EXPECT_TRUE(next.automatic_checks());
  ASSERT_TRUE(next.Save(false, false));
  WaitForStartup();
  EXPECT_EQ(checks, 1);
  EXPECT_EQ(network.posts, 0);
}

TEST_F(UpdatePrivacyTest, CountsOnceAcrossInstancesAndDoesNotRetryAfterWithdrawal) {
  UpdatePrivacy first(path, network);
  first.Start();
  ASSERT_TRUE(first.Save(false, true));
  EXPECT_FALSE(first.automatic_checks());
  EXPECT_EQ(network.body, R"({"daily":true,"weekly":true,"monthly":true})");
  UpdatePrivacy second(path, network);
  second.Start();
  EXPECT_TRUE(second.usage_statistics());
  EXPECT_EQ(network.posts, 1);
  ASSERT_TRUE(first.Save(false, false));
  ASSERT_TRUE(network.pending);
  EXPECT_EQ(network.pending->error(), QNetworkReply::OperationCanceledError);
  second.ReportActivity(QDateTime::currentDateTimeUtc().date().addDays(1));
  ASSERT_TRUE(first.Save(false, true));
  EXPECT_EQ(network.posts, 1);
}

TEST_F(UpdatePrivacyTest, HandlesMondayMonthYearAndClockRollbackWithOnlyBooleanFields) {
  UpdatePrivacy prefs(path, network);
  prefs.Start();
  ASSERT_TRUE(prefs.Save(false, true));
  ASSERT_TRUE(network.pending);
  network.pending->abort();
  const QDate monday(2040, 1, 2);
  ASSERT_EQ(monday.dayOfWeek(), 1);
  prefs.ReportActivity(monday);
  EXPECT_EQ(network.body, R"({"daily":true,"weekly":true,"monthly":true})");
  network.pending->abort();
  prefs.ReportActivity(monday.addDays(1));
  EXPECT_EQ(network.body, R"({"daily":true})");
  network.pending->abort();
  prefs.ReportActivity(monday);
  EXPECT_EQ(network.posts, 3);
  prefs.ReportActivity(QDate(2040, 1, 31));
  EXPECT_EQ(network.body, R"({"daily":true,"weekly":true})");
  network.pending->abort();
  prefs.ReportActivity(QDate(2040, 2, 1));
  EXPECT_EQ(network.body, R"({"daily":true,"monthly":true})");
}

TEST_F(UpdatePrivacyTest, SuccessRateLimitAndServerFailureAllConsumeTheDay) {
  UpdatePrivacy prefs(path, network);
  prefs.Start();
  ASSERT_TRUE(prefs.Save(false, true));
  auto day      = QDateTime::currentDateTimeUtc().date();
  int  attempts = 0;
  for (const int status : {204, 429, 503}) {
    prefs.ReportActivity(day);
    ASSERT_EQ(network.posts, ++attempts);
    ASSERT_TRUE(network.pending);
    network.pending->finishWithStatus(status);
    prefs.ReportActivity(day);
    UpdatePrivacy restarted(path, network);
    restarted.Start();
    restarted.ReportActivity(day);
    EXPECT_EQ(network.posts, attempts);
    day = day.addDays(1);
  }
}

TEST_F(UpdatePrivacyTest, UnrecognizedChoiceDoesNotAuthorizeEitherRequest) {
  QSettings(path, QSettings::IniFormat).setValue("privacy/notice1", 7);
  UpdatePrivacy prefs(path, network);
  prefs.Start();
  EXPECT_TRUE(prefs.needs_choice());
  EXPECT_FALSE(prefs.automatic_checks());
  EXPECT_FALSE(prefs.usage_statistics());
  EXPECT_EQ(network.posts, 0);
}

TEST_F(UpdatePrivacyTest, CannotReportWithoutReservingTheDate) {
  UpdatePrivacy prefs(path, network);
  prefs.Start();
  ASSERT_TRUE(prefs.Save(false, true));
  network.pending->abort();
  QLockFile other(path + ".write");
  ASSERT_TRUE(other.tryLock());
  prefs.ReportActivity(QDateTime::currentDateTimeUtc().date().addDays(1));
  EXPECT_EQ(network.posts, 1);
  EXPECT_FALSE(prefs.Save(true, true));
  EXPECT_FALSE(prefs.automatic_checks());
}

}  // namespace
}  // namespace altraw
