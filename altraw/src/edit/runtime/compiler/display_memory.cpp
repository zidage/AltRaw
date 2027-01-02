//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "display_memory.hpp"

#include <algorithm>
#include <span>
#include <utility>

#include "edit/graph/drt_node_model.hpp"
#include "edit/runtime/diffusion_filter_plan.hpp"
#include "edit/runtime/drt_post_executor.hpp"
#include "edit/runtime/film/film_print_kernel_tables.hpp"
#include "edit/runtime/film/film_print_resources.hpp"
#include "edit/runtime/film/film_print_tables.hpp"
#include "edit/runtime/vulkan/vulkan_drt_pass.hpp"
#include "edit/runtime/vulkan/vulkan_film_grain_layout.h"
#include "edit/runtime/vulkan/vulkan_film_planes.hpp"
#include "edit/runtime/vulkan/vulkan_film_print_layout.h"
#include "vulkan/vulkan_sharpen_kernels.hpp"

namespace altraw::memory {
namespace {
using Binding               = FrameSceneBinding;
constexpr Bytes kFilmStride = ALCEDO_VK_FP_TEXEL_BYTES;

/// Borrow the scene pools until the last display write. Only the executor selects destinations.
struct DisplayTrace {
  SceneStorage&                    storage;
  const std::function<Id()>&       acquire;
  Id                               scene_input;
  bool                             persist;
  std::string_view                 transform;
  std::optional<Id>                display;
  ParameterStorage::CommandContext context;

  auto                             Workspace() -> DisplayTrace& { return *this; }
  auto                             IsRendering() const -> bool { return true; }
  auto Parameters() -> ParameterArena<ParameterStorage>& { return storage.parameters; }
  auto CommandContext() -> ParameterStorage::CommandContext& { return context; }

  auto Resolve(const Binding& binding) -> Id {
    if (binding.IsDisplayImage()) return display.value();
    if (binding.IsWorkImage()) return acquire();
    throw std::logic_error("Unexpected cached Post binding");
  }

  /// The work member is materialized on the first kernel that binds it.
  auto Destination(const Binding& dst) -> Id {
    const auto id = Resolve(dst);
    storage.trace.Event(Bind, id);
    return id;
  }

  void WriteDestination(const Binding& dst, Id id) {
    if (dst.IsWorkImage())
      storage.trace.Event(Write, id, {}, static_cast<Id>(dst.member));
    else
      storage.trace.Event(Write, id);
  }

  auto Post(std::string_view stage, const Binding& src, const Binding& dst) -> Id {
    storage.trace.stage = stage;
    storage.trace.Event(Read, Resolve(src));
    return Destination(dst);
  }

  /// Resolve table layouts from the stock metadata. Do not bake or look up cached tables.
  void Film(const ExecutionPlan& plan, const DrtNodeModel& drt, std::optional<FilmRawWhite> white,
            const Binding& dst, float strength) {
    auto& t = storage.trace;
    t.stage = "Film Print";
    t.owner = "Film selection";
    (void)DrtOutputResolver::ResolveNode(drt, plan.output_color_override, "Film Print");
    const auto       film   = drt.Params().FilmPrint();
    const auto&      bundle = SharedFilmPrintTables().Bundle();
    const auto       light  = bundle.SceneLightMix(film.scene_light, white);
    constexpr auto   edge   = kFilmPrintTableEdge;
    FilmKernelParams params{};
    film_print_kernel_tables::FillParams(bundle, film.negative, film.print_material, light, edge,
                                         params);
    const VulkanFilmPlanes planes(plan.geometry, bundle, film, drt.Params().FilmFormat(), params);
    const auto&            image   = planes.image;
    const auto             full    = storage.render;
    auto&                  scratch = storage.scratch;
    storage.Table("Print LUT", edge * edge * edge * 16);
    storage.Table(
        "Film tables",
        film_print_kernel_tables::LayoutOf(bundle, film.negative).ValueCount() * sizeof(float));
    scratch.PrepareFilm(Size(full, kFilmStride));
    storage.Upload("Print parameters", sizeof(FilmPrintDeviceData));
    storage.DummyColor();

    t.stage       = "FP1";
    auto exposure = scratch.Plane("Exposure", full, kFilmStride);
    t.Event(Read, scene_input);
    t.Event(Write, exposure);
    Id                amounts = exposure;
    std::optional<Id> middle;
    if (image.spread_passes) {
      t.stage           = "FP2";
      const auto spread = scratch.Plane("Spread", full, kFilmStride);
      middle            = scratch.Plane("Spread rows", full, kFilmStride);
      t.Event(Read, exposure);
      t.Event(Write, *middle);
      t.Event(Read, *middle);
      t.Event(Write, spread);
      exposure = spread;
      if (planes.ReleaseSpreadScratch(storage.exact)) {
        scratch.Release(*middle);
        middle.reset();
      }
    } else {
      amounts = scratch.Plane("Amounts", full, kFilmStride);
    }

    std::vector<Id> temporary;
    const auto      canvas = [&](std::string_view name, ImageExtent area, Id source) {
      const auto     target = storage.textures.Take(name, Rgba32f, area);
      const Extent2D extent{area.width, area.height};
      scratch.Plane("Canvas reduction", extent, kFilmStride);
      scratch.Plane("Canvas rows", extent, kFilmStride);
      const auto grid = image.canvas_extent;
      if (FilmCanvasNeedsPlane(FilmCanvasReduction(grid, area).cell))
        scratch.Plane("Full canvas", {grid.width, grid.height}, kFilmStride);
      t.Event(Read, source);
      t.Event(Write, target);
      const auto decision = DecideDiffusionScatter(
          persist, false, CoversFullEditSpace(plan.geometry), std::max(full.width, full.height));
      if (!decision.persist_canonical) temporary.push_back(target);
      t.Event(Read, target);
    };
    if (image.halation_active) {
      t.stage = "FP3";
      canvas("Film halation", image.halation_extent, exposure);
    }
    t.stage = "FP4";
    const Extent2D area{image.inhibitor_extent.width, image.inhibitor_extent.height};
    t.Event(Read, exposure);
    if (planes.ReducedInhibitor()) {
      auto reduced = scratch.Plane("Reduced inhibitor", area, kFilmStride);
      auto rows    = scratch.Plane("Inhibitor rows", area, kFilmStride);
      t.Event(Write, reduced);
      for (int step = 0; step < 2; ++step) {
        t.stage = "FP4";
        t.Event(Read, reduced);
        t.Event(Write, rows);
        t.Event(Read, rows);
        t.Event(Write, reduced);
        t.stage = "FP5";
        t.Event(Read, reduced);
        t.Event(Read, exposure);
        t.Event(Write, step == 0 ? rows : amounts);
        std::swap(reduced, rows);
      }
    } else {
      t.Event(Write, amounts);
      if (planes.inhibitor_blur) {
        if (!middle) middle = scratch.Plane("Inhibitor rows", full, kFilmStride);
        for (int step = 0; step < 2; ++step) {
          t.stage = "FP4";
          t.Event(Read, amounts);
          t.Event(Write, middle);
          t.stage = "FP5";
          t.Event(Read, middle);
          t.Event(Read, exposure);
          t.Event(Write, amounts);
        }
      }
    }

    t.stage = "FP6";
    if (planes.soft_amounts) {
      if (image.inhibitor_half_size) scratch.Plane("Reduced amounts", area, kFilmStride);
      scratch.Plane("Soft rows", area, kFilmStride);
      scratch.Plane("Soft amounts", area, kFilmStride);
    }
    if (image.flare_active) canvas("Film flare", image.flare_extent, amounts);
    if (strength != 0 && MakeDrtFilmPrintGrainPlan(drt, strength, plan.geometry).enabled)
      storage.Upload("Negative grain",
                     4 * (ALCEDO_VK_FG_FIELD_WORDS + ALCEDO_VK_FG_NEGATIVE_WORDS));
    if (FilmNeedsPrescan(film)) {
      t.stage          = "FP6 prescan";
      const auto frame = plan.geometry.edit_extent;
      const auto scan =
          film_negative_scan::PrescanPlanOf(frame.height, frame.width, full.height, full.width);
      const Extent2D extent{static_cast<unsigned>(scan.columns), static_cast<unsigned>(scan.rows)};
      const auto     target = storage.textures.Take("Prescan", Rgba32f, extent);
      storage.Table("Prescan windows", std::span(scan.windows).size_bytes(), scan.windows_key);
      scratch.Plane("Prescan rows", {extent.width, full.height}, kFilmStride);
      t.Event(Read, amounts);
      t.Event(Write, target);
      const auto host = t.Allocate("Prescan pixels", Size(extent, 16), Host, extent);
      storage.DownloadImage(target, extent);
      t.Event(Read, host);
      t.Drop(host);
      if (!CoversFullEditSpace(plan.geometry)) storage.textures.Return(target);
    }
    t.stage           = "FP6";
    const auto output = Destination(dst);
    if (params.scan) storage.Upload("Scan parameters", sizeof(FilmScanDeviceData));
    t.Event(Read, amounts);
    t.Event(Read, scene_input);  // FP6 reads the original alpha.
    WriteDestination(dst, output);
    if (storage.exact)
      scratch.Rewind();
    else
      scratch.Mark();
    for (auto id : temporary) storage.textures.Return(id);
  }
};

/// Memory operations of DrtPostExecutor and NeighborExecutor. No kernel is recorded.
struct DisplayOps {
  using Device                           = DisplayTrace;
  using LutBinding                       = std::nullptr_t;
  static constexpr auto kErrorPrefix     = "Display memory";
  static constexpr bool kImplementsAldrt = true, kImplementsFilmPrint = true;
  static auto           BindingWidth(Device& d, const Binding&) { return d.storage.render.width; }
  static auto           BindingHeight(Device& d, const Binding&) { return d.storage.render.height; }
  static void           RefreshNeighborhoodAdjustment(Device& d, const IOperatorModel&,
                                                      const ParameterSlotKey&, AdjustmentBehavior behavior) {
    if (behavior == AdjustmentBehavior::FilmGrain) d.storage.trace.owner = "Film grain";
  }
  static void PrepareNeighborCommands(Device&, const NodeId&, std::span<const std::uint32_t>) {}
  static void CheckAfterEncode(Device&) {}
  static auto NeighborLut(Device& d) -> LutBinding {
    d.storage.trace.stage = "Post";
    d.storage.DummyLut();
    return nullptr;
  }
  static void BindDisplayParams(Device& d, const ExecutionPlan& plan, const DrtNodeModel& drt) {
    auto& t          = d.storage.trace;
    t.stage          = d.transform;
    t.owner          = "Display parameters";
    const auto block = PackVulkanDrtParams(
        DrtOutputResolver::ResolveNode(drt, plan.output_color_override, kErrorPrefix));
    d.Parameters().BindOrWritePackedSlot({drt.Id(), AdjustmentInstanceId{"drt.output"}},
                                         DirtyFieldMask{static_cast<std::uint32_t>(DrtDirty::All)},
                                         block);
  }
  static void AcquireDisplayOutput(Device& d, const GraphValueId&, unsigned, unsigned) {
    d.storage.trace.stage = "Display";
    d.display             = d.storage.textures.Take("Display", Rgba32f, d.storage.render);
  }
  static void DispatchDisplayTransform(Device& d, const Binding& src, const Binding& dst,
                                       const NodeId&, unsigned, unsigned, SceneEncoding) {
    d.storage.trace.stage = d.transform;
    const auto output     = d.Destination(dst);
    if (src.IsWorkImage() || dst.IsWorkImage()) d.storage.DummyColor();
    d.storage.trace.Event(Read, d.scene_input);
    d.storage.trace.Event(Read, d.Parameters().DeviceBuffer());
    d.WriteDestination(dst, output);
  }
  static void DispatchFilmPrint(Device& d, const ExecutionPlan& plan, const DrtNodeModel& drt,
                                std::optional<FilmRawWhite> white, const Binding&,
                                const Binding& dst, unsigned, unsigned, float strength,
                                SceneEncoding) {
    d.Film(plan, drt, white, dst, strength);
  }
  static void DispatchFilmGrain(Device& d, const Binding& src, const Binding& dst,
                                const FilmGrainPlan&, FilmGrainDisplayEncoding,
                                const ResolvedRenderGeometry&, unsigned, unsigned) {
    const auto output = d.Post("Film grain", src, dst);
    d.storage.Upload("Post grain", 4 * (ALCEDO_VK_FG_FIELD_WORDS + ALCEDO_VK_FG_POST_WORDS));
    d.storage.DummyColor();
    d.WriteDestination(dst, output);
  }
  static void ExecuteSharpen(Device& d, const Binding& src, const Binding& dst, const Binding&,
                             const NeighborWork&, float, const GraphValueId*, unsigned, unsigned) {
    const auto output = d.Post("Sharpen", src, dst);
    d.storage.Upload("Sharpen parameters", sizeof(GradeNeighborParams));
    d.storage.scratch.Plane("Sharpen rows", d.storage.render, vulkan::sharpen_kernels::kRowBytes);
    d.storage.DummyImages();
    d.WriteDestination(dst, output);
    d.storage.scratch.Rewind();
  }
  static void ExecuteClarity(Device& d, const Binding& src, const Binding& dst, const Binding&,
                             const NeighborWork& work, float, const GraphValueId*, unsigned,
                             unsigned) {
    const auto output = d.Post("Clarity", src, dst);
    d.storage.DummyImages();
    d.storage.Clarity(work.owner, work.params);
    d.WriteDestination(dst, output);
    d.storage.scratch.Rewind();
  }
  static auto AcquireHorizontalScratch(Device& d, unsigned, unsigned) -> Id {
    d.storage.trace.stage = "Halation";
    return d.storage.textures.Take("Horizontal blur", Rgba32f, d.storage.render);
  }
  static void DispatchHorizontal(Device& d, const Binding& src, Id rows, const NeighborWork& work,
                                 unsigned, unsigned) {
    if (static_cast<AdjustmentBehavior>(work.params.behavior) != AdjustmentBehavior::Halation)
      throw std::runtime_error("Unknown Post blur");
    d.storage.trace.Event(Read, d.Resolve(src));
    d.storage.Upload("Halation parameters", sizeof(GradeNeighborParams));
    d.storage.trace.Event(Write, rows);
  }
  static void DispatchVerticalApply(Device& d, const Binding& src, Id rows, const Binding& dst,
                                    const Binding&, LutBinding, const NeighborWork&, float,
                                    const GraphValueId*, unsigned, unsigned) {
    const auto output = d.Post("Halation", src, dst);
    d.storage.DummyImages();
    d.storage.trace.Event(Read, rows);
    d.WriteDestination(dst, output);
    d.storage.textures.Return(rows);
  }
};
}  // namespace

auto TraceDisplay(SceneStorage& storage, const ExecutionPlan& plan, const PipelineDocument& doc,
                  const FrameSceneBinding& scene, Id scene_input, SceneWorkMember member,
                  const std::function<Id()>& acquire, bool persist) -> Id {
  const auto   method    = doc.Drt()->Params().Method();
  const auto   transform = method == DrtMethod::FilmPrint ? "Film Print"
                           : method == DrtMethod::Aldrt   ? "ALDRT"
                                                          : "ACES";
  DisplayTrace device{storage, acquire, scene_input, persist, transform};
  storage.trace.stage = transform;
  storage.trace.owner = "DRT";
  DrtPostExecutor<DisplayOps>::Execute(device, plan, doc, scene, VulkanDrtSceneEncoding(doc),
                                       member);
  return device.display.value();
}

auto SceneStorage::Readback(std::string_view name, Bytes bytes, std::optional<Id> busy) -> Id {
  std::optional<Id> best;
  for (auto id : downloads_) {
    const auto size = trace.plan.ranges[id].allocation.bytes;
    if (id != busy && size >= bytes && (!best || size < trace.plan.ranges[*best].allocation.bytes))
      best = id;
  }
  if (best) {
    trace.Event(Reuse, *best);
    return *best;
  }
  const auto capacity =
      std::max<Bytes>(VulkanStagingBuffers::kMinChunkBytes, Align(bytes, 1 << 20));
  const auto id = trace.Allocate(name, capacity, Download);
  downloads_.push_back(id);
  return id;
}

/// A download submits one band while the host copies its predecessor. Count both chunks
/// and bound the additional capacities retained on the free list.
void SceneStorage::DownloadImage(Id source, Extent2D extent) {
  const auto bytes = Size(extent, 16);
  const bool split = trace.Banded() && extent.height > kVulkanDownloadBandRows;
  const auto first = split ? Size({extent.width, kVulkanDownloadBandRows}, 16) : bytes;
  trace.Event(Read, source);
  const auto previous = Readback("Download staging", first);
  trace.Event(Bind, previous);
  if (split) {
    trace.plan.banded_download_bound = true;
    trace.Finish();
    // The first unit probes a cold time table. Subsequent sizes depend on measured times.
    // A size class can occur at most twice: at most one earlier chunk is unavailable.
    // In descending size order the nth new chunk covers at most remaining/n payload.
    constexpr Bytes mib      = 1 << 20;
    constexpr Bytes minimum  = VulkanStagingBuffers::kMinChunkBytes;
    constexpr Bytes max_copy = static_cast<Bytes>(VulkanSubmissionSplit::kFillNs /
                                                  VulkanSubmissionSplit::kHostCopyNsPerMiB) *
                               mib;
    const auto remaining = bytes - first;
    const auto units     = (extent.height - 1) / kVulkanDownloadBandRows;
    // A cold band needs an earlier measurement of at least 1/kBandGrowth of its units.
    // Both bands must fit in this image. A one-unit probe can run above the time limit.
    const auto largest   = (Bytes{units} + 1) * VulkanSubmissionSplit::kBandGrowth /
                         (VulkanSubmissionSplit::kBandGrowth + 1);
    const auto limit = std::min(std::max(first, max_copy), first * largest);
    Bytes      least = 0;
    for (Bytes n = 1; n <= units; ++n) {
      // At most two chunks per rounded capacity above the minimum, and the probe already
      // holds one minimum chunk. Every new larger chunk consumed more than the next lower size.
      if (n > 1) least = Add(least, minimum + ((n - 2) / 2) * mib);
      if (least >= remaining) break;
      const auto size = std::min(limit, remaining / n);
      const auto id   = n == 1 ? Readback("Download staging", size, previous)
                               : trace.Allocate("Retained download bands",
                                                std::max(minimum, Align(size, mib)), Download);
      trace.Event(n == 1 ? Bind : Retain, id);
      if (size <= minimum) break;
    }
    trace.Event(Read, source);
  }
  trace.Event(LastUse, source);
  trace.Finish();
  std::erase_if(downloads_, [&](auto id) {
    if (trace.plan.ranges[id].allocation.bytes <= VulkanStagingBuffers::kKeptChunkBytes) {
      trace.Event(Retain, id);
      return false;
    }
    trace.Drop(id);
    return true;
  });
}

/// The presenter crops an expanded render before the copy. Only the pipeline pixels are
/// returned. A writer resize is outside this request.
void SceneStorage::Output(Id display, const ExecutionPlan& plan, bool download) {
  auto       source = display;
  const auto output = plan.output_geometry.render_extent;
  if (render != output) {
    source = textures.Take("Output region", Rgba32f, output);
    trace.Event(Read, display);
    trace.Event(Write, source);
    trace.Event(LastUse, display);
  }
  if (download) {
    const auto host = trace.Allocate("Output pixels", Size(output, 16), Host, output);
    DownloadImage(source, output);
    trace.Event(Write, host);
  } else {
    trace.Event(Read, source);
    trace.Event(LastUse, source);
  }
  if (source != display) textures.Return(source);
}
}  // namespace altraw::memory
