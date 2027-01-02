//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QObject>
#include <QString>
#include <chrono>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

#include "app/editor_session_types.hpp"
#include "automation/automation_gui_session_fixture.hpp"
#include "automation/automation_protocol.hpp"
#include "ui/alcedo_main/album_backend/editor_node_controller.hpp"
#include "ui/alcedo_main/album_backend/editor_scope_controller.hpp"
#include "ui/alcedo_main/album_backend/editor_session_controller.hpp"
#include "ui/alcedo_main/automation/automation_command_registry.hpp"
#include "ui/edit_viewer/frame_sink.hpp"

namespace altraw::automation {
namespace {

auto FindNode(const QJsonObject& graph, const QString& id) -> QJsonObject {
  for (const auto& value : graph.value("nodes").toArray()) {
    const auto node = value.toObject();
    if (node.value("node_id").toString() == id) return node;
  }
  return {};
}

auto Incoming(const QJsonObject& graph, const QString& id, const QString& port = "image")
    -> QJsonObject {
  for (const auto& value : graph.value("edges").toArray()) {
    const auto edge = value.toObject();
    if (edge.value("to_node").toString() == id && edge.value("to_port").toString() == port)
      return edge;
  }
  ADD_FAILURE() << "No edge to " << id.toStdString() << "." << port.toStdString();
  return {};
}

auto From(const QJsonObject& edge) -> QString { return edge.value("from_node").toString(); }

auto Ports(const QJsonObject& graph, const QString& id) -> QJsonArray {
  return FindNode(graph, id).value("inputs").toArray();
}

class AutomationNodeCommandsTest : public AutomationGuiSessionFixture {
 protected:
  void Acquire() {
    ASSERT_TRUE(Result("control.acquire", {{"holder_name", "node-test"}}).value("held").toBool());
  }

  auto Graph() -> QJsonObject { return Result("nodes.graph"); }

  /// Check the publication boundary on every effective write, including metadata-only changes.
  auto Write(const QString& method, QJsonObject params = {}) -> QString {
    SCOPED_TRACE(method.toStdString());
    const auto before = Result("editor.history");
    params.insert("note", method);
    const auto result  = Result(method, params);
    const auto history = Result("editor.history");
    const auto commits = history.value("commits").toArray();
    EXPECT_EQ(commits.size(), before.value("commits").toArray().size() + 1);
    EXPECT_NE(history.value("head_commit"), before.value("head_commit"));
    EXPECT_EQ(result.value("head_commit"), history.value("head_commit"));
    EXPECT_EQ(result.value("head_commit"), Graph().value("head_commit"));
    int current_count = 0;
    for (const auto& value : commits) {
      const auto current = value.toObject();
      if (current.value("position").toString() != "current") continue;
      ++current_count;
      EXPECT_EQ(current.value("parent_hash"), before.value("head_commit"));
      EXPECT_EQ(current.value("commit_hash"), result.value("head_commit"));
      EXPECT_EQ(current.value("author").toString(), "agent");
      EXPECT_EQ(current.value("note").toString(), method);
    }
    EXPECT_EQ(current_count, 1);
    return result.value("node_id").toString();
  }

  auto Insert(const QString& action, const QJsonObject& edge) -> QString {
    const auto id = Write("nodes.insert", {{"action", action}, {"edge", edge}});
    EXPECT_FALSE(id.isEmpty());
    EXPECT_EQ(FindNode(Graph(), id).value("type").toString(), "alcedo.node.color_grade");
    return id;
  }

  void Reject(const QString& method, const QJsonObject& params) {
    SCOPED_TRACE(method.toStdString());
    const auto before   = Graph();
    const auto response = Call(method, params);
    ASSERT_TRUE(response && response->error);
    EXPECT_TRUE(response->error->code == AutomationErrorCode::InvalidParams ||
                response->error->code == AutomationErrorCode::Rejected)
        << response->error->message.toStdString();
    EXPECT_FALSE(response->error->message.isEmpty());
    EXPECT_EQ(Graph(), before);
  }
};

/// Fail the real presentation call after the journal has accepted the edit.
class RefusingFrameSink final : public IFrameSink {
 public:
  void EnsureSize(int, int) override {}
  auto MapResourceForWrite(FrameMemoryDomain) -> FrameWriteMapping override {
    throw std::runtime_error("Test refused the frame mapping");
  }
  void UnmapResource() override {}
  void NotifyFrameReady(const FrameCompletionSubmission&) override {}
  auto GetWidth() const -> int override { return 1280; }
  auto GetHeight() const -> int override { return 720; }
};

TEST_F(AutomationNodeCommandsTest, FrameFailureReportsTheCommittedHead) {
  const auto        graph = Graph();
  const auto        grade = From(Incoming(graph, "drt"));
  const QJsonObject params{{"node_id", grade}, {"mix", 0.25}, {"note", "one change"}};
  ASSERT_EQ(ErrorCode("nodes.set_mix", params),
            static_cast<int>(AutomationErrorCode::ControlNotHeld));
  ASSERT_EQ(Graph(), graph);
  Acquire();
  const auto        count = Result("editor.history").value("commits").toArray().size();
  RefusingFrameSink refusal;
  auto*             scope = host_->editor_session()->scope_controller();
  scope->SetDownstreamSink(&refusal);
  const auto failed = Call("nodes.set_mix", params);
  scope->SetDownstreamSink(sink_.get());
  ASSERT_TRUE(failed && failed->error);
  EXPECT_EQ(failed->error->code, AutomationErrorCode::Failed);
  EXPECT_TRUE(failed->error->message.contains("Test refused the frame mapping"))
      << failed->error->message.toStdString();
  const auto data = failed->error->data.toObject();
  EXPECT_EQ(data.value("reason"), failed->error->message);
  const auto committed = Graph();
  ASSERT_NE(committed.value("head_commit"), graph.value("head_commit"));
  ASSERT_EQ(data.value("head_commit"), committed.value("head_commit"));
  EXPECT_EQ(FindNode(committed, grade).value("mix"), 0.25);
  EXPECT_EQ(Result("editor.history").value("commits").toArray().size(), count + 1);
  Write("nodes.set_mix", {{"node_id", grade}, {"mix", 0.5}});
  EXPECT_EQ(FindNode(Graph(), grade).value("mix"), 0.5);
  EXPECT_EQ(Result("editor.history").value("commits").toArray().size(), count + 2);
}

TEST_F(AutomationNodeCommandsTest, CheckoutWaitsForTheEditReplyAndPreservesTheEditedVersion) {
  Acquire();
  const auto grade = From(Incoming(Graph(), "drt"));
  Write("nodes.rename", {{"node_id", grade}, {"name", "Original"}});
  const auto initial = Graph();
  const auto branch  = Result("versions.branch", {{"name", "Mask work"}}).value("version_id");
  ASSERT_FALSE(branch.toString().isEmpty());
  ASSERT_NE(initial.value("version_id"), branch);
  // Submit the checkout as soon as the frame arrives, before the queued command reply.
  auto*      editor     = host_->editor_session();
  bool       started    = false;
  auto       checkout   = std::make_shared<std::optional<AutomationResponse>>();
  const auto connection = QObject::connect(
      editor, &ui::EditorSessionController::SessionResultObserved, editor,
      [&](const EditorSessionResult& result) {
        if (started || result.kind != EditorSessionResultKind::FramePresented) return;
        started = true;
        AutomationRequest request{QJsonValue(++next_id_),
                                  "versions.checkout",
                                  {{"version_id", initial.value("version_id")}}};
        session_->registry().Dispatch(
            request, AutomationReply(request.id, [checkout](AutomationResponse reply) {
              *checkout = std::move(reply);
            }));
      });
  const auto edit = Call("nodes.set_mix", {{"node_id", grade}, {"mix", 0.375}});
  QObject::disconnect(connection);
  ASSERT_TRUE(started);
  ASSERT_TRUE(edit && !edit->error);
  const auto head = edit->result.toObject().value("head_commit");
  ASSERT_FALSE(head.toString().isEmpty());
  ASSERT_TRUE(WaitUntil([&] { return checkout->has_value(); }, std::chrono::minutes(2)));
  ASSERT_TRUE((*checkout)->error);
  EXPECT_EQ((*checkout)->error->code, AutomationErrorCode::Busy);
  EXPECT_EQ(Graph().value("version_id"), branch);
  // The checkout is a new command after the edit reply. Its target still has the original graph.
  Result("versions.checkout", {{"version_id", initial.value("version_id")}});
  ASSERT_EQ(Graph(), initial);
  ASSERT_EQ(Result("versions.checkout", {{"version_id", branch}}).value("head_commit"), head);
  ASSERT_EQ(FindNode(Graph(), grade).value("mix"), 0.375);
  ASSERT_EQ(Result("editor.history").value("commits").toArray().size(), 2);
  Write("nodes.set_mix", {{"node_id", grade}, {"mix", 0.625}});
  EXPECT_EQ(FindNode(Graph(), grade).value("mix"), 0.625);
}

TEST_F(AutomationNodeCommandsTest, RewireKeepsTheOtherReaders) {
  Acquire();
  const auto initial = Graph();
  EXPECT_EQ(initial.value("version_id"), Result("editor.history").value("version_id"));
  EXPECT_EQ(initial.value("image_id").toInteger(), host_->editor_session()->image_id());
  const auto original = Incoming(initial, "drt");
  const auto shared   = From(original);
  const auto sibling  = Insert("parallel", original);
  const auto outer    = From(Incoming(Graph(), "drt"));
  const auto ports    = Ports(Graph(), outer);
  ASSERT_EQ(ports.size(), 2);
  const auto first  = ports.at(0).toString();
  const auto second = ports.at(1).toString();
  const auto other  = Incoming(Graph(), outer, second);
  ASSERT_EQ(From(other), sibling);
  const auto tip    = Insert("serial", Incoming(Graph(), outer, first));
  const auto nested = Insert("layer", Incoming(Graph(), outer, first));
  const auto inner  = From(Incoming(Graph(), outer, first));
  const auto third  = Write("mixers.add_input", {{"node_id", inner}});
  const auto before = Graph();
  const auto order  = Ports(before, inner);
  ASSERT_EQ(order.size(), 3);
  ASSERT_EQ(From(Incoming(before, third)), shared);
  ASSERT_EQ(From(Incoming(before, tip)), shared);
  ASSERT_EQ(From(Incoming(before, nested)), shared);
  EXPECT_EQ(FindNode(before, inner).value("mode").toString(), "normal");
  const auto left  = Incoming(before, inner, order[0].toString());
  const auto right = Incoming(before, inner, order[2].toString());
  ASSERT_EQ(From(left), tip);
  ASSERT_EQ(From(right), third);
  auto new_left  = left;
  auto new_right = right;
  new_left.insert("from_node", third);
  new_right.insert("from_node", tip);
  Write("nodes.rewire",
        {{"disconnect", QJsonArray{left, right}}, {"connect", QJsonArray{new_left, new_right}}});
  const auto after = Graph();
  EXPECT_EQ(after.value("nodes"), before.value("nodes"));
  EXPECT_EQ(Incoming(after, outer, second), other);
  EXPECT_EQ(Incoming(after, inner, order[0].toString()), new_left);
  EXPECT_EQ(Incoming(after, inner, order[2].toString()), new_right);
  EXPECT_EQ(Incoming(after, inner, order[1].toString()),
            Incoming(before, inner, order[1].toString()));
  int readers = 0;
  int owners  = 0;
  for (const auto& value : after.value("edges").toArray())
    readers += From(value.toObject()) == shared;
  for (const auto& value : after.value("nodes").toArray())
    owners += value.toObject().value("node_id").toString() == shared;
  EXPECT_EQ(readers, 3);
  EXPECT_EQ(owners, 1);
  Reject("nodes.move", {{"node_id", nested}, {"target_id", sibling}});
  Reject("nodes.remove", {{"node_id", shared}});
  Result("editor.undo");
  EXPECT_EQ(Graph(), before);
  Result("editor.redo");
  EXPECT_EQ(Graph(), after);
}

TEST_F(AutomationNodeCommandsTest, InvalidPortOrderKeepsTheHead) {
  const auto        edge = Incoming(Graph(), "drt");
  const QJsonObject insert{{"action", "parallel"}, {"edge", edge}};
  EXPECT_EQ(ErrorCode("nodes.insert", insert),
            static_cast<int>(AutomationErrorCode::ControlNotHeld));
  Acquire();
  const auto sibling = Insert("parallel", edge);
  const auto mixer   = From(Incoming(Graph(), "drt"));
  const auto ports   = Ports(Graph(), mixer);
  ASSERT_EQ(ports.size(), 2);
  Reject("mixers.reorder", {{"node_id", mixer}, {"order", QJsonArray{ports.at(0), ports.at(0)}}});
  Reject("mixers.reorder", {{"node_id", mixer}, {"order", QJsonArray{ports.at(0)}}});
  Reject("nodes.insert", insert);
  auto missing = edge;
  missing.remove("from_port");
  Reject("nodes.insert", {{"action", "serial"}, {"edge", missing}});
  auto extra = edge;
  extra.insert("unknown", 2);
  Reject("nodes.insert", {{"action", "serial"}, {"edge", extra}});
  Reject("nodes.rewire", {{"disconnect", QJsonArray{edge}}, {"connect", QJsonArray{}}});
  const auto live = Incoming(Graph(), "drt");
  Reject("nodes.rewire", {{"disconnect", QJsonArray{live}}, {"connect", QJsonArray{}}});
  Reject("mixers.remove", {{"node_id", mixer}, {"bypass", QJsonArray{}}});
  Reject("mixers.set_mode", {{"node_id", mixer}, {"mode", "screen"}});
  const QJsonArray reverse{ports.at(1), ports.at(0)};
  Write("mixers.reorder", {{"node_id", mixer}, {"order", reverse}});
  EXPECT_EQ(Ports(Graph(), mixer), reverse);
  Write("mixers.convert", {{"node_id", mixer}, {"kind", "layer"}});
  Write("mixers.set_mode", {{"node_id", mixer}, {"mode", "soft_light"}});
  EXPECT_EQ(FindNode(Graph(), mixer).value("mode").toString(), "soft_light");
  EXPECT_EQ(Ports(Graph(), mixer), reverse);
  const auto third = Write("mixers.add_input", {{"node_id", mixer}});
  const auto three = Ports(Graph(), mixer);
  ASSERT_EQ(three.size(), 3);
  const auto port = three.at(2).toString();
  const auto tip  = Insert("serial", Incoming(Graph(), mixer, port));
  Write("mixers.reconnect", {{"node_id", mixer}, {"port_id", port}, {"producer_id", third}});
  EXPECT_TRUE(FindNode(Graph(), tip).value("detached").toBool());
  EXPECT_EQ(From(Incoming(Graph(), mixer, port)), third);
  Write("mixers.remove_input", {{"node_id", mixer}, {"port_id", port}});
  EXPECT_TRUE(FindNode(Graph(), third).value("detached").toBool());
  EXPECT_EQ(Ports(Graph(), mixer), reverse);
  Reject("mixers.remove_input", {{"node_id", mixer}, {"port_id", port}});
  Write("mixers.remove", {{"node_id", mixer}, {"bypass", QJsonArray{edge}}});
  EXPECT_TRUE(FindNode(Graph(), mixer).isEmpty());
  EXPECT_TRUE(FindNode(Graph(), sibling).value("detached").toBool());
  EXPECT_EQ(Incoming(Graph(), "drt"), edge);
}

TEST_F(AutomationNodeCommandsTest, NamedBatchesPreserveSelectionAndReportCommittedFrameFailures) {
  ui::EditorNodeController nodes;
  auto*                    editor = host_->editor_session();
  nodes.set_editor_session(editor);
  const auto edge    = Incoming(Graph(), "drt");
  const auto primary = From(edge);
  nodes.selectNode(primary);
  Acquire();
  const auto sibling  = Insert("parallel", edge);
  const auto selected = editor->selected_node_id();
  ASSERT_EQ(selected, NodeId{primary.toStdString()});
  const auto values = [&](const QString& id) {
    return Result("editor.get", {{"node_id", id}, {"fields", QJsonArray{"exposure", "contrast"}}})
        .value("values")
        .toObject();
  };
  const auto        initial = values(primary);
  const QJsonObject exposure{{"field", "exposure"}, {"value", 1.25}};
  const QJsonObject contrast{{"field", "contrast"}, {"value", 12}};
  QJsonObject       params{
            {"node_id", sibling}, {"grouped", true}, {"changes", QJsonArray{exposure, contrast}}};
  Reject("editor.batch_set", {{"grouped", true}, {"changes", QJsonArray{exposure}}});
  Reject("editor.batch_set", {{"node_id", "drt"}, {"changes", QJsonArray{exposure}}});
  for (const auto& invalid : {exposure, QJsonObject{{"field", "film_grain"}, {"value", 15}},
                              QJsonObject{{"field", "contrast"}, {"value", 2000}}}) {
    auto bad           = params;
    bad["changes"]     = QJsonArray{exposure, invalid};
    const auto before  = values(sibling);
    const auto history = Result("editor.history");
    const auto reply   = Call("editor.batch_set", bad);
    ASSERT_TRUE(reply && reply->error);
    const auto data = reply->error->data.toObject();
    EXPECT_EQ(data.value("applied"), 0);
    EXPECT_EQ(data.value("pointer"),
              invalid.value("field") == "contrast" ? "/changes/1/value" : "/changes/1/field");
    EXPECT_EQ(Result("editor.history"), history);
    EXPECT_EQ(values(sibling), before);
  }
  const auto        count = Result("editor.history").value("commits").toArray().size();
  RefusingFrameSink refusal;
  editor->scope_controller()->SetDownstreamSink(&refusal);
  const auto failed = Call("editor.batch_set", params);
  editor->scope_controller()->SetDownstreamSink(sink_.get());
  ASSERT_TRUE(failed && failed->error);
  EXPECT_EQ(failed->error->code, AutomationErrorCode::Failed);
  EXPECT_TRUE(failed->error->message.contains("Test refused the frame mapping"));
  const auto data = failed->error->data.toObject();
  EXPECT_EQ(data.value("applied"), 2);
  EXPECT_EQ(data.value("head_commit"), Graph().value("head_commit"));
  EXPECT_EQ(Result("editor.history").value("commits").toArray().size(), count + 1);
  EXPECT_EQ(values(sibling).value("exposure"), 1.25);
  EXPECT_NEAR(values(sibling).value("contrast").toDouble(), 12, 1e-5);
  EXPECT_EQ(editor->selected_node_id(), selected);
  params.remove("grouped");
  params["changes"] = QJsonArray{QJsonObject{{"field", "exposure"}, {"value", 0.5}},
                                 QJsonObject{{"field", "contrast"}, {"value", 6}}};
  const auto result = Result("editor.batch_set", params);
  EXPECT_EQ(result.value("node_id"), sibling);
  EXPECT_EQ(result.value("values").toObject(), values(sibling));
  EXPECT_EQ(values(sibling).value("exposure"), 0.5);
  EXPECT_EQ(Result("editor.history").value("commits").toArray().size(), count + 3);
  EXPECT_EQ(values(primary), initial);
  EXPECT_EQ(editor->selected_node_id(), selected);
}

TEST_F(AutomationNodeCommandsTest, ExplicitExposureLeavesTheSelectedSiblingAlone) {
  ui::EditorNodeController nodes;
  nodes.set_editor_session(host_->editor_session());
  const auto edge     = Incoming(Graph(), "drt");
  const auto selected = From(edge);
  nodes.selectNode(selected);
  const auto selection = [&] { return host_->editor_session()->selected_node_id(); };
  ASSERT_EQ(selection(), NodeId{selected.toStdString()});
  Acquire();
  const auto sibling  = Insert("parallel", edge);
  const auto exposure = [&](const QString& id) {
    const auto result = Result("editor.get", {{"node_id", id}, {"fields", QJsonArray{"exposure"}}});
    EXPECT_EQ(result.value("node_id").toString(), id);
    return result.value("values").toObject().value("exposure").toDouble(-99);
  };
  const auto prior = exposure(selected);
  ASSERT_NE(prior, -99);
  const auto set =
      Result("editor.set", {{"node_id", sibling}, {"field", "exposure"}, {"value", 1.25}});
  EXPECT_EQ(set.value("node_id").toString(), sibling);
  EXPECT_DOUBLE_EQ(set.value("value").toDouble(), 1.25);
  EXPECT_DOUBLE_EQ(exposure(sibling), 1.25);
  EXPECT_DOUBLE_EQ(exposure(selected), prior);
  const auto all = Result("editor.get", {{"node_id", sibling}}).value("values").toObject();
  EXPECT_TRUE(all.contains("exposure"));
  EXPECT_FALSE(all.contains("crop_rotate"));
  EXPECT_FALSE(all.contains("film_grain"));
  Reject("editor.get", {{"node_id", sibling}, {"fields", QJsonArray{"film_grain"}}});
  Reject("editor.set", {{"node_id", sibling}, {"field", "film_grain"}, {"value", 35}});
  Reject("editor.get", {{"node_id", sibling}, {"fields", QJsonArray{"odt"}}});
  Reject("editor.set",
         {{"node_id", sibling}, {"field", "crop_rotate"}, {"value", QJsonObject{{"x", 0.1}}}});
  for (const auto& id : {QString("missing"), QString("develop"), From(Incoming(Graph(), "drt"))}) {
    Reject("editor.get", {{"node_id", id}});
    Reject("editor.set", {{"node_id", id}, {"field", "exposure"}, {"value", 2.0}});
  }
  EXPECT_EQ(selection(), NodeId{selected.toStdString()});
  EXPECT_DOUBLE_EQ(exposure(selected), prior);
  EXPECT_DOUBLE_EQ(exposure(sibling), 1.25);
}

TEST_F(AutomationNodeCommandsTest, UnfinishedConnectionsRefuseAgentWritesUntilCancelled) {
  Acquire();
  const auto detached  = Write("nodes.create");
  const auto committed = Graph();
  const auto primary   = From(Incoming(committed, "drt"));
  Result("control.release");
  ui::EditorNodeController nodes;
  nodes.set_editor_session(host_->editor_session());
  ASSERT_TRUE(nodes.requestConnect("develop", detached)) << nodes.last_error().toStdString();
  ASSERT_TRUE(nodes.incomplete_draft());
  Acquire();
  Reject("nodes.create", {});
  Reject("nodes.duplicate", {{"node_id", detached}});
  Reject("nodes.set_visibility", {{"node_id", primary}, {"visible", false}});
  Reject("editor.set", {{"node_id", primary}, {"field", "exposure"}, {"value", 1.5}});
  EXPECT_TRUE(nodes.incomplete_draft());
  EXPECT_EQ(Graph(), committed);
  Result("control.release");
  ASSERT_TRUE(nodes.cancelDraft());
  Acquire();
  Write("nodes.remove", {{"node_id", detached}});
  EXPECT_TRUE(FindNode(Graph(), detached).isEmpty());
}

TEST_F(AutomationNodeCommandsTest, OnlyAGradeCanBeDuplicatedAndTheOriginalStaysProtected) {
  Acquire();
  const auto initial = Graph();
  const auto grade   = From(Incoming(initial, "drt"));
  Reject("nodes.duplicate", {{"node_id", "drt"}});
  Reject("nodes.duplicate", {{"node_id", "missing"}});
  Insert("parallel", Incoming(initial, "drt"));
  Reject("nodes.duplicate", {{"node_id", From(Incoming(Graph(), "drt"))}});
  const auto before = Graph();
  const auto id     = Write("nodes.duplicate", {{"node_id", grade}});
  ASSERT_FALSE(id.isEmpty());
  EXPECT_NE(id, grade);
  EXPECT_EQ(FindNode(Graph(), grade), FindNode(before, grade));
  EXPECT_EQ(FindNode(Graph(), id).value("detached"), true);
  EXPECT_EQ(FindNode(Graph(), id).value("deletion_protected"), false);
  EXPECT_EQ(FindNode(Graph(), grade).value("deletion_protected"), true);
  EXPECT_EQ(Graph().value("edges"), before.value("edges"));
  Write("nodes.remove", {{"node_id", id}});
  EXPECT_EQ(Graph().value("nodes"), before.value("nodes"));
}

TEST_F(AutomationNodeCommandsTest, GradeChangesRespectProtectionAndKeepUserAttribution) {
  const auto edge    = Incoming(Graph(), "drt");
  const auto primary = From(edge);
  const auto before  = Graph().value("head_commit");
  const auto user =
      host_->editor_session()->SubmitSetColorGradeEnabled(NodeId{primary.toStdString()}, false);
  ASSERT_FALSE(EditorSessionResultIsFailure(user.kind));
  ASSERT_TRUE(
      WaitUntil([&] { return Graph().value("head_commit") != before; }, std::chrono::seconds(30)));
  const auto history = Result("editor.history").value("commits").toArray();
  ASSERT_FALSE(history.isEmpty());
  ASSERT_EQ(history.first().toObject().value("position").toString(), "current");
  EXPECT_EQ(history.first().toObject().value("author").toString(), "user");
  Acquire();
  Write("nodes.set_visibility", {{"node_id", primary}, {"visible", true}});
  const auto detached = Write("nodes.create");
  ASSERT_TRUE(FindNode(Graph(), detached).value("detached").toBool());
  Write("nodes.rename", {{"node_id", detached}, {"name", "Sky"}});
  Write("nodes.set_mix", {{"node_id", detached}, {"mix", 0.375}});
  Write("nodes.set_protection", {{"node_id", detached}, {"deletion_protected", true}});
  const auto locked = Graph();
  const auto grade  = FindNode(locked, detached);
  EXPECT_EQ(grade.value("name").toString(), "Sky");
  EXPECT_DOUBLE_EQ(grade.value("mix").toDouble(), 0.375);
  EXPECT_TRUE(grade.value("deletion_protected").toBool());
  Reject("nodes.remove", {{"node_id", detached}});
  Reject("nodes.set_mix", {{"node_id", detached}, {"mix", 1.1}});
  Reject("nodes.rename", {{"node_id", detached}, {"name", "  "}});
  Result("nodes.set_protection", {{"node_id", detached}, {"deletion_protected", true}});
  Result("nodes.set_mix", {{"node_id", detached}, {"mix", 0.375}});
  EXPECT_EQ(Graph(), locked);
  Write("nodes.set_protection", {{"node_id", detached}, {"deletion_protected", false}});
  Write("nodes.remove", {{"node_id", detached}});
  EXPECT_TRUE(FindNode(Graph(), detached).isEmpty());
  const auto serial = Insert("serial", edge);
  Write("nodes.move", {{"node_id", serial}, {"target_id", primary}});
  EXPECT_EQ(From(Incoming(Graph(), primary)), serial);
  EXPECT_EQ(Incoming(Graph(), "drt"), edge);
  Write("nodes.remove", {{"node_id", serial}});
  EXPECT_TRUE(FindNode(Graph(), serial).isEmpty());
  EXPECT_EQ(Incoming(Graph(), "drt"), edge);
}

}  // namespace
}  // namespace altraw::automation
