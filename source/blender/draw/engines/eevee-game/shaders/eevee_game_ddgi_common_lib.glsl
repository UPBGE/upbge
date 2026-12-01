/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Dynamic diffuse global illumination: placement of the probes and layout of their maps.
 *
 * A probe of world grid index w sits at w * probe_spacing. The grid holds the indices
 * [grid_offset, grid_offset + grid_size), each stored at w modulo grid_size: when the grid
 * scrolls, the probes leaving it keep their storage for the ones entering it.
 *
 * Each probe owns one tile of each atlas, laid out (x + z * grid_size.x, y): an octahedral map
 * with a one texel border that repeats the opposite edge, so that bilinear filtering never
 * reads a neighbor tile.
 */

#include "infos/eevee_game_infos.hh"

SHADER_LIBRARY_CREATE_INFO(eevee_game_ddgi_uniform)

#include "gpu_shader_math_constants_lib.glsl"
#include "gpu_shader_math_vector_reduce_lib.glsl"
#include "gpu_shader_utildefines_lib.glsl"

/* Non-negative remainder, for indices on either side of the world origin. */
int3 ddgi_mod(int3 a, int3 b)
{
  int3 r = a % b;
  return r + b * int3(lessThan(r, int3(0)));
}

int3 ddgi_probe_storage_from_world(int3 world_index)
{
  return ddgi_mod(world_index, ddgi_buf.grid_size);
}

int3 ddgi_probe_world_from_storage(int3 storage)
{
  return ddgi_buf.grid_offset + ddgi_mod(storage - ddgi_buf.grid_offset, ddgi_buf.grid_size);
}

int3 ddgi_probe_storage_from_linear(int index)
{
  int3 size = ddgi_buf.grid_size;
  return int3(index % size.x, (index / size.x) % size.y, index / (size.x * size.y));
}

float3 ddgi_probe_position(int3 world_index)
{
  return float3(world_index) * ddgi_buf.probe_spacing;
}

/* Octahedral mapping of the unit sphere to [-1, 1]^2. */
float2 ddgi_sign_not_zero(float2 v)
{
  return float2((v.x >= 0.0f) ? 1.0f : -1.0f, (v.y >= 0.0f) ? 1.0f : -1.0f);
}

float2 ddgi_octahedral_encode(float3 n)
{
  n /= abs(n.x) + abs(n.y) + abs(n.z);
  float2 uv = n.xy;
  if (n.z < 0.0f) {
    uv = (1.0f - abs(n.yx)) * ddgi_sign_not_zero(n.xy);
  }
  return uv;
}

float3 ddgi_octahedral_decode(float2 uv)
{
  float3 n = float3(uv, 1.0f - abs(uv.x) - abs(uv.y));
  if (n.z < 0.0f) {
    n.xy = (1.0f - abs(n.yx)) * ddgi_sign_not_zero(n.xy);
  }
  return normalize(n);
}

/* First texel of the tile of a probe, border included. tile_res: interior texels per side, which
 * also tells the irradiance map from the visibility map. */
int2 ddgi_tile_origin(int3 storage, int tile_res)
{
  int2 origin = int2(storage.x + storage.z * ddgi_buf.grid_size.x, storage.y) * (tile_res + 2);
  if (tile_res == DDGI_VISIBILITY_RES) {
    origin.y += ddgi_buf.visibility_atlas_row;
  }
  return origin;
}

/* Texel of the offset of a probe from its grid position. */
int2 ddgi_offset_texel(int3 storage)
{
  return int2(storage.x + storage.z * ddgi_buf.grid_size.x, storage.y + ddgi_buf.offset_atlas_row);
}

/* Atlas UV of direction `dir` in the tile of a probe. */
float2 ddgi_atlas_uv(int3 storage, float3 dir, int tile_res, float2 atlas_size)
{
  float2 texel = float2(ddgi_tile_origin(storage, tile_res) + 1) +
                 (ddgi_octahedral_encode(dir) * 0.5f + 0.5f) * float(tile_res);
  return texel / atlas_size;
}

/* Direction of ray `i` of `count`: a spherical Fibonacci set, rotated every frame. */
float3 ddgi_ray_direction(int i, int count)
{
  const float golden_ratio_minus_one = 0.618033988749f;
  float phi = 2.0f * M_PI * fract(float(i) * golden_ratio_minus_one);
  float cos_theta = 1.0f - (2.0f * float(i) + 1.0f) / float(count);
  float sin_theta = sqrt(saturate(1.0f - cos_theta * cos_theta));
  float3 dir = float3(cos(phi) * sin_theta, sin(phi) * sin_theta, cos_theta);
  return normalize((ddgi_buf.ray_rotation * float4(dir, 0.0f)).xyz);
}
