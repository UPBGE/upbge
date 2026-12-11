/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_game_lightprobe.hh"
#include "eevee_game_instance.hh"

#include <algorithm>
#include <cstdio>

#include "BLI_math_constants.hh"
#include "BLI_math_matrix.hh"

#include "DNA_ID.h"
#include "DNA_lightprobe_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_view3d_types.h"

#include "DRW_render.hh"
#include "GPU_debug.hh"
#include "GPU_framebuffer.hh"
#include "GPU_texture.hh"

#include "../eevee/eevee_camera.hh" /* cubeface_mat */

namespace blender::eevee_game {

/* -------------------------------------------------------------------- */
/** \name Sync
 * \{ */

void VolumeProbeModule::begin_sync()
{
  for (Grid &grid : grids_.values()) {
    grid.used = false;
  }
}

void VolumeProbeModule::sync_object(const Object *ob, ObjectHandle &handle)
{
  const LightProbe &probe = DRW_object_get_data_for_drawing<const LightProbe>(*ob);
  if (probe.type != LIGHTPROBE_TYPE_VOLUME) {
    return;
  }
  Grid &grid = grids_.lookup_or_add_default(handle.object_key);
  grid.used = true;

  /* What the upload depends on. Compared, not taken from the recalc flags: the game tags its
   * objects every frame, and a reload of every grid per frame is not free. The cache is
   * re-read every frame: it can be replaced (baked, freed); a bake in progress updates it in
   * place and tags the object for shading. */
  Grid next = grid;
  next.cache = ob->lightprobe_cache;
  next.object_to_world = ob->object_to_world();
  next.normal_bias = probe.grid_normal_bias;
  next.view_bias = probe.grid_view_bias;
  next.facing_bias = probe.grid_facing_bias;
  next.validity_threshold = probe.grid_validity_threshold;
  next.dilation_threshold = probe.grid_dilation_threshold;
  next.dilation_radius = probe.grid_dilation_radius;
  next.intensity = probe.intensity;
  const bool changed = !grid.initialized || (handle.recalc & ID_RECALC_SHADING) != 0 ||
                       next.cache != grid.cache || next.object_to_world != grid.object_to_world ||
                       next.normal_bias != grid.normal_bias || next.view_bias != grid.view_bias ||
                       next.facing_bias != grid.facing_bias ||
                       next.validity_threshold != grid.validity_threshold ||
                       next.dilation_threshold != grid.dilation_threshold ||
                       next.dilation_radius != grid.dilation_radius ||
                       next.intensity != grid.intensity;
  if (!changed) {
    return;
  }

  grid.initialized = true;
  grid.cache = next.cache;
  grid.object_to_world = next.object_to_world;
  grid.normal_bias = next.normal_bias;
  grid.view_bias = next.view_bias;
  grid.facing_bias = next.facing_bias;
  grid.validity_threshold = next.validity_threshold;
  grid.dilation_threshold = next.dilation_threshold;
  grid.dilation_radius = next.dilation_radius;
  grid.intensity = next.intensity;
  /* The size of the grid may have changed: reallocated at the next update. */
  bricks_free(grid.bricks);
  grid.do_update = true;
  any_update_ = true;
}

void VolumeProbeModule::end_sync()
{
  const int64_t removed = grids_.remove_if([&](auto item) {
    if (item.value.used) {
      return false;
    }
    bricks_free(item.value.bricks);
    return true;
  });
  if (removed > 0) {
    any_update_ = true;
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Atlas
 * \{ */

bool VolumeProbeModule::atlas_ensure()
{
  const int pool_size = max_ii(inst_.scene->eevee.gi_irradiance_pool_size, 16);
  if (atlas_tx_.is_valid() && pool_size == pool_size_) {
    return false;
  }
  pool_size_ = pool_size;
  atlas_tx_.free();

  /* EEVEE's layout (VolumeProbeModule::init): bricks side by side in X and Y, the 4 L1
   * coefficients and the validity bits stacked in Z. */
  constexpr int sh_coef_len = 4;
  constexpr int texel_byte_size = 8; /* SFLOAT_16_16_16_16. */
  uint col_count = 0;
  uint row_count = 0;
  /* The highest pool size and the first shape the device accepts. */
  for (uint pool = uint(pool_size); pool >= 16 && !atlas_tx_.is_valid(); pool >>= 1) {
    const int byte_size = 1024 * 1024 * int(pool);
    for (uint cols = 16; cols <= 16384 && !atlas_tx_.is_valid(); cols <<= 1) {
      int3 extent(IRRADIANCE_GRID_BRICK_SIZE);
      extent.z *= sh_coef_len;
      extent.z += IRRADIANCE_GRID_BRICK_SIZE / 4;
      extent.x *= cols;
      const int row_byte_size = math::reduce_mul(extent) * texel_byte_size;
      const uint rows = divide_ceil_u(byte_size, row_byte_size);
      extent.y *= rows;
      atlas_tx_.ensure_3d(gpu::TextureFormat::VOLUME_PROBE_FORMAT,
                          extent,
                          GPU_TEXTURE_USAGE_SHADER_WRITE | GPU_TEXTURE_USAGE_SHADER_READ |
                              GPU_TEXTURE_USAGE_ATTACHMENT);
      if (atlas_tx_.is_valid()) {
        col_count = cols;
        row_count = rows;
      }
    }
  }

  /* Every grid has to be loaded again. */
  for (Grid &grid : grids_.values()) {
    grid.bricks.clear();
    grid.do_update = true;
  }
  brick_pool_.clear();

  if (!atlas_tx_.is_valid()) {
    fprintf(stderr, "EEVEE Game: could not allocate the light probe volume atlas\n");
    return true;
  }
  /* No interpolation with undefined values, no validity bits in the world brick. */
  atlas_tx_.clear(float4(0.0f));

  for (uint i : IndexRange(row_count * col_count)) {
    eevee::IrradianceBrick brick;
    brick.atlas_coord = uint2(i % col_count, i / col_count) * IRRADIANCE_GRID_BRICK_SIZE;
    if (i == 0) {
      world_brick_ = eevee::irradiance_brick_pack(brick);
    }
    else {
      brick_pool_.append(eevee::irradiance_brick_pack(brick));
    }
  }
  return true;
}

Vector<IrradianceBrickPacked> VolumeProbeModule::bricks_alloc(int brick_len)
{
  if (brick_pool_.size() < brick_len) {
    return {};
  }
  Vector<IrradianceBrickPacked> allocated(brick_len);
  allocated.as_mutable_span().copy_from(brick_pool_.as_span().take_back(brick_len));
  brick_pool_.resize(brick_pool_.size() - brick_len);
  return allocated;
}

void VolumeProbeModule::bricks_free(Vector<IrradianceBrickPacked> &bricks)
{
  brick_pool_.extend(bricks.as_span());
  bricks.clear();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Update
 * \{ */

void VolumeProbeModule::update()
{
  if (!dummy_atlas_tx_.is_valid()) {
    const float4 zero(0.0f);
    dummy_atlas_tx_.ensure_3d(
        gpu::TextureFormat::VOLUME_PROBE_FORMAT, int3(1), GPU_TEXTURE_USAGE_SHADER_READ, zero);
    /* Allocate the buffers: they are bound even while nothing reads them. */
    bricks_infos_buf_.append(0);
    bricks_infos_buf_.push_update();
    grids_infos_buf_.push_update();
  }

  /* The grids that have baked data. */
  Vector<Grid *> grids;
  for (Grid &grid : grids_.values()) {
    const LightProbeGridCacheFrame *cache = grid.cache ? grid.cache->grid_static_cache : nullptr;
    if (cache == nullptr || (cache->baking.L0 == nullptr && cache->irradiance.L0 == nullptr)) {
      continue;
    }
    if (cache->size[0] <= 0 || cache->size[1] <= 0 || cache->size[2] <= 0) {
      continue;
    }
    /* One slot is the world's, and the sampling loop needs the terminator after it. */
    if (grids.size() >= IRRADIANCE_GRID_MAX - 2) {
      break;
    }
    grids.append(&grid);
  }

  if (grids.is_empty()) {
    if (atlas_tx_.is_valid()) {
      /* The atlas is tens of MB: only kept while a grid uses it. */
      atlas_tx_.free();
      for (Grid &grid : grids_.values()) {
        grid.bricks.clear();
      }
      brick_pool_.clear();
      pool_size_ = 0;
    }
    atlas_ref_ = dummy_atlas_tx_;
    loaded_count_ = 0;
    any_update_ = false;
    return;
  }

  const bool atlas_new = atlas_ensure();
  if (!atlas_tx_.is_valid()) {
    atlas_ref_ = dummy_atlas_tx_;
    loaded_count_ = 0;
    return;
  }
  atlas_ref_ = atlas_tx_;

  const uint64_t world_version = inst_.world.lighting_version();
  const bool world_update = atlas_new || (world_version != world_version_);
  world_version_ = world_version;

  /* Allocate the bricks of the grids that have none. */
  Vector<Grid *> loaded;
  for (Grid *grid : grids) {
    const int3 grid_size = int3(grid->cache->grid_static_cache->size);
    const int3 size_padded = grid_size + 2;
    if (grid->bricks.is_empty()) {
      const int3 size_in_bricks = math::divide_ceil(size_padded,
                                                    int3(IRRADIANCE_GRID_BRICK_SIZE - 1));
      grid->bricks = bricks_alloc(size_in_bricks.x * size_in_bricks.y * size_in_bricks.z);
      if (grid->bricks.is_empty()) {
        fprintf(stderr,
                "EEVEE Game: light probe volume pool too small for every grid, raise "
                "Light Probes Volume Pool\n");
        continue;
      }
      grid->do_update = true;
    }
    /* The bake works in [-1, 1] object space, the sampling in padded grid units. */
    const float4x4 grid_to_world = grid->object_to_world *
                                   math::from_location<float4x4>(float3(-1.0f)) *
                                   math::from_scale<float4x4>(
                                       float3(2.0f / float3(size_padded - 1))) *
                                   math::from_location<float4x4>(float3(-0.5f));
    grid->world_to_grid_transposed = float3x4(math::transpose(math::invert(grid_to_world)));
    grid->grid_size_padded = size_padded;
    loaded.append(grid);
  }

  bool any_grid_update = world_update || any_update_;
  for (Grid *grid : loaded) {
    any_grid_update |= grid->do_update;
  }
  loaded_count_ = int(loaded.size());
  if (!any_grid_update) {
    return;
  }
  any_update_ = false;

  /* The grids are composited into each other (and the world) at load time: every one is loaded
   * again on any change, as EEVEE does. */
  for (Grid *grid : loaded) {
    grid->do_update = true;
  }

  /* Smallest first: the sampling takes the first grid containing the point. Ties broken by
   * position, the depsgraph order not being deterministic. Same order as EEVEE. */
  std::sort(loaded.begin(), loaded.end(), [](const Grid *a, const Grid *b) {
    const float volume_a = math::determinant(float3x3(a->object_to_world));
    const float volume_b = math::determinant(float3x3(b->object_to_world));
    if (volume_a != volume_b) {
      return volume_a < volume_b;
    }
    const float3 pa = a->object_to_world.location();
    const float3 pb = b->object_to_world.location();
    if (pa.x != pb.x) {
      return pa.x < pb.x;
    }
    if (pa.y != pb.y) {
      return pa.y < pb.y;
    }
    if (pa.z != pb.z) {
      return pa.z < pb.z;
    }
    return a < b;
  });

  bricks_infos_buf_.clear();
  int grid_len = 0;
  for (Grid *grid : loaded) {
    grid->grid_index = grid_len;
    grid->brick_offset = int(bricks_infos_buf_.size());
    bricks_infos_buf_.extend(grid->bricks);
    grids_infos_buf_[grid_len++] = *static_cast<const eevee::VolumeProbeData *>(grid);
  }
  /* The world: last, a single brick containing every point. */
  const int world_grid_index = grid_len++;
  {
    eevee::VolumeProbeData world = {};
    world.world_to_grid_transposed = float3x4::identity();
    world.grid_size_padded = int3(1);
    world.brick_offset = int(bricks_infos_buf_.size());
    grids_infos_buf_[world_grid_index] = world;
    bricks_infos_buf_.append(world_brick_);
  }
  /* Stops the sampling loop. */
  grids_infos_buf_[grid_len].grid_size_padded = int3(-1);
  bricks_infos_buf_.push_update();
  grids_infos_buf_.push_update();

  GPU_debug_group_begin("VolumeProbe.Update");

  if (world_update) {
    /* The world spherical harmonics, in the atlas layout. */
    const eevee::IrradianceBrick brick = eevee::irradiance_brick_unpack(world_brick_);
    world_ps_.init();
    world_ps_.shader_set(inst_.shaders.static_shader_get(SH_VOLUME_PROBE_WORLD));
    world_ps_.bind_ssbo("world_sh_buf", &inst_.world.sh_buf_get());
    world_ps_.bind_image("irradiance_atlas_img", &atlas_tx_);
    world_ps_.push_constant("brick_atlas_coord", int2(brick.atlas_coord));
    /* After the world lighting update that wrote the harmonics. */
    world_ps_.barrier(GPU_BARRIER_SHADER_STORAGE);
    world_ps_.dispatch(int3(1));
    world_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH);
    inst_.manager->submit(world_ps_);
  }

  /* Largest first: each grid composites the ones containing it (sampled from the atlas) into
   * its padding and behind its own lighting. They start at the next grid index. */
  int grid_start_index = int(loaded.size()) + 1;
  for (auto it = loaded.rbegin(); it != loaded.rend(); ++it) {
    grid_start_index--;
    Grid *grid = *it;
    grid->do_update = false;
    const LightProbeGridCacheFrame *cache = grid->cache->grid_static_cache;
    const int3 grid_size = int3(cache->size);

    /* Staging textures of the cache, per grid to keep the memory down. As EEVEE's
     * VolumeProbeModule::set_view(): the bake in progress or the final packed data. */
    Texture irradiance_a_tx = {"irradiance_a_tx"};
    Texture irradiance_b_tx = {"irradiance_b_tx"};
    Texture irradiance_c_tx = {"irradiance_c_tx"};
    Texture irradiance_d_tx = {"irradiance_d_tx"};
    Texture validity_tx = {"validity_tx"};
    const eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ;
    if (cache->baking.L0) {
      irradiance_a_tx.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16_16,
                                grid_size,
                                usage,
                                reinterpret_cast<const float *>(cache->baking.L0));
      irradiance_b_tx.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16_16,
                                grid_size,
                                usage,
                                reinterpret_cast<const float *>(cache->baking.L1_a));
      irradiance_c_tx.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16_16,
                                grid_size,
                                usage,
                                reinterpret_cast<const float *>(cache->baking.L1_b));
      irradiance_d_tx.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16_16,
                                grid_size,
                                usage,
                                reinterpret_cast<const float *>(cache->baking.L1_c));
      validity_tx.ensure_3d(
          gpu::TextureFormat::SFLOAT_16, grid_size, usage, cache->baking.validity);
      if (cache->baking.validity == nullptr) {
        validity_tx.clear(float4(0.0f));
      }
    }
    else {
      irradiance_a_tx.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16,
                                grid_size,
                                usage,
                                reinterpret_cast<const float *>(cache->irradiance.L0));
      irradiance_b_tx.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16,
                                grid_size,
                                usage,
                                reinterpret_cast<const float *>(cache->irradiance.L1_a));
      irradiance_c_tx.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16,
                                grid_size,
                                usage,
                                reinterpret_cast<const float *>(cache->irradiance.L1_b));
      irradiance_d_tx.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16,
                                grid_size,
                                usage,
                                reinterpret_cast<const float *>(cache->irradiance.L1_c));
      validity_tx.ensure_3d(gpu::TextureFormat::UNORM_8, grid_size, usage);
      if (cache->connectivity.validity) {
        GPU_texture_update_sub(validity_tx,
                               GPU_DATA_UBYTE,
                               cache->connectivity.validity,
                               0,
                               0,
                               0,
                               UNPACK3(grid_size));
      }
      else {
        validity_tx.clear(float4(0.0f));
      }
    }
    if (!irradiance_a_tx.is_valid()) {
      const float4 zero(0.0f);
      irradiance_a_tx.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16, int3(1), usage, zero);
      irradiance_b_tx.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16, int3(1), usage, zero);
      irradiance_c_tx.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16, int3(1), usage, zero);
      irradiance_d_tx.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16, int3(1), usage, zero);
      validity_tx.ensure_3d(gpu::TextureFormat::SFLOAT_16, int3(1), usage, zero);
    }

    const bool visibility_available = cache->visibility.L0 != nullptr;
    const bool is_baking = cache->irradiance.L0 == nullptr;
    Texture visibility_a_tx = {"visibility_a_tx"};
    Texture visibility_b_tx = {"visibility_b_tx"};
    Texture visibility_c_tx = {"visibility_c_tx"};
    Texture visibility_d_tx = {"visibility_d_tx"};
    if (visibility_available) {
      visibility_a_tx.ensure_3d(
          gpu::TextureFormat::SFLOAT_16, grid_size, usage, cache->visibility.L0);
      visibility_b_tx.ensure_3d(
          gpu::TextureFormat::SFLOAT_16, grid_size, usage, cache->visibility.L1_a);
      visibility_c_tx.ensure_3d(
          gpu::TextureFormat::SFLOAT_16, grid_size, usage, cache->visibility.L1_b);
      visibility_d_tx.ensure_3d(
          gpu::TextureFormat::SFLOAT_16, grid_size, usage, cache->visibility.L1_c);
      GPU_texture_swizzle_set(visibility_a_tx, "111r");
      GPU_texture_swizzle_set(visibility_b_tx, "111r");
      GPU_texture_swizzle_set(visibility_c_tx, "111r");
      GPU_texture_swizzle_set(visibility_d_tx, "111r");
    }
    else if (!is_baking) {
      /* No visibility: uniform, L0 = 1 and L1 = 0. */
      GPU_texture_swizzle_set(irradiance_a_tx, "rgb1");
      GPU_texture_swizzle_set(irradiance_b_tx, "rgb0");
      GPU_texture_swizzle_set(irradiance_c_tx, "rgb0");
      GPU_texture_swizzle_set(irradiance_d_tx, "rgb0");
    }
    const bool use_vis = visibility_available;

    load_ps_.init();
    load_ps_.shader_set(inst_.shaders.static_shader_get(SH_VOLUME_PROBE_LOAD));
    inst_.pipelines.eevee_globals_bind(load_ps_);
    load_ps_.push_constant("validity_threshold", grid->validity_threshold);
    load_ps_.push_constant("dilation_threshold", grid->dilation_threshold);
    load_ps_.push_constant("dilation_radius", grid->dilation_radius);
    load_ps_.push_constant("grid_index", grid->grid_index);
    load_ps_.push_constant("grid_start_index", grid_start_index);
    load_ps_.push_constant("grid_local_to_world", grid->object_to_world);
    load_ps_.push_constant("grid_intensity_factor", grid->intensity);
    load_ps_.bind_ubo("grids_infos_buf", &grids_infos_buf_);
    load_ps_.bind_ssbo("bricks_infos_buf", &bricks_infos_buf_);
    load_ps_.bind_texture("irradiance_a_tx", &irradiance_a_tx);
    load_ps_.bind_texture("irradiance_b_tx", &irradiance_b_tx);
    load_ps_.bind_texture("irradiance_c_tx", &irradiance_c_tx);
    load_ps_.bind_texture("irradiance_d_tx", &irradiance_d_tx);
    load_ps_.bind_texture("validity_tx", &validity_tx);
    load_ps_.bind_image("irradiance_atlas_img", &atlas_tx_);
    /* Read for the grids containing this one, written for this one: different bricks. */
    load_ps_.bind_texture("irradiance_atlas_tx", &atlas_tx_);
    load_ps_.bind_texture("visibility_a_tx", use_vis ? &visibility_a_tx : &irradiance_a_tx);
    load_ps_.bind_texture("visibility_b_tx", use_vis ? &visibility_b_tx : &irradiance_b_tx);
    load_ps_.bind_texture("visibility_c_tx", use_vis ? &visibility_c_tx : &irradiance_c_tx);
    load_ps_.bind_texture("visibility_d_tx", use_vis ? &visibility_d_tx : &irradiance_d_tx);
    const int3 size_in_bricks = math::divide_ceil(grid_size + 2,
                                                  int3(IRRADIANCE_GRID_BRICK_SIZE - 1));
    load_ps_.dispatch(size_in_bricks);
    /* The next grid reads this one. */
    load_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH);
    inst_.manager->submit(load_ps_);
  }

  GPU_debug_group_end();
}

/** \} */

}  // namespace blender::eevee_game

/* -------------------------------------------------------------------- */
/** \name Sphere probes
 * \{ */

namespace blender::eevee_game {

void SphereProbeModule::begin_sync()
{
  for (Probe &probe : probes_.values()) {
    probe.used = false;
  }
}

void SphereProbeModule::sync_object(const Object *ob, ObjectHandle &handle)
{
  const LightProbe &lp = DRW_object_get_data_for_drawing<const LightProbe>(*ob);
  if (lp.type != LIGHTPROBE_TYPE_SPHERE) {
    return;
  }
  Probe &probe = probes_.lookup_or_add_default(handle.object_key);
  probe.used = true;

  /* What the capture depends on. Compared, not taken from the recalc flags: the game tags its
   * objects every frame, and a capture per frame is not free. */
  Probe next = probe;
  next.object_to_world = ob->object_to_world();
  next.influence_distance = max_ff(lp.distinf, 1e-4f);
  next.falloff = lp.falloff;
  /* As EEVEE: a custom parallax volume is never smaller than the influence one. */
  const bool custom_parallax = (lp.flag & LIGHTPROBE_FLAG_CUSTOM_PARALLAX) != 0;
  next.parallax_distance = custom_parallax ? max_ff(lp.distpar, lp.distinf) : lp.distinf;
  next.influence_shape = (lp.attenuation_type == LIGHTPROBE_SHAPE_BOX) ? 1 : 0;
  next.parallax_shape = ((custom_parallax ? lp.parallax_type : lp.attenuation_type) ==
                         LIGHTPROBE_SHAPE_BOX) ?
                            1 :
                            0;
  next.clip_start = max_ff(lp.clipsta, 1e-4f);
  next.clip_end = max_ff(lp.clipend, next.clip_start * 2.0f);
  const bool changed = !probe.initialized || next.object_to_world != probe.object_to_world ||
                       next.influence_distance != probe.influence_distance ||
                       next.falloff != probe.falloff ||
                       next.parallax_distance != probe.parallax_distance ||
                       next.influence_shape != probe.influence_shape ||
                       next.parallax_shape != probe.parallax_shape ||
                       next.clip_start != probe.clip_start || next.clip_end != probe.clip_end;
  if (!changed) {
    return;
  }
  /* A move or a new influence: captured again. */
  const bool recapture = !probe.initialized || next.object_to_world != probe.object_to_world ||
                         next.clip_start != probe.clip_start || next.clip_end != probe.clip_end;
  probe = next;
  probe.initialized = true;
  probe.do_capture |= recapture;
}

void SphereProbeModule::end_sync()
{
  probes_.remove_if([](auto item) { return !item.value.used; });

  /* Layers 1..count, each probe keeping its own while it can: a new layer is a new capture. */
  const int count = min_ii(int(probes_.size()), GAME_SPHERE_PROBE_MAX);
  Vector<bool> layer_used(count + 1, false);
  Vector<Probe *> unassigned;
  for (Probe &probe : probes_.values()) {
    if (probe.layer >= 1 && probe.layer <= count && !layer_used[probe.layer]) {
      layer_used[probe.layer] = true;
    }
    else {
      unassigned.append(&probe);
    }
  }
  int next_layer = 1;
  for (Probe *probe : unassigned) {
    while (next_layer <= count && layer_used[next_layer]) {
      next_layer++;
    }
    /* Past the maximum: layer 0, never captured nor shaded. */
    probe->layer = (next_layer <= count) ? next_layer++ : 0;
    probe->do_capture = true;
    probe->captured = false;
  }

  /* Without probes the array only holds the world, at the size of its capture. With some, the
   * scene cube map size, as large as the frame the faces are drawn in allows. */
  int resolution = 128;
  if (count > 0) {
    const int2 extent = inst_.film.render_extent_get();
    resolution = clamp_i(inst_.scene->eevee.gi_cubemap_resolution, 64, 512);
    while (resolution > 16 && (resolution > extent.x || resolution > extent.y)) {
      resolution >>= 1;
    }
  }
  /* Not Texture::ensure_cube_array() alone: it compares the cube map count with the depth of
   * the texture, which counts faces, and would make a new array every frame. */
  const bool realloc = !radiance_tx_.is_valid() || GPU_texture_width(radiance_tx_) != resolution ||
                       GPU_texture_layer_count(radiance_tx_) != 6 * (count + 1);
  if (realloc) {
    radiance_tx_.free();
    radiance_tx_.ensure_cube_array(gpu::TextureFormat::SFLOAT_16_16_16_16,
                                   resolution,
                                   count + 1,
                                   GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE,
                                   nullptr,
                                   WORLD_CUBE_MIP_COUNT);
    /* Written as 2D arrays, 6 layers per cube map, one view per mip. */
    radiance_tx_.ensure_mip_views(true);
    resolution_ = resolution;
    layer_count_ = count + 1;
    /* Everything in the array is gone. */
    inst_.world.lighting_tag();
    for (Probe &probe : probes_.values()) {
      probe.do_capture = true;
      probe.captured = false;
    }
  }
}

void SphereProbeModule::update()
{
  frame_count_++;

  /* The probes see the world. */
  const uint64_t world_version = inst_.world.lighting_version();
  if (world_version != world_version_) {
    world_version_ = world_version;
    for (Probe &probe : probes_.values()) {
      probe.do_capture = true;
    }
  }

  /* One capture per frame. Not on the first frame: the shadow atlases are drawn after this,
   * the capture would have no shadows. */
  Probe *next = nullptr;
  for (Probe &probe : probes_.values()) {
    if (probe.layer != 0 && probe.do_capture) {
      next = &probe;
      break;
    }
  }
  if (next != nullptr && frame_count_ > 1) {
    capture(*next);
    next->do_capture = false;
    next->captured = true;
  }
  capture_pending_ = false;
  for (const Probe &probe : probes_.values()) {
    capture_pending_ |= (probe.layer != 0 && probe.do_capture);
  }

  /* The captured probes, smallest influence first: the shading lets the smallest take the
   * point, and blends toward the larger ones over its falloff. */
  Vector<const Probe *> shaded;
  for (const Probe &probe : probes_.values()) {
    if (probe.layer != 0 && probe.captured) {
      shaded.append(&probe);
    }
  }
  auto volume = [](const Probe *p) {
    return math::abs(math::determinant(float3x3(p->object_to_world))) *
           (p->influence_distance * p->influence_distance * p->influence_distance);
  };
  std::sort(shaded.begin(), shaded.end(), [&](const Probe *a, const Probe *b) {
    const float va = volume(a);
    const float vb = volume(b);
    return (va != vb) ? (va < vb) : (a->layer < b->layer);
  });
  for (int i : shaded.index_range()) {
    const Probe &probe = *shaded[i];
    const float4x4 influence_to_world = math::scale(probe.object_to_world,
                                                    float3(probe.influence_distance));
    const float4x4 world_to_influence = math::invert(influence_to_world);
    GameSphereProbeData &data = probes_buf_[i];
    /* Rows of the transform (the matrices are stored by column). */
    data.world_to_probe_x = float4(world_to_influence[0][0],
                                   world_to_influence[1][0],
                                   world_to_influence[2][0],
                                   world_to_influence[3][0]);
    data.world_to_probe_y = float4(world_to_influence[0][1],
                                   world_to_influence[1][1],
                                   world_to_influence[2][1],
                                   world_to_influence[3][1]);
    data.world_to_probe_z = float4(world_to_influence[0][2],
                                   world_to_influence[1][2],
                                   world_to_influence[2][2],
                                   world_to_influence[3][2]);
    data.location = influence_to_world.location();
    data.parallax_distance = probe.parallax_distance / probe.influence_distance;
    data.influence_scale = 1.0f / max_ff(probe.falloff, 1e-8f);
    data.influence_bias = data.influence_scale;
    data.influence_shape = probe.influence_shape;
    data.parallax_shape = probe.parallax_shape;
    data.layer = probe.layer;
  }
  captured_count_ = int(shaded.size());
  if (captured_count_ > 0) {
    probes_buf_.push_update();
  }
}

void SphereProbeModule::capture(Probe &probe)
{
  RenderBuffers &rbufs = inst_.render_buffers;
  const int res = resolution_;

  GPU_debug_group_begin("SphereProbe.Capture");

  capture_tx_.ensure_cube(gpu::TextureFormat::SFLOAT_16_16_16_16,
                          res,
                          GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_ATTACHMENT,
                          nullptr,
                          int(log2f(float(res))) + 1);

  /* Depth along the camera axis selects the sun cascades. */
  const float4x4 &viewmat = inst_.uniform_data.viewmat;
  main_view_z_ = float4(viewmat[0][2], viewmat[1][2], viewmat[2][2], viewmat[3][2]);

  {
    PassSimple &pass = light_ps_;
    pass.init();
    pass.state_set(DRW_STATE_WRITE_COLOR);
    pass.shader_set(inst_.shaders.static_shader_get(SH_SPHERE_PROBE_CAPTURE_LIGHT));
    rbufs.gbuffer.bind_resources(pass);
    pass.bind_texture("depth_tx", &rbufs.depth_tx);
    pass.bind_texture("emission_tx", &rbufs.combined_tx);
    inst_.pipelines.light_data_bind(pass);
    inst_.volume_probes.bind_resources(pass);
    inst_.ddgi.bind_resources(pass);
    inst_.radiosity.bind_resources(pass);
    pass.push_constant("main_view_z", &main_view_z_);
    pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }

  const float3 location = probe.object_to_world.location();
  const float near = probe.clip_start;
  const float4x4 winmat = math::projection::perspective(
      -near, near, -near, near, near, probe.clip_end);
  for (int face = 0; face < 6; face++) {
    const float4x4 viewmat_face = math::translate(eevee::cubeface_mat(face), -location);
    capture_view_.sync(viewmat_face, winmat);
    /* Depth, closures and emission, in the corner of the frame's buffers. */
    inst_.capture_geometry(capture_view_, int2(res));
    capture_fb_.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE_CUBEFACE(capture_tx_, face));
    capture_fb_.bind();
    inst_.manager->submit(light_ps_, capture_view_);
  }
  GPU_texture_update_mipmap_chain(capture_tx_);

  const GPUSamplerState filter = {GPU_SAMPLER_FILTERING_MIPMAP | GPU_SAMPLER_FILTERING_LINEAR};
  {
    PassSimple &pass = sh_ps_;
    pass.init();
    pass.shader_set(inst_.shaders.static_shader_get(SH_WORLD_SH));
    pass.bind_texture("radiance_tx", &capture_tx_, filter);
    pass.bind_ssbo("out_sh_buf", &sh_buf_);
    pass.push_constant("out_offset", probe.layer * 4);
    pass.push_constant("sh_lod", log2f(float(max_ii(res / WORLD_SH_RES, 1))));
    pass.dispatch(int3(1));
    pass.barrier(GPU_BARRIER_SHADER_STORAGE);
    inst_.manager->submit(pass);
  }
  {
    PassSimple &pass = prefilter_ps_;
    pass.init();
    pass.shader_set(inst_.shaders.static_shader_get(SH_WORLD_PREFILTER));
    pass.bind_texture("radiance_tx", &capture_tx_, filter);
    pass.push_constant("texel_solid_angle", float(4.0 * M_PI) / float(6 * res * res));
    pass.push_constant("layer_offset", probe.layer * 6);
    for (int mip = 0; mip < WORLD_CUBE_MIP_COUNT; mip++) {
      const int size = max_ii(res >> mip, 1);
      pass.bind_image("out_img", radiance_tx_.mip_view(mip));
      pass.push_constant("roughness", float(mip) / WORLD_CUBE_LOD_MAX);
      pass.dispatch(int3((size + 7) / 8, (size + 7) / 8, 6));
    }
    pass.barrier(GPU_BARRIER_TEXTURE_FETCH);
    inst_.manager->submit(pass);
  }

  GPU_debug_group_end();
}

}  // namespace blender::eevee_game

/** \} */

/* -------------------------------------------------------------------- */
/** \name Planar probes
 * \{ */

namespace blender::eevee_game {

void PlanarProbeModule::begin_sync()
{
  for (Probe &probe : probes_.values()) {
    probe.used = false;
  }
}

void PlanarProbeModule::sync_object(const Object *ob, ObjectHandle &handle)
{
  const LightProbe &lp = DRW_object_get_data_for_drawing<const LightProbe>(*ob);
  if (lp.type != LIGHTPROBE_TYPE_PLANE) {
    return;
  }
  /* As EEVEE: the object scale gives the size of the mirror. */
  Probe &probe = probes_.lookup_or_add_default(handle.object_key);
  probe.used = true;
  probe.plane_to_world = ob->object_to_world();
  probe.plane_to_world.z_axis() = math::normalize(probe.plane_to_world.z_axis());
  probe.clip_offset = lp.clipsta;
  /* As EEVEE, which shows the preview plane with the overlays. */
  const View3D *v3d = inst_.draw_ctx ? inst_.draw_ctx->v3d : nullptr;
  probe.display = (lp.flag & LIGHTPROBE_FLAG_SHOW_DATA) && v3d &&
                  (v3d->flag2 & V3D_HIDE_OVERLAYS) == 0;
}

void PlanarProbeModule::end_sync()
{
  probes_.remove_if([](auto item) { return !item.value.used; });
}

/**
 * Replaces the near plane of the projection `winmat` by `clip_plane` (view space, the kept side
 * positive, the camera on the negative side), keeping the far plane as close as it can (Eric
 * Lengyel's oblique near-plane clipping). The surfaces draw with the projection only: nothing
 * behind the mirror is drawn, without a clipped variant of every material shader.
 */
static float4x4 oblique_projection(float4x4 winmat, const float4 &clip_plane)
{
  /* The corner of the frustum opposite to the plane, in view space. */
  const float4 corner = math::invert(winmat) * float4(math::sign(clip_plane.x),
                                                     math::sign(clip_plane.y),
                                                     1.0f,
                                                     1.0f);
  const float4 c = clip_plane * (2.0f / math::dot(clip_plane, corner));
  /* Third row: c minus the fourth row. */
  for (int col = 0; col < 4; col++) {
    winmat[col][2] = c[col] - winmat[col][3];
  }
  return winmat;
}

void PlanarProbeModule::update(const View &main_view)
{
  const int count = min_ii(int(probes_.size()), GAME_PLANAR_PROBE_MAX);
  const int2 extent = inst_.film.render_extent_get();
  display_count_ = 0;
  const eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_ATTACHMENT;
  if (count == 0) {
    /* Bound by the deferred lighting all the same. */
    radiance_tx_.ensure_2d_array(gpu::TextureFormat::SFLOAT_16_16_16_16, int2(1), 1, usage);
    probes_buf_[0].layer = -1;
    probes_buf_.push_update();
    return;
  }
  radiance_tx_.ensure_2d_array(gpu::TextureFormat::SFLOAT_16_16_16_16, extent, count, usage);

  RenderBuffers &rbufs = inst_.render_buffers;
  /* Depth along the camera axis selects the sun cascades. */
  const float4x4 &cam_viewmat = inst_.uniform_data.viewmat;
  main_view_z_ = float4(cam_viewmat[0][2], cam_viewmat[1][2], cam_viewmat[2][2], cam_viewmat[3][2]);
  {
    PassSimple &pass = light_ps_;
    pass.init();
    pass.state_set(DRW_STATE_WRITE_COLOR);
    pass.shader_set(inst_.shaders.static_shader_get(SH_SPHERE_PROBE_CAPTURE_LIGHT));
    rbufs.gbuffer.bind_resources(pass);
    pass.bind_texture("depth_tx", &rbufs.depth_tx);
    pass.bind_texture("emission_tx", &rbufs.combined_tx);
    inst_.pipelines.light_data_bind(pass);
    inst_.volume_probes.bind_resources(pass);
    inst_.ddgi.bind_resources(pass);
    inst_.radiosity.bind_resources(pass);
    pass.push_constant("main_view_z", &main_view_z_);
    pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }

  GPU_debug_group_begin("PlanarProbe.Capture");
  int layer = 0;
  for (const Probe &probe : probes_.values()) {
    if (layer == count) {
      break;
    }
    const float4x4 world_to_plane = math::invert(probe.plane_to_world);
    const float3 location = probe.plane_to_world.location();
    /* Normal toward the camera. */
    float3 normal = math::normalize(probe.plane_to_world.z_axis());
    const float3 view_vec = main_view.is_persp() ? main_view.location() - location :
                                                   -main_view.forward();
    if (math::dot(view_vec, normal) < 0.0f) {
      normal = -normal;
    }

    /* The camera mirrored by the plane, as EEVEE: the up axis inverted to keep the handedness,
     * the vertical offset of the projection with it. The capture is upside down. */
    const float4x4 reflection = probe.plane_to_world *
                                math::from_scale<float4x4>(float3(1.0f, 1.0f, -1.0f)) *
                                world_to_plane;
    const float4x4 viewmat = math::from_scale<float4x4>(float3(1.0f, -1.0f, 1.0f)) *
                             main_view.viewmat() * reflection;
    float4x4 winmat = main_view.winmat();
    winmat[2][1] = -winmat[2][1];
    /* Nothing behind the mirror, past the clipping offset: kept where
     * dot(normal, P - location) + clip_offset >= 0, in view space. */
    const float4 world_plane = float4(normal, probe.clip_offset - math::dot(normal, location));
    const float4x4 viewinv = math::invert(viewmat);
    const float4 view_plane = float4(math::dot(world_plane, viewinv[0]),
                                     math::dot(world_plane, viewinv[1]),
                                     math::dot(world_plane, viewinv[2]),
                                     math::dot(world_plane, viewinv[3]));
    /* The mirrored camera is behind the plane, unless the camera is closer to the mirror than
     * the offset: then the projection keeps its near plane. */
    if (view_plane.w < 0.0f) {
      winmat = oblique_projection(winmat, view_plane);
    }
    capture_view_.sync(viewmat, winmat);
    capture(layer, capture_view_);

    GamePlanarProbeData &data = probes_buf_[layer];
    /* Rows of the transform (the matrices are stored by column). */
    data.world_to_plane_x = float4(
        world_to_plane[0][0], world_to_plane[1][0], world_to_plane[2][0], world_to_plane[3][0]);
    data.world_to_plane_y = float4(
        world_to_plane[0][1], world_to_plane[1][1], world_to_plane[2][1], world_to_plane[3][1]);
    data.viewmat = viewmat;
    data.winmat = winmat;
    data.normal = normal;
    data.layer = layer;

    if (probe.display) {
      if (display_count_ == 0) {
        display_ps_.init();
        display_ps_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_WRITE_DEPTH |
                              DRW_STATE_DEPTH_GREATER_EQUAL | DRW_STATE_CLIP_CONTROL_UNIT_RANGE |
                              DRW_STATE_CULL_BACK);
        display_ps_.shader_set(inst_.shaders.static_shader_get(SH_PLANAR_PROBE_DISPLAY));
        display_ps_.bind_texture("planar_radiance_tx", &radiance_tx_);
      }
      display_ps_.push_constant("plane_to_world", probe.plane_to_world);
      display_ps_.push_constant("layer", layer);
      display_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 6);
      display_count_++;
    }
    layer++;
  }
  GPU_debug_group_end();

  if (layer < GAME_PLANAR_PROBE_MAX) {
    probes_buf_[layer].layer = -1;
  }
  probes_buf_.push_update();
}

void PlanarProbeModule::display_draw(View &view, Framebuffer &fb)
{
  if (display_count_ == 0) {
    return;
  }
  fb.bind();
  inst_.manager->submit(display_ps_, view);
}

void PlanarProbeModule::capture(int layer, View &view)
{
  /* Depth, closures and emission, in the frame's buffers. */
  inst_.capture_geometry(view, inst_.film.render_extent_get(), true);
  capture_fb_.ensure(GPU_ATTACHMENT_TEXTURE(inst_.render_buffers.depth_tx),
                     GPU_ATTACHMENT_TEXTURE_LAYER(radiance_tx_, layer));
  capture_fb_.bind();
  inst_.manager->submit(light_ps_, view);
  /* The forward surfaces over it, as the frame draws them over its deferred lighting. */
  const int2 extent = inst_.film.render_extent_get();
  GPU_framebuffer_viewport_set(capture_fb_, 0, 0, extent.x, extent.y);
  inst_.pipelines.render_capture_forward(view, capture_fb_);
  GPU_framebuffer_viewport_reset(capture_fb_);
}

}  // namespace blender::eevee_game

/** \} */
