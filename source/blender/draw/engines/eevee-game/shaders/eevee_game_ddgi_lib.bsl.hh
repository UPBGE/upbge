/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Dynamic diffuse global illumination: the irradiance of the probes at a shading point.
 *
 * The eight probes of the cell holding the point, trilinearly weighted, each weighted down when
 * it is behind the surface and when its visibility map says a surface hides it from the point
 * (Chebyshev test on the mean and variance of the distances it saw in that direction), as in
 * "Dynamic Diffuse Global Illumination with Ray-Traced Irradiance Fields" (Majercik et al.).
 *
 * The cascades blend from the finest that holds the point: each covers what its border fade
 * leaves of the finer ones.
 *
 * The value is the cosine weighted average of the radiance around the normal, irradiance / pi:
 * the light a white Lambertian surface reflects, the unit of `world_diffuse()`.
 */

#include "eevee_defines.hh"
#include "eevee_game_ddgi_common_lib.bsl.hh"
#include "eevee_game_shader_defines.hh"
#include "gpu_shader_compat.hh"
#include "gpu_shader_math_vector_reduce.bsl.hh"

namespace eevee_game {

/* The probe maps: EEVEE's planar probe depth slot, which no game shader uses. The material
 * textures of the forward surfaces are moved off it (see ShaderModule). */
struct DDGIAtlas {
  [[sampler(PLANAR_PROBE_DEPTH_TEX_SLOT)]] sampler2D ddgi_atlas_tx;

  /* Offset of a probe from its grid position (relocation). */
  float3 probe_offset(const DDGIUniform &ddgi, int c, int3 storage) const
  {
    return texelFetch(ddgi_atlas_tx, ddgi.offset_texel(c, storage), 0).xyz;
  }

  /* Position of P in the grid of cascade c, in cells from its first probe. */
  float3 grid_position(const DDGIUniform &ddgi, int c, float3 P) const
  {
    return P / ddgi.spacing(c) - float3(ddgi.grid_offset(c));
  }

  /* 1 inside the grid of cascade c, fading to 0 over its last cells. Over three cells for the
   * coarsest: the light probes or the world beyond the grid are brighter (they see no occluder),
   * a sharper fade shows as a band. The next cascade differs less, and the points in a fade
   * sample two cascades: one and a half cells for the others. */
  float cascade_fade(const DDGIUniform &ddgi, int c, float3 grid_P) const
  {
    float3 grid_max = float3(ddgi.ddgi_buf.grid_size - 1);
    float border_distance = reduce_min(min(grid_P, grid_max - grid_P));
    float width = (c == DDGI_CASCADE_COUNT - 1) ? 3.0f : 1.5f;
    return smoothstep(0.0f, width, border_distance);
  }

  /* Irradiance of the probes of cascade c at P, `fade` its weight (ddgi_cascade_fade). */
  float3 irradiance_cascade(
      const DDGIUniform &ddgi, int c, float3 P, float3 N, float3 V, float &fade) const
  {
    fade = 0.0f;
    float spacing = ddgi.spacing(c);
    float3 biased_P = P + (N * ddgi.ddgi_buf.normal_bias + V * ddgi.ddgi_buf.view_bias) * spacing;

    float3 grid_P = grid_position(ddgi, c, biased_P);
    float3 grid_max = float3(ddgi.ddgi_buf.grid_size - 1);
    if (any(lessThan(grid_P, float3(0.0f))) || any(greaterThan(grid_P, grid_max))) {
      return float3(0.0f);
    }

    int3 base = int3(floor(grid_P));
    float3 alpha = grid_P - float3(base);

    float2 atlas_size = float2(textureSize(ddgi_atlas_tx, 0));

    float3 sum = float3(0.0f);
    float weight_sum = 0.0f;
    /* The same without the disabled flag, for points every probe around is disabled for. */
    float3 sum_all = float3(0.0f);
    float weight_sum_all = 0.0f;
    for (int i = 0; i < 8; i++) {
      int3 offset = int3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
      int3 local = min(base + offset, ddgi.ddgi_buf.grid_size - 1);
      int3 world_index = local + ddgi.grid_offset(c);
      int3 storage = ddgi.probe_storage_from_world(world_index);
      float3 probe_P = ddgi.probe_position(c, world_index) + probe_offset(ddgi, c, storage);

      float3 trilinear = mix(1.0f - alpha, alpha, float3(offset));
      float w = trilinear.x * trilinear.y * trilinear.z;

      /* Smooth backface test: probes behind the surface barely count. */
      float3 to_probe = probe_P - P;
      float to_probe_len = length(to_probe);
      float3 dir_to_probe = (to_probe_len > 1e-6f) ? to_probe / to_probe_len : N;
      float wrap = (dot(dir_to_probe, N) + 1.0f) * 0.5f;
      w *= wrap * wrap + 0.2f;

      /* Visibility: the distance from the probe to the biased point against what the probe saw
       * in that direction. */
      float3 probe_to_point = biased_P - probe_P;
      float dist = length(probe_to_point);
      float3 dir = (dist > 1e-6f) ? probe_to_point / dist : N;
      float2 moments = textureLod(ddgi_atlas_tx,
                                  ddgi.atlas_uv(c, storage, dir, DDGI_VISIBILITY_RES, atlas_size),
                                  0.0f)
                           .rg;
      if (dist > moments.x) {
        float variance = abs(moments.y - moments.x * moments.x);
        float delta = dist - moments.x;
        float chebyshev = variance / (variance + delta * delta);
        w *= max(chebyshev * chebyshev * chebyshev, 0.0f);
      }
      w = max(w, 1e-6f);

      float4 irradiance = textureLod(
          ddgi_atlas_tx, ddgi.atlas_uv(c, storage, N, DDGI_IRRADIANCE_RES, atlas_size), 0.0f);
      sum_all += irradiance.rgb * w;
      weight_sum_all += w;
      /* Alpha 0: a probe inside the geometry, disabled. */
      w *= irradiance.a;

      /* Crush the tiny weights: many of them together still let light through walls. */
      const float crush_threshold = 0.2f;
      if (w < crush_threshold) {
        w *= (w * w) / (crush_threshold * crush_threshold);
      }

      sum += irradiance.rgb * w;
      weight_sum += w;
    }

    fade = cascade_fade(ddgi, c, grid_P);
    if (weight_sum <= 1e-6f) {
      /* Corners where every probe is disabled: they still are a better guess than the world
       * beyond the walls. */
      return (weight_sum_all > 0.0f) ? sum_all / weight_sum_all : float3(0.0f);
    }
    return sum / weight_sum;
  }

  /**
   * Irradiance of the probes at P for normal N, V toward the viewer. `weight` is how much of it
   * to use: 1 inside the grids, fading to 0 over the last cells of the coarsest one.
   */
  float3 irradiance(const DDGIUniform &ddgi, float3 P, float3 N, float3 V, float &weight) const
  {
    weight = 0.0f;
    if (!ddgi.ddgi_buf.enabled) {
      return float3(0.0f);
    }
    float3 sum = float3(0.0f);
    /* What the finer cascades leave to the coarser ones. */
    float remaining = 1.0f;
    for (int c = 0; c < DDGI_CASCADE_COUNT && remaining > 1e-3f; c++) {
      float fade;
      float3 irradiance = irradiance_cascade(ddgi, c, P, N, V, fade);
      if (fade > 0.0f) {
        sum += irradiance * (remaining * fade);
        weight += remaining * fade;
        remaining *= 1.0f - fade;
      }
    }
    return (weight > 0.0f) ? sum / weight : float3(0.0f);
  }
};

}  // namespace eevee_game
