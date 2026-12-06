/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Automatic exposure, step 1: histogram of the scene-linear luminance.
 *
 * One thread per 2x2 block of the HDR color (render resolution, before the anti-aliasing), the
 * top left pixel of it: a quarter of the pixels meter the image as well as all of them. The bins
 * are uniform in log2 luminance over [EXPOSURE_LOG_MIN, EXPOSURE_LOG_MAX]; empty pixels (black)
 * are not counted. Each group fills a histogram in shared memory, then adds it to the global one,
 * which the adapt pass reads and clears.
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_exposure_histogram)

/* Literal sizes: `shared` declarations are hoisted above the defines. */
shared uint local_histogram[64];

void main()
{
  const uint local_index = gl_LocalInvocationIndex;
  if (local_index < EXPOSURE_BINS) {
    local_histogram[local_index] = 0u;
  }
  barrier();

  const int2 texel = int2(gl_GlobalInvocationID.xy) * 2;
  const int2 extent = textureSize(color_tx, 0);
  if (all(lessThan(texel, extent))) {
    const float3 color = texelFetch(color_tx, texel, 0).rgb;
    const float luminance = dot(max(color, float3(0.0)), luminance_coefficients);
    if (luminance > 1e-6) {
      const float t = (log2(luminance) - EXPOSURE_LOG_MIN) /
                      (EXPOSURE_LOG_MAX - EXPOSURE_LOG_MIN);
      const uint bin = uint(clamp(int(t * float(EXPOSURE_BINS)), 0, EXPOSURE_BINS - 1));
      atomicAdd(local_histogram[bin], 1u);
    }
  }
  barrier();

  if (local_index < EXPOSURE_BINS) {
    const uint count = local_histogram[local_index];
    if (count != 0u) {
      atomicAdd(exposure_buf[local_index], count);
    }
  }
}
