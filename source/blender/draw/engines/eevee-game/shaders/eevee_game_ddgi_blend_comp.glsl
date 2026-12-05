/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Blend of the rays of a probe into its octahedral maps: one work group per entry of the
 * update list, one thread per texel of the tile, border included.
 *
 * Irradiance: the cosine weighted average of the ray radiance around each texel direction,
 * irradiance / pi. The alpha disables the probes that saw the back of surfaces in too many
 * directions: they are inside the geometry.
 *
 * Visibility (DDGI_BLEND_VISIBILITY): the mean and mean square of the hit distances in a sharp
 * lobe around each texel direction, for the Chebyshev test of the sampling.
 *
 * Each new value is blended with the history (hysteresis), except for probes just reused for a
 * new position. The border texels then copy the texel across the edge of the octahedron.
 */

#include "infos/eevee_game_infos.hh"

#ifdef DDGI_BLEND_VISIBILITY
COMPUTE_SHADER_CREATE_INFO(eevee_game_ddgi_blend_visibility)
#  define TILE_RES DDGI_VISIBILITY_RES
#else
COMPUTE_SHADER_CREATE_INFO(eevee_game_ddgi_blend_irradiance)
#  define TILE_RES DDGI_IRRADIANCE_RES
#endif

#include "eevee_game_ddgi_common_lib.glsl"
#ifndef DDGI_BLEND_VISIBILITY
#  include "eevee_game_voxel_lib.glsl"
#endif

#define TILE_SIZE (TILE_RES + 2)

/* Shared variables are declared before the defines: DDGI_RAY_MAX rays, one texel per thread. */
shared float4 rays[256];
shared float3 ray_dirs[256];
shared float4 texels[gl_WorkGroupSize.x * gl_WorkGroupSize.y];

/* Interior texel a border texel repeats: the octahedron folds over its edges. */
int2 border_source(int2 t)
{
  const int last = TILE_RES;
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

#ifndef DDGI_BLEND_VISIBILITY
/**
 * Relocation: the probe moves from its grid position, by at most 0.45 of the spacing per axis,
 * - out of a voxel holding a surface, to the neighbor voxel on the side the surface faces,
 * - through the closest surface it sees the back of, when it sees too many (it is inside),
 * - away from the closest surface when it is nearer than a voxel.
 * It traces from there the next time, so it settles over a few updates.
 */
void probe_relocate(int c, int3 storage, bool reset, int ray_count)
{
  int2 texel = ddgi_offset_texel(c, storage);
  float3 offset = reset ? float3(0.0f) : imageLoad(atlas_img, texel).xyz;
  float3 grid_P = ddgi_probe_position(c, ddgi_probe_world_from_storage(c, storage));
  /* The voxels of the probe's cascade. */
  float voxel_size = ddgi_voxel_size(c);
  float3 voxel_origin = ddgi_voxel_origin(c);
  int3 voxel_res = ddgi_buf.voxel_res;

  int3 voxel = int3(floor((grid_P + offset - voxel_origin) / voxel_size));
  bool in_volume = all(greaterThanEqual(voxel, int3(0))) && all(lessThan(voxel, voxel_res));
  uint faces = in_volume ? texelFetch(voxel_faces_tx, voxel_texel(c, voxel, voxel_res), 0).r :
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
      if (texelFetch(voxel_faces_tx, voxel_texel(c, neighbor, voxel_res), 0).r == 0u) {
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

  float limit = 0.45f * ddgi_spacing(c);
  offset = clamp(offset, float3(-limit), float3(limit));
  imageStore(atlas_img, texel, float4(offset, 0.0f));
}
#endif

void main()
{
  int entry = int(gl_WorkGroupID.x);
  if (entry >= ddgi_buf.update_count) {
    return;
  }
  uint update = ddgi_update_buf[entry];
  bool reset = (update & DDGI_UPDATE_RESET_FLAG) != 0u;
  int c;
  int probe_index = int(update & ~DDGI_UPDATE_RESET_FLAG);
  int3 storage = ddgi_probe_storage_from_linear(probe_index, c);
  int ray_count = ddgi_buf.ray_count;
#ifdef DDGI_BLEND_VISIBILITY
  if (!reset && ddgi_buf.visibility_phase >= 0 &&
      (probe_index & 1) != ddgi_buf.visibility_phase)
  {
    return;
  }
#endif

  int local_index = int(gl_LocalInvocationIndex);
  for (int r = local_index; r < ray_count; r += TILE_SIZE * TILE_SIZE) {
    rays[r] = ddgi_ray_buf[entry * ray_count + r];
    ray_dirs[r] = ddgi_ray_direction(r, ray_count);
  }
  barrier();

#ifndef DDGI_BLEND_VISIBILITY
  if (local_index == 0) {
    probe_relocate(c, storage, reset, ray_count);
  }
#endif

  int2 t = int2(gl_LocalInvocationID.xy);
  int2 texel = ddgi_tile_origin(c, storage, TILE_RES) + t;
  bool interior = all(greaterThanEqual(t, int2(1))) && all(lessThanEqual(t, int2(TILE_RES)));

  if (interior) {
    float2 oct = (float2(t - 1) + 0.5f) / float(TILE_RES) * 2.0f - 1.0f;
    float3 dir = ddgi_octahedral_decode(oct);
    float4 previous = imageLoad(atlas_img, texel);
    float hysteresis = reset ? 0.0f : ddgi_buf.hysteresis;

#ifdef DDGI_BLEND_VISIBILITY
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
      float d = min(abs(rays[r].w), ddgi_buf.cascade_params[c].z);
      sum += w * float2(d, d * d);
      weight_sum += w;
    }
    float2 value = (weight_sum > 1e-6f) ? sum / weight_sum : previous.xy;
    float4 result = float4(mix(value, previous.xy, hysteresis), 0.0f, 0.0f);
#else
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
    float4 result = float4(mix(value, previous.rgb, hysteresis), probe_enabled);
#endif
    texels[t.y * TILE_SIZE + t.x] = result;
    imageStore(atlas_img, texel, result);
  }
  barrier();

  if (!interior) {
    int2 s = border_source(t);
    imageStore(atlas_img, texel, texels[s.y * TILE_SIZE + s.x]);
  }
}
