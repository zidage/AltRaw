//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/extension_registry.hpp"

#include <QBuffer>
#include <QByteArrayView>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QSvgRenderer>
#include <QXmlStreamReader>
#include <QtEndian>
#include <algorithm>
#include <cmath>
#include <utility>

namespace altraw {
namespace {
using Objects = QMap<QString, QJsonObject>;
using Files   = QMap<QString, QByteArray>;

/// Fail the entire unpublished package on the first invalid field.
void Require(bool valid, const QString& field) {
  if (!valid) throw QString("Invalid extension field or resource: %1").arg(field);
}

/// Permit only static vector geometry. No style sheets, scripts, links or external references.
bool StaticSvg(const QByteArray& bytes) {
  static const QSet<QString> elements{"svg",  "g",        "path",    "rect",  "circle", "ellipse",
                                      "line", "polyline", "polygon", "title", "desc"};
  static const QSet<QString> attributes{"viewBox",
                                        "width",
                                        "height",
                                        "fill",
                                        "stroke",
                                        "stroke-width",
                                        "stroke-linejoin",
                                        "stroke-linecap",
                                        "fill-rule",
                                        "opacity",
                                        "fill-opacity",
                                        "stroke-opacity",
                                        "transform",
                                        "x",
                                        "y",
                                        "rx",
                                        "ry",
                                        "r",
                                        "cx",
                                        "cy",
                                        "x1",
                                        "y1",
                                        "x2",
                                        "y2",
                                        "d",
                                        "points",
                                        "version",
                                        "id"};
  QXmlStreamReader           xml(bytes);
  bool                       root  = false;
  auto                       valid = [](double n) { return n >= 1 && n <= 512; };
  while (!xml.atEnd()) {
    xml.readNext();
    if (xml.isDTD() || xml.isProcessingInstruction() || xml.isEntityReference()) return false;
    if (!xml.isStartElement()) continue;
    auto name = xml.qualifiedName().toString();
    if (!elements.contains(name) ||
        (!xml.namespaceUri().isEmpty() && xml.namespaceUri() != u"http://www.w3.org/2000/svg"))
      return false;
    auto attrs = xml.attributes();
    for (const auto& a : attrs) {
      if (!attributes.contains(a.qualifiedName().toString()) ||
          a.value().contains(u"url", Qt::CaseInsensitive) || a.value().contains(u'\\'))
        return false;
    }
    if (root) {
      if (name == "svg") return false;
      continue;
    }
    root = true;
    if (name != "svg") return false;
    if (attrs.hasAttribute("width") || attrs.hasAttribute("height")) {
      for (auto field : {"width", "height"}) {
        auto size = attrs.value(field).toString().trimmed();
        if (size.endsWith("px")) size.chop(2);
        if (!valid(size.toDouble())) return false;
      }
    } else if (!attrs.hasAttribute("viewBox"))
      return false;
    if (attrs.hasAttribute("viewBox")) {
      auto box = attrs.value("viewBox").toString().replace(',', ' ').simplified().split(' ');
      if (box.size() != 4 || !valid(box[2].toDouble()) || !valid(box[3].toDouble())) return false;
      for (auto field : box) {
        bool ok = false;
        auto v  = field.toDouble(&ok);
        if (!ok || !std::isfinite(v)) return false;
      }
    }
  }
  if (!root || xml.hasError()) return false;
  QSvgRenderer renderer(bytes);
  return renderer.isValid() && !renderer.animated();
}

/// Inspect PNG chunk headers only. Text and image data can contain the same four bytes.
bool StaticPngChunks(QByteArrayView bytes) {
  constexpr qsizetype header = 8, overhead = 12;  // Signature, then length, type and CRC.
  if (bytes.size() < header) return false;
  bytes = bytes.sliced(header);
  while (bytes.size() >= overhead) {
    const auto length = qFromBigEndian<quint32>(bytes.data());
    const auto type   = bytes.sliced(4, 4);
    if (length > bytes.size() - overhead || type == "acTL") return false;
    if (type == "IEND") return bytes == QByteArray::fromHex("0000000049454e44ae426082");
    bytes = bytes.sliced(overhead + length);
  }
  return false;
}

/// Publish the verified data URL so consumers never reopen a mutable path.
QString Icon(const QString& path, const QByteArray& bytes) {
  Require(!bytes.isEmpty() && bytes.size() <= 256 * 1024, "icon " + path);
  const bool png = path.endsWith(".png");
  if (png) {
    QBuffer input;
    input.setData(bytes);
    input.open(QIODevice::ReadOnly);
    QImageReader reader(&input, "png");
    reader.setAutoDetectImageFormat(false);
    auto size = reader.size();
    Require(size.width() >= 1 && size.height() >= 1 && size.width() <= 512 &&
                size.height() <= 512 && StaticPngChunks(bytes) &&
                !reader.read().isNull(),
            "icon " + path);
  } else
    Require(path.endsWith(".svg") && StaticSvg(bytes), "icon " + path);
  return QString(png ? "data:image/png;base64," : "data:image/svg+xml;base64,") +
         QString::fromLatin1(bytes.toBase64());
}

QString Name(const QJsonObject& obj, const QString& key) {
  const auto name = obj.value(key).toString();
  Require(!name.trimmed().isEmpty(), key);
  return name;
}

bool Local(const QString& name) {
  static const QRegularExpression pattern(R"(\A[a-zA-Z][a-zA-Z0-9_-]*\z)");
  return pattern.match(name).hasMatch();
}

QString Qualified(const QString& package, const QString& name) {
  return Local(name) ? package + "." + name : name;
}

/// Read only listed regular files. Recheck all bytes before passing the entry to the child.
Files Read(const QString& root, const ExtensionBuild& build) {
  Files                           files;
  static const QRegularExpression safe(
      R"(\A[A-Za-z0-9_-]+(?:\.[A-Za-z0-9_-]+)*(?:/[A-Za-z0-9_-]+(?:\.[A-Za-z0-9_-]+)*)*\z)");
  const auto dir = QDir(root).absoluteFilePath(build.id);
  Require(!QFileInfo(root).isSymLink() &&
              QFileInfo(root).canonicalFilePath() == QDir(root).absolutePath(),
          root);
  for (auto it = build.files.begin(); it != build.files.end(); ++it) {
    const auto path = dir + "/" + it.key();
    QFileInfo  info(path);
    Require(safe.match(it.key()).hasMatch() && info.isFile() && info.canonicalFilePath() == path &&
                info.size() <= 4 * 1024 * 1024,
            it.key());
    QFile f(path);
    Require(f.open(QIODevice::ReadOnly), path);
    auto bytes = f.readAll();
    Require(f.error() == QFileDevice::NoError &&
                QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex() == it.value(),
            it.key());
    files.insert(it.key(), std::move(bytes));
  }
  return files;
}

QJsonObject Document(const Files& files, const QString& path) {
  auto obj = QJsonDocument::fromJson(files.value(path)).object();
  Require(path.endsWith(".json") && !obj.isEmpty(), path);
  return obj;
}

/// Values and controls share one local namespace across nested groups in a view.
QJsonArray Controls(const QJsonValue& input, const QString& package, const Objects& commands,
                    QSet<QString>& ids, int depth = 0) {
  Require(input.isArray() && depth < 16, "controls");
  QJsonArray result;
  for (const auto item : input.toArray()) {
    auto       c  = item.toObject();
    const auto id = Name(c, "id"), type = Name(c, "type");
    Require(Local(id) && !ids.contains(id), id);
    ids.insert(id);
    Name(c, "label");
    if (type == "grid" || type == "section") {
      c["controls"] = Controls(c.value("controls"), package, commands, ids, depth + 1);
    } else if (type == "button") {
      const auto cmd = Qualified(package, Name(c, "command"));
      Require(commands.contains(cmd), cmd);
      c["command"] = cmd;
    } else if (type == "switch") {
      Require(c.value("default").isBool(), id);
    } else if (type == "choice") {
      QSet<QString> choices;
      for (const auto v : c.value("choices").toArray()) {
        Require(!v.toString().isEmpty() && !choices.contains(v.toString()), id);
        choices.insert(v.toString());
      }
      Require(choices.contains(c.value("default").toString()), id);
    } else {
      Require(type == "slider" && c.value("min").isDouble() && c.value("max").isDouble() &&
                  c.value("default").isDouble() &&
                  c.value("min").toDouble() <= c.value("default").toDouble() &&
                  c.value("default").toDouble() <= c.value("max").toDouble(),
              id);
    }
    result.append(c);
  }
  return result;
}

void Values(const QJsonArray& controls, QJsonObject& values, QSet<QString>& known) {
  for (const auto item : controls) {
    const auto c  = item.toObject();
    const auto id = c.value("id").toString(), type = c.value("type").toString();
    if (type == "grid" || type == "section") {
      Values(c.value("controls").toArray(), values, known);
      continue;
    }
    if (type == "button") continue;
    known.insert(id);
    if (!values.contains(id)) values.insert(id, c.value("default"));
    const auto v = values.value(id);
    Require((type == "switch" && v.isBool()) ||
                (type == "choice" && c.value("choices").toArray().contains(v)) ||
                (type == "slider" && v.isDouble() && std::isfinite(v.toDouble()) &&
                 v.toDouble() >= c.value("min").toDouble() &&
                 v.toDouble() <= c.value("max").toDouble()),
            id);
  }
}

QString Condition(const QJsonObject& obj) {
  static const QSet<QString> names{"application.ready", "project.open", "selection.present",
                                   "editor.active", "export.idle"};
  const auto name = obj.contains("when") ? Name(obj, "when") : QString("application.ready");
  Require(names.contains(name), name);
  return name;
}

const QMap<QString, QStringList> builtins{
    {"library.inspector.tabs", {"album", "image", "export", "photoshop"}},
    {"library.utilities", {"search", "background-tasks", "maintenance"}},
    {"export.settings.sections", {"hdr", "queue"}},
    {"settings.pages", {"extensions"}},
    {"settings.sections", {"installed", "python"}},
    {"editor.rail.items", {"inspect", "history", "versions", "nodes", "luts", "tasks"}},
    {"editor.adjustments.panels",
     {"raw", "geometry", "tone", "look", "detail", "lut", "display", "post", "masks", "repairs",
      "compare", "mixer"}}};

const QMap<QString, QString> targets{{"library.inspector.sections", "library.inspector.tabs"},
                                     {"settings.sections", "settings.pages"},
                                     {"editor.adjustments.sections", "editor.adjustments.panels"}};

QString                      Group(const QJsonObject& obj) {
  return obj.value("point").toString() + "/" + obj.value("target").toString();
}

void CheckLabels(const QJsonObject& catalog, const QJsonObject& item) {
  if (item.contains("label")) Require(catalog.contains(Name(item, "label")), "label");
  for (const auto choice : item.value("choices").toArray())
    Require(catalog.contains(choice.toString()), "choices");
  for (const auto control : item.value("controls").toArray())
    CheckLabels(catalog, control.toObject());
}

/// Parse into private tables so a late error cannot publish earlier commands.
struct Package {
  QJsonObject manifest;
  Objects     commands, entries;
  Package(const QString& package, const Files& files) {
    manifest = Document(files, "manifest.json");
    static const QRegularExpression version(R"(\A[0-9]+\.[0-9]+\.[0-9]+\z)");
    Require(Name(manifest, "id") == package && manifest.value("manifest_version") == 1 &&
                manifest.value("api") == 1 && version.match(Name(manifest, "version")).hasMatch(),
            "id/version/api");
    for (auto key : {"requires", "required_features"})
      Require(!manifest.contains(key) || manifest.value(key) == QJsonArray{}, key);
    for (auto field : {"name", "author", "description"})
      if (manifest.contains(field)) Name(manifest, field);
    manifest.remove("messages");
    if (manifest.contains("translations")) {
      const auto messages = Document(files, Name(manifest, "translations"));
      const auto english  = messages.value("en").toObject();
      Require(!english.isEmpty() && messages.contains("zh-CN"), "translations");
      for (const auto language : messages) {
        const auto catalog = language.toObject();
        Require(catalog.keys() == english.keys(), "translations");
        for (auto it = catalog.begin(); it != catalog.end(); ++it)
          Require(!it.key().isEmpty() && !it.value().toString().trimmed().isEmpty(),
                  "translations");
      }
      manifest["messages"] = messages;
    }
    manifest.remove("icon_data");
    manifest.remove("error");
    if (manifest.contains("icon")) {
      const auto path       = Name(manifest, "icon");
      manifest["icon_data"] = Icon(path, files.value(path));
    }
    const auto entry = Name(manifest, "entry");
    Require(entry.endsWith(".py") && files.contains(entry), entry);
    QSet<QString> ids;
    auto          identify = [&](QJsonObject& obj) {
      auto local = Name(obj, "id");
      Require(Local(local) && !ids.contains(local), local);
      ids.insert(local);
      const auto id  = Qualified(package, local);
      obj["id"]      = id;
      obj["package"] = package;
      obj["when"]    = Condition(obj);
      return id;
    };
    Require(manifest.value("commands").isArray() && manifest.value("contributes").isArray(),
            "commands/contributes");
    for (auto item : manifest.value("commands").toArray()) {
      auto       cmd = item.toObject();
      const auto id  = identify(cmd);
      Require(cmd.value("access") == "read" || cmd.value("access") == "write", id);
      commands.insert(id, cmd);
    }
    for (auto& cmd : commands) {
      QSet<QString> names;
      if (cmd.contains("parameters"))
        cmd["parameters"] = Controls(cmd.value("parameters"), package, {}, names);
    }
    for (auto item : manifest.value("contributes").toArray()) {
      auto                       obj = item.toObject();
      const auto                 id = identify(obj), point = Name(obj, "point");
      static const QSet<QString> navigation{"library.utilities", "menus.items",
                                            "editor.rail.items"};
      static const QSet<QString> views{"settings.overlays",
                                       "library.inspector.tabs",
                                       "library.inspector.sections",
                                       "export.settings.sections",
                                       "settings.pages",
                                       "settings.sections",
                                       "editor.adjustments.panels",
                                       "editor.adjustments.sections",
                                       "editor.context.panels",
                                       "editor.rail.panels",
                                       "editor.inspect.cards",
                                       "editor.floating.panels"};
      for (auto key : {"before", "after", "open", "command", "processor", "target"}) {
        if (obj.contains(key)) obj[key] = Qualified(package, Name(obj, key));
      }
      Require(obj.contains("target") == (targets.contains(point) || point == "menus.items"),
              id + " target");
      if (point == "editor.context.panels")
        Require(obj.value("tool") == "masks" || obj.value("tool") == "repairs", id + " tool");
      if (point == "menus.items")
        Require(obj.value("target") == "builtin.file" || obj.value("target") == "builtin.library" ||
                    obj.value("target") == "builtin.editor",
                id + " menu");
      Require(obj.contains("processor") == (point == "export.settings.sections"),
              id + " processor");
      Require(!obj.contains("controls"), id + " controls");
      if (point == "export.settings.sections") {
        if (!obj.contains("after")) obj["after"] = "builtin.hdr";
        if (!obj.contains("before")) obj["before"] = "builtin.queue";
      }
      if (navigation.contains(point)) {
        Require(obj.contains("command") != obj.contains("open") && !obj.contains("source"), id);
        if (obj.contains("command")) Require(commands.contains(Name(obj, "command")), id);
      } else {
        Require(!obj.contains("command") && !obj.contains("open"), id);
        if (point == "export.image_processors") {
          Require(obj.value("access") == "write" && !obj.contains("source"), id);
        } else {
          Require(views.contains(point), point);
          QSet<QString> names;
          obj["controls"] = Controls(Document(files, Name(obj, "source")).value("controls"),
                                     package, commands, names);
        }
      }
      entries.insert(id, obj);
    }
    for (const auto& obj : entries) {
      if (obj.contains("open"))
        Require(entries.value(Name(obj, "open")).contains("controls"), Name(obj, "open"));
      if (obj.contains("processor"))
        Require(entries.value(Name(obj, "processor")).value("point") == "export.image_processors",
                Name(obj, "processor"));
    }
    if (manifest.contains("messages")) {
      const auto catalog = manifest.value("messages").toObject().value("en").toObject();
      for (auto key : {"name", "description"})
        if (manifest.contains(key)) Require(catalog.contains(Name(manifest, key)), key);
      for (const auto& entry : entries) CheckLabels(catalog, entry);
    }
    manifest["enabled"] = true;
  }
};
/// Compiled allowlist. Add each official package with its resource digests when it ships.
QList<ExtensionBuild> InstalledExtensions() {
  return {
#include "installed_extensions.inc"
  };
}
}  // namespace

ExtensionRegistry::ExtensionRegistry()
    : ExtensionRegistry(QDir::cleanPath(QCoreApplication::applicationDirPath() +
#ifdef ALTRAW_PYTHON_BUNDLE
                                        "/../Resources/extensions"
#else
                                        "/extensions"
#endif
                                        ),
                        InstalledExtensions()) {
}

ExtensionRegistry::ExtensionRegistry(QString root, const QList<ExtensionBuild>& builds)
    : root_(std::move(root)) {
  for (auto it = builtins.begin(); it != builtins.end(); ++it) {
    QString prior;
    for (const auto& local : it.value()) {
      const QString id = "builtin." + local;
      QJsonObject   obj{{"id", id}, {"point", it.key()}};
      if (!prior.isEmpty()) obj["after"] = prior;
      if (it.key() == "settings.sections") obj["target"] = "builtin.extensions";
      entries_.insert(Group(obj) + id, obj);
      prior = id;
    }
  }
  QMap<QString, int> counts;
  for (const auto& build : builds) ++counts[build.id];
  for (const auto& build : builds) {
    const auto& id = build.id;
    try {
      const auto parts = id.split('.');
      Require(counts[id] == 1 && parts.size() >= 2 && parts.front() != "builtin" &&
                  std::all_of(parts.begin(), parts.end(), Local),
              id);
      Package package(id, Read(root_, build));
      packages_.insert(id, package.manifest);
      builds_.insert(id, build);
      commands_.insert(package.commands);
      entries_.insert(package.entries);
    } catch (const QString& reason) {
      packages_[id] = {{"id", id}, {"error", reason}};
    }
  }
  // Remove packages with unresolved dependencies, then sort each target independently.
  for (;;) {
    QMap<QString, QString> errors;
    QMap<QString, Objects> groups;
    for (const auto& obj : entries_) {
      const auto point = obj.value("point").toString(), target = obj.value("target").toString();
      if (targets.contains(point)) {
        const auto parent = targets.value(point);
        if (!entries_.contains(parent + "/" + target) &&
            entries_.value(target).value("point") != parent)
          errors[obj.value("package").toString()] = "Unknown target " + target;
      }
      groups[Group(obj)].insert(obj.value("id").toString(), obj);
    }
    order_.clear();
    for (auto g = groups.begin(); g != groups.end(); ++g) {
      QMap<QString, QSet<QString>> deps;
      for (auto it = g->begin(); it != g->end(); ++it) {
        const auto id = it.key();
        deps[id];
        for (auto key : {"before", "after"}) {
          if (!it->contains(key)) continue;
          const auto anchor = it->value(key).toString();
          if (!g->contains(anchor)) {
            errors[it->value("package").toString()] = "Unknown anchor " + anchor;
            continue;
          }
          if (QString(key) == "before")
            deps[anchor].insert(id);
          else
            deps[id].insert(anchor);
        }
      }
      while (!deps.isEmpty()) {
        auto ready =
            std::find_if(deps.begin(), deps.end(), [](const auto& set) { return set.isEmpty(); });
        if (ready == deps.end()) {
          QStringList path;
          auto        id = deps.firstKey();
          while (!path.contains(id)) {
            path.append(id);
            id = *deps.value(id).begin();
          }
          for (const auto& node : path.mid(path.indexOf(id))) {
            auto package = g->value(node).value("package").toString();
            if (!package.isEmpty()) errors[package] = "Ordering cycle at " + node;
          }
          break;
        }
        const auto id = ready.key();
        order_[g.key()].append(id.startsWith("builtin.") ? g.key() + id : id);
        deps.erase(ready);
        for (auto& set : deps) set.remove(id);
      }
    }
    if (errors.isEmpty()) break;
    for (auto it = errors.begin(); it != errors.end(); ++it) {
      packages_[it.key()] = {{"id", it.key()}, {"error", it.value()}};
      auto invalid        = [&](auto pos) { return pos.value().value("package") == it.key(); };
      entries_.removeIf(invalid);
      commands_.removeIf(invalid);
      builds_.remove(it.key());
    }
  }
}

QJsonObject ExtensionRegistry::Command(const QString& id) const {
  const auto cmd = commands_.value(id);
  return packages_.value(cmd.value("package").toString()).value("enabled").toBool() ? cmd
                                                                                    : QJsonObject{};
}

QJsonObject ExtensionRegistry::Entry(const QString& id) const {
  const auto obj = entries_.value(id);
  return packages_.value(obj.value("package").toString()).value("enabled").toBool() ? obj
                                                                                    : QJsonObject{};
}

QJsonArray ExtensionRegistry::Entries(const QString& point, const QString& target,
                                      const Check& check) const {
  QJsonArray result;
  for (const auto& id : order_.value(point + "/" + target)) {
    auto obj = entries_.value(id);
    if (obj.contains("package")) {
      if (Entry(id).isEmpty() || !check(obj.value("when").toString())) continue;
      if (obj.contains("command") &&
          !check(Command(obj.value("command").toString()).value("when").toString()))
        continue;
      const auto available = [&](const QString& reference) {
        const auto entry = Entry(reference);
        return !entry.isEmpty() && check(entry.value("when").toString());
      };
      if (obj.contains("open") && !available(obj.value("open").toString())) continue;
      if (obj.contains("processor") && !available(obj.value("processor").toString())) continue;
      if (targets.contains(point) && !target.startsWith("builtin.") && !available(target)) continue;
    }
    result.append(obj);
  }
  return result;
}

QString ExtensionRegistry::ValidateValues(const QJsonArray& controls, QJsonObject& values) {
  try {
    QSet<QString> known;
    Values(controls, values, known);
    for (const auto& key : values.keys()) Require(known.contains(key), key);
    return {};
  } catch (const QString& reason) {
    return reason;
  }
}

QString ExtensionRegistry::Prepare(const QString& id, QJsonObject& values, const Check& check,
                                   QByteArray& source) {
  const auto cmd = Command(id);
  if (cmd.isEmpty() || !check(cmd.value("when").toString())) return "Command unavailable: " + id;
  const auto package = cmd.value("package").toString();
  const auto error   = ValidateValues(cmd.value("parameters").toArray(), values);
  if (!error.isEmpty()) return error;
  try {
    source = Read(root_, builds_.value(package))
                 .value(packages_.value(package).value("entry").toString());
    ++uses_[package];
    return {};
  } catch (const QString& reason) {
    return reason;
  }
}

void ExtensionRegistry::Release(const QString& package) { --uses_[package]; }

QString ExtensionRegistry::CheckEnabled(const QString& package, bool enabled) const {
  if (!builds_.contains(package)) return package;
  if (!enabled && uses_.value(package)) return "In use: " + package;
  if (enabled) {
    try {
      Read(root_, builds_.value(package));
    } catch (const QString& error) {
      return package + ": " + error;
    }
  }
  return {};
}
QString ExtensionRegistry::ApplyEnabled(const QJsonObject&              flags,
                                        const std::function<QString()>& save) {
  for (auto it = flags.begin(); it != flags.end(); ++it) {
    if (!it.value().isBool()) return it.key();
    const auto error = CheckEnabled(it.key(), it.value().toBool());
    if (!error.isEmpty()) return error;
  }
  const auto error = save();
  if (!error.isEmpty()) return error;
  for (auto it = flags.begin(); it != flags.end(); ++it)
    packages_[it.key()]["enabled"] = it.value();
  return {};
}
bool ExtensionRegistry::RetainProcessor(const QString& id) {
  const auto item = Entry(id);
  const auto pkg  = item.value("package").toString();
  if (item.value("point") != "export.image_processors" || !CheckEnabled(pkg, true).isEmpty())
    return false;
  ++uses_[pkg];
  return true;
}
bool ExtensionRegistry::SetEnabled(const QString& package, bool enabled) {
  if (!CheckEnabled(package, enabled).isEmpty()) return false;
  packages_[package]["enabled"] = enabled;
  return true;
}
}  // namespace altraw
