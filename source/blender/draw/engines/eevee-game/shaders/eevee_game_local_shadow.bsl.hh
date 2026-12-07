/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Soft shadows of the local lights ahead of the deferred lighting, the penumbra ray traced: one
 * layer per shadowed local light of the light tile (GameLightingData::local_shadow_layers of
 * them), then a cross bilateral filter of the layers.
 */

#include "draw_view.bsl.hh"
#include "eevee_game_light_lib.bsl.hh"
#include "eevee_game_shader_defines.hh"
#include "eevee_game_shadow_bvh_lib.bsl.hh"
#include "eevee_gbuffer_read.bsl.hh"
#include "gpu_shader_compat.hh"

namespace eevee_game::local_shadow {

/* -------------------------------------------------------------------- */
/** \name Trace
 * \{ */

struct Trace {
  [[sampler(0)]] sampler2D hiz_tx;
  [[image(0, write, UNORM_8)]] image2DArray local_shadow_img;
};

[[compute, local_size(8, 8)]]
void trace_main([[resource_table]] Trace &srt,
                [[resource_table]] const LightData &lights,
                [[resource_table]] const SoftShadowData &soft,
                [[resource_table]] const ShadowBVH &bvh,
                [[resource_table]] const gbuffer::Reader &reader,
                [[resource_table]] const draw::View &views,
                [[global_invocation_id]] const uint3 global_id)
{
  const int2 texel = int2(global_id.xy);
  if (any(greaterThanEqual(texel, lights.game_lighting_buf.render_extent))) {
    return;
  }
  /* No closure: the deferred pass skips the pixel. Lit for the denoise's neighbors. */
  if (reader.read_header(texel).is_empty()) {
    for (int s = 0; s < lights.game_lighting_buf.local_shadow_layers; s++) {
      imageStore(srt.local_shadow_img, int3(texel, s), float4(1.0f));
    }
    return;
  }
  const float2 frag_coord = float2(texel) + 0.5f;
  float depth = texelFetch(srt.hiz_tx, texel, 0).r;
  float3 P = views.get(0).point_screen_to_world(
      float3(frag_coord / float2(lights.game_lighting_buf.render_extent), depth));
  /* The first closure's normal, as the deferred pass uses. */
  float3 N = reader.read_normal(texel);

  int slot = 0;
  int tile_base = lights.light_tile_mask_base(frag_coord);
  for (int w = 0; w < lights.game_lighting_buf.word_count; w++) {
    uint mask = lights.light_tile_mask_buf[tile_base + w];
    while (mask != 0u) {
      int l = w * 32 + findLSB(mask);
      mask &= mask - 1u;
      GameLightData light = lights.light_buf[l];
      if (!lights.has_local_soft_shadow(light)) {
        continue;
      }
      if (slot >= lights.game_lighting_buf.local_shadow_layers) {
        return;
      }
      float3 L;
      float size;
      float3 incoming = light_incoming(light, P, L, size);
      float shadow = 1.0f;
      /* Lights that do not reach the pixel are skipped by the deferred pass. */
      if (!all(equal(incoming, float3(0.0f))) && light.diffuse_specular != 0u) {
        shadow = soft.shadow_soft(lights, light, P, N, 0.0f, frag_coord);
        if (lights.shadow_tile_buf[light.shadow_index].soft_filter == SHADOW_FILTER_RAYTRACED &&
            lights.game_lighting_buf.shadow_rt_instance_count > 0 && shadow > 0.002f &&
            shadow < 0.998f)
        {
          shadow = shadow_local_raytraced(lights, bvh, light, P, N, frag_coord);
        }
      }
      imageStore(srt.local_shadow_img, int3(texel, slot), float4(shadow));
      slot++;
    }
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Denoise
 * \{ */

#define DENOISE_RADIUS 2
#define DENOISE_TAPS ((2 * DENOISE_RADIUS + 1) * (2 * DENOISE_RADIUS + 1))

/* Cross bilateral filter of the local soft shadow layers. */
struct Denoise {
  [[uniform(0)]] const GameLightingData &game_lighting_buf;
  [[storage(0, read)]] const GameLightData (&light_buf)[];
  [[storage(1, read)]] const uint (&light_tile_mask_buf)[];
  /* The filter of each light, in its shadow tiles. */
  [[storage(2, read)]] const GameShadowTileData (&shadow_tile_buf)[];
  [[sampler(0)]] sampler2D hiz_tx;
  [[sampler(1)]] sampler2DArray local_shadow_raw_tx;
  [[image(0, write, UNORM_8)]] image2DArray local_shadow_img;

  /* An 8x8 group lies in one 16x16 light tile: the shadowed local lights of the 3x3 tiles around
   * it, in rank order (-1 past the last), and the layer of each of the center tile's lights in
   * each of them (-1: none), once per group. */
  [[shared]] int tile_light[9 * LOCAL_SHADOW_LAYERS_MAX];
  [[shared]] int tile_remap[9 * LOCAL_SHADOW_LAYERS_MAX];

  float view_z(const ViewMatrices &view, int2 texel) const
  {
    const float4x4 winmat = view.winmat;
    float ndc_z = texelFetch(hiz_tx, texel, 0).r * 2.0f - 1.0f;
    return view.is_perspective() ? -winmat[3][2] / (ndc_z + winmat[2][2]) :
                                   (ndc_z - winmat[3][2]) / winmat[2][2];
  }

  /* As LightData::has_local_soft_shadow(). */
  bool is_local_shadowed(int l) const
  {
    GameLightData light = light_buf[l];
    return light.shadow_index >= 0 && light.type != LIGHT_TYPE_SUN &&
           shadow_tile_buf[light.shadow_index].soft_filter != SHADOW_FILTER_HARD;
  }
};

[[compute, local_size(8, 8)]]
void denoise_main([[resource_table]] Denoise &srt,
                  [[resource_table]] const draw::View &views,
                  [[global_invocation_id]] const uint3 global_id,
                  [[work_group_id]] const uint3 group_id,
                  [[local_invocation_index]] const uint local_index)
{
  const ViewMatrices view = views.get(0);
  const int2 px = int2(global_id.xy);
  const int2 res = srt.game_lighting_buf.render_extent;
  const int layers = srt.game_lighting_buf.local_shadow_layers;
  const int2 tile = int2(group_id.xy * 8u) / LIGHT_TILE_SIZE;
  const int lid = int(local_index);

  if (lid < 9) {
    int2 t = tile + int2(lid % 3, lid / 3) - 1;
    for (int s = 0; s < LOCAL_SHADOW_LAYERS_MAX; s++) {
      srt.tile_light[lid * LOCAL_SHADOW_LAYERS_MAX + s] = -1;
    }
    /* Past the screen: no pixel reads it. */
    if (all(greaterThanEqual(t, int2(0))) && all(lessThan(t, srt.game_lighting_buf.tile_count))) {
      int base = (t.y * srt.game_lighting_buf.tile_count.x + t.x) *
                 srt.game_lighting_buf.word_count;
      int rank = 0;
      for (int w = 0; w < srt.game_lighting_buf.word_count && rank < layers; w++) {
        uint mask = srt.light_tile_mask_buf[base + w];
        while (mask != 0u && rank < layers) {
          int l = w * 32 + findLSB(mask);
          mask &= mask - 1u;
          if (srt.is_local_shadowed(l)) {
            srt.tile_light[lid * LOCAL_SHADOW_LAYERS_MAX + rank] = l;
            rank++;
          }
        }
      }
    }
  }
  barrier();
  for (int e = lid; e < 9 * LOCAL_SHADOW_LAYERS_MAX; e += 64) {
    int t = e / LOCAL_SHADOW_LAYERS_MAX;
    int light = srt.tile_light[4 * LOCAL_SHADOW_LAYERS_MAX + e % LOCAL_SHADOW_LAYERS_MAX];
    int layer = -1;
    for (int o = 0; o < LOCAL_SHADOW_LAYERS_MAX; o++) {
      if (light >= 0 && srt.tile_light[t * LOCAL_SHADOW_LAYERS_MAX + o] == light) {
        layer = o;
      }
    }
    srt.tile_remap[e] = layer;
  }
  barrier();

  if (any(greaterThanEqual(px, res))) {
    return;
  }
  float center_z = srt.view_z(view, px);

  /* Weight and tile of each neighbor, shared by the layers. Relative depth tolerance, as the
   * sun's; the outer ring counts half. Sky and emission only pixels hold 1 (lit) and are far or
   * on another surface. */
  float weights[DENOISE_TAPS];
  int tiles[DENOISE_TAPS];
  float inv_tolerance = 1.0f / (0.02f * abs(center_z));
  for (int i = 0; i < DENOISE_TAPS; i++) {
    int2 o = int2(i % (2 * DENOISE_RADIUS + 1), i / (2 * DENOISE_RADIUS + 1)) - DENOISE_RADIUS;
    int2 p = clamp(px + o, int2(0), res - 1);
    int2 dt = p / LIGHT_TILE_SIZE - tile;
    tiles[i] = (dt.y + 1) * 3 + (dt.x + 1);
    float w = max(0.0f, 1.0f - abs(srt.view_z(view, p) - center_z) * inv_tolerance);
    weights[i] = w * ((abs(o.x) == DENOISE_RADIUS || abs(o.y) == DENOISE_RADIUS) ? 0.5f : 1.0f);
  }

  for (int s = 0; s < layers; s++) {
    if (srt.tile_light[4 * LOCAL_SHADOW_LAYERS_MAX + s] < 0) {
      break;
    }
    float center = texelFetch(srt.local_shadow_raw_tx, int3(px, s), 0).r;
    float sum = 0.0f;
    float weight = 0.0f;
    float lo = 1.0f, hi = 0.0f;
    for (int i = 0; i < DENOISE_TAPS; i++) {
      int layer = srt.tile_remap[tiles[i] * LOCAL_SHADOW_LAYERS_MAX + s];
      if (layer < 0 || weights[i] <= 0.0f) {
        continue;
      }
      int2 o = int2(i % (2 * DENOISE_RADIUS + 1), i / (2 * DENOISE_RADIUS + 1)) - DENOISE_RADIUS;
      int2 p = clamp(px + o, int2(0), res - 1);
      float v = texelFetch(srt.local_shadow_raw_tx, int3(p, layer), 0).r;
      sum += v * weights[i];
      weight += weights[i];
      lo = min(lo, v);
      hi = max(hi, v);
    }
    float result = (hi - lo < 1e-3f || weight <= 0.0f) ? center : sum / weight;
    imageStore(srt.local_shadow_img, int3(px, s), float4(result));
  }
}

/** \} */

}  // namespace eevee_game::local_shadow

PipelineCompute eevee_game_local_shadow_compute(eevee_game::local_shadow::trace_main);
PipelineCompute eevee_game_local_shadow_denoise_compute(eevee_game::local_shadow::denoise_main);
