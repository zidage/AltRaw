//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "repair_sample.slangh"

[[vk::binding(0, 0)]] [vk::image_format("rgba32f")] RWTexture2D<float4> target;
[[vk::binding(1, 0)]] [vk::image_format("rgba32f")] RWTexture2D<float4> source;
[[vk::binding(2, 0)]] [vk::image_format("rgba32f")] RWTexture2D<float4> result;

// Scalar layout in vulkan_repair_kernels.hpp. Each patch has its own reduction words.
struct Grid {
  uint64_t coverage, correction, status;
  uint width, height;
  float relaxation;
  uint reserved;
};
struct Patch {
  Grid grid;
  uint64_t points;
  uint count;
  float radius;
  uint2 origin, image_size;
  float2 scale, fraction;
  uint64_t tiles, output_address;
  uint2 source_origin;
  uint before, reserved;
};
struct Solve {
  uint64_t grids;
  uint color, reserved;
};
struct Status {
  uint error, boundary, magnitude;
  uint red, green, blue;
};

// Avoid indexing a struct array through a device address on Iris Xe (#1614).
static Grid LoadGrid(Solve p, uint index) {
  uint64_t address = p.grids + uint64_t(index) * 40;
  Grid g;
  g.coverage = ((uint64_t*)address)[0];
  g.correction = ((uint64_t*)address)[1];
  g.status = ((uint64_t*)address)[2];
  g.width = ((uint*)address)[6];
  g.height = ((uint*)address)[7];
  g.relaxation = ((float*)address)[8];
  g.reserved = 0;
  return g;
}

static void Fail(Grid g, uint bit) {
  InterlockedOr(((Status*)g.status)->error, bit);
}

static void CheckFinite(Grid g, float4 value) {
  if (any((asuint(value) & 0x7f800000u) == 0x7f800000u)) Fail(g, 1);
}

// Only sample the outline. Union the same 64 subpixel positions for every dab.
// Bound the sampling area by the intersections so even a tiny disc inside a texel contributes.
static float Coverage(Patch p, uint2 xy) {
  float2 lo = float2(p.origin + xy) * p.scale;
  float2 hi = lo + p.scale;
  float2 first = hi, last = lo;
  float r2 = p.radius * p.radius;
  float2* points = (float2*)p.points;
  for (uint i = 0; i < p.count; ++i) {
    float2 center = points[i];
    float2 farthest = max(abs(lo - center), abs(hi - center));
    if (dot(farthest, farthest) <= r2) return 1;
    float2 d = center - clamp(center, lo, hi);
    if (dot(d, d) >= r2) continue;
    float2 extent = sqrt(max(0.0f, r2 - d.yx * d.yx));
    first = min(first, max(lo, center - extent));
    last = max(last, min(hi, center + extent));
  }
  if (any(first >= last)) return 0;
  float2 step_size = (last - first) / 8;
  // Visit a distant dab once instead of walking the entire path at each subpixel.
  uint2 mask = 0;
  for (uint i = 0; i < p.count; ++i) {
    float2 center = points[i];
    float2 nearest = center - clamp(center, lo, hi);
    if (dot(nearest, nearest) >= r2) continue;
    for (uint y = 0; y < 8; ++y) {
      uint row = 0;
      for (uint x = 0; x < 8; ++x) {
        float2 d = first + (float2(x, y) + 0.5f) * step_size - center;
        if (dot(d, d) < r2) row |= 1u << x;
      }
      mask[y / 4] |= row << ((y % 4) * 8);
    }
    if (all(mask == 0xffffffffu)) break;
  }
  uint hits = countbits(mask.x) + countbits(mask.y);
  float2 relative = step_size / p.scale;
  return min(1.0f, float(hits) * relative.x * relative.y);
}

[shader("compute")]
[numthreads(16, 16, 1)]
void repair_coverage(uint3 id : SV_DispatchThreadID, uniform Patch p) {
  Grid g = p.grid;
  if (id.x >= g.width || id.y >= g.height) return;
  float weight = Coverage(p, id.xy);
  ((float*)g.coverage)[id.y * g.width + id.x] = weight;
  // The solve ends where either the target or the last source tap reaches the image edge.
  uint2 lastTap = p.source_origin + id.xy + uint2(p.fraction.x > 0 ? 1 : 0, p.fraction.y > 0 ? 1 : 0);
  if (weight > 0 && g.correction != 0 &&
      (any((id.xy == 0) & (p.origin != 0) & (p.source_origin != 0)) ||
       any((id.xy + 1 == uint2(g.width, g.height)) & (p.origin + id.xy + 1 != p.image_size) &
           (lastTap + 1 != p.image_size))))
    Fail(g, 2);
}

// The source rectangle starts at floor(offset). Never fetch a tap with zero weight.
static float3 SourceTap(Patch p, uint2 xy) {
  return ResolveRepair(source[xy], p.source_origin + xy, p.image_size.x, p.tiles, p.before).rgb;
}

static float3 AlignedSource(uint2 xy, Patch p) {
  float2 f = p.fraction;
  float3 a = SourceTap(p, xy);
  if (f.x > 0) a = lerp(a, SourceTap(p, xy + uint2(1, 0)), f.x);
  if (f.y == 0) return a;
  float3 b = SourceTap(p, xy + uint2(0, 1));
  if (f.x > 0) b = lerp(b, SourceTap(p, xy + 1), f.x);
  return lerp(a, b, f.y);
}

static bool OnBoundary(Grid g, uint2 xy, uint i) {
  float* w = (float*)g.coverage;
  if (xy.x > 0 && w[i - 1] > 0) return true;
  if (xy.x + 1 < g.width && w[i + 1] > 0) return true;
  if (xy.y > 0 && w[i - g.width] > 0) return true;
  if (xy.y + 1 < g.height && w[i + g.width] > 0) return true;
  return false;
}

[shader("compute")]
[numthreads(16, 16, 1)]
void repair_difference(uint3 id : SV_DispatchThreadID, uniform Patch p) {
  Grid g = p.grid;
  if (id.x >= g.width || id.y >= g.height) return;
  uint i = id.y * g.width + id.x;
  float3 d = 0;
  if (((float*)g.coverage)[i] == 0 && OnBoundary(g, id.xy, i)) {
    d = ResolveRepair(target[id.xy], p.origin + id.xy, p.image_size.x, p.tiles, p.before).rgb - AlignedSource(id.xy, p);
    CheckFinite(g, float4(d, 0));
    Status* status = (Status*)g.status;
    InterlockedOr(status->boundary, 1u);
    InterlockedMax(status->magnitude, asuint(max(abs(d.x), max(abs(d.y), abs(d.z)))));
  }
  ((float4*)g.correction)[i] = float4(d, 0);
}

// Outside the patch there is no neighbor. Coverage checked the physical edges.
static float3 NeighborSum(Grid g, uint2 xy, uint i, out float degree) {
  float4* d = (float4*)g.correction;
  float3 sum = 0;
  degree = 0;
  if (xy.x > 0) { sum += d[i - 1].rgb; degree++; }
  if (xy.x + 1 < g.width) { sum += d[i + 1].rgb; degree++; }
  if (xy.y > 0) { sum += d[i - g.width].rgb; degree++; }
  if (xy.y + 1 < g.height) { sum += d[i + g.width].rgb; degree++; }
  return sum;
}

[shader("compute")]
[numthreads(16, 16, 1)]
void repair_sweep(uint3 id : SV_DispatchThreadID, uniform Solve p) {
  Grid g = LoadGrid(p, id.z);
  uint2 xy = uint2(2 * id.x + ((id.y ^ p.color) & 1), id.y);
  if (xy.x >= g.width || xy.y >= g.height) return;
  uint i = xy.y * g.width + xy.x;
  if (((float*)g.coverage)[i] == 0) return;
  float degree;
  float3 sum = NeighborSum(g, xy, i, degree);
  float4* d = (float4*)g.correction;
  float3 value = lerp(d[i].rgb, sum / degree, g.relaxation);
  d[i] = float4(value, 0);
}

// Nonnegative finite floats have the same order as their unsigned bit patterns.
[shader("compute")]
[numthreads(16, 16, 1)]
void repair_residual(uint3 id : SV_DispatchThreadID, uniform Solve p) {
  Grid g = LoadGrid(p, id.z);
  if (id.x >= g.width || id.y >= g.height) return;
  uint i = id.y * g.width + id.x;
  if (((float*)g.coverage)[i] == 0) return;
  float degree;
  float3 sum = NeighborSum(g, id.xy, i, degree);
  float3 r = abs(degree * ((float4*)g.correction)[i].rgb - sum);
  CheckFinite(g, float4(r, 0));
  Status* status = (Status*)g.status;
  InterlockedMax(status->red, asuint(r.x));
  InterlockedMax(status->green, asuint(r.y));
  InterlockedMax(status->blue, asuint(r.z));
}

[shader("compute")]
[numthreads(16, 16, 1)]
void repair_composite(uint3 id : SV_DispatchThreadID, uniform Patch p) {
  Grid g = p.grid;
  if (id.x >= g.width || id.y >= g.height) return;
  uint i = id.y * g.width + id.x;
  float weight = ((float*)g.coverage)[i];
  float4 value = ResolveRepair(target[id.xy], p.origin + id.xy, p.image_size.x, p.tiles, p.before);
  if (weight > 0) {
    float3 rgb = AlignedSource(id.xy, p);
    if (g.correction != 0) rgb += ((float4*)g.correction)[i].rgb;
    value.rgb = weight == 1 ? rgb : lerp(value.rgb, rgb, weight);
  }
  CheckFinite(g, value);
  result[id.xy] = value;
  if (p.output_address != 0) ((float4*)p.output_address)[i] = float4(value.rgb, weight);
}
