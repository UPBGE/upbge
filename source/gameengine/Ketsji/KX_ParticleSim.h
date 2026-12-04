/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <cmath>
#include <cstdint>

/* SoA particle storage for the CPU backend.
 * All arrays are 32-byte aligned and capacity is rounded up to a multiple of 8
 * so 4-wide (SSE4.2/NEON) and 8-wide (AVX2) kernels need no scalar tail loop. */
struct KX_ParticleSoA {
  float *px = nullptr;
  float *py = nullptr;
  float *pz = nullptr;
  float *vx = nullptr;
  float *vy = nullptr;
  float *vz = nullptr;
  float *age = nullptr;
  float *life = nullptr;
  float *size = nullptr;
  /* Bit 0: stuck (skip integration). Bits 1..31: per-particle spawn id (stable across
   * compaction, used to pick a fixed morph target point). */
  uint32_t *flags = nullptr;
  int capacity = 0;
  int count = 0;

  void Allocate(int requested_capacity);
  void Free();

  KX_ParticleSoA() = default;
  ~KX_ParticleSoA();
  /* Copying yields an *empty* buffer with the same capacity: live particles are never shared,
   * this only exists so replicated emitters get their own storage. */
  KX_ParticleSoA(const KX_ParticleSoA &other)
  {
    Allocate(other.capacity);
  }
  KX_ParticleSoA &operator=(const KX_ParticleSoA &) = delete;
};

struct KX_ParticleIntegrateParams {
  float gx, gy, gz;
  float dt;
  /* Precomputed exp(-drag * dt) * (1 - damping * dt) per emitter. */
  float drag_decay;
  float brownian_scale;
  uint32_t rng_state;
  /* Particle range [begin, end) to integrate; end < 0 means soa.count. `begin` must be a
   * multiple of 8 (SIMD lanes); the last block may run past `end` into the padded capacity. */
  int begin = 0;
  int end = -1;
};

struct KX_ParticleSimKernels {
  void (*integrate)(KX_ParticleSoA &soa, const KX_ParticleIntegrateParams &params);
  void (*compact)(KX_ParticleSoA &soa);
  const char *backend_name;
};

/* Polynomial sine used by the procedural particle noise fields (abs error < 4e-6 after range
 * reduction), several times cheaper than sinf/cosf. Must match the SIMD version in
 * KX_ParticleSim.cpp. */
inline float KX_FastSin(float x)
{
  x -= 6.28318531f * std::floor(x * 0.159154943f + 0.5f); /* -> [-pi, pi] */
  if (x > 1.57079633f) {
    x = 3.14159265f - x;
  }
  else if (x < -1.57079633f) {
    x = -3.14159265f - x;
  }
  const float x2 = x * x;
  return x * (1.0f +
              x2 * (-0.166666667f +
                    x2 * (8.33333310e-3f + x2 * (-1.98408738e-4f + x2 * 2.75255616e-6f))));
}

inline float KX_FastCos(float x)
{
  return KX_FastSin(x + 1.57079633f);
}

/* Curl-noise velocity contribution evaluated by KX_ParticleCurlNoiseAdd(). */
struct KX_ParticleCurlNoiseParams {
  /* Noise is sampled at (p - center) * scale, phases (t, 0.73 t, -0.51 t) with t = time_off. */
  float center[3] = {0.0f, 0.0f, 0.0f};
  float scale = 1.0f;
  float time_off = 0.0f;
  /* v += curl * amount. */
  float amount = 0.0f;
  /* Particles at distance >= max_dist from center are skipped (<= 0: unlimited). */
  float max_dist = 0.0f;
};

/**
 * Adds curl-noise turbulence to the velocity of particles [begin, end). Used for the emitter
 * turbulence and for scene Turbulence fields without distance falloff. `begin` must be a
 * multiple of 4; up to 3 particles past `end` may be processed (the SoA capacity is padded to a
 * multiple of 8).
 */
void KX_ParticleCurlNoiseAdd(KX_ParticleSoA &soa,
                             int begin,
                             int end,
                             const KX_ParticleCurlNoiseParams &params);

/* Returns the runtime-selected kernel table (AVX2+FMA if supported, else SSE4.2/NEON). */
const KX_ParticleSimKernels &KX_ParticleSimGetKernels();

/* Internal kernel entry points (SSE4.2/NEON baseline and optional AVX2+FMA). */
void KX_ParticleIntegrateSSE(KX_ParticleSoA &soa, const KX_ParticleIntegrateParams &params);
void KX_ParticleCompactSSE(KX_ParticleSoA &soa);

#if defined(__x86_64__) || defined(_M_X64)
void KX_ParticleIntegrateAVX2(KX_ParticleSoA &soa, const KX_ParticleIntegrateParams &params);
void KX_ParticleCompactAVX2(KX_ParticleSoA &soa);
#endif
