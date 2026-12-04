/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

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
  /* Bit 0: stuck (skip integration). */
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
};

struct KX_ParticleSimKernels {
  void (*integrate)(KX_ParticleSoA &soa, const KX_ParticleIntegrateParams &params);
  void (*compact)(KX_ParticleSoA &soa);
  const char *backend_name;
};

/* Returns the runtime-selected kernel table (AVX2+FMA if supported, else SSE4.2/NEON). */
const KX_ParticleSimKernels &KX_ParticleSimGetKernels();

/* Internal kernel entry points (SSE4.2/NEON baseline and optional AVX2+FMA). */
void KX_ParticleIntegrateSSE(KX_ParticleSoA &soa, const KX_ParticleIntegrateParams &params);
void KX_ParticleCompactSSE(KX_ParticleSoA &soa);

#if defined(__x86_64__) || defined(_M_X64)
void KX_ParticleIntegrateAVX2(KX_ParticleSoA &soa, const KX_ParticleIntegrateParams &params);
void KX_ParticleCompactAVX2(KX_ParticleSoA &soa);
#endif
