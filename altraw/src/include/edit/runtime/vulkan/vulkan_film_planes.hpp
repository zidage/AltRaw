//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "edit/runtime/film/film_print_math.h"
#include "edit/runtime/film_print_plan.hpp"
#include "edit/runtime/vulkan/vulkan_drt_params.hpp"

namespace altraw {
/// The two uploads have independent lifetimes. Scan terms follow the optional host prescan.
struct FilmPrintDeviceData {
  FilmKernelParams params;
  FilmBlurKernel   spread_x[2];
  FilmBlurKernel   spread_y[2];
  FilmNarrowKernel spread_narrow;
  FilmBlurKernel   inhibitor_x;
  FilmBlurKernel   inhibitor_y;
  FilmBlurKernel   halation_x;
  FilmBlurKernel   halation_y;
  FilmBlurKernel   flare_x;
  FilmBlurKernel   flare_y;
};

struct FilmScanDeviceData {
  FilmKernelNegativeScan terms;
  VulkanDrtParamBlock    drt;
};

/// Geometry and storage choices common to command recording and read-only inspection.
struct VulkanFilmPlanes {
  FilmPrintImagePlan image;
  bool               inhibitor_blur;
  bool               soft_amounts;

  VulkanFilmPlanes(const ResolvedRenderGeometry& geometry, const FilmStockBundle& bundle,
                   const FilmPrintParams& film, FilmFormat format, const FilmKernelParams& params)
      : image(MakeFilmPrintImagePlan(
            geometry, bundle.ImagePlaneConstants(), bundle.Film(film.negative).layer_spread_um,
            params.inhibition_has_image != 0U || params.negative_grade != 0U, film, format)),
        inhibitor_blur(image.image_plane && params.inhibition_has_image != 0U),
        soft_amounts(image.image_plane && params.negative_grade != 0U) {}

  /// A reduced inhibitor uses its own pair of planes instead of the full spread scratch.
  auto ReducedInhibitor() const -> bool { return inhibitor_blur && image.inhibitor_half_size; }
  auto ReleaseSpreadScratch(bool exact) const -> bool {
    return exact && (!inhibitor_blur || ReducedInhibitor());
  }
};

inline auto FilmNeedsPrescan(const FilmPrintParams& film) -> bool {
  return IsFilmNegativeScan(film.negative, film.print_material) &&
         film.scan.auto_colour != kFilmScanAutoIds[0];
}

struct FilmCanvasScale {
  float         x, y;
  std::uint32_t cell;
};

/// Larger reductions materialize a full canvas before the box reduction.
inline auto FilmCanvasReduction(ImageExtent canvas, ImageExtent extent) -> FilmCanvasScale {
  const float scale_x = static_cast<float>(canvas.width) / static_cast<float>(extent.width);
  const float scale_y = static_cast<float>(canvas.height) / static_cast<float>(extent.height);
  const auto  cell = static_cast<std::uint32_t>(std::ceil((std::max)(scale_x, scale_y) - 1.0e-4f));
  return {scale_x, scale_y, cell};
}
inline auto FilmCanvasNeedsPlane(std::uint32_t cell) -> bool { return cell > 4; }

}  // namespace altraw
