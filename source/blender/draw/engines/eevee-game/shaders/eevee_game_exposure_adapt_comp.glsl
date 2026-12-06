/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Automatic exposure, step 2: one group of EXPOSURE_BINS threads.
 *
 * Averages log2 luminance over the histogram between the EXPOSURE_LOW and EXPOSURE_HIGH fractions
 * of the counted pixels (a few lamps or the sun do not darken the image, a few black pixels do
 * not brighten it), exposes that average to middle gray (0.18), clamps to the scene limits and
 * moves the current exposure toward it at its own speed toward a brighter and a darker image:
 * linearly (speed in stops per second) while farther than EXPOSURE_EXPONENTIAL_DISTANCE, then
 * exponentially, so that large changes end in a predictable time and small ones settle smoothly.
 * The result stays in the buffer for the present pass and the next frame; the histogram is
 * cleared for the next frame.
 *
 * exposure_buf layout: [0, EXPOSURE_BINS) histogram, then EXPOSURE_SLOT_STOPS (current exposure,
 * float bits), EXPOSURE_SLOT_LINEAR (2^stops, float bits), EXPOSURE_SLOT_VALID (1 once set),
 * EXPOSURE_SLOT_TARGET (metered exposure of this frame, float bits).
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_exposure_adapt)

/* Literal sizes: `shared` declarations are hoisted above the defines. */
shared uint histogram[64];

void main()
{
  const uint bin = gl_LocalInvocationIndex;
  histogram[bin] = exposure_buf[bin];
  barrier();

  if (bin == 0u) {
    uint total = 0u;
    for (int i = 0; i < EXPOSURE_BINS; i++) {
      total += histogram[i];
    }

    const bool valid = exposure_buf[EXPOSURE_SLOT_VALID] != 0u;
    float stops = valid ? uintBitsToFloat(exposure_buf[EXPOSURE_SLOT_STOPS]) : 0.0;

    /* An empty image (nothing drawn, all black) keeps the last exposure. */
    if (total != 0u) {
      const float low = float(total) * EXPOSURE_LOW;
      const float high = float(total) * EXPOSURE_HIGH;
      const float bin_width = (EXPOSURE_LOG_MAX - EXPOSURE_LOG_MIN) / float(EXPOSURE_BINS);
      float accumulated = 0.0;
      float weight_sum = 0.0;
      float log_sum = 0.0;
      for (int i = 0; i < EXPOSURE_BINS; i++) {
        const float count = float(histogram[i]);
        /* Part of this bin's pixels inside [low, high] of the sorted luminances. */
        const float weight = max(0.0, min(accumulated + count, high) - max(accumulated, low));
        accumulated += count;
        weight_sum += weight;
        log_sum += weight * (EXPOSURE_LOG_MIN + (float(i) + 0.5) * bin_width);
      }
      const float average_log = log_sum / max(weight_sum, 1e-6);

      const float target = clamp(log2(0.18) - average_log, limits.x, limits.y);
      exposure_buf[EXPOSURE_SLOT_TARGET] = floatBitsToUint(target);
      const float distance = target - stops;
      /* Exposure going down: the image got brighter. */
      const float speed = (distance < 0.0) ? limits.z : limits.w;
      if (!valid || snap != 0 || speed <= 0.0) {
        stops = target;
      }
      else if (abs(distance) > EXPOSURE_EXPONENTIAL_DISTANCE) {
        stops += sign(distance) * min(speed * delta_time, abs(distance));
      }
      else {
        /* Same slope as the linear part at the boundary. */
        const float rate = speed / EXPOSURE_EXPONENTIAL_DISTANCE;
        stops += distance * (1.0 - exp(-delta_time * rate));
      }
    }

    exposure_buf[EXPOSURE_SLOT_STOPS] = floatBitsToUint(stops);
    exposure_buf[EXPOSURE_SLOT_LINEAR] = floatBitsToUint(exp2(stops));
    exposure_buf[EXPOSURE_SLOT_VALID] = (total != 0u || valid) ? 1u : 0u;
  }
  barrier();

  exposure_buf[bin] = 0u;
}
