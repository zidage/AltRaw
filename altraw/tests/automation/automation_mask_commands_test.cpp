//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <QFileInfo>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <variant>

#include "app/editor_mask_creation_controller.hpp"
#include "automation/automation_gui_session_fixture.hpp"
#include "edit/geometry/render_geometry_resolver.hpp"
#include "edit/mask/mask_expression.hpp"
#include "edit/mask/mask_model.hpp"
#include "ui/alcedo_main/automation/automation_editor_commands.hpp"

namespace altraw::automation {
namespace {
auto Point(double x, double y) -> QJsonObject { return {{"x", x}, {"y", y}}; }

auto Radial(double x = 0.5, double y = 0.5) -> QJsonObject {
  return {{"center", Point(x, y)}, {"radius_x", 0.1},       {"radius_y", 0.08},
          {"rotation", 0.35},      {"inner_feather", 0.01}, {"outer_feather", 0.02}};
}

class AutomationMaskCommandsTest : public AutomationGuiSessionFixture {
 protected:
  void Acquire() {
    ASSERT_TRUE(Result("control.acquire", {{"holder_name", "mask-test"}}).value("held").toBool());
    ASSERT_FALSE(grade.isEmpty());
  }
  void SetUp() override {
    AutomationGuiSessionFixture::SetUp();
    if (HasFatalFailure() || IsSkipped()) return;
    for (const auto& value : Result("nodes.graph").value("edges").toArray()) {
      const auto edge = value.toObject();
      if (edge.value("to_node") == "drt") {
        original = edge;
        grade    = edge.value("from_node").toString();
      }
    }
  }
  auto List(QString node = {}) -> QJsonObject {
    return Result("masks.list", {{"node_id", node.isEmpty() ? grade : node}});
  }
  auto Rows(QString node = {}) -> QJsonArray { return List(node).value("masks").toArray(); }
  auto Head() -> QJsonValue { return Result("editor.history").value("head_commit"); }

  /// Each effective command must reply after the one attributed child is visible.
  auto Write(const QString& method, QJsonObject params) -> QString {
    SCOPED_TRACE(method.toStdString());
    if (!params.contains("node_id")) params["node_id"] = grade;
    params["note"]     = method;
    const auto before  = Head();
    const auto answer  = Result(method, params);
    const auto history = Result("editor.history");
    EXPECT_NE(history.value("head_commit"), before);
    EXPECT_EQ(answer.value("head_commit"), history.value("head_commit"));
    int found = 0;
    for (const auto& row : history.value("commits").toArray()) {
      const auto commit = row.toObject();
      if (commit.value("position") != "current") continue;
      ++found;
      EXPECT_EQ(commit.value("parent_hash"), before);
      EXPECT_EQ(commit.value("author"), "agent");
      EXPECT_EQ(commit.value("note"), method);
    }
    EXPECT_EQ(found, 1);
    EXPECT_EQ(answer.value("node_id"), params.value("node_id"));
    const auto id = answer.value("mask_id").toString();
    EXPECT_FALSE(id.isEmpty());
    if (params.contains("mask_id")) EXPECT_EQ(id, params.value("mask_id").toString());
    return id;
  }

  auto Add(QJsonObject geometry = Radial()) -> QString {
    return Write("masks.add", {{"kind", "radial"}, {"geometry", geometry}});
  }

  void Reject(const QString& method, QJsonObject params) {
    SCOPED_TRACE(method.toStdString());
    if (!params.contains("node_id")) params["node_id"] = grade;
    const auto target = params.value("node_id").toString();
    const auto before = List(target);
    const auto answer = Call(method, params);
    ASSERT_TRUE(answer && answer->error);
    EXPECT_FALSE(answer->error->message.isEmpty());
    EXPECT_EQ(List(target), before);
    EXPECT_EQ(Head(), before.value("head_commit"));
  }

  auto Preview(int size, QString mode = {}, QString id = {}) -> QImage {
    QJsonObject params{{"out_dir", session_dir_.path()},
                       {"file_stem", QString::number(++file)},
                       {"compare", "none"},
                       {"long_edge", size}};
    if (!mode.isEmpty()) {
      QJsonObject selection{{"node_id", grade}, {"mode", mode}};
      if (!id.isEmpty()) selection["mask_id"] = id;
      params["mask"] = selection;
    }
    const auto result = Result("render.preview", params).value("current").toObject();
    QImage     image(result.value("path").toString());
    EXPECT_FALSE(image.isNull());
    EXPECT_EQ(std::max(image.width(), image.height()), size);
    return image;
  }
  QString     grade;
  QJsonObject original;
  int         file = 0;
};

TEST_F(AutomationMaskCommandsTest, InvalidAiTasksAndMissingModelsKeepTheGradeEditable) {
  Acquire();
  const auto id = Add();
  Reject("masks.add_ai", {{"tasks", QJsonArray{}}});
  Reject("masks.add_ai", {{"tasks", QJsonArray{QJsonObject{{"task", "eyes"}}}}});
  Reject("masks.add_ai",
         {{"tasks", QJsonArray{QJsonObject{{"task", "skin"}, {"operation", "subtract"}}}}});
  const QJsonArray tasks{QJsonObject{{"task", "face_skin"}}};
  Reject("masks.add_ai", {{"tasks", tasks}, {"expand_px", 51}});
  Reject("masks.add_ai", {{"tasks", tasks}, {"feather_px", -1}});
  const auto before = Head();
  const auto reply  = Call("masks.add_ai", {{"node_id", grade}, {"tasks", tasks}});
  ASSERT_TRUE(reply && reply->error);
  EXPECT_EQ(reply->error->data.toObject().value("model_set_state"), "notInstalled");
  EXPECT_EQ(Head(), before);
  ASSERT_EQ(Rows().size(), 1);
  EXPECT_FALSE(host_->ai_mask_tool()->active());
  Write("masks.update", {{"mask_id", id}, {"opacity", 0.4}});
}

TEST_F(AutomationMaskCommandsTest, SkinPresetReplacesCustomValuesInOneAttributedEdit) {
  Acquire();
  const auto preset = [&](QString name) {
    return Result("editor.skin_retouch_preset",
                  {{"node_id", grade}, {"preset", name}, {"note", "portrait"}});
  };
  const auto read = [&] {
    return Result("editor.get", {{"node_id", grade}}).value("values").toObject();
  };
  const auto    defaults   = read();
  const QString brightness = "grade_skin_retouch_brightness";
  Result("editor.set", {{"node_id", grade}, {"field", brightness}, {"value", -15}});
  const auto before = Head();
  ASSERT_EQ(read().value(brightness), -15);
  const auto invalid =
      Call("editor.skin_retouch_preset", {{"node_id", grade}, {"preset", "Custom"}});
  ASSERT_TRUE(invalid && invalid->error);
  EXPECT_EQ(Head(), before);
  const auto answer  = preset("Soft");
  const auto applied = Head();
  EXPECT_EQ(answer.value("head_commit"), applied);
  EXPECT_NE(before, applied);
  const auto values = read();
  EXPECT_EQ(values.value(brightness), 0);
  EXPECT_EQ(values.value("grade_skin_retouch_smoothing"), 85);
  EXPECT_EQ(values.value("grade_skin_retouch_texture"), 35);
  EXPECT_EQ(values.value("grade_skin_retouch_radius"), 12);
  EXPECT_EQ(values.value("grade_skin_retouch_hue_uniformity"), 12);
  EXPECT_EQ(values.value("grade_skin_retouch_saturation_uniformity"), 10);
  EXPECT_EQ(values.value("grade_skin_retouch_shadow_softening"), 8);
  EXPECT_EQ(values.value("grade_skin_retouch_rosiness"), 0);
  EXPECT_EQ(values.value("grade_skin_retouch_mode"), 1);
  EXPECT_EQ(preset("Soft").value("head_commit"), applied);
  int current = 0;
  for (const auto& row : Result("editor.history").value("commits").toArray()) {
    const auto commit = row.toObject();
    if (commit.value("position") != "current") continue;
    ++current;
    EXPECT_EQ(commit.value("author"), "agent");
    EXPECT_EQ(commit.value("note"), "portrait");
    EXPECT_EQ(commit.value("parent_hash"), before);
  }
  EXPECT_EQ(current, 1);
  Result("editor.undo");
  EXPECT_EQ(Head(), before);
  EXPECT_EQ(read().value(brightness), -15);
  Result("editor.redo");
  EXPECT_EQ(read(), values);
  preset("None");
  EXPECT_EQ(read(), defaults);
}

TEST_F(AutomationMaskCommandsTest, MaskSchemaMatchesOwnerLimits) {
  Acquire();
  QJsonObject fields;
  for (const auto& value : Result("session.describe").value("commands").toArray()) {
    const auto command = value.toObject();
    if (command.value("method") == "masks.update")
      fields = command.value("params_schema").toObject().value("properties").toObject();
  }
  const auto property = [&](QString range, QString key) {
    return fields.value(range).toObject().value("properties").toObject().value(key).toObject();
  };
  const auto chroma = property("color_range", "min_chroma");
  EXPECT_TRUE(chroma.value("description").toString().contains("OkLCh"));
  ASSERT_EQ(chroma.value("minimum"), 0.015);
  ASSERT_EQ(chroma.value("maximum"), 0.2);
  EXPECT_FLOAT_EQ(chroma.value("minimum").toDouble(), kColorRangeMinimumMinChroma);
  EXPECT_FLOAT_EQ(chroma.value("maximum").toDouble(), kColorRangeMaximumMinChroma);
  EXPECT_EQ(property("color_range", "hue_start").value("exclusiveMaximum"), 360);
  EXPECT_EQ(property("color_range", "hue_end").value("exclusiveMinimum"), 0);
  EXPECT_EQ(property("color_range", "softness").value("maximum"),
            kColorRangeMaximumSoftnessDegrees);
  EXPECT_EQ(property("luminance_range", "softness").value("maximum"),
            kLuminanceRangeMaximumSoftness);
  const auto  id = Add();
  QJsonObject hue{{"hue_start", 350}, {"hue_end", 20}, {"softness", 90}};
  QJsonObject light{{"low", 0}, {"high", 0.75}, {"softness", 0.5}};
  for (const auto* endpoint : {"minimum", "maximum"}) {
    hue["min_chroma"] = chroma.value(endpoint);
    Write("masks.update", {{"mask_id", id}, {"color_range", hue}, {"luminance_range", light}});
    const auto stored = Rows().first().toObject();
    EXPECT_EQ(stored.value("color_range").toObject(), hue);
    EXPECT_EQ(stored.value("luminance_range").toObject(), light);
  }
  const auto reject = [&](QString axis, QString key, double value, bool interval = false) {
    SCOPED_TRACE((axis + "/" + key).toStdString());
    const auto before = List();
    auto       range  = axis == "color_range" ? hue : light;
    range[key]        = value;
    const auto reply  = Call(
        "masks.update", {{"node_id", grade}, {"mask_id", id}, {axis, range}, {"opacity", 0.25}});
    ASSERT_TRUE(reply && reply->error);
    EXPECT_EQ(reply->error->code, AutomationErrorCode::InvalidParams);
    EXPECT_EQ(reply->error->data.toObject().value("pointer"),
              "/" + axis + (interval ? QString{} : "/" + key));
    EXPECT_EQ(List(), before);
    EXPECT_EQ(Head(), before.value("head_commit"));
  };
  for (double bad : {0.008, 0.0149999999, 0.2000000001, 0.21})
    reject("color_range", "min_chroma", bad);
  reject("color_range", "hue_start", 360);
  reject("color_range", "hue_end", 0);
  reject("color_range", "softness", 0);
  reject("color_range", "softness", 91);
  reject("color_range", "hue_end", 350.5, true);
  reject("luminance_range", "softness", 0);
  reject("luminance_range", "softness", 0.51);
  reject("luminance_range", "high", 0.005, true);
  Write("masks.update", {{"mask_id", id}, {"color_range", QJsonValue::Null}});
  EXPECT_TRUE(Rows().first().toObject().value("color_range").isNull());
}

TEST_F(AutomationMaskCommandsTest, GradientStartCoversTheLowerSlope) {
  Acquire();
  const auto lower = Point(0.5, 0.735), upper = Point(0.5, 0.460);
  const auto id    = Write("masks.add", {{"kind", "linear_gradient"},
                                         {"geometry", QJsonObject{{"start", lower}, {"end", upper}}}});
  const auto check = [&](bool below) {
    // The Grade includes the import look. Its mask changes the underlying photo too.
    const auto photo = Preview(384);
    ASSERT_FALSE(photo.isNull());
    const auto mask = Preview(384, "mask", id), overlay = Preview(384, "overlay", id);
    ASSERT_EQ(mask.size(), photo.size());
    ASSERT_EQ(overlay.size(), photo.size());
    for (bool bottom : {false, true}) {
      const QPoint point(photo.width() / 2, photo.height() * (bottom ? 9 : 1) / 10);
      const auto   base = photo.pixelColor(point), color = overlay.pixelColor(point);
      if (bottom == below) {
        EXPECT_EQ(mask.pixelColor(point).red(), 255);
        EXPECT_NEAR(color.red(), (255 + base.red()) * 0.5, 1);
        EXPECT_NEAR(color.green(), base.green() * 0.5, 1);
        EXPECT_NEAR(color.blue(), base.blue() * 0.5, 1);
      } else {
        EXPECT_EQ(mask.pixelColor(point).red(), 0);
        EXPECT_EQ(color, base);
      }
    }
  };
  check(true);
  Write("masks.update",
        {{"mask_id", id}, {"geometry", QJsonObject{{"start", upper}, {"end", lower}}}});
  check(false);
  Write("masks.update", {{"mask_id", id}, {"invert", true}});
  check(true);
}

TEST_F(AutomationMaskCommandsTest, MaskEditChangesOnlyItsNamedBranch) {
  Acquire();
  const auto sibling = Result("nodes.insert", {{"action", "parallel"}, {"edge", original}})
                           .value("node_id")
                           .toString();
  ASSERT_FALSE(sibling.isEmpty());
  const auto a        = Add();
  const auto before   = Rows();
  const auto selected = host_->editor_session()->selected_node_id();
  const auto b =
      Write("masks.add",
            {{"node_id", sibling},
             {"kind", "linear_gradient"},
             {"geometry", QJsonObject{{"start", Point(0.1, 0.2)}, {"end", Point(0.8, 0.9)}}}});
  Reject("masks.update", {{"mask_id", b}, {"opacity", 0.5}});
  Reject("masks.remove", {{"node_id", sibling}, {"mask_id", a}});
  Write("masks.update",
        {{"node_id", sibling},
         {"mask_id", b},
         {"name", "Sky"},
         {"opacity", 0.4},
         {"geometry", QJsonObject{{"start", Point(0.3, 0.1)}, {"end", Point(0.6, 0.8)}}}});
  const auto row = Rows(sibling).at(0).toObject();
  EXPECT_EQ(row.value("mask_id"), b);
  EXPECT_EQ(row.value("name"), "Sky");
  EXPECT_NEAR(row.value("opacity").toDouble(), 0.4, 1e-6);
  const auto geometry = row.value("geometry").toObject();
  EXPECT_NEAR(geometry.value("start").toObject().value("x").toDouble(), 0.3, 1e-6);
  EXPECT_NEAR(geometry.value("end").toObject().value("y").toDouble(), 0.8, 1e-6);
  EXPECT_EQ(Rows(), before);
  EXPECT_EQ(host_->editor_session()->selected_node_id(), selected);
  const auto head = Head();
  Result("masks.update", {{"node_id", sibling}, {"mask_id", b}, {"opacity", 0.4}});
  EXPECT_EQ(Head(), head);
  Write("masks.update", {{"node_id", sibling}, {"mask_id", b}, {"deletion_protected", true}});
  EXPECT_TRUE(Rows(sibling).at(0).toObject().value("deletion_protected").toBool());
  Reject("masks.remove", {{"node_id", sibling}, {"mask_id", b}});
  Write("masks.update", {{"node_id", sibling}, {"mask_id", b}, {"deletion_protected", false}});
  Write("masks.remove", {{"node_id", sibling}, {"mask_id", b}});
  EXPECT_TRUE(Rows(sibling).isEmpty());
  EXPECT_EQ(Rows(), before);
}

TEST_F(AutomationMaskCommandsTest, RejectedMaskEditLeavesNoProvisionalSource) {
  const QJsonObject create{{"node_id", grade}, {"kind", "radial"}, {"geometry", Radial()}};
  EXPECT_TRUE(ErrorCode("masks.add", create).has_value());
  Acquire();
  ASSERT_TRUE(Rows().isEmpty());
  Reject("masks.add", {{"kind", "radial"}, {"geometry", Radial(1.1, 0.5)}});
  Reject("masks.add",
         {{"kind", "linear_gradient"},
          {"geometry", QJsonObject{{"start", Point(0.1, 0.2)}, {"end", Point(0.1, 0.2)}}}});
  const auto id = Add();
  Reject("masks.update",
         {{"mask_id", id},
          {"geometry", Radial(0.2, 0.3)},
          {"luminance_range", QJsonObject{{"low", 0.8}, {"high", 0.2}, {"softness", 0.1}}}});
  Reject("masks.update",
         {{"mask_id", id},
          {"color_range",
           QJsonObject{{"hue_start", 10}, {"hue_end", 40}, {"softness", 5}, {"unknown", 1}}}});
  Reject("masks.set_operation", {{"mask_id", id}, {"operation", "subtract"}});
  Write("masks.update", {{"mask_id", id}, {"geometry", Radial(0.25, 0.3)}});
  ASSERT_EQ(Rows().size(), 1);
  const auto current = Rows().at(0).toObject().value("geometry").toObject();
  EXPECT_NEAR(current.value("center").toObject().value("x").toDouble(), 0.25, 1e-6);
  EXPECT_NEAR(current.value("radius_x").toDouble(), 0.1, 1e-6);
  EXPECT_NEAR(current.value("inner_feather").toDouble(), 0.01, 1e-6);
  EXPECT_NEAR(current.value("rotation").toDouble(), 0.35, 1e-6);
}

TEST_F(AutomationMaskCommandsTest, UndoRestoresTheGroupedExpression) {
  Acquire();
  const auto a = Add(), b = Add(Radial(0.3, 0.4)), c = Add(Radial(0.6, 0.4));
  ASSERT_TRUE(List().value("expression").isNull());
  const auto ids = QJsonArray{a, b, c};
  EXPECT_EQ(List().value("operand_order").toArray(), ids);
  for (const auto* op : {"subtract", "xor", "intersect", "add", "complement"}) {
    Write("masks.set_operation", {{"mask_id", b}, {"operation", op}});
    const auto terms = List().value("expression").toArray();
    ASSERT_GE(terms.size(), 5);
    EXPECT_EQ(terms.at(2).toObject().value("op"), op);
    EXPECT_FALSE(Rows().at(1).toObject().value("invert").toBool());
  }
  Write("masks.update",
        {{"mask_id", b},
         {"enabled", false},
         {"invert", true},
         {"deletion_protected", true},
         {"color_range", QJsonObject{{"hue_start", 340}, {"hue_end", 40}, {"softness", 10}}},
         {"luminance_range", QJsonObject{{"low", 0.1}, {"high", 0.8}, {"softness", 0.05}}},
         {"range_mode", "exclude_overlap"}});
  // Install an explicit group through the same owner as a GUI group edit.
  const auto                document = host_->editor_session()->pipeline_document();
  EditorMaskCreationCommand group;
  group.kind                     = EditorMaskCreationCommandKind::SetMaskExpression;
  group.node_id                  = NodeId{grade.toStdString()};
  group.expression_edit.expected = document->PrimaryGrade()->Expression();
  auto& next                     = group.expression_edit.replacement;
  next                           = group.expression_edit.expected;
  ASSERT_EQ(next.size(), 6);
  next.insert(next.begin() + 4, MaskTerm{MaskOp::Group});
  const auto head = Head();
  ASSERT_EQ(host_->editor_session_service()->EnqueueMaskCreation(group).kind,
            EditorSessionResultKind::Accepted);
  ASSERT_TRUE(WaitUntil(
      [&] {
        return host_->editor_session()->pipeline_document()->PrimaryGrade()->Expression() == next;
      },
      std::chrono::seconds(15)));
  ASSERT_NE(Head(), head);
  const auto grouped = List();
  ASSERT_EQ(grouped.value("expression").toArray().at(4).toObject().value("op"), "group");
  const auto stored = Rows();
  const auto row    = stored.at(1).toObject();
  EXPECT_TRUE(row.value("invert").toBool());
  EXPECT_FALSE(row.value("enabled").toBool());
  EXPECT_TRUE(row.value("deletion_protected").toBool());
  EXPECT_EQ(row.value("range_mode"), "exclude_overlap");
  Reject("masks.move", {{"mask_id", b}, {"index", 2}});
  Write("masks.move", {{"mask_id", b}, {"index", 0}});
  EXPECT_EQ(List().value("operand_order").toArray(), (QJsonArray{b, a, c}));
  EXPECT_EQ(Rows(), stored);
  Result("editor.undo");
  EXPECT_EQ(List(), grouped);
  Write("masks.update",
        {{"mask_id", b}, {"color_range", QJsonValue::Null}, {"luminance_range", QJsonValue::Null}});
  const auto reset = Rows().at(1).toObject();
  EXPECT_TRUE(reset.value("color_range").isNull());
  EXPECT_TRUE(reset.value("luminance_range").isNull());
  EXPECT_EQ(reset.value("range_mode"), "include");
  Result("editor.undo");
  EXPECT_EQ(List(), grouped);
}

#ifdef ALCEDO_ENABLE_BRUSH_MASK
TEST_F(AutomationMaskCommandsTest, EmptyBrushNeedsExplicitIntentAndUndoRestoresNoMask) {
  Acquire();
  Reject("masks.add", {{"kind", "brush"}});
  Reject("masks.add", {{"kind", "brush"}, {"empty", false}});
  Reject("masks.add", {{"kind", "brush"}, {"empty", true}, {"geometry", Radial()}});
  Reject("masks.add", {{"kind", "radial"}, {"empty", true}, {"geometry", Radial()}});
  const auto id    = Write("masks.add", {{"kind", "brush"}, {"empty", true}});
  const auto blank = Preview(320, "mask", id);
  ASSERT_FALSE(blank.isNull());
  for (int y = 0; y < blank.height(); ++y)
    for (int x = 0; x < blank.width(); ++x) ASSERT_EQ(qGray(blank.pixel(x, y)), 0);
  Result("editor.undo");
  EXPECT_TRUE(Rows().isEmpty());
  Result("editor.redo");
  EXPECT_EQ(Preview(320, "mask", id), blank);
}

TEST_F(AutomationMaskCommandsTest, ManualRetouchNeedsNoModel) {
  Acquire();
  const QJsonObject paint{{"mode", "paint"},
                          {"size", 0.48},
                          {"feather", 0.02},
                          {"flow", 1},
                          {"points", QJsonArray{Point(0.5, 0.5)}}};
  const auto        id = Write("masks.add", {{"kind", "brush"}, {"strokes", QJsonArray{paint}}});
  const auto        coverage = Preview(320, "mask", id);
  const auto        before   = Preview(320);
  Result("editor.set",
         {{"node_id", grade}, {"field", "grade_skin_retouch_brightness"}, {"value", 90}});
  const auto after = Preview(320);
  ASSERT_FALSE(before.isNull());
  ASSERT_EQ(before.size(), after.size());
  ASSERT_EQ(before.size(), coverage.size());
  int changed = 0, excluded = 0;
  for (int y = 0; y < after.height(); ++y) {
    for (int x = 0; x < after.width(); ++x) {
      if (coverage.pixelColor(x, y).red() == 0) {
        ++excluded;
        ASSERT_EQ(before.pixel(x, y), after.pixel(x, y));
      } else if (before.pixel(x, y) != after.pixel(x, y)) {
        ++changed;
      }
    }
  }
  EXPECT_GT(changed, 100);
  EXPECT_GT(excluded, 1000);
  Result("editor.undo");
  EXPECT_EQ(Preview(320), before);
  EXPECT_EQ(Preview(320, "mask", id), coverage);
}

TEST_F(AutomationMaskCommandsTest, BrushFlowBuildsAcrossStrokeEntriesAndKeepsOpacitySeparate) {
  Acquire();
  const QJsonObject pass{{"mode", "paint"},
                         {"size", .2},
                         {"feather", 0},
                         {"flow", .3},
                         {"points", QJsonArray{Point(.5, .5), Point(.6, .5), Point(.5, .5)}}};
  const auto id     = Write("masks.add", {{"kind", "brush"}, {"strokes", QJsonArray{pass, pass}}});
  const auto center = [&] {
    const auto mask = Preview(320, "mask", id);
    return mask.pixelColor(mask.width() / 2, mask.height() / 2).red() / 255.f;
  };
  EXPECT_NEAR(center(), .51f, .01f);
  Write("masks.update", {{"mask_id", id}, {"strokes", QJsonArray{pass}}});
  EXPECT_NEAR(center(), .657f, .01f);
  Write("masks.update", {{"mask_id", id}, {"opacity", .5}});
  EXPECT_NEAR(center(), .657f * .5f, .01f);
}

TEST_F(AutomationMaskCommandsTest, BrushEraseAndUndoRestoreCoverage) {
  Acquire();
  const QJsonObject paint{
      {"mode", "paint"},
      {"size", 0.12},
      {"feather", 0.01},
      {"flow", 1},
      {"points", QJsonArray{Point(0.35, 0.5), Point(0.5, 0.5), Point(0.65, 0.5)}}};
  const QJsonObject erase{{"mode", "erase"},
                          {"size", 0.07},
                          {"feather", 0.005},
                          {"flow", 1},
                          {"points", QJsonArray{Point(0.5, 0.5)}}};
  auto              invalid = erase;
  invalid["feather"]        = 0.1;
  Reject("masks.add", {{"kind", "brush"}, {"strokes", QJsonArray{paint, invalid}}});
  ASSERT_TRUE(Rows().isEmpty());
  const auto id      = Write("masks.add", {{"kind", "brush"}, {"strokes", QJsonArray{paint}}});
  const auto painted = Preview(320, "mask", id);
  ASSERT_FALSE(painted.isNull());
  const QPoint center(painted.width() / 2, painted.height() / 2);
  EXPECT_GT(painted.pixelColor(center).red(), 245);
  Write("masks.update", {{"mask_id", id}, {"strokes", QJsonArray{paint, erase}}});
  const auto erased = Preview(320, "mask", id);
  ASSERT_EQ(erased.size(), painted.size());
  EXPECT_LT(erased.pixelColor(center).red(), 10);
  EXPECT_GT(erased.pixelColor(erased.width() * 4 / 10, center.y()).red(), 245);
  Result("editor.undo");
  EXPECT_EQ(Preview(320, "mask", id), painted);
  Result("editor.redo");
  const auto source = [&] {
    return std::get<BrushMaskSource>(
        host_->editor_session()->pipeline_document()->PrimaryGrade()->MaskAt(0).source);
  };
  const auto stored = source();
  Write("masks.update", {{"mask_id", id}, {"name", "Stroke"}, {"opacity", 0.5}, {"invert", true}});
  EXPECT_EQ(source(), stored);
  EXPECT_EQ(Rows().at(0).toObject().value("name"), "Stroke");
  Result("editor.undo");
  EXPECT_EQ(Preview(320, "mask", id), erased);
}
#else
TEST_F(AutomationMaskCommandsTest, BrushRefusalNamesUnavailableSupport) {
  Acquire();
  auto answer = Call(
      "masks.add", {{"node_id", grade},
                    {"kind", "brush"},
                    {"strokes", QJsonArray{QJsonObject{{"mode", "paint"},
                                                       {"size", 0.1},
                                                       {"feather", 0.01},
                                                       {"flow", 1},
                                                       {"points", QJsonArray{Point(0.5, 0.5)}}}}}});
  ASSERT_TRUE(answer && answer->error);
  EXPECT_TRUE(answer->error->message.contains("unavailable"));
  EXPECT_TRUE(Rows().isEmpty());
}
#endif

TEST_F(AutomationMaskCommandsTest, RelativeMaskStaysOnTarget) {
  Acquire();
  const auto id    = Add(Radial(0.39, 0.42));
  const auto other = Add(Radial(0.39, 0.42));
  Write("masks.set_operation", {{"mask_id", other}, {"operation", "subtract"}});
  Result("editor.set", {{"field", "crop_rotate"},
                        {"value", QJsonObject{{"x", 0.24},
                                              {"y", 0.2},
                                              {"width", 0.5},
                                              {"height", 0.55},
                                              {"angle_degrees", 17.0},
                                              {"aspect_preset", "free"}}}});
  const auto  extent   = AutomationReferenceExtent(*host_->editor_session());
  const auto  doc      = host_->editor_session()->pipeline_document();
  const auto& geometry = doc->Geometry();
  EXPECT_NEAR(geometry.RotationDegrees(), 17, 1e-5);
  EXPECT_NEAR(geometry.CropRect().w, 0.5, 1e-5);
  for (int edge : {256, 512}) {
    const auto resolved =
        ResolveRenderGeometry({extent, extent}, {geometry.CropRect(), geometry.RotationDegrees()},
                              {}, {1.0f, static_cast<std::uint32_t>(edge)}, {});
    const auto p =
        TransformPoint(resolved.reference_to_render, {0.39f * extent.width, 0.42f * extent.height});
    const QPoint target(static_cast<int>(p.x), static_cast<int>(p.y));
    const auto   leaf       = Preview(edge, "mask", id);
    const auto   final_mask = Preview(edge, "mask");
    const auto   photo      = Preview(edge);
    const auto   overlay    = Preview(edge, "overlay", id);
    ASSERT_TRUE(leaf.rect().contains(target));
    ASSERT_EQ(leaf.size(), final_mask.size());
    ASSERT_EQ(leaf.size(), photo.size());
    ASSERT_EQ(leaf.size(), overlay.size());
    EXPECT_EQ(leaf.pixelColor(target).red(), 255);
    EXPECT_EQ(final_mask.pixelColor(target).red(), 0);
    EXPECT_EQ(leaf.pixelColor(2, 2).red(), 0);
    EXPECT_EQ(photo.pixelColor(2, 2), overlay.pixelColor(2, 2));
    const auto before = photo.pixelColor(target), after = overlay.pixelColor(target);
    EXPECT_NEAR(after.red(), (255 + before.red()) * 0.5, 1);
    EXPECT_NEAR(after.green(), before.green() * 0.5, 1);
    EXPECT_NEAR(after.blue(), before.blue() * 0.5, 1);
    double sx = 0, sy = 0, total = 0;
    for (int y = 0; y < leaf.height(); ++y)
      for (int x = 0; x < leaf.width(); ++x) {
        const int value = leaf.pixelColor(x, y).red();
        sx += (x + 0.5) * value;
        sy += (y + 0.5) * value;
        total += value;
      }
    ASSERT_GT(total, 0);
    EXPECT_NEAR(sx / total, p.x, 1);
    EXPECT_NEAR(sy / total, p.y, 1);
  }
  Write("masks.update", {{"mask_id", id}, {"enabled", false}});
  const auto missing =
      Call("render.preview",
           {{"out_dir", session_dir_.path()},
            {"file_stem", "disabled"},
            {"long_edge", 128},
            {"mask", QJsonObject{{"node_id", grade}, {"mask_id", id}, {"mode", "mask"}}}});
  ASSERT_TRUE(missing && missing->error);
  EXPECT_FALSE(QFileInfo::exists(session_dir_.filePath("disabled_current.png")));
}
}  // namespace
}  // namespace altraw::automation
