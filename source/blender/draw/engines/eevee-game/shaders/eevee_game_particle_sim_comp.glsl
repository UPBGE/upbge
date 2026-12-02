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

float3 unproject_hiz(float2 uv, float depth)
{
  float4 ndc = float4(uv * 2.0f - 1.0f, depth * 2.0f - 1.0f, 1.0f);
  float4 ws = sim_params.hiz_persmat_inv * ndc;
  return ws.xyz / max(ws.w, 1e-6f);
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
  float3 vel = vel_age.xyz + (sim_params.gravity_dt.xyz + sim_params.wind_turb.xyz) * dt;

  float turb_str = sim_params.wind_turb.w;
  if (turb_str > 1e-4f && dt > 0.0f) {
    float sc = sim_params.turb_time.x;
    float t_off = sim_params.turb_time.y * 0.6f;
    float3 q = pos_size.xyz * sc + float3(t_off, t_off * 0.73f, -t_off * 0.51f);
    float3 curl = float3(
        sin(q.y) * cos(q.z) - cos(q.y * 1.73f + 1.1f) * sin(q.z * 1.37f),
        sin(q.z) * cos(q.x) - cos(q.z * 1.73f + 2.3f) * sin(q.x * 1.37f),
        sin(q.x) * cos(q.y) - cos(q.x * 1.73f + 3.7f) * sin(q.y * 1.37f));
    vel += curl * (turb_str * dt);
  }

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

  /* Optional screen-space depth buffer collision against previous frame's opaque Hi-Z mip 0. */
  if (sim_params.collision_flags.x != 0 && dt > 1e-6f) {
    float4 clip = sim_params.hiz_persmat * float4(pos, 1.0f);
    if (clip.w > 1e-4f) {
      float3 ndc = clip.xyz / clip.w;
      float2 uv = ndc.xy * 0.5f + 0.5f;
      float part_depth = ndc.z * 0.5f + 0.5f;
      if (uv.x >= 0.0f && uv.x <= 1.0f && uv.y >= 0.0f && uv.y <= 1.0f && part_depth > 0.0f &&
          part_depth < 1.0f)
      {
        float2 hiz_scale = sim_params.collision_params.zw;
        float scene_d = textureLod(hiz_tx, uv * hiz_scale, 0.0f).r;
        if (scene_d < 0.99999f && part_depth > scene_d) {
          float3 scene_pos = unproject_hiz(uv, scene_d);
          float pen_dist = length(pos - scene_pos);
          float max_thick = max(pos_size.w * 2.5f, length(vel) * dt * 2.5f + 0.25f);
          if (pen_dist < max_thick) {
            int resp = sim_params.collision_flags.y;
            if (resp == 1) {
              /* KILL */
              int dead_idx = atomicAdd(counters_buf[0], 1);
              dead_list_buf[dead_idx] = int(slot);
              return;
            }
            else if (resp == 2) {
              /* STICK */
              pos = scene_pos;
              vel = float3(0.0f);
            }
            else {
              /* BOUNCE: reconstruct world-space surface normal from 2 neighboring depth samples. */
              float2 texel = float2(1.0f / float(max(1, sim_params.collision_flags.z)),
                                    1.0f / float(max(1, sim_params.collision_flags.w)));
              float2 uv_r = clamp(uv + float2(texel.x, 0.0f), float2(0.0f), float2(1.0f));
              float2 uv_u = clamp(uv + float2(0.0f, texel.y), float2(0.0f), float2(1.0f));
              float3 p_r = unproject_hiz(uv_r, textureLod(hiz_tx, uv_r * hiz_scale, 0.0f).r);
              float3 p_u = unproject_hiz(uv_u, textureLod(hiz_tx, uv_u * hiz_scale, 0.0f).r);
              float3 n = cross(p_r - scene_pos, p_u - scene_pos);
              float nlen = length(n);
              n = (nlen > 1e-6f) ? (n / nlen) : float3(0.0f, 0.0f, 1.0f);
              if (dot(n, vel) > 0.0f) {
                n = -n;
              }
              float restitution = sim_params.collision_params.x;
              float tang_keep = max(0.0f, 1.0f - sim_params.collision_params.y);
              float3 vn = n * dot(vel, n);
              float3 vt = vel - vn;
              vel = (-vn * restitution) + (vt * tang_keep);
              pos = scene_pos + n * max(pos_size.w * 0.5f, 0.015f);
            }
          }
        }
      }
    }
  }

  particles_buf[slot * 2u + 0u] = float4(pos, pos_size.w);
  particles_buf[slot * 2u + 1u] = float4(vel, age_norm);

  int out_idx = atomicAdd(counters_buf[1 + next_idx], 1);
  alive_next_buf[out_idx] = slot;
  atomicAdd(indirect_buf[1], 1u);
}
