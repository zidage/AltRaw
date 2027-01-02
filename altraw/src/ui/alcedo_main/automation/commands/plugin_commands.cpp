//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <QJsonDocument>
#include <QPointer>
#include <QTimer>
#include <memory>
#include <utility>

#include "app/extension_process.hpp"
#include "automation/automation_protocol.hpp"
#include "ui/alcedo_main/album_backend/extension_views.hpp"
#include "ui/alcedo_main/automation/automation_command_support.hpp"
#include "ui/alcedo_main/automation/automation_plugin_commands.hpp"
#include "ui/alcedo_main/language_manager.hpp"

namespace altraw::automation {
bool ExtensionCondition(ui::ApplicationModuleHost& host, const QString& name) {
  return static_cast<ui::ExtensionViews*>(host.extension_views())->Condition(name);
}

namespace {
using Code = AutomationErrorCode;
/// One call owns its child channel through process exit and completion of admitted work.
class Action final : public QObject {
 public:
  Action(QObject* lifetime, AutomationCommandRegistry& registry, ui::ApplicationModuleHost& host,
         AutomationReply reply, QString command, QString package, QString child)
      : QObject(lifetime),
        registry_(registry),
        host_(host),
        reply_(std::move(reply)),
        command_(std::move(command)),
        package_(std::move(package)),
        child_(std::move(child)) {
    connect(&timer_, &QTimer::timeout, this, &Action::Poll);
  }
  ~Action() override {
    if (done_) return;
    process_.reset();
    Finish(Code::Failed, "Session closed");
  }

  void Start(const QByteArray& source, const QJsonObject& params, int timeout) {
    auto* owner = host_.agent_control();
    if (!child_.isEmpty() && owner->held())
      task_ = owner->task_id();
    else {
      own_task_ = true;
      ui::BackgroundTaskSnapshot task;
      task.kind_            = ui::BackgroundTaskKind::AgentControl;
      task.state_           = ui::BackgroundTaskState::Running;
      task.title_           = command_;
      task.cancelable_      = true;
      task.shutdown_policy_ = ui::BackgroundTaskShutdownPolicy::CancelAndWait;
      task_ = host_.background_tasks()->RegisterTask(task, [self = QPointer<Action>(this)] {
        if (self) self->cancelled_ = true;
      });
    }
    process_->dispatch   = [this](const auto& obj) { Dispatch(obj); };
    process_->diagnostic = [this](const auto& text) { Log(text, false); };
    const auto language  = ui::LanguageManager::ConfiguredLanguageCode();
    const auto messages =
        host_.extensions().Packages().value(package_).value("messages").toObject();
    process_->Start(source, {{"command", command_.section('.', -1)},
                             {"params", params},
                             {"language", language},
                             {"messages", messages.value(language).toObject()},
                             {"timeout_ms", timeout}});
    timer_.start(15);
  }

 private:
  void Log(const QString& message, bool failed) {
    if (auto* tasks = host_.background_tasks())
      tasks->AppendTaskActivity(task_, message, {},
                                failed ? ui::BackgroundTaskActivityState::Failed
                                       : ui::BackgroundTaskActivityState::Succeeded);
  }

  bool Active() const {
    if (done_) return false;
    const auto connected = reply_.Connected();
    return !cancelled_ && !reply_.IsSent() && (!connected || connected()) &&
           host_.agent_control() && (child_.isEmpty() || host_.agent_control()->MayContinue());
  }

  void Dispatch(const QJsonObject& obj) {
    if (!Active()) {
      process_->Stop("Action interrupted");
      return;
    }
    if (first_error_) {
      process_->Stop("Action continued after failure");
      return;
    }
    const auto method = obj.value("method").toString();
    step_             = method;
    const auto id     = obj.value("id");
    if (method == "plugins.execute" || method == "session.shutdown" ||
        method == "control.acquire" || method == "control.release" ||
        (child_.isEmpty() && registry_.ChangesState(method))) {
      first_error_ = AutomationError{Code::Rejected, "Action cannot call " + method};
      process_->Send({{"id", id},
                      {"error", QJsonObject{{"code", int(Code::Rejected)},
                                            {"message", "Action cannot call " + method}}}});
      return;
    }
    const QPointer<Action> self(this);
    registry_.Dispatch(
        {id, method, obj.value("params").toObject()},
        AutomationReply(id,
                        [self](AutomationResponse response) {
                          if (!self || self->done_ || self->process_->Ended()) return;
                          if (response.error) self->first_error_ = response.error;
                          if (!self->Active()) return;
                          const auto bytes = SerializeAutomationMessage(response);
                          self->process_->Send(QJsonDocument::fromJson(bytes).object());
                        }),
        child_, [self] { return self && self->Active() && !self->process_->Ended(); });
  }

  /// The registry can send a timeout before the SDK handler has actually finished.
  void Poll() {
    if (!Active()) process_->Stop("Action interrupted");
    if (!process_->Ended()) return;
    auto* owner = host_.agent_control();
    if (!child_.isEmpty() && owner && !owner->ChildDrained()) return;
    const auto terminal = process_->Terminal();
    if (first_error_)
      Finish(first_error_->code, first_error_->message, first_error_->data);
    else if (!process_->Failure().isEmpty()) {
      Finish(owner && owner->stopped_by_user() ? Code::ControlRevokedByUser : Code::Failed,
             process_->Failure());
    } else if (terminal.contains("error")) {
      const auto err = terminal.value("error").toObject();
      Finish(AutomationErrorCodeFromInt(err.value("code").toInt()).value_or(Code::Failed),
             err.value("message").toString("Python action failed"), err.value("data"));
    } else
      Finish({}, {}, terminal.value("result"));
  }

  void Finish(std::optional<Code> code, QString message, QJsonValue data = QJsonValue::Undefined) {
    done_ = true;
    timer_.stop();
    if (code) {
      message = command_ + " / " + step_ + ": " + message;
      Log(message, true);
    }
    if (own_task_ && host_.background_tasks())
      host_.background_tasks()->FinishTask(task_,
                                           cancelled_ ? ui::BackgroundTaskState::Canceled
                                           : code     ? ui::BackgroundTaskState::Failed
                                                      : ui::BackgroundTaskState::Succeeded,
                                           message);
    if (!child_.isEmpty() && host_.agent_control()) host_.agent_control()->EndChild(child_);
    host_.extensions().Release(package_);
    auto reply = std::move(reply_);
    if (process_) deleteLater();
    if (code)
      reply.SendError(*code, message, data);
    else
      reply.SendResult(data);
  }

  std::optional<AutomationError>    first_error_;
  AutomationCommandRegistry&        registry_;
  ui::ApplicationModuleHost&        host_;
  AutomationReply                   reply_;
  QString                           command_, package_, child_, task_, step_ = "run";
  bool                              own_task_ = false, cancelled_ = false, done_ = false;
  QTimer                            timer_;
  std::unique_ptr<ExtensionProcess> process_ = std::make_unique<ExtensionProcess>();
};
}  // namespace

bool RegisterPluginCommands(AutomationCommandRegistry& registry, ui::ApplicationModuleHost& host,
                            QString* error) {
  AutomationCommandSpec spec;
  spec.method = "plugins.execute";
  spec.description =
      "Run one enabled built-in action by qualified command ID. Write actions require control.";
  spec.params_schema = AutomationClosedParamsSchema(
      {{"command", QJsonObject{{"type", "string"}}}, {"params", QJsonObject{{"type", "object"}}}},
      {"command"});
  spec.result_schema  = {{"type", "object"}};
  spec.changes_state  = true;
  spec.requires_write = [&host](const auto& params) {
    return host.extensions().Command(params.value("command").toString()).value("access") == "write";
  };
  spec.handler = [&registry, &host, lifetime = std::make_shared<QObject>()](
                     const QJsonObject& params, AutomationReply reply) {
    const auto id         = params.value("command").toString();
    auto&      extensions = host.extensions();
    const auto cmd        = extensions.Command(id);
    if (cmd.isEmpty()) {
      reply.SendError(Code::MethodNotFound, "Unknown or disabled action " + id);
      return;
    }
    auto       values = params.value("params").toObject();
    QByteArray source;
    auto       reason = extensions.Prepare(
        id, values, [&host](const auto& when) { return ExtensionCondition(host, when); }, source);
    if (!reason.isEmpty()) {
      reply.SendError(Code::InvalidParams, reason);
      return;
    }
    const auto package = cmd.value("package").toString();
    QString    child;
    if (cmd.value("access") == "write") {
      child = host.agent_control()->StartChild(reply.Caller());
      if (child.isEmpty()) {
        extensions.Release(package);
        reply.SendError(Code::Busy, "Cannot bind action to caller");
        return;
      }
    }
    auto* action = new Action(lifetime.get(), registry, host, std::move(reply), id, package, child);
    action->Start(source, values, params.value("timeout_ms").toInt(kDefaultAutomationTimeoutMs));
  };
  return registry.Register(std::move(spec), error);
}
}  // namespace altraw::automation
