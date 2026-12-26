//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "color/color_encoding_math.h"
#include "oklab.slangh"

[[vk::binding(0, 0)]] [vk::image_format("rgba32f")] RWTexture2D<float4> reference_image;
[[vk::binding(1, 0)]] [vk::image_format("rgba32f")] RWTexture2D<float4> original_image;
[[vk::binding(2, 0)]] [vk::image_format("r8")] RWTexture2D<float> mask_image;

// MixerPush in vulkan_mixer_kernels.hpp. Only a scene can be a texture. An aliased
// adjustment uses the Grade input. Contributions always own packed float4 buffers.
struct MixerPush {
  uint64_t reference;
  uint64_t original;
  uint64_t adjusted;
  uint64_t prior;
  uint64_t next;
  uint64_t destination;
  uint64_t scene;
  uint64_t error;
  uint width;
  uint height;
  uint operation;
  uint mode;
  float weight;
  uint has_mask;
};

static float4 ReadScene(uint64_t address, RWTexture2D<float4> image, uint2 xy, uint i) {
  if (address != 0) return ((float4*)address)[i];
  return image[xy];
}

// Inspect the exponent bits also when the driver optimizes floating-point comparisons.
static bool Finite(float4 value) {
  return all((asuint(value) & 0x7f800000u) != 0x7f800000u);
}

// Earlier dispatches precede later dispatches on the command context. Keep the first error.
static void Fail(MixerPush p) {
  uint ignored;
  InterlockedCompareExchange(((uint*)p.error)[0], 0u, p.operation, ignored);
}

static void Store(MixerPush p, uint i, float4 value) {
  if (!Finite(value)) Fail(p);
  ((float4*)p.destination)[i] = value;
}

[shader("compute")]
[numthreads(16, 16, 1)]
void mixer_initial(uint3 id : SV_DispatchThreadID, uniform MixerPush p) {
  if (id.x >= p.width || id.y >= p.height) return;
  Store(p, id.y * p.width + id.x, float4(0, 0, 0, p.weight));
}

[shader("compute")]
[numthreads(16, 16, 1)]
void mixer_grade(uint3 id : SV_DispatchThreadID, uniform MixerPush p) {
  if (id.x >= p.width || id.y >= p.height) return;
  uint i = id.y * p.width + id.x;
  float4 r = ReadScene(p.reference, reference_image, id.xy, i);
  float4 original = ReadScene(p.original, original_image, id.xy, i);
  float4 u = original;
  if (p.adjusted != 0) u = ((float4*)p.adjusted)[i];
  float4 prior = ((float4*)p.prior)[i];
  float t = p.weight;
  if (p.has_mask != 0) t *= mask_image[id.xy];
  t = saturate(t);
  if (!Finite(u) || !Finite(original) || !Finite(r)) Fail(p);
  float3 d = (1.0f - t) * prior.xyz + t * (u.xyz - r.xyz);
  Store(p, i, float4(d, prior.w + (1.0f - prior.w) * t));
  if (p.scene != 0) {
    float4 scene = float4(original.xyz + (u.xyz - original.xyz) * t, original.w);
    if (!Finite(scene)) Fail(p);
    ((float4*)p.scene)[i] = scene;
  }
}

static float SoftLight(float background, float foreground) {
  float x = saturate(background);
  float y = saturate(foreground);
  if (y <= 0.5f) return background - (1.0f - 2.0f * y) * x * (1.0f - x);
  float g = x <= 0.25f ? ((16.0f * x - 12.0f) * x + 4.0f) * x : sqrt(x);
  return background + (2.0f * y - 1.0f) * (g - x);
}

// LayerMode values. Normal uses its simplified expression without conditional colors.
static float3 Overlap(MixerPush p, float3 base, float3 top) {
  if (!Finite(float4(base, 0)) || !Finite(float4(top, 0))) Fail(p);
  if (p.mode == 6)
    return float3(SoftLight(base.x, top.x), SoftLight(base.y, top.y), SoftLight(base.z, top.z));
  float3 b = AcesccToLinearAp1(base);
  float3 f = AcesccToLinearAp1(top);
  if (!Finite(float4(b, 0)) || !Finite(float4(f, 0))) Fail(p);
  float3 linear;
  if (p.mode == 1 || p.mode == 2) {
    float3 lower = LinearAp1ToOkLab(b);
    float3 upper = LinearAp1ToOkLab(f);
    linear = OkLabToLinearAp1(p.mode == 1 ? float3(lower.x, upper.yz) :
                                            float3(upper.x, lower.yz));
  } else if (p.mode == 3) {
    linear = b * f;
  } else if (p.mode == 4) {
    linear = b + f;
  } else if (p.mode == 5) {
    linear = b + f - saturate(b) * saturate(f);
  } else if (p.mode == 7) {
    linear = abs(b - f);
  } else {
    Fail(p);
    return 0;
  }
  if (!Finite(float4(linear, 0))) Fail(p);
  return LinearAp1ToAcescc(linear);
}

[shader("compute")]
[numthreads(16, 16, 1)]
void mixer_combine(uint3 id : SV_DispatchThreadID, uniform MixerPush p) {
  if (id.x >= p.width || id.y >= p.height) return;
  uint i = id.y * p.width + id.x;
  float4 lower = ((float4*)p.prior)[i];
  float4 upper = ((float4*)p.next)[i];
  float a = lower.w;
  float c = upper.w;
  float3 d;
  if (p.mode == 8) {
    // Parallel and a change of reference both add weighted changes.
    d = lower.xyz + upper.xyz;
  } else if (c == 0.0f) {
    d = lower.xyz;
  } else if (a == 0.0f) {
    d = upper.xyz;
  } else if (p.mode == 0) {
    d = (1.0f - c) * lower.xyz + upper.xyz;
  } else {
    float3 r = ReadScene(p.reference, reference_image, id.xy, i).xyz;
    float3 overlap = Overlap(p, r + lower.xyz / a, r + upper.xyz / c);
    d = (1.0f - c) * lower.xyz + (1.0f - a) * upper.xyz + (a * c) * (overlap - r);
  }
  Store(p, i, float4(d, a + (1.0f - a) * c));
}

[shader("compute")]
[numthreads(16, 16, 1)]
void mixer_scene(uint3 id : SV_DispatchThreadID, uniform MixerPush p) {
  if (id.x >= p.width || id.y >= p.height) return;
  uint i = id.y * p.width + id.x;
  float4 r = ReadScene(p.reference, reference_image, id.xy, i);
  Store(p, i, float4(r.xyz + ((float4*)p.prior)[i].xyz, r.w));
}
