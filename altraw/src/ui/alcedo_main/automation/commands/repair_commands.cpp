//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QPointer>
#include <QString>
#include <QUuid>
#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "app/editor_repair_input.hpp"
#include "app/editor_session_service.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/repair_operation.hpp"
#include "edit/history/edit_commit_attribution.hpp"
#include "ui/alcedo_main/automation/automation_command_support.hpp"
#include "ui/alcedo_main/automation/automation_editor_commands.hpp"
#include "ui/alcedo_main/automation/automation_editor_operation.hpp"
#include "ui/alcedo_main/automation/automation_json_schema.hpp"

namespace altraw::automation {
namespace {
using Action = RepairEdit::Action;
const QJsonObject text{{"type", "string"}};
const QJsonObject flag{{"type", "boolean"}};
const QJsonObject integer{{"type", "integer"}, {"minimum", 0}};
const QJsonObject number{{"type", "number"}};
const QJsonObject point = AutomationClosedParamsSchema({{"x", number}, {"y", number}}, {"x", "y"});
const QJsonObject mode{{"type", "string"}, {"enum", QJsonArray{"heal", "clone"}}};
const QJsonObject head{{"type", QJsonArray{"string", "null"}}};
const QJsonArray  actions{"add", "update", "remove", "find_source"};

auto              ArrayOf(const QJsonObject& item) -> QJsonObject {
  return {{"type", "array"}, {"items", item}};
}

auto EditFields() -> QJsonObject {
  auto points        = ArrayOf(point);
  points["minItems"] = 1;
  points["maxItems"] = static_cast<int>(kMaxRepairPoints);
  points["description"] =
      "One click or ordered stroke vertices in uncropped reference pixels from the top left.";
  auto source           = point;
  source["description"] = "Source for the first point. Omit on add for automatic Heal.";
  return {{"points", points},
          {"source", source},
          {"mode", mode},
          {"enabled", flag},
          {"radius", QJsonObject{{"type", "number"}, {"minimum", 1}, {"maximum", 128}}}};
}

auto EditSchema(const QString& action, bool single) -> QJsonObject {
  QJsonObject fields;
  QJsonArray  required;
  if (action == "add" || action == "update") fields = EditFields();
  if (action == "add")
    required = {"points", "radius"};
  else {
    fields["repair_id"] = text;
    required.append("repair_id");
  }
  if (single) fields["note"] = text;
  return AutomationClosedParamsSchema(fields, required);
}

auto Head(const ui::EditorSessionController& editor) -> QJsonValue {
  const auto& history = editor.history_snapshot();
  return history.active_head ? QJsonValue(QString::fromStdString(history.active_head->ToString()))
                             : QJsonValue(QJsonValue::Null);
}

auto Point(Vector2 p) -> QJsonObject { return {{"x", p.x}, {"y", p.y}}; }
auto ReadPoint(const QJsonValue& value) -> Vector2 {
  const auto p = value.toObject();
  return {static_cast<float>(p.value("x").toDouble()), static_cast<float>(p.value("y").toDouble())};
}

auto ListSchema() -> QJsonObject {
  const auto row = AutomationClosedParamsSchema(
      {{"repair_id", text},
       {"target", point},
       {"source", point},
       {"radius", number},
       {"mode", mode},
       {"enabled", flag},
       {"sample_count", integer},
       {"samples", ArrayOf(point)}},
      {"repair_id", "target", "source", "radius", "mode", "enabled", "sample_count"});
  return AutomationClosedParamsSchema({{"width", integer},
                                       {"height", integer},
                                       {"head_commit", head},
                                       {"repairs", ArrayOf(row)},
                                       {"total", integer}},
                                      {"width", "height", "head_commit", "repairs", "total"});
}

void List(const ui::EditorSessionController& editor, Extent2D extent, const QJsonObject& params,
          AutomationReply& reply) {
  const auto document = editor.pipeline_document();
  if (!document) {
    SendAutomationOwnerError(reply, AutomationErrorCode::NotReady,
                             "No photo document is available.");
    return;
  }
  const auto rows   = document->Repairs();
  const bool detail = params.contains("repair_id");
  const auto filter = params.value("repair_id").toString().toStdString();
  const int  offset = params.value("offset").toInt();
  const int  limit  = params.value("limit").toInt(256);
  QJsonArray result;
  const auto start = detail ? 0 : std::min(rows.size(), static_cast<std::size_t>(offset));
  for (const auto& op : rows.subspan(start)) {
    if (detail && op.Id() != filter) continue;
    const auto  path = op.Target();
    QJsonObject row{{"repair_id", QString::fromUtf8(op.Id().data(), op.Id().size())},
                    {"target", Point(path.front())},
                    {"source", Point(op.Source())},
                    {"radius", op.Radius()},
                    {"enabled", op.Enabled()},
                    {"mode", op.Mode() == RepairMode::Heal ? "heal" : "clone"},
                    {"sample_count", static_cast<int>(path.size())}};
    if (detail) {
      QJsonArray samples;
      for (int i = offset; i < static_cast<int>(path.size()) && samples.size() < limit; ++i)
        samples.append(Point(path[i]));
      row["samples"] = samples;
    }
    result.append(row);
    if (detail || result.size() == limit) break;
  }
  if (detail && result.isEmpty()) {
    SendAutomationParamError(reply, "/repair_id", "Unknown repair ID.");
    return;
  }
  reply.SendResult(QJsonObject{{"head_commit", Head(editor)},
                               {"width", static_cast<int>(extent.width)},
                               {"height", static_cast<int>(extent.height)},
                               {"repairs", result},
                               {"total", static_cast<int>(rows.size())}});
}

auto ReadEdit(const QString& action, const QJsonObject& fields) -> RepairEdit {
  RepairEdit edit{};
  if (action == "add") {
    edit.action = Action::Add;
    edit.id     = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
  } else {
    edit.id = fields.value("repair_id").toString().toStdString();
    if (action == "remove")
      edit.action = Action::Remove;
    else if (action == "find_source")
      edit.action = Action::FindSource;
    else
      edit.action = Action::Update;
  }
  for (const auto& p : fields.value("points").toArray()) edit.points.push_back(ReadPoint(p));
  if (fields.contains("radius"))
    edit.radius = static_cast<float>(fields.value("radius").toDouble());
  if (fields.contains("source")) edit.source = ReadPoint(fields.value("source"));
  if (fields.contains("mode"))
    edit.mode = fields.value("mode") == "heal" ? RepairMode::Heal : RepairMode::Clone;
  if (fields.contains("enabled")) edit.enabled = fields.value("enabled").toBool();
  return edit;
}

void Dispatch(ui::ApplicationModuleHost* host, const QString& action, const QJsonObject& params,
              AutomationReply reply) {
  auto* editor  = host->editor_session();
  auto* service = host->editor_session_service();
  if (!editor || !editor->has_image() || !service) {
    SendAutomationOwnerError(reply, AutomationErrorCode::NotReady, "No editor image is open.");
    return;
  }
  const auto geometry = AutomationPresentedGeometry(*editor);
  if (geometry.full_reference_extent.Empty()) {
    SendAutomationOwnerError(reply, AutomationErrorCode::NotReady,
                             "No reference image is available.");
    return;
  }
  if (action == "list") return List(*editor, geometry.full_reference_extent, params, reply);
  if (const auto reason = editor->NodeWriteRefusal(); !reason.isEmpty()) {
    SendAutomationOwnerError(reply, AutomationErrorCode::Rejected, reason);
    return;
  }
  const bool              batch = action == "batch";
  const auto              items = batch ? params.value("edits").toArray() : QJsonArray{params};
  std::vector<RepairEdit> edits;
  QJsonArray              ids;
  for (const auto& value : items) {
    auto       fields = value.toObject();
    const auto verb   = batch ? fields.take("action").toString() : action;
    const auto prefix = batch ? QString("/edits/%1").arg(ids.size()) : QString{};
    if (batch) {
      if (const auto issue = ValidateAutomationJson(fields, EditSchema(verb, false))) {
        SendAutomationParamError(reply, prefix + issue->pointer, issue->reason);
        return;
      }
    }
    auto edit = ReadEdit(verb, fields);
    if (edit.id.empty()) {
      SendAutomationParamError(reply, prefix + "/repair_id", "Supply a repair ID.");
      return;
    }
    if (edit.action == Action::Update && edit.points.empty() && !edit.radius && !edit.source &&
        !edit.mode && !edit.enabled) {
      SendAutomationParamError(reply, prefix, "Specify at least one changed field.");
      return;
    }
    ids.append(QString::fromStdString(edit.id));
    edits.push_back(std::move(edit));
  }
  QPointer<AutomationCommandWait> wait      = new AutomationCommandWait(std::move(reply), host);
  auto                            operation = OperationWait::Begin(
      editor, wait, [wait, editor, ids, batch](std::optional<OperationFailure> failure) {
        if (!wait) return;
        if (failure && !failure->committed_) {
          wait->SendOwnerError(failure->code_, failure->message_);
          return;
        }
        AfterQueuedChanges(wait, [wait, editor, ids, batch, failure] {
          if (!wait) return;
          QJsonObject result{{"head_commit", Head(*editor)}};
          if (batch)
            result["repair_ids"] = ids;
          else
            result["repair_id"] = ids.first();
          if (failure) {
            result["reason"] = failure->message_;
            wait->SendError(failure->code_, failure->message_, result);
          } else
            wait->SendResult(result);
        });
      });
  const auto result = service->EditRepairs(
      std::move(edits), geometry,
      {std::string(kEditCommitAuthorAgent), params.value("note").toString().toStdString()});
  if (EditorSessionResultIsFailure(result.kind)) {
    operation->Fail({AutomationErrorCode::Rejected, QString::fromStdString(result.message)});
    return;
  }
  operation->Start(result.operation_id);
}
}  // namespace

auto RegisterAutomationRepairCommands(AutomationCommandRegistry& registry,
                                      ui::ApplicationModuleHost* host, QString* error) -> bool {
  const auto add = [&](QString action, QString description, QJsonObject params) {
    AutomationCommandSpec spec;
    spec.method        = "repairs." + action;
    spec.description   = std::move(description);
    spec.changes_state = action != "list";
    spec.params_schema = std::move(params);
    if (action == "list")
      spec.result_schema = ListSchema();
    else if (action == "batch")
      spec.result_schema = AutomationClosedParamsSchema(
          {{"repair_ids", ArrayOf(text)}, {"head_commit", head}}, {"repair_ids", "head_commit"});
    else
      spec.result_schema = AutomationClosedParamsSchema(
          {{"repair_id", text}, {"head_commit", head}}, {"repair_id", "head_commit"});
    spec.handler = [host, action](const QJsonObject& params, AutomationReply reply) {
      Dispatch(host, action, params, std::move(reply));
    };
    return registry.Register(std::move(spec), error);
  };
  auto fields         = EditFields();
  fields["action"]    = QJsonObject{{"type", "string"}, {"enum", actions}};
  fields["repair_id"] = text;
  auto edits          = ArrayOf(AutomationClosedParamsSchema(fields, {"action"}));
  edits["minItems"]   = 1;
  edits["maxItems"]   = 1024;
  return add("list",
             "Read ordered repairs and reference size. Page through rows, or through sampled "
             "points when repair_id is set.",
             AutomationClosedParamsSchema(
                 {{"repair_id", text},
                  {"offset", QJsonObject{{"type", "integer"},
                                         {"minimum", 0},
                                         {"maximum", static_cast<int>(kMaxRepairPoints)}}},
                  {"limit", QJsonObject{{"type", "integer"},
                                        {"minimum", 1},
                                        {"maximum", 4096},
                                        {"default", 256}}}})) &&
         add("add", "Append one spot or stroke. Clone requires a source.",
             EditSchema("add", true)) &&
         add("update", "Change supplied fields only. Keep the saved source unless specified.",
             EditSchema("update", true)) &&
         add("remove", "Remove one repair by ID.", EditSchema("remove", true)) &&
         add("find_source", "Search for a new source while keeping mode and order.",
             EditSchema("find_source", true)) &&
         add("batch",
             "Apply ordered edits as one undoable change. Each action takes the fields of the "
             "corresponding repairs command.",
             AutomationClosedParamsSchema({{"edits", edits}, {"note", text}}, {"edits"}));
}
}  // namespace altraw::automation
