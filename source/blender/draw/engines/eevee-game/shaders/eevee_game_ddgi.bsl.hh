/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Dynamic diffuse global illumination, the update of the probes:
 * - clear of the voxels of a cascade before it is voxelized again;
 * - injection of the light into the voxel faces;
 * - rays of the probes of the update list through the voxels;
 * - blend of the rays into the irradiance and visibility maps of the probes.
 */

#include "eevee_defines.hh"
#include "eevee_game_ddgi_lib.bsl.hh"
#include "eevee_game_light_lib.bsl.hh"
#include "eevee_game_shader_defines.hh"
#include "eevee_game_shader_shared.hh"
#include "eevee_game_voxel_lib.bsl.hh"
#include "eevee_game_voxel_trace_lib.bsl.hh"
#include "gpu_shader_compat.hh"
#include "gpu_shader_math_constants.bsl.hh"
#include "gpu_shader_math_vector_reduce.bsl.hh"
#include "gpu_shader_shared_exponent.bsl.hh"

namespace eevee_game::ddgi {

/* -------------------------------------------------------------------- */
/** \name Clear
 *
 * Clear of the voxels of cascade `cascade` before it is voxelized again: the other cascades keep
 * the voxels and radiance of their last refresh.
 * \{ */

struct Clear {
  [[push_constant]] const int cascade;
  [[image(0, write, UNORM_8_8_8_8)]] image3D voxel_albedo_img;
  [[image(1, write, UINT_32)]] uimage3D voxel_emission_img;
  [[image(2, write, UINT_32)]] uimage3D voxel_faces_img;
  [[image(3, write, UINT_32)]] uimage3D voxel_block_img;
};

[[compute, local_size(4, 4, 4)]]
void clear_main([[resource_table]] Clear &srt,
                [[resource_table]] const DDGIUniform &ddgi,
                [[global_invocation_id]] const uint3 global_id)
{
  int3 voxel = int3(global_id);
  int3 voxel_res = ddgi.ddgi_buf.voxel_res;
  if (any(greaterThanEqual(voxel, voxel_res))) {
    return;
  }
  int3 texel = voxel_texel(srt.cascade, voxel, voxel_res);
  imageStore(srt.voxel_albedo_img, texel, float4(0.0f));
  imageStore(srt.voxel_emission_img, texel, uint4(0u));
  imageStore(srt.voxel_faces_img, texel, uint4(0u));
  /* voxel_res is a multiple of the block size: the blocks stack as the voxels. */
  if (all(equal(voxel % DDGI_VOXEL_BLOCK, int3(0)))) {
    imageStore(srt.voxel_block_img, texel / DDGI_VOXEL_BLOCK, uint4(0u));
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Inject
 *
 * Radiance of the voxel faces of one cascade, one thread per voxel: emission, and the albedo
 * times the direct light and the probes' irradiance (the bounces of the previous updates).
 * Samplers below the light data slots.
 * \{ */

struct Inject {
  [[push_constant]] const int cascade;
  [[sampler(0)]] sampler3D voxel_albedo_tx;
  [[sampler(1)]] usampler3D voxel_emission_tx;
  [[sampler(2)]] usampler3D voxel_faces_tx;
  [[image(0, write, UINT_32)]] uimage3D voxel_radiance_img;
  [[image(1, write, UINT_32)]] uimage3D voxel_block_img;
};

[[compute, local_size(4, 4, 4)]]
void inject_main([[resource_table]] Inject &srt,
                 [[resource_table]] const DDGIUniform &ddgi,
                 [[resource_table]] const DDGIAtlas &atlas,
                 [[resource_table]] const LightData &lights,
                 [[global_invocation_id]] const uint3 global_id)
{
  int c = srt.cascade;
  int3 voxel = int3(global_id);
  int3 voxel_res = ddgi.ddgi_buf.voxel_res;
  if (any(greaterThanEqual(voxel, voxel_res))) {
    return;
  }
  int3 texel = voxel_texel(c, voxel, voxel_res);

  uint faces = texelFetch(srt.voxel_faces_tx, texel, 0).r;
  if (faces == 0u) {
    for (int f = 0; f < DDGI_FACE_COUNT; f++) {
      imageStore(srt.voxel_radiance_img, voxel_radiance_texel(c, voxel, f, voxel_res), uint4(0u));
    }
    return;
  }
  /* voxel_res is a multiple of the block size: the blocks stack as the voxels. */
  imageStore(srt.voxel_block_img, texel / DDGI_VOXEL_BLOCK, uint4(1u));

  float3 albedo = texelFetch(srt.voxel_albedo_tx, texel, 0).rgb;
  float3 emission = rgb9e5_decode(texelFetch(srt.voxel_emission_tx, texel, 0).r);
  float voxel_size = ddgi.voxel_size(c);
  float3 center = ddgi.voxel_origin(c) + (float3(voxel) + 0.5f) * voxel_size;

  for (int f = 0; f < DDGI_FACE_COUNT; f++) {
    uint radiance_packed = 0u;
    if ((faces & (1u << uint(f))) != 0u) {
      float3 N = voxel_face_normal(f);
      /* On the face, where the surface is about. */
      float3 P = center + N * (0.5f * voxel_size);

      float3 direct = float3(0.0f);
      for (int l = 0; l < lights.game_lighting_buf.light_count; l++) {
        GameLightData light = lights.light_buf[l];
        if (light.diffuse_specular == 0u) {
          continue;
        }
        float3 L;
        float3 incoming = light_incoming(light, P, L);
        float cos_theta = dot(N, L);
        if (cos_theta <= 0.0f || all(equal(incoming, float3(0.0f)))) {
          continue;
        }
        if (light.shadow_index >= 0) {
          incoming *= lights.shadow_world(light, P, N);
        }
        direct += incoming * (cos_theta * M_1_PI * unpackHalf2x16(light.diffuse_specular).x);
      }

      float indirect_weight;
      float3 indirect = atlas.irradiance(ddgi, P, N, N, indirect_weight) * indirect_weight;

      radiance_packed = rgb9e5_encode(emission + albedo * (direct + indirect));
    }
    imageStore(srt.voxel_radiance_img,
               voxel_radiance_texel(c, voxel, f, voxel_res),
               uint4(radiance_packed));
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Trace
 *
 * Rays of the probes of the update list, one work group per probe.
 * \{ */

#define TRACE_GROUP_SIZE 64

struct Trace {
  [[storage(0, read)]] const uint (&ddgi_update_buf)[];
  [[storage(1, write)]] float4 (&ddgi_ray_buf)[];
  /* The world radiance, for the rays leaving the voxels. */
  [[sampler(SPHERE_PROBE_TEX_SLOT)]] samplerCubeArray probe_radiance_tx;
};

[[compute, local_size(TRACE_GROUP_SIZE)]]
void trace_main([[resource_table]] Trace &srt,
                [[resource_table]] const DDGIUniform &ddgi,
                [[resource_table]] const DDGIAtlas &atlas,
                [[resource_table]] const VoxelData &voxels,
                [[work_group_id]] const uint3 group_id,
                [[local_invocation_index]] const uint local_index)
{
  int entry = int(group_id.x);
  if (entry >= ddgi.ddgi_buf.update_count) {
    return;
  }
  uint update = srt.ddgi_update_buf[entry];
  int c;
  int3 storage = ddgi.probe_storage_from_linear(int(update & ~DDGI_UPDATE_RESET_FLAG), c);
  /* A probe reused for a new position starts from its grid position. */
  bool reset = (update & DDGI_UPDATE_RESET_FLAG) != 0u;
  float3 P = ddgi.probe_position(c, ddgi.probe_world_from_storage(c, storage)) +
             (reset ? float3(0.0f) : atlas.probe_offset(ddgi, c, storage));

  /* Rays leaving the voxels of the coarsest cascade are not followed further than its volume
   * is wide. */
  float t_max = float(reduce_max(ddgi.ddgi_buf.voxel_res)) *
                ddgi.voxel_size(DDGI_CASCADE_COUNT - 1);
  int ray_count = ddgi.ddgi_buf.ray_count;
  for (int r = int(local_index); r < ray_count; r += TRACE_GROUP_SIZE) {
    float3 dir = ddgi.ray_direction(r, ray_count);
    VoxelHit hit = voxels.trace(ddgi, c, P, dir, t_max);
    float4 result;
    if (!hit.hit) {
      float3 sky = textureLod(srt.probe_radiance_tx,
                              float4(dir, 0.0f),
                              ddgi.ddgi_buf.sky_roughness * WORLD_CUBE_LOD_MAX)
                       .rgb;
      result = float4(sky, 1e4f);
    }
    else if (hit.backface) {
      result = float4(0.0f, 0.0f, 0.0f, -0.2f * hit.t);
    }
    else {
      result = float4(hit.radiance, hit.t);
    }
    srt.ddgi_ray_buf[entry * ray_count + r] = result;
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Blend
 *
 * Blend of the rays of a probe into its octahedral maps: one work group per entry of the update
 * list, one thread per texel of the tile, border included.
 *
 * Irradiance: the cosine weighted average of the ray radiance around each texel direction,
 * irradiance / pi. The alpha disables the probes that saw the back of surfaces in too many
 * directions: they are inside the geometry.
 *
 * Visibility: the mean and mean square of the hit distances in a sharp lobe around each texel
 * direction, for the Chebyshev test of the sampling.
 *
 * Each new value is blended with the history (hysteresis), except for probes just reused for a
 * new position. The border texels then copy the texel across the edge of the octahedron.
 * \{ */

/* Interior texel a border texel repeats: the octahedron folds over its edges. */
int2 border_source(int2 t, int tile_res)
{
  const int last = tile_res;
  int2 s = t;
  bool on_x = (t.x == 0 || t.x == last + 1);
  bool on_y = (t.y == 0 || t.y == last + 1);
  if (on_x && on_y) {
    /* Corners: the opposite corner. */
    s = int2((t.x == 0) ? last : 1, (t.y == 0) ? last : 1);
  }
  else if (on_y) {
    s = int2(last + 1 - t.x, (t.y == 0) ? 1 : last);
  }
  else if (on_x) {
    s = int2((t.x == 0) ? 1 : last, last + 1 - t.y);
  }
  return s;
}

struct Blend {
  [[storage(0, read)]] const uint (&ddgi_update_buf)[];
  [[storage(1, read)]] const float4 (&ddgi_ray_buf)[];
  [[image(0, read_write, SFLOAT_16_16_16_16)]] image2D atlas_img;

  /* DDGI_RAY_MAX rays, one texel per thread (the visibility tiles are the largest). */
  [[shared]] float4 rays[256];
  [[shared]] float3 ray_dirs[256];
  [[shared]] float4 texels[(DDGI_VISIBILITY_RES + 2) * (DDGI_VISIBILITY_RES + 2)];

  /* The rays of an entry into the shared memory. */
  void load_rays(const DDGIUniform &ddgi, int entry, int local_index, int group_len)
  {
    int ray_count = ddgi.ddgi_buf.ray_count;
    for (int r = local_index; r < ray_count; r += group_len) {
      rays[r] = ddgi_ray_buf[entry * ray_count + r];
      ray_dirs[r] = ddgi.ray_direction(r, ray_count);
    }
  }

  /**
   * Relocation: the probe moves from its grid position, by at most 0.45 of the spacing per axis,
   * - out of a voxel holding a surface, to the neighbor voxel on the side the surface faces,
   * - through the closest surface it sees the back of, when it sees too many (it is inside),
   * - away from the closest surface when it is nearer than a voxel.
   * It traces from there the next time, so it settles over a few updates.
   */
  void probe_relocate(const DDGIUniform &ddgi,
                      const VoxelData &voxels,
                      int c,
                      int3 storage,
                      bool reset,
                      int ray_count)
  {
    int2 texel = ddgi.offset_texel(c, storage);
    float3 offset = reset ? float3(0.0f) : imageLoad(atlas_img, texel).xyz;
    float3 grid_P = ddgi.probe_position(c, ddgi.probe_world_from_storage(c, storage));
    /* The voxels of the probe's cascade. */
    float voxel_size = ddgi.voxel_size(c);
    float3 voxel_origin = ddgi.voxel_origin(c);
    int3 voxel_res = ddgi.ddgi_buf.voxel_res;

    int3 voxel = int3(floor((grid_P + offset - voxel_origin) / voxel_size));
    bool in_volume = all(greaterThanEqual(voxel, int3(0))) && all(lessThan(voxel, voxel_res));
    uint faces = in_volume ?
                     texelFetch(voxels.voxel_faces_tx, voxel_texel(c, voxel, voxel_res), 0).r :
                     0u;

    /* Of the neighbors on the sides the surfaces face, the nearest: a wall thinner than a voxel
     * faces both ways, and the probe belongs to the side it already is on. */
    bool moved = false;
    float best_distance = 1e10f;
    float3 P = grid_P + offset;
    float3 best_offset = offset;
    if (faces != 0u) {
      for (int f = 0; f < DDGI_FACE_COUNT; f++) {
        if ((faces & (1u << uint(f))) == 0u) {
          continue;
        }
        int3 neighbor = voxel + int3(voxel_face_normal(f));
        if (any(lessThan(neighbor, int3(0))) || any(greaterThanEqual(neighbor, voxel_res))) {
          continue;
        }
        if (texelFetch(voxels.voxel_faces_tx, voxel_texel(c, neighbor, voxel_res), 0).r == 0u) {
          float3 center = voxel_origin + (float3(neighbor) + 0.5f) * voxel_size;
          float dist = distance(center, P);
          if (dist < best_distance) {
            best_distance = dist;
            best_offset = center - grid_P;
            moved = true;
          }
        }
      }
    }
    offset = best_offset;

    if (!moved && !reset) {
      int backface_count = 0;
      float closest_back = 1e10f;
      float closest_front = 1e10f;
      int closest_back_ray = -1;
      int closest_front_ray = -1;
      for (int r = 0; r < ray_count; r++) {
        float d = rays[r].w;
        if (d < 0.0f) {
          backface_count++;
          /* Stored as -0.2 times the hit distance. */
          float t = -d * 5.0f;
          if (t < closest_back) {
            closest_back = t;
            closest_back_ray = r;
          }
        }
        else if (d < closest_front) {
          closest_front = d;
          closest_front_ray = r;
        }
      }
      if (float(backface_count) > 0.25f * float(ray_count) && closest_back_ray >= 0) {
        offset += ray_dirs[closest_back_ray] * (closest_back + 0.5f * voxel_size);
      }
      else if (closest_front < voxel_size && closest_front_ray >= 0) {
        offset -= ray_dirs[closest_front_ray] * (voxel_size - closest_front);
      }
    }

    float limit = 0.45f * ddgi.spacing(c);
    offset = clamp(offset, float3(-limit), float3(limit));
    imageStore(atlas_img, texel, float4(offset, 0.0f));
  }

  /* New irradiance of the texel of direction dir. */
  float4 blend_irradiance(const DDGIUniform &ddgi, float3 dir, float4 previous, bool reset) const
  {
    int ray_count = ddgi.ddgi_buf.ray_count;
    float hysteresis = reset ? 0.0f : ddgi.ddgi_buf.hysteresis;
    float3 sum = float3(0.0f);
    float weight_sum = 0.0f;
    int backface_count = 0;
    for (int r = 0; r < ray_count; r++) {
      if (rays[r].w < 0.0f) {
        backface_count++;
        continue;
      }
      float w = max(0.0f, dot(dir, ray_dirs[r]));
      sum += w * rays[r].rgb;
      weight_sum += w;
    }
    float3 value = (weight_sum > 1e-6f) ? sum / weight_sum : float3(0.0f);
    /* A sudden change (a light turned on or off) takes over faster than the hysteresis would
     * let it, so that it does not trail for seconds. */
    float change = reduce_max(abs(value - previous.rgb)) /
                   max(reduce_max(max(value, previous.rgb)), 1e-3f);
    if (change > 0.5f) {
      hysteresis *= 0.75f;
    }
    float probe_enabled = (float(backface_count) < 0.25f * float(ray_count)) ? 1.0f : 0.0f;
    return float4(mix(value, previous.rgb, hysteresis), probe_enabled);
  }

  /* New visibility moments of the texel of direction dir. */
  float4 blend_visibility(
      const DDGIUniform &ddgi, int c, float3 dir, float4 previous, bool reset) const
  {
    int ray_count = ddgi.ddgi_buf.ray_count;
    float hysteresis = reset ? 0.0f : ddgi.ddgi_buf.hysteresis;
    float2 sum = float2(0.0f);
    float weight_sum = 0.0f;
    for (int r = 0; r < ray_count; r++) {
      /* The lobe is sharp: beyond 26 degrees (cos 0.9) a ray weighs under 0.5% of one along
       * the texel direction. Most rays stop here, before the power and the ray read. */
      float cos_theta = dot(dir, ray_dirs[r]);
      if (cos_theta < 0.9f) {
        continue;
      }
      float w = pow(cos_theta, 50.0f);
      float d = min(abs(rays[r].w), ddgi.ddgi_buf.cascade_params[c].z);
      sum += w * float2(d, d * d);
      weight_sum += w;
    }
    float2 value = (weight_sum > 1e-6f) ? sum / weight_sum : previous.xy;
    return float4(mix(value, previous.xy, hysteresis), 0.0f, 0.0f);
  }

  /* Blend of one texel of a tile, then the border from the interior. */
  void blend_tile(const DDGIUniform &ddgi, int c, int3 storage, bool reset, int2 t, int tile_res)
  {
    const int tile_size = tile_res + 2;
    int2 texel = ddgi.tile_origin(c, storage, tile_res) + t;
    bool interior = all(greaterThanEqual(t, int2(1))) && all(lessThanEqual(t, int2(tile_res)));

    if (interior) {
      float2 oct = (float2(t - 1) + 0.5f) / float(tile_res) * 2.0f - 1.0f;
      float3 dir = ddgi_octahedral_decode(oct);
      float4 previous = imageLoad(atlas_img, texel);
      float4 result = (tile_res == DDGI_VISIBILITY_RES) ?
                          blend_visibility(ddgi, c, dir, previous, reset) :
                          blend_irradiance(ddgi, dir, previous, reset);
      texels[t.y * tile_size + t.x] = result;
      imageStore(atlas_img, texel, result);
    }
    barrier();

    if (!interior) {
      int2 s = border_source(t, tile_res);
      imageStore(atlas_img, texel, texels[s.y * tile_size + s.x]);
    }
  }
};

/* DDGI_IRRADIANCE_RES + 2: one thread per texel of a tile, border included. */
[[compute, local_size(8, 8)]]
void blend_irradiance_main([[resource_table]] Blend &srt,
                           [[resource_table]] const DDGIUniform &ddgi,
                           /* The relocation of the probes. */
                           [[resource_table]] const VoxelData &voxels,
                           [[work_group_id]] const uint3 group_id,
                           [[local_invocation_id]] const uint3 local_id,
                           [[local_invocation_index]] const uint local_index)
{
  int entry = int(group_id.x);
  if (entry >= ddgi.ddgi_buf.update_count) {
    return;
  }
  uint update = srt.ddgi_update_buf[entry];
  bool reset = (update & DDGI_UPDATE_RESET_FLAG) != 0u;
  int c;
  int3 storage = ddgi.probe_storage_from_linear(int(update & ~DDGI_UPDATE_RESET_FLAG), c);

  srt.load_rays(ddgi, entry, int(local_index), 8 * 8);
  barrier();
  if (local_index == 0u) {
    srt.probe_relocate(ddgi, voxels, c, storage, reset, ddgi.ddgi_buf.ray_count);
  }
  srt.blend_tile(ddgi, c, storage, reset, int2(local_id.xy), DDGI_IRRADIANCE_RES);
}

/* DDGI_VISIBILITY_RES + 2. */
[[compute, local_size(16, 16)]]
void blend_visibility_main([[resource_table]] Blend &srt,
                           [[resource_table]] const DDGIUniform &ddgi,
                           [[work_group_id]] const uint3 group_id,
                           [[local_invocation_id]] const uint3 local_id,
                           [[local_invocation_index]] const uint local_index)
{
  int entry = int(group_id.x);
  if (entry >= ddgi.ddgi_buf.update_count) {
    return;
  }
  uint update = srt.ddgi_update_buf[entry];
  bool reset = (update & DDGI_UPDATE_RESET_FLAG) != 0u;
  int c;
  int probe_index = int(update & ~DDGI_UPDATE_RESET_FLAG);
  int3 storage = ddgi.probe_storage_from_linear(probe_index, c);
  /* Half of the probes per update, alternating, unless reset. */
  if (!reset && ddgi.ddgi_buf.visibility_phase >= 0 &&
      (probe_index & 1) != ddgi.ddgi_buf.visibility_phase)
  {
    return;
  }

  srt.load_rays(ddgi, entry, int(local_index), 16 * 16);
  barrier();
  srt.blend_tile(ddgi, c, storage, reset, int2(local_id.xy), DDGI_VISIBILITY_RES);
}

/** \} */

}  // namespace eevee_game::ddgi

PipelineCompute eevee_game_ddgi_clear(eevee_game::ddgi::clear_main);
PipelineCompute eevee_game_ddgi_inject(eevee_game::ddgi::inject_main);
PipelineCompute eevee_game_ddgi_trace(eevee_game::ddgi::trace_main);
PipelineCompute eevee_game_ddgi_blend_irradiance(eevee_game::ddgi::blend_irradiance_main);
PipelineCompute eevee_game_ddgi_blend_visibility(eevee_game::ddgi::blend_visibility_main);
