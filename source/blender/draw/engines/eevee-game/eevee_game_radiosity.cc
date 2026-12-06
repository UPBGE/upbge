/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_game_radiosity.hh"
#include "eevee_game_instance.hh"

#include "BKE_idprop.hh"

#include "BLI_math_half.hh"
#include "BLI_math_vector.h"

#include "DEG_depsgraph_query.hh"
#include "DNA_scene_types.h"

#include "GPU_debug.hh"
#include "GPU_storage_buffer.hh"

#include "BLI_task.hh"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <cmath>
#include <cstring>

namespace blender::eevee_game {

/* Words of the header of the data buffer, see `eevee_game_gi_radiosity_lib.glsl`. */
static constexpr int header_words = 32;

/* FNV-1a over the head and the tail of the blob: with its size, tells a new bake from the one
 * loaded without hashing megabytes every frame. The blob ends with its own checksum. */
static uint64_t blob_hash(const uint8_t *data, size_t size)
{
  uint64_t h = 0xCBF29CE484222325ull;
  auto mix = [&](size_t begin, size_t end) {
    for (size_t i = begin; i < end; i++) {
      h = (h ^ data[i]) * 0x100000001B3ull;
    }
  };
  const size_t span = std::min<size_t>(size, 256);
  mix(0, span);
  mix(size - span, size);
  return h;
}

/* The threads of the solver and of the bake: Blender's task scheduler. */
void radiosity_parallel_for(uint32_t n,
                            uint32_t grain,
                            const std::function<void(uint32_t, uint32_t)> &fn)
{
  threading::parallel_for(IndexRange(n), int64_t(grain), [&](const IndexRange range) {
    fn(uint32_t(range.first()), uint32_t(range.one_after_last()));
  });
}

RadiosityModule::RadiosityModule(GameInstance &inst) : inst_(inst) {}

RadiosityModule::~RadiosityModule()
{
  if (task_.valid()) {
    task_.wait();
  }
  resources_free();
}

void RadiosityModule::resources_free()
{
  if (data_buf_) {
    GPU_storagebuf_free(data_buf_);
    data_buf_ = nullptr;
  }
  if (patch_buf_) {
    GPU_storagebuf_free(patch_buf_);
    patch_buf_ = nullptr;
  }
  volume_tx_.free();
  volume_ref_ = nullptr;
}

void RadiosityModule::resources_create()
{
  resources_free();

  if (!system_) {
    /* Disabled: a header saying so, and the smallest buffers and texture that bind. */
    uint32_t header[header_words] = {};
    data_buf_ = GPU_storagebuf_create_ex(
        sizeof(header), header, GPU_USAGE_STATIC, "Radiosity.Data");
    const uint32_t zero[4] = {};
    patch_buf_ = GPU_storagebuf_create_ex(
        sizeof(zero), zero, GPU_USAGE_STATIC, "Radiosity.Patches");
    volume_tx_.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16_16, int3(1));
    volume_tx_.clear(float4(0.0f));
    volume_ref_ = volume_tx_;
    return;
  }

  const gi::RadiositySystem &sys = *system_;
  const gi::ProbeGridInfo &grid = sys.grid();
  const gi::PatchLookupInfo &lookup = sys.patch_lookup();
  const int3 brick_grid = int3(grid.brick_grid[0], grid.brick_grid[1], grid.brick_grid[2]);
  atlas_size_ = int3(grid.atlas_bricks[0], grid.atlas_bricks[1], grid.atlas_bricks[2]) * 4;
  coarse_size_ = brick_grid + 1;

  /* Static data: header, brick indirection, patch hash (uvec4 aligned). */
  const size_t brick_count = size_t(brick_grid.x) * brick_grid.y * brick_grid.z;
  const size_t hash_offset = (header_words + brick_count + 3) & ~size_t(3);
  const size_t hash_words = size_t(lookup.hash_mask + 1) * 4;
  Vector<uint32_t> words(hash_offset + hash_words, 0u);
  auto put_float = [&](int i, float v) {
    uint32_t u;
    std::memcpy(&u, &v, 4);
    words[i] = u;
  };
  words[0] = 1u;
  put_float(1, grid.origin[0]);
  put_float(2, grid.origin[1]);
  put_float(3, grid.origin[2]);
  put_float(4, grid.spacing);
  words[5] = uint32_t(brick_grid.x);
  words[6] = uint32_t(brick_grid.y);
  words[7] = uint32_t(brick_grid.z);
  words[8] = uint32_t(grid.atlas_bricks[0]);
  words[9] = uint32_t(grid.atlas_bricks[1]);
  words[10] = uint32_t(grid.atlas_bricks[2]);
  put_float(11, lookup.inv_cell);
  put_float(12, lookup.inv_plane);
  words[13] = lookup.hash_mask;
  words[14] = lookup.max_probe;
  words[15] = uint32_t(hash_offset);
  /* Z offsets in the volume texture: atlas channel stride, first coarse layer, coarse stride. */
  words[16] = uint32_t(atlas_size_.z);
  words[17] = uint32_t(atlas_size_.z * 3);
  words[18] = uint32_t(coarse_size_.z);
  std::memcpy(&words[header_words], sys.brick_indirection(), brick_count * sizeof(uint32_t));
  std::memcpy(&words[hash_offset], sys.patch_hash(), hash_words * sizeof(uint32_t));
  data_buf_ = GPU_storagebuf_create_ex(
      words.size() * sizeof(uint32_t), words.data(), GPU_USAGE_STATIC, "Radiosity.Data");

  const size_t patch_bytes = std::max<size_t>(size_t(sys.patch_count()) * 8, 16);
  patch_buf_ = GPU_storagebuf_create_ex(patch_bytes, nullptr, GPU_USAGE_DYNAMIC, "Radiosity.Patches");
  GPU_storagebuf_clear_to_zero(patch_buf_);

  const int3 volume_size = int3(math::max(atlas_size_.x, coarse_size_.x),
                                math::max(atlas_size_.y, coarse_size_.y),
                                atlas_size_.z * 3 + coarse_size_.z * 3);
  volume_tx_.ensure_3d(gpu::TextureFormat::SFLOAT_16_16_16_16,
                       volume_size,
                       GPU_TEXTURE_USAGE_GENERAL);
  volume_tx_.clear(float4(0.0f));
  volume_ref_ = volume_tx_;
}

void RadiosityModule::end_sync()
{
  /* The step launched by the previous frame: its results, before the inputs change. */
  task_join();

  const SceneEEVEE &eevee = inst_.scene->eevee;
  const bool method = eevee.game_gi_method == SCE_EEVEE_GAME_GI_RADIOSITY &&
                      (eevee.game_flag & SCE_EEVEE_GAME_GI_DISABLED) == 0;

  /* The bake of the original scene: the evaluated copy is a new allocation at every update. */
  const IDProperty *prop = nullptr;
  if (method) {
    const Scene *scene_orig = DEG_get_original(inst_.scene);
    if (scene_orig->id.properties) {
      prop = IDP_GetPropertyTypeFromGroup(
          scene_orig->id.properties, GAME_RADIOSITY_PROP_NAME, IDP_STRING);
    }
  }
  const uint8_t *blob = prop ? static_cast<const uint8_t *>(prop->data.pointer) : nullptr;
  const size_t blob_size = prop ? size_t(prop->len) : 0;
  const uint64_t hash = blob_size ? blob_hash(blob, blob_size) : 0;

  if (blob != blob_ptr_ || blob_size != blob_size_ || hash != blob_hash_) {
    blob_ptr_ = blob;
    blob_size_ = blob_size;
    blob_hash_ = hash;
    blob_invalid_ = false;
    system_.reset();
    sky_version_ = uint64_t(-1);
    if (blob_size > 0) {
      auto sys = std::make_unique<gi::RadiositySystem>();
      if (sys->load(blob, blob_size)) {
        sys->set_parallel_for(radiosity_parallel_for);
        system_ = std::move(sys);
      }
      else {
        blob_invalid_ = true;
        fprintf(stderr, "EEVEE-Game: the radiosity bake of the scene is invalid, bake it again\n");
      }
    }
    resources_create();
  }
  else if (data_buf_ == nullptr) {
    resources_create();
  }

  enabled_ = system_ != nullptr;
  if (!enabled_) {
    converging_ = false;
    return;
  }

  /* The lights of the frame, the world sun included, in the units of the game lights. */
  Vector<gi::Light> lights;
  lights.reserve(inst_.lights.entries_.size());
  for (const LightEntry &entry : inst_.lights.entries_) {
    const GameLightData &d = entry.data;
    const float diffuse = math::half_to_float(uint16_t(d.diffuse_specular & 0xFFFFu));
    const float3 color = float3(d.color) * diffuse;
    if (math::reduce_max(color) <= 0.0f) {
      continue;
    }
    gi::Light light;
    light.id = entry.uid;
    copy_v3_v3(light.position, float3(d.position));
    copy_v3_v3(light.direction, float3(d.direction));
    copy_v3_v3(light.color, color);
    light.radius = d.radius;
    light.range = d.attenuation;
    switch (d.type) {
      case LIGHT_TYPE_SUN:
        light.type = gi::LightType::Sun;
        /* The game stores the sine of the angular radius. */
        light.radius = asinf(math::clamp(d.radius, 0.0f, 1.0f));
        break;
      case LIGHT_TYPE_POINT:
        light.type = gi::LightType::Point;
        break;
      case LIGHT_TYPE_SPOT: {
        light.type = gi::LightType::Spot;
        /* 1 - cos(half angle) and the blend band in the same unit (light_incoming()). */
        const float outer = math::half_to_float(uint16_t(d.spot_shape & 0xFFFFu));
        const float band = math::half_to_float(uint16_t(d.spot_shape >> 16));
        light.spot_cos_outer = 1.0f - outer;
        light.spot_cos_inner = 1.0f - outer + math::max(band, 1e-6f);
        break;
      }
      default:
        /* Area lights: a one sided Lambertian panel, I0 cos(theta). The smoothstep cone from
         * 90 degrees to the axis is a close fit of that cosine. */
        light.type = gi::LightType::Spot;
        light.spot_cos_outer = 0.0f;
        light.spot_cos_inner = 1.0f;
        break;
    }
    lights.append(light);
  }
  system_->set_lights(lights.data(), uint32_t(lights.size()));
}

void RadiosityModule::sky_update()
{
  /* The world harmonics are made on the GPU when the world changes: read them back once (it
   * waits for this frame's world pass). They exclude the extracted sun, a light here. */
  const uint64_t version = inst_.world.lighting_version();
  if (version == sky_version_) {
    return;
  }
  sky_version_ = version;
  StorageArrayBuffer<float4, 4> &sh_buf = inst_.world.sh_buf_get();
  sh_buf.read();
  /* Game: diffuse radiance = A + dot(B, N), A = c0' / 4pi, B = c1' / 2pi with c0' the integral
   * of the radiance and c1' of the radiance times the direction. Solver: coefficients of the
   * orthonormal real basis, c0 = Y0 c0', c1 = Y1 c1'. */
  const float k0 = 0.282094792f * 4.0f * float(M_PI);
  const float k1 = 0.488602512f * 2.0f * float(M_PI);
  float sky[3][4];
  for (int ch = 0; ch < 3; ch++) {
    const float4 v = sh_buf[ch];
    sky[ch][0] = v.x * k0;
    sky[ch][1] = v.y * k1;
    sky[ch][2] = v.z * k1;
    sky[ch][3] = v.w * k1;
  }
  system_->set_sky(sky);
}

void RadiosityModule::upload()
{
  const gi::RadiositySystem &sys = *system_;
  const gi::AtlasDirty &dirty = sys.dirty();
  if (dirty.patches && sys.patch_count() > 0) {
    GPU_storagebuf_update(patch_buf_, sys.patch_gi());
  }
  if (dirty.z_end > dirty.z_begin) {
    const size_t slab = size_t(atlas_size_.x) * atlas_size_.y * 4;
    for (int ch = 0; ch < 3; ch++) {
      GPU_texture_update_sub(volume_tx_,
                             GPU_DATA_HALF_FLOAT,
                             sys.atlas(ch) + slab * dirty.z_begin,
                             0,
                             0,
                             ch * atlas_size_.z + dirty.z_begin,
                             atlas_size_.x,
                             atlas_size_.y,
                             dirty.z_end - dirty.z_begin);
    }
  }
  if (dirty.coarse) {
    for (int ch = 0; ch < 3; ch++) {
      GPU_texture_update_sub(volume_tx_,
                             GPU_DATA_HALF_FLOAT,
                             sys.coarse(ch),
                             0,
                             0,
                             atlas_size_.z * 3 + ch * coarse_size_.z,
                             coarse_size_.x,
                             coarse_size_.y,
                             coarse_size_.z);
    }
  }
}

void RadiosityModule::frame_end(bool changed, const gi::FrameStats &stats, float ms_update)
{
  converging_ = changed;
  using clock = std::chrono::steady_clock;
  const clock::time_point t0 = clock::now();
  upload();

  /* EEVEE_GAME_RADIOSITY_STATS: CPU cost of the solver stages (on its own thread outside F12)
   * and of the upload, averaged over 120 frames, on stdout. */
  static const bool print_stats = getenv("EEVEE_GAME_RADIOSITY_STATS") != nullptr;
  if (!print_stats) {
    return;
  }
  const float ms_upload = std::chrono::duration<float, std::milli>(clock::now() - t0).count();
  stats_sum_[0] += ms_update;
  stats_sum_[1] += stats.ms_shadow;
  stats_sum_[2] += stats.ms_direct;
  stats_sum_[3] += stats.ms_solve;
  stats_sum_[4] += stats.ms_probes;
  stats_sum_[5] += ms_upload;
  stats_sum_[6] += float(stats.shadow_rays);
  stats_sum_[7] += ms_wait_;
  stats_sum_[8] += float(stats.patches_shot);
  stats_sum_[9] += float(stats.patches_received);
  stats_sum_[10] += float(stats.probes_gathered);
  if (++stats_frames_ == 120) {
    const float n = float(stats_frames_);
    printf(
        "RADIOSITY_STATS update %.3f ms (shadow %.3f, direct %.3f, solve %.3f, probes %.3f), "
        "render thread wait %.3f ms, upload %.3f ms, %.0f shadow rays, %.0f patches shot to "
        "%.0f, %.0f probes per step\n",
        stats_sum_[0] / n,
        stats_sum_[1] / n,
        stats_sum_[2] / n,
        stats_sum_[3] / n,
        stats_sum_[4] / n,
        stats_sum_[7] / n,
        stats_sum_[5] / n,
        stats_sum_[6] / n,
        stats_sum_[8] / n,
        stats_sum_[9] / n,
        stats_sum_[10] / n);
    fflush(stdout);
    stats_frames_ = 0;
    std::fill(std::begin(stats_sum_), std::end(stats_sum_), 0.0f);
  }
}

void RadiosityModule::task_join()
{
  if (!task_.valid()) {
    return;
  }
  using clock = std::chrono::steady_clock;
  const clock::time_point t0 = clock::now();
  const bool changed = task_.get();
  ms_wait_ = std::chrono::duration<float, std::milli>(clock::now() - t0).count();
  frame_end(changed, task_stats_, task_ms_);
}

void RadiosityModule::render()
{
  if (!enabled_) {
    return;
  }
  /* Several samples per sync (F12): the previous step first. */
  task_join();
  GPU_debug_group_begin("Radiosity");
  sky_update();
  GPU_debug_group_end();

  if (inst_.render_engine_ != nullptr) {
    /* F12: this image needs the result. */
    gi::FrameStats stats;
    using clock = std::chrono::steady_clock;
    const clock::time_point t0 = clock::now();
    const bool changed = system_->update(gi::FrameSettings(), &stats);
    ms_wait_ = 0.0f;
    frame_end(changed, stats, std::chrono::duration<float, std::milli>(clock::now() - t0).count());
    return;
  }
  /* Viewport and game: the step runs on its own threads while the frame is drawn, the game
   * logic runs and the next frame syncs; the next end_sync() uploads it. The light lags one
   * frame behind, the frame does not wait. */
  /* At most `update rate` steps per second: the bounced light lags a little more, the CPU (and
   * its memory bandwidth, which the frame shares) does a fraction of the work. A small tolerance
   * keeps a rate equal to the display rate from skipping frames on timing jitter. */
  const SceneEEVEE &eevee = inst_.scene->eevee;
  const double now_s = std::chrono::duration<double>(
                           std::chrono::steady_clock::now().time_since_epoch())
                           .count();
  const double interval = eevee.game_gi_update_rate > 0.0f ? 1.0 / eevee.game_gi_update_rate :
                                                             0.0;
  const double since = last_step_s_ < 0.0 ? 1.0 : now_s - last_step_s_;
  if (since < interval * 0.9) {
    return;
  }
  last_step_s_ = now_s;
  /* A whole cycle of the probes in `probe refresh` seconds, at the actual step interval. */
  gi::FrameSettings settings;
  settings.probe_update_divisor = uint32_t(std::clamp(
      std::lround(double(eevee.game_gi_probe_refresh) / std::clamp(since, 1e-3, 1.0)), 1L, 1024L));

  task_ = std::async(std::launch::async, [this, settings]() {
    using clock = std::chrono::steady_clock;
    const clock::time_point t0 = clock::now();
    const bool changed = system_->update(settings, &task_stats_);
    task_ms_ = std::chrono::duration<float, std::milli>(clock::now() - t0).count();
    return changed;
  });
}

void RadiosityModule::settle()
{
  if (!enabled_) {
    return;
  }
  task_join();
  gi::FrameSettings settings;
  /* Whole probe set and unlimited shadow rays per step: a still image converges at once. */
  settings.probe_update_divisor = 1;
  settings.shadow_ray_budget = UINT32_MAX;
  for (int i = 0; i < 512 && converging_; i++) {
    converging_ = system_->update(settings);
    upload();
  }
}

}  // namespace blender::eevee_game
