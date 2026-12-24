//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include "app/editor_session_bootstrap.hpp"
#include "app/project_service.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/history/mini_git_working_history.hpp"
#include "edit/mask/brush_state.hpp"
#include "edit/runtime/vulkan_workspace_test_support.hpp"
#include "support/editor_history_port_test_reads.hpp"
#include "support/editor_session_test_ports.hpp"
#include "support/test_temp_directory.hpp"
#include "ui/alcedo_main/album_backend/editor_session_history_port.hpp"
#include "ui/alcedo_main/album_backend/editor_session_mask_asset_port.hpp"
#include "ui/alcedo_main/album_backend/editor_session_pipeline_port.hpp"
#include "utils/clock/time_provider.hpp"

namespace altraw::ui {
namespace {
using Kind                   = BrushInput::Kind;
constexpr auto         erase = BrushStrokeMode::Erase;
constexpr auto         paint = BrushStrokeMode::Paint;

/// Hold the first production write until the test has submitted the following strokes.
class ControlledWrites final : public IEditorMaskAssetPort {
 public:
  explicit ControlledWrites(std::shared_ptr<PipelineMgmtService> project)
      : port([project] { return project; }) {}
  auto OpenBrushProject() -> BrushProject override {
    auto project = port.OpenBrushProject();
    return {project.reader,
            [this, put = std::move(project.put)](auto parent, auto reference, const auto& stroke,
                                                 auto tiles, auto side) {
              if (++calls == 1) {
                started.set_value(std::this_thread::get_id());
                if (hold) resume.get_future().wait();
                if (fail) throw std::runtime_error("First write refused");
              }
              return put(parent, reference, stroke, tiles, side);
            }};
  }
  auto PutMaskAsset(const MaskAsset& asset, std::string* error) -> bool override {
    return port.PutMaskAsset(asset, error);
  }
  auto ReadMaskAsset(const MaskAssetKey& key, MaskAsset* out, std::string* error) -> bool override {
    return port.ReadMaskAsset(key, out, error);
  }
  EditorSessionMaskAssetPort    port;
  std::atomic<int>              calls{0};
  bool                          hold = false, fail = false;
  std::promise<std::thread::id> started;
  std::promise<void>            resume;
};

class BrushSessionTest : public vulkan_workspace_test::VulkanWorkspaceFixture {
 protected:
  void SetUp() override {
    VulkanWorkspaceFixture::SetUp();
    TimeProvider::Refresh();
    project_ = std::make_unique<ProjectService>(dir_ / "photo.db", dir_ / "photo.json");
    service_ = std::make_shared<PipelineMgmtService>(project_->GetStorage());
    service_->InitializeImageRoot(52, CreateDefaultPipelineDocument(), nullptr);
    writes_   = std::make_shared<ControlledWrites>(service_);
    pipeline_ = std::make_shared<EditorSessionPipelinePort>();
    pipeline_->SetServices({[this] { return service_; }, {}});
    history_ = std::make_shared<EditorSessionHistoryPort>();
    history_->SetServices({[this](sl_element_id_t) { return path_; }});
    history_->SetPipelinePort(pipeline_);
    auto scheduler = std::make_shared<EditorSessionBootstrapSchedulerPort>();
    runtime_       = EditorSessionRuntime::CreateWithPorts(
        pipeline_, history_, std::make_shared<test::FakeEditorTaskPort>(), scheduler,
        std::make_shared<test::FakeEditorCheckpointStore>(),
        std::make_shared<test::FakeEditorThumbnailPort>(), nullptr, nullptr, nullptr, writes_);
    auto& editor = *runtime_->service;
    editor.SetPresentationSinkId(1);
    editor.SetPresentationSize(640, 480);
    editor.Open(52, 520);
    editor.DrainCommandQueueForTests();
    for (std::size_t i = 0; i < scheduler->scheduled().size(); ++i) {
      runtime_->coordinator->NotifySchedulerCompleted(scheduler->scheduled()[i].request_id, true);
      editor.DrainCommandQueueForTests();
    }
    ASSERT_EQ(editor.state(), EditorSessionState::Interactive);
    Send(Kind::Open);
  }

  void TearDown() override {
    if (writes_ && writes_->hold) writes_->resume.set_value();
    runtime_.reset();
    VulkanWorkspaceFixture::TearDown();
  }

  auto Input(Kind kind, float x = 16, BrushStrokeMode mode = paint, float strength = 1)
      -> EditorSessionResult {
    BrushInput input{kind, {52, 520}, NodeId{"grade.primary"}, {}, {640, 480}, {x, 16}, mode,
                     5,    strength};
    return runtime_->service->SubmitBrushInput(input);
  }
  void Send(Kind kind, float x = 16, BrushStrokeMode mode = paint, float strength = 1) {
    auto result = Input(kind, x, mode, strength);
    ASSERT_EQ(result.kind, EditorSessionResultKind::Accepted) << result.message;
  }
  void Click(float strength = 1, BrushStrokeMode mode = paint) {
    Send(Kind::Begin, 16, mode, strength);
    Send(Kind::Finish);
  }
  void ThreeWhileWriting(bool fail = false) {
    writes_->hold = true;
    writes_->fail = fail;
    auto started  = writes_->started.get_future();
    Click(0.4f);
    ASSERT_EQ(started.wait_for(std::chrono::seconds(15)), std::future_status::ready);
    EXPECT_NE(started.get(), std::this_thread::get_id());
    Click(1);
    Click(1, erase);
    EXPECT_FALSE(Head());
    EXPECT_FALSE(std::filesystem::exists(path_) && std::filesystem::file_size(path_));
    EXPECT_EQ(writes_->calls, 1);
    writes_->resume.set_value();
    writes_->hold = false;
  }
  auto Head() { return test::EditorWorkingHead(*history_, 52); }
  auto Key() {
    const auto  preview = test::EditorWorkingPreview(*pipeline_, 52);
    const auto& grade   = dynamic_cast<const ColorGradeNodeModel&>(
        *preview->Document().Graph().FindNode(NodeId{"grade.primary"}));
    EXPECT_LE(grade.MaskCount(), 1u);
    return grade.MaskCount() ? std::get<BrushMaskSource>(grade.MaskAt(0).source).state_key
                             : std::string{};
  }
  auto Read() { return project_->GetStorage()->OpenSession().Brushes().ReadRaster(Key()); }
  test::TestTempDirectory                    dir_;
  std::filesystem::path                      path_ = dir_ / "editor.wal";
  std::unique_ptr<ProjectService>            project_;
  std::shared_ptr<PipelineMgmtService>       service_;
  std::shared_ptr<ControlledWrites>          writes_;
  std::shared_ptr<EditorSessionPipelinePort> pipeline_;
  std::shared_ptr<EditorSessionHistoryPort>  history_;
  std::unique_ptr<EditorSessionRuntime>      runtime_;
};

TEST_F(BrushSessionTest, ClickCreatesExactlyOneDab) {
  Click();
  Send(Kind::Flush);
  ASSERT_TRUE(Head());
  const auto raster = Read();
  const auto stored = project_->GetStorage()->OpenSession().Brushes().ReadStroke(raster.state.tip);
  EXPECT_EQ(stored.stroke.samples->size(), 1u);
  EXPECT_TRUE(stored.previous.empty());
  EXPECT_EQ(writes_->calls, 1);
}

TEST_F(BrushSessionTest, EmptyEraseCreatesNoHistory) {
  Click(1, erase);
  Send(Kind::Flush);
  EXPECT_FALSE(Head());
  EXPECT_TRUE(Key().empty());
  Click();
  Send(Kind::Flush);
  const auto head = Head();
  ASSERT_TRUE(head);
  Click();
  Send(Kind::Flush);
  EXPECT_EQ(Head(), head);
}

TEST_F(BrushSessionTest, CancelRemovesUnfinishedDabsAndKeepsThePreviousRelease) {
  Click();
  Send(Kind::Begin, 270);
  Send(Kind::Append, 320);
  Send(Kind::Cancel);
  Send(Kind::Begin, 50);
  Send(Kind::Finish, 70);
  Send(Kind::Flush);
  EXPECT_EQ(writes_->calls, 2);
  const auto raster = Read();
  ASSERT_EQ(raster.rows.at(0).size(), 1u);
  const auto pixels = BrushRasterPixels(raster);
  EXPECT_GT(pixels.at(16 * 640 + 16), 0);
  EXPECT_GT(pixels.at(16 * 640 + 70), 0);
  EXPECT_EQ(pixels.at(16 * 640 + 270), 0);
}

TEST_F(BrushSessionTest, TwoReleasesBeforeFirstWriteKeepTwoUndos) {
  ThreeWhileWriting();
  auto& editor = *runtime_->service;
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  const auto second = Key();
  ASSERT_FALSE(second.empty());
  const auto strong = BrushRasterPixels(Read()).at(16 * 640 + 16);
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  const auto first = Key();
  EXPECT_NE(first, second);
  const auto weak = BrushRasterPixels(Read()).at(16 * 640 + 16);
  EXPECT_LT(weak, strong);
  EXPECT_GT(weak, 0);
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  EXPECT_TRUE(Key().empty());
  EXPECT_FALSE(Head());
  ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
  EXPECT_EQ(Key(), first);
  ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
  EXPECT_EQ(Key(), second);
  ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
  EXPECT_TRUE(Read().tiles.empty());
  EXPECT_EQ(writes_->calls, 3);
}

TEST_F(BrushSessionTest, FailedParentCannotPublishChild) {
  ThreeWhileWriting(true);
  const auto failed = Input(Kind::Flush);
  ASSERT_EQ(failed.kind, EditorSessionResultKind::Rejected);
  EXPECT_NE(failed.message.find("First write refused"), std::string::npos);
  EXPECT_NE(failed.message.find("pending retry: 2"), std::string::npos);
  EXPECT_EQ(writes_->calls, 1);
  EXPECT_FALSE(Head());
  EXPECT_TRUE(Key().empty());
  Send(Kind::Retry);
  Send(Kind::Flush);
  EXPECT_EQ(writes_->calls, 4);
  EXPECT_TRUE(Head());
  EXPECT_TRUE(Read().tiles.empty());
}

TEST_F(BrushSessionTest, OwnerCompletionPublishesWithoutAnotherInput) {
  auto&      editor   = *runtime_->service;
  const auto revision = editor.history_revision();
  auto       executor =
      std::dynamic_pointer_cast<EditorSessionManualCommandExecutor>(editor.command_executor());
  ASSERT_TRUE(executor);
  Click();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
  while (editor.history_revision() == revision && std::chrono::steady_clock::now() < deadline) {
    if (!executor->DrainOne()) std::this_thread::yield();
  }
  EXPECT_EQ(editor.history_revision(), revision + 1);
  EXPECT_TRUE(Head());
  EXPECT_FALSE(Key().empty());
}

TEST_F(BrushSessionTest, UnchangedEraseAfterUndoPreservesRedo) {
  Click();
  Send(Kind::Flush);
  auto&      editor = *runtime_->service;
  const auto key    = Key();
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  Send(Kind::Open);
  Click(1, erase);
  ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
  EXPECT_EQ(Key(), key);
}

TEST_F(BrushSessionTest, DiscardFailedReleasesAllowsANewIndependentStroke) {
  ThreeWhileWriting(true);
  EXPECT_EQ(Input(Kind::Flush).kind, EditorSessionResultKind::Rejected);
  Send(Kind::DiscardFailed);
  Click();
  Send(Kind::Flush);
  EXPECT_EQ(writes_->calls, 2);
  EXPECT_TRUE(Head());
  ASSERT_EQ(runtime_->service->Undo().kind, EditorSessionResultKind::Accepted);
  EXPECT_FALSE(Head());
}

TEST_F(BrushSessionTest, EraseUndoRestoresOverlappingPaint) {
  Click(0.8f);
  Send(Kind::Flush);
  const auto key   = Key();
  const auto bytes = BrushRasterPixels(Read());
  Click(0.6f, erase);
  Send(Kind::Flush);
  EXPECT_NE(key, Key());
  EXPECT_LT(BrushRasterPixels(Read()).at(16 * 640 + 16), bytes.at(16 * 640 + 16));
  ASSERT_EQ(runtime_->service->Undo().kind, EditorSessionResultKind::Accepted);
  EXPECT_EQ(Key(), key);
  EXPECT_EQ(BrushRasterPixels(Read()), bytes);
}
}  // namespace
}  // namespace altraw::ui
