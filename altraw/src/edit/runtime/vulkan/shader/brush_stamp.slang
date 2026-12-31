//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

// One thread owns one texel. Each z slice covers one disjoint 64 x 64 bin.
[[vk::binding(0, 0)]] [vk::image_format("r8")] RWTexture2D<float> raw;
[[vk::binding(1, 0)]] [vk::image_format("r8")] RWTexture2D<float> stroke_base;

struct StampPush {
  uint64_t samples;
  uint64_t bins;
  uint width;
  uint height;
  float reference_width;
  float reference_height;
  uint erase;
  uint padding;
};

[shader("compute")]
[numthreads(16, 16, 1)]
void brush_stamp_r8(uint3 tid : SV_DispatchThreadID, uniform StampPush push) {
  uint* bins = (uint*)push.bins;
  float* dabs = (float*)push.samples;
  uint base = 4 * tid.z;
  // The bin origin is a multiple of 64. PackBins uses bit zero for the first visit.
  bool first_visit = (bins[base] & 1u) != 0;
  uint2 p = uint2(bins[base] & ~1u, bins[base + 1]) + tid.xy;
  if (p.x >= push.width || p.y >= push.height) return;
  float2 center = (float2(p) + 0.5f) * float2(push.reference_width, push.reference_height)
                  / float2(push.width, push.height);
  float code = floor(raw[p] * 255.0f + 0.5f);
  // Capture the whole bin, including texels that only a later span will touch.
  float prior = code;
  if (push.erase == 0) {
    if (first_visit) stroke_base[p] = code / 255.0f;
    else prior = floor(stroke_base[p] * 255.0f + 0.5f);
  }
  float partial = 0.0f;
  uint first = bins[base + 2];
  uint end = first + bins[base + 3];
  for (uint i = first; i < end; ++i) {
    uint offset = bins[i] * 5;
    float radius = dabs[offset + 2];
    float d = length(center - float2(dabs[offset], dabs[offset + 1]));
    if (d > radius) continue;
    float inner = dabs[offset + 4] * radius;
    float flow = dabs[offset + 3];
    float strength = flow;
    if (d > inner) strength *= 1.0f - (d - inner) / (radius - inner);
    if (push.erase == 0 && flow < 1.0f) {
      partial = max(partial, strength);
      continue;
    }
    float dab = floor(saturate(strength) * 255.0f + 0.5f);
    code = push.erase != 0 ? min(code, 255.0f - dab) : max(code, dab);
  }
  if (partial > 0.0f && prior < 255.0f) {
    // Each span competes against earlier spans of this stroke. A positive pass must
    // advance at least one R8 level even when the remaining fraction rounds to zero.
    float gain = max(1.0f, floor((255.0f - prior) * partial + 0.5f));
    code = max(code, prior + gain);
  }
  raw[p] = code / 255.0f;
}
