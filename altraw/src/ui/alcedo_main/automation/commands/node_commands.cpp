//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QPointer>
#include <QString>
#include <algorithm>
#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app/editor_history_types.hpp"
#include "app/editor_session_types.hpp"
#include "app/mixer_edit.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/graph_ids.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/pipeline_graph.hpp"
#include "edit/graph/scene_topology.hpp"
#include "edit/history/edit_commit_attribution.hpp"
#include "ui/alcedo_main/album_backend/editor_session_controller.hpp"
#include "ui/alcedo_main/automation/automation_command_support.hpp"
#include "ui/alcedo_main/automation/automation_editor_commands.hpp"
#include "ui/alcedo_main/automation/automation_editor_operation.hpp"

namespace altraw::automation {
namespace {

void RegisterOrFail(AutomationCommandRegistry& registry, AutomationCommandSpec spec, bool* ok,
                    QString* error) {
  if (*ok && !registry.Register(std::move(spec), error)) {
    *ok = false;
  }
}

auto Text(std::string_view text) -> QString {
  return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
}

auto HeadValue(const EditorHistorySnapshot& history) -> QJsonValue {
  if (!history.active_head.has_value()) {
    return QJsonValue(QJsonValue::Null);
  }
  return QString::fromStdString(history.active_head->ToString());
}

/// The open editor, or null. Sends -32001 when no image is open.
auto OpenEditor(ui::ApplicationModuleHost* host, AutomationReply& reply)
    -> ui::EditorSessionController* {
  ui::EditorSessionController* editor = host->editor_session();
  if (editor == nullptr || !editor->has_image()) {
    SendAutomationOwnerError(reply, AutomationErrorCode::NotReady,
                             QStringLiteral("No editor image is open."));
    return nullptr;
  }
  return editor;
}

/// All connected Grades, producers before readers. The index describes list order only.
auto BackboneColorGradeIds(const PipelineGraph& graph) -> std::vector<NodeId> {
  std::vector<NodeId> ids;
  for (const NodeId& id : ConnectedSceneNodeIds(graph)) {
    if (dynamic_cast<const ColorGradeNodeModel*>(graph.FindNode(id)) != nullptr) {
      ids.push_back(id);
    }
  }
  return ids;
}

/// One `nodes.list` entry: @p grade of @p graph at @p backbone_index among the backbone Color
/// Grades (Develop side first), or off the backbone when nothing.
auto ColorGradeJson(const PipelineGraph& graph, const ColorGradeNodeModel& grade,
                    std::optional<int> backbone_index) -> QJsonObject {
  return QJsonObject{{"node_id", Text(grade.Id().Value())},
                     {"name", Text(grade.DisplayName())},
                     {"hidden", !grade.Enabled()},
                     {"detached", graph.IsDetachedColorGrade(grade.Id())},
                     {"deletion_protected", grade.DeletionProtected()},
                     {"mask_count", static_cast<qint64>(grade.MaskCount())},
                     {"backbone_index", backbone_index.has_value() ? QJsonValue(*backbone_index)
                                                                   : QJsonValue(QJsonValue::Null)}};
}

/// The Color Grades of @p document: the backbone Color Grades from Develop to the display
/// transform, then every other Color Grade (the detached ones) in node storage order.
auto ColorGradeList(const PipelineDocument& document) -> QJsonArray {
  const PipelineGraph&      graph    = document.Graph();
  const std::vector<NodeId> backbone = BackboneColorGradeIds(graph);
  QJsonArray                list;
  for (std::size_t index = 0; index < backbone.size(); ++index) {
    const auto* grade = dynamic_cast<const ColorGradeNodeModel*>(graph.FindNode(backbone[index]));
    list.push_back(ColorGradeJson(graph, *grade, static_cast<int>(index)));
  }
  for (const auto& node : graph.Nodes()) {
    const auto* grade = dynamic_cast<const ColorGradeNodeModel*>(node.get());
    if (grade == nullptr ||
        std::find(backbone.begin(), backbone.end(), grade->Id()) != backbone.end()) {
      continue;
    }
    list.push_back(ColorGradeJson(graph, *grade, std::nullopt));
  }
  return list;
}

/// The `nodes.list` entry of the Color Grade @p id in @p document; nothing when @p document has
/// no Color Grade with that id.
auto ColorGradeEntry(const PipelineDocument& document, const NodeId& id)
    -> std::optional<QJsonObject> {
  const PipelineGraph& graph = document.Graph();
  const auto*          grade = dynamic_cast<const ColorGradeNodeModel*>(graph.FindNode(id));
  if (grade == nullptr) {
    return std::nullopt;
  }
  const std::vector<NodeId> backbone = BackboneColorGradeIds(graph);
  const auto                position = std::find(backbone.begin(), backbone.end(), id);
  return ColorGradeJson(graph, *grade,
                        position == backbone.end()
                            ? std::nullopt
                            : std::optional<int>(static_cast<int>(position - backbone.begin())));
}

auto ColorGradeSchema() -> QJsonObject {
  const auto flag = [](const char* description) {
    return QJsonObject{{"type", "boolean"}, {"description", description}};
  };
  return AutomationObjectSchema(
      QJsonObject{
          {"node_id",
           QJsonObject{{"type", "string"}, {"description", "Id of the Color Grade node."}}},
          {"name",
           QJsonObject{{"type", "string"},
                       {"description", "Name of the Color Grade, as the editor shows it."}}},
          {"hidden", flag("True when the Color Grade is hidden: the render skips it, and its "
                          "parameters and Masks stay in the document.")},
          {"detached", flag("True when the Color Grade has no scene-image edge: it stays in the "
                            "document outside the render.")},
          {"deletion_protected", flag("True when the Color Grade is locked against deletion.")},
          {"mask_count", QJsonObject{{"type", "integer"},
                                     {"minimum", 0},
                                     {"description", "Number of Masks of the Color Grade."}}},
          {"backbone_index",
           QJsonObject{{"type", QJsonArray{"integer", "null"}},
                       {"description",
                        "Position among the Color Grades on the image path from Develop to the "
                        "display transform, from 0 at the Develop side; null for a Color Grade "
                        "off that path."}}}},
      QJsonArray{"node_id", "name", "hidden", "detached", "deletion_protected", "mask_count",
                 "backbone_index"});
}

const QJsonObject kText{{"type", "string"}};
const QJsonObject kFlag{{"type", "boolean"}};
const QJsonObject kMix{{"type", "number"}, {"minimum", 0}, {"maximum", 1}};
const QJsonObject kHead{{"type", QJsonArray{"string", "null"}}};
const QJsonArray  kModes{"normal", "color",  "luminosity", "multiply",
                        "add",    "screen", "soft_light", "difference"};

auto              ArrayOf(const QJsonObject& item) -> QJsonObject {
  return {{"type", "array"}, {"items", item}};
}

/// Both ends of an edge are required, including the port of a serial reader.
auto EdgeSchema() -> QJsonObject {
  return AutomationClosedParamsSchema(
      {{"from_node", kText}, {"from_port", kText}, {"to_node", kText}, {"to_port", kText}},
      {"from_node", "from_port", "to_node", "to_port"});
}

auto ReadEdge(const QJsonObject& edge) -> PipelineSceneEdge {
  return {NodeId{edge.value("from_node").toString().toStdString()},
          PortId{edge.value("from_port").toString().toStdString()},
          NodeId{edge.value("to_node").toString().toStdString()},
          PortId{edge.value("to_port").toString().toStdString()}};
}

auto ReadEdges(const QJsonValue& edges) -> std::vector<PipelineSceneEdge> {
  std::vector<PipelineSceneEdge> result;
  for (const auto& value : edges.toArray()) result.push_back(ReadEdge(value.toObject()));
  return result;
}

auto PortIds(std::span<const PortDescriptor> ports) -> QJsonArray {
  QJsonArray ids;
  for (const auto& port : ports) ids.append(Text(port.id.Value()));
  return ids;
}

/// Enumerate owners and bindings independently so a shared output retains every reader.
auto GraphResult(const ui::EditorSessionController& editor, const PipelineGraph& graph)
    -> QJsonObject {
  QJsonArray nodes;
  for (const auto& node : graph.Nodes()) {
    QJsonObject item{{"node_id", Text(node->Id().Value())},
                     {"type", Text(node->Type().Text())},
                     {"name", Text(node->DisplayName())},
                     {"inputs", PortIds(node->InputPorts())},
                     {"outputs", PortIds(node->OutputPorts())}};
    if (const auto* grade = dynamic_cast<const ColorGradeNodeModel*>(node.get())) {
      item.insert("detached", graph.IsDetachedColorGrade(grade->Id()));
      item.insert("visible", grade->Enabled());
      item.insert("deletion_protected", grade->DeletionProtected());
      item.insert("mix", grade->Mix());
    } else if (const auto* mixer = dynamic_cast<const MixerNodeModel*>(node.get());
               mixer && mixer->Mode()) {
      item.insert("mode", kModes.at(static_cast<int>(*mixer->Mode())));
    }
    nodes.append(item);
  }
  QJsonArray edges;
  for (const auto& edge : graph.Edges()) {
    edges.append(QJsonObject{{"from_node", Text(edge.from_node.Value())},
                             {"from_port", Text(edge.from_port.Value())},
                             {"to_node", Text(edge.to_node.Value())},
                             {"to_port", Text(edge.to_port.Value())}});
  }
  const auto& history = editor.history_snapshot();
  return {{"element_id", static_cast<qint64>(editor.element_id())},
          {"image_id", static_cast<qint64>(editor.image_id())},
          {"version_id", QString::fromStdString(history.active_version_id.ToString())},
          {"head_commit", HeadValue(history)},
          {"nodes", nodes},
          {"edges", edges}};
}

auto GraphSchema() -> QJsonObject {
  const auto ports = ArrayOf(kText);
  const auto node =
      AutomationClosedParamsSchema({{"node_id", kText},
                                    {"type", kText},
                                    {"name", kText},
                                    {"inputs", ports},
                                    {"outputs", ports},
                                    {"detached", kFlag},
                                    {"visible", kFlag},
                                    {"deletion_protected", kFlag},
                                    {"mix", kMix},
                                    {"mode", QJsonObject{{"type", "string"}, {"enum", kModes}}}},
                                   {"node_id", "type", "name", "inputs", "outputs"});
  const QJsonObject number{{"type", "integer"}};
  return AutomationClosedParamsSchema(
      {{"element_id", number},
       {"image_id", number},
       {"version_id", kText},
       {"head_commit", kHead},
       {"nodes", ArrayOf(node)},
       {"edges", ArrayOf(EdgeSchema())}},
      {"element_id", "image_id", "version_id", "head_commit", "nodes", "edges"});
}

/// A write names the affected owner. A new Grade takes precedence over the original owner.
enum class Target { Grade, Mixer, Graph, Visibility };

using Submit = std::function<EditorSessionResult(ui::EditorSessionController&, const NodeId&,
                                                 const QJsonObject&, EditCommitAttribution)>;

/// Complete only after the owner and, when requested, the frame. A frame failure cannot undo a
/// commit.
void CompleteEdit(const QPointer<AutomationCommandWait>& wait, ui::EditorSessionController* editor,
                  Target target, NodeId id, const std::optional<OperationFailure>& failure) {
  if (!wait) return;
  if (failure && !failure->committed_) {
    wait->SendOwnerError(failure->code_, failure->message_);
    return;
  }
  AfterQueuedChanges(wait, [wait, editor, target, id = std::move(id), failure] {
    if (!wait) return;
    const auto head = HeadValue(editor->history_snapshot());
    if (failure) {
      wait->SendError(failure->code_, failure->message_,
                      QJsonObject{{"reason", failure->message_}, {"head_commit", head}});
      return;
    }
    QJsonObject result;
    if (target == Target::Visibility) {
      const auto document = editor->pipeline_document();
      const auto entry    = document ? ColorGradeEntry(*document, id) : std::nullopt;
      if (!entry) {
        wait->SendOwnerError(AutomationErrorCode::Failed,
                             "The Color Grade is no longer in the document.");
        return;
      }
      result = *entry;
    }
    if (!id.Empty()) result.insert("node_id", Text(id.Value()));
    result.insert("head_commit", head);
    wait->SendResult(result);
  });
}

/// The registry checks control and the closed schema before this handler reads the live document.
auto NodeWrite(ui::ApplicationModuleHost* host, QString method, QString description, Target target,
               QJsonObject fields, QJsonArray required, Submit submit) -> AutomationCommandSpec {
  AutomationCommandSpec spec;
  spec.method        = std::move(method);
  spec.description   = std::move(description);
  spec.changes_state = true;
  if (target != Target::Graph) {
    fields.insert("node_id", kText);
    required.append("node_id");
  }
  fields.insert("note", kText);
  spec.params_schema = AutomationClosedParamsSchema(fields, required);
  auto properties = target == Target::Visibility ? ColorGradeSchema().value("properties").toObject()
                                                 : QJsonObject{{"node_id", kText}};
  properties.insert("head_commit", kHead);
  auto outputs =
      target == Target::Visibility ? ColorGradeSchema().value("required").toArray() : QJsonArray{};
  outputs.append("head_commit");
  spec.result_schema = AutomationClosedParamsSchema(properties, outputs);
  spec.handler       = [host, target, submit = std::move(submit)](const QJsonObject& params,
                                                            AutomationReply    reply) {
    auto* editor = OpenEditor(host, reply);
    if (!editor) return;
    if (const auto refusal = editor->NodeWriteRefusal(); !refusal.isEmpty()) {
      SendAutomationOwnerError(reply, AutomationErrorCode::Rejected, refusal);
      return;
    }
    const auto document = editor->pipeline_document();
    if (!document) {
      SendAutomationOwnerError(reply, AutomationErrorCode::NotReady,
                                     "The editor document is not available.");
      return;
    }
    NodeId      id{params.value("node_id").toString().toStdString()};
    const auto* node  = document->Graph().FindNode(id);
    const auto* grade = dynamic_cast<const ColorGradeNodeModel*>(node);
    if (target == Target::Mixer && !dynamic_cast<const MixerNodeModel*>(node)) {
      SendAutomationParamError(reply, "/node_id", "Expected a Mixer in the open image.");
      return;
    }
    if ((target == Target::Grade || target == Target::Visibility) && !grade) {
      SendAutomationParamError(reply, "/node_id", "Expected a Color Grade in the open image.");
      return;
    }
    if (params.contains("name") && params.value("name").toString().trimmed().isEmpty()) {
      SendAutomationParamError(reply, "/name", "A Grade name cannot be blank.");
      return;
    }
    QPointer<AutomationCommandWait> wait = new AutomationCommandWait(std::move(reply), host);
    if (grade && ((params.contains("mix") &&
                   grade->Mix() == static_cast<float>(params.value("mix").toDouble())) ||
                  (params.contains("name") &&
                   Text(grade->DisplayName()) == params.value("name").toString()))) {
      CompleteEdit(wait, editor, target, id, {});
      return;
    }
    auto operation = OperationWait::BeginNode(
        editor, wait,
        [wait, editor, target, id](std::optional<OperationFailure> failure, NodeId inserted) {
          CompleteEdit(wait, editor, target, inserted.Empty() ? id : inserted, failure);
        });
    const auto result = submit(
        *editor, id, params,
        {std::string(kEditCommitAuthorAgent), params.value("note").toString().toStdString()});
    if (EditorSessionResultIsFailure(result.kind)) {
      operation->Fail({AutomationErrorCode::Rejected, QString::fromStdString(result.message)});
      return;
    }
    operation->Start(result.operation_id);
  };
  return spec;
}

}  // namespace

auto RegisterAutomationNodeCommands(AutomationCommandRegistry& registry,
                                    ui::ApplicationModuleHost* host, QString* error) -> bool {
  bool                  ok           = true;
  const QJsonObject     grade_schema = ColorGradeSchema();

  AutomationCommandSpec list;
  list.method      = QStringLiteral("nodes.list");
  list.description = QStringLiteral(
      "Returns the Color Grades of the open image with their visibility: first the Color Grades "
      "on the image path from Develop to the display transform, in that order, then the "
      "detached Color Grades in document order.");
  list.params_schema = AutomationClosedParamsSchema();
  list.result_schema = AutomationObjectSchema(
      QJsonObject{{"color_grades", QJsonObject{{"type", "array"}, {"items", grade_schema}}}},
      QJsonArray{"color_grades"});
  list.handler = [host](const QJsonObject&, AutomationReply reply) {
    ui::EditorSessionController* editor = OpenEditor(host, reply);
    if (editor == nullptr) {
      return;
    }
    const auto document = editor->pipeline_document();
    if (!document) {
      SendAutomationOwnerError(reply, AutomationErrorCode::NotReady,
                               QStringLiteral("The editor document is not available."));
      return;
    }
    reply.SendResult(QJsonObject{{"color_grades", ColorGradeList(*document)}});
  };
  RegisterOrFail(registry, std::move(list), &ok, error);

  AutomationCommandSpec graph;
  graph.method = "nodes.graph";
  graph.description =
      "Read the committed image graph. Inputs are in saved order. The last Layer input is "
      "foreground.";
  graph.params_schema = AutomationClosedParamsSchema();
  graph.result_schema = GraphSchema();
  graph.handler       = [host](const QJsonObject&, AutomationReply reply) {
    auto* editor = OpenEditor(host, reply);
    if (!editor) return;
    const auto document = editor->pipeline_document();
    if (!document) {
      SendAutomationOwnerError(reply, AutomationErrorCode::NotReady,
                                     "The editor document is not available.");
      return;
    }
    reply.SendResult(GraphResult(*editor, document->Graph()));
  };
  RegisterOrFail(registry, std::move(graph), &ok, error);

  const auto add = [&](QString method, QString description, Target target, QJsonObject fields,
                       QJsonArray required, Submit submit) {
    RegisterOrFail(registry,
                   NodeWrite(host, std::move(method), std::move(description), target, fields,
                             required, std::move(submit)),
                   &ok, error);
  };
  add("nodes.set_visibility",
      "Show or hide one Grade. The same value adds no commit. A frame failure includes the "
      "committed head.",
      Target::Visibility, {{"visible", kFlag}}, {"visible"},
      [](auto& editor, const NodeId& id, const QJsonObject& p, auto author) {
        return editor.RequestSetColorGradeEnabled(id, p.value("visible").toBool(),
                                                  std::move(author));
      });
  add("nodes.rename", "Rename one Grade.", Target::Grade, {{"name", kText}}, {"name"},
      [](auto& editor, const NodeId& id, const QJsonObject& p, auto author) {
        return editor.RequestRenameColorGrade(id, p.value("name").toString().toStdString(),
                                              std::move(author));
      });
  add("nodes.set_protection", "Set deletion protection on a Grade.", Target::Grade,
      {{"deletion_protected", kFlag}}, {"deletion_protected"},
      [](auto& editor, const NodeId& id, const QJsonObject& p, auto author) {
        return editor.RequestSetColorGradeDeletionProtected(
            id, p.value("deletion_protected").toBool(), std::move(author));
      });
  add("nodes.set_mix", "Set the Grade contribution from 0 to 1.", Target::Grade, {{"mix", kMix}},
      {"mix"}, [](auto& editor, const NodeId& id, const QJsonObject& p, auto author) {
        return editor.RequestSetColorGradeMix(id, static_cast<float>(p.value("mix").toDouble()),
                                              std::move(author));
      });
  add("nodes.remove", "Remove a detached Grade or bridge its two serial neighbors.", Target::Grade,
      {}, {}, [](auto& editor, const NodeId& id, const QJsonObject&, auto author) {
        return editor.RequestRemoveColorGradeAndBridge(id, std::move(author));
      });

  const auto topology = [&](QString method, QString description, Target target, QJsonObject fields,
                            QJsonArray required, auto make) {
    add(method, description, target, fields, required,
        [make](auto& editor, const NodeId& id, const QJsonObject& p, auto author) {
          return editor.RequestMixerEdit(make(id, p), std::move(author));
        });
  };
  topology("nodes.create", "Create a clean detached Grade. Use nodes.insert for a connected Grade.",
           Target::Graph, {}, {},
           [](const NodeId&, const QJsonObject&) { return MixerEdit{{}, AddDetachedGrade{}}; });
  topology("nodes.duplicate",
           "Duplicate one Grade on this photo with its adjustments and masks. "
           "Return the new detached Grade ID. Existing connections stay unchanged.",
           Target::Grade, {}, {},
           [](const NodeId& id, const QJsonObject&) { return MixerEdit{id, DuplicateGrade{}}; });
  topology("nodes.move", "Move a Grade to another Grade's position in the same serial segment.",
           Target::Grade, {{"target_id", kText}}, {"target_id"},
           [](const NodeId& id, const QJsonObject& p) {
             return MixerEdit{
                 id, MoveSerialGrade{NodeId{p.value("target_id").toString().toStdString()}}};
           });
  const QJsonObject action{{"type", "string"}, {"enum", QJsonArray{"serial", "parallel", "layer"}}};
  topology("nodes.insert",
           "Insert on one live edge. Return the last new Grade as node_id. "
           "Parallel on Global -> DRT creates (Global, New) -> Parallel -> DRT. "
           "Both read the input of Global. To share Global, insert Serial on Global -> DRT, "
           "read Serial -> DRT with nodes.graph, then insert Parallel on that edge. "
           "Result: Global -> (Serial, New) -> Parallel -> DRT.",
           Target::Graph, {{"action", action}, {"edge", EdgeSchema()}}, {"action", "edge"},
           [](const NodeId&, const QJsonObject& p) {
             const auto name = p.value("action").toString();
             const auto kind = name == "serial"     ? ConnectedNodeAction::Serial
                               : name == "parallel" ? ConnectedNodeAction::Parallel
                                                    : ConnectedNodeAction::Layer;
             return MixerEdit::Insert(kind, ReadEdge(p.value("edge").toObject()));
           });
  const auto edges = ArrayOf(EdgeSchema());
  topology(
      "nodes.rewire", "Replace exact bindings in one edit. The final graph must be complete.",
      Target::Graph, {{"disconnect", edges}, {"connect", edges}}, {"disconnect", "connect"},
      [](const NodeId&, const QJsonObject& p) {
        return MixerEdit{
            {}, RewireScene{}, ReadEdges(p.value("disconnect")), ReadEdges(p.value("connect"))};
      });
  topology("mixers.add_input", "Append a clean Grade at the split, or use an existing producer_id.",
           Target::Mixer, {{"producer_id", kText}}, {}, [](const NodeId& id, const QJsonObject& p) {
             if (!p.contains("producer_id")) return MixerEdit{id, AddCleanMixerInput{}};
             return MixerEdit{
                 id, AddMixerInput{NodeId{p.value("producer_id").toString().toStdString()}}};
           });
  topology("mixers.reconnect", "Replace one port's producer. Preserve other readers.",
           Target::Mixer, {{"port_id", kText}, {"producer_id", kText}}, {"port_id", "producer_id"},
           [](const NodeId& id, const QJsonObject& p) {
             return MixerEdit{
                 id, ReconnectMixerInput{PortId{p.value("port_id").toString().toStdString()},
                                         NodeId{p.value("producer_id").toString().toStdString()}}};
           });
  topology("mixers.remove_input", "Remove one named input. Keep at least two.", Target::Mixer,
           {{"port_id", kText}}, {"port_id"}, [](const NodeId& id, const QJsonObject& p) {
             return MixerEdit{
                 id, RemoveMixerInput{PortId{p.value("port_id").toString().toStdString()}}};
           });
  topology("mixers.reorder", "Supply every port ID once in saved order.", Target::Mixer,
           {{"order", ArrayOf(kText)}}, {"order"}, [](const NodeId& id, const QJsonObject& p) {
             ReorderMixerInputs reorder;
             for (const auto& port : p.value("order").toArray())
               reorder.order.emplace_back(port.toString().toStdString());
             return MixerEdit{id, std::move(reorder)};
           });
  const QJsonObject kind{{"type", "string"}, {"enum", QJsonArray{"parallel", "layer"}}};
  topology("mixers.convert", "Change Mixer kind without changing bindings.", Target::Mixer,
           {{"kind", kind}}, {"kind"}, [](const NodeId& id, const QJsonObject& p) {
             return MixerEdit{
                 id, ConvertMixer{p.value("kind").toString() == "parallel" ? MixerKind::Parallel
                                                                           : MixerKind::Layer}};
           });
  topology("mixers.set_mode", "Set the Layer blend mode.", Target::Mixer,
           {{"mode", QJsonObject{{"type", "string"}, {"enum", kModes}}}}, {"mode"},
           [](const NodeId& id, const QJsonObject& p) {
             auto mode = std::find(kModes.begin(), kModes.end(), p.value("mode"));
             return MixerEdit{id, SetLayerMode{static_cast<LayerMode>(mode - kModes.begin())}};
           });
  topology("mixers.remove",
           "Bypass each surviving consumer with an explicit edge. Additional Mixer IDs are removed "
           "together.",
           Target::Mixer, {{"bypass", edges}, {"additional_mixers", ArrayOf(kText)}}, {"bypass"},
           [](const NodeId& id, const QJsonObject& p) {
             RemoveMixer remove;
             for (const auto& value : p.value("additional_mixers").toArray())
               remove.additional_mixers.emplace_back(value.toString().toStdString());
             return MixerEdit{id, std::move(remove), {}, ReadEdges(p.value("bypass"))};
           });

  return ok;
}

}  // namespace altraw::automation
