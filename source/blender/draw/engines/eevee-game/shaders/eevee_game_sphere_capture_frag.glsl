/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Lighting of one face of a sphere probe capture (SphereProbeModule).
 *
 * The face was drawn into the corner of the frame's buffers by the opaque prepass and G-Buffer
 * passes: depth, closures, emission (in combined_tx). Lit here like the deferred pass, with
 * what does not depend on the screen: every light (no tile culling, the tiles are the
 * camera's), each with its shadow from the atlases (the sun cascades are the camera's: points
 * outside of them are unshadowed), the irradiance grids and the world. No screen-space effect,
 * and no sphere probe: the capture would read itself.
 */

#include "infos/eevee_game_infos.hh"

FRAGMENT_SHADER_CREATE_INFO(eevee_game_sphere_capture_light)

#include "draw_view_lib.glsl"
#include "eevee_game_light_lib.glsl"
#include "eevee_game_lightprobe_lib.glsl"
#include "eevee_gbuffer_read_lib.glsl"
#include "eevee_reverse_z_lib.glsl"
#include "gpu_shader_math_base_lib.glsl"
#include "gpu_shader_math_constants_lib.glsl"

void main()
{
  int2 texel = int2(gl_FragCoord.xy);

  /* The prepass depth is reversed, cleared to 0 (far). */
  float depth_raw = texelFetch(depth_tx, texel, 0).r;
  float depth = reverse_z::read(depth_raw);
  float3 P = drw_point_screen_to_world(float3(screen_uv, depth));
  float3 V = drw_world_incident_vector(P);

  if (depth_raw == 0.0f) {
    /* Nothing drawn: the world, seen from the capture point. */
    out_radiance = float4(world_specular(-V, 0.0f), 1.0f);
    return;
  }

  float3 radiance = texelFetch(emission_tx, texel, 0).rgb;

  const gbuffer::Layers gbuf = gbuffer::read_layers(texel);
  if (gbuf.has_no_closure()) {
    out_radiance = float4(radiance, 1.0f);
    return;
  }

  ClosureUndetermined cl[GBUFFER_LAYER_MAX];
  float3 light_sum[GBUFFER_LAYER_MAX];
  for (int i = 0; i < GBUFFER_LAYER_MAX; i++) {
    cl[i] = gbuf.layer_get(uchar(i));
    light_sum[i] = float3(0.0f);
  }

  /* Depth along the camera axis, which selects the sun cascade. */
  float view_depth = -dot(main_view_z, float4(P, 1.0f));

  for (int l = 0; l < game_lighting_buf.light_count; l++) {
    GameLightData light = light_buf[l];
    float3 L;
    float size;
    float3 incoming = light_incoming(light, P, L, size);
    if (all(equal(incoming, float3(0.0f))) || light.diffuse_specular == 0u) {
      continue;
    }
    float2 lobe_factor = unpackHalf2x16(light.diffuse_specular);
    if (light.shadow_index >= 0) {
      incoming *= game_light_shadow(light, P, cl[0].N, view_depth);
    }
    for (int i = 0; i < GBUFFER_LAYER_MAX; i++) {
      float lobe = 0.0f;
      switch (cl[i].type) {
        case CLOSURE_BSSRDF_BURLEY_ID:
        case CLOSURE_BSDF_DIFFUSE_ID:
          lobe = clamp(dot(cl[i].N, L), 0.0f, 1.0f) * (M_1_PI * lobe_factor.x);
          break;
        case CLOSURE_BSDF_TRANSLUCENT_ID:
          lobe = clamp(-dot(cl[i].N, L), 0.0f, 1.0f) * (M_1_PI * lobe_factor.x);
          break;
        case CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID:
          lobe = ggx_lobe(cl[i].N, L, V, to_closure_reflection(cl[i]).roughness, size) *
                 lobe_factor.y;
          break;
        default:
          break;
      }
      light_sum[i] += incoming * lobe;
    }
  }

  const float3 Ng = gbuf.header.geometry_normal(gbuf.surface_N());
  IndirectSample indirect = indirect_load(P, V, Ng);
  for (int i = 0; i < GBUFFER_LAYER_MAX; i++) {
    switch (cl[i].type) {
      case CLOSURE_BSSRDF_BURLEY_ID:
      case CLOSURE_BSDF_DIFFUSE_ID:
        light_sum[i] += indirect_diffuse(indirect, cl[i].N);
        break;
      case CLOSURE_BSDF_TRANSLUCENT_ID:
        light_sum[i] += indirect_diffuse(indirect, -cl[i].N);
        break;
      case CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID:
        light_sum[i] += indirect_specular(
            indirect, reflect(-V, cl[i].N), to_closure_reflection(cl[i]).roughness);
        break;
      case CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID: {
        ClosureRefraction refraction = to_closure_refraction(cl[i]);
        float3 D = refract(-V, cl[i].N, 1.0f / refraction.ior);
        /* Total internal reflection: the inner normal. */
        D = (dot(D, D) > 1e-8f) ? D : -cl[i].N;
        light_sum[i] += indirect_specular(indirect, D, refraction.roughness);
        break;
      }
      default:
        break;
    }
    radiance += light_sum[i] * cl[i].color;
  }

  out_radiance = float4(radiance, 1.0f);
}
