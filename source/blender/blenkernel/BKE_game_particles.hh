/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup bke
 *
 * Engine-agnostic runtime data for game-engine particle emitters attached to
 * `Object::runtime`. Written by Ketsji (`KX_ParticleManager`) and read by
 * render engines (such as `eevee-game`) without coupling `gameengine` to any
 * specific draw engine.
 */

#include <cstdint>
#include <vector>

#include "BLI_math_matrix_types.hh"
#include "BLI_math_vector_types.hh"

namespace blender {

struct Object;
struct ParticleSettings;

namespace bke {

/* Shared 32-byte GPU instance layout read by particle vertex/compute shaders
 * as two consecutive `float4` entries. */
struct GameParticle {
  float4 pos_size; /* xyz world position, w radius */
  float4 vel_age;  /* xyz world velocity, w normalized age/life in [0, 1] */
};

static_assert(sizeof(GameParticle) == 32, "GameParticle must stay 2 x float4 (32 bytes)");

/* Maximum active scene Force Fields evaluated per game particle emitter. */
constexpr int GAME_PARTICLE_FORCE_FIELD_MAX_COUNT = 16;

enum GameParticleForceFieldType : int {
  GAME_PFIELD_NONE = 0,
  GAME_PFIELD_WIND = 1,
  GAME_PFIELD_FORCE = 2,
  GAME_PFIELD_VORTEX = 3,
  GAME_PFIELD_TURBULENCE = 4,
  GAME_PFIELD_DRAG = 5,
};

/* Engine-agnostic packed scene Force Field (3 x float4 = 48 bytes). */
struct GameParticleForceFieldData {
  float4 pos_strength; /* xyz world position, w weighted strength */
  float4 dir_type;     /* xyz world +Z axis, w GameParticleForceFieldType */
  float4 params;       /* x falloff_power, y max_dist (<=0 unlimited), z min_dist, w size/flow */
};

/* Maximum active 3D analytical scene colliders evaluated per game particle emitter. */
constexpr int GAME_PARTICLE_COLLIDER_MAX_COUNT = 32;

enum GameParticleColliderType : int {
  GAME_PCOL_NONE = 0,
  GAME_PCOL_BOX = 1,      /* Oriented Bounding Box (extents = half-size xyz) */
  GAME_PCOL_SPHERE = 2,   /* Sphere (extents.x = radius) */
  GAME_PCOL_PLANE = 3,    /* Oriented finite plane in XY (extents.xy = half-size, z = thickness) */
  GAME_PCOL_CYLINDER = 4, /* Oriented cylinder along Z (extents.x = radius, extents.z = half-height) */
};

/* Engine-agnostic packed 3D analytical collider (4 x float4 = 64 bytes).
 * inv_mat_{x,y,z} hold the orthonormal world-to-local rigid transform rows
 * (world_to_local * p_ws = p_local); scale is baked into extents_type.xyz. */
struct GameParticleColliderData {
  float4 inv_mat_x;    /* row 0 of world->local rigid matrix */
  float4 inv_mat_y;    /* row 1 of world->local rigid matrix */
  float4 inv_mat_z;    /* row 2 of world->local rigid matrix */
  float4 extents_type; /* xyz half-extents (meters), w GameParticleColliderType */
};

/* Per-emitter runtime snapshot owned by `GameParticleObjectRuntime`. */
struct GameParticleEmitterState {
  const ParticleSettings *part = nullptr;
  /* Index of the particle system on its object: the same ParticleSettings can be used by several
   * particle systems of one object, each one is a separate emitter. */
  int psys_index = 0;

  /* CPU mode: packed live particles for the current frame. */
  std::vector<GameParticle> cpu_particles;
  uint32_t count = 0;
  uint32_t capacity = 0;
  uint32_t seed = 0;
  float lifetime_frames = 50.0f;
  short mode = 0;            /* eParticleGameMode */
  short billboard_align = 0; /* eParticleGameAlign */

  /* GPU / Mixed mode parameters. */
  uint32_t gpu_spawn_count = 0;
  float gpu_dt = 0.0f;
  float4x4 emitter_to_world = float4x4::identity();
  float3 emitter_velocity = float3(0.0f);
  std::vector<GameParticle> mixed_spawns;
  /* Baked surface/volume spawn points (3 x float4 per point), populated once. */
  std::vector<float4> emit_table;
  uint32_t emit_table_count = 0;

  float3 gravity = float3(0.0f, 0.0f, -9.81f);
  float drag = 0.0f;
  float brownian = 0.0f;
  float damping = 0.0f;
  float normal_factor = 1.0f;
  float object_factor = 0.0f;
  float factor_random = 0.0f;
  float tangent_factor = 0.0f;
  float particle_size = 0.05f;
  float size_random = 0.0f;
  float lifetime_sec = 2.0f;
  float lifetime_random = 0.0f;
  float soft_fade = 0.0f;
  float spherical_normals = 0.0f;
  float size_over_life_start = 1.0f;
  float size_over_life_end = 1.0f;
  float angular_velocity = 0.0f;
  float angular_velocity_random = 0.0f;
  float3 wind = float3(0.0f);
  float turbulence_strength = 0.0f;
  float turbulence_scale = 0.5f;
  float sim_time = 0.0f;
  int trail_segments = 0;
  float trail_width = 1.0f;
  float trail_min_distance = 0.0f;
  float trail_taper = 0.0f;
  const Object *sub_emitter_ob = nullptr;
  short sub_emitter_trigger = 0;
  short sub_emitter_count = 4;
  float sub_emitter_inherit_vel = 0.25f;
  short emission_shape = 0;
  short shape_emit_from_shell = 0;
  float shape_radius = 1.0f;
  float shape_inner_radius = 0.0f;
  float shape_angle = 0.4363323f;
  float shape_length = 0.0f;
  float3 shape_box_size = float3(1.0f);
  std::vector<float4> cpu_trails;
  std::vector<GameParticleForceFieldData> force_fields;
  std::vector<GameParticleColliderData> colliders;
  /* Baked object-space point-cache for target mesh morphing (power-of-2 float4 positions). */
  std::vector<float4> morph_table;
  uint32_t morph_table_count = 0;
  float4x4 morph_target_to_world = float4x4::identity();
  float morph_strength = 0.0f;
  float morph_damping = 4.0f;
  /* 3D Vector Field velocity grid (res_x * res_y * res_z float4 entries). */
  std::vector<float4> vf_grid;
  int3 vf_res = int3(0);
  float3 vf_center = float3(0.0f);
  float3 vf_bounds = float3(4.0f);
  float vf_strength = 0.0f;
  float vf_tightness = 0.0f;
  /* 3D Mesh Signed Distance Field (xyz = local outward normal, w = signed distance). */
  std::vector<float4> sdf_grid;
  int3 sdf_res = int3(0);
  float3 sdf_bmin = float3(0.0f);
  float3 sdf_inv_size = float3(1.0f);
  float4x4 sdf_world_to_local = float4x4::identity();
  float4x4 sdf_local_to_world = float4x4::identity();
  bool sdf_enabled = false;
  short collision = 0;          /* eParticleGameCollision */
  short collision_response = 0; /* eParticleGameResponse */
  float restitution = 0.3f;
  float friction = 0.1f;
  bool cast_shadow = false;
  /* Conservative radius around the emitter origin containing its particles (shadow bounds). */
  float bound_radius = 8.0f;
  bool clear_requested = false;
  bool sort_back_to_front = false;
  bool local_space = false;
  int prewarm_steps = 0;
  float prewarm_dt = 0.0f;
  int prewarm_spawns_per_step = 0;
  float3 emitter_prev_delta = float3(0.0f); /* prev_pos - curr_pos for distance-emit interpolation */
  /* Set true when submitted for the current render pass; reset before Submit(). */
  bool submitted = false;
};

struct GameParticleObjectRuntime {
  std::vector<GameParticleEmitterState> emitters;
  bool active = false;

  GameParticleEmitterState &find_or_add(const ParticleSettings *part, const int psys_index)
  {
    for (GameParticleEmitterState &st : emitters) {
      if (st.part == part && st.psys_index == psys_index) {
        return st;
      }
    }
    emitters.emplace_back();
    emitters.back().part = part;
    emitters.back().psys_index = psys_index;
    return emitters.back();
  }
};

GameParticleObjectRuntime &game_particles_runtime_ensure(Object &object);
void game_particles_runtime_clear(Object &object);
void game_particles_runtime_free(Object &object);

}  // namespace bke
}  // namespace blender
