//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/python_actions_runtime.hpp"

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSettings>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>

namespace altraw {
namespace {

TEST(PythonRuntime, ReopenKeepsOneIndexAndResetRemovesOnlyTheApplicationOverride) {
  QSettings{}.clear();
  QSettings{}.setValue("models/source", "independent");
  const auto index = QStringLiteral("https://mirror.example:8443/packages/simple/");
  {
    PythonActionsRuntime runtime;
    EXPECT_EQ(runtime.savedIndex(), "https://pypi.org/simple");
    EXPECT_FALSE(runtime.checking());
    EXPECT_FALSE(runtime.verified());
    ASSERT_TRUE(runtime.saveIndex(index));
  }
  PythonActionsRuntime reopened;
  EXPECT_EQ(reopened.savedIndex(), index);
  ASSERT_TRUE(reopened.saveIndex(reopened.defaultIndex()));
  EXPECT_FALSE(QSettings{}.contains("python/pipIndex"));
  EXPECT_EQ(PythonActionsRuntime{}.savedIndex(), "https://pypi.org/simple");
  EXPECT_EQ(QSettings{}.value("models/source").toString(), "independent");
}

TEST(PythonRuntime, InvalidInputKeepsPreviousIndexAndInvalidStoredValueCannotStartPip) {
  PythonActionsRuntime runtime;
  const auto           index = QStringLiteral("https://mirror.example/simple");
  ASSERT_TRUE(runtime.saveIndex(index));
  for (const auto* bad :
       {"", "file:///disk", "http://example.org", "/simple", "https://",
        "https://user:pw@example.org", "https://@example.org", "https://example.org?",
        "https://example.org/simple#part", "https://example.org:65536", "https://example.org:0",
        "https://example.org/simple https://second.org",
        "https://example.org/\n--extra-index-url https://second.org"}) {
    EXPECT_FALSE(runtime.saveIndex(bad)) << bad;
    EXPECT_FALSE(runtime.error().isEmpty());
    EXPECT_EQ(runtime.savedIndex(), index);
  }
  QSettings{}.setValue("python/pipIndex", "http://invalid");
  runtime.check();
  EXPECT_FALSE(runtime.checking());
  EXPECT_FALSE(runtime.verified());
  EXPECT_TRUE(runtime.error().contains("HTTPS"));
}

TEST(PythonRuntime, PackagedInterpreterImportsOnlyPrivateModulesOffline) {
  QProcess            child;
  QProcessEnvironment environment;
  environment.insert("PYTHONHOME", "missing");
  environment.insert("PYTHONPATH", QDir::tempPath());
  environment.insert("PATH", "missing");
  child.setProcessEnvironment(environment);
  child.start(QStringLiteral(PYTHON_ACTIONS_ROOT "/" PYTHON_ACTIONS_EXE),
              {"-I", "-B", PYTHON_ACTIONS_VERIFY, PYTHON_ACTIONS_ROOT});
  ASSERT_TRUE(child.waitForFinished());
  EXPECT_EQ(child.exitCode(), 0) << child.readAllStandardError().toStdString();
  EXPECT_TRUE(child.readAllStandardOutput().contains("3.13.18"));
}

class MirrorCheck : public testing::Test {
 protected:
  QDir                 root;
  PythonActionsRuntime runtime;
  QFile                requests;

  void                 SetUp() override {
    root = QFileInfo(runtime.Interpreter()).absoluteDir();
#ifndef Q_OS_WIN
    ASSERT_TRUE(root.cdUp());
#endif
    ASSERT_NE(root.absolutePath(), QStringLiteral(PYTHON_ACTIONS_ROOT));
    requests.setFileName(root.filePath("requests.txt"));
    if (requests.exists()) ASSERT_TRUE(requests.remove());
    ASSERT_FALSE(runtime.checking());
    ASSERT_FALSE(requests.exists());
  }

  void Check(const QString& index) {
    ASSERT_TRUE(runtime.saveIndex(index));
    EXPECT_FALSE(requests.exists());
    QEventLoop loop;
    QObject::connect(&runtime, &PythonActionsRuntime::changed, &loop, [&] {
      if (!runtime.checking()) loop.quit();
    });
    runtime.check();
    ASSERT_TRUE(runtime.checking()) << runtime.error().toStdString();
    runtime.check();
    EXPECT_FALSE(runtime.saveIndex("https://second.invalid"));
    QTimer::singleShot(130000, &loop, &QEventLoop::quit);
    loop.exec();
    ASSERT_FALSE(runtime.checking());
    EXPECT_EQ(runtime.savedIndex(), index);
  }

  void ExpectCleaned(const QStringList& paths) {
    ASSERT_TRUE(requests.open(QIODevice::ReadOnly)) << runtime.error().toStdString();
    const auto lines = QString::fromUtf8(requests.readAll()).split('\n', Qt::SkipEmptyParts);
    ASSERT_EQ(lines.size(), paths.size()) << runtime.error().toStdString();
    for (int i = 0; i < lines.size(); ++i) {
      const auto parts = lines[i].trimmed().split('\t');
      ASSERT_EQ(parts.size(), 2);
      EXPECT_FALSE(QDir(parts[0]).exists());
      EXPECT_TRUE(parts[1].startsWith(runtime.savedIndex() + "/" + paths[i]))
          << lines[i].toStdString();
    }
  }
};

TEST_F(MirrorCheck, IsolatedPipDownloadsBothLockedWheelsAndRemovesPrivateDirectory) {
  Check("https://mirror.invalid/simple");
  EXPECT_TRUE(runtime.verified()) << runtime.error().toStdString();
  EXPECT_TRUE(runtime.error().isEmpty());
  ExpectCleaned({"numpy/", "numpy-2.6.0-", "pillow/", "pillow-13.0.0-"});
}

TEST_F(MirrorCheck, HashFailureNamesPillowAndRemovesBothDownloads) {
  Check("https://mirror.invalid/wrong");
  EXPECT_FALSE(runtime.verified());
  EXPECT_TRUE(runtime.error().contains("pillow"));
  EXPECT_TRUE(runtime.error().contains("hash", Qt::CaseInsensitive))
      << runtime.error().toStdString();
  ExpectCleaned({"numpy/", "numpy-2.6.0-", "pillow/", "pillow-13.0.0-"});
}

TEST_F(MirrorCheck, MissingNumpyStopsBeforePillowWithoutTryingAnotherIndex) {
  Check("https://mirror.invalid/missing");
  EXPECT_FALSE(runtime.verified());
  EXPECT_TRUE(runtime.error().contains("numpy"));
  EXPECT_TRUE(runtime.error().contains("No matching distribution"))
      << runtime.error().toStdString();
  ExpectCleaned({"numpy/"});
}

TEST_F(MirrorCheck, NonTlsServerFailsWithoutTryingAnotherIndex) {
  QTcpServer server;
  ASSERT_TRUE(server.listen(QHostAddress::LocalHost));
  int connections = 0;
  QObject::connect(&server, &QTcpServer::newConnection, [&] {
    ++connections;
    auto* peer = server.nextPendingConnection();
    QObject::connect(peer, &QTcpSocket::readyRead, peer, [peer] {
      peer->readAll();
      peer->write("HTTP/1.1 400 Bad Request\r\n\r\n");
      peer->disconnectFromHost();
    });
  });
  Check(QStringLiteral("https://127.0.0.1:%1/simple").arg(server.serverPort()));
  EXPECT_EQ(connections, 1);
  EXPECT_FALSE(runtime.verified());
  EXPECT_TRUE(runtime.error().contains("numpy")) << runtime.error().toStdString();
  EXPECT_TRUE(runtime.error().contains("SSL", Qt::CaseInsensitive))
      << runtime.error().toStdString();
}

// Run explicitly for release verification. The default suite uses no public network.
TEST_F(MirrorCheck, DISABLED_PublicIndexDeliversThePinnedWheels) {
  Check(runtime.defaultIndex());
  EXPECT_TRUE(runtime.verified()) << runtime.error().toStdString();
}
}  // namespace
}  // namespace altraw

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  QTemporaryDir    settings;
  if (!settings.isValid()) return 1;
  QSettings::setDefaultFormat(QSettings::IniFormat);
  QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
  QCoreApplication::setOrganizationName("AltRawTests");
  QCoreApplication::setApplicationName("PythonActionsRuntimeTest");
  for (const auto* name : {"PYTHONHOME", "PYTHONPATH", "PIP_INDEX_URL", "PIP_EXTRA_INDEX_URL",
                           "PIP_CONFIG_FILE", "PIP_NO_INDEX", "PIP_FIND_LINKS", "HTTPS_PROXY"})
    qputenv(name, "https://hostile.invalid");
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
