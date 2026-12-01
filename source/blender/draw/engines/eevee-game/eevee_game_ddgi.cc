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

static int3 storage_from_linear(int index)
{
  const int3 size = ddgi_grid_size;
  return int3(index % size.x, (index / size.x) % size.y, index / (size.x * size.y));
}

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
  enabled_ = eevee.game_gi_method == SCE_EEVEE_GAME_GI_DDGI;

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
  voxel_ps_.bind_ubo(GAME_DDGI_UBO_SLOT, &data_);
  inst_.pipelines.eevee_globals_bind(voxel_ps_);
}

PassMain::Sub *DDGIModule::material_add(blender::Material * /*blender_mat*/, GPUMaterial *gpumat)
{
  PassMain::Sub &sub = voxel_ps_.sub(GPU_material_get_name(gpumat));
  sub.shader_set(GPU_material_get_shader(gpumat));
  return &sub;
}

void DDGIModule::update_list_build(int3 grid_offset, bool reset_all)
{
  update_buf_.clear();
  const int probe_count = DDGI_PROBE_COUNT;
  const int budget = math::max(1, DDGI_FRAME_RAY_BUDGET / data_.ray_count);

  /* Probes reused for a new position, whatever the budget: their content is wrong for it. */
  BitVector<> listed(probe_count, false);
  for (int i = 0; i < probe_count; i++) {
    const int3 storage = storage_from_linear(i);
    const int3 world_prev = grid_offset_prev_ +
                            grid_mod(storage - grid_offset_prev_, ddgi_grid_size);
    const int3 world_new = grid_offset + grid_mod(storage - grid_offset, ddgi_grid_size);
    if (reset_all || world_prev != world_new) {
      update_buf_.append(uint(i) | DDGI_UPDATE_RESET_FLAG);
      listed[i].set();
    }
  }
  /* Then the others in turn. */
  for (int n = 0; n < probe_count && update_buf_.size() < budget; n++) {
    const int i = update_cursor_;
    update_cursor_ = (update_cursor_ + 1) % probe_count;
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
  const float spacing = 2.0f * distance / float(DDGI_GRID_SIZE_XY);

  /* Voxels. */
  const eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE;
  voxel_albedo_tx_.ensure_3d(gpu::TextureFormat::UNORM_8_8_8_8, voxel_res_, usage);
  voxel_emission_tx_.ensure_3d(gpu::TextureFormat::UINT_32, voxel_res_, usage);
  voxel_faces_tx_.ensure_3d(
      gpu::TextureFormat::UINT_32, voxel_res_, usage | GPU_TEXTURE_USAGE_ATOMIC);
  voxel_radiance_tx_.ensure_3d(gpu::TextureFormat::UINT_32,
                               int3(voxel_res_.xy(), voxel_res_.z * DDGI_FACE_COUNT),
                               usage);
  voxel_block_tx_.ensure_3d(
      gpu::TextureFormat::UINT_32, math::divide_ceil(voxel_res_, int3(DDGI_VOXEL_BLOCK)), usage);
  voxel_fb_.ensure(int2(math::reduce_max(voxel_res_)));

  /* Probe maps: irradiance tiles in the top rows, visibility tiles below. */
  /* Tile (x + z * size.x, y) of each probe, see ddgi_tile_origin(). */
  const int tiles_x = DDGI_GRID_SIZE_XY * DDGI_GRID_SIZE_Z;
  const int tiles_y = DDGI_GRID_SIZE_XY;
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

  /* The grid around the camera, snapped to the probe spacing. */
  const float3 camera_pos = inst_.uniform_data.viewinv.location();
  const int3 grid_offset = int3(math::floor(camera_pos / spacing)) - ddgi_grid_size / 2;

  GameDDGIData &data = data_;
  data.enabled = true;
  data.grid_offset = grid_offset;
  data.grid_size = ddgi_grid_size;
  data.probe_spacing = spacing;
  data.voxel_res = voxel_res_;
  data.voxel_size = 2.0f * distance / float(voxel_res_.x);
  /* The voxels cover the probes with half a spacing of margin on every side. */
  data.voxel_origin = (float3(grid_offset) - 0.5f) * spacing;
  data.ray_count = math::clamp(eevee.game_gi_ray_count, 32, DDGI_RAY_MAX);
  /* A probe sees the voxel holding a surface, not the surface: the sampling point stands off it
   * by a voxel, half along the normal, half toward the viewer. In spacing units, at most a
   * quarter of the spacing each (Low resolution has two voxels per spacing). */
  const float voxel_in_spacing = data.voxel_size / spacing;
  data.normal_bias = math::min(0.5f * voxel_in_spacing + 0.1f, 0.25f);
  data.view_bias = math::min(0.5f * voxel_in_spacing + 0.1f, 0.25f);
  data.max_distance = spacing * 2.0f;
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

  const int3 grid_offset = data.grid_offset;
  const bool reset_all = !atlas_valid_ || data.probe_spacing != probe_spacing_prev_;
  const bool moved = grid_offset != grid_offset_prev_;
  update_list_build(grid_offset, reset_all);
  data.update_count = int(update_buf_.size());
  data_.push_update();

  if (reset_all || moved) {
    updates_since_change_ = 0;
  }
  updates_since_change_++;
  grid_offset_prev_ = grid_offset;
  probe_spacing_prev_ = data.probe_spacing;
  atlas_valid_ = true;

  ray_buf_.resize(math::max<int64_t>(int64_t(data.update_count) * data.ray_count, 1));

  /* ---- Passes ---- */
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
    pass.dispatch(math::divide_ceil(voxel_res_, int3(4)));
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
    pass.bind_ubo(GAME_DDGI_UBO_SLOT, &data_);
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
  const GameDDGIData &data = data_;
  const float3 extent = float3(voxel_res_) * data.voxel_size;
  const float3 center = data.voxel_origin + extent * 0.5f;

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
    View &view = voxel_views_[axis];
    view.sync(viewmat, winmat);
    GPU_framebuffer_viewport_set(voxel_fb_, 0, 0, voxel_res_[u], voxel_res_[v]);
    inst_.manager->submit(voxel_ps_, view);
  }
  GPU_framebuffer_viewport_reset(voxel_fb_);
  GPU_memory_barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
}

bool DDGIModule::converging() const
{
  if (!enabled_) {
    return false;
  }
  /* Each probe updated about eight times: the noise of the first updates averaged, and the
   * light of a few bounces gathered. */
  const int budget = math::max(1, DDGI_FRAME_RAY_BUDGET / math::max(data_.ray_count, 1));
  const int frames_per_cycle = (DDGI_PROBE_COUNT + budget - 1) / budget;
  return updates_since_change_ < frames_per_cycle * 8;
}

void DDGIModule::render()
{
  if (!enabled_) {
    return;
  }
  GPU_debug_group_begin("DDGI");
  frame_update();

  voxel_albedo_tx_.clear(float4(0.0f));
  voxel_emission_tx_.clear(uint4(0u));
  voxel_faces_tx_.clear(uint4(0u));
  voxel_block_tx_.clear(uint4(0u));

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
