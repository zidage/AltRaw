//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#ifdef HAVE_VULKAN

#include "edit/runtime/pass_encoder.hpp"
#include "edit/runtime/vulkan/vulkan_develop_pass.hpp"
#include "edit/runtime/vulkan/vulkan_diffusion_filter_pass.hpp"
#include "edit/runtime/vulkan/vulkan_display_to_ap1_pass.hpp"
#include "edit/runtime/vulkan/vulkan_drt_pass.hpp"
#include "edit/runtime/vulkan/vulkan_geometry_camera_pass.hpp"
#include "edit/runtime/vulkan/vulkan_mask_pass.hpp"
#include "edit/runtime/vulkan/vulkan_mixer_pass.hpp"
#include "edit/runtime/vulkan/vulkan_primary_grade_pass.hpp"
#include "edit/runtime/vulkan/vulkan_repair_index.hpp"

namespace altraw {

// The pass encoders of the Vulkan backend (plan #1036). A kind without a specialization here
// fails in the primary template; the later phases add the other kinds.

template <>
struct PassEncoder<VulkanBackend, GpuPassKind::UploadRaw> {
  static void Encode(VulkanRenderDevice& device, const ExecutionPlan& plan,
                     const PreparedRawInput& input, const PipelineDocument& document) {
    ExecuteVulkanDevelop(device, plan, input, document);
  }
};

template <>
struct PassEncoder<VulkanBackend, GpuPassKind::UploadRgb> {
  static void Encode(VulkanRenderDevice& device, const ExecutionPlan& plan,
                     const PreparedRawInput& input, const PipelineDocument& document) {
    ExecuteVulkanDevelop(device, plan, input, document);
  }
};

template <>
struct PassEncoder<VulkanBackend, GpuPassKind::GeometryResample> {
  static void Encode(VulkanRenderDevice& device, const ExecutionPlan& plan,
                     const PreparedRawInput& input, const PipelineDocument& document) {
    auto tiles = BindVulkanRepairs(device, plan, input, document);
    ExecuteVulkanGeometryResample(device, plan, tiles.DeviceAddress());
  }
};

template <>
struct PassEncoder<VulkanBackend, GpuPassKind::CameraToAp1> {
  static void Encode(VulkanRenderDevice& device, const ExecutionPlan& plan, const PreparedRawInput&,
                     const PipelineDocument& document) {
    ExecuteVulkanCameraColor(device, plan, document);
  }

  /// This pass and GeometryResample in one dispatch, without `plan.geometry_output`.
  static void EncodeWithGeometry(VulkanRenderDevice& device, const ExecutionPlan& plan,
                                 const PipelineDocument& document, const PreparedRawInput& input) {
    auto tiles = BindVulkanRepairs(device, plan, input, document);
    ExecuteVulkanGeometryCameraColor(device, plan, document, tiles.DeviceAddress());
  }
};

template <>
struct PassEncoder<VulkanBackend, GpuPassKind::DisplayToAp1> {
  static void Encode(VulkanRenderDevice& device, const ExecutionPlan& plan,
                     const PreparedRawInput& input, const PipelineDocument& document) {
    ExecuteVulkanDisplayToAp1(device, plan, input, document);
  }
};

template <>
struct PassEncoder<VulkanBackend, GpuPassKind::MaskEvaluate> {
  static void Encode(VulkanRenderDevice& device, const ExecutionPlan& plan, const PreparedRawInput&,
                     const PipelineDocument& document, const CompiledGradeNode& compiled_grade,
                     const CompiledMaskSource& source, const FrameSceneBinding& scene) {
    (void)ExecuteVulkanMask(device, plan, document, compiled_grade, source, scene);
  }
};

template <>
struct PassEncoder<VulkanBackend, GpuPassKind::MaskUnion> {
  static auto Encode(VulkanRenderDevice& device, const ExecutionPlan& plan, const PreparedRawInput&,
                     const PipelineDocument& document, const CompiledGradeNode& compiled_grade,
                     MaskCoverageProbeRecord<VulkanBackend>* relation = nullptr,
                     bool                                    cached   = false) {
    return ExecuteVulkanMaskUnion(device, plan, document, compiled_grade, relation, cached);
  }
};

template <>
struct PassEncoder<VulkanBackend, GpuPassKind::PrimaryColorGrade> {
  static auto Encode(VulkanRenderDevice& device, const ExecutionPlan& plan,
                     const PreparedRawInput& prepared, const PipelineDocument& document,
                     const CompiledGradeNode& compiled_grade, const FrameSceneBinding& scene,
                     const FrameSceneBinding& destination, const GradeSchedule& schedule,
                     CurveInputHistogramRecord* histogram    = nullptr,
                     PipelinePointSampleRecord* point_sample = nullptr) -> FrameSceneBinding {
    return ExecuteVulkanPrimaryGrade(device, plan, prepared, document, compiled_grade, scene,
                                     destination, schedule, histogram, point_sample)
        .output_binding;
  }
};

template <>
struct PassEncoder<VulkanBackend, GpuPassKind::GradeAdjust>
    : PassEncoder<VulkanBackend, GpuPassKind::PrimaryColorGrade> {};

template <>
struct PassEncoder<VulkanBackend, GpuPassKind::DiffusionFilter> {
  static auto DecodeInDrt(const PipelineDocument& document) -> bool {
    return VulkanDrtSceneEncoding(document) == SceneEncoding::AcesccAp1;
  }
  static auto Encode(VulkanRenderDevice& device, const ExecutionPlan& plan, const PreparedRawInput&,
                     const PipelineDocument& document, const FrameSceneBinding& scene,
                     SceneWorkMember destination) -> FrameSceneBinding {
    // With strength 0 the pass is only the ACEScc decode, and the first kernel of the DRT pass
    // decodes as it reads (VulkanDrtSceneEncoding): no pass over the whole image here.
    if (VulkanDrtSceneEncoding(document) == SceneEncoding::AcesccAp1) {
      return scene;
    }
    return ExecuteVulkanDiffusionFilter(device, plan, document, scene, destination);
  }
};

template <>
struct PassEncoder<VulkanBackend, GpuPassKind::Drt> {
  static void Encode(VulkanRenderDevice& device, const ExecutionPlan& plan, const PreparedRawInput&,
                     const PipelineDocument& document, const FrameSceneBinding& scene,
                     SceneWorkMember scratch) {
    (void)ExecuteVulkanDrt(device, plan, document, scene, VulkanDrtSceneEncoding(document),
                           scratch);
  }
};

}  // namespace altraw

#endif  // HAVE_VULKAN
