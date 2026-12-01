/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <memory>

#include "BLI_map.hh"
#include "BLI_math_vector_types.hh"

#include "DRW_gpu_wrapper.hh"
#include "DRW_render.hh"
#include "GPU_batch.hh"
#include "draw_handle.hh"

namespace blender {
struct Object;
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

/** \} */

/* -------------------------------------------------------------------- */
/** \name ParticleModule
 *
 * /* SPIKE: phase 1 *\/
 * Minimal static-SSBO emitter renderer that validates the `game_particle_codegen`
 * path, billboard quad attribute binding, Particle Info interface, and indirect
 * drawing before simulation backends are added in phases 2-3.
 * \{ */

class ParticleModule {
 public:
  explicit ParticleModule(GameInstance &inst);
  ~ParticleModule();

  void begin_sync();
  void sync_object(Object *ob, const ObjectHandle &handle, ResourceHandleRange res_handle);
  void end_sync();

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

  /* SPIKE: phase 1 */
  struct EmitterEntry {
    StorageArrayBuffer<GameParticle> particle_buf = {"GameParticleBuf"};
    StorageBuffer<DrawCommand, true> indirect_buf = {"GameParticleIndirectBuf"};
    int count = 0;
    uint64_t last_seen_frame = 0;
  };

  void ensure_quad_batch();
  void ensure_textures_loaded(GPUMaterial *gpumat);

  GameInstance &inst_;
  gpu::Batch *quad_batch_ = nullptr;
  Map<EmitterKey, std::unique_ptr<EmitterEntry>> emitters_;
  uint64_t frame_index_ = 0;
};

/** \} */

}  // namespace blender::eevee_game
