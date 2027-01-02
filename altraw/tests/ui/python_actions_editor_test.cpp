//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <QApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QTest>
#include <QUrl>
#include <QuickQanava>
#include <memory>

#include "app/python_actions_runtime.hpp"
#include "automation/automation_gui_session_fixture.hpp"
#include "ui/album_backend_test_fixture.hpp"
#include "ui/alcedo_main/album_backend/extension_views.hpp"
#include "ui/alcedo_main/app_theme.hpp"
#include "ui/alcedo_main/application_module_qml_types.hpp"
#include "ui/alcedo_main/automation/automation_host_session.hpp"
#include "ui/alcedo_main/language_manager.hpp"
#include "ui/qt_test_plugin_paths.hpp"

Q_IMPORT_QML_PLUGIN(QuickQanavaPlugin)

int main(int argc, char** argv) {
  altraw::ui::test::ConfigureQtPluginPaths(argv[0],
                                           !qEnvironmentVariableIsSet("ALTRAW_TEST_DESKTOP"));
  QApplication app(argc, argv);
  QQuickStyle::setStyle("Basic");
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

namespace altraw::automation {
namespace {
using namespace std::chrono_literals;
using ui::ExtensionViews;
using ui::test::ProcessEvents;

class EditorViews : public AutomationGuiSessionFixture {
 protected:
  std::unique_ptr<QQmlApplicationEngine> engine_;
  QQuickWindow*                          window_ = nullptr;
  ExtensionViews*                        views_  = nullptr;
  QStringList                            warnings_;

  void                                   SetUp() override {
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, session_dir_.path());
    QCoreApplication::setOrganizationName("AltRawTests");
    QCoreApplication::setApplicationName("EditorActions");
    AutomationGuiSessionFixture::SetUp();
    if (HasFatalFailure() || IsSkipped()) return;
    views_ = static_cast<ExtensionViews*>(host_->extension_views());
    ASSERT_EQ(views_->Packages().size(), 2);
    ASSERT_TRUE(views_->Packages().last().toObject()["enabled"].toBool());
    ASSERT_TRUE(views_->Packages().first().toObject()["enabled"].toBool())
        << QJsonDocument(views_->Packages()).toJson().toStdString();
  }

  void TearDown() override {
    for (const auto& warning : warnings_) {
      if (warning.contains("TypeError") || warning.contains("ReferenceError") ||
          warning.contains("Binding loop") || warning.contains("is not a function"))
        ADD_FAILURE() << warning.toStdString();
    }
    engine_.reset();
    AutomationGuiSessionFixture::TearDown();
  }

  auto Packages() -> ApplicationModuleHost::PackageServiceFactories override {
    ApplicationModuleHost::PackageServiceFactories factories;
    factories.extensions = [this] {
      const auto root    = session_dir_.path();
      auto       install = [&](const QString& id, const QByteArray& manifest) {
        ExtensionBuild build{id, {}};
        const auto     dir = root + "/" + build.id;
        EXPECT_TRUE(QDir().mkpath(dir));
        auto put = [&](QString name, QByteArray bytes) {
          QFile file(dir + "/" + name);
          ASSERT_TRUE(file.open(QIODevice::WriteOnly));
          ASSERT_EQ(file.write(bytes), bytes.size());
          build.files[name] = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
        };
        QFile icon(QString(ALCEDO_TEST_SRC_DIR) + "/config/panel_icons/sparkle.svg");
        EXPECT_TRUE(icon.open(QIODevice::ReadOnly));
        put("icon.svg", icon.readAll());
        put("run.py", R"(import time
def run(ctx,command,params):
    if command == "fail":
        raise ValueError("requested failure")
    if command == "wait":
        time.sleep(60)
    return {"ran": command}
)");
        put("buttons.json",
                  R"({"controls":[{"type":"grid","label":"Actions","id":"actions","controls":[
        {"type":"button","id":"first","label":"Run","command":"run"},
        {"type":"button","id":"second","label":"Fail","command":"fail"}]}]})");
        put("settings.json", R"({"controls":[
        {"type":"slider","id":"size","label":"Size","min":0,"max":10,"default":4}]})");
        QJsonArray fields;
        for (int i = 0; i < 32; ++i)
          fields.append(QJsonObject{{"id", "field" + QString::number(i)},
                                          {"label", "Option"},
                                          {"type", "switch"},
                                          {"default", false}});
        put("page.json", QJsonDocument(QJsonObject{{"controls", fields}}).toJson());
        put("manifest.json", manifest);
        return build;
      };
      const auto tools =
          install("org.tools", R"({"id":"org.tools","manifest_version":1,"api":1,"name":"Tools",
        "version":"1.0.0","icon":"icon.svg","entry":"run.py",
        "commands":[{"id":"run","access":"write","when":"editor.active"},
        {"id":"fail","access":"write"},{"id":"wait","access":"write"}],
        "contributes":[
        {"point":"editor.rail.items","id":"launch","open":"actions","after":"builtin.history","before":"builtin.versions"},
        {"point":"editor.rail.items","id":"left","label":"Page","open":"page"},
        {"point":"editor.rail.items","id":"show","label":"Card","open":"card"},
        {"point":"editor.rail.items","id":"direct","label":"Run","command":"run"},
        {"point":"editor.floating.panels","id":"actions","source":"buttons.json","when":"editor.active"},
        {"point":"editor.rail.panels","id":"page","source":"page.json"},
        {"point":"editor.inspect.cards","id":"card","source":"settings.json"},
        {"point":"editor.adjustments.panels","id":"adjust","after":"builtin.tone","before":"builtin.look","source":"settings.json"},
        {"point":"editor.adjustments.sections","target":"builtin.tone","id":"last","source":"settings.json"},
        {"point":"editor.adjustments.sections","target":"builtin.tone","id":"first","before":"last","source":"settings.json"},
        {"point":"editor.adjustments.sections","target":"adjust","id":"inside","source":"settings.json"},
        {"point":"settings.overlays","id":"prefs","source":"settings.json"}]})");
      const auto other = install("org.extras", R"({"id":"org.extras","manifest_version":1,"api":1,
        "version":"1.0.0","entry":"run.py","icon":"icon.svg","name":"Options","commands":[],
        "contributes":[
        {"point":"editor.rail.items","id":"options","open":"form","label":"Options"},
        {"point":"editor.floating.panels","id":"form","source":"settings.json"},
        {"point":"editor.context.panels","tool":"masks","id":"mask","source":"settings.json"},
        {"point":"editor.context.panels","tool":"repairs","id":"repair","source":"settings.json"}]})");
      return ExtensionRegistry(QDir(root).canonicalPath(), {tools, other});
    };
    return factories;
  }

  void Load() {
    ui::AppTheme::RegisterFonts();
    ui::RegisterApplicationModuleTypes();
    engine_ = std::make_unique<QQmlApplicationEngine>();
    engine_->addImportPath(ALCEDO_QT_QML_IMPORT_PATH);
    engine_->addImportPath("qrc:/");
    QuickQanava::initialize(engine_.get());
    QObject::connect(engine_.get(), &QQmlEngine::warnings, [this](const QList<QQmlError>& errors) {
      for (const auto& e : errors) warnings_ << e.toString();
    });
    engine_->rootContext()->setContextProperty("appModules", host_.get());
    engine_->rootContext()->setContextProperty("appTheme", &ui::AppTheme::Instance());
    host_->AttachQmlEngine(engine_.get());
    engine_->loadData(
        R"(import QtQuick
import QtQuick.Controls
import "."
ApplicationWindow {
    width: 1120; height: 780; visible: true; color: appTheme.bgBaseColor
    Item { id: canvas; anchors.fill: parent; focus: true }
    EditorWorkspaceRail {
        id: rail; height: parent.height; width: totalWidth
        inspectPeer: adjustments.dockedCardsItem
        editorSession: appModules.editorSession
        floatingIds: tools.openIds
    }
    EditorAdjustmentStack {
        id: adjustments
        inspectPeer: rail.inspectCardsItem
        anchors.right: parent.right; height: parent.height; width: 320
        editorSession: appModules.editorSession
        nodeController: rail.nodeController
    }
    EditorFloatingTools {
        id: tools; anchors.fill: parent; session: appModules.editorSession; canvas: canvas
    }
})",
        QUrl::fromLocalFile(QString(ALCEDO_TEST_SRC_DIR) + "/ui/alcedo_main/qml/Test.qml"));
    ASSERT_FALSE(engine_->rootObjects().empty()) << warnings_.join('\n').toStdString();
    window_ = qobject_cast<QQuickWindow*>(engine_->rootObjects().first());
    ASSERT_TRUE(window_);
    ProcessEvents(300);
  }

  /// Capture native desktop layout evidence only when a review requests it.
  void Capture(const QString& name) {
    const auto path = qEnvironmentVariable("ALTRAW_TEST_EVIDENCE");
    if (path.isEmpty()) return;
    ProcessEvents(200);
    EXPECT_TRUE(window_->grabWindow().save(path + "/" + name + ".png"));
  }

  QQuickItem* Find(const QString& name, QQuickItem* parent = nullptr) {
    if (!parent) parent = window_->contentItem();
    if (parent->objectName() == name) return parent;
    for (auto* item : parent->childItems())
      if (auto* found = Find(name, item)) return found;
    return nullptr;
  }

  void Click(const QString& name) {
    auto* item = Find(name);
    ASSERT_TRUE(item) << name.toStdString();
    ASSERT_TRUE(item->isVisible() && item->isEnabled()) << name.toStdString();
    QTest::mouseClick(window_, Qt::LeftButton, {},
                      item->mapToScene(item->boundingRect().center()).toPoint());
    ProcessEvents(80);
  }
};

TEST_F(EditorViews, PortraitPanelChangesLanguageWithoutSubmittingOrResettingTheArea) {
  host_->extensions() = ExtensionRegistry{};
  ui::LanguageManager language(QCoreApplication::instance());
  language.setLanguage("en");
  ASSERT_NO_FATAL_FAILURE(Load());
  language.AttachEngine(engine_.get());
  const auto    revision = host_->editor_session()->history_revision();
  const QString prefix   = "org.altraw.portrait.";
  ASSERT_NO_FATAL_FAILURE(Click("editorRail_" + prefix + "tools"));
  ProcessEvents();
  auto* panel = Find("editorFloating_" + prefix + "panel");
  ASSERT_TRUE(panel) << QJsonDocument(views_->Packages()).toJson().toStdString();
  for (const auto id :
       {"natural", "soft", "even_tone", "brighten", "rosy", "local_smooth", "dodge_burn"}) {
    auto* button = Find("extensionCommand_" + prefix + id, panel);
    ASSERT_TRUE(button && button->isVisible() && button->isEnabled()) << id;
    EXPECT_GT(button->width(), 0);
    EXPECT_LE(button->mapToItem(panel, QPointF(0, button->height())).y(), panel->height());
  }
  auto* natural = Find("extensionCommand_" + prefix + "natural", panel);
  EXPECT_EQ(natural->property("text").toString(), "Natural");
  auto* area = Find("adjustmentCombo", panel);
  ASSERT_TRUE(area);
  auto* combo = Find("adjustmentCombo", area->childItems().first());
  ASSERT_TRUE(combo);
  ASSERT_TRUE(QMetaObject::invokeMethod(combo, "activated", Q_ARG(int, 1)));
  ProcessEvents();
  EXPECT_EQ(combo->property("displayText").toString(), "Face Skin");
  language.setLanguage("zh-CN");
  ProcessEvents();
  EXPECT_EQ(Find("editorFloating_" + prefix + "panel"), panel);
  EXPECT_EQ(natural->property("text").toString(), "自然磨皮");
  EXPECT_EQ(combo->property("currentIndex").toInt(), 1);
  EXPECT_EQ(combo->property("displayText").toString(), "面部皮肤");
  EXPECT_EQ(host_->editor_session()->history_revision(), revision);
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  QSignalSpy replies(views_, &ExtensionViews::completed);
  ASSERT_NO_FATAL_FAILURE(Click("extensionCommand_" + prefix + "local_smooth"));
  ASSERT_TRUE(WaitUntil([&] { return !replies.empty() && !host_->agent_control()->held(); }, 30s));
  const auto reply = replies.first();
  ASSERT_EQ(reply[2].toInt(), 0) << reply[3].toString().toStdString();
  const auto ids = reply[1].toJsonObject()["mask_ids"].toArray();
  ASSERT_EQ(ids.size(), 1);
  EXPECT_EQ(host_->editor_session()->mask_creation()->selected_mask_id(), ids.first().toString());
  EXPECT_EQ(host_->editor_session()->active_adjustment_panel(), "masks");
#endif
}

TEST_F(EditorViews, RegisteredPagesAndDockingKeepSelectionAndHistory) {
  ASSERT_NO_FATAL_FAILURE(Load());
  auto* editor = host_->editor_session();
  auto* cards  = editor->inspect_cards();
  auto* nodes  = window_->findChild<ui::EditorNodeController*>("editorNodeController");
  ASSERT_TRUE(nodes);
  ASSERT_FALSE(nodes->selected_node_id_string().isEmpty());
  const auto revision = editor->history_revision();
  const auto mask     = cards->scope_mask();
  auto*      entry    = Find("editorRail_org.tools.launch");
  ASSERT_TRUE(entry);
  ASSERT_TRUE(Find("editorHistoryRailButton"));
  ASSERT_TRUE(Find("editorVersionsRailButton"));
  EXPECT_GT(entry->y(), Find("editorHistoryRailButton")->y());
  EXPECT_LT(entry->y(), Find("editorVersionsRailButton")->y());
  EXPECT_TRUE(entry->property("iconSrc").toUrl().toString().startsWith("data:image/svg"));
  for (auto id : {"editorNodesRailButton", "editorLutsRailButton",
                  "editorBackgroundTasksRailButton", "editorInspectRailButton"})
    EXPECT_TRUE(Find(id));
  views_->activate("org.tools.left");
  ProcessEvents(300);
  EXPECT_EQ(editor->editor_tool_panel_page(), "org.tools.page");
  Capture("left");
  ASSERT_TRUE(Find("editorPage_org.tools.page"));
  auto* page = Find("editorPage_org.tools.page");
  ASSERT_GT(page->property("contentHeight").toReal(), page->height() + 50);
  page->setProperty("contentY", 50);
  editor->set_editor_tool_panel_page("history");
  ProcessEvents();
  views_->activate("org.tools.left");
  ProcessEvents();
  ASSERT_TRUE(Find("editorPage_org.tools.page"));
  EXPECT_EQ(Find("editorPage_org.tools.page")->property("contentY").toReal(), 50);
  auto* rail = Find("editorWorkspaceRail");
  ASSERT_TRUE(rail);
  ASSERT_TRUE(QMetaObject::invokeMethod(rail, "foldPanel"));
  EXPECT_TRUE(editor->editor_tool_panel_page().isEmpty());
  ASSERT_TRUE(QMetaObject::invokeMethod(rail, "openFoldedPanel"));
  EXPECT_EQ(editor->editor_tool_panel_page(), "org.tools.page");
  views_->activate("org.tools.show");
  EXPECT_EQ(cards->rail_count(), 3);
  EXPECT_EQ(cards->scope_mask(), mask);
  EXPECT_FALSE(cards->addCard("waveform"));
  if (qEnvironmentVariableIsSet("ALTRAW_TEST_DESKTOP")) {
    ProcessEvents(300);
    auto* card = Find("editorPage_org.tools.card", Find("editorInspectCardsArea"));
    while (card && card->property("cardType").toString() != "org.tools.card")
      card = card->parentItem();
    ASSERT_TRUE(card);
    auto* grip = Find("editorInspectCardGrip", card);
    auto* dock = Find("editorDockedInspectCards");
    ASSERT_TRUE(grip && dock);
    const auto from = grip->mapToScene(grip->boundingRect().center()).toPoint();
    QTest::mousePress(window_, Qt::LeftButton, {}, from);
    QTest::mouseMove(window_, from + QPoint(30, 0), 50);
    QTest::mouseMove(window_, from + QPoint(190, 0), 50);
    ProcessEvents(100);
    const auto to = dock->mapToScene({dock->width() / 2, 12}).toPoint();
    QTest::mouseMove(window_, to, 50);
    QTest::mouseRelease(window_, Qt::LeftButton, {}, to);
    ProcessEvents(100);
    ASSERT_EQ(cards->docked_count(), 1);
    EXPECT_TRUE(Find("editorPage_org.tools.card", dock));
  } else {
    ASSERT_TRUE(cards->moveCardTo(2, "adjustments", 0));
  }
  EXPECT_TRUE(cards->moveCardTo(0, "adjustments", 1));
  EXPECT_EQ(cards->docked_count(), 2);
  EXPECT_FALSE(cards->moveCardTo(cards->open_types().indexOf("histogram"), "adjustments", 0));
  EXPECT_TRUE(cards->setCardCollapsed(cards->open_types().indexOf("org.tools.card"), true));
  EXPECT_EQ(cards->scope_mask(), mask);
  editor->set_active_adjustment_panel("color");
  EXPECT_EQ(editor->active_adjustment_panel(), "look");
  editor->set_active_adjustment_panel("tone");
  ProcessEvents();
  auto* first = Find("extensionSection_org.tools.first");
  auto* last  = Find("extensionSection_org.tools.last");
  ASSERT_TRUE(first && last);
  EXPECT_TRUE(first->isVisible() && last->isVisible());
  EXPECT_LT(first->y(), last->y());
  auto* tone  = Find("editorAdjustmentGroupShell_tone");
  auto* curve = Find("editorToneCurveGroup");
  ASSERT_TRUE(tone && curve);
  EXPECT_LE(tone->mapToScene({0, tone->height()}).y(), first->mapToScene({}).y());
  EXPECT_LE(last->mapToScene({0, last->height()}).y(), curve->mapToScene({}).y());
  const auto before = nodes->selected_node_id_string();
  ASSERT_NO_FATAL_FAILURE(Click("editorAdjustmentNav_org.tools.adjust"));
  EXPECT_EQ(editor->active_adjustment_panel(), "org.tools.adjust");
  EXPECT_EQ(nodes->selected_node_id_string(), before);
  EXPECT_TRUE(Find("extensionSection_org.tools.inside"));
  Capture("adjustment");
  EXPECT_EQ(editor->history_revision(), revision);
  {
    ui::EditorSessionController reopened;
    reopened.SetExtensionPages({"org.tools.adjust"}, {"org.tools.page"});
    EXPECT_EQ(reopened.active_adjustment_panel(), "org.tools.adjust");
    EXPECT_EQ(reopened.editor_tool_panel_page(), "org.tools.page");
    reopened.inspect_cards()->SetExtensionCards({"org.tools.card"});
    const auto row = reopened.inspect_cards()->open_types().indexOf("org.tools.card");
    ASSERT_GE(row, 0);
    auto* model = reopened.inspect_cards();
    EXPECT_TRUE(
        model->data(model->index(row), ui::EditorInspectCardsModel::kCollapsedRole).toBool());
    EXPECT_EQ(model->data(model->index(row), ui::EditorInspectCardsModel::kDockRole).toString(),
              "adjustments");
  }
  QSignalSpy errors(views_, &ExtensionViews::failed);
  editor->set_active_adjustment_panel("org.missing.panel");
  EXPECT_EQ(editor->active_adjustment_panel(), "org.tools.adjust");
  EXPECT_EQ(errors.size(), 1);
  views_->activate("org.tools.launch");
  ASSERT_TRUE(Find("editorFloating_org.tools.actions"));
  EXPECT_TRUE(
      views_->save({{"org.tools", false}}, {}, host_->python_runtime()->savedIndex()).isEmpty());
  ProcessEvents();
  EXPECT_FALSE(Find("editorRail_org.tools.launch"));
  EXPECT_FALSE(Find("editorFloating_org.tools.actions"));
  EXPECT_FALSE(Find("editorAdjustmentNav_org.tools.adjust"));
  EXPECT_FALSE(cards->available_types().contains("org.tools.card"));
  EXPECT_FALSE(cards->open_types().contains("org.tools.card"));
  EXPECT_TRUE(editor->editor_tool_panel_page().isEmpty());
  EXPECT_EQ(editor->active_adjustment_panel(), "tone");
  EXPECT_EQ(editor->history_revision(), revision);
}

TEST_F(EditorViews, FloatingToolsRaiseDragClampReopenAndRestoreKeyboardFocus) {
  ASSERT_NO_FATAL_FAILURE(Load());
  const QString id = "editorFloating_org.tools.actions";
  ASSERT_NO_FATAL_FAILURE(Click("editorRail_org.tools.launch"));
  auto* panel = Find(id);
  ASSERT_TRUE(panel);
  auto* first  = Find("extensionCommand_org.tools.run", panel);
  auto* second = Find("extensionCommand_org.tools.fail", panel);
  ASSERT_TRUE(first && second);
  EXPECT_EQ(first->width(), second->width());
  EXPECT_LT(first->mapToScene({}).x(), second->mapToScene({}).x());
  views_->activate("org.extras.options");
  auto* other = Find("editorFloating_org.extras.form");
  ASSERT_TRUE(other);
  EXPECT_GT(other->z(), panel->z());
  ASSERT_NO_FATAL_FAILURE(Click("editorRail_org.tools.launch"));
  EXPECT_EQ(panel, Find(id));
  EXPECT_GT(panel->z(), other->z());
  auto* drag = Find("drag_org.tools.actions");
  ASSERT_TRUE(drag);
  const auto from     = drag->mapToScene(drag->boundingRect().center()).toPoint();
  const auto to       = from + QPoint(140, 160);
  auto       original = panel->position();
  QTest::mousePress(window_, Qt::LeftButton, {}, from);
  QTest::mouseMove(window_, to, 50);
  QTest::mouseRelease(window_, Qt::LeftButton, {}, to);
  ProcessEvents();
  const auto moved = panel->position();
  EXPECT_GT(moved.x(), original.x());
  EXPECT_GT(moved.y(), original.y());
  Capture("floating");
  QTest::keyClick(window_, Qt::Key_Escape);
  ProcessEvents();
  EXPECT_FALSE(Find(id));
  EXPECT_TRUE(Find("editorRail_org.tools.launch")->hasActiveFocus());
  ASSERT_TRUE(Find("editorFloating_org.extras.form"));
  views_->activate("org.tools.launch");
  ProcessEvents();
  panel = Find(id);
  ASSERT_TRUE(panel);
  EXPECT_EQ(panel->position(), moved);
  window_->resize(300, 200);
  ProcessEvents();
  auto* close = Find("close_org.tools.actions");
  ASSERT_TRUE(close);
  EXPECT_LE(close->mapToScene({}).x() + close->width(), 300);
  EXPECT_LE(close->mapToScene({}).y() + close->height(), 200);
  EXPECT_GT(Find("extensionCommand_org.tools.fail", panel)->mapToScene({}).y(),
            Find("extensionCommand_org.tools.run", panel)->mapToScene({}).y());
  Capture("narrow");
  ASSERT_NO_FATAL_FAILURE(Click("close_org.tools.actions"));
  EXPECT_FALSE(Find(id));
  EXPECT_TRUE(Find("editorFloating_org.extras.form"));
}

TEST_F(EditorViews, ButtonAndSdkReturnIdenticalResultsAndErrorsAndStopOutlivesView) {
  ASSERT_NO_FATAL_FAILURE(Load());
  QSignalSpy replies(views_, &ExtensionViews::completed);
  auto*      owner = host_->agent_control();
  for (QString command : {"org.tools.run", "org.tools.fail"}) {
    views_->activate("org.tools.launch");
    ProcessEvents();
    ASSERT_NO_FATAL_FAILURE(Click("extensionCommand_" + command));
    ASSERT_TRUE(owner->held());
    ASSERT_NO_FATAL_FAILURE(Click("close_org.tools.actions"));
    ASSERT_TRUE(WaitUntil([&] { return !replies.empty(); }, 30s));
    EXPECT_FALSE(owner->held());
    const auto reply = replies.takeFirst();
    EXPECT_EQ(reply[0].toString(), command);
    if (command.endsWith("fail")) {
      const auto tasks = QJsonDocument::fromVariant(host_->background_tasks()->Tasks()).toJson();
      EXPECT_TRUE(tasks.contains("requested failure"));
    }
    QProcess   sdk;
    const auto python = PythonActionsRuntime::Interpreter();
    sdk.start(python, {"-I", "-B", "-c", R"(import sys,json,altraw
with altraw.connect("gui",cli=sys.argv[1],session_dir=sys.argv[2]) as client:
    with client.control.acquire("checks"):
        try:
            result=client.call("plugins.execute",command=sys.argv[3],params={})
            print(json.dumps(dict(result=result,code=0,message="")))
        except altraw.CommandError as err:
            print(json.dumps(dict(result={},code=err.code,message=str(err))))
)",
                       ALTRAW_EDITOR_CLI, session_dir_.path(), command});
    ASSERT_TRUE(sdk.waitForStarted());
    ASSERT_TRUE(WaitUntil([&] { return sdk.state() == QProcess::NotRunning; }, 30s));
    ASSERT_EQ(sdk.exitCode(), 0) << sdk.readAllStandardError().toStdString();
    const auto answer = QJsonDocument::fromJson(sdk.readAllStandardOutput()).object();
    ASSERT_FALSE(answer.isEmpty());
    EXPECT_EQ(answer["result"].toObject(), reply[1].toJsonObject());
    EXPECT_EQ(answer["code"].toInt(), reply[2].toInt());
    EXPECT_EQ(answer["message"].toString(), reply[3].toString());
    if (command.endsWith("run"))
      EXPECT_EQ(reply[1].toJsonObject()["ran"], "run");
    else
      EXPECT_TRUE(reply[3].toString().contains("requested failure"));
  }
  views_->activate("org.tools.launch");
  views_->invoke("org.tools.wait", {});
  ASSERT_TRUE(owner->held());
  ProcessEvents(250);
  ASSERT_TRUE(Find("editorRail_org.tools.direct"));
  EXPECT_FALSE(Find("editorRail_org.tools.direct")->isEnabled());
  ASSERT_NO_FATAL_FAILURE(Click("close_org.tools.actions"));
  EXPECT_FALSE(Find("editorFloating_org.tools.actions"));
  EXPECT_TRUE(owner->held());
  owner->Stop();
  ASSERT_TRUE(WaitUntil([&] { return !owner->held() && !replies.empty(); }, 30s));
  EXPECT_NE(replies.first()[2].toInt(), 0);
}

TEST_F(EditorViews, ChangingPhotosClosesWindowsAndClosingEditorRefusesActions) {
  ASSERT_NO_FATAL_FAILURE(Load());
  const auto files = CollectCiRawFiles();
  ASSERT_GE(files.size(), 2);
  host_->import_export()->StartImport(ui::test::PathsToQStringList({files.at(1)}));
  ASSERT_TRUE(WaitUntil(
      [&] {
        return !host_->import_export()->ImportRunning() &&
               host_->library()->Thumbnails().size() >= 2;
      },
      120s));
  auto* editor = host_->editor_session();
  uint  second = 0;
  for (auto item : host_->library()->Thumbnails()) {
    const auto element = item.toMap()["elementId"].toUInt();
    if (element != editor->element_id()) second = element;
  }
  ASSERT_NE(second, 0U);
  views_->activate("org.extras.options");
  ASSERT_TRUE(Find("editorFloating_org.extras.form"));
  ASSERT_TRUE(Result("control.acquire", {{"holder_name", "Switch"}})["held"].toBool());
  ASSERT_EQ(Result("editor.open", {{"element_id", static_cast<qint64>(second)}})["element_id"]
                .toInteger(),
            second);
  ProcessEvents();
  EXPECT_FALSE(Find("editorFloating_org.extras.form"));
  views_->activate("org.extras.options");
  ASSERT_TRUE(Find("editorFloating_org.extras.form"));
  ASSERT_TRUE(Result("editor.close")["closed"].toBool());
  ProcessEvents();
  EXPECT_FALSE(Find("editorFloating_org.extras.form"));
  EXPECT_FALSE(Result("control.release")["held"].toBool());
  QSignalSpy failures(views_, &ExtensionViews::failed);
  QSignalSpy launches(views_, &ExtensionViews::execute);
  views_->activate("org.tools.direct");
  EXPECT_EQ(failures.size(), 1);
  EXPECT_TRUE(launches.empty());
}

TEST_F(EditorViews, ContextToolsReturnToRegisteredAdjustmentPage) {
  ASSERT_NO_FATAL_FAILURE(Load());
  auto* editor = host_->editor_session();
  editor->set_active_adjustment_panel("org.tools.adjust");
  EXPECT_FALSE(Find("extensionSection_org.extras.mask"));
  EXPECT_FALSE(Find("extensionSection_org.extras.repair"));
  editor->mask_creation()->beginLinear();
  ASSERT_TRUE(WaitUntil([&] { return editor->active_adjustment_panel() == "masks"; }, 5s));
  ASSERT_TRUE(Find("extensionSection_org.extras.mask"));
  EXPECT_TRUE(Find("extensionSection_org.extras.mask")->isVisible());
  ASSERT_NO_FATAL_FAILURE(Click("editorMasksConfirm"));
  ASSERT_TRUE(
      WaitUntil([&] { return editor->active_adjustment_panel() == "org.tools.adjust"; }, 5s));
  EXPECT_FALSE(Find("extensionSection_org.extras.mask"));
  ASSERT_TRUE(QMetaObject::invokeMethod(Find("editorAdjustmentStack"), "beginRepairs"));
  ASSERT_TRUE(WaitUntil([&] { return editor->active_adjustment_panel() == "repairs"; }, 5s));
  ASSERT_TRUE(Find("extensionSection_org.extras.repair"));
  EXPECT_TRUE(Find("extensionSection_org.extras.repair")->isVisible());
  ASSERT_NO_FATAL_FAILURE(Click("repairDone"));
  ASSERT_TRUE(
      WaitUntil([&] { return editor->active_adjustment_panel() == "org.tools.adjust"; }, 5s));
  EXPECT_FALSE(Find("extensionSection_org.extras.repair"));
}

}  // namespace
}  // namespace altraw::automation
