/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <memory>

#include "BKE_game_particles.hh"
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

/* Over-lifetime LUT: 64 RGBA color samples followed by 64 size samples (UBO, see infos). */
static constexpr int GAME_PARTICLE_LUT_SIZE = 128;
struct ObjectHandle;

/* -------------------------------------------------------------------- */
/** \name ParticleModule
 *
 * Owns GPU particle buffers and draws game particle emitters read from
 * `Object::runtime->game_particles` (or static viewport preview outside BGE)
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
    /* Particle system index on the object: one ParticleSettings may be shared by several. */
    uint64_t psys_index = 0;

    uint64_t hash() const
    {
      return ob_hash ^ (part_id * 0x9e3779b97f4a7c15ULL) ^ (psys_index * 0xc2b2ae3d27d4eb4fULL);
    }

    bool operator==(const EmitterKey &other) const
    {
      return ob_hash == other.ob_hash && part_id == other.part_id &&
             psys_index == other.psys_index;
    }
  };

  struct SliceIndirectSet {
    std::unique_ptr<StorageBuffer<DrawCommand, true>[]> cmds;
    int count = 0;
  };

  struct EmitterEntry {
    StorageArrayBuffer<bke::GameParticle> particle_buf = {"GameParticleBuf"};
    StorageBuffer<DrawCommand, true> indirect_buf = {"GameParticleIndirectBuf"};
    std::unique_ptr<SliceIndirectSet> slice_indirects;
    StorageBuffer<DispatchCommand> sim_dispatch_buf = {"GameParticleSimDispatch"};
    /* GPU/Mixed simulation buffers (allocated lazily on first GPU/Mixed use). */
    StorageArrayBuffer<float> inv_life_buf = {"GameParticleInvLifeBuf"};
    StorageArrayBuffer<int32_t> dead_list_buf = {"GameParticleDeadListBuf"};
    StorageArrayBuffer<uint32_t> alive_buf[2] = {{"GameParticleAlive0"}, {"GameParticleAlive1"}};
    StorageArrayBuffer<int32_t> counters_buf = {"GameParticleCountersBuf"};
    StorageArrayBuffer<uint32_t> sort_keys_buf = {"GameParticleSortKeysBuf"};
    /* Radix sort scratch (allocated on first sort): ping-pong keys/slots and digit histogram. */
    StorageArrayBuffer<uint32_t> radix_keys_tmp = {"GameParticleRadixKeysTmp"};
    StorageArrayBuffer<uint32_t> radix_vals_tmp = {"GameParticleRadixValsTmp"};
    StorageArrayBuffer<uint32_t> radix_hist = {"GameParticleRadixHist"};
    StorageArrayBuffer<float4> emit_table_buf = {"GameParticleEmitTableBuf"};
    StorageArrayBuffer<float4> mixed_spawns_buf = {"GameParticleMixedSpawnsBuf"};
    StorageArrayBuffer<GameParticleForceField> force_fields_buf = {"GameParticleForceFields"};
    StorageArrayBuffer<float4> trail_buf = {"GameParticleTrailBuf"};
    StorageArrayBuffer<float4> sub_events_buf = {"GameParticleSubEvents"};
    StorageArrayBuffer<float4> morph_table_buf = {"GameParticleMorphTable"};
    UniformArrayBuffer<float4, GAME_PARTICLE_LUT_SIZE> lut_buf = {"GameParticleLUTBuf"};
    draw::Texture vector_field_tx = {"GameParticleVectorField"};
    int3 vf_res = int3(0);
    draw::Texture sdf_tx = {"GameParticleSDF"};
    int3 sdf_res = int3(0);
    uint64_t lut_hash = 0;
    UniformBuffer<GameParticleEmitParams> emit_params_buf = {"GameParticleEmitParams"};
    UniformBuffer<GameParticleEmitParams> sub_emit_params_buf = {"GameParticleSubEmitParams"};
    UniformBuffer<GameParticleSimParams> sim_params_buf = {"GameParticleSimParams"};
    UniformBuffer<GameParticleEmitParams> prewarm_emit_buf[2] = {{"GameParticlePrewarmEmit0"},
                                                                 {"GameParticlePrewarmEmit1"}};
    UniformBuffer<GameParticleSimParams> prewarm_sim_buf[2] = {{"GameParticlePrewarmSim0"},
                                                               {"GameParticlePrewarmSim1"}};
    int force_field_count = 0;
    int collider_count = 0;
    uint32_t morph_table_count = 0;
    int trail_stride = 0;
    bool has_sub_events = false;
    int count = 0;
    int gpu_capacity = 0;
    int sort_pow2 = 0;
    int ping_pong = 0;
    uint32_t emit_table_count = 0;
    bool gpu_initialized = false;
    uint64_t last_seen_frame = 0;
    /* Static preview: identity of the mesh/count the preview buffer was built from. */
    uint64_t preview_key = 0;
    /* Radius of the dynamic shadow caster sphere around the emitter origin. */
    float shadow_radius = 8.0f;
    /* Frame this entry was last uploaded/simulated (guards against per-instance re-syncs). */
    uint64_t synced_frame = 0;
  };

  struct PendingGPUStep {
    EmitterEntry *entry = nullptr;
    gpu::Batch *batch = nullptr;
    const Object *owner_ob_orig = nullptr;
    const Object *sub_emitter_ob = nullptr;
    int spawn_count = 0;
    int capacity = 0;
    int cur_idx = 0;
    int next_idx = 1;
    bool use_mixed_spawns = false;
    bool sort_back_to_front = false;
    bool use_depth_collision = false;
    int collision_response = 0;
    float restitution = 0.3f;
    float friction = 0.1f;
    int sub_emitter_trigger = 0;
    int sub_emitter_count = 0;
    float sub_emitter_inherit_vel = 0.25f;
    int prewarm_steps = 0;
    float prewarm_dt = 0.0f;
    int prewarm_spawns_per_step = 0;
    float drag = 0.0f;
    float4x4 ob_to_world = float4x4::identity();
    bool local_space = false;
    bool use_global_slices = false;
    /* GPU mode: explicit world/emitter-space spawn records (Python burst(pos, vel), CPU
     * sub-emitter events) appended by an extra emit pass from mixed_spawns_buf. */
    int explicit_spawn_count = 0;
  };

  struct PendingCPUIndirect {
    EmitterEntry *entry = nullptr;
    gpu::Batch *batch = nullptr;
    uint32_t instance_count = 0;
    float4x4 ob_to_world = float4x4::identity();
    bool local_space = false;
    bool use_global_slices = false;
  };

  struct PendingSortedDraw {
    Object *ob = nullptr;
    const ParticleSettings *part = nullptr;
    EmitterEntry *entry = nullptr;
    uint32_t seed = 0;
    float lifetime_frames = 1.0f;
    int billboard_align = 0;
    float soft_fade = 0.0f;
    float spherical_normals = 0.0f;
    float4 size_spin = float4(1.0f, 1.0f, 0.0f, 0.0f);
    int trail_segments = 0;
    float2 trail_params = float2(1.0f, 0.0f);
    bool cast_shadow = false;
    bool local_space = false;
    int resource_id = 0;
    int alive_buf_idx = -1;
    int gpu_step_idx = -1;
    int cpu_indirect_idx = -1;
    float est_z_far = 0.0f;
    float est_z_near = 0.0f;
  };

  void ensure_quad_batch();
  gpu::Batch *ensure_ribbon_batch(int segments);
  void ensure_textures_loaded(GPUMaterial *gpumat);
  Object *resolve_instance_mesh(const ParticleSettings *part);
  bool is_opaque_mesh_emitter(const ParticleSettings *part);
  int global_sort_slices_get() const;
  void init_gpu_emitter(EmitterEntry &entry, const bke::GameParticleEmitterState &req);
  gpu::Batch *draw_emitter(Object *ob,
                           const ParticleSettings *part,
                           EmitterEntry &entry,
                           uint32_t seed,
                           float lifetime_frames,
                           int billboard_align,
                           float soft_fade,
                           float spherical_normals,
                           float4 size_spin,
                           int trail_segments,
                           float2 trail_params,
                           bool cast_shadow,
                           bool local_space,
                           int resource_id,
                           int alive_buf_idx,
                           int global_slice_count = 0,
                           float global_est_far = 0.0f,
                           float global_est_near = 0.0f);

  GameInstance &inst_;
  gpu::Batch *quad_batch_ = nullptr;
  Map<int, gpu::Batch *> ribbon_batches_;
  StorageArrayBuffer<uint32_t> dummy_alive_buf_ = {"GameParticleDummyAlive"};
  StorageArrayBuffer<GameParticleForceField> dummy_force_field_buf_ = {
      "GameParticleDummyForceField"};
  StorageArrayBuffer<GameParticleCollider> scene_colliders_buf_ = {"GameParticleSceneColliders"};
  StorageArrayBuffer<GameParticleCollider> dummy_collider_buf_ = {"GameParticleDummyCollider"};
  int scene_collider_count_ = 0;
  uint64_t scene_colliders_frame_ = 0;
  StorageArrayBuffer<float4> dummy_trail_buf_ = {"GameParticleDummyTrail"};
  StorageArrayBuffer<float4> dummy_emit_table_buf_ = {"GameParticleDummyEmitTable"};
  UniformArrayBuffer<float4, GAME_PARTICLE_LUT_SIZE> dummy_lut_buf_ = {"GameParticleDummyLUT"};
  StorageArrayBuffer<int32_t> dummy_counters_buf_ = {"GameParticleDummyCounters"};
  StorageArrayBuffer<uint32_t, 4, false> global_bounds_buf_ = {"GameParticleGlobalBounds"};
  StorageArrayBuffer<float, 4, false> smooth_bounds_buf_ = {"GameParticleSmoothBounds"};
  bool smooth_bounds_initialized_ = false;
  draw::Texture dummy_hiz_tx_ = {"GameParticleDummyHiZ"};
  draw::Texture dummy_vf_tx_ = {"GameParticleDummyVF"};
  draw::Texture dummy_sdf_tx_ = {"GameParticleDummySDF"};
  PassSimple compute_ps_ = {"GameParticles.Compute"};
  Vector<PendingGPUStep> pending_gpu_steps_;
  Vector<PendingCPUIndirect> pending_cpu_indirects_;
  Vector<PendingSortedDraw> pending_sorted_draws_;
  Map<EmitterKey, std::unique_ptr<EmitterEntry>> emitters_;
  uint64_t frame_index_ = 0;
};

/** \} */

}  // namespace blender::eevee_game
