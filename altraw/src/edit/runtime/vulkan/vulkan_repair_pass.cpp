//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/vulkan/vulkan_repair_pass.hpp"

#ifdef HAVE_VULKAN

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "../compiler/region_requirements.hpp"
#include "../compiler/scene_memory.hpp"
#include "edit/geometry/source_geometry.hpp"
#include "edit/geometry/types.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/input_memory.hpp"
#include "edit/runtime/result_content_key.hpp"
#include "edit/runtime/scene_memory.hpp"
#include "edit/runtime/texture_format.hpp"
#include "edit/runtime/vulkan/vulkan_kernel_dispatch.hpp"
#include "edit/runtime/vulkan/vulkan_memory_transfer.hpp"
#include "edit/runtime/vulkan/vulkan_repair_index.hpp"
#include "edit/runtime/vulkan/vulkan_staging_buffers.hpp"
#include "vulkan/vulkan_context.hpp"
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

constexpr int  kHalfGrid       = 12;
constexpr int  kSide           = kHalfGrid * 2 + 1;
constexpr auto kCandidateBytes = (kSide * kSide + 4) * sizeof(kernels::Candidate);

/// Trace both the prior solves and the temporary storage before submitting any search work.
void           ReserveSearch(VulkanRenderDevice& device, const ExecutionPlan& plan,
                             const PreparedRawInput& input, const PipelineDocument& document,
                             std::size_t path_bytes, std::size_t mask_bytes) {
  auto&               workspace = device.Workspace();
  auto&               backend   = workspace.Device();
  const auto          key       = HashRepairInput(plan, input, document);
  SceneMemoryBindings bindings;
  bindings.resident_repair = [&](const RepairRead& read) {
    return ResidentRepair(workspace, document.Repairs()[read.operation_index], read, key);
  };
  const InputRequirementQuery query = VulkanInputRequirements;
  memory::InputTrace          trace(query, backend.KeepsFreedMemory(), false);
  trace.stage = "Repair search";
  trace.Allocate("Proposed path", path_bytes);
  trace.Allocate("Target and ring", mask_bytes);
  trace.Allocate("Candidate scores", kCandidateBytes);
  trace.Stage(path_bytes);
  trace.Stage(kCandidateBytes);
  trace.Allocate("Search readback", VulkanStagingBuffers::kMinChunkBytes, InputStorage::Download);
  memory::TraceRepairs(trace, plan, document, bindings);
  const auto placement = PlanWithKeptMemory(
      backend, [&] { return PlanVulkanScene(trace.plan, backend.GrowthLimit(), &backend); });
  if (placement.status != RenderPlacement::Fits || !placement.actions.empty())
    throw std::runtime_error("Repair search refused at " + std::string(placement.owner) + ": " +
                                       placement.reason + ", deficit " + std::to_string(placement.deficit) +
                                       " bytes");
  const auto& peak = placement.peak;
  vulkan::VulkanBlockRequest::ReserveFrame(peak.additional.bytes, peak.host.bytes, 0);
}

struct Offset {
  int  x, y;
  auto operator<=>(const Offset&) const = default;
};

/// Resolve source support using the saved float anchor, including its rounding at subpixel
/// positions. Use the same floor and ceil as CompleteRead before issuing any texture read.
auto CandidateAt(Offset offset, Vector2 anchor, RectI region, const kernels::Search& p, int limit)
    -> std::optional<kernels::Candidate> {
  const Vector2 source{anchor.x + offset.x, anchor.y + offset.y};
  if (source.x < 0 || source.y < 0) return {};
  const auto dx = (double(source.x) - anchor.x) / p.scale_x;
  const auto dy = (double(source.y) - anchor.y) / p.scale_y;
  if (region.x + std::floor(dx) < 0 || region.y + std::floor(dy) < 0 ||
      region.X1() + std::ceil(dx) > p.image_width || region.Y1() + std::ceil(dy) > p.image_height)
    return {};
  return kernels::Candidate{int(std::floor(dx)),
                            int(std::floor(dy)),
                            float(dx - std::floor(dx)),
                            float(dy - std::floor(dy)),
                            std::hypot(float(offset.x), float(offset.y)) / limit,
                            -1};
}

/// Keep only the four best distinct offsets between dispatches. The GPU scores each candidate.
/// Reduce scalar results in score, distance, row and column order on the render worker.
auto RankSources(VulkanRenderDevice& device, const kernels::Search& p,
                 VulkanBackend::Buffer& buffer, const VulkanBackend::Texture2D& sensor,
                 Vector2 anchor, RectI region, int step) -> RepairSourceMatch {
  const int                               limit  = kHalfGrid * step;
  const auto                              kernel = kernels::AllDescriptors()[kernels::Score];
  const std::array<VulkanImageBinding, 1> images{{{0, &sensor}}};
  auto&                                   backend = device.Workspace().Device();
  auto&                                   context = device.CommandContext();
  std::set<Offset>                        visited;
  using Rank = std::tuple<float, std::int64_t, int, int>;
  std::vector<Rank> best;
  std::uint32_t     tested = 0;
  for (; step; step /= 2) {
    std::vector<Offset>             offsets;
    std::vector<kernels::Candidate> candidates;
    const auto                      grid = [&](int cx, int cy, int half) {
      for (int y = -half; y <= half; ++y) {
        for (int x = -half; x <= half; ++x) {
          const Offset d{cx + x * step, cy + y * step};
          if (std::abs(d.x) > limit || std::abs(d.y) > limit || (!d.x && !d.y) ||
              !visited.insert(d).second)
            continue;
          if (auto candidate = CandidateAt(d, anchor, region, p, limit)) {
            offsets.push_back(d);
            candidates.push_back(*candidate);
          }
        }
      }
    };
    if (best.empty()) {
      grid(0, 0, kHalfGrid);
      // A diagonal can beat all coarse axial offsets by rounding. Include the first
      // translation beyond the covered box on each axis before pruning the grid.
      for (int sign : {-1, 1}) {
        const auto dx = std::ceil((region.width - 1) * double(p.scale_x));
        const auto dy = std::ceil((region.height - 1) * double(p.scale_y));
        if (dx <= limit) grid(sign * int(dx), 0, 0);
        if (dy <= limit) grid(0, sign * int(dy), 0);
      }
    } else {
      for (const auto& [score, distance, y, x] : best) grid(x, y, 2);
    }
    if (!candidates.empty()) {
      const auto count = static_cast<std::uint32_t>(candidates.size());
      tested += count;
      auto bytes = std::as_writable_bytes(std::span{candidates});
      backend.UploadBufferRange(buffer, 0, bytes, context);
      RecordKernelDispatch(backend, context, kernel, images, PushConstantBytes(p), {count});
      backend.DownloadBufferRange(buffer, 0, bytes, context);
      for (std::size_t i = 0; i < count; ++i) {
        const auto score = candidates[i].score;
        if (!(score >= 0 && std::isfinite(score))) continue;
        const auto [x, y] = offsets[i];
        best.emplace_back(score, std::int64_t{x} * x + std::int64_t{y} * y, y, x);
      }
      std::ranges::sort(best);
      if (best.size() > 4) best.resize(4);
    }
    if (best.empty())
      throw std::runtime_error(
          "No finite, non-overlapping repair source with a supported ring in the search region");
  }
  const auto& [score, distance, y, x] = best.front();
  return {{anchor.x + x, anchor.y + y}, tested};
}
}  // namespace

auto FindRepairSource(VulkanRenderDevice& device, const PreparedRawInput& input,
                      const PipelineDocument& document, std::size_t position,
                      std::span<const Vector2> path, float radius) -> RepairSourceMatch {
  auto& workspace = device.Workspace();
  if (!workspace.IsRendering() || position > document.Repairs().size() || path.empty() ||
      path.size() > kMaxRepairPoints || !std::isfinite(radius) || radius <= 0 ||
      std::ranges::any_of(path,
                          [](Vector2 p) { return !std::isfinite(p.x) || !std::isfinite(p.y); }))
    throw std::invalid_argument("Invalid repair search request");

  // This read has its own footprint on the sensor grid. No crop, display scale, later
  // write or stale source of the operation being replaced can affect its dependencies.
  auto        plan   = GraphCompiler::CompileStatic(document, input.CompileSource());
  const auto  size   = plan.source.develop_output_extent;
  const auto  full   = plan.source.full_reference_extent;
  const auto* sensor = workspace.Images().Find(plan.sensor_linear_output);
  if (!sensor || sensor->Empty() || sensor->Texture().Format() != TextureFormat::Rgba32f ||
      sensor->Texture().Width() != size.width || sensor->Texture().Height() != size.height)
    throw std::runtime_error("Repair search requires the current post-Lens image");
  auto& g          = plan.geometry;
  g.decoded_extent = g.render_extent = size;
  g.full_reference_extent            = full;
  g.decoded_to_reference             = MakeDecodedToReference(size, full);
  const auto r                       = compiler::RepairTargetRegion(path, radius, g);
  const auto area                    = std::size_t(r.width) * r.height;
  if (!area || area > std::numeric_limits<std::uint32_t>::max() - 64 ||
      radius > std::max(full.width, full.height))
    throw std::runtime_error("Repair search requires a visible target and an intact ring");

  const auto step =
      int(std::bit_ceil(std::clamp(std::uint32_t(std::ceil(radius / 2)), 2u, 65536u)));
  const auto& m      = g.decoded_to_reference.m;
  const auto  bounds = [step](int first, int end, unsigned extent, float scale) {
    const auto margin = std::min(double(extent), std::ceil(kHalfGrid * step / double(scale)) + 1);
    return std::pair{int(std::max(0.0, first - margin)),
                     int(std::min(double(extent), end + margin))};
  };
  const auto [left, right]  = bounds(r.x, r.X1(), size.width, m[0]);
  const auto [top, bottom]  = bounds(r.y, r.Y1(), size.height, m[4]);
  g.required_decoded_region = {left, top, right - left, bottom - top};
  plan.repair_reads         = compiler::PlanRepairReads(document.Repairs().first(position), g);
  vulkan::VulkanBlockRequest reservation("Repair search");
  ReserveSearch(device, plan, input, document, path.size_bytes(), area * sizeof(std::uint32_t));
  auto  tiles      = BindVulkanRepairs(device, plan, input, document);
  auto& backend    = workspace.Device();
  auto& context    = device.CommandContext();
  auto  points     = backend.CreateBuffer(path.size_bytes());
  auto  mask       = backend.CreateBuffer(area * sizeof(std::uint32_t));
  auto  candidates = backend.CreateBuffer(kCandidateBytes);
  backend.UploadBufferRange(points, 0, std::as_bytes(path), context);
  const kernels::Search push{points.DeviceAddress(),
                             mask.DeviceAddress(),
                             candidates.DeviceAddress(),
                             tiles.DeviceAddress(),
                             std::uint32_t(path.size()),
                             radius,
                             std::uint32_t(r.x),
                             std::uint32_t(r.y),
                             std::uint32_t(r.width),
                             std::uint32_t(r.height),
                             size.width,
                             size.height,
                             m[0],
                             m[4]};
  ++device.PassStats().repair_searches;
  RecordKernelDispatch(backend, context, kernels::AllDescriptors()[kernels::Outline], {},
                       PushConstantBytes(push),
                       WorkgroupsCovering(push.width, push.height, 16, 16));
  return RankSources(device, push, candidates, sensor->Texture(), path.front(), r, step);
}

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
