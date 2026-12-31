//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/adjustment_runtime.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>

#include "edit/geometry/resolved_render_geometry.hpp"
#include "edit/graph/develop_color_transform.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/operators/models/cat02_white_balance_model.hpp"
#include "edit/operators/models/clarity_model.hpp"
#include "edit/operators/models/color_wheel_model.hpp"
#include "edit/operators/models/color_wheel_tone.hpp"
#include "edit/operators/models/curve_model.hpp"
#include "edit/operators/models/grade_skin_retouch_model.hpp"
#include "edit/operators/models/hls_model.hpp"
#include "edit/operators/models/i_operator_model.hpp"
#include "edit/operators/models/lmt_model.hpp"
#include "edit/operators/models/scalar_operator_model.hpp"
#include "edit/operators/models/sharpen_model.hpp"
#include "edit/operators/models/tone_curve_spline.hpp"
#include "edit/runtime/clarity_pyramid_plan.hpp"

namespace altraw {
namespace {

constexpr std::size_t   kCurvePointCapacity       = tone_curve::kMaxControlPoints;
constexpr float         kHalationSigma            = 7.0f;
constexpr float         kHalationStrengthScale    = 2.0f;
constexpr float         kHalationRedshift[3]      = {1.0f, 0.05f, 0.02f};
static_assert(3 * kCurvePointCapacity * sizeof(float) == sizeof(GradeAdjustmentParams::values),
              "The Curve slot holds x, y, and slope of every control point");

/** @brief Mean of the X/Y render-to-reference scales, clamped like the per-axis helper. */
auto NeighborhoodRenderScale(const ResolvedRenderGeometry& geometry) -> float {
  return 0.5f * (RenderAxisScale(geometry, true) + RenderAxisScale(geometry, false));
}

}  // namespace

auto TryResolveAdjustmentBehavior(const OperatorTypeId& type) -> std::optional<AdjustmentBehavior> {
  using enum AdjustmentBehavior;
  if (type == type_ids::Cat02WhiteBalance()) return Cat02WhiteBalance;
  if (type == type_ids::Exposure()) return Exposure;
  if (type == type_ids::Contrast()) return Contrast;
  if (type == type_ids::White()) return White;
  if (type == type_ids::Black()) return Black;
  if (type == type_ids::Shadows()) return Shadows;
  if (type == type_ids::Highlights()) return Highlights;
  if (type == type_ids::Curve()) return Curve;
  if (type == type_ids::Hls()) return Hls;
  if (type == type_ids::Saturation()) return Saturation;
  if (type == type_ids::Vibrance()) return Vibrance;
  if (type == type_ids::ColorWheel()) return ColorWheel;
  if (type == type_ids::Lmt()) return Lmt;
  if (type == type_ids::GradeSkinRetouch()) return SkinRetouch;
  if (type == type_ids::Clarity() || type == type_ids::GradeClarity()) return Clarity;
  if (type == type_ids::Sharpen() || type == type_ids::GradeSharpen()) return Sharpen;
  if (type == type_ids::Halation()) return Halation;
  if (type == type_ids::FilmGrain()) return FilmGrain;
  return std::nullopt;
}

auto ResolveAdjustmentBehavior(const OperatorTypeId& type) -> AdjustmentBehavior {
  if (auto behavior = TryResolveAdjustmentBehavior(type)) {
    return *behavior;
  }
  throw std::runtime_error("Primary grade: unregistered adjustment type '" +
                           std::string{type.Text()} + "'");
}

auto IsLocalToneBehavior(AdjustmentBehavior behavior) -> bool {
  return behavior == AdjustmentBehavior::Shadows || behavior == AdjustmentBehavior::Highlights;
}

auto IsNeighborhoodBehavior(AdjustmentBehavior behavior) -> bool {
  return behavior == AdjustmentBehavior::SkinRetouch || behavior == AdjustmentBehavior::Clarity ||
         behavior == AdjustmentBehavior::Sharpen || behavior == AdjustmentBehavior::Halation ||
         behavior == AdjustmentBehavior::FilmGrain;
}

[[noreturn]] void ThrowModelMismatch() {
  throw std::runtime_error("Primary grade: Model type does not match adjustment behavior");
}

template <class Model>
auto RequireModel(const IOperatorModel& model) -> const Model& {
  const auto* typed = dynamic_cast<const Model*>(&model);
  if (typed == nullptr) {
    ThrowModelMismatch();
  }
  return *typed;
}

/// The fields of a DRT/Post or Grade Clarity Model.
auto RequireClarityPayload(const IOperatorModel& model) -> ClarityPayload {
  auto payload = ReadClarityPayload(model);
  if (!payload.has_value()) {
    ThrowModelMismatch();
  }
  return *payload;
}

/// The fields of a DRT/Post or Grade Sharpen Model.
auto RequireSharpenPayload(const IOperatorModel& model) -> SharpenPayload {
  auto payload = ReadSharpenPayload(model);
  if (!payload.has_value()) {
    ThrowModelMismatch();
  }
  return *payload;
}

template <class Model>
void PackScalarValue(const IOperatorModel& model, GradeAdjustmentParams& result) {
  result.values[0] = RequireModel<Model>(model).Read(
      [](const ScalarFloatPayload& payload) { return payload.value; });
}

auto MakeGradeRuntimeParams(const IOperatorModel& model, AdjustmentBehavior behavior)
    -> GradeAdjustmentParams {
  const auto resolved = TryResolveAdjustmentBehavior(model.Type());
  if (!resolved.has_value() || *resolved != behavior) {
    ThrowModelMismatch();
  }

  GradeAdjustmentParams result;
  result.behavior = static_cast<std::uint32_t>(behavior);

  switch (behavior) {
    case AdjustmentBehavior::Exposure:
      PackScalarValue<ExposureModel>(model, result);
      return result;
    case AdjustmentBehavior::Contrast:
      PackScalarValue<ContrastModel>(model, result);
      return result;
    case AdjustmentBehavior::White:
      PackScalarValue<WhiteModel>(model, result);
      return result;
    case AdjustmentBehavior::Black:
      PackScalarValue<BlackModel>(model, result);
      return result;
    case AdjustmentBehavior::Shadows:
      PackScalarValue<ShadowsModel>(model, result);
      return result;
    case AdjustmentBehavior::Highlights:
      PackScalarValue<HighlightsModel>(model, result);
      return result;
    case AdjustmentBehavior::Saturation:
      PackScalarValue<SaturationModel>(model, result);
      return result;
    case AdjustmentBehavior::Vibrance:
      PackScalarValue<VibranceModel>(model, result);
      return result;
    case AdjustmentBehavior::SkinRetouch:
      // The slot keeps source pixels and the mode ID. All strengths are fractions.
      RequireModel<GradeSkinRetouchModel>(model).Read([&](const SkinRetouchPayload& p) {
        result.values[0] = static_cast<float>(p.mode);
        result.values[1] = p.smoothing / 100.0f;
        result.values[2] = p.texture / 100.0f;
        result.values[3] = p.radius;
        result.values[4] = p.hue_uniformity / 100.0f;
        result.values[5] = p.saturation_uniformity / 100.0f;
        result.values[6] = p.shadow_softening / 100.0f;
        result.values[7] = p.rosiness / 100.0f;
        result.values[8] = p.brightness / 100.0f;
      });
      return result;
    case AdjustmentBehavior::Clarity: {
      const auto payload = RequireClarityPayload(model);
      result.values[0]   = payload.amount;
      result.values[1]   = payload.scale;
      result.values[2]   = payload.midtone_emphasis;
      result.values[3]   = payload.edge_protection;
      return result;
    }
    case AdjustmentBehavior::Halation:
      PackScalarValue<HalationModel>(model, result);
      return result;
    case AdjustmentBehavior::FilmGrain:
      PackScalarValue<FilmGrainModel>(model, result);
      return result;
    case AdjustmentBehavior::Cat02WhiteBalance:
      return RequireModel<Cat02WhiteBalanceModel>(model).Read(
          [behavior](const Cat02WhiteBalancePayload& payload) {
            GradeAdjustmentParams packed;
            packed.behavior = static_cast<std::uint32_t>(behavior);
            // values[0] != 0 selects the kernel branch; the AP1 white default is identity.
            const bool identity = payload.temperature == kCat02DefaultTemperature &&
                                  payload.tint == kCat02DefaultTint;
            if (!payload.enabled || identity) {
              return packed;
            }
            const auto matrix = BuildAp1Cat02WhiteBalanceMatrix(payload.temperature, payload.tint);
            packed.values[0]  = 1.0f;
            std::copy(matrix.begin(), matrix.end(), packed.values + 1);
            return packed;
          });
    case AdjustmentBehavior::Curve:
      throw std::runtime_error(
          "Primary grade: the Curve slot has four records; use MakeCurveGradeRuntimeParams");
    case AdjustmentBehavior::Hls:
      return RequireModel<HlsModel>(model).Read([behavior](const HlsPayload& payload) {
        GradeAdjustmentParams packed;
        packed.behavior = static_cast<std::uint32_t>(behavior);
        bool adjusts    = false;
        for (int i = 0; i < kHlsHueBinCount; ++i) {
          const auto index             = static_cast<std::size_t>(i);
          const auto& band             = payload.hls_adj_table[index];
          packed.values[i]             = payload.hue_bins[index];
          packed.values[8 + i * 3]     = band.h;
          packed.values[8 + i * 3 + 1] = band.l;
          packed.values[8 + i * 3 + 2] = band.s;
          packed.values[32 + i]        = payload.h_range_table[index];
          adjusts = adjusts || band.h != 0.0f || band.l != 0.0f || band.s != 0.0f;
        }
        // count 0: no band has an adjustment, and the kernel leaves the color unchanged without the
        // band weights of each pixel (#1639).
        packed.count = adjusts ? kHlsHueBinCount : 0;
        return packed;
      });
    case AdjustmentBehavior::ColorWheel:
      return RequireModel<ColorWheelModel>(model).Read(
          [behavior](const ColorWheelPayload& payload) {
            // Layout read by ApplyToneWheel in the CUDA, OpenCL, and Metal grade kernels.
            GradeAdjustmentParams packed;
            packed.behavior   = static_cast<std::uint32_t>(behavior);
            const auto params = color_wheel::ResolveToneWheelKernelParams(payload);
            for (std::size_t ch = 0; ch < 3; ++ch) {
              packed.values[ch]     = params.offset_acescc_[ch];
              packed.values[3 + ch] = params.lift_scale_[ch];
              packed.values[6 + ch] = params.gamma_exponent_[ch];
              packed.values[9 + ch] = params.gain_scale_[ch];
            }
            packed.values[12] = params.tone_black_acescc_;
            packed.values[13] = params.tone_range_acescc_;
            return packed;
          });
    case AdjustmentBehavior::Sharpen: {
      const auto payload = RequireSharpenPayload(model);
      result.values[0]   = payload.amount;
      result.values[1]   = payload.radius;
      result.values[2]   = payload.threshold;
      result.values[3]   = payload.detail;
      result.values[4]   = payload.edge_masking;
      return result;
    }
    case AdjustmentBehavior::Lmt:
      return RequireModel<LmtModel>(model).Read([behavior](const LmtPayload& payload) {
        // values[0]: configured LUT strength, 0 when no LUT is referenced. Whether the
        // resource is available is expressed by the bound LUT: a missing file binds an
        // empty (edge 0) LUT and the kernels skip the operation without a parameter change.
        GradeAdjustmentParams packed;
        packed.behavior  = static_cast<std::uint32_t>(behavior);
        packed.values[0] = IsEmptyLutReference(payload.reference) ? 0.0f : payload.strength;
        return packed;
      });
    default:
      throw std::runtime_error("Primary grade: adjustment behavior is not supported");
  }
}

auto GradePointRecordsHaveNoEffect(AdjustmentBehavior                     behavior,
                                   std::span<const GradeAdjustmentParams> records) -> bool {
  if (records.empty()) {
    return false;
  }
  const auto& values = records.front().values;
  switch (behavior) {
    case AdjustmentBehavior::Cat02WhiteBalance:
    case AdjustmentBehavior::Exposure:
    case AdjustmentBehavior::Contrast:
    case AdjustmentBehavior::White:
    case AdjustmentBehavior::Black:
    case AdjustmentBehavior::Vibrance:
      return values[0] == 0.0f;
    case AdjustmentBehavior::Saturation:
      return values[0] == 1.0f;
    case AdjustmentBehavior::Lmt:
      return !(values[0] > 0.0f);
    case AdjustmentBehavior::Hls:
      return records.front().count == 0;
    case AdjustmentBehavior::Curve:
      return std::all_of(records.begin(), records.end(),
                         [](const GradeAdjustmentParams& record) { return record.count < 2; });
    case AdjustmentBehavior::ColorWheel:
      for (std::size_t ch = 0; ch < 3; ++ch) {
        // Offset, Lift, Gamma, Gain: the neutral values of ApplyToneWheel.
        if (values[ch] != 0.0f || values[3 + ch] != 0.0f || values[6 + ch] != 1.0f ||
            values[9 + ch] != 0.0f) {
          return false;
        }
      }
      return true;
    default:
      return false;
  }
}

auto MakeCurveGradeRuntimeParams(const IOperatorModel& model) -> CurveGradeRuntimeParams {
  return RequireModel<CurveModel>(model).Read([](const CurvePayload& payload) {
    // Layout read by ApplyCurve in the CUDA, OpenCL, and Metal grade kernels: one record for each
    // curve in CurveChannel order, x in values[0..15], y in values[16..31], slope in
    // values[32..47].
    CurveGradeRuntimeParams records;
    for (std::size_t index = 0; index < kCurveChannels.size(); ++index) {
      const auto channel = kCurveChannels[index];
      auto&      packed  = records[index];
      packed.behavior    = static_cast<std::uint32_t>(AdjustmentBehavior::Curve);
      const auto& points = CurveChannelPoints(payload, channel);
      if (IsIdentityCurve(points)) {
        continue;  // count 0: the kernel leaves the value unchanged.
      }
      const auto spline = tone_curve::SolveToneCurveSpline(points);
      packed.count      = spline.count;
      std::copy(spline.x.begin(), spline.x.end(), packed.values);
      std::copy(spline.y.begin(), spline.y.end(), packed.values + kCurvePointCapacity);
      std::copy(spline.slope.begin(), spline.slope.end(), packed.values + 2 * kCurvePointCapacity);
    }
    return records;
  });
}

auto MakeGradeNeighborParams(const IOperatorModel& model, AdjustmentBehavior behavior,
                             const ResolvedRenderGeometry& geometry) -> GradeNeighborParams {
  if (!IsNeighborhoodBehavior(behavior)) {
    throw std::runtime_error("Primary grade: adjustment is not a neighborhood operator");
  }
  const auto resolved = TryResolveAdjustmentBehavior(model.Type());
  if (!resolved.has_value() || *resolved != behavior) {
    ThrowModelMismatch();
  }

  GradeNeighborParams result;
  result.behavior = static_cast<std::uint32_t>(behavior);
  const float render_scale = NeighborhoodRenderScale(geometry);

  if (behavior == AdjustmentBehavior::SkinRetouch) {
    RequireModel<GradeSkinRetouchModel>(model).Read([&](const SkinRetouchPayload& p) {
      result.enabled     = p.Active() ? 1U : 0U;
      result.signal      = static_cast<std::uint32_t>(DetailSignal::SceneAcescc);
      result.sigma_x     = std::max(1.5f, p.radius * render_scale);
      result.radius      = static_cast<std::uint32_t>(std::ceil(2.15f * result.sigma_x)) + 2U;
    });
    return result;
  }

  if (behavior == AdjustmentBehavior::Sharpen) {
    // Two detail bands of the luminance (#1492): the Grade input in stops, or the display output
    // in encoded units. A negative amount removes detail without reversing an edge.
    const auto sharpen  = RequireSharpenPayload(model);
    result.amount       = std::clamp(sharpen.amount / 100.0f, -1.0f, 1.0f);
    result.threshold    = std::clamp(sharpen.threshold, 0.0f, 1.0f);
    result.detail       = std::clamp(sharpen.detail / 100.0f, 0.0f, 1.0f);
    result.edge_masking = std::clamp(sharpen.edge_masking / 100.0f, 0.0f, 1.0f);
    result.signal       = static_cast<std::uint32_t>(model.Type() == type_ids::GradeSharpen()
                                                         ? DetailSignal::SceneAcescc
                                                         : DetailSignal::DisplayEncoded);
    result.enabled      = result.amount != 0.0f ? 1U : 0U;
    // The Gaussian support is 3 sigma of the coarse band, inside the workgroup tile.
    result.sigma_x      = std::clamp(sharpen.radius * render_scale, 1.0e-3f,
                                     static_cast<float>(kSharpenMaxSupport) / 3.0f);
    result.sigma_y      = result.sigma_x;
    result.radius       = std::clamp<std::uint32_t>(
        static_cast<std::uint32_t>(std::ceil(3.0f * result.sigma_x)), 1U, kSharpenMaxSupport);
    result.tap_count = 0;
    return result;
  }

  if (behavior == AdjustmentBehavior::Clarity) {
    // The countershading of the light-and-shadow band of the luminance (#1493, #1530): the Grade
    // input in stops, or the display output in encoded units. A negative amount softens the band.
    // Scale is relative to the long edge of the frame, so a region render, a preview, and an
    // export of the same frame have the same band relative to the image.
    const auto clarity      = RequireClarityPayload(model);
    const auto long_edge =
        static_cast<float>(std::max(geometry.edit_extent.width, geometry.edit_extent.height));
    result.amount           = std::clamp(clarity.amount / 100.0f, -1.0f, 1.0f);
    result.midtone_emphasis = std::clamp(clarity.midtone_emphasis / 100.0f, 0.0f, 1.0f);
    result.edge_protection  = std::clamp(clarity.edge_protection / 100.0f, 0.0f, 1.0f);
    result.signal           = static_cast<std::uint32_t>(model.Type() == type_ids::GradeClarity()
                                                             ? DetailSignal::SceneAcescc
                                                             : DetailSignal::DisplayEncoded);
    result.enabled          = result.amount != 0.0f ? 1U : 0U;
    result.sigma_x          = ClarityBandPeriod(clarity.scale, long_edge * render_scale);
    result.sigma_y          = result.sigma_x;
    result.radius           = MakeClarityPyramidPlan(result).support;
    result.tap_count        = 0;
    return result;
  }

  const float scalar = [&]() {
    switch (behavior) {
      case AdjustmentBehavior::Halation:
        return RequireModel<HalationModel>(model).Read(
            [](const ScalarFloatPayload& payload) { return payload.value; });
      case AdjustmentBehavior::FilmGrain:
        return RequireModel<FilmGrainModel>(model).Read(
            [](const ScalarFloatPayload& payload) { return payload.value; });
      default:
        throw std::runtime_error("Primary grade: neighborhood scalar payload is invalid");
    }
  }();

  if (behavior == AdjustmentBehavior::Halation) {
    result.amount  = std::clamp(scalar, 0.0f, 1.0f) * kHalationStrengthScale;
    result.enabled = result.amount > 0.0f ? 1U : 0U;
    result.sigma_x = kHalationSigma * RenderAxisScale(geometry, true);
    result.sigma_y = kHalationSigma * RenderAxisScale(geometry, false);
    std::copy_n(kHalationRedshift, 3, result.redshift);
    return result;
  }

  // Film Grain carries only the strength here, for the DRT/Post schedule. Its size and its kernel
  // come from the grain plan (drt_post_film_grain.hpp, film_grain_plan.hpp).
  result.amount  = std::clamp(scalar, FilmGrainTraits::kMin, FilmGrainTraits::kMax);
  result.enabled = result.amount > 0.0f ? 1U : 0U;
  return result;
}

auto NeighborhoodVerticalRadius(const GradeNeighborParams& params) -> std::uint32_t {
  const auto behavior = static_cast<AdjustmentBehavior>(params.behavior);
  if (behavior == AdjustmentBehavior::Halation) {
    return std::clamp(static_cast<std::uint32_t>(std::ceil(params.sigma_y * 3.0f)), 1U,
                      kGradeNeighborMaxTapCount - 1U);
  }
  return params.radius;
}

auto NeighborhoodSupportRadius(const GradeNeighborParams& params) -> std::uint32_t {
  const auto behavior = static_cast<AdjustmentBehavior>(params.behavior);
  if (behavior == AdjustmentBehavior::Halation) {
    const auto horizontal = std::clamp(static_cast<std::uint32_t>(std::ceil(params.sigma_x * 3.0f)),
                                       1U, kGradeNeighborMaxTapCount - 1U);
    return std::max(horizontal, NeighborhoodVerticalRadius(params));
  }
  if (behavior == AdjustmentBehavior::Sharpen) {
    return params.radius + kSharpenApron;
  }
  return params.radius;
}

auto NeighborhoodGridAlignment(const GradeNeighborParams& params) -> std::uint32_t {
  if (static_cast<AdjustmentBehavior>(params.behavior) == AdjustmentBehavior::Clarity) {
    return MakeClarityPyramidPlan(params).alignment;
  }
  return 1U;
}

}  // namespace altraw
