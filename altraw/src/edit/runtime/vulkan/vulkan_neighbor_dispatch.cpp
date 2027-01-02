//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#ifdef HAVE_VULKAN

#include "edit/runtime/vulkan/vulkan_neighbor_dispatch.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>

#include "edit/runtime/clarity_pyramid_plan.hpp"
#include "edit/runtime/local_tone_cache_ids.hpp"
#include "edit/runtime/skin_retouch_cache.hpp"
#include "edit/runtime/texture_format.hpp"
#include "edit/runtime/vulkan/vulkan_kernel_dispatch.hpp"
#include "edit/runtime/vulkan/vulkan_scene_view.hpp"
#include "gpu/transient_allocation_policy.hpp"
#include "vulkan/vulkan_clarity_kernels.hpp"
#include "vulkan/vulkan_local_tone_kernels.hpp"
#include "vulkan/vulkan_primary_grade_neighbor_kernels.hpp"
#include "vulkan/vulkan_sharpen_kernels.hpp"
#include "vulkan/vulkan_skin_retouch_kernels.hpp"

namespace altraw {
namespace {

namespace kernels                  = vulkan::primary_grade_neighbor_kernels;

constexpr const char* kErrorPrefix = "Vulkan neighborhood";

[[noreturn]] void     Fail(const std::string& message) {
  throw std::runtime_error(std::string(kErrorPrefix) + ": " + message);
}

/// The checks of @p params that come before a command: the behavior and the vertical radius that
/// the workgroup tile holds.
void RequireKernelParams(const GradeNeighborParams& params, const char* caller) {
  RequireVulkanNeighborhoodKernelBehavior(params, caller);
  const auto radius = NeighborhoodVerticalRadius(params);
  if (radius > kernels::kMaxRadius) {
    throw std::invalid_argument(std::string(caller) + ": the vertical radius " +
                                std::to_string(radius) + " is above " +
                                std::to_string(kernels::kMaxRadius));
  }
}

/// The scratch image of the horizontal pass, after a check of its format and size.
auto RequireScratch(const VulkanNeighborOps::HorizontalScratch& scratch, std::uint32_t width,
                    std::uint32_t height) -> const VulkanBackend::Texture2D& {
  if (scratch.Empty()) {
    Fail("the horizontal scratch image is empty");
  }
  const auto& texture = scratch.Texture();
  if (texture.Format() != TextureFormat::Rgba32f || texture.Width() < width ||
      texture.Height() < height) {
    Fail("the horizontal scratch image is not an RGBA32F image of the size");
  }
  return texture;
}

void RequireSize(const VulkanSceneView& view, std::uint32_t width, std::uint32_t height,
                 const char* name) {
  if (view.width != width || view.height != height) {
    Fail(std::string("the ") + name + " differs in size from the neighborhood");
  }
}

/// Uploads the parameter record of @p work into its node value; the record does not fit in the
/// push constants. Returns the buffer.
auto UploadParams(VulkanRenderDevice& device, const NeighborWork& work)
    -> const VulkanBackend::Buffer& {
  auto&      workspace = device.Workspace();
  auto&      backend   = workspace.Device();
  const auto id        = VulkanNeighborParamsValueId(work);
  auto*      params    = workspace.Values().Find(id);
  if (params == nullptr || params->Bytes() < sizeof(GradeNeighborParams)) {
    workspace.Values().Store(id, backend.CreateBuffer(sizeof(GradeNeighborParams)));
    params = workspace.Values().Find(id);
    if (params == nullptr) {
      Fail("the parameter buffer store failed");
    }
  }
  backend.UploadBufferRange(*params, 0,
                            std::as_bytes(std::span<const GradeNeighborParams, 1>(&work.params, 1)),
                            device.CommandContext());
  return *params;
}

/// The checks of Sharpen parameters that come before a command.
void RequireSharpenParams(const GradeNeighborParams& params) {
  constexpr const char* kCaller = "VulkanNeighborOps::ExecuteSharpen";
  if (static_cast<AdjustmentBehavior>(params.behavior) != AdjustmentBehavior::Sharpen) {
    throw std::invalid_argument(std::string(kCaller) + ": behavior " +
                                std::to_string(params.behavior) + " is not Sharpen");
  }
  if (params.radius == 0 || params.radius > kSharpenMaxSupport) {
    throw std::invalid_argument(std::string(kCaller) + ": the support " +
                                std::to_string(params.radius) + " is not 1 to " +
                                std::to_string(kSharpenMaxSupport));
  }
  if (!std::isfinite(params.sigma_x) || !(params.sigma_x > 0.0F)) {
    throw std::invalid_argument(std::string(kCaller) + ": the sigma is not positive and finite");
  }
}

/// One level of a Clarity pyramid: an R32F plane, or a float2 plane of two values of each texel,
/// in the transient arena, read by device address.
struct ClarityPlane {
  VkDeviceAddress address = 0;
  std::int32_t    width   = 0;
  std::int32_t    height  = 0;
};

/// The Clarity kernels and the two shared pyramid kernels of the group local_tone (#1493).
class ClarityRecorder {
 public:
  explicit ClarityRecorder(VulkanRenderDevice& device) : device_(device) {}

  auto Allocate(std::uint32_t width, std::uint32_t height, std::size_t channels = 1)
      -> ClarityPlane {
    if (width > static_cast<std::uint32_t>((std::numeric_limits<std::int32_t>::max)()) ||
        height > static_cast<std::uint32_t>((std::numeric_limits<std::int32_t>::max)())) {
      Fail("the Clarity plane is too large");
    }
    const auto bytes = static_cast<std::size_t>(width) * height * channels * sizeof(float);
    void*      plane = device_.Workspace().TransientBuffers().Allocate(bytes);
    if (plane == nullptr) {
      Fail("the Clarity plane allocation failed");
    }
    return {static_cast<VkDeviceAddress>(reinterpret_cast<std::uintptr_t>(plane)),
            static_cast<std::int32_t>(width), static_cast<std::int32_t>(height)};
  }

  template <class PushConstants>
  void Dispatch(const vulkan::VulkanKernelDescriptor& kernel,
                std::span<const VulkanImageBinding> images, const PushConstants& push,
                std::int32_t width, std::int32_t height) {
    RecordKernelDispatch(
        device_.Workspace().Device(), device_.CommandContext(), kernel, images,
        PushConstantBytes(push),
        WorkgroupsCovering(static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height),
                           vulkan::clarity_kernels::kGroupSize,
                           vulkan::clarity_kernels::kGroupSize));
  }

  void Down(const ClarityPlane& source, const ClarityPlane& output) {
    static const auto kKernel = vulkan::local_tone_kernels::PyramidDownDescriptor();
    vulkan::local_tone_kernels::PyramidDownPushConstants push;
    push.source     = source.address;
    push.output     = output.address;
    push.src_width  = source.width;
    push.src_height = source.height;
    push.dst_width  = output.width;
    push.dst_height = output.height;
    Dispatch(kKernel, {}, push, output.width, output.height);
  }

  void Expand(const ClarityPlane& coarse, const ClarityPlane& output) {
    static const auto kKernel = vulkan::clarity_kernels::ExpandDescriptor();
    vulkan::clarity_kernels::ExpandPushConstants push;
    push.coarse        = coarse.address;
    push.output        = output.address;
    push.width         = output.width;
    push.height        = output.height;
    push.coarse_width  = coarse.width;
    push.coarse_height = coarse.height;
    Dispatch(kKernel, {}, push, output.width, output.height);
  }

 private:
  VulkanRenderDevice& device_;
};

}  // namespace

void RequireVulkanNeighborhoodKernelBehavior(const GradeNeighborParams& params,
                                             const char*                caller) {
  const auto behavior = static_cast<AdjustmentBehavior>(params.behavior);
  if (behavior == AdjustmentBehavior::FilmGrain) {
    throw std::invalid_argument(std::string(caller) +
                                ": Film Grain has its own pass, not the neighborhood kernels");
  }
  if (behavior == AdjustmentBehavior::Sharpen) {
    throw std::invalid_argument(std::string(caller) +
                                ": Sharpen has its own kernels (ExecuteSharpen)");
  }
  if (behavior == AdjustmentBehavior::Clarity) {
    throw std::invalid_argument(std::string(caller) +
                                ": Clarity has its own kernels (ExecuteClarity)");
  }
  if (behavior != AdjustmentBehavior::Halation) {
    throw std::invalid_argument(std::string(caller) + ": behavior " +
                                std::to_string(params.behavior) + " is not Halation");
  }
}

auto VulkanNeighborParamsValueId(const NeighborWork& work) -> GraphValueId {
  return GraphValueId{work.owner, PortId{"runtime.neighbor." + std::to_string(work.command_index)}};
}

auto VulkanNeighborOps::AcquireHorizontalScratch(VulkanRenderDevice& device, std::uint32_t width,
                                                 std::uint32_t height) -> HorizontalScratch {
  return device.Workspace().Textures().Acquire({width, height, TextureFormat::Rgba32f});
}

void VulkanNeighborOps::DispatchHorizontal(VulkanRenderDevice& device, const FrameSceneBinding& src,
                                           HorizontalScratch& scratch, const NeighborWork& work,
                                           std::uint32_t width, std::uint32_t height) {
  RequireKernelParams(work.params, "VulkanNeighborOps::DispatchHorizontal");
  auto&       workspace = device.Workspace();
  auto&       backend   = workspace.Device();
  const auto& blur      = RequireScratch(scratch, width, height);
  const auto  source    = VulkanBindScene(device, src);
  RequireSize(source, width, height, "source");

  // The vertical pass reads the same parameter buffer.
  const auto&                params = UploadParams(device, work);

  kernels::BlurPushConstants push;
  push.params                                    = params.DeviceAddress();
  push.source                                    = source.buffer;
  push.width                                     = width;
  push.height                                    = height;
  const std::array<VulkanImageBinding, 2> images = {
      VulkanImageBinding{kernels::kSourceBinding, VulkanSceneImageBinding(backend, source)},
      VulkanImageBinding{kernels::kBlurBinding, &blur}};
  RecordKernelDispatch(
      backend, device.CommandContext(), kernels::BlurDescriptor(), images, PushConstantBytes(push),
      WorkgroupsCovering(width, height, kernels::kGroupAlong, kernels::kGroupAcross));
}

void VulkanNeighborOps::DispatchVerticalApply(
    VulkanRenderDevice& device, const FrameSceneBinding& src, HorizontalScratch& scratch,
    const FrameSceneBinding& dst, const FrameSceneBinding& original, const LutBinding&,
    const NeighborWork& work, float mix, const GraphValueId* mask_id, std::uint32_t width,
    std::uint32_t height) {
  RequireKernelParams(work.params, "VulkanNeighborOps::DispatchVerticalApply");
  auto&       workspace   = device.Workspace();
  auto&       backend     = workspace.Device();
  const auto& blur        = RequireScratch(scratch, width, height);
  const auto  source      = VulkanBindScene(device, src);
  const auto  destination = VulkanBindScene(device, dst);
  RequireSize(source, width, height, "source");
  RequireSize(destination, width, height, "destination");
  const auto* params = workspace.Values().Find(VulkanNeighborParamsValueId(work));
  if (params == nullptr) {
    Fail("the vertical pass runs without the horizontal pass of its work");
  }

  kernels::ApplyPushConstants push;
  push.params                                = params->DeviceAddress();
  push.source                                = source.buffer;
  push.destination                           = destination.buffer;
  push.width                                 = width;
  push.height                                = height;
  push.grade_mix                             = mix;

  const VulkanBackend::Texture2D* mix_image  = &backend.DummyStorageImage(TextureFormat::Rgba32f);
  const VulkanBackend::Texture2D* mask_image = &backend.DummyStorageImage(TextureFormat::R8);
  // The OpenCL rule (EnqueueOpenClNeighborVerticalScene): a full mix without a mask is no mix.
  if (mix != 1.0F || mask_id != nullptr) {
    const auto mix_source = VulkanBindScene(device, original);
    RequireSize(mix_source, width, height, "mix source");
    push.apply_mix  = 1;
    push.mix_source = mix_source.buffer;
    mix_image       = VulkanSceneImageBinding(backend, mix_source);
    if (mask_id != nullptr) {
      mask_image    = &VulkanRequireSceneMask(device, *mask_id, width, height, kErrorPrefix);
      push.has_mask = 1;
    }
  }

  const std::array<VulkanImageBinding, 5> images = {
      VulkanImageBinding{kernels::kSourceBinding, VulkanSceneImageBinding(backend, source)},
      VulkanImageBinding{kernels::kBlurBinding, &blur},
      VulkanImageBinding{kernels::kDestinationBinding,
                         VulkanSceneImageBinding(backend, destination)},
      VulkanImageBinding{kernels::kMixSourceBinding, mix_image},
      VulkanImageBinding{kernels::kMaskBinding, mask_image}};
  RecordKernelDispatch(
      backend, device.CommandContext(), kernels::ApplyDescriptor(), images, PushConstantBytes(push),
      WorkgroupsCovering(width, height, kernels::kGroupAcross, kernels::kGroupAlong));
}

void VulkanNeighborOps::ExecuteSkinRetouch(VulkanRenderDevice& device, const FrameSceneBinding& src,
                                           const FrameSceneBinding& dst, const NeighborWork& work,
                                           std::uint32_t width, std::uint32_t height) {
  namespace skin = vulkan::skin_retouch;
  if (static_cast<AdjustmentBehavior>(work.params.behavior) != AdjustmentBehavior::SkinRetouch ||
      !std::isfinite(work.params.sigma_x) || work.params.sigma_x < 1.5F ||
      work.params.sigma_x > 64.0F || !dst.IsWorkImage()) {
    throw std::invalid_argument("Skin Retouch requires a scaled radius and a Grade work buffer");
  }
  auto&      workspace   = device.Workspace();
  auto&      backend     = workspace.Device();
  const auto source      = VulkanBindScene(device, src);
  const auto destination = VulkanBindScene(device, dst);
  RequireSize(source, width, height, "source");
  RequireSize(destination, width, height, "destination");
  const auto& parameters = workspace.Parameters().DeviceBuffer();
  if (static_cast<std::size_t>(work.fused_offset) + sizeof(GradeAdjustmentParams) >
      parameters.Bytes()) {
    Fail("Skin Retouch parameter slot is outside the buffer");
  }
  const auto values =
      parameters.DeviceAddress() + work.fused_offset + offsetof(GradeAdjustmentParams, values);
  const auto cache    = workspace.References().Skin(work.owner);
  const bool keep     = cache.action != SkinReuse::None;
  const bool reuse    = cache.action == SkinReuse::Apply;
  auto&      validity = workspace.ResultInvalidation();
  const auto image    = [&](unsigned i) -> const VulkanBackend::Texture2D* {
    if (!keep) return &backend.DummyStorageImage(TextureFormat::Rgba32f);
    const auto id = cache.Id(work.owner, i);
    const auto needed =
        validity.MakeImageRepresentation(id, {width, height}, TextureFormat::Rgba32f);
    const auto revision = validity.RequiredRevision(id);
    if ((reuse && i < 2) || cache.action == SkinReuse::Read) {
      const auto* found =
          workspace.Images().BindValidResult(id, revision, needed, backend.CompletedSubmission());
      if (!found || workspace.Images().PublishedAuxiliary(id) != cache.filter_key)
        Fail("Skin Retouch image changed after placement");
      return &found->Texture();
    }
    auto& lease = workspace.AcquireImageForWrite(id, {width, height, TextureFormat::Rgba32f});
    workspace.Images().RecordUnpublished(id, revision, needed,
                                            device.CommandContext().SubmissionId(), cache.filter_key);
    return &lease.Texture();
  };
  if (cache.action == SkinReuse::Read) {
    backend.CopyImageToBuffer(*image(2), workspace.SceneWork().Member(dst.member).Storage(), 0,
                              device.CommandContext());
    return;
  }
  const std::array images{VulkanImageBinding{0, VulkanSceneImageBinding(backend, source)},
                          VulkanImageBinding{1, image(0)}, VulkanImageBinding{2, image(1)},
                          VulkanImageBinding{3, image(2)}};

  auto&            arena    = workspace.TransientBuffers();
  const auto       bytes    = static_cast<std::size_t>(width) * height * skin::kPixelBytes;
  const auto       allocate = [&](const char* name) -> VkDeviceAddress {
    auto* plane = arena.Allocate(bytes);
    if (!plane) Fail(std::string(name) + " allocation failed");
    return reinterpret_cast<std::uintptr_t>(plane);
  };
  const auto dispatch = [&](skin::Pass pass, skin::Scales rows, skin::Scales filtered) {
    const skin::Push push{source.buffer, destination.buffer,  values,        rows, filtered, width,
                          height,        work.params.sigma_x, keep ? 1U : 0U};
    const auto  groups = pass == skin::Pass::Horizontal ? WorkgroupsCovering(width, height, 128, 1)
                         : pass == skin::Pass::Vertical
                             ? WorkgroupsCovering(width, height, 4, 32)
                             : WorkgroupsCovering(width, height, skin::kTile, skin::kTile);
    const auto& kernel = skin::Descriptor(pass);
    RecordKernelDispatch(backend, device.CommandContext(), kernel,
                         std::span(images).first(kernel.bindings.size()), PushConstantBytes(push),
                         groups);
  };
  skin::Run(
      arena, allocate, dispatch,
      [&](const auto& mark) { ReleaseTransientsAfterMark(device, mark); }, keep, reuse);
}

void VulkanNeighborOps::ExecuteSharpen(VulkanRenderDevice& device, const FrameSceneBinding& src,
                                       const FrameSceneBinding& dst,
                                       const FrameSceneBinding& original, const NeighborWork& work,
                                       float mix, const GraphValueId* mask_id, std::uint32_t width,
                                       std::uint32_t height) {
  namespace sharpen = vulkan::sharpen_kernels;
  RequireSharpenParams(work.params);
  auto&      workspace   = device.Workspace();
  auto&      backend     = workspace.Device();
  const auto source      = VulkanBindScene(device, src);
  const auto destination = VulkanBindScene(device, dst);
  RequireSize(source, width, height, "source");
  RequireSize(destination, width, height, "destination");
  const auto& params = UploadParams(device, work);

  // The horizontal result lives until the apply kernel below.
  auto&       arena  = workspace.TransientBuffers();
  const auto  mark   = arena.CaptureMark();
  const auto  bytes  = static_cast<std::size_t>(width) * height * sharpen::kRowBytes;
  void*       rows   = arena.Allocate(bytes);
  if (rows == nullptr) {
    Fail("the Sharpen row allocation failed");
  }
  const auto rows_address = static_cast<VkDeviceAddress>(reinterpret_cast<std::uintptr_t>(rows));

  sharpen::BlurPushConstants blur;
  blur.params                                         = params.DeviceAddress();
  blur.source                                         = source.buffer;
  blur.horizontal                                     = rows_address;
  blur.width                                          = width;
  blur.height                                         = height;
  const std::array<VulkanImageBinding, 1> blur_images = {
      VulkanImageBinding{sharpen::kSourceBinding, VulkanSceneImageBinding(backend, source)}};
  RecordKernelDispatch(
      backend, device.CommandContext(), sharpen::BlurDescriptor(), blur_images,
      PushConstantBytes(blur),
      VulkanWorkgroupCount{(width + sharpen::kRowGroup - 1) / sharpen::kRowGroup, height, 1});

  sharpen::ApplyPushConstants apply;
  apply.params                               = params.DeviceAddress();
  apply.source                               = source.buffer;
  apply.horizontal                           = rows_address;
  apply.destination                          = destination.buffer;
  apply.width                                = width;
  apply.height                               = height;
  apply.grade_mix                            = mix;
  const VulkanBackend::Texture2D* mix_image  = &backend.DummyStorageImage(TextureFormat::Rgba32f);
  const VulkanBackend::Texture2D* mask_image = &backend.DummyStorageImage(TextureFormat::R8);
  // A full mix without a mask is no mix, as for the other neighborhood kernels.
  if (mix != 1.0F || mask_id != nullptr) {
    const auto mix_source = VulkanBindScene(device, original);
    RequireSize(mix_source, width, height, "mix source");
    apply.apply_mix  = 1;
    apply.mix_source = mix_source.buffer;
    mix_image        = VulkanSceneImageBinding(backend, mix_source);
    if (mask_id != nullptr) {
      mask_image     = &VulkanRequireSceneMask(device, *mask_id, width, height, kErrorPrefix);
      apply.has_mask = 1;
    }
  }
  const std::array<VulkanImageBinding, 4> apply_images = {
      VulkanImageBinding{sharpen::kSourceBinding, VulkanSceneImageBinding(backend, source)},
      VulkanImageBinding{sharpen::kDestinationBinding,
                         VulkanSceneImageBinding(backend, destination)},
      VulkanImageBinding{sharpen::kMixSourceBinding, mix_image},
      VulkanImageBinding{sharpen::kMaskBinding, mask_image}};
  RecordKernelDispatch(backend, device.CommandContext(), sharpen::ApplyDescriptor(), apply_images,
                       PushConstantBytes(apply),
                       WorkgroupsCovering(width, height, sharpen::kTileEdge, sharpen::kTileEdge));
  ReleaseTransientsAfterMark(device, mark);
}

void VulkanNeighborOps::ExecuteClarity(VulkanRenderDevice& device, const FrameSceneBinding& src,
                                       const FrameSceneBinding& dst,
                                       const FrameSceneBinding& original, const NeighborWork& work,
                                       float mix, const GraphValueId* mask_id, std::uint32_t width,
                                       std::uint32_t height) {
  namespace clarity = vulkan::clarity_kernels;
  // Throws std::invalid_argument for another behavior or an invalid scale, before a command.
  const auto plan   = MakeClarityPyramidPlan(work.params);
  if (width == 0 || height == 0) {
    Fail("the Clarity image is empty");
  }
  auto&      workspace   = device.Workspace();
  auto&      backend     = workspace.Device();
  auto&      arena       = workspace.TransientBuffers();
  const auto mark        = arena.CaptureMark();
  const auto source      = VulkanBindScene(device, src);
  const auto destination = VulkanBindScene(device, dst);
  RequireSize(source, width, height, "source");
  RequireSize(destination, width, height, "destination");
  ClarityRecorder recorder(device);

  const auto      level_plane = [&](int level, std::size_t channels = 1) {
    return recorder.Allocate(ClarityLevelExtent(width, level), ClarityLevelExtent(height, level),
                                  channels);
  };

  const auto* ref      = workspace.References().FindClarity(work.owner);
  const bool  sample   = ref && !ref->build;
  const auto  transfer = [&](const ClarityPlane& plane) {
    const auto id           = ClarityReferenceId(work.owner);
    auto&      invalidation = workspace.ResultInvalidation();
    const auto extent       = ref->Storage();
    const auto detail       = ref->source_detail;
    const auto needed =
        invalidation.MakeImageRepresentation(id, extent, TextureFormat::R32f, detail);
    const auto revision = invalidation.RequiredRevision(id);
    if (ref->build && (plane.width != static_cast<int>(ref->extent.width) ||
                       plane.height != static_cast<int>(ref->extent.height)))
      Fail("Clarity reference size differs from the full edit grid");
    auto* image = sample ? workspace.Images().BindValidResult(id, revision, needed,
                                                               backend.CompletedSubmission())
                          : &workspace.AcquireImageForWrite(
                               id, {extent.width, extent.height, TextureFormat::R32f});
    if (!image) Fail("Clarity reference disappeared");
    const clarity::ReferencePushConstants push{plane.address,
                                               plane.width,
                                               plane.height,
                                               static_cast<int>(ref->extent.width),
                                               static_cast<int>(ref->extent.height),
                                               ref->scale_x,
                                               ref->scale_y,
                                               ref->offset_x,
                                               ref->offset_y,
                                               sample ? 0U : 1U};
    static const auto                     kernel = clarity::ReferenceDescriptor();
    const std::array images{VulkanImageBinding{clarity::kReferenceBinding, &image->Texture()}};
    recorder.Dispatch(kernel, images, push, plane.width, plane.height);
    if (sample) {
      ++device.PassStats().clarity_samples;
    } else {
      workspace.Images().RecordUnpublished(id, revision, needed,
                                            device.CommandContext().SubmissionId());
      ++device.PassStats().clarity_builds;
    }
  };

  // Only the remaining local Laplacian levels need a guide on a hit.
  const int last_guide = sample ? ref->guide_levels : plan.deepest_level;
  std::array<ClarityPlane, kClarityMaxLevel + 2> guide{};
  if (last_guide) {
    guide[0] = level_plane(0);
    clarity::SignalPushConstants push;
    push.source                                    = source.buffer;
    push.output                                    = guide[0].address;
    push.width                                     = width;
    push.height                                    = height;
    push.signal                                    = work.params.signal;
    const std::array<VulkanImageBinding, 1> images = {
        VulkanImageBinding{clarity::kSourceBinding, VulkanSceneImageBinding(backend, source)}};
    static const auto kKernel = clarity::SignalDescriptor();
    recorder.Dispatch(kKernel, images, push, guide[0].width, guide[0].height);
  }
  for (int level = 1; level <= last_guide; ++level) {
    guide[level] = level_plane(level);
    recorder.Down(guide[level - 1], guide[level]);
  }

  ClarityPlane coarse;
  if (sample) {
    coarse = level_plane(ref->local_level, 2);
    transfer(coarse);
  } else {
    // The band sum and the activity, from the deepest level down to the gain level. The deepest
    // level has no band weight, only the pooled magnitude of the level below.
    static const auto kBand = clarity::BandDescriptor();
    ClarityPlane      upper{};
    for (int level = plan.deepest_level; level >= plan.gain_level; --level) {
      const ClarityPlane         output = level_plane(level, 2);
      clarity::BandPushConstants push;
      push.fine        = guide[level - 1].address;
      push.guide       = guide[level].address;
      push.upper       = upper.address;
      push.output      = output.address;
      push.fine_width  = guide[level - 1].width;
      push.fine_height = guide[level - 1].height;
      push.width       = output.width;
      push.height      = output.height;
      push.band_weight = plan.band_weights[level];
      push.pool_weight = plan.band_weights[level - 1];
      if (push.band_weight != 0.0F || upper.address != 0) {
        const auto coarse_width  = static_cast<std::int32_t>(ClarityLevelExtent(width, level + 1));
        const auto coarse_height = static_cast<std::int32_t>(ClarityLevelExtent(height, level + 1));
        push.coarse_width        = coarse_width;
        push.coarse_height       = coarse_height;
        push.coarse_guide        = push.band_weight != 0.0F ? guide[level + 1].address : 0;
      }
      recorder.Dispatch(kBand, {}, push, output.width, output.height);
      upper = output;
    }

    // The gain map, beside the band sum.
    coarse = level_plane(plan.gain_level, 2);
    {
      clarity::GainPushConstants push;
      push.band                 = upper.address;
      push.guide                = guide[plan.gain_level].address;
      push.output               = coarse.address;
      push.width                = coarse.width;
      push.height               = coarse.height;
      push.gain_scale           = plan.gain_scale;
      push.gain_rate            = plan.gain_rate;
      push.midtone_emphasis     = plan.midtone_emphasis;
      push.midtone_center       = plan.midtone_center;
      push.inv_two_width_sq     = 0.5F / (plan.midtone_width * plan.midtone_width);
      push.black_fade_low       = plan.black_fade_low;
      push.black_fade_high      = plan.black_fade_high;
      push.flags                = plan.black_fade ? clarity::kBlackFade : 0U;
      static const auto kKernel = clarity::GainDescriptor();
      recorder.Dispatch(kKernel, {}, push, push.width, push.height);
    }

    if (ref && ref->from_band) transfer(coarse);
  }

  // The pooled sqrt|B| of a snap level at the level above it: three levels down and two expands
  // back; the correction expands the last.
  const auto pooled_texture = [&](int level) -> VkDeviceAddress {
    if (plan.snap_weights[level] == 0.0F) {
      return 0;
    }
    std::array<ClarityPlane, 4> pooled{};
    pooled[0] = level_plane(level);
    {
      clarity::TexturePushConstants push;
      push.guide                = guide[level].address;
      push.coarse_guide         = guide[level + 1].address;
      push.output               = pooled[0].address;
      push.width                = pooled[0].width;
      push.height               = pooled[0].height;
      push.coarse_width         = guide[level + 1].width;
      push.coarse_height        = guide[level + 1].height;
      static const auto kKernel = clarity::TextureDescriptor();
      recorder.Dispatch(kKernel, {}, push, push.width, push.height);
    }
    for (int step = 1; step <= 3; ++step) {
      pooled[step] = level_plane(level + step);
      recorder.Down(pooled[step - 1], pooled[step]);
    }
    ClarityPlane back = pooled[3];
    for (int step = 2; step >= 1; --step) {
      const ClarityPlane finer = level_plane(level + step);
      recorder.Expand(back, finer);
      back = finer;
    }
    return back.address;
  };

  // The correction from the band level down to level 1.
  static const auto kCorrect  = clarity::CorrectDescriptor();
  bool              from_band = !sample || ref->from_band;
  for (int level = sample ? ref->local_level - 1 : plan.band_low; level >= 1; --level) {
    const ClarityPlane            output = level_plane(level, 2);
    clarity::CorrectPushConstants push;
    push.guide         = guide[level].address;
    push.coarse_guide  = guide[level + 1].address;
    push.coarse        = coarse.address;
    push.pooled        = pooled_texture(level);
    push.output        = output.address;
    push.width         = output.width;
    push.height        = output.height;
    push.coarse_width  = coarse.width;
    push.coarse_height = coarse.height;
    push.band_weight   = from_band ? plan.band_weights[level] : 0.f;
    push.snap_weight   = plan.snap_weights[level];
    push.snap_ratio    = plan.snap_ratio;
    push.flags         = from_band ? clarity::kFromBand : 0U;
    recorder.Dispatch(kCorrect, {}, push, push.width, push.height);
    if (ref && ref->build && level == ref->level) transfer(output);
    coarse    = output;
    from_band = false;
  }

  // Level 0 joins in the apply kernel.
  clarity::ApplyPushConstants apply;
  apply.coarse        = coarse.address;
  apply.coarse_width  = coarse.width;
  apply.coarse_height = coarse.height;
  apply.band_weight   = from_band ? plan.band_weights[0] : 0.f;
  apply.snap_weight   = plan.snap_weights[0];
  apply.snap_ratio    = plan.snap_ratio;
  apply.flags         = from_band ? clarity::kFromBand : 0U;
  if (apply.band_weight != 0.0F || apply.snap_weight != 0.0F) {
    apply.coarse_guide = guide[1].address;
    apply.pooled       = pooled_texture(0);
  }
  apply.source                               = source.buffer;
  apply.destination                          = destination.buffer;
  apply.width                                = width;
  apply.height                               = height;
  apply.signal                               = work.params.signal;
  apply.grade_mix                            = mix;
  const VulkanBackend::Texture2D* mix_image  = &backend.DummyStorageImage(TextureFormat::Rgba32f);
  const VulkanBackend::Texture2D* mask_image = &backend.DummyStorageImage(TextureFormat::R8);
  // A full mix without a mask is no mix, as for the other neighborhood kernels.
  if (mix != 1.0F || mask_id != nullptr) {
    const auto mix_source = VulkanBindScene(device, original);
    RequireSize(mix_source, width, height, "mix source");
    apply.apply_mix  = 1;
    apply.mix_source = mix_source.buffer;
    mix_image        = VulkanSceneImageBinding(backend, mix_source);
    if (mask_id != nullptr) {
      mask_image     = &VulkanRequireSceneMask(device, *mask_id, width, height, kErrorPrefix);
      apply.has_mask = 1;
    }
  }
  const std::array<VulkanImageBinding, 4> apply_images = {
      VulkanImageBinding{clarity::kSourceBinding, VulkanSceneImageBinding(backend, source)},
      VulkanImageBinding{clarity::kDestinationBinding,
                         VulkanSceneImageBinding(backend, destination)},
      VulkanImageBinding{clarity::kMixSourceBinding, mix_image},
      VulkanImageBinding{clarity::kMaskBinding, mask_image}};
  static const auto kApply = clarity::ApplyDescriptor();
  recorder.Dispatch(kApply, apply_images, apply, static_cast<std::int32_t>(width),
                    static_cast<std::int32_t>(height));

  // The planes are free after the apply kernel, so Grade Sharpen reuses their memory.
  ReleaseTransientsAfterMark(device, mark);
}

}  // namespace altraw

#endif  // HAVE_VULKAN
