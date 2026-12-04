/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/* Compiled with per-file /arch:AVX2 (MSVC) or -mavx2 -mfma (GCC/Clang). */

#include "KX_ParticleSim.h"

#if defined(__x86_64__) || defined(_M_X64)

#  include <immintrin.h>

/* 256-entry permute LUT for 8-wide AVX2 branch-free left-pack. */
struct ShuffleTable256 {
  alignas(32) int32_t perm[256][8];
  uint8_t popcnt[256];

  constexpr ShuffleTable256() : perm{}, popcnt{}
  {
    for (int mask = 0; mask < 256; mask++) {
      int out = 0;
      for (int lane = 0; lane < 8; lane++) {
        if (mask & (1 << lane)) {
          perm[mask][out++] = lane;
        }
      }
      popcnt[mask] = uint8_t(out);
      for (int k = out; k < 8; k++) {
        perm[mask][k] = 0;
      }
    }
  }
};

static constexpr ShuffleTable256 kShuffle256{};

static inline __m256 simd256_rand_m11(__m256i &state)
{
  state = _mm256_xor_si256(state, _mm256_slli_epi32(state, 13));
  state = _mm256_xor_si256(state, _mm256_srli_epi32(state, 17));
  state = _mm256_xor_si256(state, _mm256_slli_epi32(state, 5));
  const __m256 f = _mm256_cvtepi32_ps(state);
  return _mm256_mul_ps(f, _mm256_set1_ps(1.0f / 2147483648.0f));
}

void KX_ParticleIntegrateAVX2(KX_ParticleSoA &soa, const KX_ParticleIntegrateParams &params)
{
  const int n = (params.end >= 0) ? params.end : soa.count;
  if (n <= params.begin) {
    return;
  }
  const int n8 = (n + 7) & ~7;

  const __m256 dt = _mm256_set1_ps(params.dt);
  const __m256 gx = _mm256_set1_ps(params.gx * params.dt);
  const __m256 gy = _mm256_set1_ps(params.gy * params.dt);
  const __m256 gz = _mm256_set1_ps(params.gz * params.dt);
  const __m256 drag = _mm256_set1_ps(params.drag_decay);
  const __m256 brown = _mm256_set1_ps(params.brownian_scale);
  const bool use_brownian = params.brownian_scale > 0.0f;
  const __m256i one_i = _mm256_set1_epi32(1);
  const __m256i zero_i = _mm256_setzero_si256();

  const uint32_t s = params.rng_state ? params.rng_state : 0x9e3779b9u;
  __m256i rng = _mm256_set_epi32(int(s ^ 0x85ebca6bu),
                                 int(s ^ 0xc2b2ae35u),
                                 int(s ^ 0x27d4eb2fu),
                                 int(s ^ 0x165667b1u),
                                 int(s ^ 0x9e3779b9u),
                                 int(s ^ 0x7f4a7c15u),
                                 int(s ^ 0x517cc1b7u),
                                 int(s ^ 0x2545f491u));

  for (int i = params.begin; i < n8; i += 8) {
    __m256 px = _mm256_load_ps(soa.px + i);
    __m256 py = _mm256_load_ps(soa.py + i);
    __m256 pz = _mm256_load_ps(soa.pz + i);
    __m256 vx = _mm256_load_ps(soa.vx + i);
    __m256 vy = _mm256_load_ps(soa.vy + i);
    __m256 vz = _mm256_load_ps(soa.vz + i);
    __m256 age = _mm256_load_ps(soa.age + i);

    const __m256i fl = _mm256_load_si256(reinterpret_cast<const __m256i *>(soa.flags + i));
    const __m256 stuck_mask = _mm256_castsi256_ps(
        _mm256_cmpgt_epi32(_mm256_and_si256(fl, one_i), zero_i));

    __m256 nvx = _mm256_add_ps(vx, gx);
    __m256 nvy = _mm256_add_ps(vy, gy);
    __m256 nvz = _mm256_add_ps(vz, gz);
    if (use_brownian) {
      nvx = _mm256_fmadd_ps(simd256_rand_m11(rng), brown, nvx);
      nvy = _mm256_fmadd_ps(simd256_rand_m11(rng), brown, nvy);
      nvz = _mm256_fmadd_ps(simd256_rand_m11(rng), brown, nvz);
    }
    nvx = _mm256_mul_ps(nvx, drag);
    nvy = _mm256_mul_ps(nvy, drag);
    nvz = _mm256_mul_ps(nvz, drag);

    const __m256 npx = _mm256_fmadd_ps(nvx, dt, px);
    const __m256 npy = _mm256_fmadd_ps(nvy, dt, py);
    const __m256 npz = _mm256_fmadd_ps(nvz, dt, pz);

    _mm256_store_ps(soa.px + i, _mm256_blendv_ps(npx, px, stuck_mask));
    _mm256_store_ps(soa.py + i, _mm256_blendv_ps(npy, py, stuck_mask));
    _mm256_store_ps(soa.pz + i, _mm256_blendv_ps(npz, pz, stuck_mask));
    _mm256_store_ps(soa.vx + i, _mm256_blendv_ps(nvx, vx, stuck_mask));
    _mm256_store_ps(soa.vy + i, _mm256_blendv_ps(nvy, vy, stuck_mask));
    _mm256_store_ps(soa.vz + i, _mm256_blendv_ps(nvz, vz, stuck_mask));
    _mm256_store_ps(soa.age + i, _mm256_add_ps(age, dt));
  }
}

static inline void left_pack_8(float *arr, int read_i, int write_i, __m256i perm)
{
  const __m256 v = _mm256_load_ps(arr + read_i);
  const __m256 packed = _mm256_permutevar8x32_ps(v, perm);
  _mm256_storeu_ps(arr + write_i, packed);
}

void KX_ParticleCompactAVX2(KX_ParticleSoA &soa)
{
  const int n = soa.count;
  if (n <= 0) {
    return;
  }
  int write = 0;
  int i = 0;
  for (; i + 8 <= n; i += 8) {
    const __m256 a = _mm256_load_ps(soa.age + i);
    const __m256 l = _mm256_load_ps(soa.life + i);
    const int mask = _mm256_movemask_ps(_mm256_cmp_ps(a, l, _CMP_LT_OQ));
    if (mask == 0) {
      continue;
    }
    if (mask == 0xFF && write == i) {
      write += 8;
      continue;
    }
    const __m256i perm = _mm256_load_si256(
        reinterpret_cast<const __m256i *>(kShuffle256.perm[mask]));
    left_pack_8(soa.px, i, write, perm);
    left_pack_8(soa.py, i, write, perm);
    left_pack_8(soa.pz, i, write, perm);
    left_pack_8(soa.vx, i, write, perm);
    left_pack_8(soa.vy, i, write, perm);
    left_pack_8(soa.vz, i, write, perm);
    left_pack_8(soa.age, i, write, perm);
    left_pack_8(soa.life, i, write, perm);
    left_pack_8(soa.size, i, write, perm);
    const __m256i fl = _mm256_load_si256(reinterpret_cast<const __m256i *>(soa.flags + i));
    const __m256i fl_packed = _mm256_permutevar8x32_epi32(fl, perm);
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(soa.flags + write), fl_packed);
    write += kShuffle256.popcnt[mask];
  }
  for (; i < n; i++) {
    if (soa.age[i] < soa.life[i]) {
      if (write != i) {
        soa.px[write] = soa.px[i];
        soa.py[write] = soa.py[i];
        soa.pz[write] = soa.pz[i];
        soa.vx[write] = soa.vx[i];
        soa.vy[write] = soa.vy[i];
        soa.vz[write] = soa.vz[i];
        soa.age[write] = soa.age[i];
        soa.life[write] = soa.life[i];
        soa.size[write] = soa.size[i];
        soa.flags[write] = soa.flags[i];
      }
      write++;
    }
  }
  soa.count = write;
}

#endif
