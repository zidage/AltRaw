//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <QApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QTest>
#include <QTranslator>
#include <QUrl>
#include <memory>

#include "ui/album_backend_test_fixture.hpp"
#include "ui/alcedo_main/album_backend/extension_views.hpp"
#include "ui/alcedo_main/app_theme.hpp"
#include "ui/alcedo_main/automation/automation_host_session.hpp"
#include "ui/alcedo_main/shortcut_registry.hpp"
#include "ui/qt_test_plugin_paths.hpp"

int main(int argc, char** argv) {
  altraw::ui::test::ConfigureQtPluginPaths(argv[0],
                                           !qEnvironmentVariableIsSet("ALTRAW_TEST_DESKTOP"));
  QApplication app(argc, argv);
  QQuickStyle::setStyle("Basic");
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

namespace altraw::ui::test {
namespace {
class Views : public ApplicationModuleHostTestFixture {
 protected:
  std::unique_ptr<ApplicationModuleHost> host_;
  ExtensionViews*                        views_ = nullptr;
  QStringList                            warnings_;
  QQmlApplicationEngine                  engine_;
  QString                                marker_;
  void                                   SetUp() override {
    ApplicationModuleHostTestFixture::SetUp();
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, PathToQString(temp_dir_));
    QCoreApplication::setOrganizationName("AltRawTests");
    QCoreApplication::setApplicationName("Views");
    marker_ = PathToQString(temp_dir_ / "executed");
  }
  void Install(int count = 1) {
    QList<ExtensionBuild> builds;
    for (int i = 0; i < count; ++i) {
      const auto     id = "org.demo" + QString::number(i);
      ExtensionBuild build{id, {}};
      const auto     dir = PathToQString(temp_dir_) + "/" + id;
      ASSERT_TRUE(QDir().mkpath(dir));
      auto put = [&](QString name, QByteArray bytes) {
        QFile f(dir + "/" + name);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        ASSERT_EQ(f.write(bytes), bytes.size());
        build.files[name] = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
      };
      put("icon.svg",
          R"(<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24"><rect width="24" height="24"/></svg>)");
      put("run.py", "def run(ctx,command,params):\n    open(r'" + marker_.toUtf8() +
                        "','a').write(command+'\\n')\n    return {}\n");
      put("view.json", R"({"controls":[{"id":"group","type":"section","label":"Section","controls":[
 {"id":"tools","type":"grid","label":"Grid","controls":[{"id":"run","type":"button","label":"Run","command":"go"}]}]},
 {"id":"on","type":"switch","label":"On","default":false},
 {"id":"mode","type":"choice","label":"Mode","choices":["A","B"],"default":"A"},
 {"id":"size","type":"slider","label":"Size","min":1,"max":5,"default":2}]})");
      auto manifest =
          QJsonDocument::fromJson(
              R"({"manifest_version":1,"api":1,"version":"1.0.0","entry":"run.py","icon":"icon.svg",
 "commands":[{"id":"go","access":"write","parameters":[{"id":"on","type":"switch","label":"On","default":false}]}],
 "contributes":[{"point":"library.utilities","id":"utility","command":"go"},
 {"point":"menus.items","target":"builtin.library","id":"menu","command":"go"},
 {"point":"menus.items","target":"builtin.file","id":"file","command":"go"},
 {"point":"library.inspector.tabs","id":"tab","temporary":true,"source":"view.json"},
 {"point":"library.utilities","id":"open","open":"tab"},
 {"point":"library.inspector.sections","target":"builtin.album","id":"section","source":"view.json"},
 {"point":"export.image_processors","id":"process","access":"write"},
 {"point":"export.settings.sections","processor":"process","id":"options","source":"view.json"},
 {"point":"settings.pages","id":"page","source":"view.json"},
 {"point":"settings.sections","target":"page","id":"extra","source":"view.json"},
 {"point":"settings.overlays","id":"prefs","source":"view.json"}]})")
              .object();
      manifest["id"] = id;
      if (i) manifest["contributes"] = QJsonArray{};
      put("manifest.json", QJsonDocument(manifest).toJson());
      builds.append(build);
    }
    ApplicationModuleHost::PackageServiceFactories factories;
    factories.extensions = [&] {
      return ExtensionRegistry(QDir(PathToQString(temp_dir_)).canonicalPath(), builds);
    };
    host_                = std::make_unique<ApplicationModuleHost>(
        nullptr, ApplicationModuleHost::LifecycleObserver{}, factories);
    views_ = static_cast<ExtensionViews*>(host_->extension_views());
    for (auto item : views_->Packages())
      ASSERT_TRUE(item.toObject().value("enabled").toBool())
          << QJsonDocument(item.toObject()).toJson().toStdString();
  }
  void Load(QByteArray body) {
    AppTheme::RegisterFonts();
    RegisterShortcutRegistryQmlType();
    QObject::connect(&engine_, &QQmlEngine::warnings, [this](const QList<QQmlError>& errors) {
      for (const auto& e : errors) warnings_ << e.toString();
    });
    engine_.addImportPath(ALCEDO_QT_QML_IMPORT_PATH);
    engine_.rootContext()->setContextProperty("appModules", host_.get());
    engine_.rootContext()->setContextProperty("appTheme", &AppTheme::Instance());
    host_->AttachQmlEngine(&engine_);
    auto path = QUrl::fromLocalFile(QString(ALCEDO_TEST_SRC_DIR) + "/ui/alcedo_main/qml/Views.qml");
    engine_.loadData(
        "import QtQuick\nimport QtQuick.Controls\nimport \".\"\nApplicationWindow { visible:true; "
        "width:960; height:640; " +
            body + " }",
        path);
    ProcessEvents();
    ASSERT_FALSE(engine_.rootObjects().empty()) << warnings_.join('\n').toStdString();
  }
  QQuickItem* Find(QString name, QQuickItem* parent = nullptr) {
    if (!parent) parent = qobject_cast<QQuickWindow*>(engine_.rootObjects().first())->contentItem();
    if (parent->objectName() == name) return parent;
    for (auto* item : parent->childItems())
      if (auto* found = Find(name, item)) return found;
    return nullptr;
  }
};

TEST_F(Views, PreferencesValidateBeforeSaveAndBusyPackagesStayRegistered) {
  Install();
  const auto index = host_->python_runtime()->savedIndex();
  auto       save  = [&](bool enabled, QJsonObject fields) {
    return views_->save({{"org.demo0", enabled}}, {{"org.demo0.prefs", fields}}, index);
  };
  EXPECT_FALSE(save(false, {{"size", 6}}).isEmpty());
  EXPECT_FALSE(save(false, {{"mode", "C"}}).isEmpty());
  EXPECT_FALSE(views_->save({{"org.demo0", false}}, {}, "http://bad").isEmpty());
  EXPECT_TRUE(views_->Preferences().isEmpty());
  QByteArray  source;
  QJsonObject values;
  auto&       registry = host_->extensions();
  ASSERT_TRUE(
      registry.Prepare("org.demo0.go", values, [](auto) { return true; }, source).isEmpty());
  EXPECT_FALSE(save(false, {}).isEmpty());
  EXPECT_FALSE(registry.Entry("org.demo0.process").isEmpty());
  registry.Release("org.demo0");
  ASSERT_TRUE(save(false, {{"size", 4}}).isEmpty());
  EXPECT_TRUE(registry.Entry("org.demo0.process").isEmpty());
  EXPECT_TRUE(registry.Command("org.demo0.go").isEmpty());
  EXPECT_TRUE(views_->Catalog()["settings.overlays/"].toArray().isEmpty());
  EXPECT_TRUE(views_->save({{"org.demo0", true}}, {}, index).isEmpty());
  EXPECT_EQ(views_->Preferences()["org.demo0.prefs"].toObject()["size"], 4);
  EXPECT_EQ(views_->Catalog()["settings.overlays/"].toArray().size(), 1);
  EXPECT_FALSE(QFile::exists(marker_));
  host_.reset();
  Install();
  EXPECT_EQ(views_->Preferences()["org.demo0.prefs"].toObject()["size"], 4);
}

TEST_F(Views, MenuAndUtilityShareLocalWriteWithoutListener) {
  Install();
  ASSERT_NO_FATAL_FAILURE(Load(R"(TopToolbar { width:960; height:48 })"));
  auto* menu = engine_.rootObjects().first()->findChild<QObject*>("fileMenu");
  ASSERT_TRUE(menu);
  EXPECT_EQ(menu->property("count").toInt(), 5);
  automation::AutomationHostSessionOptions options;
  options.host_mode = "gui";
  automation::AutomationHostSession session(host_.get(), options);
  QString                           error;
  ASSERT_TRUE(session.StartLocal(&error));
  EXPECT_TRUE(session.socket_name().isEmpty());
  QSignalSpy errors(views_, &ExtensionViews::failed);
  auto*      owner = host_->agent_control();
  ASSERT_EQ(owner->TryAcquire("other", "other"), AgentControlRefusal::None);
  views_->activate("org.demo0.menu");
  EXPECT_EQ(errors.size(), 1);
  EXPECT_TRUE(owner->Release("other"));
  for (auto id : {"org.demo0.menu", "org.demo0.utility"}) {
    views_->activate(id);
    EXPECT_TRUE(owner->held());
    for (int i = 0; i < 300 && owner->held(); ++i) ProcessEvents(50);
    EXPECT_FALSE(owner->held());
  }
  ASSERT_EQ(errors.size(), 1) << errors.last().first().toString().toStdString();
  QFile file(marker_);
  ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
  EXPECT_EQ(file.readAll(), "go\ngo\n");
}

TEST_F(Views, ExportSectionStaysBetweenHdrAndQueueAndLeavesTheRecipeWhenDisabled) {
  Install();
  ASSERT_NO_FATAL_FAILURE(Load(R"qml(ExportInspectorPanel {
    width:320; height:620; pageActive:true
    readonly property string processors: JSON.stringify(recipeOptions().processors)
  })qml"));
  auto* panel  = Find("exportInspectorPanel");
  auto* hdr    = Find("exportHdrSection");
  auto* queue  = Find("exportQueueSection");
  auto* toggle = Find("exportProcessor_org.demo0.options");
  ASSERT_TRUE(panel && hdr && toggle && queue) << warnings_.join('\n').toStdString();
  auto submitted = [&]() {
    return QJsonDocument::fromJson(panel->property("processors").toByteArray()).array();
  };
  EXPECT_TRUE(submitted().empty());
  ASSERT_TRUE(QMetaObject::invokeMethod(toggle, "toggle"));
  ProcessEvents(200);
  ASSERT_EQ(submitted().size(), 1);
  EXPECT_EQ(submitted().first().toObject()["processor"].toString(), "org.demo0.process");
  auto* form = toggle->parentItem();
  ASSERT_TRUE(Find("adjustmentSlider", form));
  EXPECT_LE(hdr->mapToScene({0, hdr->height()}).y(), form->mapToScene({}).y());
  EXPECT_LE(form->mapToScene({0, form->height()}).y(), queue->mapToScene({}).y());
  EXPECT_TRUE(
      views_->save({{"org.demo0", false}}, {}, host_->python_runtime()->savedIndex()).isEmpty());
  ProcessEvents();
  EXPECT_FALSE(Find("exportProcessor_org.demo0.options"));
  EXPECT_TRUE(submitted().empty());
  EXPECT_FALSE(QFile::exists(marker_));
}

TEST_F(Views, SubmissionValidatesAndRetainsProcessorUntilExportFinishes) {
  Install();
  auto list = views_->Catalog()["export.settings.sections/"].toArray();
  ASSERT_EQ(list.size(), 3);
  EXPECT_EQ(list[0].toObject()["id"], "builtin.hdr");
  EXPECT_EQ(list[2].toObject()["id"], "builtin.queue");
  const auto files = QDir(QString(TEST_IMG_PATH) + "/ci_rawfiles")
                         .entryInfoList(QDir::Files, QDir::Size | QDir::Reversed);
  host_->project()->SetRuntimeAcceleratorPreference(AcceleratorBackendPreference::Vulkan);
  ASSERT_TRUE(CreateTestProject(*host_));
  auto* io = host_->import_export();
  for (auto file : files)
    if (is_supported_file(std::filesystem::path(file.absoluteFilePath().toStdWString()))) {
      io->StartImport({file.absoluteFilePath()});
      break;
    }
  for (int i = 0; i < 600 && io->ImportRunning(); ++i) ProcessEvents();
  ProcessEvents(500);
  auto targets = host_->library()->Thumbnails();
  ASSERT_EQ(targets.size(), 1);
  QVariantMap options{
      {"out_dir", PathToQString(temp_dir_)}, {"resize_mode", "long_edge"}, {"long_edge", 512}};
  auto submit = [&](int size) {
    options["processors"] = QVariantList{QVariantMap{{"section", "org.demo0.options"},
                                                     {"processor", "org.demo0.process"},
                                                     {"values", QVariantMap{{"size", size}}}}};
    return host_->export_recipe()->StartExport(options, targets);
  };
  EXPECT_TRUE(submit(3)["message"].toString().contains("org.demo0.process"));
  int calls                               = 0;
  views_->processors["org.demo0.process"] = [&](const QJsonObject& values) {
    ++calls;
    EXPECT_TRUE(io->ExportInFlight());
    EXPECT_EQ(values["size"], 3);
    EXPECT_EQ(values["on"], false);
    EXPECT_FALSE(host_->extensions().SetEnabled("org.demo0", false));
    return QString{};
  };
  EXPECT_FALSE(submit(7)["started"].toBool());
  QSignalSpy finished(io, &ImportExportHandler::ExportFinished);
  auto       result = submit(3);
  ASSERT_TRUE(result["started"].toBool()) << result["message"].toString().toStdString();
  ASSERT_TRUE(WaitForSignal(finished, 120000));
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(io->ExportFailed(), 0);
  EXPECT_TRUE(host_->extensions().SetEnabled("org.demo0", false));
}

class Pages : public Views, public testing::WithParamInterface<int> {};
INSTANTIATE_TEST_SUITE_P(Installed, Pages, testing::Values(0, 1, 4, 5, 8));
TEST_P(Pages, InstalledPagesAndNativeControlsKeepDraftsWithoutStartingPython) {
  int count = GetParam();
  Install(count);
  ASSERT_NO_FATAL_FAILURE(Load(
      R"(ExtensionSettings { objectName:"settings";width:720; Component.onCompleted:resetPending() })"));
  auto* settings = Find("settings");
  ASSERT_TRUE(settings);
  EXPECT_EQ(settings->property("count").toInt(), (count + 3) / 4);
  if (count) {
    auto* card = Find("extension:org.demo0");
    ASSERT_TRUE(card) << warnings_.join('\n').toStdString();
    EXPECT_TRUE(card->property("artwork").toUrl().toString().startsWith("data:image/svg+xml"));
    EXPECT_GE(card->height() + 1, card->width() * 0.72);
    EXPECT_EQ(views_->Catalog()["settings.sections/org.demo0.page"].toArray().size(), 1);
    if (count > 1) EXPECT_TRUE(Find("extension:org.demo1"));
    if (count == 1) {
      auto* prefs = Find("extensionPreferences:org.demo0");
      ASSERT_TRUE(prefs);
      if (qEnvironmentVariableIsSet("ALTRAW_TEST_DESKTOP"))
        QTest::mouseClick(prefs->window(), Qt::LeftButton, Qt::NoModifier,
                          prefs->mapToScene(prefs->boundingRect().center()).toPoint());
      else
        ASSERT_TRUE(QMetaObject::invokeMethod(prefs, "clicked"));
      ProcessEvents();
      auto* overlay = Find("extensionOverlay");
      ASSERT_TRUE(overlay);
      ASSERT_TRUE(
          QMetaObject::invokeMethod(overlay, "edit", Q_ARG(QVariant, "on"), Q_ARG(QVariant, true)));
      ASSERT_TRUE(QMetaObject::invokeMethod(Find("extensionConfirm"), "clicked"));
      ProcessEvents();
      EXPECT_TRUE(views_->Preferences().isEmpty());
      EXPECT_TRUE(prefs->hasFocus());
      ASSERT_TRUE(QMetaObject::invokeMethod(settings, "applyPending"));
      EXPECT_EQ(views_->Preferences()["org.demo0.prefs"].toObject()["on"], true);
      settings->setProperty("selected", 0);
      ProcessEvents();
      EXPECT_TRUE(Find("adjustmentSlider"));
      EXPECT_TRUE(Find("adjustmentCombo"));
      EXPECT_TRUE(Find("themeSwitch"));
    }
    if (count > 4) {
      ASSERT_TRUE(QMetaObject::invokeMethod(Find("extensionEnabled:org.demo0"), "toggle"));
      settings->setProperty("page", 1);
      ProcessEvents();
      EXPECT_TRUE(Find("extension:org.demo4"));
      EXPECT_FALSE(Find("extension:org.demo0"));
      EXPECT_FALSE(Find("extensionPreferences:org.demo4"));
      settings->setProperty("page", 0);
      ProcessEvents();
      EXPECT_FALSE(Find("extensionEnabled:org.demo0")->property("checked").toBool());
    }
  }
  EXPECT_FALSE(QFile::exists(marker_));
  EXPECT_TRUE(warnings_.isEmpty()) << warnings_.join('\n').toStdString();
}

TEST_F(Views, IndexActionsMatchAtBothWidthsAndClearResultsOnResetAndEdit) {
  Install(0);
  ASSERT_NO_FATAL_FAILURE(Load(R"qml(PythonSettingsPanel {
 objectName:"python";width:680
 runtime:QtObject {
 property string defaultIndex:"https://pypi.org/simple"
 property bool checking:false
 property bool verified:false
 property string error:""
 property string saved:defaultIndex
 function savedIndex(){return saved}
 function saveIndex(value){saved=value;return true}
 function check(){verified=!verified;error=verified?"":"Download failed\nReason"}
 }
 Component.onCompleted:resetPending()
 })qml"));
  auto* panel = Find("python");
  auto* reset = Find("pythonResetIndex");
  auto* check = Find("pythonCheckIndex");
  auto* field = Find("pythonIndexUrl");
  auto* alert = Find("pythonIndexError");
  ASSERT_TRUE(panel && reset && check && field && alert);
  auto icon = [&] { return check->property("iconSrc").toUrl().fileName(); };
  EXPECT_EQ(icon(), "heart-check.svg");
  EXPECT_EQ(reset->property("iconSrc").toUrl().fileName(), "reset.svg");
  QTranslator zh;
  if (qEnvironmentVariableIsSet("ALTRAW_TEST_TRANSLATION"))
    ASSERT_TRUE(zh.load(qEnvironmentVariable("ALTRAW_TEST_TRANSLATION")));
  for (int width : {680, 320}) {
    if (width == 320 && !zh.isEmpty()) {
      QCoreApplication::installTranslator(&zh);
      engine_.retranslate();
    }
    panel->setWidth(width);
    ProcessEvents();
    EXPECT_EQ(reset->size(), check->size());
    EXPECT_EQ(reset->y(), check->y());
    EXPECT_GT(reset->width(), 0);
    EXPECT_LE(field->x() + field->width(), reset->x());
    EXPECT_LE(reset->x() + reset->width(), check->x());
    EXPECT_TRUE(reset->activeFocusOnTab() && check->activeFocusOnTab());
    EXPECT_FALSE(reset->isEnabled());
    field->setProperty("text", QString("https://example.invalid/%1").arg(width));
    EXPECT_EQ(check->property("toolTipText"), check->property("actionName"));
    EXPECT_EQ(check->property("actionName").toString(),
              width == 320 && !zh.isEmpty() ? QString::fromUtf8("保存并检查连接")
                                            : QString("Save and check connectivity"));
    auto click = [&](QQuickItem* button) {
      if (qEnvironmentVariableIsSet("ALTRAW_TEST_DESKTOP")) {
        button->forceActiveFocus();
        QTest::keyClick(button->window(), Qt::Key_Space);
      } else
        EXPECT_TRUE(QMetaObject::invokeMethod(button, "clicked"));
    };
    click(check);
    EXPECT_EQ(icon(), "check.svg");
    click(check);
    EXPECT_EQ(icon(), "close.svg");
    EXPECT_TRUE(alert->isVisible());
    EXPECT_EQ(alert->property("detail").toString(), "Download failed\nReason");
    field->setProperty("text", "https://other.invalid");
    EXPECT_FALSE(alert->isVisible());
    EXPECT_EQ(icon(), "heart-check.svg");
    click(reset);
    EXPECT_FALSE(reset->isEnabled());
    EXPECT_EQ(icon(), "heart-check.svg");
  }
}

TEST_F(Views, TemporaryTabsRestoreTheLastOpenPageAndClearOnProjectChange) {
  Install();
  host_->project()->SetRuntimeAcceleratorPreference(AcceleratorBackendPreference::Vulkan);
  ASSERT_NO_FATAL_FAILURE(Load(R"(InspectorPanel { objectName:"tabs";width:260;height:620 }
 CollectionsRail { x:300; width:48; height:620; maintenanceController:appModules.maintenance })"));
  auto* tabs = Find("tabs");
  ASSERT_TRUE(tabs);
  EXPECT_TRUE(Find("collectionsRailorg.demo0.utility"));
  auto page = [&] { return tabs->property("pageId").toString(); };
  tabs->setProperty("pageId", "builtin.image");
  views_->activate("org.demo0.open");
  EXPECT_EQ(page(), "org.demo0.tab");
  auto close = [&](QString id) {
    EXPECT_TRUE(QMetaObject::invokeMethod(tabs, "closeTab", Q_ARG(QVariant, id)));
  };
  close("org.demo0.tab");
  EXPECT_EQ(page(), "builtin.image");
  views_->activate("org.demo0.open");
  for (bool enabled : {false, true}) {
    ASSERT_TRUE(views_->save({{"org.demo0", enabled}}, {}, host_->python_runtime()->savedIndex())
                    .isEmpty());
    EXPECT_EQ(page(), "builtin.image");
    EXPECT_EQ(tabs->property("tabs").value<QJSValue>().property("length").toInt(), 3);
  }
  auto open = [&] {
    EXPECT_TRUE(QMetaObject::invokeMethod(tabs, "openPhotoshop", Q_ARG(QVariant, QVariantList{})));
  };
  open();
  tabs->setProperty("pageId", "builtin.export");
  close("builtin.photoshop");
  EXPECT_EQ(page(), "builtin.export");
  open();
  ASSERT_TRUE(CreateTestProject(*host_));
  EXPECT_FALSE(tabs->property("handoffOpen").toBool());
  EXPECT_EQ(page(), "builtin.export");
  EXPECT_FALSE(QFile::exists(marker_));
}
}  // namespace
}  // namespace altraw::ui::test
