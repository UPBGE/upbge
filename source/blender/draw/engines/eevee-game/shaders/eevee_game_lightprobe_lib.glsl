/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Indirect lighting of the surfaces: the irradiance grids of the light probes where there are
 * some, the world lighting elsewhere and when there is none.
 *
 * A pixel samples the grids once (`indirect_load`), each closure evaluates the sample in its
 * own direction. Reflections come from the sphere probes containing the point and the world,
 * each scaled down where the grids see less light than it captured, as EEVEE normalizes its
 * reflection probes: a room lit through a window does not reflect the full sky.
 *
 * The sphere probes are read where GAME_SPHERE_PROBES is defined (eevee_game_sphere_probe_data);
 * their own capture does without, it would read itself.
 */

#include "infos/eevee_game_infos.hh"

SHADER_LIBRARY_CREATE_INFO(eevee_game_light_data)
SHADER_LIBRARY_CREATE_INFO(eevee_game_volume_probe_data)

#include "draw_math_geom_lib.glsl"
#include "eevee_game_ddgi_lib.glsl"
#include "eevee_game_gi_radiosity_lib.glsl"
#include "eevee_game_light_lib.glsl"
#include "eevee_lightprobe_volume_eval_lib.glsl"
#include "eevee_spherical_harmonics.bsl.hh"

struct IndirectSample {
  float3 P;
  /* Lambertian radiance of the grids at the shading point. */
  SphericalHarmonicL1<float4> irradiance;
  /* False: no grid in the scene, the world lighting is evaluated instead. */
  bool use_grids;
  /* Ambient term of the light at P: of the grids, or of the world without grids. */
  float ambient;
  /* Dynamic probes (DDGI): how much of the diffuse light they give, 0 outside their grid. The
   * light probes and the world give the rest. */
  float ddgi_weight;
  /* The DDGI light for the geometric normal: the shading normal of flat surfaces reuses it. */
  float3 ddgi;
  /* Patch radiosity: it gives all of the diffuse light, the light probes and the world none.
   * `radiosity` is its light along Ng, as world_diffuse(). */
  bool use_radiosity;
  float3 radiosity;
  float3 V;
  float3 Ng;
};

/* Ambient term of the world harmonics, in the unit of EEVEE's L0 (see
 * `eevee_game_volume_probe_world_comp.glsl`), summed over the channels. */
float world_ambient()
{
  return (world_sh_buf[0].x + world_sh_buf[1].x + world_sh_buf[2].x) *
         (0.282094792f * 4.0f * M_PI);
}

/* EEVEE's `lightprobe_volume_sample()` once the grid is chosen: biased, validity weighted
 * trilinear sample of grid `index` at P. */
SphericalHarmonicL1<float4> volume_grid_sample(int index, float3 P, float3 V, float3 Ng)
{
  VolumeProbeData grid_data = grids_infos_buf[index];
  float3 lP;
  lightprobe_volume_grid_local_coord(grid_data, P, lP);

  float3x3 world_to_grid_transposed = to_float3x3(grid_data.world_to_grid_transposed);
  float3 lNg = safe_normalize(Ng * world_to_grid_transposed);
  float3 lV = safe_normalize(V * world_to_grid_transposed);
  lP += lNg * grid_data.normal_bias;
  lP += lV * grid_data.view_bias;

  int3 brick_coord = lightprobe_volume_grid_brick_coord(lP);
  int brick_index = lightprobe_volume_grid_brick_index_get(grid_data, brick_coord);
  IrradianceBrick brick = irradiance_brick_unpack(bricks_infos_buf[brick_index]);
  float3 brick_lP = lightprobe_volume_grid_brick_local_coord(lP, brick_coord);
  brick_lP = lightprobe_volume_grid_bias_sample_coord(grid_data, brick.atlas_coord, brick_lP, lNg);
  float3 atlas_coord = float3(float2(brick.atlas_coord), 0.0f) + brick_lP;
  return lightprobe_volume_sample_atlas(irradiance_atlas_tx, atlas_coord);
}

/**
 * Irradiance at P: the smallest grid containing it, blended toward the next one (or the world)
 * over the last cells before its border. EEVEE picks one of the two at random per sample in the
 * same band, which its accumulation averages; without accumulation that is noise, hence the
 * blend, which costs a second sample in the band only.
 */
SphericalHarmonicL1<float4> volume_sample(float3 P, float3 V, float3 Ng)
{
  int inner = -1;
  int outer = -1;
  float inner_weight = 1.0f;
  for (int i = 0; i < IRRADIANCE_GRID_MAX; i++) {
    if (grids_infos_buf[i].grid_size_padded.x == -1) {
      /* The last grid, the world, contains everything. */
      if (inner == -1) {
        inner = i - 1;
      }
      else {
        outer = i - 1;
      }
      break;
    }
    float3 lP;
    if (!lightprobe_volume_grid_local_coord(grids_infos_buf[i], P, lP)) {
      continue;
    }
    if (inner == -1) {
      inner = i;
      float distance_to_border = reduce_min(
          min(lP, float3(grids_infos_buf[i].grid_size_padded) - lP));
      /* EEVEE's band: 0.5 cell of padding, then up to 0.75 more. */
      inner_weight = saturate((distance_to_border - 0.5f) / 0.75f);
      if (inner_weight >= 1.0f) {
        break;
      }
    }
    else {
      outer = i;
      break;
    }
  }

  SphericalHarmonicL1<float4> sh = volume_grid_sample(inner, P, V, Ng);
  if (outer != -1 && inner_weight < 1.0f) {
    sh = spherical_harmonics::mul(sh, inner_weight);
    sh = spherical_harmonics::madd(
        volume_grid_sample(outer, P, V, Ng), 1.0f - inner_weight, sh);
  }
  return sh;
}

/* P: shading point. V: toward the camera. Ng: geometric normal (biases). */
IndirectSample indirect_load(float3 P, float3 V, float3 Ng)
{
  IndirectSample samp;
  samp.P = P;
  samp.V = V;
  samp.Ng = Ng;
  samp.use_grids = game_lighting_buf.volume_probe_count > 0;
  if (samp.use_grids) {
    samp.irradiance = volume_sample(P, V, Ng);
    samp.ambient = samp.irradiance.L0.M0.r + samp.irradiance.L0.M0.g +
                   samp.irradiance.L0.M0.b;
  }
  else {
    samp.irradiance.L0.M0 = float4(0.0f);
    samp.irradiance.L1.Mn1 = float4(0.0f);
    samp.irradiance.L1.M0 = float4(0.0f);
    samp.irradiance.L1.Mp1 = float4(0.0f);
    samp.ambient = world_ambient();
  }

  /* The dynamic probes take over inside their grid. Their ambient term, for the normalization
   * of the reflections: the world's, scaled by what the probes see around the normal over what
   * the world alone gives there. The back side of the surface is not sampled: it faces the
   * inside of the object, where the probes are disabled. */
  samp.ddgi_weight = 0.0f;
  samp.ddgi = float3(0.0f);
  samp.use_radiosity = gi_radiosity_enabled();
  samp.radiosity = float3(0.0f);
  if (samp.use_radiosity) {
#ifdef MAT_FORWARD
    /* Transparent surfaces are not baked: the probe volume. */
    samp.radiosity = gi_radiosity_irradiance(P, Ng) * M_1_PI;
#else
    /* The baked patch under the point, the probe volume where there is none (dynamic objects).
     */
    samp.radiosity = gi_radiosity_surface(P, Ng, -1.0f) * M_1_PI;
#endif
    samp.use_grids = false;
    const float3 luma = float3(0.2126f, 0.7152f, 0.0722f);
    float ratio = dot(samp.radiosity, luma) / max(dot(world_diffuse(Ng), luma), 1e-6f);
    samp.ambient = world_ambient() * ratio;
  }
  else if (ddgi_buf.enabled) {
    float weight;
    float3 ddgi = ddgi_irradiance(P, Ng, V, weight);
    samp.ddgi_weight = weight;
    samp.ddgi = ddgi;
    if (weight > 0.0f) {
      const float3 luma = float3(0.2126f, 0.7152f, 0.0722f);
      float ratio = dot(ddgi, luma) / max(dot(world_diffuse(Ng), luma), 1e-6f);
      samp.ambient = mix(samp.ambient, world_ambient() * ratio, weight);
    }
  }
  return samp;
}

/* Light reflected by a white Lambertian surface of normal N. */
float3 indirect_diffuse_probes(IndirectSample samp, float3 N)
{
  if (samp.use_grids) {
    return samp.irradiance.evaluate_lambert(N).rgb;
  }
  return world_diffuse(N);
}

float3 indirect_diffuse(IndirectSample samp, float3 N)
{
  /* Global Illumination off: only the lights and the emission. */
  if (!game_lighting_buf.use_indirect_diffuse) {
    return float3(0.0f);
  }
  if (samp.use_radiosity) {
    /* The patch light is for the side the surface faces: shading normals bent by a normal map
     * keep it, the back side (translucency) reads the probe volume. */
    if (dot(N, samp.Ng) > 0.0f) {
      return samp.radiosity;
    }
    return gi_radiosity_irradiance(samp.P, N) * M_1_PI;
  }
  if (samp.ddgi_weight > 0.0f) {
    float weight = samp.ddgi_weight;
    float3 ddgi = samp.ddgi;
    if (dot(N, samp.Ng) < 0.999f) {
      ddgi = ddgi_irradiance(samp.P, N, samp.V, weight);
    }
    if (weight >= 1.0f) {
      return ddgi;
    }
    return mix(indirect_diffuse_probes(samp, N), ddgi, weight);
  }
  return indirect_diffuse_probes(samp, N);
}

/* Scale of a reflection captured where the ambient light was `captured_ambient`: what the
 * grids see at the shading point over it, at most 1. As EEVEE, it only darkens. */
float specular_normalization(IndirectSample samp, float captured_ambient)
{
  return saturate(samp.ambient / max(captured_ambient, 1e-6f));
}

#ifdef GAME_SPHERE_PROBES
/* Ambient of the capture in layer `layer`, as world_ambient(). */
float sphere_probe_ambient(int layer)
{
  return (sphere_probe_sh_buf[layer * 4 + 0].x + sphere_probe_sh_buf[layer * 4 + 1].x +
          sphere_probe_sh_buf[layer * 4 + 2].x) *
         (0.282094792f * 4.0f * M_PI);
}

/* Direction to look up in the capture of `probe` for a ray leaving P in direction R: where the
 * ray leaves the parallax volume, seen from the capture point (EEVEE's
 * lightprobe_sphere_parallax()). */
float3 sphere_probe_parallax(GameSphereProbeData probe, float3 P, float3 R)
{
  float3x3 rot = float3x3(probe.world_to_probe_x.xyz,
                          probe.world_to_probe_y.xyz,
                          probe.world_to_probe_z.xyz);
  /* In parallax space, where the parallax volume is the unit sphere or cube. The rows of the
   * transform as columns: R * rot is the transformed direction. */
  float3 lP = float3(dot(probe.world_to_probe_x, float4(P, 1.0f)),
                     dot(probe.world_to_probe_y, float4(P, 1.0f)),
                     dot(probe.world_to_probe_z, float4(P, 1.0f))) /
              probe.parallax_distance;
  float3 lR = (R * rot) / probe.parallax_distance;
  float dist = (probe.parallax_shape == 0) ? line_unit_sphere_intersect_dist(lP, lR) :
                                             line_unit_box_intersect_dist(lP, lR);
  /* lP + dist * lR is the transform of P + dist * R. */
  return P + R * dist - probe.location;
}

/* Influence of `probe` at P: 1 inside, fading to 0 over the falloff at its border. */
float sphere_probe_weight(GameSphereProbeData probe, float3 P)
{
  float3 lP = float3(dot(probe.world_to_probe_x, float4(P, 1.0f)),
                     dot(probe.world_to_probe_y, float4(P, 1.0f)),
                     dot(probe.world_to_probe_z, float4(P, 1.0f)));
  float gradient = (probe.influence_shape == 0) ? length(lP) : reduce_max(abs(lP));
  return saturate(probe.influence_bias - gradient * probe.influence_scale);
}
#endif

/* Light reflected in direction R by a GGX lobe of the given perceptual roughness: the sphere
 * probes containing the point, smallest first, each taking its weight of what the smaller ones
 * left, then the world. Each normalized by the ambient light of the point (see
 * specular_normalization()). The rough lobes fade to the grid lighting, as EEVEE does past the
 * roughness its probes are filtered for. EEVEE picks one probe at random per sample in the
 * overlaps, which its accumulation averages: the blend is what it converges to. */
float3 indirect_specular(IndirectSample samp, float3 R, float roughness)
{
  /* Reflections off: only the highlights of the lights. */
  if (!game_lighting_buf.use_indirect_specular) {
    return float3(0.0f);
  }
  float3 radiance = float3(0.0f);
  float remaining = 1.0f;
#ifdef GAME_SPHERE_PROBES
  for (int i = 0; i < game_lighting_buf.sphere_probe_count && remaining > 1e-3f; i++) {
    GameSphereProbeData probe = sphere_probe_buf[i];
    float weight = sphere_probe_weight(probe, samp.P);
    if (weight <= 0.0f) {
      continue;
    }
    float3 L = sphere_probe_parallax(probe, samp.P, R);
    radiance += probe_specular(probe.layer, L, roughness) *
                (specular_normalization(samp, sphere_probe_ambient(probe.layer)) * weight *
                 remaining);
    remaining *= 1.0f - weight;
  }
#endif
  if (remaining > 0.0f) {
    radiance += world_specular(R, roughness) *
                (specular_normalization(samp, world_ambient()) * remaining);
  }
  if (samp.use_grids || samp.ddgi_weight > 0.0f || samp.use_radiosity) {
    float fac = saturate((roughness - SPHERE_PROBE_MIX_START_ROUGHNESS) /
                         (SPHERE_PROBE_MIX_END_ROUGHNESS - SPHERE_PROBE_MIX_START_ROUGHNESS));
    if (fac > 0.0f) {
      radiance = mix(radiance, indirect_diffuse(samp, R), fac);
    }
  }
  return radiance;
}
