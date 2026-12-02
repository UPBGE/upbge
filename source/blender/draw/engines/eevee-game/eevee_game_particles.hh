/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <memory>

#include "BLI_map.hh"
#include "BLI_math_matrix_types.hh"
#include "BLI_math_vector_types.hh"

#include "DRW_gpu_wrapper.hh"
#include "DRW_render.hh"
#include "GPU_batch.hh"
#include "draw_handle.hh"
#include "draw_pass.hh"
#include "eevee_game_shader_shared.hh"

namespace blender {
struct Object;
struct ParticleSettings;
}

namespace blender::eevee_game {

using namespace draw;

class GameInstance;
struct ObjectHandle;

/* -------------------------------------------------------------------- */
/** \name GameParticle
 *
 * Shared 32-byte GPU instance layout read by `eevee_game_geom_particle_vert.glsl`
 * as two consecutive `float4` entries in `game_particle_buf[]`.
 * \{ */

struct GameParticle {
  float4 pos_size; /* xyz world position, w radius */
  float4 vel_age;  /* xyz world velocity, w normalized age/life in [0, 1] */
};

static_assert(sizeof(GameParticle) == 32, "GameParticle must stay 2 x float4 (32 bytes)");

/* Per-frame hand-off record submitted by KX_ParticleManager::Submit(). */
struct GameParticleEmitterDraw {
  const Object *ob_orig = nullptr;
  const ParticleSettings *part = nullptr;
  /* CPU mode: packed GameParticle array valid for this frame. */
  const GameParticle *cpu_particles = nullptr;
  uint32_t count = 0;
  uint32_t capacity = 0;
  uint32_t seed = 0;
  float lifetime_frames = 50.0f;
  short mode = 0;            /* eParticleGameMode */
  short billboard_align = 0; /* eParticleGameAlign */
  /* GPU / Mixed mode parameters (used in Phases 3-4). */
  uint32_t gpu_spawn_count = 0;
  float gpu_dt = 0.0f;
  float4x4 emitter_to_world = float4x4::identity();
  float3 emitter_velocity = float3(0.0f);
  const GameParticle *mixed_spawns = nullptr;
  uint32_t mixed_spawn_count = 0;
  const float4 *emit_table = nullptr;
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
  bool clear_requested = false;
  bool sort_back_to_front = false;
};

/* Per-frame registry called by KX_ParticleManager before rendering. */
void game_particles_begin_frame();
void game_particles_submit(const GameParticleEmitterDraw &emitter);
void game_particles_clear_frame();

/** \} */

/* -------------------------------------------------------------------- */
/** \name ParticleModule
 *
 * Owns GPU particle buffers and draws submitted game particle emitters
 * through `game_particle_codegen` + `eevee_game_geom_particle`.
 * \{ */

class ParticleModule {
 public:
  explicit ParticleModule(GameInstance &inst);
  ~ParticleModule();

  void begin_sync();
  void sync_object(Object *ob, const ObjectHandle &handle, ResourceHandleRange res_handle);
  void end_sync();
  void compute_step();

 private:
  struct EmitterKey {
    uint64_t ob_hash = 0;
    uint64_t part_id = 0;

    uint64_t hash() const
    {
      return ob_hash ^ (part_id * 0x9e3779b97f4a7c15ULL);
    }

    bool operator==(const EmitterKey &other) const
    {
      return ob_hash == other.ob_hash && part_id == other.part_id;
    }
  };

  struct EmitterEntry {
    StorageArrayBuffer<GameParticle> particle_buf = {"GameParticleBuf"};
    StorageBuffer<DrawCommand, true> indirect_buf = {"GameParticleIndirectBuf"};
    /* GPU/Mixed simulation buffers (allocated lazily on first GPU/Mixed use). */
    StorageArrayBuffer<float> inv_life_buf = {"GameParticleInvLifeBuf"};
    StorageArrayBuffer<int32_t> dead_list_buf = {"GameParticleDeadListBuf"};
    StorageArrayBuffer<uint32_t> alive_buf[2] = {{"GameParticleAlive0"}, {"GameParticleAlive1"}};
    StorageArrayBuffer<int32_t> counters_buf = {"GameParticleCountersBuf"};
    StorageArrayBuffer<uint32_t> sort_keys_buf = {"GameParticleSortKeysBuf"};
    StorageArrayBuffer<float4> emit_table_buf = {"GameParticleEmitTableBuf"};
    StorageArrayBuffer<float4> mixed_spawns_buf = {"GameParticleMixedSpawnsBuf"};
    UniformBuffer<GameParticleEmitParams> emit_params_buf = {"GameParticleEmitParams"};
    UniformBuffer<GameParticleSimParams> sim_params_buf = {"GameParticleSimParams"};
    int count = 0;
    int gpu_capacity = 0;
    int sort_pow2 = 0;
    int ping_pong = 0;
    uint32_t emit_table_count = 0;
    bool gpu_initialized = false;
    uint64_t last_seen_frame = 0;
  };

  struct PendingGPUStep {
    EmitterEntry *entry = nullptr;
    gpu::Batch *batch = nullptr;
    int spawn_count = 0;
    int capacity = 0;
    int cur_idx = 0;
    int next_idx = 1;
    bool use_mixed_spawns = false;
    bool sort_back_to_front = false;
  };

  struct PendingCPUIndirect {
    EmitterEntry *entry = nullptr;
    gpu::Batch *batch = nullptr;
    uint32_t instance_count = 0;
  };

  void ensure_quad_batch();
  void ensure_textures_loaded(GPUMaterial *gpumat);
  Object *resolve_instance_mesh(const ParticleSettings *part);
  void init_gpu_emitter(EmitterEntry &entry, const GameParticleEmitterDraw &req);
  gpu::Batch *draw_emitter(Object *ob,
                           const ParticleSettings *part,
                           EmitterEntry &entry,
                           uint32_t seed,
                           float lifetime_frames,
                           int billboard_align,
                           int resource_id,
                           int alive_buf_idx);

  GameInstance &inst_;
  gpu::Batch *quad_batch_ = nullptr;
  StorageArrayBuffer<uint32_t> dummy_alive_buf_ = {"GameParticleDummyAlive"};
  PassSimple compute_ps_ = {"GameParticles.Compute"};
  Vector<PendingGPUStep> pending_gpu_steps_;
  Vector<PendingCPUIndirect> pending_cpu_indirects_;
  Map<EmitterKey, std::unique_ptr<EmitterEntry>> emitters_;
  uint64_t frame_index_ = 0;
};

/** \} */

}  // namespace blender::eevee_game
