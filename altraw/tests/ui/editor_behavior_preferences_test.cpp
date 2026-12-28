//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "ui/alcedo_main/album_backend/editor_behavior_preferences.hpp"

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QFile>
#include <QSettings>
#include <QSignalSpy>
#include <QStringList>
#include <QTemporaryDir>
#include <cstdint>
#include <optional>

#include "app/render_memory_service.hpp"

namespace altraw::ui::test {
namespace {

class EditorBehaviorPreferencesTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(settings_dir_.isValid());
    QCoreApplication::setOrganizationName("PuerhLabTest");
    QCoreApplication::setApplicationName("EditorBehaviorPreferencesTest");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings_dir_.path());
    QSettings settings;
    settings.clear();
    settings.sync();
    ASSERT_TRUE(EditorBehaviorPreferences::LoadSwapLimit().isEmpty());
  }

  void          TearDown() override { SetRenderSwapLimit(std::nullopt); }

  QTemporaryDir settings_dir_;
};

TEST_F(EditorBehaviorPreferencesTest, AutomaticZeroAndCustomLimitsSurviveRestart) {
  EditorBehaviorPreferences preferences;
  QSignalSpy                changed(&preferences, &EditorBehaviorPreferences::swapLimitChanged);
  EXPECT_FALSE(RenderSwapLimit());
  EXPECT_TRUE(preferences.swapLimitMiB().isEmpty());
  for (const auto& value : QStringList{"0", "2048", "17592186044415", ""}) {
    SCOPED_TRACE(value.toStdString());
    changed.clear();
    const bool automatic = value.isEmpty();
    ASSERT_TRUE(preferences.applySwapLimit(automatic, value).isEmpty());
    EXPECT_EQ(changed.count(), 1);
    EXPECT_TRUE(preferences.applySwapLimit(automatic, value).isEmpty());
    EXPECT_EQ(changed.count(), 1);
    EXPECT_EQ(QSettings{}.contains("editor/gpuSwapLimitMiB"), !automatic);
    SetRenderSwapLimit(1);
    ASSERT_TRUE(EditorBehaviorPreferences::LoadSwapLimit().isEmpty());
    EXPECT_EQ(EditorBehaviorPreferences{}.swapLimitMiB(), value);
    if (automatic)
      EXPECT_FALSE(RenderSwapLimit());
    else
      EXPECT_EQ(RenderSwapLimit(), static_cast<std::uint64_t>(value.toULongLong()) << 20);
  }
}

TEST_F(EditorBehaviorPreferencesTest, InvalidOrUnwritableLimitKeepsTheSavedPolicy) {
  EditorBehaviorPreferences preferences;
  ASSERT_TRUE(preferences.applySwapLimit(false, "512").isEmpty());
  QSignalSpy changed(&preferences, &EditorBehaviorPreferences::swapLimitChanged);
  for (const auto& value :
       {"", " ", "-1", "-0", "1.5", "1e2", "17592186044416", "18446744073709551616"}) {
    EXPECT_FALSE(preferences.applySwapLimit(false, value).isEmpty()) << value;
  }
  const auto path = QSettings{}.fileName();
  QFile      obstacle(settings_dir_.filePath("file"));
  ASSERT_TRUE(obstacle.open(QIODevice::WriteOnly));
  QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, obstacle.fileName());
  EXPECT_FALSE(preferences.applySwapLimit(false, "64").isEmpty());
  EXPECT_FALSE(preferences.applySwapLimit(true, "").isEmpty());
  QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings_dir_.path());
  EXPECT_EQ(changed.count(), 0);
  EXPECT_EQ(RenderSwapLimit(), 512ULL << 20);
  EXPECT_EQ(QSettings{}.fileName(), path);
  EXPECT_EQ(QSettings{}.value("editor/gpuSwapLimitMiB").toString(), "512");
  EXPECT_TRUE(preferences.applySwapLimit(false, "64").isEmpty());
  EXPECT_EQ(RenderSwapLimit(), 64ULL << 20);
}

TEST_F(EditorBehaviorPreferencesTest, LockedNodeMaskActionDefaultsToAsk) {
  EditorBehaviorPreferences preferences;
  EXPECT_EQ(preferences.locked_node_mask_action(), QStringLiteral("ask"));
}

TEST_F(EditorBehaviorPreferencesTest, LockedNodeMaskActionPersistsAcrossInstances) {
  EditorBehaviorPreferences first;
  QSignalSpy changed(&first, &EditorBehaviorPreferences::lockedNodeMaskActionChanged);

  EXPECT_TRUE(first.setLockedNodeMaskAction(QStringLiteral("newLayer")));
  EXPECT_EQ(first.locked_node_mask_action(), QStringLiteral("newLayer"));
  EXPECT_EQ(changed.count(), 1);
  // Re-setting the same value is accepted without another notification.
  EXPECT_TRUE(first.setLockedNodeMaskAction(QStringLiteral("newLayer")));
  EXPECT_EQ(changed.count(), 1);

  EditorBehaviorPreferences second;
  EXPECT_EQ(second.locked_node_mask_action(), QStringLiteral("newLayer"));
  EXPECT_EQ(QSettings{}.value("editor/lockedNodeMaskAction").toString(),
            QStringLiteral("newLayer"));
}

TEST_F(EditorBehaviorPreferencesTest, UnknownLockedNodeMaskActionIsRejectedWithoutChange) {
  EditorBehaviorPreferences preferences;
  ASSERT_TRUE(preferences.setLockedNodeMaskAction(QStringLiteral("currentNode")));
  QSignalSpy changed(&preferences, &EditorBehaviorPreferences::lockedNodeMaskActionChanged);

  EXPECT_FALSE(preferences.setLockedNodeMaskAction(QStringLiteral("cancel")));
  EXPECT_EQ(preferences.locked_node_mask_action(), QStringLiteral("currentNode"));
  EXPECT_EQ(changed.count(), 0);
  EXPECT_EQ(QSettings{}.value("editor/lockedNodeMaskAction").toString(),
            QStringLiteral("currentNode"));
}

TEST_F(EditorBehaviorPreferencesTest, UnknownStoredLockedNodeMaskActionReadsAsAsk) {
  QSettings{}.setValue("editor/lockedNodeMaskAction", QStringLiteral("legacyValue"));
  EditorBehaviorPreferences preferences;
  EXPECT_EQ(preferences.locked_node_mask_action(), QStringLiteral("ask"));
}

/// The `odt` Model JSON of a settled panel write with method film_print and @p film_print.
auto FilmPrintWrite(const QString& film_print) -> QString {
  return QStringLiteral(R"({"odt":{"method":"film_print","encoding_space":"rec709",)"
                        R"("encoding_eotf":"gamma_2_2","peak_luminance":100,"film_print":%1}})")
      .arg(film_print);
}

TEST_F(EditorBehaviorPreferencesTest, FilmPrintSettingsAreEmptyBeforeAFilmPrintWrite) {
  EditorBehaviorPreferences preferences;
  EXPECT_TRUE(preferences.film_print_ui_value().isEmpty());
}

TEST_F(EditorBehaviorPreferencesTest, RememberedFilmPrintSettingsPersistAcrossInstances) {
  EditorBehaviorPreferences first;
  QSignalSpy changed(&first, &EditorBehaviorPreferences::filmPrintUiValueChanged);
  const auto write = FilmPrintWrite(QStringLiteral(
      R"({"negative":"kodak_portra_400","print_material":"negative_scan",)"
      R"("scene_light":"daylight","halation":2.5,"auto":"warm","scan_contrast":1.25})"));

  ASSERT_TRUE(first.rememberFilmPrint(write));
  EXPECT_EQ(changed.count(), 1);
  // The same settings again are accepted without another notification.
  EXPECT_TRUE(first.rememberFilmPrint(write));
  EXPECT_EQ(changed.count(), 1);

  // A new instance reads the stored settings: the written fields, and the defaults of the others.
  EditorBehaviorPreferences second;
  const auto                ui = second.film_print_ui_value();
  EXPECT_EQ(ui.value("method").toString(), QStringLiteral("film_print"));
  EXPECT_EQ(ui.value("negative").toString(), QStringLiteral("kodak_portra_400"));
  EXPECT_EQ(ui.value("print_material").toString(), QStringLiteral("negative_scan"));
  EXPECT_EQ(ui.value("scene_light").toString(), QStringLiteral("daylight"));
  EXPECT_DOUBLE_EQ(ui.value("halation").toDouble(), 2.5);
  EXPECT_DOUBLE_EQ(ui.value("light_spread").toDouble(), 1.0);
  EXPECT_EQ(ui.value("auto").toString(), QStringLiteral("warm"));
  EXPECT_DOUBLE_EQ(ui.value("scan_contrast").toDouble(), 1.25);
  EXPECT_EQ(ui.value("scanner_light").toString(), QStringLiteral("halogen"));
  EXPECT_TRUE(QSettings{}.contains("editor/filmPrint/lastSettings"));
}

TEST_F(EditorBehaviorPreferencesTest, WriteOfAnotherMethodOrAnInvalidFilmPrintChangesNothing) {
  EditorBehaviorPreferences preferences;
  ASSERT_TRUE(preferences.rememberFilmPrint(
      FilmPrintWrite(QStringLiteral(R"({"negative":"kodak_5219","scene_light":"tungsten"})"))));
  const auto stored = QSettings{}.value("editor/filmPrint/lastSettings");
  QSignalSpy changed(&preferences, &EditorBehaviorPreferences::filmPrintUiValueChanged);

  EXPECT_FALSE(preferences.rememberFilmPrint(
      QStringLiteral(R"({"odt":{"method":"open_drt","encoding_space":"rec709"}})")));
  EXPECT_FALSE(preferences.rememberFilmPrint(
      FilmPrintWrite(QStringLiteral(R"({"negative":"no_such_film"})"))));
  EXPECT_FALSE(
      preferences.rememberFilmPrint(FilmPrintWrite(QStringLiteral(R"({"halation":99})"))));
  EXPECT_FALSE(preferences.rememberFilmPrint(QStringLiteral("not json")));

  EXPECT_EQ(changed.count(), 0);
  EXPECT_EQ(preferences.film_print_ui_value().value("negative").toString(),
            QStringLiteral("kodak_5219"));
  EXPECT_EQ(QSettings{}.value("editor/filmPrint/lastSettings"), stored);
}

TEST_F(EditorBehaviorPreferencesTest, StoredFilmPrintSettingsTheModelDoesNotLoadReadAsNone) {
  QSettings{}.setValue("editor/filmPrint/lastSettings", QStringLiteral(R"({"negative":"gone"})"));
  EXPECT_TRUE(EditorBehaviorPreferences{}.film_print_ui_value().isEmpty());
  QSettings{}.setValue("editor/filmPrint/lastSettings", QStringLiteral("{not json"));
  EXPECT_TRUE(EditorBehaviorPreferences{}.film_print_ui_value().isEmpty());
}

}  // namespace
}  // namespace altraw::ui::test
