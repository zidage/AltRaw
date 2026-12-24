//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QKeyEvent>
#include <QLineF>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickStyle>
#include <QSettings>
#include <QTemporaryDir>
#include <memory>
#include <vector>

#include "app/brush_edit_session.hpp"
#include "edit/geometry/render_request.hpp"
#include "edit/mask/brush_canonical_sampler.hpp"
#include "ui/alcedo_main/album_backend/editor_brush_controls.hpp"
#include "ui/alcedo_main/app_theme.hpp"
#include "ui/alcedo_main/shortcut_registry.hpp"

namespace altraw::ui {
namespace {
using Kind    = BrushInput::Kind;
using Command = EditorMaskCreationCommandKind;

class BrushControlsTest : public testing::Test {
 protected:
  QTemporaryDir                          preferences_;
  MaskEditViewMapping                    view;
  std::vector<BrushInput>                inputs;
  std::vector<EditorMaskCreationCommand> edits;
  EditorBrushControls                    tool{[this] { return view; },
                           [this](auto input) {
                             inputs.push_back(input);
                             return EditorSessionResult{};
                           },
                           [this](auto command) {
                             edits.push_back(command);
                             return true;
                           }};
  void                                   SetUp() override {
    ASSERT_TRUE(preferences_.isValid());
    QCoreApplication::setOrganizationName("BrushControlsTest");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, preferences_.path());
    view.widget     = {640, 480, 1};
    view.photograph = {640, 480};
    view.geometry = MaskEditGeometry::MakeIdentityPhotographGeometry({640, 480});
    tool.Activate({1, 2}, NodeId{"grade.primary"}, MaskId{"mask.brush.1"}, 0);
  }
};

TEST_F(BrushControlsTest, PanelCursorAndHintsLoadWithTheRegisteredBrushBindings) {
  RegisterShortcutRegistryQmlType();
  QQuickStyle::setStyle("Basic");
  QQmlEngine engine;
  engine.addImportPath(QStringLiteral(ALCEDO_QT_QML_IMPORT_PATH));
  engine.rootContext()->setContextProperty("appTheme", &AppTheme::Instance());
  const auto        tool_value = QVariant::fromValue(&tool);
  const QVariantMap mask{{"maskOpacityPercent", 100}, {"maskInvert", false}};
  const auto        make = [&](const QString& name, const QVariantMap& properties) {
    QQmlComponent component(
        &engine, QUrl::fromLocalFile(QStringLiteral(ALCEDO_TEST_SRC_DIR "/ui/alcedo_main/qml/") +
                                            name + ".qml"));
    std::unique_ptr<QObject> object(component.createWithInitialProperties(properties));
    EXPECT_TRUE(object) << component.errorString().toStdString();
    return object;
  };
  auto panel = make("EditorBrushPanel", {{"tool", tool_value},
                                         {"mask", mask},
                                         {"scroll", QVariant::fromValue<QObject*>(nullptr)},
                                         {"width", 260}});
  ASSERT_TRUE(panel);
  auto* undo = panel->findChild<QObject*>("editorBrushUndo");
  auto* redo = panel->findChild<QObject*>("editorBrushRedo");
  ASSERT_TRUE(undo && redo && panel->findChild<QObject*>("editorBrushCancel"));
  EXPECT_EQ(undo->property("toolTipCommandId").toString(), "editor.undo");
  EXPECT_EQ(redo->property("toolTipCommandId").toString(), "editor.redo");
  const QVariantMap actions{{"canUndo", false}, {"canRedo", true}};
  panel->setProperty("session", QVariantMap{{"actions", actions}});
  EXPECT_FALSE(undo->property("enabled").toBool());
  EXPECT_TRUE(redo->property("enabled").toBool());
  EXPECT_GT(panel->property("implicitHeight").toReal(), 0);
  auto cursor = make("EditorBrushCursor", {{"tool", tool_value}});
  ASSERT_TRUE(cursor);
  ASSERT_TRUE(panel->findChild<QObject*>("editorBrushHardnessRail"));
  auto* guide = cursor->findChild<QQuickItem*>("brushHalfStrengthGuide");
  ASSERT_TRUE(guide);
  tool.Hover({320, 240});
  tool.setDiameter(120);
  EXPECT_EQ(tool.hardness(), 100);
  EXPECT_EQ(guide->width(), 0);
  tool.setHardness(0);
  EXPECT_NEAR(guide->width(), tool.radius(), .001);
  tool.setHardness(50);
  EXPECT_NEAR(guide->width(), 1.5 * tool.radius(), .001);
  tool.setModifiers(Qt::AltModifier);
  tool.Press({320, 240});
  tool.Move({406, 240}, false);
  EXPECT_EQ(tool.diameter(), 240);
  EXPECT_NEAR(guide->width(), 1.5 * tool.radius(), .001);
  tool.cancelInput();
  tool.setModifiers(0);
  EXPECT_EQ(tool.diameter(), 120);
  EXPECT_NEAR(guide->width(), 1.5 * tool.radius(), .001);
  auto hints = make("EditorColorProbeReadout", {{"brush", tool_value}, {"width", 800}});
  ASSERT_TRUE(hints);
  auto shortcuts = make("EditorBrushShortcuts", {{"tool", tool_value}, {"inputEnabled", true}});
  ASSERT_TRUE(shortcuts);
  EXPECT_EQ(shortcuts->property("scope").toString(), "editor.maskEdit");
  ShortcutRegistry registry;
  RegisterMaskShortcuts(&registry);
  ASSERT_TRUE(registry.FinalizeRegistration().isEmpty());
  for (auto key : {Qt::Key_BracketLeft, Qt::Key_BracketRight}) {
    const auto command = registry.commandIdForKey("editor.maskEdit", key, Qt::ShiftModifier);
    ASSERT_FALSE(command.isEmpty());
    for (auto* item : qobject_cast<QQuickItem*>(shortcuts.get())->childItems()) {
      if (item->property("commandId").toString() == command)
        ASSERT_TRUE(QMetaObject::invokeMethod(item, "activated"));
    }
    EXPECT_EQ(tool.hardness(), key == Qt::Key_BracketLeft ? 45 : 50);
    EXPECT_EQ(tool.feather(), 0);
    EXPECT_TRUE(edits.empty());
  }
  tool.setModifiers(Qt::ControlModifier);
  EXPECT_TRUE(cursor->property("erase").toBool());
  tool.setModifiers(Qt::AltModifier);
  EXPECT_TRUE(tool.sizing());
  EXPECT_FALSE(cursor->property("erase").toBool());
}

TEST_F(BrushControlsTest, NewMasksRecallResizeAndFeatherWhileExistingMasksKeepTheirOwnFeather) {
  tool.setDiameter(45);
  tool.setModifiers(Qt::AltModifier);
  ASSERT_TRUE(tool.Press({120, 100}));
  tool.Move({206, 100}, true);
  tool.setModifiers(0);
  tool.beginFeather();
  tool.updateFeather(7.5);
  tool.finishFeather();
  tool.Deactivate();
  tool.Activate({2, 3}, NodeId{"grade.next"}, MaskId{"existing"}, 3);
  EXPECT_EQ(tool.feather(), 3);
  EXPECT_EQ(tool.diameter(), 90);
  tool.Deactivate();
  tool.Activate({2, 3}, NodeId{"grade.next"}, {}, 0);
  EXPECT_EQ(tool.feather(), 7.5);
  EXPECT_EQ(tool.diameter(), 90);
  edits.clear();
  tool.beginFeather();
  tool.updateFeather(12);
  tool.finishFeather();
  tool.beginFeather();
  tool.updateFeather(15);
  tool.cancelInput();
  EXPECT_TRUE(edits.empty());
  EXPECT_EQ(tool.feather(), 12);
  tool.setModifiers(Qt::AltModifier);
  tool.Press({120, 100});
  tool.Move({206, 100}, false);
  tool.cancelInput();
  tool.Deactivate();
  tool.Activate({2, 3}, NodeId{"grade.next"}, {}, 0);
  EXPECT_EQ(tool.diameter(), 90);
  EXPECT_EQ(tool.feather(), 12);
  tool.Press({60, 60});
  ASSERT_EQ(inputs.size(), 1u);
  EXPECT_EQ(inputs.front().initial_feather, 12);
  EXPECT_EQ(inputs.front().radius, 45);
}

TEST_F(BrushControlsTest, HardnessFollowsTheTipAcrossMasksAndStaysFixedDuringPaintAndErase) {
  tool.setHardness(-1);
  EXPECT_EQ(tool.hardness(), 0);
  tool.setHardness(105);
  tool.step(true, -1);
  EXPECT_EQ(tool.hardness(), 95);
  tool.setHardness(25);
  tool.Deactivate();
  tool.Activate({2, 3}, NodeId{"grade.next"}, {}, 0);
  tool.Press({60, 60});
  tool.step(true, 1);
  tool.setHardness(80);
  tool.Move({60, 60}, true);
  ASSERT_EQ(inputs.size(), 2u);
  EXPECT_FLOAT_EQ(inputs.front().hardness, .25f);
  EXPECT_FLOAT_EQ(inputs.back().hardness, .25f);
  EXPECT_EQ(inputs.front().initial_feather, 0);
  tool.Activate({2, 3}, NodeId{"grade.next"}, MaskId{"saved"}, 7);
  tool.setMode("move");
  tool.step(true, 1);
  EXPECT_EQ(tool.hardness(), 25);
  tool.setMode("erase");
  tool.step(true, 1);
  tool.Press({60, 60});
  tool.Move({80, 60}, true);
  ASSERT_EQ(inputs.size(), 4u);
  EXPECT_FLOAT_EQ(inputs[2].hardness, .30f);
  EXPECT_EQ(inputs[2].mode, BrushStrokeMode::Erase);
  EXPECT_EQ(tool.feather(), 7);
  EXPECT_TRUE(edits.empty());
}

TEST_F(BrushControlsTest, TipChangesDoNotEditHistory) {
  tool.setDiameter(80);
  tool.setStrength(46);
  tool.setModifiers(Qt::AltModifier);
  ASSERT_TRUE(tool.Press({320, 240}));
  tool.Move({406, 300}, false);
  EXPECT_EQ(tool.center(), QPointF(320, 240));
  EXPECT_EQ(tool.diameter(), 160);
  tool.setModifiers(0);
  tool.Move({234, 400}, true);
  EXPECT_EQ(tool.diameter(), 40);
  tool.step(false, 1);
  EXPECT_EQ(tool.diameter(), 44);
  EXPECT_TRUE(inputs.empty());
  EXPECT_TRUE(edits.empty());
  tool.Press({320, 240});
  ASSERT_EQ(inputs.size(), 1);
  EXPECT_EQ(inputs[0].radius, 22);
  EXPECT_FLOAT_EQ(inputs[0].strength, 0.46f);
}

TEST_F(BrushControlsTest, TemporaryEraseRestoresPaint) {
  tool.setModifiers(Qt::ControlModifier);
  EXPECT_TRUE(tool.temporaryErase());
  tool.Press({100, 100});
  tool.setModifiers(0);
  EXPECT_EQ(tool.mode(), "erase");
  tool.Move({110, 120}, true);
  EXPECT_EQ(tool.mode(), "paint");
  ASSERT_EQ(inputs.size(), 2);
  EXPECT_EQ(inputs.front().mode, BrushStrokeMode::Erase);
  EXPECT_EQ(inputs.back().kind, Kind::Finish);
  tool.setMode("erase");
  tool.setModifiers(Qt::ControlModifier);
  EXPECT_EQ(tool.mode(), "erase");
  tool.setModifiers(0);
  EXPECT_EQ(tool.mode(), "erase");
}

TEST_F(BrushControlsTest, FirstPublicationKeepsTheNextStrokeAndMode) {
  tool.Activate({1, 2}, NodeId{"grade.primary"}, {}, 0);
  tool.setMode("move");
  EXPECT_EQ(tool.mode(), "paint");
  tool.Press({40, 50});
  tool.Move({40, 50}, true);
  tool.Press({60, 60});
  tool.Activate({1, 2}, NodeId{"grade.primary"}, MaskId{"mask.brush.1"}, 0);
  EXPECT_TRUE(tool.busy());
  tool.Move({65, 65}, true);
  ASSERT_EQ(inputs.size(), 4);
  EXPECT_EQ(inputs.back().kind, Kind::Finish);
}

TEST_F(BrushControlsTest, CursorAndDabShareRotatedCropZoomAndDisplayScale) {
  ImageGeometryParams image;
  image.crop_rect        = NormalizedRect{.1f, .15f, .55f, .6f};
  image.rotation_degrees = 18;
  view.geometry          = MaskEditGeometry::MakeDocumentPhotographGeometry({640, 480}, image);
  view.photograph = {int(view.geometry.edit_extent.width), int(view.geometry.edit_extent.height)};
  for (float scale : {1.f, 1.5f, 2.f}) {
    view.widget.device_pixel_ratio = scale;
    view.zoom                      = scale * 2;
    tool.MappingChanged();
    tool.setDiameter(48);
    tool.Hover({320, 240});
    tool.Press({320, 240});
    ASSERT_FALSE(inputs.empty());
    auto edge = inputs.back().point;
    edge.x += inputs.back().radius;
    const auto mapped = MaskEditGeometry::MapReferenceToItem(view, edge);
    ASSERT_TRUE(mapped);
    EXPECT_NEAR(tool.radius(), QLineF(*mapped, tool.center()).length(), .001);
    EXPECT_GT(tool.radius(), 0);
    tool.Move({320, 240}, true);
  }
  view.widget.widget_width = 0;
  tool.MappingChanged();
  EXPECT_EQ(tool.radius(), 0);
}

TEST_F(BrushControlsTest, StationaryCursorFollowsHeldKeysAndReboundModifiers) {
  QObject window;
  tool.bindWindow(&window);
  QKeyEvent hold(QEvent::KeyPress, Qt::Key_Control, Qt::NoModifier);
  QKeyEvent lift(QEvent::KeyRelease, Qt::Key_Control, Qt::ControlModifier);
  QCoreApplication::sendEvent(&window, &hold);
  EXPECT_TRUE(tool.temporaryErase());
  EXPECT_EQ(tool.mode(), "erase");
  QCoreApplication::sendEvent(&window, &lift);
  EXPECT_FALSE(tool.temporaryErase());
  EXPECT_EQ(tool.mode(), "paint");
  tool.setModifierKeys(Qt::ControlModifier, Qt::ShiftModifier);
  QCoreApplication::sendEvent(&window, &hold);
  EXPECT_TRUE(tool.sizing());
  EXPECT_FALSE(tool.temporaryErase());
  EXPECT_TRUE(inputs.empty());
}

TEST_F(BrushControlsTest, FocusLossCancelsOnlyUnfinishedInputAndSpacePans) {
  QObject window;
  tool.bindWindow(&window);
  QKeyEvent space(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier);
  QCoreApplication::sendEvent(&window, &space);
  EXPECT_TRUE(tool.pan());
  EXPECT_FALSE(tool.Press({100, 100}));
  EXPECT_TRUE(inputs.empty());
  QEvent blur(QEvent::WindowDeactivate);
  QCoreApplication::sendEvent(&window, &blur);
  tool.Press({100, 100});
  tool.Move({120, 130}, true);
  tool.Press({140, 130});
  QCoreApplication::sendEvent(&window, &blur);
  tool.Move({180, 180}, true);
  ASSERT_EQ(inputs.size(), 4);
  EXPECT_EQ(inputs[1].kind, Kind::Finish);
  EXPECT_EQ(inputs[3].kind, Kind::Cancel);
  EXPECT_FALSE(tool.busy());
  tool.setModifiers(Qt::AltModifier);
  const auto before = tool.diameter();
  tool.Press({90, 90});
  tool.Move({176, 90}, false);
  QCoreApplication::sendEvent(&window, &blur);
  EXPECT_EQ(tool.diameter(), before);
}

TEST_F(BrushControlsTest, ReentryStartsAnotherSegmentOfTheSameStroke) {
  tool.Press({50, 50});
  tool.Move({-90, 100}, false);
  EXPECT_EQ(tool.radius(), 0);
  tool.Move({500, 300}, true);
  ASSERT_EQ(inputs.size(), 3);
  EXPECT_EQ(inputs[1].kind, Kind::Resume);
  EXPECT_EQ(inputs[2].kind, Kind::Finish);
  BrushCanonicalSampler sampler;
  sampler.BeginStroke(inputs[0].mode, inputs[0].point, {}, 5, 1, 1);
  sampler.ResumeReference(inputs[1].point);
  EXPECT_EQ(sampler.FinishStroke().size(), 2);
}

TEST_F(BrushControlsTest, FeatherAndMoveUseSeparateSingleTransactions) {
  tool.beginFeather();
  tool.updateFeather(5);
  tool.updateFeather(6);
  tool.finishFeather();
  tool.setMode("move");
  tool.Press({100, 100});
  tool.Move({160, 160}, true);
  EXPECT_EQ(tool.radius(), 0);
  EXPECT_TRUE(inputs.empty());
  ASSERT_EQ(edits.size(), 7);
  EXPECT_EQ(edits[0].handle, AnalyticMaskHandle::BrushFeather);
  EXPECT_EQ(edits[2].sample.brush_feather_px, 6);
  EXPECT_EQ(edits[3].kind, Command::Finish);
  EXPECT_EQ(edits[4].handle, AnalyticMaskHandle::BrushPlacement);
  EXPECT_EQ(edits[5].sample.reference_pixels.x, 160);
  EXPECT_EQ(edits[6].kind, Command::Finish);
}
}  // namespace
}  // namespace altraw::ui
