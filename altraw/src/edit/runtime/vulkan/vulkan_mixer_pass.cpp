//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#ifdef HAVE_VULKAN

#include "edit/runtime/vulkan/vulkan_mixer_pass.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>

#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/runtime/vulkan/vulkan_kernel_dispatch.hpp"
#include "edit/runtime/vulkan/vulkan_scene_view.hpp"
#include "vulkan/vulkan_compute_pipeline_cache.hpp"

namespace altraw {
namespace {
using Pass = GpuPassKind;
using Kind = CompiledValueKind;

// Scalar layout shared with mixer.slang. A zero scene address selects the image binding.
struct MixerPush {
  VkDeviceAddress reference = 0, original = 0, adjusted = 0, prior = 0, next = 0;
  VkDeviceAddress destination = 0, scene = 0, error = 0;
  std::uint32_t   width, height, operation, mode = 8;
  float           weight   = 0;
  std::uint32_t   has_mask = 0;
};
static_assert(sizeof(MixerPush) == 88);

/// Reuse a workspace buffer across submissions. Never retain a pointer across value insertions.
auto ErrorWord(VulkanRenderWorkspace& workspace) -> VulkanBackend::Buffer& {
  static const GraphValueId id{NodeId{"runtime.mixer"}, PortId{"runtime.error"}};
  if (!workspace.Values().Find(id))
    workspace.Values().Store(id, workspace.Device().CreateBuffer(sizeof(std::uint32_t)));
  auto* word = workspace.Values().Find(id);
  if (!word || word->Bytes() < sizeof(std::uint32_t) || !word->DeviceAddress())
    throw std::runtime_error("Missing Mixer error buffer");
  return *word;
}

/// Resolve the immutable step on the render grid. Work slots use width * 16 bytes per row.
/// A buffer can retain capacity from a larger frame, but never an old row stride.
class Bindings {
 public:
  Bindings(VulkanRenderDevice& device, const BoundScene& bound, const WorkStep& step,
           const GpuPassDesc& pass, Extent2D extent)
      : device_(device), bound_(bound), step_(step), extent_(extent) {
    const auto pixels = std::uint64_t{extent.width} * extent.height;
    if (!pixels || pixels > std::numeric_limits<std::uint32_t>::max() ||
        step.reads.size() != pass.inputs.size() || step.writes.size() != pass.outputs.size() ||
        step.writes.empty() || pass.in_place_input)
      throw std::runtime_error("Invalid Mixer extent or bindings");
    const auto& values = bound.Work().values;
    if (step.writes.size() != (pass.kind == Pass::GradeMix ? 2U : 1U))
      throw std::runtime_error("Invalid Mixer output count");
    for (std::size_t i = 0; i < step.reads.size(); ++i) {
      const auto  read  = step.reads[i];
      const auto& value = values.at(read.value);
      auto        kind  = pass.inputs[i].expected_kind;
      if (kind == Kind::AdjustedGrade && bound.Aliased(pass.owner)) {
        if (read.value != step.reads.front().value) throw std::runtime_error("Invalid Grade alias");
        kind = Kind::SceneImage;
      }
      if (read.input != i || value.kind != kind || value.resource.extent != extent)
        throw std::runtime_error("Invalid Mixer input " + std::string{pass.inputs[i].port.Value()});
    }
    for (std::size_t i = 0; i < step.writes.size(); ++i) {
      const auto& out = values.at(step.writes[i]);
      if (!out.slot || out.leased || out.resource.storage != WorkStorage::Buffer ||
          out.resource.extent != extent || out.kind != pass.outputs[i].kind ||
          out.id != pass.outputs[i].value || (i && out.slot == values.at(step.writes[0]).slot))
        throw std::runtime_error("Invalid Mixer destination");
      for (auto read : step.reads)
        if (out.slot == values.at(read.value).slot)
          throw std::runtime_error("Mixer destination overwrites a live input");
    }
  }

  auto Scene(std::size_t i) const -> VulkanSceneView {
    const auto index = step_.reads.at(i).value;
    if (bound_.Work().values.at(index).kind != Kind::SceneImage)
      throw std::runtime_error("Expected a Mixer scene");
    return View(bound_.Scene(index));
  }

  auto Change(std::size_t i) const -> VkDeviceAddress {
    return Buffer(bound_.Intermediate(step_.reads.at(i).value, Kind::Contribution));
  }

  auto Buffer(SceneWorkMember member) const -> VkDeviceAddress {
    return View(FrameSceneBinding::WorkImage(member)).buffer;
  }

 private:
  auto View(const FrameSceneBinding& binding) const -> VulkanSceneView {
    const auto view = VulkanBindScene(device_, binding);
    if (view.width != extent_.width || view.height != extent_.height)
      throw std::runtime_error("Invalid Mixer scene extent");
    if (binding.IsWorkImage()) {
      const auto& work = device_.Workspace().SceneWork().Member(binding.member);
      if (!view.buffer || view.buffer % 16 ||
          work.Bytes() < std::size_t{view.width} * view.height * 16)
        throw std::runtime_error("Invalid packed Mixer buffer");
    }
    return view;
  }

  VulkanRenderDevice& device_;
  const BoundScene&   bound_;
  const WorkStep&     step_;
  Extent2D            extent_;
};
}  // namespace

void VulkanMixerSubmission::Record(VulkanRenderDevice& device, const ExecutionPlan& plan,
                                   const PipelineDocument& document, const BoundScene& bound,
                                   const WorkStep& step) {
  const auto&    pass   = plan.passes.at(step.pass);
  const auto     extent = plan.geometry.render_extent;
  const Bindings bindings(device, bound, step, pass, extent);
  auto&          workspace = device.Workspace();
  auto&          backend   = workspace.Device();
  auto&          context   = device.CommandContext();
  MixerPush      push{};
  push.width           = extent.width;
  push.height          = extent.height;
  push.operation       = static_cast<std::uint32_t>(step.pass + 1);
  const bool grade     = pass.kind == Pass::GradeMix || pass.kind == Pass::GradeContribution;
  const auto reference = bindings.Scene(grade ? 2 : 0);
  push.reference       = reference.buffer;
  VulkanSceneView original{};
  const auto*     mask         = &backend.DummyStorageImage(TextureFormat::R8);
  const char*     kernel       = nullptr;
  const auto      scene_output = [&] {
    const auto dest = bound.Scene(step.writes.at(0));
    if (!dest.IsWorkImage()) throw std::runtime_error("Expected Mixer scene destination");
    return bindings.Buffer(dest.member);
  };
  if (pass.kind == Pass::MixerScene) {
    push.destination = scene_output();
  } else {
    push.destination = bindings.Buffer(bound.Intermediate(step.writes.back(), Kind::Contribution));
  }
  switch (pass.kind) {
    case Pass::DirectContribution:
    case Pass::EmptyContribution:
      kernel      = "mixer_initial";
      push.weight = pass.kind == Pass::DirectContribution ? 1.0f : 0.0f;
      break;
    case Pass::GradeMix:
    case Pass::GradeContribution: {
      kernel = "mixer_grade";
      const auto* model =
          dynamic_cast<const ColorGradeNodeModel*>(document.Graph().FindNode(pass.owner));
      const auto* compiled = plan.FindGrade(pass.owner);
      if (!model || !compiled || !std::isfinite(model->Mix()) || model->Mix() < 0 ||
          model->Mix() > 1)
        throw std::runtime_error("Invalid Grade Mix on " + std::string{pass.owner.Value()});
      push.weight         = model->Mix();
      original            = bindings.Scene(0);
      push.original       = original.buffer;
      const auto adjusted = bound.AdjustedInput(pass, step);
      if (adjusted.IsWorkImage()) push.adjusted = bindings.Buffer(adjusted.member);
      push.prior = bindings.Change(3);
      if (step.reads.size() != (compiled->mask_stack ? 5U : 4U))
        throw std::runtime_error("Invalid Grade mix input count");
      if (compiled->mask_stack) {
        const auto& value = bound.Work().values.at(step.reads.at(4).value);
        if (value.kind != Kind::Mask || value.id != compiled->mask_output)
          throw std::runtime_error("Invalid Mixer mask");
        mask          = &VulkanRequireSceneMask(device, value.id, push.width, push.height, "Mixer");
        push.has_mask = 1;
      }
      if (pass.kind == Pass::GradeMix) push.scene = scene_output();
      break;
    }
    case Pass::LayerMix:
    case Pass::ParallelMix: {
      kernel = "mixer_combine";
      const auto* model =
          dynamic_cast<const MixerNodeModel*>(document.Graph().FindNode(pass.owner));
      if (!model || model->Mode().has_value() != (pass.kind == Pass::LayerMix))
        throw std::runtime_error("Invalid Mixer model on " + std::string{pass.owner.Value()});
      if (model->Mode()) {
        push.mode = static_cast<std::uint32_t>(*model->Mode());
        if (push.mode > static_cast<std::uint32_t>(LayerMode::Difference))
          throw std::runtime_error("Unsupported Layer mode");
      }
      push.prior = bindings.Change(1);
      push.next  = bindings.Change(2);
      break;
    }
    case Pass::RebaseContribution:
      kernel = "mixer_combine";
      (void)bindings.Scene(1);
      push.prior = bindings.Change(2);
      push.next  = bindings.Change(3);
      break;
    case Pass::MixerScene:
      kernel     = "mixer_scene";
      push.prior = bindings.Change(1);
      break;
    default:
      throw std::runtime_error("Unexpected Mixer pass");
  }
  auto& error = ErrorWord(workspace);
  if (!pending_) backend.FillBufferRange(error, 0, sizeof(std::uint32_t), 0, context);
  pending_   = true;
  push.error = error.DeviceAddress();
  // BeginCommand waits for earlier image and buffer writes. RecordKernelDispatch marks
  // this write for the next reader, including the final transfer of the status word.
  const vulkan::VulkanKernelDescriptor    descriptor{kernel,
                                                     {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
                                                      {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
                                                      {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}},
                                                  sizeof(push),
                                                     {}};
  const std::array<VulkanImageBinding, 3> images{{{0, VulkanSceneImageBinding(backend, reference)},
                                                  {1, VulkanSceneImageBinding(backend, original)},
                                                  {2, mask}}};
  RecordKernelDispatch(backend, context, descriptor, images, PushConstantBytes(push),
                       WorkgroupsCovering(push.width, push.height, 16, 16));
}

auto VulkanMixerSubmission::Complete(VulkanRenderDevice& device, const ExecutionPlan& plan)
    -> bool {
  if (!pending_) return false;
  std::uint32_t error     = 0;
  auto&         workspace = device.Workspace();
  workspace.Device().DownloadBufferRange(ErrorWord(workspace), 0,
                                         std::as_writable_bytes(std::span{&error, 1}),
                                         device.CommandContext());
  pending_ = false;
  if (error) {
    const auto& pass = plan.passes.at(error - 1);
    throw std::runtime_error(std::string{"Nonfinite arithmetic in "} + GpuPassKindName(pass.kind) +
                             " on " + std::string{pass.owner.Value()});
  }
  return true;
}
}  // namespace altraw

#endif
