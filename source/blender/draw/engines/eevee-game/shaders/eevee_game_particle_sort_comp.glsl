/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_particle_sort)

uint float_to_sortable_uint(float f)
{
  uint u = floatBitsToUint(f);
  return ((u & 0x80000000u) != 0u) ? ~u : (u ^ 0x80000000u);
}

void main()
{
  uint i = gl_GlobalInvocationID.x;
  uint n = uint(sort_len);
  if (i >= n) {
    return;
  }

  if (sort_mode == 0) {
    /* Key build pass: farthest depth gets smallest key so ascending sort puts
     * back-to-front order in [0 .. alive_count - 1], and padding slots receive
     * 0xFFFFFFFF so they always sort strictly to the end. */
    uint alive_count = uint(max(0, counters_buf[alive_counter_idx]));
    if (i < alive_count) {
      uint slot = alive_buf[i];
      float3 pos = particles_buf[slot * 2u + 0u].xyz;
      float depth = dot(pos - cam_pos, cam_fwd);
      sort_keys_buf[i] = float_to_sortable_uint(-depth);
    }
    else {
      sort_keys_buf[i] = 0xFFFFFFFFu;
    }
    return;
  }

  /* Bitonic compare-and-swap step (j, k). */
  uint j = uint(sort_j);
  uint k = uint(sort_k);
  uint ixj = i ^ j;
  if (ixj > i && ixj < n) {
    bool ascending = ((i & k) == 0u);
    uint key_i = sort_keys_buf[i];
    uint key_j = sort_keys_buf[ixj];
    bool swap = ascending ? (key_i > key_j) : (key_i < key_j);
    if (swap) {
      sort_keys_buf[i] = key_j;
      sort_keys_buf[ixj] = key_i;
      uint idx_i = alive_buf[i];
      alive_buf[i] = alive_buf[ixj];
      alive_buf[ixj] = idx_i;
    }
  }
}
