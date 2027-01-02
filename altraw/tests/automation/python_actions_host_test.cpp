//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <QBuffer>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QSettings>
#include <QTemporaryDir>

#include "automation/automation_gui_session_fixture.hpp"
#ifdef Q_OS_WIN
#include <windows.h>
#else
#include <csignal>
#endif

#include "app/extension_registry.hpp"
#include "ui/alcedo_main/automation/automation_command_support.hpp"
#include "ui/alcedo_main/automation/automation_plugin_commands.hpp"

namespace altraw::automation {
namespace {
using Code = AutomationErrorCode;
using namespace std::chrono_literals;

QJsonObject    Json(QByteArray text) { return QJsonDocument::fromJson(text).object(); }

constexpr auto script = R"py(import os, sys, time
def run(ctx, command, params):
    print("action-pid", os.getpid(), file=sys.stderr, flush=True)
    if command == "language":
        return {"language": ctx.language, "label": ctx.tr("run")}
    if command == "read":
        return {"pong": ctx.call("session.ping")["pong"], "params": params}
    if command == "nested":
        return ctx.call("plugins.execute", command="org.demo.read")
    if command == "take":
        return ctx.call("control.acquire")
    if command == "crash":
        os._exit(41)
    if command == "hang":
        time.sleep(60)
        return ctx.call("test.write")
    if command == "caught":
        try:
            ctx.call("test.absent")
        except Exception:
            return ctx.call("test.write")
    if command == "short":
        return ctx.call("test.wait", timeout_ms=400)
    if command == "wait":
        return ctx.call("test.wait")
    if command == "edit":
        ctx.call("editor.set", field="exposure", value=0.9)
        return ctx.call("editor.set", field="bad-field", value=1)
    if command == "write":
        return ctx.call("test.write")
    return ctx.call("editor.undo")
)py";

struct Installation {
  QByteArray     icon;
  QByteArray     translations;
  // macOS exposes the temporary folder through /var. The registry requires a canonical root.
  QTemporaryDir  dir{QDir::temp().canonicalPath() + "/PythonActionsHostTest-XXXXXX"};
  QJsonObject    manifest = Json(R"({
 "manifest_version":1,"api":1,"version":"3.2.1","entry":"main.py","description":"Optional",
 "commands":[{"id":"language","access":"read"},{"id":"read","access":"read","parameters":[
 {"id":"enabled","type":"switch","label":"Enabled","default":true},
 {"id":"mode","type":"choice","label":"Mode","choices":["a","b"],"default":"a"},
 {"id":"amount","type":"slider","label":"Amount","min":0,"max":1,"default":0.4}]},
 {"id":"deny","access":"read"},{"id":"take","access":"read"},{"id":"nested","access":"write"},
 {"id":"edit","access":"write","when":"editor.active"},{"id":"hang","access":"write"},
 {"id":"crash","access":"write"},{"id":"wait","access":"write"},{"id":"caught","access":"write"},{"id":"short","access":"write"},{"id":"write","access":"write"}],
 "contributes":[{"id":"tools","point":"library.utilities","open":"panel","after":"builtin.search","before":"builtin.background-tasks"},
 {"id":"panel","point":"editor.floating.panels","source":"view.json"},
 {"id":"process","point":"export.image_processors","access":"write"},
 {"id":"settings","point":"export.settings.sections","after":"builtin.hdr","before":"builtin.queue","processor":"process","source":"view.json"},
 {"id":"menu","point":"menus.items","target":"builtin.library","command":"read","when":"selection.present"}]})");
  QByteArray     view = R"({"controls":[{"id":"group","type":"section","label":"Tools","controls":[
 {"id":"buttons","type":"grid","label":"Actions","controls":[{"id":"go","type":"button","label":"Go","command":"read"}]}]}]})";
  ExtensionBuild Install(QString id = "org.demo", QByteArray source = script) {
    EXPECT_TRUE(dir.isValid()) << dir.errorString().toStdString();
    EXPECT_EQ(dir.path(), QDir(dir.path()).canonicalPath());
    ExtensionBuild build{id, {}};
    manifest["id"] = id;
    EXPECT_TRUE(QDir(dir.path()).mkpath(id));
    auto put = [&](QString name, QByteArray data) {
      QFile file(dir.filePath(id + "/" + name));
      EXPECT_TRUE(file.open(QIODevice::WriteOnly));
      EXPECT_EQ(file.write(data), data.size());
      build.files[name] = QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
    };
    if (!translations.isEmpty()) {
      manifest["translations"] = "text.json";
      put("text.json", translations);
    }
    put("manifest.json", QJsonDocument(manifest).toJson());
    put("view.json", view);
    if (!icon.isEmpty())
      put(manifest.value("icon").toString() == "icon.png" ? "icon.png" : "icon.svg", icon);
    put("main.py", source);
    return build;
  }
  void Change(int index, QString key, QJsonValue value) {
    auto list               = manifest.value("contributes").toArray();
    auto obj                = list[index].toObject();
    obj[key]                = value;
    list[index]             = obj;
    manifest["contributes"] = list;
  }
};

QByteArray Png(int width, int height) {
  QBuffer buffer;
  buffer.open(QIODevice::WriteOnly);
  QImage image(width, height, QImage::Format_RGB32);
  image.fill(Qt::red);
  EXPECT_TRUE(image.save(&buffer, "PNG"));
  return buffer.data();
}

TEST(Discovery, StaticPngMetadataCanMentionTheAnimationChunkName) {
  Installation files;
  files.manifest["icon"] = "icon.png";
  QImage image(32, 32, QImage::Format_RGB32);
  image.fill(Qt::red);
  image.setText("Description", "No acTL chunk");
  QBuffer output(&files.icon);
  ASSERT_TRUE(output.open(QIODevice::WriteOnly));
  ASSERT_TRUE(image.save(&output, "PNG"));
  output.close();
  ASSERT_TRUE(files.icon.contains("acTL"));
  ExtensionRegistry registry(files.dir.path(), {files.Install()});
  const auto        package = registry.Packages().value("org.demo");
  EXPECT_TRUE(package.value("enabled").toBool()) << package.value("error").toString().toStdString();
}

TEST(Discovery, SectionAvailabilityFollowsItsParentAndExportProcessor) {
  Installation files;
  files.Change(2, "when", "selection.present");
  auto entries = files.manifest.value("contributes").toArray();
  entries.append(
      Json(R"({"id":"page","point":"settings.pages","when":"project.open","source":"view.json"})"));
  entries.append(
      Json(R"({"id":"group","point":"settings.sections","target":"page","source":"view.json"})"));
  files.manifest["contributes"] = entries;
  ExtensionRegistry registry(files.dir.path(), {files.Install()});
  const auto        all  = [](const QString&) { return true; };
  const auto        idle = [](const QString& key) { return key == "application.ready"; };
  ASSERT_EQ(registry.Entries("settings.sections", "org.demo.page", all).size(), 1);
  ASSERT_EQ(registry.Entries("export.settings.sections", {}, all).size(), 3);
  EXPECT_TRUE(registry.Entries("settings.sections", "org.demo.page", idle).isEmpty());
  EXPECT_EQ(registry.Entries("export.settings.sections", {}, idle).size(), 2);
}

TEST(Discovery, VerifiedArtworkAndPackageMetadataAreAvailableWithoutReopeningPaths) {
  Installation files;
  files.manifest["name"]   = "Example";
  files.manifest["author"] = "AltRaw";
  for (auto path : {"icon.svg", "icon.png"}) {
    files.manifest["icon"] = path;
    files.icon =
        QString(path).endsWith("png")
            ? Png(512, 1)
            : QByteArray(
                  R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1 512"><rect width="1" height="512"/></svg>)")
                  .leftJustified(256 * 1024, ' ');
    ExtensionRegistry registry(files.dir.path(), {files.Install()});
    auto              obj = registry.Packages().value("org.demo");
    ASSERT_TRUE(obj.value("enabled").toBool()) << obj.value("error").toString().toStdString();
    for (auto key : {"name", "author", "description", "version"})
      EXPECT_EQ(obj.value(key), files.manifest.value(key));
    EXPECT_EQ(QByteArray::fromBase64(obj.value("icon_data").toString().section(',', 1).toLatin1()),
              files.icon);
  }
}

TEST(Discovery, RejectsInvalidArtworkAndUnverifiedPathsBeforePublishingCommands) {
  Installation files;
  auto         reject = [&](QString path, QByteArray bytes) {
    files.manifest["icon"] = path;
    files.icon             = bytes;
    ExtensionRegistry registry(files.dir.path(), {files.Install()});
    auto              obj = registry.Packages().value("org.demo");
    EXPECT_TRUE(obj.value("error").toString().contains("icon"))
        << path.toStdString() << bytes.left(80).constData();
    EXPECT_TRUE(registry.Command("org.demo.read").isEmpty());
  };
  reject("icon.png", Png(513, 1));
  // Insert an animation control chunk after the PNG header.
  reject("icon.png", Png(2, 2).insert(33, QByteArray::fromHex("000000086163544c0000000100000000b42de9a0")));
  reject("icon.png", Png(2, 2).chopped(5));
  reject("icon.png", "broken");
  reject("icon.svg", Png(1, 1));
  for (auto svg :
       {R"(<svg width="0" height="1"/>)", R"(<svg viewBox="0 0 512 513"/>)",
        R"(<svg width="513" height="1" viewBox="0 0 1 1"/>)", R"(<svg/>)",
        R"(<svg width="1" height="1"><script/></svg>)",
        R"(<svg width="1" height="1"><image href="file:///x"/></svg>)",
        R"(<svg width="1" height="1" onload="x"/>)",
        R"(<svg width="1" height="1"><animate/></svg>)", R"(<svg width="1" height="1">)"})
    reject("icon.svg", svg);
  QByteArray valid = R"(<svg width="1" height="1"><circle r="1"/></svg>)";
  reject("icon.svg", valid.leftJustified(256 * 1024 + 1, ' '));
  reject("../icon.svg", valid);
  reject("unlisted.svg", valid);
  reject("icon.html", valid);
}

TEST(Discovery, SettingsOverlayAndSectionsRespectNativeAnchors) {
  Installation files;
  auto         entries = files.manifest.value("contributes").toArray();
  entries.append(Json(R"({"id":"options","point":"settings.overlays","source":"view.json"})"));
  entries.append(Json(
      R"({"id":"prefs","point":"settings.sections","target":"builtin.extensions","after":"builtin.installed","before":"builtin.python","source":"view.json"})"));
  entries.append(Json(
      R"({"id":"adjust","point":"editor.adjustments.sections","target":"builtin.tone","source":"view.json"})"));
  entries.append(Json(
      R"({"id":"rail","point":"editor.rail.items","after":"builtin.history","before":"builtin.versions","open":"panel"})"));
  files.manifest["contributes"] = entries;
  ExtensionRegistry registry(files.dir.path(), {files.Install()});
  const auto        show = [](auto) { return true; };
  EXPECT_EQ(registry.Entries("settings.overlays", {}, show).size(), 1);
  EXPECT_EQ(registry.Entries("settings.pages", {}, show).size(), 1);
  auto sections = registry.Entries("settings.sections", "builtin.extensions", show);
  ASSERT_EQ(sections.size(), 3);
  EXPECT_EQ(sections.at(1).toObject().value("id"), "org.demo.prefs");
  EXPECT_EQ(registry.Entries("editor.adjustments.sections", "builtin.tone", show).size(), 1);
  EXPECT_EQ(registry.Entries("editor.rail.items", {}, show).at(2).toObject().value("id"),
            "org.demo.rail");
}

bool Available(const QString&) { return true; }

TEST(Discovery, ReversedBuildOrderPreservesAnchorsAndQualifiedTiesWithoutExecutingCode) {
  Installation files;
  auto         marker = files.dir.filePath("started");
  auto         source = "open(r'" + marker.toUtf8() + "','w').close()";
  auto         a = files.Install("org.aaa", source), b = files.Install("org.bbb", source);
  files.Install("org.unlisted", source);
  ExtensionRegistry first(files.dir.path(), {a, b}), second(files.dir.path(), {b, a});
  EXPECT_EQ(first.Packages().size(), 2);
  EXPECT_TRUE(first.Command("org.unlisted.read").isEmpty());
  auto items = first.Entries("library.utilities", {}, Available);
  ASSERT_EQ(items.size(), 5) << QJsonDocument(first.Packages().value(a.id)).toJson().constData();
  EXPECT_EQ(items, second.Entries("library.utilities", {}, Available));
  EXPECT_EQ(items[0].toObject().value("id"), "builtin.search");
  EXPECT_EQ(items[1].toObject().value("open"), "org.aaa.panel");
  EXPECT_EQ(items[2].toObject().value("open"), "org.bbb.panel");
  EXPECT_EQ(items[3].toObject().value("id"), "builtin.background-tasks");
  EXPECT_EQ(first.Entry("org.aaa.settings").value("processor"), "org.aaa.process");
  EXPECT_EQ(first.Entries("menus.items", "builtin.library", Available).size(), 2);
  EXPECT_TRUE(
      first.Entries("menus.items", "builtin.library", [](auto) { return false; }).isEmpty());
  EXPECT_FALSE(QFile::exists(marker));
}

TEST(Discovery, InvalidManifestOrViewPublishesNothingAndRetainsDiagnostic) {
  for (auto field : {"api", "manifest_version", "required_features", "entry", "version", "id",
                     "point", "target", "when", "open", "command", "before", "processor", "cycle",
                     "view", "access", "duplicate", "reserved", "digest"}) {
    SCOPED_TRACE(field);
    Installation  files;
    const QString key = field;
    if (key == "api" || key == "manifest_version")
      files.manifest[key] = 2;
    else if (key == "required_features")
      files.manifest[key] = QJsonArray{"future"};
    else if (key == "version")
      files.manifest[key] = "bad";
    else if (key == "entry")
      files.manifest[key] = "../main.py";
    else if (key == "id")
      files.Change(0, key, "read");
    else if (key == "cycle")
      files.Change(0, "after", "builtin.background-tasks");
    else if (key == "view")
      files.view.replace("\"read\"", "\"bad\"");
    else if (key == "processor")
      files.Change(3, key, "read");
    else if (key == "access")
      files.Change(2, key, "read");
    else if (key == "command" || key == "target")
      files.Change(4, key, "missing");
    else if (key != "duplicate" && key != "reserved" && key != "digest")
      files.Change(0, key, "missing");
    auto build = files.Install(key == "reserved" ? "builtin.demo" : "org.demo");
    if (key == "digest") build.files["main.py"] = "wrong";
    QList<ExtensionBuild> builds{build};
    if (key == "duplicate") builds.append(build);
    ExtensionRegistry registry(files.dir.path(), builds);
    EXPECT_TRUE(registry.Packages().value(build.id).contains("error"));
    EXPECT_TRUE(registry.Command(build.id + ".read").isEmpty());
    EXPECT_TRUE(registry.Entry(build.id + ".panel").isEmpty());
    EXPECT_EQ(registry.Entries("library.utilities", {}, Available).size(), 3);
  }
}

TEST(Discovery, CrossPackageCycleRejectsParticipantsAndPreservesIndependentPackage) {
  Installation files;
  auto         other = files.Install("org.other");
  files.Change(0, "before", "org.bbb.tools");
  auto a = files.Install("org.aaa");
  files.Change(0, "before", "org.aaa.tools");
  auto              b = files.Install("org.bbb");
  ExtensionRegistry registry(files.dir.path(), {a, b, other});
  EXPECT_TRUE(registry.Packages().value(a.id).contains("error"));
  EXPECT_TRUE(registry.Packages().value(b.id).contains("error"));
  EXPECT_FALSE(registry.Command("org.other.read").isEmpty());
}

bool Running(qint64 pid) {
#ifdef Q_OS_WIN
  HANDLE handle = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
  if (!handle) return false;
  const auto running = WaitForSingleObject(handle, 0) == WAIT_TIMEOUT;
  CloseHandle(handle);
  return running;
#else
  return kill(pid, 0) == 0;
#endif
}

class Actions : public ui::test::ApplicationModuleHostTestFixture {
 protected:
  Installation                               files_;
  std::unique_ptr<ui::ApplicationModuleHost> host_;
  std::unique_ptr<AutomationHostSession>     session_;
  int                                        writes_ = 0;
  std::optional<AutomationReply>             pending_;
  bool                                       connected_ = true;
  void                                       SetUp() override {
    ApplicationModuleHostTestFixture::SetUp();
    ui::ApplicationModuleHost::PackageServiceFactories factories;
    files_.translations  = R"({
      "en":{"run":"Run","Optional":"Optional","Tools":"Tools","Actions":"Actions","Go":"Go"},
      "zh-CN":{"run":"执行","Optional":"可选","Tools":"工具","Actions":"操作","Go":"开始"}
    })";
    factories.extensions = [this] {
      return ExtensionRegistry(files_.dir.path(), {files_.Install()});
    };
    host_ = std::make_unique<ui::ApplicationModuleHost>(
        nullptr, ui::ApplicationModuleHost::LifecycleObserver{}, factories);
    const auto package = host_->extensions().Packages().value("org.demo");
    ASSERT_TRUE(package.value("enabled").toBool())
        << package.value("error").toString().toStdString();
    AutomationHostSessionOptions options;
    options.host_mode    = "headless";
    options.session_dir  = files_.dir.path();
    options.session_name = "action";
    session_ = std::make_unique<AutomationHostSession>(host_.get(), options);
    QString error;
    ASSERT_TRUE(session_->Start(&error)) << error.toStdString();
    for (auto method : {"test.write", "test.wait"}) {
      AutomationCommandSpec spec;
      spec.method        = method;
      spec.changes_state = true;
      spec.params_schema = AutomationClosedParamsSchema();
      spec.result_schema = AutomationObjectSchema();
      spec.handler = [this, method](auto, AutomationReply reply) {
        if (QString(method) == "test.wait")
          pending_.emplace(std::move(reply));
        else
          reply.SendResult(QJsonObject{{"writes", ++writes_}});
      };
      ASSERT_TRUE(session_->registry().Register(std::move(spec)));
    }
  }
  void TearDown() override {
    pending_.reset();
    session_.reset();
    host_.reset();
    ApplicationModuleHostTestFixture::TearDown();
  }
  using Answer = std::shared_ptr<std::optional<AutomationResponse>>;
  Answer Start(QString command, QJsonObject values = {}, int timeout = 10000) {
    auto result = std::make_shared<std::optional<AutomationResponse>>();
    session_->registry().Dispatch(
        {1,
         "plugins.execute",
         {{"command", "org.demo." + command}, {"params", values}, {"timeout_ms", timeout}}},
        AutomationReply(1, [result](auto r) { *result = std::move(r); }), "socket:a",
        [this] { return connected_; });
    return result;
  }
  AutomationResponse Await(Answer result) {
    EXPECT_TRUE(WaitUntil([&] { return result->has_value(); }, 15s));
    return result->value_or(AutomationResponse{});
  }
  qint64 Pid(qint64 exclude = 0) {
    for (auto task : host_->background_tasks()->Tasks()) {
      for (auto entry : task.toMap().value("activity").toList()) {
        const auto text = entry.toMap().value("text").toString();
        if (text.startsWith("action-pid ")) {
          auto pid = text.mid(11).trimmed().toLongLong();
          if (pid != exclude) return pid;
        }
      }
    }
    return 0;
  }
};

TEST(Discovery, RejectsIncompleteTranslationBeforePublishingCommands) {
  Installation files;
  files.translations = R"({"en":{"run":"Run"},"zh-CN":{"run":""}})";
  ExtensionRegistry registry(files.dir.path(), {files.Install()});
  EXPECT_TRUE(registry.Command("org.demo.language").isEmpty());
  EXPECT_TRUE(
      registry.Packages().value("org.demo").value("error").toString().endsWith("translations"));
}

TEST_F(Actions, ScriptUsesTheHostLanguageWithoutAddingCommandParameters) {
  QSettings::setDefaultFormat(QSettings::IniFormat);
  QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, files_.dir.path());
  QCoreApplication::setOrganizationName("AltRawTests");
  QCoreApplication::setApplicationName("ActionLanguage");
  QSettings settings;
  settings.setValue("ui/language", "zh-CN");
  const auto chinese = Await(Start("language"));
  settings.setValue("ui/language", "en");
  const auto english = Await(Start("language"));
  settings.remove("ui/language");
  ASSERT_FALSE(chinese.error);
  ASSERT_FALSE(english.error);
  EXPECT_EQ(chinese.result.toObject(), Json(R"({"language":"zh-CN","label":"执行"})"))
      << QJsonDocument(chinese.result.toObject()).toJson().toStdString();
  EXPECT_EQ(english.result.toObject(), Json(R"({"language":"en","label":"Run"})"));
}

TEST_F(Actions, PrivateSdkReadsWithoutControlAndRejectsWritesAndAcquisition) {
  auto response = Await(Start("read", {{"mode", "b"}}));
  ASSERT_FALSE(response.error) << response.error->message.toStdString();
  EXPECT_EQ(response.result.toObject().value("pong"), true);
  EXPECT_EQ(response.result.toObject().value("params").toObject(),
            Json(R"({"enabled":true,"mode":"b","amount":0.4})"));
  for (auto command : {"deny", "take"}) {
    auto denied = Await(Start(command));
    ASSERT_TRUE(denied.error);
    EXPECT_EQ(denied.error->code, Code::Rejected);
  }
  EXPECT_FALSE(host_->agent_control()->held());
  EXPECT_FALSE(host_->agent_control()->Busy());
}

TEST_F(Actions, InvalidInputsContextAndChangedExecutableFailBeforeLaunch) {
  for (auto values :
       {R"({"enabled":1})", R"({"mode":"x"})", R"({"amount":2})", R"({"path":"main.py"})"}) {
    EXPECT_TRUE(Await(Start("read", Json(values))).error);
  }
  EXPECT_TRUE(Await(Start("edit")).error);
  EXPECT_TRUE(Await(Start("process")).error);
  auto& registry = host_->extensions();
  EXPECT_TRUE(registry.SetEnabled("org.demo", false));
  EXPECT_TRUE(Await(Start("read")).error);
  EXPECT_TRUE(registry.Entry("org.demo.panel").isEmpty());
  EXPECT_TRUE(registry.SetEnabled("org.demo", true));
  files_.Install("org.demo", "raise Exception()");
  auto result = Await(Start("read"));
  ASSERT_TRUE(result.error);
  EXPECT_TRUE(result.error->message.contains("main.py"));
  EXPECT_EQ(Pid(), 0);
}

TEST_F(Actions, ImplicitWriteReturnsResultAndExplicitOwnerSurvivesNestedRefusal) {
  EXPECT_EQ(Await(Start("write")).result.toObject().value("writes"), 1);
  auto* owner = host_->agent_control();
  ASSERT_EQ(owner->TryAcquire("parent", "socket:a"), ui::AgentControlRefusal::None);
  auto result = Await(Start("nested"));
  ASSERT_TRUE(result.error);
  EXPECT_EQ(result.error->code, Code::Rejected);
  EXPECT_TRUE(result.error->message.contains("plugins.execute"));
  EXPECT_EQ(Await(Start("write")).result.toObject().value("writes"), 2);
  EXPECT_TRUE(owner->Release("socket:a"));
}

TEST_F(Actions, CaughtSdkErrorCannotStartAnotherWrite) {
  auto response = Await(Start("caught"));
  ASSERT_TRUE(response.error);
  EXPECT_EQ(response.error->code, Code::MethodNotFound);
  EXPECT_TRUE(response.error->message.contains("test.absent"));
  EXPECT_EQ(writes_, 0);
}

TEST_F(Actions, SdkTimeoutReapsButKeepsControlUntilAdmittedWorkEnds) {
  auto answer = Start("short");
  ASSERT_TRUE(WaitUntil([&] { return pending_.has_value() && Pid() > 0; }, 5s));
  auto pid = Pid();
  ASSERT_TRUE(WaitUntil([&] { return !Running(pid); }, 5s));
  EXPECT_TRUE(host_->agent_control()->Busy());
  EXPECT_FALSE(answer->has_value());
  pending_->SendResult(QJsonObject{});
  auto response = Await(answer);
  ASSERT_TRUE(response.error);
  EXPECT_EQ(response.error->code, Code::Timeout);
  EXPECT_TRUE(response.error->message.contains("test.wait"));
  EXPECT_FALSE(host_->agent_control()->Busy());
}

TEST_F(Actions, CrashReapsProcessAndReportsExitCode) {
  auto result = Await(Start("crash"));
  ASSERT_TRUE(result.error);
  EXPECT_TRUE(result.error->message.contains("41")) << result.error->message.toStdString();
  ASSERT_GT(Pid(), 0);
  EXPECT_FALSE(Running(Pid()));
  EXPECT_FALSE(host_->agent_control()->Busy());
}

TEST_F(Actions, StopDuringAdmittedWriteWaitsForCompletionBeforeHandover) {
  auto* owner = host_->agent_control();
  ASSERT_EQ(owner->TryAcquire("parent", "socket:a"), ui::AgentControlRefusal::None);
  auto answer = Start("wait");
  ASSERT_TRUE(WaitUntil([&] { return pending_.has_value() && Pid() > 0; }, 5s));
  auto       pid   = Pid();
  const auto child = pending_->Caller();
  EXPECT_TRUE(child.startsWith("child:"));
  EXPECT_FALSE(host_->extensions().SetEnabled("org.demo", false));
  EXPECT_TRUE(Await(Start("write")).error);
  EXPECT_EQ(owner->TryAcquire("peer", "socket:b"), ui::AgentControlRefusal::HeldByOtherAgent);
  owner->Stop();
  ASSERT_TRUE(WaitUntil([&] { return !Running(pid); }, 5s));
  EXPECT_TRUE(owner->Busy());
  EXPECT_FALSE(answer->has_value());
  pending_->SendResult(QJsonObject{});
  auto result = Await(answer);
  ASSERT_TRUE(result.error);
  EXPECT_EQ(result.error->code, Code::ControlRevokedByUser);
  EXPECT_FALSE(owner->Busy());
  EXPECT_TRUE(host_->extensions().SetEnabled("org.demo", false));
  EXPECT_EQ(owner->TryAcquire("peer", "socket:b"), ui::AgentControlRefusal::None);
  EXPECT_TRUE(session_->registry().AdmitStateChange(child, "test.write"));
  EXPECT_TRUE(owner->Release("socket:b"));
  EXPECT_EQ(writes_, 0);
}

TEST_F(Actions, ClosingRealSocketRevokesImplicitActionAndReapsChild) {
  QLocalSocket socket;
  socket.connectToServer(session_->socket_name());
  ASSERT_TRUE(WaitUntil([&] { return socket.state() == QLocalSocket::ConnectedState; }, 5s));
  socket.write(SerializeAutomationMessage(
      AutomationRequest{1, "plugins.execute", {{"command", "org.demo.read"}}}));
  QJsonObject response;
  ASSERT_TRUE(WaitUntil(
      [&] {
        if (response.value("id") == 1) return true;
        while (socket.canReadLine()) {
          response = Json(socket.readLine());
          if (response.value("id") == 1) return true;
        }
        return false;
      },
      5s));
  EXPECT_TRUE(response.value("result").toObject().value("pong").toBool());
  const auto first = Pid();
  ASSERT_GT(first, 0);
  EXPECT_FALSE(Running(first));
  socket.write(SerializeAutomationMessage(
      AutomationRequest{2, "plugins.execute", {{"command", "org.demo.hang"}}}));
  ASSERT_TRUE(WaitUntil([&] { return Pid(first) > 0; }, 5s));
  auto pid = Pid(first);
  EXPECT_TRUE(Running(pid));
  socket.abort();
  ASSERT_TRUE(WaitUntil([&] { return !host_->agent_control()->Busy(); }, 5s));
  EXPECT_FALSE(Running(pid));
  EXPECT_EQ(writes_, 0);
}

TEST_F(Actions, DisconnectRevokesAndReapsBeforeAnotherClientWrites) {
  auto* owner = host_->agent_control();
  ASSERT_EQ(owner->TryAcquire("parent", "socket:a"), ui::AgentControlRefusal::None);
  auto answer = Start("hang");
  ASSERT_TRUE(WaitUntil([&] { return Pid() > 0; }, 5s));
  const auto pid = Pid();
  EXPECT_TRUE(Running(pid));
  connected_ = false;
  session_->registry().Disconnect("socket:a");
  EXPECT_TRUE(Await(answer).error);
  EXPECT_FALSE(Running(pid));
  EXPECT_EQ(owner->TryAcquire("peer", "socket:b"), ui::AgentControlRefusal::None);
  EXPECT_TRUE(owner->Release("socket:b"));
  EXPECT_EQ(writes_, 0);
}

TEST_F(Actions, TimeoutRevokesImplicitWriterAndReapsChild) {
  auto answer = Start("hang", {}, 2500);
  ASSERT_TRUE(WaitUntil([&] { return Pid() > 0; }, 2s));
  const auto pid      = Pid();
  auto       response = Await(answer);
  ASSERT_TRUE(response.error);
  EXPECT_EQ(response.error->code, Code::Timeout);
  ASSERT_TRUE(WaitUntil([&] { return !host_->agent_control()->Busy(); }, 5s));
  EXPECT_FALSE(Running(pid));
  EXPECT_TRUE(Await(Start("write")).error);
  EXPECT_EQ(writes_, 0);
}

TEST_F(AutomationGuiSessionFixture, ActionRetainsCommittedEditAndOriginalFailure) {
  Installation files;
  host_->extensions() = ExtensionRegistry(files.dir.path(), {files.Install()});
  auto request        = QJsonObject{{"command", "org.demo.edit"}};
  EXPECT_EQ(ErrorCode("plugins.execute", request), int(Code::ControlNotHeld));
  ASSERT_TRUE(Result("control.acquire").value("held").toBool());
  auto original = Call("editor.set", {{"field", "bad-field"}, {"value", 1}});
  ASSERT_TRUE(original && original->error);
  const auto before = host_->editor_session()->history_snapshot().commits.size();
  auto       result = Call("plugins.execute", request);
  ASSERT_TRUE(result && result->error);
  EXPECT_EQ(result->error->code, original->error->code);
  EXPECT_EQ(result->error->data, original->error->data);
  EXPECT_TRUE(result->error->message.contains(original->error->message))
      << result->error->message.toStdString();
  EXPECT_TRUE(result->error->message.contains("editor.set"));
  EXPECT_EQ(host_->editor_session()->history_snapshot().commits.size(), before + 1);
  EXPECT_FALSE(Result("control.release").value("held").toBool());
}
}  // namespace
}  // namespace altraw::automation
