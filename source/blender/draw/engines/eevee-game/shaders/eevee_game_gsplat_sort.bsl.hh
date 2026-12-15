/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Sort of the gaussian splats of an object, far to near, for the view that draws them: the
 * splats are alpha blended, so the order of the draw is the order of the blend.
 *
 * Counting sort over the view depth of the center of each splat, quantized in
 * GSPLAT_SORT_BINS bins between the nearest and the farthest corner of the object bounds:
 *  1. `histogram`: how many splats fall in each bin,
 *  2. `scan`: first rank of each bin (exclusive prefix sum),
 *  3. `scatter`: each splat takes the next rank of its bin; `order[rank] = splat`.
 * The splats of a same bin come in any order: they are less than a bin of depth apart.
 */

#include "draw_gsplat_lib.bsl.hh"
#include "eevee_game_shader_defines.hh"
#include "gpu_shader_compat.hh"

namespace eevee_game::gsplat_sort {

/* The bin of a splat: 0 is the farthest. */
uint depth_bin(float3 mean, float4x4 object_to_view, float far_depth, float bins_per_depth)
{
  /* Distance in front of the camera. */
  const float depth = -(object_to_view * float4(mean, 1.0f)).z;
  const float bin = (far_depth - depth) * bins_per_depth;
  return uint(clamp(bin, 0.0f, float(GSPLAT_SORT_BINS - 1)));
}

struct Histogram {
  [[uniform(DRW_OBJ_DATA_INFO_UBO_SLOT)]] const GSplatInfos &infos;
  [[storage(0, read)]] const uint4 (&shape_data)[];
  [[storage(1, read_write)]] uint (&histogram)[];

  /* Object space to view space. */
  [[push_constant]] const float4x4 object_to_view;
  /* View depth of the farthest point of the object, and bins per unit of depth. */
  [[push_constant]] const float far_depth;
  [[push_constant]] const float bins_per_depth;
  [[push_constant]] const int start;
  [[push_constant]] const int count;
};

[[compute, local_size(GSPLAT_SORT_GROUP_SIZE)]]
void histogram_main([[resource_table]] Histogram &srt,
                    [[global_invocation_id]] const uint3 global_id)
{
  const int splat = int(global_id.x) + srt.start;
  if (splat >= srt.count) {
    return;
  }
  const float3 mean = draw::gsplat::detail::unpack_gaussian_mean(srt.shape_data[splat],
                                                                  srt.infos.splat_mean_range);
  const uint bin = depth_bin(mean, srt.object_to_view, srt.far_depth, srt.bins_per_depth);
  atomicAdd(srt.histogram[bin], 1u);
}

struct Scan {
  [[storage(1, read_write)]] uint (&histogram)[];

  [[shared]] uint totals[GSPLAT_SORT_SCAN_SIZE];
};

/* One group: each thread owns a slice of the bins, the slices are scanned together. */
[[compute, local_size(GSPLAT_SORT_SCAN_SIZE)]]
void scan_main([[resource_table]] Scan &srt, [[local_invocation_index]] const uint thread)
{
  const uint base = thread * uint(GSPLAT_SORT_SCAN_SLICE);

  uint sum = 0u;
  for (uint i = 0u; i < uint(GSPLAT_SORT_SCAN_SLICE); i++) {
    sum += srt.histogram[base + i];
  }
  srt.totals[thread] = sum;
  barrier();

  /* Inclusive scan of the slice totals (Hillis-Steele). */
  for (uint stride = 1u; stride < uint(GSPLAT_SORT_SCAN_SIZE); stride <<= 1u) {
    uint value = srt.totals[thread];
    if (thread >= stride) {
      value += srt.totals[thread - stride];
    }
    barrier();
    srt.totals[thread] = value;
    barrier();
  }

  /* Exclusive: what the slices before this one hold. */
  uint running = srt.totals[thread] - sum;
  for (uint i = 0u; i < uint(GSPLAT_SORT_SCAN_SLICE); i++) {
    const uint count = srt.histogram[base + i];
    srt.histogram[base + i] = running;
    running += count;
  }
}

struct Scatter {
  [[uniform(DRW_OBJ_DATA_INFO_UBO_SLOT)]] const GSplatInfos &infos;
  [[storage(0, read)]] const uint4 (&shape_data)[];
  [[storage(1, read_write)]] uint (&histogram)[];
  [[storage(2, write)]] uint (&order)[];

  [[push_constant]] const float4x4 object_to_view;
  [[push_constant]] const float far_depth;
  [[push_constant]] const float bins_per_depth;
  [[push_constant]] const int start;
  [[push_constant]] const int count;
};

[[compute, local_size(GSPLAT_SORT_GROUP_SIZE)]]
void scatter_main([[resource_table]] Scatter &srt, [[global_invocation_id]] const uint3 global_id)
{
  const int splat = int(global_id.x) + srt.start;
  if (splat >= srt.count) {
    return;
  }
  const float3 mean = draw::gsplat::detail::unpack_gaussian_mean(srt.shape_data[splat],
                                                                  srt.infos.splat_mean_range);
  const uint bin = depth_bin(mean, srt.object_to_view, srt.far_depth, srt.bins_per_depth);
  const uint rank = atomicAdd(srt.histogram[bin], 1u);
  srt.order[rank] = uint(splat);
}

}  // namespace eevee_game::gsplat_sort

/* clang-format off */

PipelineCompute eevee_game_gsplat_sort_histogram(eevee_game::gsplat_sort::histogram_main);
PipelineCompute eevee_game_gsplat_sort_scan(eevee_game::gsplat_sort::scan_main);
PipelineCompute eevee_game_gsplat_sort_scatter(eevee_game::gsplat_sort::scatter_main);

/* clang-format on */
