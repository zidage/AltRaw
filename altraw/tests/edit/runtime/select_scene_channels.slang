//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

struct ChannelInputs {
  float4* first;
  float4* second;
  float4* result;
  uint count;
};

[shader("compute")]
[numthreads(64, 1, 1)]
void select_scene_channels(uint3 id: SV_DispatchThreadID, uniform ChannelInputs inputs) {
  if (id.x >= inputs.count) return;
  const float4 a = inputs.first[id.x];
  const float4 b = inputs.second[id.x];
  inputs.result[id.x] = float4(a.r, b.g, a.b, b.a);
}
