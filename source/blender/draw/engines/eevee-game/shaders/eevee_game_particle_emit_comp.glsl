/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_particle_emit)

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
  uint tid = gl_GlobalInvocationID.x;
  int cur_idx = emit_params.counts_seed.z;
  int next_idx = 1 - cur_idx;
  /* Emit modes: 0 table/shape spawns, 1 Mixed CPU-authored records, 2 GPU sub-emitter events,
   * 3 explicit records appended after the main pass of a GPU emitter (no per-frame reset). */
  int emit_mode = (explicit_pass != 0) ? 3 : emit_params.misc.y;

  /* Thread 0 resets the next-frame alive counter, sub-event counter, indirect draw command,
   * and updates the indirect dispatch command for ParticleSim (so empty/sparse emitters
   * launch only the workgroups needed for currently alive particles). */
  if (emit_mode != 2 && emit_mode != 3 && tid == 0u) {
    counters_buf[1 + next_idx] = 0;
    counters_buf[3] = 0;
    indirect_buf[0] = uint(emit_params.misc.x);
    indirect_buf[1] = 0u;
    indirect_buf[2] = uint(emit_params.misc.w);
    indirect_buf[3] = 0u;
    indirect_buf[4] = 0u;

    uint cur_alive = uint(max(0, counters_buf[1 + cur_idx]));
    uint upper_alive = min(uint(max(0, emit_params.misc.z)),
                           cur_alive + uint(max(0, emit_params.counts_seed.x)) +
                               uint(max(0, extra_spawn_count)));
    sim_dispatch_buf[0] = (upper_alive + 63u) >> 6u;
    sim_dispatch_buf[1] = 1u;
    sim_dispatch_buf[2] = 1u;
  }

  int spawn_count = (emit_mode == 3) ? extra_spawn_count : emit_params.counts_seed.x;
  if (emit_mode == 2) {
    int ev_count = clamp(sub_event_count_buf[3], 0, 256);
    spawn_count = ev_count * max(1, emit_params.counts_seed.x);
  }
  if (int(tid) >= spawn_count) {
    return;
  }

  /* Pop a free particle slot from the dead list. */
  int prev_dead = atomicAdd(counters_buf[0], -1);
  if (prev_dead <= 0) {
    atomicAdd(counters_buf[0], 1);
    return;
  }
  uint slot = uint(dead_list_buf[prev_dead - 1]);

  float3 pos_ws;
  float3 vel_ws;
  float radius;
  float age_norm = 0.0f;
  float life_sec;

  if (emit_mode == 1 || emit_mode == 3) {
    /* Mixed mode: CPU-authored spawn records packed as 2 x float4 in emit_table_buf[].
     * vel_life.w carries lifetime_sec; initial normalized age is 0. */
    float4 p_sz = emit_table_buf[tid * 2u + 0u];
    float4 v_lf = emit_table_buf[tid * 2u + 1u];
    pos_ws = p_sz.xyz;
    radius = max(1e-4f, p_sz.w);
    vel_ws = v_lf.xyz;
    life_sec = max(1e-3f, v_lf.w);
  }
  else if (emit_mode == 2) {
    /* GPU-to-GPU sub-emitter mode: parent death/collision events in emit_table_buf[]. */
    uint per_ev = uint(max(1, emit_params.counts_seed.x));
    uint ev_idx = tid / per_ev;
    pos_ws = emit_table_buf[ev_idx * 2u + 0u].xyz;
    vel_ws = emit_table_buf[ev_idx * 2u + 1u].xyz;
    /* World -> child storage space (world_to_emitter for local-space children, else identity). */
    pos_ws = (emit_params.emitter_to_world * float4(pos_ws, 1.0f)).xyz;
    vel_ws = float3x3(emit_params.emitter_to_world) * vel_ws;

    uint rng = pcg_hash(uint(emit_params.counts_seed.w) ^ (tid * 1664525u + 1013904223u));
    float spread = max(emit_params.vel_factors.y, abs(emit_params.emitter_vel_normal.w));
    if (spread > 0.0f) {
      float3 jitter = float3(
          pcg_float01(rng) * 2.0f - 1.0f,
          pcg_float01(rng) * 2.0f - 1.0f,
          pcg_float01(rng) * 2.0f - 1.0f);
      vel_ws += jitter * spread;
    }

    float base_size = emit_params.vel_factors.w;
    float size_rand = emit_params.life_size_params.x;
    radius = max(1e-4f, base_size * (1.0f - size_rand * pcg_float01(rng)));

    float base_life = emit_params.life_size_params.y;
    float life_rand = emit_params.life_size_params.z;
    life_sec = max(1e-3f, base_life * (1.0f - life_rand * pcg_float01(rng)));
  }
  else {
    uint rng = pcg_hash((uint(emit_params.counts_seed.w) ^ (uint(prewarm_step) * 747796405u)) ^
                        (tid * 1664525u + 1013904223u));

    int shape_packed = int(emit_params.shape_box_flags.w + 0.5f);
    int shape_type = shape_packed & 15;
    bool emit_shell = (shape_packed >= 16);

    float3 local_pos = float3(0.0f);
    float3 local_nor = float3(0.0f, 0.0f, 1.0f);
    float3 local_tan = float3(1.0f, 0.0f, 0.0f);

    if (shape_type == 0) {
      /* MESH: sample baked object-space emission table (48 B / 3 x float4 per entry). */
      uint table_mask = uint(emit_params.counts_seed.y);
      rng = pcg_hash(rng);
      uint ep_idx = (rng & table_mask) * 3u;
      local_pos = emit_table_buf[ep_idx + 0u].xyz;
      local_nor = emit_table_buf[ep_idx + 1u].xyz;
      local_tan = emit_table_buf[ep_idx + 2u].xyz;
    }
    else if (shape_type == 1) {
      /* POINT: origin with +Z normal. */
    }
    else if (shape_type == 2) {
      /* SPHERE: uniform volume or shell, outward radial normal. */
      float z = pcg_float01(rng) * 2.0f - 1.0f;
      float phi = pcg_float01(rng) * 6.2831853f;
      float r_xy = sqrt(max(0.0f, 1.0f - z * z));
      float3 dir = float3(r_xy * cos(phi), r_xy * sin(phi), z);
      float r_out = max(0.0f, emit_params.shape_params.x);
      float r_in = clamp(emit_params.shape_params.y, 0.0f, r_out);
      float r = r_out;
      if (!emit_shell) {
        float r3 = mix(r_in * r_in * r_in, r_out * r_out * r_out, pcg_float01(rng));
        r = pow(max(0.0f, r3), 0.33333334f);
      }
      local_pos = dir * r;
      local_nor = dir;
      float3 ref_ax = (abs(dir.z) < 0.9f) ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f);
      local_tan = normalize(cross(ref_ax, dir));
    }
    else if (shape_type == 3) {
      /* CONE: base disc in XY + cone angle around +Z + optional volumetric length. */
      float phi = pcg_float01(rng) * 6.2831853f;
      float r_frac = emit_shell ? 1.0f : sqrt(pcg_float01(rng));
      float r_base = max(0.0f, emit_params.shape_params.x) * r_frac;
      float cp = cos(phi);
      float sp = sin(phi);
      float3 radial = float3(cp, sp, 0.0f);
      float angle = clamp(emit_params.shape_params.z, 0.0f, 1.5707963f);
      float tilt = emit_shell ? angle : (angle * r_frac);
      local_nor = normalize(radial * sin(tilt) + float3(0.0f, 0.0f, cos(tilt)));
      float h = max(0.0f, emit_params.shape_params.w) * pcg_float01(rng);
      local_pos = radial * r_base + local_nor * h;
      local_tan = float3(-sp, cp, 0.0f);
    }
    else if (shape_type == 4) {
      /* RING: flat annulus/disc in XY plane (inner_radius..radius), +Z normal, swirl tangent. */
      float phi = pcg_float01(rng) * 6.2831853f;
      float r_out = max(0.0f, emit_params.shape_params.x);
      float r_in = clamp(emit_params.shape_params.y, 0.0f, r_out);
      float r = emit_shell ? r_out : sqrt(mix(r_in * r_in, r_out * r_out, pcg_float01(rng)));
      float cp = cos(phi);
      float sp = sin(phi);
      local_pos = float3(r * cp, r * sp, 0.0f);
      local_nor = float3(0.0f, 0.0f, 1.0f);
      local_tan = float3(-sp, cp, 0.0f);
    }
    else if (shape_type == 5) {
      /* BOX: half-extents volume or 6-face surface shell. */
      float3 ext = max(float3(0.0f), emit_params.shape_box_flags.xyz);
      float sx = pcg_float01(rng) * 2.0f - 1.0f;
      float sy = pcg_float01(rng) * 2.0f - 1.0f;
      float sz = pcg_float01(rng) * 2.0f - 1.0f;
      if (!emit_shell) {
        local_pos = float3(sx * ext.x, sy * ext.y, sz * ext.z);
        local_nor = float3(0.0f, 0.0f, 1.0f);
        local_tan = float3(1.0f, 0.0f, 0.0f);
      }
      else {
        int face = min(5, int(pcg_float01(rng) * 6.0f));
        if (face == 0) {
          local_pos = float3(ext.x, sy * ext.y, sz * ext.z);
          local_nor = float3(1.0f, 0.0f, 0.0f);
          local_tan = float3(0.0f, 1.0f, 0.0f);
        }
        else if (face == 1) {
          local_pos = float3(-ext.x, sy * ext.y, sz * ext.z);
          local_nor = float3(-1.0f, 0.0f, 0.0f);
          local_tan = float3(0.0f, -1.0f, 0.0f);
        }
        else if (face == 2) {
          local_pos = float3(sx * ext.x, ext.y, sz * ext.z);
          local_nor = float3(0.0f, 1.0f, 0.0f);
          local_tan = float3(-1.0f, 0.0f, 0.0f);
        }
        else if (face == 3) {
          local_pos = float3(sx * ext.x, -ext.y, sz * ext.z);
          local_nor = float3(0.0f, -1.0f, 0.0f);
          local_tan = float3(1.0f, 0.0f, 0.0f);
        }
        else if (face == 4) {
          local_pos = float3(sx * ext.x, sy * ext.y, ext.z);
          local_nor = float3(0.0f, 0.0f, 1.0f);
          local_tan = float3(1.0f, 0.0f, 0.0f);
        }
        else {
          local_pos = float3(sx * ext.x, sy * ext.y, -ext.z);
          local_nor = float3(0.0f, 0.0f, -1.0f);
          local_tan = float3(-1.0f, 0.0f, 0.0f);
        }
      }
    }

    pos_ws = (emit_params.emitter_to_world * float4(local_pos, 1.0f)).xyz;
    if (emit_params.motion_delta.w > 0.5f && spawn_count > 0) {
      float u_step = 1.0f - (float(tid) + 0.5f) / float(spawn_count);
      pos_ws += emit_params.motion_delta.xyz * u_step;
    }

    float3x3 rot3 = float3x3(emit_params.emitter_to_world);
    float3 nor_ws = rot3 * local_nor;
    float nor_len = length(nor_ws);
    nor_ws = (nor_len > 1e-6f) ? (nor_ws / nor_len) : float3(0.0f, 0.0f, 1.0f);

    float3 tan_ws = rot3 * local_tan;
    float tan_len = length(tan_ws);
    tan_ws = (tan_len > 1e-6f) ? (tan_ws / tan_len) : float3(1.0f, 0.0f, 0.0f);

    vel_ws = nor_ws * emit_params.emitter_vel_normal.w +
             tan_ws * emit_params.vel_factors.z +
             emit_params.emitter_vel_normal.xyz * emit_params.vel_factors.x;

    float factor_random = emit_params.vel_factors.y;
    if (factor_random > 0.0f) {
      float3 jitter = float3(
          pcg_float01(rng) * 2.0f - 1.0f,
          pcg_float01(rng) * 2.0f - 1.0f,
          pcg_float01(rng) * 2.0f - 1.0f);
      vel_ws += jitter * factor_random;
    }

    float base_size = emit_params.vel_factors.w;
    float size_rand = emit_params.life_size_params.x;
    radius = max(1e-4f, base_size * (1.0f - size_rand * pcg_float01(rng)));

    float base_life = emit_params.life_size_params.y;
    float life_rand = emit_params.life_size_params.z;
    life_sec = max(1e-3f, base_life * (1.0f - life_rand * pcg_float01(rng)));
  }

  particles_buf[slot * 2u + 0u] = float4(pos_ws, radius);
  particles_buf[slot * 2u + 1u] = float4(vel_ws, age_norm);
  inv_life_buf[slot] = 1.0f / life_sec;

  int trail_stride = int(emit_params.life_size_params.w + 0.5f);
  if (trail_stride >= 3) {
    uint tbase = slot * uint(trail_stride);
    float4 init_pt = float4(pos_ws, 0.0f);
    for (int k = 0; k < trail_stride; k++) {
      trail_buf[tbase + uint(k)] = init_pt;
    }
  }

  int alive_idx = atomicAdd(counters_buf[1 + cur_idx], 1);
  alive_cur_buf[alive_idx] = slot;
  if (emit_mode == 2) {
    atomicAdd(indirect_buf[1], 1u);
  }
}
