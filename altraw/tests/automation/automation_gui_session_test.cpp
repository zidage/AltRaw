//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <QDeadlineTimer>
#include <QLocalSocket>

#include "automation/automation_gui_session_fixture.hpp"
#include "edit/scope/final_display_frame_tap.hpp"
#include "ui/alcedo_main/album_backend/editor_inspect_cards_model.hpp"

namespace altraw::automation {
namespace {
/// A socket client of the session that collects the notifications.
class WatchingClient {
 public:
  auto Connect(const QString& socket_name) -> bool {
    socket_.connectToServer(socket_name);
    return WaitUntil([this]() { return socket_.state() == QLocalSocket::ConnectedState; },
                     std::chrono::seconds(5));
  }

  /// Waits until a notification with @p method arrives and returns its params.
  auto WaitForNotification(const QString& method, std::chrono::milliseconds timeout)
      -> std::optional<QJsonObject> {
    std::optional<QJsonObject> found;
    WaitUntil(
        [&]() {
          buffer_.append(socket_.readAll());
          qsizetype newline = 0;
          while ((newline = buffer_.indexOf('\n')) >= 0) {
            const AutomationParseResult parsed = ParseAutomationLine(buffer_.left(newline));
            buffer_.remove(0, newline + 1);
            if (!parsed.message.has_value()) {
              continue;
            }
            if (const auto* notification = std::get_if<AutomationNotification>(&*parsed.message);
                notification != nullptr && notification->method == method && !found.has_value()) {
              found = notification->params;
            }
          }
          return found.has_value();
        },
        timeout);
    return found;
  }

  /// Drops the messages that arrived so far.
  void Drain() {
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    buffer_.append(socket_.readAll());
    buffer_.clear();
  }

 private:
  QLocalSocket socket_;
  QByteArray   buffer_;
};

class AutomationGuiSessionTest : public AutomationGuiSessionFixture {
 protected:
  auto SetExposure(double value) -> std::optional<AutomationResponse> {
    return Call(QStringLiteral("editor.set"), QJsonObject{{"field", "exposure"}, {"value", value}});
  }

  auto          control() -> ui::AgentControlOwner* { return host_->agent_control(); }

  /// The Color Grade entries of nodes.list.
  auto ColorGrades() -> QJsonArray {
    return Result(QStringLiteral("nodes.list")).value("color_grades").toArray();
  }

  /// Waits until the current document of the editor has a node with the id @p id.
  auto WaitForNode(const NodeId& id) -> bool {
    return WaitUntil(
        [&] {
          const auto document = host_->editor_session()->pipeline_document();
          return document && document->Graph().FindNode(id) != nullptr;
        },
        std::chrono::seconds(60));
  }

  /// As the user: inserts the Color Grade @p top_id directly before the display transform, and
  /// adds the Color Grade @p detached_id with no edge, as one topology commit each.
  void AddTopAndDetachedColorGrades(const NodeId& top_id, const NodeId& detached_id) {
    ui::EditorSessionController* editor   = host_->editor_session();
    const auto                   document = editor->pipeline_document();
    ASSERT_TRUE(document);
    const std::vector<NodeId> backbone = document->Graph().ImageBackboneNodeIds();
    ASSERT_GE(backbone.size(), 2U);
    const auto inserted =
        editor->SubmitInsertColorGradeAtTop(top_id, backbone[backbone.size() - 2]);
    ASSERT_FALSE(EditorSessionResultIsFailure(inserted.kind)) << inserted.message;
    ASSERT_TRUE(WaitForNode(top_id));

    const auto after_insert = editor->pipeline_document();
    auto       node         = CreateCleanColorGradeNode(detached_id);
    node->SetDisplayName(DefaultColorGradeDisplayName(after_insert->NextColorGradeNameNumber()));
    NodeGraphTopologyChange change;
    change.before_next_color_grade_name_number = after_insert->NextColorGradeNameNumber();
    change.after_next_color_grade_name_number  = change.before_next_color_grade_name_number + 1;
    NodeGraphInsertedNode added;
    added.node             = node->ToJson();
    added.final_node_index = static_cast<std::uint32_t>(after_insert->Graph().NodeCount());
    change.inserted_nodes.push_back(std::move(added));
    const auto edited = editor->SubmitNodeGraphTopologyEdit(change);
    ASSERT_FALSE(EditorSessionResultIsFailure(edited.kind)) << edited.message;
    ASSERT_TRUE(WaitForNode(detached_id));
  }
};

TEST_F(AutomationGuiSessionTest, AgentEditAppearsInControllerProjection) {
  const QJsonObject acquired =
      Result(QStringLiteral("control.acquire"), QJsonObject{{"holder_name", "test-agent"}});
  ASSERT_TRUE(acquired.value("held").toBool());
  EXPECT_EQ(acquired.value("holder_name").toString(), QStringLiteral("test-agent"));
  ASSERT_TRUE(control()->held());
  EXPECT_FALSE(host_->interaction_policy()->CanChangeStateAsUser());

  const QVariantMap snapshot_before = host_->editor_session()->adjustment_snapshot();
  const std::size_t commits_before  = host_->editor_session()->history_snapshot().commits.size();
  const auto        set             = SetExposure(1.25);
  ASSERT_TRUE(set.has_value());
  ASSERT_FALSE(set->error.has_value()) << set->error->message.toStdString();

  // The agent commit shows in the controller that QML reads.
  EXPECT_EQ(host_->editor_session()->history_snapshot().commits.size(), commits_before + 1);
  EXPECT_TRUE(host_->editor_session()->history_snapshot().can_undo);
  EXPECT_TRUE(
      WaitUntil([&] { return host_->editor_session()->adjustment_snapshot() != snapshot_before; },
                std::chrono::seconds(30)));
  EXPECT_NEAR(Result(QStringLiteral("editor.get"), QJsonObject{{"fields", QJsonArray{"exposure"}}})
                  .value("values")
                  .toObject()
                  .value("exposure")
                  .toDouble(),
              1.25, 1e-6);

  // The command ended: the agent task waits for the next command.
  const QVariantList tasks = host_->background_tasks()->Tasks();
  const auto         task  = std::find_if(tasks.begin(), tasks.end(), [&](const QVariant& value) {
    return value.toMap().value("id").toString() == control()->task_id();
  });
  ASSERT_NE(task, tasks.end());
  EXPECT_EQ(task->toMap().value("detail").toString(), ui::AgentControlOwner::WaitingDetail());

  // The user cannot write while the agent holds control.
  EXPECT_FALSE(host_->editor_session()->submitPatch(QStringLiteral("exposure"),
                                                    QStringLiteral("{\"exposure\":0.25}"), true));

  EXPECT_FALSE(Result(QStringLiteral("control.release")).value("held").toBool());
  EXPECT_TRUE(host_->interaction_policy()->CanChangeStateAsUser());
}

TEST_F(AutomationGuiSessionTest, StateChangeWithoutControlIsRejected) {
  EXPECT_FALSE(Result(QStringLiteral("control.get")).value("held").toBool());
  EXPECT_FALSE(
      Result(QStringLiteral("state.get")).value("control").toObject().value("held").toBool());
  const std::size_t commits_before = host_->editor_session()->history_snapshot().commits.size();
  EXPECT_EQ(
      ErrorCode(QStringLiteral("editor.set"), QJsonObject{{"field", "exposure"}, {"value", 1.0}}),
      static_cast<int>(AutomationErrorCode::ControlNotHeld));
  // A read runs without control.
  EXPECT_FALSE(Result(QStringLiteral("editor.history")).isEmpty());
  EXPECT_EQ(host_->editor_session()->history_snapshot().commits.size(), commits_before);

  // After the user stops the agent, its commands are refused until it acquires control again.
  ASSERT_TRUE(Result(QStringLiteral("control.acquire")).value("held").toBool());
  const QString agent_task_id = control()->task_id();
  ASSERT_TRUE(host_->background_tasks()->CancelTask(agent_task_id));
  EXPECT_TRUE(host_->interaction_policy()->CanChangeStateAsUser() ||
              WaitUntil([&] { return host_->interaction_policy()->CanChangeStateAsUser(); },
                        std::chrono::seconds(5)));
  EXPECT_EQ(
      ErrorCode(QStringLiteral("editor.set"), QJsonObject{{"field", "exposure"}, {"value", 1.0}}),
      static_cast<int>(AutomationErrorCode::ControlRevokedByUser));
  EXPECT_TRUE(Result(QStringLiteral("control.get")).value("revoked_by_user").toBool());
  EXPECT_EQ(host_->editor_session()->history_snapshot().commits.size(), commits_before);

  // The user told the agent to continue: the acquire succeeds without a step in the application
  // and the stopped agent task continues.
  ASSERT_TRUE(Result(QStringLiteral("control.acquire")).value("held").toBool());
  EXPECT_FALSE(Result(QStringLiteral("control.get")).value("revoked_by_user").toBool());
  EXPECT_EQ(control()->task_id(), agent_task_id);
  const auto set =
      Call(QStringLiteral("editor.set"),
           QJsonObject{{"field", "exposure"}, {"value", 1.0}, {"note", "agent: lift"}});
  ASSERT_TRUE(set.has_value());
  EXPECT_FALSE(set->error.has_value());
  EXPECT_EQ(host_->editor_session()->history_snapshot().commits.size(), commits_before + 1);

  // The agent task lists the command with its note and its outcome.
  QVariantList activity;
  for (const QVariant& value : host_->background_tasks()->Tasks()) {
    if (value.toMap().value("id").toString() == agent_task_id) {
      activity = value.toMap().value("activity").toList();
    }
  }
  ASSERT_FALSE(activity.isEmpty());
  const QVariantMap last = activity.back().toMap();
  EXPECT_TRUE(last.value("text").toString().startsWith(QStringLiteral("editor.set")));
  EXPECT_EQ(last.value("note").toString(), QStringLiteral("agent: lift"));
  EXPECT_EQ(last.value("state").toString(), QStringLiteral("succeeded"));
}

TEST_F(AutomationGuiSessionTest, UserEditSendsHistoryChangedToWatchingClient) {
  WatchingClient client;
  ASSERT_TRUE(client.Connect(session_->socket_name()));
  client.Drain();

  // The user edits in the GUI without an agent: the watching client hears of the commit.
  ASSERT_TRUE(host_->editor_session()->submitPatch(QStringLiteral("exposure"),
                                                   QStringLiteral("{\"exposure\":0.75}"), true));
  const auto history =
      client.WaitForNotification(QStringLiteral("history.changed"), std::chrono::seconds(60));
  ASSERT_TRUE(history.has_value()) << "no history.changed for the user edit";

  // Agent control changes reach the client too.
  ASSERT_TRUE(Result(QStringLiteral("control.acquire")).value("held").toBool());
  const auto changed =
      client.WaitForNotification(QStringLiteral("control.changed"), std::chrono::seconds(5));
  ASSERT_TRUE(changed.has_value());
  EXPECT_TRUE(changed->value("held").toBool());
}

// With a Color Grade selected in the window, the agent still reads and writes the fields of the
// Develop and DRT nodes, a partial crop write keeps the other crop properties, and a Color Grade
// field goes to the selected Color Grade. The selection does not change.
TEST_F(AutomationGuiSessionTest, OtherNodeFieldsStayReachableWhileColorGradeIsSelected) {
  ui::EditorNodeController nodes;
  nodes.set_editor_session(host_->editor_session());
  const auto document = host_->editor_session()->pipeline_document();
  ASSERT_TRUE(document && document->PrimaryGrade() != nullptr);
  const NodeId grade = document->PrimaryGrade()->Id();
  nodes.selectNode(QString::fromStdString(std::string(grade.Value())));
  ASSERT_EQ(host_->editor_session()->selected_node_id(), grade);
  ASSERT_TRUE(Result(QStringLiteral("control.acquire"), QJsonObject{{"holder_name", "test-agent"}})
                  .value("held")
                  .toBool());

  const auto read = [&](const QString& field) {
    return Result(QStringLiteral("editor.get"), QJsonObject{{"fields", QJsonArray{field}}})
        .value("values")
        .toObject()
        .value(field);
  };
  for (const QString field : {QStringLiteral("crop_rotate"), QStringLiteral("color_temp"),
                              QStringLiteral("odt"), QStringLiteral("exposure")}) {
    EXPECT_FALSE(read(field).isUndefined()) << field.toStdString() << " is not readable";
  }

  const auto set = [&](const QString& field, const QJsonValue& value) {
    const auto response =
        Call(QStringLiteral("editor.set"), QJsonObject{{"field", field}, {"value", value}});
    ASSERT_TRUE(response.has_value()) << field.toStdString() << " did not answer";
    EXPECT_FALSE(response->error.has_value())
        << field.toStdString() << ": " << response->error->message.toStdString();
  };
  set(QStringLiteral("crop_rotate"),
      QJsonObject{{"x", 0.1}, {"y", 0.1}, {"width", 0.8}, {"height", 0.8}});
  set(QStringLiteral("crop_rotate"), QJsonObject{{"y", 0.15}});
  const QJsonObject crop = read(QStringLiteral("crop_rotate")).toObject();
  EXPECT_NEAR(crop.value("x").toDouble(), 0.1, 1e-3);
  EXPECT_NEAR(crop.value("y").toDouble(), 0.15, 1e-3);
  EXPECT_NEAR(crop.value("width").toDouble(), 0.8, 1e-3);
  EXPECT_NEAR(crop.value("height").toDouble(), 0.8, 1e-3);

  set(QStringLiteral("color_temp"), QJsonObject{{"kelvin", 5000}});
  const QJsonObject white_balance = read(QStringLiteral("color_temp")).toObject();
  EXPECT_EQ(white_balance.value("mode").toString(), QStringLiteral("custom"));
  EXPECT_NEAR(white_balance.value("kelvin").toDouble(), 5000.0, 1.0);

  set(QStringLiteral("odt"), QJsonObject{{"method", "aces_2_0"}});
  EXPECT_EQ(read(QStringLiteral("odt")).toObject().value("method").toString(),
            QStringLiteral("aces_2_0"));

  set(QStringLiteral("exposure"), 1.0);
  EXPECT_NEAR(read(QStringLiteral("exposure")).toDouble(), 1.0, 1e-6);

  EXPECT_EQ(host_->editor_session()->selected_node_id(), grade);
  EXPECT_FALSE(Result(QStringLiteral("control.release")).value("held").toBool());
}

// The scopes show the current frame while an agent holds control, after the agent edits, opens,
// closes, and reopens images, and after control comes back to the user (#376). The visible
// Inspect rail requests the plots and keeps them active through each change of control.
TEST_F(AutomationGuiSessionTest, ScopesFollowTheCurrentImageThroughAgentControl) {
  const auto raw_files = CollectCiRawFiles();
  if (raw_files.size() < 2) {
    GTEST_SKIP() << "two CI RAW files are required for the image switch";
  }
  host_->import_export()->StartImport(ui::test::PathsToQStringList({raw_files.at(1)}));
  ASSERT_TRUE(
      WaitUntil([&] { return !host_->import_export()->ImportRunning(); }, std::chrono::minutes(2)));
  ASSERT_EQ(host_->import_export()->ImportFailed(), 0);
  ASSERT_TRUE(WaitUntil([&] { return host_->library()->Thumbnails().size() >= 2; },
                        std::chrono::seconds(30)));

  ui::EditorSessionController* editor          = host_->editor_session();
  ui::EditorScopeController*   scope           = editor->scope_controller();
  const uint                   first_element   = editor->element_id();
  const uint                   first_image_id  = editor->image_id();
  uint                         second_element  = 0;
  uint                         second_image_id = 0;
  for (const QVariant& value : host_->library()->Thumbnails()) {
    const QVariantMap item = value.toMap();
    if (item.value("elementId").toUInt() != first_element) {
      second_element  = item.value("elementId").toUInt();
      second_image_id = item.value("imageId").toUInt();
    }
  }
  ASSERT_NE(second_element, 0U);

  editor->inspect_cards()->setAreaShown(QString::fromLatin1(ui::EditorInspectCardsModel::kDockRail),
                                        true);
  ASSERT_TRUE(scope->visual_active());
  ASSERT_NE(scope->scope_mask(0), 0U);
  const auto* tap = dynamic_cast<const FinalDisplayFrameTapSink*>(scope->frame_tap());
  ASSERT_NE(tap, nullptr);
  // Each edit must produce its own sample. Give it a separate sampling interval from the
  // preceding image open, even when control changes immediately after the first plot appears.
  const auto next_sample_interval = [&] {
    const int fps = tap->GetScopeRequest().target_fps;
    if (fps <= 0) return true;
    const QDeadlineTimer interval(1000 / fps, Qt::PreciseTimer);
    return WaitUntil([&] { return interval.hasExpired(); }, std::chrono::seconds(2));
  };

  // Waits for a scope snapshot of @p image_id that is newer than @p after_generation.
  const auto wait_for_snapshot = [&](uint image_id, qulonglong after_generation) {
    return WaitUntil(
        [&] {
          return scope->has_snapshot() && scope->image_identity() == image_id &&
                 scope->scope_generation() > after_generation;
        },
        std::chrono::seconds(60));
  };
  ASSERT_TRUE(wait_for_snapshot(first_image_id, 0)) << "no scope before agent control";

  ASSERT_TRUE(Result(QStringLiteral("control.acquire"), QJsonObject{{"holder_name", "test-agent"}})
                  .value("held")
                  .toBool());
  ASSERT_TRUE(next_sample_interval());
  const qulonglong before_edit = scope->scope_generation();
  const auto       set         = SetExposure(1.25);
  ASSERT_TRUE(set.has_value());
  ASSERT_FALSE(set->error.has_value()) << set->error->message.toStdString();
  EXPECT_TRUE(wait_for_snapshot(first_image_id, before_edit)) << "no scope after the agent edit";

  const auto open = [&](uint element) {
    const QJsonObject opened = Result(QStringLiteral("editor.open"),
                                      QJsonObject{{"element_id", static_cast<qint64>(element)}});
    return static_cast<uint>(opened.value("element_id").toInteger());
  };
  ASSERT_EQ(open(second_element), second_element);
  EXPECT_TRUE(wait_for_snapshot(second_image_id, 0)) << "no scope after the agent image switch";

  ASSERT_TRUE(Result(QStringLiteral("editor.close")).value("closed").toBool());
  ASSERT_EQ(open(first_element), first_element);
  EXPECT_TRUE(wait_for_snapshot(first_image_id, 0)) << "no scope after the agent reopen";

  ASSERT_FALSE(Result(QStringLiteral("control.release")).value("held").toBool());
  ASSERT_TRUE(host_->interaction_policy()->CanChangeStateAsUser());
  ASSERT_TRUE(next_sample_interval());
  const qulonglong before_user_edit = scope->scope_generation();
  ASSERT_TRUE(
      editor->submitPatch(QStringLiteral("exposure"), QStringLiteral("{\"exposure\":0.5}"), true));
  EXPECT_TRUE(wait_for_snapshot(first_image_id, before_user_edit))
      << "no scope after control came back";

  host_->workspace_router()->OpenEditor(second_element, second_image_id);
  EXPECT_TRUE(wait_for_snapshot(second_image_id, 0)) << "no scope after the user image switch";
}

// nodes.list lists the backbone Color Grades from Develop to the display transform with their
// positions, then the detached Color Grade, with the hidden flag that the user set (#929).
TEST_F(AutomationGuiSessionTest, NodeListShowsBackboneOrderThenDetachedGradesWithFlags) {
  const QJsonArray initial = ColorGrades();
  ASSERT_FALSE(initial.isEmpty());
  for (qsizetype index = 0; index < initial.size(); ++index) {
    const QJsonObject entry = initial.at(index).toObject();
    EXPECT_EQ(entry.value("backbone_index").toInt(-1), static_cast<int>(index));
    EXPECT_FALSE(entry.value("detached").toBool());
    EXPECT_FALSE(entry.value("hidden").toBool());
  }

  const NodeId top_id{"grade.automation_top"};
  const NodeId detached_id{"grade.automation_detached"};
  ASSERT_NO_FATAL_FAILURE(AddTopAndDetachedColorGrades(top_id, detached_id));
  const auto hidden =
      host_->editor_session()->SubmitSetColorGradeEnabled(detached_id, /*enabled=*/false);
  ASSERT_FALSE(EditorSessionResultIsFailure(hidden.kind)) << hidden.message;
  ASSERT_TRUE(WaitUntil(
      [&] {
        const auto document = host_->editor_session()->pipeline_document();
        const auto* grade   = dynamic_cast<const ColorGradeNodeModel*>(
            document ? document->Graph().FindNode(detached_id) : nullptr);
        return grade != nullptr && !grade->Enabled();
      },
      std::chrono::seconds(60)));

  const QJsonArray grades = ColorGrades();
  ASSERT_EQ(grades.size(), initial.size() + 2);
  for (qsizetype index = 0; index < initial.size(); ++index) {
    EXPECT_EQ(grades.at(index).toObject().value("node_id"),
              initial.at(index).toObject().value("node_id"));
  }
  const QJsonObject top = grades.at(initial.size()).toObject();
  EXPECT_EQ(top.value("node_id").toString(), QStringLiteral("grade.automation_top"));
  EXPECT_EQ(top.value("backbone_index").toInt(-1), static_cast<int>(initial.size()));
  EXPECT_FALSE(top.value("detached").toBool());
  EXPECT_FALSE(top.value("hidden").toBool());
  EXPECT_EQ(top.value("mask_count").toInt(-1), 0);

  const QJsonObject detached = grades.at(initial.size() + 1).toObject();
  EXPECT_EQ(detached.value("node_id").toString(), QStringLiteral("grade.automation_detached"));
  EXPECT_TRUE(detached.value("backbone_index").isNull());
  EXPECT_TRUE(detached.value("detached").toBool());
  EXPECT_TRUE(detached.value("hidden").toBool());
  EXPECT_FALSE(detached.value("deletion_protected").toBool());
  EXPECT_FALSE(detached.value("name").toString().isEmpty());
}

// nodes.set_visibility hides and shows a Color Grade with one history commit each, the same
// value makes no commit, and the result is the new state. The user adapter stays refused while
// the agent holds control (#929).
TEST_F(AutomationGuiSessionTest, SetVisibilityHidesThenShowsWithOneCommitEach) {
  const auto document = host_->editor_session()->pipeline_document();
  ASSERT_TRUE(document && document->PrimaryGrade() != nullptr);
  const NodeId  grade_id = document->PrimaryGrade()->Id();
  const QString grade    = QString::fromStdString(std::string(grade_id.Value()));
  ASSERT_TRUE(Result(QStringLiteral("control.acquire"), QJsonObject{{"holder_name", "test-agent"}})
                  .value("held")
                  .toBool());
  const auto commits = [&] { return host_->editor_session()->history_snapshot().commits.size(); };
  const auto enabled = [&] {
    const auto current = host_->editor_session()->pipeline_document();
    return current && current->PrimaryGrade() != nullptr && current->PrimaryGrade()->Enabled();
  };
  const auto set_visibility = [&](bool visible) {
    return Result(QStringLiteral("nodes.set_visibility"),
                  QJsonObject{{"node_id", grade}, {"visible", visible}});
  };

  const std::size_t before = commits();
  const QJsonObject hidden = set_visibility(false);
  EXPECT_EQ(hidden.value("node_id").toString(), grade);
  EXPECT_TRUE(hidden.value("hidden").toBool());
  EXPECT_FALSE(hidden.value("detached").toBool());
  EXPECT_GE(hidden.value("backbone_index").toInt(-1), 0);
  EXPECT_EQ(commits(), before + 1);
  EXPECT_FALSE(enabled());
  EXPECT_TRUE(host_->editor_session()->history_snapshot().can_undo);

  // The user adapter is refused while the agent holds control.
  EXPECT_TRUE(EditorSessionResultIsFailure(
      host_->editor_session()->SubmitSetColorGradeEnabled(grade_id, /*enabled=*/true).kind));

  // The same value makes no commit and answers with the current state.
  EXPECT_TRUE(set_visibility(false).value("hidden").toBool());
  EXPECT_EQ(commits(), before + 1);

  const QJsonObject shown = set_visibility(true);
  EXPECT_FALSE(shown.value("hidden").toBool());
  EXPECT_EQ(commits(), before + 2);
  EXPECT_TRUE(enabled());
  EXPECT_FALSE(Result(QStringLiteral("control.release")).value("held").toBool());
}

// nodes.set_visibility refuses an unknown id and a node that is not a Color Grade before any
// commit, and needs agent control in a GUI session (#929).
TEST_F(AutomationGuiSessionTest, SetVisibilityRejectsUnknownAndNonColorGradeIds) {
  const auto  commits  = [&] { return host_->editor_session()->history_snapshot().commits.size(); };
  const auto  document = host_->editor_session()->pipeline_document();
  ASSERT_TRUE(document);
  const auto backbone = document->Graph().ImageBackboneNodeIds();
  ASSERT_FALSE(backbone.empty());
  const QString develop = QString::fromStdString(std::string(backbone.front().Value()));
  const std::size_t before = commits();

  EXPECT_EQ(ErrorCode(QStringLiteral("nodes.set_visibility"),
                      QJsonObject{{"node_id", develop}, {"visible", false}}),
            static_cast<int>(AutomationErrorCode::ControlNotHeld));
  ASSERT_TRUE(Result(QStringLiteral("control.acquire"), QJsonObject{{"holder_name", "test-agent"}})
                  .value("held")
                  .toBool());

  for (const QString& id : {QStringLiteral("grade.missing"), develop}) {
    const auto response = Call(QStringLiteral("nodes.set_visibility"),
                               QJsonObject{{"node_id", id}, {"visible", false}});
    ASSERT_TRUE(response.has_value() && response->error.has_value()) << id.toStdString();
    EXPECT_EQ(response->error->code, AutomationErrorCode::InvalidParams) << id.toStdString();
    EXPECT_EQ(response->error->data.toObject().value("pointer").toString(),
              QStringLiteral("/node_id"));
  }
  EXPECT_EQ(commits(), before);
  EXPECT_FALSE(Result(QStringLiteral("control.release")).value("held").toBool());
}

}  // namespace
}  // namespace altraw::automation
