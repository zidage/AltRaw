//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "decoders/processor/nn/utnet2_tile_loop.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <stdexcept>
#include <string>
#include <vector>

namespace altraw::nn {
namespace {

auto MebibyteText(std::uint64_t bytes) -> std::string {
  return std::to_string((bytes + (std::uint64_t{1} << 19)) >> 20) + " MiB";
}

/// Copies the input of `tile` from `mosaic` into `input` (4, tile.height, tile.width). The rows
/// and columns past the bottom and the right border are the reflection of the image without
/// the border pixel (numpy and PyTorch "reflect"), as in the lab planner.
void CopyTileInput(const PackedMosaicView& mosaic, const PackedTileRect& tile,
                   std::vector<float>& input) {
  const auto plane_size = static_cast<std::size_t>(mosaic.width) * mosaic.height;
  const auto tile_plane = static_cast<std::size_t>(tile.width) * tile.height;
  input.resize(UtNet2Spec::kInputChannels * tile_plane);
  const int inside_width = std::min(tile.width, mosaic.width - tile.x);
  for (int channel = 0; channel < UtNet2Spec::kInputChannels; ++channel) {
    const float* source_plane = mosaic.data.data() + channel * plane_size;
    float*       target_plane = input.data() + channel * tile_plane;
    for (int row = 0; row < tile.height; ++row) {
      int source_row = tile.y + row;
      if (source_row >= mosaic.height) {
        source_row = 2 * (mosaic.height - 1) - source_row;
      }
      const float* source = source_plane + static_cast<std::size_t>(source_row) * mosaic.width;
      float*       target = target_plane + static_cast<std::size_t>(row) * tile.width;
      std::copy_n(source + tile.x, inside_width, target);
      for (int column = inside_width; column < tile.width; ++column) {
        target[column] = source[2 * (mosaic.width - 1) - (tile.x + column)];
      }
    }
  }
}

}  // namespace

auto AvailableTileMemory(const DeviceMemoryState& memory) -> std::uint64_t {
  // The memory that the session holds is in both uses; it counts as available because the
  // session reuses it.
  const auto free_of = [&](std::uint64_t total, std::uint64_t used) {
    const auto others = used - std::min(memory.held_bytes, used);
    return total - std::min(others, total);
  };
  auto available = free_of(memory.budget_bytes, memory.usage_bytes);
  if (memory.adapter_local_bytes != 0) {
    available =
        std::min(available, free_of(memory.adapter_local_bytes, memory.adapter_local_usage_bytes));
  }
  return available;
}

auto SelectUtNet2TileSize(std::span<const UtNet2TileMemory> tile_memory,
                          std::uint64_t available_bytes, std::uint64_t reserve_bytes) -> int {
  const auto              with_reserve = available_bytes - std::min(reserve_bytes, available_bytes);
  const UtNet2TileMemory* selected     = nullptr;
  const UtNet2TileMemory* smallest     = nullptr;
  for (const auto& entry : tile_memory) {
    if (entry.device_bytes <= with_reserve &&
        (selected == nullptr || entry.tile_size > selected->tile_size)) {
      selected = &entry;
    }
    if (smallest == nullptr || entry.tile_size < smallest->tile_size) {
      smallest = &entry;
    }
  }
  if (smallest == nullptr) {
    throw std::invalid_argument("AI Denoise: the tile memory table is empty");
  }
  if (selected == nullptr && smallest->device_bytes <= available_bytes) {
    selected = smallest;
  }
  if (selected == nullptr) {
    throw std::runtime_error("AI Denoise: not enough device memory: tiles of " +
                             std::to_string(smallest->tile_size) + " packed px need " +
                             MebibyteText(smallest->device_bytes) + ", " +
                             MebibyteText(available_bytes) + " are free");
  }
  return selected->tile_size;
}

auto SelectRunTileSize(const DeviceMemoryState& memory, std::span<const UtNet2TileMemory> table,
                       const UtNet2TileLoopOptions& options) -> int {
  if (options.tile_size != 0) return options.tile_size;
  auto available = AvailableTileMemory(memory);
  if (options.keep_held_tile_size && memory.held_bytes != 0) {
    available = std::min(available, memory.held_bytes);
  }
  return SelectUtNet2TileSize(table, available, options.reserve_bytes);
}

auto DenoiseBayerMosaic(UtNet2TileSession& session, const PackedMosaicView& mosaic,
                        const RgbPlanesView& output, const UtNet2TileCallback& on_tile,
                        const UtNet2CancelCheck& cancel_requested, const UtNet2SteadyClock& clock,
                        const UtNet2TileLoopOptions& options) -> UtNet2TileLoopRecord {
  constexpr int kAlignment = UtNet2Spec::kSizeAlignment;
  constexpr int kUpscale   = UtNet2Spec::kOutputUpscale;
  // Reflection fills at most kAlignment - 1 px, so each axis needs kAlignment px.
  if (mosaic.width < kAlignment || mosaic.height < kAlignment) {
    throw std::invalid_argument("AI Denoise: the packed mosaic of " + std::to_string(mosaic.width) +
                                " x " + std::to_string(mosaic.height) + " px is smaller than " +
                                std::to_string(kAlignment) + " px on an axis");
  }
  const auto plane_size = static_cast<std::size_t>(mosaic.width) * mosaic.height;
  if (mosaic.data.size() != UtNet2Spec::kInputChannels * plane_size ||
      output.width != kUpscale * mosaic.width || output.height != kUpscale * mosaic.height ||
      output.data.size() !=
          UtNet2Spec::kOutputChannels * static_cast<std::size_t>(output.width) * output.height) {
    throw std::invalid_argument(
        "AI Denoise: the mosaic or the output view does not match the "
        "packed size " +
        std::to_string(mosaic.width) + " x " + std::to_string(mosaic.height));
  }

  const auto           started = clock();
  UtNet2TileLoopRecord record;
  if (options.tile_size != 0) {
    record.tile_size = options.tile_size;
  } else {
    const auto table = options.tile_memory.empty() ? session.TileMemory() : options.tile_memory;
    const auto memory    = session.DeviceMemory();
    record.tile_size     = SelectRunTileSize(memory, table, options);
  }
  const auto tiles =
      PlanOverlapTiles(mosaic.width, mosaic.height, record.tile_size, options.overlap, kAlignment);
  record.tile_count          = static_cast<int>(tiles.size());

  std::vector<float> input;
  for (const auto& tile : tiles) {
    if (cancel_requested && cancel_requested()) {
      record.cancelled = true;
      record.loop_time = clock() - started;
      return record;
    }

    CopyTileInput(mosaic, tile.input, input);
    const TileOutputCrop crop{
        .source_x      = kUpscale * (tile.kept.x - tile.input.x),
        .source_y      = kUpscale * (tile.kept.y - tile.input.y),
        .width         = kUpscale * tile.kept.width,
        .height        = kUpscale * tile.kept.height,
        .destination   = output,
        .destination_x = kUpscale * tile.kept.x,
        .destination_y = kUpscale * tile.kept.y,
    };
    const bool measured  = session.IsReadyFor(tile.input.width, tile.input.height);
    const auto run_start = clock();
    try {
      session.Run(input, tile.input, crop);
    } catch (const std::exception& error) {
      throw std::runtime_error("Tile " + std::to_string(record.tiles_run + 1) + " of " +
                               std::to_string(record.tile_count) + " (" +
                               std::to_string(tile.input.width) + " x " +
                               std::to_string(tile.input.height) + "): " + error.what());
    }
    const auto run_time = clock() - run_start;

    record.run_time += run_time;
    record.computed_packed_pixels += std::int64_t{tile.input.width} * tile.input.height;
    ++record.tiles_run;
    if (measured) {
      ++record.measured_tiles;
    }
    if (on_tile) {
      on_tile(UtNet2TileResult{.index      = record.tiles_run - 1,
                               .tile_count = record.tile_count,
                               .input      = tile.input,
                               .kept       = tile.kept});
    }
  }
  record.loop_time = clock() - started;
  return record;
}

}  // namespace altraw::nn
