//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <OpenImageIO/imageio.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <opencv2/core.hpp>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "../edit/graph/grade_owned_mask_support.hpp"
#include "../edit/runtime/multi_grade_runtime_test_support.hpp"
#include "app/export_service.hpp"
#include "app/pipeline_document_history.hpp"
#include "app/pipeline_service.hpp"
#include "app/thumbnail_service.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/graph/pipeline_graph_snapshot.hpp"
#include "edit/history/edit_commit.hpp"
#include "edit/operators/models/cat02_white_balance_model.hpp"
#include "edit/operators/models/curve_model.hpp"
#include "edit/operators/models/tone_curve_presets.hpp"
#include "edit/runtime/compiled_mask_stack.hpp"
#include "edit/runtime/vulkan/vulkan_renderer.hpp"
#include "renderer/pipeline_scheduler.hpp"
#include "support/default_document_render_backend.hpp"
#include "support/mixer_edit_support.hpp"
#include "support/raw_import_pipeline_fixture.hpp"
#include "support/test_temp_directory.hpp"
#include "ui/alcedo_main/automation/headless_frame_sink.hpp"
#include "utils/clock/time_provider.hpp"

namespace altraw {
namespace {
using namespace std::chrono_literals;
using multi_grade_test::GradeAdjustment;
using multi_grade_test::GradeNode;
using test::ImageEdge;
constexpr int kWidth = 512, kHeight = 320;
const NodeId  kMix{"mix"}, kLook{"look"}, kSkin{"skin"};

// A scene-linear chart has a warm patch and a blue patch. Vary both axes so a displaced
// detail region cannot pass by sampling a constant patch.
void          WriteChart(const std::filesystem::path& path) {
  cv::Mat rgb(kHeight, kWidth, CV_32FC3);
  for (int y = 0; y < kHeight; ++y)
    for (int x = 0; x < kWidth; ++x) {
      const float level       = 0.5f + 0.3f * x / kWidth + 0.2f * y / kHeight;
      rgb.at<cv::Vec3f>(y, x) = level * (x < kWidth / 2 ? cv::Vec3f{0.42f, 0.16f, 0.08f}
                                                                 : cv::Vec3f{0.05f, 0.13f, 0.44f});
    }
  auto file = OIIO::ImageOutput::create(path.string());
  ASSERT_TRUE(file);
  ASSERT_TRUE(
      file->open(path.string(), OIIO::ImageSpec(kWidth, kHeight, 3, OIIO::TypeDesc::FLOAT)));
  ASSERT_TRUE(file->write_image(OIIO::TypeDesc::FLOAT, rgb.data));
  ASSERT_TRUE(file->close());
}

void SetLook(PipelineDocument& doc, float kelvin) {
  auto& wb = GradeAdjustment<Cat02WhiteBalanceModel>(doc, kLook, type_ids::Cat02WhiteBalance());
  wb.SetTemperature(kelvin);
  wb.SetEnabled(true);
}

auto Portrait(PipelineDocument doc) -> PipelineDocument {
  GradeAdjustment<CurveModel>(doc, doc.DefaultGradeId(), type_ids::Curve())
      .SetPoints(ResolveToneCurvePreset(kDefaultPipelineToneCurvePresetId).PointList());
  auto& graph = doc.Graph();
  graph.Disconnect(doc.DefaultGradeId(), PortId{"image"}, NodeId{"drt"}, PortId{"image"});
  for (const auto& id : {kLook, kSkin}) {
    graph.AddNode(CreateCleanColorGradeNode(id));
    graph.Connect(doc.DefaultGradeId(), PortId{"image"}, id, PortId{"image"});
  }
  SetLook(doc, 4000);
  LinearGradientMaskSource source;
  source.start_value = source.end_value = 1;
  auto mask        = grade_mask_test::MakeLinearGradientMask(MaskId{"face"}, source);
  mask.color_range = ColorRangeModel{5, 95, 5, 0.015f};
  grade_mask_test::AddMask(*GradeNode(doc, "skin"), std::move(mask));
  graph.AddNode(std::make_unique<MixerNodeModel>(
      kMix, std::vector<PortId>{PortId{"z"}, PortId{"a"}}, std::nullopt));
  graph.Connect(kSkin, PortId{"image"}, kMix, PortId{"a"});
  graph.Connect(kLook, PortId{"image"}, kMix, PortId{"z"});
  graph.Connect(kMix, PortId{"image"}, NodeId{"drt"}, PortId{"image"});
  doc.MarkTopologyChanged();
  return doc;
}

class MixerClients : public ::testing::Test {
 protected:
  void SetUp() override {
    TimeProvider::Refresh();
    const auto path = dir_ / "patches.exr";
    ASSERT_NO_FATAL_FAILURE(WriteChart(path));
    Open();
    project_->SaveProject(dir_ / "project.json");
    std::tie(element_, image_) = raw_import_test::ImportRawFile(*project_, pipelines_, path);
    ASSERT_NE(element_, 0U);
    input_ = raw_import_test::LoadEncodedInput(*project_->GetImagePoolService(), image_);
    ASSERT_TRUE(input_);
    editor_->AttachFrameSink(&sink_);
  }

  void Open() {
    pipelines_.reset();
    project_.reset();
    project_ = std::make_unique<ProjectService>(
        dir_ / "project.db", dir_ / "project.json",
        element_ ? ProjectOpenMode::kLoadExisting : ProjectOpenMode::kCreateNew);
    pipelines_ = std::make_shared<PipelineMgmtService>(project_->GetStorage(),
                                                       test::kDefaultDocumentRenderBackend);
  }

  auto Chart() -> PipelineDocument {
    return Portrait(
        ClonePipelineDocument(pipelines_->AcquireCommittedSnapshot(element_)->Document()));
  }

  auto Render(const PipelineDocument& doc, std::optional<cv::Rect> region = {}) -> cv::Mat {
    PipelineTask task{};
    task.pipeline_executor_ = editor_;
    auto& desc              = task.options_.render_desc_;
    desc.render_type_       = region ? RenderType::DETAIL_ROI_PREVIEW : RenderType::FAST_PREVIEW;
    if (region) {
      desc.viewport_region_ = ViewportRenderRegion{.x_       = region->x,
                                                   .y_       = region->y,
                                                   .scale_x_ = float(region->width) / kWidth,
                                                   .scale_y_ = float(region->height) / kHeight,
                                                   .reference_width_  = kWidth,
                                                   .reference_height_ = kHeight,
                                                   .target_width_     = region->width,
                                                   .target_height_    = region->height};
    }
    auto request                = task.MakeApplyRequest();
    request.require_host_output = true;
    const auto      snapshot    = PipelineGraphSnapshot::Preview(doc.Freeze(), element_, lineage_,
                                                                 transaction_chain_hash_t{});
    std::lock_guard lock(editor_->GetRenderLock());
    const auto      count  = sink_.ready_frame_count();
    auto            result = editor_->ApplyImage(*snapshot, input_, request);
    EXPECT_EQ(sink_.ready_frame_count(), count + 1);
    auto       pixels = raw_import_test::HostPixels(*result.pixels);
    const auto rect   = region.value_or(cv::Rect{0, 0, kWidth, kHeight});
    EXPECT_EQ(pixels.size(), rect.size());
    EXPECT_EQ(sink_.GetWidth(), rect.width);
    EXPECT_EQ(sink_.GetHeight(), rect.height);
    EXPECT_EQ(pixels.type(), CV_32FC4);
    EXPECT_TRUE(cv::checkRange(pixels, true, nullptr, -0.1, 1.1));
    const auto& m = result.geometry.render_to_reference.m;
    EXPECT_FLOAT_EQ(m[0], 1);
    EXPECT_FLOAT_EQ(m[4], 1);
    EXPECT_FLOAT_EQ(m[2], rect.x);
    EXPECT_FLOAT_EQ(m[5], rect.y);
    return pixels;
  }

  auto Selection() -> cv::Mat {
    std::lock_guard lock(editor_->GetRenderLock());
    auto&           device = editor_->DebugVulkanRenderer()->Device();
    auto*           mask   = device.Workspace().Images().Find(MaskUnionValue(kSkin));
    if (!mask) throw std::runtime_error("No skin selection on the editor frame");
    cv::Mat pixels(kHeight, kWidth, CV_8U);
    if (mask->Texture().Bytes() != pixels.total()) throw std::runtime_error("Wrong selection size");
    device.Workspace().Device().DownloadTexture2D(
        mask->Texture(), std::as_writable_bytes(std::span(pixels.data, pixels.total())),
        device.CommandContext());
    return pixels;
  }

  test::TestTempDirectory              dir_;
  std::unique_ptr<ProjectService>      project_;
  std::shared_ptr<PipelineMgmtService> pipelines_;
  sl_element_id_t                      element_{};
  image_id_t                           image_{};
  std::shared_ptr<ImageBuffer>         input_;
  automation::HeadlessFrameSink        sink_;
  PipelineLineageId                    lineage_ = PipelineLineageId::Next();
  std::shared_ptr<PipelineExecutor>    editor_ =
      test::MakeDefaultDocumentRenderExecutor(ExecutorRole::Interactive);
};

void SamePixels(const cv::Mat& a, const cv::Mat& b) {
  ASSERT_EQ(a.size(), b.size());
  ASSERT_EQ(a.type(), b.type());
  const auto error = cv::norm(a, b, cv::NORM_INF);
  EXPECT_LE(error, 1e-4);
  std::cout << "Maximum display error " << error << '\n';
}

TEST_F(MixerClients, CoolLookLeavesSiblingSkinRangeStable) {
  auto           doc   = Chart();
  const auto     saved = doc.ToJson();
  const cv::Rect face{0, 0, kWidth / 2, kHeight}, background{kWidth / 2, 0, kWidth / 2, kHeight};
  const auto     first     = Render(doc);
  const auto     selection = Selection();
  ASSERT_EQ(cv::countNonZero(selection(face) != 255), 0);
  ASSERT_EQ(cv::countNonZero(selection(background)), 0);
  for (bool reopen : {false, true}) {
    if (reopen) doc = PipelineDocument::FromJson(saved);
    SamePixels(Render(doc), first);
    SetLook(doc, 3000);
    const auto cool = Render(doc);
    EXPECT_GT(cv::norm(first, cool, cv::NORM_INF), 0.01);
    SamePixels(Selection(), selection);
    const auto  convert = MakeMixerEdit(doc, {kMix, ConvertMixer{MixerKind::Layer}, {}, {}});
    std::string error;
    ASSERT_TRUE(ApplyPipelineEditBatch(doc, convert, PipelineEditApplyDirection::Forward, &error))
        << error;
    const auto normal = Render(doc);
    SamePixels(normal(background), cool(background));
    EXPECT_GT(cv::norm(normal(face), cool(face), cv::NORM_INF), 0.01);
    GradeNode(doc, "look")->SetMix(0);
    const auto balanced = Render(doc);
    SamePixels(normal(face), balanced(face));
    GradeNode(doc, "look")->SetMix(1);
    GradeNode(doc, "skin")->SetMix(0.3f);
    const auto partial = Render(doc);
    SamePixels(partial(background), cool(background));
    GradeNode(doc, "skin")->SetMix(0);
    GradeNode(doc, "look")->SetMix(0.7f);
    SamePixels(partial(face), Render(doc)(face));
    GradeNode(doc, "look")->SetMix(1);
    GradeNode(doc, "skin")->SetMix(1);
    ASSERT_TRUE(ApplyPipelineEditBatch(doc, convert, PipelineEditApplyDirection::Inverse, &error))
        << error;
    SamePixels(Render(doc), cool);
    ASSERT_TRUE(ApplyPipelineEditBatch(doc, convert, PipelineEditApplyDirection::Forward, &error))
        << error;
    test::EditGroup(doc, {kMix, ReorderMixerInputs{{PortId{"a"}, PortId{"z"}}}, {}, {}});
    SamePixels(Render(doc), cool);
    SamePixels(Selection(), selection);
  }
}

TEST_F(MixerClients, InspectionMatchesItsFullFrameRegion) {
  auto doc = Chart();
  test::EditGroup(doc, {kMix, ConvertMixer{MixerKind::Layer}, {}, {}});
  GradeNode(doc, "skin")->SetMix(0.3f);
  const auto full = Render(doc);
  for (int x : {0, 128, 256})
    for (int y : {0, 80, 160}) {
      const cv::Rect rect{x, y, 256, 160};
      SamePixels(Render(doc, rect), full(rect));
    }
  SamePixels(Render(doc), full);
}

// The two branches have different exposure changes. In the failure case, each branch
// is finite in ACEScc but their product in linear light overflows FP32.
auto LayerBatch(bool overflow, bool mask_background = false) -> PipelineEditBatch {
  NodeGraphTopologyChange change;
  change.disconnected_edges.push_back({ImageEdge("grade.primary", "drt"), 1});
  auto connect = [&](PipelineSceneEdge edge) {
    change.connected_edges.push_back(
        {std::move(edge), static_cast<std::uint32_t>(change.connected_edges.size() + 1)});
  };
  auto insert = [&](const INodeModel& node) {
    change.inserted_nodes.push_back(
        {node.ToJson(), static_cast<std::uint32_t>(change.inserted_nodes.size() + 3)});
  };
  for (const auto* port : {"z", "a"}) {
    std::string previous = "grade.primary";
    for (int n = 0; n < (overflow ? 5 : 1); ++n) {
      const auto id    = std::string{port} + std::to_string(n);
      const auto grade = CreateCleanColorGradeNode(NodeId{id});
      auto&      exposure =
          dynamic_cast<ExposureModel&>(*grade->FindAdjustmentByType(type_ids::Exposure()));
      exposure.SetValue(overflow ? 16.f : (port[0] == 'z' ? -1.f : 1.f));
      if (mask_background && id == "z0")
        grade_mask_test::AddMask(*grade, grade_mask_test::MakeRadialMask(MaskId{"sky"}));
      insert(*grade);
      connect(ImageEdge(previous.c_str(), id.c_str()));
      previous = id;
    }
    connect({NodeId{previous}, PortId{"image"}, kMix, PortId{port}});
  }
  insert(MixerNodeModel(kMix, {PortId{"z"}, PortId{"a"}},
                        overflow ? LayerMode::Multiply : LayerMode::Normal));
  connect(ImageEdge("mix", "drt"));
  return MakeEditNodeGraphBatch(std::move(change));
}

auto Commit(PipelineMgmtService& pipelines, sl_element_id_t element, const PipelineEditBatch& batch)
    -> std::shared_ptr<const PipelineGraphSnapshot> {
  const auto  base   = pipelines.LoadHistorySnapshot(element);
  CommitGraph graph  = *base.graph_;
  auto        commit = EditCommit::MakePipelineEdit(graph.GetRootId(),
                                                    graph.GetActiveVersionRef().head_commit_hash, batch);
  const auto  head   = commit.GetCommitHash();
  if (!graph.InsertCommit(std::move(commit))) throw std::runtime_error("Cannot insert Layer edit");
  graph.MoveWorkingHead(graph.GetActiveVersionId(), head);
  return pipelines.PersistHistory(base, graph);
}

class CommittedMixer : public MixerClients {
 protected:
  auto Thumbnail(ThumbnailService& service) -> ThumbnailRequestResult {
    auto done   = std::make_shared<std::promise<ThumbnailRequestResult>>();
    auto future = done->get_future();
    service.GetThumbnailDetailed(
        element_, image_, [done](auto result) { done->set_value(std::move(result)); }, true,
        nullptr, ThumbnailResolution::k256);
    if (future.wait_for(120s) != std::future_status::ready)
      throw std::runtime_error("Thumbnail timeout");
    return future.get();
  }

  auto Export(ExportService& service) -> ExportResult {
    ExportTask task{};
    task.sleeve_id_            = element_;
    task.image_id_             = image_;
    task.options_.export_path_ = dir_ / "result.tif";
    task.options_.format_      = ImageFormatType::TIFF;
    task.options_.bit_depth_   = ExportFormatOptions::BIT_DEPTH::BIT_16;
    task.recipe_               = ExportRecipe::FromLegacyOptions(task.options_);
    task.recipe_->collision_   = ExportCollisionPolicy::REPLACE;
    service.EnqueueExportTask(task);
    auto done   = std::make_shared<std::promise<std::shared_ptr<std::vector<ExportResult>>>>();
    auto future = done->get_future();
    service.ExportAll([done](auto results) { done->set_value(std::move(results)); });
    if (future.wait_for(120s) != std::future_status::ready)
      throw std::runtime_error("Export timeout");
    auto results = future.get();
    if (!results || results->size() != 1) throw std::runtime_error("Expected one export result");
    return results->front();
  }

  auto Schedule(std::shared_ptr<const PipelineGraphSnapshot> snapshot, RenderType type)
      -> std::pair<bool, std::string> {
    PipelineScheduler scheduler(1);
    PipelineTask      task{};
    task.pipeline_executor_ = editor_;
    task.input_             = input_;
    task.snapshot_          = std::move(snapshot);
    auto& desc              = task.options_.render_desc_;
    desc.render_type_       = type;
    if (type == RenderType::DETAIL_ROI_PREVIEW)
      desc.viewport_region_ = ViewportRenderRegion{.x_                = 128,
                                                   .y_                = 80,
                                                   .scale_x_          = 0.5f,
                                                   .scale_y_          = 0.5f,
                                                   .reference_width_  = kWidth,
                                                   .reference_height_ = kHeight,
                                                   .target_width_     = 256,
                                                   .target_height_    = 160};
    auto done         = std::make_shared<std::promise<std::pair<bool, std::string>>>();
    auto future       = done->get_future();
    task.on_complete_ = [done](bool ok, std::string error) {
      done->set_value({ok, std::move(error)});
    };
    scheduler.ScheduleTask(std::move(task));
    if (future.wait_for(120s) != std::future_status::ready)
      throw std::runtime_error("Editor timeout");
    return future.get();
  }
};

TEST_F(CommittedMixer, ReopenedRawKeepsMaskedParallelInputsAndExportsInLayerOrder) {
  if (!std::filesystem::exists(raw_import_test::LinearDngPath())) GTEST_SKIP() << "Missing RAW";
  std::tie(element_, image_) = raw_import_test::ImportLinearDng(*project_, pipelines_);
  ASSERT_NE(element_, 0u);
  const auto layer = Commit(*pipelines_, element_, LayerBatch(false, true));
  ASSERT_TRUE(layer);
  const auto insert  = MixerEdit::Insert(ConnectedNodeAction::Parallel,
                                         {NodeId{"z0"}, PortId{"image"}, kMix, PortId{"z"}});
  const auto written = Commit(*pipelines_, element_, MakeMixerEdit(layer->Document(), insert));
  ASSERT_TRUE(written);
  Open();
  const auto stored = pipelines_->AcquireCommittedSnapshot(element_);
  ASSERT_TRUE(stored);
  ASSERT_EQ(stored->Head(), written->Head());
  ASSERT_EQ(stored->Document().ToJson(), written->Document().ToJson());
  const auto& doc = stored->Document();
  const auto* curve =
      dynamic_cast<const CurveModel*>(doc.PrimaryGrade()->FindAdjustmentByType(type_ids::Curve()));
  ASSERT_NE(curve, nullptr);
  EXPECT_EQ(curve->Points(), ResolveToneCurvePreset(kDefaultPipelineToneCurvePresetId).PointList());
  const auto* background = dynamic_cast<const ColorGradeNodeModel*>(doc.Graph().FindNode("z0"));
  ASSERT_TRUE(background && background->FindMask(MaskId{"sky"}));
  ASSERT_EQ(test::MixerPorts(doc), (std::vector<PortId>{PortId{"z"}, PortId{"a"}}));
  ExportService exports(project_->GetSleeveService(), project_->GetImagePoolService(), pipelines_);
  cv::Scalar    bright;
  for (bool reverse : {false, true}) {
    if (reverse) {
      ASSERT_TRUE(
          Commit(*pipelines_, element_,
                 MakeMixerEdit(doc, {kMix, ReorderMixerInputs{{PortId{"a"}, PortId{"z"}}}})));
    }
    const auto start   = std::chrono::steady_clock::now();
    const auto result  = Export(exports);
    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start);
    ASSERT_TRUE(result.success_) << result.message_;
    auto file = OIIO::ImageInput::open((dir_ / "result.tif").string());
    ASSERT_TRUE(file) << OIIO::geterror();
    const auto& spec = file->spec();
    ASSERT_EQ(spec.width, 6000);
    ASSERT_EQ(spec.height, 4000);
    ASSERT_GE(spec.nchannels, 3);
    ASSERT_EQ(spec.format, OIIO::TypeDesc::UINT16);
    cv::Mat rgb(spec.height, spec.width, CV_32FC3);
    ASSERT_TRUE(file->read_image(0, 0, 0, 3, OIIO::TypeDesc::FLOAT, rgb.data)) << file->geterror();
    ASSERT_TRUE(file->close());
    ASSERT_TRUE(cv::checkRange(rgb, true, nullptr, 0., 1.000001));
    const auto mean = cv::mean(rgb);
    std::cout << "RAW export " << elapsed.count() << " s, RGB mean " << mean << '\n';
    if (!reverse)
      bright = mean;
    else
      for (int c = 0; c < 3; ++c) EXPECT_LT(mean[c], bright[c]);
  }
}

TEST_F(CommittedMixer, ReopenedMixerReachesThumbnailAndExport) {
  const auto written = Commit(*pipelines_, element_, LayerBatch(false));
  ASSERT_TRUE(written);
  Open();
  const auto stored = pipelines_->AcquireCommittedSnapshot(element_);
  ASSERT_TRUE(stored);
  ASSERT_EQ(stored->Head(), written->Head());
  ASSERT_EQ(stored->Document().ToJson(), written->Document().ToJson());
  ASSERT_NE(stored->Document().Graph().FindNode(kMix), nullptr);
  const auto& mixer =
      dynamic_cast<const MixerNodeModel&>(*stored->Document().Graph().FindNode(kMix));
  EXPECT_EQ(mixer.Mode(), LayerMode::Normal);
  EXPECT_EQ(test::MixerPorts(stored->Document()), (std::vector<PortId>{PortId{"z"}, PortId{"a"}}));
  ThumbnailService thumbnails(project_->GetSleeveService(), project_->GetImagePoolService(),
                              pipelines_);
  ExportService exports(project_->GetSleeveService(), project_->GetImagePoolService(), pipelines_);
  cv::Mat       first_thumbnail, first_export, first_editor;
  for (bool reverse : {false, true}) {
    auto state = stored;
    if (reverse) {
      state = Commit(*pipelines_, element_,
                     MakeMixerEdit(stored->Document(),
                                   {kMix, ReorderMixerInputs{{PortId{"a"}, PortId{"z"}}}, {}, {}}));
      ASSERT_TRUE(state);
      thumbnails.InvalidateThumbnail(element_);
    }
    const auto frame = Render(state->Document());
    ASSERT_TRUE(Schedule(state, RenderType::QUALITY_BASE_PREVIEW).first);
    ASSERT_TRUE(Schedule(state, RenderType::DETAIL_ROI_PREVIEW).first);
    EXPECT_EQ(sink_.ready_frame_count(), reverse ? 6U : 3U);
    auto tile = Thumbnail(thumbnails);
    ASSERT_EQ(tile.status, ThumbnailRequestStatus::kReady) << tile.message;
    ASSERT_TRUE(tile.guard && tile.guard->thumbnail_buffer_);
    const auto pixels = raw_import_test::HostPixels(*tile.guard->thumbnail_buffer_);
    ASSERT_EQ(pixels.size(), cv::Size(256, 160));
    ASSERT_EQ(pixels.depth(), CV_8U);
    thumbnails.ReleaseThumbnail(element_);
    auto result = Export(exports);
    ASSERT_TRUE(result.success_) << result.message_;
    auto file = OIIO::ImageInput::open((dir_ / "result.tif").string());
    ASSERT_TRUE(file) << OIIO::geterror();
    const auto& spec = file->spec();
    ASSERT_EQ(spec.width, kWidth);
    ASSERT_EQ(spec.height, kHeight);
    ASSERT_GE(spec.nchannels, 3);
    ASSERT_EQ(spec.format, OIIO::TypeDesc::UINT16);
    cv::Mat image(kHeight, kWidth, CV_16UC3);
    ASSERT_TRUE(file->read_image(0, 0, 0, 3, OIIO::TypeDesc::UINT16, image.data))
        << file->geterror();
    ASSERT_TRUE(file->close());
    if (!reverse) {
      first_thumbnail = pixels;
      first_export    = image;
      first_editor    = frame;
    } else {
      for (int c = 0; c < 3; ++c) {
        EXPECT_GT(cv::mean(first_thumbnail)[c], cv::mean(pixels)[c] + 5);
        EXPECT_GT(cv::mean(first_export)[c], cv::mean(image)[c] + 1000);
        EXPECT_GT(cv::mean(first_editor)[c], cv::mean(frame)[c] + 0.02);
      }
    }
  }
}

auto Bytes(const std::filesystem::path& path) -> std::string {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>{file}, {}};
}

TEST_F(CommittedMixer, MixerFailureLeavesCommittedOutputsIntact) {
  const auto original = pipelines_->AcquireCommittedSnapshot(element_);
  const auto path     = dir_ / "result.tif";
  {
    ThumbnailService thumbnails(project_->GetSleeveService(), project_->GetImagePoolService(),
                                pipelines_);
    ExportService    exports(project_->GetSleeveService(), project_->GetImagePoolService(),
                             pipelines_);
    ASSERT_TRUE(Schedule(original, RenderType::QUALITY_BASE_PREVIEW).first);
    ASSERT_EQ(sink_.ready_frame_count(), 1U);
    auto tile = Thumbnail(thumbnails);
    ASSERT_TRUE(tile.guard && tile.guard->thumbnail_buffer_) << tile.message;
    const auto before = raw_import_test::HostPixels(*tile.guard->thumbnail_buffer_);
    ASSERT_TRUE(Export(exports).success_);
    const auto bytes = Bytes(path);
    ASSERT_FALSE(bytes.empty());
    const auto failed = Commit(*pipelines_, element_, LayerBatch(true));
    ASSERT_TRUE(failed);
    const std::string reason = "Nonfinite arithmetic in LayerMix on mix";
    for (auto type : {RenderType::QUALITY_BASE_PREVIEW, RenderType::DETAIL_ROI_PREVIEW}) {
      const auto [ok, error] = Schedule(failed, type);
      EXPECT_FALSE(ok);
      EXPECT_EQ(sink_.ready_frame_count(), 1U);
      EXPECT_NE(error.find(reason), std::string::npos) << error;
      auto& workspace = editor_->DebugVulkanRenderer()->Device().Workspace();
      EXPECT_FALSE(workspace.IsRendering());
      EXPECT_EQ(workspace.Images().UnpublishedCount(), 0U);
      EXPECT_EQ(workspace.SceneWork().MemberCount(), 0U);
    }
    thumbnails.InvalidateThumbnail(element_);
    auto rejected = Thumbnail(thumbnails);
    EXPECT_EQ(rejected.status, ThumbnailRequestStatus::kError);
    EXPECT_FALSE(rejected.guard);
    EXPECT_NE(rejected.message.find(reason), std::string::npos) << rejected.message;
    SamePixels(before, raw_import_test::HostPixels(*tile.guard->thumbnail_buffer_));
    auto error = Export(exports);
    EXPECT_FALSE(error.success_);
    EXPECT_NE(error.message_.find(reason), std::string::npos) << error.message_;
    EXPECT_EQ(Bytes(path), bytes);
    ASSERT_TRUE(Schedule(original, RenderType::QUALITY_BASE_PREVIEW).first);
    EXPECT_EQ(sink_.ready_frame_count(), 2U);
    thumbnails.ReleaseThumbnail(element_);
  }
  const auto head = pipelines_->AcquireCommittedSnapshot(element_)->Head();
  Open();
  const auto reopened = pipelines_->AcquireCommittedSnapshot(element_);
  ASSERT_TRUE(reopened);
  EXPECT_TRUE(head.has_value());
  EXPECT_EQ(reopened->Head(), head);
  ASSERT_NE(reopened->Document().Graph().FindNode(kMix), nullptr);
  EXPECT_EQ(
      dynamic_cast<const MixerNodeModel&>(*reopened->Document().Graph().FindNode(kMix)).Mode(),
      LayerMode::Multiply);
}

}  // namespace
}  // namespace altraw
