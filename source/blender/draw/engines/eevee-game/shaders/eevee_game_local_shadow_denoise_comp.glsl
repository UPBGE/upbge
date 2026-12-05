/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Local soft shadow denoise: 5x5 cross bilateral filter of each layer the local shadow compute
 * wrote, as the sun's (eevee_game_shadow_denoise_comp.glsl). The filters and the rays sample a
 * disk turned per pixel: in a penumbra that is a dither, averaged here over the neighbors on the
 * same surface (close view depth), not across a depth discontinuity. Fully lit and fully
 * shadowed neighborhoods are left as they are.
 *
 * A layer holds a light's rank among the shadowed local lights of the pixel's screen tile: in a
 * neighboring tile the same light can have another rank, or none. The neighbors up to 2 pixels
 * away lie in the tiles around; each layer of the center is looked up in the others by light,
 * once per group (an 8x8 group lies in one tile).
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_local_shadow_denoise_compute)

#include "draw_view_lib.glsl"

#define LOCAL_SHADOW_LAYERS_MAX 8
#define DENOISE_RADIUS 2
#define DENOISE_TAPS ((2 * DENOISE_RADIUS + 1) * (2 * DENOISE_RADIUS + 1))

float denoise_view_z(int2 texel)
{
  const float4x4 winmat = drw_view().winmat;
  float ndc_z = texelFetch(hiz_tx, texel, 0).r * 2.0f - 1.0f;
  return drw_view_is_perspective() ? -winmat[3][2] / (ndc_z + winmat[2][2]) :
                                     (ndc_z - winmat[3][2]) / winmat[2][2];
}

bool is_local_shadowed(int l)
{
  GameLightData light = light_buf[l];
  /* As game_light_has_local_soft_shadow() (eevee_game_light_lib.glsl). */
  return light.shadow_index >= 0 && light.type != LIGHT_TYPE_SUN &&
         shadow_tile_buf[light.shadow_index].soft_filter != SHADOW_FILTER_HARD;
}

/* An 8x8 group lies in one 16x16 light tile: the shadowed local lights of the 3x3 tiles around
 * it, in rank order (-1 past the last), and the layer of each of the center tile's lights in
 * each of them (-1: none), once per group. */
shared int tile_light[72]; /* 9 tiles * LOCAL_SHADOW_LAYERS_MAX: shared arrays are declared
                             * ahead of the defines. */
shared int tile_remap[72];

void main()
{
  const int2 px = int2(gl_GlobalInvocationID.xy);
  const int2 res = game_lighting_buf.render_extent;
  const int layers = game_lighting_buf.local_shadow_layers;
  const int2 tile = int2(gl_WorkGroupID.xy * gl_WorkGroupSize.xy) / LIGHT_TILE_SIZE;
  const int lid = int(gl_LocalInvocationIndex); /* Of the group. */

  if (lid < 9) {
    int2 t = tile + int2(lid % 3, lid / 3) - 1;
    for (int s = 0; s < LOCAL_SHADOW_LAYERS_MAX; s++) {
      tile_light[lid * LOCAL_SHADOW_LAYERS_MAX + s] = -1;
    }
    /* Past the screen: no pixel reads it. */
    if (all(greaterThanEqual(t, int2(0))) && all(lessThan(t, game_lighting_buf.tile_count))) {
      int base = (t.y * game_lighting_buf.tile_count.x + t.x) * game_lighting_buf.word_count;
      int rank = 0;
      for (int w = 0; w < game_lighting_buf.word_count && rank < layers; w++) {
        uint mask = light_tile_mask_buf[base + w];
        while (mask != 0u && rank < layers) {
          int l = w * 32 + findLSB(mask);
          mask &= mask - 1u;
          if (is_local_shadowed(l)) {
            tile_light[lid * LOCAL_SHADOW_LAYERS_MAX + rank++] = l;
          }
        }
      }
    }
  }
  barrier();
  for (int e = lid; e < 9 * LOCAL_SHADOW_LAYERS_MAX; e += 64) {
    int t = e / LOCAL_SHADOW_LAYERS_MAX;
    int light = tile_light[4 * LOCAL_SHADOW_LAYERS_MAX + e % LOCAL_SHADOW_LAYERS_MAX];
    int layer = -1;
    for (int o = 0; o < LOCAL_SHADOW_LAYERS_MAX; o++) {
      if (light >= 0 && tile_light[t * LOCAL_SHADOW_LAYERS_MAX + o] == light) {
        layer = o;
      }
    }
    tile_remap[e] = layer;
  }
  barrier();

  if (any(greaterThanEqual(px, res))) {
    return;
  }
  float center_z = denoise_view_z(px);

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
    float w = max(0.0f, 1.0f - abs(denoise_view_z(p) - center_z) * inv_tolerance);
    weights[i] = w * ((abs(o.x) == DENOISE_RADIUS || abs(o.y) == DENOISE_RADIUS) ? 0.5f : 1.0f);
  }

  for (int s = 0; s < layers; s++) {
    if (tile_light[4 * LOCAL_SHADOW_LAYERS_MAX + s] < 0) {
      break;
    }
    float center = texelFetch(local_shadow_raw_tx, int3(px, s), 0).r;
    float sum = 0.0f;
    float weight = 0.0f;
    float lo = 1.0f, hi = 0.0f;
    for (int i = 0; i < DENOISE_TAPS; i++) {
      int layer = tile_remap[tiles[i] * LOCAL_SHADOW_LAYERS_MAX + s];
      if (layer < 0 || weights[i] <= 0.0f) {
        continue;
      }
      int2 o = int2(i % (2 * DENOISE_RADIUS + 1), i / (2 * DENOISE_RADIUS + 1)) - DENOISE_RADIUS;
      int2 p = clamp(px + o, int2(0), res - 1);
      float v = texelFetch(local_shadow_raw_tx, int3(p, layer), 0).r;
      sum += v * weights[i];
      weight += weights[i];
      lo = min(lo, v);
      hi = max(hi, v);
    }
    float result = (hi - lo < 1e-3f || weight <= 0.0f) ? center : sum / weight;
    imageStore(local_shadow_img, int3(px, s), float4(result));
  }
}
