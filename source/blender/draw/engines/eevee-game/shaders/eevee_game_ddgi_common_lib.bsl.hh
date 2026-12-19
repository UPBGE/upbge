/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Dynamic diffuse global illumination: placement of the probes and layout of their maps.
 *
 * DDGI_CASCADE_COUNT nested grids, cascade c with spacing cascade_params[c].x (twice the
 * previous one). A probe of world grid index w in cascade c sits at w * spacing. Each cascade
 * holds the indices [grid_offset[c], grid_offset[c] + grid_size), each stored at w modulo
 * grid_size: when the grid scrolls, the probes leaving it keep their storage for the ones
 * entering it.
 *
 * Each probe owns one tile of each atlas, laid out (x + z * grid_size.x, y + c * grid_size.y):
 * an octahedral map with a one texel border that repeats the opposite edge, so that bilinear
 * filtering never reads a neighbor tile.
 */

#include "eevee_game_shader_defines.hh"
#include "eevee_game_shader_shared.hh"
#include "gpu_shader_compat.hh"
#include "gpu_shader_math_base.bsl.hh"
#include "gpu_shader_math_constants.bsl.hh"
#include "gpu_shader_math_vector_reduce.bsl.hh"

namespace eevee_game {

/* Non-negative remainder, for indices on either side of the world origin. */
int3 ddgi_mod(int3 a, int3 b)
{
  int3 r = a % b;
  return r + b * int3(lessThan(r, int3(0)));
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

/* The placement of the probes (DDGIModule). A storage buffer slot neither the draw manager nor
 * EEVEE's surface interface uses (see GAME_DDGI_BUF_SLOT). */
struct DDGIUniform {
  [[storage(13, read)]] const GameDDGIData &ddgi_buf;

  float spacing(int c) const
  {
    return ddgi_buf.cascade_params[c].x;
  }

  float voxel_size(int c) const
  {
    return ddgi_buf.cascade_params[c].y;
  }

  int3 grid_offset(int c) const
  {
    return ddgi_buf.grid_offset[c].xyz;
  }

  float3 voxel_origin(int c) const
  {
    return ddgi_buf.voxel_origin[c].xyz;
  }

  int3 probe_storage_from_world(int3 world_index) const
  {
    return ddgi_mod(world_index, ddgi_buf.grid_size);
  }

  int3 probe_world_from_storage(int c, int3 storage) const
  {
    return grid_offset(c) + ddgi_mod(storage - grid_offset(c), ddgi_buf.grid_size);
  }

  /* Cascade and storage of linear probe index `index`. */
  int3 probe_storage_from_linear(int index, int &cascade) const
  {
    int3 size = ddgi_buf.grid_size;
    int count = size.x * size.y * size.z;
    cascade = index / count;
    index -= cascade * count;
    return int3(index % size.x, (index / size.x) % size.y, index / (size.x * size.y));
  }

  float3 probe_position(int c, int3 world_index) const
  {
    return float3(world_index) * spacing(c);
  }

  /* Tile (x + z * size.x, y + c * size.y) of a probe. */
  int2 tile(int c, int3 storage) const
  {
    return int2(storage.x + storage.z * ddgi_buf.grid_size.x,
                storage.y + c * ddgi_buf.grid_size.y);
  }

  /* First texel of the tile of a probe, border included. tile_res: interior texels per side,
   * which also tells the irradiance map from the visibility map. */
  int2 tile_origin(int c, int3 storage, int tile_res) const
  {
    int2 origin = tile(c, storage) * (tile_res + 2);
    if (tile_res == DDGI_VISIBILITY_RES) {
      origin.y += ddgi_buf.visibility_atlas_row;
    }
    return origin;
  }

  /* Texel of the offset of a probe from its grid position. */
  int2 offset_texel(int c, int3 storage) const
  {
    return tile(c, storage) + int2(0, ddgi_buf.offset_atlas_row);
  }

  /* Atlas UV of direction `dir` in the tile of a probe. */
  float2 atlas_uv(int c, int3 storage, float3 dir, int tile_res, float2 atlas_size) const
  {
    float2 texel = float2(tile_origin(c, storage, tile_res) + 1) +
                   (ddgi_octahedral_encode(dir) * 0.5f + 0.5f) * float(tile_res);
    return texel / atlas_size;
  }

  /* Direction of ray `i` of `count`: a spherical Fibonacci set, rotated every frame. */
  float3 ray_direction(int i, int count) const
  {
    const float golden_ratio_minus_one = 0.618033988749f;
    float phi = 2.0f * M_PI * fract(float(i) * golden_ratio_minus_one);
    float cos_theta = 1.0f - (2.0f * float(i) + 1.0f) / float(count);
    float sin_theta = sqrt(saturate(1.0f - cos_theta * cos_theta));
    float3 dir = float3(cos(phi) * sin_theta, sin(phi) * sin_theta, cos_theta);
    return normalize((ddgi_buf.ray_rotation * float4(dir, 0.0f)).xyz);
  }
};

}  // namespace eevee_game
