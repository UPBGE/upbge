/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_particle_slice)

uint float_to_sortable_uint(float f)
{
  uint u = floatBitsToUint(f);
  return ((u & 0x80000000u) != 0u) ? ~u : (u ^ 0x80000000u);
}

float sortable_uint_to_float(uint u)
{
  uint bits = ((u & 0x80000000u) != 0u) ? (u ^ 0x80000000u) : ~u;
  return uintBitsToFloat(bits);
}

uint lower_bound_key(uint n, uint target)
{
  uint lo = 0u;
  uint hi = n;
  while (lo < hi) {
    uint mid = (lo + hi) >> 1u;
    if (sort_keys_buf[mid] < target) {
      lo = mid + 1u;
    }
    else {
      hi = mid;
    }
  }
  return lo;
}

void write_draw_cmd(uint lane, uint v_len, uint inst_len, uint v_first, uint inst_first, int indexed)
{
  uint w3 = (indexed != 0) ? 0u : inst_first;
  uint w4 = (indexed != 0) ? inst_first : 0u;
  if (lane == 0u) {
    slice_cmd_0[0u] = v_len;
    slice_cmd_0[1u] = inst_len;
    slice_cmd_0[2u] = v_first;
    slice_cmd_0[3u] = w3;
    slice_cmd_0[4u] = w4;
    slice_cmd_0[5u] = 0u;
    slice_cmd_0[6u] = 0u;
    slice_cmd_0[7u] = 0u;
  }
  else if (lane == 1u) {
    slice_cmd_1[0u] = v_len;
    slice_cmd_1[1u] = inst_len;
    slice_cmd_1[2u] = v_first;
    slice_cmd_1[3u] = w3;
    slice_cmd_1[4u] = w4;
    slice_cmd_1[5u] = 0u;
    slice_cmd_1[6u] = 0u;
    slice_cmd_1[7u] = 0u;
  }
  else if (lane == 2u) {
    slice_cmd_2[0u] = v_len;
    slice_cmd_2[1u] = inst_len;
    slice_cmd_2[2u] = v_first;
    slice_cmd_2[3u] = w3;
    slice_cmd_2[4u] = w4;
    slice_cmd_2[5u] = 0u;
    slice_cmd_2[6u] = 0u;
    slice_cmd_2[7u] = 0u;
  }
  else if (lane == 3u) {
    slice_cmd_3[0u] = v_len;
    slice_cmd_3[1u] = inst_len;
    slice_cmd_3[2u] = v_first;
    slice_cmd_3[3u] = w3;
    slice_cmd_3[4u] = w4;
    slice_cmd_3[5u] = 0u;
    slice_cmd_3[6u] = 0u;
    slice_cmd_3[7u] = 0u;
  }
}

void main()
{
  uint lid = gl_LocalInvocationID.x;
  uint alive = (alive_counter_idx >= 0) ? uint(max(0, counters_buf[alive_counter_idx])) :
                                          uint(max(0, cpu_alive_count));

  if (slice_mode == 0) {
    /* Mode 0: Reduce this emitter's sorted [min_key, max_key] into global_bounds_buf[0..1]. */
    if (lid == 0u && alive > 0u) {
      uint k_min = sort_keys_buf[0u];
      uint k_max = sort_keys_buf[alive - 1u];
      atomicMin(global_bounds_buf[0], k_min);
      atomicMax(global_bounds_buf[1], k_max);
    }
    return;
  }

  if (slice_mode == 2) {
    /* Mode 2: Temporally smooth global [z_min, z_max] so outlier spawns/deaths never jolt
     * all slice boundaries across overlapping emitters on a single frame. */
    if (lid == 0u) {
      uint g_min = global_bounds_buf[0];
      uint g_max = global_bounds_buf[1];
      if (g_min < g_max) {
        float cur_min = sortable_uint_to_float(g_min);
        float cur_max = sortable_uint_to_float(g_max);
        float prev_min = smooth_bounds_buf[0];
        float prev_max = smooth_bounds_buf[1];
        if (prev_min >= prev_max || abs(cur_min - prev_min) > 20.0f ||
            abs(cur_max - prev_max) > 20.0f)
        {
          smooth_bounds_buf[0] = cur_min;
          smooth_bounds_buf[1] = cur_max;
        }
        else {
          float a_min = (cur_min < prev_min) ? 0.15f : 0.03f;
          float a_max = (cur_max > prev_max) ? 0.15f : 0.03f;
          smooth_bounds_buf[0] = mix(prev_min, cur_min, a_min);
          smooth_bounds_buf[1] = mix(prev_max, cur_max, a_max);
        }
      }
    }
    return;
  }

  /* Mode 1: Partition sorted [0, alive) into slice_count contiguous depth slices via binary
   * search on sort_keys_buf[], writing 4 disjoint DrawCommand buffers per dispatch. */
  uint s_count = uint(max(1, slice_count));
  uint s = uint(slice_base) + lid;
  if (s >= s_count) {
    return;
  }

  uint lo = 0u;
  uint hi = 0u;
  if (alive > 0u) {
    float z_min = smooth_bounds_buf[0];
    float z_max = smooth_bounds_buf[1];
    if (z_min >= z_max) {
      lo = (s == 0u) ? 0u : alive;
      hi = alive;
    }
    else {
      float inv_s = 1.0f / float(s_count);
      if (s == 0u) {
        lo = 0u;
      }
      else {
        uint k_lo = float_to_sortable_uint(mix(z_min, z_max, float(s) * inv_s));
        lo = lower_bound_key(alive, k_lo);
      }
      if (s + 1u >= s_count) {
        hi = alive;
      }
      else {
        uint k_hi = float_to_sortable_uint(mix(z_min, z_max, float(s + 1u) * inv_s));
        hi = lower_bound_key(alive, k_hi);
      }
    }
  }

  uint count = (hi > lo) ? (hi - lo) : 0u;
  write_draw_cmd(lid, uint(vertex_len), count, uint(vertex_first), lo, is_indexed);
}
