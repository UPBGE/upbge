/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Back-to-front sort of the alive list: stable LSD radix sort, 3 passes of 8 bits over 24-bit
 * depth keys (top 24 bits of the sortable float, ~15 mantissa bits of precision).
 *
 * sort_mode:
 *   0 KEYS:    vals_in = alive list -> keys_out / vals_out (depth key, slot), one thread each.
 *   1 HIST:    per-workgroup digit histogram of RADIX_ELEMS consecutive keys -> hist_buf,
 *              stored digit-major (hist_buf[digit * radix_groups + group]).
 *   2 SCAN:    single workgroup, exclusive prefix sum over the whole hist_buf.
 *   3 SCATTER: stable scatter keys_in/vals_in -> keys_out/vals_out. Each workgroup walks its
 *              elements in order, 256 at a time; the rank among equal digits inside a batch
 *              comes from per-digit bit masks (bitCount), so the order is preserved.
 *
 * Elements are [0, alive count); everything beyond is ignored.
 * Must match GAME_PARTICLE_RADIX_* in eevee_game_particles.cc.
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_particle_sort)

#define RADIX_THREADS 256u
#define RADIX_BATCHES 8u /* RADIX_ELEMS = RADIX_THREADS * RADIX_BATCHES = 2048. */

shared uint s_bins[256];   /* RADIX_THREADS: histogram / running digit offsets / scan. */
shared uint s_masks[2048]; /* 256 digits x 8 words of 32 bits (one bit per batch thread). */

uint float_to_sortable_uint(float f)
{
  uint u = floatBitsToUint(f);
  return ((u & 0x80000000u) != 0u) ? ~u : (u ^ 0x80000000u);
}

void main()
{
  uint lid = gl_LocalInvocationID.x;
  uint group = gl_WorkGroupID.x;
  uint alive = uint(max(0, counters_buf[alive_counter_idx]));
  uint num_groups = uint(radix_groups);
  uint shift = uint(radix_shift);

  if (sort_mode == 0) {
    uint i = gl_GlobalInvocationID.x;
    if (i < alive) {
      uint slot = vals_in[i];
      float3 pos = particles_buf[slot * 2u + 0u].xyz;
      /* Farthest first: ascending keys of -depth. Low 8 bits dropped (not sorted), which keeps
       * the stored keys exactly monotonic for the depth-slice binary searches. */
      keys_out[i] = float_to_sortable_uint(-(dot(pos, sort_axis) + sort_bias)) & 0xFFFFFF00u;
      vals_out[i] = slot;
    }
    return;
  }

  if (sort_mode == 1) {
    s_bins[lid] = 0u;
    barrier();
    uint base = group * RADIX_THREADS * RADIX_BATCHES;
    for (uint k = 0u; k < RADIX_BATCHES; k++) {
      uint i = base + k * RADIX_THREADS + lid;
      if (i < alive) {
        atomicAdd(s_bins[(keys_in[i] >> shift) & 255u], 1u);
      }
    }
    barrier();
    hist_buf[lid * num_groups + group] = s_bins[lid];
    return;
  }

  if (sort_mode == 2) {
    uint total = 256u * num_groups;
    uint per = (total + RADIX_THREADS - 1u) / RADIX_THREADS;
    uint begin = min(total, lid * per);
    uint end = min(total, begin + per);
    uint sum = 0u;
    for (uint i = begin; i < end; i++) {
      sum += hist_buf[i];
    }
    s_bins[lid] = sum;
    barrier();
    /* Inclusive Hillis-Steele scan of the 256 per-thread sums. */
    for (uint off = 1u; off < RADIX_THREADS; off <<= 1u) {
      uint v = (lid >= off) ? s_bins[lid - off] : 0u;
      barrier();
      s_bins[lid] += v;
      barrier();
    }
    uint run = (lid > 0u) ? s_bins[lid - 1u] : 0u;
    for (uint i = begin; i < end; i++) {
      uint c = hist_buf[i];
      hist_buf[i] = run;
      run += c;
    }
    return;
  }

  /* sort_mode == 3: SCATTER. s_bins[d] = next output index for digit d of this workgroup. */
  s_bins[lid] = hist_buf[lid * num_groups + group];
  uint base = group * RADIX_THREADS * RADIX_BATCHES;
  uint word = lid >> 5u;
  uint bit = lid & 31u;
  for (uint k = 0u; k < RADIX_BATCHES; k++) {
    for (uint w = 0u; w < 8u; w++) {
      s_masks[lid * 8u + w] = 0u;
    }
    barrier();

    uint i = base + k * RADIX_THREADS + lid;
    bool valid = (i < alive);
    uint key = 0u;
    uint val = 0u;
    uint d = 0u;
    if (valid) {
      key = keys_in[i];
      val = vals_in[i];
      d = (key >> shift) & 255u;
      atomicOr(s_masks[d * 8u + word], 1u << bit);
    }
    barrier();

    if (valid) {
      /* Rank = number of earlier threads of this batch with the same digit. */
      uint rank = uint(bitCount(s_masks[d * 8u + word] & ((1u << bit) - 1u)));
      for (uint w = 0u; w < word; w++) {
        rank += uint(bitCount(s_masks[d * 8u + w]));
      }
      uint dst = s_bins[d] + rank;
      keys_out[dst] = key;
      vals_out[dst] = val;
    }
    barrier();

    /* Thread `lid` advances the offset of digit `lid` by its count in this batch. */
    uint cnt = 0u;
    for (uint w = 0u; w < 8u; w++) {
      cnt += uint(bitCount(s_masks[lid * 8u + w]));
    }
    s_bins[lid] += cnt;
    barrier();
  }
}
