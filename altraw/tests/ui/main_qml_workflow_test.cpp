//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

/// @file main_qml_workflow_test.cpp
/// @brief Loads the production Main.qml and verifies its real module wiring.

#include <QCoreApplication>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQmlError>
#include <QQmlExtensionPlugin>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QTest>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>
#include <QuickQanava>
#include <algorithm>
#include <filesystem>
#include <sstream>
#include <vector>

#include "app/update_privacy.hpp"
#include "app/update_service.hpp"
#include "ui/album_backend_populated_project_fixture.hpp"
#include "ui/album_backend_test_fixture.hpp"
#include "ui/alcedo_main/album_backend/project_launch_coordinator.hpp"
#include "ui/alcedo_main/app_theme.hpp"
#include "ui/alcedo_main/language_manager.hpp"
#include "ui/alcedo_main/shortcut_registry.hpp"

Q_IMPORT_QML_PLUGIN(QuickQanavaPlugin)

namespace altraw::ui::test {
namespace {

using MainQmlWorkflowTests = ApplicationModuleHostTestFixture;

auto MainQmlUrl() -> QUrl {
  const auto path =
      std::filesystem::path(ALCEDO_TEST_SRC_DIR) / "ui" / "alcedo_main" / "qml" / "Main.qml";
#ifdef _WIN32
  return QUrl::fromLocalFile(QString::fromStdWString(path.wstring()));
#else
  return QUrl::fromLocalFile(QString::fromStdString(path.string()));
#endif
}

// Load the production window with the application modules and the test's QML engine.
auto LoadMainQml(ApplicationModuleHost& host, LanguageManager& language_manager,
                 QQmlApplicationEngine& engine, std::vector<QQmlError>& warnings) -> QObject* {
  engine.addImportPath(QStringLiteral("qrc:/"));
  QuickQanava::initialize(&engine);
  language_manager.AttachEngine(&engine);
  host.AttachQmlEngine(&engine);
  engine.rootContext()->setContextProperty(QStringLiteral("appModules"), &host);
  engine.rootContext()->setContextProperty(QStringLiteral("appTheme"),
                                           &altraw::ui::AppTheme::Instance());
  engine.rootContext()->setContextProperty(QStringLiteral("languageManager"), &language_manager);
  QObject::connect(&engine, &QQmlEngine::warnings,
                   [&warnings](const QList<QQmlError>& emitted) {
                     warnings.insert(warnings.end(), emitted.begin(), emitted.end());
                   });
  engine.load(MainQmlUrl());
  return engine.rootObjects().empty() ? nullptr : engine.rootObjects().front();
}

TEST_F(MainQmlWorkflowTests, InlineErrorShowsPlainDetailsAndClosesThemForAnotherFailure) {
  QQuickStyle::setStyle(QStringLiteral("Basic"));
  QQmlApplicationEngine engine;
  engine.rootContext()->setContextProperty(QStringLiteral("appTheme"), &AppTheme::Instance());
  engine.loadData(R"(
    import QtQuick
    Window {
      visible: true
      width: 240
      height: 320
      AlertBadge { objectName: "notice"; width: parent.width }
    }
  )",
                  MainQmlUrl().resolved(QUrl(QStringLiteral("InlineErrorTest.qml"))));
  ASSERT_FALSE(engine.rootObjects().empty());
  auto* notice = engine.rootObjects().front()->findChild<QObject*>(QStringLiteral("notice"));
  ASSERT_NE(notice, nullptr);
  EXPECT_FALSE(notice->property("visible").toBool());
  notice->setProperty("text", QStringLiteral("AI Denoise failed on tile 2 of 5"));
  const auto detail = QStringLiteral("DirectML <device>\n887A0005").repeated(12);
  notice->setProperty("detail", detail);
  ASSERT_TRUE(notice->property("visible").toBool());
  auto* toggle = notice->findChild<QObject*>(QStringLiteral("viewportRenderAlertDetailsToggle"));
  ASSERT_NE(toggle, nullptr);
  auto* text = notice->findChild<QObject*>(QStringLiteral("errorDetailText"));
  ASSERT_NE(text, nullptr);
  EXPECT_FALSE(text->property("visible").toBool());
  ASSERT_TRUE(QMetaObject::invokeMethod(toggle, "click"));
  EXPECT_TRUE(text->property("visible").toBool());
  EXPECT_EQ(text->property("text").toString(), detail);
  EXPECT_TRUE(text->property("readOnly").toBool());
  EXPECT_TRUE(text->property("selectByMouse").toBool());
  QCoreApplication::processEvents();
  const auto* well = notice->findChild<QQuickItem*>(QStringLiteral("viewportRenderAlertDetail"));
  ASSERT_NE(well, nullptr);
  EXPECT_GT(well->height(), 0);
  EXPECT_GT(text->property("contentHeight").toReal(), well->height());
  notice->setProperty("detail", QStringLiteral("Core ML failed"));
  EXPECT_FALSE(text->property("visible").toBool());
  notice->setProperty("text", QString{});
  EXPECT_FALSE(notice->property("visible").toBool());
}

TEST_F(MainQmlWorkflowTests, InlineExportActionsKeepTheirPositionAndWrapAsAGroup) {
  if (QQuickStyle::name() != QStringLiteral("Basic")) {
    QQuickStyle::setStyle(QStringLiteral("Basic"));
  }
  QQmlApplicationEngine engine;
  engine.rootContext()->setContextProperty(QStringLiteral("appTheme"), &AppTheme::Instance());
  engine.loadData(R"(
    import QtQuick
    Window {
      visible: true
      width: 440
      height: 360
      ExportDenoiseError {
        objectName: "error"
        width: parent.width
        text: "AI Denoise failed"
        detail: "DirectML <device>"
        modelMissing: false
        turnOffEnabled: true
      }
    }
  )",
                  MainQmlUrl().resolved(QUrl(QStringLiteral("InlineExportTest.qml"))));
  ASSERT_FALSE(engine.rootObjects().empty());
  auto* window = qobject_cast<QQuickWindow*>(engine.rootObjects().front());
  ASSERT_NE(window, nullptr);
  auto* row = window->findChild<QQuickItem*>(QStringLiteral("error"));
  ASSERT_NE(row, nullptr);
  auto* toggle = row->findChild<QQuickItem*>(QStringLiteral("exportQueueDetailsToggle"));
  auto* off    = row->findChild<QQuickItem*>(QStringLiteral("exportQueueTurnOffAiDenoiseButton"));
  auto* manage = row->findChild<QQuickItem*>(QStringLiteral("exportQueueManageAiModelsButton"));
  auto* well   = row->findChild<QQuickItem*>(QStringLiteral("viewportRenderAlertDetail"));
  ASSERT_NE(toggle, nullptr);
  ASSERT_NE(off, nullptr);
  ASSERT_NE(manage, nullptr);
  ASSERT_NE(well, nullptr);
  const auto position = [row](QQuickItem* item) { return item->mapToItem(row, QPointF{}); };
  const auto right    = [&](QQuickItem* item) { return position(item).x() + item->width(); };
  ASSERT_TRUE(QTest::qWaitFor([&] { return off->isVisible() && right(off) == row->width(); }));
  EXPECT_FALSE(manage->isVisible());
  EXPECT_EQ(toggle->height(), 24);
  EXPECT_EQ(off->height(), 24);
  EXPECT_EQ(position(toggle).y(), position(off).y());
  EXPECT_EQ(right(off), row->width());
  const auto before = position(off);
  ASSERT_TRUE(QMetaObject::invokeMethod(toggle, "click"));
  ASSERT_TRUE(QTest::qWaitFor(
      [&] { return well->isVisible() && position(well).y() >= before.y() + off->height(); }));
  EXPECT_EQ(position(off), before);

  row->setProperty("detail", QStringLiteral("A model is missing"));
  row->setProperty("modelMissing", true);
  row->setProperty("turnOffEnabled", false);
  ASSERT_TRUE(QTest::qWaitFor([&] { return manage->isVisible() && manage->width() > 0; }));
  EXPECT_FALSE(well->isVisible());
  EXPECT_FALSE(off->isEnabled());
  const auto indent = position(toggle).x();
  window->setWidth(qCeil(indent + manage->width() + off->width()) + AppTheme::Instance().spaceSm());
  ASSERT_TRUE(QTest::qWaitFor([&] { return position(manage).y() > position(toggle).y(); }));
  EXPECT_EQ(position(manage).y(), position(off).y());
  EXPECT_LE(right(manage), position(off).x());
  EXPECT_EQ(right(off), row->width());

  window->setWidth(qCeil(indent + std::max(manage->width(), off->width())) +
                   AppTheme::Instance().spaceSm());
  ASSERT_TRUE(QTest::qWaitFor([&] { return position(off).y() > position(manage).y(); }));
  EXPECT_EQ(right(manage), row->width());
  EXPECT_EQ(right(off), row->width());
  row->setProperty("detail", QString{});
  EXPECT_FALSE(toggle->isVisible());
  row->setProperty("turnOffEnabled", true);
  QSignalSpy turn_off(row, SIGNAL(turnOffRequested()));
  QSignalSpy show_models(row, SIGNAL(manageRequested()));
  ASSERT_TRUE(QMetaObject::invokeMethod(off, "click"));
  ASSERT_TRUE(QMetaObject::invokeMethod(manage, "click"));
  EXPECT_EQ(turn_off.count(), 1);
  EXPECT_EQ(show_models.count(), 1);
}

TEST_F(MainQmlWorkflowTests, BasicStyleProductionWindowLoadsLibraryAndFileDropArea) {
  ASSERT_TRUE(QCoreApplication::instance());
  AppTheme::RegisterFonts();
  QQuickStyle::setStyle(QStringLiteral("Basic"));

  ApplicationModuleHost host;
  ASSERT_TRUE(CreateTestProject(host));
  LanguageManager language_manager(QCoreApplication::instance());
  QQmlApplicationEngine engine;
  std::vector<QQmlError> warnings;
  auto* root = LoadMainQml(host, language_manager, engine, warnings);
  std::ostringstream errors;
  for (const auto& warning : warnings) {
    errors << warning.toString().toStdString() << '\n';
  }
  ASSERT_NE(root, nullptr) << errors.str();
  auto* window = qobject_cast<QQuickWindow*>(root);
  ASSERT_NE(window, nullptr);
  EXPECT_NE(root->findChild<QObject*>(QStringLiteral("libraryWorkspace")), nullptr);
  EXPECT_NE(root->findChild<QObject*>(QStringLiteral("libraryGridFileDropArea")), nullptr);
  window->close();
}

TEST_F(MainQmlWorkflowTests, ProjectLaunchUsesOnlyTheLibraryGridAndRestoresItOnFailure) {
  AppTheme::RegisterFonts();
  QQuickStyle::setStyle(QStringLiteral("Basic"));
  ApplicationModuleHost host;
  ASSERT_TRUE(CreateTestProject(host));
  LanguageManager        language_manager(QCoreApplication::instance());
  std::vector<QQmlError> warnings;
  QQmlApplicationEngine  engine;
  auto*                  window = LoadMainQml(host, language_manager, engine, warnings);
  ASSERT_NE(window, nullptr);
  auto* grid    = window->findChild<QQuickItem*>("libraryLoadingGrid");
  auto* content = window->findChild<QQuickItem*>("libraryContentViewLoader");
  auto* empty   = window->findChild<QQuickItem*>("libraryEmptyState");
  auto* mark    = window->findChild<QQuickItem*>("libraryLoadingMark");
  ASSERT_NE(grid, nullptr);
  ASSERT_NE(content, nullptr);
  ASSERT_NE(empty, nullptr);
  ASSERT_NE(mark, nullptr);
  ASSERT_TRUE(WaitForLibraryQuery(host));
  EXPECT_FALSE(grid->isVisible());
  auto*      launch = host.project_launch();
  QSignalSpy finished(launch, &ProjectLaunchCoordinator::LaunchRequestFinished);
  ASSERT_TRUE(launch->BeginOpen(PathToQString(temp_dir_ / "missing.alcd")));
  EXPECT_TRUE(grid->isVisible());
  EXPECT_EQ(grid->parentItem(), content->parentItem());
  EXPECT_FALSE(content->isVisible());
  EXPECT_FALSE(empty->isVisible());
  EXPECT_FALSE(mark->isVisible());
  ASSERT_TRUE(WaitForSignal(finished));
  EXPECT_FALSE(finished.front().front().toBool());
  EXPECT_FALSE(grid->isVisible());
  EXPECT_TRUE(content->isVisible());
  EXPECT_TRUE(empty->isVisible());

  const auto populated = CreatePopulatedPackedProject(temp_dir_);
  ASSERT_TRUE(populated.has_value());
  QSignalSpy changed(host.project(), &ProjectModule::ProjectChanged);
  ASSERT_TRUE(launch->BeginOpen(PathToQString(populated->packed_path_)));
  EXPECT_TRUE(grid->isVisible());
  EXPECT_FALSE(empty->isVisible());
  ASSERT_TRUE(WaitForSignal(changed, 15000));
  ASSERT_TRUE(WaitForLibraryQuery(host));
  EXPECT_FALSE(grid->isVisible());
  EXPECT_FALSE(empty->isVisible());
  EXPECT_TRUE(content->isVisible());
  EXPECT_TRUE(content->property("active").toBool());
  EXPECT_DOUBLE_EQ(content->opacity(), 1.0);

  // If the next open fails, the existing page must return without recreating its view.
  auto* page = content->property("item").value<QObject*>();
  ASSERT_NE(page, nullptr);
  finished.clear();
  ASSERT_TRUE(launch->BeginOpen(PathToQString(temp_dir_ / "missing.alcd")));
  EXPECT_TRUE(grid->isVisible());
  EXPECT_FALSE(content->isVisible());
  EXPECT_FALSE(mark->isVisible());
  ASSERT_TRUE(WaitForSignal(finished));
  EXPECT_FALSE(grid->isVisible());
  EXPECT_TRUE(content->isVisible());
  EXPECT_EQ(content->property("item").value<QObject*>(), page);
}

void ExpectNoUpdateWarnings(const std::vector<QQmlError>& warnings) {
  for (const auto& warning : warnings) {
    const auto source = warning.url().fileName();
    if (source.startsWith("Update") || source == "PrivacyNoticeDialog.qml" ||
        source == "Main.qml" || source == "AppDialogs.qml" || source == "SettingDialog.qml") {
      ADD_FAILURE() << warning.toString().toStdString();
    }
  }
}

TEST_F(MainQmlWorkflowTests, PrivacyNoticeReturnsToTheUnansweredChoicesBeforeWelcome) {
  AppTheme::RegisterFonts();
  QQuickStyle::setStyle(QStringLiteral("Basic"));
  QSettings::setDefaultFormat(QSettings::IniFormat);
  QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, PathToQString(temp_dir_));
  QCoreApplication::setOrganizationName(QStringLiteral("AlcedoTests"));
  QCoreApplication::setApplicationName(PathToQString(temp_dir_.filename()));
  ApplicationModuleHost host;
  auto*                 privacy = host.updates()->privacy();
  privacy->Start();
  ASSERT_TRUE(privacy->needs_choice());

  LanguageManager        language_manager(QCoreApplication::instance());
  std::vector<QQmlError> warnings;
  QQmlApplicationEngine  engine;
  auto*                  root = LoadMainQml(host, language_manager, engine, warnings);
  ASSERT_NE(root, nullptr) << (warnings.empty() ? "" : warnings.front().toString().toStdString());
  ProcessEvents(150);
  auto* choices = root->findChild<QObject*>("updatePrivacyDialog");
  auto* welcome = root->findChild<QObject*>("welcomeDialog");
  ASSERT_NE(choices, nullptr);
  ASSERT_NE(welcome, nullptr);
  ASSERT_TRUE(choices->property("visible").toBool());
  EXPECT_FALSE(welcome->property("visible").toBool());
  for (auto name : {"automaticUpdateChecks", "participateInUsageStatistics"}) {
    auto* toggle = choices->findChild<QQuickItem*>(name);
    ASSERT_NE(toggle, nullptr);
    EXPECT_FALSE(toggle->property("checked").toBool());
  }
  auto* stats = choices->findChild<QQuickItem*>("participateInUsageStatistics");
  ASSERT_TRUE(QMetaObject::invokeMethod(stats, "toggle"));
  EXPECT_TRUE(stats->property("checked").toBool());
  EXPECT_FALSE(privacy->usage_statistics());
  auto* read   = choices->findChild<QQuickItem*>("readPrivacyNotice");
  auto* notice = choices->findChild<QObject*>("privacyNotice");
  ASSERT_NE(read, nullptr);
  ASSERT_NE(notice, nullptr);
  ASSERT_TRUE(QMetaObject::invokeMethod(read, "clicked"));
  ProcessEvents(100);
  ASSERT_TRUE(notice->property("visible").toBool());
  ASSERT_TRUE(QMetaObject::invokeMethod(notice, "close"));
  ProcessEvents(100);
  EXPECT_TRUE(stats->property("checked").toBool());
  EXPECT_TRUE(choices->property("visible").toBool());
  EXPECT_FALSE(welcome->property("visible").toBool());
  ASSERT_TRUE(QMetaObject::invokeMethod(choices, "reject"));
  ProcessEvents(250);
  EXPECT_TRUE(privacy->needs_choice());
  EXPECT_FALSE(privacy->usage_statistics());
  EXPECT_TRUE(welcome->property("visible").toBool());
  ExpectNoUpdateWarnings(warnings);
}

TEST_F(MainQmlWorkflowTests, LongLocalizedReleaseNotesExpandAndResetForAnotherLanguage) {
  AppTheme::RegisterFonts();
  QQuickStyle::setStyle(QStringLiteral("Basic"));
  ApplicationModuleHost host;
  ASSERT_TRUE(CreateTestProject(host));
  LanguageManager        language_manager(QCoreApplication::instance());
  std::vector<QQmlError> warnings;
  QQmlApplicationEngine  engine;
  auto*                  root = LoadMainQml(host, language_manager, engine, warnings);
  ASSERT_NE(root, nullptr);
  ASSERT_TRUE(QMetaObject::invokeMethod(root, "openSettingsDialog", Q_ARG(QVariant, QVariant(6))));
  ProcessEvents(100);
  auto* card = root->findChild<QQuickItem*>("updatesNotice");
  ASSERT_NE(card, nullptr);
  const QString     long_notes = QStringLiteral("First line\n").repeated(12) + "Last line";
  const QVariantMap offer{{"enabled", true},
                          {"offerAvailable", true},
                          {"installAllowed", true},
                          {"unchecked", false},
                          {"checking", false},
                          {"downloading", false},
                          {"downloadReady", false},
                          {"installing", false},
                          {"hasError", false},
                          {"currentVersion", "1"},
                          {"availableVersion", "2"},
                          {"errorText", ""},
                          {"statusText", ""},
                          {"progress", 0},
                          {"downloadedBytesText", ""},
                          {"downloadSpeedText", ""},
                          {"downloadEtaText", ""},
                          {"changelogs", QVariantMap{{"en", long_notes}, {"zh-CN", "Short"}}}};
  card->setProperty("effectiveLanguageCode", "en");
  ASSERT_TRUE(card->setProperty("updates", offer));
  ProcessEvents(150);
  auto* toggle = card->findChild<QQuickItem*>("toggleReleaseNotes");
  auto* notes  = card->findChild<QQuickItem*>("updatesChangelogLabel");
  ASSERT_NE(toggle, nullptr);
  ASSERT_NE(notes, nullptr);
  ASSERT_TRUE(toggle->isVisible());
  EXPECT_EQ(notes->property("text").toString(), long_notes);
  const auto collapsed = card->height();
  ASSERT_TRUE(QMetaObject::invokeMethod(toggle, "clicked"));
  ProcessEvents(100);
  EXPECT_GT(card->height(), collapsed);
  card->setProperty("effectiveLanguageCode", "zh-CN");
  ProcessEvents(100);
  EXPECT_EQ(notes->property("text").toString(), "Short");
  EXPECT_FALSE(toggle->isVisible());
  EXPECT_FALSE(card->property("notesExpanded").toBool());
  ExpectNoUpdateWarnings(warnings);
}

TEST_F(MainQmlWorkflowTests, SettingsDoneDoesNotOverwriteCommittedShortcutChanges) {
  ASSERT_TRUE(QCoreApplication::instance());
  // The capture field writes through the registry into QSettings; isolate the
  // store before any module touches it.
  QSettings::setDefaultFormat(QSettings::IniFormat);
  QSettings::setPath(QSettings::IniFormat, QSettings::UserScope,
                     PathToQString(temp_dir_ / "settings"));
  QCoreApplication::setOrganizationName(QStringLiteral("AlcedoTests"));
  QCoreApplication::setApplicationName(QStringLiteral("MainQmlWorkflowTest"));
  altraw::ui::AppTheme::RegisterFonts();

  ApplicationModuleHost host;
  ASSERT_TRUE(CreateTestProject(host));
  altraw::ui::LanguageManager language_manager(QCoreApplication::instance());
  altraw::ui::AppTheme::SetEffectiveLanguageCode(language_manager.EffectiveLanguageCode());
  QQuickStyle::setStyle(QStringLiteral("Material"));

  QQmlApplicationEngine  engine;
  std::vector<QQmlError> qml_warnings;
  QObject*               root = LoadMainQml(host, language_manager, engine, qml_warnings);
  ASSERT_NE(root, nullptr) << (qml_warnings.empty()
                                   ? std::string{}
                                   : qml_warnings.front().toString().toStdString());
  auto* window = qobject_cast<QQuickWindow*>(root);
  ASSERT_NE(window, nullptr);

  auto* registry =
      engine.singletonInstance<ShortcutRegistry*>(QStringLiteral("Alcedo.Main"),
                                                  QStringLiteral("ShortcutRegistry"));
  ASSERT_NE(registry, nullptr);

  ASSERT_TRUE(QMetaObject::invokeMethod(root, "openSettingsDialog", Q_ARG(QVariant, QVariant(7))));
  ProcessEvents(100);
  auto* settings = root->findChild<QObject*>(QStringLiteral("settingsDialog"));
  ASSERT_NE(settings, nullptr);
  ASSERT_TRUE(settings->property("visible").toBool());
  EXPECT_EQ(settings->property("currentCategory").toInt(), 7);

  // Commit a real capture through the production field.
  auto* field =
      settings->findChild<QQuickItem*>(QStringLiteral("shortcutCaptureField:library.selectAll"));
  ASSERT_NE(field, nullptr);
  QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                    field->mapToScene(QPointF(field->width() * 0.5, field->height() * 0.5))
                        .toPoint());
  ProcessEvents(50);
  ASSERT_TRUE(field->property("capturing").toBool());
  QTest::keyClick(window, Qt::Key_K, Qt::ControlModifier);
  QTest::keyClick(window, Qt::Key_Return);
  ProcessEvents(50);
  ASSERT_EQ(registry->keySequenceTexts(QStringLiteral("library.selectAll")),
            QStringList{QStringLiteral("Ctrl+K")});

  // Done applies the dialog's own pending values and closes; the committed
  // binding is untouched — the dialog never staged a second shortcut set.
  ASSERT_TRUE(QMetaObject::invokeMethod(settings, "applySettings"));
  ProcessEvents(100);
  EXPECT_FALSE(settings->property("visible").toBool());
  EXPECT_EQ(registry->keySequenceTexts(QStringLiteral("library.selectAll")),
            QStringList{QStringLiteral("Ctrl+K")});
  EXPECT_EQ(field->property("displayText").toString(),
            registry->shortcutText(QStringLiteral("library.selectAll")));

  const auto restored = registry->restoreDefault(QStringLiteral("library.selectAll"));
  EXPECT_TRUE(restored.value(QStringLiteral("succeeded")).toBool());
}

// Issue 1140: a modal dialog blocks every press outside itself. The drawn
// caption buttons live in a layer above every popup, so the window controls
// stay usable while Settings is open, and the toolbar under it stays blocked.
TEST_F(MainQmlWorkflowTests, CaptionButtonsStayUsableWhileSettingsIsOpen) {
  ASSERT_TRUE(QCoreApplication::instance());
  altraw::ui::AppTheme::RegisterFonts();

  ApplicationModuleHost host;
  ASSERT_TRUE(CreateTestProject(host));
  altraw::ui::LanguageManager language_manager(QCoreApplication::instance());
  altraw::ui::AppTheme::SetEffectiveLanguageCode(language_manager.EffectiveLanguageCode());
  QQuickStyle::setStyle(QStringLiteral("Material"));

  QQmlApplicationEngine  engine;
  std::vector<QQmlError> qml_warnings;
  QObject*               root = LoadMainQml(host, language_manager, engine, qml_warnings);
  ASSERT_NE(root, nullptr) << (qml_warnings.empty()
                                   ? std::string{}
                                   : qml_warnings.front().toString().toStdString());
  auto* window = qobject_cast<QQuickWindow*>(root);
  ASSERT_NE(window, nullptr);
  if (root->property("nativeTrafficLightsEnabled").toBool()) {
    GTEST_SKIP() << "macOS keeps the system traffic lights";
  }

  ASSERT_TRUE(QMetaObject::invokeMethod(root, "openSettingsDialog", Q_ARG(QVariant, QVariant(0))));
  ProcessEvents(150);
  auto* settings = root->findChild<QObject*>(QStringLiteral("settingsDialog"));
  ASSERT_NE(settings, nullptr);
  ASSERT_TRUE(settings->property("opened").toBool());

  auto* sidebar_toggle = root->findChild<QQuickItem*>(QStringLiteral("collectionsSidebarToggle"));
  ASSERT_NE(sidebar_toggle, nullptr);
  const bool sidebar_expanded = root->property("collectionsSidebarExpanded").toBool();
  QTest::mouseClick(
      window, Qt::LeftButton, Qt::NoModifier,
      sidebar_toggle
          ->mapToScene(QPointF(sidebar_toggle->width() * 0.5, sidebar_toggle->height() * 0.5))
          .toPoint());
  ProcessEvents(50);
  EXPECT_EQ(root->property("collectionsSidebarExpanded").toBool(), sidebar_expanded);

  auto* maximize = root->findChild<QQuickItem*>(QStringLiteral("windowCaptionMaximize"));
  ASSERT_NE(maximize, nullptr);
  ASSERT_TRUE(maximize->isVisible());
  const bool was_maximized = root->property("windowMaximized").toBool();
  QTest::mouseClick(
      window, Qt::LeftButton, Qt::NoModifier,
      maximize->mapToScene(QPointF(maximize->width() * 0.5, maximize->height() * 0.5)).toPoint());
  for (int i = 0; i < 20 && root->property("windowMaximized").toBool() == was_maximized; ++i) {
    ProcessEvents(100);
  }
  EXPECT_NE(root->property("windowMaximized").toBool(), was_maximized);
  EXPECT_TRUE(settings->property("opened").toBool());
}

TEST_F(MainQmlWorkflowTests, TextInputAndCapturePriorityPreventProductCommandActivation) {
  ASSERT_TRUE(QCoreApplication::instance());
  QSettings::setDefaultFormat(QSettings::IniFormat);
  QSettings::setPath(QSettings::IniFormat, QSettings::UserScope,
                     PathToQString(temp_dir_ / "settings"));
  QCoreApplication::setOrganizationName(QStringLiteral("AlcedoTests"));
  QCoreApplication::setApplicationName(QStringLiteral("MainQmlWorkflowTest"));
  altraw::ui::AppTheme::RegisterFonts();

  ApplicationModuleHost host;
  ASSERT_TRUE(CreateTestProject(host));
  altraw::ui::LanguageManager language_manager(QCoreApplication::instance());
  altraw::ui::AppTheme::SetEffectiveLanguageCode(language_manager.EffectiveLanguageCode());
  QQuickStyle::setStyle(QStringLiteral("Material"));

  QQmlApplicationEngine  engine;
  std::vector<QQmlError> qml_warnings;
  QObject*               root = LoadMainQml(host, language_manager, engine, qml_warnings);
  ASSERT_NE(root, nullptr) << (qml_warnings.empty()
                                   ? std::string{}
                                   : qml_warnings.front().toString().toStdString());
  auto* window = qobject_cast<QQuickWindow*>(root);
  ASSERT_NE(window, nullptr);

  auto* select_all =
      root->findChild<QQuickItem*>(QStringLiteral("librarySelectAllShortcut"));
  ASSERT_NE(select_all, nullptr);
  QSignalSpy activated_spy(select_all, SIGNAL(activated()));
  ASSERT_TRUE(activated_spy.isValid());

  // Editable text input keeps its native Ctrl+A while the product shortcut
  // stays suppressed — no select-all fires on the library surface.
  auto* search_dialog = root->findChild<QObject*>(QStringLiteral("globalSearchDialog"));
  ASSERT_NE(search_dialog, nullptr);
  ASSERT_TRUE(QMetaObject::invokeMethod(search_dialog, "open"));
  ProcessEvents(100);
  auto* search_field = root->findChild<QQuickItem*>(QStringLiteral("globalSearchField"));
  ASSERT_NE(search_field, nullptr);
  search_field->setProperty("text", QStringLiteral("album cover"));
  search_field->forceActiveFocus();
  ProcessEvents(50);
  EXPECT_FALSE(select_all->property("shortcutEnabled").toBool());
  QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
  ProcessEvents(50);
  EXPECT_EQ(activated_spy.count(), 0);
  EXPECT_EQ(search_field->property("selectedText").toString(),
            QStringLiteral("album cover"));
  ASSERT_TRUE(QMetaObject::invokeMethod(search_dialog, "close"));
  ProcessEvents(100);

  // An active capture row owns the same chord: Ctrl+A becomes the pending
  // candidate instead of activating the library command.
  ASSERT_TRUE(QMetaObject::invokeMethod(root, "openSettingsDialog", Q_ARG(QVariant, QVariant(7))));
  ProcessEvents(100);
  auto* settings = root->findChild<QObject*>(QStringLiteral("settingsDialog"));
  ASSERT_NE(settings, nullptr);
  auto* field =
      settings->findChild<QQuickItem*>(QStringLiteral("shortcutCaptureField:library.selectAll"));
  ASSERT_NE(field, nullptr);
  QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                    field->mapToScene(QPointF(field->width() * 0.5, field->height() * 0.5))
                        .toPoint());
  ProcessEvents(50);
  ASSERT_TRUE(field->property("capturing").toBool());
  QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
  ProcessEvents(50);
  EXPECT_EQ(activated_spy.count(), 0);
  EXPECT_EQ(field->property("captureState").toString(), QStringLiteral("candidate"));
  EXPECT_EQ(field->property("displayText").toString(),
            QStringLiteral("Ctrl+A"));

  // Tab cancels the candidate; the live binding is unchanged.
  QTest::keyClick(window, Qt::Key_Tab);
  ProcessEvents(50);
  auto* registry =
      engine.singletonInstance<ShortcutRegistry*>(QStringLiteral("Alcedo.Main"),
                                                  QStringLiteral("ShortcutRegistry"));
  ASSERT_NE(registry, nullptr);
  EXPECT_EQ(registry->keySequenceTexts(QStringLiteral("library.selectAll")),
            QStringList{QStringLiteral("Ctrl+A")});
  ASSERT_TRUE(QMetaObject::invokeMethod(settings, "close"));
}

// A Connections handler onFoo reaches only a signal named foo. A handler that names no signal of
// its target never runs, as the application close handlers did: the close owner finished and the
// window stayed open behind the save dialog.
TEST_F(MainQmlWorkflowTests, ConnectionsHandlersReachOwnerSignalsAndApplicationCloseClosesWindow) {
  ASSERT_TRUE(QCoreApplication::instance());
  QSettings::setDefaultFormat(QSettings::IniFormat);
  QSettings::setPath(QSettings::IniFormat, QSettings::UserScope,
                     PathToQString(temp_dir_ / "settings"));
  QCoreApplication::setOrganizationName(QStringLiteral("AlcedoTests"));
  QCoreApplication::setApplicationName(QStringLiteral("MainQmlWorkflowTest"));
  altraw::ui::AppTheme::RegisterFonts();

  ApplicationModuleHost host;
  ASSERT_TRUE(CreateTestProject(host));
  altraw::ui::LanguageManager language_manager(QCoreApplication::instance());
  altraw::ui::AppTheme::SetEffectiveLanguageCode(language_manager.EffectiveLanguageCode());
  QQuickStyle::setStyle(QStringLiteral("Material"));

  QQmlApplicationEngine  engine;
  std::vector<QQmlError> qml_warnings;
  QObject*               root = LoadMainQml(host, language_manager, engine, qml_warnings);
  ASSERT_NE(root, nullptr) << (qml_warnings.empty()
                                   ? std::string{}
                                   : qml_warnings.front().toString().toStdString());
  auto* window = qobject_cast<QQuickWindow*>(root);
  ASSERT_NE(window, nullptr);
  ProcessEvents(100);

  for (const auto& warning : qml_warnings) {
    EXPECT_FALSE(warning.description().contains(QStringLiteral("no signal of the target matches")))
        << warning.toString().toStdString();
  }

  // The window closes in this test; the test process keeps running.
  const bool quit_on_last_window_closed = QGuiApplication::quitOnLastWindowClosed();
  QGuiApplication::setQuitOnLastWindowClosed(false);
  ASSERT_TRUE(window->isVisible());
  // No editor image is open, so the persist wait finishes at once and Main.qml closes the window.
  ASSERT_FALSE(host.application_close()->CloseNeedsConfirmation());
  host.application_close()->BeginPersistWait();
  ProcessEvents(100);
  EXPECT_FALSE(host.application_close()->waiting());
  EXPECT_FALSE(window->isVisible());
  QGuiApplication::setQuitOnLastWindowClosed(quit_on_last_window_closed);
}

// The export panel reads its defaults, checks, bit depths, and queue from the C++ owners
// (ExportRecipeBuilder, ExportQueue) and shows the same values as before the move.
TEST_F(MainQmlWorkflowTests, ExportPanelUsesRecipeDefaultsChecksAndQueue) {
  ASSERT_TRUE(QCoreApplication::instance());
  QSettings::setDefaultFormat(QSettings::IniFormat);
  QSettings::setPath(QSettings::IniFormat, QSettings::UserScope,
                     PathToQString(temp_dir_ / "settings"));
  QCoreApplication::setOrganizationName(QStringLiteral("AlcedoTests"));
  QCoreApplication::setApplicationName(QStringLiteral("MainQmlWorkflowTest"));
  altraw::ui::AppTheme::RegisterFonts();

  ApplicationModuleHost host;
  ASSERT_TRUE(CreateTestProject(host));
  altraw::ui::LanguageManager language_manager(QCoreApplication::instance());
  altraw::ui::AppTheme::SetEffectiveLanguageCode(language_manager.EffectiveLanguageCode());
  QQuickStyle::setStyle(QStringLiteral("Material"));

  QQmlApplicationEngine  engine;
  std::vector<QQmlError> qml_warnings;
  QObject*               root = LoadMainQml(host, language_manager, engine, qml_warnings);
  ASSERT_NE(root, nullptr) << (qml_warnings.empty()
                                   ? std::string{}
                                   : qml_warnings.front().toString().toStdString());
  ProcessEvents(100);
  auto* panel = root->findChild<QObject*>(QStringLiteral("exportInspectorPanel"));
  ASSERT_NE(panel, nullptr);

  // The previous panel defaults.
  EXPECT_EQ(panel->property("sdrFormat").toString(), QStringLiteral("JPEG"));
  EXPECT_EQ(panel->property("sdrBitDepth").toInt(), 8);
  EXPECT_EQ(panel->property("tiffCompression").toString(), QStringLiteral("NONE"));
  EXPECT_EQ(panel->property("sdrResizeMode").toString(), QStringLiteral("original"));
  EXPECT_EQ(panel->property("sdrMaxSideText").toString(), QStringLiteral("2048"));
  EXPECT_EQ(panel->property("physicalWidthText").toString(), QStringLiteral("210"));
  EXPECT_EQ(panel->property("physicalHeightText").toString(), QStringLiteral("297"));
  EXPECT_EQ(panel->property("physicalUnit").toString(), QStringLiteral("mm"));
  EXPECT_EQ(panel->property("dpiText").toString(), QStringLiteral("300"));
  EXPECT_FALSE(panel->property("subfolderEnabled").toBool());
  EXPECT_TRUE(panel->property("includeMetadata").toBool());
  EXPECT_TRUE(panel->property("embedIccProfile").toBool());
  EXPECT_TRUE(panel->property("ultraHdrDitherEnabled").toBool());
  EXPECT_TRUE(panel->property("includeGps").toBool());
  EXPECT_EQ(panel->property("ultraHdrMaxSideText").toString(), QStringLiteral("8192"));
  EXPECT_TRUE(panel->property("settingsValid").toBool());

  // The default options are the Standard preset; a preset sets the panel values.
  auto* preset_picker = root->findChild<QObject*>(QStringLiteral("exportPresetPicker"));
  ASSERT_NE(preset_picker, nullptr);
  EXPECT_EQ(preset_picker->property("activePresetId").toString(),
            QStringLiteral("builtin:standard"));
  ASSERT_TRUE(QMetaObject::invokeMethod(preset_picker, "selectPreset",
                                        Q_ARG(QVariant, QStringLiteral("builtin:web"))));
  ProcessEvents(20);
  EXPECT_EQ(panel->property("sdrResizeMode").toString(), QStringLiteral("long_edge"));
  EXPECT_EQ(panel->property("sdrMaxSideText").toString(), QStringLiteral("2048"));
  EXPECT_FALSE(panel->property("includeGps").toBool());
  EXPECT_EQ(panel->property("ultraHdrMaxSideText").toString(), QStringLiteral("2048"));
  EXPECT_EQ(preset_picker->property("activePresetId").toString(), QStringLiteral("builtin:web"));
  ASSERT_TRUE(QMetaObject::invokeMethod(preset_picker, "selectPreset",
                                        Q_ARG(QVariant, QStringLiteral("builtin:standard"))));
  ProcessEvents(20);
  EXPECT_EQ(panel->property("sdrResizeMode").toString(), QStringLiteral("original"));
  EXPECT_TRUE(panel->property("includeGps").toBool());

  // The size check follows the selected resize mode.
  ASSERT_TRUE(panel->setProperty("sdrResizeMode", QStringLiteral("long_edge")));
  ASSERT_TRUE(panel->setProperty("sdrMaxSideText", QStringLiteral("100")));
  EXPECT_FALSE(panel->property("settingsValid").toBool());
  ASSERT_TRUE(panel->setProperty("sdrMaxSideText", QStringLiteral("512")));
  EXPECT_TRUE(panel->property("settingsValid").toBool());
  ASSERT_TRUE(panel->setProperty("sdrResizeMode", QStringLiteral("print")));
  ASSERT_TRUE(panel->setProperty("dpiText", QStringLiteral("0")));
  EXPECT_FALSE(panel->property("settingsValid").toBool());
  ASSERT_TRUE(panel->setProperty("dpiText", QStringLiteral("300")));
  EXPECT_TRUE(panel->property("settingsValid").toBool());

  // A format change keeps a bit depth that the format allows.
  ASSERT_TRUE(panel->setProperty("sdrFormat", QStringLiteral("EXR")));
  ProcessEvents(20);
  EXPECT_EQ(panel->property("sdrBitDepth").toInt(), 16);
  const QVariantList depths = panel->property("bitDepthEntries").toList();
  ASSERT_EQ(depths.size(), 3);
  EXPECT_FALSE(depths[0].toMap().value(QStringLiteral("enabled")).toBool());
  EXPECT_TRUE(depths[1].toMap().value(QStringLiteral("enabled")).toBool());
  EXPECT_TRUE(depths[2].toMap().value(QStringLiteral("enabled")).toBool());
  ASSERT_TRUE(panel->setProperty("sdrFormat", QStringLiteral("JPEG")));
  ProcessEvents(20);
  EXPECT_EQ(panel->property("sdrBitDepth").toInt(), 8);

  // The panel shows the C++ queue: one row for each element, cleared from the panel.
  host.export_queue()->AddTargets(QVariantList{
      QVariantMap{{"elementId", 4u}, {"imageId", 40u}, {"fileName", QStringLiteral("b.arw")}},
      QVariantMap{{"elementId", 5u}, {"imageId", 50u}, {"fileName", QStringLiteral("a.arw")}},
      QVariantMap{{"elementId", 4u}, {"imageId", 41u}, {"fileName", QStringLiteral("c.arw")}}});
  ProcessEvents(20);
  EXPECT_EQ(panel->property("exportQueueCount").toInt(), 2);
  const QVariantList rows = panel->property("visibleExportRows").toList();
  ASSERT_EQ(rows.size(), 2);
  EXPECT_EQ(rows[0].toMap().value(QStringLiteral("label")).toString(), QStringLiteral("a.arw"));
  EXPECT_EQ(rows[1].toMap().value(QStringLiteral("label")).toString(), QStringLiteral("c.arw"));
  ASSERT_TRUE(QMetaObject::invokeMethod(panel, "clearQueue"));
  EXPECT_EQ(panel->property("exportQueueCount").toInt(), 0);

  for (const auto& warning : qml_warnings) {
    const QString text = warning.toString();
    EXPECT_FALSE(text.contains(QStringLiteral("ExportInspectorPanel")) ||
                 text.contains(QStringLiteral("ExportNamingEditor")) ||
                 text.contains(QStringLiteral("ExportPresetPicker")) ||
                 text.contains(QStringLiteral("ShellSignals")) ||
                 text.contains(QStringLiteral("exportQueue")))
        << text.toStdString();
  }
}

}  // namespace
}  // namespace altraw::ui::test
