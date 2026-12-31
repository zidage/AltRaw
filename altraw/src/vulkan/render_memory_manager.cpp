//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "vulkan/render_memory_manager.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "utils/logging/log.hpp"
#include "vulkan/render_swap_limit.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>

#include "vulkan/macos_host_memory.hpp"
#else
#include <fstream>
#endif

namespace altraw::vulkan {
namespace {

constexpr uint64_t kMax = (std::numeric_limits<uint64_t>::max)();

auto               Remaining(uint64_t capacity, uint64_t used) noexcept -> uint64_t {
  return capacity - (std::min)(capacity, used);
}

auto Add(uint64_t& total, uint64_t bytes) -> bool {
  if (bytes > kMax - total) return false;
  total += bytes;
  return true;
}

/// Keep the kernel counters with this measurement so a refusal never samples RAM twice.
struct LiveBudget {
  RenderMemoryBudget limits;
#if defined(__APPLE__)
  vm_statistics64_data_t pages{};
#endif
};

/// Available physical memory excludes the page file.
void ReadHost(LiveBudget& sample) {
  auto& host = sample.limits.host;
#if defined(_WIN32)
  MEMORYSTATUSEX status{};
  status.dwLength = sizeof(status);
  if (GlobalMemoryStatusEx(&status)) {
    host.physical  = status.ullTotalPhys;
    host.available = status.ullAvailPhys;
  }
#elif defined(__APPLE__)
  size_t                 size = sizeof(host.physical);
  auto&                  stats = sample.pages;
  mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
  const auto             port  = mach_host_self();
  const auto             result =
      host_statistics64(port, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&stats), &count);
  mach_port_deallocate(mach_task_self(), port);
  if (result == KERN_SUCCESS && count == HOST_VM_INFO64_COUNT &&
      sysctlbyname("hw.memsize", &host.physical, &size, nullptr, 0) == 0) {
    host.available =
        MacAvailableBytes(host.physical, vm_page_size, stats.free_count, stats.speculative_count,
                          stats.external_page_count, stats.purgeable_count);
  }
#else
  std::ifstream info("/proc/meminfo");
  std::string   key, unit;
  uint64_t      kib = 0;
  while (info >> key >> kib >> unit) {
    if (unit != "kB" || kib > kMax / 1024) break;
    if (key == "MemTotal:") host.physical = kib * 1024;
    if (key == "MemAvailable:") {
      host.available = kib * 1024;
      break;
    }
  }
#endif
}

/// VMA can substitute a percentage for a missing driver budget. Admission needs raw evidence.
auto ReadDevice(VkPhysicalDevice device, bool unified) -> LiveBudget {
  VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
  VkPhysicalDeviceMemoryProperties2 properties{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &budget};
  vkGetPhysicalDeviceMemoryProperties2(device, &properties);
  LiveBudget sample;
  ReadHost(sample);
  auto& result       = sample.limits;
  result.unified     = unified;
  const auto& memory = properties.memoryProperties;
  for (uint32_t i = 0; i < memory.memoryHeapCount; ++i) {
    const auto& heap = memory.memoryHeaps[i];
    auto&       out  = result.heaps[i];
    out.size         = heap.size;
    if (budget.heapBudget[i]) out.budget = budget.heapBudget[i];
    out.usage      = budget.heapUsage[i];
    out.shares_ram = unified || !(heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT);
  }
  return sample;
}

/// A claim keeps the usage outside already covered blocks at admission. A new block protects
/// that base until a sample includes the growth, even when the driver reports it in parts.
struct Growth {
  uint64_t bytes = 0;
  uint64_t base  = 0;
};

struct Commitments {
  uint64_t pending       = 0;
  uint64_t held          = 0;
  uint64_t minimum_usage = 0;
  uint64_t observed_base = 0;

  auto     Reconcile(uint64_t reported) -> uint64_t {
    observed_base = Remaining(reported, held);
    if (reported >= minimum_usage) minimum_usage = 0;
    return (std::max)({reported, held, minimum_usage});
  }

  void Reserve(Growth& growth, uint64_t usage) {
    growth.base = Remaining(usage, held);
    pending += growth.bytes;
  }

  void Commit(const Growth& growth) {
    if (!growth.bytes) return;
    pending -= growth.bytes;
    held += growth.bytes;
    // A later observation may confirm a release before this claim commits. A higher reading
    // may already include this acquisition. Keep earlier unreported growth protected in either
    // case.
    const auto outside = (std::min)(growth.base, observed_base);
    const auto base    = (std::max)(Remaining(minimum_usage, held - growth.bytes), outside);
    minimum_usage      = base > kMax - held ? kMax : base + held;
  }

  void Release(uint64_t bytes, bool committed) {
    if (!committed) {
      pending -= bytes;
    } else {
      held -= bytes;
      minimum_usage = held ? Remaining(minimum_usage, bytes) : 0;
    }
  }
};

struct Capacity {
  uint64_t usage    = 0;
  uint64_t free     = 0;
  uint64_t headroom = 0;
};

void TraceHost(const LiveBudget& sample, const Capacity& ram, uint64_t held, uint64_t pending,
               uint64_t requested) {
  static const bool enabled = [] {
#if defined(_WIN32)
    wchar_t value[2]{};
    return GetEnvironmentVariableW(L"ALCEDO_TRACE_HOST_MEMORY", value, 2) == 1 && value[0] == L'1';
#else
    const auto* value = std::getenv("ALCEDO_TRACE_HOST_MEMORY");
    return value && std::string_view(value) == "1";
#endif
  }();
  if (!enabled) return;
  const auto& host = sample.limits.host;
  ALCEDO_LOG_INFO(Gpu) << "RAM " << (requested ? "refusal" : "inspection")
                       << " physical=" << host.physical << " available=" << *host.available
                       << " reserve=" << host.reserve << " usage=" << ram.usage << " held=" << held
                       << " pending=" << pending
#if defined(__APPLE__)
                       << " page_size=" << vm_page_size << " free=" << sample.pages.free_count
                       << " speculative=" << sample.pages.speculative_count
                       << " inactive=" << sample.pages.inactive_count
                       << " external=" << sample.pages.external_page_count
                       << " purgeable=" << sample.pages.purgeable_count
#endif
                       << " requested=" << requested << " headroom=" << ram.headroom;
}

auto Measure(Commitments& charges, uint64_t limit, uint64_t reported) -> Capacity {
  const auto usage = charges.Reconcile(reported);
  const auto free  = Remaining(limit, usage);
  return {usage, free, Remaining(free, charges.pending)};
}

}  // namespace

auto RenderHeapBudget::Limit() const noexcept -> uint64_t {
  return Remaining((std::min)(size, budget.value_or(0)), reserve);
}

struct RenderMemoryManager::Host {
  std::mutex                mutex;
  std::optional<uint64_t>   swap_cap;
  Commitments               ram;
  Commitments               swap;
  std::vector<const Block*> pending;

  auto                      MeasureRam(const RenderHostBudget& host) -> std::optional<Capacity> {
    if (!host.physical || !host.available || *host.available > host.physical) return {};
    return Measure(ram, Remaining(host.physical, host.reserve), host.physical - *host.available);
  }

  auto SwapCapacity(const RenderMemoryBudget& limits) const -> uint64_t {
    if (limits.unified) return 0;
    return Remaining(swap_cap.value_or((std::min)(uint64_t{4} << 30, limits.host.physical / 8)),
                     swap.held);
  }
};

auto SwapLimit(RenderMemoryManager::Host& host) -> std::optional<std::uint64_t> {
  std::lock_guard lock(host.mutex);
  return host.swap_cap;
}

void SetSwapLimit(RenderMemoryManager::Host& host, std::optional<std::uint64_t> bytes) {
  std::lock_guard lock(host.mutex);
  host.swap_cap = bytes;
}

struct RenderMemoryManager::Adapter {
  std::shared_ptr<Host>                        host;
  std::array<Commitments, VK_MAX_MEMORY_HEAPS> heaps{};
  std::array<uint64_t, VK_MAX_MEMORY_HEAPS>    external{};
  VkPhysicalDevice                             device     = VK_NULL_HANDLE;
  VmaAllocator                                 allocator  = VK_NULL_HANDLE;
  bool                                         unified    = false;
  uint32_t                                     local_heap = 0;
  uint64_t                                     local_size = 0;
  std::atomic<uint32_t>                        frame{0};
  const RenderMemoryBudget*                    simulation = nullptr;

  explicit Adapter(std::shared_ptr<Host> shared) : host(std::move(shared)) {
    if (!host) throw std::invalid_argument("Render memory requires a shared host");
  }

  auto MeasureHeap(const RenderMemoryBudget& limits, uint32_t index) -> std::optional<Capacity> {
    if (index >= heaps.size()) return {};
    const auto& heap = limits.heaps[index];
    if (!heap.size || !heap.budget || !heap.usage) return {};
    // A sidecar can reduce our driver budget. Apply its charge only to the independent
    // all-client ceiling so that a reduced process budget never pays for the model twice.
    const auto ceiling = Remaining(Remaining(heap.size, heap.reserve), external[index]);
    return Measure(heaps[index], (std::min)(heap.Limit(), ceiling), *heap.usage);
  }
};

struct RenderMemoryManager::Block {
  std::shared_ptr<Adapter>                adapter;
  std::string                             owner;
  std::array<Growth, VK_MAX_MEMORY_HEAPS> heaps{};
  Growth                                  ram;
  Growth                                  swap;
  bool                                    registered = false;
  bool                                    committed  = false;
  bool                                    external   = false;

  /// Accumulate physical backing, including both constraints on host-visible staging.
  auto Include(const RenderMemoryDemand& demand, const RenderMemoryBudget& limits) -> bool {
    if (!demand.bytes || !demand.count || *demand.bytes > kMax / demand.count) return false;
    const uint64_t bytes = *demand.bytes * demand.count;
    bool           host  = demand.host != HostUse::None;
    if (demand.heap) {
      const auto i = *demand.heap;
      if (i >= heaps.size() || !Add(heaps[i].bytes, bytes)) return false;
      host = host || limits.unified || limits.heaps[i].shares_ram;
    } else if (!host) {
      return false;
    }
    if (host && !Add(ram.bytes, bytes)) return false;
    return demand.host != HostUse::Swap || Add(swap.bytes, bytes);
  }

  /// Only a confirmed release of the last reference returns physical capacity.
  ~Block() {
    if (!registered) return;
    auto&           host = *adapter->host;
    std::lock_guard lock(host.mutex);
    if (!committed) std::erase(host.pending, this);
    for (size_t i = 0; i < heaps.size(); ++i) {
      if (external)
        adapter->external[i] -= heaps[i].bytes;
      else
        adapter->heaps[i].Release(heaps[i].bytes, committed);
    }
    host.ram.Release(ram.bytes, committed);
    host.swap.Release(swap.bytes, committed);
  }
};

auto RenderMemoryManager::CreateHost(std::optional<uint64_t> swap_cap) -> std::shared_ptr<Host> {
  auto host      = std::make_shared<Host>();
  host->swap_cap = swap_cap;
  return host;
}

RenderMemoryManager::RenderMemoryManager(std::shared_ptr<Host> host, VkPhysicalDevice device,
                                         VmaAllocator allocator, bool unified)
    : adapter_(std::make_shared<Adapter>(std::move(host))) {
  auto& a                                        = *adapter_;
  a.device                                       = device;
  a.allocator                                    = allocator;
  a.unified                                      = unified;
  const VkPhysicalDeviceMemoryProperties* memory = nullptr;
  VkPhysicalDeviceMemoryProperties        properties{};
  if (allocator)
    vmaGetMemoryProperties(allocator, &memory);
  else {
    vkGetPhysicalDeviceMemoryProperties(device, &properties);
    memory = &properties;
  }
  for (uint32_t i = 0; i < memory->memoryHeapCount; ++i) {
    const auto& heap = memory->memoryHeaps[i];
    if ((heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && heap.size > a.local_size) {
      a.local_heap = i;
      a.local_size = heap.size;
    }
  }
  if (!a.local_size) throw std::logic_error("The pipeline device has no device-local heap");
}

RenderMemoryManager::RenderMemoryManager(std::shared_ptr<Host>     host,
                                         const RenderMemoryBudget& measurements)
    : adapter_(std::make_shared<Adapter>(std::move(host))) {
  adapter_->simulation = &measurements;
}

auto RenderMemoryManager::DeviceLocalBudget() const noexcept -> RenderHeapBudget {
  auto& a = *adapter_;
  if (a.simulation) return a.simulation->heaps[a.local_heap];
  if (!a.allocator) return ReadDevice(a.device, a.unified).limits.heaps[a.local_heap];
  vmaSetCurrentFrameIndex(a.allocator, a.frame.fetch_add(1, std::memory_order_relaxed) + 1);
  std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> budgets{};
  vmaGetHeapBudgets(a.allocator, budgets.data());
  const auto& budget = budgets[a.local_heap];
  return {.size            = a.local_size,
          .budget          = budget.budget,
          .usage           = budget.usage,
          .shares_ram      = a.unified,
          .allocator_bytes = budget.statistics.allocationBytes,
          .block_bytes     = budget.statistics.blockBytes};
}

RenderMemoryManager::Reservation::Reservation(std::shared_ptr<Block> block)
    : block_(std::move(block)) {}

auto RenderMemoryManager::Reservation::Commit() -> Allocation {
  if (!block_) return {};
  auto&           block = *block_;
  auto&           host  = *block.adapter->host;
  std::lock_guard lock(host.mutex);
  for (size_t i = 0; i < block.heaps.size(); ++i) {
    block.adapter->heaps[i].Commit(block.heaps[i]);
  }
  host.ram.Commit(block.ram);
  host.swap.Commit(block.swap);
  std::erase(host.pending, &block);
  block.committed = true;
  return std::move(block_);
}

auto RenderMemoryManager::LocalHeap() const -> uint32_t { return adapter_->local_heap; }
auto RenderMemoryManager::SharedHost() const -> std::shared_ptr<Host> { return adapter_->host; }

auto RenderMemoryManager::Reservation::CommitExternal() -> Allocation {
  if (!block_) return {};
  auto&           b = *block_;
  auto&           a = *b.adapter;
  std::lock_guard lock(a.host->mutex);
  for (size_t i = 0; i < b.heaps.size(); ++i) {
    a.heaps[i].Release(b.heaps[i].bytes, false);
    a.external[i] += b.heaps[i].bytes;
  }
  a.host->ram.Commit(b.ram);
  a.host->swap.Commit(b.swap);
  std::erase(a.host->pending, &b);
  b.external = b.committed = true;
  return std::move(block_);
}

auto RenderMemoryManager::Result::Diagnostic() const -> std::string {
  const std::string cause = status == MemoryStatus::Busy          ? "Busy with " + holder
                            : status == MemoryStatus::HostLimit   ? "HostLimit"
                            : status == MemoryStatus::SwapLimit   ? "SwapLimit"
                            : status == MemoryStatus::DeviceLimit ? "DeviceLimit"
                                                                  : "Unresolved";
  return "Render placement refused at " + owner + ": " + cause +
         (heap ? " on heap " + std::to_string(*heap) : "") + ", deficit " +
         std::to_string(deficit) + " bytes";
}

auto RenderMemoryManager::ReserveLocal(std::string owner, uint64_t device_bytes,
                                       uint64_t host_bytes) -> Reservation {
  const std::array ranges{RenderMemoryDemand{LocalHeap(), device_bytes},
                          RenderMemoryDemand{{}, host_bytes, 1, HostUse::Normal}};
  auto             result = TryReserve(std::move(owner), ranges);
  if (!result.reservation) throw std::runtime_error(result.Diagnostic());
  return std::move(result.reservation);
}

auto RenderMemoryManager::InspectDeviceLocal() const -> RenderMemoryUsage {
  return Inspect(adapter_->local_heap);
}

auto RenderMemoryManager::Inspect(uint32_t heap) const -> RenderMemoryUsage {
  auto&              a    = *adapter_;
  auto&              host = *a.host;
  std::unique_lock   lock(host.mutex);
  LiveBudget         live;
  if (!a.simulation) live = ReadDevice(a.device, a.unified);
  const auto&       limits = a.simulation ? *a.simulation : live.limits;
  RenderMemoryUsage result;
  if (heap < a.heaps.size()) {
    result.heap      = limits.heaps[heap];
    result.external  = a.external[heap];
    result.committed = a.heaps[heap].held;
    result.pending   = a.heaps[heap].pending;
    if (const auto capacity = a.MeasureHeap(limits, heap)) {
      result.heap_without_pending = capacity->free;
      result.reconciled = capacity->usage;
      result.headroom   = capacity->headroom;
    }
  }
  result.configured_swap = host.swap_cap;
  result.swap_policy     = limits.unified ? 0 : host.SwapCapacity(limits) + host.swap.held;
  result.unified      = limits.unified;
  result.held_host    = host.ram.held;
  result.pending_host = host.ram.pending;
  result.held_swap    = host.swap.held;
  result.pending_swap = host.swap.pending;
  const auto ram         = host.MeasureRam(limits.host);
  if (ram) {
    result.host_without_pending = ram->free;
    result.swap_without_pending = (std::min)(ram->free, host.SwapCapacity(limits));
    result.host_headroom = ram->headroom;
    result.swap_headroom =
        (std::min)(ram->headroom, Remaining(host.SwapCapacity(limits), host.swap.pending));
  }
  for (const auto* block : host.pending) {
    if (result.heap_holder.empty() && block->adapter == adapter_ && heap < a.heaps.size() &&
        block->heaps[heap].bytes)
      result.heap_holder = block->owner;
    if (result.host_holder.empty() && block->ram.bytes) result.host_holder = block->owner;
    if (result.swap_holder.empty() && block->swap.bytes) result.swap_holder = block->owner;
  }
  lock.unlock();
  if (!a.simulation && ram) TraceHost(live, *ram, result.held_host, result.pending_host, 0);
  return result;
}

auto RenderMemoryManager::TryReserve(std::string owner, std::span<const RenderMemoryDemand> demand,
                                     Block* allowance) -> Result {
  return Admit(std::move(owner), demand, allowance, false);
}

auto RenderMemoryManager::RecheckFrame(Reservation& frame, std::string stage,
                                       std::span<const RenderMemoryDemand> demand) -> Result {
  auto result = Admit(std::move(stage), demand, frame.Pending(), true);
  if (result.reservation) frame = std::move(result.reservation);
  return result;
}

auto RenderMemoryManager::Admit(std::string owner, std::span<const RenderMemoryDemand> demand,
                                Block* allowance, bool replace) -> Result {
  Result result{.owner = std::move(owner)};
  if (result.owner.empty() || demand.empty()) return result;
  auto block              = std::make_shared<Block>();
  block->adapter          = adapter_;
  block->owner            = result.owner;
  auto&              a    = *adapter_;
  auto&              host = *a.host;
  std::unique_lock   lock(host.mutex);
  LiveBudget         live;
  if (!a.simulation) live = ReadDevice(a.device, a.unified);
  const auto& limits = a.simulation ? *a.simulation : live.limits;
  for (const auto& range : demand) {
    if (!block->Include(range, limits)) {
      result.heap = range.heap;
      return result;
    }
  }

  // A physical block draws from its own request before competing for extra headroom.
  // No other claimant can see an intermediate counter. Apply the debit only on success.
  const bool draws = allowance && allowance->adapter == adapter_ && !allowance->committed;
  if (replace) {
    if (!draws) return result;
    block->owner = allowance->owner;
  }
  // A busy result requires that the entire request fits without the temporary claims.
  result.status    = MemoryStatus::Fits;
  const auto check = [&](uint64_t bytes, Capacity capacity, MemoryStatus shortage,
                         std::optional<uint32_t> heap = {}) {
    if (bytes <= capacity.headroom) return;
    if (bytes > capacity.free) {
      result.status  = shortage;
      result.heap    = heap;
      result.deficit = bytes - capacity.free;
      result.holder.clear();
      return;
    }
    if (result.status != MemoryStatus::Fits) return;
    result.status  = MemoryStatus::Busy;
    result.heap    = heap;
    result.deficit = bytes - capacity.headroom;
    for (const auto* other : host.pending) {
      if (other == allowance) continue;
      const bool overlaps = heap ? other->adapter == adapter_ && other->heaps[*heap].bytes
                            : shortage == MemoryStatus::SwapLimit ? other->swap.bytes
                                                                  : other->ram.bytes;
      if (overlaps) {
        result.holder = other->owner;
        break;
      }
    }
  };

  std::array<Capacity, VK_MAX_MEMORY_HEAPS> capacity{};
  for (uint32_t i = 0; i < block->heaps.size(); ++i) {
    if (!block->heaps[i].bytes) continue;
    const auto heap = a.MeasureHeap(limits, i);
    if (!heap) return {.owner = result.owner, .heap = i};
    capacity[i] = *heap;
    if (draws)
      capacity[i].headroom = Remaining(heap->free, a.heaps[i].pending - allowance->heaps[i].bytes);
    check(block->heaps[i].bytes, capacity[i], MemoryStatus::DeviceLimit, i);
  }
  auto ram = host.MeasureRam(limits.host);
  if (block->ram.bytes) {
    if (!ram) return {.owner = result.owner};
    if (draws) ram->headroom = Remaining(ram->free, host.ram.pending - allowance->ram.bytes);
    check(block->ram.bytes, *ram, MemoryStatus::HostLimit);
    // A lower limit restricts growth only. A physical allocation can still consume the
    // outstanding part of its own reservation, even if the new limit is zero.
    const auto credit = draws ? allowance->swap.bytes : 0;
    const auto free   = host.SwapCapacity(limits);
    check(block->swap.bytes,
          {.free     = (std::max)(credit, free),
           .headroom = (std::max)(credit, Remaining(free, host.swap.pending - credit))},
          MemoryStatus::SwapLimit);
  }
  if (result.status != MemoryStatus::Fits) {
    if (!a.simulation && result.status == MemoryStatus::HostLimit) {
      const auto held    = host.ram.held;
      const auto pending = host.ram.pending;
      lock.unlock();
      TraceHost(live, *ram, held, pending, block->ram.bytes);
    }
    return result;
  }

  // All potentially throwing operations finish before publishing the first counter.
  host.pending.push_back(block.get());
  if (draws) {
    const auto debit = [replace](Commitments& total, Growth& remaining, uint64_t amount) {
      const auto n = replace ? remaining.bytes : (std::min)(remaining.bytes, amount);
      total.pending -= n;
      remaining.bytes -= n;
    };
    for (size_t i = 0; i < block->heaps.size(); ++i)
      debit(a.heaps[i], allowance->heaps[i], block->heaps[i].bytes);
    debit(host.ram, allowance->ram, block->ram.bytes);
    debit(host.swap, allowance->swap, block->swap.bytes);
  }
  for (size_t i = 0; i < block->heaps.size(); ++i) {
    a.heaps[i].Reserve(block->heaps[i], capacity[i].usage);
  }
  host.ram.Reserve(block->ram, ram ? ram->usage : 0);
  host.swap.Reserve(block->swap, host.swap.held);
  block->registered  = true;
  result.reservation = Reservation(std::move(block));
  return result;
}

}  // namespace altraw::vulkan
