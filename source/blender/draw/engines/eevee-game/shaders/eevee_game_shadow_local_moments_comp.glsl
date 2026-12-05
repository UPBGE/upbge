/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Exponential variance shadow map moments of the local lights' shadow faces, at half the
 * resolution of their atlas: per moments texel the mean of e^(c d) and e^(2 c d) over 2x2
 * atlas texels, d the distance from the light along the face axis over the far plane, linear
 * (the atlas holds reversed perspective depth, whose precision is all near the light).
 *
 * One workgroup layer per shadow face (z = index in the face buffer); the faces of the other
 * atlas and the sun's orthographic cascades are skipped. A face's border texels can be written
 * by its neighbor too: the guard band holds the same geometry, the values agree.
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_shadow_local_moments_compute)

void main()
{
  GameShadowTileData tile = shadow_tile_buf[gl_GlobalInvocationID.z];
  if (tile.atlas != atlas_id || tile.view_proj[3][3] == 1.0) {
    return;
  }
  const int2 msize = imageSize(moments_img);
  int2 origin = int2(floor(tile.atlas_rect.xy * float2(msize)));
  int2 size = int2(ceil(tile.atlas_rect.zw * float2(msize))) + 1;
  if (any(greaterThanEqual(int2(gl_GlobalInvocationID.xy), size))) {
    return;
  }
  int2 px = origin + int2(gl_GlobalInvocationID.xy);
  if (any(greaterThanEqual(px, msize))) {
    return;
  }

  /* Depth terms of the face projection (see shadow_tile_sample_soft): ndc z = -A + B / t, t the
   * distance along the face axis; the far plane is at ndc z = 1. */
  float4x4 vp = tile.view_proj;
  float4 r2 = float4(vp[0][2], vp[1][2], vp[2][2], vp[3][2]);
  float4 r3 = float4(vp[0][3], vp[1][3], vp[2][3], vp[3][3]);
  float A = -dot(r2.xyz, r3.xyz);
  float B = r2.w + A * r3.w;
  float inv_far = (A + 1.0) / B;

  float2 m = float2(0.0);
  for (int i = 0; i < 4; i++) {
    float stored = texelFetch(atlas_depth_tx, px * 2 + int2(i & 1, i >> 1), 0).r;
    float t = B / ((1.0 - 2.0 * stored) + A);
    float d = clamp(t * inv_far, 0.0, 1.0);
    float w = exp(evsm_exponent * d);
    m += float2(w, w * w);
  }
  imageStore(moments_img, px, float4(m * 0.25, 0.0, 0.0));
}
