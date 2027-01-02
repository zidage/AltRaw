//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <QJsonArray>
#include <QJsonObject>
#include <QPointer>
#include <functional>
#include <optional>
#include <utility>

#include "automation/automation_protocol.hpp"
#include "ui/alcedo_main/automation/automation_command_support.hpp"
#include "ui/alcedo_main/automation/automation_control_commands.hpp"

namespace altraw::automation {
namespace {

using CommandHandler = std::function<void(const QJsonObject& params, AutomationReply reply)>;

auto ControlStateSchema() -> QJsonObject {
  return AutomationObjectSchema(
      QJsonObject{{"held", QJsonObject{{"type", "boolean"}}},
                  {"revoked_by_user",
                   QJsonObject{{"type", "boolean"},
                               {"description",
                                "True after the user stopped the agent, until an agent calls "
                                "control.acquire again."}}},
                  {"holder_name", QJsonObject{{"type", "string"}}}},
      QJsonArray{"held", "revoked_by_user", "holder_name"});
}

/// The answer to a state-changing command after the user stopped the agent. The agent must not
/// continue on its own: the user tells it when to continue, and then it calls control.acquire.
auto StoppedRefusal() -> AutomationCommandRefusal {
  const QString message = QStringLiteral(
      "The user stopped the agent. Stop working and ask the user what to do. Call "
      "control.acquire only after the user tells you to continue.");
  return AutomationCommandRefusal{AutomationErrorCode::ControlRevokedByUser, message,
                                  QJsonObject{{"reason", message}}};
}

constexpr auto kDefaultHolderName = "agent";

/// Answers one acquire with @p refusal.
void           AnswerAcquire(AutomationCommandWait* wait, const ui::AgentControlOwner* control,
                             ui::AgentControlRefusal refusal, const QString& caller) {
  const QString holder = control != nullptr ? control->holder_name() : QString();
  switch (refusal) {
    case ui::AgentControlRefusal::None: {
      auto result = AutomationControlState(control);
      if (caller.startsWith("cli:")) result.insert("credential", caller.mid(4));
      wait->SendResult(result);
      return;
    }
    case ui::AgentControlRefusal::HeldByOtherAgent:
      wait->SendError(AutomationErrorCode::Busy,
                                QStringLiteral("Another agent holds control: %1").arg(holder),
                                QJsonObject{{"holder_name", holder}});
      return;
    case ui::AgentControlRefusal::UnsealedEditorInput:
      // RequestAcquire waits in this case and never reports it.
      wait->SendOwnerError(AutomationErrorCode::Failed,
                                     QStringLiteral("The editor input of the user is not sealed."));
      return;
  }
}

auto AcquireHandler(QPointer<ui::AgentControlOwner> control) -> CommandHandler {
  return [control](const QJsonObject& params, AutomationReply reply) {
    const auto caller    = reply.Caller();
    const auto connected = reply.Connected();
    if (control == nullptr) {
      SendAutomationOwnerError(reply, AutomationErrorCode::NotReady,
                               QStringLiteral("Agent control is not available."));
      return;
    }
    QString holder_name = params.value("holder_name").toString().trimmed();
    if (holder_name.isEmpty()) {
      holder_name = QLatin1String(kDefaultHolderName);
    }
    // The wait object lives with the owner, so an acquire that waits past the timeout response
    // does not outlive it.
    QPointer<AutomationCommandWait> wait = new AutomationCommandWait(std::move(reply), control);
    control->RequestAcquire(
        holder_name,
        [wait, connected]() {
          if (!wait) return false;
          if (!wait->IsAnswered() && (!connected || connected())) return true;
          wait->deleteLater();
          return false;
        },
        [wait, control, caller](ui::AgentControlRefusal refusal) {
          if (wait != nullptr) {
            AnswerAcquire(wait, control, refusal, caller);
          }
        },
        caller);
  };
}

auto ReleaseHandler(QPointer<ui::AgentControlOwner> control) -> CommandHandler {
  return [control](const QJsonObject&, AutomationReply reply) {
    if (!control || !control->Release(reply.Caller())) {
      SendAutomationOwnerError(reply,
                               control && (control->held() || control->Busy())
                                   ? AutomationErrorCode::Busy
                                   : AutomationErrorCode::ControlNotHeld,
                               QStringLiteral("The caller does not hold idle control."));
      return;
    }
    reply.SendResult(AutomationControlState(control.data()));
  };
}

auto GetHandler(QPointer<ui::AgentControlOwner> control) -> CommandHandler {
  return [control](const QJsonObject&, AutomationReply reply) {
    reply.SendResult(AutomationControlState(control.data()));
  };
}

}  // namespace

auto AutomationControlState(const ui::AgentControlOwner* owner) -> QJsonObject {
  if (owner == nullptr) {
    return QJsonObject{{"held", false}, {"revoked_by_user", false}, {"holder_name", ""}};
  }
  return QJsonObject{{"held", owner->held()},
                     {"revoked_by_user", owner->stopped_by_user()},
                     {"holder_name", owner->holder_name()}};
}

auto MakeAgentStateChangeControl(ui::AgentControlOwner* owner, bool headless)
    -> AutomationStateChangeControl {
  QPointer<ui::AgentControlOwner> control = owner;
  AutomationStateChangeControl    rules;
  rules.disconnect = [control](const QString& caller) {
    if (control) control->Disconnect(caller);
  };
  rules.write_timed_out = [control](const QString& caller) {
    if (control) control->WriteTimedOut(caller);
  };
  rules.admit = [control, headless](
                    const QString& caller,
                    const QString& method) -> std::optional<AutomationCommandRefusal> {
    if (control && control->stopped_by_user()) return StoppedRefusal();
    if (control) {
      if ((method == "tasks.cancel" || method == "labels.cancel") &&
          control->MayCancel(caller, headless))
        return std::nullopt;
      if (method.isEmpty() ? control->MayContinue() : control->MayWrite(caller, headless))
        return std::nullopt;
      if (control->held() || control->Busy()) {
        const QString reason = QStringLiteral("Another write is active.");
        return AutomationCommandRefusal{AutomationErrorCode::Busy, reason,
                                        QJsonObject{{"reason", reason}}};
      }
    }
    const QString message = QStringLiteral(
        "This command changes the session state and needs agent control. Call control.acquire "
        "first.");
    return AutomationCommandRefusal{AutomationErrorCode::ControlNotHeld, message,
                                    QJsonObject{{"reason", message}}};
  };
  rules.begin_command = [control](const QString& caller, const QString& summary,
                                  const QString& note) -> quint64 {
    if (!control) return 0;
    return control->held() ? control->BeginCommand(summary, note) : control->BeginImplicit(caller);
  };
  rules.end_command = [control](quint64 token, bool succeeded) {
    if (control != nullptr) {
      control->EndCommand(token, succeeded);
    }
  };
  return rules;
}

auto RegisterAutomationControlCommands(AutomationCommandRegistry& registry,
                                       ui::AgentControlOwner* owner, QString* error) -> bool {
  const QPointer<ui::AgentControlOwner> control  = owner;
  if (!owner) return false;

  // The control commands are not state-changing commands: they change only the control itself,
  // so they run without control.
  AutomationCommandSpec                 acquire;
  acquire.method      = QStringLiteral("control.acquire");
  acquire.description = QStringLiteral(
      "Takes control of a session so that state-changing commands run. While the agent holds "
      "control, the user cannot change the session state; the task island shows the agent task "
      "with each state-changing command and its note. Waits while the user drags an editor "
      "control. After the user stopped the agent, state-changing commands fail with -32004; "
      "call control.acquire again only after the user tells you to continue, and the agent "
      "task continues. Fails with -32005 while another holder holds control. Headless writes "
      "without acquisition run one at a time.");
  acquire.params_schema = AutomationClosedParamsSchema(QJsonObject{
      {"holder_name",
       QJsonObject{
           {"type", "string"},
           {"default", kDefaultHolderName},
           {"description", "The name that the task island shows, for example claude-code."}}}});
  acquire.result_schema = ControlStateSchema();
  auto properties       = acquire.result_schema.value("properties").toObject();
  properties.insert("credential", QJsonObject{{"type", "string"}});
  acquire.result_schema.insert("properties", properties);
  acquire.handler = AcquireHandler(control);
  if (!registry.Register(std::move(acquire), error)) {
    return false;
  }

  AutomationCommandSpec release;
  release.method      = QStringLiteral("control.release");
  release.description = QStringLiteral(
      "Releases control from its idle owner. The agent task finishes as succeeded. "
      "Without control the state does not change.");
  release.params_schema = AutomationClosedParamsSchema();
  release.result_schema = ControlStateSchema();
  release.handler       = ReleaseHandler(control);
  if (!registry.Register(std::move(release), error)) {
    return false;
  }

  AutomationCommandSpec get;
  get.method        = QStringLiteral("control.get");
  get.description   = QStringLiteral("Returns the agent control state of the session.");
  get.params_schema = AutomationClosedParamsSchema();
  get.result_schema = ControlStateSchema();
  get.handler       = GetHandler(control);
  return registry.Register(std::move(get), error);
}

}  // namespace altraw::automation
