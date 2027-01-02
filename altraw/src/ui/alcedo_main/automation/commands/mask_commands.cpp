//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QString>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "app/ai_model_package_service.hpp"
#include "app/editor_mask_creation_controller.hpp"
#include "app/editor_mask_edit.hpp"
#include "app/editor_session_service.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/history/edit_commit_attribution.hpp"
#include "edit/mask/ai_mask_recipe.hpp"
#include "edit/mask/analytic_mask_edit.hpp"
#include "edit/mask/linear_gradient_mask_geometry.hpp"
#include "edit/mask/mask_expression.hpp"
#include "edit/mask/mask_model.hpp"
#include "edit/mask/radial_mask_geometry.hpp"
#include "json.hpp"
#include "ui/alcedo_main/album_backend/editor_ai_mask_tool.hpp"
#include "ui/alcedo_main/album_backend/editor_mask_creation_adapter.hpp"
#include "ui/alcedo_main/album_backend/editor_node_controller.hpp"
#ifdef ALCEDO_ENABLE_BRUSH_MASK
#include "ui/alcedo_main/album_backend/editor_brush_controls.hpp"
#endif
#include "ui/alcedo_main/automation/automation_command_support.hpp"
#include "ui/alcedo_main/automation/automation_editor_commands.hpp"
#include "ui/alcedo_main/automation/automation_editor_operation.hpp"
#include "ui/edit_viewer/mask_edit_geometry.hpp"

namespace altraw::automation {
namespace {
using Action = EditorMaskEdit::Action;

const QJsonObject kText{{"type", "string"}};
const QJsonObject kFlag{{"type", "boolean"}};
const QJsonObject kNumber{{"type", "number"}};
/// Use the shortest decimal that reads back to the model float. Widening 0.015f directly
/// would publish a lower bound below 0.015 and make a listed endpoint unsafe to resubmit.
auto              Decimal(float value) -> double {
  char       buffer[64];
  const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
  return QString::fromLatin1(buffer, result.ptr - buffer).toDouble();
}

/// Range in the coordinate or color units that the caller supplies.
auto Bounded(QString units, double low = 0, double high = 1, const char* lower = "minimum",
             const char* upper = "maximum") -> QJsonObject {
  return {{"type", "number"}, {"description", units}, {lower, low}, {upper, high}};
}

const QJsonObject kPoint =
    AutomationClosedParamsSchema({{"x", Bounded("Fraction of reference width from the left.")},
                                  {"y", Bounded("Fraction of reference height from the top.")}},
                                 {"x", "y"});
const QJsonObject kHead{{"type", QJsonArray{"string", "null"}}};
const QJsonArray  kOperations{"add", "intersect", "subtract", "xor", "complement"};

auto              Text(std::string_view value) -> QString {
  return QString::fromUtf8(value.data(), static_cast<qsizetype>(value.size()));
}

auto Head(const ui::EditorSessionController& editor) -> QJsonValue {
  const auto& history = editor.history_snapshot();
  return history.active_head ? QJsonValue(QString::fromStdString(history.active_head->ToString()))
                             : QJsonValue(QJsonValue::Null);
}

auto ListOf(const QJsonObject& item) -> QJsonObject { return {{"type", "array"}, {"items", item}}; }

/// Null clears an axis and its exclusion. The range owner checks interval width and wrapping.
auto Fields() -> QJsonObject {
  auto hue = AutomationClosedParamsSchema(
      {{"hue_start", Bounded("OkLCh hue in degrees.", 0, 360, "minimum", "exclusiveMaximum")},
       {"hue_end", Bounded("OkLCh hue in degrees.", 0, 360, "exclusiveMinimum")},
       {"softness", Bounded("Transition in degrees.", 0, kColorRangeMaximumSoftnessDegrees,
                            "exclusiveMinimum")},
       {"min_chroma", Bounded("OkLCh chroma.", Decimal(kColorRangeMinimumMinChroma),
                              Decimal(kColorRangeMaximumMinChroma))}},
      {"hue_start", "hue_end", "softness"});
  hue["description"] = QString(
                           "Minimum counterclockwise width in degrees is %1. Hue can wrap through "
                           "zero. Null clears the range.")
                           .arg(kColorRangeMinimumWidthDegrees);
  auto luminance = AutomationClosedParamsSchema(
      {{"low", Bounded("OkLab L.")},
       {"high", Bounded("OkLab L.")},
       {"softness",
        Bounded("Transition in OkLab L.", 0, kLuminanceRangeMaximumSoftness, "exclusiveMinimum")}},
      {"low", "high", "softness"});
  luminance["description"] =
      QString("High minus low must be at least %1 OkLab L. Null clears the range.")
          .arg(Decimal(kLuminanceRangeMinimumWidth));
  hue["type"]       = QJsonArray{"object", "null"};
  luminance["type"] = QJsonArray{"object", "null"};
  return {
      {"name", kText},
      {"enabled", kFlag},
      {"invert", kFlag},
      {"opacity", Bounded("Fraction of mask coverage.")},
      {"deletion_protected", kFlag},
      {"color_range", hue},
      {"luminance_range", luminance},
      {"range_mode", QJsonObject{{"type", "string"},
                                 {"enum", QJsonArray{"include", "exclude_hue", "exclude_luminance",
                                                     "exclude_each", "exclude_overlap"}}}}};
}

auto GeometrySchema() -> QJsonObject {
  return AutomationClosedParamsSchema(
      {{"center", kPoint},
       {"radius_x", Bounded("Fraction of the short side.", 0, 1, "exclusiveMinimum")},
       {"radius_y", Bounded("Fraction of the short side.", 0, 1, "exclusiveMinimum")},
       {"rotation", QJsonObject{{"type", "number"}, {"description", "Radians."}}},
       {"inner_feather", Bounded("Fraction of the short side.")},
       {"outer_feather", Bounded("Fraction of the short side.")},
       {"start", kPoint},
       {"end", kPoint}});
}

auto StrokesSchema() -> QJsonObject {
  auto points         = ListOf(kPoint);
  points["minItems"]  = 1;
  auto strokes        = ListOf(AutomationClosedParamsSchema(
      {{"mode", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"paint", "erase"}}}},
              {"size", Bounded("Diameter as a fraction of the short side. At least one reference pixel.",
                               0, 1, "exclusiveMinimum")},
              {"feather", Bounded("Fraction of the short side. At most half the diameter.", 0, 0.5)},
              {"flow", Bounded("Stroke strength. Below 1, separate paint strokes build up coverage. "
                                      "Within one stroke, only the strongest dab at each pixel counts.")},
              {"points", points}},
      {"mode", "size", "feather", "flow", "points"}));
  strokes["minItems"] = 1;
  return strokes;
}

auto Point(const QJsonValue& value) -> Vector2 {
  const auto point = value.toObject();
  return {static_cast<float>(point.value("x").toDouble()),
          static_cast<float>(point.value("y").toDouble())};
}

auto Coordinates(Vector2 point) -> QJsonObject { return {{"x", point.x}, {"y", point.y}}; }

/// The short-side units of the API describe distances along the shorter ellipse radius.
/// The stored feather is a fraction of the local radius and scales with the ellipse.
auto Geometry(const MaskSource& source, Extent2D extent) -> QJsonObject {
  const float side = static_cast<float>(std::min(extent.width, extent.height));
  if (const auto* radial = std::get_if<RadialMaskSource>(&source)) {
    const float x = radial->major_radius * extent.width / side;
    const float y = radial->minor_radius * extent.height / side;
    return {{"center", Coordinates({radial->center_x, radial->center_y})},
            {"radius_x", x},
            {"radius_y", y},
            {"rotation", radial->rotation},
            {"inner_feather", radial->inner_feather * std::min(x, y)},
            {"outer_feather", radial->outer_feather * std::min(x, y)}};
  }
  if (const auto* linear = std::get_if<LinearGradientMaskSource>(&source)) {
    const auto endpoint = [&](float sign) {
      return Coordinates(LinearGradientPointAlongNormal(
          linear->origin_x, linear->origin_y, linear->normal_x, linear->normal_y,
          RadialReferenceAspect(extent), sign * 0.5f * linear->transition_distance));
    };
    return {{"start", endpoint(-1)}, {"end", endpoint(1)}};
  }
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  if (const auto* brush = std::get_if<BrushMaskSource>(&source))
    return {{"translation_px", Coordinates(brush->placement_translation)},
            {"feather_px", brush->feather_radius}};
#endif
  const auto& ai     = std::get<AiSegmentationMaskSource>(source);
  const auto& bounds = ai.descriptor.reference_bounds;
  return {{"reference_bounds",
           QJsonObject{{"x", bounds.x}, {"y", bounds.y}, {"w", bounds.w}, {"h", bounds.h}}},
          {"recipe",
           QJsonDocument::fromJson(QByteArray::fromStdString(AiMaskRecipeToJson(ai.recipe).dump()))
               .array()},
          {"feather_px", ai.edge.feather_px},
          {"expand_px", ai.edge.expand_px},
          {"analysis_width", static_cast<qint64>(ai.analysis_extent.width)},
          {"analysis_height", static_cast<qint64>(ai.analysis_extent.height)}};
}

/// Return storage order and postfix expression separately. Null denotes implicit addition.
auto ReadMasks(const ColorGradeNodeModel& grade, Extent2D extent) -> QJsonObject {
  QJsonArray items, order, terms;
  for (const auto& mask : grade.Masks()) {
    const auto id    = Text(mask.id.Value());
    auto       row   = QJsonObject{{"mask_id", id},
                                   {"name", Text(mask.display_name)},
                                   {"kind", Text(MaskSourceKindText(GetMaskSourceKind(mask.source)))},
                                   {"geometry", Geometry(mask.source, extent)},
                                   {"enabled", mask.enabled},
                                   {"invert", mask.invert},
                                   {"deletion_protected", mask.deletion_protected},
                                   {"opacity", mask.opacity},
                                   {"range_mode", Text(MaskRangeModeText(mask.range_mode))}};
    const auto range = [](const nlohmann::json& value) -> QJsonValue {
      if (value.is_null()) return QJsonValue::Null;
      QJsonObject result;
      for (const auto& [key, number] : value.items())
        result.insert(Text(key), Decimal(number.get<float>()));
      return result;
    };
    row["color_range"]     = range(ColorRangeToJson(mask.color_range));
    row["luminance_range"] = range(LuminanceRangeToJson(mask.luminance_range));
    items.append(row);
    if (grade.Expression().empty()) order.append(id);
  }
  for (const auto& term : grade.Expression()) {
    if (term.op == MaskOp::Leaf) {
      order.append(Text(term.mask.Value()));
      terms.append(QJsonObject{{"op", "leaf"}, {"mask_id", Text(term.mask.Value())}});
    } else if (term.op == MaskOp::Group) {
      terms.append(QJsonObject{{"op", "group"}, {"enabled", term.enabled}});
    } else {
      terms.append(QJsonObject{{"op", kOperations.at(static_cast<int>(term.op) - 1)}});
    }
  }
  return {{"node_id", Text(grade.Id().Value())},
          {"masks", items},
          {"operand_order", order},
          {"expression", terms.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(terms)}};
}

/// Require a complete geometry for the specified kind. Reject mixed fields before submission.
auto ReadGeometry(const QString& kind, const QJsonObject& geometry, Extent2D extent) -> MaskSource {
  const auto number = [&](const char* key) {
    return static_cast<float>(geometry.value(key).toDouble());
  };
  if (kind == "linear_gradient") {
    if (geometry.size() != 2 || !geometry.contains("start") || !geometry.contains("end"))
      throw std::invalid_argument("Linear Gradient needs start and end points");
    auto source = LinearFromEndpoints(Point(geometry.value("start")), Point(geometry.value("end")),
                                      RadialReferenceAspect(extent));
    if (!LinearCreationIsValid(source)) throw std::invalid_argument("The endpoints must differ");
    return source;
  }
  if (kind != "radial" || geometry.size() != 6 || geometry.contains("start") ||
      geometry.contains("end"))
    throw std::invalid_argument(
        "Radial needs center, radius_x, radius_y, rotation, inner_feather and outer_feather");
  const auto  center = Point(geometry.value("center"));
  const float side   = static_cast<float>(std::min(extent.width, extent.height));
  const float radius = std::min(number("radius_x"), number("radius_y"));
  if (radius <= 0) throw std::invalid_argument("Both radii must be positive");
  RadialMaskSource source{center.x,
                          center.y,
                          number("radius_x") * side / extent.width,
                          number("radius_y") * side / extent.height,
                          number("rotation"),
                          number("inner_feather") / radius,
                          number("outer_feather") / radius};
  if (!RadialCreationIsValid(source)) throw std::invalid_argument("Invalid radial geometry");
  return source;
}

#ifdef ALCEDO_ENABLE_BRUSH_MASK
/// Map the complete stroke list once. Size is diameter and feather is the soft edge width.
void ReadStrokes(const QJsonArray& strokes, Extent2D extent, EditorMaskEdit& edit, QString& path) {
  edit.reference   = extent;
  const float side = static_cast<float>(std::min(extent.width, extent.height));
  for (qsizetype n = 0; n < strokes.size(); ++n) {
    const auto stroke = strokes.at(n).toObject();
    path              = QString("/strokes/%1/size").arg(n);
    BrushInput input{};
    input.radius = static_cast<float>(stroke.value("size").toDouble()) * side * 0.5f;
    if (input.radius < 0.5f)
      throw std::invalid_argument("Brush diameter must be at least one reference pixel");
    path                = QString("/strokes/%1/feather").arg(n);
    const float feather = static_cast<float>(stroke.value("feather").toDouble()) * side;
    if (feather > input.radius) throw std::invalid_argument("Feather exceeds the Brush radius");
    input.hardness = 1.0f - feather / input.radius;
    input.strength = static_cast<float>(stroke.value("flow").toDouble());
    input.mode = stroke.value("mode") == "paint" ? BrushStrokeMode::Paint : BrushStrokeMode::Erase;
    const auto points = stroke.value("points").toArray();
    for (qsizetype i = 0; i < points.size(); ++i) {
      input.point = MaskEditGeometry::ReferencePixelsFromNormalized(Point(points.at(i)), extent);
      input.kind  = i == 0 ? BrushInput::Kind::Begin : BrushInput::Kind::Append;
      if (i == 0 || i + 1 < points.size()) edit.strokes.push_back(input);
    }
    input.kind = BrushInput::Kind::Finish;
    edit.strokes.push_back(input);
  }
}
#endif

/// Decode only the requested fields. The Grade owner handles ranges and their reset rules.
void ReadEdit(EditorMaskEdit& edit, const MaskModel* mask, const QJsonObject& params,
              Extent2D extent, QString& path) {
  if (edit.action == Action::Operation) {
    edit.operation = static_cast<MaskOp>(
        std::find(kOperations.begin(), kOperations.end(), params.value("operation")) -
        kOperations.begin() + 1);
    return;
  }
  if (edit.action == Action::Move) {
    edit.destination = params.value("index").toInt(-1);
    return;
  }
  if (edit.action == Action::Remove) return;
  const QString kind = mask ? Text(MaskSourceKindText(GetMaskSourceKind(mask->source)))
                            : params.value("kind").toString();
  QJsonObject   fields;
  static const auto allowed = Fields();
  for (auto it = allowed.begin(); it != allowed.end(); ++it)
    if (params.contains(it.key()))
      fields.insert(it.key() == "name" ? "display_name" : it.key(), params.value(it.key()));
  path = "/name";
  if (fields.contains("display_name") &&
      fields.value("display_name").toString().trimmed().isEmpty())
    throw std::invalid_argument("A mask name cannot be blank");
  if (!fields.isEmpty())
    edit.fields =
        nlohmann::json::parse(QJsonDocument(fields).toJson(QJsonDocument::Compact).toStdString());
  // The owner also checks interval width, which depends on both endpoints.
  if (edit.fields.contains("color_range")) {
    path = "/color_range";
    (void)ColorRangeFromJson(edit.fields.at("color_range"));
  }
  if (edit.fields.contains("luminance_range")) {
    path = "/luminance_range";
    (void)LuminanceRangeFromJson(edit.fields.at("luminance_range"));
  }
  if (params.contains("empty")) {
    path = "/empty";
    if (!params.value("empty").toBool() || kind != "brush" || mask || params.contains("strokes") ||
        params.contains("geometry") || !fields.isEmpty())
      throw std::invalid_argument("Use empty=true only for a new Brush without strokes");
#ifdef ALCEDO_ENABLE_BRUSH_MASK
    edit.empty_brush = true;
    edit.reference   = extent;
#else
    throw std::invalid_argument("Brush support is unavailable in this build");
#endif
    return;
  }
  if (params.contains("strokes") || (kind == "brush" && !mask)) {
    path = "/strokes";
    if (kind != "brush" || !params.contains("strokes") || params.contains("geometry") ||
        !fields.isEmpty())
      throw std::invalid_argument(
          "Supply Brush strokes separately from geometry and field changes");
#ifdef ALCEDO_ENABLE_BRUSH_MASK
    ReadStrokes(params.value("strokes").toArray(), extent, edit, path);
#else
    throw std::invalid_argument("Brush support is unavailable in this build");
#endif
    return;
  }
  path = "/geometry";
  if (params.contains("geometry")) {
    edit.geometry = ReadGeometry(kind, params.value("geometry").toObject(), extent);
    ValidateMaskSource(*edit.geometry);
  } else if (fields.isEmpty())
    throw std::invalid_argument("Specify geometry, strokes or mask fields");
}

/// Keep owner refusal separate from failure to present an already committed edit.
auto WaitForMask(ui::EditorSessionController* editor, QPointer<AutomationCommandWait> wait,
                 QString grade, QString id = {}, ui::EditorAiMaskTool* tool = nullptr) {
  return OperationWait::BeginMask(
      editor, wait,
      [wait, editor, grade, id, tool](std::optional<OperationFailure> failure, MaskId inserted) {
        if (!wait) return;
        if (failure && !failure->committed_) {
          if (tool) tool->cancel();
          wait->SendOwnerError(failure->code_, failure->message_);
          return;
        }
        AfterQueuedChanges(wait, [wait, editor, grade,
                                  id = inserted.Empty() ? id : Text(inserted.Value()), failure] {
          if (!wait) return;
          QJsonObject result{{"node_id", grade}, {"mask_id", id}, {"head_commit", Head(*editor)}};
          if (failure) {
            result["reason"] = failure->message_;
            wait->SendError(failure->code_, failure->message_, result);
          } else
            wait->SendResult(result);
        });
      });
}

/// Submit an ordinary mask edit with its history note.
void Submit(ui::ApplicationModuleHost* host, ui::EditorSessionController* editor,
            EditorMaskEdit edit, const QString& note, AutomationReply reply) {
  auto* wait        = new AutomationCommandWait(std::move(reply), host);
  auto  operation   = WaitForMask(editor, wait, Text(edit.grade.Value()), Text(edit.mask.Value()));
  const auto result = host->editor_session_service()->EditMask(
      std::move(edit), {std::string(kEditCommitAuthorAgent), note.toStdString()});
  if (EditorSessionResultIsFailure(result.kind)) {
    operation->Fail({AutomationErrorCode::Rejected, QString::fromStdString(result.message)});
    return;
  }
  operation->Start(result.operation_id);
}

/// Open one candidate, run all components on its worker, then publish one asset and commit.
/// A queued connection lets the tool finish its stage before the next operation starts.
void AddAiMask(ui::ApplicationModuleHost* host, const NodeId& grade, const QJsonObject& params,
               AutomationReply reply) {
  auto* tool = host->ai_mask_tool();
  if (!tool || tool->active()) {
    SendAutomationOwnerError(reply, AutomationErrorCode::Rejected,
                             "AI Mask is unavailable or already open.");
    return;
  }
  AiMaskRecipe recipe;
  for (const auto& item : params.value("tasks").toArray()) {
    const auto step     = item.toObject();
    const auto task     = AiMaskTaskFromName(step.value("task").toString().toStdString());
    const bool subtract = step.value("operation") == "subtract";
    if (!task || (subtract && recipe.components.empty())) {
      SendAutomationParamError(reply, "/tasks", "Start with an additive AI Mask task.");
      return;
    }
    recipe.components.push_back(
        {subtract ? AiMaskComponentOperation::Subtract : AiMaskComponentOperation::Add,
         AiMaskTaskComponent{*task}});
  }
  const AiMaskEdgeAdjustment edge{static_cast<float>(params.value("feather_px").toDouble()),
                                  params.value("expand_px").toInt()};
  const auto                 note = params.value("note").toString().toStdString();
  auto*                      wait = new AutomationCommandWait(std::move(reply), tool);
  auto  operation = WaitForMask(host->editor_session(), wait, Text(grade.Value()), {}, tool);
  auto* steps     = new QObject(wait);
  QObject::connect(tool, &ui::EditorAiMaskTool::commitSubmitted, steps,
                   [steps, operation](std::uint64_t id) {
                     steps->deleteLater();
                     operation->Start(id);
                   });
  QObject::connect(
      tool, &ui::EditorAiMaskTool::busyChanged, steps,
      [wait, tool, recipe = std::move(recipe), edge, note, applied = false,
       ended = false]() mutable {
        if (ended || tool->busy()) return;
        const auto state  = tool->model_set_state();
        const auto error  = tool->error();
        QString    reason = error.value("detail").toString();
        if (reason.isEmpty()) reason = tool->notice_text();
        if (!state.isEmpty()) reason = "AI Mask model set: " + state;
        if (!tool->ready() || !reason.isEmpty() || !error.isEmpty() || wait->IsAnswered()) {
          if (reason.isEmpty()) reason = "The AI Mask edit did not finish.";
          auto data = AutomationOwnerErrorData(reason);
          if (!state.isEmpty()) data["model_set_state"] = state;
          ended = true;
          tool->cancel();
          wait->SendError(
              error.isEmpty() ? AutomationErrorCode::Rejected : AutomationErrorCode::Failed, reason,
              data);
          return;
        }
        if (!applied) {
          applied = true;
          tool->ApplyTasks(std::move(recipe), edge);
        } else {
          tool->Commit(EditCommitAttribution{std::string(kEditCommitAuthorAgent), note});
        }
      },
      Qt::QueuedConnection);
  tool->OpenNewMask(grade);
}

/// Read and write through the same explicit Grade lookup. Never use the selected mask.
void Dispatch(ui::ApplicationModuleHost* host, std::optional<Action> action,
              const QJsonObject& params, AutomationReply reply) {
  auto* editor = host->editor_session();
  if (!editor || !editor->has_image() || !host->editor_session_service()) {
    SendAutomationOwnerError(reply, AutomationErrorCode::NotReady, "No editor image is open.");
    return;
  }
  if (action) {
    if (const auto reason = editor->NodeWriteRefusal(); !reason.isEmpty()) {
      SendAutomationOwnerError(reply, AutomationErrorCode::Rejected, reason);
      return;
    }
  }
  const auto   document = editor->pipeline_document();
  const NodeId node{params.value("node_id").toString().toStdString()};
  const auto*  grade =
      document ? dynamic_cast<const ColorGradeNodeModel*>(document->Graph().FindNode(node))
                : nullptr;
  if (!grade) {
    SendAutomationParamError(reply, "/node_id", "Expected a Color Grade in the open image.");
    return;
  }
  const auto extent = AutomationReferenceExtent(*editor);
  if (extent.Empty()) {
    SendAutomationOwnerError(reply, AutomationErrorCode::NotReady,
                             "The reference image size is unavailable.");
    return;
  }
  if (action == Action::Add && params.contains("tasks")) {
    AddAiMask(host, node, params, std::move(reply));
    return;
  }
  if (!action) {
    auto result = ReadMasks(*grade, extent);
    result.insert("head_commit", Head(*editor));
    reply.SendResult(result);
    return;
  }
  EditorMaskEdit edit{*action, node, MaskId{params.value("mask_id").toString().toStdString()}};
  const auto*    mask = grade->FindMask(edit.mask);
  if (*action != Action::Add && !mask) {
    SendAutomationParamError(reply, "/mask_id", "The Grade does not contain this mask.");
    return;
  }
  QString path;
  try {
    ReadEdit(edit, mask, params, extent, path);
  } catch (const std::exception& ex) {
    SendAutomationParamError(reply, path, QString::fromUtf8(ex.what()));
    return;
  }
  Submit(host, editor, std::move(edit), params.value("note").toString(), std::move(reply));
}

auto ListSchema() -> QJsonObject {
  auto fields       = Fields();
  fields["kind"]    = kText;
  fields["mask_id"] = kText;
  auto geometry     = GeometrySchema().value("properties").toObject();
  geometry["translation_px"] =
      AutomationClosedParamsSchema({{"x", kNumber}, {"y", kNumber}}, {"x", "y"});
  geometry["reference_bounds"] = AutomationClosedParamsSchema(
      {{"x", kNumber}, {"y", kNumber}, {"w", kNumber}, {"h", kNumber}}, {"x", "y", "w", "h"});
  for (const auto* key : {"analysis_width", "analysis_height", "feather_px", "expand_px"})
    geometry.insert(key, kNumber);
  for (const auto* key : {"center", "start", "end"})
    geometry.insert(key, geometry.value("translation_px"));
  for (const auto* key : {"radius_x", "radius_y", "inner_feather", "outer_feather"})
    geometry.insert(key, kNumber);
  geometry["recipe"] = ListOf(QJsonObject{{"type", "object"}});
  fields["geometry"] = AutomationClosedParamsSchema(geometry);
  const auto row = AutomationClosedParamsSchema(fields, QJsonArray::fromStringList(fields.keys()));
  auto       expression = ListOf(AutomationClosedParamsSchema(
      {{"op", kText}, {"mask_id", kText}, {"enabled", kFlag}}, {"op"}));
  expression["type"]    = QJsonArray{"array", "null"};
  return AutomationClosedParamsSchema(
      {{"node_id", kText},
       {"head_commit", kHead},
       {"masks", ListOf(row)},
       {"operand_order", ListOf(kText)},
       {"expression", expression}},
      {"node_id", "head_commit", "masks", "operand_order", "expression"});
}

}  // namespace

auto RegisterAutomationMaskCommands(AutomationCommandRegistry& registry,
                                    ui::ApplicationModuleHost* host, bool gui, QString* error)
    -> bool {
  AutomationCommandSpec capabilities;
  capabilities.method        = "masks.capabilities";
  capabilities.description   = "Check Brush support or the usable AI Mask version before editing.";
  capabilities.params_schema = AutomationClosedParamsSchema(
      {{"kind", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"ai", "brush"}}}}}, {"kind"});
  capabilities.result_schema = AutomationClosedParamsSchema(
      {{"available", kFlag}, {"model_set_version", QJsonObject{{"type", "integer"}}}},
      {"available"});
  capabilities.handler = [host](const QJsonObject& params, AutomationReply reply) {
    if (params.value("kind") == "brush") {
      reply.SendResult(
          QJsonObject{{"available", host->editor_session()->mask_creation()->brush() != nullptr}});
      return;
    }
    try {
      const auto model = host->ai_model_packages()->ReadAiMaskModelSet();
      reply.SendResult(
          QJsonObject{{"available", model.availability == AiMaskModelSetAvailability::kReady},
                      {"model_set_version", static_cast<qint64>(model.version)}});
    } catch (const std::exception& ex) {
      SendAutomationOwnerError(reply, AutomationErrorCode::Failed, QString::fromUtf8(ex.what()));
    }
  };
  if (!registry.Register(std::move(capabilities), error)) return false;
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  if (gui) {
    AutomationCommandSpec paint;
    paint.method        = "masks.select_brush";
    paint.changes_state = true;
    paint.description =
        "Select a saved Brush in the GUI and start Paint. Flow and hardness are percentages.";
    paint.params_schema = AutomationClosedParamsSchema({{"node_id", kText},
                                                        {"mask_id", kText},
                                                        {"flow", Bounded("Percent", 1, 100)},
                                                        {"hardness", Bounded("Percent", 0, 100)}},
                                                       {"node_id", "mask_id", "flow", "hardness"});
    paint.result_schema = AutomationClosedParamsSchema({{"node_id", kText}, {"mask_id", kText}},
                                                       {"node_id", "mask_id"});
    paint.handler       = [host](const QJsonObject& params, AutomationReply reply) {
      auto*      editor  = host->editor_session();
      const auto refusal = editor->NodeWriteRefusal();
      if (!refusal.isEmpty()) {
        SendAutomationOwnerError(reply, AutomationErrorCode::Rejected, refusal);
        return;
      }
      const auto  node     = params.value("node_id").toString();
      const auto  id       = params.value("mask_id").toString();
      const auto  document = editor->pipeline_document();
      const auto* grade    = document ? dynamic_cast<const ColorGradeNodeModel*>(
                                         document->Graph().FindNode(NodeId{node.toStdString()}))
                                            : nullptr;
      const auto* mask     = grade ? grade->FindMask(MaskId{id.toStdString()}) : nullptr;
      if (!mask || !std::holds_alternative<BrushMaskSource>(mask->source)) {
        SendAutomationParamError(reply, "/mask_id", "Select a Brush on the requested Grade.");
        return;
      }
      auto* adapter = editor->mask_creation();
      auto* brush   = qobject_cast<ui::EditorBrushControls*>(adapter->brush());
      if (!brush || brush->busy()) {
        SendAutomationOwnerError(reply, AutomationErrorCode::Busy, "Brush unavailable or busy.");
        return;
      }
      if (auto* nodes = editor->node_selection_source()) nodes->selectNode(node);
      // The caller owns automation control. Queue the selection with the same owner as the UI.
      EditorMaskCreationCommand command;
      command.kind      = EditorMaskCreationCommandKind::SelectMask;
      command.node_id   = NodeId{node.toStdString()};
      command.mask_id   = MaskId{id.toStdString()};
      const auto result = host->editor_session_service()->EnqueueMaskCreation(std::move(command));
      if (EditorSessionResultIsFailure(result.kind)) {
        SendAutomationOwnerError(reply, AutomationErrorCode::Rejected,
                                       QString::fromStdString(result.message));
        return;
      }
      auto* wait = new AutomationCommandWait(std::move(reply), host);
      QObject::connect(editor, &ui::EditorSessionController::StateChanged, wait,
                             [wait, editor, adapter, brush, params, node, id] {
                         if (wait->IsAnswered() || editor->mask_creation_commands_pending()) return;
                         if (!adapter->active() || adapter->selected_mask_id() != id ||
                             adapter->selected_mask_node_id() != node || !brush->selected()) {
                           wait->SendOwnerError(AutomationErrorCode::Rejected,
                                                      "Cannot select Brush.");
                           return;
                         }
                         brush->UsePaintTip(params.value("hardness").toDouble(),
                                                  params.value("flow").toDouble());
                         wait->SendResult(QJsonObject{{"node_id", node}, {"mask_id", id}});
                       });
    };
    if (!registry.Register(std::move(paint), error)) return false;
  }
#endif
  const auto add = [&](QString method, QString description, std::optional<Action> action,
                       QJsonObject fields = {}, QJsonArray required = {}) {
    AutomationCommandSpec spec;
    spec.method        = std::move(method);
    spec.description   = std::move(description);
    spec.changes_state = action.has_value();
    fields["node_id"]  = kText;
    required.append("node_id");
    if (action) {
      fields["note"] = kText;
      if (*action != Action::Add) {
        fields["mask_id"] = kText;
        required.append("mask_id");
      }
    }
    spec.params_schema = AutomationClosedParamsSchema(fields, required);
    spec.result_schema = action
                             ? AutomationClosedParamsSchema(
                                   {{"node_id", kText}, {"mask_id", kText}, {"head_commit", kHead}},
                                   {"node_id", "mask_id", "head_commit"})
                             : ListSchema();
    spec.handler       = [host, action](const QJsonObject& params, AutomationReply reply) {
      Dispatch(host, action, params, std::move(reply));
    };
    return registry.Register(std::move(spec), error);
  };
  auto fields        = Fields();
  fields["geometry"] = GeometrySchema();
  fields["strokes"]  = StrokesSchema();
  QJsonArray tasks;
  for (int i = 0; i <= static_cast<int>(AiMaskTaskKind::Clothes); ++i)
    tasks.append(Text(AiMaskTaskName(static_cast<AiMaskTaskKind>(i))));
  auto steps        = ListOf(AutomationClosedParamsSchema(
      {{"task", QJsonObject{{"type", "string"}, {"enum", tasks}}},
              {"operation", QJsonObject{{"type", "string"}, {"enum", QJsonArray{"add", "subtract"}}}}},
      {"task"}));
  steps["minItems"] = 1;
  return add("masks.add_ai",
             "Commit one AI Mask from ordered tasks on a single analysis image. Default operation "
             "is add. Start with add. Portrait tasks need model set v2. A missing class cancels "
             "the entire candidate. Feather and Expand use analysis pixels.",
             Action::Add,
             {{"tasks", steps},
              {"feather_px", Bounded("Gaussian sigma.", 0, kAiMaskMaximumFeatherPx)},
              {"expand_px", QJsonObject{{"type", "integer"},
                                        {"minimum", -kAiMaskMaximumExpandPx},
                                        {"maximum", kAiMaskMaximumExpandPx}}}},
             {"tasks"}) &&
         add("masks.list",
             "Read stored masks, operand order and postfix expression. Null means implicit Add.",
             {}) &&
         add("masks.add",
             "Use uncropped top-left coordinates in 0..1. Radial geometry requires center, "
             "radius_x, radius_y, rotation in radians, inner_feather and outer_feather. Linear "
             "Gradient requires distinct points. Coverage defaults to 1 at start and 0 at end. "
             "Reversing the points swaps the covered side. Invert complements coverage. "
             "Brush uses ordered strokes or empty=true for zero coverage. Radii, feather and "
             "Brush diameter use the short side.",
             Action::Add,
             {{"kind", QJsonObject{{"type", "string"},
                                   {"enum", QJsonArray{"radial", "linear_gradient", "brush"}}}},
              {"geometry", GeometrySchema()},
              {"empty", kFlag},
              {"strokes", StrokesSchema()}},
             {"kind"}) &&
         add("masks.update",
             "Change fields or complete geometry in masks.add units. Null resets a range. Submit "
             "Brush strokes separately. Moving gradient endpoints keeps custom coverage values.",
             Action::Update, fields) &&
         add("masks.remove", "Remove one unprotected mask.", Action::Remove) &&
         add("masks.set_operation",
             "Set the incoming operation or toggle Complement on the operand. Source inversion "
             "stays unchanged.",
             Action::Operation,
             {{"operation", QJsonObject{{"type", "string"}, {"enum", kOperations}}}},
             {"operation"}) &&
         add("masks.move", "Move to a zero-based operand index within the group.", Action::Move,
             {{"index", QJsonObject{{"type", "integer"}, {"minimum", 0}}}}, {"index"});
}
}  // namespace altraw::automation
