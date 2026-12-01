/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_particle_sim)

uint pcg_hash(uint v)
{
  uint state = v * 747796405u + 2891336453u;
  uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
  return (word >> 22u) ^ word;
}

float pcg_float01(uint &state)
{
  state = pcg_hash(state);
  return float(state & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

void main()
{
  int tid = int(gl_GlobalInvocationID.x);
  int cur_idx = sim_params.counts_ping_seed.y;
  int next_idx = 1 - cur_idx;
  int alive_cur_count = counters_buf[1 + cur_idx];

  if (tid >= alive_cur_count) {
    return;
  }

  uint slot = alive_cur_buf[tid];
  float4 pos_size = particles_buf[slot * 2u + 0u];
  float4 vel_age = particles_buf[slot * 2u + 1u];
  float inv_life = inv_life_buf[slot];

  float dt = sim_params.gravity_dt.w;
  float3 vel = vel_age.xyz + sim_params.gravity_dt.xyz * dt;

  float brownian = sim_params.drag_brown.y;
  if (brownian > 0.0f && dt > 0.0f) {
    uint rng = pcg_hash(uint(sim_params.counts_ping_seed.z) ^ (slot * 747796405u + 2891336453u));
    float3 jitter = float3(
        pcg_float01(rng) * 2.0f - 1.0f,
        pcg_float01(rng) * 2.0f - 1.0f,
        pcg_float01(rng) * 2.0f - 1.0f);
    vel += jitter * (brownian * dt);
  }

  /* Exact exponential drag decay: stable for arbitrary accumulated dt. */
  vel *= sim_params.drag_brown.x;

  float3 pos = pos_size.xyz + vel * dt;
  float age_norm = vel_age.w + dt * inv_life;

  if (age_norm >= 1.0f) {
    int dead_idx = atomicAdd(counters_buf[0], 1);
    dead_list_buf[dead_idx] = int(slot);
    return;
  }

  particles_buf[slot * 2u + 0u] = float4(pos, pos_size.w);
  particles_buf[slot * 2u + 1u] = float4(vel, age_norm);

  int out_idx = atomicAdd(counters_buf[1 + next_idx], 1);
  alive_next_buf[out_idx] = slot;
  atomicAdd(indirect_buf[1], 1u);
}
