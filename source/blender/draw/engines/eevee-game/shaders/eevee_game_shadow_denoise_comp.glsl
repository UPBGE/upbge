/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Sun soft shadow denoise: 5x5 cross bilateral filter of the PCSS mask.
 *
 * The soft filter takes 16 taps on a disk turned per pixel: in a wide penumbra that is a
 * dither, which a temporal resolve averages over frames and which nothing averages without
 * one (or in a one sample F12). Neighbors on the same surface (close view depth) are averaged;
 * across a depth discontinuity they are not, so the shadow does not bleed onto the occluder.
 * Fully lit and fully shadowed neighborhoods are left as they are.
 *
 * Input: R = shadow factor, G = view depth (0 for the sky), from the PCSS pass.
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_shadow_denoise_compute)

void main()
{
  const int2 px = int2(gl_GlobalInvocationID.xy);
  const int2 res = imageSize(shadow_mask_img);
  if (any(greaterThanEqual(px, res))) {
    return;
  }

  float2 center = texelFetch(shadow_raw_tx, px, 0).rg;
  if (center.g <= 0.0 || use_filter == 0) {
    imageStore(shadow_mask_img, px, float4(center.r));
    return;
  }

  /* Relative depth tolerance: a surface seen at a grazing angle changes depth by a few percent
   * per pixel at most at the distances the shadows cover. */
  float inv_tolerance = 1.0 / (0.02 * center.g);
  float sum = 0.0;
  float weight = 0.0;
  float lo = 1.0, hi = 0.0;
  for (int y = -2; y <= 2; y++) {
    for (int x = -2; x <= 2; x++) {
      int2 p = clamp(px + int2(x, y), int2(0), res - 1);
      float2 s = texelFetch(shadow_raw_tx, p, 0).rg;
      float w = max(0.0, 1.0 - abs(s.g - center.g) * inv_tolerance);
      /* Spatial falloff: the outer ring counts half. */
      w *= (abs(x) == 2 || abs(y) == 2) ? 0.5 : 1.0;
      sum += s.r * w;
      weight += w;
      lo = min(lo, s.r);
      hi = max(hi, s.r);
    }
  }
  float result = (hi - lo < 1e-3) ? center.r : sum / max(weight, 1e-6);
  imageStore(shadow_mask_img, px, float4(result));
}
