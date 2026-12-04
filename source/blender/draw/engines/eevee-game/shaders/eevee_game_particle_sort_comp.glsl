/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_particle_sort)

/* 512 threads x 2 elements = 1024-element local bitonic sort/merge in shared memory (LDS).
 * Must match GAME_PARTICLE_SORT_BLOCK in eevee_game_particles.cc. */
#define SORT_BLOCK 1024u
#define SORT_HALF 512u

shared uint s_keys[1024]; /* SORT_BLOCK */
shared uint s_vals[1024]; /* SORT_BLOCK */

uint float_to_sortable_uint(float f)
{
  uint u = floatBitsToUint(f);
  return ((u & 0x80000000u) != 0u) ? ~u : (u ^ 0x80000000u);
}

uint ceil_pow2(uint v)
{
  if (v <= 1u) {
    return 1u;
  }
  return 1u << uint(findMSB(v - 1u) + 1);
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
  uint alive_count = uint(max(0, counters_buf[alive_counter_idx]));
  /* Only [0, m) has to be sorted: entries from alive_count up are sentinel keys (max value), so
   * every compare-and-swap touching indices >= m, and every stage k > m, is a no-op. */
  uint m = min(n, max(SORT_BLOCK, ceil_pow2(alive_count)));

  if (sort_mode == 0) {
    /* Mode 0: Build depth keys AND run complete bitonic sort for all k <= SORT_BLOCK in shared
     * memory. For sort_len <= SORT_BLOCK this finishes the entire sort in a single dispatch. */
    uint block_base = gl_WorkGroupID.x * SORT_BLOCK;
    if (block_base >= m) {
      return; /* Uniform per workgroup. */
    }
    uint lid = gl_LocalInvocationID.x;
    uint i0 = block_base + lid;
    uint i1 = i0 + SORT_HALF;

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
      s_keys[lid + SORT_HALF] = float_to_sortable_uint(-(dot(pos1, sort_axis) + sort_bias));
      s_vals[lid + SORT_HALF] = slot1;
    }
    else {
      s_keys[lid + SORT_HALF] = 0xFFFFFFFFu;
      s_vals[lid + SORT_HALF] = 0u;
    }

    for (uint k = 2u; k <= SORT_BLOCK; k <<= 1u) {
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
      sort_keys_buf[i1] = s_keys[lid + SORT_HALF];
      alive_buf[i1] = s_vals[lid + SORT_HALF];
    }
    return;
  }

  if (sort_mode == 2) {
    /* Mode 2: Local bitonic merge for outer stage k > SORT_BLOCK, collapsing
     * j = SORT_HALF..1 into one pass. */
    uint block_base = gl_WorkGroupID.x * SORT_BLOCK;
    if (uint(sort_k) > m || block_base >= m) {
      return; /* Uniform per workgroup. */
    }
    uint lid = gl_LocalInvocationID.x;
    uint i0 = block_base + lid;
    uint i1 = i0 + SORT_HALF;

    s_keys[lid] = (i0 < n) ? sort_keys_buf[i0] : 0xFFFFFFFFu;
    s_vals[lid] = (i0 < n) ? alive_buf[i0] : 0u;
    s_keys[lid + SORT_HALF] = (i1 < n) ? sort_keys_buf[i1] : 0xFFFFFFFFu;
    s_vals[lid + SORT_HALF] = (i1 < n) ? alive_buf[i1] : 0u;

    bool ascending = ((block_base & uint(sort_k)) == 0u);
    for (uint j = SORT_HALF; j > 0u; j >>= 1u) {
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
      sort_keys_buf[i1] = s_keys[lid + SORT_HALF];
      alive_buf[i1] = s_vals[lid + SORT_HALF];
    }
    return;
  }

  /* Mode 1: Global compare-and-swap step for k > SORT_BLOCK, j >= SORT_BLOCK. */
  uint tid = gl_GlobalInvocationID.x;
  uint j = uint(sort_j);
  uint k = uint(sort_k);
  if (k > m || tid >= (m >> 1u)) {
    return;
  }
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
