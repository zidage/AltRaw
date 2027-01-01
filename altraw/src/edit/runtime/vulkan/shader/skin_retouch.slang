//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0
//
// Adapted from OpenSkinRetouch 2dcebc41cc372f5a36db6771536753bc9ed47db0,
// shaders/glsl/{skin_filter_h,skin_filter_v,skin_retouch}.comp (Apache-2.0).
// Slang port for the ACEScc Grade. Use local references, no face anchors or mask inputs.
// See THIRD_PARTY_NOTICE.txt.

#include "color/color_encoding_math.h"
#include "oklab.slangh"

[[vk::binding(0, 0)]] [vk::image_format("rgba32f")] RWTexture2D<float4> source_image;

[[vk::binding(1, 0)]] [vk::image_format("rgba32f")] RWTexture2D<float4> low_image;
[[vk::binding(2, 0)]] [vk::image_format("rgba32f")] RWTexture2D<float4> broad_image;
[[vk::binding(3, 0)]] [vk::image_format("rgba32f")] RWTexture2D<float4> adjusted_image;

struct Scales {
  uint64_t small;
  uint64_t large;
};

struct Push {
  uint64_t source;
  uint64_t destination;
  uint64_t values;
  Scales rows;
  Scales filtered;
  uint width;
  uint height;
  float radius;
  uint cache;
};

static uint Index(Push p, int2 xy) { return uint(xy.y) * p.width + uint(xy.x); }

static float4 Scene(Push p, int2 xy) {
  if (p.source == 0) return source_image[xy];
  return ((float4*)p.source)[Index(p, xy)];
}

// Use scalar words so that the stride is exactly 12 on every device.
static float3 LoadRgb(uint64_t address, uint index) {
  float* rgb = (float*)(address + uint64_t(index) * 12u);
  return float3(rgb[0], rgb[1], rgb[2]);
}

static void StoreRgb(uint64_t address, uint index, float3 c) {
  float* rgb = (float*)(address + uint64_t(index) * 12u);
  rgb[0] = c.x;
  rgb[1] = c.y;
  rgb[2] = c.z;
}

// Share decoded guide samples between adjacent pixels. The largest offset at radius 64
// is 137.6 pixels. Include the second interpolation endpoint and clamp at the frame edge.
// Four columns of 32 pixels with this border fit in 16 KiB even on small workgroups.
groupshared float guideR[4 * (32 + 2 * 139)];
groupshared float guideG[4 * (32 + 2 * 139)];
groupshared float guideB[4 * (32 + 2 * 139)];

static float3 Guide(int i) {
  return float3(guideR[i], guideG[i], guideB[i]);
}

// Accumulate differences from the center to preserve a constant field exactly.
// Split the offset before adding the integer position so crops use identical fractions.
// Frame geometry includes the complete support on both axes around the output region.
static float3 Filter(Push p, int2 xy, float3 center, float3 lab, int tile,
                     bool vertical, bool broad) {
  const int taps = broad ? 6 : 5;
  const float radius = broad ? 2.15f * p.radius : p.radius;
  const float spatial = broad ? 0.58f : 0.55f;
  const float range = broad ? 0.135f : 0.072f;
  const int2 axis = vertical ? int2(0, 1) : int2(1, 0);
  const int2 edge = int2(p.width, p.height) - 1;
  const uint64_t rows = broad ? p.rows.large : p.rows.small;
  float3 base = center;
  if (vertical) base = LoadRgb(rows, Index(p, xy));
  float3 sum = 0.0f;
  float total = 1.0f;
  for (int k = -taps; k <= taps; ++k) {
    if (k == 0) continue;
    const float distance = float(k) / float(taps);
    const float offset = radius * distance;
    const int2 pos = xy + axis * int(floor(offset));
    const int2 a = clamp(pos, int2(0), edge);
    const int2 b = clamp(pos + axis, int2(0), edge);
    const float f = frac(offset);
    const int stride = vertical ? 4 : 1;
    const int tap = tile + stride * int(floor(offset));
    const float3 guide = lerp(Guide(tap), Guide(tap + stride), f);
    const float3 d = LinearAp1ToOkLab(guide) - lab;
    const float diff = d.x * d.x + 1.96f * dot(d.yz, d.yz);
    const float w = exp(-0.5f * (distance * distance / (spatial * spatial)
                                 + diff / (range * range)));
    float3 value = guide;
    if (vertical) value = lerp(LoadRgb(rows, Index(p, a)), LoadRgb(rows, Index(p, b)), f);
    sum += (value - base) * w;
    total += w;
  }
  return base + sum / total;
}

static void FilterScales(Push p, int2 xy, uint lane, bool vertical, Scales output) {
  const int stride = vertical ? 4 : 1;
  const int border = int(ceil(2.15f * p.radius)) + 1;
  const int2 start = vertical ? xy - int2(int(lane) % 4, int(lane) / 4 + border)
                              : xy - int2(int(lane) + border, 0);
  for (int i = int(lane); i < 128 + 2 * border * stride; i += 128) {
    const int2 pos = start + (vertical ? int2(i % 4, i / 4) : int2(i, 0));
    const int2 edge = int2(p.width, p.height) - 1;
    const float3 c = AcesccToLinearAp1(Scene(p, clamp(pos, int2(0), edge)).rgb);
    guideR[i] = c.r;
    guideG[i] = c.g;
    guideB[i] = c.b;
  }
  GroupMemoryBarrierWithGroupSync();
  if (xy.x >= int(p.width) || xy.y >= int(p.height)) return;
  const int tile = int(lane) + border * stride;
  const float3 center = Guide(tile);
  const float3 guide = LinearAp1ToOkLab(center);
  float* values = (float*)p.values;
  // A later change of strength can read both cached scales.
  const bool fine = values[1] != 0.0f || p.cache != 0;
  float3 low = center;
  if (fine) low = Filter(p, xy, center, guide, tile, vertical, false);
  const float3 broad = Filter(p, xy, center, guide, tile, vertical, true);
  if (vertical && p.cache != 0) {
    low_image[xy] = float4(low, 0);
    broad_image[xy] = float4(broad, 0);
  } else {
    if (fine) StoreRgb(output.small, Index(p, xy), low);
    StoreRgb(output.large, Index(p, xy), broad);
  }
}

[shader("compute")]
[numthreads(128, 1, 1)]
void skin_filter_h(uint3 id: SV_DispatchThreadID, uint lane: SV_GroupIndex, uniform Push p) {
  FilterScales(p, int2(id.xy), lane, false, p.rows);
}

[shader("compute")]
[numthreads(4, 32, 1)]
void skin_filter_v(uint3 id: SV_DispatchThreadID, uint lane: SV_GroupIndex, uniform Push p) {
  FilterScales(p, int2(id.xy), lane, true, p.filtered);
}

static const float kMinChroma = 1.0e-5f;

static float3 Lch(float3 lab) {
  const float c = length(lab.yz);
  return float3(lab.x, c, c > kMinChroma ? atan2(lab.z, lab.y) : 0.0f);
}

static float HueDelta(float angle) {
  return angle - 6.283185307f * round(angle / 6.283185307f);
}

// Only the YCbCr estimate uses display-referred RGB.
static float YcbcrWeight(float3 ap1) {
  const float3 rgb = float3(dot(ap1, float3(1.7050510f, -0.6217921f, -0.0832589f)),
                            dot(ap1, float3(-0.1302564f, 1.1408047f, -0.0105483f)),
                            dot(ap1, float3(-0.0240034f, -0.1289690f, 1.1529723f)));
  const float3 c = saturate(float3(CeSrgbEncode(rgb.r), CeSrgbEncode(rgb.g), CeSrgbEncode(rgb.b)));
  const float y = dot(c, float3(0.299f, 0.587f, 0.114f));
  const float cb = dot(c, float3(-0.1687f, -0.3313f, 0.5f)) + 0.5f;
  const float cr = dot(c, float3(0.5f, -0.4187f, -0.0813f)) + 0.5f;
  const float warm = lerp(smoothstep(-0.05f, 0.025f, c.r - c.b), 1.0f,
                          smoothstep(0.72f, 0.92f, y));
  return warm * smoothstep(0.025f, 0.11f, y) * (1.0f - smoothstep(0.99f, 1.08f, y))
              * smoothstep(0.30f, 0.37f, cb) * (1.0f - smoothstep(0.52f, 0.58f, cb))
              * smoothstep(0.49f, 0.535f, cr) * (1.0f - smoothstep(0.73f, 0.80f, cr));
}

static float ColorWeight(float3 ap1, float3 reference) {
  const float3 c = Lch(LinearAp1ToOkLab(ap1));
  const float relax = smoothstep(0.76f, 0.94f, c.x);
  const float dh = min(c.y, reference.y) > kMinChroma ? abs(HueDelta(c.z - reference.z)) : 0.0f;
  const float hue = lerp(1.0f - smoothstep(0.32f, 0.72f, dh), 1.0f, relax);
  const float chroma = lerp(1.0f - smoothstep(0.085f, 0.175f, abs(c.y - reference.y)), 1.0f, relax);
  return max(YcbcrWeight(ap1), 0.92f * smoothstep(0.08f, 0.20f, c.x) * hue * chroma);
}

static float ChromaScale(float l) {
  return smoothstep(0.16f, 0.44f, l) * (1.0f - 0.65f * smoothstep(0.76f, 0.96f, l));
}

// Work in Oklch for both uniformity controls, then apply the remaining changes in Oklab.
static float3 AdjustColor(float3 lab, float3 reference, float weight, float* values) {
  const float3 initial = Lch(lab);
  float3 c = initial;
  const float hue = values[4] * weight;
  const float sat = values[5] * weight;
  if (hue > 0 && min(c.y, reference.y) > kMinChroma) {
    const float dh = HueDelta(reference.z - c.z);
    const float excess = abs(dh) - 0.035f;
    if (excess > 0.0001f) {
      c.z += sign(dh) * excess * hue * (0.48f + 0.44f * smoothstep(0.0f, 0.26f, excess));
    }
  }
  if (sat > 0) {
    const float target = reference.y * ChromaScale(c.x) / max(0.25f, ChromaScale(reference.x));
    const float dc = target - c.y;
    const float excess = abs(dc) - 0.006f;
    if (excess > 0.0001f) {
      if (dc > 0 && c.y < 0.014f) {
        const float gray = 1.0f - smoothstep(0.003f, 0.014f, c.y);
        c.z = c.y <= kMinChroma ? reference.z : c.z + HueDelta(reference.z - c.z) * gray * sat;
      }
      c.y = max(0.0f, c.y + sign(dc) * excess * sat * (dc < 0 ? 0.80f : 0.62f));
    }
  }
  if (any(c.yz != initial.yz)) lab.yz = c.y * float2(cos(c.z), sin(c.z));

  const float deficit = 0.68f - reference.x;
  if (deficit > 0.01f) {
    const float lift = min(0.14f, deficit * 0.42f * values[6] * weight
                          * smoothstep(0.15f, 0.36f, reference.x));
    lab.x += lift;
    lab.yz *= 1.0f - 0.25f * lift;
  }
  const float mid = smoothstep(0.18f, 0.45f, lab.x) * (1.0f - smoothstep(0.78f, 0.98f, lab.x));
  const float amount = weight * (0.35f + 0.65f * mid);
  lab.yz += float2(0.022f, 0.004f) * values[7] * amount;
  if (values[8] != 0) lab.x = max(0.0f, lab.x + values[8] * 0.09f * amount);
  return lab;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void skin_retouch(uint3 id: SV_DispatchThreadID, uniform Push p) {
  if (id.x >= p.width || id.y >= p.height) return;
  const uint index = Index(p, int2(id.xy));
  float4 pixel = Scene(p, int2(id.xy));
  const float3 original = AcesccToLinearAp1(pixel.rgb);
  float* values = (float*)p.values;
  float3 low = original;
  if (values[1] != 0.0f)
    low = p.cache != 0 ? low_image[id.xy].rgb : LoadRgb(p.filtered.small, index);
  const float3 broad = p.cache != 0 ? broad_image[id.xy].rgb : LoadRgb(p.filtered.large, index);
  const float3 reference = Lch(LinearAp1ToOkLab(broad));
  const float weight = ColorWeight(original, reference);
  const float a = weight * values[1];
  const float texture = values[2];
  // Express the two reconstructions as changes from the input. Neutral Gray uses a twice.
  const float3 fine = original - low;
  const float3 change = values[0] == 0.0f
      ? (broad - low) * (0.82f * a) - fine * (0.38f * (1.0f - texture))
      : -fine * (1.0f - texture);
  float3 color = original + a * change;
  const float3 lab = LinearAp1ToOkLab(color);
  const float3 adjusted = AdjustColor(lab, reference, weight, values);
  if (any(adjusted != lab)) color = OkLabToLinearAp1(adjusted);
  if (any(color != original)) pixel.rgb = LinearAp1ToAcescc(color);
  if (p.cache != 0) adjusted_image[id.xy] = pixel;
  ((float4*)p.destination)[index] = pixel;
}
