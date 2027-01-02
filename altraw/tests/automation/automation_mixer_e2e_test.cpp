//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <QColor>
#include <QDeadlineTimer>
#include <QFile>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLocalSocket>
#include <QString>
#include <algorithm>
#include <array>
#include <cmath>
#include <random>
#include <utility>

#include "automation/automation_protocol.hpp"
#include "automation/automation_session_file.hpp"
#include "automation_editor_e2e_session.hpp"

namespace altraw::automation {
namespace {

/// Find a node by the ID or type returned for this project.
auto Find(const QJsonObject& graph, const QString& field, const QJsonValue& value) -> QJsonObject {
  for (const auto& node : graph.value("nodes").toArray())
    if (node.toObject().value(field) == value) return node.toObject();
  ADD_FAILURE() << "No node for " << field.toStdString() << " = " << value.toString().toStdString();
  return {};
}

/// Resolve a binding from the current graph, including both port names.
auto Input(const QJsonObject& graph, const QJsonValue& node, const QJsonValue& port = "image")
    -> QJsonObject {
  for (const auto& value : graph.value("edges").toArray()) {
    const auto edge = value.toObject();
    if (edge.value("to_node") == node && edge.value("to_port") == port) return edge;
  }
  ADD_FAILURE() << "Missing input " << node.toString().toStdString() << "."
                << port.toString().toStdString();
  return {};
}

auto DisplayInput(const QJsonObject& graph) -> QJsonObject {
  return Input(graph, Find(graph, "type", "alcedo.node.drt").value("node_id"));
}

/// Two concentric masks leave a wide ring with a fully excluded center.
auto Radial(const QJsonValue& grade, double radius) -> QJsonObject {
  return {{"node_id", grade},
          {"kind", "radial"},
          {"geometry", QJsonObject{{"center", QJsonObject{{"x", 0.5}, {"y", 0.5}}},
                                   {"radius_x", radius},
                                   {"radius_y", radius},
                                   {"rotation", 0},
                                   {"inner_feather", 0.01},
                                   {"outer_feather", 0.01}}}};
}

auto Exposure(const QJsonValue& grade, double value) -> QJsonObject {
  return {{"node_id", grade}, {"field", "exposure"}, {"value", value}};
}

/// Check the changed and excluded pixels in one pair of previews. Ignore feather boundaries.
void CheckRing(const QImage& before, const QImage& after, const QImage& coverage) {
  ASSERT_FALSE(before.isNull());
  ASSERT_EQ(before.size(), after.size());
  ASSERT_EQ(before.size(), coverage.size());
  const int side   = std::min(before.width(), before.height());
  int       inside = 0, excluded = 0, changed = 0;
  for (int y = 0; y < before.height(); ++y) {
    for (int x = 0; x < before.width(); ++x) {
      const double r =
          std::hypot(x + 0.5 - before.width() * 0.5, y + 0.5 - before.height() * 0.5) / side;
      const auto a = before.pixelColor(x, y), b = after.pixelColor(x, y),
                 m = coverage.pixelColor(x, y);
      for (const auto c :
           {a.redF(), a.greenF(), a.blueF(), b.redF(), b.greenF(), b.blueF(), m.redF()})
        if (!std::isfinite(c) || c < 0 || c > 1) FAIL() << "Invalid preview at " << x << "," << y;
      if (r < 0.07) {
        ++excluded;
        ASSERT_EQ(m.red(), 0);
        ASSERT_EQ(a, b) << x << "," << y;
      } else if (r > 0.16 && r < 0.26) {
        ++inside;
        ASSERT_GE(m.red(), 254);
        if (qGray(b.rgb()) > qGray(a.rgb()) + 2) ++changed;
      }
    }
  }
  EXPECT_GT(excluded, 100);
  EXPECT_GT(inside, 100);
  EXPECT_GT(changed, inside / 4);
}

class AutomationMixerE2ETest : public test::AutomationEditorE2ETestBase {
 protected:
  auto Graph() -> QJsonObject { return Result("nodes.graph"); }
  auto Masks(const QJsonValue& grade) -> QJsonObject {
    return Result("masks.list", {{"node_id", grade}});
  }
  auto ReadExposure(const QJsonValue& grade) -> QJsonObject {
    return Result("editor.get", {{"node_id", grade}, {"fields", QJsonArray{"exposure"}}});
  }

  /// Assert one attributed parent-to-child transition and consistent reads on the target Grade.
  auto Edit(const QString& method, QJsonObject params, QJsonValue grade = {}, double exposure = 0)
      -> QJsonObject {
    SCOPED_TRACE(method.toStdString());
    const auto before = Result("editor.history");
    params["note"]    = method;
    const auto reply  = Result(method, params);
    if (grade.isNull()) grade = reply.value("node_id");
    const auto history = Result("editor.history");
    const auto head    = history.value("head_commit");
    EXPECT_FALSE(head.toString().isEmpty());
    EXPECT_NE(head, before.value("head_commit"));
    EXPECT_EQ(reply.value("head_commit"), head);
    const auto commits = history.value("commits").toArray();
    EXPECT_EQ(commits.size(), before.value("commits").toArray().size() + 1);
    int current = 0;
    for (const auto& entry : commits) {
      const auto item = entry.toObject();
      if (item.value("position") != "current") continue;
      ++current;
      EXPECT_EQ(item.value("commit_hash"), head);
      EXPECT_EQ(item.value("parent_hash"), before.value("head_commit"));
      EXPECT_EQ(item.value("author"), "agent");
      EXPECT_EQ(item.value("note"), method);
    }
    EXPECT_EQ(current, 1);
    const auto graph = Graph(), masks = Masks(grade), values = ReadExposure(grade);
    EXPECT_EQ(graph.value("version_id"), history.value("version_id"));
    EXPECT_EQ(Find(graph, "node_id", grade).value("type"), "alcedo.node.color_grade");
    EXPECT_EQ(graph.value("head_commit"), head);
    EXPECT_EQ(masks.value("head_commit"), head);
    EXPECT_EQ(masks.value("node_id"), grade);
    EXPECT_EQ(values.value("head_commit"), head);
    EXPECT_EQ(values.value("node_id"), grade);
    EXPECT_EQ(values.value("values").toObject().value("exposure"), exposure);
    return reply;
  }

  /// Check the returned PNG extent against the reported Vulkan preview dimensions.
  auto Preview(const QString& stem, QJsonValue grade = {}) -> QImage {
    QJsonObject params{
        {"file_stem", stem}, {"out_dir", root_}, {"compare", "none"}, {"long_edge", 384}};
    if (!grade.isNull()) params["mask"] = QJsonObject{{"node_id", grade}, {"mode", "mask"}};
    const auto current = Result("render.preview", params).value("current").toObject();
    QImage     image(current.value("path").toString());
    EXPECT_EQ(std::max(image.width(), image.height()), 384);
    EXPECT_EQ(current.value("width").toInt(), image.width());
    EXPECT_EQ(current.value("height").toInt(), image.height());
    return image;
  }
};

TEST_F(AutomationMixerE2ETest, GradeBatchUndoesTogether) {
  const auto project = StartWithOnePhoto("batch");
  ASSERT_FALSE(project.isEmpty());
  OpenPhoto();
  const auto primary = DisplayInput(Graph()).value("from_node");
  const auto local = Edit("nodes.insert", {{"action", "parallel"}, {"edge", DisplayInput(Graph())}})
                         .value("node_id");
  const auto values = [&](const QJsonValue& id) {
    return Result("editor.get", {{"node_id", id},
                                 {"fields", QJsonArray{"exposure", "shadows", "grade_sharpen",
                                                       "grade_sharpen_radius"}}})
        .value("values")
        .toObject();
  };
  const auto        sibling = values(primary), original = values(local);
  const auto        initial = Graph();
  const QJsonObject params{
      {"node_id", local},
      {"grouped", true},
      {"changes", QJsonArray{QJsonObject{{"field", "exposure"}, {"value", 1.25}},
                             QJsonObject{{"field", "shadows"}, {"value", 25}},
                             QJsonObject{{"field", "grade_sharpen"}, {"value", 12}},
                             QJsonObject{{"field", "grade_sharpen_radius"}, {"value", 2.5}}}}};
  const auto result = Edit("editor.batch_set", params, local, 1.25);
  EXPECT_EQ(result.value("node_id"), local);
  EXPECT_EQ(result.value("applied"), 4);
  const auto adjusted = values(local);
  EXPECT_EQ(result.value("values").toObject(), adjusted);
  EXPECT_NEAR(adjusted.value("shadows").toDouble(), 25, 1e-5);
  // The amount and radius belong to the same Sharpen model.
  EXPECT_EQ(adjusted.value("grade_sharpen"), 12);
  EXPECT_EQ(adjusted.value("grade_sharpen_radius"), 2.5);
  const auto saved = Graph(), history = Result("editor.history");
  EXPECT_EQ(Result("editor.batch_set", params), result);
  EXPECT_EQ(Result("editor.history"), history);
  const auto check = [&](bool edited) {
    EXPECT_EQ(Graph(), edited ? saved : initial);
    EXPECT_EQ(values(local), edited ? adjusted : original);
    EXPECT_EQ(values(primary), sibling);
  };
  check(true);
  Result("editor.undo");
  check(false);
  Result("editor.redo");
  check(true);
  ASSERT_TRUE(Result("editor.close").value("closed").toBool());
  Result("project.save");
  Stop();
  ASSERT_TRUE(StartWithProject(project));
  OpenPhoto();
  check(true);
  EXPECT_EQ(Result("editor.history"), history);
  Result("editor.undo");
  check(false);
  Result("editor.redo");
  check(true);
  Stop();
}

TEST_F(AutomationMixerE2ETest, ParallelBranchesShareTheGlobalGrade) {
  ASSERT_FALSE(StartWithOnePhoto("shared").isEmpty());
  OpenPhoto();
  const auto edge     = DisplayInput(Graph());
  const auto global   = edge.value("from_node");
  const auto upstream = Input(Graph(), global);
  const auto direct =
      Edit("nodes.insert", {{"action", "parallel"}, {"edge", edge}}).value("node_id");
  EXPECT_EQ(Input(Graph(), direct).value("from_node"), upstream.value("from_node"));
  EXPECT_EQ(Input(Graph(), global), upstream);
  Result("editor.undo");
  ASSERT_EQ(DisplayInput(Graph()), edge);
  // The serial edit replaces the redo path. The visible history length need not grow.
  const auto insert = Result("nodes.insert", {{"action", "serial"}, {"edge", edge}});
  const auto serial = insert.value("node_id");
  ASSERT_FALSE(serial.toString().isEmpty());
  ASSERT_EQ(insert.value("head_commit"), Graph().value("head_commit"));
  const auto output = DisplayInput(Graph());
  ASSERT_EQ(output.value("from_node"), serial);
  const auto parallel =
      Edit("nodes.insert", {{"action", "parallel"}, {"edge", output}}).value("node_id");
  const auto graph = Graph();
  const auto mixer = DisplayInput(graph).value("from_node");
  const auto ports = Find(graph, "node_id", mixer).value("inputs").toArray();
  ASSERT_EQ(ports.size(), 2);
  EXPECT_EQ(Input(graph, mixer, ports[0]).value("from_node"), serial);
  EXPECT_EQ(Input(graph, mixer, ports[1]).value("from_node"), parallel);
  for (const auto& grade : {serial, parallel}) {
    EXPECT_EQ(Input(graph, grade).value("from_node"), global);
    EXPECT_EQ(Input(graph, grade).value("from_port"), edge.value("from_port"));
  }
  const auto before   = Preview("shared-before");
  const auto original = ReadExposure(global).value("values").toObject().value("exposure");
  ASSERT_TRUE(original.isDouble());
  const auto brighter_ev = original.toDouble() + 1.0;
  Edit("editor.set", Exposure(global, brighter_ev), global, brighter_ev);
  const auto after = Preview("shared-after");
  ASSERT_FALSE(before.isNull());
  ASSERT_EQ(before.size(), after.size());
  int brighter = 0;
  for (int y = 0; y < before.height(); ++y)
    for (int x = 0; x < before.width(); ++x)
      if (qGray(after.pixel(x, y)) > qGray(before.pixel(x, y)) + 2) ++brighter;
  EXPECT_GT(brighter, before.width() * before.height() / 4);
  EXPECT_EQ(Graph().value("edges"), graph.value("edges"));
  Result("editor.undo");
  EXPECT_EQ(Preview("shared-restored"), before);
  Stop();
}

TEST_F(AutomationMixerE2ETest, MaskedBranchesSurviveRestart) {
  const auto project = StartWithOnePhoto("rings");
  ASSERT_FALSE(project.isEmpty());
  OpenPhoto();
  const auto sibling =
      Edit("nodes.insert", {{"action", "parallel"}, {"edge", DisplayInput(Graph())}})
          .value("node_id");
  const auto original = Graph();
  const auto version  = Result("versions.branch", {{"name", "Ring"}}).value("version_id");
  ASSERT_FALSE(version.toString().isEmpty());
  ASSERT_NE(version, original.value("version_id"));
  const auto parallel = Graph();
  const auto outer    = DisplayInput(parallel).value("from_node");
  const auto mixer    = Find(parallel, "node_id", outer);
  ASSERT_EQ(mixer.value("type"), "alcedo.node.parallel_mixer");
  const auto ports = mixer.value("inputs").toArray();
  ASSERT_EQ(ports.size(), 2);
  const auto other = Input(parallel, outer, ports.at(1));
  ASSERT_EQ(other.value("from_node"), sibling);
  const auto grade =
      Edit("nodes.insert", {{"action", "layer"}, {"edge", Input(parallel, outer, ports.at(0))}})
          .value("node_id");
  const auto nested = Graph();
  const auto inner  = Input(nested, outer, ports.at(0)).value("from_node");
  const auto layer  = Find(nested, "node_id", inner);
  ASSERT_EQ(layer.value("type"), "alcedo.node.layer_mixer");
  const auto order = layer.value("inputs").toArray();
  ASSERT_EQ(order.size(), 2);
  ASSERT_EQ(Input(nested, inner, order.at(1)).value("from_node"), grade);
  ASSERT_EQ(Input(nested, outer, ports.at(1)), other);

  const auto a = Edit("masks.add", Radial(grade, 0.32)).value("mask_id");
  ASSERT_FALSE(a.toString().isEmpty());
  ASSERT_EQ(Masks(grade).value("operand_order").toArray(), QJsonArray{a});
  const auto b = Edit("masks.add", Radial(grade, 0.11)).value("mask_id");
  ASSERT_FALSE(b.toString().isEmpty());
  ASSERT_NE(a, b);
  ASSERT_TRUE(Masks(grade).value("expression").isNull());
  Edit("masks.set_operation", {{"node_id", grade}, {"mask_id", b}, {"operation", "subtract"}});
  const auto ring = Masks(grade);
  ASSERT_EQ(ring.value("operand_order").toArray(), (QJsonArray{a, b}));
  ASSERT_EQ(ring.value("expression").toArray().size(), 3);
  ASSERT_EQ(ring.value("expression").toArray().at(2).toObject().value("op"), "subtract");
  const auto before = Preview("before");
  Edit("editor.set", Exposure(grade, 1.25), grade, 1.25);
  const auto adjusted       = Graph();
  const auto adjusted_masks = Masks(grade);
  CheckRing(before, Preview("after"), Preview("coverage", grade));

  const QJsonArray reversed{order.at(1), order.at(0)};
  Edit("mixers.reorder", {{"node_id", inner}, {"order", reversed}}, grade, 1.25);
  // Keep the actual replies for equality checks across a change of Version and process.
  const auto saved = Graph(), masks = Masks(grade), values = ReadExposure(grade);
  const auto history = Result("editor.history");
  ASSERT_EQ(saved.value("version_id"), version);
  ASSERT_EQ(Find(saved, "node_id", inner).value("inputs").toArray(), reversed);
  for (const auto& port : order) ASSERT_EQ(Input(saved, inner, port), Input(nested, inner, port));
  ASSERT_EQ(Input(saved, outer, ports.at(1)), other);
  ASSERT_EQ(masks.value("expression"), ring.value("expression"));
  ASSERT_EQ(masks.value("masks"), ring.value("masks"));
  ASSERT_EQ(Result("editor.undo").value("head_commit"), adjusted.value("head_commit"));
  ASSERT_EQ(Graph(), adjusted);
  ASSERT_EQ(Masks(grade), adjusted_masks);
  ASSERT_EQ(Result("editor.redo").value("head_commit"), saved.value("head_commit"));

  const auto check_saved = [&] {
    ASSERT_EQ(Graph(), saved);
    ASSERT_EQ(Masks(grade), masks);
    ASSERT_EQ(ReadExposure(grade), values);
    ASSERT_TRUE(Masks(sibling).value("masks").toArray().isEmpty());
    ASSERT_EQ(ReadExposure(sibling).value("values").toObject().value("exposure"), QJsonValue(0.0));
    ASSERT_EQ(Result("editor.history"), history);
  };
  ASSERT_NO_FATAL_FAILURE(check_saved());
  Result("versions.checkout", {{"version_id", original.value("version_id")}});
  ASSERT_EQ(Graph(), original);
  Result("versions.checkout", {{"version_id", version}});
  ASSERT_NO_FATAL_FAILURE(check_saved());
  ASSERT_TRUE(Result("editor.close").value("closed").toBool());
  Result("project.save");
  Stop();
  ASSERT_TRUE(StartWithProject(project));
  OpenPhoto();
  ASSERT_NO_FATAL_FAILURE(check_saved());
  Result("editor.undo");
  ASSERT_EQ(Graph(), adjusted);
  CheckRing(before, Preview("reopened"), Preview("reopened-mask", grade));
  Stop();
}

TEST_F(AutomationMixerE2ETest, RejectedCommandsKeepTheNextEditUsable) {
  ASSERT_FALSE(StartWithOnePhoto("recovery").isEmpty());
  OpenPhoto();
  const auto previous = DisplayInput(Graph());
  const auto sibling  = previous.value("from_node");
  const auto grade =
      Edit("nodes.insert", {{"action", "parallel"}, {"edge", previous}}).value("node_id");
  const auto graph = Graph();
  const auto mixer = DisplayInput(graph).value("from_node");
  const auto ports = Find(graph, "node_id", mixer).value("inputs").toArray();
  ASSERT_EQ(ports.size(), 2);
  const auto spare    = Result("mixers.add_input", {{"node_id", mixer}}).value("node_id");
  const auto extended = Find(Graph(), "node_id", mixer).value("inputs").toArray();
  ASSERT_EQ(extended.size(), 3);
  const auto retired = extended.at(2);
  ASSERT_EQ(Input(Graph(), mixer, retired).value("from_node"), spare);
  Result("mixers.remove_input", {{"node_id", mixer}, {"port_id", retired}});
  ASSERT_EQ(Find(Graph(), "node_id", mixer).value("inputs").toArray(), ports);
  const auto mask = Edit("masks.add", Radial(grade, 0.25)).value("mask_id");
  Edit("masks.update", {{"node_id", grade}, {"mask_id", mask}, {"deletion_protected", true}});
  ASSERT_EQ(Masks(grade).value("masks").toArray().size(), 1);
  ASSERT_TRUE(
      Masks(grade).value("masks").toArray().at(0).toObject().value("deletion_protected").toBool());
  ASSERT_FALSE(HasFailure());

  // Rebuild the IDs each run. Shuffle one of each refusal per round, even on different C++
  // libraries.
  constexpr unsigned           seed = 583912;
  std::mt19937                 random(seed);
  const std::array<QString, 5> reasons{"cycle", retired.toString(), "does not contain this mask",
                                       "Unlock", "/mix"};
  std::array<int, 5>           kinds{0, 1, 2, 3, 4};
  QFile                        log(session_dir_ + "/replay.jsonl");
  ASSERT_TRUE(log.open(QIODevice::WriteOnly));
  int    step     = 0;
  double exposure = 0;
  for (int round = 0; round < 10; ++round) {
    for (size_t n = kinds.size(); n > 1; --n) std::swap(kinds[n - 1], kinds[random() % n]);
    for (int kind : kinds) {
      QString     method;
      QJsonObject params;
      switch (kind) {
        case 0:
          method = "mixers.reconnect";
          params = {{"node_id", mixer}, {"port_id", ports.at(1)}, {"producer_id", mixer}};
          break;
        case 1:
          method = "mixers.reconnect";
          params = {{"node_id", mixer}, {"port_id", retired}, {"producer_id", spare}};
          break;
        case 2:
          method = "masks.update";
          params = {{"node_id", sibling}, {"mask_id", mask}, {"opacity", 0.4}};
          break;
        case 3:
          method = "masks.remove";
          params = {{"node_id", grade}, {"mask_id", mask}};
          break;
        case 4:
          method = "nodes.set_mix";
          params = {{"node_id", grade}, {"mix", 1.01 + random() % 10}};
          break;
      }
      const auto run = [&](bool valid) {
        ++step;
        const auto before = Result("editor.history"), prior = Graph(), rows = Masks(grade),
                   fields = ReadExposure(grade);
        ASSERT_FALSE(HasFailure());
        params["note"]             = QString("step %1").arg(step);
        const auto        reply    = Call(method, params);
        const auto        after    = Result("editor.history");
        const auto        old_head = before.value("head_commit"), head = after.value("head_commit");
        const QJsonObject record{
            {"seed", int(seed)},       {"step", step},        {"method", method},
            {"params", params},        {"reply", reply.json}, {"stderr", reply.stderr_text},
            {"exit", reply.exit_code}, {"before", old_head},  {"after", head}};
        const auto line = QJsonDocument(record).toJson(QJsonDocument::Compact);
        SCOPED_TRACE(line.toStdString());
        ASSERT_EQ(log.write(line + "\n"), line.size() + 1);
        ASSERT_TRUE(log.flush());
        if (valid) {
          ASSERT_EQ(reply.exit_code, 0);
          ASSERT_EQ(reply.json.value("head_commit"), head);
          ASSERT_NE(old_head, head);
          const auto entries = after.value("commits").toArray();
          ASSERT_EQ(entries.size(), before.value("commits").toArray().size() + 1);
          int current = 0;
          for (const auto& item : entries) {
            const auto row = item.toObject();
            if (row.value("position") != "current") continue;
            ++current;
            ASSERT_EQ(row.value("parent_hash"), old_head);
            ASSERT_EQ(row.value("commit_hash"), head);
            ASSERT_EQ(row.value("note"), params.value("note"));
          }
          ASSERT_EQ(current, 1);
          ASSERT_EQ(ReadExposure(grade).value("values").toObject().value("exposure"), exposure);
          ASSERT_EQ(Graph().value("edges"), prior.value("edges"));
          ASSERT_EQ(Masks(grade).value("masks"), rows.value("masks"));
        } else {
          ASSERT_EQ(reply.exit_code, 1);
          const auto error = reply.json.value("error").toObject();
          const int  code  = error.value("code").toInt();
          ASSERT_TRUE(code == -32602 || code == -32002);
          ASSERT_TRUE(error.value("message").toString().contains(reasons[kind]));
          ASSERT_EQ(after, before);
          ASSERT_EQ(Graph(), prior);
          ASSERT_EQ(Masks(grade), rows);
          ASSERT_EQ(ReadExposure(grade), fields);
        }
        ASSERT_FALSE(HasFailure());
      };
      ASSERT_NO_FATAL_FAILURE(run(false));
      // A valid named edit must still commit exactly once after each refusal.
      exposure = (exposure > 0 ? -0.25 : 0.25) * (1 + random() % 8);
      method   = "editor.set";
      params   = Exposure(grade, exposure);
      ASSERT_NO_FATAL_FAILURE(run(true));
    }
  }
  EXPECT_EQ(step, 100);
  Stop();
}

TEST_F(AutomationMixerE2ETest, LostReplyIsReconciledBeforeTheNextWrite) {
  ASSERT_FALSE(StartWithOnePhoto("lost_reply").isEmpty());
  OpenPhoto();
  const auto grade   = DisplayInput(Graph()).value("from_node");
  const auto before  = Head();
  // Break the socket before the client can parse a reply. Never resend masks.add.
  const auto session = ReadAutomationSessionFile(AutomationSessionFilePath(session_dir_, "e2e"));
  ASSERT_TRUE(session);
  QLocalSocket client;
  client.setReadBufferSize(1);
  client.connectToServer(session->socket_name);
  ASSERT_TRUE(client.waitForConnected());
  const auto request = SerializeAutomationMessage(
      AutomationRequest{QJsonValue(1), "masks.add", Radial(grade, 0.24)});
  ASSERT_EQ(client.write(request), request.size());
  ASSERT_TRUE(client.waitForReadyRead());
  client.abort();

  // A notification can precede the commit, and the write still owns the session until its
  // frame completes. Reconcile both through read-only calls without replaying masks.add.
  const QDeadlineTimer deadline(30000);
  QJsonObject          history;
  bool                 idle = false;
  do {
    history = Result("editor.history");
    if (history.value("head_commit") != before) {
      idle = Result("state.get").value("idle").toBool();
    }
    ASSERT_FALSE(HasFailure());
  } while (!idle && !deadline.hasExpired());
  ASSERT_TRUE(idle) << "The mask commit and write completion were not both observed";
  const auto listed = Masks(grade);
  ASSERT_EQ(listed.value("head_commit"), history.value("head_commit"));
  ASSERT_NE(history.value("head_commit"), before);
  ASSERT_EQ(history.value("commits").toArray().size(), 1);
  const auto rows = listed.value("masks").toArray();
  ASSERT_EQ(rows.size(), 1);
  const auto id = rows.at(0).toObject().value("mask_id");
  ASSERT_FALSE(id.toString().isEmpty());
  ASSERT_NEAR(rows.at(0).toObject().value("geometry").toObject().value("radius_x").toDouble(), 0.24,
              1e-6);
  Edit("masks.update", {{"node_id", grade}, {"mask_id", id}, {"name", "Portrait"}}, grade,
       ReadExposure(grade).value("values").toObject().value("exposure").toDouble());
  const auto updated = Masks(grade).value("masks").toArray();
  ASSERT_EQ(updated.size(), 1);
  EXPECT_EQ(updated.at(0).toObject().value("name"), "Portrait");
  EXPECT_EQ(updated.at(0).toObject().value("mask_id"), id);
  Stop();
}

TEST_F(AutomationMixerE2ETest, DuplicateGradeRemapsMasksAndSurvivesUndoRedoAndRestart) {
  const auto project = StartWithOnePhoto("duplicate");
  ASSERT_FALSE(project.isEmpty());
  OpenPhoto();
  const auto grade = Edit("nodes.insert", {{"action", "parallel"}, {"edge", DisplayInput(Graph())}})
                         .value("node_id");
  const auto a = Edit("masks.add", Radial(grade, 0.32)).value("mask_id");
  const auto b = Edit("masks.add", Radial(grade, 0.11)).value("mask_id");
  Edit("masks.set_operation", {{"node_id", grade}, {"mask_id", b}, {"operation", "subtract"}});
  Edit("nodes.set_mix", {{"node_id", grade}, {"mix", 0.5}});
  Edit("editor.set", Exposure(grade, 0.75), grade, 0.75);
  const auto before   = Graph();
  const auto original = Masks(grade);
  const auto pixels   = Preview("before-copy");
  const auto id       = Edit("nodes.duplicate", {{"node_id", grade}}, {}, 0.75).value("node_id");
  ASSERT_NE(id, grade);
  const auto after = Graph();
  const auto copy  = Find(after, "node_id", id);
  EXPECT_TRUE(copy.value("detached").toBool());
  EXPECT_EQ(copy.value("mix"), 0.5);
  EXPECT_EQ(after.value("edges"), before.value("edges"));
  EXPECT_EQ(Preview("after-copy"), pixels);
  const auto masks = Masks(id);
  const auto order = masks.value("operand_order").toArray();
  ASSERT_EQ(order.size(), 2);
  EXPECT_NE(order.at(0), order.at(1));
  for (const auto& mask : order) {
    EXPECT_NE(mask, a);
    EXPECT_NE(mask, b);
  }
  const auto expression = masks.value("expression").toArray();
  ASSERT_EQ(expression.size(), 3);
  EXPECT_EQ(expression.at(2).toObject().value("op"), "subtract");
  Result("editor.undo");
  EXPECT_EQ(Graph(), before);
  EXPECT_EQ(Masks(grade), original);
  Result("editor.redo");
  EXPECT_EQ(Graph(), after);
  EXPECT_EQ(Masks(id), masks);
  Edit("editor.set", Exposure(id, -0.25), id, -0.25);
  Edit("masks.update", {{"node_id", id}, {"mask_id", order.at(0)}, {"opacity", 0.25}}, id, -0.25);
  const auto saved       = Graph();
  const auto saved_masks = Masks(id);
  ASSERT_EQ(saved_masks.value("masks").toArray().at(0).toObject().value("opacity"), 0.25);
  ASSERT_TRUE(Result("editor.close").value("closed").toBool());
  Result("project.save");
  Stop();
  ASSERT_TRUE(StartWithProject(project));
  OpenPhoto();
  EXPECT_EQ(Graph(), saved);
  EXPECT_EQ(Masks(id), saved_masks);
  EXPECT_EQ(Masks(grade).value("masks"), original.value("masks"));
  EXPECT_EQ(ReadExposure(grade).value("values").toObject().value("exposure"), 0.75);
  EXPECT_EQ(ReadExposure(id).value("values").toObject().value("exposure"), -0.25);
  Stop();
}

TEST_F(AutomationMixerE2ETest, MaskedGradeTransfersButAMixerIsNeverFlattened) {
  const auto files = test::CollectCiRawFiles();
  ASSERT_GE(files.size(), 2u);
  ASSERT_FALSE(StartWithOnePhoto("transfer").isEmpty());
  ASSERT_EQ(ImportAndWait({files.at(1)}).value("state"), "succeeded");
  const auto items = ListItems();
  ASSERT_EQ(items.size(), 2);
  QJsonValue other;
  for (const auto& item : items) {
    auto id = item.toObject().value("element_id");
    if (id != element_) other = id;
  }
  ASSERT_TRUE(other.isDouble());
  OpenPhoto();
  const auto grade = DisplayInput(Graph()).value("from_node");
  Edit("masks.add", Radial(grade, 0.21), grade,
       ReadExposure(grade).value("values").toObject().value("exposure").toDouble());
  Edit("editor.set", Exposure(grade, 0.75), grade, 0.75);
  const auto source = Preview("source-mask", grade);
  ASSERT_FALSE(source.isNull());
  const auto copied =
      Result("adjustments.copy",
             {{"element_id", element_}, {"items", QJsonArray{QJsonObject{{"node_id", grade}}}}});
  ASSERT_FALSE(copied.value("package_id").toString().isEmpty());
  ASSERT_EQ(copied.value("skipped_ai_masks"), QJsonArray{});
  const auto paste = Result("adjustments.paste", {{"package_id", copied.value("package_id")},
                                                  {"element_ids", QJsonArray{other}},
                                                  {"note", "Portrait"}});
  const auto task  = Result("tasks.wait", {{"task_id", paste.value("task_id")}});
  ASSERT_EQ(task.value("state"), "succeeded");
  ASSERT_EQ(task.value("result").toObject().value("applied_ids").toArray(), QJsonArray{other});
  Result("editor.open", {{"element_id", other}});
  const auto target = DisplayInput(Graph()).value("from_node");
  ASSERT_EQ(ReadExposure(target).value("values").toObject().value("exposure"), 0.75);
  const auto rows = Masks(target).value("masks").toArray();
  ASSERT_EQ(rows.size(), 1);
  ASSERT_EQ(rows.at(0).toObject().value("kind"), "radial");
  const auto geometry = rows.at(0).toObject().value("geometry").toObject();
  // Paste preserves fractions of width and height. The CLI reports both radii in short-side
  // units. Use the uncropped previews to convert back, within one pixel of rounding.
  const auto pasted   = Preview("pasted-mask", target);
  ASSERT_FALSE(pasted.isNull());
  const auto fraction = [](double radius, const QImage& image, int axis) {
    return radius * std::min(image.width(), image.height()) / axis;
  };
  ASSERT_NEAR(fraction(geometry.value("radius_x").toDouble(), pasted, pasted.width()),
              fraction(0.21, source, source.width()), 1.0 / pasted.width());
  ASSERT_NEAR(fraction(geometry.value("radius_y").toDouble(), pasted, pasted.height()),
              fraction(0.21, source, source.height()), 1.0 / pasted.height());
  ASSERT_NEAR(geometry.value("center").toObject().value("y").toDouble(), 0.5, 1e-5);
  ASSERT_GE(qGray(pasted.pixel(pasted.width() / 2, pasted.height() / 2)), 254);
  ASSERT_EQ(qGray(pasted.pixel(0, 0)), 0);
  ASSERT_NEAR(geometry.value("center").toObject().value("x").toDouble(), 0.5, 1e-5);
  ASSERT_EQ(CommitCount(), 1);
  const auto commit = Result("editor.history").value("commits").toArray().at(0).toObject();
  ASSERT_EQ(commit.value("author"), "agent");
  ASSERT_EQ(commit.value("note"), "Portrait");
  Edit("nodes.insert", {{"action", "parallel"}, {"edge", DisplayInput(Graph())}});
  const auto branched = Graph();
  const auto versions  = Result("versions.list");
  const auto inspected = Result("adjustments.items", {{"element_id", other}});
  const auto support   = inspected.value("support").toObject();
  EXPECT_EQ(support.value("serial_items"), false);
  EXPECT_EQ(support.value("whole_graph"), true);
  EXPECT_EQ(support.value("whole_graph_paste"), true);
  EXPECT_EQ(support.value("skipped_ai_masks"), QJsonArray{});
  EXPECT_EQ(support.value("graph_error"), "");
  EXPECT_EQ(Find(inspected, "node_id", target).value("kind"), "color_grade");
  const auto partial =
      Call("adjustments.copy", {{"element_id", other},
                                {"whole_graph", true},
                                {"items", QJsonArray{QJsonObject{{"node_id", target}}}}});
  ASSERT_EQ(partial.exit_code, 1);
  EXPECT_EQ(partial.json.value("error").toObject().value("data").toObject().value("pointer"),
            "/items");
  const auto refused  = Call("adjustments.copy", {{"element_id", other}});
  ASSERT_EQ(refused.exit_code, 1) << refused.stderr_text.toStdString();
  ASSERT_TRUE(refused.json.value("error").toObject().value("message").toString().contains("serial"))
      << QJsonDocument(refused.json).toJson().toStdString();
  const QJsonObject request{
      {"element_id", other}, {"whole_graph", true}, {"version_id", branched.value("version_id")}};
  const auto graph_copy = Result("adjustments.copy", request);
  EXPECT_EQ(graph_copy.value("whole_graph"), true);
  ASSERT_FALSE(graph_copy.value("package_id").toString().isEmpty());
  ASSERT_FALSE(graph_copy.value("fingerprint").toString().isEmpty());
  EXPECT_EQ(Result("adjustments.copy", request).value("fingerprint"),
            graph_copy.value("fingerprint"));
  // A serial selection must still refuse a Mixer destination.
  const auto blocked = Call("adjustments.paste", {{"package_id", copied.value("package_id")},
                                                  {"element_ids", QJsonArray{other}}});
  ASSERT_EQ(blocked.exit_code, 1);
  EXPECT_TRUE(
      blocked.json.value("error").toObject().value("message").toString().contains("serial"));
  EXPECT_EQ(Result("versions.list"), versions);
  EXPECT_EQ(Graph(), branched);
  EXPECT_EQ(Masks(target).value("masks").toArray(), rows);
  Stop();
}

TEST_F(AutomationMixerE2ETest, MixerCopyPreservesBranchesOnAnotherPhoto) {
  const auto files = test::CollectCiRawFiles();
  ASSERT_GE(files.size(), 2u);
  const auto project = StartWithOnePhoto("graph-transfer");
  ASSERT_FALSE(project.isEmpty());
  ASSERT_EQ(ImportAndWait({files.at(1)}).value("state"), "succeeded");
  const auto items = ListItems();
  ASSERT_EQ(items.size(), 2);
  QJsonValue other;
  for (const auto& item : items) {
    const auto id = item.toObject().value("element_id");
    if (id != element_) other = id;
  }
  ASSERT_TRUE(other.isDouble());
  OpenPhoto();
  const auto primary = DisplayInput(Graph()).value("from_node");
  const auto local =
      Edit("nodes.insert", {{"action", "layer"}, {"edge", DisplayInput(Graph())}}).value("node_id");
  const auto mixer  = DisplayInput(Graph()).value("from_node");
  const auto inputs = Find(Graph(), "node_id", mixer).value("inputs").toArray();
  ASSERT_EQ(inputs.size(), 2);
  const QJsonArray order{inputs.at(1), inputs.at(0)};
  Edit("mixers.reorder", {{"node_id", mixer}, {"order", order}}, local);
  Edit("mixers.set_mode", {{"node_id", mixer}, {"mode", "screen"}}, local);
  Edit("nodes.set_mix", {{"node_id", local}, {"mix", 0.5}}, local);
  const auto a = Edit("masks.add", Radial(local, .32)).value("mask_id");
  const auto b = Edit("masks.add", Radial(local, .11)).value("mask_id");
  Edit("masks.set_operation", {{"node_id", local}, {"mask_id", b}, {"operation", "subtract"}});
  Edit("editor.set", Exposure(local, 1.25), local, 1.25);
  const auto original = Graph();
  const auto source   = Preview("source-ring", local);
  ASSERT_FALSE(source.isNull());
  const auto copy = Result("adjustments.copy", {{"element_id", element_}, {"whole_graph", true}});
  ASSERT_EQ(copy.value("whole_graph"), true);
  Edit("editor.set", Exposure(local, -0.5), local, -0.5);
  const auto edited = Graph();
  const auto paste  = Result("adjustments.paste", {{"package_id", copy.value("package_id")},
                                                   {"element_ids", QJsonArray{element_, other}},
                                                   {"version_name", "Valley"},
                                                   {"note", "Ring"}});
  const auto editor = paste.value("editor").toObject();
  ASSERT_EQ(editor.value("pasted"), true) << editor.value("message").toString().toStdString();
  const auto task = Result("tasks.wait", {{"task_id", paste.value("task_id")}});
  ASSERT_EQ(task.value("state"), "succeeded");
  ASSERT_EQ(task.value("result").toObject().value("applied_ids"), QJsonArray{other});
  const auto verify = [&](const QJsonObject& graph, const QString& stem) {
    ASSERT_EQ(graph.value("nodes").toArray().size(), original.value("nodes").toArray().size());
    ASSERT_EQ(graph.value("edges").toArray().size(), original.value("edges").toArray().size());
    const auto join = DisplayInput(graph).value("from_node");
    EXPECT_NE(join, mixer);
    const auto layer = Find(graph, "node_id", join);
    EXPECT_EQ(layer.value("type"), "alcedo.node.layer_mixer");
    EXPECT_EQ(layer.value("mode"), "screen");
    EXPECT_EQ(layer.value("inputs"), order);
    const auto branch  = Input(graph, join, order.at(0)).value("from_node");
    const auto sibling = Input(graph, join, order.at(1)).value("from_node");
    EXPECT_NE(branch, local);
    EXPECT_NE(sibling, primary);
    EXPECT_NE(sibling, branch);
    EXPECT_EQ(Input(graph, branch).value("from_node"), Input(graph, sibling).value("from_node"));
    EXPECT_EQ(Find(graph, "node_id", branch).value("mix"), 0.5);
    EXPECT_EQ(ReadExposure(branch).value("values").toObject().value("exposure"), 1.25);
    EXPECT_EQ(Masks(sibling).value("masks"), QJsonArray{});
    const auto masks    = Masks(branch);
    const auto operands = masks.value("operand_order").toArray();
    ASSERT_EQ(operands.size(), 2);
    EXPECT_NE(operands.at(0), operands.at(1));
    for (const auto& id : operands) {
      EXPECT_NE(id, a);
      EXPECT_NE(id, b);
    }
    const auto expression = masks.value("expression").toArray();
    ASSERT_EQ(expression.size(), 3);
    EXPECT_EQ(expression.at(2).toObject().value("op"), "subtract");
    const auto ring = Preview(stem, branch);
    ASSERT_FALSE(ring.isNull());
    const auto radius = 0.2 * std::min(source.width(), source.height()) / source.width();
    EXPECT_EQ(qGray(ring.pixel(ring.width() / 2, ring.height() / 2)), 0);
    EXPECT_GE(qGray(ring.pixel(static_cast<int>((.5 + radius) * ring.width()), ring.height() / 2)),
              254);
    EXPECT_EQ(qGray(ring.pixel(0, 0)), 0);
    const auto commits = Result("editor.history").value("commits").toArray();
    ASSERT_EQ(commits.size(), 1);
    EXPECT_EQ(commits.at(0).toObject().value("commit_hash"), graph.value("head_commit"));
    EXPECT_EQ(commits.at(0).toObject().value("author"), "agent");
    EXPECT_EQ(commits.at(0).toObject().value("note"), "Ring");
  };
  const auto live = Graph();
  EXPECT_EQ(live.value("version_id"), editor.value("version_id"));
  ASSERT_NO_FATAL_FAILURE(verify(live, "live"));
  Result("editor.undo");
  EXPECT_EQ(Graph().value("nodes").toArray().size(), 3);
  Result("editor.redo");
  EXPECT_EQ(Graph(), live);
  Result("versions.checkout", {{"version_id", edited.value("version_id")}});
  EXPECT_EQ(Graph(), edited);
  EXPECT_EQ(ReadExposure(local).value("values").toObject().value("exposure"), -0.5);
  Result("editor.open", {{"element_id", other}});
  const auto saved = Graph();
  EXPECT_NE(DisplayInput(saved).value("from_node"), DisplayInput(live).value("from_node"));
  ASSERT_NO_FATAL_FAILURE(verify(saved, "second"));
  ASSERT_TRUE(Result("editor.close").value("closed").toBool());
  Result("project.save");
  Stop();
  ASSERT_TRUE(StartWithProject(project));
  Result("editor.open", {{"element_id", other}});
  ASSERT_EQ(Graph(), saved);
  ASSERT_NO_FATAL_FAILURE(verify(saved, "reopened"));
  Stop();
}

}  // namespace
}  // namespace altraw::automation
