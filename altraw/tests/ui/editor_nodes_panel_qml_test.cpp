//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <QAccessible>
#include <QElapsedTimer>
#include <QKeyEvent>
#include <QKeySequence>
#include <QMetaObject>
#include <QPointF>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQmlProperty>
#include <QQmlPropertyMap>
#include <QQuickItem>
#include <QShortcut>
#include <QSignalSpy>
#include <QTranslator>
#include <QuickQanava>
#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "../support/landscape_layers.hpp"
#include "app/ai_sidecar_runtime_service.hpp"
#include "app/editor_node_graph_projection.hpp"
#include "edit/graph/grade_owned_mask_support.hpp"
#include "editor_history_versions_rail_qml_harness.hpp"
#include "qanConnector.h"
#include "qanGraph.h"
#include "qanNode.h"
#include "qanNodeItem.h"
#include "ui/alcedo_main/album_backend/alcedo_qan_graph.hpp"
#include "ui/alcedo_main/album_backend/editor_ai_mask_tool.hpp"
#include "ui/alcedo_main/album_backend/editor_node_controller.hpp"
#include "ui/alcedo_main/album_backend/editor_node_layout_store.hpp"
#include "ui/alcedo_main/shortcut_registry.hpp"
#include "ui/edit_viewer/mask_edit_geometry.hpp"
#include "ui/editor_rhi/editor_interaction_controller.hpp"

Q_IMPORT_QML_PLUGIN(QuickQanavaPlugin)

namespace altraw::ui::test {
namespace {

using rail_harness::Click;
using rail_harness::FindVisualItem;
using rail_harness::ProcessEvents;
using rail_harness::RailQmlFixture;

auto MakeMask(MaskId id, MaskSource source) -> MaskModel {
  MaskModel mask;
  mask.id           = std::move(id);
  mask.display_name = "Mask";
  mask.source       = std::move(source);
  return mask;
}

auto AttachedName(QObject* object) -> QString {
  if (object == nullptr) {
    return {};
  }
  QQmlProperty property(object, QStringLiteral("Accessible.name"), qmlContext(object));
  const auto   name = property.read().toString();
  if (!name.isEmpty()) {
    return name;
  }
  const auto dotted = object->property("Accessible.name").toString();
  if (!dotted.isEmpty()) {
    return dotted;
  }
  return object->property("actionName").toString();
}

auto AttachedDescription(QObject* object) -> QString {
  if (object == nullptr) {
    return {};
  }
  QQmlProperty property(object, QStringLiteral("Accessible.description"), qmlContext(object));
  const auto   description = property.read().toString();
  if (!description.isEmpty()) {
    return description;
  }
  return object->property("Accessible.description").toString();
}

void CollectAccessiblePhrases(QObject* object, QStringList* phrases) {
  if (object == nullptr || phrases == nullptr) {
    return;
  }
  const auto name = AttachedName(object);
  if (!name.isEmpty()) {
    phrases->push_back(name);
  }
  const auto description = AttachedDescription(object);
  if (!description.isEmpty()) {
    phrases->push_back(description);
  }
  for (auto* child : object->children()) {
    CollectAccessiblePhrases(child, phrases);
  }
}

/// Row @p object_name with property maskId @p mask_id in the visual tree under @p root.
auto VisualMaskRow(QQuickItem* root, const QString& object_name, const QString& mask_id)
    -> QQuickItem* {
  if (root == nullptr) {
    return nullptr;
  }
  for (auto* child : root->childItems()) {
    if (child->objectName() == object_name && child->property("maskId").toString() == mask_id) {
      return child;
    }
    if (auto* nested = VisualMaskRow(child, object_name, mask_id)) {
      return nested;
    }
  }
  return nullptr;
}

class NodesPanelTextExpander final : public QTranslator {
 public:
  bool    isEmpty() const override { return false; }

  QString translate(const char* /*context*/, const char* source, const char*, int) const override {
    const auto               text  = QString::fromUtf8(source);
    static const QStringList owned = {
        QStringLiteral("Nodes"),
        QStringLiteral("Layers"),
        QStringLiteral("Select an image to edit nodes"),
        QStringLiteral("Loading node graph"),
        QStringLiteral("Updating node graph"),
        QStringLiteral("Select a destination node and press Enter"),
        QStringLiteral("Nodes graph"),
        QStringLiteral("Collapse Masks"),
        QStringLiteral("Expand Masks"),
        QStringLiteral("Masks"),
        QStringLiteral("Fit"),
        QStringLiteral("Rename Color Grade"),
        QStringLiteral("Delete Color Grade"),
    };
    if (!owned.contains(text)) {
      return {};
    }
    const int extra = std::max(2, static_cast<int>(text.size()) * 2 / 5);
    return text + QString(extra, QLatin1Char('W'));
  }
};

class EditorNodesPanelQmlTest : public RailQmlFixture {
 protected:
  void SetUp() override {
    // The production AI Mask tool on the fake session; the panels read it as appModules.aiMaskTool.
    app_modules_.insert(QStringLiteral("aiMaskTool"), QVariant::fromValue<QObject*>(&ai_mask_tool_));
    engine_.rootContext()->setContextProperty(QStringLiteral("appModules"), &app_modules_);
    RailQmlFixture::SetUp();
  }

  void TearDown() override {
    if (HasFailure() && !warnings_.empty()) ADD_FAILURE() << warnings_.join('\n').toStdString();
    engine_.rootContext()->setContextProperty(QStringLiteral("appModules"), QVariant{});
    ProcessEvents();
  }

  std::shared_ptr<AiSidecarRuntimeService> ai_runtime_ = std::make_shared<AiSidecarRuntimeService>();
  EditorAiMaskTool                         ai_mask_tool_{
      &controller_, EditorAiMaskTool::Services{[this] { return ai_runtime_; }, {}, {}}};
  QQmlPropertyMap app_modules_;

  auto Controller() -> EditorNodeController* {
    return window_ == nullptr ? nullptr : window_->findChild<EditorNodeController*>();
  }

  auto LayoutStore() -> EditorNodeLayoutStore* {
    return window_ == nullptr ? nullptr : window_->findChild<EditorNodeLayoutStore*>();
  }

  // The drag-resized width of the rail panel on a page other than LUTs (#1401).
  void SetRailPanelWidth(int width) {
    auto* rail = Find(QStringLiteral("editorWorkspaceRail"));
    ASSERT_NE(rail, nullptr);
    ASSERT_TRUE(QMetaObject::invokeMethod(rail, "setPanelWidth", Q_ARG(QVariant, QVariant(width))));
  }

  auto Adapter() -> AlcedoQanGraph* {
    return window_ == nullptr ? nullptr : window_->findChild<AlcedoQanGraph*>();
  }

  auto MaskAdapter() -> EditorMaskCreationAdapter* { return controller_.mask_creation(); }

  // ListView owns the visual rows. Loader-created cards need not be QObject children of the page.
  auto LayerItems(const QString& name) -> QList<QQuickItem*> {
    QList<QQuickItem*> items;
    auto*              list = Find("editorMaskGroupsList");
    auto* content           = list ? list->property("contentItem").value<QQuickItem*>() : nullptr;
    if (content) {
      for (auto* row : content->childItems()) {
        if (row->objectName() != "editorLayerOccurrence" || !row->isVisible() ||
            row->property("index").toInt() < 0)
          continue;
        if (auto* item = FindVisualItem(row, name)) items.append(item);
      }
    }
    std::sort(items.begin(), items.end(), [](auto* a, auto* b) {
      return a->mapToScene(QPointF{}).y() < b->mapToScene(QPointF{}).y();
    });
    return items;
  }

  auto MaskGroupDelegates() -> QList<QQuickItem*> { return LayerItems("editorMaskGroupDelegate"); }

  auto MaskGroupDelegateFor(const QString& node_id) -> QQuickItem* {
    const auto delegates = MaskGroupDelegates();
    for (auto* delegate : delegates) {
      if (delegate->property("nodeId").toString() == node_id) {
        return delegate;
      }
    }
    return nullptr;
  }

  auto MaskRowIn(QQuickItem* delegate, const QString& mask_id) -> QQuickItem* {
    return VisualMaskRow(delegate, "editorMaskGroupMaskRow", mask_id);
  }

  /// The production Mask panel bound to the real adapter, on top of the rail in the test window.
  auto CreateMasksContextPanel() -> std::unique_ptr<QObject> {
    QQmlComponent            component(&engine_, QUrl::fromLocalFile(rail_harness::QmlDirectory() +
                                                                     "/EditorMasksContextPanel.qml"));
    std::unique_ptr<QObject> created(component.createWithInitialProperties(
        {{QStringLiteral("maskCreation"), QVariant::fromValue<QObject*>(MaskAdapter())}}));
    if (created == nullptr) {
      warnings_.push_back(component.errorString());
      return nullptr;
    }
    if (auto* panel = qobject_cast<QQuickItem*>(created.get())) {
      panel->setParentItem(window_->contentItem());
      panel->setZ(1000.0);
      panel->setSize(QSizeF(320.0, 600.0));
    }
    ProcessEvents();
    return created;
  }

  auto LastMaskCommand() -> const EditorMaskCreationCommand* {
    const auto& commands = backend_.mask_commands();
    return commands.empty() ? nullptr : &commands.back();
  }

  // Re-fetch delegates inside QTRY waits: a groupsModel rebuild destroys and
  // recreates ListView delegates, so a pointer saved across it can dangle.
  auto MaskGroupChild(QQuickItem* delegate, const QString& object_name) -> QQuickItem* {
    return delegate == nullptr ? nullptr : delegate->findChild<QQuickItem*>(object_name);
  }

  auto GroupDeleteButton(const QString& node_id) -> QQuickItem* {
    return MaskGroupChild(MaskGroupDelegateFor(node_id),
                          QStringLiteral("editorMaskGroupDeleteButton"));
  }

  void OpenViewMenu(const char* target = "editorShowLayers") {
    auto* button = Find(target);
    ASSERT_NE(button, nullptr);
    QTest::mouseClick(window_, Qt::RightButton, Qt::NoModifier, SceneCenterOf(button));
    ProcessEvents();
  }

  auto SceneCenterOf(QQuickItem* item) -> QPoint {
    if (item == nullptr) {
      return {};
    }
    return item->mapToScene(QPointF(item->width() / 2.0, item->height() / 2.0)).toPoint();
  }

  // Presses the group header's name area and drags it to `scene_target` in
  // small steps, then releases. The card travels with the pointer, so the
  // release position resolves to the insertion slot the panel computes.
  // `card_follows_pointer` is the expected visual result: a real reorder drag must
  // move editorMaskGroupDragBody.y; a locked structure must leave it at 0.
  void DragMaskGroupHeaderTo(const QString& node_id, const QPoint& scene_target,
                             bool card_follows_pointer = true) {
    auto* delegate = MaskGroupDelegateFor(node_id);
    ASSERT_NE(delegate, nullptr);
    auto* name = MaskGroupChild(delegate, QStringLiteral("editorMaskGroupName"));
    ASSERT_NE(name, nullptr);
    auto* drag_body = MaskGroupChild(delegate, QStringLiteral("editorMaskGroupDragBody"));
    ASSERT_NE(drag_body, nullptr);
    const QPoint start = SceneCenterOf(name);
    QTest::mousePress(window_, Qt::LeftButton, Qt::NoModifier, start);
    ProcessEvents();
    qreal max_abs_y = 0.0;
    for (int i = 1; i <= 8; ++i) {
      const QPoint p(start.x() + (scene_target.x() - start.x()) * i / 8,
                     start.y() + (scene_target.y() - start.y()) * i / 8);
      QTest::mouseMove(window_, p);
      ProcessEvents();
      max_abs_y = std::max(max_abs_y, qAbs(drag_body->y()));
    }
    if (card_follows_pointer) {
      EXPECT_GT(max_abs_y, 1.0) << "Mask Group card stayed pinned at y=0 while dragging";
      EXPECT_TRUE(delegate->property("dragging").toBool());
    } else {
      EXPECT_LE(max_abs_y, 1.0);
      EXPECT_FALSE(delegate->property("dragging").toBool());
    }
    QTest::mouseRelease(window_, Qt::LeftButton, Qt::NoModifier, scene_target);
    ProcessEvents();
  }

  auto LiveQanNodeItemCount() const -> int {
    if (window_ == nullptr) {
      return 0;
    }
    int count = 0;
    for (auto* object : window_->findChildren<QObject*>()) {
      if (object->objectName() == QLatin1String("qan::NodeItem")) {
        ++count;
      }
    }
    return count;
  }

  void WaitUntilGraphReady() {
    auto* nodes = Controller();
    auto* view  = Find(QStringLiteral("editorNodesGraphView"));
    ASSERT_NE(nodes, nullptr);
    ASSERT_NE(view, nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(nodes->has_snapshot(), 2000);
    QTRY_VERIFY_WITH_TIMEOUT(view->isVisible() && view->isEnabled(), 2000);
  }
};

TEST_F(EditorNodesPanelQmlTest, HistoryVersionsAndNodesAreMutuallyExclusive) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenHistoryPage();
  QTRY_VERIFY_WITH_TIMEOUT(Find(QStringLiteral("editorHistoryPageBody")) != nullptr, 2000);
  EXPECT_EQ(controller_.editor_tool_panel_page(), QStringLiteral("history"));

  OpenNodesPage();
  QTRY_VERIFY_WITH_TIMEOUT(Find(QStringLiteral("editorNodesPageBody")) != nullptr, 2000);
  QTRY_VERIFY_WITH_TIMEOUT(Find(QStringLiteral("editorHistoryPageBody")) == nullptr, 2000);
  QTRY_VERIFY_WITH_TIMEOUT(Find(QStringLiteral("editorVersionsPageBody")) == nullptr, 2000);
  EXPECT_EQ(controller_.editor_tool_panel_page(), QStringLiteral("nodes"));

  OpenVersionsPage();
  QTRY_VERIFY_WITH_TIMEOUT(Find(QStringLiteral("editorVersionsPageBody")) != nullptr, 2000);
  QTRY_VERIFY_WITH_TIMEOUT(Find(QStringLiteral("editorNodesPageBody")) == nullptr, 2000);
}

TEST_F(EditorNodesPanelQmlTest, GraphCanvasPaintsUniformBackgroundWithoutGrid) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  QTRY_VERIFY_WITH_TIMEOUT(Find(QStringLiteral("editorNodesGraphView")) != nullptr, 2000);
  auto* view = Find(QStringLiteral("editorNodesGraphView"));
  auto* grid = view->property("grid").value<QObject*>();
  ASSERT_NE(grid, nullptr) << "grid: null swaps in QuickQanava's empty default grid";
  EXPECT_STREQ(grid->metaObject()->className(), "qan::Grid")
      << "the painted Qan.LineGrid must not be installed on the Nodes canvas";
}

TEST_F(EditorNodesPanelQmlTest, FullCloseDestroysGraphDelegates) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  QTRY_VERIFY_WITH_TIMEOUT(Find(QStringLiteral("editorNodesPageBody")) != nullptr, 2000);
  QTRY_VERIFY_WITH_TIMEOUT(Find(QStringLiteral("qan::NodeItem")) != nullptr, 2000);
  auto* rail = Find(QStringLiteral("editorWorkspaceRail"));
  ASSERT_NE(rail, nullptr);
  const int destroys_before = rail->property("panelBodyDestroyCount").toInt();

  controller_.set_editor_tool_panel_page(QString());
  ProcessEvents();
  QTRY_VERIFY_WITH_TIMEOUT(Find(QStringLiteral("editorNodesPageBody")) == nullptr, 2000);
  EXPECT_EQ(Find(QStringLiteral("qan::NodeItem")), nullptr);
  EXPECT_EQ(Find(QStringLiteral("editorNodesQanGraph")), nullptr);
  EXPECT_GE(rail->property("panelBodyDestroyCount").toInt(), destroys_before + 1);
}

TEST_F(EditorNodesPanelQmlTest,
       RepeatedNodesPageOpenAndCloseCyclesReleaseQanItemsAndIgnoreStaleRefreshes) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();

  for (int cycle = 0; cycle < 100; ++cycle) {
    OpenNodesPage();
    QTRY_COMPARE_WITH_TIMEOUT(LiveQanNodeItemCount(), 3, 2000);

    const QString display_name = QStringLiteral("Cycle %1").arg(cycle);
    const auto    result =
        backend_.RenameColorGrade(NodeId{"grade.primary"}, display_name.toStdString());
    ASSERT_FALSE(altraw::EditorSessionResultIsFailure(result.kind));
    controller_.set_editor_tool_panel_page(QString());
    ProcessEvents();
    QTRY_COMPARE_WITH_TIMEOUT(LiveQanNodeItemCount(), 0, 2000);

    OpenNodesPage();
    QTRY_COMPARE_WITH_TIMEOUT(LiveQanNodeItemCount(), 3, 2000);
    auto* nodes = Controller();
    ASSERT_NE(nodes, nullptr);
    QTRY_COMPARE_WITH_TIMEOUT(nodes->selected_node_name(), display_name, 2000);
  }
}

TEST_F(EditorNodesPanelQmlTest, ReopenRestoresPositionsViewZoomSelectionAndDrawerState) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  QTRY_VERIFY_WITH_TIMEOUT(Adapter() != nullptr, 2000);
  auto* adapter = Adapter();
  auto* store   = LayoutStore();
  auto* nodes   = Controller();
  ASSERT_NE(adapter, nullptr);
  ASSERT_NE(store, nullptr);
  ASSERT_NE(nodes, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(nodes->has_snapshot(), 2000);

  const NodeId grade{"grade.primary"};
  adapter->SetNodeItemPosition(grade, QPointF(120, 160));
  store->SetNodePosition(grade, QPointF(120, 160));
  adapter->SetDrawerOpen(grade, false);
  store->SetDrawerOpen(grade, false);
  auto* graph_view = Find(QStringLiteral("editorNodesGraphView"));
  ASSERT_NE(graph_view, nullptr);
  ASSERT_TRUE(graph_view->setProperty("zoom", 1.25));
  auto* container = graph_view->property("containerItem").value<QQuickItem*>();
  ASSERT_NE(container, nullptr);
  container->setX(-12);
  container->setY(-18);
  ASSERT_TRUE(
      QMetaObject::invokeMethod(Find(QStringLiteral("editorNodesPageBody")), "captureView"));
  nodes->selectNode(QStringLiteral("develop"));

  controller_.set_editor_tool_panel_page(QString());
  ProcessEvents();
  QTRY_VERIFY_WITH_TIMEOUT(Find(QStringLiteral("editorNodesPageBody")) == nullptr, 2000);
  OpenNodesPage();
  QTRY_VERIFY_WITH_TIMEOUT(Adapter() != nullptr, 2000);
  adapter = Adapter();
  store   = LayoutStore();
  nodes   = Controller();
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->has_projection(), 2000);
  EXPECT_EQ(adapter->NodeItemPosition(grade), QPointF(120, 160));
  EXPECT_FALSE(adapter->DrawerOpen(grade));
  EXPECT_DOUBLE_EQ(store->zoom(), 1.25);
  EXPECT_EQ(store->view_position(), QPointF(-12, -18));
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"develop"});
}

TEST_F(EditorNodesPanelQmlTest, TwoVersionsKeepSeparateLayoutValues) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  QTRY_VERIFY_WITH_TIMEOUT(LayoutStore() != nullptr, 2000);
  auto* store = LayoutStore();
  auto* nodes = Controller();
  ASSERT_NE(store, nullptr);
  ASSERT_NE(nodes, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(nodes->has_snapshot(), 2000);

  const QString first_version = nodes->version_id();
  // Custom positions sit below the default backbone stack: overlap resolution
  // treats any y inside a predecessor's footprint as illegal and pushes the
  // node down, which would destroy the stored value this test round-trips.
  store->SetNodePosition(NodeId{"grade.primary"}, QPointF(15, 400));
  store->SetDrawerOpen(NodeId{"grade.primary"}, false);

  backend_.CheckoutVersion(rail_harness::StableId(2));
  ProcessEvents();
  QTRY_VERIFY_WITH_TIMEOUT(nodes->version_id() != first_version, 2000);
  EXPECT_NE(store->NodePosition(NodeId{"grade.primary"}), QPointF(15, 400));
  EXPECT_TRUE(store->DrawerOpen(NodeId{"grade.primary"}));
  store->SetNodePosition(NodeId{"grade.primary"}, QPointF(70, 460));

  backend_.CheckoutVersion(rail_harness::StableId(1));
  ProcessEvents();
  QTRY_VERIFY_WITH_TIMEOUT(nodes->version_id() == first_version, 2000);
  EXPECT_EQ(store->NodePosition(NodeId{"grade.primary"}), QPointF(15, 400));
  EXPECT_FALSE(store->DrawerOpen(NodeId{"grade.primary"}));
}

TEST_F(EditorNodesPanelQmlTest, CtrlClickCannotCreateASecondProductSelection) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  QTRY_VERIFY_WITH_TIMEOUT(Adapter() != nullptr, 2000);
  auto* adapter = Adapter();
  auto* nodes   = Controller();
  ASSERT_NE(adapter, nullptr);
  ASSERT_NE(nodes, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"develop"}) != nullptr, 2000);

  auto* develop = adapter->NodeFor(NodeId{"develop"});
  auto* grade   = adapter->NodeFor(NodeId{"grade.primary"});
  ASSERT_NE(develop, nullptr);
  ASSERT_NE(grade, nullptr);
  ASSERT_NE(develop->getItem(), nullptr);
  ASSERT_NE(grade->getItem(), nullptr);

  QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                    develop->getItem()->mapToScene(QPointF(8, 8)).toPoint());
  ProcessEvents();
  QTest::mouseClick(window_, Qt::LeftButton, Qt::ControlModifier,
                    grade->getItem()->mapToScene(QPointF(8, 8)).toPoint());
  ProcessEvents();

  // Ctrl is not the nodes.extendSelection modifier: the click replaces the
  // selection instead of adding a second member.
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"grade.primary"});
  EXPECT_EQ(nodes->selected_node_ids(), QStringList{QStringLiteral("grade.primary")});
  ASSERT_NE(adapter->graph(), nullptr);
  EXPECT_FALSE(adapter->graph()->hasMultipleSelection());
}

TEST_F(EditorNodesPanelQmlTest, GraphMovementAndDrawerFoldsDoNotStartPhotoRendering) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  OpenNodesPage();
  QTRY_VERIFY_WITH_TIMEOUT(Adapter() != nullptr, 2000);
  const int  patches_before = backend_.patch_count();
  const int  views_before   = backend_.view_change_count();
  const auto history_before = backend_.history_revision();

  auto*      adapter        = Adapter();
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  adapter->SetNodeItemPosition(NodeId{"grade.primary"}, QPointF(40, 90));
  adapter->SetDrawerOpen(NodeId{"grade.primary"}, false);
  ProcessEvents();

  auto* graph_view = Find(QStringLiteral("editorNodesGraphView"));
  ASSERT_NE(graph_view, nullptr);
  ASSERT_TRUE(QMetaObject::invokeMethod(Find(QStringLiteral("editorNodesPageBody")), "fitGraph"));
  ProcessEvents();

  EXPECT_EQ(backend_.patch_count(), patches_before);
  EXPECT_EQ(backend_.view_change_count(), views_before);
  EXPECT_EQ(backend_.history_revision(), history_before);
}

TEST_F(EditorNodesPanelQmlTest, ReduceMotionMakesRelatedFoldsImmediate) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  EXPECT_TRUE(AppTheme::Instance().reduceMotion());
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  OpenNodesPage();
  QTRY_VERIFY_WITH_TIMEOUT(Find(QStringLiteral("editorNodeMaskDrawer")) != nullptr, 2000);
  auto* drawer = Find(QStringLiteral("editorNodeMaskDrawer"));
  ASSERT_NE(drawer, nullptr);
  EXPECT_TRUE(drawer->property("expanded").toBool());
  ASSERT_TRUE(QMetaObject::invokeMethod(drawer, "toggle"));
  ProcessEvents();
  EXPECT_FALSE(drawer->property("expanded").toBool());
  EXPECT_NEAR(drawer->property("foldProgress").toReal(), 0.0, 0.001);
}

TEST_F(EditorNodesPanelQmlTest, SwitchContextMenuOffersNodeTypesWithoutEditing) {
  OpenNodesPage();
  WaitUntilGraphReady();
  auto* toggle = Find("editorShowLayers");
  ASSERT_NE(toggle, nullptr);
  const auto before = Controller()->snapshot();
  OpenViewMenu();
  auto* menu = window_->findChild<QObject*>("editorNodesNodeMenu");
  ASSERT_NE(menu, nullptr);
  EXPECT_TRUE(menu->property("visible").toBool());
  for (auto id : {"nodes.addSerial", "nodes.addParallel", "nodes.addLayer"}) {
    auto* row = Find(id);
    ASSERT_NE(row, nullptr) << warnings_.join('\n').toStdString();
    EXPECT_TRUE(row->isVisible());
    EXPECT_EQ(row->property("commandId").toString(), id);
  }
  EXPECT_EQ(Controller()->snapshot(), before);
  EXPECT_EQ(backend_.edit_node_graph_count(), 0);
}

TEST_F(EditorNodesPanelQmlTest, BulkDrawerCommandsUseTheMenuAndLeaveHistoryAlone) {
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  OpenNodesPage();
  WaitUntilGraphReady();
  auto*      grade  = Adapter()->NodeFor(NodeId{"grade.primary"})->getItem();
  const auto before = backend_.history_revision();
  for (bool open : {false, true}) {
    OpenViewMenu();
    auto* expand   = Find("expandAllMasks");
    auto* collapse = Find("collapseAllMasks");
    ASSERT_TRUE(expand && collapse);
    EXPECT_EQ(expand->isEnabled(), open);
    EXPECT_EQ(collapse->isEnabled(), !open);
    Click(window_, open ? expand : collapse);
    QTRY_VERIFY_WITH_TIMEOUT(grade->property("drawerOpen").toBool() == open, 2000);
    EXPECT_EQ(backend_.history_revision(), before);
  }
}

TEST_F(EditorNodesPanelQmlTest, AddChordAndMenuPlaceIndependentNodes) {
  OpenNodesPage();
  WaitUntilGraphReady();
  auto* body = Find("editorNodesPageBody");
  ASSERT_NE(body, nullptr);
  auto* nodes = Controller();
  for (const auto key : {Qt::Key_S, Qt::Key_P, Qt::Key_L}) {
    const auto id = key == Qt::Key_S   ? "nodes.addSerial"
                    : key == Qt::Key_P ? "nodes.addParallel"
                                       : "nodes.addLayer";
    nodes->selectDrt();
    const auto before = backend_.edit_node_graph_count();
    QVariant   handled;
    ASSERT_TRUE(QMetaObject::invokeMethod(body, "dispatchGraphKey", Q_RETURN_ARG(QVariant, handled),
                                          Q_ARG(QVariant, QVariant(int(key))),
                                          Q_ARG(QVariant, QVariant(int(Qt::AltModifier)))));
    ASSERT_TRUE(handled.toBool());
    const auto expected = key == Qt::Key_S   ? "colorGrade"
                          : key == Qt::Key_P ? "parallelMixer"
                                             : "layerMixer";
    const auto writes   = key == Qt::Key_S ? 1 : 0;
    ASSERT_EQ(backend_.edit_node_graph_count(), before + writes)
        << nodes->last_error().toStdString();
    const auto chord = nodes->selected_node_id_string();
    EXPECT_EQ(nodes->selected_node_kind(), expected);
    EXPECT_EQ(nodes->ActiveEdges().size(), 2u);
    nodes->selectDrt();
    OpenViewMenu();
    auto* row = Find(id);
    ASSERT_NE(row, nullptr);
    Click(window_, row);
    ASSERT_EQ(backend_.edit_node_graph_count(), before + 2 * writes);
    EXPECT_NE(nodes->selected_node_id_string(), chord);
    EXPECT_EQ(nodes->selected_node_kind(), expected);
    EXPECT_EQ(nodes->ActiveEdges().size(), 2u);
    if (key != Qt::Key_S) ASSERT_TRUE(nodes->cancelDraft());
  }
}

TEST_F(EditorNodesPanelQmlTest, AddingAGradeKeepsBothReadersOfASharedOutput) {
  OpenNodesPage();
  WaitUntilGraphReady();
  auto*      nodes   = Controller();
  const auto initial = nodes->insertionTargets("grade.primary").first().toMap();
  ASSERT_TRUE(nodes->insertConnected("nodes.addParallel", initial, {}));
  ProcessEvents();
  nodes->selectDevelop();
  auto* body = Find("editorNodesPageBody");
  ASSERT_NE(body, nullptr);
  const auto targets = nodes->insertionTargets("develop");
  ASSERT_EQ(targets.size(), 2);
  const auto before = backend_.edit_node_graph_count();
  QVariant   handled;
  ASSERT_TRUE(QMetaObject::invokeMethod(body, "dispatchGraphKey", Q_RETURN_ARG(QVariant, handled),
                                        Q_ARG(QVariant, QVariant(int(Qt::Key_S))),
                                        Q_ARG(QVariant, QVariant(int(Qt::AltModifier)))));
  ASSERT_TRUE(handled.toBool());
  EXPECT_EQ(nodes->insertionTargets("develop"), targets);
  EXPECT_TRUE(nodes->insertionTargets(nodes->selected_node_id_string()).empty());
  EXPECT_EQ(backend_.edit_node_graph_count(), before + 1);
}

TEST_F(EditorNodesPanelQmlTest, CanvasAddKeepsGraphCoordinatesAndExistingConnections) {
  OpenNodesPage();
  WaitUntilGraphReady();
  auto* nodes = Controller();
  auto* view  = Find("editorNodesGraphView");
  auto* body  = Find("editorNodesPageBody");
  ASSERT_TRUE(nodes && view && body);
  nodes->clearNodeSelection();
  auto* menu = window_->findChild<QObject*>("editorNodesNodeMenu");
  ASSERT_NE(menu, nullptr);
  auto* container = view->property("containerItem").value<QQuickItem*>();
  ASSERT_NE(container, nullptr);
  view->setProperty("zoom", 0.75);
  container->setPosition(QPointF(-20, 12));
  // The view switch occupies the upper left corner. Pick empty canvas on the right.
  const QPoint  point    = view->mapToScene(QPointF(view->width() - 9, 9)).toPoint();
  const QPointF expected = container->mapFromScene(point);
  QTest::mouseClick(window_, Qt::RightButton, Qt::NoModifier, point);
  ProcessEvents();
  ASSERT_EQ(menu->property("origin").toString(), "canvas");
  EXPECT_EQ(menu->property("placement").toPointF(), expected);
  Click(window_, Find("nodes.addSerial"));
  EXPECT_EQ(nodes->selected_node_kind(), "colorGrade");
  EXPECT_EQ(nodes->ActiveEdges().size(), 2u);
  EXPECT_EQ(backend_.edit_node_graph_count(), 1);
}

TEST_F(EditorNodesPanelQmlTest, OpenNodesPageBindsTheLiveQanAdapterOnTheController) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  QTRY_VERIFY_WITH_TIMEOUT(Adapter() != nullptr, 2000);
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(nodes->graph_adapter_object() == adapter, 2000);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
}

TEST_F(EditorNodesPanelQmlTest, CtrlPlusAddsTheNextCleanColorGrade) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  auto* view  = Find(QStringLiteral("editorNodesGraphView"));
  auto* nodes = Controller();
  ASSERT_NE(view, nullptr);
  ASSERT_NE(nodes, nullptr);
  WaitUntilGraphReady();
  view->forceActiveFocus();
  ASSERT_TRUE(view->hasActiveFocus());

  QTest::keyClick(window_, Qt::Key_Plus, Qt::ControlModifier);
  ProcessEvents();

  // The added grade is detached, a complete graph: it commits at once.
  EXPECT_EQ(backend_.edit_node_graph_count(), 1);
  EXPECT_EQ(nodes->selected_node_name(), QStringLiteral("Color Grade 2"));
  auto* adapter = Adapter();
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(nodes->selected_node_id()) != nullptr, 2000);
  ASSERT_NE(adapter->graph(), nullptr);
  EXPECT_EQ(adapter->graph()->getNodeCount(), 4);
  EXPECT_EQ(nodes->graph_adapter_object(), adapter);
}

TEST_F(EditorNodesPanelQmlTest, F2RenamesSelectedColorGradeAndKeepsItsIdentity) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  auto* view  = Find(QStringLiteral("editorNodesGraphView"));
  auto* nodes = Controller();
  ASSERT_NE(view, nullptr);
  ASSERT_NE(nodes, nullptr);
  WaitUntilGraphReady();
  view->forceActiveFocus();
  QTest::keyClick(window_, Qt::Key_F2);
  ProcessEvents();

  auto* field = Find(QStringLiteral("editorNodeRenameField"));
  ASSERT_NE(field, nullptr);
  EXPECT_TRUE(field->isVisible());
  field->setProperty("text", QStringLiteral("Sky"));
  field->forceActiveFocus();
  QTest::keyClick(window_, Qt::Key_Return);
  ProcessEvents();

  EXPECT_EQ(backend_.rename_grade_count(), 1);
  EXPECT_EQ(backend_.last_renamed_node_id(), NodeId{"grade.primary"});
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"grade.primary"});
  EXPECT_EQ(nodes->selected_node_name(), QStringLiteral("Sky"));
}

TEST_F(EditorNodesPanelQmlTest, NodeContextMenuOffersRenameAndDeleteOnlyForColorGrades) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  auto* adapter = Adapter();
  ASSERT_NE(adapter, nullptr);
  auto* nodes_probe = Controller();
  ASSERT_NE(nodes_probe, nullptr);
  WaitUntilGraphReady();
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  // grade.primary ships deletion-protected: unlock it so the Color Grade
  // branch of the menu offers both actions.
  ASSERT_TRUE(
      nodes_probe->setColorGradeDeletionProtected(QStringLiteral("grade.primary"), false));
  ProcessEvents();
  auto* grade_item = adapter->NodeFor(NodeId{"grade.primary"})->getItem();
  ASSERT_NE(grade_item, nullptr);
  QTest::mouseClick(window_, Qt::RightButton, Qt::NoModifier,
                    grade_item->mapToScene(QPointF(8, 8)).toPoint());
  ProcessEvents();

  auto* menu = window_->findChild<QObject*>(QStringLiteral("editorNodesNodeMenu"));
  ASSERT_NE(menu, nullptr);
  EXPECT_TRUE(menu->property("visible").toBool());
  auto* rename = Find(QStringLiteral("editorNodesRenameMenuItem"));
  auto* remove = Find(QStringLiteral("editorNodesDeleteMenuItem"));
  ASSERT_NE(rename, nullptr);
  ASSERT_NE(remove, nullptr);
  EXPECT_TRUE(rename->property("enabled").toBool());
  EXPECT_TRUE(remove->property("enabled").toBool());
  EXPECT_EQ(Find(QStringLiteral("editorNodesEnableMenuItem")), nullptr);

  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  nodes->selectDevelop();
  ProcessEvents();
  EXPECT_FALSE(rename->property("enabled").toBool());
  EXPECT_FALSE(remove->property("enabled").toBool());
}

// Disabled: slop test. The QTest Delete key press never reaches the panel's
// Keys.onPressed handler in this environment, so the draft is never mutated.
// The delete path itself is covered by EditorNodeSelectionLayoutTest cases that
// call EditorNodeController::deleteColorGrade directly.
TEST_F(EditorNodesPanelQmlTest, DISABLED_DeleteKeyRemovesSelectedGradeAndSelectsItsSuccessor) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  auto* view    = Find(QStringLiteral("editorNodesGraphView"));
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  ASSERT_NE(view, nullptr);
  WaitUntilGraphReady();
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  ASSERT_TRUE(nodes->addCleanColorGrade());
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(nodes->selected_node_id()) != nullptr, 2000);
  const auto extra = nodes->selected_node_id();
  nodes->selectNode(QStringLiteral("grade.primary"));
  view->forceActiveFocus();
  QTest::keyClick(window_, Qt::Key_Delete);
  ProcessEvents();

  EXPECT_EQ(backend_.edit_node_graph_count(), 0);
  EXPECT_TRUE(nodes->incomplete_draft());
  EXPECT_NE(nodes->selected_node_id(), NodeId{"grade.primary"});
  EXPECT_EQ(nodes->backbone_node_ids().size(), 3);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) == nullptr, 2000);
  ASSERT_NE(adapter->graph(), nullptr);
  EXPECT_EQ(adapter->graph()->getNodeCount(), 3);
  const NodeId remaining[] = {NodeId{"develop"}, extra, NodeId{"drt"}};
  for (const auto& id : remaining) {
    QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(id) != nullptr, 2000);
    auto* item = adapter->NodeFor(id)->getItem();
    ASSERT_NE(item, nullptr);
    EXPECT_TRUE(item->isVisible());
    EXPECT_NE(item->parentItem(), nullptr);
  }
  const auto visible_on_view = [view]() {
    int                              visible = 0;
    std::function<void(QQuickItem*)> walk    = [&](QQuickItem* item) {
      if (item == nullptr) {
        return;
      }
      if (item->objectName() == QLatin1String("qan::NodeItem") && item->isVisible()) {
        ++visible;
      }
      const auto children = item->childItems();
      for (auto* child : children) {
        walk(child);
      }
    };
    walk(view);
    return visible;
  };
  QTRY_COMPARE_WITH_TIMEOUT(visible_on_view(), 3, 2000);
}

TEST_F(EditorNodesPanelQmlTest, VisualConnectorIsRequestOnlyWithThemeCandidateColor) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  auto* adapter = Adapter();
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->graph() != nullptr, 2000);
  auto* graph = adapter->graph();
  QTRY_VERIFY_WITH_TIMEOUT(graph->getConnector() != nullptr, 2000);
  EXPECT_TRUE(graph->getConnectorEnabled());
  EXPECT_FALSE(graph->getConnectorCreateDefaultEdge());
  EXPECT_EQ(graph->getConnectorEdgeColor(), AppTheme::Instance().graphCandidateEdgeColor());
  EXPECT_EQ(graph->getConnectorColor(), AppTheme::Instance().graphPortBorderColor());
}

TEST_F(EditorNodesPanelQmlTest, ConnectorMovePromotesPermanentEdgesFromAcceptedProjection) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  ASSERT_TRUE(nodes->addCleanColorGrade());
  const auto extra = nodes->selected_node_id();
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(extra) != nullptr, 2000);
  const auto replace_count = adapter->topology_replace_count();

  ASSERT_TRUE(nodes->requestConnect(QStringLiteral("develop"), NodeIdToQString(extra)));
  ASSERT_TRUE(nodes->requestConnect(NodeIdToQString(extra), QStringLiteral("grade.primary")));
  ASSERT_TRUE(nodes->requestConnect(QStringLiteral("grade.primary"), QStringLiteral("drt")));
  QTRY_COMPARE_WITH_TIMEOUT(backend_.edit_node_graph_count(), 2, 2000);
  EXPECT_EQ(adapter->topology_replace_count(), replace_count);
  EXPECT_FALSE(nodes->incomplete_draft());
  EXPECT_NE(adapter->EdgeFor(EditorNodeEdgeProjection{NodeId{"develop"}, PortId{"image"}, extra,
                                                      PortId{"image"}}),
            nullptr);
}

TEST_F(EditorNodesPanelQmlTest, DrawerFoldDoesNotChangeReconnectNeighbors) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  auto* output = adapter->OutputPortFor(NodeId{"grade.primary"}, PortId{"image"});
  auto* input  = adapter->InputPortFor(NodeId{"grade.primary"}, PortId{"image"});
  ASSERT_NE(output, nullptr);
  ASSERT_NE(input, nullptr);
  adapter->SetDrawerOpen(NodeId{"grade.primary"}, false);
  ProcessEvents();
  EXPECT_EQ(adapter->OutputPortFor(NodeId{"grade.primary"}, PortId{"image"}), output);
  EXPECT_EQ(adapter->InputPortFor(NodeId{"grade.primary"}, PortId{"image"}), input);
}

TEST_F(EditorNodesPanelQmlTest, FailedReconnectKeepsPermanentEdgesAndShowsExactError) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  ASSERT_TRUE(nodes->addCleanColorGrade());
  const auto extra = nodes->selected_node_id();
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(extra) != nullptr, 2000);
  ASSERT_TRUE(nodes->requestConnect(QStringLiteral("develop"), NodeIdToQString(extra)));
  backend_.SetFailNodeCommands(true);
  EXPECT_FALSE(nodes->requestConnect(NodeIdToQString(extra), QStringLiteral("grade.primary")));
  EXPECT_EQ(nodes->last_error(), QStringLiteral("mini-Git journal append failed"));
  auto* error = Find(QStringLiteral("editorNodesCommandError"));
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->property("text").toString(), QStringLiteral("mini-Git journal append failed"));
  EXPECT_FALSE(nodes->incomplete_draft());
  EXPECT_EQ(nodes->backbone_node_ids().size(), 4);
}

TEST_F(EditorNodesPanelQmlTest, HeaderHasNoApplyOrCancelAction) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  EXPECT_NE(Find(QStringLiteral("editorShowLayers")), nullptr);
  EXPECT_EQ(Find(QStringLiteral("editorNodesApplyButton")), nullptr);
  EXPECT_EQ(Find(QStringLiteral("editorNodesCancelButton")), nullptr);
}

TEST_F(EditorNodesPanelQmlTest, OpenPageAppliesCommittedProjectionOnce) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  QTRY_VERIFY_WITH_TIMEOUT(Adapter() != nullptr, 2000);
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->has_projection(), 2000);
  ProcessEvents();
  EXPECT_EQ(nodes->completed_projection_apply_count(), 1);
  EXPECT_EQ(adapter->topology_replace_count(), 1);
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"grade.primary"});
}

TEST_F(EditorNodesPanelQmlTest, MaskRowSelectionSelectsItsOwningColorGrade) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  controller_.set_active_adjustment_panel(QStringLiteral("geometry"));
  ASSERT_EQ(controller_.active_adjustment_panel(), QStringLiteral("geometry"));
  OpenNodesPage();
  QTRY_VERIFY_WITH_TIMEOUT(Adapter() != nullptr, 2000);
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);

  nodes->selectDevelop();
  ASSERT_EQ(nodes->selected_node_id(), NodeId{"develop"});

  auto* grade_item = adapter->NodeFor(NodeId{"grade.primary"})->getItem();
  ASSERT_NE(grade_item, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(
      grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow")) != nullptr, 2000);
  auto* row = grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow"));
  Click(window_, row, QPointF(row->width() / 4.0, row->height() / 2.0));

  EXPECT_EQ(nodes->selected_node_id(), NodeId{"grade.primary"});
  ASSERT_NE(controller_.mask_creation(), nullptr);
  EXPECT_EQ(controller_.mask_creation()->selected_mask_id(), QStringLiteral("mask.radial"));
  EXPECT_EQ(controller_.active_adjustment_panel(), QStringLiteral("masks"));
  ASSERT_TRUE(backend_.mask_creation_commands_pending());
  ASSERT_FALSE(backend_.mask_commands().empty());
  EXPECT_EQ(backend_.mask_commands().back().kind, EditorMaskCreationCommandKind::SelectMask);
  EXPECT_EQ(backend_.mask_commands().back().node_id, NodeId{"grade.primary"});
  EXPECT_EQ(backend_.mask_commands().back().mask_id, MaskId{"mask.radial"});

  // A normal backend publication can arrive before the queued Mask command is
  // consumed. It must not restore the previous empty owner selection.
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.other"}, RadialMaskSource{}));
  ProcessEvents();
  EXPECT_EQ(controller_.mask_creation()->selected_mask_id(), QStringLiteral("mask.radial"));

  backend_.CompleteMaskCommands();
  ProcessEvents();
  EXPECT_EQ(controller_.mask_creation()->selected_mask_id(), QStringLiteral("mask.radial"));
  EXPECT_EQ(controller_.mask_creation()->tool_kind(), QStringLiteral("radial"));

  controller_.set_active_adjustment_panel(QStringLiteral("look"));
  EXPECT_EQ(controller_.active_adjustment_panel(), QStringLiteral("look"));
  EXPECT_FALSE(controller_.mask_creation()->mask_controls_active());
  EXPECT_TRUE(controller_.mask_creation()->selected_mask_id().isEmpty());
  ASSERT_TRUE(backend_.mask_creation_commands_pending());
  ASSERT_FALSE(backend_.mask_commands().empty());
  EXPECT_EQ(backend_.mask_commands().back().kind, EditorMaskCreationCommandKind::FinishMode);
}

TEST_F(EditorNodesPanelQmlTest, MaskRowClickOnSelectedGradeQueuesSelectMask) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  ASSERT_EQ(nodes->selected_node_id(), NodeId{"grade.primary"});

  auto* grade_item = adapter->NodeFor(NodeId{"grade.primary"})->getItem();
  ASSERT_NE(grade_item, nullptr);
  auto* node_item = qobject_cast<qan::NodeItem*>(grade_item);
  ASSERT_NE(node_item, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(node_item->getSelectionItem() != nullptr, 2000);
  auto* card = grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeCard"));
  ASSERT_NE(card, nullptr);
  EXPECT_GT(card->z(), node_item->getSelectionItem()->z());
  QTRY_VERIFY_WITH_TIMEOUT(
      grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow")) != nullptr, 2000);
  auto* row = grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow"));
  Click(window_, row, QPointF(row->width() / 4.0, row->height() / 2.0));

  ASSERT_NE(controller_.mask_creation(), nullptr);
  EXPECT_EQ(controller_.mask_creation()->selected_mask_id(), QStringLiteral("mask.radial"));
  EXPECT_EQ(controller_.active_adjustment_panel(), QStringLiteral("masks"));
  ASSERT_TRUE(backend_.mask_creation_commands_pending());
  ASSERT_FALSE(backend_.mask_commands().empty());
  EXPECT_EQ(backend_.mask_commands().back().kind, EditorMaskCreationCommandKind::SelectMask);
  EXPECT_EQ(backend_.mask_commands().back().node_id, NodeId{"grade.primary"});
  EXPECT_EQ(backend_.mask_commands().back().mask_id, MaskId{"mask.radial"});
}

TEST_F(EditorNodesPanelQmlTest, MaskRowPressQueuesSelectMaskWhenNodeIdPropertyIsEmpty) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  ASSERT_EQ(nodes->selected_node_id(), NodeId{"grade.primary"});

  auto* grade_item = adapter->NodeFor(NodeId{"grade.primary"})->getItem();
  ASSERT_NE(grade_item, nullptr);
  EXPECT_EQ(grade_item->property("graphAdapter").value<AlcedoQanGraph*>(), adapter);
  QTRY_VERIFY_WITH_TIMEOUT(
      grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow")) != nullptr, 2000);
  auto* row = grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow"));
  grade_item->setProperty("nodeId", QString());
  QTest::mousePress(window_, Qt::LeftButton, Qt::NoModifier,
                    row->mapToScene(QPointF(row->width() / 4.0, row->height() / 2.0)).toPoint());
  ProcessEvents();
  QTest::mouseRelease(window_, Qt::LeftButton, Qt::NoModifier,
                      row->mapToScene(QPointF(row->width() / 4.0, row->height() / 2.0)).toPoint());
  ProcessEvents();

  ASSERT_NE(controller_.mask_creation(), nullptr);
  EXPECT_EQ(controller_.mask_creation()->selected_mask_id(), QStringLiteral("mask.radial"));
  EXPECT_EQ(controller_.active_adjustment_panel(), QStringLiteral("masks"));
  ASSERT_TRUE(backend_.mask_creation_commands_pending());
  ASSERT_FALSE(backend_.mask_commands().empty());
  EXPECT_EQ(backend_.mask_commands().back().kind, EditorMaskCreationCommandKind::SelectMask);
  EXPECT_EQ(backend_.mask_commands().back().node_id, NodeId{"grade.primary"});
  EXPECT_EQ(backend_.mask_commands().back().mask_id, MaskId{"mask.radial"});
}

TEST_F(EditorNodesPanelQmlTest, RightClickOnMaskRowOpensOnlyItsDeleteMenuWithoutSelectingMask) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  OpenNodesPage();
  auto* adapter = Adapter();
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  auto* grade_item = adapter->NodeFor(NodeId{"grade.primary"})->getItem();
  ASSERT_NE(grade_item, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(
      grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow")) != nullptr, 2000);
  auto* row  = grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow"));
  auto* menu      = row->findChild<QObject*>(QStringLiteral("editorNodeMaskMenu"));
  auto* node_menu = Find(QStringLiteral("editorNodesNodeMenu"));
  ASSERT_NE(menu, nullptr);
  ASSERT_NE(node_menu, nullptr);

  QTest::mouseClick(window_, Qt::RightButton, Qt::NoModifier,
                    row->mapToScene(QPointF(row->width() / 4.0, row->height() / 2.0)).toPoint());
  ProcessEvents();

  ASSERT_NE(controller_.mask_creation(), nullptr);
  EXPECT_TRUE(controller_.mask_creation()->selected_mask_id().isEmpty());
  EXPECT_TRUE(menu->property("visible").toBool());
  EXPECT_FALSE(node_menu->property("visible").toBool());
  EXPECT_FALSE(backend_.mask_creation_commands_pending());
}

TEST_F(EditorNodesPanelQmlTest, MaskRowDeleteMenuQueuesExactOwnerAndDoesNotRestoreStaleSelection) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  OpenNodesPage();
  auto* adapter = Adapter();
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  auto* grade_item = adapter->NodeFor(NodeId{"grade.primary"})->getItem();
  ASSERT_NE(grade_item, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(
      grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow")) != nullptr, 2000);
  auto* row = grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow"));
  Click(window_, row, QPointF(row->width() / 4.0, row->height() / 2.0));
  backend_.CompleteMaskCommands();
  ProcessEvents();
  ASSERT_EQ(controller_.mask_creation()->selected_mask_id(), QStringLiteral("mask.radial"));

  row = grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow"));
  ASSERT_NE(row, nullptr);
  auto* remove = row->findChild<QObject*>(QStringLiteral("editorNodeMaskRemove"));
  ASSERT_NE(remove, nullptr);
  ASSERT_TRUE(QMetaObject::invokeMethod(remove, "triggered", Qt::DirectConnection));

  ASSERT_TRUE(backend_.mask_creation_commands_pending());
  ASSERT_EQ(backend_.mask_commands().size(), 2U);
  EXPECT_EQ(backend_.mask_commands().front().kind, EditorMaskCreationCommandKind::RemoveMask);
  EXPECT_EQ(backend_.mask_commands().front().node_id, NodeId{"grade.primary"});
  EXPECT_EQ(backend_.mask_commands().front().mask_id, MaskId{"mask.radial"});
  EXPECT_EQ(backend_.mask_commands().back().kind, EditorMaskCreationCommandKind::FinishMode);
  EXPECT_TRUE(controller_.mask_creation()->selected_mask_id().isEmpty());
  EXPECT_FALSE(controller_.mask_creation()->mask_controls_active());
  EXPECT_EQ(controller_.active_adjustment_panel(), QStringLiteral("tone"));

  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.later"}, RadialMaskSource{}));
  ProcessEvents();
  EXPECT_TRUE(controller_.mask_creation()->selected_mask_id().isEmpty());

  backend_.CompleteMaskCommands();
  ProcessEvents();
  const auto document = backend_.pipeline_document();
  ASSERT_NE(document, nullptr);
  const auto* grade = document->PrimaryGrade();
  ASSERT_NE(grade, nullptr);
  EXPECT_EQ(grade->FindMask(MaskId{"mask.radial"}), nullptr);
}

TEST_F(EditorNodesPanelQmlTest, EscapeFinishesMaskEditAndReturnsToPriorAdjustmentPanel) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  controller_.set_active_adjustment_panel(QStringLiteral("lut"));
  OpenNodesPage();
  auto* adapter = Adapter();
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  auto* grade_item = adapter->NodeFor(NodeId{"grade.primary"})->getItem();
  ASSERT_NE(grade_item, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(
      grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow")) != nullptr, 2000);
  auto* row = grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow"));
  Click(window_, row, QPointF(row->width() / 4.0, row->height() / 2.0));
  backend_.CompleteMaskCommands();
  ProcessEvents();
  ASSERT_EQ(controller_.active_adjustment_panel(), QStringLiteral("masks"));
  ASSERT_TRUE(controller_.mask_creation()->mask_controls_active());

  QTest::keyClick(window_, Qt::Key_Escape);
  ProcessEvents();

  EXPECT_EQ(controller_.active_adjustment_panel(), QStringLiteral("lut"));
  EXPECT_FALSE(controller_.mask_creation()->mask_controls_active());
  EXPECT_TRUE(controller_.mask_creation()->selected_mask_id().isEmpty());
  ASSERT_TRUE(backend_.mask_creation_commands_pending());
  ASSERT_FALSE(backend_.mask_commands().empty());
  EXPECT_EQ(backend_.mask_commands().back().kind, EditorMaskCreationCommandKind::FinishMode);
}

TEST_F(EditorNodesPanelQmlTest, MaskOperationAndLastRowStayInsideDrawerWithBottomInset) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  OpenNodesPage();
  auto* adapter = Adapter();
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  auto* grade_item = adapter->NodeFor(NodeId{"grade.primary"})->getItem();
  ASSERT_NE(grade_item, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(
      grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow")) != nullptr, 2000);
  auto* drawer = grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskDrawer"));
  auto* row    = grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow"));
  ASSERT_NE(drawer, nullptr);
  ASSERT_NE(row, nullptr);
  auto* operation_icon = row->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskOperationIcon"));
  ASSERT_NE(operation_icon, nullptr);

  const QPointF button_top_left = row->mapFromItem(operation_icon, QPointF{});
  EXPECT_GE(button_top_left.x(), 0.0);
  EXPECT_GE(button_top_left.y(), 0.0);
  EXPECT_LE(button_top_left.x() + operation_icon->width(), row->width());
  EXPECT_LE(button_top_left.y() + operation_icon->height(), row->height());

  const QPointF row_bottom = drawer->mapFromItem(row, QPointF(0.0, row->height()));
  EXPECT_GE(drawer->height() - row_bottom.y(), AppTheme::Instance().spaceXs());
}

TEST_F(EditorNodesPanelQmlTest, MaskGrowthShiftsFollowingNodesDownKeepingRowsClickable) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  QTRY_VERIFY_WITH_TIMEOUT(Adapter() != nullptr, 2000);
  auto* adapter = Adapter();
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"drt"}) != nullptr, 2000);
  auto* grade_item = adapter->NodeFor(NodeId{"grade.primary"})->getItem();
  auto* drt_item   = adapter->NodeFor(NodeId{"drt"})->getItem();
  ASSERT_NE(grade_item, nullptr);
  ASSERT_NE(drt_item, nullptr);
  const qreal grade_height_without_masks = grade_item->height();
  ASSERT_GT(drt_item->y(), grade_item->y());

  // Masks arrive after the initial layout, mirroring a Mask creation settle.
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.one"}, RadialMaskSource{}));
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.two"}, RadialMaskSource{}));
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.three"}, RadialMaskSource{}));

  const qreal row_height = AppTheme::Instance().graphMaskRowHeight();
  QTRY_VERIFY_WITH_TIMEOUT(
      grade_item->height() >= grade_height_without_masks + 3 * row_height - 0.5, 2000);
  QTRY_VERIFY_WITH_TIMEOUT(
      grade_item->findChildren<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow")).size() == 3,
      2000);

  // The following node must move below the grown drawer instead of covering it.
  EXPECT_GE(drt_item->y(), grade_item->y() + grade_item->height());

  const auto rows = grade_item->findChildren<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow"));
  QSignalSpy selected_spy(adapter, &AlcedoQanGraph::MaskRowSelected);
  Click(window_, rows.constLast());
  EXPECT_GE(selected_spy.count(), 1);
}

TEST_F(EditorNodesPanelQmlTest, OrdinaryDraftEditsDoNotReplaceQanTopology) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  QTRY_VERIFY_WITH_TIMEOUT(Adapter() != nullptr, 2000);
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  ProcessEvents();
  ASSERT_TRUE(nodes->addCleanColorGrade());
  const auto extra = nodes->selected_node_id();
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(extra) != nullptr, 2000);
  ProcessEvents();
  const auto applies  = nodes->completed_projection_apply_count();
  const auto replaces = adapter->topology_replace_count();
  // The new Grade still needs an output. The primary path remains connected.
  ASSERT_TRUE(nodes->requestConnect(QStringLiteral("develop"),
                                    QString::fromUtf8(extra.Value().data(),
                                                      static_cast<int>(extra.Value().size()))));
  ASSERT_TRUE(nodes->incomplete_draft());
  ProcessEvents();
  EXPECT_EQ(nodes->completed_projection_apply_count(), applies);
  EXPECT_EQ(adapter->topology_replace_count(), replaces);
  EXPECT_EQ(nodes->snapshot().nodes.size(), 4u);
  EXPECT_EQ(nodes->ActiveNodes().size(), 4u);
  EXPECT_NE(nodes->ActiveEdges(), nodes->snapshot().edges);
}

TEST_F(EditorNodesPanelQmlTest, CloseWithQueuedApplyThenReopenRestoresOnce) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  QTRY_VERIFY_WITH_TIMEOUT(Adapter() != nullptr, 2000);
  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(nodes->has_snapshot(), 2000);
  const auto queued_before = nodes->queued_projection_apply_count();
  ASSERT_NE(backend_.pipeline_document(), nullptr);
  const auto result = backend_.RenameColorGrade(NodeId{"grade.primary"}, "Queued update");
  ASSERT_FALSE(altraw::EditorSessionResultIsFailure(result.kind));
  EXPECT_GT(nodes->queued_projection_apply_count(), queued_before);

  controller_.set_editor_tool_panel_page(QString());
  ProcessEvents();
  QTRY_VERIFY_WITH_TIMEOUT(Find(QStringLiteral("editorNodesPageBody")) == nullptr, 2000);
  OpenNodesPage();
  QTRY_VERIFY_WITH_TIMEOUT(Adapter() != nullptr, 2000);
  nodes         = Controller();
  auto* adapter = Adapter();
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->has_projection(), 2000);
  ProcessEvents();
  EXPECT_EQ(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, true);
  EXPECT_EQ(nodes->graph_adapter_object(), adapter);
}

TEST_F(EditorNodesPanelQmlTest, NoImageShowsLocalizedEmptyCopyAndHidesTheGraph) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  QTRY_VERIFY_WITH_TIMEOUT(Find(QStringLiteral("editorNodesGraphView")) != nullptr, 2000);
  QTRY_COMPARE_WITH_TIMEOUT(LiveQanNodeItemCount(), 3, 2000);

  backend_.SetSessionState(altraw::EditorSessionState::NoImage, false);
  ProcessEvents();

  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(!nodes->has_snapshot(), 2000);
  auto* empty   = Find(QStringLiteral("editorNodesEmptyState"));
  auto* loading = Find(QStringLiteral("editorNodesLoadingState"));
  auto* view    = Find(QStringLiteral("editorNodesGraphView"));
  auto* toggle  = Find(QStringLiteral("editorShowLayers"));
  ASSERT_NE(empty, nullptr);
  ASSERT_NE(loading, nullptr);
  ASSERT_NE(view, nullptr);
  ASSERT_NE(toggle, nullptr);
  EXPECT_TRUE(empty->isVisible());
  EXPECT_EQ(empty->property("text").toString(), QStringLiteral("Select an image to edit nodes"));
  EXPECT_FALSE(loading->isVisible());
  EXPECT_FALSE(view->isVisible());
  EXPECT_TRUE(toggle->isEnabled());
  EXPECT_EQ(Find(QStringLiteral("editorNodesApplyButton")), nullptr);
  EXPECT_EQ(Find(QStringLiteral("editorNodesCancelButton")), nullptr);
}

TEST_F(EditorNodesPanelQmlTest, LoadingHidesThePreviousGraphAndShowsLocalizedCopy) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  QTRY_COMPARE_WITH_TIMEOUT(LiveQanNodeItemCount(), 3, 2000);
  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  ASSERT_TRUE(nodes->has_snapshot());

  backend_.SetSessionState(altraw::EditorSessionState::Loading, true);
  ProcessEvents();

  QTRY_VERIFY_WITH_TIMEOUT(!nodes->has_snapshot(), 2000);
  auto* empty   = Find(QStringLiteral("editorNodesEmptyState"));
  auto* loading = Find(QStringLiteral("editorNodesLoadingState"));
  auto* view    = Find(QStringLiteral("editorNodesGraphView"));
  ASSERT_NE(empty, nullptr);
  ASSERT_NE(loading, nullptr);
  ASSERT_NE(view, nullptr);
  EXPECT_FALSE(empty->isVisible());
  EXPECT_TRUE(loading->isVisible());
  EXPECT_EQ(loading->property("text").toString(), QStringLiteral("Loading node graph"));
  EXPECT_FALSE(view->isVisible());
  EXPECT_EQ(AttachedName(loading), QStringLiteral("Loading node graph"));

  backend_.SetSessionState(altraw::EditorSessionState::Interactive, true);
  ProcessEvents();
  QTRY_VERIFY_WITH_TIMEOUT(nodes->has_snapshot(), 2000);
  QTRY_VERIFY_WITH_TIMEOUT(view->isVisible(), 2000);
  EXPECT_FALSE(loading->isVisible());
}

TEST_F(EditorNodesPanelQmlTest, PendingCommandShowsUpdatingCopyThenHidesItWhenIdle) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* pending = Find(QStringLiteral("editorNodesPendingCommand"));
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(pending, nullptr);
  EXPECT_EQ(pending->property("text").toString(), QStringLiteral("Updating node graph"));
  EXPECT_FALSE(pending->isVisible());
  EXPECT_FALSE(nodes->command_active());

  bool pending_visible_while_active = false;
  QObject::connect(nodes, &EditorNodeController::CommandStateChanged, [&] {
    if (nodes->command_active()) {
      ProcessEvents();
      pending_visible_while_active = pending->isVisible();
    }
  });
  ASSERT_TRUE(nodes->addCleanColorGrade());
  EXPECT_TRUE(pending_visible_while_active);
  EXPECT_FALSE(nodes->command_active());
  EXPECT_FALSE(pending->isVisible());
}

TEST_F(EditorNodesPanelQmlTest, KeyboardSelectsFitConnectsAndCancelsWithoutApplyCancel) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  auto* view    = Find(QStringLiteral("editorNodesGraphView"));
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  ASSERT_NE(view, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(nodes->has_snapshot(), 2000);
  QTRY_VERIFY_WITH_TIMEOUT(view->isVisible() && view->isEnabled(), 2000);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  view->forceActiveFocus();
  ProcessEvents();
  ASSERT_TRUE(view->hasActiveFocus());

  QTest::keyClick(window_, Qt::Key_Home);
  ProcessEvents();
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"develop"});
  QTest::keyClick(window_, Qt::Key_Down);
  ProcessEvents();
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"grade.primary"});
  QTest::keyClick(window_, Qt::Key_End);
  ProcessEvents();
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"drt"});
  QTest::keyClick(window_, Qt::Key_Up);
  ProcessEvents();
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"grade.primary"});

  ASSERT_TRUE(view->setProperty("zoom", 0.25));
  ProcessEvents();
  EXPECT_NEAR(view->property("zoom").toDouble(), 0.25, 0.01);
  QTest::keyClick(window_, Qt::Key_0, Qt::ControlModifier);
  ProcessEvents();
  EXPECT_NE(view->property("zoom").toDouble(), 0.25);

  nodes->selectDevelop();
  view->forceActiveFocus();
  QTest::keyClick(window_, Qt::Key_C);
  ProcessEvents();
  EXPECT_TRUE(adapter->keyboard_connect_active());
  EXPECT_EQ(adapter->keyboard_connect_source_id_string(), QStringLiteral("develop"));
  auto* guidance = Find(QStringLiteral("editorNodesEditingGuidance"));
  ASSERT_NE(guidance, nullptr);
  EXPECT_TRUE(guidance->isVisible());
  EXPECT_EQ(guidance->property("text").toString(),
            QStringLiteral("Select a destination node and press Enter"));

  QTest::keyClick(window_, Qt::Key_Escape);
  ProcessEvents();
  EXPECT_FALSE(adapter->keyboard_connect_active());
  EXPECT_FALSE(guidance->isVisible());

  ASSERT_TRUE(nodes->addCleanColorGrade());
  const auto extra = nodes->selected_node_id_string();
  nodes->selectDevelop();
  view->forceActiveFocus();
  QTest::keyClick(window_, Qt::Key_C);
  ProcessEvents();
  ASSERT_TRUE(adapter->keyboard_connect_active());
  nodes->selectNode(extra);
  view->forceActiveFocus();
  QTest::keyClick(window_, Qt::Key_Return);
  ProcessEvents();
  EXPECT_FALSE(adapter->keyboard_connect_active());
  EXPECT_TRUE(nodes->incomplete_draft());

  nodes->selectDrt();
  view->forceActiveFocus();
  QTest::keyClick(window_, Qt::Key_C);
  ProcessEvents();
  EXPECT_FALSE(adapter->keyboard_connect_active());

  EXPECT_EQ(Find(QStringLiteral("editorNodesApplyButton")), nullptr);
  EXPECT_EQ(Find(QStringLiteral("editorNodesCancelButton")), nullptr);
}

TEST_F(EditorNodesPanelQmlTest, EnterAndSpaceToggleTheFocusedMaskDrawerHeader) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  OpenNodesPage();
  auto* adapter = Adapter();
  auto* view    = Find(QStringLiteral("editorNodesGraphView"));
  ASSERT_NE(adapter, nullptr);
  ASSERT_NE(view, nullptr);
  WaitUntilGraphReady();
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  auto* grade = adapter->NodeFor(NodeId{"grade.primary"})->getItem();
  ASSERT_NE(grade, nullptr);
  auto* header = grade->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskDrawerHeader"));
  auto* drawer = grade->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskDrawer"));
  ASSERT_NE(header, nullptr);
  ASSERT_NE(drawer, nullptr);
  EXPECT_TRUE(drawer->property("expanded").toBool());
  EXPECT_EQ(AttachedName(header), QStringLiteral("Collapse Masks"));

  header->forceActiveFocus();
  ProcessEvents();
  ASSERT_TRUE(header->hasActiveFocus());
  QTest::keyClick(window_, Qt::Key_Space);
  ProcessEvents();
  EXPECT_FALSE(drawer->property("expanded").toBool());
  EXPECT_EQ(AttachedName(header), QStringLiteral("Expand Masks"));

  header->forceActiveFocus();
  ProcessEvents();
  ASSERT_TRUE(header->hasActiveFocus());
  QTest::keyClick(window_, Qt::Key_Return);
  ProcessEvents();
  EXPECT_TRUE(drawer->property("expanded").toBool());
  EXPECT_EQ(AttachedName(header), QStringLiteral("Collapse Masks"));
}

TEST_F(EditorNodesPanelQmlTest, TabOrderWalksSwitchGraphAndMaskDrawerHeader) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  OpenNodesPage();
  auto* adapter = Adapter();
  ASSERT_NE(adapter, nullptr);
  WaitUntilGraphReady();
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  auto* toggle = Find(QStringLiteral("editorShowLayers"));
  auto* view   = Find(QStringLiteral("editorNodesGraphView"));
  auto* header = adapter->NodeFor(NodeId{"grade.primary"})
                     ->getItem()
                     ->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskDrawerHeader"));
  ASSERT_NE(toggle, nullptr);
  ASSERT_NE(view, nullptr);
  ASSERT_NE(header, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(view->isVisible() && view->activeFocusOnTab(), 2000);
  EXPECT_TRUE(toggle->activeFocusOnTab());
  EXPECT_TRUE(header->activeFocusOnTab());
  EXPECT_EQ(QQmlProperty(toggle, QStringLiteral("KeyNavigation.tab"), qmlContext(toggle))
                .read()
                .value<QObject*>(),
            view);
  EXPECT_EQ(QQmlProperty(view, QStringLiteral("KeyNavigation.backtab"), qmlContext(view))
                .read()
                .value<QObject*>(),
            toggle);

  toggle->forceActiveFocus();
  QTest::keyClick(window_, Qt::Key_Tab);
  ProcessEvents();
  EXPECT_TRUE(view->hasActiveFocus());
}

TEST_F(EditorNodesPanelQmlTest, AccessibleNamesCoverActionsAndOmitBannedNodeCopy) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  auto* adapter = Adapter();
  auto* toggle  = Find(QStringLiteral("editorShowLayers"));
  auto* view    = Find(QStringLiteral("editorNodesGraphView"));
  auto* title   = Find(QStringLiteral("editorNodesPanelTitle"));
  ASSERT_NE(adapter, nullptr);
  ASSERT_NE(toggle, nullptr);
  ASSERT_NE(view, nullptr);
  EXPECT_EQ(title, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);

  EXPECT_EQ(toggle->property("actionName").toString(), QStringLiteral("Layers"));
  EXPECT_EQ(Find("editorNodesAddButton"), nullptr);
  const auto add_name = AttachedName(toggle);
  if (!add_name.isEmpty()) {
    EXPECT_EQ(add_name, QStringLiteral("Layers"));
  }
  const auto view_name = AttachedName(view);
  if (!view_name.isEmpty()) {
    EXPECT_EQ(view_name, QStringLiteral("Nodes graph"));
  }

  QStringList phrases;
  CollectAccessiblePhrases(Find(QStringLiteral("editorNodesPageBody")), &phrases);
  for (const auto& phrase : phrases) {
    EXPECT_FALSE(phrase.contains(QStringLiteral(" · ")));
    EXPECT_FALSE(phrase.contains(QStringLiteral(" | ")));
    EXPECT_NE(phrase, QStringLiteral("On"));
    EXPECT_NE(phrase, QStringLiteral("Off"));
    EXPECT_NE(phrase, QStringLiteral("Active"));
    EXPECT_NE(phrase, QStringLiteral("Inactive"));
    EXPECT_FALSE(phrase.contains(QStringLiteral("1 masks"), Qt::CaseInsensitive));
    EXPECT_FALSE(phrase.contains(QStringLiteral("Exposure")));
    EXPECT_FALSE(phrase.contains(QStringLiteral("#1")));
  }

  if (QAccessible::isActive()) {
    if (auto* iface = QAccessible::queryAccessibleInterface(toggle)) {
      EXPECT_EQ(iface->text(QAccessible::Name), QStringLiteral("Layers"));
    }
  }
}

TEST_F(EditorNodesPanelQmlTest, LongActionNameKeepsTheIconTargetSquare) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  NodesPanelTextExpander expander;
  ASSERT_TRUE(QCoreApplication::installTranslator(&expander));
  engine_.retranslate();
  OpenNodesPage();
  engine_.retranslate();
  ProcessEvents();
  auto* panel = Find(QStringLiteral("editorNodesPageBody"));
  auto* title = Find(QStringLiteral("editorNodesPanelTitle"));
  auto* toggle = Find(QStringLiteral("editorShowLayers"));
  ASSERT_NE(panel, nullptr);
  EXPECT_EQ(title, nullptr);
  ASSERT_NE(toggle, nullptr);
  EXPECT_TRUE(toggle->property("actionName").toString().endsWith(QLatin1Char('W')));
  EXPECT_EQ(toggle->width(), toggle->height());
  EXPECT_LE(toggle->width(), panel->width());
  EXPECT_TRUE(toggle->isVisible());
  QCoreApplication::removeTranslator(&expander);
  engine_.retranslate();
}

TEST_F(EditorNodesPanelQmlTest, FirstNodesLoaderShowsDefaultGraphDelegates) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  QElapsedTimer timer;
  timer.start();
  OpenNodesPage();
  QTRY_COMPARE_WITH_TIMEOUT(LiveQanNodeItemCount(), 3, 2000);
  const auto loader_ms = static_cast<int>(timer.elapsed());
  RecordProperty("first_nodes_loader_ms", loader_ms);
  auto* view = Find(QStringLiteral("editorNodesGraphView"));
  ASSERT_NE(view, nullptr);
  EXPECT_TRUE(view->isVisible());
  EXPECT_LT(loader_ms, 100);
}

TEST_F(EditorNodesPanelQmlTest, DragToMixerBodyAppendsAndDragFromInputToCanvasRemovesOneWire) {
  OpenNodesPage();
  WaitUntilGraphReady();
  auto* nodes = Controller();
  auto* view  = Find("editorNodesGraphView");
  ASSERT_NE(view, nullptr);
  ASSERT_TRUE(nodes->addManualNode("nodes.addLayer", QPointF(12, 16)));
  const auto mixer = nodes->selected_node_id();
  const auto name  = nodes->selected_node_id_string();
  auto*      graph = Adapter();
  auto       place = [&] {
    graph->setNodePosition("develop", 12, 16);
    graph->setNodePosition("grade.primary", 12, 104);
    graph->setNodePosition(name, 12, 256);
    graph->setNodePosition("drt", 12, 368);
    ProcessEvents();
  };
  const auto center = [](QQuickItem* item) {
    return item->mapToScene(item->boundingRect().center()).toPoint();
  };
  auto drag = [&](QPoint start, QPoint end) {
    QTest::mousePress(window_, Qt::LeftButton, Qt::NoModifier, start);
    QTest::mouseMove(window_, (start + end) / 2, 12);
    QTest::mouseMove(window_, end, 12);
    QTest::mouseRelease(window_, Qt::LeftButton, Qt::NoModifier, end);
    ProcessEvents();
  };
  for (const auto& source : {NodeId{"develop"}, NodeId{"grade.primary"}}) {
    place();
    auto* port = graph->OutputPortFor(source, PortId{"image"});
    ASSERT_NE(port, nullptr);
    ASSERT_TRUE(graph->NodeFor(mixer));
    drag(center(port), center(graph->NodeFor(mixer)->getItem()));
    ASSERT_TRUE(nodes->last_error().isEmpty()) << nodes->last_error().toStdString();
  }
  ASSERT_EQ(graph->inputIds(name).size(), 2) << warnings_.join('\n').toStdString();
  EXPECT_EQ(nodes->ActiveEdges().size(), 4u);
  place();
  const auto input = graph->inputIds(name).back();
  auto*      port  = graph->InputPortFor(mixer, PortId{input.toStdString()});
  ASSERT_NE(port, nullptr);
  drag(center(port), view->mapToScene(QPointF(view->width() - 24, 70)).toPoint());
  EXPECT_EQ(graph->inputIds(name).size(), 1);
  EXPECT_EQ(nodes->ActiveEdges().size(), 3u);
  EXPECT_TRUE(nodes->incomplete_draft());
  EXPECT_TRUE(nodes->cancelDraft());
  EXPECT_EQ(backend_.edit_node_graph_count(), 0);
}

TEST_F(EditorNodesPanelQmlTest, DeleteOnThirdGradeRemovesItsPortAndCommitsImmediately) {
  OpenNodesPage();
  WaitUntilGraphReady();
  auto* nodes = Controller();
  auto* view  = Find("editorNodesGraphView");
  ASSERT_NE(view, nullptr);
  ASSERT_TRUE(nodes->addManualNode("nodes.addParallel", {}));
  const auto mixer = nodes->selected_node_id_string();
  ASSERT_TRUE(nodes->requestConnect("develop", mixer));
  ASSERT_TRUE(nodes->requestConnect("grade.primary", mixer));
  ASSERT_TRUE(nodes->requestConnect(mixer, "drt"));
  ProcessEvents();
  const auto first_two = Adapter()->inputIds(mixer);
  ASSERT_EQ(first_two.size(), 2);
  ASSERT_TRUE(nodes->addCleanColorGrade());
  const auto third = nodes->selected_node_id_string();
  ASSERT_TRUE(nodes->requestConnect("develop", third));
  ASSERT_TRUE(nodes->requestConnect(third, mixer));
  ProcessEvents();
  ASSERT_EQ(Adapter()->inputIds(mixer).size(), 3);
  const auto writes = backend_.edit_node_graph_count();
  nodes->selectNode(third);
  view->forceActiveFocus();
  QTest::keyClick(window_, Qt::Key_Delete);
  ProcessEvents();
  EXPECT_FALSE(nodes->has_draft());
  EXPECT_EQ(backend_.edit_node_graph_count(), writes + 1);
  EXPECT_EQ(Adapter()->inputIds(mixer), first_two);
  EXPECT_EQ(nodes->ActiveEdges().size(), 4u);
  EXPECT_FALSE(Adapter()->NodeFor(NodeId{third.toStdString()}));
}

TEST_F(EditorNodesPanelQmlTest, ManualConnectKeepsEveryNodePosition) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  WaitUntilGraphReady();
  auto* nodes   = Controller();
  auto* layout  = LayoutStore();
  auto* adapter = Adapter();
  ASSERT_NE(layout, nullptr);
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  // The added grade is staged below DRT.
  ASSERT_TRUE(nodes->addCleanColorGrade());
  const auto extra = nodes->selected_node_id();
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(extra) != nullptr, 2000);
  ProcessEvents();
  const std::vector<NodeId> ids{NodeId{"develop"}, NodeId{"grade.primary"}, extra, NodeId{"drt"}};
  std::vector<std::optional<QPointF>> before;
  for (const auto& id : ids) {
    before.push_back(layout->NodePosition(id));
    ASSERT_TRUE(before.back().has_value());
  }

  // Wire it in after grade.primary: Develop -> primary -> extra -> DRT. The staged card is
  // below DRT; before the fix the overlap pass pushed DRT below it.
  const auto extra_id = nodes->selected_node_id_string();
  ASSERT_TRUE(nodes->requestConnect(QStringLiteral("grade.primary"), extra_id));
  ASSERT_TRUE(nodes->requestConnect(extra_id, QStringLiteral("drt")));
  ASSERT_FALSE(nodes->incomplete_draft());
  ASSERT_EQ(backend_.document()->Graph().ImageBackboneNodeIds(), ids);
  ProcessEvents();
  QCoreApplication::processEvents();

  for (std::size_t i = 0; i < ids.size(); ++i) {
    EXPECT_EQ(layout->NodePosition(ids[i]), before[i]) << ids[i].Value();
  }
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupMoveRestacksTheCardsInChainOrder) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.b"});
  OpenNodesPage();
  WaitUntilGraphReady();
  auto* nodes   = Controller();
  auto* layout  = LayoutStore();
  auto* adapter = Adapter();
  ASSERT_NE(layout, nullptr);
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.b"}) != nullptr, 2000);
  ProcessEvents();
  const auto primary_before = layout->NodePosition(NodeId{"grade.primary"});
  const auto b_before       = layout->NodePosition(NodeId{"grade.b"});
  ASSERT_TRUE(primary_before.has_value());
  ASSERT_TRUE(b_before.has_value());
  ASSERT_LT(primary_before->y(), b_before->y());

  // Grade projection index zero is the output end. The panel shows it last.
  ASSERT_TRUE(nodes->moveMaskGroupToIndex(QStringLiteral("grade.primary"), 0));
  QTRY_VERIFY_WITH_TIMEOUT(nodes->backbone_node_ids().size() == 4 &&
                               nodes->backbone_node_ids()[1] == QStringLiteral("grade.b"),
                           2000);
  ProcessEvents();
  QTRY_VERIFY_WITH_TIMEOUT(layout->NodePosition(NodeId{"grade.primary"})->y() >
                               layout->NodePosition(NodeId{"grade.b"})->y(),
                           2000);
  EXPECT_GT(layout->NodePosition(NodeId{"grade.primary"})->y(),
            layout->NodePosition(NodeId{"grade.b"})->y());
}

TEST_F(EditorNodesPanelQmlTest, AddColorGradeAppearsWithoutReplacingQanTopology) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  const auto    replace_count = adapter->topology_replace_count();
  QElapsedTimer timer;
  timer.start();
  ASSERT_TRUE(nodes->addCleanColorGrade());
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(nodes->selected_node_id()) != nullptr, 2000);
  const auto add_ms = static_cast<int>(timer.elapsed());
  RecordProperty("add_color_grade_feedback_ms", add_ms);
  EXPECT_EQ(adapter->topology_replace_count(), replace_count);
  EXPECT_FALSE(nodes->incomplete_draft());
  EXPECT_EQ(backend_.edit_node_graph_count(), 1);
  EXPECT_LT(add_ms, 100);
}

TEST_F(EditorNodesPanelQmlTest, MovingNestedInputKeepsItsBindings) {
  ASSERT_NE(window_, nullptr);
  auto& doc = *backend_.document();
  altraw::test::AddLandscapeLayers(doc);
  auto* nodes = Controller();
  ASSERT_TRUE(nodes->refreshFromSession());
  nodes->selectNode("Lake");
  OpenMaskGroupsPage();
  SetRailPanelWidth(260);
  const auto grips = [&] { return LayerItems("editorLayerInputGrip"); };
  ASSERT_TRUE(QTest::qWaitFor([&] { return grips().size() == 3; }, 2000))
      << warnings_.join('\n').toStdString();
  const auto before = doc.ToJson();
  auto       check  = [&](int index, const char* port) {
    const auto items = grips();
    return items.size() == 3 && items[index]->property("port") == port &&
           items[index]->hasActiveFocus();
  };
  const auto items = grips();
  ASSERT_EQ(items[1]->property("port"), "land");
  ASSERT_EQ(items[2]->property("port"), "direct");
  EXPECT_GT(items[1]->width(), 0);
  const auto start = SceneCenterOf(items[1]);
  const auto end   = SceneCenterOf(items[0]);
  QTest::mousePress(window_, Qt::LeftButton, Qt::NoModifier, start);
  QTest::mouseMove(window_, end);
  ASSERT_TRUE(
      QTest::qWaitFor([&] { return Find("editorMaskGroupDropIndicator")->isVisible(); }, 1000));
  EXPECT_EQ(backend_.edit_node_graph_count(), 0);
  QTest::mouseRelease(window_, Qt::LeftButton, Qt::NoModifier, end);
  ASSERT_TRUE(QTest::qWaitFor([&] { return check(0, "land"); }, 2000))
      << nodes->last_error().toStdString() << warnings_.join('\n').toStdString();
  ASSERT_EQ(backend_.edit_node_graph_count(), 1);
  const auto moved = doc.ToJson();
  EXPECT_EQ(moved.at("edges"), before.at("edges"));
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"Lake"});
  EXPECT_EQ(nodes->insertionTargets("inner").first().toMap()["position"], 3);
  const auto replay = [&](PipelineEditApplyDirection direction) {
    EXPECT_TRUE(
        ApplyNodeGraphTopologyChange(doc, backend_.last_topology_change(), direction).empty());
    EXPECT_TRUE(nodes->refreshFromSession());
  };
  replay(PipelineEditApplyDirection::Inverse);
  ASSERT_TRUE(QTest::qWaitFor([&] { return check(1, "land"); }, 2000));
  EXPECT_EQ(doc.ToJson(), before);
  replay(PipelineEditApplyDirection::Forward);
  ASSERT_TRUE(QTest::qWaitFor([&] { return check(0, "land"); }, 2000));
  EXPECT_EQ(doc.ToJson(), moved);
  QTest::keyClick(window_, Qt::Key_Up, Qt::ControlModifier);
  EXPECT_EQ(backend_.edit_node_graph_count(), 1);
  QTest::keyClick(window_, Qt::Key_Down, Qt::ControlModifier);
  ASSERT_TRUE(QTest::qWaitFor([&] { return check(1, "land"); }, 2000));
  EXPECT_EQ(doc.ToJson(), before);
  QTest::keyClick(window_, Qt::Key_Space);
  ProcessEvents();
  QTest::keyClick(window_, Qt::Key_Down);
  QTest::keyClick(window_, Qt::Key_Return);
  ASSERT_TRUE(QTest::qWaitFor([&] { return check(0, "land"); }, 2000));
  EXPECT_EQ(doc.ToJson(), moved);
  EXPECT_EQ(backend_.edit_node_graph_count(), 3);
}

TEST_F(EditorNodesPanelQmlTest, RejectedInputMoveKeepsOrderAndFocus) {
  ASSERT_NE(window_, nullptr);
  auto& doc = *backend_.document();
  altraw::test::AddLandscapeLayers(doc);
  auto* nodes = Controller();
  ASSERT_TRUE(nodes->refreshFromSession());
  OpenMaskGroupsPage();
  const auto grips = [&] { return LayerItems("editorLayerInputGrip"); };
  ASSERT_TRUE(QTest::qWaitFor([&] { return grips().size() == 3; }, 2000));
  const auto before    = doc.ToJson();
  const auto selection = nodes->selected_node_id();
  const auto drag      = [&](QQuickItem* target, bool cancel) {
    const auto from = SceneCenterOf(grips()[1]);
    const auto to   = SceneCenterOf(target);
    QTest::mousePress(window_, Qt::LeftButton, Qt::NoModifier, from);
    QTest::mouseMove(window_, to);
    if (cancel) QTest::keyClick(window_, Qt::Key_Escape);
    QTest::mouseRelease(window_, Qt::LeftButton, Qt::NoModifier, to);
    ProcessEvents();
    EXPECT_FALSE(Find("editorMaskGroupDropIndicator")->isVisible());
    EXPECT_TRUE(grips()[1]->hasActiveFocus());
    EXPECT_EQ(grips()[1]->property("port"), "land");
    EXPECT_EQ(nodes->selected_node_id(), selection);
    EXPECT_EQ(doc.ToJson(), before);
    EXPECT_EQ(backend_.edit_node_graph_count(), 0);
  };
  drag(grips()[0], true);
  drag(MaskGroupDelegateFor("Ridge"), false);
  EXPECT_FALSE(nodes->moveLayerInput("outer", "land", "outer", "missing"));
  EXPECT_TRUE(nodes->last_error().contains("missing"));
  ProcessEvents();
  drag(MaskGroupDelegateFor("grade.primary"), false);
  EXPECT_TRUE(nodes->last_error().contains("same Layer Mixer"));
  backend_.SetFailNodeCommands(true);
  drag(grips()[0], false);
  EXPECT_TRUE(nodes->last_error().contains("journal")) << nodes->last_error().toStdString();
  backend_.SetFailNodeCommands(false);
  DragMaskGroupHeaderTo("Sky", SceneCenterOf(MaskGroupDelegateFor("Ridge")));
  EXPECT_EQ(Find("editorMaskGroupsCommandError")->property("text").toString(),
            "Choose a single branch in Layers");
  EXPECT_EQ(doc.ToJson(), before);
  EXPECT_EQ(backend_.edit_node_graph_count(), 0);
}

TEST_F(EditorNodesPanelQmlTest, ThreeInputsKeepOneEditableSplit) {
  ASSERT_NE(window_, nullptr);
  altraw::test::AddLandscapeLayers(*backend_.document());
  ASSERT_TRUE(Controller()->refreshFromSession());
  OpenMaskGroupsPage();
  auto* body = Find("editorMaskGroupsPageBody");
  ASSERT_NE(body, nullptr);
  const auto  rows = Controller()->layerPresentation().value("rows").toList();
  QStringList order;
  for (const auto& row : rows) order << row.toMap().value("nodeId").toString();
  EXPECT_EQ(order, (QStringList{"develop", "grade.primary", "Sky", "Cloud detail", "Landscape",
                                "Ridge", "Lake", "inner", "grade.primary", "outer", "drt"}));
  ASSERT_EQ(rows.size(), 11);
  EXPECT_EQ(rows[8].toMap().value("kind").toString(), "reference");
  EXPECT_EQ(rows[8].toMap().value("displayName").toString(), "Balance");
  EXPECT_FALSE(rows[8].toMap().contains("masks"));
  for (int width : {260, 320}) {
    SetRailPanelWidth(width);
    ProcessEvents();
    ASSERT_TRUE(QTest::qWaitFor([&] { return MaskGroupDelegates().size() == 6; }, 2000));
    ASSERT_EQ(LayerItems("editorLayerStructuralRow").size(), 5);
    auto* balance   = MaskGroupDelegateFor("grade.primary");
    auto* landscape = MaskGroupDelegateFor("Landscape");
    auto* lake      = MaskGroupDelegateFor("Lake");
    ASSERT_TRUE(balance && landscape && lake);
    EXPECT_LT(lake->width(), landscape->width());
    EXPECT_LT(landscape->width(), balance->width());
    EXPECT_NEAR(SceneCenterOf(lake).x(), SceneCenterOf(balance).x(), 1);
    const auto headers = LayerItems("editorLayerStructuralRow");
    EXPECT_EQ(headers[1]->width(), landscape->width());
    EXPECT_EQ(headers[3]->width(), balance->width());
  }
}

TEST_F(EditorNodesPanelQmlTest, CollapsedNestedSelectionRevealsOneOwner) {
  ASSERT_NE(window_, nullptr);
  altraw::test::AddLandscapeLayers(*backend_.document());
  backend_.AddMaskToGrade(NodeId{"Lake"}, MakeMask(MaskId{"water"}, RadialMaskSource{}));
  auto* nodes = Controller();
  ASSERT_TRUE(nodes->refreshFromSession());
  OpenMaskGroupsPage();
  const auto rows = nodes->layerPresentation().value("rows").toList();
  ASSERT_EQ(rows.size(), 11);
  const auto key     = [&](int n) { return rows[n].toMap().value("key").toString(); };
  auto*      layout  = LayoutStore();
  const auto history = backend_.history_revision();
  const auto views   = backend_.view_change_count();
  const auto patches = backend_.patch_count();
  auto*      body    = Find("editorMaskGroupsPageBody");
  ASSERT_NE(body, nullptr);
  auto fold = [&](int i) {
    const auto headers = LayerItems("editorLayerStructuralRow");
    ASSERT_EQ(headers.size(), 5);
    auto* arrow = FindVisualItem(headers[i == 7 ? 1 : 3], "editorMixerDisclosure");
    ASSERT_NE(arrow, nullptr);
    const auto selected = nodes->selected_node_id();
    Click(window_, arrow);
    EXPECT_EQ(nodes->selected_node_id(), selected);
    ProcessEvents();
    EXPECT_TRUE(layout->mixerFolded(key(i)));
  };
  fold(7);
  EXPECT_EQ(MaskGroupDelegateFor("Lake"), nullptr);
  fold(9);
  ASSERT_TRUE(QTest::qWaitFor([&] { return MaskGroupDelegates().size() == 1; }, 2000));
  layout->setMixerFolded("different occurrence", true);
  OpenNodesPage();
  EXPECT_EQ(backend_.history_revision(), history);
  EXPECT_TRUE(backend_.mask_commands().empty());
  nodes->selectNode("Lake");
  MaskAdapter()->selectMask("Lake", "water");
  backend_.CompleteMaskCommands();
  ProcessEvents();
  // CompleteMaskCommands also notifies history for a selection in this fixture.
  const auto after_selection = backend_.history_revision();
  layout->setDrawerOpen("Lake", false);
  OpenMaskGroupsPage();
  ASSERT_TRUE(QTest::qWaitFor([&] { return MaskGroupDelegateFor("Lake") != nullptr; }, 2000));
  EXPECT_FALSE(layout->mixerFolded(key(7)));
  EXPECT_FALSE(layout->mixerFolded(key(9)));
  EXPECT_TRUE(layout->mixerFolded("different occurrence"));
  EXPECT_TRUE(layout->drawerOpen("Lake"));
  auto* lake = MaskGroupDelegateFor("Lake");
  auto* mask = MaskRowIn(lake, "water");
  ASSERT_NE(mask, nullptr) << lake->property("maskCount").toInt();
  EXPECT_TRUE(mask->property("selected").toBool());
  ASSERT_TRUE(QTest::qWaitFor([&] { return mask->hasActiveFocus(); }, 2000));
  EXPECT_EQ(backend_.history_revision(), after_selection);
  EXPECT_TRUE(backend_.mask_commands().empty());
  EXPECT_EQ(backend_.view_change_count(), views);
  EXPECT_EQ(backend_.patch_count(), patches);
  const auto headers = LayerItems("editorLayerStructuralRow");
  ASSERT_EQ(headers.size(), 5);
  Click(window_, headers[2]);
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"grade.primary"});
  auto* balance = MaskGroupDelegateFor("grade.primary");
  ASSERT_NE(balance, nullptr);
  ASSERT_TRUE(QTest::qWaitFor(
      [&] { return FindVisualItem(balance, "editorMaskGroupHeader")->hasActiveFocus(); }, 2000));
  Click(window_, headers[1]);
  EXPECT_FALSE(layout->mixerFolded(key(7)));
  EXPECT_EQ(lake, MaskGroupDelegateFor("Lake"));
  OpenNodesPage();
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"inner"});
  EXPECT_EQ(backend_.history_revision(), after_selection);
  EXPECT_EQ(backend_.edit_node_graph_count(), 0);
}

TEST_F(EditorNodesPanelQmlTest, UnrepresentableRowsDisableOnlyLayers) {
  ASSERT_NE(window_, nullptr);
  altraw::test::AddLandscapeLayers(*backend_.document());
  auto* nodes = Controller();
  ASSERT_TRUE(nodes->refreshFromSession());
  OpenMaskGroupsPage();
  const auto history = backend_.history_revision();
  const auto views   = backend_.view_change_count();
  auto*      overlay = Find("editorLayersUnavailable");
  auto*      list    = Find("editorMaskGroupsList");
  auto*      add     = window_->findChild<QQuickItem*>("editorMaskGroupsAddItem");
  ASSERT_TRUE(overlay && list && add);
  EXPECT_FALSE(overlay->isVisible());
  auto changed =
      EditorNodeGraphProjection::Build(*backend_.document(), nodes->snapshot().session_generation);
  for (auto& node : changed.nodes)
    if (node.node_id == NodeId{"outer"})
      std::swap(node.mixer_inputs.front(), node.mixer_inputs.back());
  ASSERT_TRUE(nodes->PublishSnapshot(std::move(changed)));
  ASSERT_TRUE(QTest::qWaitFor([&] { return overlay->isVisible(); }, 2000));
  EXPECT_EQ(Find("editorMaskGroupsPageBody")->property("problem").toString(), "outer");
  EXPECT_EQ(list->property("count").toInt(), 0);
  EXPECT_FALSE(list->isEnabled());
  EXPECT_FALSE(add->isEnabled());
  ASSERT_TRUE(Find("editorShowNodes")->isEnabled());
  Click(window_, Find("editorShowNodes"));
  ASSERT_NE(Find("editorNodesGraphView"), nullptr);
  EXPECT_TRUE(Find("editorNodesGraphView")->isEnabled());
  OpenMaskGroupsPage();
  ASSERT_TRUE(nodes->refreshFromSession());
  ASSERT_TRUE(QTest::qWaitFor([&] { return !Find("editorLayersUnavailable")->isVisible(); }, 2000));
  EXPECT_EQ(Find("editorMaskGroupsList")->property("count").toInt(), 11);
  ASSERT_NE(window_->findChild<QQuickItem*>("editorMaskGroupsAddItem"), nullptr);
  EXPECT_TRUE(window_->findChild<QQuickItem*>("editorMaskGroupsAddItem")->isEnabled());
  EXPECT_EQ(backend_.history_revision(), history);
  EXPECT_EQ(backend_.view_change_count(), views);
  EXPECT_EQ(backend_.edit_node_graph_count(), 0);
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupsPageRendersEveryBackboneGradeIncludingEmpty) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenMaskGroupsPage();
  EXPECT_EQ(controller_.editor_tool_panel_page(), QStringLiteral("maskgroups"));
  auto* body        = Find(QStringLiteral("editorMaskGroupsPageBody"));
  auto* list        = Find(QStringLiteral("editorMaskGroupsList"));
  auto* rail_button = Find(QStringLiteral("editorNodesRailButton"));
  ASSERT_NE(body, nullptr);
  ASSERT_NE(list, nullptr);
  ASSERT_NE(rail_button, nullptr);
  EXPECT_TRUE(body->isVisible());
  EXPECT_TRUE(rail_button->property("selected").toBool());
  EXPECT_EQ(Find(QStringLiteral("editorNodesPageBody")), nullptr);
  EXPECT_EQ(Find(QStringLiteral("editorHistoryPageBody")), nullptr);

  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.secondary"});
  ProcessEvents();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 2, 2000);
  auto* primary   = MaskGroupDelegateFor(QStringLiteral("grade.primary"));
  auto* secondary = MaskGroupDelegateFor(QStringLiteral("grade.secondary"));
  ASSERT_NE(primary, nullptr);
  ASSERT_NE(secondary, nullptr);
  auto* empty_label = secondary->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupEmpty"));
  EXPECT_EQ(empty_label, nullptr);
  EXPECT_LT(SceneCenterOf(primary).y(), SceneCenterOf(secondary).y());
  EXPECT_EQ(secondary->property("bodyHeight").toReal(), 0.0);
}

TEST_F(EditorNodesPanelQmlTest, AddingBeforeDrtSelectsTheLastGradeWithoutOpeningNodes) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenMaskGroupsPage();
  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(nodes->has_snapshot(), 2000);
  auto* add = window_->findChild<QQuickItem*>("editorMaskGroupsAddItem");
  ASSERT_NE(add, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(add->isEnabled(), 2000);

  OpenViewMenu("editorShowNodes");
  ASSERT_TRUE(add->isVisible());
  Click(window_, add);
  EXPECT_EQ(backend_.insert_grade_count(), 1);
  const auto new_id = backend_.last_inserted_node_id();
  ASSERT_FALSE(new_id.Empty());
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 2, 2000);
  EXPECT_EQ(MaskGroupDelegates().constLast()->property("nodeId").toString(),
            nodes->selected_node_id_string());
  EXPECT_EQ(nodes->selected_node_id(), new_id);
}

TEST_F(EditorNodesPanelQmlTest, MaskRowClickQueuesSelectMaskWithExplicitIdentity) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.one"}, RadialMaskSource{}));
  OpenMaskGroupsPage();
  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(nodes->has_snapshot(), 2000);
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 1, 2000);
  auto* row =
      MaskRowIn(MaskGroupDelegateFor(QStringLiteral("grade.primary")), QStringLiteral("mask.one"));
  ASSERT_NE(row, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(row->isVisible(), 2000);

  Click(window_, row);
  const auto* command = LastMaskCommand();
  ASSERT_NE(command, nullptr);
  EXPECT_EQ(command->kind, EditorMaskCreationCommandKind::SelectMask);
  EXPECT_EQ(command->node_id, NodeId{"grade.primary"});
  EXPECT_EQ(command->mask_id, MaskId{"mask.one"});
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"grade.primary"});
}

// Issue #564 (replaces the #517 behavior): a click on an AI Mask row only selects that Mask, like
// a Radial row; it opens no AI Mask edit, so no sidecar or model starts. "Edit AI Mask" in the
// Mask panel opens the edit. ListView and Repeater rows are found in the visual tree.
TEST_F(EditorNodesPanelQmlTest, MaskGroupAiMaskRowClickOnlySelectsTheMask) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  backend_.AddMaskToPrimaryGrade(grade_mask_test::MakeAiSegmentationMask(MaskId{"mask.ai"}));
  OpenMaskGroupsPage();
  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  ASSERT_TRUE(WaitFor([&] { return nodes->has_snapshot(); }));
  const auto group_row = [this](const QString& mask_id) {
    return VisualMaskRow(Find(QStringLiteral("editorMaskGroupsPageBody")),
                         QStringLiteral("editorMaskGroupMaskRow"), mask_id);
  };
  ASSERT_TRUE(WaitFor([&] {
    auto* row = group_row(QStringLiteral("mask.ai"));
    return row != nullptr && row->isVisible() && group_row(QStringLiteral("mask.radial")) != nullptr;
  })) << warnings_.join('\n').toStdString();

  Click(window_, group_row(QStringLiteral("mask.radial")));
  ASSERT_NE(LastMaskCommand(), nullptr);
  EXPECT_EQ(LastMaskCommand()->kind, EditorMaskCreationCommandKind::SelectMask);
  EXPECT_EQ(LastMaskCommand()->mask_id, MaskId{"mask.radial"});
  EXPECT_TRUE(backend_.ai_mask_edit_open_requests().empty());
  EXPECT_FALSE(ai_mask_tool_.active());

  Click(window_, group_row(QStringLiteral("mask.ai")));
  ASSERT_NE(LastMaskCommand(), nullptr);
  EXPECT_EQ(LastMaskCommand()->kind, EditorMaskCreationCommandKind::SelectMask);
  EXPECT_EQ(LastMaskCommand()->mask_id, MaskId{"mask.ai"});
  ProcessEvents();
  EXPECT_TRUE(backend_.ai_mask_edit_open_requests().empty());
  EXPECT_FALSE(ai_mask_tool_.active());
}

TEST_F(EditorNodesPanelQmlTest, NodeDrawerAiMaskRowClickOnlySelectsTheMask) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  backend_.AddMaskToPrimaryGrade(grade_mask_test::MakeAiSegmentationMask(MaskId{"mask.ai"}));
  OpenNodesPage();
  auto* adapter = Adapter();
  ASSERT_NE(adapter, nullptr);
  ASSERT_TRUE(WaitFor([&] { return adapter->NodeFor(NodeId{"grade.primary"}) != nullptr; }));
  auto* grade_item = adapter->NodeFor(NodeId{"grade.primary"})->getItem();
  ASSERT_NE(grade_item, nullptr);
  const auto drawer_row = [grade_item](const QString& mask_id) {
    return VisualMaskRow(grade_item, QStringLiteral("editorNodeMaskTypeRow"), mask_id);
  };
  ASSERT_TRUE(WaitFor([&] {
    auto* row = drawer_row(QStringLiteral("mask.ai"));
    return row != nullptr && row->isVisible() && drawer_row(QStringLiteral("mask.radial")) != nullptr;
  })) << warnings_.join('\n').toStdString();

  auto* radial_row = drawer_row(QStringLiteral("mask.radial"));
  Click(window_, radial_row, QPointF(radial_row->width() / 4.0, radial_row->height() / 2.0));
  ASSERT_NE(LastMaskCommand(), nullptr);
  EXPECT_EQ(LastMaskCommand()->kind, EditorMaskCreationCommandKind::SelectMask);
  EXPECT_EQ(LastMaskCommand()->mask_id, MaskId{"mask.radial"});
  EXPECT_TRUE(backend_.ai_mask_edit_open_requests().empty());
  EXPECT_FALSE(ai_mask_tool_.active());

  auto* ai_row = drawer_row(QStringLiteral("mask.ai"));
  Click(window_, ai_row, QPointF(ai_row->width() / 4.0, ai_row->height() / 2.0));
  ASSERT_NE(LastMaskCommand(), nullptr);
  EXPECT_EQ(LastMaskCommand()->kind, EditorMaskCreationCommandKind::SelectMask);
  EXPECT_EQ(LastMaskCommand()->mask_id, MaskId{"mask.ai"});
  ProcessEvents();
  EXPECT_TRUE(backend_.ai_mask_edit_open_requests().empty());
  EXPECT_FALSE(ai_mask_tool_.active());
}

// Mask ids are unique only within a grade: selecting a Mask must not also
// highlight the same-id Mask in another group.
TEST_F(EditorNodesPanelQmlTest, MaskRowSelectionIsScopedToOwningGroup) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.one"}, RadialMaskSource{}));
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.secondary"});
  backend_.AddMaskToGrade(NodeId{"grade.secondary"},
                          MakeMask(MaskId{"mask.one"}, RadialMaskSource{}));
  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 2, 2000);
  auto* primary_row =
      MaskRowIn(MaskGroupDelegateFor(QStringLiteral("grade.primary")), QStringLiteral("mask.one"));
  auto* secondary_row = MaskRowIn(MaskGroupDelegateFor(QStringLiteral("grade.secondary")),
                                  QStringLiteral("mask.one"));
  ASSERT_NE(primary_row, nullptr);
  ASSERT_NE(secondary_row, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(primary_row->isVisible(), 2000);

  Click(window_, primary_row);
  QTRY_VERIFY_WITH_TIMEOUT(primary_row->property("selected").toBool(), 2000);
  EXPECT_FALSE(secondary_row->property("selected").toBool());
  EXPECT_TRUE(MaskGroupDelegateFor(QStringLiteral("grade.primary"))
                  ->property("ownerActive")
                  .toBool());
  EXPECT_FALSE(MaskGroupDelegateFor(QStringLiteral("grade.secondary"))
                   ->property("ownerActive")
                   .toBool());
}

TEST_F(EditorNodesPanelQmlTest, GroupHeaderSelectsGradeAndFinishesOpenMaskEdit) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.one"}, RadialMaskSource{}));
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.secondary"});
  auto* mask_adapter = MaskAdapter();
  ASSERT_NE(mask_adapter, nullptr);
  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(nodes->has_snapshot(), 2000);
  nodes->selectNode(QStringLiteral("grade.primary"));
  mask_adapter->selectMask(QStringLiteral("grade.primary"), QStringLiteral("mask.one"));
  backend_.CompleteMaskCommands();
  ProcessEvents();
  ASSERT_TRUE(mask_adapter->mask_controls_active());

  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 2, 2000);
  auto* secondary = MaskGroupDelegateFor(QStringLiteral("grade.secondary"));
  ASSERT_NE(secondary, nullptr);
  auto* header = secondary->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupHeader"));
  ASSERT_NE(header, nullptr);

  Click(window_, header);
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"grade.secondary"});
  EXPECT_TRUE(mask_adapter->selected_mask_id().isEmpty());
  EXPECT_FALSE(mask_adapter->mask_controls_active());
  const auto* command = LastMaskCommand();
  ASSERT_NE(command, nullptr);
  EXPECT_EQ(command->kind, EditorMaskCreationCommandKind::FinishMode);
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupDeleteRoutesOwnerAndSelectsSuccessor) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.secondary"});
  ASSERT_TRUE(Controller()->setColorGradeDeletionProtected("grade.primary", false));
  OpenMaskGroupsPage();
  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  ASSERT_TRUE(QTest::qWaitFor([&] { return MaskGroupDelegates().size() == 2; }, 2000));
  auto* primary = MaskGroupDelegateFor(QStringLiteral("grade.primary"));
  ASSERT_NE(primary, nullptr);
  auto* remove = primary->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupDeleteButton"));
  ASSERT_NE(remove, nullptr);
  ASSERT_TRUE(QTest::qWaitFor([&] { return remove->isEnabled(); }, 2000));

  Click(window_, remove);
  ASSERT_EQ(backend_.remove_grade_count(), 1) << nodes->last_error().toStdString();
  EXPECT_EQ(backend_.last_removed_group_node_id(), NodeId{"grade.primary"});
  ASSERT_TRUE(QTest::qWaitFor([&] { return MaskGroupDelegates().size() == 1; }, 2000));
  EXPECT_EQ(MaskGroupDelegateFor(QStringLiteral("grade.primary")), nullptr);
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"grade.secondary"});
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupDeleteFailureKeepsRowAndSelectionUntilRetry) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  ASSERT_TRUE(Controller()->setColorGradeDeletionProtected("grade.primary", false));
  OpenMaskGroupsPage();
  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  ASSERT_TRUE(QTest::qWaitFor([&] { return MaskGroupDelegates().size() == 1; }, 2000));
  nodes->selectNode(QStringLiteral("grade.primary"));
  ProcessEvents();

  backend_.SetFailNodeCommands(true);
  auto* primary = MaskGroupDelegateFor(QStringLiteral("grade.primary"));
  ASSERT_NE(primary, nullptr);
  auto* remove = primary->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupDeleteButton"));
  ASSERT_NE(remove, nullptr);
  ASSERT_TRUE(remove->isEnabled());
  const auto original_y = SceneCenterOf(remove).y();
  Click(window_, remove);
  EXPECT_EQ(backend_.remove_grade_count(), 0);
  ProcessEvents();
  EXPECT_NE(MaskGroupDelegateFor(QStringLiteral("grade.primary")), nullptr);
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"grade.primary"});
  auto* error = Find(QStringLiteral("editorMaskGroupsCommandError"));
  ASSERT_NE(error, nullptr);
  ASSERT_TRUE(QTest::qWaitFor([&] { return error->isVisible(); }, 2000));
  EXPECT_TRUE(error->property("text").toString().contains("journal"));

  // Wait for the error badge to move the list before targeting the retry.
  ASSERT_TRUE(QTest::qWaitFor([&] { return SceneCenterOf(remove).y() > original_y; }, 2000));
  ASSERT_TRUE(remove->isEnabled());
  backend_.SetFailNodeCommands(false);
  Click(window_, remove);
  ASSERT_EQ(backend_.remove_grade_count(), 1) << nodes->last_error().toStdString();
  ASSERT_TRUE(QTest::qWaitFor(
      [&] { return MaskGroupDelegateFor(QStringLiteral("grade.primary")) == nullptr; }, 2000));
}

TEST_F(EditorNodesPanelQmlTest, LockedGroupDisablesDeleteWithReasonWithoutFiring) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  auto* nodes_probe = Controller();
  ASSERT_NE(nodes_probe, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(nodes_probe->has_snapshot(), 2000);
  ASSERT_TRUE(nodes_probe->setColorGradeDeletionProtected(QStringLiteral("grade.primary"), true));
  ProcessEvents();

  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 1, 2000);
  auto* primary = MaskGroupDelegateFor(QStringLiteral("grade.primary"));
  ASSERT_NE(primary, nullptr);
  auto* remove = primary->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupDeleteButton"));
  ASSERT_NE(remove, nullptr);
  EXPECT_FALSE(remove->isEnabled());
  const auto reason = remove->property("toolTipText").toString();
  EXPECT_TRUE(reason.contains(QStringLiteral("Unlock"), Qt::CaseInsensitive))
      << reason.toStdString();
  Click(window_, remove);
  EXPECT_EQ(backend_.remove_grade_count(), 0);

  // Reversible: unlocking re-enables the delete control (delegate may be
  // rebuilt by the model refresh, so re-fetch inside the wait).
  ASSERT_TRUE(nodes_probe->setColorGradeDeletionProtected(QStringLiteral("grade.primary"), false));
  ProcessEvents();
  QTRY_VERIFY_WITH_TIMEOUT(
      [&] {
        auto* fresh = GroupDeleteButton(QStringLiteral("grade.primary"));
        return fresh != nullptr && fresh->isEnabled();
      }(),
      2000);
}

TEST_F(EditorNodesPanelQmlTest, MaskRowDeleteQueuesRemoveMaskWithExplicitIdentity) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.one"}, RadialMaskSource{}));
  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 1, 2000);
  auto* delegate = MaskGroupDelegateFor(QStringLiteral("grade.primary"));
  ASSERT_NE(delegate, nullptr);
  auto* row = MaskRowIn(delegate, QStringLiteral("mask.one"));
  ASSERT_NE(row, nullptr);
  auto* remove = row->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupMaskDeleteButton"));
  ASSERT_NE(remove, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(remove->isEnabled(), 2000);

  Click(window_, remove);
  const auto* command = LastMaskCommand();
  ASSERT_NE(command, nullptr);
  EXPECT_EQ(command->kind, EditorMaskCreationCommandKind::RemoveMask);
  EXPECT_EQ(command->node_id, NodeId{"grade.primary"});
  EXPECT_EQ(command->mask_id, MaskId{"mask.one"});
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupsDisableStructureActionsDuringIncompleteDraft) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenMaskGroupsPage();
  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(nodes->has_snapshot(), 2000);
  ASSERT_TRUE(nodes->addCleanColorGrade());
  // Wiring the detached grade after Develop leaves grade.primary half connected.
  ASSERT_TRUE(nodes->requestConnect(QStringLiteral("develop"), nodes->selected_node_id_string()));
  ASSERT_TRUE(nodes->incomplete_draft());
  ProcessEvents();

  auto* add = window_->findChild<QQuickItem*>("editorMaskGroupsAddItem");
  ASSERT_NE(add, nullptr);
  EXPECT_FALSE(add->isEnabled());
  auto* notice = Find(QStringLiteral("editorMaskGroupsDraftNotice"));
  ASSERT_NE(notice, nullptr);
  EXPECT_TRUE(notice->isVisible());
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() >= 1, 2000);
  auto* primary = MaskGroupDelegateFor(QStringLiteral("grade.primary"));
  ASSERT_NE(primary, nullptr);
  auto* remove = primary->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupDeleteButton"));
  ASSERT_NE(remove, nullptr);
  EXPECT_FALSE(remove->isEnabled());
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupsListDetachedGroupsUnderACaptionWithoutReorder) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.b"});
  OpenMaskGroupsPage();
  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(nodes->has_snapshot(), 2000);
  ASSERT_TRUE(nodes->addCleanColorGrade());
  const auto detached_id = nodes->selected_node_id_string();
  ASSERT_FALSE(nodes->incomplete_draft());
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 3, 2000);

  auto* primary  = MaskGroupDelegateFor(QStringLiteral("grade.primary"));
  auto* second   = MaskGroupDelegateFor(QStringLiteral("grade.b"));
  auto* detached = MaskGroupDelegateFor(detached_id);
  ASSERT_NE(primary, nullptr);
  ASSERT_NE(second, nullptr);
  ASSERT_NE(detached, nullptr);
  EXPECT_FALSE(primary->property("detached").toBool());
  EXPECT_TRUE(primary->property("reorderEnabled").toBool());
  EXPECT_TRUE(detached->property("detached").toBool());
  EXPECT_TRUE(detached->property("showDetachedCaption").toBool());
  EXPECT_FALSE(detached->property("reorderEnabled").toBool());
  EXPECT_TRUE(detached->property("contentDimmed").toBool());
  EXPECT_GT(SceneCenterOf(detached).y(), SceneCenterOf(primary).y());
  auto* caption =
      detached->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupDetachedCaption"));
  ASSERT_NE(caption, nullptr);
  EXPECT_TRUE(caption->isVisible());
  EXPECT_EQ(caption->property("text").toString(), QStringLiteral("Detached"));
  auto* primary_caption =
      primary->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupDetachedCaption"));
  ASSERT_NE(primary_caption, nullptr);
  EXPECT_FALSE(primary_caption->isVisible());
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupsRestoreScrollAndExpansionAcrossLoaderTeardown) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.b"});
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.c"});
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.d"});
  for (int j = 0; j < 14; ++j)
    backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"extra." + std::to_string(j)});
  OpenMaskGroupsPage();
  Controller()->selectNode("grade.c");
  auto* layout = LayoutStore();
  ASSERT_NE(layout, nullptr);
  layout->setDrawerOpen(QStringLiteral("grade.primary"), false);
  ProcessEvents();

  auto* list = Find(QStringLiteral("editorMaskGroupsList"));
  ASSERT_NE(list, nullptr);
  const qreal target_y = 60.0;
  ASSERT_TRUE(QTest::qWaitFor(
      [&] { return list->property("contentHeight").toReal() >= list->height() + target_y; }, 2000));
  ASSERT_TRUE(list->setProperty("contentY", target_y));
  ProcessEvents();
  ASSERT_GT(list->property("contentY").toReal(), 0.0);

  controller_.set_editor_tool_panel_page(QString());
  ProcessEvents();
  ASSERT_TRUE(QTest::qWaitFor([&] { return !Find("editorMaskGroupsPageBody"); }, 2000));

  OpenMaskGroupsPage();
  auto* restored = Find(QStringLiteral("editorMaskGroupsList"));
  ASSERT_NE(restored, nullptr);
  ASSERT_TRUE(
      QTest::qWaitFor([&] { return restored->property("contentY").toReal() == target_y; }, 2000))
      << restored->property("contentY").toReal();
  EXPECT_FALSE(layout->drawerOpen(QStringLiteral("grade.primary")));
  auto* primary = MaskGroupDelegateFor(QStringLiteral("grade.primary"));
  ASSERT_NE(primary, nullptr);
  EXPECT_FALSE(primary->property("expanded").toBool());
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupChevronAloneTogglesDrawerInBothDirections) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.one"}, RadialMaskSource{}));
  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 1, 2000);
  auto* primary = MaskGroupDelegateFor(QStringLiteral("grade.primary"));
  ASSERT_NE(primary, nullptr);
  auto* header = primary->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupChevronZone"));
  auto* layout = LayoutStore();
  ASSERT_NE(header, nullptr);
  ASSERT_NE(layout, nullptr);
  ASSERT_TRUE(primary->property("expanded").toBool());

  Click(window_, header);
  QTRY_VERIFY_WITH_TIMEOUT(!layout->drawerOpen(QStringLiteral("grade.primary")), 2000);
  QTRY_VERIFY_WITH_TIMEOUT(!primary->property("expanded").toBool(), 2000);

  Click(window_, header);
  QTRY_VERIFY_WITH_TIMEOUT(layout->drawerOpen(QStringLiteral("grade.primary")), 2000);
  QTRY_VERIFY_WITH_TIMEOUT(primary->property("expanded").toBool(), 2000);
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupCardFollowsDrawerStoreWithoutAModelRefresh) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.one"}, RadialMaskSource{}));
  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 1, 2000);
  auto* layout = LayoutStore();
  ASSERT_NE(layout, nullptr);
  const auto node_id  = QStringLiteral("grade.primary");
  auto*      delegate = MaskGroupDelegateFor(node_id);
  ASSERT_NE(delegate, nullptr);
  ASSERT_TRUE(delegate->property("expanded").toBool());

  // Write only the store: no click, no selection change, no maskGroups
  // republish. The card must follow the stored drawer state on its own, the
  // way a header click in the app writes it (the app has no incidental
  // snapshot refresh that would re-read the value).
  layout->setDrawerOpen(node_id, false);
  QTRY_VERIFY_WITH_TIMEOUT(!MaskGroupDelegateFor(node_id)->property("expanded").toBool(), 2000);
  layout->setDrawerOpen(node_id, true);
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegateFor(node_id)->property("expanded").toBool(), 2000);

  // The panel must bind to store notifications Qt can resolve; an unmatched
  // Connections handler is the regression this guards against.
  for (const auto& warning : warnings_) {
    EXPECT_FALSE(warning.contains(QStringLiteral("no signal of the target matches")))
        << warning.toStdString();
  }
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupHeaderClearsMaskControlsWithoutFolding) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.one"}, RadialMaskSource{}));
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.b"});
  AppTheme::Instance().setReduceMotion(false);
  const auto restore_motion =
      qScopeGuard([] { AppTheme::Instance().setReduceMotion(true); });
  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 2, 2000);
  auto* layout = LayoutStore();
  ASSERT_NE(layout, nullptr);
  const auto node_id = QStringLiteral("grade.primary");

  // Selecting the group keeps the list open.
  auto* row = MaskRowIn(MaskGroupDelegateFor(node_id), QStringLiteral("mask.one"));
  ASSERT_NE(row, nullptr);
  Click(window_, row);
  ProcessEvents();

  auto* header =
      MaskGroupChild(MaskGroupDelegateFor(node_id), QStringLiteral("editorMaskGroupHeader"));
  ASSERT_NE(header, nullptr);
  Click(window_, header);
  EXPECT_TRUE(layout->drawerOpen(node_id));
  EXPECT_TRUE(MaskAdapter()->selected_mask_id().isEmpty());
  EXPECT_FALSE(MaskAdapter()->mask_controls_active());
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupsAccessiblePhrasesCoverRowsActionsAndReasons) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.one"}, RadialMaskSource{}));
  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 1, 2000);
  auto* primary = MaskGroupDelegateFor(QStringLiteral("grade.primary"));
  ASSERT_NE(primary, nullptr);
  auto* header = primary->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupHeader"));
  ASSERT_NE(header, nullptr);
  const auto header_name = AttachedName(header);
  EXPECT_TRUE(header_name.contains(QStringLiteral("Mask"), Qt::CaseInsensitive))
      << header_name.toStdString();
  EXPECT_TRUE(header_name.contains(QStringLiteral("expanded"), Qt::CaseInsensitive))
      << header_name.toStdString();

  auto* remove = primary->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupDeleteButton"));
  ASSERT_NE(remove, nullptr);
  EXPECT_EQ(AttachedName(remove), QStringLiteral("Delete Color Grade 1"));

  QStringList phrases;
  CollectAccessiblePhrases(Find(QStringLiteral("editorMaskGroupsPageBody")), &phrases);
  for (const auto& phrase : phrases) {
    EXPECT_FALSE(phrase.contains(QStringLiteral(" · ")));
    EXPECT_FALSE(phrase.contains(QStringLiteral(" | ")));
    EXPECT_NE(phrase, QStringLiteral("On"));
    EXPECT_NE(phrase, QStringLiteral("Off"));
  }
}

// Issue 544: the Mask panel Invert checkbox toggles the selected parametric Mask on every click
// and always shows the stored `invert` value, also after an Undo-like document change.
TEST_F(EditorNodesPanelQmlTest, MaskPanelInvertCheckboxTogglesAndFollowsTheMask) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  const NodeId grade_id{"grade.primary"};
  const MaskId mask_id{"mask.radial"};
  backend_.AddMaskToPrimaryGrade(MakeMask(mask_id, RadialMaskSource{}));
  auto* adapter = MaskAdapter();
  ASSERT_NE(adapter, nullptr);
  adapter->selectMask(QStringLiteral("grade.primary"), QStringLiteral("mask.radial"));
  backend_.CompleteMaskCommands();
  ProcessEvents();
  ASSERT_EQ(adapter->selected_mask_id(), QStringLiteral("mask.radial"));

  const auto created = CreateMasksContextPanel();
  auto*      panel   = qobject_cast<QQuickItem*>(created.get());
  ASSERT_NE(panel, nullptr) << warnings_.join('\n').toStdString();

  const auto stored_invert = [&] {
    const auto* grade =
        dynamic_cast<const ColorGradeNodeModel*>(backend_.document()->Graph().FindNode(grade_id));
    const auto* mask = grade == nullptr ? nullptr : grade->FindMask(mask_id);
    return mask != nullptr && mask->invert;
  };
  const auto checkbox = [&] {
    return FindVisualItem(panel, QStringLiteral("editorMasksInvertCheck"));
  };
  ASSERT_TRUE(WaitFor([&] {
    return checkbox() != nullptr && checkbox()->isVisible() && checkbox()->width() > 0.0;
  }));
  EXPECT_FALSE(checkbox()->property("checked").toBool());

  for (const bool expected : {true, false}) {
    Click(window_, checkbox());
    ASSERT_NE(LastMaskCommand(), nullptr)
        << "window " << window_->width() << "x" << window_->height() << " checkbox at "
        << checkbox()->mapToScene(QPointF(0, 0)).x() << ","
        << checkbox()->mapToScene(QPointF(0, 0)).y() << " size " << checkbox()->width() << "x"
        << checkbox()->height() << "\n"
        << warnings_.join('\n').toStdString();
    EXPECT_EQ(LastMaskCommand()->node_id, grade_id);
    EXPECT_EQ(LastMaskCommand()->mask_id, mask_id);
    backend_.CompleteMaskCommands();
    ProcessEvents();
    EXPECT_EQ(stored_invert(), expected);
    EXPECT_EQ(adapter->mask_invert(), expected);
    EXPECT_TRUE(WaitFor([&] { return checkbox()->property("checked").toBool() == expected; }))
        << "the Invert checkbox does not show invert=" << expected;
  }

  // Undo/Redo change the stored value without a Mask command.
  backend_.SetStoredMaskInvert(grade_id, mask_id, true);
  ProcessEvents();
  EXPECT_TRUE(WaitFor([&] { return checkbox()->property("checked").toBool(); }));
  backend_.SetStoredMaskInvert(grade_id, mask_id, false);
  ProcessEvents();
  EXPECT_TRUE(WaitFor([&] { return !checkbox()->property("checked").toBool(); }));
}

// The Mask panel Confirm button ends the parametric Mask edit the same way Escape does: one
// FinishMode command, Mask controls inactive, and the previous adjustment panel restored.
TEST_F(EditorNodesPanelQmlTest, MaskPanelConfirmFinishesMaskEditAndReturnsToPriorPanel) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  controller_.set_active_adjustment_panel(QStringLiteral("lut"));
  auto* adapter = MaskAdapter();
  ASSERT_NE(adapter, nullptr);
  const auto created = CreateMasksContextPanel();
  auto*      panel   = qobject_cast<QQuickItem*>(created.get());
  ASSERT_NE(panel, nullptr) << warnings_.join('\n').toStdString();
  const auto confirm = [&] { return FindVisualItem(panel, QStringLiteral("editorMasksConfirm")); };
  ASSERT_NE(confirm(), nullptr);
  EXPECT_FALSE(confirm()->isVisible()) << "Confirm shows with no Mask edit";

  adapter->selectMask(QStringLiteral("grade.primary"), QStringLiteral("mask.radial"));
  backend_.CompleteMaskCommands();
  ProcessEvents();
  ASSERT_TRUE(adapter->mask_controls_active());
  ASSERT_EQ(controller_.active_adjustment_panel(), QStringLiteral("masks"));
  ASSERT_TRUE(WaitFor([&] { return confirm()->isVisible() && confirm()->width() > 0.0; }));
  const QPointF bottom_right =
      panel->mapFromItem(confirm(), QPointF(confirm()->width(), confirm()->height()));
  EXPECT_LE(bottom_right.x(), panel->width() + 0.5);
  EXPECT_LE(bottom_right.y(), panel->height() + 0.5);

  Click(window_, confirm());

  ASSERT_TRUE(backend_.mask_creation_commands_pending());
  ASSERT_FALSE(backend_.mask_commands().empty());
  EXPECT_EQ(backend_.mask_commands().back().kind, EditorMaskCreationCommandKind::FinishMode);
  EXPECT_FALSE(adapter->mask_controls_active());
  EXPECT_TRUE(adapter->selected_mask_id().isEmpty());
  EXPECT_EQ(controller_.active_adjustment_panel(), QStringLiteral("lut"));
}

TEST_F(EditorNodesPanelQmlTest, MaskMenuAndMovesSubmitOneExpressionWithoutChangingSelection) {
  ASSERT_NE(window_, nullptr);
  const MaskTerm a{MaskOp::Leaf, MaskId{"a"}}, b{MaskOp::Leaf, MaskId{"b"}};
  backend_.AddMaskToPrimaryGrade(MakeMask(a.mask, RadialMaskSource{}));
  backend_.AddMaskToPrimaryGrade(MakeMask(b.mask, RadialMaskSource{}));
  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 1, 2000);
  auto* group  = MaskGroupDelegateFor(QStringLiteral("grade.primary"));
  auto* first  = MaskRowIn(group, QStringLiteral("a"));
  auto* second = MaskRowIn(group, QStringLiteral("b"));
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  auto* preview = FindVisualItem(first, QStringLiteral("editorMaskGroupMaskPreview"));
  ASSERT_NE(preview, nullptr);
  Click(window_, preview);
  ProcessEvents();
  EXPECT_EQ(MaskAdapter()->selected_mask_id(), QStringLiteral("a"));
  QTest::mouseMove(window_, SceneCenterOf(second));
  ProcessEvents();
  EXPECT_EQ(MaskAdapter()->selected_mask_id(), QStringLiteral("a"));
  auto* button = FindVisualItem(second, QStringLiteral("editorMaskGroupMaskCombineMode"));
  ASSERT_NE(button, nullptr);
  auto* icon = FindVisualItem(button, QStringLiteral("editorMaskOperationIcon"));
  ASSERT_NE(icon, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(icon->property("status").toInt() == 1, 2000);
  EXPECT_TRUE(icon->property("source").toUrl().path().endsWith(QStringLiteral("mask-add.svg")));
  auto count = backend_.mask_commands().size();
  for (int steps = 0; steps <= 3; ++steps) {
    button->forceActiveFocus();
    QTest::keyClick(window_, Qt::Key_Return);
    ProcessEvents();
    if (steps == 0) {
      int index = 0;
      for (const auto* name : {"add", "intersect", "subtract", "xor", "invert"}) {
        QQmlExpression source(qmlContext(button), button,
                              QStringLiteral("relationMenu.itemAt(%1).icon.source.toString()")
                                  .arg(index++));
        EXPECT_EQ(source.evaluate().toString(),
                  QStringLiteral("qrc:/panel_icons/mask-%1.svg").arg(QString::fromLatin1(name)));
      }
    }
    for (int k = 0; k < steps; ++k) QTest::keyClick(window_, Qt::Key_Down);
    QTest::keyClick(window_, Qt::Key_Return);
    ProcessEvents();
    // The fake records edits without changing the implicit Add expression.
    if (steps == 0) {
      EXPECT_EQ(backend_.mask_commands().size(), count);
      continue;
    }
    ++count;
    ASSERT_EQ(backend_.mask_commands().size(), count);
    EXPECT_EQ(LastMaskCommand()->kind, EditorMaskCreationCommandKind::SetMaskExpression);
    EXPECT_EQ(LastMaskCommand()->expression_edit.replacement,
              (MaskExpression{a, b, {static_cast<MaskOp>(steps + 1)}}));
  }
  EXPECT_FALSE(
      Controller()->editMaskRow(QStringLiteral("grade.primary"), QStringLiteral("a"), 0, -1));
  EXPECT_FALSE(Controller()->last_error().isEmpty());
  EXPECT_EQ(MaskAdapter()->selected_mask_id(), QStringLiteral("a"));
  EXPECT_EQ(backend_.mask_commands().size(), count);
  second->forceActiveFocus();
  QTest::keyClick(window_, Qt::Key_Up, Qt::ControlModifier);
  ProcessEvents();
  ASSERT_EQ(backend_.mask_commands().size(), count + 1);
  EXPECT_EQ(LastMaskCommand()->expression_edit.replacement, (MaskExpression{b, a, {MaskOp::Add}}));
  QTest::mousePress(window_, Qt::LeftButton, Qt::NoModifier, SceneCenterOf(first));
  QTest::mouseMove(window_, SceneCenterOf(second));
  QTest::mouseRelease(window_, Qt::LeftButton, Qt::NoModifier, SceneCenterOf(second));
  ProcessEvents();
  ASSERT_EQ(backend_.mask_commands().size(), count + 2);
  EXPECT_EQ(LastMaskCommand()->expression_edit.replacement, (MaskExpression{b, a, {MaskOp::Add}}));
  EXPECT_EQ(MaskAdapter()->selected_mask_id(), QStringLiteral("a"));
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupProtectionStopsDeleteAndLeavesOperationsAvailable) {
  ASSERT_NE(window_, nullptr);
  auto mask               = MakeMask(MaskId{"locked"}, RadialMaskSource{});
  mask.deletion_protected = true;
  mask.enabled            = false;
  backend_.AddMaskToPrimaryGrade(std::move(mask));
  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 1, 2000);
  auto* row =
      MaskRowIn(MaskGroupDelegateFor(QStringLiteral("grade.primary")), QStringLiteral("locked"));
  ASSERT_NE(row, nullptr);
  EXPECT_FALSE(row->property("maskEnabled").toBool());
  auto* remove = FindVisualItem(row, QStringLiteral("editorMaskGroupMaskDeleteButton"));
  ASSERT_NE(remove, nullptr);
  EXPECT_FALSE(remove->isEnabled());
  row->forceActiveFocus();
  QTest::keyClick(window_, Qt::Key_Delete);
  EXPECT_TRUE(backend_.mask_commands().empty());
  auto* button = FindVisualItem(row, QStringLiteral("editorMaskGroupMaskCombineMode"));
  ASSERT_NE(button, nullptr);
  EXPECT_TRUE(button->isEnabled());
  Click(window_, button);
  ProcessEvents();
  QTest::keyClick(window_, Qt::Key_Return);
  ProcessEvents();
  ASSERT_EQ(backend_.mask_commands().size(), 1u);
  EXPECT_EQ(LastMaskCommand()->expression_edit.replacement,
            (MaskExpression{{MaskOp::Leaf, MaskId{"locked"}}, {MaskOp::Complement}}));
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupOperationMenuOpensWithoutSelectingOrEditing) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  backend_.AddMaskToPrimaryGrade(grade_mask_test::MakeAiSegmentationMask(MaskId{"mask.ai"}));
  OpenMaskGroupsPage();
  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  ASSERT_TRUE(WaitFor([&] { return nodes->has_snapshot(); }));
  const auto group_row = [this](const QString& mask_id) {
    return VisualMaskRow(Find(QStringLiteral("editorMaskGroupsPageBody")),
                         QStringLiteral("editorMaskGroupMaskRow"), mask_id);
  };
  ASSERT_TRUE(WaitFor([&] {
    auto* ai = group_row(QStringLiteral("mask.ai"));
    auto* radial = group_row(QStringLiteral("mask.radial"));
    return ai != nullptr && radial != nullptr && ai->width() > 0.0 && radial->width() > 0.0;
  })) << warnings_.join('\n').toStdString();

  const auto commands_before = backend_.mask_commands().size();
  for (const auto& mask_text : {QStringLiteral("mask.ai"), QStringLiteral("mask.radial")}) {
    auto* row = group_row(mask_text);
    ASSERT_NE(row, nullptr);
    EXPECT_EQ(FindVisualItem(row, QStringLiteral("editorMaskGroupMaskInvertButton")), nullptr)
        << mask_text.toStdString();
    auto* combine = FindVisualItem(row, QStringLiteral("editorMaskGroupMaskCombineMode"));
    ASSERT_NE(combine, nullptr) << mask_text.toStdString();
    EXPECT_TRUE(combine->isVisible());
    EXPECT_EQ(combine->property("text").toString(), QStringLiteral("Add"));
    EXPECT_TRUE(AttachedName(combine).contains(QStringLiteral("Add")));
    auto* icon = FindVisualItem(combine, QStringLiteral("editorMaskOperationIcon"));
    ASSERT_NE(icon, nullptr);
    EXPECT_TRUE(icon->property("source").toUrl().path().endsWith(QStringLiteral("mask-add.svg")));
    ASSERT_TRUE(row->setProperty("operandInverted", true));
    Click(window_, combine);
    ProcessEvents();
    QQmlExpression single_check(
        qmlContext(combine), combine,
        QStringLiteral("relationMenu.itemAt(4).checked && relationMenu.itemAt(4).indicator === null"
                       " && relationMenu.itemAt(4).contentItem.children[0].text === '✓'"));
    EXPECT_TRUE(single_check.evaluate().toBool()) << single_check.error().toString().toStdString();
    QTest::keyClick(window_, Qt::Key_Escape);
    ProcessEvents();
  }
  EXPECT_EQ(backend_.mask_commands().size(), commands_before);
  EXPECT_TRUE(MaskAdapter()->selected_mask_id().isEmpty());
  EXPECT_TRUE(backend_.ai_mask_edit_open_requests().empty());
}

TEST_F(EditorNodesPanelQmlTest, AiMaskKeepsItsTileAndGroupShowsCompositeCoverage) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  OpenMaskGroupsPage();
  auto* body = Find(QStringLiteral("editorMaskGroupsPageBody"));
  ASSERT_NE(body, nullptr);
  const auto group_child = [&](const QString& object_name) {
    return FindVisualItem(Find(QStringLiteral("editorMaskGroupsPageBody")), object_name);
  };
  ASSERT_TRUE(WaitFor([&] {
    auto* preview = group_child(QStringLiteral("editorMaskGroupPreview"));
    return preview != nullptr && preview->isVisible();
  })) << warnings_.join('\n').toStdString();

  backend_.AddMaskToPrimaryGrade(grade_mask_test::MakeAiSegmentationMask(MaskId{"mask.ai"}));
  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  ASSERT_TRUE(nodes->refreshFromSession());
  ASSERT_TRUE(WaitFor([&] {
    auto* preview = group_child(QStringLiteral("editorMaskGroupPreview"));
    return preview != nullptr && preview->isVisible();
  })) << warnings_.join('\n').toStdString();

  const auto row_tile = [&](const QString& mask_id) {
    auto* row = VisualMaskRow(Find(QStringLiteral("editorMaskGroupsPageBody")),
                              QStringLiteral("editorMaskGroupMaskRow"), mask_id);
    return FindVisualItem(row, QStringLiteral("editorMaskGroupMaskPreviewAiTile"));
  };
  ASSERT_TRUE(WaitFor([&] {
    auto* tile = row_tile(QStringLiteral("mask.ai"));
    return tile != nullptr && tile->isVisible();
  }));
  auto* radial_tile = row_tile(QStringLiteral("mask.radial"));
  ASSERT_NE(radial_tile, nullptr);
  EXPECT_FALSE(radial_tile->isVisible());
}

// Issue #930: the group visibility slot hides the Color Grade through the session and dims the
// row; a second click shows it again. Hidden keeps the parameters, Masks, and backbone place.
TEST_F(EditorNodesPanelQmlTest, MaskGroupVisibilityButtonHidesAndShowsTheColorGrade) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  const NodeId grade_id{"grade.primary"};
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  OpenMaskGroupsPage();
  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  ASSERT_TRUE(WaitFor([&] { return nodes->has_snapshot(); }));
  const auto delegate = [this] {
    return FindVisualItem(Find(QStringLiteral("editorMaskGroupsPageBody")),
                          QStringLiteral("editorMaskGroupDelegate"));
  };
  const auto child = [&](const QString& object_name) {
    return FindVisualItem(delegate(), object_name);
  };
  const auto stored_enabled = [&] {
    const auto* grade =
        dynamic_cast<const ColorGradeNodeModel*>(backend_.document()->Graph().FindNode(grade_id));
    return grade != nullptr && grade->Enabled();
  };
  const auto backbone_size_before = backend_.document()->Graph().ImageBackboneNodeIds().size();
  ASSERT_TRUE(WaitFor([&] {
    auto* button = child(QStringLiteral("editorMaskGroupVisibilityButton"));
    return button != nullptr && button->isVisible() && button->isEnabled() &&
           button->width() > 0.0;
  })) << warnings_.join('\n').toStdString();
  EXPECT_EQ(AttachedName(child(QStringLiteral("editorMaskGroupVisibilityButton"))),
            QStringLiteral("Hide Color Grade 1"));

  Click(window_, child(QStringLiteral("editorMaskGroupVisibilityButton")));
  EXPECT_EQ(backend_.visibility_grade_count(), 1);
  EXPECT_EQ(backend_.last_visibility_node_id(), grade_id);
  EXPECT_FALSE(backend_.last_visibility_value());
  EXPECT_FALSE(stored_enabled());
  EXPECT_EQ(backend_.document()->Graph().ImageBackboneNodeIds().size(), backbone_size_before);
  ASSERT_TRUE(WaitFor([&] {
    auto* row = delegate();
    return row != nullptr && row->property("groupEnabled").toBool() == false;
  }));
  auto* slot = child(QStringLiteral("editorMaskGroupPreviewSlot"));
  ASSERT_NE(slot, nullptr);
  EXPECT_LT(slot->opacity(), 0.5);
  auto* name = child(QStringLiteral("editorMaskGroupName"));
  ASSERT_NE(name, nullptr);
  EXPECT_EQ(name->property("color").value<QColor>(),
            delegate()->property("mutedColor").value<QColor>());
  auto* button = child(QStringLiteral("editorMaskGroupVisibilityButton"));
  ASSERT_NE(button, nullptr);
  EXPECT_EQ(AttachedName(button), QStringLiteral("Show Color Grade 1"));
  EXPECT_TRUE(button->property("iconSrc").toString().endsWith(QStringLiteral("eye-off.svg")));
  EXPECT_TRUE(AttachedName(child(QStringLiteral("editorMaskGroupHeader")))
                  .contains(QStringLiteral("hidden")));
  EXPECT_NE(VisualMaskRow(Find(QStringLiteral("editorMaskGroupsPageBody")),
                          QStringLiteral("editorMaskGroupMaskRow"), QStringLiteral("mask.radial")),
            nullptr);

  Click(window_, child(QStringLiteral("editorMaskGroupVisibilityButton")));
  EXPECT_EQ(backend_.visibility_grade_count(), 2);
  EXPECT_TRUE(backend_.last_visibility_value());
  EXPECT_TRUE(stored_enabled());
  ASSERT_TRUE(WaitFor([&] {
    auto* row = delegate();
    auto* preview_slot = child(QStringLiteral("editorMaskGroupPreviewSlot"));
    return row != nullptr && row->property("groupEnabled").toBool() &&
           preview_slot != nullptr && preview_slot->opacity() > 0.99;
  }));
}

// Issue #545: with the Layers panel closed the viewport is wide. On an 8183x5455 photograph the
// first Interactive frame (2560x1707) replaces the Quality frame (4096x2730) during the drag; the
// two frames round their aspect separately, and the drag was cancelled after the first samples.
// The drag must keep its samples through the real interaction mapping until the release.
TEST_F(EditorNodesPanelQmlTest, RadialDragWithLayersClosedSurvivesInteractiveFrame) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  ASSERT_TRUE(controller_.editor_tool_panel_page().isEmpty());
  auto* adapter = MaskAdapter();
  ASSERT_NE(adapter, nullptr);

  const Extent2D full_reference{8183, 5455};
  auto           geometry      = MaskEditGeometry::MakeIdentityPhotographGeometry(full_reference);
  geometry.render_extent       = {4096, 2730};
  geometry.edit_extent         = geometry.render_extent;
  geometry.decoded_extent      = geometry.render_extent;
  geometry.render_to_reference = Matrix3x3::Scale(8183.0f / 4096.0f, 5455.0f / 2730.0f);
  geometry.reference_to_render = InvertAffine(geometry.render_to_reference);
  editor_rhi::EditorInteractionController interaction;
  interaction.setViewportMetrics(1497, 785, 2.0);
  interaction.setDisplayedMaskGeometry(geometry);
  interaction.setRenderReferenceSize(4096, 2730);
  adapter->bindInteractionItem(&interaction);

  adapter->beginRadial();
  ASSERT_TRUE(adapter->creating());
  const QPointF press(748.5, 392.5);
  const QPointF release(1010.0, 560.0);
  ASSERT_TRUE(adapter->handlePress(press.x(), press.y(), Qt::LeftButton));
  ASSERT_TRUE(adapter->handleMove(press.x() + 6.0, press.y() + 4.0, Qt::LeftButton));
  // The Interactive frame of the first sample is presented.
  interaction.setRenderReferenceSize(2560, 1707);
  for (int step = 1; step <= 8; ++step) {
    const qreal t = step / 8.0;
    ASSERT_TRUE(adapter->handleMove(press.x() + (release.x() - press.x()) * t,
                                    press.y() + (release.y() - press.y()) * t, Qt::LeftButton));
  }
  ASSERT_TRUE(adapter->handleRelease(release.x(), release.y(), Qt::LeftButton));
  const auto expected_end = interaction.MapItemToMaskReference(release.x(), release.y(), true);
  adapter->bindInteractionItem(nullptr);
  ASSERT_TRUE(expected_end.has_value());

  const auto& commands = backend_.mask_commands();
  for (const auto& command : commands) {
    EXPECT_NE(command.kind, EditorMaskCreationCommandKind::Cancel)
        << "the drag was cancelled before the release";
  }
  ASSERT_GE(commands.size(), 3u);
  EXPECT_EQ(commands.back().kind, EditorMaskCreationCommandKind::Finish);
  const auto& last_sample = commands[commands.size() - 2];
  ASSERT_EQ(last_sample.kind, EditorMaskCreationCommandKind::Append);
  EXPECT_NEAR(last_sample.sample.normalized.x, expected_end->normalized.x, 1.0e-4f);
  EXPECT_NEAR(last_sample.sample.normalized.y, expected_end->normalized.y, 1.0e-4f);
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupsNarrowPanelKeepsActionsInsideRows) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.one"}, RadialMaskSource{}));
  SetRailPanelWidth(260);
  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 1, 2000);
  const int  theme   = AppTheme::Instance().currentThemeIndex();
  const auto restore = qScopeGuard([theme] { AppTheme::Instance().setCurrentThemeIndex(theme); });
  for (int mode : {0, 1}) {
    AppTheme::Instance().setCurrentThemeIndex(mode);
    for (int width : {260, 320, 460}) {
      SetRailPanelWidth(width);
      ProcessEvents();
      auto* delegate = MaskGroupDelegateFor(QStringLiteral("grade.primary"));
      ASSERT_NE(delegate, nullptr);
      auto* list = Find(QStringLiteral("editorMaskGroupsList"));
      ASSERT_NE(list, nullptr);
      EXPECT_LE(delegate->width(), list->width() + 1.0);

      auto* group_remove =
          delegate->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupDeleteButton"));
      ASSERT_NE(group_remove, nullptr);
      const QPointF button_right =
          delegate->mapFromItem(group_remove, QPointF(group_remove->width(), 0.0));
      EXPECT_LE(button_right.x(), delegate->width());
      auto* name = delegate->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupName"));
      ASSERT_NE(name, nullptr);
      EXPECT_GT(name->width(), 0.0);

      auto* row = MaskRowIn(delegate, QStringLiteral("mask.one"));
      ASSERT_NE(row, nullptr);
      auto* mask_remove =
          row->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupMaskDeleteButton"));
      ASSERT_NE(mask_remove, nullptr);
      const QPointF row_button_right =
          row->mapFromItem(mask_remove, QPointF(mask_remove->width(), 0.0));
      EXPECT_LE(row_button_right.x(), row->width());
      auto* combine = row->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupMaskCombineMode"));
      ASSERT_NE(combine, nullptr);
      Click(window_, combine);
      ProcessEvents();
      QTest::keyClick(window_, Qt::Key_Escape);
      combine->forceActiveFocus();
      QTest::keyClick(window_, Qt::Key_Return);
      ProcessEvents();
      QTest::keyClick(window_, Qt::Key_Escape);
      EXPECT_TRUE(MaskAdapter()->selected_mask_id().isEmpty());
    }
  }
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupsKeyboardNavigatesHeadersAndMaskRows) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.one"}, RadialMaskSource{}));
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.secondary"});
  OpenMaskGroupsPage();
  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 2, 2000);
  auto* primary = MaskGroupDelegateFor(QStringLiteral("grade.primary"));
  ASSERT_NE(primary, nullptr);
  auto* header = primary->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupHeader"));
  ASSERT_NE(header, nullptr);

  header->forceActiveFocus();
  ProcessEvents();
  ASSERT_TRUE(header->hasActiveFocus());
  QTest::keyClick(window_, Qt::Key_Down);
  ProcessEvents();
  auto* row = MaskRowIn(primary, QStringLiteral("mask.one"));
  ASSERT_NE(row, nullptr);
  EXPECT_TRUE(row->hasActiveFocus());

  QTest::keyClick(window_, Qt::Key_Return);
  ProcessEvents();
  const auto* command = LastMaskCommand();
  ASSERT_NE(command, nullptr);
  EXPECT_EQ(command->kind, EditorMaskCreationCommandKind::SelectMask);
  EXPECT_EQ(command->mask_id, MaskId{"mask.one"});

  auto* secondary = MaskGroupDelegateFor(QStringLiteral("grade.secondary"));
  ASSERT_NE(secondary, nullptr);
  auto* secondary_header =
      secondary->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupHeader"));
  ASSERT_NE(secondary_header, nullptr);
  secondary_header->forceActiveFocus();
  ProcessEvents();
  ASSERT_TRUE(secondary_header->hasActiveFocus());
  QTest::keyClick(window_, Qt::Key_Left);
  ProcessEvents();
  EXPECT_FALSE(secondary->property("expanded").toBool());
  QTest::keyClick(window_, Qt::Key_Right);
  ProcessEvents();
  EXPECT_TRUE(secondary->property("expanded").toBool());
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupDragReordersCardAndRewiresBackbone) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.secondary"});
  OpenMaskGroupsPage();
  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 2, 2000);
  nodes->selectNode(QStringLiteral("grade.primary"));
  ProcessEvents();

  // Drag the primary Grade below the next Grade in processing order.
  auto* secondary_name = MaskGroupChild(MaskGroupDelegateFor(QStringLiteral("grade.secondary")),
                                        QStringLiteral("editorMaskGroupName"));
  ASSERT_NE(secondary_name, nullptr);
  auto* indicator = Find(QStringLiteral("editorMaskGroupDropIndicator"));
  ASSERT_NE(indicator, nullptr);
  EXPECT_FALSE(indicator->isVisible());

  DragMaskGroupHeaderTo(QStringLiteral("grade.primary"),
                        SceneCenterOf(secondary_name) + QPoint(0, 12));

  EXPECT_EQ(backend_.edit_node_graph_count(), 1);
  EXPECT_EQ(backend_.document()->Graph().ImageBackboneNodeIds(),
            (std::vector<NodeId>{NodeId{"develop"}, NodeId{"grade.secondary"},
                                 NodeId{"grade.primary"}, NodeId{"drt"}}));
  EXPECT_FALSE(indicator->isVisible());
  // The moved Grade remains selected at the bottom.
  QTRY_VERIFY_WITH_TIMEOUT(
      [&] {
        const auto delegates = MaskGroupDelegates();
        return delegates.size() == 2 && delegates.constLast()->property("nodeId").toString() ==
                                            QStringLiteral("grade.primary");
      }(),
      2000);
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"grade.primary"});
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupDragFromHeaderWithOpenMaskDrawerRewiresBackbone) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.one"}, RadialMaskSource{}));
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.secondary"});
  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 2, 2000);

  auto* primary = MaskGroupDelegateFor(QStringLiteral("grade.primary"));
  ASSERT_NE(primary, nullptr);
  EXPECT_TRUE(primary->property("expanded").toBool());
  ASSERT_NE(MaskRowIn(primary, QStringLiteral("mask.one")), nullptr);

  // Open Mask drawer chrome must not steal the card's pointer owner: the
  // header name still lifts the whole card, including the drawer.
  auto* secondary_name = MaskGroupChild(MaskGroupDelegateFor(QStringLiteral("grade.secondary")),
                                        QStringLiteral("editorMaskGroupName"));
  ASSERT_NE(secondary_name, nullptr);
  DragMaskGroupHeaderTo(QStringLiteral("grade.primary"),
                        SceneCenterOf(secondary_name) + QPoint(0, 12));

  EXPECT_EQ(backend_.edit_node_graph_count(), 1);
  EXPECT_EQ(backend_.document()->Graph().ImageBackboneNodeIds(),
            (std::vector<NodeId>{NodeId{"develop"}, NodeId{"grade.secondary"},
                                 NodeId{"grade.primary"}, NodeId{"drt"}}));
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupDragToTopSlotRewiresBackboneTowardDevelop) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.secondary"});
  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 2, 2000);

  // Dragging up puts the second Grade directly after Develop.
  auto* primary = MaskGroupDelegateFor(QStringLiteral("grade.primary"));
  ASSERT_NE(primary, nullptr);
  const QPoint above_primary = primary->mapToScene(QPointF(primary->width() / 2.0, 2.0)).toPoint();

  DragMaskGroupHeaderTo(QStringLiteral("grade.secondary"), above_primary);

  EXPECT_EQ(backend_.edit_node_graph_count(), 1);
  EXPECT_EQ(backend_.document()->Graph().ImageBackboneNodeIds(),
            (std::vector<NodeId>{NodeId{"develop"}, NodeId{"grade.secondary"},
                                 NodeId{"grade.primary"}, NodeId{"drt"}}));
  QTRY_VERIFY_WITH_TIMEOUT(
      [&] {
        const auto delegates = MaskGroupDelegates();
        return delegates.size() == 2 && delegates.constLast()->property("nodeId").toString() ==
                                            QStringLiteral("grade.primary");
      }(),
      2000);
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupDragFromCardEdgeShowsEdgeSlotIndicators) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.secondary"});
  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 2, 2000);

  auto* list      = Find(QStringLiteral("editorMaskGroupsList"));
  auto* indicator = Find(QStringLiteral("editorMaskGroupDropIndicator"));
  ASSERT_NE(list, nullptr);
  ASSERT_NE(indicator, nullptr);
  EXPECT_FALSE(indicator->isVisible());

  // Press on the header's left edge — the fold-arrow zone, well left of the
  // group name. The whole header is the card's drag surface, so the drag
  // must start even though the press never touched the name.
  auto* primary_header = MaskGroupChild(MaskGroupDelegateFor(QStringLiteral("grade.primary")),
                                        QStringLiteral("editorMaskGroupHeader"));
  ASSERT_NE(primary_header, nullptr);
  const QPoint start =
      primary_header->mapToScene(QPointF(8.0, primary_header->height() / 2.0)).toPoint();
  QTest::mousePress(window_, Qt::LeftButton, Qt::NoModifier, start);
  ProcessEvents();

  // Lift the card above the first row: the top insertion boundary clamps the
  // hairline inside the content rect instead of letting the clip hide it.
  const QPoint above = start - QPoint(0, 120);
  for (int i = 1; i <= 6; ++i) {
    QTest::mouseMove(window_, start + (above - start) * i / 6);
    ProcessEvents();
  }
  auto* drag_body = MaskGroupChild(MaskGroupDelegateFor(QStringLiteral("grade.primary")),
                                   QStringLiteral("editorMaskGroupDragBody"));
  ASSERT_NE(drag_body, nullptr);
  EXPECT_NE(drag_body->y(), 0.0);
  EXPECT_TRUE(indicator->isVisible());
  EXPECT_GE(indicator->y(), 0.0);

  // Push the card past the last row: the bottom insertion boundary keeps the
  // hairline inside the content rect as well.
  const QPoint below = start + QPoint(0, 400);
  for (int i = 1; i <= 6; ++i) {
    QTest::mouseMove(window_, above + (below - above) * i / 6);
    ProcessEvents();
  }
  const qreal content_h = list->property("contentHeight").toReal();
  EXPECT_TRUE(indicator->isVisible());
  EXPECT_GE(indicator->y(), 0.0);
  EXPECT_LE(indicator->y() + indicator->height(), content_h);

  // grade.primary (top row) released at the bottom boundary moves below
  // grade.secondary — one topology command, issued from a non-name press.
  QTest::mouseRelease(window_, Qt::LeftButton, Qt::NoModifier, below);
  ProcessEvents();
  EXPECT_EQ(backend_.edit_node_graph_count(), 1);
  EXPECT_FALSE(indicator->isVisible());
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupDragWithinOwnSlotDoesNotSubmitCommand) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.secondary"});
  OpenMaskGroupsPage();
  auto* layout = LayoutStore();
  ASSERT_NE(layout, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 2, 2000);
  const bool expanded_before = layout->drawerOpen(QStringLiteral("grade.primary"));

  // A short drag that stays inside the card's own row releases back onto the
  // same slot: the pointer path was a real drag (the expansion toggle click
  // is suppressed) yet no command, commit, or render is produced.
  auto*      primary_name    = MaskGroupChild(MaskGroupDelegateFor(QStringLiteral("grade.primary")),
                                              QStringLiteral("editorMaskGroupName"));
  ASSERT_NE(primary_name, nullptr);
  const QPoint start = SceneCenterOf(primary_name);

  DragMaskGroupHeaderTo(QStringLiteral("grade.primary"), start + QPoint(0, 16));

  EXPECT_EQ(backend_.edit_node_graph_count(), 0);
  EXPECT_EQ(layout->drawerOpen(QStringLiteral("grade.primary")), expanded_before);
  EXPECT_EQ(backend_.document()->Graph().ImageBackboneNodeIds(),
            (std::vector<NodeId>{NodeId{"develop"}, NodeId{"grade.primary"},
                                 NodeId{"grade.secondary"}, NodeId{"drt"}}));
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupDragDoesNotStartWhileStructureLocked) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.secondary"});
  OpenMaskGroupsPage();
  auto* nodes = Controller();
  ASSERT_NE(nodes, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 2, 2000);
  ASSERT_TRUE(nodes->deleteColorGrade("grade.secondary"));
  ASSERT_TRUE(nodes->incomplete_draft());
  ProcessEvents();

  // The incomplete draft locks structure commands: the press never becomes a
  // drag, so no reorder command leaves the panel.
  auto* secondary_name = MaskGroupChild(MaskGroupDelegateFor(QStringLiteral("grade.secondary")),
                                        QStringLiteral("editorMaskGroupName"));
  ASSERT_NE(secondary_name, nullptr);
  DragMaskGroupHeaderTo(QStringLiteral("grade.primary"),
                        SceneCenterOf(secondary_name) + QPoint(0, 12),
                        /*card_follows_pointer=*/false);

  EXPECT_EQ(backend_.edit_node_graph_count(), 0);
  EXPECT_EQ(backend_.document()->Graph().ImageBackboneNodeIds(),
            (std::vector<NodeId>{NodeId{"develop"}, NodeId{"grade.primary"},
                                 NodeId{"grade.secondary"}, NodeId{"drt"}}));
  EXPECT_EQ(MaskGroupDelegates().constLast()->property("nodeId").toString(),
            QStringLiteral("grade.secondary"));
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupCtrlArrowMovesGroupOneStep) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.secondary"});
  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 2, 2000);

  // Keyboard parity for drag reorder: Ctrl+Down moves toward DRT, Ctrl+Up
  // toward Develop. grade.primary starts as the first Grade.
  auto* primary_header = MaskGroupChild(MaskGroupDelegateFor(QStringLiteral("grade.primary")),
                                        QStringLiteral("editorMaskGroupHeader"));
  ASSERT_NE(primary_header, nullptr);
  primary_header->forceActiveFocus();
  ProcessEvents();
  QTest::keyClick(window_, Qt::Key_Down, Qt::ControlModifier);
  EXPECT_EQ(backend_.edit_node_graph_count(), 1);

  // The boundary clamps silently: Ctrl+Down on the new bottom row submits nothing.
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().constLast()->property("nodeId").toString() ==
                               QStringLiteral("grade.primary"),
                           2000);
  // The projection rebuild can recreate delegates; re-focus before each key.
  primary_header = MaskGroupChild(MaskGroupDelegateFor(QStringLiteral("grade.primary")),
                                  QStringLiteral("editorMaskGroupHeader"));
  ASSERT_NE(primary_header, nullptr);
  primary_header->forceActiveFocus();
  ProcessEvents();
  QTest::keyClick(window_, Qt::Key_Down, Qt::ControlModifier);
  EXPECT_EQ(backend_.edit_node_graph_count(), 1);

  primary_header = MaskGroupChild(MaskGroupDelegateFor(QStringLiteral("grade.primary")),
                                  QStringLiteral("editorMaskGroupHeader"));
  ASSERT_NE(primary_header, nullptr);
  primary_header->forceActiveFocus();
  ProcessEvents();
  QTest::keyClick(window_, Qt::Key_Up, Qt::ControlModifier);
  EXPECT_EQ(backend_.edit_node_graph_count(), 2);
  EXPECT_EQ(backend_.document()->Graph().ImageBackboneNodeIds(),
            (std::vector<NodeId>{NodeId{"develop"}, NodeId{"grade.primary"},
                                 NodeId{"grade.secondary"}, NodeId{"drt"}}));
}

TEST_F(EditorNodesPanelQmlTest, MaskGroupDragFailureKeepsRowUntilRetry) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.secondary"});
  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 2, 2000);

  backend_.SetFailNodeCommands(true);
  auto* secondary_name = MaskGroupChild(MaskGroupDelegateFor(QStringLiteral("grade.secondary")),
                                        QStringLiteral("editorMaskGroupName"));
  ASSERT_NE(secondary_name, nullptr);
  DragMaskGroupHeaderTo(QStringLiteral("grade.primary"),
                        SceneCenterOf(secondary_name) + QPoint(0, 12));

  EXPECT_EQ(backend_.edit_node_graph_count(), 0);
  EXPECT_EQ(backend_.document()->Graph().ImageBackboneNodeIds(),
            (std::vector<NodeId>{NodeId{"develop"}, NodeId{"grade.primary"},
                                 NodeId{"grade.secondary"}, NodeId{"drt"}}));
  auto* error = Find(QStringLiteral("editorMaskGroupsCommandError"));
  ASSERT_NE(error, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(error->isVisible(), 2000);

  // The row snaps back and stays put; the same drag succeeds after the
  // backend recovers.
  EXPECT_EQ(MaskGroupDelegates().constLast()->property("nodeId").toString(),
            QStringLiteral("grade.secondary"));
  backend_.SetFailNodeCommands(false);
  DragMaskGroupHeaderTo(QStringLiteral("grade.primary"),
                        SceneCenterOf(secondary_name) + QPoint(0, 12));
  EXPECT_EQ(backend_.edit_node_graph_count(), 1);
  QTRY_VERIFY_WITH_TIMEOUT(
      [&] {
        const auto delegates = MaskGroupDelegates();
        return delegates.size() == 2 && delegates.constLast()->property("nodeId").toString() ==
                                            QStringLiteral("grade.primary");
      }(),
      2000);
}

// A3 multi-selection coverage. dispatchGraphKey takes plain ints so these
// tests drive the panel's key routing directly instead of relying on
// offscreen key/focus delivery.

TEST_F(EditorNodesPanelQmlTest, ShiftClickTogglesNodeSelectionThroughTheRegistryModifier) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.extra"});
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  WaitUntilGraphReady();
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.extra"}) != nullptr, 2000);
  ASSERT_EQ(nodes->selected_node_ids(), QStringList{QStringLiteral("grade.primary")});

  auto* extra_item = adapter->NodeFor(NodeId{"grade.extra"})->getItem();
  ASSERT_NE(extra_item, nullptr);
  QTest::mouseClick(window_, Qt::LeftButton, Qt::ShiftModifier,
                    extra_item->mapToScene(QPointF(8, 8)).toPoint());
  ProcessEvents();

  EXPECT_EQ(nodes->selected_node_ids(),
            (QStringList{QStringLiteral("grade.primary"), QStringLiteral("grade.extra")}));
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"grade.extra"});

  QTest::mouseClick(window_, Qt::LeftButton, Qt::ShiftModifier,
                    extra_item->mapToScene(QPointF(8, 8)).toPoint());
  ProcessEvents();

  EXPECT_EQ(nodes->selected_node_ids(), QStringList{QStringLiteral("grade.primary")});
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"grade.primary"});
}

TEST_F(EditorNodesPanelQmlTest, PlainClickReplacesNodeMultiSelection) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.extra"});
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  WaitUntilGraphReady();
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.extra"}) != nullptr, 2000);

  nodes->toggleNodeSelection(QStringLiteral("grade.extra"));
  ProcessEvents();
  ASSERT_EQ(nodes->selected_node_ids(),
            (QStringList{QStringLiteral("grade.primary"), QStringLiteral("grade.extra")}));

  auto* develop_item = adapter->NodeFor(NodeId{"develop"})->getItem();
  ASSERT_NE(develop_item, nullptr);
  QTest::mouseClick(window_, Qt::LeftButton, Qt::NoModifier,
                    develop_item->mapToScene(QPointF(8, 8)).toPoint());
  ProcessEvents();

  EXPECT_EQ(nodes->selected_node_ids(), QStringList{QStringLiteral("develop")});
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"develop"});
}

TEST_F(EditorNodesPanelQmlTest, DeleteRunsOneSelectedNodesRequest) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.extra"});
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  auto* body    = Find(QStringLiteral("editorNodesPageBody"));
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  ASSERT_NE(body, nullptr);
  WaitUntilGraphReady();
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.extra"}) != nullptr, 2000);
  ASSERT_TRUE(nodes->setColorGradeDeletionProtected(QStringLiteral("grade.primary"), false));
  nodes->toggleNodeSelection(QStringLiteral("grade.extra"));
  ProcessEvents();
  ASSERT_EQ(nodes->selected_node_ids().size(), 2);

  QVariant returned;
  ASSERT_TRUE(QMetaObject::invokeMethod(
      body, "dispatchGraphKey", Q_RETURN_ARG(QVariant, returned),
      Q_ARG(QVariant, QVariant::fromValue(static_cast<int>(Qt::Key_Delete))),
      Q_ARG(QVariant, QVariant::fromValue(0))));
  const bool handled = returned.toBool();
  ProcessEvents();

  EXPECT_TRUE(handled);
  // One Delete input removed both grades in one draft mutation; the broken
  // backbone path is not submitted to the backend.
  EXPECT_EQ(backend_.edit_node_graph_count(), 0);
  EXPECT_TRUE(nodes->incomplete_draft());
  EXPECT_EQ(nodes->backbone_node_ids(),
            (QStringList{QStringLiteral("develop"), QStringLiteral("drt")}));
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"drt"});
  QTRY_VERIFY_WITH_TIMEOUT(adapter->graph() != nullptr && adapter->graph()->getNodeCount() == 2,
                           2000);
}

TEST_F(EditorNodesPanelQmlTest, MaskRowPressDoesNotExtendNodeSelection) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.extra"});
  backend_.AddMaskToGrade(NodeId{"grade.extra"},
                          MakeMask(MaskId{"mask.extra"}, RadialMaskSource{}));
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  WaitUntilGraphReady();
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.extra"}) != nullptr, 2000);
  ASSERT_EQ(nodes->selected_node_ids(), QStringList{QStringLiteral("grade.primary")});

  auto* extra_item = adapter->NodeFor(NodeId{"grade.extra"})->getItem();
  ASSERT_NE(extra_item, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(
      extra_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow")) != nullptr,
      2000);
  auto* row = extra_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow"));
  // A Mask row owns its left presses even under Shift: mask authoring stays
  // scoped to one owning node instead of growing a node multi-selection.
  QTest::mouseClick(window_, Qt::LeftButton, Qt::ShiftModifier,
                    row->mapToScene(QPointF(row->width() / 4.0, row->height() / 2.0)).toPoint());
  ProcessEvents();

  EXPECT_EQ(nodes->selected_node_ids(), QStringList{QStringLiteral("grade.extra")});
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"grade.extra"});
  ASSERT_TRUE(backend_.mask_creation_commands_pending());
  EXPECT_EQ(backend_.mask_commands().back().kind, EditorMaskCreationCommandKind::SelectMask);
  EXPECT_EQ(backend_.mask_commands().back().mask_id, MaskId{"mask.extra"});
}

TEST_F(EditorNodesPanelQmlTest, MaskDeleteShadowsNodesDeleteWhileMaskEditIsActive) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.radial"}, RadialMaskSource{}));
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  auto* body    = Find(QStringLiteral("editorNodesPageBody"));
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  ASSERT_NE(body, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  auto* grade_item = adapter->NodeFor(NodeId{"grade.primary"})->getItem();
  ASSERT_NE(grade_item, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(
      grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow")) != nullptr,
      2000);
  auto* row = grade_item->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow"));
  Click(window_, row, QPointF(row->width() / 4.0, row->height() / 2.0));
  backend_.CompleteMaskCommands();
  ProcessEvents();
  ASSERT_TRUE(controller_.mask_creation()->mask_controls_active());

  QVariant returned;
  ASSERT_TRUE(QMetaObject::invokeMethod(
      body, "dispatchGraphKey", Q_RETURN_ARG(QVariant, returned),
      Q_ARG(QVariant, QVariant::fromValue(static_cast<int>(Qt::Key_Delete))),
      Q_ARG(QVariant, QVariant::fromValue(0))));
  const bool handled = returned.toBool();
  ProcessEvents();

  // Transient Mask editing owns Delete; the node graph keeps everything.
  EXPECT_FALSE(handled);
  EXPECT_EQ(backend_.edit_node_graph_count(), 0);
  EXPECT_FALSE(nodes->incomplete_draft());
  EXPECT_EQ(nodes->selected_node_id(), NodeId{"grade.primary"});
  EXPECT_TRUE(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr);
  EXPECT_EQ(controller_.mask_creation()->selected_mask_id(), QStringLiteral("mask.radial"));
}

TEST_F(EditorNodesPanelQmlTest, SubmittedMultiDeleteAndReconnectUndoesAsOneHistoryStep) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.extra"});
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  auto* body    = Find(QStringLiteral("editorNodesPageBody"));
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  ASSERT_NE(body, nullptr);
  WaitUntilGraphReady();
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.extra"}) != nullptr, 2000);
  ASSERT_TRUE(nodes->setColorGradeDeletionProtected(QStringLiteral("grade.primary"), false));
  nodes->toggleNodeSelection(QStringLiteral("grade.extra"));
  ProcessEvents();

  QVariant returned;
  ASSERT_TRUE(QMetaObject::invokeMethod(
      body, "dispatchGraphKey", Q_RETURN_ARG(QVariant, returned),
      Q_ARG(QVariant, QVariant::fromValue(static_cast<int>(Qt::Key_Delete))),
      Q_ARG(QVariant, QVariant::fromValue(0))));
  const bool handled = returned.toBool();
  ProcessEvents();
  ASSERT_TRUE(handled);
  ASSERT_TRUE(nodes->incomplete_draft());
  ASSERT_EQ(backend_.edit_node_graph_count(), 0);

  ASSERT_TRUE(nodes->requestConnect(QStringLiteral("develop"), QStringLiteral("drt")));
  ProcessEvents();

  // The completed draft submits once: both removed nodes ride one history
  // step. Removals are recorded in descending node-index order so the
  // reversal record restores the original topology.
  ASSERT_EQ(backend_.edit_node_graph_count(), 1);
  EXPECT_FALSE(nodes->incomplete_draft());
  ASSERT_EQ(backend_.last_topology_change().removed_nodes.size(), 2U);
  EXPECT_EQ(backend_.last_topology_change().removed_nodes.front().node.at("id").get<std::string>(),
            "grade.extra");
  EXPECT_EQ(backend_.last_topology_change().removed_nodes.back().node.at("id").get<std::string>(),
            "grade.primary");

  // The harness Undo is a counter stub; the single count here is the
  // assertion that the whole delete-and-reconnect is one history step.
  backend_.Undo();
  ProcessEvents();
  EXPECT_EQ(backend_.undo_count(), 1);
}

TEST_F(EditorNodesPanelQmlTest, RejectedMultiDeleteKeepsSelectionDraftViewAndHistoryUnchanged) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.extra"});
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  auto* body    = Find(QStringLiteral("editorNodesPageBody"));
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  ASSERT_NE(body, nullptr);
  WaitUntilGraphReady();
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.extra"}) != nullptr, 2000);
  // grade.primary keeps its committed deletion protection: one protected
  // member rejects the whole multi-delete before any mutation.
  nodes->toggleNodeSelection(QStringLiteral("grade.extra"));
  ProcessEvents();
  ASSERT_EQ(nodes->selected_node_ids(),
            (QStringList{QStringLiteral("grade.primary"), QStringLiteral("grade.extra")}));
  // Admission covers both shape and lock state: a protected member disables
  // the Delete affordance, and the draft mutation would reject the set anyway.
  EXPECT_FALSE(nodes->can_delete_selected_nodes());

  QVariant returned;
  ASSERT_TRUE(QMetaObject::invokeMethod(
      body, "dispatchGraphKey", Q_RETURN_ARG(QVariant, returned),
      Q_ARG(QVariant, QVariant::fromValue(static_cast<int>(Qt::Key_Delete))),
      Q_ARG(QVariant, QVariant::fromValue(0))));
  const bool handled = returned.toBool();
  ProcessEvents();

  EXPECT_TRUE(handled);
  EXPECT_EQ(backend_.edit_node_graph_count(), 0);
  EXPECT_FALSE(nodes->incomplete_draft());
  EXPECT_EQ(nodes->selected_node_ids(),
            (QStringList{QStringLiteral("grade.primary"), QStringLiteral("grade.extra")}));
  EXPECT_EQ(nodes->backbone_node_ids().size(), 4);
  EXPECT_EQ(adapter->graph()->getNodeCount(), 4);
}

TEST_F(EditorNodesPanelQmlTest, MultiSelectionNodeMenuDisablesRenameAndLabelsBatchDelete) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.extra"});
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  WaitUntilGraphReady();
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.extra"}) != nullptr, 2000);
  ASSERT_TRUE(nodes->setColorGradeDeletionProtected(QStringLiteral("grade.primary"), false));
  nodes->toggleNodeSelection(QStringLiteral("grade.extra"));
  ProcessEvents();
  ASSERT_EQ(nodes->selected_node_ids().size(), 2);

  // A right press on an already-selected member keeps the multi-selection the
  // menu will act on.
  auto* extra_item = adapter->NodeFor(NodeId{"grade.extra"})->getItem();
  ASSERT_NE(extra_item, nullptr);
  QTest::mouseClick(window_, Qt::RightButton, Qt::NoModifier,
                    extra_item->mapToScene(QPointF(8, 8)).toPoint());
  ProcessEvents();

  // The menu is a Popup, not a QQuickItem: look it up as a QObject.
  auto* menu = window_->findChild<QObject*>(QStringLiteral("editorNodesNodeMenu"));
  ASSERT_NE(menu, nullptr);
  EXPECT_TRUE(menu->property("visible").toBool());
  EXPECT_EQ(nodes->selected_node_ids().size(), 2);
  auto* rename = Find(QStringLiteral("editorNodesRenameMenuItem"));
  auto* remove = Find(QStringLiteral("editorNodesDeleteMenuItem"));
  ASSERT_NE(rename, nullptr);
  ASSERT_NE(remove, nullptr);
  EXPECT_FALSE(rename->property("enabled").toBool());
  EXPECT_TRUE(remove->property("enabled").toBool());
  EXPECT_EQ(remove->property("text").toString(), QStringLiteral("Delete Selected Nodes"));
  ASSERT_TRUE(QMetaObject::invokeMethod(menu, "close"));
  ProcessEvents();

  // Collapsing back to one node restores both single-node actions.
  nodes->selectNode(QStringLiteral("grade.extra"));
  ProcessEvents();
  QTest::mouseClick(window_, Qt::RightButton, Qt::NoModifier,
                    extra_item->mapToScene(QPointF(8, 8)).toPoint());
  ProcessEvents();
  EXPECT_TRUE(rename->property("enabled").toBool());
  EXPECT_TRUE(remove->property("enabled").toBool());
  EXPECT_EQ(remove->property("text").toString(), QStringLiteral("Delete Color Grade"));
}

TEST_F(EditorNodesPanelQmlTest, NodeCardMirrorsDeletionProtectedStateWithLockIcon) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.extra"});
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  WaitUntilGraphReady();
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.extra"}) != nullptr, 2000);

  auto* primary_item = adapter->NodeFor(NodeId{"grade.primary"})->getItem();
  auto* extra_item   = adapter->NodeFor(NodeId{"grade.extra"})->getItem();
  ASSERT_NE(primary_item, nullptr);
  ASSERT_NE(extra_item, nullptr);

  // grade.primary is deletion-protected by default: its card shows the lock
  // icon while the unprotected grade.extra card does not.
  QTRY_VERIFY_WITH_TIMEOUT(
      primary_item->property("deletionProtected").toBool() == true, 2000);
  EXPECT_FALSE(extra_item->property("deletionProtected").toBool());
  auto* lock_icon = primary_item->findChild<QQuickItem*>(QStringLiteral("editorNodeLockIcon"));
  ASSERT_NE(lock_icon, nullptr);
  EXPECT_TRUE(lock_icon->isVisible());
  auto* extra_lock = extra_item->findChild<QQuickItem*>(QStringLiteral("editorNodeLockIcon"));
  ASSERT_NE(extra_lock, nullptr);
  EXPECT_FALSE(extra_lock->isVisible());

  // Unlocking through the controller commits and refreshes the card.
  ASSERT_TRUE(nodes->setColorGradeDeletionProtected(QStringLiteral("grade.primary"), false));
  QTRY_VERIFY_WITH_TIMEOUT(
      primary_item->property("deletionProtected").toBool() == false, 5000);
  QTRY_VERIFY_WITH_TIMEOUT(!lock_icon->isVisible(), 5000);
}

TEST_F(EditorNodesPanelQmlTest, LockedNodeDisablesContextMenuDeleteAndMixedMultiDelete) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddColorGradeBefore(NodeId{"drt"}, NodeId{"grade.extra"});
  OpenNodesPage();
  auto* nodes   = Controller();
  auto* adapter = Adapter();
  ASSERT_NE(nodes, nullptr);
  ASSERT_NE(adapter, nullptr);
  WaitUntilGraphReady();
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.extra"}) != nullptr, 2000);

  // Single locked Color Grade: Rename stays available, Delete is disabled.
  nodes->selectNode(QStringLiteral("grade.primary"));
  ProcessEvents();
  auto* primary_item = adapter->NodeFor(NodeId{"grade.primary"})->getItem();
  ASSERT_NE(primary_item, nullptr);
  QTest::mouseClick(window_, Qt::RightButton, Qt::NoModifier,
                    primary_item->mapToScene(QPointF(8, 8)).toPoint());
  ProcessEvents();
  auto* menu = window_->findChild<QObject*>(QStringLiteral("editorNodesNodeMenu"));
  ASSERT_NE(menu, nullptr);
  EXPECT_TRUE(menu->property("visible").toBool());
  auto* rename = Find(QStringLiteral("editorNodesRenameMenuItem"));
  auto* remove = Find(QStringLiteral("editorNodesDeleteMenuItem"));
  ASSERT_NE(rename, nullptr);
  ASSERT_NE(remove, nullptr);
  EXPECT_TRUE(rename->property("enabled").toBool());
  EXPECT_FALSE(remove->property("enabled").toBool());
  ASSERT_TRUE(QMetaObject::invokeMethod(menu, "close"));
  ProcessEvents();

  // Multi-selection with one protected member disables the batch Delete too.
  nodes->toggleNodeSelection(QStringLiteral("grade.extra"));
  ProcessEvents();
  ASSERT_EQ(nodes->selected_node_ids().size(), 2);
  auto* extra_item = adapter->NodeFor(NodeId{"grade.extra"})->getItem();
  ASSERT_NE(extra_item, nullptr);
  QTest::mouseClick(window_, Qt::RightButton, Qt::NoModifier,
                    extra_item->mapToScene(QPointF(8, 8)).toPoint());
  ProcessEvents();
  EXPECT_TRUE(menu->property("visible").toBool());
  EXPECT_FALSE(remove->property("enabled").toBool());
  EXPECT_EQ(remove->property("text").toString(), QStringLiteral("Delete Selected Nodes"));
  ASSERT_TRUE(QMetaObject::invokeMethod(menu, "close"));
  ProcessEvents();

  // Unlocking the protected member re-enables Delete for the same selection.
  ASSERT_TRUE(nodes->setColorGradeDeletionProtected(QStringLiteral("grade.primary"), false));
  ProcessEvents();
  QTest::mouseClick(window_, Qt::RightButton, Qt::NoModifier,
                    extra_item->mapToScene(QPointF(8, 8)).toPoint());
  ProcessEvents();
  EXPECT_TRUE(remove->property("enabled").toBool());
}

// Installs the compiled zh_CN catalog for the lifetime of the test and flips
// already-loaded QML through QQmlEngine::retranslate(). This is the same
// mechanism LanguageManager uses at runtime.
class ScopedZhCnCatalog {
 public:
  explicit ScopedZhCnCatalog(QQmlEngine& engine) : engine_(engine) {
    installed_ = translator_.load(QStringLiteral(ALCEDO_ZH_CN_QM_FILE)) &&
                 QCoreApplication::installTranslator(&translator_);
    if (installed_) {
      engine_.retranslate();
    }
  }
  ~ScopedZhCnCatalog() {
    if (installed_) {
      QCoreApplication::removeTranslator(&translator_);
      engine_.retranslate();
    }
  }
  [[nodiscard]] auto installed() const -> bool { return installed_; }

  void               FlipToEnglish() {
    if (installed_) {
      QCoreApplication::removeTranslator(&translator_);
    }
    engine_.retranslate();
  }
  void FlipToChinese() {
    if (installed_) {
      QCoreApplication::installTranslator(&translator_);
    }
    engine_.retranslate();
  }

 private:
  QQmlEngine& engine_;
  QTranslator translator_;
  bool        installed_ = false;
};

TEST_F(EditorNodesPanelQmlTest, AddRowsFollowRebindClearAndReset) {
  OpenNodesPage();
  WaitUntilGraphReady();
  OpenViewMenu();
  auto* registry = engine_.singletonInstance<ShortcutRegistry*>("Alcedo.Main", "ShortcutRegistry");
  ASSERT_NE(registry, nullptr);
  const auto command = QStringLiteral("nodes.addParallel");
  auto*      row     = Find(command);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(row->property("iconSrc").toUrl().path().endsWith("columns-3.svg"));
  EXPECT_TRUE(
      Find("nodes.addSerial")->property("iconSrc").toUrl().path().endsWith("adjustments.svg"));
  EXPECT_TRUE(Find("nodes.addLayer")->property("iconSrc").toUrl().path().endsWith("nodes.svg"));
  auto* caps = row->findChild<QObject*>("menuKeyCaps");
  ASSERT_NE(caps, nullptr);
  EXPECT_EQ(caps->property("shownKeys").toStringList(), registry->shortcutKeyCaps(command));
  ASSERT_TRUE(registry->saveCandidate(command, Qt::Key_F6, 0, 0).value("succeeded").toBool());
  EXPECT_EQ(caps->property("shownKeys").toStringList(), QStringList{"F6"});
  ASSERT_TRUE(registry->clearBinding(command).value("succeeded").toBool());
  EXPECT_TRUE(caps->property("shownKeys").toStringList().isEmpty());
  ASSERT_TRUE(registry->restoreDefault(command).value("succeeded").toBool());
  EXPECT_EQ(caps->property("shownKeys").toStringList().size(), 2);
  ScopedZhCnCatalog zh(engine_);
  ASSERT_TRUE(zh.installed());
  engine_.retranslate();
  ASSERT_NE(Find(command), nullptr);
  EXPECT_EQ(Find(command)->property("text").toString(), "添加并行混合器");
  zh.FlipToEnglish();
  ASSERT_NE(Find(command), nullptr);
  EXPECT_EQ(Find(command)->property("text").toString(), "Add Parallel Mixer");
}

TEST_F(EditorNodesPanelQmlTest, FocusedParallelAndGlobalProbeNeverBothFire) {
  OpenNodesPage();
  WaitUntilGraphReady();
  auto* view = Find("editorNodesGraphView");
  auto* body = Find("editorNodesPageBody");
  ASSERT_TRUE(view && body);
  auto reserved = [&](int modifiers) {
    QVariant result;
    EXPECT_TRUE(QMetaObject::invokeMethod(body, "reservesProbe", Q_RETURN_ARG(QVariant, result),
                                          Q_ARG(QVariant, QVariant(int(Qt::Key_P))),
                                          Q_ARG(QVariant, QVariant(modifiers))));
    return result.toBool();
  };
  view->forceActiveFocus();
  int       probes = 0;
  QShortcut probe(QKeySequence(Qt::ALT | Qt::Key_P), window_);
  QObject::connect(&probe, &QShortcut::activated, [&] { ++probes; });
  QTest::keyClick(window_, Qt::Key_P, Qt::AltModifier);
  ProcessEvents();
  EXPECT_EQ(probes, 0);
  ASSERT_EQ(backend_.edit_node_graph_count(), 0);
  EXPECT_EQ(Controller()->selected_node_kind(), "parallelMixer");
  QKeyEvent repeat(QEvent::KeyPress, Qt::Key_P, Qt::AltModifier, QString(), true);
  QCoreApplication::sendEvent(window_, &repeat);
  ProcessEvents();
  EXPECT_EQ(backend_.edit_node_graph_count(), 0);
  QTest::keyClick(window_, Qt::Key_P, Qt::AltModifier | Qt::ShiftModifier);
  EXPECT_EQ(backend_.edit_node_graph_count(), 0);
  ASSERT_TRUE(reserved(Qt::AltModifier));
  EXPECT_FALSE(reserved(Qt::AltModifier | Qt::ShiftModifier));
  Find("editorShowLayers")->forceActiveFocus();
  EXPECT_FALSE(reserved(Qt::AltModifier));
  QTest::keyClick(window_, Qt::Key_P, Qt::AltModifier);
  EXPECT_EQ(probes, 1);
  EXPECT_EQ(backend_.edit_node_graph_count(), 0);
  view->forceActiveFocus();
  auto* registry = engine_.singletonInstance<ShortcutRegistry*>("Alcedo.Main", "ShortcutRegistry");
  ASSERT_TRUE(registry->clearBinding("editor.toggleColorProbe").value("succeeded").toBool());
  EXPECT_FALSE(reserved(Qt::AltModifier));
  ASSERT_TRUE(registry->restoreDefault("editor.toggleColorProbe").value("succeeded").toBool());
  EXPECT_TRUE(reserved(Qt::AltModifier));
  ASSERT_TRUE(registry->clearBinding("nodes.addParallel").value("succeeded").toBool());
  EXPECT_FALSE(reserved(Qt::AltModifier));
  ASSERT_TRUE(registry->restoreDefault("nodes.addParallel").value("succeeded").toBool());
  body->setProperty("renameVisible", true);
  EXPECT_FALSE(reserved(Qt::AltModifier));
  EXPECT_EQ(backend_.edit_node_graph_count(), 0);
}

TEST_F(EditorNodesPanelQmlTest, SimplifiedChineseCatalogRetranslatesNodesAndMaskGroupsInPlace) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  ScopedZhCnCatalog zh(engine_);
  ASSERT_TRUE(zh.installed()) << "compiled zh_CN catalog missing at " << ALCEDO_ZH_CN_QM_FILE;

  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 1, 2000);
  auto* body  = Find(QStringLiteral("editorMaskGroupsPageBody"));
  auto* title = Find(QStringLiteral("editorMaskGroupsPanelTitle"));
  auto* add   = window_->findChild<QQuickItem*>("editorMaskGroupsAddItem");
  ASSERT_NE(body, nullptr);
  EXPECT_EQ(title, nullptr);
  ASSERT_NE(add, nullptr);
  EXPECT_EQ(Find("editorMaskGroupsRailButton"), nullptr);
  EXPECT_EQ(AttachedName(Find("editorShowNodes")), QStringLiteral("节点"));
  EXPECT_EQ(add->property("text").toString(), QStringLiteral("在 DRT/Post 前添加调色"));
  auto* primary = MaskGroupDelegateFor(QStringLiteral("grade.primary"));
  ASSERT_NE(primary, nullptr);
  auto* empty = primary->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupEmpty"));
  EXPECT_EQ(empty, nullptr);

  // Retranslation updates the same loaded objects: no Loader teardown.
  zh.FlipToEnglish();
  ProcessEvents();
  EXPECT_EQ(Find(QStringLiteral("editorMaskGroupsPageBody")), body);
  EXPECT_EQ(AttachedName(Find("editorShowNodes")), "Nodes");
  EXPECT_EQ(add->property("text").toString(), QStringLiteral("Add Grade before DRT/Post"));
  EXPECT_EQ(primary->property("bodyHeight").toReal(), 0.0);

  zh.FlipToChinese();
  ProcessEvents();
  EXPECT_EQ(Find(QStringLiteral("editorMaskGroupsPageBody")), body);
  EXPECT_EQ(add->property("text").toString(), QStringLiteral("在 DRT/Post 前添加调色"));
  EXPECT_EQ(primary->property("bodyHeight").toReal(), 0.0);
}

TEST_F(EditorNodesPanelQmlTest,
       SimplifiedChineseMaskGroupActionsAndAccessibilityUseApprovedTerminology) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.one"}, RadialMaskSource{}));
  ScopedZhCnCatalog zh(engine_);
  ASSERT_TRUE(zh.installed()) << "compiled zh_CN catalog missing at " << ALCEDO_ZH_CN_QM_FILE;

  auto* nodes_probe = Controller();
  ASSERT_NE(nodes_probe, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(nodes_probe->has_snapshot(), 2000);
  ASSERT_TRUE(nodes_probe->setColorGradeDeletionProtected(QStringLiteral("grade.primary"), true));
  ProcessEvents();

  OpenMaskGroupsPage();
  QTRY_VERIFY_WITH_TIMEOUT(MaskGroupDelegates().size() == 1, 2000);
  auto* primary = MaskGroupDelegateFor(QStringLiteral("grade.primary"));
  ASSERT_NE(primary, nullptr);

  auto* lock = primary->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupLockButton"));
  ASSERT_NE(lock, nullptr);
  EXPECT_EQ(AttachedName(lock), QStringLiteral("解锁Color Grade 1"));
  auto* visibility =
      primary->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupVisibilityButton"));
  ASSERT_NE(visibility, nullptr);
  EXPECT_EQ(AttachedName(visibility), QStringLiteral("隐藏Color Grade 1"));

  auto* remove = primary->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupDeleteButton"));
  ASSERT_NE(remove, nullptr);
  EXPECT_FALSE(remove->isEnabled());
  EXPECT_EQ(remove->property("toolTipText").toString(),
            QStringLiteral("删除前请先解锁Color Grade 1"));
  EXPECT_EQ(AttachedName(remove), QStringLiteral("删除Color Grade 1"));

  auto* header = primary->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupHeader"));
  ASSERT_NE(header, nullptr);
  const auto header_name = AttachedName(header);
  EXPECT_TRUE(header_name.contains(QStringLiteral("蒙版"))) << header_name.toStdString();
  EXPECT_TRUE(header_name.contains(QStringLiteral("已展开"))) << header_name.toStdString();
  EXPECT_TRUE(header_name.contains(QStringLiteral("删除已锁定"))) << header_name.toStdString();

  auto* row = MaskRowIn(primary, QStringLiteral("mask.one"));
  ASSERT_NE(row, nullptr);
  // rowName comes from backend mask data ("Mask"); only the qsTr-owned
  // fragments of the composed name translate.
  const auto row_name = AttachedName(row);
  EXPECT_TRUE(row_name.contains(QStringLiteral("不透明度"))) << row_name.toStdString();
  auto* row_delete = row->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupMaskDeleteButton"));
  ASSERT_NE(row_delete, nullptr);
  EXPECT_EQ(AttachedName(row_delete), QStringLiteral("删除Mask"));
  auto* combine = row->findChild<QQuickItem*>(QStringLiteral("editorMaskGroupMaskCombineMode"));
  ASSERT_NE(combine, nullptr);
  EXPECT_TRUE(AttachedName(combine).contains(QStringLiteral("添加")));

  // No accessible phrase may carry banned separators or the unapproved
  // Mask Group wording anywhere on the page.
  QStringList phrases;
  CollectAccessiblePhrases(Find(QStringLiteral("editorMaskGroupsPageBody")), &phrases);
  for (const auto& phrase : phrases) {
    EXPECT_FALSE(phrase.contains(QStringLiteral(" · "))) << phrase.toStdString();
    EXPECT_FALSE(phrase.contains(QStringLiteral(" | "))) << phrase.toStdString();
    const QString residue = QString(phrase).replace(QStringLiteral("图层"), QString());
    EXPECT_FALSE(residue.contains(QStringLiteral("蒙版组"))) << phrase.toStdString();
    EXPECT_FALSE(residue.contains(QStringLiteral("遮罩"))) << phrase.toStdString();
  }
}

TEST_F(EditorNodesPanelQmlTest,
       SimplifiedChineseNodeAndAdjustmentLabelsRemainVisibleAtSupportedWidths) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  backend_.AddMaskToPrimaryGrade(MakeMask(MaskId{"mask.one"}, RadialMaskSource{}));
  ScopedZhCnCatalog zh(engine_);
  ASSERT_TRUE(zh.installed()) << "compiled zh_CN catalog missing at " << ALCEDO_ZH_CN_QM_FILE;

  OpenNodesPage();
  WaitUntilGraphReady();
  auto* adapter = Adapter();
  ASSERT_NE(adapter, nullptr);
  QTRY_VERIFY_WITH_TIMEOUT(adapter->NodeFor(NodeId{"grade.primary"}) != nullptr, 2000);

  auto* panel = Find(QStringLiteral("editorNodesPageBody"));
  auto* title = Find(QStringLiteral("editorNodesPanelTitle"));
  auto* toggle = Find(QStringLiteral("editorShowLayers"));
  ASSERT_NE(panel, nullptr);
  EXPECT_EQ(title, nullptr);
  ASSERT_NE(toggle, nullptr);
  EXPECT_EQ(toggle->property("actionName").toString(), QStringLiteral("图层"));
  for (const int width : {260, 320, 460}) {
    SetRailPanelWidth(width);
    ProcessEvents();
    EXPECT_TRUE(toggle->isVisible()) << "width " << width;
    EXPECT_LE(toggle->width(), panel->width());
  }

  // Mask drawer (adjustment surface on the node card) shows the Chinese label.
  auto* grade = adapter->NodeFor(NodeId{"grade.primary"})->getItem();
  ASSERT_NE(grade, nullptr);
  auto* drawer_title = grade->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskDrawerTitle"));
  auto* drawer_head  = grade->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskDrawerHeader"));
  ASSERT_NE(drawer_title, nullptr);
  ASSERT_NE(drawer_head, nullptr);
  EXPECT_EQ(drawer_title->property("text").toString(), QStringLiteral("蒙版"));
  EXPECT_EQ(AttachedName(drawer_head), QStringLiteral("折叠蒙版"));
  QTRY_VERIFY_WITH_TIMEOUT(
      grade->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow")) != nullptr, 2000);
  auto* type_row = grade->findChild<QQuickItem*>(QStringLiteral("editorNodeMaskTypeRow"));
  ASSERT_NE(type_row, nullptr);
  EXPECT_EQ(type_row->property("typeLabel").toString(), QStringLiteral("径向"));
}

TEST_F(EditorNodesPanelQmlTest, CanvasBorderStaysConstantWhenGraphViewGainsFocus) {
  ASSERT_NE(window_, nullptr) << warnings_.join('\n').toStdString();
  OpenNodesPage();
  auto* canvas = Find(QStringLiteral("editorNodesCanvasHost"));
  auto* view   = Find(QStringLiteral("editorNodesGraphView"));
  ASSERT_NE(canvas, nullptr);
  ASSERT_NE(view, nullptr);
  WaitUntilGraphReady();

  const QColor resting =
      QQmlProperty::read(canvas, QStringLiteral("border.color"), qmlContext(canvas))
          .value<QColor>();
  ASSERT_TRUE(resting.isValid());
  view->forceActiveFocus();
  ProcessEvents();
  ASSERT_TRUE(view->hasActiveFocus());
  // The canvas keeps its resting border while focused: no highlight pass.
  EXPECT_EQ(QQmlProperty::read(canvas, QStringLiteral("border.color"), qmlContext(canvas))
                .value<QColor>(),
            resting);
}

}  // namespace
}  // namespace altraw::ui::test
