//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <opencv2/core.hpp>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include "app/editor_mini_git_materializer.hpp"
#include "app/editor_session_bootstrap.hpp"
#include "app/project_service.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/history/mini_git_working_history.hpp"
#include "edit/mask/brush_state.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/pipeline/pipeline_executor.hpp"
#include "edit/runtime/ai_mask_raster_test_support.hpp"
#include "edit/runtime/pipeline_apply_request.hpp"
#include "edit/runtime/vulkan_workspace_test_support.hpp"
#include "image/image.hpp"
#include "image/image_buffer.hpp"
#include "image/metadata_extractor.hpp"
#include "io/image/image_loader.hpp"
#include "support/default_document_render_backend.hpp"
#include "support/editor_history_port_test_reads.hpp"
#include "support/editor_session_test_ports.hpp"
#include "support/test_temp_directory.hpp"
#include "ui/alcedo_main/album_backend/editor_session_history_port.hpp"
#include "ui/alcedo_main/album_backend/editor_session_mask_asset_port.hpp"
#include "ui/alcedo_main/album_backend/editor_session_pipeline_port.hpp"
#include "utils/clock/time_provider.hpp"

namespace altraw::ui {
namespace brush_test {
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
            },
            std::move(project.coverage_root), std::move(project.reference)};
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
    service_ = std::make_shared<PipelineMgmtService>(project_->GetStorage(),
                                                     test::kDefaultDocumentRenderBackend);
    writes_  = std::make_shared<ControlledWrites>(service_);
    ASSERT_NO_FATAL_FAILURE(InitializePhoto());
    BindHistory();
    scheduler = std::make_shared<EditorSessionBootstrapSchedulerPort>();
    runtime_  = EditorSessionRuntime::CreateWithPorts(
        pipeline_, history_, std::make_shared<test::FakeEditorTaskPort>(), scheduler, checkpoints_,
        std::make_shared<test::FakeEditorThumbnailPort>(), nullptr, nullptr, nullptr, writes_);
    auto& editor = *runtime_->service;
    editor.SetPresentationSinkId(1);
    editor.SetPresentationSize(640, 480);
    editor.Open(52, 520);
    editor.DrainCommandQueueForTests();
    CompleteFrames();
    ASSERT_EQ(editor.state(), EditorSessionState::Interactive);
    Send(Kind::Open);
  }

  void BindHistory() {
    pipeline_ = std::make_shared<EditorSessionPipelinePort>();
    pipeline_->SetServices({[this] { return service_; }, {}});
    history_ = std::make_shared<EditorSessionHistoryPort>();
    history_->SetServices(
        {[this](sl_element_id_t id) { return id == 52 ? path_ : dir_ / "other.wal"; }});
    history_->SetPipelinePort(pipeline_);
  }

  virtual void InitializePhoto() {
    service_->InitializeImageRoot(52, CreateDefaultPipelineDocument(), nullptr);
  }

  void CompleteFrames() {
    auto& editor = *runtime_->service;
    editor.DrainCommandQueueForTests();
    while (completed_ < scheduler->scheduled().size()) {
      const auto i = completed_++;
      runtime_->coordinator->NotifySchedulerCompleted(scheduler->scheduled()[i].request_id, true);
      editor.DrainCommandQueueForTests();
    }
  }

  float initial_feather_ = 0;

  void  Arm() {
    Send(Kind::Close);
    EditorMaskCreationCommand command;
    command.source_kind = MaskSourceKind::Brush;
    command.node_id     = NodeId{"grade.primary"};
    ASSERT_EQ(runtime_->service->EnqueueMaskCreation(command).kind,
               EditorSessionResultKind::Accepted);
  }

  void TearDown() override {
    if (writes_ && writes_->hold) writes_->resume.set_value();
    runtime_.reset();
    VulkanWorkspaceFixture::TearDown();
  }

  auto Input(Kind kind, float x = 16, BrushStrokeMode mode = paint, float strength = 1)
      -> EditorSessionResult {
    BrushInput input{kind, {52, 520}, NodeId{"grade.primary"}, {}, {640, 480}, {x, y_}, mode,
                     5,    strength};
    input.initial_feather = initial_feather_;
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
  auto Head() { return test::EditorWorkingHead(*history_, 52); }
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
  void MaskCommand(EditorMaskCreationCommandKind kind, MaskId mask = {}) {
    EditorMaskCreationCommand command;
    command.kind    = kind;
    command.node_id = NodeId{"grade.primary"};
    command.mask_id = std::move(mask);
    ASSERT_EQ(runtime_->service->EnqueueMaskCreation(command).kind,
              EditorSessionResultKind::Accepted);
    CompleteFrames();
  }

  auto Count() { return test::EditorHistoryGraph(*history_, 52)->CommitCount(); }
  auto Key() {
    const auto  preview = test::EditorWorkingPreview(*pipeline_, 52);
    const auto& grade   = dynamic_cast<const ColorGradeNodeModel&>(
        *preview->Document().Graph().FindNode(NodeId{"grade.primary"}));
    EXPECT_LE(grade.MaskCount(), 1u);
    return grade.MaskCount() ? std::get<BrushMaskSource>(grade.MaskAt(0).source).state_key
                             : std::string{};
  }
  auto        Read() { return project_->GetStorage()->OpenSession().Brushes().ReadRaster(Key()); }
  float       y_         = 16;
  std::size_t completed_ = 0;
  std::shared_ptr<EditorSessionBootstrapSchedulerPort> scheduler;
  std::shared_ptr<test::FakeEditorCheckpointStore>     checkpoints_ =
      std::make_shared<test::FakeEditorCheckpointStore>();
  test::TestTempDirectory                    dir_;
  std::filesystem::path                      path_ = dir_ / "editor.wal";
  std::unique_ptr<ProjectService>            project_;
  std::shared_ptr<PipelineMgmtService>       service_;
  std::shared_ptr<ControlledWrites>          writes_;
  std::shared_ptr<EditorSessionPipelinePort> pipeline_;
  std::shared_ptr<EditorSessionHistoryPort>  history_;
  std::unique_ptr<EditorSessionRuntime>      runtime_;
};

class RawBrushTest : public BrushSessionTest {
 protected:
  const std::filesystem::path raw_ =
      std::filesystem::path(TEST_IMG_PATH) / "raw/street/_DSC0155.NEF";

  void InitializePhoto() override {
    Image image(520, raw_, ImageType::DEFAULT);
    MetadataExtractor::ExtractEXIF_ToImage(raw_, image);
    ASSERT_TRUE(image.HasRawColorContext());
    auto  photo    = CreateDefaultPipelineDocument();
    auto* exposure = photo.PrimaryGrade()->FindAdjustmentByType(type_ids::Exposure());
    ASSERT_TRUE(exposure);
    exposure->LoadJson({{"exposure_ev", 1.0}});
    service_->InitializeImageRoot(52, std::move(photo), &image.GetRawColorContext());
  }

  auto ExportPhoto(const PipelineGraphSnapshot& photo) {
    PipelineExecutor executor(ExecutorRole::Batch, nullptr, service_->MaskAssets());
    executor.SetAcceleratorBackendPreference(test::kDefaultDocumentRenderBackend);
    PipelineApplyRequest request;
    request.role                         = ExecutorRole::Batch;
    request.decode_res                   = DecodeRes::FULL;
    request.geometry.resolution.max_edge = 0;
    request.geometry.resolution.quality  = RenderQuality::Export;
    request.require_host_output          = true;
    auto encoded = std::make_shared<ImageBuffer>(ByteBufferLoader::LoadByteBufferFromPath(raw_));
    auto result  = executor.ApplyImage(photo, encoded, request);
    const auto& pixels = result.pixels->GetCPUData();
    EXPECT_EQ(pixels.type(), CV_32FC4);
    EXPECT_TRUE(cv::checkRange(pixels));
    return pixels;
  }
  auto Export() { return ExportPhoto(*test::EditorWorkingPreview(*pipeline_, 52)); }

  void CloseSource() {
    runtime_.reset();
    scheduler.reset();
    writes_.reset();
    history_.reset();
    pipeline_.reset();
    service_.reset();
    project_.reset();
  }
};
}  // namespace brush_test
}  // namespace altraw::ui
