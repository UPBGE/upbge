/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_particle_sort)

/* 128 threads x 2 elements = 256-element local bitonic sort/merge in shared memory (LDS). */
shared uint s_keys[256];
shared uint s_vals[256];

uint float_to_sortable_uint(float f)
{
  uint u = floatBitsToUint(f);
  return ((u & 0x80000000u) != 0u) ? ~u : (u ^ 0x80000000u);
}

void local_compare_swap(uint a, uint b, bool ascending)
{
  uint ka = s_keys[a];
  uint kb = s_keys[b];
  bool swap = ascending ? (ka > kb) : (ka < kb);
  if (swap) {
    s_keys[a] = kb;
    s_keys[b] = ka;
    uint va = s_vals[a];
    s_vals[a] = s_vals[b];
    s_vals[b] = va;
  }
}

void main()
{
  uint n = uint(sort_len);

  if (sort_mode == 0) {
    /* Mode 0: Build depth keys AND run complete bitonic sort for all k <= 256 in shared memory.
     * For sort_len <= 256 this finishes the entire sort in a single dispatch (0 global barriers). */
    uint block_base = gl_WorkGroupID.x * 256u;
    uint lid = gl_LocalInvocationID.x;
    uint i0 = block_base + lid;
    uint i1 = i0 + 128u;
    uint alive_count = uint(max(0, counters_buf[alive_counter_idx]));

    if (i0 < alive_count) {
      uint slot0 = alive_buf[i0];
      float3 pos0 = particles_buf[slot0 * 2u + 0u].xyz;
      s_keys[lid] = float_to_sortable_uint(-(dot(pos0, sort_axis) + sort_bias));
      s_vals[lid] = slot0;
    }
    else {
      s_keys[lid] = 0xFFFFFFFFu;
      s_vals[lid] = 0u;
    }

    if (i1 < alive_count) {
      uint slot1 = alive_buf[i1];
      float3 pos1 = particles_buf[slot1 * 2u + 0u].xyz;
      s_keys[lid + 128u] = float_to_sortable_uint(-(dot(pos1, sort_axis) + sort_bias));
      s_vals[lid + 128u] = slot1;
    }
    else {
      s_keys[lid + 128u] = 0xFFFFFFFFu;
      s_vals[lid + 128u] = 0u;
    }

    for (uint k = 2u; k <= 256u; k <<= 1u) {
      for (uint j = k >> 1u; j > 0u; j >>= 1u) {
        barrier();
        uint low_mask = j - 1u;
        uint a = ((lid & ~low_mask) << 1u) | (lid & low_mask);
        uint b = a | j;
        bool ascending = (((block_base + a) & k) == 0u);
        local_compare_swap(a, b, ascending);
      }
    }

    barrier();
    if (i0 < n) {
      sort_keys_buf[i0] = s_keys[lid];
      alive_buf[i0] = s_vals[lid];
    }
    if (i1 < n) {
      sort_keys_buf[i1] = s_keys[lid + 128u];
      alive_buf[i1] = s_vals[lid + 128u];
    }
    return;
  }

  if (sort_mode == 2) {
    /* Mode 2: Local bitonic merge for outer stage k >= 512, collapsing j = 128..1 into 1 pass. */
    uint block_base = gl_WorkGroupID.x * 256u;
    uint lid = gl_LocalInvocationID.x;
    uint i0 = block_base + lid;
    uint i1 = i0 + 128u;

    s_keys[lid] = (i0 < n) ? sort_keys_buf[i0] : 0xFFFFFFFFu;
    s_vals[lid] = (i0 < n) ? alive_buf[i0] : 0u;
    s_keys[lid + 128u] = (i1 < n) ? sort_keys_buf[i1] : 0xFFFFFFFFu;
    s_vals[lid + 128u] = (i1 < n) ? alive_buf[i1] : 0u;

    bool ascending = ((block_base & uint(sort_k)) == 0u);
    for (uint j = 128u; j > 0u; j >>= 1u) {
      barrier();
      uint low_mask = j - 1u;
      uint a = ((lid & ~low_mask) << 1u) | (lid & low_mask);
      uint b = a | j;
      local_compare_swap(a, b, ascending);
    }

    barrier();
    if (i0 < n) {
      sort_keys_buf[i0] = s_keys[lid];
      alive_buf[i0] = s_vals[lid];
    }
    if (i1 < n) {
      sort_keys_buf[i1] = s_keys[lid + 128u];
      alive_buf[i1] = s_vals[lid + 128u];
    }
    return;
  }

  /* Mode 1: Global compare-and-swap step for k >= 512, j >= 256 (100% active threads). */
  uint tid = gl_GlobalInvocationID.x;
  uint half_n = n >> 1u;
  if (tid >= half_n) {
    return;
  }
  uint j = uint(sort_j);
  uint k = uint(sort_k);
  uint low_mask = j - 1u;
  uint a = ((tid & ~low_mask) << 1u) | (tid & low_mask);
  uint b = a | j;
  bool ascending = ((a & k) == 0u);
  uint key_a = sort_keys_buf[a];
  uint key_b = sort_keys_buf[b];
  bool swap = ascending ? (key_a > key_b) : (key_a < key_b);
  if (swap) {
    sort_keys_buf[a] = key_b;
    sort_keys_buf[b] = key_a;
    uint val_a = alive_buf[a];
    alive_buf[a] = alive_buf[b];
    alive_buf[b] = val_a;
  }
}
