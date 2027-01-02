//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/python_actions_runtime.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcessEnvironment>
#include <QSettings>
#include <QStringList>
#include <QUrl>
#include <array>
#include <utility>

namespace altraw {
namespace {
constexpr auto kIndexKey = "python/pipIndex";

struct Wheel {
  const char* filename;
  const char* digest;
};
constexpr std::array kWheels{Wheel{ALTRAW_NUMPY_WHEEL, ALTRAW_NUMPY_SHA256},
                             Wheel{ALTRAW_PILLOW_WHEEL, ALTRAW_PILLOW_SHA256}};

auto                 ValidIndex(const QString& value) -> bool {
  const QUrl url(value, QUrl::StrictMode);
  return url.isValid() && url.scheme() == "https" && !url.host().isEmpty() &&
         !url.authority().contains('@') && !url.hasQuery() && !url.hasFragment() &&
         url.port() != 0 && !url.authority().endsWith(':') && !value.contains(QChar::Null);
}

auto InvalidIndexMessage() -> QString {
  return PythonActionsRuntime::tr(
      "Enter one HTTPS index URL without credentials, query or fragment.");
}
}  // namespace

auto PythonActionsRuntime::Interpreter() -> QString {
  const QDir app(QCoreApplication::applicationDirPath());
#ifdef Q_OS_WIN
  return app.absoluteFilePath("python/python.exe");
#elif defined(ALTRAW_PYTHON_BUNDLE)
  return QDir::cleanPath(app.absoluteFilePath("../Resources/python/bin/python3.13"));
#else
  return app.absoluteFilePath("python/bin/python3.13");
#endif
}

auto PythonActionsRuntime::defaultIndex() -> QString {
  return QStringLiteral("https://pypi.org/simple");
}

auto PythonActionsRuntime::savedIndex() const -> QString {
  return QSettings{}.value(kIndexKey, defaultIndex()).toString();
}

auto PythonActionsRuntime::saveIndex(const QString& url) -> bool {
  if (checking()) return false;
  if (!ValidIndex(url)) {
    Finish(InvalidIndexMessage());
    return false;
  }
  QSettings settings;
  if (url == defaultIndex())
    settings.remove(kIndexKey);
  else
    settings.setValue(kIndexKey, url);
  settings.sync();
  if (settings.status() != QSettings::NoError) {
    Finish(tr("Cannot save the pip index."));
    return false;
  }
  verified_ = false;
  error_.clear();
  emit changed();
  return true;
}

PythonActionsRuntime::PythonActionsRuntime(QObject* parent) : QObject(parent) {
  deadline_.setSingleShot(true);
  connect(&deadline_, &QTimer::timeout, this, [this] { process_.kill(); });
  process_.setProcessChannelMode(QProcess::MergedChannels);
  connect(&process_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
    if (error == QProcess::FailedToStart)
      Finish(tr("Cannot start packaged Python: %1").arg(process_.errorString()));
  });
  connect(&process_, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
    const auto& wheel   = kWheels[wheel_];
    const auto  package = QString::fromLatin1(wheel.filename).section('-', 0, 0);
    const auto  output  = QString::fromUtf8(process_.readAll()).trimmed();
    if (!deadline_.isActive()) return Finish(tr("Download timed out for %1.").arg(package));
    if (code != 0 || status != QProcess::NormalExit) {
      return Finish(
          tr("Cannot download %1. %2")
              .arg(package, output.isEmpty() ? process_.errorString() : output.right(1500)));
    }
    QFile              file(temporary_->filePath(wheel.filename));
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file) ||
        hash.result().toHex() != wheel.digest) {
      file.close();
      return Finish(tr("Missing file or incorrect SHA-256 for %1.").arg(package));
    }
    file.close();
    if (++wheel_ < kWheels.size())
      DownloadWheel();
    else
      Finish({});
  });
}

PythonActionsRuntime::~PythonActionsRuntime() {
  process_.disconnect(this);
  if (process_.state() != QProcess::NotRunning) {
    process_.kill();
    process_.waitForFinished();
  }
}

void PythonActionsRuntime::check() {
  if (checking()) return;
  index_ = savedIndex();
  if (!ValidIndex(index_)) return Finish(InvalidIndexMessage());
  temporary_ = std::make_unique<QTemporaryDir>();
  if (!temporary_->isValid()) return Finish(temporary_->errorString());
  error_.clear();
  verified_ = false;
  wheel_    = 0;
  emit changed();
  deadline_.start(120000);
  DownloadWheel();
}

void PythonActionsRuntime::DownloadWheel() {
  const auto& wheel       = kWheels[wheel_];
  const auto  filename    = QString::fromLatin1(wheel.filename);
  const auto  requirement = filename.section('-', 0, 0) + "==" + filename.section('-', 1, 1) +
                           " --hash=sha256:" + wheel.digest + "\n";
  QFile lock(temporary_->filePath("requirements.txt"));
  if (!lock.open(QIODevice::WriteOnly) ||
      lock.write(requirement.toLatin1()) != requirement.size() || !lock.flush()) {
    const auto reason = lock.errorString();
    lock.close();
    return Finish(reason);
  }
  lock.close();

  // Allow no inherited pip options, proxies, Python paths, user credentials or loader overrides.
  QProcessEnvironment environment;
  for (const auto* key : {"HOME", "USERPROFILE", "TEMP", "TMP", "TMPDIR"})
    environment.insert(key, temporary_->path());
#ifdef Q_OS_WIN
  environment.insert("PIP_CONFIG_FILE", "nul");
  environment.insert("PATH", QFileInfo(Interpreter()).absolutePath());
#else
  environment.insert("PIP_CONFIG_FILE", "/dev/null");
#endif
  process_.setProcessEnvironment(environment);
  process_.setWorkingDirectory(temporary_->path());
  // pip suppresses certificate diagnostics in quiet mode. Disable just the progress bar.
  const auto  platform = filename.section('-', -1).chopped(4).section('.', 0, 0);
  QStringList arguments{"-I",         "-B",
                        "-X",         "utf8",
                        "-m",         "pip",
                        "--isolated", "--disable-pip-version-check",
                        "--no-input", "--no-cache-dir"};
  arguments << "--retries" << "0" << "--resume-retries" << "0" << "--timeout" << "20";
  arguments << "download" << "--index-url" << index_ << "--only-binary=:all:" << "--no-deps";
  arguments << "--platform" << platform << "--require-hashes" << "-r" << lock.fileName();
  arguments << "--dest" << temporary_->path() << "--progress-bar" << "off";
  process_.start(Interpreter(), arguments);
}

void PythonActionsRuntime::Finish(QString error) {
  deadline_.stop();
  verified_ = checking() && error.isEmpty();
  temporary_.reset();
  error_ = std::move(error);
  emit changed();
}
}  // namespace altraw
