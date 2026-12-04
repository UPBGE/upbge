/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "KX_ParticleSim.h"

#include <cstdlib>
#include <cstring>

#include "MEM_guardedalloc.h"

#if defined(__x86_64__) || defined(_M_X64)
#  include <immintrin.h>
#  ifdef _MSC_VER
#    include <intrin.h>
#  else
#    include <cpuid.h>
#  endif
#endif

KX_ParticleSoA::~KX_ParticleSoA()
{
  Free();
}

void KX_ParticleSoA::Allocate(int requested_capacity)
{
  Free();
  if (requested_capacity <= 0) {
    return;
  }
  /* Round up to multiple of 8 so AVX2/SSE loops never need a scalar tail. */
  capacity = (requested_capacity + 7) & ~7;
  count = 0;

  const size_t n = size_t(capacity);

  px = static_cast<float *>(MEM_new_array_zeroed_aligned(n, sizeof(float), 32, "KX_ParticleSoA::px"));
  py = static_cast<float *>(MEM_new_array_zeroed_aligned(n, sizeof(float), 32, "KX_ParticleSoA::py"));
  pz = static_cast<float *>(MEM_new_array_zeroed_aligned(n, sizeof(float), 32, "KX_ParticleSoA::pz"));
  vx = static_cast<float *>(MEM_new_array_zeroed_aligned(n, sizeof(float), 32, "KX_ParticleSoA::vx"));
  vy = static_cast<float *>(MEM_new_array_zeroed_aligned(n, sizeof(float), 32, "KX_ParticleSoA::vy"));
  vz = static_cast<float *>(MEM_new_array_zeroed_aligned(n, sizeof(float), 32, "KX_ParticleSoA::vz"));
  age = static_cast<float *>(MEM_new_array_zeroed_aligned(n, sizeof(float), 32, "KX_ParticleSoA::age"));
  life = static_cast<float *>(MEM_new_array_zeroed_aligned(n, sizeof(float), 32, "KX_ParticleSoA::life"));
  size = static_cast<float *>(MEM_new_array_zeroed_aligned(n, sizeof(float), 32, "KX_ParticleSoA::size"));
  flags = static_cast<uint32_t *>(MEM_new_array_zeroed_aligned(n, sizeof(uint32_t), 32, "KX_ParticleSoA::flags"));
}

void KX_ParticleSoA::Free()
{
  if (px) {
    MEM_delete(px);
    MEM_delete(py);
    MEM_delete(pz);
    MEM_delete(vx);
    MEM_delete(vy);
    MEM_delete(vz);
    MEM_delete(age);
    MEM_delete(life);
    MEM_delete(size);
    MEM_delete(flags);
  }
  px = py = pz = vx = vy = vz = age = life = size = nullptr;
  flags = nullptr;
  capacity = 0;
  count = 0;
}

#if defined(__x86_64__) || defined(_M_X64)

static bool cpu_supports_avx2_fma()
{
  int info[4] = {0, 0, 0, 0};
#  ifdef _MSC_VER
  __cpuid(info, 0);
  const int max_leaf = info[0];
  if (max_leaf < 7) {
    return false;
  }
  __cpuid(info, 1);
  const bool has_osxsave = (info[2] & (1 << 27)) != 0;
  const bool has_avx = (info[2] & (1 << 28)) != 0;
  const bool has_fma = (info[2] & (1 << 12)) != 0;
  if (!has_osxsave || !has_avx || !has_fma) {
    return false;
  }
  const unsigned long long xcr0 = _xgetbv(0);
  if ((xcr0 & 0x6) != 0x6) {
    return false;
  }
  __cpuidex(info, 7, 0);
  return (info[1] & (1 << 5)) != 0;
#  else
  unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
  if (__get_cpuid(0, &eax, &ebx, &ecx, &edx) == 0 || eax < 7) {
    return false;
  }
  __get_cpuid(1, &eax, &ebx, &ecx, &edx);
  const bool has_osxsave = (ecx & (1u << 27)) != 0;
  const bool has_avx = (ecx & (1u << 28)) != 0;
  const bool has_fma = (ecx & (1u << 12)) != 0;
  if (!has_osxsave || !has_avx || !has_fma) {
    return false;
  }
  uint32_t xcr0_lo = 0, xcr0_hi = 0;
  __asm__ volatile("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
  if ((xcr0_lo & 0x6u) != 0x6u) {
    return false;
  }
  __get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx);
  return (ebx & (1u << 5)) != 0;
#  endif
}

/* 16-entry shuffle LUT for 4-wide SSE4.1/SSSE3 branch-free left-pack. */
struct ShuffleTable16 {
  alignas(16) int8_t perm[16][16];
  uint8_t popcnt[16];

  constexpr ShuffleTable16() : perm{}, popcnt{}
  {
    for (int mask = 0; mask < 16; mask++) {
      int out = 0;
      for (int lane = 0; lane < 4; lane++) {
        if (mask & (1 << lane)) {
          for (int b = 0; b < 4; b++) {
            perm[mask][out * 4 + b] = int8_t(lane * 4 + b);
          }
          out++;
        }
      }
      popcnt[mask] = uint8_t(out);
      for (int k = out; k < 4; k++) {
        for (int b = 0; b < 4; b++) {
          perm[mask][k * 4 + b] = int8_t(0);
        }
      }
    }
  }
};

static constexpr ShuffleTable16 kShuffle16{};

/* Fast 4-wide xorshift32 PRNG mapped to [-1, 1] for Brownian jitter. */
static inline __m128 simd_rand_m11(__m128i &state)
{
  state = _mm_xor_si128(state, _mm_slli_epi32(state, 13));
  state = _mm_xor_si128(state, _mm_srli_epi32(state, 17));
  state = _mm_xor_si128(state, _mm_slli_epi32(state, 5));
  /* Convert signed int32 to [-1, 1]. */
  const __m128 f = _mm_cvtepi32_ps(state);
  return _mm_mul_ps(f, _mm_set1_ps(1.0f / 2147483648.0f));
}

void KX_ParticleIntegrateSSE(KX_ParticleSoA &soa, const KX_ParticleIntegrateParams &params)
{
  const int n = (params.end >= 0) ? params.end : soa.count;
  if (n <= params.begin) {
    return;
  }
  const int n4 = (n + 3) & ~3;

  const __m128 dt = _mm_set1_ps(params.dt);
  const __m128 gx = _mm_set1_ps(params.gx * params.dt);
  const __m128 gy = _mm_set1_ps(params.gy * params.dt);
  const __m128 gz = _mm_set1_ps(params.gz * params.dt);
  const __m128 drag = _mm_set1_ps(params.drag_decay);
  const __m128 brown = _mm_set1_ps(params.brownian_scale);
  const bool use_brownian = params.brownian_scale > 0.0f;
  const __m128i one_i = _mm_set1_epi32(1);
  const __m128i zero_i = _mm_setzero_si128();

  const uint32_t s = params.rng_state ? params.rng_state : 0x9e3779b9u;
  __m128i rng = _mm_set_epi32(int(s ^ 0x85ebca6bu),
                              int(s ^ 0xc2b2ae35u),
                              int(s ^ 0x27d4eb2fu),
                              int(s ^ 0x165667b1u));

  for (int i = params.begin; i < n4; i += 4) {
    __m128 px = _mm_load_ps(soa.px + i);
    __m128 py = _mm_load_ps(soa.py + i);
    __m128 pz = _mm_load_ps(soa.pz + i);
    __m128 vx = _mm_load_ps(soa.vx + i);
    __m128 vy = _mm_load_ps(soa.vy + i);
    __m128 vz = _mm_load_ps(soa.vz + i);
    __m128 age = _mm_load_ps(soa.age + i);

    const __m128i fl = _mm_load_si128(reinterpret_cast<const __m128i *>(soa.flags + i));
    const __m128 stuck_mask = _mm_castsi128_ps(_mm_cmpgt_epi32(_mm_and_si128(fl, one_i), zero_i));

    __m128 nvx = _mm_add_ps(vx, gx);
    __m128 nvy = _mm_add_ps(vy, gy);
    __m128 nvz = _mm_add_ps(vz, gz);
    if (use_brownian) {
      nvx = _mm_add_ps(nvx, _mm_mul_ps(simd_rand_m11(rng), brown));
      nvy = _mm_add_ps(nvy, _mm_mul_ps(simd_rand_m11(rng), brown));
      nvz = _mm_add_ps(nvz, _mm_mul_ps(simd_rand_m11(rng), brown));
    }
    nvx = _mm_mul_ps(nvx, drag);
    nvy = _mm_mul_ps(nvy, drag);
    nvz = _mm_mul_ps(nvz, drag);

    const __m128 npx = _mm_add_ps(px, _mm_mul_ps(nvx, dt));
    const __m128 npy = _mm_add_ps(py, _mm_mul_ps(nvy, dt));
    const __m128 npz = _mm_add_ps(pz, _mm_mul_ps(nvz, dt));

    /* Stuck particles keep position and velocity unchanged, but still age. */
    _mm_store_ps(soa.px + i, _mm_blendv_ps(npx, px, stuck_mask));
    _mm_store_ps(soa.py + i, _mm_blendv_ps(npy, py, stuck_mask));
    _mm_store_ps(soa.pz + i, _mm_blendv_ps(npz, pz, stuck_mask));
    _mm_store_ps(soa.vx + i, _mm_blendv_ps(nvx, vx, stuck_mask));
    _mm_store_ps(soa.vy + i, _mm_blendv_ps(nvy, vy, stuck_mask));
    _mm_store_ps(soa.vz + i, _mm_blendv_ps(nvz, vz, stuck_mask));
    _mm_store_ps(soa.age + i, _mm_add_ps(age, dt));
  }
}

static inline void left_pack_4(float *arr, int read_i, int write_i, __m128i shuf)
{
  const __m128i v = _mm_load_si128(reinterpret_cast<const __m128i *>(arr + read_i));
  const __m128i packed = _mm_shuffle_epi8(v, shuf);
  _mm_storeu_si128(reinterpret_cast<__m128i *>(arr + write_i), packed);
}

void KX_ParticleCompactSSE(KX_ParticleSoA &soa)
{
  const int n = soa.count;
  if (n <= 0) {
    return;
  }
  int write = 0;
  int i = 0;
  for (; i + 4 <= n; i += 4) {
    const __m128 a = _mm_load_ps(soa.age + i);
    const __m128 l = _mm_load_ps(soa.life + i);
    const int mask = _mm_movemask_ps(_mm_cmplt_ps(a, l));
    if (mask == 0) {
      continue;
    }
    if (mask == 0xF && write == i) {
      write += 4;
      continue;
    }
    const __m128i shuf = _mm_load_si128(reinterpret_cast<const __m128i *>(kShuffle16.perm[mask]));
    left_pack_4(soa.px, i, write, shuf);
    left_pack_4(soa.py, i, write, shuf);
    left_pack_4(soa.pz, i, write, shuf);
    left_pack_4(soa.vx, i, write, shuf);
    left_pack_4(soa.vy, i, write, shuf);
    left_pack_4(soa.vz, i, write, shuf);
    left_pack_4(soa.age, i, write, shuf);
    left_pack_4(soa.life, i, write, shuf);
    left_pack_4(soa.size, i, write, shuf);
    const __m128i fl = _mm_load_si128(reinterpret_cast<const __m128i *>(soa.flags + i));
    _mm_storeu_si128(reinterpret_cast<__m128i *>(soa.flags + write), _mm_shuffle_epi8(fl, shuf));
    write += kShuffle16.popcnt[mask];
  }
  /* Scalar tail for remaining 1..3 elements. */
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

#else

/* Portable scalar fallback for non-x86 architectures. */
void KX_ParticleIntegrateSSE(KX_ParticleSoA &soa, const KX_ParticleIntegrateParams &params)
{
  uint32_t rng = params.rng_state ? params.rng_state : 0x9e3779b9u;
  auto next_m11 = [&]() -> float {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return float(int32_t(rng)) * (1.0f / 2147483648.0f);
  };
  const float gxdt = params.gx * params.dt;
  const float gydt = params.gy * params.dt;
  const float gzdt = params.gz * params.dt;
  const int n = (params.end >= 0) ? params.end : soa.count;
  for (int i = params.begin; i < n; i++) {
    if ((soa.flags[i] & 1u) == 0u) {
      float vx = soa.vx[i] + gxdt;
      float vy = soa.vy[i] + gydt;
      float vz = soa.vz[i] + gzdt;
      if (params.brownian_scale > 0.0f) {
        vx += next_m11() * params.brownian_scale;
        vy += next_m11() * params.brownian_scale;
        vz += next_m11() * params.brownian_scale;
      }
      vx *= params.drag_decay;
      vy *= params.drag_decay;
      vz *= params.drag_decay;
      soa.vx[i] = vx;
      soa.vy[i] = vy;
      soa.vz[i] = vz;
      soa.px[i] += vx * params.dt;
      soa.py[i] += vy * params.dt;
      soa.pz[i] += vz * params.dt;
    }
    soa.age[i] += params.dt;
  }
}

void KX_ParticleCompactSSE(KX_ParticleSoA &soa)
{
  int write = 0;
  for (int i = 0; i < soa.count; i++) {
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

#if defined(__x86_64__) || defined(_M_X64)
/* 4-wide KX_FastSin (same range reduction and polynomial). SSE4.1 (floor/blend). */
static inline __m128 fast_sin4(__m128 x)
{
  const __m128 k = _mm_floor_ps(
      _mm_add_ps(_mm_mul_ps(x, _mm_set1_ps(0.159154943f)), _mm_set1_ps(0.5f)));
  x = _mm_sub_ps(x, _mm_mul_ps(k, _mm_set1_ps(6.28318531f)));
  const __m128 hi = _mm_cmpgt_ps(x, _mm_set1_ps(1.57079633f));
  x = _mm_blendv_ps(x, _mm_sub_ps(_mm_set1_ps(3.14159265f), x), hi);
  const __m128 lo = _mm_cmplt_ps(x, _mm_set1_ps(-1.57079633f));
  x = _mm_blendv_ps(x, _mm_sub_ps(_mm_set1_ps(-3.14159265f), x), lo);
  const __m128 x2 = _mm_mul_ps(x, x);
  __m128 p = _mm_set1_ps(2.75255616e-6f);
  p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(-1.98408738e-4f));
  p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(8.33333310e-3f));
  p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(-0.166666667f));
  p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(1.0f));
  return _mm_mul_ps(x, p);
}

static inline __m128 fast_cos4(__m128 x)
{
  return fast_sin4(_mm_add_ps(x, _mm_set1_ps(1.57079633f)));
}

void KX_ParticleCurlNoiseAdd(KX_ParticleSoA &soa,
                             const int begin,
                             const int end,
                             const KX_ParticleCurlNoiseParams &params)
{
  const float t = params.time_off;
  const __m128 sc = _mm_set1_ps(params.scale);
  const __m128 cx_v = _mm_set1_ps(params.center[0]);
  const __m128 cy_v = _mm_set1_ps(params.center[1]);
  const __m128 cz_v = _mm_set1_ps(params.center[2]);
  const __m128 ox = _mm_set1_ps(t);
  const __m128 oy = _mm_set1_ps(t * 0.73f);
  const __m128 oz = _mm_set1_ps(-t * 0.51f);
  const __m128 f173 = _mm_set1_ps(1.73f);
  const __m128 f137 = _mm_set1_ps(1.37f);
  const bool use_max = params.max_dist > 0.0f;
  const __m128 max_sq = _mm_set1_ps(params.max_dist * params.max_dist);
  for (int i = begin; i < end; i += 4) {
    const __m128 rx = _mm_sub_ps(_mm_load_ps(soa.px + i), cx_v);
    const __m128 ry = _mm_sub_ps(_mm_load_ps(soa.py + i), cy_v);
    const __m128 rz = _mm_sub_ps(_mm_load_ps(soa.pz + i), cz_v);
    __m128 amt = _mm_set1_ps(params.amount);
    if (use_max) {
      const __m128 d2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(rx, rx), _mm_mul_ps(ry, ry)),
                                   _mm_mul_ps(rz, rz));
      amt = _mm_and_ps(amt, _mm_cmplt_ps(d2, max_sq));
    }
    const __m128 qx = _mm_add_ps(_mm_mul_ps(rx, sc), ox);
    const __m128 qy = _mm_add_ps(_mm_mul_ps(ry, sc), oy);
    const __m128 qz = _mm_add_ps(_mm_mul_ps(rz, sc), oz);
    const __m128 sx = fast_sin4(qx), cx = fast_cos4(qx);
    const __m128 sy = fast_sin4(qy), cy = fast_cos4(qy);
    const __m128 sz = fast_sin4(qz), cz = fast_cos4(qz);
    const __m128 curl_x = _mm_sub_ps(
        _mm_mul_ps(sy, cz),
        _mm_mul_ps(fast_cos4(_mm_add_ps(_mm_mul_ps(qy, f173), _mm_set1_ps(1.1f))),
                   fast_sin4(_mm_mul_ps(qz, f137))));
    const __m128 curl_y = _mm_sub_ps(
        _mm_mul_ps(sz, cx),
        _mm_mul_ps(fast_cos4(_mm_add_ps(_mm_mul_ps(qz, f173), _mm_set1_ps(2.3f))),
                   fast_sin4(_mm_mul_ps(qx, f137))));
    const __m128 curl_z = _mm_sub_ps(
        _mm_mul_ps(sx, cy),
        _mm_mul_ps(fast_cos4(_mm_add_ps(_mm_mul_ps(qx, f173), _mm_set1_ps(3.7f))),
                   fast_sin4(_mm_mul_ps(qy, f137))));
    _mm_store_ps(soa.vx + i, _mm_add_ps(_mm_load_ps(soa.vx + i), _mm_mul_ps(curl_x, amt)));
    _mm_store_ps(soa.vy + i, _mm_add_ps(_mm_load_ps(soa.vy + i), _mm_mul_ps(curl_y, amt)));
    _mm_store_ps(soa.vz + i, _mm_add_ps(_mm_load_ps(soa.vz + i), _mm_mul_ps(curl_z, amt)));
  }
}
#else
void KX_ParticleCurlNoiseAdd(KX_ParticleSoA &soa,
                             const int begin,
                             const int end,
                             const KX_ParticleCurlNoiseParams &params)
{
  const float scale = params.scale;
  const float time_off = params.time_off;
  const float max_sq = params.max_dist * params.max_dist;
  for (int i = begin; i < end; i++) {
    const float rx = soa.px[i] - params.center[0];
    const float ry = soa.py[i] - params.center[1];
    const float rz = soa.pz[i] - params.center[2];
    const float amount = (params.max_dist > 0.0f && rx * rx + ry * ry + rz * rz >= max_sq) ?
                             0.0f :
                             params.amount;
    const float qx = rx * scale + time_off;
    const float qy = ry * scale + time_off * 0.73f;
    const float qz = rz * scale - time_off * 0.51f;
    soa.vx[i] += (KX_FastSin(qy) * KX_FastCos(qz) -
                  KX_FastCos(qy * 1.73f + 1.1f) * KX_FastSin(qz * 1.37f)) *
                 amount;
    soa.vy[i] += (KX_FastSin(qz) * KX_FastCos(qx) -
                  KX_FastCos(qz * 1.73f + 2.3f) * KX_FastSin(qx * 1.37f)) *
                 amount;
    soa.vz[i] += (KX_FastSin(qx) * KX_FastCos(qy) -
                  KX_FastCos(qx * 1.73f + 3.7f) * KX_FastSin(qy * 1.37f)) *
                 amount;
  }
}
#endif

const KX_ParticleSimKernels &KX_ParticleSimGetKernels()
{
  static const KX_ParticleSimKernels kernels = []() -> KX_ParticleSimKernels {
#if defined(__x86_64__) || defined(_M_X64)
    if (cpu_supports_avx2_fma()) {
      return {KX_ParticleIntegrateAVX2, KX_ParticleCompactAVX2, "AVX2+FMA"};
    }
    return {KX_ParticleIntegrateSSE, KX_ParticleCompactSSE, "SSE4.2"};
#else
    return {KX_ParticleIntegrateSSE, KX_ParticleCompactSSE, "Scalar/NEON"};
#endif
  }();
  return kernels;
}
