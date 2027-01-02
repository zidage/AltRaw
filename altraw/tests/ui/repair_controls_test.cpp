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

#include "app/editor_history_types.hpp"
#include "app/pipeline_document_history.hpp"
#include "edit/history/pipeline_edit_batch.hpp"
#include "ui/alcedo_main/album_backend/editor_history_commit_presentation.hpp"
#include "ui/alcedo_main/album_backend/editor_repair_controls.hpp"
#include "ui/alcedo_main/app_theme.hpp"
#include "ui/alcedo_main/shortcut_registry.hpp"
#include "ui/editor_rhi/editor_overlay_item.hpp"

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

TEST_F(RepairControls, BrushOutlineDisappearsOutsideViewportEvenWhenPhotoExtendsPastEdges) {
  view.zoom = 2.02f;
  editor_rhi::EditorOverlayItem overlay;
  overlay.setSize({640, 480});
  owner->bindOverlay(&overlay);
  owner->hover({100, 150});
  ASSERT_FALSE(overlay.lastMaskSceneGeometry().selected_guides.empty());
  for (const QPointF point : {QPointF{-1, -1}, QPointF{641, 150}}) {
    ASSERT_TRUE(MaskEditGeometry::MapItemToReference(view, point, false));
    owner->hover(point);
    EXPECT_TRUE(overlay.lastMaskSceneGeometry().selected_guides.empty());
    owner->setRadius(64);
    EXPECT_TRUE(overlay.lastMaskSceneGeometry().selected_guides.empty());
  }
  owner->hover({2, 2});
  EXPECT_FALSE(overlay.lastMaskSceneGeometry().selected_guides.empty());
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
  EXPECT_EQ(inputs.back().kind, Kind::Finish);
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

TEST_F(RepairControls, SelectingOldTargetAndResizingItsEdgeLeavesBrushAndSourceAlone) {
  RepairOperation        a{"a", {{120, 160}}, 16, {240, 160}, RepairMode::Heal, true};
  RepairOperation        b{"b", {{320, 220}, {350, 220}}, 10, {420, 220}, RepairMode::Clone, true};
  const RepairOperation* list[] = {&a, &b};
  photo.SetRepairs(list);
  Notify({true});
  owner->setRadius(24);
  owner->hover({121, 161});
  EXPECT_EQ(owner->nearby(), 0);
  owner->press({120, 160}, false);
  owner->move({120, 160}, true);
  EXPECT_EQ(owner->selected(), 0);
  EXPECT_EQ(inputs.size(), 1u);
  owner->press({136, 160}, false);
  owner->move({152, 160}, false);
  EXPECT_EQ(owner->resizing(), 32);
  owner->move({152, 160}, true);
  ASSERT_TRUE(inputs.back().change.after);
  EXPECT_EQ(inputs.back().change.after->Radius(), 32);
  EXPECT_EQ(inputs.back().change.after->Source(), a.Source());
  EXPECT_EQ(owner->radius(), 24);
  owner->selectAt({320, 220});
  EXPECT_EQ(owner->selected(), 1);
  owner->press({335, 230}, false);
  owner->move({335, 242}, true);
  ASSERT_TRUE(inputs.back().change.after);
  EXPECT_EQ(inputs.back().change.after->Radius(), 22);
  EXPECT_EQ(inputs.back().change.after->Mode(), RepairMode::Clone);
  owner->press({335, 230}, false);
  owner->escape();
  owner->move({335, 246}, true);
  EXPECT_EQ(inputs.size(), 3u);
  owner->press({190, 300}, false);
  owner->move({190, 300}, true);
  ASSERT_EQ(inputs.back().kind, Kind::Spot);
  EXPECT_EQ(inputs.back().draft->radius, 24);
}

TEST_F(RepairControls, HoveringAnotherRowKeepsKeyboardPlacementOnTheSelectedRepair) {
  RepairOperation        a{"a", {{120, 160}}, 16, {240, 160}, RepairMode::Heal, true};
  RepairOperation        b{"b", {{320, 220}}, 10, {420, 220}, RepairMode::Clone, true};
  const RepairOperation* list[] = {&a, &b};
  photo.SetRepairs(list);
  Notify({true});
  const auto selectedTarget = owner->target();
  owner->previewRow(0, true);
  EXPECT_EQ(owner->target(), selectedTarget);
  owner->pickSource();
  owner->nudgeSource("Right");
  owner->confirmSource();
  ASSERT_TRUE(inputs.back().change.after);
  EXPECT_EQ(inputs.back().change.after->Id(), "b");
  EXPECT_NEAR(inputs.back().change.after->Source().x, 421, 0.01);
}

TEST_F(RepairControls, OnlySelectingAnOffscreenRowRequestsCentering) {
  RepairOperation        a{"a", {{80, 120}}, 8, {180, 120}, RepairMode::Heal, true};
  RepairOperation        b{"b", {{320, 240}}, 8, {420, 240}, RepairMode::Heal, true};
  const RepairOperation* list[] = {&a, &b};
  photo.SetRepairs(list);
  view.zoom = 2.f;
  Notify({true});
  QSignalSpy centered(owner.get(), &EditorRepairControls::centerRequested);
  owner->previewRow(0, true);
  EXPECT_EQ(owner->selected(), 1);
  owner->previewRow(0, false);
  owner->select(1);
  EXPECT_TRUE(centered.empty());
  owner->select(0);
  ASSERT_EQ(centered.size(), 1);
  const auto uv = centered.front().front().toPointF();
  EXPECT_NEAR(uv.x(), .125, 1e-4);
  EXPECT_NEAR(uv.y(), .25, 1e-4);
}

TEST_F(RepairControls, HistoryCountsNetChangesPerRepairAcrossDragsAndRemovals) {
  RepairOperation a{"a", {{120, 120}}, 8, {200, 120}, RepairMode::Heal, true};
  RepairOperation resized{"a", {{120, 120}}, 12, {200, 120}, RepairMode::Heal, true};
  RepairOperation b{"b", {{320, 240}}, 8, {420, 240}, RepairMode::Clone, true};
  RepairOperation c{"c", {{250, 250}}, 8, {400, 240}, RepairMode::Heal, true};
  const auto      kind  = PipelineEditOperationKind::EditRepairs;
  const auto      batch = PipelineEditBatch::Make(
      kind,
      {RepairChange{0, a, resized}, RepairChange{1, b, {}}, RepairChange{1, {}, c},
            RepairChange{0, resized, a}, RepairChange{0, a, resized}},
      PresentationKeyForOperation(kind));
  const auto          row = ProjectPipelineEditHistory(batch);
  EditorHistoryCommit commit;
  commit.presentation_key       = row.presentation_key;
  commit.presentation_args_json = row.presentation_args.dump();
  const auto result             = PresentEditorHistoryCommit(commit);
  EXPECT_EQ(result.display_name, "Spot Healing");
  EXPECT_EQ(result.delta_text, "Added 1, Modified 1, Removed 1");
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
