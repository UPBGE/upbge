/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Patch radiosity global illumination (World Lighting method "Radiosity").
 *
 * The static geometry is baked in the editor (SCENE_OT_eevee_game_gi_bake, see
 * eevee_game_radiosity_bake.hh) into a blob stored on the scene. At runtime the solver of
 * eevee_game_gi_radiosity.hh runs on the CPU, on its own threads while the frames are drawn, at
 * the update rate of the scene: shadow visibility of the lights per patch, the bounces and a
 * slice of the probe gather. Its results are
 * uploaded where they changed:
 *  - The indirect irradiance of each patch (SSBO), read by the static surfaces through a hash
 *    of their position (no leaks through walls).
 *  - A sparse volume of L1 irradiance probes over a dense coarse grid (one 3D texture), read by
 *    the dynamic objects, the transparent surfaces and where the hash misses.
 *
 * The surfaces read it in `eevee_game_gi_radiosity_lib.glsl` through `eevee_game_lightprobe_lib`.
 */

#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"

#include "eevee_game_gi_radiosity.hh"

#include <future>
#include <memory>

namespace blender::eevee_game {

/** gi::ParallelFor on Blender's task scheduler: the threads of the solver and of the bake. */
void radiosity_parallel_for(uint32_t n,
                            uint32_t grain,
                            const std::function<void(uint32_t, uint32_t)> &fn);

using namespace draw;

class GameInstance;

/* Sampler slot of the probe volume (`eevee_game_radiosity_data`): EEVEE's object id slot, which
 * no game shader uses. The material textures of the forward surfaces are moved off it. */
#define GAME_RADIOSITY_TEX_SLOT 12
/* Storage slots: the static data (header, bricks, patch hash) and the patch irradiance. The
 * cryptomatte slot of EEVEE and one above the draw manager's. */
#define GAME_RADIOSITY_PATCH_BUF_SLOT 7
#define GAME_RADIOSITY_DATA_BUF_SLOT 12

/* Name of the scene ID property holding the baked blob, and of its description. A leading
 * underscore hides them from the custom properties panel. */
#define GAME_RADIOSITY_PROP_NAME "_eevee_game_gi_radiosity"
#define GAME_RADIOSITY_INFO_PROP_NAME "_eevee_game_gi_radiosity_info"

class RadiosityModule {
 public:
  RadiosityModule(GameInstance &inst);
  ~RadiosityModule();

  /* Loads the bake of the scene when it changed, passes the lights of the frame to the solver.
   * After the lights (and the world sun) are synced. */
  void end_sync();

  /* Sky light from the world harmonics, solver step and upload of what changed. After the world
   * lighting maps of the frame were made, before anything samples the results. */
  void render();
  /* F12: runs the solver until it settles, without rendering in between. */
  void settle();

  bool enabled() const
  {
    return enabled_;
  }
  /* The bounces or the probes have not settled: render more frames (F12) or request a redraw
   * (viewport). */
  bool converging() const
  {
    return enabled_ && converging_;
  }

  template<typename PassT> void bind_resources(PassT &pass)
  {
    const GPUSamplerState filter = {GPU_SAMPLER_FILTERING_LINEAR};
    pass.bind_texture(GAME_RADIOSITY_TEX_SLOT, &volume_ref_, filter);
    pass.bind_ssbo(GAME_RADIOSITY_DATA_BUF_SLOT, &data_buf_);
    pass.bind_ssbo(GAME_RADIOSITY_PATCH_BUF_SLOT, &patch_buf_);
  }

 private:
  /* (Re)creates the GPU resources of the loaded bake, or the dummies when there is none. */
  void resources_create();
  void resources_free();
  void sky_update();
  void upload();
  /* Results of one solver step: upload, convergence, statistics. */
  void frame_end(bool changed, const gi::FrameStats &stats, float ms_update);
  /* Waits for the step running on its own threads, then frame_end(). */
  void task_join();

  GameInstance &inst_;

  std::unique_ptr<gi::RadiositySystem> system_;
  /* Identity of the loaded blob: the original scene property and a hash of its content. */
  const void *blob_ptr_ = nullptr;
  size_t blob_size_ = 0;
  uint64_t blob_hash_ = 0;

  bool enabled_ = false;
  bool converging_ = false;
  /* The bake failed to load: not retried until it changes. */
  bool blob_invalid_ = false;
  uint64_t sky_version_ = uint64_t(-1);

  /* Texel extents of one channel of the brick atlas and of the coarse grid. The volume texture
   * stacks along Z: the atlas of R, G, B, then the coarse grid of R, G, B. */
  int3 atlas_size_ = int3(0);
  int3 coarse_size_ = int3(0);

  Texture volume_tx_ = {"Radiosity.Volume"};
  gpu::Texture *volume_ref_ = nullptr;
  gpu::StorageBuf *data_buf_ = nullptr;
  gpu::StorageBuf *patch_buf_ = nullptr;

  /* Solver step running while the frame is drawn (viewport and game). */
  std::future<bool> task_;
  /* Launch time of the last step (seconds, steady clock), for the update rate. */
  double last_step_s_ = -1.0;
  gi::FrameStats task_stats_;
  float task_ms_ = 0.0f;
  /* Time the render thread waited for it. */
  float ms_wait_ = 0.0f;

  /* EEVEE_GAME_RADIOSITY_STATS accumulators. */
  float stats_sum_[11] = {};
  int stats_frames_ = 0;
};

}  // namespace blender::eevee_game
