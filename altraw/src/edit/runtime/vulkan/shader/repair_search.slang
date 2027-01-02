//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "repair_sample.slangh"

[[vk::binding(0, 0)]] [vk::image_format("rgba32f")] RWTexture2D<float4> sensor;

struct Search {
  uint64_t points, mask, candidates, tiles;
  uint count;
  float radius;
  uint2 origin, extent, image_size;
  float2 scale;
};

// Classify the entire union once. A cell intersects the ring if its 3x3 neighborhood
// intersects a dab but the cell itself does not. Never use an off-photo dab as a neighbor.
[shader("compute")]
[numthreads(16, 16, 1)]
void repair_outline(uint3 id : SV_DispatchThreadID, uniform Search p) {
  if (any(id.xy >= p.extent)) return;
  float2 xy = float2(p.origin + id.xy);
  float2 lo = xy * p.scale, hi = lo + p.scale;
  float2 outer_lo = max(0.0f, xy - 1) * p.scale;
  float2 outer_hi = min(float2(p.image_size), xy + 2) * p.scale;
  uint kind = 0;
  for (uint i = 0; i < p.count; ++i) {
    float2 point = ((float2*)p.points)[i];
    float2 d = point - clamp(point, lo, hi);
    if (dot(d, d) < p.radius * p.radius) { kind = 2; break; }
    d = point - clamp(point, outer_lo, outer_hi);
    if (dot(d, d) < p.radius * p.radius) kind = 1;
  }
  ((uint*)p.mask)[id.y * p.extent.x + id.x] = kind;
}

static uint Kind(Search p, int2 xy) {
  if (any(uint2(xy) >= p.extent)) return 0;
  return ((uint*)p.mask)[xy.y * p.extent.x + xy.x];
}

static float3 ReadPrior(Search p, int2 xy) {
  return ResolveRepair(sensor[xy], xy, p.image_size.x, p.tiles, 0xffffffffu).rgb;
}

// Reject a candidate if even one contributing interpolation tap reads the defect.
static float3 Tap(Search p, int2 xy, inout uint invalid) {
  if (any(uint2(xy) >= p.image_size) || Kind(p, xy - int2(p.origin)) == 2) {
    invalid = 1;
    return 0;
  }
  float3 rgb = ReadPrior(p, xy);
  if (any((asuint(rgb) & 0x7f800000u) == 0x7f800000u)) invalid = 1;
  return rgb;
}

static float3 SampleSource(Search p, int2 xy, float2 f, inout uint invalid) {
  float3 a = Tap(p, xy, invalid);
  if (f.x > 0) a = lerp(a, Tap(p, xy + int2(1, 0), invalid), f.x);
  if (f.y == 0) return a;
  float3 b = Tap(p, xy + int2(0, 1), invalid);
  if (f.x > 0) b = lerp(b, Tap(p, xy + 1, invalid), f.x);
  return lerp(a, b, f.y);
}

static float Magnitude(float3 rgb) {
  return dot(abs(rgb), float3(1.0f / 3));
}

groupshared float4 sums[64];
groupshared float4 peaks[64];

// One workgroup per offset. A fixed tree sums in the same order on every run.
// Only intact neighbors enter the target gradient. Oscillating detail has opposing
// consecutive differences, unlike a smooth ramp or a single step at the horizon.
[shader("compute")]
[numthreads(64, 1, 1)]
void repair_score(uint3 group : SV_GroupID, uint lane : SV_GroupIndex, uniform Search p) {
  uint64_t address = p.candidates + uint64_t(group.x) * 24;
  int2 shift = int2(((int*)address)[0], ((int*)address)[1]);
  float2 f = float2(((float*)address)[2], ((float*)address)[3]);
  // Clipping at the photo edge can remove part of a disc from the tap test.
  // Require the same minimum center separation even there.
  float2 offset = (float2(shift) + f) * p.scale;
  if (dot(offset, offset) <= 4 * p.radius * p.radius) {
    if (lane == 0) ((float*)address)[5] = -1;
    return;
  }
  float4 sum = 0;
  float ring_edge = 0, source_edge = 0, repeat = 0;
  uint invalid = 0;
  for (uint i = lane; i < p.extent.x * p.extent.y; i += 64) {
    int2 q = int2(i % p.extent.x, i / p.extent.x);
    uint kind = Kind(p, q);
    if (kind == 0) continue;
    int2 xy = int2(p.origin) + q;
    float3 s = SampleSource(p, xy + shift, f, invalid);
    float3 t = 0;
    if (kind == 1) {
      t = ReadPrior(p, xy);
      if (any((asuint(t) & 0x7f800000u) == 0x7f800000u)) invalid = 1;
      sum.x += Magnitude(s - t);
      sum.y += 1;
    }
    for (int axis = 0; axis < 2; ++axis) {
      int2 d = axis == 0 ? int2(1, 0) : int2(0, 1);
      uint neighbor = Kind(p, q + d);
      if (neighbor == 0) continue;
      float3 ds = SampleSource(p, xy + shift + d, f, invalid) - s;
      if (kind == 1 && neighbor == 1) {
        float3 dt = ReadPrior(p, xy + d) - t;
        sum.z += Magnitude(ds - dt);
        sum.w += 1;
        ring_edge = max(ring_edge, Magnitude(dt));
      } else {
        source_edge = max(source_edge, Magnitude(ds));
        if (kind == 2 && Kind(p, q - d) != 0) {
          float3 prev = s - SampleSource(p, xy + shift - d, f, invalid);
          repeat = max(repeat, 0.5f * Magnitude(abs(prev) + abs(ds) - abs(prev + ds)));
        }
      }
    }
  }
  sums[lane] = sum;
  peaks[lane] = float4(ring_edge, source_edge, repeat, float(invalid));
  GroupMemoryBarrierWithGroupSync();
  for (uint stride = 32; stride > 0; stride >>= 1) {
    if (lane < stride) {
      sums[lane] += sums[lane + stride];
      peaks[lane] = max(peaks[lane], peaks[lane + stride]);
    }
    GroupMemoryBarrierWithGroupSync();
  }
  if (lane == 0) {
    float4 total = sums[0], peak = peaks[0];
    float score = total.x / max(total.y, 1.0f) + 0.75f * total.z / max(total.w, 1.0f)
                + 0.5f * max(0.0f, peak.y - peak.x) + 0.25f * peak.z
                + 0.002f * ((float*)address)[4];
    ((float*)address)[5] = (peak.w > 0 || total.y == 0 || !isfinite(score)) ? -1.0f : score;
  }
}
