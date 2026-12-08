/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Indirect lighting of the surfaces: the irradiance grids of the light probes where there are
 * some, the world lighting elsewhere and when there is none.
 *
 * A pixel samples the grids once (`Indirect::load`), each closure evaluates the sample in its
 * own direction. Reflections come from the sphere probes containing the point and the world,
 * each scaled down where the grids see less light than it captured, as EEVEE normalizes its
 * reflection probes: a room lit through a window does not reflect the full sky.
 *
 * The sphere probes are read by the passes that bind them (`SphereProbes::specular`); their own
 * capture does without, it would read itself.
 */

#include "draw_math_geom.bsl.hh"
#include "draw_view.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_game_ddgi_lib.bsl.hh"
#include "eevee_game_gi_radiosity_lib.bsl.hh"
#include "eevee_game_light_lib.bsl.hh"
#include "eevee_game_shader_defines.hh"
#include "eevee_game_shader_shared.hh"
#include "eevee_lightprobe_shared.hh"
#include "eevee_lightprobe_volume.bsl.hh"
#include "gpu_shader_compat.hh"
#include "gpu_shader_math_base.bsl.hh"
#include "gpu_shader_math_constants.bsl.hh"
#include "gpu_shader_math_matrix_conversion.bsl.hh"
#include "gpu_shader_math_spherical_harmonics.bsl.hh"
#include "gpu_shader_math_vector_reduce.bsl.hh"
#include "gpu_shader_math_vector_safe.bsl.hh"

namespace eevee_game {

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

/* The irradiance grids of the light probes, EEVEE's (VolumeProbeModule). The bricks are one
 * storage slot above EEVEE's, which the world harmonics of the light data take. */
struct VolumeProbes {
  [[uniform(IRRADIANCE_GRID_BUF_SLOT)]] VolumeProbeData (&grids_infos_buf)[IRRADIANCE_GRID_MAX];
  [[storage(5, read)]] const uint (&bricks_infos_buf)[];
  [[sampler(VOLUME_PROBE_TEX_SLOT)]] sampler3D irradiance_atlas_tx;

  SphericalHarmonicL1<float4> sample_atlas(float3 atlas_coord) const
  {
    float4 texture_coord = float4(atlas_coord, float(IRRADIANCE_GRID_BRICK_SIZE)) /
                           float3(textureSize(irradiance_atlas_tx, 0)).xyzz;
    SphericalHarmonicL1<float4> sh;
    sh.L0.M0 = textureLod(irradiance_atlas_tx, texture_coord.xyz, 0.0f);
    texture_coord.z += texture_coord.w;
    sh.L1.Mn1 = textureLod(irradiance_atlas_tx, texture_coord.xyz, 0.0f);
    texture_coord.z += texture_coord.w;
    sh.L1.M0 = textureLod(irradiance_atlas_tx, texture_coord.xyz, 0.0f);
    texture_coord.z += texture_coord.w;
    sh.L1.Mp1 = textureLod(irradiance_atlas_tx, texture_coord.xyz, 0.0f);
    return sh;
  }

  /* EEVEE's grid sample once the grid is chosen: biased, validity weighted trilinear sample of
   * grid `index` at P. */
  SphericalHarmonicL1<float4> grid_sample(int index, float3 P, float3 V, float3 Ng) const
  {
    VolumeProbeData grid_data = grids_infos_buf[index];
    float3 lP;
    eevee::lightprobe::volume::grid_local_coord(grid_data, P, lP);

    float3x3 world_to_grid_transposed = to_float3x3(grid_data.world_to_grid_transposed);
    float3 lNg = safe_normalize(Ng * world_to_grid_transposed);
    float3 lV = safe_normalize(V * world_to_grid_transposed);
    lP += lNg * grid_data.normal_bias;
    lP += lV * grid_data.view_bias;

    int3 brick_coord = eevee::lightprobe::volume::grid_brick_coord(lP);
    int brick_index = eevee::lightprobe::volume::grid_brick_index_get(grid_data, brick_coord);
    IrradianceBrick brick = irradiance_brick_unpack(bricks_infos_buf[brick_index]);
    float3 brick_lP = eevee::lightprobe::volume::grid_brick_local_coord(lP, brick_coord);
    brick_lP = eevee::lightprobe::volume::grid_bias_sample_coord(
        irradiance_atlas_tx, grid_data, brick.atlas_coord, brick_lP, lNg);
    float3 atlas_coord = float3(float2(brick.atlas_coord), 0.0f) + brick_lP;
    return sample_atlas(atlas_coord);
  }

  /**
   * Irradiance at P: the smallest grid containing it, blended toward the next one (or the
   * world) over the last cells before its border. EEVEE picks one of the two at random per
   * sample in the same band, which its accumulation averages; without accumulation that is
   * noise, hence the blend, which costs a second sample in the band only.
   */
  SphericalHarmonicL1<float4> irradiance(float3 P, float3 V, float3 Ng) const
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
      if (!eevee::lightprobe::volume::grid_local_coord(grids_infos_buf[i], P, lP)) {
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

    SphericalHarmonicL1<float4> sh = grid_sample(inner, P, V, Ng);
    if (outer != -1 && inner_weight < 1.0f) {
      SphericalHarmonicL1<float4> sh_outer = grid_sample(outer, P, V, Ng);
      sh.L0.M0 = mix(sh_outer.L0.M0, sh.L0.M0, inner_weight);
      sh.L1.Mn1 = mix(sh_outer.L1.Mn1, sh.L1.Mn1, inner_weight);
      sh.L1.M0 = mix(sh_outer.L1.M0, sh.L1.M0, inner_weight);
      sh.L1.Mp1 = mix(sh_outer.L1.Mp1, sh.L1.Mp1, inner_weight);
    }
    return sh;
  }
};

/* Ambient term of the world harmonics, in the unit of EEVEE's L0 (see
 * `eevee_game_world.bsl.hh`), summed over the channels. */
float world_ambient(const LightData &lights)
{
  return (lights.world_sh_buf[0].x + lights.world_sh_buf[1].x + lights.world_sh_buf[2].x) *
         (0.282094792f * 4.0f * M_PI);
}

/* Scale of a reflection captured where the ambient light was `captured_ambient`: what the
 * grids see at the shading point over it, at most 1. As EEVEE, it only darkens. */
float specular_normalization(IndirectSample samp, float captured_ambient)
{
  return saturate(samp.ambient / max(captured_ambient, 1e-6f));
}

/* Light reflected by a white Lambertian surface of normal N, from the grids or the world. */
float3 indirect_diffuse_probes(const LightData &lights, IndirectSample samp, float3 N)
{
  if (samp.use_grids) {
    return samp.irradiance.evaluate_lambert(N).rgb;
  }
  return lights.world_diffuse(N);
}

/* The resources of the indirect lighting: the light probe grids, the dynamic probes and the
 * radiosity are bound by every pass that lights surfaces. */
struct Indirect {
  /* P: shading point. V: toward the camera. Ng: geometric normal (biases). `baked_surface`: the
   * point may be on a surface the radiosity baked (not the transparent surfaces). */
  static IndirectSample load(const LightData &lights,
                             const VolumeProbes &grids,
                             const DDGIUniform &ddgi,
                             const DDGIAtlas &ddgi_atlas,
                             const Radiosity &radiosity,
                             float3 P,
                             float3 V,
                             float3 Ng,
                             bool baked_surface)
  {
    IndirectSample samp;
    samp.P = P;
    samp.V = V;
    samp.Ng = Ng;
    samp.use_grids = lights.game_lighting_buf.volume_probe_count > 0;
    if (samp.use_grids) {
      samp.irradiance = grids.irradiance(P, V, Ng);
      samp.ambient = samp.irradiance.L0.M0.r + samp.irradiance.L0.M0.g + samp.irradiance.L0.M0.b;
    }
    else {
      samp.irradiance.L0.M0 = float4(0.0f);
      samp.irradiance.L1.Mn1 = float4(0.0f);
      samp.irradiance.L1.M0 = float4(0.0f);
      samp.irradiance.L1.Mp1 = float4(0.0f);
      samp.ambient = world_ambient(lights);
    }

    /* The dynamic probes take over inside their grid. Their ambient term, for the
     * normalization of the reflections: the world's, scaled by what the probes see around the
     * normal over what the world alone gives there. The back side of the surface is not
     * sampled: it faces the inside of the object, where the probes are disabled. */
    samp.ddgi_weight = 0.0f;
    samp.ddgi = float3(0.0f);
    samp.use_radiosity = radiosity.gi_radiosity_enabled();
    samp.radiosity = float3(0.0f);
    const float3 luma = float3(0.2126f, 0.7152f, 0.0722f);
    if (samp.use_radiosity) {
      /* The baked patch under the point, the probe volume where there is none (dynamic
       * objects). Transparent surfaces are not baked: the probe volume. */
      samp.radiosity = (baked_surface ? radiosity.gi_radiosity_surface(P, Ng, -1.0f) :
                                        radiosity.gi_radiosity_irradiance(P, Ng)) *
                       M_1_PI;
      samp.use_grids = false;
      float ratio = dot(samp.radiosity, luma) / max(dot(lights.world_diffuse(Ng), luma), 1e-6f);
      samp.ambient = world_ambient(lights) * ratio;
    }
    else if (ddgi.ddgi_buf.enabled) {
      float weight;
      float3 ddgi_light = ddgi_atlas.irradiance(ddgi, P, Ng, V, weight);
      samp.ddgi_weight = weight;
      samp.ddgi = ddgi_light;
      if (weight > 0.0f) {
        float ratio = dot(ddgi_light, luma) / max(dot(lights.world_diffuse(Ng), luma), 1e-6f);
        samp.ambient = mix(samp.ambient, world_ambient(lights) * ratio, weight);
      }
    }
    return samp;
  }

  static float3 diffuse(const LightData &lights,
                        const DDGIUniform &ddgi,
                        const DDGIAtlas &ddgi_atlas,
                        const Radiosity &radiosity,
                        IndirectSample samp,
                        float3 N)
  {
    /* Global Illumination off: only the lights and the emission. */
    if (!lights.game_lighting_buf.use_indirect_diffuse) {
      return float3(0.0f);
    }
    if (samp.use_radiosity) {
      /* The patch light is for the side the surface faces: shading normals bent by a normal
       * map keep it, the back side (translucency) reads the probe volume. */
      if (dot(N, samp.Ng) > 0.0f) {
        return samp.radiosity;
      }
      return radiosity.gi_radiosity_irradiance(samp.P, N) * M_1_PI;
    }
    if (samp.ddgi_weight > 0.0f) {
      float weight = samp.ddgi_weight;
      float3 ddgi_light = samp.ddgi;
      if (dot(N, samp.Ng) < 0.999f) {
        ddgi_light = ddgi_atlas.irradiance(ddgi, samp.P, N, samp.V, weight);
      }
      if (weight >= 1.0f) {
        return ddgi_light;
      }
      return mix(indirect_diffuse_probes(lights, samp, N), ddgi_light, weight);
    }
    return indirect_diffuse_probes(lights, samp, N);
  }

  /* Light reflected in direction R by a GGX lobe of the given perceptual roughness, the part
   * the world gives: what the sphere probes left of it, `remaining`, added to their
   * `radiance` (see SphereProbes::specular()). Normalized by the ambient light of the point (see
   * specular_normalization()). The rough lobes fade to the grid lighting, as EEVEE does past the
   * roughness its probes are filtered for. */
  static float3 specular(const LightData &lights,
                         const DDGIUniform &ddgi,
                         const DDGIAtlas &ddgi_atlas,
                         const Radiosity &radiosity,
                         IndirectSample samp,
                         float3 R,
                         float roughness,
                         float3 radiance = float3(0.0f),
                         float remaining = 1.0f)
  {
    /* Reflections off: only the highlights of the lights. */
    if (!lights.game_lighting_buf.use_indirect_specular) {
      return float3(0.0f);
    }
    if (remaining > 0.0f) {
      radiance += lights.world_specular(R, roughness) *
                  (specular_normalization(samp, world_ambient(lights)) * remaining);
    }
    if (samp.use_grids || samp.ddgi_weight > 0.0f || samp.use_radiosity) {
      float fac = saturate((roughness - SPHERE_PROBE_MIX_START_ROUGHNESS) /
                           (SPHERE_PROBE_MIX_END_ROUGHNESS - SPHERE_PROBE_MIX_START_ROUGHNESS));
      if (fac > 0.0f) {
        radiance = mix(radiance, diffuse(lights, ddgi, ddgi_atlas, radiosity, samp, R), fac);
      }
    }
    return radiance;
  }
};

/* Sphere probes (SphereProbeModule): their placement and the harmonics of their captures (4
 * float4 per radiance layer, see `eevee_game_world.bsl.hh`), for the normalization of the
 * reflections. Their radiance is in the array of the light data. EEVEE's planar probe buffer
 * slot and its light culling storage slot, unused here. */
struct SphereProbes {
  [[uniform(PLANAR_PROBE_BUF_SLOT)]] GameSphereProbeData (
      &sphere_probe_buf)[GAME_SPHERE_PROBE_MAX];
  [[storage(LIGHT_CULL_BUF_SLOT, read)]] const float4 (&sphere_probe_sh_buf)[];

  /* Ambient of the capture in layer `layer`, as world_ambient(). */
  float ambient(int layer) const
  {
    return (sphere_probe_sh_buf[layer * 4 + 0].x + sphere_probe_sh_buf[layer * 4 + 1].x +
            sphere_probe_sh_buf[layer * 4 + 2].x) *
           (0.282094792f * 4.0f * M_PI);
  }

  /* Direction to look up in the capture of `probe` for a ray leaving P in direction R: where
   * the ray leaves the parallax volume, seen from the capture point (EEVEE's
   * lightprobe_sphere_parallax()). */
  static float3 parallax(GameSphereProbeData probe, float3 P, float3 R)
  {
    float3x3 rot = float3x3(
        probe.world_to_probe_x.xyz, probe.world_to_probe_y.xyz, probe.world_to_probe_z.xyz);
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
  static float weight(GameSphereProbeData probe, float3 P)
  {
    float3 lP = float3(dot(probe.world_to_probe_x, float4(P, 1.0f)),
                       dot(probe.world_to_probe_y, float4(P, 1.0f)),
                       dot(probe.world_to_probe_z, float4(P, 1.0f)));
    float gradient = (probe.influence_shape == 0) ? length(lP) : reduce_max(abs(lP));
    return saturate(probe.influence_bias - gradient * probe.influence_scale);
  }

  /* Indirect::specular() with the sphere probes containing the point, smallest first, each
   * taking its weight of what the smaller ones left, then the world. EEVEE picks one probe at
   * random per sample in the overlaps, which its accumulation averages: the blend is what it
   * converges to. */
  float3 specular(const LightData &lights,
                  const DDGIUniform &ddgi,
                  const DDGIAtlas &ddgi_atlas,
                  const Radiosity &radiosity,
                  IndirectSample samp,
                  float3 R,
                  float roughness) const
  {
    /* Reflections off: only the highlights of the lights. */
    if (!lights.game_lighting_buf.use_indirect_specular) {
      return float3(0.0f);
    }
    float3 radiance = float3(0.0f);
    float remaining = 1.0f;
    for (int i = 0; i < lights.game_lighting_buf.sphere_probe_count && remaining > 1e-3f; i++) {
      GameSphereProbeData probe = sphere_probe_buf[i];
      float w = weight(probe, samp.P);
      if (w <= 0.0f) {
        continue;
      }
      float3 L = parallax(probe, samp.P, R);
      radiance += lights.probe_specular(probe.layer, L, roughness) *
                  (specular_normalization(samp, ambient(probe.layer)) * w * remaining);
      remaining *= 1.0f - w;
    }
    return Indirect::specular(
        lights, ddgi, ddgi_atlas, radiosity, samp, R, roughness, radiance, remaining);
  }
};

/* Planar probes (PlanarProbeModule): mirrors whose reflection is rendered every frame, from the
 * camera mirrored by their plane. Read by the deferred lighting and the forward surfaces for the
 * smooth reflection closures, as EEVEE's planar ray tracing: the reflection ray is traced in the capture of the probe it
 * leaves toward, against the distances stored in its alpha (0 for the background). As EEVEE, any
 * surface within the size of the mirror reflects it, at any distance from the plane: walls behind
 * the probe plane reflect the scene mirrored by it. Uniform slot 12, above every slot of the deferred
 * lighting and the forward surfaces (#GAME_PLANAR_PROBE_BUF_SLOT); the radiance is in EEVEE's planar
 * radiance slot, which the forward surfaces leave free for it. */
#define PLANAR_TRACE_STEPS 64

struct PlanarProbes {
  [[uniform(12)]] GamePlanarProbeData (&planar_probe_buf)[GAME_PLANAR_PROBE_MAX];
  [[sampler(PLANAR_PROBE_RADIANCE_TEX_SLOT)]] sampler2DArray planar_radiance_tx;

  /* The probe a ray leaving P in direction R reflects: within the size of its mirror, the ray
   * toward its reflecting side, the most facing it. -1 for none. */
  int select_probe(float3 P, float3 R) const
  {
    float best_score = 0.0f;
    int best = -1;
    for (int i = 0; i < GAME_PLANAR_PROBE_MAX; i++) {
      const GamePlanarProbeData probe = planar_probe_buf[i];
      if (probe.layer == -1) {
        break;
      }
      float2 lP = float2(dot(probe.world_to_plane_x, float4(P, 1.0f)),
                         dot(probe.world_to_plane_y, float4(P, 1.0f)));
      float score = all(lessThan(abs(lP), float2(1.0f))) ?
                        saturate(dot(R, float3(probe.normal))) :
                        0.0f;
      if (score > best_score) {
        best_score = score;
        best = i;
      }
    }
    return best;
  }

  /* Radiance the ray leaving P in direction R finds in the capture of probe `index`, false when
   * it finds nothing (it leaves the capture, or only sees the background). Marched in the screen
   * of the capture, the depth interpolated perspective correct, a hit refined between the last
   * two steps. */
  bool trace(int index, float3 P, float3 R, float noise, float3 &radiance) const
  {
    const GamePlanarProbeData probe = planar_probe_buf[index];
    const float3 o = (probe.viewmat * float4(P, 1.0f)).xyz;
    const float3 d = (probe.viewmat * float4(R, 0.0f)).xyz;
    /* In front of the mirrored camera only. */
    constexpr float z_front = -1e-3f;
    if (o.z > z_front) {
      return false;
    }
    float t_max = 1e4f;
    if (d.z > 0.0f) {
      t_max = min(t_max, (z_front - o.z) / d.z);
    }
    const float3 e = o + d * t_max;
    const float4 c0 = probe.winmat * float4(o, 1.0f);
    const float4 c1 = probe.winmat * float4(e, 1.0f);
    const float k0 = 1.0f / c0.w;
    const float k1 = 1.0f / c1.w;
    const float2 s0 = c0.xy * k0;
    const float2 s1 = c1.xy * k1;
    if (any(greaterThan(abs(s0), float2(1.0f)))) {
      return false;
    }
    /* Up to where the ray leaves the screen. */
    float s_end = 1.0f;
    for (int a = 0; a < 2; a++) {
      const float delta = s1[a] - s0[a];
      if (abs(delta) > 1e-8f) {
        s_end = min(s_end, ((delta > 0.0f ? 1.0f : -1.0f) - s0[a]) / delta);
      }
    }
    const float layer = float(probe.layer);
    float prev_s = 0.0f;
    float prev_delta = 0.0f;
    float prev_ray_depth = -o.z;
    for (int i = 0; i < PLANAR_TRACE_STEPS; i++) {
      const float s = s_end * (float(i) + noise) / float(PLANAR_TRACE_STEPS);
      const float2 uv = mix(s0, s1, s) * 0.5f + 0.5f;
      /* View depth: z / w interpolates linearly in screen space, as 1 / w does. */
      const float ray_depth = -mix(o.z * k0, e.z * k1, s) / mix(k0, k1, s);
      const float scene_depth = textureLod(planar_radiance_tx, float3(uv, layer), 0.0f).a;
      /* Positive while the ray is in front of the surface. */
      const float delta = scene_depth - ray_depth;
      /* A crossing from in front of a surface hits it. Otherwise (the ray comes from the
       * background, from the clipped part of the capture or from behind another surface) it hits
       * only within the depth it covered in this step: past that it went behind the surface. */
      const float thickness = abs(ray_depth - prev_ray_depth) + 0.01f * ray_depth;
      const bool crossed = prev_delta > 0.0f && prev_delta < 1e4f;
      prev_ray_depth = ray_depth;
      if (scene_depth > 0.0f && delta < 0.0f && i > 0 && (crossed || -delta <= thickness)) {
        const float hit_s = crossed ? mix(prev_s, s, saturate(prev_delta / (prev_delta - delta))) :
                                      s;
        const float2 hit_uv = mix(s0, s1, hit_s) * 0.5f + 0.5f;
        radiance = textureLod(planar_radiance_tx, float3(hit_uv, layer), 0.0f).rgb;
        return true;
      }
      prev_s = s;
      prev_delta = (scene_depth > 0.0f) ? delta : 1e4f;
    }
    return false;
  }

  /* How much of the reflection of a closure of this roughness the mirror gives: the capture is
   * sharp, rough reflections keep the probes and the world. */
  static float weight(float roughness)
  {
    return saturate(1.0f - roughness * 10.0f);
  }

  /* `specular` (from the sphere probes and the screen-space reflection) with the reflection of
   * the mirror found along R mixed in, for a closure of this roughness. `noise` offsets the steps
   * of the march. */
  float3 reflect_specular(float3 specular, float3 P, float3 R, float roughness, float noise) const
  {
    const float planar_weight = weight(roughness);
    if (planar_weight <= 0.0f) {
      return specular;
    }
    const int index = select_probe(P, R);
    float3 radiance;
    if (index != -1 && trace(index, P, R, noise, radiance)) {
      return mix(specular, radiance, planar_weight);
    }
    return specular;
  }
};

}  // namespace eevee_game
