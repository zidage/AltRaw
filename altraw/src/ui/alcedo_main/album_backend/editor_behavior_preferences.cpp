//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "ui/alcedo_main/album_backend/editor_behavior_preferences.hpp"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLatin1String>
#include <QSettings>
#include <cstdint>
#include <exception>
#include <json.hpp>
#include <limits>
#include <optional>

#include "app/editor_parameter_catalog.hpp"
#include "app/render_memory_service.hpp"
#include "edit/graph/drt_node_model.hpp"

namespace altraw::ui {
namespace {

constexpr auto kFilmPrintMethod = "film_print";

constexpr auto          kSwapKey         = "editor/gpuSwapLimitMiB";
constexpr std::uint64_t kMiB             = 1ULL << 20;

auto                    SwapBytes(const QString& text) -> std::optional<std::uint64_t> {
  if (text.isEmpty()) return {};
  for (const auto c : text)
    if (c < u'0' || c > u'9') return {};
  bool       ok    = false;
  const auto value = text.toULongLong(&ok);
  if (!ok || value > (std::numeric_limits<std::uint64_t>::max)() / kMiB) return {};
  return value * kMiB;
}

/// The `film_print` object @p film_print in the form of DrtParamsModel::ToJson, read through the
/// load of the Model. Nullopt when the Model does not load it.
auto CanonicalFilmPrint(const nlohmann::json& film_print) -> std::optional<nlohmann::json> {
  if (!film_print.is_object()) {
    return std::nullopt;
  }
  DrtParamsModel model;
  try {
    model.LoadJson({{"method", kFilmPrintMethod}, {"film_print", film_print}});
  } catch (const std::exception&) {
    return std::nullopt;
  }
  const auto json = model.ToJson();
  const auto it   = json.find("film_print");
  if (it == json.end()) {
    return std::nullopt;
  }
  return *it;
}

/// The `odt` UI value of method `film_print` with the canonical object @p film_print. Empty when
/// the catalog does not read it.
auto FilmPrintUiValue(const nlohmann::json& film_print) -> QVariantMap {
  std::string error;
  const auto  ui = EditorParameterCatalog::ToUiValue(
      "odt", {{"odt", {{"method", kFilmPrintMethod}, {"film_print", film_print}}}}, &error);
  if (!ui.has_value()) {
    return {};
  }
  return QJsonDocument::fromJson(QByteArray::fromStdString(ui->dump())).object().toVariantMap();
}

}  // namespace

auto EditorBehaviorPreferences::LoadSwapLimit() -> QString {
  QSettings  settings;
  const auto stored = settings.value(QLatin1String(kSwapKey));
  const auto bytes  = SwapBytes(stored.toString());
  if (settings.status() != QSettings::NoError || (stored.isValid() && !bytes))
    return tr("Cannot read the GPU swap limit. Check %1 in %2.")
        .arg(QLatin1String(kSwapKey), settings.fileName());
  SetRenderSwapLimit(bytes);
  return {};
}

QString EditorBehaviorPreferences::swapLimitMiB() const {
  const auto bytes = RenderSwapLimit();
  return bytes ? QString::number(*bytes / kMiB) : QString{};
}

bool    EditorBehaviorPreferences::usesUnifiedMemory() const { return RenderUsesUnifiedMemory(); }

QString EditorBehaviorPreferences::validateSwapLimit(bool automatic, const QString& mib) const {
  if (!automatic && !SwapBytes(mib.trimmed()))
    return tr("Enter a whole number from 0 to %1 MiB.")
        .arg((std::numeric_limits<std::uint64_t>::max)() / kMiB);
  return {};
}

QString EditorBehaviorPreferences::applySwapLimit(bool automatic, const QString& mib) {
  if (const auto error = validateSwapLimit(automatic, mib); !error.isEmpty()) return error;
  const auto bytes = automatic ? std::nullopt : SwapBytes(mib.trimmed());
  if (bytes == RenderSwapLimit()) return {};

  QSettings  settings;
  const auto key      = QLatin1String(kSwapKey);
  const auto previous = settings.value(key);
  const auto error = tr("Cannot save the GPU swap limit. Check write access to %1 and try again.")
                         .arg(settings.fileName());
  if (settings.status() != QSettings::NoError || !settings.isWritable()) return error;
  if (bytes)
    settings.setValue(key, QString::number(*bytes / kMiB));
  else
    settings.remove(key);
  settings.sync();
  if (settings.status() != QSettings::NoError) {
    // QSettings shares unsaved writes between instances. Undo the failed change there too.
    if (previous.isValid())
      settings.setValue(key, previous);
    else
      settings.remove(key);
    settings.sync();
    return error;
  }
  SetRenderSwapLimit(bytes);
  emit swapLimitChanged();
  return {};
}

EditorBehaviorPreferences::EditorBehaviorPreferences(QObject* parent) : QObject(parent) {
  const QSettings settings;
  const QString   stored =
      settings.value(QLatin1String(kLockedNodeMaskActionSettingKey), QLatin1String(kAskAction))
          .toString();
  locked_node_mask_action_ =
      IsLockedNodeMaskAction(stored) ? stored : QString::fromLatin1(kAskAction);

  const auto film_text =
      settings.value(QLatin1String(kFilmPrintSettingsKey)).toString().toStdString();
  if (!film_text.empty()) {
    const auto film_print =
        CanonicalFilmPrint(nlohmann::json::parse(film_text, nullptr, /*allow_exceptions=*/false));
    if (film_print.has_value()) {
      film_print_json_     = film_print->dump();
      film_print_ui_value_ = FilmPrintUiValue(*film_print);
    }
  }
}

auto EditorBehaviorPreferences::IsLockedNodeMaskAction(const QString& action) -> bool {
  return action == QLatin1String(kAskAction) || action == QLatin1String(kNewLayerAction) ||
         action == QLatin1String(kCurrentNodeAction);
}

bool EditorBehaviorPreferences::setLockedNodeMaskAction(const QString& action) {
  if (!IsLockedNodeMaskAction(action)) {
    return false;
  }
  if (action == locked_node_mask_action_) {
    return true;
  }
  locked_node_mask_action_ = action;
  QSettings{}.setValue(QLatin1String(kLockedNodeMaskActionSettingKey), locked_node_mask_action_);
  emit lockedNodeMaskActionChanged();
  return true;
}

bool EditorBehaviorPreferences::rememberFilmPrint(const QString& odtModelJson) {
  const auto parsed =
      nlohmann::json::parse(odtModelJson.toStdString(), nullptr, /*allow_exceptions=*/false);
  if (!parsed.is_object()) {
    return false;
  }
  const auto  wrapped = parsed.find("odt");
  const auto& odt     = wrapped != parsed.end() ? *wrapped : parsed;
  if (!odt.is_object()) {
    return false;
  }
  const auto method = odt.find("method");
  if (method == odt.end() || *method != kFilmPrintMethod || !odt.contains("film_print")) {
    return false;
  }
  const auto film_print = CanonicalFilmPrint(odt.at("film_print"));
  if (!film_print.has_value()) {
    return false;
  }
  auto text = film_print->dump();
  if (text == film_print_json_) {
    return true;
  }
  auto ui_value = FilmPrintUiValue(*film_print);
  if (ui_value.isEmpty()) {
    return false;
  }
  QSettings{}.setValue(QLatin1String(kFilmPrintSettingsKey), QString::fromStdString(text));
  film_print_json_     = std::move(text);
  film_print_ui_value_ = std::move(ui_value);
  emit filmPrintUiValueChanged();
  return true;
}

}  // namespace altraw::ui
