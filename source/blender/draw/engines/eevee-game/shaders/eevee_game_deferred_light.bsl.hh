/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Deferred lighting.
 *
 * Decodes EEVEE's G-Buffer (written by the generated material shaders) and lights it with the
 * game light list. Drawn additively over combined_tx, which already holds the emission written
 * by the G-Buffer pass.
 *
 * The lights walked are those the tiled light culling found in the pixel's screen tile.
 *
 * Sphere and planar capture: the lighting of one face of a sphere probe capture
 * (SphereProbeModule), or of the reflection of a planar probe (PlanarProbeModule). It was
 * drawn into the frame's buffers (a cube face in their corner) by the opaque prepass and
 * G-Buffer passes: depth, closures, emission. Lit like the deferred pass, with what does not depend on
 * the screen: every light (no tile culling, the tiles are the camera's), each with its shadow
 * from the atlases (the sun cascades are the camera's: points outside of them are unshadowed),
 * the irradiance grids and the world. No screen-space effect, and no sphere nor planar probe:
 * the capture would read itself.
 */

#include "draw_view.bsl.hh"
#include "eevee_game_ddgi_lib.bsl.hh"
#include "eevee_game_gi_radiosity_lib.bsl.hh"
#include "eevee_game_light_lib.bsl.hh"
#include "eevee_game_lightprobe_lib.bsl.hh"
#include "eevee_game_shader_defines.hh"
#include "eevee_game_shader_shared.hh"
#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "gpu_shader_compat.hh"
#include "gpu_shader_fullscreen.bsl.hh"
#include "gpu_shader_math_base.bsl.hh"
#include "gpu_shader_math_constants.bsl.hh"

namespace eevee_game::deferred_light {

#define CONTACT_STEPS_LOCAL 8

struct Deferred {
  /* Mip 0 = opaque depth, conventional range. */
  [[sampler(0)]] sampler2D hiz_tx;
  [[sampler(1)]] sampler2D ao_tx;
  /* SSGI and SSR are half resolution, upsampled here with the depth of mip 1 of hiz_tx. */
  [[sampler(2)]] sampler2D ssgi_tx;
  [[sampler(3)]] sampler2D shadow_mask_tx;
  /* Above the light data slots (4, 5, 7). */
  [[sampler(8)]] sampler2D ssr_tx;
  /* The local lights' soft shadows (eevee_game_local_shadow_compute), one layer per shadowed
   * local light of the tile, GameLightingData::local_shadow_layers of them. */
  [[sampler(14)]] sampler2DArray local_shadow_tx;
  [[push_constant]] const int use_ao;
  [[push_constant]] const int use_ssgi;
  [[push_constant]] const int use_ssr;

  /* View space z of a conventional depth buffer value, without a matrix inverse. */
  static float view_z_from_depth(const ViewMatrices &view, float depth)
  {
    const float4x4 winmat = view.winmat;
    float ndc_z = depth * 2.0f - 1.0f;
    return view.is_perspective() ? -winmat[3][2] / (ndc_z + winmat[2][2]) :
                                   (ndc_z - winmat[3][2]) / winmat[2][2];
  }

  /* The half resolution (radiance, weight) results of SSGI and SSR at a full resolution texel:
   * bilinear between the half resolution texels around it, weighted down where their depth
   * differs from the pixel's, so they do not bleed across depth edges. Half resolution texel q
   * was computed at full resolution texel 2q, its depth is mip 1 of the Hi-Z pyramid. The
   * weights are shared by both results. */
  void half_res_upsample(
      const ViewMatrices &view, int2 texel, float view_z, float4 &ssgi, float4 &ssr) const
  {
    const int2 half_max = textureSize(ssgi_tx, 0) - 1;
    const int2 base = texel >> 1;
    /* 0 on even pixels, which sit on a half resolution sample, 0.5 on odd ones. */
    const float2 f = float2(texel & 1) * 0.5f;
    /* Depth tolerance grows with the distance, like the depth quantization. */
    const float inv_sigma = 1.0f / (0.1f + 0.02f * abs(view_z));
    ssgi = float4(0.0f);
    ssr = float4(0.0f);
    float weight_sum = 0.0f;
    for (int i = 0; i < 4; i++) {
      int2 offset = int2(i & 1, i >> 1);
      float bilinear = ((offset.x != 0) ? f.x : 1.0f - f.x) * ((offset.y != 0) ? f.y : 1.0f - f.y);
      if (bilinear == 0.0f) {
        continue;
      }
      int2 q = min(base + offset, half_max);
      float delta = (view_z_from_depth(view, texelFetch(hiz_tx, q, 1).r) - view_z) * inv_sigma;
      float w = bilinear * (exp(-delta * delta) + 1e-4f);
      if (use_ssgi != 0) {
        ssgi += texelFetch(ssgi_tx, q, 0) * w;
      }
      if (use_ssr != 0) {
        ssr += texelFetch(ssr_tx, q, 0) * w;
      }
      weight_sum += w;
    }
    ssgi /= weight_sum;
    ssr /= weight_sum;
  }

  /* Contact shadow of a local light: a short ray from P toward the light marched in the depth
   * buffer (mip 0 of the Hi-Z pyramid), for the occluders closer than its shadow map resolves.
   * A sample behind the depth buffer by less than the thickness is a hit; the result fades
   * toward the end of the ray, its length is a cut. */
  float contact_shadow_local(const ViewMatrices &view,
                             const GameLightingData &lighting,
                             float3 P,
                             float3 Ng,
                             float3 light_pos,
                             float view_depth,
                             float jitter) const
  {
    float3 to_light = light_pos - P;
    float dist = length(to_light);
    float3 L = to_light / max(dist, 1e-6f);
    if (dot(Ng, L) <= 0.0f) {
      return 1.0f;
    }
    float length_max = min(lighting.shadow_contact_distance, dist * 0.9f);
    float3 origin = P + Ng * (view_depth * 0.002f);
    for (int i = 0; i < CONTACT_STEPS_LOCAL; i++) {
      float x = (float(i) + jitter) / float(CONTACT_STEPS_LOCAL);
      float3 q = origin + L * (x * x * length_max);
      float3 vq = view.point_world_to_view(q);
      if (vq.z >= 0.0f) {
        break;
      }
      float3 sq = view.point_view_to_screen(vq);
      if (any(lessThan(sq.xy, float2(0.0f))) || any(greaterThan(sq.xy, float2(1.0f)))) {
        break;
      }
      /* The pyramid is padded past the render extent: fetch by pixel, not by UV. */
      int2 q_px = int2(sq.xy * float2(lighting.render_extent));
      float scene_z = view_z_from_depth(view, texelFetch(hiz_tx, q_px, 0).r);
      /* View z is negative: the sample is behind the surface when it is more negative. */
      float delta = scene_z - vq.z;
      if (delta > -vq.z * 0.001f && delta < lighting.shadow_contact_thickness) {
        return x * x;
      }
    }
    return 1.0f;
  }
};

struct VertOut {
  [[smooth]] float2 screen_uv;
};

[[vertex]]
void fullscreen_vert([[vertex_id]] const int vert_id,
                     [[position]] float4 &out_position,
                     [[out]] VertOut &v_out)
{
  fullscreen_vertex(vert_id, out_position, v_out.screen_uv);
}

struct FragOut {
  [[frag_color(0)]] float4 radiance;
};

/* Lambertian, translucent and GGX reflection lobes of a closure for one light. Refraction needs
 * what is behind the surface: no direct term. */
float closure_lobe(BsdfClosure cl, float3 L, float3 V, float size, float2 lobe_factor)
{
  switch (cl.type) {
    case CLOSURE_BSSRDF_BURLEY_ID:
    case CLOSURE_BSDF_DIFFUSE_ID:
      /* Lambert: a constant 1 / pi in every direction. */
      return clamp(dot(float3(cl.N), L), 0.0f, 1.0f) * (M_1_PI * lobe_factor.x);
    case CLOSURE_BSDF_OREN_NAYAR_ID:
      /* data.x: the roughness. */
      return oren_nayar_lobe(float3(cl.N), L, V, cl.data.x) * lobe_factor.x;
    case CLOSURE_BSDF_SHEEN_ID:
      return sheen_lobe(float3(cl.N), L, V, cl.data.x) * lobe_factor.x;
    case CLOSURE_BSDF_TRANSLUCENT_ID:
      /* Lit from behind. */
      return clamp(-dot(float3(cl.N), L), 0.0f, 1.0f) * (M_1_PI * lobe_factor.x);
    case CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID:
      /* data.x: the roughness of the reflection closures. */
      return ggx_lobe(float3(cl.N), L, V, cl.data.x, size) * lobe_factor.y;
    default:
      return 0.0f;
  }
}

[[fragment]]
void light_frag([[resource_table]] const Deferred &srt,
                [[resource_table]] const LightData &lights,
                [[resource_table]] const SoftShadowData &soft,
                [[resource_table]] const VolumeProbes &grids,
                [[resource_table]] const SphereProbes &sphere_probes,
                [[resource_table]] const PlanarProbes &planar_probes,
                [[resource_table]] const DDGIUniform &ddgi,
                [[resource_table]] const DDGIAtlas &ddgi_atlas,
                [[resource_table]] const Radiosity &radiosity,
                [[resource_table]] const gbuffer::Reader &reader,
                [[resource_table]] const draw::View &views,
                [[frag_coord]] const float4 frag_coord,
                [[in]] const VertOut v_in,
                [[out]] FragOut &frag_out)
{
  const ViewMatrices view = views.get(0);
  int2 texel = int2(frag_coord.xy);

  const gbuffer::Layers gbuf = reader.read_layers(texel);
  if (gbuf.has_no_closure()) {
    /* Background, or an emission only surface: nothing to light. */
    frag_out.radiance = float4(0.0f);
    return;
  }

  /* Mip 0 of the Hi-Z pyramid is the opaque depth in conventional range. */
  float depth = texelFetch(srt.hiz_tx, texel, 0).r;
  float3 P = view.point_screen_to_world(float3(v_in.screen_uv, depth));
  float3 V = view.world_incident_vector(P);
  const float view_z = Deferred::view_z_from_depth(view, depth);

  float ao = (srt.use_ao != 0) ? texelFetch(srt.ao_tx, texel, 0).r : 1.0f;
  /* Bounce: rgb radiance, a the fraction of the world it hides. Reflection: rgb reflected
   * radiance weighted by a, a how much of the world reflection it replaces. */
  float4 bounce = float4(0.0f);
  float4 reflection = float4(0.0f);
  if (srt.use_ssgi != 0 || srt.use_ssr != 0) {
    srt.half_res_upsample(view, texel, view_z, bounce, reflection);
  }
  float sun_shadow = texelFetch(srt.shadow_mask_tx, texel, 0).r;
  /* The trace is for the first reflection closure only. */
  bool reflection_used = false;

  /* The closure loops run to the constant GBUFFER_LAYER_MAX and skip the unused slots: with a
   * bound only known at run time the compiler cannot unroll them, and both arrays, indexed by
   * the loop counter, are spilled to local memory. That made this pass cost more than all the
   * lights it evaluates. */
  float3 light_sum[GBUFFER_LAYER_MAX];
  for (int i = 0; i < GBUFFER_LAYER_MAX; i++) {
    light_sum[i] = float3(0.0f);
  }
  const float3 N0 = float3(gbuf.layer[0].N);

  /* Lights outside, shadows inside: the shadow lookup is the expensive part and is shared by
   * every closure of the pixel. Only the lights the culling found in this tile are walked, by
   * bit. */
  const float view_depth = -view_z;
  const float contact_jitter = shadow_ign(frag_coord.xy + 0.5f);

  int tile_base = lights.light_tile_mask_base(frag_coord.xy);
  int local_rank = 0;
  for (int w = 0; w < lights.game_lighting_buf.word_count; w++) {
    uint mask = lights.light_tile_mask_buf[tile_base + w];
    while (mask != 0u) {
      int l = w * 32 + findLSB(mask);
      mask &= mask - 1u;
      GameLightData light = lights.light_buf[l];
      /* Rank among the soft shadowed local lights of the tile, counted as the local shadow
       * compute counts it: before skipping the lights that do not reach the pixel. */
      int local_slot = -1;
      if (lights.has_local_soft_shadow(light)) {
        local_slot = local_rank++;
      }

      float3 L;
      float size;
      float3 incoming = light_incoming(light, P, L, size);
      /* Out of range, outside the cone, or a light for volumes only: no shadow lookup. */
      if (all(equal(incoming, float3(0.0f))) || light.diffuse_specular == 0u) {
        continue;
      }
      float2 lobe_factor = unpackHalf2x16(light.diffuse_specular);

      if (light.shadow_index >= 0) {
        /* The sun shadow comes filtered from the PCF compute, the punctual ones are looked up
         * here, offset along the first closure normal. */
        if (light.type == LIGHT_TYPE_SUN) {
          incoming *= sun_shadow;
        }
        else {
          /* Soft (and ray traced) by the local shadow compute, else filtered here: offset and
           * receiver plane along the first closure normal. */
          float shadow = (local_slot >= 0 &&
                          local_slot < lights.game_lighting_buf.local_shadow_layers) ?
                             texelFetch(srt.local_shadow_tx, int3(texel, local_slot), 0).r :
                             soft.shadow_soft(lights, light, P, N0, 0.0f, frag_coord.xy);
          if (shadow > 0.0f && lights.game_lighting_buf.shadow_contact_distance > 0.0f) {
            shadow = min(shadow,
                         srt.contact_shadow_local(view,
                                                  lights.game_lighting_buf,
                                                  P,
                                                  N0,
                                                  float3(light.position),
                                                  view_depth,
                                                  contact_jitter));
          }
          incoming *= shadow;
        }
      }

      for (int i = 0; i < GBUFFER_LAYER_MAX; i++) {
        light_sum[i] += incoming * closure_lobe(gbuf.layer[i], L, V, size, lobe_factor);
      }
    }
  }

  /* Indirect light: the irradiance grids or the world, of which the screen-space bounce
   * replaces the part its rays found occluded, on the diffuse lobes; attenuated by AO (also
   * standing in for specular occlusion). */
  const float3 Ng = gbuf.header.geometry_normal(gbuf.surface_N());
  IndirectSample indirect = Indirect::load(
      lights, grids, ddgi, ddgi_atlas, radiosity, P, V, Ng, true);
  float3 radiance = float3(0.0f);
  for (int i = 0; i < GBUFFER_LAYER_MAX; i++) {
    const BsdfClosure cl = gbuf.layer[i];
    const float3 N = float3(cl.N);
    float3 closure_color = float3(cl.color);
    switch (cl.type) {
      case CLOSURE_BSSRDF_BURLEY_ID:
      case CLOSURE_BSDF_DIFFUSE_ID:
      case CLOSURE_BSDF_OREN_NAYAR_ID:
      case CLOSURE_BSDF_SHEEN_ID:
        light_sum[i] += (bounce.rgb +
                         Indirect::diffuse(lights, ddgi, ddgi_atlas, radiosity, indirect, N) *
                             (1.0f - bounce.a)) *
                        ao;
        break;
      case CLOSURE_BSDF_TRANSLUCENT_ID:
        light_sum[i] += Indirect::diffuse(lights, ddgi, ddgi_atlas, radiosity, indirect, -N) * ao;
        break;
      case CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID: {
        float3 specular = sphere_probes.specular(
            lights, ddgi, ddgi_atlas, radiosity, indirect, reflect(-V, N), cl.data.x);
        if (!reflection_used) {
          specular = specular * (1.0f - reflection.a) + reflection.rgb;
          reflection_used = true;
        }
        /* A mirror: its rendered reflection replaces the traced and the probe ones. */
        if (lights.game_lighting_buf.use_indirect_specular) {
          specular = planar_probes.reflect_specular(
              specular, P, reflect(-V, N), cl.data.x, lights.planar_noise(frag_coord.xy));
        }
        light_sum[i] += specular * ao;
        break;
      }
      case CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID: {
        /* The world seen through the surface, as EEVEE without ray tracing
         * (bxdf_ggx_lightprobe_transmission): an object with thickness bends the ray in and
         * out, approximated by the inverse ratio. data: roughness, ior. */
        float ior = cl.data.y;
        /* EEVEE's curve fit of the apparent blur of GGX refraction. */
        float roughness = cl.data.x * sqrt((ior > 1.0f) ? (1.0f - 1.0f / ior) :
                                                          (clamp(1.0f - ior, 0.0f, 1.0f) * 0.64f));
        if (reader.read_thickness(gbuf.header, texel).value() != 0.0f) {
          ior = 1.0f / ior;
          /* Two transmission events: the surface color applies twice. */
          closure_color *= closure_color;
        }
        /* Dominant direction: from the refracted ray toward the inner normal as the lobe
         * widens. Total internal reflection leaves the inner normal. */
        float m = roughness * roughness;
        float smoothness = 1.0f - m;
        float3 D = mix(-N, refract(-V, N, 1.0f / ior), smoothness * (sqrt(smoothness) + m));
        D = (dot(D, D) > 1e-8f) ? normalize(D) : -N;
        light_sum[i] += sphere_probes.specular(
            lights, ddgi, ddgi_atlas, radiosity, indirect, D, roughness);
        break;
      }
      default:
        break;
    }
    radiance += light_sum[i] * closure_color;
  }

  /* Alpha is transmittance and the blend is additive: adding zero keeps what the G-Buffer pass
   * wrote. */
  frag_out.radiance = float4(radiance, 0.0f);

  if (ddgi.ddgi_buf.enabled && ddgi.ddgi_buf.debug_mode != 0) {
    /* Over black: the G-Buffer pass already added the emission. */
    float weight;
    float3 irradiance = ddgi_atlas.irradiance(ddgi, P, gbuf.surface_N(), V, weight);
    if (ddgi.ddgi_buf.debug_mode == 1) {
      frag_out.radiance.rgb = float3(weight, 1.0f - weight, 0.0f);
    }
    else if (ddgi.ddgi_buf.debug_mode == 2) {
      frag_out.radiance.rgb = irradiance;
    }
    else if (ddgi.ddgi_buf.debug_mode == 3) {
      /* Of the finest cascade. */
      int3 world_index = int3(round(ddgi_atlas.grid_position(ddgi, 0, P))) + ddgi.grid_offset(0);
      float3 offset = ddgi_atlas.probe_offset(ddgi, 0, ddgi.probe_storage_from_world(world_index));
      frag_out.radiance.rgb = abs(offset) / (0.45f * ddgi.spacing(0));
    }
    else {
      /* The finest cascade holding the point: red, green, blue. */
      frag_out.radiance.rgb = float3(0.0f);
      for (int c = 0; c < DDGI_CASCADE_COUNT; c++) {
        if (ddgi_atlas.cascade_fade(ddgi, c, ddgi_atlas.grid_position(ddgi, c, P)) > 0.0f) {
          frag_out.radiance.rgb[c % 3] = 1.0f;
          break;
        }
      }
    }
  }
}

/* -------------------------------------------------------------------- */
/**
ame Sphere capture
 * \{ */

struct Capture {
  /* Reversed depth of the prepass. */
  [[sampler(0)]] sampler2D depth_tx;
  /* Emission written by the G-Buffer pass. */
  [[sampler(1)]] sampler2D emission_tx;
  /* Third row of the camera view matrix: selects the sun cascades. */
  [[push_constant]] const float4 main_view_z;
};

[[fragment]]
void capture_frag([[resource_table]] const Capture &srt,
                  [[resource_table]] const LightData &lights,
                  [[resource_table]] const VolumeProbes &grids,
                  [[resource_table]] const DDGIUniform &ddgi,
                  [[resource_table]] const DDGIAtlas &ddgi_atlas,
                  [[resource_table]] const Radiosity &radiosity,
                  [[resource_table]] const gbuffer::Reader &reader,
                  [[resource_table]] const draw::View &views,
                  [[frag_coord]] const float4 frag_coord,
                  [[in]] const VertOut v_in,
                  [[out]] FragOut &frag_out)
{
  const ViewMatrices view = views.get(0);
  int2 texel = int2(frag_coord.xy);

  /* The prepass depth is reversed, cleared to 0 (far). */
  float depth_raw = texelFetch(srt.depth_tx, texel, 0).r;
  float depth = reverse_z::read(depth_raw);
  float3 P = view.point_screen_to_world(float3(v_in.screen_uv, depth));
  float3 V = view.world_incident_vector(P);

  /* Alpha: the distance of the surface along the capture axis, 0 for the background. The planar
   * probes trace the reflections against it, the sphere probes ignore it. */
  if (depth_raw == 0.0f) {
    /* Nothing drawn: the world along the ray of the pixel. Not toward a point of the far plane:
     * the oblique near plane of a planar capture tilts it. */
    const float2 ndc = v_in.screen_uv * 2.0f - 1.0f;
    const float3 ray = (view.winmat[3][3] == 0.0f) ?
                           float3((ndc.x + view.winmat[2][0]) / view.winmat[0][0],
                                  (ndc.y + view.winmat[2][1]) / view.winmat[1][1],
                                  -1.0f) :
                           float3(0.0f, 0.0f, -1.0f);
    const float3 D = normalize((view.viewinv * float4(ray, 0.0f)).xyz);
    frag_out.radiance = float4(lights.world_specular(D, 0.0f), 0.0f);
    return;
  }
  const float scene_depth = -view.point_world_to_view(P).z;

  float3 radiance = texelFetch(srt.emission_tx, texel, 0).rgb;

  const gbuffer::Layers gbuf = reader.read_layers(texel);
  if (gbuf.has_no_closure()) {
    frag_out.radiance = float4(radiance, scene_depth);
    return;
  }

  float3 light_sum[GBUFFER_LAYER_MAX];
  for (int i = 0; i < GBUFFER_LAYER_MAX; i++) {
    light_sum[i] = float3(0.0f);
  }
  const float3 N0 = float3(gbuf.layer[0].N);

  /* Depth along the camera axis, which selects the sun cascade. */
  float view_depth = -dot(srt.main_view_z, float4(P, 1.0f));

  for (int l = 0; l < lights.game_lighting_buf.light_count; l++) {
    GameLightData light = lights.light_buf[l];
    float3 L;
    float size;
    float3 incoming = light_incoming(light, P, L, size);
    if (all(equal(incoming, float3(0.0f))) || light.diffuse_specular == 0u) {
      continue;
    }
    float2 lobe_factor = unpackHalf2x16(light.diffuse_specular);
    if (light.shadow_index >= 0) {
      incoming *= lights.shadow(light, P, N0, view_depth);
    }
    for (int i = 0; i < GBUFFER_LAYER_MAX; i++) {
      light_sum[i] += incoming * closure_lobe(gbuf.layer[i], L, V, size, lobe_factor);
    }
  }

  const float3 Ng = gbuf.header.geometry_normal(gbuf.surface_N());
  IndirectSample indirect = Indirect::load(
      lights, grids, ddgi, ddgi_atlas, radiosity, P, V, Ng, true);
  for (int i = 0; i < GBUFFER_LAYER_MAX; i++) {
    const BsdfClosure cl = gbuf.layer[i];
    const float3 N = float3(cl.N);
    switch (cl.type) {
      case CLOSURE_BSSRDF_BURLEY_ID:
      case CLOSURE_BSDF_DIFFUSE_ID:
      case CLOSURE_BSDF_OREN_NAYAR_ID:
      case CLOSURE_BSDF_SHEEN_ID:
        light_sum[i] += Indirect::diffuse(lights, ddgi, ddgi_atlas, radiosity, indirect, N);
        break;
      case CLOSURE_BSDF_TRANSLUCENT_ID:
        light_sum[i] += Indirect::diffuse(lights, ddgi, ddgi_atlas, radiosity, indirect, -N);
        break;
      case CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID:
        light_sum[i] += Indirect::specular(
            lights, ddgi, ddgi_atlas, radiosity, indirect, reflect(-V, N), cl.data.x);
        break;
      case CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID: {
        /* data: roughness, ior. */
        float3 D = refract(-V, N, 1.0f / cl.data.y);
        /* Total internal reflection: the inner normal. */
        D = (dot(D, D) > 1e-8f) ? D : -N;
        light_sum[i] += Indirect::specular(
            lights, ddgi, ddgi_atlas, radiosity, indirect, D, cl.data.x);
        break;
      }
      default:
        break;
    }
    radiance += light_sum[i] * float3(cl.color);
  }

  frag_out.radiance = float4(radiance, scene_depth);
}

/** \} */

}  // namespace eevee_game::deferred_light

PipelineGraphic eevee_game_deferred_light(eevee_game::deferred_light::fullscreen_vert,
                                          eevee_game::deferred_light::light_frag);
PipelineGraphic eevee_game_sphere_capture_light(eevee_game::deferred_light::fullscreen_vert,
                                                eevee_game::deferred_light::capture_frag);
