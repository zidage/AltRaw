//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/extension_process.hpp"

#include <QFile>
#include <QJsonDocument>
#include <QProcessEnvironment>
#include <utility>

#include "app/python_actions_runtime.hpp"

namespace altraw {
namespace {
constexpr qsizetype limit    = 16 * 1024 * 1024;

/// Only this fixed launcher owns stdout. Normal Python diagnostics use stderr.
constexpr auto      launcher = R"py(import json, os, runpy, sys, traceback
from altraw._session import _from_pipe
from altraw._rpc import CommandError

pipe = sys.stdout.buffer
sys.stdout = sys.stderr
request = json.loads(sys.stdin.buffer.readline())
try:
    with _from_pipe(sys.stdin.buffer, pipe, lambda: None, request["timeout_ms"]) as ctx:
        ctx.language = request["language"]
        ctx.tr = request["messages"].__getitem__
        action = runpy.run_path(os.path.join(os.path.dirname(__file__), "action.py"))
        result = action["run"](ctx, request["command"], request["params"])
        if not isinstance(result, dict):
            raise TypeError("run must return an object")
        message = json.dumps({"result": result}, allow_nan=False)
except CommandError as exc:
    message = json.dumps({"error": exc.error})
except BaseException as exc:
    traceback.print_exc()
    message = json.dumps({"error": {"code": -32007, "message": type(exc).__name__ + ": " + str(exc)}})
pipe.write(message.encode() + b"\n")
pipe.flush()
)py";

bool                Save(const QString& path, const QByteArray& bytes) {
  QFile file(path);
  return file.open(QIODevice::NewOnly | QIODevice::WriteOnly) &&
         file.write(bytes) == bytes.size() && file.flush();
}
}  // namespace

ExtensionProcess::ExtensionProcess(QObject* parent) : QObject(parent) {
  connect(&process_, &QProcess::readyReadStandardOutput, this, &ExtensionProcess::Read);
  connect(&process_, &QProcess::readyReadStandardError, this, &ExtensionProcess::Diagnostics);
  connect(&process_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
    if (error == QProcess::FailedToStart) {
      failure_ = process_.errorString();
      ended_   = true;
    } else if (error != QProcess::Crashed)
      Stop(process_.errorString());
  });
  connect(&process_, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
    Diagnostics();
    if (status != QProcess::NormalExit || code != 0)
      Stop("Python child exited with code " + QString::number(code));
    Read();
    if (!buffer_.isEmpty() || terminal_.isEmpty())
      Stop("Python child exited without a complete result");
    ended_ = true;
  });
}

ExtensionProcess::~ExtensionProcess() {
  process_.disconnect(this);
  if (process_.state() != QProcess::NotRunning) {
    process_.kill();
    process_.waitForFinished(-1);
  }
}

void ExtensionProcess::Start(const QByteArray& source, const QJsonObject& request) {
  const auto path = dir_.filePath("host.py");
  if (!dir_.isValid() || !Save(path, launcher) || !Save(dir_.filePath("action.py"), source)) {
    failure_ = "Cannot stage verified Python action";
    ended_   = true;
    return;
  }
  QProcessEnvironment env;
#ifdef Q_OS_WIN
  env.insert("SystemRoot", qEnvironmentVariable("SystemRoot"));
#endif
  process_.setProcessEnvironment(env);
  process_.setWorkingDirectory(dir_.path());
  process_.start(PythonActionsRuntime::Interpreter(), {"-I", "-B", "-X", "utf8", path});
  Send(request);
}

void ExtensionProcess::Send(const QJsonObject& message) {
  if (ended_ || !failure_.isEmpty()) return;
  pending_   = false;
  auto bytes = QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n';
  if (bytes.size() > limit || process_.bytesToWrite() + bytes.size() > limit ||
      process_.write(bytes) != bytes.size())
    Stop("Cannot send Python message within 16 MiB");
}

void ExtensionProcess::Stop(const QString& reason) {
  if (failure_.isEmpty()) failure_ = reason;
  if (process_.state() != QProcess::NotRunning) process_.kill();
}

void ExtensionProcess::Diagnostics() {
  const auto bytes = process_.readAllStandardError();
  if (bytes.isEmpty()) return;
  if (bytes.size() > remaining_) {
    Stop("Python diagnostics exceed 64 KiB");
    return;
  }
  remaining_ -= bytes.size();
  diagnostic(QString::fromUtf8(bytes));
}

void ExtensionProcess::Read() {
  buffer_ += process_.readAllStandardOutput();
  while (failure_.isEmpty() && !buffer_.isEmpty()) {
    const auto end = buffer_.indexOf('\n');
    if (buffer_.size() > limit || pending_ || !terminal_.isEmpty()) {
      Stop("Invalid Python pipe sequence or size");
      return;
    }
    if (end < 0) return;
    const auto obj = QJsonDocument::fromJson(buffer_.first(end)).object();
    buffer_.remove(0, end + 1);
    if (obj.size() == 1 && (obj.value("result").isObject() || obj.value("error").isObject())) {
      terminal_ = obj;
    } else if (process_.state() == QProcess::Running && obj.size() == 3 &&
               obj.value("id") == ++sequence_ && !obj.value("method").toString().isEmpty() &&
               obj.value("params").isObject()) {
      pending_ = true;
      dispatch(obj);
    } else
      Stop("Malformed or late Python request");
  }
}
}  // namespace altraw
