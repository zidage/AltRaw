//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QSettings>
#include <QString>
#include <chrono>

#include "automation/automation_gui_session_fixture.hpp"
#include "ui/alcedo_main/album_backend/extension_views.hpp"
#ifdef ALCEDO_ENABLE_BRUSH_MASK
#include "ui/alcedo_main/album_backend/editor_brush_controls.hpp"
#endif

namespace altraw::automation {
namespace {
using namespace std::chrono_literals;

class Portrait : public AutomationGuiSessionFixture {
 protected:
  int  files_ = 0;
  void SetUp() override {
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, session_dir_.path());
    QCoreApplication::setOrganizationName("AltRawTests");
    QCoreApplication::setApplicationName("Portrait");
    QSettings{}.setValue("semantic/modelDirectory", session_dir_.path());
    AutomationGuiSessionFixture::SetUp();
    if (HasFatalFailure() || IsSkipped()) return;
    const auto pkg = host_->extensions().Packages().value("org.altraw.portrait");
    ASSERT_TRUE(pkg.value("enabled").toBool()) << pkg.value("error").toString().toStdString();
    ASSERT_TRUE(Result("control.acquire").value("held").toBool());
  }

  QJsonObject Request(QString name, QString area = "skin") {
    return {{"command", "org.altraw.portrait." + name}, {"params", QJsonObject{{"area", area}}}};
  }
  QImage Preview() {
    const auto answer = Result("render.preview", {{"out_dir", session_dir_.path()},
                                                  {"file_stem", QString::number(++files_)},
                                                  {"compare", "none"},
                                                  {"long_edge", 320}});
    QImage     image(answer.value("current").toObject().value("path").toString());
    EXPECT_FALSE(image.isNull());
    return image;
  }
};

TEST_F(Portrait, SkinActionsRejectInvalidAreaAndMissingModelsBeforeGraphChanges) {
  const auto  before = Result("nodes.graph");
  const auto* views  = static_cast<ui::ExtensionViews*>(host_->extension_views());
  EXPECT_EQ(views->text("org.altraw.portrait", "body_skin", "zh-CN"), "身体皮肤");
  EXPECT_EQ(views->text("org.altraw.portrait", "body_skin", "en"), "Body Skin");
  ASSERT_EQ(Result("masks.capabilities", {{"kind", "ai"}}).value("model_set_version"), 0);
  EXPECT_EQ(ErrorCode("plugins.execute", Request("natural", "eyes")),
            int(AutomationErrorCode::InvalidParams));
  for (auto name : {"natural", "soft", "brighten", "rosy", "even_tone"}) {
    auto result = Call("plugins.execute", Request(name, "face_skin"));
    ASSERT_TRUE(result && result->error);
    EXPECT_TRUE(result->error->message.contains("v2")) << result->error->message.toStdString();
    EXPECT_EQ(Result("nodes.graph"), before);
  }
}

#ifdef ALCEDO_ENABLE_BRUSH_MASK
TEST_F(Portrait, StopAfterFirstGradeKeepsTheNeutralInsertionUndoable) {
  const auto before = Result("nodes.graph");
  auto*      editor = host_->editor_session();
  auto*      owner  = host_->agent_control();
  const auto stop =
      QObject::connect(editor, &ui::EditorSessionController::HistoryChanged, owner, [&] {
        if (owner->held() && editor->pipeline_document()->Graph().Nodes().size() >
                                 static_cast<std::size_t>(before.value("nodes").toArray().size()))
          owner->Stop();
      });
  const auto result = Call("plugins.execute", Request("dodge_burn"));
  QObject::disconnect(stop);
  ASSERT_TRUE(result && result->error);
  ASSERT_TRUE(WaitUntil([&] { return !owner->Busy(); }, 10s));
  EXPECT_EQ(Result("nodes.graph").value("nodes").toArray().size(),
            before.value("nodes").toArray().size() + 1);
  ASSERT_TRUE(Result("control.acquire").value("held").toBool());
  Result("editor.undo");
  EXPECT_EQ(Result("nodes.graph").value("edges"), before.value("edges"));
}

TEST_F(Portrait, DodgeAndBurnShareInputAndOnlyPaintedRegionsChangeExposure) {
  const auto before = Preview();
  const auto result = Result("plugins.execute", Request("dodge_burn", "body_skin"));
  const auto grades = result.value("node_ids").toArray();
  const auto masks  = result.value("mask_ids").toArray();
  ASSERT_EQ(grades.size(), 2);
  ASSERT_EQ(masks.size(), 2);
  ASSERT_NE(grades[0], grades[1]);
  const auto graph = Result("nodes.graph");
  auto       input = [&](QJsonValue grade) {
    for (auto edge : graph.value("edges").toArray())
      if (edge.toObject().value("to_node") == grade)
        return edge.toObject().value("from_node").toString();
    return QString{};
  };
  ASSERT_FALSE(input(grades[0]).isEmpty());
  EXPECT_EQ(input(grades[0]), input(grades[1]));
  auto* adapter = host_->editor_session()->mask_creation();
  auto* brush   = qobject_cast<ui::EditorBrushControls*>(adapter->brush());
  ASSERT_TRUE(brush && brush->selected());
  EXPECT_EQ(adapter->selected_mask_node_id(), grades[0].toString());
  EXPECT_EQ(adapter->selected_mask_id(), masks[0].toString());
  EXPECT_EQ(brush->mode(), "paint");
  EXPECT_EQ(brush->strength(), 5);
  EXPECT_EQ(brush->hardness(), 0);
  EXPECT_FALSE(Result("control.release").value("held").toBool());
  adapter->cancel();
  ASSERT_TRUE(WaitUntil([&] { return !adapter->active(); }, 10s));
  ASSERT_TRUE(Result("control.acquire").value("held").toBool());
  ASSERT_EQ(Preview(), before);
  for (int i = 0; i < 2; ++i) {
    const auto values = Result("editor.get", {{"node_id", grades[i]}}).value("values").toObject();
    EXPECT_EQ(values.value("exposure"), i == 0 ? 0.5 : -0.5);
    const QJsonObject stroke{{"mode", "paint"},
                             {"size", 0.25},
                             {"feather", 0.01},
                             {"flow", 1},
                             {"points", QJsonArray{QJsonObject{{"x", 0.5}, {"y", 0.5}}}}};
    Result("masks.update",
           {{"node_id", grades[i]}, {"mask_id", masks[i]}, {"strokes", QJsonArray{stroke}}});
    const auto painted = Preview();
    ASSERT_EQ(painted.size(), before.size());
    int change = 0;
    for (int y = 0; y < before.height(); ++y)
      for (int x = 0; x < before.width(); ++x) {
        const int delta = qGray(painted.pixel(x, y)) - qGray(before.pixel(x, y));
        if (x < before.width() / 4 || x > 3 * before.width() / 4 || y < before.height() / 4 ||
            y > 3 * before.height() / 4)
          ASSERT_EQ(delta, 0);
        change += delta;
      }
    EXPECT_GT(i == 0 ? change : -change, 0);
    Result("editor.undo");
    ASSERT_EQ(Preview(), before);
  }
}

TEST_F(Portrait, LocalSmoothSelectsAnEmptySoftBrushWithoutModels) {
  const auto before = Preview();
  const auto result = Result("plugins.execute", Request("local_smooth"));
  const auto ids    = result.value("node_ids").toArray();
  ASSERT_EQ(ids.size(), 1);
  auto* adapter = host_->editor_session()->mask_creation();
  EXPECT_EQ(adapter->selected_mask_node_id(), ids.first().toString());
  EXPECT_EQ(adapter->selected_mask_id(), result.value("mask_ids").toArray().first().toString());
  EXPECT_FALSE(Result("control.release").value("held").toBool());
  adapter->cancel();
  ASSERT_TRUE(WaitUntil([&] { return !adapter->active(); }, 10s));
  ASSERT_TRUE(Result("control.acquire").value("held").toBool());
  EXPECT_EQ(Preview(), before);
  EXPECT_EQ(Result("editor.get", {{"node_id", ids.first()}})
                .value("values")
                .toObject()
                .value("grade_skin_retouch_smoothing"),
            85);
}
#endif
}  // namespace
}  // namespace altraw::automation
