//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickStyle>
#include <QRegularExpression>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <memory>
#include <utility>
#include <vector>

#include "ui/alcedo_main/album_backend/editor_repair_controls.hpp"
#include "ui/alcedo_main/app_theme.hpp"
#include "ui/alcedo_main/shortcut_registry.hpp"

namespace altraw::ui {
namespace {
using Kind = EditorRepairInput::Kind;

class RepairControls : public testing::Test {
 protected:
  QTemporaryDir                         prefs;
  PipelineDocument                      photo;
  std::vector<EditorRepairInput>        inputs;
  MaskEditViewMapping                   view;
  std::unique_ptr<EditorRepairControls> owner;
  void                                  SetUp() override {
    ASSERT_TRUE(prefs.isValid());
    QCoreApplication::setOrganizationName("RepairControlsTest");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, prefs.path());
    view.widget     = {640, 480, 1};
    view.photograph = {640, 480};
    view.geometry = MaskEditGeometry::MakeIdentityPhotographGeometry({640, 480});
    owner = std::make_unique<EditorRepairControls>(
        [this](auto input) {
          inputs.push_back(std::move(input));
          return EditorSessionResult{};
        },
        [this] { return photo.Freeze(); }, [this] { return view; });
    owner->open(52, 520);
    ASSERT_EQ(inputs.front().kind, Kind::Open);
    Notify({true});
  }
  void Notify(RepairNotice notice) {
    inputs.front().observe(std::move(notice));
    QCoreApplication::processEvents();
  }
};

TEST_F(RepairControls, BrushOpensRadiusOnlyPanel) {
  RegisterShortcutRegistryQmlType();
  QQuickStyle::setStyle("Basic");
  QQmlEngine engine;
  engine.addImportPath(QStringLiteral(ALCEDO_QT_QML_IMPORT_PATH));
  engine.rootContext()->setContextProperty("appTheme", &AppTheme::Instance());
  const auto make = [&](QString file, QVariantMap properties) {
    QQmlComponent component(
        &engine, QUrl::fromLocalFile(QStringLiteral(ALCEDO_TEST_SRC_DIR "/ui/alcedo_main/qml/") +
                                     file + ".qml"));
    properties.insert("tool", QVariant::fromValue(owner.get()));
    std::unique_ptr<QObject> object(component.createWithInitialProperties(properties));
    EXPECT_TRUE(object) << component.errorString().toStdString();
    return object;
  };
  auto viewport = make("RepairViewport", {{"inputEnabled", true}});
  ASSERT_TRUE(viewport);
  EXPECT_EQ(viewport->property("scope").toString(), "editor.maskEdit");
  for (int width : {260, 320}) {
    auto panel = make("SpotHealingPanel", {{"width", width}, {"height", 480}});
    ASSERT_TRUE(panel);
    auto* radius = panel->findChild<QObject*>("repairRadiusControl");
    ASSERT_TRUE(radius);
    EXPECT_EQ(radius->property("from").toInt(), 1);
    EXPECT_EQ(radius->property("to").toInt(), 128);
    EXPECT_TRUE(panel->findChild<QObject*>("repairDone"));
    EXPECT_TRUE(panel->findChild<QObject*>("repairList"));
    EXPECT_EQ(panel->findChildren<QObject*>(QRegularExpression("RailInput$")).size(), 1);
    EXPECT_FALSE(panel->findChild<QObject*>("repairCancel"));
  }
  Notify({});
  EXPECT_TRUE(viewport->property("scope").toString().isEmpty());
}

TEST_F(RepairControls, EscapeDropsOnlyActiveStroke) {
  owner->press({100, 150}, false);
  owner->move({110, 150}, false);
  owner->escape();
  owner->move({120, 150}, true);
  EXPECT_EQ(inputs.size(), 1u);
  EXPECT_TRUE(owner->active());
  owner->setRadius(8);
  owner->press({100, 150}, false);
  owner->setRadius(12);
  owner->move({150, 150}, true);
  ASSERT_EQ(inputs.back().kind, Kind::Spot);
  ASSERT_GT(inputs.back().draft->path.size(), 1u);
  EXPECT_EQ(inputs.back().draft->radius, 8);
  owner->escape();
  EXPECT_EQ(inputs.back().kind, Kind::Cancel);
}

TEST_F(RepairControls, FailedSpotKeepsDraftUntilValidManualSource) {
  owner->press({160, 150}, false);
  owner->move({160, 150}, true);
  const auto draft = inputs.back().draft;
  ASSERT_TRUE(draft);
  ASSERT_EQ(draft->path.size(), 1u);
  Notify({true, true, draft, {}, "No match"});
  owner->finish();
  owner->pickSource();
  QSignalSpy refused(owner.get(), &EditorRepairControls::refused);
  owner->press({1, 1}, false);
  EXPECT_EQ(refused.count(), 1);
  EXPECT_EQ(inputs.size(), 2u);
  owner->press({300, 200}, true);
  ASSERT_EQ(inputs.back().kind, Kind::Change);
  ASSERT_TRUE(inputs.back().change.after);
  EXPECT_EQ(inputs.back().change.after->Id(), draft->id);
  EXPECT_NEAR(inputs.back().change.after->Source().x, 300, 0.01);
}

TEST_F(RepairControls, RowsSelectMoveToggleAndDeleteInPhotoOrder) {
  RepairOperation        a{"a", {{120, 160}}, 6, {220, 160}, RepairMode::Heal, true};
  RepairOperation        b{"b", {{150, 160}, {162, 160}}, 8, {250, 160}, RepairMode::Clone, true};
  const RepairOperation* list[] = {&a, &b};
  photo.SetRepairs(list);
  Notify({true});
  EXPECT_EQ(owner->count(), 2);
  EXPECT_TRUE(owner->clone());
  owner->select(0);
  owner->press({120, 160}, false);
  owner->move({130, 160}, true);
  ASSERT_TRUE(inputs.back().change.after);
  EXPECT_NEAR(inputs.back().change.after->Target().front().x, 130, 0.01);
  EXPECT_EQ(inputs.back().change.after->Source().x, 220);
  owner->setClone(true);
  EXPECT_EQ(inputs.back().change.after->Mode(), RepairMode::Clone);
  owner->toggle(1);
  EXPECT_FALSE(inputs.back().change.after->Enabled());
  owner->remove(0);
  EXPECT_EQ(inputs.back().change.before, a);
  EXPECT_FALSE(inputs.back().change.after);
}
}  // namespace
}  // namespace altraw::ui
