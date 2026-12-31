//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <ostream>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "decoders/processor/nn/utnet2_specs.hpp"
#include "decoders/processor/nn/utnet2_tile_loop.hpp"
#include "edit/geometry/types.hpp"
#include "edit/graph/develop_node_model.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/input/ai_denoise_model_session.hpp"
#include "edit/input/ai_denoise_platform.hpp"
#include "edit/input/prepared_raw_input.hpp"
#include "edit/operators/utils/color_utils.hpp"
#include "edit/runtime/executor_role.hpp"
#include "edit/runtime/input_memory.hpp"
#include "edit/runtime/lut_resource_resolver.hpp"
#include "edit/runtime/pipeline_apply_request.hpp"
#include "edit/runtime/render_memory_plan.hpp"
#include "edit/runtime/vulkan/cold_export_memory.hpp"
#include "edit/runtime/vulkan/vulkan_memory_transfer.hpp"
#include "export_memory_recipe.hpp"
#include "io/image/export_color_profile_config.hpp"
#include "render_memory_test_support.hpp"
#include "vulkan/render_memory_manager.hpp"

namespace altraw {
namespace {
using Bytes = std::uint64_t;
using enum RenderPlacement;
constexpr Bytes kMiB = 1ULL << 20;
constexpr Bytes kGiB = 1ULL << 30;

auto            RoundUp(Bytes n, Bytes unit) -> Bytes { return (n + unit - 1) / unit * unit; }

// Force the requested tile for a controlled comparison. The simulated heap below checks
// admission, including the model's initial allocation. No graph, pixels or device are loaded.
class DirectMlEstimate final : public AiDenoisePlatform {
 public:
  auto DeviceKey() -> std::string override { return "simulated DirectML"; }
  auto ColdMemory() -> nn::DeviceMemoryState override { return {.budget_bytes = 16 * kGiB}; }
  auto TileMemory() const -> std::span<const nn::UtNet2TileMemory> override {
    return nn::UtNet2Spec::kDirectMlTileMemory;
  }
  auto CreateSession(const std::filesystem::path&, std::string_view)
      -> std::unique_ptr<nn::UtNet2TileSession> override {
    throw std::logic_error("Memory inspection must not start inference");
  }
};

using export_test::Branching;
using export_test::FilmMixer;
using export_test::Recipe;

auto ExportTrace(Extent2D size, const Recipe& recipe, ExportColorProfileConfig color,
                 ExportMemoryOptions options = {}) -> InputMemoryPlan {
  const std::string version(64, 'a');
  auto              doc = export_test::Document(recipe, recipe.tile ? version : std::string{});
  gpu_dag_test::EnsureTestCameraProfile(doc);
  PreparedRawInput  raw;
  raw.host_extent = raw.develop_output_extent = raw.full_reference_extent = size;
  raw.pixels = {.extent = size, .stride_bytes = size.width * 2, .format = HostPixelFormat::U16Cfa};
  raw.sensor = gpu_dag_test::FullSensor(size.width, size.height);
  raw.sensor_active_area = raw.demosaic_output_crop = {0, 0, raw.sensor.width, raw.sensor.height};
  raw.linearization                                 = gpu_dag_test::DefaultLinearization();
  raw.linearization.libraw_maximum                  = 16383;
  PipelineApplyRequest request;
  request.role                        = ExecutorRole::Batch;
  request.require_host_output         = true;
  request.geometry.resolution.quality = RenderQuality::Export;
  request.output_color                = color;
  DenoiseModelSession model(std::make_unique<DirectMlEstimate>(),
                            nn::UtNet2TileLoopOptions{.tile_size = recipe.tile});
  auto                result = DescribeInputMemory(
      doc, raw, request,
      [](const InputAllocation& a) {
        const bool image = a.storage == InputStorage::Rgba32f ||
                           a.storage == InputStorage::Rgba16f || a.storage == InputStorage::R32f ||
                           a.storage == InputStorage::R8;
        const Bytes alignment = image ? 65536 : 256;
        return InputRequirements{RoundUp(a.bytes, alignment), alignment, 1};
      },
      &model, version, 0, false, DefaultLutResourceResolver().get(), nullptr, {}, options);
  if (!result.plan) throw std::runtime_error(std::string(result.owner) + ": " + result.reason);
  auto& trace = *result.plan;
  EXPECT_EQ(trace.output, size);
  EXPECT_EQ(trace.events.back().stage, "Download");
  EXPECT_EQ(trace.denoise.has_value(), recipe.tile != 0);
  if (trace.denoise) EXPECT_EQ(trace.denoise->tile.tile_size, recipe.tile);
  return std::move(trace);
}

constexpr ExportMemoryOptions kReleased{.release_completed_session = true};
constexpr ExportMemoryOptions kIndependent{RenderAllocationMode::Independent, true};

struct Machine {
  unsigned vram;
  unsigned ram;
};

// A first export owns a completed provider session before Vulkan has any idle blocks.
struct ExportCache {
  std::function<void()> release;
  Bytes                 blocks = 0;

  auto                  KeptMemoryBytes() const -> Bytes { return blocks; }
  auto KeepsMemoryOutsideTheDevice() const -> bool { return static_cast<bool>(release); }
  void ReleaseKeptMemory() {
    blocks = 0;
    if (auto callback = std::exchange(release, {})) callback();
  }
};

// Model a discrete heap with a separate mapped heap, or a single UMA heap. Reserve
// 1/8 of VRAM for external use and assume half the RAM is available. The production
// manager still applies its own reserves and the automatic or explicit swap limit.
auto Simulate(const InputMemoryPlan& trace, Machine pc, bool pressure,
              std::optional<Bytes> cap = {}, bool unified = false, bool collect = false)
    -> RenderMemoryPlan {
  vulkan::test::SimulatedAdapter gpu(vulkan::RenderMemoryManager::CreateHost(cap));
  const auto                     ram    = pc.ram * kGiB;
  const auto                     device = pc.vram * kGiB;
  const auto                     budget = device * 7 / 8;
  const auto                     extra  = pressure ? std::max(256 * kMiB, device / 20) : 0;
  gpu.limits.heaps[0] = {.size = device, .budget = budget, .usage = extra, .shares_ram = unified};
  gpu.limits.heaps[1] = {ram, ram, 0, 0, true};
  gpu.limits.host     = {ram, ram / 2 - (pressure ? 512 * kMiB : 0)};
  gpu.limits.unified  = unified;
  const std::array  heaps{gpu.manager.Inspect(0), gpu.manager.Inspect(1)};
  std::vector<bool> movable(trace.ranges.size());
  for (const auto& e : trace.events)
    if (e.movable && e.range) movable.at(*e.range) = true;
  const RenderMemoryRequest request{
      .trace = trace,
      .heaps = heaps,
      .resolve =
          [&](const InputRange& r) {
            const auto& a = r.allocation;
            const bool  staging =
                a.storage == InputStorage::Upload || a.storage == InputStorage::Download;
            RenderBacking backing{staging && !unified ? 1u : 0u,
                                  r.capacity,
                                  movable.at(&r - trace.ranges.data()),
                                  {}};
            if (backing.releasable && !unified &&
                (a.storage == InputStorage::Buffer || a.storage == InputStorage::R8)) {
              const auto bytes = a.storage == InputStorage::R8
                                     ? RoundUp(a.extent.width, 4) * a.extent.height
                                     : a.bytes;
              backing.copy     = RenderCopyLayout{RoundUp(bytes, 256), 0, 1, {}};
            }
            return backing;
          },
      .collect_stage_ranges = collect};
  auto plan = PlanRenderMemory(request);
  if (plan.status == Fits || plan.status == UsesSwap) {
    EXPECT_EQ(plan.mode, trace.mode);
    for (const auto& action : plan.actions) {
      const auto& event = trace.events.at(action.before);
      EXPECT_TRUE(event.step);
      EXPECT_TRUE(action.value);
      if (action.move != RenderMove::Reacquire && action.before)
        EXPECT_NE(event.step, trace.events[action.before - 1].step);
    }
    const auto replay = ReplayRenderMemory(request, plan.actions);
    EXPECT_EQ(replay.status, plan.status) << replay.reason;
    EXPECT_EQ(replay.peak.planned.bytes, plan.peak.planned.bytes);
    EXPECT_EQ(replay.peak.host.bytes, plan.peak.host.bytes);
    EXPECT_EQ(replay.peak.swap.bytes, plan.peak.swap.bytes);
    EXPECT_LE(plan.peak.additional.bytes, heaps[0].headroom.value());
    EXPECT_LE(plan.peak.host.bytes, heaps[0].host_headroom.value());
    EXPECT_LE(plan.peak.swap.bytes, heaps[0].swap_headroom.value());
    EXPECT_EQ(plan.peak.bytes_out, plan.peak.bytes_in);
    EXPECT_EQ(plan.peak.swap.bytes > 0, plan.status == UsesSwap);
  } else {
    EXPECT_TRUE(plan.actions.empty());
    EXPECT_FALSE(plan.reason.empty());
    EXPECT_NE(plan.status, Unresolved) << plan.reason;
    EXPECT_NE(plan.status, Busy);
  }
  return plan;
}

auto Status(RenderPlacement status) -> std::string_view {
  switch (status) {
    case Fits:
      return "Fits";
    case UsesSwap:
      return "UsesSwap";
    case DeviceLimit:
      return "DeviceLimit";
    case HostLimit:
      return "HostLimit";
    case SwapLimit:
      return "SwapLimit";
    default:
      throw std::logic_error("No definite placement for an idle simulated device");
  }
}

auto MiB(Bytes bytes) -> Bytes { return RoundUp(bytes, kMiB) / kMiB; }

/// Count only replayed automatic placements. Bytes are one direction, excluding final readback.
struct Placements {
  std::size_t fits = 0, swapped = 0;
  Bytes       host = 0, swap = 0, transferred = 0;

  void        Add(const RenderMemoryPlan& plan) {
    if (plan.status != Fits && plan.status != UsesSwap) return;
    fits += plan.status == Fits;
    swapped += plan.status == UsesSwap;
    host = std::max(host, plan.peak.host.bytes);
    swap = std::max(swap, plan.peak.swap.bytes);
    transferred += plan.peak.bytes_out;
  }

  void Report(std::string_view policy) const {
    std::cout << policy << " Fits " << fits << " UsesSwap " << swapped << " max host " << host
              << " max swap " << swap << " bytes each way " << transferred << '\n';
  }
};

struct PolicyComparison {
  std::size_t rows = 0;
  Placements  queue, selected;

  void Report(std::string_view budget) const {
    std::cout << budget << " rows " << rows << '\n';
    queue.Report("Queue");
    selected.Report("Selected");
    EXPECT_EQ(rows, 3920u);
    EXPECT_GT(selected.fits + selected.swapped, queue.fits + queue.swapped);
  }
};

struct BudgetComparisons {
  PolicyComparison normal, reduced;
};

// Size the cap from a feasible placement, never from the deficit at one failed event.
// Confirm that the proposed setting still works with both budgets reduced.
void CheckMachine(const InputMemoryPlan& trace, Machine pc, std::ostream* report,
                  const InputMemoryPlan* released, const InputMemoryPlan* independent,
                  BudgetComparisons& comparisons) {
  SCOPED_TRACE(::testing::Message() << pc.vram << " GiB GPU, " << pc.ram << " GiB RAM");
  // Fixed session controls stay on the original queue. Start each production cap probe
  // from the same cold input, including inference even after modeled session release.
  std::string_view reduced_session;
  const auto*      current = &trace;
  const auto       run     = [&](bool pressure, std::optional<Bytes> cap = {}) {
    if (!independent) return Simulate(trace, pc, pressure, cap);
    auto& comparison     = pressure ? comparisons.reduced : comparisons.normal;
    bool  queue_fit      = false;
    bool  queue_reusable = false;
    auto  plan = SelectColdExportMemory(released != nullptr, [&](ExportMemoryOptions options) {
      const bool queue = options.mode == RenderAllocationMode::QueueReuse;
      current = !queue ? independent : options.release_completed_session ? released : &trace;
      auto result = Simulate(*current, pc, pressure, cap);
      if (queue) {
        queue_fit |= result.status == Fits || result.status == UsesSwap;
        queue_reusable = result.status == Fits && result.actions.empty();
        if (!cap && (!released || options.release_completed_session || queue_reusable))
          comparison.queue.Add(result);
      }
      if (released && pressure && !cap)
        reduced_session = options.release_completed_session ? "released" : "retained";
      return result;
    });
    EXPECT_EQ(plan.mode, queue_reusable ? RenderAllocationMode::QueueReuse
                                                  : RenderAllocationMode::Independent);
    if (!cap) {
      ++comparison.rows;
      comparison.selected.Add(plan);
      if (queue_fit) EXPECT_TRUE(plan.status == Fits || plan.status == UsesSwap) << plan.reason;
    }
    return plan;
  };
  const auto normal    = run(false);
  auto       stressed  = run(true);
  const auto automatic = stressed.status;
  Bytes      cap       = 0;
  if (automatic == UsesSwap || automatic == SwapLimit) {
    // A generous cap can favor fewer transfers over a smaller peak. At zero the
    // planner reports a candidate transfer size. Verify it with real RAM limits.
    const auto disabled = run(true, 0);
    ASSERT_EQ(disabled.status, SwapLimit);
    ASSERT_TRUE(disabled.swap_witness);
    const auto candidate = *disabled.swap_witness;
    ASSERT_GT(candidate, 0u);
    auto exact = run(true, candidate);
    // A candidate can compete with other host allocations. In that case check
    // whether a different transfer order fits with all available RAM.
    if (exact.status == SwapLimit) exact = run(true, pc.ram * kGiB / 2);
    if (exact.status == UsesSwap) {
      const auto bytes = exact.peak.swap.bytes;
      cap              = RoundUp(bytes + (bytes + 3) / 4, 256 * kMiB);
      stressed         = run(true, cap);
      ASSERT_EQ(stressed.status, UsesSwap) << stressed.reason;
      EXPECT_LE(stressed.peak.swap.bytes * 5, cap * 4);
    } else {
      EXPECT_EQ(automatic, SwapLimit);
      EXPECT_EQ(exact.status, SwapLimit);
      stressed = std::move(exact);
    }
  }
  const auto& peak    = stressed.peak;
  const bool  success = stressed.status == Fits || stressed.status == UsesSwap;
  if (pc.vram == 24 && pc.ram == 64) EXPECT_TRUE(success) << stressed.reason;
  if (success)
    EXPECT_TRUE(normal.status == Fits || normal.status == UsesSwap || normal.status == SwapLimit);
  if (!report) return;
  *report << pc.vram << ',' << pc.ram << ',' << Status(normal.status) << ',' << Status(automatic)
          << ',' << Status(stressed.status) << ',';
  if (success) {
    *report << MiB(peak.planned.bytes) << ',' << MiB(peak.host.bytes) << ',' << MiB(peak.swap.bytes)
            << ',' << MiB(cap) << ',' << current->events.at(peak.planned.event).stage << ',';
  } else {
    *report << ",,,," << stressed.stage << ',' << MiB(stressed.deficit);
  }
  *report << ',' << reduced_session << ','
          << (stressed.mode == RenderAllocationMode::Independent ? "Independent" : "QueueReuse")
          << ',';
  if (success) *report << peak.bytes_out;
  *report << '\n';
}

TEST(ExportMemory, SimulatedExportsRespectDeviceRamAndSwapLimits) {
  BudgetComparisons comparisons;
  std::ofstream csv;
  const auto*   path = std::getenv("ALTRAW_EXPORT_MEMORY_CSV");
  if (path) {
    csv.open(path);
    ASSERT_TRUE(csv.is_open()) << path;
    csv << "width,height,document,output,tile,session,vram_GiB,ram_GiB,normal_auto,"
           "reduced_auto,reduced_result,device_MiB,host_including_swap_MiB,swap_MiB,"
           "suggested_cap_MiB,peak_or_blocked_stage,deficit_MiB,reduced_auto_session,reduced_"
           "allocation,swap_bytes_each_way\n";
  }
  constexpr Recipe recipes[] = {
      {.name = "Basic"},
      {.name = "Basic", .tile = 1536},
      {.name = "Serial", .serial = 8},
      {.name = "SerialSharp", .serial = 8, .output_sharpen = true},
      {.name = "SerialSharp", .tile = 1536, .serial = 8, .output_sharpen = true},
      {.name = "Film", .film = true},
      {.name = "Film", .tile = 1536, .film = true},
      {.name = "FilmSharp", .film = true, .output_sharpen = true},
      {.name = "Parallel", .branches = Branching::ParallelPair},
      {.name = "Mixer", .branches = Branching::NestedMixers},
      FilmMixer(0),
      FilmMixer(1536),
      FilmMixer(1024),
      FilmMixer(768)};
  for (const auto size :
       {Extent2D{6000, 4000}, Extent2D{8256, 5504}, Extent2D{9504, 6336}, Extent2D{11648, 8736}}) {
    for (const auto& recipe : recipes) {
      for (const auto output :
           {std::string_view{"Rec709"}, std::string_view{"P3"}, std::string_view{"Rec2020-PQ"}}) {
        if (recipe.film && output != "Rec709") continue;
        SCOPED_TRACE(::testing::Message()
                     << size.width << " " << recipe.name << " " << recipe.tile << " " << output);
        ExportColorProfileConfig color;
        if (output == "P3")
          color = {ColorUtils::ColorSpace::P3_D65, ColorUtils::EOTF::SRGB_PIECEWISE};
        if (output == "Rec2020-PQ")
          color = {ColorUtils::ColorSpace::REC2020, ColorUtils::EOTF::ST2084, 1000.f};
        const auto trace = ExportTrace(size, recipe, color);
        const auto independent = ExportTrace(size, recipe, color, kIndependent);
        const auto sweep = [&](std::string_view session, const InputMemoryPlan& initial,
                               const InputMemoryPlan* released = nullptr) {
          SCOPED_TRACE(session);
          for (unsigned vram : {4, 6, 8, 10, 12, 16, 24}) {
            for (unsigned ram : {8, 16, 24, 32, 64}) {
              if (path)
                csv << size.width << ',' << size.height << ',' << recipe.name << ',' << output
                    << ',' << recipe.tile << ',' << session << ',';
              CheckMachine(initial, {vram, ram}, path ? &csv : nullptr, released,
                           !recipe.tile || released ? &independent : nullptr, comparisons);
              if (HasFailure()) return;
            }
          }
        };
        sweep(recipe.tile ? "retained" : "off", trace);
        if (recipe.tile) {
          const auto released = ExportTrace(size, recipe, color, kReleased);
          if (recipe.tile == 1536) sweep("released", released);
          sweep("adaptive", trace, &released);
        }
        if (HasFailure()) return;
      }
    }
  }
  comparisons.normal.Report("Normal");
  comparisons.reduced.Report("Reduced");
  if (path) {
    csv.close();
    EXPECT_TRUE(csv.good());
  }
}

constexpr Extent2D kLargeSensor{11648, 8736};
constexpr Machine  kLaptop{8, 32};

/// Report unique physical contributors at the full peak, independently of the first refusal.
auto               PeakOwners(const InputMemoryPlan& trace, const RenderMemoryPlan& plan)
    -> std::multiset<std::string_view> {
  const auto peak  = plan.status == Fits ? plan.peak.planned : plan.peak.without_swap;
  const auto stage = trace.events.at(peak.event).stage;
  std::cout << Status(plan.status);
  if (plan.status != Fits)
    std::cout << " event " << plan.event << " " << plan.stage << " " << plan.owner << " deficit "
              << plan.deficit;
  std::cout << " peak " << peak.bytes << " at " << peak.event << " " << stage << '\n';
  const auto row = std::ranges::find(plan.stages, stage, &RenderStageMemory::stage);
  if (row == plan.stages.end()) throw std::logic_error("Missing peak stage");
  std::set<std::size_t>           backings;
  std::multiset<std::string_view> owners;
  Bytes                           total = 0;
  for (auto id : row->peak_ranges) {
    const auto& range = trace.ranges.at(id);
    EXPECT_TRUE(backings.insert(range.backing).second);
    total += range.capacity;
    owners.insert(range.owner);
    std::cout << "  " << id << " " << range.owner << " " << range.capacity << '\n';
  }
  EXPECT_EQ(total, peak.bytes);
  return owners;
}

/// Start after the completed provider has returned its allocation under pressure.
auto SerialSharp(int tile, ExportMemoryOptions options = kReleased) -> InputMemoryPlan {
  return ExportTrace(kLargeSensor,
                     {.name = "SerialSharp", .tile = tile, .serial = 8, .output_sharpen = true}, {},
                     options);
}

TEST(ExportMemory, IndependentExportKeepsBandedTransfersWithoutQueuePadding) {
  const auto queue       = SerialSharp(1536, {});
  const auto independent = SerialSharp(1536, {.mode = RenderAllocationMode::Independent});
  ASSERT_EQ(queue.mode, RenderAllocationMode::QueueReuse);
  ASSERT_EQ(independent.mode, RenderAllocationMode::Independent);
  EXPECT_TRUE(independent.banded_upload_bound && independent.banded_download_bound);
  EXPECT_EQ(queue.events.back().held.provider, independent.events.back().held.provider);
  EXPECT_GT(independent.events.back().held.provider, 0u);
  EXPECT_EQ(queue.events.back().held.staging, independent.events.back().held.staging);
  EXPECT_GT(queue.events.back().held.retained, 0u);
  EXPECT_TRUE(std::ranges::any_of(queue.ranges, [](const InputRange& r) {
    return r.capacity > r.requirements.bytes * r.count;
  }));
  for (const auto& e : independent.events) {
    EXPECT_EQ(e.held.retained, 0u);
    EXPECT_FALSE(e.discardable);
  }
  for (const auto& r : independent.ranges)
    EXPECT_EQ(r.capacity, r.requirements.bytes * r.count) << r.owner;
}

TEST(ExportMemory, ReleasingABackingRebuildsItsLaterBinding) {
  const auto queue       = SerialSharp(0);
  const auto independent = SerialSharp(0, kIndependent);
  ASSERT_EQ(queue.ranges.size(), independent.ranges.size());
  std::size_t rebuilt = 0;
  bool        saved   = false;
  for (std::size_t id = 0; id < queue.ranges.size(); ++id) {
    const auto& kept = queue.ranges[id];
    if (kept.backing == id) continue;
    const auto& fresh = independent.ranges[id];
    EXPECT_EQ(fresh.owner, kept.owner);
    EXPECT_EQ(fresh.backing, id);
    EXPECT_EQ(fresh.capacity, RoundUp(fresh.allocation.bytes, fresh.requirements.alignment));
    EXPECT_LE(fresh.capacity, kept.capacity);
    saved |= fresh.capacity < kept.capacity;
    const auto start = std::ranges::find(independent.events, id, &InputMemoryEvent::range);
    ASSERT_NE(start, independent.events.end());
    EXPECT_EQ(start->action, InputAction::Acquire);
    ASSERT_NE(start, independent.events.begin());
    EXPECT_EQ(start->held.device - (start - 1)->held.device, fresh.capacity);
    EXPECT_TRUE(std::any_of(independent.events.begin(), start, [&](const InputMemoryEvent& e) {
      return e.range == kept.backing && e.action == InputAction::Release;
    }));
    ++rebuilt;
  }
  EXPECT_GT(rebuilt, 0u);
  EXPECT_TRUE(saved);
}

TEST(ExportMemory, StoredSkinRetouchRequiresAllFourPlanesUnderPressure) {
  constexpr Extent2D size{6000, 4000};
  const Recipe       recipe{.name = "Portrait", .retouch = true};
  const auto         trace = ExportTrace(size, recipe, {}, kIndependent);
  Bytes              total = 0;
  for (const auto& event : trace.events)
    if (event.plane && event.plane->owner.starts_with("Skin ")) total += event.plane->bytes;
  ASSERT_EQ(total, 4ULL * size.width * size.height * 3 * sizeof(float));
  const auto refused = Simulate(trace, {2, 16}, true);
  EXPECT_EQ(refused.status, DeviceLimit) << refused.reason;
  EXPECT_TRUE(refused.actions.empty());
  const auto roomy = Simulate(trace, {8, 32}, true);
  ASSERT_EQ(roomy.status, Fits) << roomy.reason;
  EXPECT_GE(roomy.peak.planned.bytes, total);
  EXPECT_EQ(roomy.peak.swap.bytes, 0u);
  std::cout << "Retouch simulation peak=" << roomy.peak.planned.bytes << " refused at "
            << refused.stage << " / " << refused.owner << ": " << refused.reason << '\n';
}

TEST(ExportMemory, SameStepRestoreCanPrecedeLazyDestinationAllocation) {
  const Recipe    recipe{.name = "Parallel", .branches = Branching::ParallelPair};
  InputMemoryPlan trace;
  ExportCache     cache;
  const auto      plan = SelectExportMemory(cache, [&](RenderAllocationMode mode) {
    trace = ExportTrace({8256, 5504}, recipe, {}, {.mode = mode});
    return Simulate(trace, {6, 8}, true);
  });
  ASSERT_EQ(plan.mode, RenderAllocationMode::Independent);
  ASSERT_EQ(plan.status, UsesSwap) << plan.reason;
  EXPECT_LT(plan.peak.swap.bytes, kGiB);
  EXPECT_EQ(plan.peak.bytes_out, plan.peak.bytes_in);
  EXPECT_EQ(plan.peak.swap.bytes, RoundUp(8256ULL * 5504 * 16, 256));
  bool ordered = false;
  for (const auto& a : plan.actions) {
    const auto& e = trace.events.at(a.before);
    std::cout << "move " << static_cast<int>(a.move) << " range " << a.range << " event "
              << a.before << " step " << e.step.value() << " " << e.stage << '\n';
    if (a.move != RenderMove::Reacquire) continue;
    EXPECT_EQ(e.action, InputAction::Reuse);
    const auto release = std::ranges::find_if(plan.actions, [&](const auto& b) {
      return b.move == RenderMove::ReleaseIdle && b.range == a.range && b.before < a.before &&
             trace.events.at(b.before).step == e.step;
    });
    if (release == plan.actions.end()) continue;
    for (const auto& b : plan.actions) {
      if (b.before == release->before && b.move == RenderMove::Restore && b.range != a.range)
        ordered = true;
    }
  }
  EXPECT_TRUE(ordered);
}

TEST(ExportMemory, RetainedScratchBlocksSerialSharpenAfterTheProviderReturns) {
  for (int tile : {0, 1536}) {
    SCOPED_TRACE(tile);
    const auto trace = SerialSharp(tile);
    const auto plan  = Simulate(trace, kLaptop, true, {}, false, true);
    ASSERT_EQ(plan.status, DeviceLimit);
    EXPECT_EQ(plan.evidence, PlacementEvidence::MandatorySet);
    EXPECT_EQ(plan.stage, tile ? "Sharpen" : "PrimaryColorGrade");
    EXPECT_EQ(plan.owner, tile ? "Sharpen rows" : "Scene member");
    EXPECT_GT(plan.deficit, 0u);
    const auto peak = plan.peak.without_swap;
    EXPECT_EQ(trace.events.at(peak.event).stage, "Sharpen");
    EXPECT_EQ(plan.event == peak.event, tile != 0);
    EXPECT_LE(plan.event, peak.event);
    const auto owners = PeakOwners(trace, plan);
    for (auto name :
         {"Scene member", "Post work", "Display", "Sharpen rows", "Highlight reconstruction"})
      EXPECT_EQ(owners.count(name), 1u) << name;
    for (auto name : {"Bayer codes", "LMMSE differences", "Red", "Green", "Blue"})
      EXPECT_EQ(owners.count(name), tile ? 0u : 1u) << name;
    EXPECT_FALSE(owners.contains("UtNet2 session"));
  }
}

TEST(ExportMemory, SerialSharpenFitsReducedEightGiBWithAndWithoutDenoise) {
  for (int tile : {0, 1536}) {
    SCOPED_TRACE(tile);
    InputMemoryPlan trace;
    bool            released = false;
    ExportCache     cache;
    if (tile) cache.release = [&] { released = true; };
    const auto plan = SelectExportMemory(cache, [&](RenderAllocationMode mode) {
      trace = SerialSharp(tile, {mode, released});
      return Simulate(trace, kLaptop, true, {}, false, true);
    });
    EXPECT_EQ(released, tile != 0);
    ASSERT_EQ(plan.mode, RenderAllocationMode::Independent);
    ASSERT_EQ(plan.status, Fits) << plan.reason;
    EXPECT_EQ(plan.evidence, PlacementEvidence::Replayed);
    EXPECT_TRUE(plan.actions.empty());
    EXPECT_EQ(plan.peak.bytes_out, 0u);
    EXPECT_EQ(plan.peak.planned.bytes, trace.events.at(trace.device_peak).held.device);
    EXPECT_TRUE(trace.banded_upload_bound && trace.banded_download_bound);
    const auto owners = PeakOwners(trace, plan);
    EXPECT_FALSE(owners.contains("Highlight reconstruction"));
    for (auto name : {"Scene member", "Post work", "Display", "Sharpen rows"})
      EXPECT_EQ(owners.count(name), 1u) << name;
  }
}

/// Vary one physical limit at a time. A larger swap cap cannot replace the mandatory
/// device set or the ordinary RAM required for upload, inference and readback.
TEST(ExportMemory, SmallerAdaptersDistinguishSerialDeviceAndHostLimits) {
  const auto run = [](Extent2D size, Machine pc, int tile, RenderPlacement expected) {
    SCOPED_TRACE(::testing::Message()
                 << size.width << " " << pc.vram << "/" << pc.ram << " tile " << tile);
    const Recipe recipe{.name = "SerialSharp", .tile = tile, .serial = 8, .output_sharpen = true};
    for (const auto cap : {Bytes{0}, 4 * kGiB}) {
      bool        released = false;
      ExportCache cache;
      if (tile) cache.release = [&] { released = true; };
      const auto plan = SelectExportMemory(cache, [&](RenderAllocationMode mode) {
        return Simulate(ExportTrace(size, recipe, {}, {mode, released}), pc, true, cap);
      });
      EXPECT_EQ(plan.status, expected) << plan.stage << " " << plan.reason;
      EXPECT_TRUE(plan.actions.empty());
      if (expected == Fits) {
        EXPECT_EQ(plan.evidence, PlacementEvidence::Replayed);
        EXPECT_EQ(plan.peak.swap.bytes, 0u);
      } else {
        EXPECT_GT(plan.deficit, 0u);
        EXPECT_FALSE(plan.owner.empty());
        if (expected == HostLimit) {
          EXPECT_EQ(plan.stage, pc.ram == 8 ? "Download" : "Sensor upload");
          if (pc.ram == 8) EXPECT_LT(plan.deficit, 16 * kMiB);
        }
      }
      std::cout << "SerialSharp " << size.width << " " << pc.vram << "/" << pc.ram
                << " tile=" << tile << " cap=" << MiB(cap) << " " << Status(plan.status)
                << " device=" << MiB(plan.peak.planned.bytes)
                << " host=" << MiB(plan.peak.host.bytes) << " stage=" << plan.stage
                << " deficit=" << MiB(plan.deficit) << '\n';
    }
  };
  for (int tile : {0, 1536}) {
    run(kLargeSensor, {6, 32}, tile, DeviceLimit);
    run({9504, 6336}, {6, 32}, tile, Fits);
    run({9504, 6336}, {4, 32}, tile, DeviceLimit);
    run({6000, 4000}, {4, 8}, tile, tile ? HostLimit : Fits);
  }
  run({6000, 4000}, {4, 16}, 1536, Fits);
  run(kLargeSensor, {8, 16}, 1536, HostLimit);
}

TEST(ExportMemory, ParallelMixKeepsEveryInputUntilItsFinalRead) {
  auto trace = ExportTrace(kLargeSensor, {.name = "Parallel", .branches = Branching::ParallelPair},
                           {}, kIndependent);
  const auto plan = Simulate(trace, kLaptop, true, {}, false, true);
  ASSERT_EQ(plan.status, DeviceLimit);
  EXPECT_EQ(plan.evidence, PlacementEvidence::MandatorySet);
  EXPECT_EQ(plan.stage, "GradeMix");
  EXPECT_EQ(plan.owner, "Scene member");
  EXPECT_GT(plan.deficit, 0u);
  const auto& blocked = trace.events.at(plan.event);
  ASSERT_TRUE(blocked.step && blocked.range);
  std::set<std::size_t> inputs;
  for (const auto& e : trace.events) {
    if (e.step == blocked.step && e.action == InputAction::Read && e.value)
      inputs.insert(trace.ranges.at(e.range.value()).backing);
  }
  EXPECT_EQ(inputs.size(), 3u);
  EXPECT_FALSE(inputs.contains(trace.ranges.at(*blocked.range).backing));
  const auto owners = PeakOwners(trace, plan);
  EXPECT_EQ(owners.count("Adjusted Grade"), 2u);
  EXPECT_EQ(owners.count("Contribution"), 2u);

  // The refusal precedes the final merge. Check both contributions and the base
  // through the merge, including the allocation of the distinct destination.
  std::set<std::size_t> readers;
  std::set<std::size_t> live;
  bool                  wrote = false;
  for (const auto& e : trace.events) {
    if (!e.range) continue;
    const auto backing = trace.ranges.at(*e.range).backing;
    if (e.action == InputAction::Acquire) live.insert(backing);
    if (e.action == InputAction::Release) live.erase(backing);
    if (e.stage != "ParallelMix") continue;
    if (e.action == InputAction::Read && e.value) {
      EXPECT_TRUE(live.contains(backing));
      EXPECT_TRUE(readers.insert(backing).second);
    }
    if (e.action == InputAction::Bind && e.member) {
      ASSERT_EQ(readers.size(), 3u);
      EXPECT_FALSE(readers.contains(backing));
      for (auto id : readers) EXPECT_TRUE(live.contains(id));
      wrote = true;
    }
  }
  EXPECT_TRUE(wrote);
  const auto roomy = Simulate(trace, {16, 32}, true);
  EXPECT_EQ(roomy.status, Fits);
  EXPECT_TRUE(roomy.actions.empty());
}

TEST(ExportMemory, LongerExposureChainsReuseTwoSceneBuffers) {
  constexpr Extent2D size{9504, 6336};
  for (int count : {2, 8, 16}) {
    SCOPED_TRACE(count);
    auto        trace   = ExportTrace(size, {.name = "Serial", .serial = count}, {});
    std::size_t members = 0;
    for (const auto& event : trace.events) members = std::max(members, event.scene_members);
    EXPECT_EQ(members, 2u);
    const auto queued = Simulate(trace, {8, 32}, true);
    EXPECT_EQ(queued.status, Fits);
    EXPECT_TRUE(queued.actions.empty());
    trace = ExportTrace(size, {.name = "Serial", .serial = count}, {}, kIndependent);
    std::set<std::size_t> slots;
    for (const auto& e : trace.events)
      if (e.action == InputAction::Bind && e.member)
        slots.insert(trace.ranges.at(e.range.value()).backing);
    EXPECT_EQ(slots.size(), 2u);
    const auto independent = Simulate(trace, {8, 32}, true);
    EXPECT_EQ(independent.status, Fits);
    EXPECT_TRUE(independent.actions.empty());
  }
}

TEST(ExportMemory, SixtyMegapixelsFitEightGiBWithFilmOrDenoisedSerialGradesAndSharpening) {
  constexpr Extent2D size{9504, 6336};
  constexpr Machine  pc{8, 32};
  const auto         film = ExportTrace(size, {.name = "Film", .film = true}, {});
  EXPECT_EQ(Simulate(film, pc, true).status, Fits);
  auto serial = ExportTrace(
      size, {.name = "SerialSharp", .tile = 1536, .serial = 8, .output_sharpen = true}, {});
  ExportCache cache{[&] {
    serial = ExportTrace(size,
                         {.name = "SerialSharp", .tile = 1536, .serial = 8, .output_sharpen = true},
                         {}, kReleased);
  }};
  const auto  plan = PlanWithKeptMemory(cache, [&] { return Simulate(serial, pc, true); });
  EXPECT_EQ(plan.status, Fits) << plan.reason;
}

TEST(ExportMemory, ReleasingTheCompletedModelLeavesRoomForTheMaskedMixer) {
  auto              trace = ExportTrace({8256, 5504}, FilmMixer(1536), {});
  constexpr Machine pc{8, 16};
  const auto        held = Simulate(trace, pc, true, 4 * kGiB);
  EXPECT_EQ(held.status, DeviceLimit);
  EXPECT_GT(held.deficit, 0u);
  trace               = ExportTrace({8256, 5504}, FilmMixer(1536), {}, kReleased);
  const auto released = Simulate(trace, pc, true, kGiB);
  ASSERT_EQ(released.status, UsesSwap) << released.reason;
  EXPECT_GT(released.peak.bytes_out, 0u);
  EXPECT_LT(released.peak.swap.bytes, kGiB);
  // Even after release, the inference itself must fit before the first tile runs.
  const auto small = Simulate(trace, {3, 16}, true);
  EXPECT_EQ(small.status, DeviceLimit);
  EXPECT_EQ(small.stage, "AI Denoise");
}

TEST(ExportMemory, FirstExportRechecksTheHeapAfterReturningOnlyTheModel) {
  vulkan::test::SimulatedAdapter gpu;
  gpu.limits.heaps[0]         = {8 * kGiB, 7 * kGiB, 0};
  const auto      model_bytes = nn::UtNet2Spec::kDirectMlTileMemory.front().device_bytes;
  auto            model       = gpu.Grow(model_bytes);
  ExportCache     cache{[&] { model.reset(); }};
  InputMemoryPlan trace;
  constexpr auto  image = 5 * kGiB;
  trace.ranges.push_back({"Frame", {InputStorage::Buffer, image}, {image, 256, 1}, image, 0});
  trace.events.push_back({.stage = "Develop", .action = InputAction::Acquire, .range = 0});
  int        inspections = 0;
  const auto inspect     = [&] {
    ++inspections;
    const std::array heaps{gpu.manager.Inspect(0)};
    return PlanRenderMemory({.trace = trace, .heaps = heaps, .resolve = [](const InputRange& r) {
                               return RenderBacking{.heap = 0, .growth = r.capacity};
                             }});
  };
  ASSERT_EQ(inspect().status, DeviceLimit);
  inspections = 0;
  ASSERT_EQ(cache.KeptMemoryBytes(), 0u);
  const auto plan = PlanWithKeptMemory(cache, inspect);
  EXPECT_EQ(plan.status, Fits) << plan.reason;
  EXPECT_EQ(inspections, 2);
  EXPECT_FALSE(cache.KeepsMemoryOutsideTheDevice());
  EXPECT_EQ(gpu.manager.Inspect(0).committed, 0u);
}

TEST(ExportMemory, RoomForTheNextPhotoKeepsTheSessionUntilTheBudgetDrops) {
  const auto  trace       = ExportTrace({8256, 5504}, FilmMixer(1536), {});
  auto        large       = ExportTrace({11648, 8736}, FilmMixer(1536), {});
  int         releases    = 0;
  int         inspections = 0;
  ExportCache cache{[&] {
    ++releases;
    large = ExportTrace(kLargeSensor, FilmMixer(1536), {}, kReleased);
  }};
  const auto  plan = PlanWithKeptMemory(cache, [&] {
    ++inspections;
    return Simulate(trace, {16, 32}, true);
  });
  EXPECT_EQ(plan.status, Fits);
  EXPECT_EQ(inspections, 1);
  EXPECT_TRUE(cache.KeepsMemoryOutsideTheDevice());
  EXPECT_EQ(releases, 0);

  // Even after the model is gone the mandatory set for this photo is too large.
  inspections        = 0;
  const auto blocked = PlanWithKeptMemory(cache, [&] {
    ++inspections;
    return Simulate(large, {8, 32}, true);
  });
  EXPECT_EQ(blocked.status, DeviceLimit);
  EXPECT_GT(blocked.deficit, 0u);
  EXPECT_EQ(inspections, 2);
  EXPECT_EQ(releases, 1);
  EXPECT_FALSE(cache.KeepsMemoryOutsideTheDevice());
}

TEST(ExportMemory, APlanThatWouldSwapCanFitAfterTheModelIsReleased) {
  auto              trace = ExportTrace({9504, 6336}, FilmMixer(1536), {});
  constexpr Machine pc{12, 32};
  ASSERT_EQ(Simulate(trace, pc, true).status, UsesSwap);
  ExportCache cache{[&] { trace = ExportTrace({9504, 6336}, FilmMixer(1536), {}, kReleased); }};
  const auto  plan = PlanWithKeptMemory(cache, [&] { return Simulate(trace, pc, true); });
  EXPECT_EQ(plan.status, Fits);
  EXPECT_EQ(plan.peak.swap.bytes, 0u);
  EXPECT_FALSE(cache.KeepsMemoryOutsideTheDevice());
}

TEST(ExportMemory, ReleasingIdleBlocksInvalidatesThePreviousReusePlan) {
  ExportCache cache{{}, 2 * kMiB};
  int         inspections = 0;
  const auto  plan        = PlanWithKeptMemory(cache, [&] {
    ++inspections;
    RenderMemoryPlan result;
    result.status = Fits;
    if (cache.KeptMemoryBytes()) result.actions.push_back({0, 0, RenderMove::ReleaseIdle, {}});
    return result;
  });
  EXPECT_EQ(inspections, 2);
  EXPECT_EQ(cache.KeptMemoryBytes(), 0u);
  EXPECT_TRUE(plan.actions.empty());
}

TEST(ExportMemory, MissingMemoryRequirementsDoNotEvictTheModel) {
  auto  trace                  = SerialSharp(0);
  auto& first                  = trace.ranges.at(trace.ap1);
  first.requirements.alignment = 0;
  vulkan::test::SimulatedAdapter gpu;
  const std::array               heaps{gpu.manager.Inspect(0)};
  const RenderMemoryRequest      request{
      trace, heaps, [](const InputRange& r) { return RenderBacking{0, r.capacity}; }};
  ExportCache cache{[] { FAIL() << "Inspection evicted the provider"; }, 2 * kMiB};
  int         inspections = 0;
  const auto  plan        = SelectExportMemory(cache, [&](RenderAllocationMode mode) {
    ++inspections;
    EXPECT_EQ(mode, RenderAllocationMode::QueueReuse);
    return PlanRenderMemory(request);
  });
  EXPECT_EQ(plan.status, Unresolved);
  EXPECT_EQ(plan.owner, first.owner);
  EXPECT_EQ(plan.reason, "Missing allocation size or alignment");
  EXPECT_TRUE(plan.actions.empty());
  EXPECT_EQ(inspections, 1);
  EXPECT_TRUE(cache.KeepsMemoryOutsideTheDevice());
  EXPECT_EQ(cache.KeptMemoryBytes(), 2 * kMiB);
}

TEST(ExportMemory, RaisingTheSwapCapHelpsOnlyWhenNormalHostAllocationsFit) {
  const auto mixer =
      ExportTrace({8256, 5504}, {.name = "Mixer", .branches = Branching::NestedMixers}, {});
  constexpr Machine pc{8, 8};
  EXPECT_EQ(Simulate(mixer, pc, true).status, SwapLimit);
  EXPECT_EQ(Simulate(mixer, pc, true, 1792 * kMiB).status, UsesSwap);
  const auto denoised = ExportTrace({8256, 5504}, FilmMixer(1536), {}, kReleased);
  EXPECT_EQ(Simulate(denoised, pc, true, 4 * kGiB).status, HostLimit);
}

TEST(ExportMemory, UnifiedMemoryDoesNotGainCapacityByMovingPixelsToRam) {
  const auto trace =
      ExportTrace({8256, 5504}, {.name = "Mixer", .branches = Branching::NestedMixers}, {});
  for (Machine pc : {Machine{4, 8}, Machine{16, 32}}) {
    const auto disabled = Simulate(trace, pc, true, 0, true);
    const auto enabled  = Simulate(trace, pc, true, 8 * kGiB, true);
    EXPECT_EQ(disabled.status, enabled.status);
    EXPECT_EQ(enabled.peak.swap.bytes, 0u);
    if (pc.vram == 16)
      EXPECT_EQ(enabled.status, Fits);
    else
      EXPECT_TRUE(enabled.status == DeviceLimit || enabled.status == HostLimit);
  }
}

}  // namespace
}  // namespace altraw
