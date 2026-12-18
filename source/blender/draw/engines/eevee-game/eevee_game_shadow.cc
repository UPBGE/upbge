/* SPDX-FileCopyrightText: 2023 Blender Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_game_shadow.hh"
#include "eevee_game_instance.hh"

#include "BKE_mesh_types.hh"
#include "BKE_object.hh"
#include "BLI_math_geom_c.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_rotation_c.hh" /* DEG2RADF */
#include "DNA_light_types.h"
#include "DNA_object_types.h"
#include "GPU_vertex_buffer.hh"
#include "draw_cache_extract.hh" /* MeshBatchCache */

#include <cfloat>
#include <cmath>   /* sqrtf */
#include <cstring> /* memcpy */

namespace blender::eevee_game {

ShadowModule::ShadowModule(GameInstance &inst, ShadowData &data) : inst_(&inst), data_(data) {}

/* =========================================================================
 * init()
 * ========================================================================= */

void ShadowModule::init(DynamicShadowSlots dynamic_slots)
{
  dynamic_slots_ = dynamic_slots;

  allocate_static_atlas();
  allocate_dynamic_atlas(); /* no-op when OFF */

  auto views_ensure = [](std::vector<std::unique_ptr<View>> &views, int len, const char *name) {
    views.clear();
    for (int i = 0; i < len; i++) {
      views.push_back(std::make_unique<View>(name));
    }
  };
  views_ensure(cascade_views_, MAX_SHADOW_CASCADES, "Shadow.Cascade");
  /* Punctual face views are created on first use (up to 6 per slot). */
  static_views_.clear();
  dynamic_views_.clear();

  /* Fresh atlases hold nothing worth keeping. */
  for (StaticTileCache &cache : static_cache_) {
    cache.valid = false;
  }
  cascade_cache_.valid = false;
}

void ShadowModule::allocate_static_atlas()
{
  /* Fixed 4096x4096 atlas. Tiles 1024x1024.
   *   Row 0        : 4 CSM cascade tiles (directional light).
   *   Rows 1..3    : 4 columns x 3 rows = 12 punctual slots.
   *
   * D32F avoids shadow acne at large world scales. */
  const eGPUTextureUsage usage = GPU_TEXTURE_USAGE_ATTACHMENT | GPU_TEXTURE_USAGE_SHADER_READ;

  static_atlas_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32_DEPTH, int2(STATIC_ATLAS_RES), usage);

  /* Nearest, no compare: the shaders compare the depths themselves. */
  GPU_texture_filter_mode(static_atlas_tx_, false);

  static_fb_.ensure(GPU_ATTACHMENT_TEXTURE(static_atlas_tx_));
  static_cache_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32_DEPTH, int2(STATIC_ATLAS_RES), usage);
  GPU_texture_filter_mode(static_cache_tx_, false);
  cache_fb_.ensure(GPU_ATTACHMENT_TEXTURE(static_cache_tx_));
  overlay_prev_ = false;
  cascade_overlay_prev_ = false;
  /* Bound until the moments of the variance filter are built. */
  moments_dummy_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32_32, int2(1));
  static_moments_bind_ = moments_dummy_tx_;
  dynamic_moments_bind_ = moments_dummy_tx_;
  static_local_moments_dirty_ = true;
}

void ShadowModule::allocate_dynamic_atlas()
{
  const int n = int(dynamic_slots_);
  if (n == 0) {
    /* DynamicShadowSlots::OFF: nothing to allocate. */
    dynamic_atlas_tx_.free();
    return;
  }

  /* tiles_per_side = sqrt(n) is an integer for the allowed values
   * (4 -> 2, 16 -> 4, 64 -> 8). A square atlas keeps the shader UV math
   * symmetric: tile_uv = vec2(col, row) / tiles_per_side. */
  const int tiles_per_side = int(sqrtf(float(n)));
  const int atlas_res = tiles_per_side * DYNAMIC_TILE_SIZE;
  const eGPUTextureUsage usage = GPU_TEXTURE_USAGE_ATTACHMENT | GPU_TEXTURE_USAGE_SHADER_READ;

  dynamic_atlas_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32_DEPTH, int2(atlas_res), usage);

  GPU_texture_filter_mode(dynamic_atlas_tx_, false);

  dynamic_fb_.ensure(GPU_ATTACHMENT_TEXTURE(dynamic_atlas_tx_));
}

/* =========================================================================
 * Sync
 * ========================================================================= */

void ShadowModule::begin_sync()
{
  cascades_.clear();
  static_punctual_.clear();
  dynamic_punctual_.clear();
  caster_min_ = float3(FLT_MAX);
  caster_max_ = float3(-FLT_MAX);
  casters_.clear();
  casters_signature_ = 0;
  dynamic_caster_count_ = 0;
  sync_serial_++;
  /* Objects that stopped being synced (deleted, far away) forget their history. */
  if ((sync_serial_ & 255u) == 0) {
    caster_state_.remove_if([&](auto item) { return sync_serial_ - item.value.seen > 600u; });
  }
}

int shadow_pcf_kernel(const SceneEEVEE &eevee)
{
  /* Odd kernel side 3..9 to half width 1..4; anything else is the 3x3 one. */
  const int size = math::clamp(int(eevee.game_shadow_filter_size), 3, 9);
  return (size - 1) / 2;
}

void shadow_soft_taps(int quality, bool local, int &r_blocker, int &r_filter)
{
  /* Low / medium / high. Both are denoised; the local lights pay the taps for every light:
   * fewer. */
  static const int sun_taps[3][2] = {{8, 12}, {12, 16}, {16, 32}};
  static const int local_taps[3][2] = {{6, 8}, {8, 12}, {12, 24}};
  const int q = math::clamp(quality, 0, 2);
  r_blocker = local ? local_taps[q][0] : sun_taps[q][0];
  r_filter = local ? local_taps[q][1] : sun_taps[q][1];
}

int shadow_rt_rays_sun(int quality)
{
  /* Low / medium / high. */
  static const int rays[3] = {2, 4, 8};
  return rays[math::clamp(quality, 0, 2)];
}

void ShadowModule::tiles_filter_write(int first, const LightEntry &light)
{
  int blocker_taps, filter_taps;
  shadow_soft_taps(light.shadow_quality, true, blocker_taps, filter_taps);
  for (int t = first; t < tile_count_; t++) {
    GameShadowTileData &tile = tile_buf_[t];
    tile.soft_filter = light.shadow_filter;
    tile.soft_radius = light.data.radius * light.shadow_softness;
    tile.blocker_taps = blocker_taps;
    tile.filter_taps = filter_taps;
  }
}

void ShadowModule::update_cascades(GameCamera & /*camera*/, LightEntry &light)
{
  /* Penumbra of the soft shadows: radius holds the sine of the sun's angular radius. */
  const float sin_r = math::clamp(light.data.radius, 0.0f, 0.999f);
  sun_tan_radius_ = sin_r / math::sqrt(1.0f - sin_r * sin_r);
  sun_filter_ = light.shadow_filter;
  sun_quality_ = light.shadow_quality;
  sun_softness_ = light.shadow_softness;

  /* Split distribution between linear and logarithmic, as EEVEE Legacy: the logarithmic one
   * puts the resolution near the camera where the angular density is highest.
   *   split_i = mix(near + (far - near) * i / N, near * (far / near)^(i / N), exponent)
   * The cascades end at the light's maximum distance, not at the camera far plane, which can
   * be kilometers away. */
  cascades_.resize(MAX_SHADOW_CASCADES);

  const float near_clip = inst_->uniform_data.z_near;
  const float far_clip = math::clamp(
      light.cascade_max_dist, near_clip * 2.0f, inst_->uniform_data.z_far);
  /* The frustum corners below are on the camera clip planes. */
  const float camera_far = inst_->uniform_data.z_far;
  const float exponent = math::clamp(light.cascade_exponent, 0.0f, 1.0f);
  auto split_get = [&](float i) {
    const float x = i / float(MAX_SHADOW_CASCADES);
    return math::interpolate(near_clip + (far_clip - near_clip) * x,
                             near_clip * powf(far_clip / near_clip, x),
                             exponent);
  };

  /* Light space from the rotation and position of the sun only: a scaled sun
   * object would scale it, and the texel snapping below works in world
   * units. */
  float4x4 light_to_world = light.object_to_world;
  light_to_world.x_axis() = math::normalize(light_to_world.x_axis());
  light_to_world.y_axis() = math::normalize(light_to_world.y_axis());
  light_to_world.z_axis() = math::normalize(light_to_world.z_axis());
  const float4x4 light_view = math::invert(light_to_world);
  const float4x4 view_to_light = light_view * inst_->uniform_data.viewinv;

  /* Casters between the light and a slice are outside the slice bounds but
   * must not be clipped by the ortho near plane. Without depth clamp the
   * near plane is pulled toward the light up to the farthest synced caster
   * (the CPU gate already restricted the synced set to the casters that can
   * shadow the view). */
  float caster_ls_zmax = -FLT_MAX;
  if (caster_min_.x <= caster_max_.x) {
    for (int c = 0; c < 8; c++) {
      const float3 corner((c & 1) ? caster_max_.x : caster_min_.x,
                          (c & 2) ? caster_max_.y : caster_min_.y,
                          (c & 4) ? caster_max_.z : caster_min_.z);
      caster_ls_zmax = math::max(caster_ls_zmax, math::transform_point(light_view, corner).z);
    }
  }

  /* Frustum corners in view space at the near and far clip planes. Along each
   * corner ray the position is linear in view depth, for both projections. */
  const float4x4 wininv = math::invert(inst_->uniform_data.projectionmat);
  float3 corner_near[4], corner_far[4];
  for (int c = 0; c < 4; c++) {
    const float2 ndc((c & 1) ? 1.0f : -1.0f, (c & 2) ? 1.0f : -1.0f);
    corner_near[c] = math::project_point(wininv, float3(ndc, -1.0f));
    corner_far[c] = math::project_point(wininv, float3(ndc, 1.0f));
  }

  for (int i = 0; i < MAX_SHADOW_CASCADES; ++i) {
    /* Each cascade also covers the band where the previous one fades into
     * it. */
    const float slice_near = (i == 0) ? near_clip :
                                        split_get(float(i)) * (1.0f - SHADOW_CASCADE_BLEND);
    const float slice_far = split_get(float(i + 1));

    cascades_[i].split_depth = slice_far;

    /* Stable cascades: the slice is bounded by a sphere computed in view
     * space, so its radius, and the texel size with it, does not change when
     * the camera turns or moves. A light space box fitted to the slice
     * changes size with every rotation, and the shadow edges crawl. */
    float3 corners[8];
    const float t_near = (slice_near - near_clip) / (camera_far - near_clip);
    const float t_far = (slice_far - near_clip) / (camera_far - near_clip);
    float2 axis(0.0f);
    for (int c = 0; c < 4; c++) {
      corners[c] = math::interpolate(corner_near[c], corner_far[c], t_near);
      corners[c + 4] = math::interpolate(corner_near[c], corner_far[c], t_far);
      axis += corners[c].xy() + corners[c + 4].xy();
    }
    axis /= 8.0f;
    /* Center on the slice axis where it is as far from the near corners as
     * from the far ones: (z - dn)^2 + a^2 = (df - z)^2 + b^2. Past the far
     * plane (wide slices) the far plane center is the tighter choice. */
    float a2 = 0.0f, b2 = 0.0f;
    for (int c = 0; c < 4; c++) {
      a2 = math::max(a2, math::length_squared(corners[c].xy() - axis));
      b2 = math::max(b2, math::length_squared(corners[c + 4].xy() - axis));
    }
    const float center_depth = math::clamp(
        (slice_far * slice_far - slice_near * slice_near + b2 - a2) /
            (2.0f * (slice_far - slice_near)),
        slice_near,
        slice_far);
    const float3 center_vs(axis, -center_depth);
    /* Exact enclosing radius, whatever the frustum symmetry. */
    float radius = 0.0f;
    for (int c = 0; c < 8; c++) {
      radius = math::max(radius, math::distance_squared(center_vs, corners[c]));
    }
    radius = math::sqrt(radius);

    /* Two texels of border each side: the snapped center moves the box by
     * up to one texel, and the 3x3 PCF reads one more. */
    const float texel = 2.0f * radius / float(STATIC_TILE_SIZE - 4);
    const float half_size = 0.5f * texel * float(STATIC_TILE_SIZE);
    /* Snapped to whole texels in light space: the shadow map moves by whole
     * texels, so its texels land on the same world positions frame after
     * frame. Depth too, so a sub texel camera motion keeps the matrices
     * bit identical and the cascade cache valid. */
    float3 center_ls = math::transform_point(view_to_light, center_vs);
    center_ls.x = math::floor(center_ls.x / texel) * texel;
    center_ls.y = math::floor(center_ls.y / texel) * texel;
    /* +Z points toward the light in light space; the range is snapped
     * outward. */
    const float z_min = math::floor((center_ls.z - radius) / texel) * texel;
    const float z_max = math::ceil(math::max(center_ls.z + radius, caster_ls_zmax) / texel) *
                        texel;

    /* The light looks down its local -Z, so depth range is [-max.z, -min.z]. */
    cascades_[i].view = light_view;
    cascades_[i].proj = math::projection::orthographic(center_ls.x - half_size,
                                                       center_ls.x + half_size,
                                                       center_ls.y - half_size,
                                                       center_ls.y + half_size,
                                                       -z_max,
                                                       -z_min);
    cascades_[i].view_proj = cascades_[i].proj * cascades_[i].view;

    data_.cascade_viewproj[i] = cascades_[i].view_proj;
    data_.cascade_splits[i] = slice_far;
  }
}

/* Mixes 64 bits so that sums of keys behave like a set hash (splitmix64). */
static uint64_t mix64(uint64_t x)
{
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

static uint64_t float_bits(float f)
{
  uint32_t u;
  memcpy(&u, &f, sizeof(u));
  return u;
}

/* Rigid view of a light: its axes without the object scale, which would
 * otherwise scale the light space the projection is built in. */
static float4x4 light_view_get(const float4x4 &object_to_world)
{
  const float4x4 world_from_light(float4(math::normalize(object_to_world.x_axis()), 0.0f),
                                  float4(math::normalize(object_to_world.y_axis()), 0.0f),
                                  float4(math::normalize(object_to_world.z_axis()), 0.0f),
                                  float4(object_to_world.location(), 1.0f));
  return math::invert(world_from_light);
}

/* Cube face f of a point light at pos, ordered +X -X +Y -Y +Z -Z. The view
 * looks down -Z, so -Z of the face is the face direction. */
static float4x4 cube_face_view_get(float3 pos, int face)
{
  static const float3 dirs[6] = {
      {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
  const float3 f = dirs[face];
  const float3 up = (fabsf(f.z) > 0.5f) ? float3(0, 1, 0) : float3(0, 0, 1);
  const float3 z = -f;
  const float3 x = math::normalize(math::cross(up, z));
  const float3 y = math::cross(z, x);
  const float4x4 world_from_face(
      float4(x, 0.0f), float4(y, 0.0f), float4(z, 0.0f), float4(pos, 1.0f));
  return math::invert(world_from_face);
}

/* Texels of guard band around a face: the 3x3 PCF footprint plus the normal
 * offset must find rendered depth past the face border, or samples near a
 * cube seam would read the neighbor face. */
static constexpr float SHADOW_FACE_GUARD_TEXELS = 4.0f;
static constexpr float EVSM_EXPONENT = ShadowModule::evsm_exponent;

static int face_size_get(int tile_size, int face_count)
{
  /* A multiple of a sixteenth of the tile (64 static, 32 dynamic texels): the variance moments,
   * at down to a quarter of the atlas resolution, then never mix two faces in one texel of the
   * mip levels the filter reads (down to a fifth of a face). */
  const int align = tile_size / 16;
  return (face_count == 6) ? (tile_size / 3) / align * align : tile_size;
}

/* Origin of face f inside its tile: a point light packs 3x2 faces. */
static int2 face_origin_get(int2 tile_origin, int face_size, int face_count, int face)
{
  if (face_count != 6) {
    return tile_origin;
  }
  return tile_origin + int2(face % 3, face / 3) * face_size;
}

static int2 static_tile_origin(uint32_t atlas_index)
{
  /* Rows 1..3 below the cascade row, 4 columns. */
  return int2(int(atlas_index) % 4, 1 + int(atlas_index) / 4) * STATIC_TILE_SIZE;
}

void ShadowModule::punctual_faces_build(ShadowPunctual &slot,
                                        const LightEntry &light,
                                        int tile_size)
{
  /* Point and area lights see all around their center: a cube. */
  const bool is_cube = light.data.type != uint32_t(LightType::PUNCTUAL_SPOT);
  slot.face_count = is_cube ? 6 : 1;
  slot.face_mask = (1u << slot.face_count) - 1u;
  slot.position = light.object_to_world.location();
  slot.radius = math::max(light.data.attenuation, 0.02f);
  /* Legacy EEVEE: 0.05 world units per unit of bias, subtracted from the receiver distance. */
  slot.bias = 0.05f * light.shadow_bias;

  const float face_res = float(face_size_get(tile_size, slot.face_count));
  const float guard = 2.0f * SHADOW_FACE_GUARD_TEXELS / face_res;
  /* Cube: 90 degree faces widened by the guard band. Spot: its cone. */
  const float base_tan = is_cube ? 1.0f :
                                   tanf(math::min(light.spot_angle, DEG2RADF(170.0f)) * 0.5f);
  const float tan_half = base_tan * (1.0f + guard);
  const float half_angle = atanf(tan_half);
  slot.proj = math::projection::perspective_fov(
      -half_angle,
      half_angle,
      -half_angle,
      half_angle,
      math::clamp(light.shadow_clip_start, 0.01f, slot.radius * 0.5f),
      slot.radius);

  if (is_cube) {
    for (int f = 0; f < 6; f++) {
      slot.face_view[f] = cube_face_view_get(slot.position, f);
    }
  }
  if (light.data.type == uint32_t(LightType::AREA_RECT) ||
      light.data.type == uint32_t(LightType::AREA_ELLIPSE))
  {
    /* One sided emitter: a face whose whole (widened) frustum lies behind
     * the panel never sees a lit point, so it is not rendered. Its tile entry
     * stays, the lookup picks faces by index. The frustum directions of face
     * (axis a, sign s) are s e_a + t (+-e_b +-e_c): the largest dot with the
     * emission direction n is s n_a + t (|n_b| + |n_c|). Typically one face. */
    const float3 n = light.data.direction;
    for (int f = 0; f < 6; f++) {
      const int a = f / 2;
      const float s = (f & 1) ? -1.0f : 1.0f;
      const float side = fabsf(n[(a + 1) % 3]) + fabsf(n[(a + 2) % 3]);
      if (s * n[a] + tan_half * side <= 0.0f) {
        slot.face_mask &= ~(1u << f);
      }
    }
  }
  else if (!is_cube) {
    slot.face_view[0] = light_view_get(light.object_to_world);
  }
}

void ShadowModule::punctual_tiles_write(
    const ShadowPunctual &slot, int2 tile_origin, int tile_size, int atlas_res, int atlas)
{
  const int face_size = face_size_get(tile_size, slot.face_count);
  /* tan(half fov) is the (0,0) entry inverse of the projection. */
  const float texel_scale = 2.0f / (slot.proj[0][0] * float(face_size));
  for (int f = 0; f < slot.face_count; f++) {
    if (tile_count_ >= MAX_SHADOW_TILES) {
      return;
    }
    const int2 origin = face_origin_get(tile_origin, face_size, slot.face_count, f);
    GameShadowTileData &tile = tile_buf_[tile_count_++];
    tile.view_proj = slot.proj * slot.face_view[f];
    tile.atlas_rect = float4(float2(origin) / float(atlas_res),
                             float2(float(face_size) / float(atlas_res)));
    tile.atlas = atlas;
    tile.texel_scale = texel_scale;
    tile.split_depth = 0.0f;
    tile.bias = slot.bias;
  }
}

/* True when the box of the caster touches the frustum of the face, within the radius of the light:
 * the face is the view of the tile, a caster outside it is not drawn there, whatever it does. */
static bool caster_touches_face(const ShadowPunctual &slot,
                                int face,
                                const float3 &caster_center,
                                const float3 &caster_half_size)
{
  const float r2 = slot.radius * slot.radius;
  const float3 d = math::max(math::abs(slot.position - caster_center) - caster_half_size,
                             float3(0.0f));
  if (math::dot(d, d) > r2) {
    return false;
  }
  const float4x4 &view = slot.face_view[face];
  const float tan_half = 1.0f / slot.proj[0][0];
  /* The box in the view of the face: the center, and the half size along each view axis. */
  const float3 center = math::transform_point(view, caster_center);
  float3 half;
  for (int i = 0; i < 3; i++) {
    half[i] = fabsf(view[0][i]) * caster_half_size.x + fabsf(view[1][i]) * caster_half_size.y +
              fabsf(view[2][i]) * caster_half_size.z;
  }
  /* Outside one of the four side planes |x|, |y| <= tan_half * depth, with the depth along -Z:
   * the value of g(p) = tan_half * -z - sign * p[axis] is positive inside, and its greatest
   * value over the box is the one at the center plus the half size along the normal. */
  for (int axis = 0; axis < 2; axis++) {
    for (int sign = -1; sign <= 1; sign += 2) {
      const float value = -tan_half * center.z - float(sign) * center[axis];
      const float extent = tan_half * half.z + half[axis];
      if ((value + extent) < 0.0f) {
        return false;
      }
    }
  }
  return true;
}

uint64_t ShadowModule::caster_signature(const ShadowPunctual &slot, int face) const
{
  /* Sum of the keys of every caster that stays where it is touching the face: changes when one
   * of them appears, disappears or starts to move. */
  uint64_t sum = 0;
  for (const CasterRecord &c : casters_) {
    if (!c.dynamic && caster_touches_face(slot, face, c.center, c.half_size)) {
      sum += c.key;
    }
  }
  return sum;
}

uint32_t ShadowModule::dynamic_face_mask(const ShadowPunctual &slot) const
{
  uint32_t mask = 0;
  if (dynamic_caster_count_ == 0) {
    return mask;
  }
  for (int f = 0; f < slot.face_count; f++) {
    if ((slot.face_mask & (1u << f)) == 0) {
      continue;
    }
    for (const CasterRecord &c : casters_) {
      if (c.dynamic && caster_touches_face(slot, f, c.center, c.half_size)) {
        mask |= 1u << f;
        break;
      }
    }
  }
  return mask;
}

void ShadowModule::end_sync()
{
  /* The BVH when a shadowed light traces its penumbra, the local moments when one reads
   * them. */
  {
    bool raytraced = false;
    local_variance_ = false;
    for (const LightEntry &light : inst_->lights.entries_) {
      if (light.data.shadow_index < 0) {
        continue;
      }
      raytraced |= light.shadow_filter == SHADOW_FILTER_RAYTRACED;
      local_variance_ |= light.shadow_filter == SHADOW_FILTER_VARIANCE &&
                         light.data.type != uint32_t(LightType::SUN);
    }
    bvh_.end_sync(raytraced, inst_->depsgraph);
  }
  sun_filter_ = SHADOW_FILTER_HARD;

  /* Route each shadow-casting light to an atlas and write the faces it reads
   * into tile_buf_. GameLightData::shadow_index becomes the index of the first
   * face (punctual), 0 for the shadowed sun, -1 for no shadow.
   * Priority: LIGHT_FLAG_SHADOW_DYNAMIC -> dynamic (if not full).
   * Fallback: static (if not full). If both full: no shadow. */
  const size_t dynamic_cap = size_t(dynamic_slots_);
  bool has_sun = false;
  tile_count_ = 0;

  /* Objects whose material was still compiling were drawn with a fallback (an opaque
   * default surface, also for a volume only material), and a cached map keeps that until
   * its casters move. Redraw everything once their shaders are ready. */
  if (inst_->materials.shaders_compiled_since_last_sync()) {
    for (StaticTileCache &cache : static_cache_) {
      cache.valid = false;
    }
    cascade_cache_.valid = false;
  }

  for (StaticTileCache &cache : static_cache_) {
    cache.used = false;
  }
  /* Static lights that did not find their tile of last frame. */
  Vector<int, STATIC_PUNCTUAL_SLOTS> unplaced;

  Vector<LightEntry> &entries = inst_->lights.entries_;
  for (int l = 0; l < int(entries.size()); l++) {
    LightEntry &light = entries[l];
    if (light.data.shadow_index < 0) {
      continue; /* Shadow casting disabled on this light. */
    }
    light.data.shadow_index = -1;

    if (light.data.type == uint32_t(LightType::SUN)) {
      /* One set of cascades: the first sun wins, the others stay unshadowed. */
      if (!has_sun) {
        update_cascades(inst_->camera, light);
        has_sun = true;
        /* The cascades go first in tile_buf_: the forward shaders look them
         * up there, the deferred pass reads the filtered sun mask instead. */
        light.data.shadow_index = tile_count_;
        const int first = tile_count_;
        for (int i = 0; i < int(cascades_.size()) && tile_count_ < MAX_SHADOW_TILES; i++) {
          GameShadowTileData &tile = tile_buf_[tile_count_++];
          tile.view_proj = cascades_[i].view_proj;
          tile.atlas_rect = float4(float(i) * 0.25f, 0.0f, 0.25f, 0.25f);
          tile.atlas = 0;
          /* Orthographic: one texel is the cascade width over the tile. */
          tile.texel_scale = 2.0f / (cascades_[i].proj[0][0] * float(STATIC_TILE_SIZE));
          tile.split_depth = cascades_[i].split_depth;
          tile.bias = 0.0f;
        }
        tiles_filter_write(first, light);
      }
      continue;
    }

    ShadowPunctual slot = {};
    slot.uid = light.uid;
    slot.light_index = l;
    slot.active = true;
    slot.needs_update = true;

    const bool want_dynamic = (light.flags & LIGHT_FLAG_SHADOW_DYNAMIC) != 0;
    if (want_dynamic && dynamic_punctual_.size() < dynamic_cap) {
      slot.is_dynamic = true;
      slot.atlas_index = uint32_t(dynamic_punctual_.size());
      punctual_faces_build(slot, light, DYNAMIC_TILE_SIZE);
      dynamic_punctual_.push_back(slot);
      continue;
    }
    if (static_punctual_.size() >= STATIC_PUNCTUAL_SLOTS) {
      continue; /* Both atlases full, the light casts no shadow this frame. */
    }
    slot.is_dynamic = false;
    punctual_faces_build(slot, light, STATIC_TILE_SIZE);
    /* Keep the tile this light had: its content may still be valid. */
    int tile = -1;
    for (int t = 0; t < STATIC_PUNCTUAL_SLOTS; t++) {
      if (static_cache_[t].valid && !static_cache_[t].used &&
          static_cache_[t].light_uid == slot.uid)
      {
        tile = t;
        break;
      }
    }
    if (tile < 0) {
      unplaced.append(int(static_punctual_.size()));
    }
    else {
      static_cache_[tile].used = true;
      slot.atlas_index = uint32_t(tile);
    }
    static_punctual_.push_back(slot);
  }

  /* New static lights take the free tiles, invalid ones first. */
  for (int idx : unplaced) {
    int tile = -1;
    for (int pass = 0; pass < 2 && tile < 0; pass++) {
      for (int t = 0; t < STATIC_PUNCTUAL_SLOTS; t++) {
        if (!static_cache_[t].used && (pass == 1 || !static_cache_[t].valid)) {
          tile = t;
          break;
        }
      }
    }
    static_cache_[tile].used = true;
    static_cache_[tile].valid = false;
    static_punctual_[idx].atlas_index = uint32_t(tile);
  }

  /* Static tiles are redrawn only when what they hold would change. */
  for (ShadowPunctual &slot : static_punctual_) {
    StaticTileCache &cache = static_cache_[slot.atlas_index];
    /* The whole tile when the light itself changed, else the faces whose casters changed. */
    const bool light_changed = !cache.valid || cache.light_uid != slot.uid ||
                               cache.proj != slot.proj || cache.face_view0 != slot.face_view[0] ||
                               cache.face_mask != slot.face_mask;
    slot.update_mask = 0;
    for (int f = 0; f < slot.face_count; f++) {
      if ((slot.face_mask & (1u << f)) == 0) {
        cache.face_signature[f] = 0;
        continue;
      }
      const uint64_t signature = caster_signature(slot, f);
      if (light_changed || cache.face_signature[f] != signature) {
        slot.update_mask |= 1u << f;
      }
      cache.face_signature[f] = signature;
    }
    slot.needs_update = slot.update_mask != 0;
    slot.overlay_mask = dynamic_face_mask(slot);
    cache.light_uid = slot.uid;
    cache.face_mask = slot.face_mask;
    cache.face_view0 = slot.face_view[0];
    cache.proj = slot.proj;
    cache.valid = true;

    const int first = tile_count_;
    entries[slot.light_index].data.shadow_index = first;
    punctual_tiles_write(
        slot, static_tile_origin(slot.atlas_index), STATIC_TILE_SIZE, STATIC_ATLAS_RES, 0);
    tiles_filter_write(first, entries[slot.light_index]);
  }
  /* Tiles nobody claimed this frame keep their depth but no longer match a
   * light: drop them so a new light never trusts them. */
  for (StaticTileCache &cache : static_cache_) {
    if (!cache.used) {
      cache.valid = false;
    }
  }

  const int tiles_per_side = int(sqrtf(float(int(dynamic_slots_))));
  for (ShadowPunctual &slot : dynamic_punctual_) {
    const int first = tile_count_;
    entries[slot.light_index].data.shadow_index = first;
    const int2 origin = int2(int(slot.atlas_index) % tiles_per_side,
                             int(slot.atlas_index) / tiles_per_side) *
                        DYNAMIC_TILE_SIZE;
    punctual_tiles_write(slot, origin, DYNAMIC_TILE_SIZE, tiles_per_side * DYNAMIC_TILE_SIZE, 1);
    tiles_filter_write(first, entries[slot.light_index]);
  }
  tile_buf_.push_update();

  /* Cascades follow the camera: redrawn when their matrices move or any
   * caster changed. */
  CascadeCache &cc = cascade_cache_;
  bool cascades_same = cc.valid && cc.count == int(cascades_.size()) &&
                       cc.signature == casters_signature_;
  for (int i = 0; i < int(cascades_.size()) && cascades_same; i++) {
    cascades_same = cc.view_proj[i] == cascades_[i].view_proj;
  }
  cascades_need_update_ = !cascades_same && !cascades_.empty();
  cascades_overlay_ = !cascades_.empty() && dynamic_caster_count_ > 0;
  cc.count = int(cascades_.size());
  cc.signature = casters_signature_;
  cc.valid = true;
  for (int i = 0; i < int(cascades_.size()); i++) {
    cc.view_proj[i] = cascades_[i].view_proj;
  }
}

bool ShadowModule::sync_object(const ObjectRef &ob_ref, uint64_t uid)
{
  Object *ob = ob_ref.object;
  if (ob->visibility_flag & OB_HIDE_SHADOW) {
    return false;
  }
  const std::optional<Bounds<float3>> bounds = BKE_object_boundbox_eval_cached_get(ob);
  if (!bounds) {
    return false;
  }
  const float3 lc = (bounds->min + bounds->max) * 0.5f;
  const float3 le = (bounds->max - bounds->min) * 0.5f;

  /* A range of instances (duplis drawn together) shares the object but each instance has its
   * own matrix: the object matrix is the one of the source object, it does not move with them.
   * Each instance is a caster of its own, keyed by its persistent dupli id. */
  const int instances = ob_ref.instances_count();
  const size_t first_record = casters_.size();
  bool any_dynamic = false;
  for (int i : IndexRange(instances)) {
    /* World AABB of the local box in center / half size form: the half size
     * along a world axis is |row| . local half size (Arvo), exact for a box. */
    const float4x4 m = ob_ref.object_to_world(i);
    const float3 wc = math::transform_point(m, lc);
    const float3 we = math::abs(m.x_axis()) * le.x + math::abs(m.y_axis()) * le.y +
                      math::abs(m.z_axis()) * le.z;
    caster_min_ = math::min(caster_min_, wc - we);
    caster_max_ = math::max(caster_max_, wc + we);

    const uint64_t instance_uid = ob_ref.is_range() ? ObjectKey(ob_ref, i).hash() : uid;

    /* The key changes with the identity, the world box and the geometry
     * evaluation stamp (deformation inside an unchanged box, GPU skinning). */
    uint64_t key = mix64(instance_uid);
    for (int k = 0; k < 3; k++) {
      key = mix64(key ^ float_bits(wc[k]) ^ (float_bits(we[k]) << 32));
    }
    key = mix64(key ^ ob->runtime->last_update_geometry);

    /* A new object is taken as one that stays: its shadow is drawn into the cached maps, and it
     * leaves them the frame it moves. */
    CasterState *state = caster_state_.lookup_ptr(instance_uid);
    if (state == nullptr) {
      caster_state_.add_new(instance_uid, CasterState{key, caster_still_frames, sync_serial_});
      state = caster_state_.lookup_ptr(instance_uid);
    }
    else if (state->key != key) {
      state->key = key;
      state->still = 0;
    }
    else if (state->still < caster_still_frames) {
      state->still++;
    }
    state->seen = sync_serial_;
    any_dynamic |= state->still < caster_still_frames;

    casters_.push_back({wc, we, key, false});
  }

  /* The instances of a range are drawn by the same calls: when one of them moves, all of them
   * leave the cached maps and are drawn over them, so all of them count as moving. */
  for (size_t r = first_record; r < casters_.size(); r++) {
    CasterRecord &c = casters_[r];
    c.dynamic = any_dynamic;
    if (any_dynamic) {
      dynamic_caster_count_++;
    }
    else {
      casters_signature_ += c.key;
    }
  }
  return any_dynamic;
}

/* =========================================================================
 * set_view(): main entry point called from pipeline.cc
 * ========================================================================= */

void ShadowModule::set_view(View & /*view*/, int2 extent)
{
  GPU_debug_group_begin("Shadow");
  render_static_atlas();
  render_dynamic_atlas();

  /* Variance soft filter of the local lights: the moments of the faces just drawn. */
  const SceneEEVEE &eevee = inst_->scene->eevee;
  if (local_variance_) {
    if (!static_punctual_.empty() &&
        (static_local_moments_dirty_ || !static_moments_tx_.is_valid() ||
         static_moments_size_ != eevee.game_shadow_variance_size))
    {
      static_moments_size_ = eevee.game_shadow_variance_size;
      build_local_moments(static_moments_tx_,
                          static_atlas_tx_,
                          STATIC_ATLAS_RES,
                          0,
                          eevee.game_shadow_variance_size);
      static_local_moments_dirty_ = false;
    }
    if (dynamic_atlas_tx_.is_valid() && !dynamic_punctual_.empty()) {
      build_local_moments(dynamic_moments_tx_,
                          dynamic_atlas_tx_,
                          GPU_texture_width(dynamic_atlas_tx_),
                          1,
                          eevee.game_shadow_variance_size);
    }
  }
  static_moments_bind_ = static_moments_tx_.is_valid() ? (gpu::Texture *)static_moments_tx_ :
                                                         (gpu::Texture *)moments_dummy_tx_;
  dynamic_moments_bind_ = dynamic_moments_tx_.is_valid() ? (gpu::Texture *)dynamic_moments_tx_ :
                                                           (gpu::Texture *)moments_dummy_tx_;
  GPU_debug_group_end();

  dispatch_pcf(extent);
}

void ShadowModule::render_tile(
    Framebuffer &fb, View &view, int2 tile_origin, int tile_size, CasterSet set)
{
  GPU_framebuffer_viewport_set(fb, tile_origin.x, tile_origin.y, tile_size, tile_size);

  /* Shadow casters are the depth shaders of the materials (alpha clip included) drawn from the
   * light, and the Manager culls them against this view's own frustum. The atlas stores what
   * those shaders write, reversed depth (1 = near the light, 0 = far), tested with
   * GREATER_EQUAL: drawing the casters that move over a map that holds the others gives the
   * map of all of them. */
  for (const bool dynamic : {false, true}) {
    if (set == (dynamic ? CasterSet::Static : CasterSet::Dynamic)) {
      continue;
    }
    PassMain &casters = inst_->pipelines.shadow_casters_get(dynamic);
    if (!casters.is_empty()) {
      inst_->manager->submit(casters, view);
    }
  }
}

static View &view_ensure(std::vector<std::unique_ptr<View>> &views, int index, const char *name)
{
  /* Views own GPU buffers: created on first use, then kept. */
  if (int(views.size()) <= index) {
    views.resize(index + 1);
  }
  if (!views[index]) {
    views[index] = std::make_unique<View>(name);
  }
  return *views[index];
}

void ShadowModule::render_punctual(Framebuffer &fb,
                                   std::vector<std::unique_ptr<View>> &views,
                                   const ShadowPunctual &slot,
                                   int2 tile_origin,
                                   int tile_size,
                                   uint32_t faces,
                                   CasterSet set)
{
  const int face_size = face_size_get(tile_size, slot.face_count);
  for (int f = 0; f < slot.face_count; f++) {
    if ((faces & slot.face_mask & (1u << f)) == 0) {
      continue;
    }
    View &view = view_ensure(views, int(slot.atlas_index) * 6 + f, "Shadow.Punctual");
    view.sync(slot.face_view[f], slot.proj);
    render_tile(
        fb, view, face_origin_get(tile_origin, face_size, slot.face_count, f), face_size, set);
  }
}

/* Depth clear of one rectangle: a clear ignores the viewport but honors the
 * scissor. Reversed depth: 0 is the far plane. */
static void clear_rect(Framebuffer &fb, int2 origin, int2 size)
{
  /* The scissor is a state of the bound framebuffer: the draws of the previous tile may have bound
   * another one. Without the depth write mask the Vulkan backend clears the whole texture and
   * ignores the scissor, which wiped every other tile of the atlas. */
  fb.bind();
  GPU_depth_mask(true);
  GPU_scissor_test(true);
  GPU_scissor(origin.x, origin.y, size.x, size.y);
  GPU_framebuffer_clear_depth(fb, 0.0f);
  GPU_scissor_test(false);
}

/* =========================================================================
 * render_static_atlas()
 * ========================================================================= */

void ShadowModule::render_static_atlas()
{
  bool any_punctual = false;
  bool any_overlay = false;
  for (const ShadowPunctual &p : static_punctual_) {
    any_punctual |= p.active && p.needs_update;
    any_overlay |= p.active && p.overlay_mask != 0;
  }
  const bool cache_changed = cascades_need_update_ || any_punctual;
  const bool overlay_now = any_overlay || cascades_overlay_;
  if (!cache_changed && !overlay_now && !overlay_prev_) {
    /* Nothing changed: the atlas still holds this frame's shadows. */
    return;
  }

  GPU_debug_group_begin("Shadow.Static");

  /* The casters that stay where they are, into the cache. */
  if (cache_changed) {
    cache_fb_.bind();

    /* CSM cascades: row 0. */
    if (cascades_need_update_) {
      clear_rect(cache_fb_, int2(0), int2(STATIC_ATLAS_RES, STATIC_TILE_SIZE));
      for (int i = 0; i < int(cascades_.size()); ++i) {
        View &view = *cascade_views_[i];
        view.sync(cascades_[i].view, cascades_[i].proj);
        render_tile(
            cache_fb_, view, int2(i * STATIC_TILE_SIZE, 0), STATIC_TILE_SIZE, CasterSet::Static);
      }
    }

    /* Static punctual lights: rows 1..3, only the tiles whose content changed. */
    for (ShadowPunctual &p : static_punctual_) {
      if (!p.active || !p.needs_update) {
        continue;
      }
      const int2 origin = static_tile_origin(p.atlas_index);
      /* Only the faces that changed: a cube packs 3x2 faces, a spot has the tile to itself. */
      const int face_size = face_size_get(STATIC_TILE_SIZE, p.face_count);
      for (int f = 0; f < p.face_count; f++) {
        if (p.update_mask & (1u << f)) {
          clear_rect(cache_fb_,
                     face_origin_get(origin, face_size, p.face_count, f),
                     int2(p.face_count == 6 ? face_size : STATIC_TILE_SIZE));
        }
      }
      render_punctual(cache_fb_,
                      static_views_,
                      p,
                      origin,
                      STATIC_TILE_SIZE,
                      p.update_mask,
                      CasterSet::Static);
      p.needs_update = false;
      p.update_mask = 0;
    }
    GPU_framebuffer_viewport_reset(cache_fb_);
  }

  /* What the shaders read: the cache, with the casters that move drawn over it. The copy is
   * only due when the cache changed, or to take back what the last frame drew over it. */
  if (cache_changed || overlay_prev_) {
    GPU_texture_copy(static_atlas_tx_, static_cache_tx_);
  }
  if (overlay_now) {
    static_fb_.bind();
    if (cascades_overlay_) {
      for (int i = 0; i < int(cascades_.size()); ++i) {
        View &view = *cascade_views_[i];
        view.sync(cascades_[i].view, cascades_[i].proj);
        render_tile(
            static_fb_, view, int2(i * STATIC_TILE_SIZE, 0), STATIC_TILE_SIZE, CasterSet::Dynamic);
      }
    }
    for (const ShadowPunctual &p : static_punctual_) {
      if (p.active && p.overlay_mask != 0) {
        render_punctual(static_fb_,
                        static_views_,
                        p,
                        static_tile_origin(p.atlas_index),
                        STATIC_TILE_SIZE,
                        p.overlay_mask,
                        CasterSet::Dynamic);
      }
    }
    GPU_framebuffer_viewport_reset(static_fb_);
  }

  /* The moments follow the atlas. */
  if (cascades_need_update_ || cascades_overlay_ || cascade_overlay_prev_) {
    moments_dirty_ = true;
  }
  static_local_moments_dirty_ = true;
  overlay_prev_ = overlay_now;
  cascade_overlay_prev_ = cascades_overlay_;

  GPU_debug_group_end();
}

/* =========================================================================
 * render_dynamic_atlas()
 * ========================================================================= */

void ShadowModule::render_dynamic_atlas()
{
  if (!dynamic_atlas_tx_.is_valid() || dynamic_punctual_.empty()) {
    return; /* OFF or no dynamic lights this frame */
  }

  GPU_debug_group_begin("Shadow.Dynamic");

  /* tiles_per_side = sqrt(N): 4 -> 2, 16 -> 4, 64 -> 8.
   * atlas_index is flat [0..N-1]; col = idx % tps, row = idx / tps. */
  const int tiles_per_side = int(sqrtf(float(int(dynamic_slots_))));

  dynamic_fb_.bind();
  GPU_framebuffer_clear_depth(dynamic_fb_, 0.0f);

  for (const ShadowPunctual &p : dynamic_punctual_) {
    if (!p.active) {
      continue;
    }
    const int2 origin = int2(int(p.atlas_index) % tiles_per_side,
                             int(p.atlas_index) / tiles_per_side) *
                        DYNAMIC_TILE_SIZE;
    render_punctual(
        dynamic_fb_, dynamic_views_, p, origin, DYNAMIC_TILE_SIZE, p.face_mask, CasterSet::All);
  }

  GPU_framebuffer_viewport_reset(dynamic_fb_);
  GPU_debug_group_end();
}

/* =========================================================================
 * dispatch_pcf(): PCF 3x3 compute pass
 * ========================================================================= */

void ShadowModule::refit_bvh()
{
  if (!bvh_.refit_pending()) {
    return;
  }
  bvh_.refit_submitted();
  const int tri_count = bvh_.refit_tri_count();
  if (tri_count == 0) {
    return;
  }
  PassSimple &ps = bvh_refit_ps_;
  ps.init();
  /* The previous frame's queries read these buffers. */
  ps.barrier(GPU_BARRIER_SHADER_STORAGE);
  /* Meshes deformed on the GPU this frame: their positions from the position VBO they are drawn
   * with, which the built-in GPU deformation (before the engines draw) or a Python script (before
   * the frame is drawn) wrote: one vec4 per corner, in object space, while it plays. */
  bool copied = false;
  for (const ShadowBVH::GpuSource &src : bvh_.gpu_sources()) {
    if (src.mesh == nullptr || src.verts_num == 0 || src.mesh->runtime == nullptr) {
      continue;
    }
    const auto *cache = static_cast<const draw::MeshBatchCache *>(src.mesh->runtime->batch_cache);
    if (cache == nullptr) {
      continue;
    }
    const auto *vbo_ptr = cache->final.buff.vbos.lookup_ptr(draw::VBOType::Position);
    if (vbo_ptr == nullptr || *vbo_ptr == nullptr) {
      continue;
    }
    gpu::VertBuf *positions = vbo_ptr->get();
    /* Not yet the vec4 positions of the playback, or another topology. The corners come first,
     * the loose edges and vertices after. */
    if (GPU_vertbuf_get_format(positions)->stride != sizeof(float4) ||
        GPU_vertbuf_get_vertex_len(positions) < uint(src.mesh->corners_num))
    {
      continue;
    }
    if (!copied) {
      ps.shader_set(inst_->shaders.static_shader_get(SH_SHADOW_BVH_REFIT_COPY));
      ps.bind_ssbo("refit_pos_buf", bvh_.deform_pos_buf());
      ps.bind_ssbo("refit_corner_buf", bvh_.deform_corner_buf());
      copied = true;
    }
    ps.bind_ssbo("copy_src_buf", positions);
    ps.push_constant("copy_range", int2(src.vert_offset, src.verts_num));
    ps.dispatch(int3((src.verts_num + 63) / 64, 1, 1));
  }
  if (copied) {
    ps.barrier(GPU_BARRIER_SHADER_STORAGE);
  }
  ps.shader_set(inst_->shaders.static_shader_get(SH_SHADOW_BVH_REFIT_TRIS));
  ps.bind_ssbo("refit_pos_buf", bvh_.deform_pos_buf());
  ps.bind_ssbo("refit_index_buf", bvh_.deform_index_buf());
  ps.bind_ssbo("refit_tri_buf", bvh_.deform_tri_buf());
  ps.push_constant("tri_total", tri_count);
  ps.dispatch(int3((tri_count + 63) / 64, 1, 1));
  ps.barrier(GPU_BARRIER_SHADER_STORAGE);
  ps.shader_set(inst_->shaders.static_shader_get(SH_SHADOW_BVH_REFIT_NODES));
  ps.bind_ssbo("refit_level_buf", bvh_.deform_level_buf());
  ps.bind_ssbo("refit_tri_buf", bvh_.deform_tri_buf());
  ps.bind_ssbo("refit_node_buf", bvh_.deform_node_buf());
  /* Deepest level first: each one reads the boxes of the one below. */
  for (const int2 &level : bvh_.refit_levels()) {
    ps.push_constant("level_range", level);
    ps.dispatch(int3((level.y + 63) / 64, 1, 1));
    ps.barrier(GPU_BARRIER_SHADER_STORAGE);
  }
  inst_->manager->submit(ps);
}

void ShadowModule::dispatch_pcf(int2 extent)
{
  RenderBuffers &rbufs = inst_->render_buffers;
  refit_bvh();

  pcf_ps_.init();
  pcf_ps_.shader_set(inst_->shaders.static_shader_get(SH_SHADOW_PCF_FILTER));

  /* Depth, and shading normals decoded from the G-Buffer. */
  pcf_ps_.bind_texture("depth_tx", &rbufs.depth_tx);
  rbufs.gbuffer.bind_resources(pcf_ps_);

  /* PCF reads from the static atlas (CSM cascades), the primary shadow source.
   * Dynamic atlas is not sampled here; dynamic punctual shadows are a future pass. The default
   * sampler: nearest, no compare. */
  pcf_ps_.bind_texture("shadow_atlas_depth", static_atlas_tx_, GPUSamplerState::default_sampler());
  const SceneEEVEE &eevee = inst_->scene->eevee;
  /* The sun's own filter. */
  const bool soft = sun_filter_ != SHADOW_FILTER_HARD;
  /* Bound even when unused: the sampler must hold a texture. Linear, between mips too. */
  const bool variance = sun_filter_ == SHADOW_FILTER_VARIANCE;
  if (variance && (moments_dirty_ || !cascade_moments_tx_.is_valid())) {
    build_moments();
  }
  if (!cascade_moments_tx_.is_valid()) {
    cascade_moments_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32_32, int2(1));
  }
  pcf_ps_.bind_texture("cascade_moments_tx",
                       cascade_moments_tx_,
                       {GPU_SAMPLER_FILTERING_LINEAR | GPU_SAMPLER_FILTERING_MIPMAP});
  pcf_ps_.push_constant("soft_filter_variance", int(variance));
  pcf_ps_.push_constant("evsm_exponent", EVSM_EXPONENT);

  /* Output: shadow factor and view depth per pixel, denoised into shadow_mask_tx below. */
  shadow_raw_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16,
                           extent,
                           GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE);
  pcf_ps_.bind_image("shadow_mask_img", &shadow_raw_tx_);

  /* The matrices the depth buffer was drawn with. */
  const float4x4 viewproj = inst_->jittered(inst_->uniform_data.viewprojmat);
  pcf_ps_.push_constant("viewprojinv", math::invert(viewproj));
  pcf_ps_.push_constant("viewprojmat", viewproj);

  /* One named constant per cascade: the pass API has no matrix array
   * overload. Unused cascades are identity with a zero split, so the shader
   * never selects them. */
  const char *cascade_names[MAX_SHADOW_CASCADES] = {
      "cascade_viewproj_0", "cascade_viewproj_1", "cascade_viewproj_2", "cascade_viewproj_3"};
  float4 splits = float4(0.0f);
  float4 texel_size = float4(0.0f);
  for (int i = 0; i < MAX_SHADOW_CASCADES; ++i) {
    const bool used = i < int(cascades_.size());
    pcf_ps_.push_constant(cascade_names[i], used ? cascades_[i].view_proj : float4x4::identity());
    splits[i] = used ? cascades_[i].split_depth : 0.0f;
    /* Orthographic: the cascade width over the tile resolution. */
    texel_size[i] = used ? 2.0f / (cascades_[i].proj[0][0] * float(STATIC_TILE_SIZE)) : 0.0f;
  }
  pcf_ps_.push_constant("cascade_splits", splits);
  pcf_ps_.push_constant("cascade_texel_size", texel_size);
  pcf_ps_.push_constant("shadow_bias", 0.005f);
  pcf_ps_.push_constant("pcf_offset_scale", data_.pcf_offset_scale);
  pcf_ps_.push_constant("shadow_map_res", int(STATIC_ATLAS_RES));

  const bool contact = (eevee.game_flag & SCE_EEVEE_GAME_CONTACT_SHADOWS_DISABLED) == 0;
  pcf_ps_.push_constant("soft_shadows", int(soft));
  pcf_ps_.push_constant("sun_tan_radius", sun_tan_radius_ * sun_softness_);
  pcf_ps_.push_constant("contact_distance",
                        contact ? math::max(eevee.game_shadow_contact_distance, 0.0f) : 0.0f);
  pcf_ps_.push_constant("contact_thickness",
                        math::max(eevee.game_shadow_contact_thickness, 1e-4f));
  /* A temporal resolve (HWTAA, FSR) averages the frames: the sample disks turn every frame.
   * Without one a turning dither would crawl, it stays put. */
  const bool temporal = inst_->temporal.enabled() ||
                        inst_->upscale_settings.mode != UpscaleMode::OFF;
  pcf_ps_.push_constant("noise_frame", temporal ? int(inst_->frame_state.frame_index & 1023u) : 0);
  int blocker_taps, filter_taps;
  shadow_soft_taps(sun_quality_, false, blocker_taps, filter_taps);
  pcf_ps_.push_constant("pcf_kernel", shadow_pcf_kernel(eevee));
  pcf_ps_.push_constant("pcss_blocker_taps", blocker_taps);
  pcf_ps_.push_constant("pcss_filter_taps", filter_taps);
  /* Ray traced: rays per penumbra pixel by the soft quality. */
  const bool raytraced = sun_filter_ == SHADOW_FILTER_RAYTRACED;
  const int rt_rays = shadow_rt_rays_sun(sun_quality_);
  pcf_ps_.push_constant("rt_ray_count", (raytraced && bvh_.instance_count() > 0) ? rt_rays : 0);
  pcf_ps_.push_constant("rt_instance_count", bvh_.instance_count());
  pcf_ps_.bind_ssbo("bvh_node_buf", bvh_.node_buf());
  pcf_ps_.bind_ssbo("bvh_tri_buf", bvh_.tri_buf());
  pcf_ps_.bind_ssbo("bvh_instance_buf", bvh_.instance_buf());
  pcf_ps_.bind_ssbo("bvh_deform_node_buf", bvh_.deform_node_buf());
  pcf_ps_.bind_ssbo("bvh_deform_tri_buf", bvh_.deform_tri_buf());

  /* One thread per pixel, 8x8 groups. */
  pcf_ps_.dispatch(math::divide_ceil(extent, int2(8)));

  pcf_ps_.barrier(GPU_BARRIER_TEXTURE_FETCH);

  /* The soft filter's dither, averaged on each surface. The fixed PCF is only copied. */
  PassSimple::Sub &denoise = pcf_ps_.sub("Shadow.Denoise");
  denoise.shader_set(inst_->shaders.static_shader_get(SH_SHADOW_DENOISE));
  denoise.bind_texture("shadow_raw_tx", &shadow_raw_tx_);
  denoise.bind_image("shadow_mask_img", &rbufs.shadow_mask_tx);
  denoise.push_constant("use_filter", int(soft));
  denoise.dispatch(math::divide_ceil(extent, int2(8)));

  /* The deferred lighting pass samples the mask right after. */
  denoise.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);

  inst_->manager->submit(pcf_ps_);
}

/* =========================================================================
 * bind_resources(): punctual shadow lookup (deferred lighting)
 * ========================================================================= */

void ShadowModule::bind_resources(PassSimple &ps)
{
  ps.bind_ssbo("shadow_tile_buf", &tile_buf_);
  /* Nearest, no compare: the shaders compare the depths themselves. */
  ps.bind_texture("shadow_static_atlas", static_atlas_tx_, GPUSamplerState::default_sampler());
  /* No face points into the dynamic atlas when it is off: any depth texture
   * satisfies the binding. */
  gpu::Texture *dynamic_atlas = dynamic_atlas_tx_.is_valid() ? (gpu::Texture *)dynamic_atlas_tx_ :
                                                               (gpu::Texture *)static_atlas_tx_;
  ps.bind_texture("shadow_dynamic_atlas", dynamic_atlas, GPUSamplerState::default_sampler());
}

void ShadowModule::bind_depth_resources(PassSimple &ps)
{
  /* The default sampler: nearest, no compare. */
  ps.bind_texture(
      "shadow_static_atlas_depth", static_atlas_tx_, GPUSamplerState::default_sampler());
  gpu::Texture *dynamic_atlas = dynamic_atlas_tx_.is_valid() ? (gpu::Texture *)dynamic_atlas_tx_ :
                                                               (gpu::Texture *)static_atlas_tx_;
  ps.bind_texture("shadow_dynamic_atlas_depth", dynamic_atlas, GPUSamplerState::default_sampler());
  /* By reference: set_view() builds them after this pass is set up. Linear, between mips. */
  const GPUSamplerState linear_mip = {GPU_SAMPLER_FILTERING_LINEAR | GPU_SAMPLER_FILTERING_MIPMAP};
  ps.bind_texture("shadow_static_moments_tx", &static_moments_bind_, linear_mip);
  ps.bind_texture("shadow_dynamic_moments_tx", &dynamic_moments_bind_, linear_mip);
}

void ShadowModule::bind_bvh_resources(PassSimple &ps)
{
  /* By reference: end_sync() and the refit may replace them. */
  ps.bind_ssbo("bvh_node_buf", bvh_.node_buf());
  ps.bind_ssbo("bvh_tri_buf", bvh_.tri_buf());
  ps.bind_ssbo("bvh_instance_buf", bvh_.instance_buf());
  ps.bind_ssbo("bvh_deform_node_buf", bvh_.deform_node_buf());
  ps.bind_ssbo("bvh_deform_tri_buf", bvh_.deform_tri_buf());
}

void ShadowModule::build_moments()
{
  /* One moments texel per atlas texel of the cascade row; mips down to 16x16 per cascade. */
  const int2 res(STATIC_ATLAS_RES, STATIC_TILE_SIZE);
  const eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE |
                                 GPU_TEXTURE_USAGE_ATTACHMENT;
  cascade_moments_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32_32, res, usage, nullptr, 7);

  PassSimple &ps = moments_ps_;
  ps.init();
  ps.shader_set(inst_->shaders.static_shader_get(SH_SHADOW_MOMENTS));
  ps.bind_texture("atlas_depth_tx", static_atlas_tx_, GPUSamplerState::default_sampler());
  ps.bind_image("moments_img", cascade_moments_tx_);
  ps.push_constant("evsm_exponent", EVSM_EXPONENT);
  ps.barrier(GPU_BARRIER_TEXTURE_FETCH);
  ps.dispatch(math::divide_ceil(res, int2(8)));
  ps.barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH);
  inst_->manager->submit(ps);
  /* Box filtered mips: the mean moments over 2^n texels. */
  GPU_texture_update_mipmap_chain(cascade_moments_tx_);
  moments_dirty_ = false;
}

void ShadowModule::build_local_moments(
    Texture &moments_tx, gpu::Texture *atlas, int atlas_res, int atlas_id, char size_option)
{
  /* A fraction of the atlas: the filter reads the penumbra footprint, wider than a texel
   * anyway, but thin occluders fade at coarse resolutions. The static atlas is 4096. */
  const int ratio = (size_option == SCE_EEVEE_GAME_SHADOW_VARIANCE_4096) ? 1 :
                    (size_option == SCE_EEVEE_GAME_SHADOW_VARIANCE_1024) ? 4 :
                                                                           2;
  const int2 res(math::max(atlas_res / ratio, 1));
  /* A new size rebuilds the static moments. */
  if (moments_tx.is_valid() && GPU_texture_width(moments_tx) != res.x) {
    moments_tx.free();
  }
  const eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE |
                                 GPU_TEXTURE_USAGE_ATTACHMENT;
  moments_tx.ensure_2d(gpu::TextureFormat::SFLOAT_32_32, res, usage, nullptr, 6);

  /* One layer of groups per face; groups past a face's own size return at once. The largest
   * face is a whole tile (a spot light), plus one texel of rounding. */
  const int tile_size = (atlas_id == 0) ? STATIC_TILE_SIZE : DYNAMIC_TILE_SIZE;
  const int face_max = tile_size / ratio;

  PassSimple &ps = local_moments_ps_;
  ps.init();
  ps.shader_set(inst_->shaders.static_shader_get(SH_SHADOW_LOCAL_MOMENTS));
  ps.bind_texture("atlas_depth_tx", atlas, GPUSamplerState::default_sampler());
  ps.bind_ssbo("shadow_tile_buf", &tile_buf_);
  ps.bind_image("moments_img", moments_tx);
  ps.push_constant("atlas_id", atlas_id);
  ps.push_constant("evsm_exponent", EVSM_EXPONENT);
  ps.barrier(GPU_BARRIER_TEXTURE_FETCH);
  const int groups = (face_max + 7) / 8;
  ps.dispatch(int3(groups, groups, tile_count_));
  ps.barrier(GPU_BARRIER_TEXTURE_UPDATE | GPU_BARRIER_TEXTURE_FETCH);
  inst_->manager->submit(ps);
  GPU_texture_update_mipmap_chain(moments_tx);
}

}  // namespace blender::eevee_game
