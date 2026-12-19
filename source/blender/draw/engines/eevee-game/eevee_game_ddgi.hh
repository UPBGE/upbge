/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Dynamic diffuse global illumination (DDGI).
 *
 * Nested grids of probes (cascades, each with twice the spacing of the previous one) follow the
 * camera, each with its own voxel volume. Every frame:
 *  - The scene around the camera is voxelized: the capture variant of each material is drawn
 *    along each axis with an orthographic view at the voxel resolution, and its fragments write
 *    the albedo, the emission and the direction of their surface into the voxels.
 *  - The light reflected by each voxel face is computed from the lights, their shadow maps and
 *    the probes of the previous frames (the bounces accumulate over the frames).
 *  - The probes of the update list trace rays in the voxels, then blend them into their
 *    octahedral irradiance and visibility maps.
 *
 * The update list holds the probes the grid just reused for a new position (their history is
 * discarded) and then the others in turn, within a ray budget per frame.
 *
 * The surfaces sample the grid with the visibility test of DDGI (eevee_game_ddgi_lib.glsl) and
 * blend to the light probes and the world over its last cell.
 */

#include "BLI_bit_vector.hh"

#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"
#include "draw_view.hh"

#include "eevee_game_defines.hh"
#include "eevee_game_shader_shared.hh"

#include "../eevee/eevee_defines.hh"

struct GPUMaterial;
namespace blender {
struct Material;
}

namespace blender::eevee_game {

using namespace draw;

class GameInstance;

/* Storage buffer slot of GameDDGIData (`DDGIUniform`). Not a uniform buffer: UBO slot 8 is
 * DRW_LAYER_ATTR_UBO_SLOT and Metal has no free UBO slot left (MTL_MAX_UBO). Not SSBO slot 8
 * either, it is DRW_OBJ_ATTR_SLOT. Keep in sync with `DDGIUniform::ddgi_buf`. */
#define GAME_DDGI_BUF_SLOT 13
/* Sampler slot of the probe atlas (`eevee_game_ddgi_data`). */
#define GAME_DDGI_ATLAS_TEX_SLOT PLANAR_PROBE_DEPTH_TEX_SLOT

class DDGIModule {
 public:
  DDGIModule(GameInstance &inst) : inst_(inst) {}

  /* Settings of the frame and reset of the voxelization pass, before the objects are synced. */
  void begin_sync();
  /* Voxelization bucket of the capture variant of a material. */
  PassMain::Sub *material_add(blender::Material *blender_mat, GPUMaterial *gpumat);
  /* Placement of the grid around the camera, update list and allocations. */
  void end_sync();

  /* Voxelization, light injection, probe update. After the shadow maps of the frame, before
   * anything samples the probes. */
  void render();

  bool enabled() const
  {
    return enabled_;
  }
  /* The probes have not settled since the grid was (re)placed: render more frames (F12) or
   * request a redraw (viewport). */
  bool converging() const;

  /* The grid and its maps, for the surfaces sampling them. */
  template<typename PassT> void bind_resources(PassT &pass)
  {
    pass.bind_ssbo(GAME_DDGI_BUF_SLOT, &data_);
    const GPUSamplerState filter = {GPU_SAMPLER_FILTERING_LINEAR};
    pass.bind_texture(GAME_DDGI_ATLAS_TEX_SLOT, &atlas_ref_, filter);
  }

 private:
  /* Ray rotation, update list and passes of one probe update. */
  void frame_update();
  void update_list_build(const int3 grid_offset[DDGI_CASCADE_COUNT], bool reset_all);
  void voxelize();
  void voxelize_cascade(int c);

  GameInstance &inst_;

  bool enabled_ = false;
  int3 voxel_res_ = int3(0);
  /* False until the atlas holds anything: every probe is reset. */
  bool atlas_valid_ = false;
  int3 grid_offset_prev_[DDGI_CASCADE_COUNT] = {};
  float probe_spacing_prev_ = 0.0f;
  /* False until the voxel textures hold every cascade: all of them are voxelized. */
  bool voxels_valid_ = false;
  /* Grid offset of each cascade at its last voxelization. */
  int3 voxel_grid_offset_[DDGI_CASCADE_COUNT] = {};
  /* Cascades voxelized this frame, and the next coarse one in turn. */
  int refresh_cascades_[DDGI_CASCADE_COUNT] = {};
  int refresh_count_ = 0;
  int coarse_cursor_ = 0;
  uint32_t refresh_frame_ = 0;
  /* Probe updates since the grid moved or was reset. */
  int updates_since_change_ = 0;
  /* Next probe of the round robin of the regular updates. */
  int update_cursor_ = 0;
  /* Parity of the probes whose visibility the regular updates blend, see GameDDGIData. */
  int visibility_phase_ = 0;
  uint32_t rng_state_ = 0x9E3779B9u;

  StorageBuffer<GameDDGIData> data_ = {"DDGI.Data"};

  /* Voxels. */
  Texture voxel_albedo_tx_ = {"DDGI.VoxelAlbedo"};
  Texture voxel_emission_tx_ = {"DDGI.VoxelEmission"};
  Texture voxel_faces_tx_ = {"DDGI.VoxelFaces"};
  Texture voxel_radiance_tx_ = {"DDGI.VoxelRadiance"};
  Texture voxel_block_tx_ = {"DDGI.VoxelBlock"};

  /* Irradiance tiles, then the visibility tiles below them. */
  Texture atlas_tx_ = {"DDGI.Atlas"};
  /* Bound while DDGI is off. */
  Texture dummy_atlas_tx_ = {"DDGI.DummyAtlas"};
  gpu::Texture *atlas_ref_ = nullptr;

  StorageVectorBuffer<uint, 1024> update_buf_ = {"DDGI.UpdateList"};
  StorageArrayBuffer<float4, 4096, true> ray_buf_ = {"DDGI.Rays"};

  /* No attachment: the voxelization writes images only. */
  Framebuffer voxel_fb_ = {"DDGI.Voxelize"};
  /* Per cascade, per axis. */
  View voxel_views_[DDGI_CASCADE_COUNT * 3] = {{"DDGI.Voxelize0X"},
                                               {"DDGI.Voxelize0Y"},
                                               {"DDGI.Voxelize0Z"},
                                               {"DDGI.Voxelize1X"},
                                               {"DDGI.Voxelize1Y"},
                                               {"DDGI.Voxelize1Z"},
                                               {"DDGI.Voxelize2X"},
                                               {"DDGI.Voxelize2Y"},
                                               {"DDGI.Voxelize2Z"}};

  PassMain voxel_ps_ = {"DDGI.Voxelize"};
  PassSimple clear_ps_ = {"DDGI.Clear"};
  PassSimple inject_ps_ = {"DDGI.Inject"};
  PassSimple trace_ps_ = {"DDGI.Trace"};
  PassSimple blend_irradiance_ps_ = {"DDGI.BlendIrradiance"};
  PassSimple blend_visibility_ps_ = {"DDGI.BlendVisibility"};
};

}  // namespace blender::eevee_game
