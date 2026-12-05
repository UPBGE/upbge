/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Exponential variance shadow map moments of the sun cascades (the bottom row of the static
 * atlas): per texel e^(c d) and e^(2 c d), d the linear depth from the light in [0, 1] (the
 * cascades are orthographic, the atlas holds 1 - d). Averaged by the mip chain, they give the
 * mean and variance of the warped depth over any power of two footprint, which bound the
 * occluded fraction (Chebyshev) for the variance soft shadow filter.
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_shadow_moments_compute)

void main()
{
  const int2 px = int2(gl_GlobalInvocationID.xy);
  if (any(greaterThanEqual(px, imageSize(moments_img)))) {
    return;
  }
  float d = 1.0 - texelFetch(atlas_depth_tx, px, 0).r;
  float w = exp(evsm_exponent * d);
  imageStore(moments_img, px, float4(w, w * w, 0.0, 0.0));
}
