//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "edit/geometry/resolved_render_geometry.hpp"
#include "edit/geometry/types.hpp"
#include "edit/graph/repair_operation.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/repair_placement.hpp"
#include "edit/runtime/result_content_key.hpp"
#include "region_requirements.hpp"

namespace altraw::compiler {
namespace {

/// Round outwards only after clipping. A reference point can be far outside the photo.
auto Clip(double left, double top, double right, double bottom, Extent2D extent) -> RectI {
  const auto x     = static_cast<int>(std::floor(std::clamp(left, 0.0, double(extent.width))));
  const auto y     = static_cast<int>(std::floor(std::clamp(top, 0.0, double(extent.height))));
  const auto end_x = static_cast<int>(std::ceil(std::clamp(right, 0.0, double(extent.width))));
  const auto end_y = static_cast<int>(std::ceil(std::clamp(bottom, 0.0, double(extent.height))));
  return {x, y, end_x - x, end_y - y};
}

auto Include(RectI a, RectI b) -> RectI {
  if (!a.width || !a.height) return b;
  if (!b.width || !b.height) return a;
  const auto x = std::min(a.x, b.x);
  const auto y = std::min(a.y, b.y);
  return {x, y, std::max(a.X1(), b.X1()) - x, std::max(a.Y1(), b.Y1()) - y};
}

auto Intersect(RectI a, RectI b) -> RectI {
  const auto x = std::max(a.x, b.x);
  const auto y = std::max(a.y, b.y);
  return {x, y, std::max(0, std::min(a.X1(), b.X1()) - x),
          std::max(0, std::min(a.Y1(), b.Y1()) - y)};
}

/// A stroke can leave and re-enter the photo. A rectangle in the gap between
/// its dabs does not read this stroke, even if the two bounding boxes intersect.
auto WritesRegion(const RepairOperation& repair, RectI bounds, RectI region,
                  const Matrix3x3& decoded_to_reference) -> bool {
  region = Intersect(bounds, region);
  if (!region.width || !region.height) return false;
  const double sx     = decoded_to_reference.m[0];
  const double sy     = decoded_to_reference.m[4];
  const double radius = repair.Radius();
  return std::ranges::any_of(repair.Target(), [&](Vector2 point) {
    const double dx = point.x - std::clamp(double(point.x), region.x * sx, region.X1() * sx);
    const double dy = point.y - std::clamp(double(point.y), region.y * sy, region.Y1() * sy);
    return dx * dx + dy * dy < radius * radius;
  });
}

/// Include the actual taps even when the caller requested a zero sampling radius.
/// An affine map reaches both extrema at corners of the render pixel-center rectangle.
auto SceneReads(const ResolvedRenderGeometry& geometry) -> RectI {
  const auto region = geometry.required_decoded_region;
  if (IsIdentityResample(geometry)) return region;
  const int extra = geometry.filter == TextureFilter::Bicubic ? 1 : 0;
  double    left = region.x, top = region.y, right = region.X1(), bottom = region.Y1();
  for (auto x : {0U, geometry.render_extent.width - 1}) {
    for (auto y : {0U, geometry.render_extent.height - 1}) {
      const auto   p = TransformPoint(geometry.render_to_decoded, PixelCenter(x, y));
      const double i = std::floor(p.x - 0.5f);
      const double j = std::floor(p.y - 0.5f);
      left           = std::min(left, i - extra);
      top            = std::min(top, j - extra);
      right          = std::max(right, i + 2 + extra);
      bottom         = std::max(bottom, j + 2 + extra);
    }
  }
  return Clip(left, top, right, bottom, geometry.decoded_extent);
}

/// Bound the union of covered texels. Ignore dabs wholly beyond an edge, including
/// those beside a corner. The inverse scale can differ on the two axes of an odd decode.
auto CoveredBounds(std::span<const Vector2> path, double radius,
                   const ResolvedRenderGeometry& geometry) -> RectI {
  const auto   size   = geometry.decoded_extent;
  const double sx     = geometry.decoded_to_reference.m[0];
  const double sy     = geometry.decoded_to_reference.m[4];
  RectI        bounds;
  for (const auto p : path) {
    const double dx = p.x - std::clamp(double(p.x), 0.0, size.width * sx);
    const double dy = p.y - std::clamp(double(p.y), 0.0, size.height * sy);
    if (dx * dx + dy * dy >= radius * radius) continue;
    const double rx = std::sqrt(radius * radius - dy * dy);
    const double ry = std::sqrt(radius * radius - dx * dx);
    bounds          = Include(
        bounds, Clip((p.x - rx) / sx, (p.y - ry) / sy, (p.x + rx) / sx, (p.y + ry) / sy, size));
  }
  return bounds;
}

/// Keep the same support for automatic selection and the eventual solve.
auto WithBoundary(RectI covered, Extent2D size) -> RectI {
  if (!covered.width || !covered.height) return {};
  return Clip(covered.x - 1.0, covered.y - 1.0, covered.X1() + 1.0, covered.Y1() + 1.0, size);
}

/// A different demosaic or a thumbnail can remove source pixels. Keep the original translation
/// and restrict the target and its neighbors to pixels with all required interpolation taps.
auto SupportedRead(std::size_t index, const RepairOperation& repair, RectI requested,
                   const ResolvedRenderGeometry& geometry) -> RepairRead {
  const auto   size    = geometry.decoded_extent;
  const auto   anchor = repair.Target().front();
  const double dx     = (double(repair.Source().x) - anchor.x) / geometry.decoded_to_reference.m[0];
  const double dy     = (double(repair.Source().y) - anchor.y) / geometry.decoded_to_reference.m[4];
  const auto   support = Clip(-std::floor(dx), -std::floor(dy), size.width - std::ceil(dx),
                              size.height - std::ceil(dy), size);
  const auto   target  = Intersect(requested, support);
  if (!target.width || !target.height) return {};
  const RectI    source{static_cast<int>(target.x + std::floor(dx)),
                     static_cast<int>(target.y + std::floor(dy)),
                     target.width + (dx != std::floor(dx)), target.height + (dy != std::floor(dy))};
  constexpr auto max_pixels = std::numeric_limits<std::size_t>::max() / (4 * sizeof(float));
  if (static_cast<std::size_t>(source.width) > max_pixels / source.height) {
    throw std::overflow_error("Repair " + std::string(repair.Id()) + " exceeds RGBA patch size");
  }
  return {index,
          target,
          source,
          {static_cast<float>(dx - std::floor(dx)), static_cast<float>(dy - std::floor(dy))}};
}

}  // namespace

void ValidateRepairPlacement(const RepairOperation&        repair,
                             const ResolvedRenderGeometry& geometry) {
  const auto covered = CoveredBounds(repair.Target(), repair.Radius(), geometry);
  if (!covered.width || !covered.height) throw std::runtime_error("Repair target misses the photo");
  const auto requested = WithBoundary(covered, geometry.decoded_extent);
  if (SupportedRead(0, repair, requested, geometry).target != requested)
    throw std::runtime_error("Repair " + std::string(repair.Id()) +
                             " requires source pixels outside the decoded image");
}

auto RepairTargetRegion(std::span<const Vector2> path, float radius,
                        const ResolvedRenderGeometry& geometry) -> RectI {
  return WithBoundary(CoveredBounds(path, radius, geometry), geometry.decoded_extent);
}

auto PlanRepairReads(std::span<const RepairOperation> repairs,
                     const ResolvedRenderGeometry&    geometry) -> std::vector<RepairRead> {
  if (repairs.empty()) return {};
  const auto              scene = SceneReads(geometry);
  std::vector<RepairRead> reads;
  // Only writes earlier than the reader can contribute. Keep the two inputs separate
  // so a repair between a distant source and target creates no dependency.
  for (auto i = repairs.size(); i > 0; --i) {
    const auto& repair = repairs[i - 1];
    if (!repair.Enabled()) continue;
    const auto covered = CoveredBounds(repair.Target(), repair.Radius(), geometry);
    if (!covered.width || !covered.height) continue;
    const auto read =
        SupportedRead(i - 1, repair, WithBoundary(covered, geometry.decoded_extent), geometry);
    const auto writes = [&](RectI region) {
      return WritesRegion(repair, read.target, region, geometry.decoded_to_reference);
    };
    if (writes(scene) || std::ranges::any_of(reads, [&](const RepairRead& later) {
          return writes(later.source) || writes(later.target);
        })) {
      reads.push_back(read);
    }
  }
  std::ranges::reverse(reads);
  std::size_t begin = 0;
  for (std::size_t i = 0; i < reads.size(); ++i) {
    auto&       read = reads[i];
    ContentHash hash;
    hash.MixKey(HashRepairs(repairs.subspan(read.operation_index, 1)));
    if (i - begin == 65535) begin = i;
    for (std::size_t j = 0; j < i; ++j) {
      const auto& earlier = reads[j];
      const auto  writes  = [&](RectI region) {
        return WritesRegion(repairs[earlier.operation_index], earlier.target, region,
                              geometry.decoded_to_reference);
      };
      if (!writes(read.source) && !writes(read.target)) continue;
      hash.MixKey(earlier.content);
      if (j >= begin) begin = i;
    }
    read.content     = hash.Key();
    read.batch_begin = begin;
  }
  return reads;
}

}  // namespace altraw::compiler
