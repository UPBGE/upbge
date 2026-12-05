/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Soft shadows of the local lights, ahead of the deferred lighting: the percentage-closer soft
 * shadow of each shadowed point, spot and area light of the pixel's screen tile, the penumbra
 * then ray traced against the BVH, into one layer per light. The layer is the light's rank among
 * the shadowed local lights of the tile's mask, which the deferred pass counts the same way.
 *
 * In the deferred fragment shader the BVH walk and the filters weigh on every pixel, lit or not:
 * their registers lower its occupancy, three milliseconds with no ray traced at all. Here they
 * run apart, and the deferred pass only reads the result (denoised, see
 * eevee_game_local_shadow_denoise_comp.glsl).
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_local_shadow_compute)

#include "draw_view_lib.glsl"
#include "eevee_game_light_lib.glsl"
#include "eevee_game_shadow_rt_local_lib.glsl"
#include "eevee_gbuffer_read_lib.glsl"

void main()
{
  const int2 texel = int2(gl_GlobalInvocationID.xy);
  if (any(greaterThanEqual(texel, game_lighting_buf.render_extent))) {
    return;
  }
  /* No closure: the deferred pass skips the pixel. Lit for the denoise's neighbors. */
  if (gbuffer::read_header(texel).is_empty()) {
    for (int s = 0; s < game_lighting_buf.local_shadow_layers; s++) {
      imageStore(local_shadow_img, int3(texel, s), float4(1.0f));
    }
    return;
  }
  const float2 frag_coord = float2(texel) + 0.5f;
  float depth = texelFetch(hiz_tx, texel, 0).r;
  float3 P = drw_point_screen_to_world(
      float3(frag_coord / float2(game_lighting_buf.render_extent), depth));
  /* The first closure's normal, as the deferred pass uses. */
  float3 N = gbuffer::read_normal(texel);

  int slot = 0;
  int tile_base = light_tile_mask_base(frag_coord);
  for (int w = 0; w < game_lighting_buf.word_count; w++) {
    uint mask = light_tile_mask_buf[tile_base + w];
    while (mask != 0u) {
      int l = w * 32 + findLSB(mask);
      mask &= mask - 1u;
      GameLightData light = light_buf[l];
      if (!game_light_has_local_soft_shadow(light)) {
        continue;
      }
      if (slot >= game_lighting_buf.local_shadow_layers) {
        return;
      }
      float3 L;
      float size;
      float3 incoming = light_incoming(light, P, L, size);
      float shadow = 1.0f;
      /* Lights that do not reach the pixel are skipped by the deferred pass. */
      if (!all(equal(incoming, float3(0.0f))) && light.diffuse_specular != 0u) {
        shadow = game_light_shadow_soft(light, P, N, 0.0f, frag_coord);
        if (shadow_tile_buf[light.shadow_index].soft_filter == SHADOW_FILTER_RAYTRACED &&
            game_lighting_buf.shadow_rt_instance_count > 0 && shadow > 0.002f &&
            shadow < 0.998f)
        {
          shadow = shadow_local_raytraced(light, P, N, frag_coord);
        }
      }
      imageStore(local_shadow_img, int3(texel, slot), float4(shadow));
      slot++;
    }
  }
}
