//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "ui/alcedo_main/album_backend/extension_views.hpp"

#include <QJsonDocument>
#include <QMetaMethod>
#include <QSet>
#include <QSettings>

#include "ui/alcedo_main/i18n.hpp"
#include "ui/alcedo_main/language_manager.hpp"

namespace altraw::ui {
namespace {
constexpr auto key = "extensions/configuration";
QJsonObject    Settings() {
  return QJsonDocument::fromJson(QSettings{}.value(key).toByteArray()).object();
}
}  // namespace

ExtensionViews::ExtensionViews(ApplicationModuleHost& host) : QObject(&host), host_(host) {
  connect(&i18n::TranslationNotifier::Instance(), &i18n::TranslationNotifier::LanguageChanged, this,
          &ExtensionViews::languageChanged);
  const auto flags = Settings().value("enabled").toObject();
  for (auto it = flags.begin(); it != flags.end(); ++it)
    if (it.value() == false) host.extensions().SetEnabled(it.key(), false);
  connect(host.project(), &ProjectModule::ProjectChanged, this, &ExtensionViews::changed);
  connect(host.project(), &ProjectModule::ProjectEnteredChanged, this, &ExtensionViews::changed);
  connect(host.project(), &ProjectModule::ProjectLoadStateChanged, this, &ExtensionViews::changed);
  connect(host.library()->selection(), &LibrarySelection::SelectionChanged, this,
          &ExtensionViews::changed);
  connect(host.editor_session(), &EditorSessionController::StateChanged, this,
          &ExtensionViews::changed);
  connect(host.import_export(), &ImportExportHandler::ExportStateChanged, this,
          &ExtensionViews::changed);
  connect(host.interaction_policy(), &InteractionPolicyController::PolicyChanged, this,
          &ExtensionViews::changed);
  host.export_recipe()->resolve_processors = [this](const auto& items) {
    return Resolve(items, false);
  };
  host.import_export()->submit_processors = [this](const auto& items) {
    return Resolve(items, true);
  };
  auto* editor = host.editor_session();
  connect(editor, &EditorSessionController::ExtensionPageUnavailable, this,
          [this](const QString& id) { emit failed(tr("View unavailable: %1").arg(id)); });
  const auto refresh = [this, editor] {
    if (host_.extensions().Packages().isEmpty()) return;
    const auto ids = [this](const QString& point) {
      QStringList result;
      for (auto entry : host_.extensions().Entries(
               point, {}, [this](const auto& name) { return Condition(name); })) {
        if (entry.toObject().contains("package"))
          result.append(entry.toObject().value("id").toString());
      }
      return result;
    };
    editor->SetExtensionPages(ids("editor.adjustments.panels"), ids("editor.rail.panels"));
    editor->inspect_cards()->SetExtensionCards(ids("editor.inspect.cards"));
  };
  connect(this, &ExtensionViews::changed, this, refresh);
  refresh();
  connect(this, &ExtensionViews::saved, this, &ExtensionViews::changed);
}

QString ExtensionViews::Language() const { return LanguageManager::ConfiguredLanguageCode(); }

QString ExtensionViews::text(QString package, QString message, QString language) const {
  const auto messages = host_.extensions().Packages().value(package).value("messages").toObject();
  if (messages.isEmpty()) return QCoreApplication::translate("Extensions", message.toUtf8());
  return messages.value(language).toObject().value(message).toString();
}

bool ExtensionViews::Condition(const QString& name) const {
  if (name == "application.ready") return host_.agent_control() != nullptr;
  if (name == "project.open")
    return host_.project()->ProjectEntered() && !host_.project()->ProjectLoading();
  if (name == "selection.present") return host_.library()->selection()->SelectedCount() > 0;
  if (name == "editor.active") return host_.editor_session()->can_edit();
  return name == "export.idle" && !host_.import_export()->ExportInFlight();
}

QJsonArray ExtensionViews::Packages() const {
  QJsonArray result;
  for (const auto& package : host_.extensions().Packages()) result.append(package);
  return result;
}

QJsonObject ExtensionViews::Preferences() const { return Settings().value("values").toObject(); }

QString     ExtensionViews::reason(QString command) const {
  const auto cmd = host_.extensions().Command(command);
  if (cmd.isEmpty() || !Condition(cmd.value("when").toString()))
    return tr("Command unavailable: %1").arg(command);
  if (cmd.value("access") == "write" && !host_.interaction_policy()->CanChangeStateAsUser())
    return tr("Another operation is in progress.");
  return {};
}

QJsonObject ExtensionViews::Catalog() const {
  QJsonObject result;
  auto&       registry = host_.extensions();
  for (const auto& group : registry.Groups()) {
    auto items = registry.Entries(group.section('/', 0, 0), group.section('/', 1),
                                  [this](const auto& name) { return Condition(name); });
    for (int i = 0; i < items.size(); ++i) {
      auto item = items.at(i).toObject();
      if (!item.contains("package")) continue;
      const auto pkg = registry.Packages().value(item.value("package").toString());
      item["label"] =
          item.value("label").toString(pkg.value("name").toString(item.value("id").toString()));
      item["icon_data"] = pkg.value("icon_data");
      if (item.contains("command")) item["reason"] = reason(item.value("command").toString());
      items[i] = item;
    }
    result[group] = items;
  }
  return result;
}

QString ExtensionViews::validate(QString id, QJsonObject values) const {
  const auto view = host_.extensions().Entry(id);
  if (!view.contains("controls") || !Condition(view.value("when").toString()))
    return tr("View unavailable: %1").arg(id);
  return ExtensionRegistry::ValidateValues(view.value("controls").toArray(), values);
}

void ExtensionViews::invoke(QString id, QJsonObject values) {
  const auto error = reason(id);
  if (!error.isEmpty()) return emit failed(error);
  if (!isSignalConnected(QMetaMethod::fromSignal(&ExtensionViews::execute)))
    return emit failed(tr("Command unavailable: %1").arg(id));
  emit execute(id, values);
}

void ExtensionViews::activate(QString id) {
  const auto entry = host_.extensions().Entry(id);
  const auto group = entry.value("point").toString() + "/" + entry.value("target").toString();
  for (const auto item : Catalog().value(group).toArray()) {
    if (item.toObject().value("id") != id) continue;
    if (entry.contains("command")) return invoke(entry.value("command").toString(), {});
    if (entry.contains("open"))
      return emit openView(host_.extensions().Entry(entry.value("open").toString()));
  }
  emit failed(tr("View unavailable: %1").arg(id));
}

/// Validate again under export control. export.idle refers to admission of this run.
QString ExtensionViews::Resolve(const QJsonArray& submitted, bool submit) {
  auto&      registry = host_.extensions();
  const auto sections =
      registry.Entries("export.settings.sections", {}, [this, submit](const auto& name) {
        return (submit && name == "export.idle") || Condition(name);
      });
  QSet<QString> seen;
  for (auto value : submitted) {
    auto       obj     = value.toObject();
    const auto id      = obj.value("processor").toString();
    const auto section = registry.Entry(obj.value("section").toString());
    auto       params  = obj.value("values").toObject();
    if (id.isEmpty() || seen.contains(id) || section.value("processor") != id ||
        !sections.contains(section) || !obj.value("values").isObject() ||
        !processors.contains(id) || (submit && !host_.import_export()->ExportInFlight()))
      return tr("Unavailable image processor: %1").arg(id);
    seen.insert(id);
    const auto error =
        ExtensionRegistry::ValidateValues(section.value("controls").toArray(), params);
    if (!error.isEmpty()) return id + ": " + error;
    if (!submit) continue;
    if (!registry.RetainProcessor(id)) return tr("Unavailable image processor: %1").arg(id);
    connect(
        host_.import_export(), &ImportExportHandler::ExportFinished, this,
        [this, pkg = section.value("package").toString()] { host_.extensions().Release(pkg); },
        Qt::SingleShotConnection);
    const auto failure = processors.value(id)(params);
    if (!failure.isEmpty()) return id + ": " + failure;
  }
  return {};
}

QString ExtensionViews::save(QJsonObject enabled, QJsonObject values, QString index) {
  auto& registry = host_.extensions();
  auto  config   = Settings();
  auto  flags = config.value("enabled").toObject(), prefs = config.value("values").toObject();
  for (auto it = enabled.begin(); it != enabled.end(); ++it) {
    flags[it.key()] = it.value();
  }
  for (auto it = values.begin(); it != values.end(); ++it) {
    const auto view = registry.Entry(it.key());
    if (!it.value().isObject() || !view.value("point").toString().startsWith("settings."))
      return it.key();
    const auto error = validate(it.key(), it.value().toObject());
    if (!error.isEmpty()) return error;
    prefs[it.key()] = it.value();
  }
  config["enabled"]  = flags;
  config["values"]   = prefs;
  const auto failure = registry.ApplyEnabled(enabled, [&]() -> QString {
    QSettings  settings;
    const auto prior = settings.value(key);
    if (!enabled.isEmpty() || !values.isEmpty()) {
      settings.setValue(key, QJsonDocument(config).toJson(QJsonDocument::Compact));
      settings.sync();
    }
    auto* runtime = host_.python_runtime();
    if (settings.status() != QSettings::NoError ||
        (index != runtime->savedIndex() && !runtime->saveIndex(index))) {
      if (prior.isValid())
        settings.setValue(key, prior);
      else
        settings.remove(key);
      settings.sync();
      return settings.status() != QSettings::NoError ? tr("Cannot save extensions.")
                                                     : runtime->error();
    }
    return {};
  });
  if (!failure.isEmpty()) return failure;
  emit saved();
  return {};
}
}  // namespace altraw::ui
