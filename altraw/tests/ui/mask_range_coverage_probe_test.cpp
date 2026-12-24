//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

/// @file mask_range_coverage_probe_test.cpp
/// @brief Mask ranges MR3: the coverage of one probed Mask, taken from the photo render, in the
///        viewport coverage channel.
///
/// Each test renders a photo document on the device of one backend with a MaskCoverageProbe, in
/// the order of Renderer::RenderImage (execute with the probe record, present the photo frame,
/// download it, publish the probed coverage), and imports the coverage frame through the
/// production ViewportMaskCoverageLayer on the real QRhi of that backend. The expected coverage is
/// the R8 that MaskEvaluate wrote for the probed Mask in the same render, read back from the
/// device. The probe of the candidate of a new AI Mask (#604) is compared with the R8 of the same
/// Mask after its commit.

#include <QBuffer>
#include <QImage>
#include <QTemporaryDir>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <memory>
#include <opencv2/core.hpp>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "../edit/runtime/mask_range_test_support.hpp"
#include "edit/graph/pipeline_graph_snapshot.hpp"
#include "edit/operators/models/scalar_operator_model.hpp"
#include "edit/runtime/mask_coverage_probe_record.hpp"
#include "edit/runtime/vulkan/vulkan_renderer.hpp"
#include "image/image_buffer.hpp"
#include "image/raster_color_description.hpp"
#include "io/image/image_writer.hpp"
#include "viewport_coverage_composite_test_support.hpp"

namespace altraw::editor_rhi {
namespace {

using namespace coverage_test;

/// Soft Radial with a Luminance Range and a Hue Range: its coverage depends on the photo.
auto MakeRangedMask() -> MaskModel {
  auto mask            = mask_range_test::MakeSoftRadialMask("mask.ranged");
  mask.opacity         = 0.85f;
  mask.luminance_range = LuminanceRangeModel{0.25f, 0.8f, 0.1f};
  mask.color_range     = ColorRangeModel{20.0f, 200.0f, 25.0f};
  return mask;
}

auto MakeRangedDocument(bool enabled = true) -> PipelineDocument {
  auto document = MakePhotoDocument();
  auto mask     = MakeRangedMask();
  mask.enabled  = enabled;
  grade_mask_test::AddMask(*document.PrimaryGrade(), mask);
  document.MarkTopologyChanged();
  return document;
}

const NodeId kPrimaryGrade{"grade.primary"};

class MaskRangeCoverageProbeTest : public ViewportCompositeFixture {
 protected:
  /// Render @p document with @p probe and present it to the viewport photo channel and to
  /// @p coverage_sink (the base coverage channel when null).
  auto RenderProbed(const PipelineDocument& document, const MaskCoverageProbe& probe,
                    std::uint64_t request_id, const RenderRequest& request = {},
                    std::optional<FrameCompletionSubmission> submission = std::nullopt,
                    IMaskCoverageSink* coverage_sink = nullptr) -> ProbedPhotoRender {
    const auto input = MakePhotoInput();
    auto*      sink  = coverage_sink != nullptr ? coverage_sink : viewport_->maskCoverageSink();
    const auto frame = submission.value_or(PhotoSubmission(request_id));
    return RunOnRenderThread(
        [&] {
          return producer_->RenderPhotoWithProbe(document, input, request, *viewport_->frameSink(),
                                                 frame, probe, *sink);
        },
        nullptr, [this] { ServicePhotoTargets(); });
  }

  /**
   * The displayed coverage holds the codes of @p r8: red is the same code / 255 within one step of
   * a half float below 1 (the conversion of the frame image can round toward zero), green and blue
   * 0, alpha 1.
   */
  void ExpectDisplayedCodes(const std::vector<std::uint8_t>& r8, const std::string& label,
                            const ViewportMaskCoverageLayer* layer = nullptr) {
    const auto& displayed = layer != nullptr ? *layer : layer_;
    ASSERT_NE(displayed.Texture(), nullptr) << label;
    const auto texels = ReadBack(displayed.Texture());
    ASSERT_EQ(texels.size(), r8.size() * 4) << label;
    int failures = 0;
    for (std::size_t i = 0; i < r8.size() && failures < 8; ++i) {
      const float red = texels[i * 4];
      const bool  ok  = std::lround(red * 255.0f) == r8[i] &&
                      std::abs(red - static_cast<float>(r8[i]) / 255.0f) <= 0x1p-11f &&
                      texels[i * 4 + 1] == 0.0f && texels[i * 4 + 2] == 0.0f &&
                      texels[i * 4 + 3] == 1.0f;
      if (!ok) {
        ADD_FAILURE() << label << ": texel " << i << " = (" << red << ", " << texels[i * 4 + 1]
                      << ", " << texels[i * 4 + 2] << ", " << texels[i * 4 + 3]
                      << "), expected red " << int(r8[i]) << " / 255";
        ++failures;
      }
    }
  }
};

auto MixedDocument(PipelineDocument doc = MakePhotoDocument()) -> PipelineDocument {
  auto& grade = *doc.PrimaryGrade();
  for (const auto& name : {"people", "face", "left", "right"}) {
    grade_mask_test::AddMask(grade, mask_range_test::MakeFullCoverageMask(name));
  }
  grade.SetMaskOpacity(MaskId{"face"}, 0.8f);
  grade.SetMaskOpacity(MaskId{"left"}, 0.4f);
  grade.SetMaskOpacity(MaskId{"right"}, 0.8f);
  grade.SetMaskExpression({{MaskOp::Leaf, MaskId{"people"}},
                           {MaskOp::Leaf, MaskId{"face"}},
                           {MaskOp::Intersect},
                           {MaskOp::Leaf, MaskId{"left"}},
                           {MaskOp::Subtract},
                           {MaskOp::Leaf, MaskId{"right"}},
                           {MaskOp::Subtract}});
  doc.Geometry().SetCropRect({0.1f, 0.15f, 0.8f, 0.7f});
  doc.MarkTopologyChanged();
  return doc;
}

// A midtone face with a bright forehead. Use the stored AI coverage path so the result
// depends on the same asset, three subtractions and range in every render.
TEST_F(MaskRangeCoverageProbeTest, PortraitExclusionProtectsFeaturesInPreviewDetailAndBatch) {
  QImage photo(256, 192, QImage::Format_RGB32);
  photo.fill(qRgb(96, 96, 96));
  for (int y = 70; y < 80; ++y) {
    for (int x = 123; x < 133; ++x) {
      photo.setPixel(x, y, qRgb(210, 210, 210));
    }
  }
  QBuffer encoded;
  ASSERT_TRUE(encoded.open(QIODevice::WriteOnly));
  ASSERT_TRUE(photo.save(&encoded, "PNG"));
  const auto& bytes = encoded.data();
  const auto  color = ResolveRasterColorDescription(
      std::as_bytes(std::span(bytes.constData(), bytes.size())), RasterFileKind::Png);
  const auto asset  = WholeImageAsset(MakeDiscPixels(32, 24));
  auto       reader = std::make_shared<ai_mask_test::InMemoryMaskAssetReader>();
  reader->Put(asset);
  auto  doc   = CreateDefaultRasterPipelineDocument(color);
  auto& grade = *doc.PrimaryGrade();
  grade_mask_test::AddMask(grade, ai_mask_test::MakeAiMask(asset, kAnalysis, "person"));
  const auto radial = [&](const char* name, float x, float y, float w, float h) {
    return grade_mask_test::MakeRadialMask(MaskId{name},
                                           RadialMaskSource{x / 256, y / 192, w / 256, h / 192});
  };
  auto face            = radial("face", 128, 96, 34, 55);
  face.luminance_range = LuminanceRangeModel{0.7f, 1.0f, 0.05f};
  face.range_mode      = MaskRangeMode::ExcludeLuminance;
  grade_mask_test::AddMask(grade, face);
  grade_mask_test::AddMask(grade, radial("left", 115, 90, 6, 4));
  grade_mask_test::AddMask(grade, radial("right", 141, 90, 6, 4));
  grade_mask_test::AddMask(grade, radial("lips", 128, 114, 10, 4));
  grade.SetMaskExpression({{MaskOp::Leaf, MaskId{"person"}},
                           {MaskOp::Leaf, MaskId{"face"}},
                           {MaskOp::Intersect},
                           {MaskOp::Leaf, MaskId{"left"}},
                           {MaskOp::Subtract},
                           {MaskOp::Leaf, MaskId{"right"}},
                           {MaskOp::Subtract},
                           {MaskOp::Leaf, MaskId{"lips"}},
                           {MaskOp::Subtract}});
  doc.MarkTopologyChanged();

  const auto render = [&](ExecutorRole role, RenderRequest geometry = {}) {
    auto input =
        std::make_shared<ImageBuffer>(std::vector<std::uint8_t>(bytes.begin(), bytes.end()));
    const auto snapshot = PipelineGraphSnapshot::Preview(doc.Freeze(), 1, PipelineLineageId::Next(),
                                                         transaction_chain_hash_t{});
    PipelineApplyRequest request;
    request.role                = role;
    request.decode_res          = DecodeRes::FULL;
    request.geometry            = geometry;
    request.require_host_output = true;
    VulkanRenderer renderer(role, {}, nullptr, reader);
    return renderer.RenderImage(*snapshot, input, request).pixels->GetCPUData().clone();
  };
  const auto original = render(ExecutorRole::Batch);
  multi_grade_test::GradeAdjustment<ExposureModel>(doc, kPrimaryGrade, type_ids::Exposure())
      .SetValue(1.0f);
  const auto    full    = render(ExecutorRole::Batch);
  const auto    preview = render(ExecutorRole::Interactive);
  RenderRequest region;
  region.view       = ViewRequest{NormalizedRect{0.25f, 0.25f, 0.5f, 0.5f}, Extent2D{128, 96}};
  const auto detail = render(ExecutorRole::Interactive, region);
  for (const auto* pixels : {&original, &full, &preview, &detail}) {
    ASSERT_EQ(pixels->size(), pixels == &detail ? cv::Size(128, 96) : cv::Size(256, 192));
    ASSERT_EQ(pixels->type(), CV_32FC4);
    EXPECT_TRUE(cv::checkRange(*pixels, true, nullptr, -0.001, 1.001));
  }
  EXPECT_LT(cv::norm(full, preview, cv::NORM_INF), 0.0001);
  EXPECT_LT(cv::norm(full(cv::Rect(64, 48, 128, 96)), detail, cv::NORM_INF), 0.0001);
  const auto change = [&](int x, int y) {
    return full.at<cv::Vec4f>(y, x)[0] - original.at<cv::Vec4f>(y, x)[0];
  };
  EXPECT_GT(change(116, 101), 0.01f);
  EXPECT_NEAR(change(128, 75), 0.0f, 0.0001f);
  EXPECT_NEAR(change(115, 90), 0.0f, 0.0001f);
  EXPECT_NEAR(change(141, 90), 0.0f, 0.0001f);
  EXPECT_NEAR(change(128, 114), 0.0f, 0.0001f);
  EXPECT_NEAR(change(20, 20), 0.0f, 0.0001f);

  QTemporaryDir output;
  ASSERT_TRUE(output.isValid());
  const auto source = output.filePath("source.png");
  ASSERT_TRUE(photo.save(source));
  const auto export_png = [&](const cv::Mat& pixels, const QString& name) {
    const auto          path = output.filePath(name);
    ExportFormatOptions options;
    options.format_      = ImageFormatType::PNG;
    options.bit_depth_   = ExportFormatOptions::BIT_DEPTH::BIT_16;
    options.export_path_ = std::filesystem::path(path.toStdU16String());
    ImageWriter::WriteImageToPath(std::filesystem::path(source.toStdU16String()),
                                  std::make_shared<ImageBuffer>(pixels.clone()), options);
    return QImage(path);
  };
  const auto before = export_png(original, "before.png");
  const auto after  = export_png(full, "after.png");
  ASSERT_EQ(before.size(), photo.size());
  ASSERT_EQ(after.size(), photo.size());
  EXPECT_GT(after.pixelColor(116, 101).red(), before.pixelColor(116, 101).red());
  for (const QPoint p :
       {QPoint(128, 75), QPoint(115, 90), QPoint(141, 90), QPoint(128, 114), QPoint(20, 20)}) {
    EXPECT_EQ(after.pixelColor(p), before.pixelColor(p));
  }
}

TEST_F(MaskRangeCoverageProbeTest, FullPhotoPublishesGroupWithoutOverlayAndClearsOnImageChange) {
  QImage photo(128, 96, QImage::Format_RGB32);
  photo.fill(Qt::gray);
  QBuffer encoded;
  ASSERT_TRUE(encoded.open(QIODevice::WriteOnly));
  ASSERT_TRUE(photo.save(&encoded, "PNG"));
  const auto& bytes = encoded.data();
  const auto  color = ResolveRasterColorDescription(
      std::as_bytes(std::span(bytes.constData(), bytes.size())), RasterFileKind::Png);
  const auto doc      = MixedDocument(CreateDefaultRasterPipelineDocument(color));
  const auto snapshot = PipelineGraphSnapshot::Preview(doc.Freeze(), 1, PipelineLineageId::Next(),
                                                       transaction_chain_hash_t{});
  auto input = std::make_shared<ImageBuffer>(std::vector<std::uint8_t>(bytes.begin(), bytes.end()));
  auto*                sink = viewport_->frameSink();
  PipelineApplyRequest request;
  request.role                = ExecutorRole::Interactive;
  request.decode_res          = DecodeRes::FULL;
  request.sink                = sink;
  request.submission          = PhotoSubmission(75);
  request.require_host_output = false;
  RunOnRenderThread(
      [&] {
        VulkanRenderer renderer(ExecutorRole::Interactive);
        (void)renderer.RenderImage(*snapshot, input, request);
      },
      nullptr, [this] { ServicePhotoTargets(); });
  ReleasePhoto(ImportPhoto());
  EXPECT_FALSE(Consume());
  const auto thumbnails = sink->CurrentGradeThumbnails();
  ASSERT_TRUE(thumbnails);
  ASSERT_EQ(thumbnails->size(), 1u);
  EXPECT_EQ(thumbnails->front().grade_id, kPrimaryGrade);
  const auto& pixels = thumbnails->front().pixels;
  ASSERT_TRUE(pixels);
  ASSERT_EQ(pixels->size(), 128u * 128u);
  EXPECT_EQ((*pixels)[64 * 128 + 64], 51);
  viewport_->beginImageSession(kImage + 1);
  EXPECT_TRUE(sink->CurrentGradeThumbnails()->empty());
  sink->PublishGradeThumbnails(request.submission, thumbnails);
  EXPECT_TRUE(sink->CurrentGradeThumbnails()->empty());
}

TEST_F(MaskRangeCoverageProbeTest, RelationProbeKeepsTheInputBeforeLaterSubtraction) {
  const auto              doc = MixedDocument();
  const MaskCoverageProbe probe{kPrimaryGrade, MaskId{"left"}, {}, MaskCoverageTarget::Relation};
  for (int i = 0; i < 3; ++i) {
    const bool    detail = i == 2;
    auto          frame  = PhotoSubmission(81 + i);
    RenderRequest request;
    if (detail) {
      frame.mode                     = FramePresentationMode::RoiFrame;
      frame.metadata.frame_role      = FrameRole::DetailPatch;
      frame.metadata.source_roi_norm = FrameRoiRect{0.3f, 0.25f, 0.4f, 0.5f};
      request.view = ViewRequest{NormalizedRect{0.3f, 0.25f, 0.4f, 0.5f}, Extent2D{64, 48}};
    }
    const auto before = render_thread_.Post([this] { return producer_->PassStats(); }).get();
    const auto render = RenderProbed(doc, probe, 81 + i, request, frame,
                                     detail ? viewport_->detailMaskCoverageSink() : nullptr);
    ReleasePhoto(ImportPhoto(frame.metadata.frame_role));
    ASSERT_EQ(render.outcome, MaskCoverageProbeOutcome::Published);
    ASSERT_TRUE(detail ? ConsumeDetail() : Consume());
    const auto& layer = detail ? detail_layer_ : layer_;
    const auto& info  = layer.Presentation();
    EXPECT_EQ(info.operation, MaskOp::Subtract);
    EXPECT_TRUE(info.has_previous);
    EXPECT_EQ(info.mask_id, probe.mask_id);
    EXPECT_EQ(info.geometry.render_extent, render.photo.geometry.render_extent);
    EXPECT_EQ(info.geometry.render_to_reference.m[2],
              render.photo.geometry.render_to_reference.m[2]);
    const auto values = ReadBack(layer.Texture());
    ASSERT_EQ(values.size(), render.probed_r8.size() * 4);
    for (std::size_t p = 0; p < values.size(); p += 4) {
      ASSERT_NEAR(values[p], 0.4f, 0.001f);
      ASSERT_NEAR(values[p + 1], 0.8f, 0.001f);
      ASSERT_NEAR(values[p + 2], 0.2f, 0.001f);
      ASSERT_EQ(values[p + 3], 1.0f);
    }
    const auto after = render_thread_.Post([this] { return producer_->PassStats(); }).get();
    EXPECT_EQ(after.mask_composition_dispatches - before.mask_composition_dispatches,
              i == 1 ? 1u : 3u);
    EXPECT_EQ(after.mask_display_dispatches - before.mask_display_dispatches, 1u);
    EXPECT_EQ(after.mask_union_skip - before.mask_union_skip, i == 1 ? 1u : 0u);
  }
}

TEST_F(MaskRangeCoverageProbeTest, ModeOnlyEditRecomputesSubtractionAndKeepsTheEyeClear) {
  auto         doc   = MakePhotoDocument();
  auto&        grade = *doc.PrimaryGrade();
  const MaskId face{"face"}, eye{"eye"};
  grade_mask_test::AddMask(grade, mask_range_test::MakeFullCoverageMask("face"));
  grade_mask_test::AddMask(grade, mask_range_test::MakeSoftRadialMask("eye"));
  grade.SetMaskLuminanceRange(face, LuminanceRangeModel{0.6f, 1.0f, 0.2f});
  grade.SetMaskExpression({{MaskOp::Leaf, face}, {MaskOp::Leaf, eye}, {MaskOp::Subtract}});
  doc.MarkTopologyChanged();
  const MaskCoverageProbe probe{grade.Id(), eye, {}, MaskCoverageTarget::Relation};
  std::vector<float>      original;
  for (int pass = 0; pass < 3; ++pass) {
    if (pass == 1) grade.SetMaskRangeMode(face, MaskRangeMode::ExcludeLuminance);
    if (pass == 2) grade.SetMaskRangeMode(face, MaskRangeMode::Include);
    const auto frame = RenderProbed(doc, probe, 120 + pass);
    ReleasePhoto(ImportPhoto());
    ASSERT_EQ(frame.outcome, MaskCoverageProbeOutcome::Published);
    ASSERT_TRUE(Consume());
    EXPECT_EQ(layer_.Presentation().operation, MaskOp::Subtract);
    const auto rgba = ReadBack(layer_.Texture());
    ASSERT_EQ(rgba.size(), frame.photo.rgba.size());
    if (pass == 0) original = rgba;
    ASSERT_EQ(original.size(), rgba.size());
    bool clear   = false;
    bool changed = false;
    for (std::size_t p = 0; p < rgba.size(); p += 4) {
      const float selection = rgba[p + 1];
      ASSERT_EQ(rgba[p], original[p]);
      ASSERT_NEAR(rgba[p + 2], std::min(selection, 1.0f - rgba[p]), 0.001f);
      if (pass == 1) ASSERT_NEAR(selection + original[p + 1], 1.0f, 0.005f);
      if (rgba[p] == 1) {
        ASSERT_EQ(rgba[p + 2], 0);
        clear = true;
      }
      changed |= rgba[p + 2] != original[p + 2];
    }
    EXPECT_TRUE(clear);
    EXPECT_EQ(changed, pass == 1);
    if (pass == 2) EXPECT_EQ(rgba, original);
  }
}

TEST_F(MaskRangeCoverageProbeTest, ReopenedSubtractionKeepsTheGroupedUnionDistinct) {
  auto  doc   = MakePhotoDocument();
  auto& grade = *doc.PrimaryGrade();
  for (const auto& name : {"a", "b", "c"})
    grade_mask_test::AddMask(grade, mask_range_test::MakeFullCoverageMask(name));
  grade.SetMaskOpacity(MaskId{"b"}, 0.6f);
  grade.SetMaskOpacity(MaskId{"c"}, 0.8f);
  doc.MarkTopologyChanged();
  const MaskTerm a{MaskOp::Leaf, MaskId{"a"}}, b{MaskOp::Leaf, MaskId{"b"}},
      c{MaskOp::Leaf, MaskId{"c"}};
  const MaskCoverageProbe probe{grade.Id(), {}, {}, MaskCoverageTarget::Grade};
  std::vector<float>      previous;
  for (const MaskExpression& terms :
       {MaskExpression{a, b, c, {MaskOp::Add}, {MaskOp::Group}, {MaskOp::Subtract}},
        MaskExpression{a, b, {MaskOp::Subtract}, {MaskOp::Group}, c, {MaskOp::Add}}}) {
    grade.SetMaskExpression(terms);
    const auto reopened = PipelineDocument::FromJson(doc.ToJson());
    EXPECT_EQ(reopened.PrimaryGrade()->Expression(), terms);
    const auto render = RenderProbed(reopened, probe, previous.empty() ? 110 : 111);
    ReleasePhoto(ImportPhoto());
    ASSERT_EQ(render.outcome, MaskCoverageProbeOutcome::Published);
    ASSERT_TRUE(Consume());
    const auto values = ReadBack(layer_.Texture());
    ASSERT_FALSE(values.empty());
    if (!previous.empty()) {
      ASSERT_EQ(previous.size(), values.size());
      EXPECT_LT(previous.front(), values.front());
    }
    previous = values;
  }
}

TEST_F(MaskRangeCoverageProbeTest, GroupProbeReadsComposedCoverageOnCacheHit) {
  const auto              doc = MixedDocument();
  const MaskCoverageProbe probe{kPrimaryGrade, {}, {}, MaskCoverageTarget::Grade};
  for (int i = 0; i < 2; ++i) {
    const auto render = RenderProbed(doc, probe, 91 + i);
    ReleasePhoto(ImportPhoto());
    ASSERT_EQ(render.outcome, MaskCoverageProbeOutcome::Published);
    ASSERT_TRUE(Consume());
    EXPECT_EQ(layer_.Presentation().target, MaskCoverageTarget::Grade);
    ExpectDisplayedCodes(std::vector<std::uint8_t>(render.photo.rgba.size() / 4, 51),
                         "final group");
    const auto stats = render_thread_.Post([this] { return producer_->PassStats(); }).get();
    EXPECT_EQ(stats.mask_union_execute, 1u);
    EXPECT_EQ(stats.mask_union_skip, i);
    EXPECT_EQ(stats.mask_composition_dispatches, 3u);
  }
}

TEST_F(MaskRangeCoverageProbeTest, PresentedCoverageEqualsTheProbedMaskR8) {
  const auto document = MakeRangedDocument();
  const auto probe    = MaskCoverageProbe{kPrimaryGrade, MaskId{"mask.ranged"}};
  const auto render   = RenderProbed(document, probe, 21);
  ASSERT_EQ(render.outcome, MaskCoverageProbeOutcome::Published);
  ReleasePhoto(ImportPhoto());
  ASSERT_TRUE(Consume());

  ASSERT_EQ(render.probed_r8.size(),
            static_cast<std::size_t>(render.photo.extent.width) * render.photo.extent.height);
  ExpectDisplayedCodes(render.probed_r8, "probed Mask");
  // The coverage frame follows its photo frame.
  EXPECT_EQ(layer_.Presentation().identity.request_id, 21u);
  EXPECT_EQ(layer_.Presentation().identity.session_epoch, kEpoch);
  EXPECT_EQ(layer_.Presentation().identity.image_identity, kImage);
  EXPECT_EQ(layer_.Presentation().geometry.render_extent, render.photo.geometry.render_extent);
  const auto& presented = layer_.Presentation().geometry.render_to_reference.m;
  EXPECT_TRUE(std::equal(std::begin(presented), std::end(presented),
                         std::begin(render.photo.geometry.render_to_reference.m)));
  // The ranges remove part of the Radial: the coverage has unselected, partial, and selected
  // pixels.
  const auto spread = mask_range_test::SpreadOf(render.probed_r8);
  EXPECT_GE(spread.zero, 20u);
  EXPECT_GE(spread.partial, 20u);
}

TEST_F(MaskRangeCoverageProbeTest, ProbeChangesNoPhotoPixelAndNoResultKey) {
  const auto document = MakeRangedDocument();
  const auto probe    = MaskCoverageProbe{kPrimaryGrade, MaskId{"mask.ranged"}};
  const auto input    = MakePhotoInput();

  const auto probed   = RenderProbed(document, probe, 31);
  ASSERT_EQ(probed.outcome, MaskCoverageProbeOutcome::Published);
  ReleasePhoto(ImportPhoto());

  // The same document without the probe: every result of the probed render is valid, and the
  // display output is byte-identical.
  const auto before = render_thread_.Post([this] { return producer_->PassStats(); }).get();
  const auto plain  = RunOnRenderThread(
      [&] {
        return producer_->RenderPhoto(document, input, RenderRequest{}, *viewport_->frameSink(),
                                       PhotoSubmission(32));
      },
      nullptr, [this] { ServicePhotoTargets(); });
  ReleasePhoto(ImportPhoto());
  const auto after = render_thread_.Post([this] { return producer_->PassStats(); }).get();
  EXPECT_EQ(after.mask_execute, before.mask_execute);
  EXPECT_EQ(after.mask_skip, before.mask_skip + 1);
  EXPECT_EQ(after.drt_execute, before.drt_execute);
  EXPECT_EQ(after.drt_skip, before.drt_skip + 1);
  ASSERT_EQ(plain.rgba.size(), probed.photo.rgba.size());
  EXPECT_EQ(
      std::memcmp(plain.rgba.data(), probed.photo.rgba.data(), plain.rgba.size() * sizeof(float)),
      0)
      << "the probe changed the photo output";

  // The probe of a valid Mask result: no pass runs again, and the coverage is still published.
  const auto again = RenderProbed(document, probe, 33);
  ReleasePhoto(ImportPhoto());
  const auto last = render_thread_.Post([this] { return producer_->PassStats(); }).get();
  EXPECT_EQ(last.mask_execute, after.mask_execute);
  EXPECT_EQ(last.drt_execute, after.drt_execute);
  ASSERT_EQ(again.outcome, MaskCoverageProbeOutcome::Published);
  ASSERT_TRUE(Consume());
  EXPECT_EQ(layer_.Presentation().identity.request_id, 33u);
  ExpectDisplayedCodes(again.probed_r8, "probe of a valid Mask result");
  EXPECT_EQ(again.probed_r8, probed.probed_r8);
}

/// The document of the two-Grade test: Grade 1 sets every pixel to one orange color (a constant
/// 3D LUT), and Grade 2 is a clean Grade.
auto MakeOrangeFirstGradeDocument() -> PipelineDocument {
  auto       document = multi_grade_test::MakeIdentityGradeDocument();
  const auto cube     = std::filesystem::absolute("build/tmp/mask_range_probe/vulkan/orange.cube");
  multi_grade_test::WriteConstantRgbCube(cube, 0.62f, 0.38f, 0.12f);
  multi_grade_test::GradeAdjustment<LmtModel>(document, kPrimaryGrade, type_ids::Lmt())
      .SetCubePath(cube.string());
  multi_grade_test::AddCleanGradesBeforeDrt(document, {"grade.b"});
  return document;
}

/// A whole-image Mask with a wide Hue Range that contains orange and many photo hues.
auto MakeWideHueMask(std::string id) -> MaskModel {
  auto mask        = mask_range_test::MakeFullCoverageMask(std::move(id));
  mask.color_range = ColorRangeModel{0.0f, 300.0f, 12.0f};
  return mask;
}

/**
 * The same wide Hue Range on a Grade 2 Mask and on a Grade 1 Mask. The Grade 2 coverage is 255 at
 * every pixel, because Grade 2 reads the orange Grade 1 output; the Grade 1 coverage follows the
 * colors of the photo, which enter Grade 1. (A Mask restricts its own Grade, so the Grade 1 Mask is
 * in a second document.)
 */
TEST_F(MaskRangeCoverageProbeTest, SecondGradeCoverageIsComputedFromFirstGradeOutput) {
  auto second_document = MakeOrangeFirstGradeDocument();
  grade_mask_test::AddMask(*multi_grade_test::GradeNode(second_document, "grade.b"),
                           MakeWideHueMask("mask.second"));
  second_document.MarkTopologyChanged();
  const auto second = RenderProbed(second_document, {NodeId{"grade.b"}, MaskId{"mask.second"}}, 41);
  ReleasePhoto(ImportPhoto());
  ASSERT_EQ(second.outcome, MaskCoverageProbeOutcome::Published);
  ASSERT_TRUE(Consume());
  EXPECT_EQ(layer_.Presentation().identity.request_id, 41u);
  ExpectDisplayedCodes(second.probed_r8, "Grade 2 Mask");
  ASSERT_FALSE(second.probed_r8.empty());
  EXPECT_TRUE(std::all_of(second.probed_r8.begin(), second.probed_r8.end(), [](std::uint8_t code) {
    return code == 255;
  })) << "the Grade 2 range must read the orange Grade 1 output";

  auto first_document = MakeOrangeFirstGradeDocument();
  grade_mask_test::AddMask(*first_document.PrimaryGrade(), MakeWideHueMask("mask.first"));
  first_document.MarkTopologyChanged();
  const auto first = RenderProbed(first_document, {kPrimaryGrade, MaskId{"mask.first"}}, 42);
  ReleasePhoto(ImportPhoto());
  ASSERT_EQ(first.outcome, MaskCoverageProbeOutcome::Published);
  ASSERT_TRUE(Consume());
  ExpectDisplayedCodes(first.probed_r8, "Grade 1 Mask");
  const std::set<std::uint8_t> first_codes(first.probed_r8.begin(), first.probed_r8.end());
  EXPECT_GE(first_codes.size(), 3u) << "the Grade 1 coverage must follow the photo colors";
  EXPECT_LT(std::count(first.probed_r8.begin(), first.probed_r8.end(), std::uint8_t{255}),
            static_cast<std::ptrdiff_t>(first.probed_r8.size()));
}

TEST_F(MaskRangeCoverageProbeTest, ExclusionReadsUpstreamExposureAndIgnoresItsOwnExposure) {
  auto doc = multi_grade_test::MakeIdentityGradeDocument();
  multi_grade_test::AddCleanGradesBeforeDrt(doc, {"grade.b"});
  const NodeId owner{"grade.b"};
  auto*        grade   = multi_grade_test::GradeNode(doc, "grade.b");
  auto         mask    = mask_range_test::MakeFullCoverageMask("light");
  mask.luminance_range = LuminanceRangeModel{0.6f, 1.0f, 0.2f};
  mask.range_mode      = MaskRangeMode::ExcludeLuminance;
  grade_mask_test::AddMask(*grade, mask);
  doc.MarkTopologyChanged();
  const auto render = [&](std::uint64_t id) {
    const auto frame = RenderProbed(doc, {owner, mask.id}, id);
    ReleasePhoto(ImportPhoto());
    EXPECT_EQ(frame.outcome, MaskCoverageProbeOutcome::Published);
    EXPECT_TRUE(Consume());
    ExpectDisplayedCodes(frame.probed_r8, "exclusion");
    return frame.probed_r8;
  };
  const auto excluded = render(81);
  ASSERT_FALSE(excluded.empty());
  multi_grade_test::GradeAdjustment<ExposureModel>(doc, owner, type_ids::Exposure()).SetValue(1.5f);
  EXPECT_EQ(render(82), excluded);
  grade->SetMaskRangeMode(mask.id, MaskRangeMode::Include);
  const auto included = render(83);
  ASSERT_EQ(included.size(), excluded.size());
  for (std::size_t p = 0; p < included.size(); ++p) {
    ASSERT_LE(std::abs(included[p] + excluded[p] - 255), 1);
  }
  grade->SetMaskRangeMode(mask.id, MaskRangeMode::ExcludeLuminance);
  EXPECT_EQ(render(84), excluded);
  multi_grade_test::GradeAdjustment<ExposureModel>(doc, kPrimaryGrade, type_ids::Exposure())
      .SetValue(-3.0f);
  EXPECT_NE(render(85), excluded);
}

TEST_F(MaskRangeCoverageProbeTest, DetailRoiRenderPublishesToTheDetailChannel) {
  const auto         document = MakeRangedDocument();
  const auto         probe    = MaskCoverageProbe{kPrimaryGrade, MaskId{"mask.ranged"}};
  const FrameRoiRect roi{0.3f, 0.25f, 0.4f, 0.5f};
  RenderRequest      request;
  request.view = ViewRequest{NormalizedRect{roi.x, roi.y, roi.width, roi.height}, Extent2D{64, 48}};
  auto submission                     = PhotoSubmission(61);
  submission.metadata.frame_role      = FrameRole::DetailPatch;
  submission.metadata.source_roi_norm = roi;
  submission.mode                     = FramePresentationMode::RoiFrame;

  const auto render =
      RenderProbed(document, probe, 61, request, submission, viewport_->detailMaskCoverageSink());
  ReleasePhoto(ImportPhoto(FrameRole::DetailPatch));
  ASSERT_EQ(render.outcome, MaskCoverageProbeOutcome::Published);
  ASSERT_TRUE(ConsumeDetail());
  EXPECT_FALSE(Consume()) << "the base coverage channel must not receive the detail frame";
  EXPECT_EQ(layer_.Texture(), nullptr);

  // The detail frame has the grid of the ROI render, finer than the full frame of the same view.
  const auto& presented = detail_layer_.Presentation();
  EXPECT_EQ(presented.identity.request_id, 61u);
  EXPECT_EQ(presented.geometry.render_extent, render.photo.geometry.render_extent);
  EXPECT_NE(presented.geometry.render_to_reference.m[2], 0.0f) << "the ROI starts inside the image";
  ExpectDisplayedCodes(render.probed_r8, "detail ROI Mask", &detail_layer_);
  EXPECT_GE(mask_range_test::SpreadOf(render.probed_r8).partial, 20u);

  auto excluded_doc = MakeRangedDocument();
  excluded_doc.PrimaryGrade()->SetMaskRangeMode(probe.mask_id, MaskRangeMode::ExcludeOverlap);
  submission.metadata.presentation_request_id = 62;
  const auto excluded = RenderProbed(excluded_doc, probe, 62, request, submission,
                                     viewport_->detailMaskCoverageSink());
  ReleasePhoto(ImportPhoto(FrameRole::DetailPatch));
  ASSERT_EQ(excluded.outcome, MaskCoverageProbeOutcome::Published);
  ASSERT_TRUE(ConsumeDetail());
  EXPECT_EQ(excluded.photo.geometry.render_extent, render.photo.geometry.render_extent);
  EXPECT_NE(excluded.probed_r8, render.probed_r8);
  ExpectDisplayedCodes(excluded.probed_r8, "excluded detail ROI", &detail_layer_);
}

/**
 * #604: the probe of the candidate of a new AI Mask, on a Grade without Masks, shows the R8 that
 * MaskEvaluate writes for the same Mask after its commit (the candidate pixels as its asset, the
 * same edge values and ranges, no invert, opacity 1). It evaluates no Mask pass and changes no
 * photo pixel. Without the ranges the coverage is different, so the ranges are applied.
 */
TEST_F(MaskRangeCoverageProbeTest, CandidateProbeShowsTheR8OfTheCommittedMaskAndKeepsThePhoto) {
  const auto                 pixels = MakeCandidatePixels(0);
  const AiMaskEdgeAdjustment edge{1.5f, 1};
  const LuminanceRangeModel  luminance{0.25f, 0.8f, 0.1f};
  const ColorRangeModel      hue{20.0f, 200.0f, 25.0f};

  const auto                 asset  = WholeImageAsset(pixels);
  auto                       reader = std::make_shared<ai_mask_test::InMemoryMaskAssetReader>();
  reader->Put(asset);
  render_thread_.Post([&] { producer_->SetMaskAssets(reader); }).get();
  auto committed_mask            = ai_mask_test::MakeAiMask(asset, kAnalysis, "mask.ai", edge);
  committed_mask.luminance_range = luminance;
  committed_mask.color_range     = hue;
  auto committed_document        = MakePhotoDocument();
  grade_mask_test::AddMask(*committed_document.PrimaryGrade(), committed_mask);
  committed_document.MarkTopologyChanged();
  const auto committed =
      RenderProbed(committed_document, {kPrimaryGrade, MaskId{"mask.ai"}, std::nullopt}, 71);
  ReleasePhoto(ImportPhoto());
  ASSERT_EQ(committed.outcome, MaskCoverageProbeOutcome::Published);
  ASSERT_TRUE(Consume());
  const auto spread = mask_range_test::SpreadOf(committed.probed_r8);
  EXPECT_GE(spread.zero, 20u);
  EXPECT_GE(spread.partial, 20u);

  const auto document = MakePhotoDocument();
  const auto input    = MakePhotoInput();
  const auto plain    = RunOnRenderThread(
      [&] {
        return producer_->RenderPhoto(document, input, RenderRequest{}, *viewport_->frameSink(),
                                         PhotoSubmission(72));
      },
      nullptr, [this] { ServicePhotoTargets(); });
  ReleasePhoto(ImportPhoto());
  const auto before = render_thread_.Post([this] { return producer_->PassStats(); }).get();
  const MaskCoverageProbe probe{
      kPrimaryGrade, MaskId{},
      MaskCoverageProbeCandidate{MaskCoverageCandidateSelection{pixels, kAnalysis, edge}, luminance,
                                 hue}};
  const auto candidate = RenderProbed(document, probe, 73);
  ReleasePhoto(ImportPhoto());
  const auto after = render_thread_.Post([this] { return producer_->PassStats(); }).get();
  ASSERT_EQ(candidate.outcome, MaskCoverageProbeOutcome::Published);
  ASSERT_TRUE(Consume());
  EXPECT_EQ(layer_.Presentation().identity.request_id, 73u);
  EXPECT_EQ(layer_.Presentation().geometry.render_extent, committed.photo.geometry.render_extent);
  ExpectDisplayedCodes(committed.probed_r8, "candidate of the new AI Mask");
  EXPECT_EQ(after.mask_execute, before.mask_execute) << "the candidate is not a Mask pass";
  ASSERT_EQ(plain.rgba.size(), candidate.photo.rgba.size());
  EXPECT_EQ(std::memcmp(plain.rgba.data(), candidate.photo.rgba.data(),
                        plain.rgba.size() * sizeof(float)),
            0)
      << "the candidate probe changed the photo output";

  // The same candidate without ranges shows a different coverage.
  auto unranged                       = probe;
  unranged.candidate->luminance_range = std::nullopt;
  unranged.candidate->color_range     = std::nullopt;
  const auto full                     = RenderProbed(document, unranged, 74);
  ReleasePhoto(ImportPhoto());
  ASSERT_EQ(full.outcome, MaskCoverageProbeOutcome::Published);
  ASSERT_TRUE(Consume());
  const auto  texels  = ReadBack(layer_.Texture());
  std::size_t changed = 0;
  for (std::size_t i = 0; i < committed.probed_r8.size() && i * 4 < texels.size(); ++i) {
    changed += std::lround(texels[i * 4] * 255.0f) != committed.probed_r8[i] ? 1 : 0;
  }
  EXPECT_GE(changed, 20u) << "the candidate ranges did not change its coverage";

  auto excluded                  = probe;
  excluded.candidate->range_mode = MaskRangeMode::ExcludeOverlap;
  committed_document.PrimaryGrade()->SetMaskRangeMode(committed_mask.id,
                                                      MaskRangeMode::ExcludeOverlap);
  const auto stored = RenderProbed(committed_document, {kPrimaryGrade, committed_mask.id}, 75);
  ReleasePhoto(ImportPhoto());
  ASSERT_TRUE(Consume());
  ASSERT_EQ(stored.probed_r8.size(), committed.probed_r8.size());
  ASSERT_EQ(texels.size(), stored.probed_r8.size() * 4);
  for (std::size_t p = 0; p < stored.probed_r8.size(); ++p) {
    ASSERT_LE(
        std::abs(stored.probed_r8[p] + committed.probed_r8[p] - std::lround(texels[4 * p] * 255)),
        1);
  }
  const auto preview = RenderProbed(document, excluded, 76);
  ReleasePhoto(ImportPhoto());
  ASSERT_EQ(preview.outcome, MaskCoverageProbeOutcome::Published);
  ASSERT_TRUE(Consume());
  ExpectDisplayedCodes(stored.probed_r8, "joint exclusion on AI candidate");
  unranged.candidate->range_mode = MaskRangeMode::ExcludeHue;
  const auto empty               = RenderProbed(document, unranged, 77);
  ReleasePhoto(ImportPhoto());
  ASSERT_EQ(empty.outcome, MaskCoverageProbeOutcome::Published);
  ASSERT_TRUE(Consume());
  ExpectDisplayedCodes(std::vector<std::uint8_t>(stored.probed_r8.size(), 0), "excluded full hue");
}

TEST_F(MaskRangeCoverageProbeTest, ProbeOfAMaskThatTheRenderSkipsClearsTheCoverage) {
  const auto probe = MaskCoverageProbe{kPrimaryGrade, MaskId{"mask.ranged"}};
  const auto shown = RenderProbed(MakeRangedDocument(), probe, 51);
  ReleasePhoto(ImportPhoto());
  ASSERT_EQ(shown.outcome, MaskCoverageProbeOutcome::Published);
  ASSERT_TRUE(Consume());
  ASSERT_NE(layer_.Texture(), nullptr);

  // The disabled Mask is not evaluated: the older coverage must not stay displayed.
  const auto disabled = RenderProbed(MakeRangedDocument(false), probe, 52);
  ReleasePhoto(ImportPhoto());
  EXPECT_EQ(disabled.outcome, MaskCoverageProbeOutcome::NotEvaluated);
  EXPECT_TRUE(disabled.probed_r8.empty());
  EXPECT_TRUE(layer_.ApplyClear());
  EXPECT_EQ(layer_.Texture(), nullptr);
  EXPECT_FALSE(Consume());

  // A Mask id that the Grade does not have is not evaluated either.
  const auto missing =
      RenderProbed(MakeRangedDocument(), {kPrimaryGrade, MaskId{"mask.absent"}}, 53);
  ReleasePhoto(ImportPhoto());
  EXPECT_EQ(missing.outcome, MaskCoverageProbeOutcome::NotEvaluated);
}

}  // namespace
}  // namespace altraw::editor_rhi

int main(int argc, char** argv) {
  return altraw::editor_rhi::coverage_test::RunCoverageChannelTests(argc, argv);
}
