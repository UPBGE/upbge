/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Exponential variance shadow map moments of the local lights' shadow faces, at full, half
 * or a quarter of the resolution of their atlas: per moments texel the mean of e^(c d) and
 * e^(2 c d) over the atlas texels it covers, d the distance from the light along the face axis
 * over the far plane, linear (the atlas holds reversed perspective depth, whose precision is all
 * near the light).
 *
 * One workgroup layer per shadow face (z = index in the face buffer); the faces of the other
 * atlas and the sun's orthographic cascades are skipped.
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
  /* Faces are a multiple of 4 atlas texels at aligned origins: whole moments texels. */
  int2 origin = int2(round(tile.atlas_rect.xy * float2(msize)));
  int2 size = int2(round(tile.atlas_rect.zw * float2(msize)));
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

  /* Atlas texels per moments texel: 1, 2 or 4 (the variance resolution option). */
  const int ratio = max(textureSize(atlas_depth_tx, 0).x / msize.x, 1);
  float2 m = float2(0.0);
  for (int y = 0; y < ratio; y++) {
    for (int x = 0; x < ratio; x++) {
      float stored = texelFetch(atlas_depth_tx, px * ratio + int2(x, y), 0).r;
      float t = B / ((1.0 - 2.0 * stored) + A);
      float d = clamp(t * inv_far, 0.0, 1.0);
      float w = exp(evsm_exponent * d);
      m += float2(w, w * w);
    }
  }
  imageStore(moments_img, px, float4(m / float(ratio * ratio), 0.0, 0.0));
}
