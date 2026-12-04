/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_particle_sim)

/* Workgroup-level compaction counters & SoA LDS cache for Force Fields (16) and 3D Colliders (32). */
shared int wg_alive_count;
shared int wg_dead_count;
shared int wg_alive_base;
shared int wg_dead_base;
shared float4 wg_ff_pos[16];
shared float4 wg_ff_dir[16];
shared float4 wg_ff_par[16];
shared float4 wg_col_x[32];
shared float4 wg_col_y[32];
shared float4 wg_col_z[32];
shared float4 wg_col_ext[32];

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

float eval_force_falloff(float dist, float power, float min_dist, float max_dist)
{
  if (max_dist > 0.0f && dist >= max_dist) {
    return 0.0f;
  }
  if (power <= 0.0f) {
    return 1.0f;
  }
  float d = 1.0f + max(dist - min_dist, 0.0f);
  if (power == 1.0f) {
    return 1.0f / d;
  }
  if (power == 2.0f) {
    return 1.0f / (d * d);
  }
  return pow(d, -power);
}

float3 eval_curl_noise(float3 p, float sc, float t_off)
{
  float3 q = p * sc + float3(t_off, t_off * 0.73f, -t_off * 0.51f);
  return float3(
      sin(q.y) * cos(q.z) - cos(q.y * 1.73f + 1.1f) * sin(q.z * 1.37f),
      sin(q.z) * cos(q.x) - cos(q.z * 1.73f + 2.3f) * sin(q.x * 1.37f),
      sin(q.x) * cos(q.y) - cos(q.x * 1.73f + 3.7f) * sin(q.y * 1.37f));
}

void main()
{
  uint lid = gl_LocalInvocationID.x;
  int ff_count = min(sim_params.counts_ping_seed.w, GAME_PARTICLE_FORCE_FIELD_MAX);
  int col_count = min(int(sim_params.sub_emit_params.w + 0.5f), GAME_PARTICLE_COLLIDER_MAX);
  if (lid == 0u) {
    wg_alive_count = 0;
    wg_dead_count = 0;
  }
  if (int(lid) < ff_count) {
    wg_ff_pos[lid] = force_fields_buf[lid].pos_strength;
    wg_ff_dir[lid] = force_fields_buf[lid].dir_type;
    wg_ff_par[lid] = force_fields_buf[lid].params;
  }
  if (int(lid) < col_count) {
    wg_col_x[lid] = colliders_buf[lid].inv_mat_x;
    wg_col_y[lid] = colliders_buf[lid].inv_mat_y;
    wg_col_z[lid] = colliders_buf[lid].inv_mat_z;
    wg_col_ext[lid] = colliders_buf[lid].extents_type;
  }
  barrier();

  int tid = int(gl_GlobalInvocationID.x);
  int cur_idx = sim_params.counts_ping_seed.y;
  int next_idx = 1 - cur_idx;
  int alive_cur_count = counters_buf[1 + cur_idx];

  bool is_alive = false;
  bool is_dead = false;
  uint slot = 0u;
  int local_idx = 0;

  if (tid < alive_cur_count) {
    slot = alive_cur_buf[tid];
    float4 pos_size = particles_buf[slot * 2u + 0u];
    float4 vel_age = particles_buf[slot * 2u + 1u];
    float inv_life = inv_life_buf[slot];

    float dt = sim_params.gravity_dt.w;
    /* Simulate in world space. Local-space particles are stored in emitter space: convert here
     * and back before writing. The emitter turbulence and vector field stay attached to the
     * emitter, so they are sampled at the emitter-space position and rotated to world. */
    bool local_space = sim_params.drag_brown.w > 0.5f;
    float3 pos_emitter = pos_size.xyz;
    float3x3 emitter_rot = float3x3(sim_params.emitter_to_world);
    float3 pos_w = local_space ? (sim_params.emitter_to_world * float4(pos_emitter, 1.0f)).xyz :
                                 pos_emitter;
    float3 vel = local_space ? (emitter_rot * vel_age.xyz) : vel_age.xyz;
    vel += (sim_params.gravity_dt.xyz + sim_params.wind_turb.xyz) * dt;
    float t_off = (sim_params.turb_time.y + float(prewarm_step) * dt) * 0.6f;

    float turb_str = sim_params.wind_turb.w;
    if (turb_str > 1e-4f && dt > 0.0f) {
      float3 curl = eval_curl_noise(pos_emitter, sim_params.turb_time.x, t_off);
      vel += (local_space ? (emitter_rot * curl) : curl) * (turb_str * dt);
    }

    if (ff_count > 0 && dt > 0.0f) {
      float3 acc = float3(0.0f);
      float extra_drag = 0.0f;
      for (int i = 0; i < ff_count; i++) {
        float4 pos_str = wg_ff_pos[i];
        float4 dir_type = wg_ff_dir[i];
        float4 fparams = wg_ff_par[i];
        int ftype = int(dir_type.w + 0.5f);
        float3 rel = pos_w - pos_str.xyz;
        float dist = length(rel);
        float falloff = eval_force_falloff(dist, fparams.x, fparams.z, fparams.y);
        if (falloff <= 1e-6f) {
          continue;
        }
        float str = pos_str.w * falloff;
        if (ftype == 1) {
          /* WIND */
          acc += dir_type.xyz * str;
        }
        else if (ftype == 2) {
          /* FORCE (radial point attractor/repulsor) */
          float3 radial = (dist > 1e-4f) ? (rel / dist) : float3(0.0f, 0.0f, 1.0f);
          acc += radial * str;
        }
        else if (ftype == 3) {
          /* VORTEX (swirl around +Z axis with optional inflow) */
          float3 axis = dir_type.xyz;
          float3 radial_v = rel - axis * dot(rel, axis);
          float r = length(radial_v);
          if (r > 1e-4f) {
            float3 tang = normalize(cross(axis, radial_v));
            float3 inflow = (-radial_v / r) * fparams.w;
            acc += (tang + inflow) * str;
          }
        }
        else if (ftype == 4) {
          /* TURBULENCE (3D divergence-free curl field) */
          float sc = 1.0f / max(0.05f, fparams.w);
          acc += eval_curl_noise(rel, sc, t_off) * str;
        }
        else if (ftype == 5) {
          /* DRAG (exponential velocity damping) */
          extra_drag += max(0.0f, str);
        }
      }
      vel += acc * dt;
      if (extra_drag > 1e-6f) {
        vel *= exp(-extra_drag * dt);
      }
    }

    float brownian = sim_params.drag_brown.y;
    if (brownian > 0.0f && dt > 0.0f) {
      uint rng = pcg_hash((uint(sim_params.counts_ping_seed.z) ^
                           (uint(prewarm_step) * 747796405u)) ^
                          (slot * 747796405u + 2891336453u));
      float3 jitter = float3(
          pcg_float01(rng) * 2.0f - 1.0f,
          pcg_float01(rng) * 2.0f - 1.0f,
          pcg_float01(rng) * 2.0f - 1.0f);
      vel += jitter * (brownian * dt);
    }

    /* Exact exponential drag decay: stable for arbitrary accumulated dt. */
    vel *= sim_params.drag_brown.x;

    if (sim_params.vf_center_str.w > 1e-4f) {
      float3 uvw = (pos_emitter - sim_params.vf_center_str.xyz) * sim_params.vf_bounds_tight.xyz +
                   0.5f;
      if (uvw.x >= 0.0f && uvw.x <= 1.0f && uvw.y >= 0.0f && uvw.y <= 1.0f && uvw.z >= 0.0f &&
          uvw.z <= 1.0f)
      {
        float3 f_vel = textureLod(vector_field_tx, uvw, 0.0f).xyz * sim_params.vf_center_str.w;
        if (local_space) {
          f_vel = emitter_rot * f_vel;
        }
        float tight = sim_params.vf_bounds_tight.w;
        if (tight > 1e-4f) {
          vel = mix(vel, f_vel, clamp(tight * dt, 0.0f, 1.0f));
        }
        else {
          vel += f_vel * dt;
        }
      }
    }

    if (sim_params.morph_params.w > 0.5f) {
      uint mp_mask = uint(sim_params.morph_params.z + 0.5f);
      uint mp_idx = pcg_hash(slot * 747796405u + 2891336453u) & mp_mask;
      float3 target_ws = (sim_params.morph_target_to_world *
                          float4(morph_table_buf[mp_idx].xyz, 1.0f))
                             .xyz;
      float3 to_target = target_ws - pos_w;
      vel += (to_target * sim_params.morph_params.x - vel * sim_params.morph_params.y) * dt;
    }

    float3 pos = pos_w + vel * dt;
    float age_norm = vel_age.w + dt * inv_life;
    bool died = (age_norm >= 1.0f);
    /* True only for real impacts (drives "On Collision" sub-emitters). A particle resting on or
     * stuck to a surface re-collides every step with the velocity gravity added during that
     * step, which must not fire events. */
    bool collided = false;
    float min_impact_speed = max(0.5f, 2.5f * length(sim_params.gravity_dt.xyz) * dt);

    /* 3D analytical scene colliders (Box OBB, Sphere, Plane, Cylinder) — preloaded in LDS. */
    if (!died && col_count > 0) {
      float p_rad = max(pos_size.w * 0.5f, 0.01f);
      int resp = sim_params.collision_flags.y;
      float restitution = sim_params.collision_params.x;
      float tang_keep = max(0.0f, 1.0f - sim_params.collision_params.y);
      for (int ci = 0; ci < col_count; ci++) {
        float4 c_inv_x = wg_col_x[ci];
        float4 c_inv_y = wg_col_y[ci];
        float4 c_inv_z = wg_col_z[ci];
        float4 c_ext = wg_col_ext[ci];
        int ctype = int(c_ext.w + 0.5f);
        float3 ext = c_ext.xyz;
        float3 pl = float3(dot(c_inv_x.xyz, pos) + c_inv_x.w,
                           dot(c_inv_y.xyz, pos) + c_inv_y.w,
                           dot(c_inv_z.xyz, pos) + c_inv_z.w);

        bool hit = false;
        float3 n_loc = float3(0.0f, 0.0f, 1.0f);
        float pen = 0.0f;

        if (ctype == 1) {
          /* Oriented Bounding Box (OBB). */
          float3 q = abs(pl) - ext;
          float outside_d = length(max(q, float3(0.0f)));
          float inside_d = min(max(q.x, max(q.y, q.z)), 0.0f);
          float sd = outside_d + inside_d;
          if (sd < p_rad) {
            hit = true;
            pen = p_rad - sd;
            if (outside_d > 1e-5f) {
              float3 sgn = float3(pl.x >= 0.0f ? 1.0f : -1.0f,
                                  pl.y >= 0.0f ? 1.0f : -1.0f,
                                  pl.z >= 0.0f ? 1.0f : -1.0f);
              n_loc = normalize(max(q, float3(0.0f)) * sgn);
            }
            else if (q.x >= q.y && q.x >= q.z) {
              n_loc = float3(pl.x >= 0.0f ? 1.0f : -1.0f, 0.0f, 0.0f);
            }
            else if (q.y >= q.z) {
              n_loc = float3(0.0f, pl.y >= 0.0f ? 1.0f : -1.0f, 0.0f);
            }
            else {
              n_loc = float3(0.0f, 0.0f, pl.z >= 0.0f ? 1.0f : -1.0f);
            }
          }
        }
        else if (ctype == 2) {
          /* Sphere. */
          float d = length(pl);
          if (d < ext.x + p_rad) {
            hit = true;
            pen = (ext.x + p_rad) - d;
            n_loc = (d > 1e-5f) ? (pl / d) : float3(0.0f, 0.0f, 1.0f);
          }
        }
        else if (ctype == 3) {
          /* Oriented finite plane in local XY (+Z normal, slab thickness ext.z). */
          if (abs(pl.x) <= ext.x + p_rad && abs(pl.y) <= ext.y + p_rad &&
              pl.z < p_rad && pl.z > -ext.z)
          {
            hit = true;
            pen = p_rad - pl.z;
            n_loc = float3(0.0f, 0.0f, 1.0f);
          }
        }
        else if (ctype == 4) {
          /* Oriented cylinder along local Z (radius ext.x, half-height ext.z). */
          float r_xy = length(pl.xy);
          float d_rad = r_xy - ext.x;
          float d_z = abs(pl.z) - ext.z;
          float out_d = length(float2(max(d_rad, 0.0f), max(d_z, 0.0f)));
          float in_d = min(max(d_rad, d_z), 0.0f);
          float sd = out_d + in_d;
          if (sd < p_rad) {
            hit = true;
            pen = p_rad - sd;
            if (d_z > d_rad) {
              n_loc = float3(0.0f, 0.0f, pl.z >= 0.0f ? 1.0f : -1.0f);
            }
            else if (r_xy > 1e-5f) {
              n_loc = float3(pl.x / r_xy, pl.y / r_xy, 0.0f);
            }
            else {
              n_loc = float3(1.0f, 0.0f, 0.0f);
            }
          }
        }

        if (hit) {
          float3 n_ws = normalize(c_inv_x.xyz * n_loc.x + c_inv_y.xyz * n_loc.y +
                                  c_inv_z.xyz * n_loc.z);
          pos += n_ws * pen;
          if (resp == 1 || dot(vel, n_ws) < -min_impact_speed) {
            collided = true;
          }
          if (resp == 1) {
            died = true;
            break;
          }
          else if (resp == 2) {
            vel = float3(0.0f);
          }
          else {
            float vn_mag = dot(vel, n_ws);
            if (vn_mag < 0.0f) {
              float3 vn = n_ws * vn_mag;
              float3 vt = vel - vn;
              vel = (-vn * restitution) + (vt * tang_keep);
            }
          }
        }
      }
    }

    /* Optional 3D Mesh Signed Distance Field collision (arbitrary static mesh). */
    if (!died && sim_params.sdf_bmin_enabled.w > 0.5f) {
      float3 p_loc = (sim_params.sdf_world_to_local * float4(pos, 1.0f)).xyz;
      float3 uvw = (p_loc - sim_params.sdf_bmin_enabled.xyz) * sim_params.sdf_inv_size.xyz;
      if (all(greaterThanEqual(uvw, float3(0.0f))) && all(lessThanEqual(uvw, float3(1.0f)))) {
        float4 sdf = texture(sdf_tx, uvw);
        float p_rad = max(pos_size.w * 0.5f, 0.01f);
        if (sdf.w < p_rad) {
          float3 n_ws = normalize(float3x3(sim_params.sdf_local_to_world) * normalize(sdf.xyz));
          pos += n_ws * (p_rad - sdf.w);
          int resp = sim_params.collision_flags.y;
          if (resp == 1 || dot(vel, n_ws) < -min_impact_speed) {
            collided = true;
          }
          if (resp == 1) {
            died = true;
          }
          else if (resp == 2) {
            vel = float3(0.0f);
          }
          else {
            float vn_mag = dot(vel, n_ws);
            if (vn_mag < 0.0f) {
              float3 vn = n_ws * vn_mag;
              float3 vt = vel - vn;
              float restitution = sim_params.collision_params.x;
              float tang_keep = max(0.0f, 1.0f - sim_params.collision_params.y);
              vel = (-vn * restitution) + (vt * tang_keep);
            }
          }
        }
      }
    }

    /* Optional screen-space depth buffer collision against previous frame's opaque Hi-Z mip 0. */
    if (!died && sim_params.collision_flags.x != 0 && dt > 1e-6f) {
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
                died = true;
                collided = true;
              }
              else if (resp == 2) {
                /* STICK (no surface normal here: use the speed). */
                if (length(vel) > min_impact_speed) {
                  collided = true;
                }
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
                if (dot(vel, n) < -min_impact_speed) {
                  collided = true;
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

    int sub_trigger = int(sim_params.sub_emit_params.x + 0.5f);
    if (sub_trigger != 0) {
      bool fire_sub = (died && ((sub_trigger & 1) != 0)) ||
                      (collided && ((sub_trigger & 2) != 0));
      if (fire_sub) {
        int ev_idx = atomicAdd(counters_buf[3], 1);
        int max_ev = int(sim_params.sub_emit_params.z + 0.5f);
        if (ev_idx < max_ev) {
          float inh = sim_params.sub_emit_params.y;
          sub_events_buf[ev_idx * 2 + 0] = float4(pos, 0.0f);
          sub_events_buf[ev_idx * 2 + 1] = float4(vel * inh, 0.0f);
        }
      }
    }

    if (died) {
      is_dead = true;
      local_idx = atomicAdd(wg_dead_count, 1);
    }
    else {
      /* Back to the storage space (emitter space for local-space emitters). Sub-emitter events
       * above intentionally keep world-space position/velocity. */
      float3 pos_store = pos;
      float3 vel_store = vel;
      if (local_space) {
        pos_store = (sim_params.world_to_emitter * float4(pos, 1.0f)).xyz;
        vel_store = float3x3(sim_params.world_to_emitter) * vel;
      }
      particles_buf[slot * 2u + 0u] = float4(pos_store, pos_size.w);
      particles_buf[slot * 2u + 1u] = float4(vel_store, age_norm);

      int trail_stride = int(sim_params.turb_time.z + 0.5f);
      if (trail_stride >= 3) {
        /* O(1) circular ring buffer: trail_buf[tbase].w stores the current head index [0..stride-1]. */
        uint tbase = slot * uint(trail_stride);
        float4 slot0 = trail_buf[tbase];
        int head = clamp(int(slot0.w + 0.5f), 0, trail_stride - 1);
        int prev_idx = (head == 0) ? (trail_stride - 1) : (head - 1);
        float min_dist = sim_params.turb_time.w;
        bool push_new = (min_dist <= 1e-5f) ||
                        (length(pos_store - trail_buf[tbase + uint(prev_idx)].xyz) >= min_dist);
        if (push_new) {
          head = (head + 1 == trail_stride) ? 0 : (head + 1);
          if (head == 0) {
            trail_buf[tbase] = float4(pos_store, 0.0f);
          }
          else {
            trail_buf[tbase] = float4(slot0.xyz, float(head));
            trail_buf[tbase + uint(head)] = float4(pos_store, age_norm);
          }
        }
        else {
          trail_buf[tbase + uint(head)] = float4(pos_store, (head == 0) ? 0.0f : age_norm);
        }
      }

      is_alive = true;
      local_idx = atomicAdd(wg_alive_count, 1);
    }
  }

  barrier();
  if (lid == 0u) {
    if (wg_alive_count > 0) {
      wg_alive_base = atomicAdd(counters_buf[1 + next_idx], wg_alive_count);
      atomicAdd(indirect_buf[1], uint(wg_alive_count));
    }
    if (wg_dead_count > 0) {
      wg_dead_base = atomicAdd(counters_buf[0], wg_dead_count);
    }
  }
  barrier();

  if (is_alive) {
    alive_next_buf[wg_alive_base + local_idx] = slot;
  }
  else if (is_dead) {
    dead_list_buf[wg_dead_base + local_idx] = int(slot);
  }
}
