//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/vulkan/vulkan_repair_pass.hpp"

#ifdef HAVE_VULKAN

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "edit/geometry/types.hpp"
#include "edit/runtime/texture_format.hpp"
#include "edit/runtime/vulkan/vulkan_kernel_dispatch.hpp"
#include "vulkan/vulkan_repair_kernels.hpp"

namespace altraw {
namespace {

namespace kernels = vulkan::repair_kernels;

[[noreturn]] void Fail(const VulkanRepairInput& input, const std::string& reason) {
  throw std::runtime_error("Repair " + std::string(input.operation.Id()) + ": " + reason);
}

/// Check all storage sizes and fractional taps before the first dispatch.
void Validate(const ResolvedRenderGeometry& geometry, const VulkanRepairInput& input) {
  const auto size    = geometry.decoded_extent;
  const auto matches = [&](const auto& lease, RectI r) {
    if (lease.Empty() || r.x < 0 || r.y < 0 || r.width <= 0 || r.height <= 0 ||
        std::int64_t{r.x} + r.width > size.width || std::int64_t{r.y} + r.height > size.height)
      return false;
    const auto& image = lease.Texture();
    return image.Format() == TextureFormat::Rgba32f && image.Width() == std::uint32_t(r.width) &&
           image.Height() == std::uint32_t(r.height);
  };
  const auto& read = input.read;
  const auto  f    = read.source_fraction;
  const auto  r    = read.target;
  if (!input.operation.Enabled() || !matches(input.patches.target, r) ||
      !matches(input.patches.source, read.source) ||
      !(f.x >= 0 && f.x <= 1 && f.y >= 0 && f.y <= 1) ||
      read.source.width < std::int64_t{r.width} + (f.x > 0) ||
      read.source.height < std::int64_t{r.height} + (f.y > 0) ||
      std::int64_t{r.width} * r.height > std::numeric_limits<std::uint32_t>::max())
    Fail(input, "invalid patch or missing source tap");
  for (const float scale : {geometry.decoded_to_reference.m[0], geometry.decoded_to_reference.m[4]})
    if (!(scale > 0 && std::isfinite(scale))) Fail(input, "invalid decoded grid");
}

/// Each active grid owns its GPU storage until the last composite finishes.
struct Work {
  VulkanBackend::Buffer points, coverage, correction;
  kernels::Patch        patch;
};

/// Allocate a separate correction field only for Heal. Limit over-relaxation on wide grids
/// to keep the rounding error of red-black Gauss-Seidel below the residual threshold.
auto Prepare(VulkanRenderDevice& device, const ResolvedRenderGeometry& geometry,
             const VulkanRepairInput& input, VkDeviceAddress status) -> Work {
  static_assert(sizeof(Vector2) == 2 * sizeof(float));
  auto&       backend = device.Workspace().Device();
  const auto  path    = std::as_bytes(input.operation.Target());
  const auto& image   = input.patches.target.Texture();
  const auto  w = image.Width(), h = image.Height();
  const auto  pixels = std::size_t{w} * h;
  const auto  heal   = input.operation.Mode() == RepairMode::Heal;
  Work        work;
  work.points   = backend.CreateBuffer(path.size());
  work.coverage = backend.CreateBuffer(pixels * sizeof(float));
  if (heal) work.correction = backend.CreateBuffer(pixels * 4 * sizeof(float));
  backend.UploadBufferRange(work.points, 0, path, device.CommandContext());
  const auto& read = input.read;
  const auto& m    = geometry.decoded_to_reference.m;
  const auto  omega =
      std::clamp(2.0f / (1.0f + std::numbers::pi_v<float> / std::min(w, h)), 1.0f, 1.95f);
  work.patch = {
      {work.coverage.DeviceAddress(), work.correction.DeviceAddress(), status, w, h, omega},
      work.points.DeviceAddress(),
      static_cast<std::uint32_t>(input.operation.Target().size()),
      input.operation.Radius(),
      std::uint32_t(read.target.x),
      std::uint32_t(read.target.y),
      geometry.decoded_extent.width,
      geometry.decoded_extent.height,
      m[0],
      m[4],
      read.source_fraction.x,
      read.source_fraction.y,
      input.tiles,
      input.output,
      std::uint32_t(read.source.x),
      std::uint32_t(read.source.y),
      static_cast<std::uint32_t>(read.batch_begin)};
  return work;
}

/// Read only the per-patch reductions. No output lease escapes on any error.
void ReadStatus(VulkanRenderDevice& device, const VulkanBackend::Buffer& buffer,
                std::span<const VulkanRepairInput> inputs, std::span<kernels::Status> status) {
  device.Workspace().Device().DownloadBufferRange(buffer, 0, std::as_writable_bytes(status),
                                                  device.CommandContext());
  for (std::size_t i = 0; i < inputs.size(); ++i) {
    if (status[i].error & 2) Fail(inputs[i], "missing target boundary");
    if (status[i].error) Fail(inputs[i], "nonfinite repair value");
  }
}

/// Solve the remaining grids together. Every dispatch records a write, so BeginCommand
/// inserts a Vulkan memory dependency before the other color and before reduction.
void Solve(VulkanRenderDevice& device, std::span<const VulkanRepairInput> inputs,
           std::span<const Work> work, VulkanBackend::Buffer& buffer,
           std::span<kernels::Status> status, std::span<VulkanRepairResult> results,
           std::uint32_t limit) {
  auto&                      backend     = device.Workspace().Device();
  auto&                      context     = device.CommandContext();
  const auto                 descriptors = kernels::AllDescriptors();
  std::vector<kernels::Grid> active;
  for (std::size_t i = 0; i < inputs.size(); ++i)
    if (work[i].patch.grid.correction) active.push_back(work[i].patch.grid);
  if (active.empty()) return;
  ReadStatus(device, buffer, inputs, status);
  for (std::size_t i = 0; i < inputs.size(); ++i) {
    if (!work[i].patch.grid.correction) continue;
    // Any proper component on the connected rectangular grid has an exterior edge.
    if (!status[i].boundary) Fail(inputs[i], "missing exterior boundary");
    results[i].tolerance = 1e-5f * std::max(1.0f, status[i].magnitude);
  }

  auto          grids = backend.CreateBuffer(active.size() * sizeof(kernels::Grid));
  std::uint32_t done  = 0;
  while (!active.empty()) {
    const auto count  = std::min(limit - done, done == 0 ? 16U : 64U);
    const auto width  = std::ranges::max_element(active, {}, &kernels::Grid::width)->width;
    const auto height = std::ranges::max_element(active, {}, &kernels::Grid::height)->height;
    auto       groups = WorkgroupsCovering((width + 1) / 2, height, 16, 16);
    groups.z          = static_cast<std::uint32_t>(active.size());
    backend.FillBufferRange(buffer, 0, buffer.Bytes(), 0, context);
    backend.UploadBufferRange(grids, 0, std::as_bytes(std::span{active}), context);
    kernels::Solve push{grids.DeviceAddress(), 0};
    for (std::uint32_t step = 0; step < count; ++step) {
      for (push.color = 0; push.color < 2; ++push.color)
        RecordKernelDispatch(backend, context, descriptors[kernels::Sweep], {},
                             PushConstantBytes(push), groups);
    }
    groups.x = (width + 15) / 16;
    RecordKernelDispatch(backend, context, descriptors[kernels::Residual], {},
                         PushConstantBytes(push), groups);
    ReadStatus(device, buffer, inputs, status);
    done += count;
    active.clear();
    for (std::size_t i = 0; i < inputs.size(); ++i) {
      auto& result = results[i];
      if (!work[i].patch.grid.correction || result.sweeps) continue;
      result.residual = status[i].residual;
      if (std::ranges::max(result.residual) <= result.tolerance) {
        result.sweeps = done;
      } else if (done == limit) {
        Fail(inputs[i],
             "did not converge after " + std::to_string(done) + (done == 1 ? " sweep" : " sweeps"));
      } else {
        active.push_back(work[i].patch.grid);
      }
    }
  }
}
}  // namespace

auto SolveVulkanRepairs(VulkanRenderDevice& device, const ResolvedRenderGeometry& geometry,
                        std::span<const VulkanRepairInput> inputs, std::uint32_t sweep_limit)
    -> std::vector<VulkanRepairResult> {
  if (inputs.empty()) return {};
  auto& workspace = device.Workspace();
  if (!workspace.IsRendering() || !sweep_limit || sweep_limit > kRepairSweepLimit ||
      inputs.size() > 65535)
    throw std::invalid_argument("Invalid repair batch or sweep limit");
  for (const auto& input : inputs) Validate(geometry, input);
  auto&                        backend = workspace.Device();
  auto&                        context = device.CommandContext();
  std::vector<kernels::Status> status(inputs.size());
  auto buffer = backend.CreateBuffer(status.size() * sizeof(kernels::Status));
  backend.FillBufferRange(buffer, 0, buffer.Bytes(), 0, context);
  std::vector<Work> work;
  work.reserve(inputs.size());
  const auto descriptors = kernels::AllDescriptors();
  for (const auto& input : inputs) {
    const auto  address = buffer.DeviceAddress() + work.size() * sizeof(kernels::Status);
    const auto& patch   = work.emplace_back(Prepare(device, geometry, input, address)).patch;
    const auto  groups  = WorkgroupsCovering(patch.grid.width, patch.grid.height, 16, 16);
    RecordKernelDispatch(backend, context, descriptors[kernels::Coverage], {},
                         PushConstantBytes(patch), groups);
    if (patch.grid.correction) {
      const std::array<VulkanImageBinding, 2> images{
          {{0, &input.patches.target.Texture()}, {1, &input.patches.source.Texture()}}};
      RecordKernelDispatch(backend, context, descriptors[kernels::Difference], images,
                           PushConstantBytes(patch), groups);
    }
  }
  std::vector<VulkanRepairResult> results(inputs.size());
  Solve(device, inputs, work, buffer, status, results, sweep_limit);
  for (std::size_t i = 0; i < inputs.size(); ++i) {
    const auto& patch = work[i].patch;
    const auto& in    = inputs[i].patches;
    auto&       out   = results[i].image;
    out =
        workspace.Textures().Acquire({patch.grid.width, patch.grid.height, TextureFormat::Rgba32f});
    const std::array<VulkanImageBinding, 3> images{
        {{0, &in.target.Texture()}, {1, &in.source.Texture()}, {2, &out.Texture()}}};
    RecordKernelDispatch(backend, context, descriptors[kernels::Composite], images,
                         PushConstantBytes(patch),
                         WorkgroupsCovering(patch.grid.width, patch.grid.height, 16, 16));
  }
  ReadStatus(device, buffer, inputs, status);
  return results;
}
}  // namespace altraw

#endif  // HAVE_VULKAN
