/* SPDX-FileCopyrightText: 2026 UPBGE Developers
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Patch radiosity GI (RadiosityModule): indirect diffuse irradiance of the baked static surfaces
 * through a hash of their position, and of anything else through a probe volume (sparse fine
 * bricks around the geometry over a dense coarse grid covering the whole volume).
 *
 * Resources (Radiosity):
 *   gi_volume_tx   RGBA16F 3D, linear. Along Z: the brick atlas of R, G, B (atlas_bricks * 4
 *                  texels each), then the coarse grid of R, G, B (brick_grid + 1 texels each).
 *                  Every texel holds pre-convolved L1 irradiance E(n) = A0 + dot(A1, n).
 *   gi_data_buf    uint[]: header (32 words, below), brick indirection from word 32
 *                  ([faces:6 | slot:26] or 0xFFFFFFFF per brick), patch hash from word 15 of the
 *                  header (key lo, key hi, patch index, 0 per slot).
 *   gi_patch_buf   uint[]: packHalf2x16 (r, g), (b, 0) per patch: indirect irradiance arriving
 *                  at the patch (bounces and sky, no direct light).
 *
 * Header words: 0 enabled, 1-3 grid origin (float bits), 4 probe spacing, 5-7 brick grid,
 * 8-10 bricks per atlas axis, 11 inv_cell, 12 inv_plane, 13 hash slot mask, 14 longest hash run,
 * 15 hash offset, 16 atlas Z per channel, 17 first coarse Z, 18 coarse Z per channel.
 *
 * A brick stores 4^3 probes covering 3 cells and shares its boundary planes with its neighbors,
 * so hardware trilinear filtering inside one brick is exact. Coarse texel k sits on fine probe
 * 3k, so both levels agree where they overlap.
 */

#include "gpu_shader_compat.hh"

namespace eevee_game {

#define GI_HEADER_WORDS 32u
/* Fade width from fine to coarse, in fine cells. */
#define GI_FADE_CELLS 1.5f

/* The probe volume in EEVEE's object id slot, the static data (header, bricks, patch hash) and
 * the patch irradiance in EEVEE's cryptomatte storage slot and one above the draw manager's.
 * None is used by the game passes, the material textures of the forward surfaces are moved off
 * the sampler slot (see ShaderModule). */
struct Radiosity {
  [[sampler(12)]] sampler3D gi_volume_tx;
  [[storage(12, read)]] const uint (&gi_data_buf)[];
  [[storage(7, read)]] const uint (&gi_patch_buf)[];

  bool gi_radiosity_enabled() const
  {
    return gi_data_buf[0] != 0u;
  }

  float gi_header_float(int i) const
  {
    return uintBitsToFloat(gi_data_buf[i]);
  }

  int3 gi_header_int3(int i) const
  {
    return int3(gi_data_buf[i], gi_data_buf[i + 1], gi_data_buf[i + 2]);
  }

  /* E(n) of the three channels at texel coordinate `texel` (channel R), the channels being
   * `stride` texels apart along Z. */
  float3 gi_radiosity_eval(float3 texel, float stride, float4 n1) const
  {
    float3 inv_size = 1.0f / float3(textureSize(gi_volume_tx, 0));
    float3 uvw = texel * inv_size;
    float dz = stride * inv_size.z;
    return float3(dot(textureLod(gi_volume_tx, uvw, 0.0f), n1),
                  dot(textureLod(gi_volume_tx, uvw + float3(0.0f, 0.0f, dz), 0.0f), n1),
                  dot(textureLod(gi_volume_tx, uvw + float3(0.0f, 0.0f, 2.0f * dz), 0.0f), n1));
  }

  /* Diffuse irradiance (W/m^2) of the probe volume. Outgoing radiance is albedo * E / pi. */
  float3 gi_radiosity_irradiance(float3 P, float3 N) const
  {
    float3 origin = float3(gi_header_float(1), gi_header_float(2), gi_header_float(3));
    float spacing = gi_header_float(4);
    int3 brick_grid = gi_header_int3(5);
    /* Quarter-cell normal offset: samples away from probes behind the surface, which is where
     * leaks come from. Buried probes were already replaced during the bake. */
    float3 q = (P + N * (0.25f * spacing) - origin) / spacing;
    float4 n1 = float4(1.0f, N);

    float fine_w = 0.0f;
    float3 E = float3(0.0f);
    int3 brick = int3(floor(q * (1.0f / 3.0f)));
    if (all(greaterThanEqual(brick, int3(0))) && all(lessThan(brick, brick_grid))) {
      int brick_index = brick.x + brick_grid.x * (brick.y + brick_grid.y * brick.z);
      uint code = gi_data_buf[GI_HEADER_WORDS + uint(brick_index)];
      if (code != 0xFFFFFFFFu) {
        uint slot = code & 0x3FFFFFFu;
        uint faces = code >> 26u;
        float3 local_p = clamp(q - float3(brick * 3), float3(0.0f), float3(3.0f));
        /* Distance in cells to the nearest face whose neighbor brick is empty. */
        float d = 3.0f;
        d = ((faces & 1u) != 0u) ? min(d, local_p.x) : d;
        d = ((faces & 2u) != 0u) ? min(d, 3.0f - local_p.x) : d;
        d = ((faces & 4u) != 0u) ? min(d, local_p.y) : d;
        d = ((faces & 8u) != 0u) ? min(d, 3.0f - local_p.y) : d;
        d = ((faces & 16u) != 0u) ? min(d, local_p.z) : d;
        d = ((faces & 32u) != 0u) ? min(d, 3.0f - local_p.z) : d;
        fine_w = clamp(d * (1.0f / GI_FADE_CELLS), 0.0f, 1.0f);
        if (fine_w > 0.0f) {
          uint3 ab = uint3(gi_header_int3(8));
          uint3 slot_coord = uint3(slot % ab.x, (slot / ab.x) % ab.y, slot / (ab.x * ab.y));
          float3 texel = float3(slot_coord * 4u) + 0.5f + local_p;
          E = fine_w * gi_radiosity_eval(texel, float(gi_data_buf[16]), n1);
        }
      }
    }
    if (fine_w < 1.0f) {
      /* Clamped to the border texels: outside the volume they hold the light. */
      float3 coarse_size = float3(brick_grid + 1);
      float3 texel = clamp(q * (1.0f / 3.0f) + 0.5f, float3(0.5f), coarse_size - 0.5f);
      texel.z += float(gi_data_buf[17]);
      E += (1.0f - fine_w) * gi_radiosity_eval(texel, float(gi_data_buf[18]), n1);
    }
    /* L1 can ring negative behind strong directional light. */
    return max(E, float3(0.0f));
  }

  /* -------------------------------------------------------------------- */
  /** \name Direct patch lookup (static surfaces)
   *
   * Rebuilds the bake key of the cell under P and reads that patch's indirect irradiance. The
   * patch solve is visibility correct, so this cannot leak through thin walls the way the probe
   * volume does. Patches are ~1 m, so the value is interpolated bilinearly between neighboring
   * cell centers. Any miss falls back to the volume.
   * \{ */

  /* Must match patch_key_hash() in eevee_game_gi_radiosity_private.hh bit for bit. */
  uint gi_patch_key_hash(uint lo, uint hi) const
  {
    uint h = (lo * 0x9E3779B1u) ^ ((hi + 0x7F4A7C15u) * 0x85EBCA77u);
    h ^= h >> 16u;
    h *= 0x7FEB352Du;
    h ^= h >> 15u;
    return h;
  }

  /* Key of the cell containing p, for dominant axis a (component order x, y, z). The bake
   * quantizes with plain multiply then floor; a fused multiply-add here could round differently at
   * an exact cell boundary, which only costs a miss (handled below). */
  bool gi_patch_find(float3 p, int a, uint dir, uint &index) const
  {
    index = 0u;
    float inv_cell = gi_header_float(11);
    float inv_plane = gi_header_float(12);
    int3 c = int3(floor(p * inv_cell));
    c[a] = int(floor(p[a] * inv_plane + 0.5f));
    uint3 u = uint3(c + (1 << 19)) & 0xFFFFFu;
    uint lo = u.x | (u.y << 20u);
    uint hi = (u.y >> 12u) | (u.z << 8u) | (dir << 28u);
    uint mask = gi_data_buf[13];
    uint max_run = gi_data_buf[14];
    uint hash_offset = gi_data_buf[15];
    uint h = gi_patch_key_hash(lo, hi) & mask;
    for (uint i = 0u; i < max_run; i++) {
      uint e = hash_offset + h * 4u;
      uint e_lo = gi_data_buf[e];
      uint e_hi = gi_data_buf[e + 1u];
      if (e_hi == 0xFFFFFFFFu) {
        return false;
      }
      if (e_lo == lo && e_hi == hi) {
        index = gi_data_buf[e + 2u];
        return true;
      }
      h = (h + 1u) & mask;
    }
    return false;
  }

  /* A surface lying exactly on a plane-quantization boundary may have been baked into the neighbor
   * plane cell: retry once on the nearer side. */
  bool gi_patch_find_any(float3 p, int a, uint dir, uint &index) const
  {
    if (gi_patch_find(p, a, dir, index)) {
      return true;
    }
    float inv_plane = gi_header_float(12);
    float f = fract(p[a] * inv_plane + 0.5f);
    p[a] += (f < 0.5f ? -1.0f : 1.0f) / inv_plane;
    return gi_patch_find(p, a, dir, index);
  }

  float3 gi_patch_irradiance(uint index) const
  {
    uint rg = gi_patch_buf[index * 2u];
    uint b = gi_patch_buf[index * 2u + 1u];
    return float3(unpackHalf2x16(rg), unpackHalf2x16(b).x);
  }

  /* Neighbors of a patch its light may be blended with (bit 0: +t0, 1: -t0, 2: +t1, 3: -t1,
   * 4: (+t0, +t1), 5: (-t0, +t1), 6: (+t0, -t1), 7: (-t0, -t1), t0 and t1 the tangent axes of
   * its key): the others are across a wall. */
  uint gi_patch_neighbors(uint index) const
  {
    return uint(unpackHalf2x16(gi_patch_buf[index * 2u + 1u]).y + 0.5f);
  }

  /**
   * Indirect diffuse irradiance for a static surface point.
   * N must be the geometric normal: the key uses its dominant axis, as the bake did with triangle
   * normals. rnd in [0, 1): one stochastic tap, unbiased for the bilinear result once accumulated
   * by a temporal filter. rnd < 0: deterministic 4-tap bilinear.
   */
  float3 gi_radiosity_surface(float3 P, float3 N, float rnd) const
  {
    float3 an = abs(N);
    int a = (an.x >= an.y && an.x >= an.z) ? 0 : ((an.y >= an.z) ? 1 : 2);
    uint dir = uint(a * 2) + ((N[a] < 0.0f) ? 1u : 0u);
    int t0 = (a + 1) % 3;
    int t1 = (a + 2) % 3;
    float inv_cell = gi_header_float(11);
    float cell = 1.0f / inv_cell;

    /* Bilinear weights between the 4 nearest cell centers on the two tangent axes. */
    float2 u = float2(P[t0], P[t1]) * inv_cell - 0.5f;
    float2 i0 = floor(u);
    float2 f = u - i0;
    float4 w = float4(
        (1.0f - f.x) * (1.0f - f.y), f.x * (1.0f - f.y), (1.0f - f.x) * f.y, f.x * f.y);

    /* The patch under P: the taps across a wall from it are left out. */
    float2 home = floor(float2(P[t0], P[t1]) * inv_cell);
    uint neighbors = 0xFFu;
    uint home_idx;
    if (gi_patch_find_any(P, a, dir, home_idx)) {
      neighbors = gi_patch_neighbors(home_idx);
    }

    int k_begin = 0;
    int k_end = 4;
    if (rnd >= 0.0f) {
      /* Pick one tap with probability w[k]: inverse CDF over the 4 weights. */
      float c0 = w.x;
      float c1 = c0 + w.y;
      float c2 = c1 + w.z;
      k_begin = (rnd < c0) ? 0 : ((rnd < c1) ? 1 : ((rnd < c2) ? 2 : 3));
      k_end = k_begin + 1;
    }
    float3 E = float3(0.0f);
    float w_sum = 0.0f;
    for (int k = k_begin; k < k_end; k++) {
      float2 o = float2(float(k & 1), float(k >> 1));
      float2 hop = i0 + o - home;
      uint bit;
      if (hop.x != 0.0f && hop.y != 0.0f) {
        bit = 4u + ((hop.x < 0.0f) ? 1u : 0u) + ((hop.y < 0.0f) ? 2u : 0u);
      }
      else if (hop.x != 0.0f) {
        bit = (hop.x < 0.0f) ? 1u : 0u;
      }
      else {
        bit = (hop.y < 0.0f) ? 3u : 2u;
      }
      if ((hop.x != 0.0f || hop.y != 0.0f) && (neighbors & (1u << bit)) == 0u) {
        continue;
      }
      float2 tc = (i0 + o + 0.5f) * cell; /* Cell center: far from boundaries. */
      float3 Q = P;
      float d0 = tc.x - P[t0];
      float d1 = tc.y - P[t1];
      Q[t0] = tc.x;
      Q[t1] = tc.y;
      /* Slide along the surface plane so sloped surfaces stay in their plane cell. */
      Q[a] = P[a] - (N[t0] * d0 + N[t1] * d1) / N[a];
      uint idx;
      if (gi_patch_find_any(Q, a, dir, idx)) {
        float wk = (rnd >= 0.0f) ? 1.0f : w[k];
        E += wk * gi_patch_irradiance(idx);
        w_sum += wk;
      }
    }
    if (w_sum > 0.0f) {
      return E / w_sum;
    }
    /* Stochastic tap missed (surface edge) or not a baked surface: cell under P, then the probe
     * volume. */
    uint idx;
    if (rnd >= 0.0f && gi_patch_find_any(P, a, dir, idx)) {
      return gi_patch_irradiance(idx);
    }
    return gi_radiosity_irradiance(P, N);
  }

  /** \} */
};

}  // namespace eevee_game
