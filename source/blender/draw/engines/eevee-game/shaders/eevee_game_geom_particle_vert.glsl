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
  uint base = uint(gl_InstanceID) * 2u;
  float4 pos_size = game_particle_buf[base];
  float4 vel_age = game_particle_buf[base + 1u];

  float3 center = pos_size.xyz;
  float radius = pos_size.w;

  /* VIEW billboard alignment: orient the unit quad [-1, 1]^2 along the camera
   * basis extracted from viewinv so particles always face the viewer. */
  float3 cam_right = drw_view().viewinv[0].xyz;
  float3 cam_up = drw_view().viewinv[1].xyz;
  float3 cam_fwd = drw_view().viewinv[2].xyz;

  interp.P = center + (cam_right * pos.x + cam_up * pos.y) * radius;
  interp.N = cam_fwd;

  game_particle_info.index = float(gl_InstanceID);
  game_particle_info.random = float(particle_hash(uint(particle_seed) ^ uint(gl_InstanceID))) *
                              (1.0f / 4294967296.0f);
  game_particle_info.life_time = particle_lifetime_frames;
  game_particle_info.age = vel_age.w * particle_lifetime_frames;
  game_particle_info.size = radius;
  game_particle_info.location = center;
  game_particle_info.velocity = vel_age.xyz;

  init_globals();
  attrib_load(MeshVertex{0});

  interp.P += nodetree_displacement();

  gl_Position = reverse_z::transform(drw_point_world_to_homogenous(interp.P));
}
