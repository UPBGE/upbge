/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_game_ddgi.hh"
#include "eevee_game_instance.hh"

#include "BLI_math_matrix.hh"
#include "BLI_math_quaternion.hh"

#include <cstdlib>

#include "DNA_material_types.h"
#include "DNA_scene_types.h"

#include "GPU_debug.hh"
#include "GPU_material.hh"

namespace blender::eevee_game {

/* F12: updates of every probe that let the bounces settle, then that average the noise. */
static constexpr int DDGI_RENDER_SETTLE_UPDATES = 24;
static constexpr int DDGI_RENDER_AVERAGE_UPDATES = 24;

static const int3 ddgi_grid_size = int3(DDGI_GRID_SIZE_XY, DDGI_GRID_SIZE_XY, DDGI_GRID_SIZE_Z);

/* Remainder in [0, b), on either side of the world origin. */
static int3 grid_mod(int3 a, int3 b)
{
  int3 r = int3(a.x % b.x, a.y % b.y, a.z % b.z);
  for (int i = 0; i < 3; i++) {
    if (r[i] < 0) {
      r[i] += b[i];
    }
  }
  return r;
}

/* Storage of index `index` within a cascade. */
static int3 storage_from_linear(int index)
{
  const int3 size = ddgi_grid_size;
  return int3(index % size.x, (index / size.x) % size.y, index / (size.x * size.y));
}

static constexpr int ddgi_total_probe_count = DDGI_PROBE_COUNT * DDGI_CASCADE_COUNT;

/* xorshift32: the ray rotation only needs to change every frame. */
static float random_float(uint32_t &state)
{
  state ^= state << 13;
  state ^= state >> 17;
  state ^= state << 5;
  return float(state >> 8) * (1.0f / float(1 << 24));
}

void DDGIModule::begin_sync()
{
  const SceneEEVEE &eevee = inst_.scene->eevee;
  enabled_ = !inst_.is_overlay_pass && eevee.game_gi_method == SCE_EEVEE_GAME_GI_DDGI &&
             (eevee.game_flag & SCE_EEVEE_GAME_GI_DISABLED) == 0;

  voxel_ps_.init();
  if (!enabled_) {
    return;
  }

  /* Voxels across the volume horizontally, half as many vertically, as the probes. */
  const int res = 64 << math::clamp(int(eevee.game_gi_resolution), 0, 2);
  voxel_res_ = int3(res, res, res / 2);

  /* Fragment writes only. WORKAROUND (as EEVEE's surfel capture): a color write state keeps the
   * rasterizer from being discarded, nothing is attached. No culling: both sides of every
   * surface are surfaces. */
  voxel_ps_.state_set(DRW_STATE_WRITE_STENCIL);
  voxel_ps_.framebuffer_set(&voxel_fb_);
  /* By slot: the shaders are only known per sub-pass (`eevee_game_surf_voxelize`). */
  voxel_ps_.bind_image(0, &voxel_albedo_tx_);
  voxel_ps_.bind_image(1, &voxel_emission_tx_);
  voxel_ps_.bind_image(2, &voxel_faces_tx_);
  voxel_ps_.bind_ssbo(GAME_DDGI_BUF_SLOT, &data_);
  inst_.pipelines.eevee_globals_bind(voxel_ps_);
}

PassMain::Sub *DDGIModule::material_add(blender::Material * /*blender_mat*/, GPUMaterial *gpumat)
{
  PassMain::Sub &sub = voxel_ps_.sub(GPU_material_get_name(gpumat));
  sub.shader_set(GPU_material_get_shader(gpumat));
  return &sub;
}

void DDGIModule::update_list_build(const int3 grid_offset[DDGI_CASCADE_COUNT], bool reset_all)
{
  update_buf_.clear();
  /* Every cascade shares the budget. */
  const int probe_count = ddgi_total_probe_count;
  /* F12: every probe on every frame, the render waits for them anyway. */
  const int budget = (inst_.render_engine_ != nullptr) ?
                         probe_count :
                         math::max(1, DDGI_FRAME_RAY_BUDGET / data_.ray_count);

  /* Probes reused for a new position, whatever the budget: their content is wrong for it. */
  BitVector<> listed(probe_count, false);
  for (int i = 0; i < probe_count; i++) {
    const int c = i / DDGI_PROBE_COUNT;
    const int3 storage = storage_from_linear(i % DDGI_PROBE_COUNT);
    const int3 world_prev = grid_offset_prev_[c] +
                            grid_mod(storage - grid_offset_prev_[c], ddgi_grid_size);
    const int3 world_new = grid_offset[c] + grid_mod(storage - grid_offset[c], ddgi_grid_size);
    if (reset_all || world_prev != world_new) {
      update_buf_.append(uint(i) | DDGI_UPDATE_RESET_FLAG);
      listed[i].set();
    }
  }
  /* Then the others in turn. */
  for (int n = 0; n < probe_count && update_buf_.size() < budget; n++) {
    const int i = update_cursor_;
    update_cursor_ = (update_cursor_ + 1) % probe_count;
    if (update_cursor_ == 0) {
      visibility_phase_ ^= 1;
    }
    if (!listed[i]) {
      update_buf_.append(uint(i));
    }
  }
  update_buf_.push_update();
}

void DDGIModule::end_sync()
{
  if (!enabled_) {
    data_.enabled = false;
    data_.push_update();
    /* Nothing reads them: give the memory back. */
    voxel_albedo_tx_.free();
    voxel_emission_tx_.free();
    voxel_faces_tx_.free();
    voxel_radiance_tx_.free();
    voxel_block_tx_.free();
    atlas_tx_.free();
    atlas_valid_ = false;
    dummy_atlas_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1));
    dummy_atlas_tx_.clear(float4(0.0f));
    atlas_ref_ = dummy_atlas_tx_;
    return;
  }

  const SceneEEVEE &eevee = inst_.scene->eevee;
  const float distance = math::max(eevee.game_gi_distance, 1.0f);
  /* The coarsest cascade spans the distance, the finest a quarter of it. */
  const float coarsest_spacing = 2.0f * distance / float(DDGI_GRID_SIZE_XY);
  const float base_spacing = coarsest_spacing / float(1 << (DDGI_CASCADE_COUNT - 1));

  /* Voxels: one volume per cascade, stacked along Z (the radiance stacks the six faces of each
   * cascade). */
  const eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE;
  const int3 stacked_res = voxel_res_ * int3(1, 1, DDGI_CASCADE_COUNT);
  /* Recreated: every cascade is voxelized again. */
  if (voxel_albedo_tx_.ensure_3d(gpu::TextureFormat::UNORM_8_8_8_8, stacked_res, usage)) {
    voxels_valid_ = false;
  }
  voxel_emission_tx_.ensure_3d(gpu::TextureFormat::UINT_32, stacked_res, usage);
  voxel_faces_tx_.ensure_3d(
      gpu::TextureFormat::UINT_32, stacked_res, usage | GPU_TEXTURE_USAGE_ATOMIC);
  voxel_radiance_tx_.ensure_3d(gpu::TextureFormat::UINT_32,
                               int3(stacked_res.xy(), stacked_res.z * DDGI_FACE_COUNT),
                               usage);
  /* voxel_res is a multiple of the block size: the blocks stack as the voxels. */
  voxel_block_tx_.ensure_3d(gpu::TextureFormat::UINT_32, stacked_res / DDGI_VOXEL_BLOCK, usage);
  voxel_fb_.ensure(int2(math::reduce_max(voxel_res_)));

  /* Probe maps: irradiance tiles in the top rows, visibility tiles below. */
  /* Tile (x + z * size.x, y + cascade * size.y) of each probe, see ddgi_tile_origin(). */
  const int tiles_x = DDGI_GRID_SIZE_XY * DDGI_GRID_SIZE_Z;
  const int tiles_y = DDGI_GRID_SIZE_XY * DDGI_CASCADE_COUNT;
  const int irradiance_tile = DDGI_IRRADIANCE_RES + 2;
  const int visibility_tile = DDGI_VISIBILITY_RES + 2;
  const int2 atlas_size = int2(tiles_x * math::max(irradiance_tile, visibility_tile),
                               tiles_y * (irradiance_tile + visibility_tile) + tiles_y);
  if (atlas_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, atlas_size, usage)) {
    /* Alpha 0: every probe disabled until its first update. */
    atlas_tx_.clear(float4(0.0f));
    atlas_valid_ = false;
  }
  atlas_ref_ = atlas_tx_;

  /* Each grid around the camera, snapped to its probe spacing. */
  const float3 camera_pos = inst_.uniform_data.viewinv.location();
  GameDDGIData &data = data_;
  data.enabled = true;
  data.grid_size = ddgi_grid_size;
  data.voxel_res = voxel_res_;
  for (int c = 0; c < DDGI_CASCADE_COUNT; c++) {
    const float spacing = base_spacing * float(1 << c);
    const int3 grid_offset = int3(math::floor(camera_pos / spacing)) - ddgi_grid_size / 2;
    /* The voxels cover the probes with half a spacing of margin on every side. */
    const float voxel_size = spacing * float(DDGI_GRID_SIZE_XY) / float(voxel_res_.x);
    data.grid_offset[c] = int4(grid_offset, 0);
    data.cascade_params[c] = float4(spacing, voxel_size, spacing * 2.0f, 0.0f);
    data.voxel_origin[c] = float4((float3(grid_offset) - 0.5f) * spacing, 0.0f);
  }
  data.ray_count = math::clamp(eevee.game_gi_ray_count, 32, DDGI_RAY_MAX);
  /* A probe sees the voxel holding a surface, not the surface: the sampling point stands off it
   * by a voxel, half along the normal, half toward the viewer. In spacing units (the same in
   * every cascade), at most a quarter of the spacing each (Low resolution has two voxels per
   * spacing). */
  const float voxel_in_spacing = float(DDGI_GRID_SIZE_XY) / float(voxel_res_.x);
  data.normal_bias = math::min(0.5f * voxel_in_spacing + 0.1f, 0.25f);
  data.view_bias = math::min(0.5f * voxel_in_spacing + 0.1f, 0.25f);
  data.hysteresis = 0.95f;
  data.sky_roughness = 0.3f;
  data.visibility_atlas_row = tiles_y * irradiance_tile;
  data.offset_atlas_row = tiles_y * (irradiance_tile + visibility_tile);
  {
    const char *debug = getenv("EEVEE_GAME_DDGI_DEBUG");
    data.debug_mode = (debug != nullptr) ? atoi(debug) : 0;
  }

  /* The capture of the sphere probes samples the grid before this frame's update. */
  data.update_count = 0;
  data_.push_update();
}

void DDGIModule::frame_update()
{
  GameDDGIData &data = data_;

  /* Shoemake's uniform random rotation. */
  const float u1 = random_float(rng_state_);
  const float u2 = random_float(rng_state_) * 2.0f * float(M_PI);
  const float u3 = random_float(rng_state_) * 2.0f * float(M_PI);
  const math::Quaternion q(math::sqrt(u1) * math::cos(u3),
                           math::sqrt(1.0f - u1) * math::sin(u2),
                           math::sqrt(1.0f - u1) * math::cos(u2),
                           math::sqrt(u1) * math::sin(u3));
  data.ray_rotation = float4x4(math::from_rotation<float3x3>(math::normalize(q)));

  int3 grid_offset[DDGI_CASCADE_COUNT];
  bool moved = false;
  for (int c = 0; c < DDGI_CASCADE_COUNT; c++) {
    grid_offset[c] = data.grid_offset[c].xyz();
    moved |= grid_offset[c] != grid_offset_prev_[c];
  }
  const float spacing = data.cascade_params[0].x;
  const bool reset_all = !atlas_valid_ || spacing != probe_spacing_prev_;
  update_list_build(grid_offset, reset_all);
  data.update_count = int(update_buf_.size());
  /* F12 needs every update to converge. */
  data.visibility_phase = (inst_.render_engine_ != nullptr) ? -1 : visibility_phase_;

  if (reset_all || moved) {
    updates_since_change_ = 0;
  }

  /* Voxels refreshed this frame, one cascade: every other frame the finest, which holds the
   * detail near the camera, in between the coarser ones in turn (their light trails by a few
   * frames). Any cascade whose volume moved, and all of them for F12 or a reset. */
  {
    const bool refresh_all = reset_all || !voxels_valid_ || inst_.render_engine_ != nullptr;
    int refreshed = 0;
    if (DDGI_CASCADE_COUNT > 1 && (refresh_frame_++ & 1)) {
      refreshed = 1 + coarse_cursor_;
      coarse_cursor_ = (coarse_cursor_ + 1) % (DDGI_CASCADE_COUNT - 1);
    }
    refresh_count_ = 0;
    for (int c = 0; c < DDGI_CASCADE_COUNT; c++) {
      if (refresh_all || c == refreshed || grid_offset[c] != voxel_grid_offset_[c]) {
        refresh_cascades_[refresh_count_++] = c;
        voxel_grid_offset_[c] = grid_offset[c];
      }
    }
    voxels_valid_ = true;
  }
  /* The hysteresis keeps 95% of the history per update: in game a probe is updated about 15
   * times a second, and the light of each new bounce settles in a second or two. F12 updates
   * every probe on every frame and cannot wait that many: it lets the bounces settle with a
   * short history first (0.6^24: all of them), then averages the noise of the rays with a
   * long one. */
  if (inst_.render_engine_ != nullptr) {
    data.hysteresis = (updates_since_change_ < DDGI_RENDER_SETTLE_UPDATES) ? 0.6f : 0.9f;
  }
  else {
    data.hysteresis = 0.95f;
  }
  data_.push_update();
  updates_since_change_++;
  for (int c = 0; c < DDGI_CASCADE_COUNT; c++) {
    grid_offset_prev_[c] = grid_offset[c];
  }
  probe_spacing_prev_ = spacing;
  atlas_valid_ = true;

  ray_buf_.resize(math::max<int64_t>(int64_t(data.update_count) * data.ray_count, 1));

  /* ---- Passes ---- */
  {
    PassSimple &pass = clear_ps_;
    pass.init();
    pass.shader_set(inst_.shaders.static_shader_get(SH_DDGI_CLEAR));
    pass.bind_image("voxel_albedo_img", &voxel_albedo_tx_);
    pass.bind_image("voxel_emission_img", &voxel_emission_tx_);
    pass.bind_image("voxel_faces_img", &voxel_faces_tx_);
    pass.bind_image("voxel_block_img", &voxel_block_tx_);
    pass.bind_ssbo(GAME_DDGI_BUF_SLOT, &data_);
    for (int i = 0; i < refresh_count_; i++) {
      pass.push_constant("cascade", refresh_cascades_[i]);
      pass.dispatch(math::divide_ceil(voxel_res_, int3(4)));
    }
    pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
  }
  {
    PassSimple &pass = inject_ps_;
    pass.init();
    pass.shader_set(inst_.shaders.static_shader_get(SH_DDGI_INJECT));
    pass.bind_texture("voxel_albedo_tx", &voxel_albedo_tx_);
    pass.bind_texture("voxel_emission_tx", &voxel_emission_tx_);
    pass.bind_texture("voxel_faces_tx", &voxel_faces_tx_);
    pass.bind_image("voxel_radiance_img", &voxel_radiance_tx_);
    pass.bind_image("voxel_block_img", &voxel_block_tx_);
    inst_.pipelines.light_data_bind(pass);
    bind_resources(pass);
    for (int i = 0; i < refresh_count_; i++) {
      pass.push_constant("cascade", refresh_cascades_[i]);
      pass.dispatch(math::divide_ceil(voxel_res_, int3(4)));
    }
    pass.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  }
  {
    PassSimple &pass = trace_ps_;
    pass.init();
    pass.shader_set(inst_.shaders.static_shader_get(SH_DDGI_TRACE));
    pass.bind_ssbo("ddgi_update_buf", &update_buf_);
    pass.bind_ssbo("ddgi_ray_buf", &ray_buf_);
    pass.bind_texture("voxel_faces_tx", &voxel_faces_tx_);
    pass.bind_texture("voxel_radiance_tx", &voxel_radiance_tx_);
    pass.bind_texture("voxel_block_tx", &voxel_block_tx_);
    inst_.sphere_probes.bind_radiance(pass);
    /* The probe offsets. */
    bind_resources(pass);
    pass.dispatch(int3(data.update_count, 1, 1));
    pass.barrier(GPU_BARRIER_SHADER_STORAGE);
  }
  for (int visibility = 0; visibility < 2; visibility++) {
    PassSimple &pass = visibility ? blend_visibility_ps_ : blend_irradiance_ps_;
    pass.init();
    pass.shader_set(inst_.shaders.static_shader_get(visibility ? SH_DDGI_BLEND_VISIBILITY :
                                                                 SH_DDGI_BLEND_IRRADIANCE));
    pass.bind_ssbo("ddgi_update_buf", &update_buf_);
    pass.bind_ssbo("ddgi_ray_buf", &ray_buf_);
    pass.bind_image("atlas_img", &atlas_tx_);
    pass.bind_ssbo(GAME_DDGI_BUF_SLOT, &data_);
    if (!visibility) {
      /* The relocation of the probes out of the voxels holding a surface. */
      pass.bind_texture("voxel_faces_tx", &voxel_faces_tx_);
      pass.bind_texture("voxel_radiance_tx", &voxel_radiance_tx_);
      pass.bind_texture("voxel_block_tx", &voxel_block_tx_);
    }
    pass.dispatch(int3(data.update_count, 1, 1));
    pass.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  }
}

void DDGIModule::voxelize()
{
  for (int i = 0; i < refresh_count_; i++) {
    voxelize_cascade(refresh_cascades_[i]);
  }
  data_.voxelize_cascade = 0;
  GPU_framebuffer_viewport_reset(voxel_fb_);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
}

void DDGIModule::voxelize_cascade(int c)
{
  /* The fragments read the cascade they fill from the uniform buffer. */
  data_.voxelize_cascade = c;
  data_.push_update();

  const GameDDGIData &data = data_;
  const float3 extent = float3(voxel_res_) * data.cascade_params[c].y;
  const float3 center = data.voxel_origin[c].xyz() + extent * 0.5f;

  for (int axis = 0; axis < 3; axis++) {
    /* View space (u, v, axis): a cyclic permutation of the world axes, right handed. The view
     * looks down -axis from beyond the volume. */
    const int u = (axis + 1) % 3;
    const int v = (axis + 2) % 3;
    float4x4 viewmat = float4x4::zero();
    viewmat[u][0] = 1.0f;
    viewmat[v][1] = 1.0f;
    viewmat[axis][2] = 1.0f;
    viewmat[3][3] = 1.0f;
    const float half_depth = extent[axis] * 0.5f;
    /* The volume center at view depth half_depth + 1. */
    const float3 eye = center + float3(float(axis == 0), float(axis == 1), float(axis == 2)) *
                                    (half_depth + 1.0f);
    viewmat[3][0] = -eye[u];
    viewmat[3][1] = -eye[v];
    viewmat[3][2] = -eye[axis];
    /* The volume spans the depths [1, 2 half_depth + 1]. Mapped to the upper half of the clip
     * range, it is kept whether the clip range is [-1, 1] or [0, 1]. */
    const float far_clip = 2.0f * half_depth + 1.0f;
    const float near_clip = 1.0f - 2.0f * half_depth;
    const float4x4 winmat = math::projection::orthographic(-extent[u] * 0.5f,
                                                            extent[u] * 0.5f,
                                                            -extent[v] * 0.5f,
                                                            extent[v] * 0.5f,
                                                            near_clip,
                                                            far_clip);
    View &view = voxel_views_[c * 3 + axis];
    view.sync(viewmat, winmat);
    GPU_framebuffer_viewport_set(voxel_fb_, 0, 0, voxel_res_[u], voxel_res_[v]);
    inst_.manager->submit(voxel_ps_, view);
  }
}

bool DDGIModule::converging() const
{
  if (!enabled_) {
    return false;
  }
  if (inst_.render_engine_ != nullptr) {
    return updates_since_change_ < DDGI_RENDER_SETTLE_UPDATES + DDGI_RENDER_AVERAGE_UPDATES;
  }
  /* Each probe updated about eight times: the noise of the first updates averaged, and the
   * light of a few bounces gathered. */
  const int budget = math::max(1, DDGI_FRAME_RAY_BUDGET / math::max(data_.ray_count, 1));
  const int frames_per_cycle = (ddgi_total_probe_count + budget - 1) / budget;
  return updates_since_change_ < frames_per_cycle * 8;
}

void DDGIModule::render()
{
  if (!enabled_) {
    return;
  }
  GPU_debug_group_begin("DDGI");
  frame_update();

  inst_.manager->submit(clear_ps_);

  GPU_debug_group_begin("Voxelize");
  voxelize();
  GPU_debug_group_end();

  inst_.manager->submit(inject_ps_);
  if (data_.update_count > 0) {
    inst_.manager->submit(trace_ps_);
    inst_.manager->submit(blend_irradiance_ps_);
    inst_.manager->submit(blend_visibility_ps_);
  }

  GPU_debug_group_end();
}

}  // namespace blender::eevee_game
