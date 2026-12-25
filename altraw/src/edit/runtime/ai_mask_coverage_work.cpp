//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/ai_mask_coverage_work.hpp"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>

#include "edit/mask/ai_mask_coverage_texture.hpp"

namespace altraw {
namespace {

[[noreturn]] void Fail(const std::string& message) {
  throw std::runtime_error("AI Mask coverage: " + message);
}

auto ExtentText(Extent2D extent) -> std::string {
  return std::to_string(extent.width) + " x " + std::to_string(extent.height);
}

auto DescriptorOf(RectI rect, Extent2D image) -> MaskAssetDescriptor {
  MaskAssetDescriptor descriptor;
  descriptor.extent =
      Extent2D{static_cast<std::uint32_t>(rect.width), static_cast<std::uint32_t>(rect.height)};
  descriptor.reference_bounds =
      NormalizedRect{static_cast<float>(rect.x) / static_cast<float>(image.width),
                     static_cast<float>(rect.y) / static_cast<float>(image.height),
                     static_cast<float>(rect.width) / static_cast<float>(image.width),
                     static_cast<float>(rect.height) / static_cast<float>(image.height)};
  return descriptor;
}

}  // namespace

auto AiMaskCoverageWork::OutputDescriptor() const -> MaskAssetDescriptor {
  return HasEdgeAdjustment() ? DescriptorOf(output_rect, analysis_extent) : source;
}

auto MakeAiMaskCoverageWork(const MaskAssetDescriptor& source, Extent2D analysis_extent,
                            const AiMaskEdgeAdjustment& edge) -> AiMaskCoverageWork {
  if (analysis_extent.Empty() || analysis_extent.width > kMaximumRasterMaskAxis ||
      analysis_extent.height > kMaximumRasterMaskAxis) {
    Fail("the analysis image size " + ExtentText(analysis_extent) + " is not in [1, " +
         std::to_string(kMaximumRasterMaskAxis) + "]");
  }
  const auto rect = AiMaskAssetPixelRect(source, analysis_extent);
  if (!rect.has_value()) {
    Fail("the " + ExtentText(source.extent) + " coverage does not lie in the " +
         ExtentText(analysis_extent) + " analysis image");
  }
  std::int32_t margin = 0;
  try {
    margin = AiMaskEdgeMargin(edge);
  } catch (const std::runtime_error& error) {
    Fail(error.what());
  }

  AiMaskCoverageWork work;
  work.source          = source;
  work.analysis_extent = analysis_extent;
  work.source_rect     = *rect;
  work.edge            = edge;
  if (!work.HasEdgeAdjustment()) {
    work.output_rect = *rect;
    return work;
  }
  const auto image_width  = static_cast<std::int32_t>(analysis_extent.width);
  const auto image_height = static_cast<std::int32_t>(analysis_extent.height);
  const auto left         = std::max(rect->x - margin, 0);
  const auto top          = std::max(rect->y - margin, 0);
  const auto right        = std::min(rect->X1() + margin, image_width);
  const auto bottom       = std::min(rect->Y1() + margin, image_height);
  work.output_rect        = RectI{left, top, right - left, bottom - top};
  return work;
}

auto AiMaskCandidateDescriptor(Extent2D analysis_extent) -> MaskAssetDescriptor {
  return MaskAssetDescriptor{analysis_extent, NormalizedRect{0.0f, 0.0f, 1.0f, 1.0f}};
}

auto AiMaskEdgeDispatch::MorphologyWorkTextureCount() const -> std::uint32_t {
  // Without Feather the last morphology step writes the output.
  const auto steps_into_work = HasFeather() ? expand_steps : std::max(expand_steps - 1, 0);
  return static_cast<std::uint32_t>(std::min(steps_into_work, 2));
}

auto MakeAiMaskEdgeDispatch(const AiMaskCoverageWork& work) -> AiMaskEdgeDispatch {
  if (!work.HasEdgeAdjustment()) {
    Fail("the edge dispatch needs Feather or Expand");
  }
  AiMaskEdgeDispatch dispatch;
  dispatch.output_extent = Extent2D{static_cast<std::uint32_t>(work.output_rect.width),
                                    static_cast<std::uint32_t>(work.output_rect.height)};
  dispatch.source_extent = work.source.extent;
  dispatch.source_x      = work.source_rect.x - work.output_rect.x;
  dispatch.source_y      = work.source_rect.y - work.output_rect.y;
  dispatch.expand_steps  = std::abs(work.edge.expand_px);
  dispatch.dilate        = work.edge.expand_px >= 0;
  if (work.edge.feather_px > 0.0f) {
    dispatch.feather_weights = AiMaskFeatherWeights(work.edge.feather_px);
    if (static_cast<std::int32_t>(dispatch.feather_weights.size()) - 1 >
        kAiMaskFeatherMaximumRadius) {
      Fail("the Feather radius exceeds " + std::to_string(kAiMaskFeatherMaximumRadius));
    }
  }
  return dispatch;
}

void AiMaskEdgeDispatch::RestrictFeather(std::span<const RectI> changed) {
  if (changed.empty() || !HasFeather() || expand_steps || source_extent != output_extent ||
      source_x || source_y)
    Fail("invalid regional Feather input");
  const int radius = static_cast<int>(feather_weights.size()) - 1;
  const int width  = static_cast<int>(output_extent.width),
            height = static_cast<int>(output_extent.height);
  std::vector<RectI> areas;
  std::vector<int>   edges;
  for (const auto& r : changed) {
    if (r.x < 0 || r.y < 0 || r.width <= 0 || r.height <= 0 || r.x > width - r.width ||
        r.y > height - r.height)
      Fail("dirty rectangle outside source");
    int x = std::max(0, r.x - radius), y = std::max(0, r.y - radius);
    areas.push_back(
        {x, y, std::min(width, r.X1() + radius) - x, std::min(height, r.Y1() + radius) - y});
    edges.push_back(y);
    edges.push_back(areas.back().Y1());
  }
  // Sweep horizontal strips. Preserve holes inside winding strokes.
  std::sort(edges.begin(), edges.end());
  edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
  feather_regions.clear();
  using Interval = std::pair<int, int>;
  std::map<Interval, std::size_t> last;
  for (std::size_t i = 1; i < edges.size(); ++i) {
    const auto            y = edges[i - 1], h = edges[i] - y;
    std::vector<Interval> spans;
    for (const auto& r : areas)
      if (r.y <= y && r.Y1() > y) spans.emplace_back(r.x, r.X1());
    std::sort(spans.begin(), spans.end());
    for (std::size_t j = 0; j < spans.size();) {
      auto [x, end] = spans[j++];
      while (j < spans.size() && spans[j].first <= end) {
        end = std::max(end, spans[j++].second);
      }
      auto [it, added] = last.try_emplace({x, end}, feather_regions.size());
      if (!added && feather_regions[it->second].Y1() == y)
        feather_regions[it->second].height += h;
      else {
        it->second = feather_regions.size();
        feather_regions.push_back({x, y, end - x, h});
      }
    }
  }
}

}  // namespace altraw
