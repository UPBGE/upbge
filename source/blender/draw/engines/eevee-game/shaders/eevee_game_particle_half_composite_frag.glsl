/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Composites the half-resolution transparent particle layer over the full-resolution color.
 *
 * The layer holds premultiplied radiance in rgb and accumulated coverage in a (the same
 * "over" blending the particles use), so drawing it with premultiplied alpha blending gives
 * dst = layer.rgb + dst * (1 - layer.a).
 *
 * Upsampling is bilateral: the 4 nearest half-resolution texels are weighted bilinearly and by
 * how close their depth is to this pixel's full-resolution depth, so foreground edges don't
 * bleed particle colour onto the background (and vice versa).
 */

#include "infos/eevee_game_infos.hh"

FRAGMENT_SHADER_CREATE_INFO(eevee_game_particle_half_composite)

void main()
{
  int2 full_px = int2(gl_FragCoord.xy);
  float d_full = texelFetch(depth_tx, full_px, 0).r;

  int2 half_size = textureSize(half_color_tx, 0);
  float2 hc = gl_FragCoord.xy * 0.5f - 0.5f;
  int2 h0 = int2(floor(hc));
  float2 f = hc - float2(h0);

  float4 acc = float4(0.0f);
  float wsum = 0.0f;
  for (int y = 0; y < 2; y++) {
    for (int x = 0; x < 2; x++) {
      int2 hp = clamp(h0 + int2(x, y), int2(0), half_size - 1);
      float w_bilinear = ((x == 0) ? (1.0f - f.x) : f.x) * ((y == 0) ? (1.0f - f.y) : f.y);
      float d_half = texelFetch(half_depth_tx, hp, 0).r;
      /* Reversed-Z depths are tiny in the distance: compare relatively. */
      float rel = abs(d_full - d_half) / max(max(d_full, d_half), 1e-7f);
      float w = max(w_bilinear, 1e-3f) / (1e-3f + rel * 64.0f);
      acc += texelFetch(half_color_tx, hp, 0) * w;
      wsum += w;
    }
  }
  out_color = (wsum > 0.0f) ? (acc / wsum) : float4(0.0f);
}
