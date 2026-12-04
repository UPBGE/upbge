/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Structures shared between C++ and GLSL.
 *
 * Anything a shader reads from a buffer has to be declared here and nowhere
 * else, so both sides compile the same layout. Only add data that actually
 * crosses to the GPU; CPU-only bookkeeping stays in the module headers.
 */

#pragma once

#include "GPU_shader_shared_utils.hh"

#ifndef GPU_SHADER
namespace blender::eevee_game {
#endif

/* GameLightData::type. Mirrors `enum class LightType` (eevee_game_defines.hh),
 * which static-asserts against these so the two cannot drift apart. */
#define LIGHT_TYPE_SUN 0u
#define LIGHT_TYPE_POINT 1u
#define LIGHT_TYPE_SPOT 2u
#define LIGHT_TYPE_AREA_RECT 3u
#define LIGHT_TYPE_AREA_ELLIPSE 4u

/* One light, 64 bytes: exactly one cache line per light in the shading loop.
 * Each float3 is followed by a scalar so the std430 layout has no implicit
 * padding and matches the C++ struct byte for byte. */
struct [[host_shared]] GameLightData {
  packed_float3 position;
  uint type;

  /** Color times power: radiant intensity (W/sr) of point, spot and area
   * lights (the latter on their axis), irradiance (W/m2) of suns. */
  packed_float3 color;
  /** Diffuse (x) and specular (y) factors of the light, half floats. */
  uint diffuse_specular;

  /** Spot, area and sun lights. */
  packed_float3 direction;
  /** Emitter radius: sphere radius, half the largest side of an area light,
   * sine of the angular radius of a sun. */
  float radius;

  /** Influence distance; the light contributes nothing beyond it. */
  float attenuation;
  /** Spot cone, half floats: 1 - cos(half angle) (x), and the width of the
   * blend band in the same unit (y). Small values stay small, so the halves
   * keep their precision on narrow cones (an inverse width would overflow). */
  uint spot_shape;
  /** Shadow atlas slot, -1 = no shadow. */
  int shadow_index;
  /** Factor of the light in volume scattering. */
  float volume_factor;
};

/* Fraction of a sun cascade's split depth over which it fades into the next
 * cascade (the last one into no shadow). Each cascade is fitted to also cover
 * the band of the previous one. */
#define SHADOW_CASCADE_BLEND 0.1f

/* One rendered shadow face: a sun cascade (four consecutive entries), a spot
 * light, or one cube face of a point light (six consecutive entries ordered
 * +X -X +Y -Y +Z -Z). GameLightData::shadow_index is the index of the first. */
struct [[host_shared]] GameShadowTileData {
  float4x4 view_proj;
  /** Atlas UV rectangle of the face: min in xy, size in zw. */
  float4 atlas_rect;
  /** 0: static atlas, 1: dynamic atlas. */
  int atlas;
  /** World size of one texel: at unit distance from the light for a
   * perspective face (2 tan(half fov) / resolution), absolute for a cascade. */
  float texel_scale;
  /** Cascades: view depth up to which this cascade is used. */
  float split_depth;
  /** Local lights: the receiver moves this far toward the light (legacy EEVEE bias). */
  float bias;
};

/* Screen tiles of the light culling, in pixels of the render extent. Equal
 * to Hi-Z mip 4 texels: the farthest depth of a tile is one fetch. */
#define LIGHT_TILE_SIZE 16
#define LIGHT_TILE_HIZ_LOD 4

/* Per frame lighting constants, shared by the light culling, the deferred
 * lighting and the forward surfaces. */
struct [[host_shared]] GameLightingData {
  int light_count;
  /** 32 lights per word of the tile masks: ceil(light_count / 32). */
  int word_count;
  int2 tile_count;
  int2 render_extent;
  /** Fog of the forward surfaces: froxel slice w = log(z / near) * log_inv. */
  bool32_t use_volume;
  float volume_z_near;
  float volume_log_inv;
  /** Screen-space reflections of the forward surfaces (see RayTraceModule). */
  bool32_t use_ssr;
  int ssr_max_steps;
  float ssr_max_roughness;
  float ssr_thickness;
  /** Camera far clip distance, with volume_z_near the depth linearization of the trace. */
  float z_far;
  /** Irradiance grids loaded (VolumeProbeModule). Zero: the world lighting is read directly. */
  int volume_probe_count;
  /** Captured sphere probes in sphere_probe_buf. */
  int sphere_probe_count;
};

/* Sphere light probes, besides the world in layer 0 of the radiance array. */
#define GAME_SPHERE_PROBE_MAX 15

/* One captured sphere probe (SphereProbeModule), sorted smallest influence first. */
struct [[host_shared]] GameSphereProbeData {
  /** Rows of the affine world to influence space transform: the influence shape is the unit
   * sphere or cube there. */
  float4 world_to_probe_x;
  float4 world_to_probe_y;
  float4 world_to_probe_z;
  /** Capture point. */
  packed_float3 location;
  /** Parallax volume size over the influence size. */
  float parallax_distance;
  /** Weight = saturate(influence_bias - distance * influence_scale). */
  float influence_scale;
  float influence_bias;
  /** LightProbeShape: 0 ellipsoid, 1 box. */
  int influence_shape;
  int parallax_shape;
  /** Layer of the radiance array. */
  int layer;
  int _pad0;
  int _pad1;
  int _pad2;
};

/* Participating medium that is constant inside a box, evaluated
 * analytically by the volume scatter pass instead of being voxelized. A zero
 * matrix maps every point to the box center: an unbounded medium (world). */
struct [[host_shared]] VolumeBoxData {
  /** Rows of the affine world to unit box [-1, 1]^3 transform. */
  float4 world_to_unit_x;
  float4 world_to_unit_y;
  float4 world_to_unit_z;
  /** Scattering coefficient (RGB) and Henyey-Greenstein anisotropy (A). */
  float4 scattering;
  /** Absorption coefficient (RGB). */
  float4 absorption;
  /** Emitted radiance per unit length (RGB). */
  float4 emission;
};
#define VOLUME_BOX_MAX 64

/* World lighting cube map: mip m is the radiance pre-filtered for the GGX
 * perceptual roughness m / WORLD_CUBE_LOD_MAX. */
#define WORLD_CUBE_MIP_COUNT 6
#define WORLD_CUBE_LOD_MAX 5.0f
/* Face size of the mip the diffuse spherical harmonics are projected from. */
#define WORLD_SH_RES 16

/* Uniform block for `eevee_game_particle_emit_comp.glsl`. */
struct [[host_shared]] GameParticleEmitParams {
  float4x4 emitter_to_world;
  float4 emitter_vel_normal; /* xyz emitter world velocity, w normal_factor */
  float4 vel_factors;        /* x object_factor, y factor_random, z tangent_factor, w particle_size */
  float4 life_size_params;   /* x size_random, y lifetime_sec, z lifetime_random, w trail_stride */
  float4 shape_params;       /* x radius, y inner_radius, z angle_rad, w length */
  float4 shape_box_flags;    /* xyz box_half_extents, w packed (shape_type + 16*shell) */
  float4 motion_delta;       /* xyz (prev_pos - curr_pos) for distance-emit interp, w active */
  int4 counts_seed;          /* x spawn_count, y emit_table_mask, z ping_pong, w frame_seed */
  int4 misc;                 /* x vertex_len, y emit_mode, z capacity, w vertex_first */
};

/* Maximum active scene Force Fields evaluated per GPU particle emitter. */
#define GAME_PARTICLE_FORCE_FIELD_MAX 16
#define GAME_PARTICLE_COLLIDER_MAX 32

struct [[host_shared]] GameParticleForceField {
  float4 pos_strength; /* xyz world pos, w weighted strength */
  float4 dir_type;     /* xyz world +Z axis, w type (1=WIND,2=FORCE,3=VORTEX,4=TURB,5=DRAG) */
  float4 params;       /* x falloff_power, y max_dist (<=0 unlimited), z min_dist, w size/flow */
};

struct [[host_shared]] GameParticleCollider {
  float4 inv_mat_x;    /* row 0 of world->local rigid matrix */
  float4 inv_mat_y;    /* row 1 of world->local rigid matrix */
  float4 inv_mat_z;    /* row 2 of world->local rigid matrix */
  float4 extents_type; /* xyz half-extents, w type (1=BOX,2=SPHERE,3=PLANE,4=CYLINDER) */
};

/* Uniform block for `eevee_game_particle_sim_comp.glsl`. */
struct [[host_shared]] GameParticleSimParams {
  float4x4 hiz_persmat;
  float4x4 hiz_persmat_inv;
  float4x4 morph_target_to_world;
  float4x4 sdf_world_to_local;
  float4x4 sdf_local_to_world;
  /* Local-space emitters store particles in emitter space. The simulation converts each particle
   * to world space (forces, gravity, colliders, SDF, depth, morph) and back. Identity otherwise. */
  float4x4 emitter_to_world;
  float4x4 world_to_emitter;
  float4 gravity_dt;       /* xyz world gravity, w dt */
  float4 drag_brown;       /* x velocity decay exp(-drag*dt)*(1-damping*dt), y brownian,
                            * z damping (already folded into x), w 1.0 if local space */
  float4 wind_turb;        /* xyz extra wind, w emitter turbulence_strength */
  float4 turb_time;        /* x emitter turbulence_scale, y sim_time, z trail_stride, w trail_min_dist */
  float4 collision_params; /* x restitution, y friction, z hiz_uv_scale.x, w hiz_uv_scale.y */
  float4 sub_emit_params;  /* x trigger bitmask, y inherit_vel, z max_events, w collider_count */
  float4 morph_params;     /* x strength, y damping, z table_mask, w active */
  float4 vf_center_str;    /* xyz world center, w strength */
  float4 vf_bounds_tight;  /* xyz inv_2_bounds (0.5 / half_ext), w tightness */
  float4 sdf_bmin_enabled; /* xyz local AABB min, w 1.0 if active else 0.0 */
  float4 sdf_inv_size;     /* xyz 1 / (bmax - bmin), w unused */
  int4 counts_ping_seed;   /* x capacity, y ping_pong, z frame_seed, w force_field_count */
  int4 collision_flags;    /* x use_depth_col, y response, z render_w, w render_h */
};

#ifndef GPU_SHADER
}  // namespace blender::eevee_game
#endif
