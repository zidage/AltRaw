//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "edit/mask/brush_source_geometry.hpp"
#include "edit/runtime/brush_draft.hpp"
#include "edit/runtime/vulkan/vulkan_backend.hpp"
#include "edit/runtime/vulkan/vulkan_kernel_dispatch.hpp"
#include "vulkan/vulkan_brush_kernels.hpp"

namespace altraw {
namespace {
/// Each 64-texel bin starts at an even x. Its low bit marks the first visit in this stroke.
auto PackBins(std::span<const BrushSpatialIndex::Bin> bins) -> std::vector<std::uint32_t> {
  std::vector<std::uint32_t> words(4 * bins.size());
  std::size_t                pos = 0;
  for (const auto& bin : bins) {
    words[pos++] = static_cast<std::uint32_t>(bin.bounds.x) | (bin.first_visit ? 1u : 0u);
    words[pos++] = bin.bounds.y;
    words[pos++] = static_cast<std::uint32_t>(words.size());
    words[pos++] = static_cast<std::uint32_t>(bin.samples.size());
    words.insert(words.end(), bin.samples.begin(), bin.samples.end());
  }
  return words;
}

/// The draft identity includes only the preceding key and newly submitted input.
auto NextKey(const std::string& parent, BrushStrokeMode mode, bool starts_stroke,
             std::span<const BrushCanonicalSample> samples) -> std::string {
  const auto bytes = std::as_bytes(samples);
  auto hash = BrushObjectKey({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
  BrushBytes key(parent.begin(), parent.end());
  key.push_back(static_cast<std::uint8_t>(mode));
  key.push_back(starts_stroke);
  key.insert(key.end(), hash.begin(), hash.end());
  return BrushObjectKey(key);
}

auto Rectangles(const auto& regions) -> std::vector<RectI> {
  std::vector<RectI> result;
  for (const auto& [slot, rect] : regions) result.push_back(rect);
  return result;
}
}  // namespace

template <class Backend>
auto BrushDraft<Backend>::Allocate() -> std::shared_ptr<Image> {
  auto image             = std::make_shared<Image>();
  image->descriptor      = AiMaskCandidateDescriptor(extent_);
  image->brush_reference = reference_;
  image->brush_side      = side_;
  image->texture = backend_.CreateTexture2D(extent_.width, extent_.height, TextureFormat::R8);
  return image;
}

template <class Backend>
BrushDraft<Backend>::BrushDraft(Backend& backend, MaskCoverageTextureCache<Backend>& cache,
                                Context& context, Extent2D reference, const std::string& parent,
                                const Read& raw)
    : backend_(backend),
      cache_(cache),
      reference_(reference),
      extent_(CanonicalBrushRasterExtent(reference)),
      side_(raw ? raw->brush_side : 256),
      stroke_base_(backend.CreateTexture2D(extent_.width, extent_.height, TextureFormat::R8)),
      written_(context.SubmissionId()) {
  if (raw && (raw->brush_reference != reference || raw->descriptor.extent != extent_))
    throw std::invalid_argument("Brush reference size changed");
  const auto basis = "draft/" + parent + "/" + std::to_string(reference.width) + "x" +
                     std::to_string(reference.height);
  key_ = BrushObjectKey({reinterpret_cast<const std::uint8_t*>(basis.data()), basis.size()});
  index_.Rebuild({}, extent_, reference_);
  // Initialize both grids once. A retained reader can then switch grids with only dirty bin copies.
  for (auto& grid : raw_) grid.image = Allocate();
  if (raw)
    backend_.CopyTexture2D(raw->texture, raw_[0].image->texture, context);
  else {
    BrushBytes empty(static_cast<std::size_t>(extent_.width) * extent_.height);
    backend_.UploadTexture2D(raw_[0].image->texture, std::as_bytes(std::span(empty)), context);
    counts_.upload_bytes += empty.size();
  }
  backend_.CopyTexture2D(raw_[0].image->texture, raw_[1].image->texture, context);
}

template <class Backend>
auto BrushDraft<Backend>::Append(Context& context, BrushStrokeMode mode,
                                 std::span<const BrushCanonicalSample> samples) -> bool {
  if (samples.empty()) return true;
  if (mode != BrushStrokeMode::Paint && mode != BrushStrokeMode::Erase)
    throw std::invalid_argument("Invalid Brush mode");
  auto available = [&](const Grid& grid) {
    return grid.image.use_count() == 1 && !backend_.IsResourceBusy(grid.read);
  };
  const auto next = available(raw_[current_]) ? current_ : 1 - current_;
  if (!available(raw_[next])) return false;
  if (filtered_[0].image && filtered_[1].image && !available(filtered_[0]) &&
      !available(filtered_[1]))
    return false;
  written_        = context.SubmissionId();
  const bool starts_stroke = tiles_.empty();
  const auto bins = index_.Append(StrokeId{"draft"}, 0, counts_.samples, samples);
  counts_.samples += samples.size();
  if (bins.empty()) return true;
  auto& grid = raw_[next];
  if (next != current_) {
    backend_.CopyR8Regions(raw_[current_].image->texture, grid.image->texture,
                           Rectangles(grid.dirty), context);
    grid.dirty.clear();
  }
  static_assert(sizeof(BrushCanonicalSample) == 5 * sizeof(float));
  static_assert(kDefaultBrushSpatialIndexTileTexels == 64);
  const auto words  = PackBins(bins);
  const auto upload = [&](std::span<const std::byte> bytes) {
    auto buffer = backend_.CreateBuffer(bytes.size());
    backend_.UploadBufferRange(buffer, 0, bytes, context);
    counts_.upload_bytes += bytes.size();
    return buffer;
  };
  auto                                   dabs  = upload(std::as_bytes(samples));
  auto                                   table = upload(std::as_bytes(std::span(words)));
  const vulkan::brush_kernels::StampPush push{dabs.DeviceAddress(),
                                              table.DeviceAddress(),
                                              extent_.width,
                                              extent_.height,
                                              static_cast<float>(reference_.width),
                                              static_cast<float>(reference_.height),
                                              static_cast<std::uint32_t>(mode)};
  static const auto                      kernel = vulkan::brush_kernels::StampDescriptor();
  const std::array                       images{VulkanImageBinding{0, &grid.image->texture},
                          VulkanImageBinding{1, &stroke_base_}};
  RecordKernelDispatch(backend_, context, kernel, images, PushConstantBytes(push),
                       {4, 4, static_cast<std::uint32_t>(bins.size())});
  current_ = next;
  key_     = NextKey(key_, mode, starts_stroke, samples);
  counts_.hashed_samples += samples.size();
  counts_.bins += bins.size();
  ++counts_.stamp_dispatches;
  for (const auto& bin : bins) {
    const auto r                   = bin.bounds;
    const auto slot                = std::pair{r.x, r.y};
    raw_[1 - current_].dirty[slot] = r;
    for (auto& filtered : filtered_)
      if (filtered.image) filtered.dirty[slot] = r;
    tiles_.emplace(r.x / side_, r.y / side_);
  }
  return true;
}

template <class Backend>
auto BrushDraft<Backend>::Acquire(Context& context, float sigma) -> Read {
  auto& raw = raw_[current_];
  if (sigma == 0) {
    raw.read = context.SubmissionId();
    return raw.image;
  }
  const auto work   = MakeAiMaskCoverageWork(raw.image->descriptor, extent_, {sigma, 0});
  Grid*      target = nullptr;
  for (auto& grid : filtered_) {
    if (grid.image && grid.sigma == sigma && grid.dirty.empty()) {
      grid.read = context.SubmissionId();
      return grid.image;
    }
    if (grid.image.use_count() <= 1 && !backend_.IsResourceBusy(grid.read) &&
        (!target || (grid.sigma == sigma &&
                     (target->sigma != sigma || grid.dirty.size() < target->dirty.size()))))
      target = &grid;
  }
  if (!target) throw std::runtime_error("Both Brush Feather results are still in use");
  written_      = context.SubmissionId();
  auto dispatch = MakeAiMaskEdgeDispatch(work);
  if (!target->image) target->image = Allocate();
  if (target->sigma == sigma) dispatch.RestrictFeather(Rectangles(target->dirty));
  cache_.RecordEdgeInto(dispatch, *raw.image, *target->image, backend_, context);
  counts_.upload_bytes += dispatch.feather_weights.size() * sizeof(float);
  if (dispatch.feather_regions.empty()) {
    counts_.feather_dispatches += 2;
    counts_.feather_texels += extent_.width * extent_.height;
  }
  for (const auto& area : dispatch.feather_regions) {
    counts_.feather_dispatches += 2;
    counts_.feather_texels += area.width * area.height;
  }
  target->dirty.clear();
  target->sigma = sigma;
  // Initialize the spare on the first filter operation. If the caller retains this
  // read during the next stroke, the spare already has all unchanged neighbors.
  if (!filtered_[1].image) {
    auto& spare = filtered_[1];
    spare.image = Allocate();
    backend_.CopyTexture2D(target->image->texture, spare.image->texture, context);
    spare.sigma = sigma;
  }
  target->read = context.SubmissionId();
  return target->image;
}

template <class Backend>
auto BrushDraft<Backend>::Seal(Context& context) -> BrushRelease<Backend> {
  written_ = context.SubmissionId();
  std::vector<typename BrushRelease<Backend>::Tile> result;
  const auto                                        side = static_cast<int>(side_);
  for (auto [x, y] : tiles_) {
    auto rect  = ClipTexelRect({x * side, y * side, side, side}, extent_);
    auto bytes = std::make_shared<BrushBytes>(rect.width * rect.height);
    result.push_back(
        {rect, backend_.QueueR8Download(raw_[current_].image->texture, rect, bytes, context)});
    counts_.readback_bytes += bytes->size();
  }
  EndStroke();
  return {side_, std::move(result)};
}

template <class Backend>
void BrushDraft<Backend>::EndStroke() {
  tiles_.clear();
  index_.Rebuild({}, extent_, reference_);
}

template <class Backend>
auto BrushRelease<Backend>::Tiles() const -> std::vector<BrushTile> {
  std::vector<BrushTile> result;
  for (const auto& [rect, download] : tiles_) {
    if (!download->complete) throw std::runtime_error("Brush readback is incomplete");
    MaskAsset asset;
    asset.descriptor = AiMaskCandidateDescriptor({side_, side_});
    asset.pixels.resize(side_ * side_);
    for (int i = 0; i < rect.height; ++i) {
      std::memcpy(asset.pixels.data() + i * side_, download->out.data() + i * rect.width,
                  rect.width);
    }
    asset.key = MakeMaskAssetKey(asset.descriptor, asset.pixels);
    result.push_back(
        {rect.x / static_cast<int>(side_), rect.y / static_cast<int>(side_), std::move(asset)});
  }
  return result;
}

template class BrushDraft<VulkanBackend>;
template class BrushRelease<VulkanBackend>;
}  // namespace altraw
