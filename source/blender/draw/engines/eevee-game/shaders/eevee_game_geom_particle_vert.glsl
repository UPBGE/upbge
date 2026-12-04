/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "infos/eevee_game_infos.hh"
#include "infos/eevee_nodetree_infos.hh"

VERTEX_SHADER_CREATE_INFO(eevee_nodetree)
VERTEX_SHADER_CREATE_INFO(eevee_game_geom_particle)

#include "draw_model_lib.glsl"
#include "draw_view_lib.glsl"
#include "eevee_attributes_mesh_lib.glsl"
#include "eevee_nodetree_vert_lib.glsl"
#include "eevee_reverse_z_lib.glsl"
#include "eevee_surf_lib.glsl"

uint particle_hash(uint x)
{
  /* Bob Jenkins / Wang 32-bit mix so adjacent instance indices decorrelate cleanly. */
  x = (x ^ 61u) ^ (x >> 16u);
  x *= 9u;
  x = x ^ (x >> 4u);
  x *= 0x27d4eb2du;
  x = x ^ (x >> 15u);
  return x;
}

void main()
{
  uint res_id = uint(particle_resource_id);
#ifdef DRW_VIEW_MASK
  /* Pass view_id via push constant rather than drw_resource_id_raw(), because
   * instanced/indirect particle draws do not replicate per-instance entries in
   * resource_id_buf[]. */
  drw_view_id = (res_id & DRW_VIEW_MASK);
#endif

  drw_ResourceID_iface.resource_id = res_id;

  /* GameParticle is packed as two float4 records:
   *   [0] pos_size: xyz world position, w radius
   *   [1] vel_age:  xyz world velocity, w normalized age/life in [0, 1] */
  uint inst_idx = uint(gpu_BaseInstance + gl_InstanceID);
  uint slot = (particle_use_alive_list != 0) ? game_particle_alive_buf[inst_idx] : inst_idx;
  uint base = slot * 2u;
  float4 pos_size = game_particle_buf[base];
  float4 vel_age = game_particle_buf[base + 1u];

  float3 center = pos_size.xyz;
  bool is_local_space = ((particle_lut_flags & 4) != 0);
  /* Do not use drw_modelmat(): in the vertex stage it indexes resource_id_buf with
   * gl_InstanceID, which is meaningless (out of bounds) for these indirect instanced draws.
   * The emitter object's resource index is passed explicitly instead. */
  float4x4 emitter_to_world = drw_matrix_buf[res_id >> DRW_VIEW_SHIFT].model;
  if (is_local_space) {
    center = (emitter_to_world * float4(center, 1.0f)).xyz;
    vel_age.xyz = to_float3x3(emitter_to_world) * vel_age.xyz;
  }
  float age_clamped = clamp(vel_age.w, 0.0f, 1.0f);
  float size_scale = mix(particle_size_spin.x, particle_size_spin.y, age_clamped);
  if ((particle_lut_flags & 1) != 0) {
    float fidx = age_clamped * 63.0f;
    uint i0 = uint(floor(fidx));
    uint i1 = min(i0 + 1u, 63u);
    float frac = fidx - float(i0);
    size_scale = max(0.0f,
                     mix(game_particle_lut_buf[64u + i0].x,
                         game_particle_lut_buf[64u + i1].x,
                         frac));
  }
  float radius = pos_size.w * size_scale;

  float spin_angle = 0.0f;
  if (particle_size_spin.z != 0.0f || particle_size_spin.w != 0.0f) {
    float spin_rand = float(particle_hash(uint(particle_seed) ^ (slot * 2654435761u))) *
                          (1.0f / 4294967296.0f) * 2.0f -
                      1.0f;
    spin_angle = (particle_size_spin.z + spin_rand * particle_size_spin.w) * age_clamped;
  }

  if (particle_trail_stride >= 3) {
    /* Continuous camera-facing ribbon trail built from O(1) circular ring buffer.
     * pos.x = logical segment [0=head..stride-1=tail], pos.y = side (-1 or +1).
     * game_particle_trail_buf[tbase].w stores the current ring head index. */
    int seg = clamp(int(pos.x + 0.5f), 0, particle_trail_stride - 1);
    float side = pos.y;
    uint tbase = slot * uint(particle_trail_stride);
    int head = clamp(int(game_particle_trail_buf[tbase].w + 0.5f), 0, particle_trail_stride - 1);
    int ring_cur = (head - seg + particle_trail_stride) % particle_trail_stride;
    float3 p_cur = game_particle_trail_buf[tbase + uint(ring_cur)].xyz;

    int seg_prev = max(0, seg - 1);
    int seg_next = min(particle_trail_stride - 1, seg + 1);
    int ring_prev = (head - seg_prev + particle_trail_stride) % particle_trail_stride;
    int ring_next = (head - seg_next + particle_trail_stride) % particle_trail_stride;
    float3 p_prev = game_particle_trail_buf[tbase + uint(ring_prev)].xyz;
    float3 p_next = game_particle_trail_buf[tbase + uint(ring_next)].xyz;
    if (is_local_space) {
      p_cur = (emitter_to_world * float4(p_cur, 1.0f)).xyz;
      p_prev = (emitter_to_world * float4(p_prev, 1.0f)).xyz;
      p_next = (emitter_to_world * float4(p_next, 1.0f)).xyz;
    }
    float3 tangent = p_prev - p_next;
    float t_len = length(tangent);
    if (t_len > 1e-5f) {
      tangent /= t_len;
    }
    else {
      float spd = length(vel_age.xyz);
      tangent = (spd > 1e-4f) ? (vel_age.xyz / spd) : drw_view().viewinv[1].xyz;
    }

    float3 cam_fwd = drw_view().viewinv[2].xyz;
    float3 to_cam = drw_view_position() - p_cur;
    float tc_len = length(to_cam);
    to_cam = (tc_len > 1e-5f) ? (to_cam / tc_len) : cam_fwd;

    float3 rib_right = cross(to_cam, tangent);
    float rr_len = length(rib_right);
    rib_right = (rr_len > 1e-5f) ? (rib_right / rr_len) : drw_view().viewinv[0].xyz;

    float t_along = float(seg) / float(max(1, particle_trail_stride - 1));
    float half_w = radius * particle_trail_params.x *
                   mix(1.0f, particle_trail_params.y, t_along);

    interp.P = p_cur - to_cam * (half_w * particle_shadow_offset) + rib_right * (side * half_w);
    if (particle_spherical_normals > 1e-4f) {
      float3 cyl_n = normalize(rib_right * side + to_cam * 0.70710678f);
      interp.N = normalize(mix(to_cam, cyl_n, particle_spherical_normals));
    }
    else {
      interp.N = to_cam;
    }
  }
  else if (particle_is_mesh != 0) {
    /* Mesh instancing: orient local +Y along velocity (or identity if stationary),
     * apply optional angular spin around local up, and scale by particle radius. */
    float3x3 rot = float3x3(1.0f);
    float speed = length(vel_age.xyz);
    if (speed > 1e-4f) {
      float3 fwd = vel_age.xyz / speed;
      float3 up_ref = (abs(fwd.z) < 0.99f) ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f);
      float3 right = normalize(cross(fwd, up_ref));
      float3 up = cross(right, fwd);
      rot = float3x3(right, fwd, up);
    }
    if (abs(spin_angle) > 1e-4f) {
      float cs = cos(spin_angle);
      float sn = sin(spin_angle);
      float3x3 spin_m = float3x3(
          float3(cs, sn, 0.0f), float3(-sn, cs, 0.0f), float3(0.0f, 0.0f, 1.0f));
      rot = rot * spin_m;
    }
    interp.P = center + (rot * pos) * radius;
    interp.N = normalize(rot * nor);
  }
  else {
    /* Billboard alignment:
     *   0 = VIEW (camera-facing)
     *   1 = VELOCITY (stretched along velocity vector)
     *   2 = AXIS_Z (world +Z vertical billboard facing camera horizontally) */
    float3 cam_right = drw_view().viewinv[0].xyz;
    float3 cam_up = drw_view().viewinv[1].xyz;
    float3 cam_fwd = drw_view().viewinv[2].xyz;

    float3 b_right = cam_right;
    float3 b_up = cam_up;
    float3 b_norm = cam_fwd;

    if (particle_billboard_align == 0 && abs(spin_angle) > 1e-4f) {
      float cs = cos(spin_angle);
      float sn = sin(spin_angle);
      b_right = cam_right * cs + cam_up * sn;
      b_up = -cam_right * sn + cam_up * cs;
    }
    else if (particle_billboard_align == 1) {
      float speed = length(vel_age.xyz);
      if (speed > 1e-4f) {
        float3 vel_dir = vel_age.xyz / speed;
        float3 side = cross(cam_fwd, vel_dir);
        float side_len = length(side);
        b_right = (side_len > 1e-4f) ? (side / side_len) : cam_right;
        /* Stretch along velocity proportionally to speed. */
        b_up = vel_dir * (1.0f + speed * 0.1f);
      }
    }
    else if (particle_billboard_align == 2) {
      b_up = float3(0.0f, 0.0f, 1.0f);
      float3 side = cross(b_up, cam_fwd);
      float side_len = length(side);
      b_right = (side_len > 1e-4f) ? (side / side_len) : cam_right;
      b_norm = normalize(cross(b_right, b_up));
    }

    interp.P = center - b_norm * (radius * particle_shadow_offset) +
               (b_right * pos.x + b_up * pos.y) * radius;
    if (particle_spherical_normals > 1e-4f) {
      float3 sphere_n = normalize(b_right * pos.x + b_up * pos.y + b_norm * 0.70710678f);
      interp.N = normalize(mix(b_norm, sphere_n, particle_spherical_normals));
    }
    else {
      interp.N = b_norm;
    }
  }

#ifdef MAT_VELOCITY
  /* Approximate previous/next motion displacement from particle velocity (§7.4). */
  motion.prev = -vel_age.xyz * particle_dt_prev;
  motion.next = vel_age.xyz * particle_dt_prev;
#endif

  game_particle_info.index = float(slot);
  game_particle_info.random = float(particle_hash(uint(particle_seed) ^ slot)) *
                              (1.0f / 4294967296.0f);
  game_particle_info.life_time = particle_lifetime_frames;
  game_particle_info.age = vel_age.w * particle_lifetime_frames;
  game_particle_info.size = radius;
  game_particle_info.location = center;
  game_particle_info.velocity = vel_age.xyz;
  if ((particle_lut_flags & 2) != 0) {
    float fidx = age_clamped * 63.0f;
    uint i0 = uint(floor(fidx));
    uint i1 = min(i0 + 1u, 63u);
    float frac = fidx - float(i0);
    game_particle_info.color = mix(game_particle_lut_buf[i0], game_particle_lut_buf[i1], frac);
  }
  else {
    game_particle_info.color = float4(1.0f);
  }

  init_globals();
  attrib_load(MeshVertex{0});

  interp.P += nodetree_displacement();

  gl_Position = reverse_z::transform(drw_point_world_to_homogenous(interp.P));
}
