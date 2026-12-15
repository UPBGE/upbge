/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Forward surface shading for the materials using the blended render method (alpha blended
 * transparency, and opaque forward materials).
 *
 * EEVEE's generated node tree evaluates the closures, the game light loop lights them: the same
 * lights, shadows and lobes as the deferred pass, plus the indirect lighting. Written
 * premultiplied: the blend is `dst = src.rgb + dst * src.a` with src.a = average
 * transmittance (monochromatic). The alpha of the target is transmittance too, and is
 * multiplied by it: an overlay pass is composited with it.
 *
 * The resources come through KernelGlobals::game (eevee_game_surface_lib.bsl.hh), which the
 * Shader to RGB node (closure_to_rgba_game_forward) reaches too.
 */
#pragma once

#include "draw_view.bsl.hh"
#include "eevee_game_light_lib.bsl.hh"
#include "eevee_game_lightprobe_lib.bsl.hh"
#include "eevee_game_ssr_lib.bsl.hh"
#include "eevee_game_surface_lib.bsl.hh"
#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_sampling_lib.bsl.hh"
#include "eevee_surf_common.bsl.hh"

namespace eevee_game {

/* Radiance leaving the surface toward the viewer: game lights and indirect light on the
 * closures of the node tree, emission. */
float3 forward_lighting(KernelGlobals &kg,
                        SurfaceLighting &game,
                        const UtilityTexture &util_tx,
                        const ShadingData &sd,
                        float2 frag_co)
{
  [[resource_table]] const eevee::PipelineConstants &pipe = kg.pipe;
  [[resource_table]] const eevee_game::LightData &lights = game.lights;
  const ViewMatrices view = kg.view.get(0);

  float3 radiance = sd.emission;

  const float3 P = sd.P;
  const float3 V = view.world_incident_vector(P);
  const float view_depth = view.z_distance(P);

  ClosureUndetermined cl[3];
  float3 light_sum[3];
  for (int i = 0; i < 3; i++) [[unroll]] {
    cl[i].type = CLOSURE_NONE_ID;
    cl[i].color = float3(0.0f);
    cl[i].N = sd.N;
    cl[i].data = float4(0.0f);
    if (pipe.closure_bin_count > i) [[static_branch]] {
      /* Color already scaled by the closure weight. */
      cl[i] = sd.closure_get_resolved(pipe, uchar(i), 1.0f);
    }
    light_sum[i] = float3(0.0f);
  }

  /* Only emission (the default splat material, an emissive surface): nothing to light. */
  bool lit = false;
  for (int i = 0; i < 3; i++) [[unroll]] {
    lit = lit || cl[i].weight() > CLOSURE_WEIGHT_CUTOFF;
  }
  if (!lit) {
    return radiance;
  }

  /* Lights outside, shadows inside: one shadow lookup per light, shared by every closure. The
   * geometric normal offsets the shadow lookup, it does not flip with normal maps. */
  int tile_base = lights.light_tile_mask_base(frag_co);
  for (int w = 0; w < lights.game_lighting_buf.word_count; w++) {
    uint mask = lights.light_tile_mask_buf[tile_base + w];
    if (lights.game_lighting_buf.capture_all_lights) {
      const int left = lights.game_lighting_buf.light_count - w * 32;
      mask = (left >= 32) ? 0xFFFFFFFFu : ((left > 0) ? ((1u << uint(left)) - 1u) : 0u);
    }
    while (mask != 0u) {
      int l = w * 32 + findLSB(mask);
      mask &= mask - 1u;
      GameLightData light = lights.light_buf[l];

      float3 L;
      float size;
      float3 incoming = light_incoming(light, P, L, size);
      if (all(equal(incoming, float3(0.0f))) || light.diffuse_specular == 0u) {
        continue;
      }
      float2 lobe_factor = unpackHalf2x16(light.diffuse_specular);
      if (light.shadow_index >= 0) {
        incoming *= lights.shadow(light, P, sd.Ng, view_depth);
      }

      for (int i = 0; i < 3; i++) {
        if (cl[i].weight() <= CLOSURE_WEIGHT_CUTOFF) {
          continue;
        }
        float lobe = 0.0f;
        const float3 N = float3(cl[i].N);
        switch (cl[i].type) {
          case CLOSURE_BSSRDF_BURLEY_ID:
          case CLOSURE_BSDF_DIFFUSE_ID:
            lobe = clamp(dot(N, L), 0.0f, 1.0f) * (M_1_PI * lobe_factor.x);
            break;
          case CLOSURE_BSDF_OREN_NAYAR_ID:
            lobe = oren_nayar_lobe(N, L, V, cl[i].data.x) * lobe_factor.x;
            break;
          case CLOSURE_BSDF_SHEEN_ID:
            lobe = sheen_lobe(N, L, V, cl[i].data.x) * lobe_factor.x;
            break;
          case CLOSURE_BSDF_TRANSLUCENT_ID:
            lobe = clamp(-dot(N, L), 0.0f, 1.0f) * (M_1_PI * lobe_factor.x);
            break;
          case CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID:
            lobe = ggx_lobe(N, L, V, to_closure_reflection(cl[i]).roughness, size) * lobe_factor.y;
            break;
          default:
            /* Refraction: what is behind comes through the transmittance. */
            break;
        }
        light_sum[i] += incoming * lobe;
      }
    }
  }

  /* The screen-space reflection is traced for the first reflection closure only, as in the
   * deferred pass. */
  bool reflection_used = false;
  IndirectSample indirect = Indirect::load(
      lights, game.grids, game.ddgi, game.ddgi_atlas, game.radiosity, P, V, sd.Ng, false);
  for (int i = 0; i < 3; i++) {
    if (cl[i].weight() <= CLOSURE_WEIGHT_CUTOFF) {
      continue;
    }
    const float3 N = float3(cl[i].N);
    /* Indirect light, as in the deferred pass (no AO here). */
    switch (cl[i].type) {
      case CLOSURE_BSSRDF_BURLEY_ID:
      case CLOSURE_BSDF_DIFFUSE_ID:
      case CLOSURE_BSDF_OREN_NAYAR_ID:
      case CLOSURE_BSDF_SHEEN_ID:
        light_sum[i] += Indirect::diffuse(
            lights, game.ddgi, game.ddgi_atlas, game.radiosity, indirect, N);
        break;
      case CLOSURE_BSDF_TRANSLUCENT_ID:
        light_sum[i] += Indirect::diffuse(
            lights, game.ddgi, game.ddgi_atlas, game.radiosity, indirect, -N);
        break;
      case CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID: {
        float roughness = to_closure_reflection(cl[i]).roughness;
        float3 specular = game.sphere_probes.specular(lights,
                                                      game.ddgi,
                                                      game.ddgi_atlas,
                                                      game.radiosity,
                                                      indirect,
                                                      reflect(-V, N),
                                                      roughness);
        /* The game always binds the HiZ (use_ambient_occlusion). */
        if (pipe.use_ambient_occlusion) [[static_branch]] {
          if (lights.game_lighting_buf.use_ssr && !reflection_used) {
            reflection_used = true;
            /* The opaque radiance was copied after the opaque lighting of this frame, with this
             * camera: no reprojection. */
            const float4x4 viewproj = view.winmat * view.viewmat;
            const float4x4 viewprojinv = view.viewinv * view.wininv;
            float noise = fract(52.9829189f *
                                fract(dot(frag_co, float2(0.06711056f, 0.00583715f))));
            float4 reflection = ssr_trace(
                kg.hiz.hiz_tx,
                game.scene_color_tx,
                P,
                N,
                roughness,
                noise,
                view.position(),
                viewproj,
                viewprojinv,
                viewproj,
                float2(lights.game_lighting_buf.volume_z_near, lights.game_lighting_buf.z_far),
                float2(lights.game_lighting_buf.render_extent),
                kg.uniforms.uniform_buf.hiz.uv_scale,
                lights.game_lighting_buf.ssr_max_steps,
                lights.game_lighting_buf.ssr_thickness,
                lights.game_lighting_buf.ssr_max_roughness);
            specular = specular * (1.0f - reflection.a) + reflection.rgb;
          }
        }
        /* A mirror: its rendered reflection replaces the traced and the probe ones. */
        if (lights.game_lighting_buf.use_indirect_specular) {
          specular = game.planar_probes.reflect_specular(
              specular, P, reflect(-V, N), roughness, lights.planar_noise(frag_co));
        }
        light_sum[i] += specular;
        break;
      }
      case CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID: {
        /* As EEVEE without ray traced refraction: the world seen through the surface, along the
         * refracted direction (through the thickness sphere or slab when there is one). */
        LightProbeRay ray = BsdfClosure::make(cl[i]).lightprobe_ray(util_tx, V, sd.thickness);
        light_sum[i] += game.sphere_probes.specular(lights,
                                                    game.ddgi,
                                                    game.ddgi_atlas,
                                                    game.radiosity,
                                                    indirect,
                                                    ray.dominant_direction,
                                                    ray.perceptual_roughness);
        if (sd.thickness.value() != 0.0f) {
          /* Two transmission events: the surface color applies twice. */
          cl[i].color *= cl[i].color;
        }
        break;
      }
      default:
        break;
    }
    radiance += light_sum[i] * float3(cl[i].color);
  }
  return radiance;
}

float3 forward_radiance(KernelGlobals &kg, const ShadingData &sd, float2 frag_co)
{
  [[resource_table]] const eevee::PipelineConstants &pipe = kg.pipe;
  float3 radiance = sd.emission;
  if (pipe.use_game_lighting) [[static_branch]] {
    if (!pipe.is_occupancy_pipe) [[static_branch]] {
      [[resource_table]] SurfaceLighting &game = kg.game;
      [[resource_table]] const UtilityTexture &util_tx = kg.util_tx;
      radiance = forward_lighting(kg, game, util_tx, sd, frag_co);
    }
  }
  return radiance;
}

}  // namespace eevee_game

/* Shader to RGB: the lit closures of the tree so far. */
float4 closure_to_rgba_game_forward(KernelGlobals &kg, ShadingData &sd, Closure /*cl_unused*/)
{
  [[resource_table]] const eevee::Sampling &sampling = kg.sampling;
  [[resource_table]] const UtilityTexture &util_tx = kg.util_tx;
  float4 out_color = float4(eevee_game::forward_radiance(kg, sd, sd.frag_co.xy),
                            saturate(1.0f - average(sd.transmittance)));

  /* Reset for the next closure tree. */
  float noise = util_tx.fetch(sd.frag_co.xy, UTIL_BLUE_NOISE_LAYER).r;
  float closure_rand = fract(noise + sampling.rng_1D_get(SAMPLING_CLOSURE));
  closure_weights_reset(kg, sd, closure_rand);

  return out_color;
}

namespace eevee_game {

struct SurfaceForwardFragOut {
  [[frag_color(0)]] float4 radiance;
};

[[fragment]] [[early_fragment_tests]]
void surf_forward(
    [[resource_table]] KernelGlobals &kg,
    [[resource_table]] eevee::PipelineConstants &pipe,
    [[resource_table]] const draw::View &views,
    [[resource_table]] const eevee::Uniform &uni,
    [[resource_table]] const eevee::Sampling &sampling,
    [[resource_table]] const UtilityTexture &util_tx,
    [[in]] const eevee::VertOutCommon &interp,
    [[in]] [[condition(is_curves)]] const eevee::VertOutCurves &curves_interp,
    [[in]] [[condition(is_pointcloud)]] const eevee::VertOutPointcloud &ptcloud_interp,
    [[in]] [[condition(is_gsplat)]] const eevee::VertOutGSplat &gsplat_interp,
    [[frag_coord]] const float4 frag_co,
    [[out]] SurfaceForwardFragOut &frag_out,
    [[bary_coord]] [[condition(use_barycentric)]] const float3 bary_co,
    [[front_facing]] const bool front_face)
{
  const ViewMatrices view = views.get(0);

  float3 barycentric_co = float3(0.0f);
  if (pipe.use_barycentric) [[static_branch]] {
    barycentric_co = bary_co;
  }

  ShadingData sd = eevee::init_globals(pipe, uni, interp, view, front_face, frag_co);
  if (pipe.is_mesh) [[static_branch]] {
    eevee::init_globals_mesh(interp, sd, barycentric_co);
  }
  else if (pipe.is_curves) [[static_branch]] {
    eevee::init_globals_curves(interp, curves_interp, sd, view);
  }
  else if (pipe.is_pointcloud) [[static_branch]] {
    eevee::init_globals_pointcloud(ptcloud_interp, sd);
  }

  float noise = util_tx.fetch(frag_co.xy, UTIL_BLUE_NOISE_LAYER).r;
  float closure_rand = fract(noise + sampling.rng_1D_get(SAMPLING_CLOSURE));

  fragment_displacement(kg, sd);

  sd.thickness = Thickness::from(nodetree_thickness(kg, sd),
                                 ThicknessMode(kg.nt.node_tree.thickness_mode));

  nodetree_surface(kg, sd, closure_rand);

  /* A splat is a gaussian falloff over its quad, times its opacity: coverage of the blend, and
   * the same factor on the premultiplied radiance. */
  float gsplat_alpha = 1.0f;
  if (pipe.is_gsplat) [[static_branch]] {
    gsplat_alpha = draw::gsplat::evaluate_gaussian(gsplat_interp.billboard_co,
                                                   gsplat_interp.opacity);
    sd.transmittance = float3(1.0f) - gsplat_alpha * saturate(float3(1.0f) - sd.transmittance);
    /* The rim of the quad: under what the 8 bit target can hold, the lighting is not worth it. */
    if (gsplat_alpha < 1.0f / 255.0f) {
      gpu_discard_fragment();
    }
  }

  float3 radiance = forward_radiance(kg, sd, frag_co.xy) * gsplat_alpha;

  eObjectInfoFlag ob_flag = kg.object_infos_get(sd).flag;
  if (flag_test(ob_flag, OBJECT_HOLDOUT)) {
    sd.holdout = 1.0f - average(sd.transmittance);
  }
  sd.holdout = saturate(sd.holdout);
  radiance *= 1.0f - sd.holdout;

  float coverage = saturate(1.0f - average(sd.transmittance));

  /* Fog between the camera and the surface, already integrated in the froxel grid (the resolve
   * pass gave the same to the opaque pixels). The surface light is dimmed by the transmittance T
   * in front of it, per channel. Under it, the color composited earlier already holds the
   * in-scatter S of that same segment; the blend keeps (1 - coverage) of it, so the surface adds
   * back coverage * S. Premultiplied result: T C + coverage S. */
  if (pipe.use_game_lighting) [[static_branch]] {
    [[resource_table]] SurfaceLighting &game = kg.game;
    const GameLightingData lighting = game.lights.game_lighting_buf;
    if (lighting.use_volume) {
      float z = -view.point_world_to_view(sd.P).z;
      float w = saturate(log(max(z, lighting.volume_z_near) / lighting.volume_z_near) *
                         lighting.volume_log_inv);
      float3 uvw = float3(frag_co.xy / float2(lighting.render_extent), w);
      radiance = radiance * texture(game.volume_transmittance_tx, uvw).rgb +
                 texture(game.volume_tx, uvw).rgb * coverage;
    }
  }

  frag_out.radiance = float4(radiance, 1.0f - coverage);
}

}  // namespace eevee_game
