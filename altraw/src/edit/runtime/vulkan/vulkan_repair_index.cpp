//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/vulkan/vulkan_repair_index.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "edit/runtime/result_content_key.hpp"
#include "edit/runtime/vulkan/vulkan_repair_pass.hpp"
#include "edit/runtime/vulkan/vulkan_repair_reads.hpp"

namespace altraw {
namespace {
auto PatchId(const RepairOperation& op) -> GraphValueId {
  return {NodeId{"geometry"}, PortId{"repair." + std::string(op.Id())}};
}

auto Identity(ContentKey input, const RepairRead& read) -> std::uint64_t {
  return ContentHash{}.MixKey(input).MixKey(read.content).Key().hash;
}

/// One head per tile followed by linked records, addressed in words. Zero is the end.
/// Insert in document order so the first covered texel is always the final write.
auto UploadTiles(VulkanRenderDevice& device, const ExecutionPlan& plan,
                 std::span<const VkDeviceAddress> addresses) -> VulkanBackend::Buffer {
  constexpr auto             tile    = ExecutionPlan::kRepairTileSize;
  const auto                 size    = plan.geometry.decoded_extent;
  const auto                 columns = (size.width + tile - 1) / tile;
  std::vector<std::uint32_t> words;
  words.reserve(plan.RepairIndexWords());
  words.resize(columns * ((size.height + tile - 1) / tile));
  for (std::uint32_t i = 0; i < addresses.size(); ++i) {
    const auto r       = plan.repair_reads[i].target;
    const auto address = addresses[i];
    for (int y = r.y / tile; y <= (r.Y1() - 1) / tile; ++y) {
      for (int x = r.x / tile; x <= (r.X1() - 1) / tile; ++x) {
        auto&      head = words[y * columns + x];
        const auto next = std::exchange(head, static_cast<std::uint32_t>(words.size()));
        words.insert(words.end(), {next, i, std::uint32_t(r.x), std::uint32_t(r.y),
                                   std::uint32_t(r.width), std::uint32_t(r.height),
                                   std::uint32_t(address), std::uint32_t(address >> 32)});
      }
    }
  }
  const auto bytes   = std::as_bytes(std::span{words});
  auto&      backend = device.Workspace().Device();
  auto       buffer  = backend.CreateBuffer(bytes.size());
  backend.UploadBufferRange(buffer, 0, bytes, device.CommandContext());
  return buffer;
}
}  // namespace

auto ResidentRepair(VulkanRenderWorkspace& workspace, const RepairOperation& op,
                    const RepairRead& read, ContentKey input) -> bool {
  const auto metadata = workspace.Values().GetMetadata(PatchId(op));
  return metadata && metadata->representation.identity == Identity(input, read);
}

auto BindVulkanRepairs(VulkanRenderDevice& device, const ExecutionPlan& plan,
                       const PreparedRawInput& input, const PipelineDocument& document)
    -> VulkanBackend::Buffer {
  const auto& reads = plan.repair_reads;
  if (reads.empty()) return {};
  auto&      workspace  = device.Workspace();
  auto&      backend    = workspace.Device();
  auto&      cache      = workspace.Values();
  auto&      stats      = device.PassStats();
  const auto before     = backend.BufferCreateCount() + backend.TextureCreateCount();
  const auto key        = HashRepairInput(plan, input, document);
  const auto operations = document.Repairs();
  std::vector<VulkanBackend::Buffer> outputs(reads.size());
  std::vector<VkDeviceAddress>       addresses;
  for (std::size_t i = 0; i < reads.size(); ++i) {
    const auto& read = reads[i];
    const auto& op   = operations[read.operation_index];
    if (ResidentRepair(workspace, op, read, key)) {
      addresses.push_back(cache.Find(PatchId(op))->DeviceAddress());
      ++stats.repair_hits;
    } else {
      outputs[i] =
          backend.CreateCacheBuffer(std::size_t(read.target.width) * read.target.height * 16);
      addresses.push_back(outputs[i].DeviceAddress());
    }
  }
  auto tiles = UploadTiles(device, plan, addresses);
  for (std::size_t first = 0; first < reads.size();) {
    auto end = first + 1;
    while (end < reads.size() && reads[end].batch_begin == first) ++end;
    std::vector<VulkanRepairPatches> patches;
    std::vector<VulkanRepairInput>   inputs;
    patches.reserve(end - first);
    for (auto i = first; i < end; ++i) {
      if (outputs[i].Empty()) continue;
      const auto& read = reads[i];
      const auto& op   = operations[read.operation_index];
      patches.push_back(ReadVulkanRepairPatches(device, plan, read));
      inputs.push_back({op, read, patches.back(), tiles.DeviceAddress(), addresses[i]});
    }
    // ReadStatus waits for the composite before the next group reads its results.
    (void)SolveVulkanRepairs(device, plan.geometry, inputs);
    for (const auto& job : inputs) {
      if (job.operation.Mode() == RepairMode::Heal)
        ++stats.repair_solves;
      else
        ++stats.repair_clones;
    }
    first = end;
  }
  for (std::size_t i = 0; i < reads.size(); ++i) {
    if (outputs[i].Empty()) continue;
    const auto&       read = reads[i];
    const auto        id   = PatchId(operations[read.operation_index]);
    const ImageExtent size{std::uint32_t(read.target.width), std::uint32_t(read.target.height)};
    cache.Store(id, std::move(outputs[i]));
    cache.StoreMetadata(id,
                        workspace.ResultInvalidation().RequiredRevision(plan.sensor_linear_output),
                        {.identity = Identity(key, read), .extent = size}, size);
  }
  stats.repair_allocations += backend.BufferCreateCount() + backend.TextureCreateCount() - before;
  return tiles;
}
}  // namespace altraw
