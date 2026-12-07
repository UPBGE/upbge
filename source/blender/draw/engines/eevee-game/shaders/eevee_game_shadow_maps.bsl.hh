/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Shadow map passes: the EVSM moments of the sun cascades and of the local lights' faces, the
 * cross bilateral filter of the soft sun shadow mask, and the GPU refit of the deforming meshes'
 * BVHs (eevee_game_shadow_bvh.hh): triangles, then nodes.
 */

#include "eevee_game_shader_shared.hh"
#include "gpu_shader_compat.hh"

namespace eevee_game::shadow_maps {

/* -------------------------------------------------------------------- */
/** \name EVSM moments
 * \{ */

/* EVSM moments of the sun cascades (bottom row of the static atlas). */
struct Moments {
  [[sampler(0)]] sampler2DDepth atlas_depth_tx;
  [[image(0, write, SFLOAT_32_32)]] image2D moments_img;
  [[push_constant]] const float evsm_exponent;
};

[[compute, local_size(8, 8)]]
void moments_main([[resource_table]] Moments &srt, [[global_invocation_id]] const uint3 global_id)
{
  const int2 px = int2(global_id.xy);
  if (any(greaterThanEqual(px, imageSize(srt.moments_img)))) {
    return;
  }
  float d = 1.0f - texelFetch(srt.atlas_depth_tx, px, 0).r;
  float w = exp(srt.evsm_exponent * d);
  imageStore(srt.moments_img, px, float4(w, w * w, 0.0f, 0.0f));
}

/* EVSM moments of the local lights' faces in one atlas, half resolution. One Z slice per tile. */
struct LocalMoments {
  [[sampler(0)]] sampler2DDepth atlas_depth_tx;
  [[storage(0, read)]] const GameShadowTileData (&shadow_tile_buf)[];
  [[image(0, write, SFLOAT_32_32)]] image2D moments_img;
  [[push_constant]] const int atlas_id;
  [[push_constant]] const float evsm_exponent;
};

[[compute, local_size(8, 8)]]
void local_moments_main([[resource_table]] LocalMoments &srt,
                        [[global_invocation_id]] const uint3 global_id)
{
  GameShadowTileData tile = srt.shadow_tile_buf[global_id.z];
  if (tile.atlas != srt.atlas_id || tile.view_proj[3][3] == 1.0f) {
    return;
  }
  const int2 msize = imageSize(srt.moments_img);
  /* Faces are a multiple of 32 or 64 atlas texels at aligned origins: whole moments texels. */
  int2 origin = int2(round(tile.atlas_rect.xy * float2(msize)));
  int2 size = int2(round(tile.atlas_rect.zw * float2(msize)));
  if (any(greaterThanEqual(int2(global_id.xy), size))) {
    return;
  }
  int2 px = origin + int2(global_id.xy);
  if (any(greaterThanEqual(px, msize))) {
    return;
  }

  /* Depth terms of the face projection (see shadow_tile_sample_soft): ndc z = -A + B / t, t the
   * distance along the face axis; the far plane is at ndc z = 1. The rows also give the rays:
   * the light to the texel at NDC (x, y) is x ray_x + y ray_y + F, |ray_x| = tan(half fov). */
  float4x4 vp = tile.view_proj;
  float3 r0 = float3(vp[0][0], vp[1][0], vp[2][0]);
  float3 r1 = float3(vp[0][1], vp[1][1], vp[2][1]);
  float4 r2 = float4(vp[0][2], vp[1][2], vp[2][2], vp[3][2]);
  float4 r3 = float4(vp[0][3], vp[1][3], vp[2][3], vp[3][3]);
  float A = -dot(r2.xyz, r3.xyz);
  float B = r2.w + A * r3.w;
  float2 tan2 = float2(1.0f / dot(r0, r0), 1.0f / dot(r1, r1));
  /* Radial distance over the face corner's (far plane times the corner ray's length): the same
   * scale for the six faces of a cube, the moments agree across its edges. */
  float inv_norm = (A + 1.0f) / (B * sqrt(1.0f + tan2.x + tan2.y));

  /* Atlas texels per moments texel: 1, 2 or 4 (the variance resolution option). */
  const int2 asize = textureSize(srt.atlas_depth_tx, 0);
  const int ratio = max(asize.x / msize.x, 1);
  float2 m = float2(0.0f);
  for (int y = 0; y < ratio; y++) {
    for (int x = 0; x < ratio; x++) {
      int2 apx = px * ratio + int2(x, y);
      float stored = texelFetch(srt.atlas_depth_tx, apx, 0).r;
      float t = B / ((1.0f - 2.0f * stored) + A);
      float2 ndc = ((float2(apx) + 0.5f) / float2(asize) - tile.atlas_rect.xy) /
                       tile.atlas_rect.zw * 2.0f -
                   1.0f;
      float radial = t * sqrt(1.0f + dot(ndc * ndc, tan2));
      float d = clamp(radial * inv_norm, 0.0f, 1.0f);
      float w = exp(srt.evsm_exponent * d);
      m += float2(w, w * w);
    }
  }
  imageStore(srt.moments_img, px, float4(m / float(ratio * ratio), 0.0f, 0.0f));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Denoise
 * \{ */

/* 5x5 cross bilateral filter of the soft sun shadow mask (shadow, view depth). */
struct Denoise {
  [[sampler(0)]] sampler2D shadow_raw_tx;
  [[image(0, write, SFLOAT_16)]] image2D shadow_mask_img;
  /* 0: copy (fixed PCF, nothing to denoise). */
  [[push_constant]] const int use_filter;
};

[[compute, local_size(8, 8)]]
void denoise_main([[resource_table]] Denoise &srt, [[global_invocation_id]] const uint3 global_id)
{
  const int2 px = int2(global_id.xy);
  const int2 res = imageSize(srt.shadow_mask_img);
  if (any(greaterThanEqual(px, res))) {
    return;
  }

  float2 center = texelFetch(srt.shadow_raw_tx, px, 0).rg;
  if (center.g <= 0.0f || srt.use_filter == 0) {
    imageStore(srt.shadow_mask_img, px, float4(center.r));
    return;
  }

  /* Relative depth tolerance: a surface seen at a grazing angle changes depth by a few percent
   * per pixel at most at the distances the shadows cover. */
  float inv_tolerance = 1.0f / (0.02f * center.g);
  float sum = 0.0f;
  float weight = 0.0f;
  float lo = 1.0f, hi = 0.0f;
  for (int y = -2; y <= 2; y++) {
    for (int x = -2; x <= 2; x++) {
      int2 p = clamp(px + int2(x, y), int2(0), res - 1);
      float2 s = texelFetch(srt.shadow_raw_tx, p, 0).rg;
      float w = max(0.0f, 1.0f - abs(s.g - center.g) * inv_tolerance);
      /* Spatial falloff: the outer ring counts half. */
      w *= (abs(x) == 2 || abs(y) == 2) ? 0.5f : 1.0f;
      sum += s.r * w;
      weight += w;
      lo = min(lo, s.r);
      hi = max(hi, s.r);
    }
  }
  float result = (hi - lo < 1e-3f) ? center.r : sum / max(weight, 1e-6f);
  imageStore(srt.shadow_mask_img, px, float4(result));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name BVH refit
 * \{ */

struct RefitTris {
  [[storage(0, read)]] const float4 (&refit_pos_buf)[];
  [[storage(1, read)]] const uint4 (&refit_index_buf)[];
  [[storage(2, write)]] float4 (&refit_tri_buf)[];
  [[push_constant]] const int tri_total;
};

[[compute, local_size(64)]]
void refit_tris_main([[resource_table]] RefitTris &srt,
                     [[global_invocation_id]] const uint3 global_id)
{
  uint i = global_id.x;
  if (i >= uint(srt.tri_total)) {
    return;
  }
  uint4 v = srt.refit_index_buf[i];
  float3 v0 = srt.refit_pos_buf[v.x].xyz;
  float3 v1 = srt.refit_pos_buf[v.y].xyz;
  float3 v2 = srt.refit_pos_buf[v.z].xyz;
  srt.refit_tri_buf[i * 3u] = float4(v0, 0.0f);
  srt.refit_tri_buf[i * 3u + 1u] = float4(v1 - v0, 0.0f);
  srt.refit_tri_buf[i * 3u + 2u] = float4(v2 - v0, 0.0f);
}

struct RefitCopy {
  [[storage(0, read)]] const float4 (&copy_src_buf)[];
  [[storage(1, write)]] float4 (&refit_pos_buf)[];
  [[storage(2, read)]] const int (&refit_corner_buf)[];
  [[push_constant]] const int2 copy_range;
};

[[compute, local_size(64)]]
void refit_copy_main([[resource_table]] RefitCopy &srt,
                     [[global_invocation_id]] const uint3 global_id)
{
  uint i = global_id.x;
  if (i >= uint(srt.copy_range.y)) {
    return;
  }
  const uint vert = uint(srt.copy_range.x) + i;
  const int corner = srt.refit_corner_buf[vert];
  /* A loose vertex is in no triangle. */
  if (corner < 0) {
    return;
  }
  srt.refit_pos_buf[vert] = float4(srt.copy_src_buf[corner].xyz, 0.0f);
}

struct RefitNodes {
  [[storage(0, read)]] const uint4 (&refit_level_buf)[];
  [[storage(1, read)]] const float4 (&refit_tri_buf)[];
  [[storage(2, read_write)]] float4 (&refit_node_buf)[];
  [[push_constant]] const int2 level_range;
};

[[compute, local_size(64)]]
void refit_nodes_main([[resource_table]] RefitNodes &srt,
                      [[global_invocation_id]] const uint3 global_id)
{
  uint i = global_id.x;
  if (i >= uint(srt.level_range.y)) {
    return;
  }
  uint4 entry = srt.refit_level_buf[uint(srt.level_range.x) + i];
  uint n = entry.x * 4u;
  for (uint side = 0u; side < 2u; side++) {
    uint ref = floatBitsToUint(srt.refit_node_buf[n + side].w);
    float3 bmin = float3(1e30f);
    float3 bmax = float3(-1e30f);
    if ((ref & 0x80000000u) != 0u) {
      uint count = (ref >> 24u) & 127u;
      if (count == 0u) {
        /* The empty leaf next to a lone root leaf. */
        continue;
      }
      uint first = (ref & 0xFFFFFFu) + entry.z;
      for (uint j = 0u; j < count; j++) {
        uint t = (first + j) * 3u;
        float3 v0 = srt.refit_tri_buf[t].xyz;
        float3 v1 = v0 + srt.refit_tri_buf[t + 1u].xyz;
        float3 v2 = v0 + srt.refit_tri_buf[t + 2u].xyz;
        bmin = min(bmin, min(v0, min(v1, v2)));
        bmax = max(bmax, max(v0, max(v1, v2)));
      }
    }
    else {
      uint c = (ref + entry.y) * 4u;
      bmin = min(srt.refit_node_buf[c].xyz, srt.refit_node_buf[c + 2u].xyz);
      bmax = max(srt.refit_node_buf[c + 1u].xyz, srt.refit_node_buf[c + 3u].xyz);
    }
    /* Left box in rows 0 / 1, right box in rows 2 / 3; w holds the references. */
    uint row = n + side * 2u;
    srt.refit_node_buf[row] = float4(bmin, srt.refit_node_buf[row].w);
    srt.refit_node_buf[row + 1u] = float4(bmax, srt.refit_node_buf[row + 1u].w);
  }
}

/** \} */

}  // namespace eevee_game::shadow_maps

PipelineCompute eevee_game_shadow_moments_compute(eevee_game::shadow_maps::moments_main);
PipelineCompute eevee_game_shadow_local_moments_compute(
    eevee_game::shadow_maps::local_moments_main);
PipelineCompute eevee_game_shadow_denoise_compute(eevee_game::shadow_maps::denoise_main);
PipelineCompute eevee_game_shadow_bvh_refit_tris(eevee_game::shadow_maps::refit_tris_main);
PipelineCompute eevee_game_shadow_bvh_refit_copy(eevee_game::shadow_maps::refit_copy_main);
PipelineCompute eevee_game_shadow_bvh_refit_nodes(eevee_game::shadow_maps::refit_nodes_main);
