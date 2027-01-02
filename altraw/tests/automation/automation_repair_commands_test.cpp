//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include "automation/automation_gui_session_fixture.hpp"

namespace altraw::automation {
namespace {
auto Point(double x, double y) -> QJsonObject { return {{"x", x}, {"y", y}}; }

class RepairCommands : public AutomationGuiSessionFixture {
 protected:
  void Acquire() {
    ASSERT_TRUE(Result("control.acquire", {{"holder_name", "repair-test"}}).value("held").toBool());
  }
  auto List() -> QJsonObject { return Result("repairs.list"); }
  auto Rows() -> QJsonArray { return List().value("repairs").toArray(); }
  auto Spot() -> QJsonObject { return {{"points", QJsonArray{Point(100, 120)}}, {"radius", 6}}; }
};

TEST_F(RepairCommands, AutomaticHealAndManualCloneKeepOrderThroughUndoAndRedo) {
  const auto before = List();
  EXPECT_GT(before.value("width").toInt(), 300);
  EXPECT_GT(before.value("height").toInt(), 300);
  EXPECT_TRUE(ErrorCode("repairs.add", Spot()));
  EXPECT_EQ(List(), before);
  Acquire();
  auto heal      = Spot();
  heal["action"] = "add";
  QJsonObject clone{{"action", "add"},
                    {"points", QJsonArray{Point(150, 170), Point(170, 180)}},
                    {"source", Point(100, 120)},
                    {"mode", "clone"},
                    {"radius", 4}};
  const auto  answer =
      Result("repairs.batch", {{"edits", QJsonArray{heal, clone}}, {"note", "Two spots"}});
  const auto ids = answer.value("repair_ids").toArray();
  ASSERT_EQ(ids.size(), 2);
  const auto after = List();
  const auto rows  = after.value("repairs").toArray();
  ASSERT_EQ(rows.size(), 2);
  EXPECT_EQ(rows[0].toObject().value("mode"), "heal");
  EXPECT_EQ(rows[0].toObject().value("repair_id"), ids[0]);
  EXPECT_NE(rows[0].toObject().value("source"), Point(100, 120));
  EXPECT_EQ(rows[1].toObject().value("repair_id"), ids[1]);
  EXPECT_EQ(rows[1].toObject().value("source"), Point(100, 120));
  EXPECT_EQ(rows[1].toObject().value("mode"), "clone");
  EXPECT_GT(rows[1].toObject().value("sample_count").toInt(), 2);
  const auto second = Result("repairs.list", {{"offset", 1}, {"limit", 1}});
  EXPECT_EQ(second.value("repairs").toArray(), QJsonArray{rows[1]});
  EXPECT_EQ(second.value("total"), 2);
  const auto page = Result("repairs.list", {{"repair_id", ids[1]}, {"limit", 2}});
  const auto samples =
      page.value("repairs").toArray().first().toObject().value("samples").toArray();
  ASSERT_EQ(samples.size(), 2);
  EXPECT_EQ(samples.first(), Point(150, 170));
  EXPECT_NE(samples.last(), Point(170, 180));
  const auto tail = Result("repairs.list", {{"repair_id", ids[1]}, {"offset", 1}, {"limit", 1}});
  EXPECT_EQ(tail.value("repairs").toArray().first().toObject().value("samples").toArray(),
            QJsonArray{samples.last()});
  const auto history = Result("editor.history");
  EXPECT_EQ(answer.value("head_commit"), history.value("head_commit"));
  const auto commit = history.value("commits").toArray().first().toObject();
  EXPECT_EQ(commit.value("author"), "agent");
  EXPECT_EQ(commit.value("note"), "Two spots");
  EXPECT_EQ(commit.value("operation_kind"), "edit_repairs");
  EXPECT_EQ(commit.value("parent_hash"), before.value("head_commit"));
  Result("editor.undo");
  EXPECT_EQ(List(), before);
  Result("editor.redo");
  EXPECT_EQ(List(), after);
}

TEST_F(RepairCommands, EditsPreserveUnspecifiedFieldsAndSearchOnlyOnRequest) {
  Acquire();
  auto spot      = Spot();
  spot["source"] = Point(281.5, 291.25);
  const auto id  = Result("repairs.add", spot).value("repair_id");
  ASSERT_TRUE(id.isString());
  Result("repairs.update",
         {{"repair_id", id}, {"radius", 7}, {"mode", "clone"}, {"enabled", false}});
  const auto disabled = List();
  const auto row      = disabled.value("repairs").toArray().first().toObject();
  EXPECT_EQ(row.value("source"), spot.value("source"));
  EXPECT_EQ(row.value("radius"), 7);
  EXPECT_EQ(row.value("enabled"), false);
  Result("repairs.update", {{"repair_id", id}, {"enabled", false}});
  EXPECT_EQ(List(), disabled);
  Result("repairs.update",
         {{"repair_id", id}, {"enabled", true}, {"points", QJsonArray{Point(120, 130)}}});
  Result("repairs.find_source", {{"repair_id", id}});
  const auto found = Rows().first().toObject();
  EXPECT_EQ(found.value("target"), Point(120, 130));
  EXPECT_NE(found.value("source"), spot.value("source"));
  EXPECT_EQ(found.value("mode"), "clone");
  EXPECT_EQ(found.value("enabled"), true);
  Result("repairs.remove", {{"repair_id", id}});
  EXPECT_TRUE(Rows().isEmpty());
  Result("editor.undo");
  EXPECT_EQ(Rows().first(), found);
}

TEST_F(RepairCommands, RejectedBatchRestoresEarlierChangesAndLeavesSessionEditable) {
  Acquire();
  auto spot          = Spot();
  spot["source"]     = Point(230, 240);
  const auto  id     = Result("repairs.add", spot).value("repair_id");
  const auto  before = List();
  QJsonObject remove{{"action", "remove"}, {"repair_id", id}};
  auto        bad = spot;
  bad["action"]   = "add";
  bad["source"]   = Point(0, 0);
  EXPECT_TRUE(ErrorCode("repairs.batch", {{"edits", QJsonArray{remove, bad}}}));
  EXPECT_EQ(List(), before);
  EXPECT_TRUE(ErrorCode("repairs.batch", {{"edits", QJsonArray{remove, remove}}}));
  EXPECT_TRUE(ErrorCode("repairs.update", {{"repair_id", id}}));
  EXPECT_TRUE(ErrorCode("repairs.add", {{"points", QJsonArray{Point(-1, 20)}}, {"radius", 3}}));
  EXPECT_TRUE(ErrorCode("repairs.add",
                        {{"points", QJsonArray{Point(50, 50)}}, {"radius", 3}, {"mode", "clone"}}));
  EXPECT_TRUE(ErrorCode("repairs.batch", {{"edits", QJsonArray{QJsonObject{{"action", "add"}}}}}));
  EXPECT_TRUE(ErrorCode("repairs.add", {{"points", QJsonArray{}}, {"radius", 3}}));
  EXPECT_EQ(List(), before);
  Result("repairs.remove", {{"repair_id", id}});
  EXPECT_TRUE(Rows().isEmpty());
}
}  // namespace
}  // namespace altraw::automation
