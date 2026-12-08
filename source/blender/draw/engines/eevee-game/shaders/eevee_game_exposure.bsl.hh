/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Automatic exposure: a luminance histogram of the HDR color (2x2 pixels a thread), then the
 * average of its middle part and the adaptation toward it, one group of 64 (the bins).
 * exposure_buf: the bins, then the slots EXPOSURE_SLOT_* (eevee_game_shader_shared.hh).
 */

#include "eevee_game_shader_defines.hh"
#include "eevee_game_shader_shared.hh"
#include "gpu_shader_compat.hh"

namespace eevee_game::exposure {

struct Histogram {
  [[sampler(0)]] sampler2D color_tx;
  [[storage(0, read_write)]] uint (&exposure_buf)[];
  [[push_constant]] const float3 luminance_coefficients;

  [[shared]] uint local_histogram[EXPOSURE_BINS];
};

[[compute, local_size(16, 16)]]
void histogram_main([[resource_table]] Histogram &srt,
                    [[global_invocation_id]] const uint3 global_id,
                    [[local_invocation_index]] const uint local_index)
{
  if (local_index < EXPOSURE_BINS) {
    srt.local_histogram[local_index] = 0u;
  }
  barrier();

  const int2 texel = int2(global_id.xy) * 2;
  const int2 extent = textureSize(srt.color_tx, 0);
  if (all(lessThan(texel, extent))) {
    const float3 color = texelFetch(srt.color_tx, texel, 0).rgb;
    const float luminance = dot(max(color, float3(0.0f)), srt.luminance_coefficients);
    if (luminance > 1e-6f) {
      const float t = (log2(luminance) - EXPOSURE_LOG_MIN) / (EXPOSURE_LOG_MAX - EXPOSURE_LOG_MIN);
      const uint bin = uint(clamp(int(t * float(EXPOSURE_BINS)), 0, EXPOSURE_BINS - 1));
      atomicAdd(srt.local_histogram[bin], 1u);
    }
  }
  barrier();

  if (local_index < EXPOSURE_BINS) {
    const uint count = srt.local_histogram[local_index];
    if (count != 0u) {
      atomicAdd(srt.exposure_buf[local_index], count);
    }
  }
}

struct Adapt {
  [[storage(0, read_write)]] uint (&exposure_buf)[];
  /* Minimum and maximum (stops), rates toward a brighter and a darker image (1/s). */
  [[push_constant]] const float4 limits;
  [[push_constant]] const float delta_time;
  [[push_constant]] const int snap;

  [[shared]] uint histogram[EXPOSURE_BINS];
};

[[compute, local_size(EXPOSURE_BINS)]]
void adapt_main([[resource_table]] Adapt &srt, [[local_invocation_index]] const uint bin)
{
  srt.histogram[bin] = srt.exposure_buf[bin];
  barrier();

  if (bin == 0u) {
    uint total = 0u;
    for (int i = 0; i < EXPOSURE_BINS; i++) {
      total += srt.histogram[i];
    }

    const bool valid = srt.exposure_buf[EXPOSURE_SLOT_VALID] != 0u;
    float stops = valid ? uintBitsToFloat(srt.exposure_buf[EXPOSURE_SLOT_STOPS]) : 0.0f;

    /* An empty image (nothing drawn, all black) keeps the last exposure. */
    if (total != 0u) {
      const float low = float(total) * EXPOSURE_LOW;
      const float high = float(total) * EXPOSURE_HIGH;
      const float bin_width = (EXPOSURE_LOG_MAX - EXPOSURE_LOG_MIN) / float(EXPOSURE_BINS);
      float accumulated = 0.0f;
      float weight_sum = 0.0f;
      float log_sum = 0.0f;
      for (int i = 0; i < EXPOSURE_BINS; i++) {
        const float count = float(srt.histogram[i]);
        /* Part of this bin's pixels inside [low, high] of the sorted luminances. */
        const float weight = max(0.0f, min(accumulated + count, high) - max(accumulated, low));
        accumulated += count;
        weight_sum += weight;
        log_sum += weight * (EXPOSURE_LOG_MIN + (float(i) + 0.5f) * bin_width);
      }
      const float average_log = log_sum / max(weight_sum, 1e-6f);

      const float target = clamp(log2(0.18f) - average_log, srt.limits.x, srt.limits.y);
      srt.exposure_buf[EXPOSURE_SLOT_TARGET] = floatBitsToUint(target);
      const float distance = target - stops;
      /* Exposure going down: the image got brighter. */
      const float speed = (distance < 0.0f) ? srt.limits.z : srt.limits.w;
      if (!valid || srt.snap != 0 || speed <= 0.0f) {
        stops = target;
      }
      else if (abs(distance) > EXPOSURE_EXPONENTIAL_DISTANCE) {
        stops += sign(distance) * min(speed * srt.delta_time, abs(distance));
      }
      else {
        /* Same slope as the linear part at the boundary. */
        const float rate = speed / EXPOSURE_EXPONENTIAL_DISTANCE;
        stops += distance * (1.0f - exp(-srt.delta_time * rate));
      }
    }

    srt.exposure_buf[EXPOSURE_SLOT_STOPS] = floatBitsToUint(stops);
    srt.exposure_buf[EXPOSURE_SLOT_LINEAR] = floatBitsToUint(exp2(stops));
    srt.exposure_buf[EXPOSURE_SLOT_VALID] = (total != 0u || valid) ? 1u : 0u;
  }
  barrier();

  srt.exposure_buf[bin] = 0u;
}

}  // namespace eevee_game::exposure

PipelineCompute eevee_game_exposure_histogram(eevee_game::exposure::histogram_main);
PipelineCompute eevee_game_exposure_adapt(eevee_game::exposure::adapt_main);
