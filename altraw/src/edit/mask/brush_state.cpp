//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/mask/brush_state.hpp"

#include <xxhash.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <format>
#include <limits>
#include <stdexcept>
#include <utility>

namespace altraw {
namespace {
constexpr std::string_view kHex     = "0123456789abcdef";
constexpr std::uint32_t    kMaxDabs = 1U << 20;

void                       Require(bool valid, const char* message) {
  if (!valid) throw std::runtime_error(message);
}

void Number(BrushBytes& bytes, std::uint32_t n) {
  for (int i = 0; i < 32; i += 8) bytes.push_back(static_cast<std::uint8_t>(n >> i));
}

void Float(BrushBytes& bytes, float f) {
  Require(std::isfinite(f), "Nonfinite Brush value");
  Number(bytes, std::bit_cast<std::uint32_t>(f));
}

void Key(BrushBytes& bytes, std::string_view key) {
  Require(key.size() == 32, "Invalid Brush key length");
  for (std::size_t i = 0; i < key.size(); i += 2) {
    const auto hi = kHex.find(key[i]), lo = kHex.find(key[i + 1]);
    Require(hi < 16 && lo < 16, "Invalid Brush key digit");
    bytes.push_back(static_cast<std::uint8_t>(hi * 16 + lo));
  }
}

class Reader {
 public:
  Reader(std::span<const std::uint8_t> data, std::uint8_t type) : data_(data) {
    Require(data.size() <= kMaxBrushObjectBytes && Byte() == type && Byte() == 1,
            "Invalid Brush record type, size or version");
  }
  auto Take(std::size_t n) -> std::span<const std::uint8_t> {
    Require(n <= data_.size(), "Truncated Brush record");
    auto result = data_.first(n);
    data_       = data_.subspan(n);
    return result;
  }
  auto Byte() -> std::uint8_t { return Take(1).front(); }
  auto U32() -> std::uint32_t {
    std::uint32_t value = 0;
    for (int i = 0; i < 32; i += 8) value |= std::uint32_t{Byte()} << i;
    return value;
  }
  auto F32() -> float {
    const auto f = std::bit_cast<float>(U32());
    Require(std::isfinite(f), "Nonfinite Brush field");
    return f;
  }
  auto ReadKey() -> std::string {
    std::string key;
    key.reserve(32);
    for (auto byte : Take(16)) {
      key += kHex[byte >> 4];
      key += kHex[byte & 15];
    }
    return key;
  }
  void Finish() const { Require(data_.empty(), "Trailing Brush bytes"); }

 private:
  std::span<const std::uint8_t> data_;
};

struct Bounds {
  static constexpr float kMax = std::numeric_limits<float>::max();
  std::array<float, 4>   edges{kMax, kMax, -kMax, -kMax};
  void                   Include(const BrushCanonicalSample& s) {
    edges[0] = std::min(edges[0], s.local_x - s.radius);
    edges[1] = std::min(edges[1], s.local_y - s.radius);
    edges[2] = std::max(edges[2], s.local_x + s.radius);
    edges[3] = std::max(edges[3], s.local_y + s.radius);
  }
};

auto Tip(const BrushCanonicalSample& s) {
  return std::array{std::bit_cast<std::uint32_t>(s.radius),
                    std::bit_cast<std::uint32_t>(s.strength),
                    std::bit_cast<std::uint32_t>(s.hardness)};
}

auto ReadRuns(Reader reader, std::uint32_t count, std::vector<BrushCanonicalSample>* samples)
    -> Bounds {
  Bounds               bounds;
  BrushCanonicalSample previous{};
  bool                 first = true;
  while (count) {
    const auto n = reader.U32();
    Require(n && n <= count, "Invalid Brush parameter run");
    BrushCanonicalSample sample{0, 0, reader.F32(), reader.F32(), reader.F32()};
    Require(first || Tip(previous) != Tip(sample), "Redundant Brush parameter run");
    first    = false;
    previous = sample;
    Require(sample.radius > 0 && sample.strength >= 0 && sample.strength <= 1 &&
                sample.hardness >= 0 && sample.hardness <= 1,
            "Invalid Brush parameters");
    for (std::uint32_t i = 0; i < n; ++i) {
      sample.local_x = reader.F32();
      sample.local_y = reader.F32();
      bounds.Include(sample);
      if (samples) samples->push_back(sample);
    }
    count -= n;
  }
  reader.Finish();
  return bounds;
}

auto ReadStroke(std::span<const std::uint8_t> bytes, BrushStroke* out) -> std::string {
  Reader     reader(bytes, 'S');
  const auto mode = reader.Byte(), linked = reader.Byte();
  Require(mode <= 1 && linked <= 1, "Invalid Brush stroke flags");
  auto       previous = linked ? reader.ReadKey() : std::string{};
  const auto size     = reader.U32();
  Require(size && size <= 255, "Invalid Brush stroke ID length");
  const auto id    = reader.Take(size);
  const auto count = reader.U32();
  Require(count && count <= kMaxDabs, "Invalid Brush sample count");
  Bounds stored;
  for (auto& f : stored.edges) f = reader.F32();
  Require(ReadRuns(reader, count, nullptr).edges == stored.edges, "Invalid Brush stroke bounds");
  if (out) {
    std::vector<BrushCanonicalSample> samples;
    samples.reserve(count);
    ReadRuns(reader, count, &samples);
    *out = MakeBrushStroke(StrokeId{std::string(id.begin(), id.end())},
                           static_cast<BrushStrokeMode>(mode), std::move(samples));
  }
  return previous;
}

// A never-painted state stores the empty row index in both key slots. The first stroke
// has no predecessor. An erased state retains its real stroke tip even when its rows are empty.
const std::string& EmptyRows() {
  static const auto key = BrushObjectKey(EncodeBrushIndex(BrushIndexKind::Rows, {}));
  return key;
}

void CheckState(const BrushState& state) {
  if (state.tip.empty() || state.tip == EmptyRows())
    Require(state.root == EmptyRows(), "Unpainted Brush has nonempty coverage");
  Require(!state.reference.Empty() && state.raster == CanonicalBrushRasterExtent(state.reference),
          "Invalid Brush dimensions");
  Require(state.side == 128 || state.side == 256 || state.side == 512, "Invalid Brush tile size");
}

void CheckCount(BrushIndexKind kind, std::size_t n) {
  Require(n <= 4096 && (n || kind == BrushIndexKind::Rows), "Invalid Brush index size");
}
}  // namespace

auto BrushObjectKey(std::span<const std::uint8_t> bytes) -> std::string {
  const auto hash = XXH3_128bits(bytes.data(), bytes.size());
  return std::format("{:016x}{:016x}", hash.high64, hash.low64);
}

auto EncodeBrushStroke(const BrushStroke& stroke, std::string_view previous) -> BrushBytes {
  const auto samples = BrushStrokeSamples(stroke);
  Require(samples.size() <= kMaxDabs && stroke.id.Value().size() <= 255, "Brush stroke too large");
  ValidateBrushStroke(stroke);
  BrushBytes bytes{'S', 1, static_cast<std::uint8_t>(stroke.mode),
                   static_cast<std::uint8_t>(!previous.empty())};
  if (!previous.empty()) Key(bytes, previous);
  Number(bytes, static_cast<std::uint32_t>(stroke.id.Value().size()));
  bytes.insert(bytes.end(), stroke.id.Value().begin(), stroke.id.Value().end());
  Number(bytes, static_cast<std::uint32_t>(samples.size()));
  Bounds bounds;
  for (const auto& s : samples) bounds.Include(s);
  for (float f : bounds.edges) Float(bytes, f);
  for (std::size_t start = 0; start < samples.size();) {
    auto       end = start + 1;
    const auto tip = Tip(samples[start]);
    while (end < samples.size() && Tip(samples[end]) == tip) ++end;
    Number(bytes, static_cast<std::uint32_t>(end - start));
    for (auto bits : tip) Number(bytes, bits);
    for (; start < end; ++start) {
      Float(bytes, samples[start].local_x);
      Float(bytes, samples[start].local_y);
    }
  }
  return bytes;
}

auto DecodeBrushStroke(std::span<const std::uint8_t> bytes) -> StoredBrushStroke {
  StoredBrushStroke result;
  result.previous = ReadStroke(bytes, &result.stroke);
  return result;
}

auto PreviousBrushTip(std::span<const std::uint8_t> bytes) -> std::string {
  return ReadStroke(bytes, nullptr);
}

auto EncodeBrushIndex(BrushIndexKind kind, const BrushIndex& index) -> BrushBytes {
  CheckCount(kind, index.size());
  BrushBytes bytes{static_cast<std::uint8_t>(kind), 1};
  Number(bytes, static_cast<std::uint32_t>(index.size()));
  for (const auto& [position, key] : index) {
    Number(bytes, std::bit_cast<std::uint32_t>(position));
    Key(bytes, key);
  }
  return bytes;
}

auto DecodeBrushIndex(BrushIndexKind kind, std::span<const std::uint8_t> bytes) -> BrushIndex {
  Reader     reader(bytes, static_cast<std::uint8_t>(kind));
  const auto count = reader.U32();
  CheckCount(kind, count);
  Require(bytes.size() == 6 + 20 * count, "Invalid Brush index length");
  BrushIndex index;
  for (std::uint32_t i = 0; i < count; ++i) {
    const auto position = std::bit_cast<std::int32_t>(reader.U32());
    Require(index.empty() || index.rbegin()->first < position, "Unordered Brush index");
    index.emplace_hint(index.end(), position, reader.ReadKey());
  }
  return index;
}

auto EncodeBrushState(const BrushState& state) -> BrushBytes {
  CheckState(state);
  BrushBytes bytes{'B', 1};
  for (auto field : {state.reference.width, state.reference.height, state.raster.width,
                     state.raster.height, state.side, kBrushRasterAlgorithmVersion})
    Number(bytes, field);
  Key(bytes, state.tip.empty() ? EmptyRows() : state.tip);
  Key(bytes, state.root);
  return bytes;
}

auto DecodeBrushState(std::span<const std::uint8_t> bytes) -> BrushState {
  Reader     reader(bytes, 'B');
  BrushState state;
  state.reference = {reader.U32(), reader.U32()};
  state.raster    = {reader.U32(), reader.U32()};
  state.side      = reader.U32();
  Require(reader.U32() == kBrushRasterAlgorithmVersion, "Unknown Brush algorithm");
  state.tip = reader.ReadKey();
  if (state.tip == EmptyRows()) state.tip.clear();
  state.root = reader.ReadKey();
  reader.Finish();
  CheckState(state);
  return state;
}

auto BrushRasterPixels(const BrushRaster& raster) -> BrushBytes {
  const auto& state = raster.state;
  CheckState(state);
  std::map<std::string_view, const MaskAsset*> assets;
  for (const auto& asset : raster.tiles) {
    Require(asset.descriptor.extent == Extent2D{state.side, state.side} &&
                asset.pixels.size() == state.side * state.side,
            "Invalid Brush tile size");
    assets.emplace(asset.key.Value(), &asset);
  }
  const auto [width, height] = state.raster;
  BrushBytes pixels(static_cast<std::size_t>(width) * height);
  for (const auto& [row, columns] : raster.rows) {
    for (const auto& [column, key] : columns) {
      const auto it = assets.find(key);
      Require(it != assets.end(), "Missing Brush tile");
      const auto x = static_cast<std::int64_t>(column) * state.side;
      const auto y = static_cast<std::int64_t>(row) * state.side;
      if (x < 0 || y < 0 || x >= width || y >= height) continue;
      const auto count = std::min(state.side, width - static_cast<std::uint32_t>(x));
      for (std::uint32_t i = 0; i < state.side && y + i < height; ++i)
        std::copy_n(it->second->pixels.data() + i * state.side, count,
                    pixels.data() + (y + i) * width + x);
    }
  }
  return pixels;
}

}  // namespace altraw
