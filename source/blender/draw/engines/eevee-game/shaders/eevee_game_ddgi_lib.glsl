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
 * The value is the cosine weighted average of the radiance around the normal, irradiance / pi:
 * the light a white Lambertian surface reflects, the unit of `world_diffuse()`.
 */

#include "infos/eevee_game_infos.hh"

SHADER_LIBRARY_CREATE_INFO(eevee_game_ddgi_data)

#include "eevee_game_ddgi_common_lib.glsl"

/* Offset of a probe from its grid position (relocation). */
float3 ddgi_probe_offset(int3 storage)
{
  return texelFetch(ddgi_atlas_tx, ddgi_offset_texel(storage), 0).xyz;
}

/**
 * Irradiance of the probes at P for normal N, V toward the viewer. `weight` is how much of it
 * to use: 1 inside the grid, fading to 0 over the last cell before its border, 0 where every
 * probe around the point is disabled.
 */
float3 ddgi_irradiance(float3 P, float3 N, float3 V, out float weight)
{
  weight = 0.0f;
  if (!ddgi_buf.enabled) {
    return float3(0.0f);
  }
  float spacing = ddgi_buf.probe_spacing;
  float3 biased_P = P + (N * ddgi_buf.normal_bias + V * ddgi_buf.view_bias) * spacing;

  float3 grid_P = biased_P / spacing - float3(ddgi_buf.grid_offset);
  float3 grid_max = float3(ddgi_buf.grid_size - 1);
  if (any(lessThan(grid_P, float3(0.0f))) || any(greaterThan(grid_P, grid_max))) {
    return float3(0.0f);
  }
  /* Over three cells: the light probes or the world beyond the grid are brighter (they see
   * no occluder), a sharper fade shows as a band. */
  float border_distance = reduce_min(min(grid_P, grid_max - grid_P));
  float fade = smoothstep(0.0f, 3.0f, border_distance);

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
    int3 local = min(base + offset, ddgi_buf.grid_size - 1);
    int3 world_index = local + ddgi_buf.grid_offset;
    int3 storage = ddgi_probe_storage_from_world(world_index);
    float3 probe_P = ddgi_probe_position(world_index) + ddgi_probe_offset(storage);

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
    float2 moments =
        textureLod(ddgi_atlas_tx, ddgi_atlas_uv(storage, dir, DDGI_VISIBILITY_RES, atlas_size), 0.0f)
            .rg;
    if (dist > moments.x) {
      float variance = abs(moments.y - moments.x * moments.x);
      float delta = dist - moments.x;
      float chebyshev = variance / (variance + delta * delta);
      w *= max(chebyshev * chebyshev * chebyshev, 0.0f);
    }
    w = max(w, 1e-6f);

    float4 irradiance = textureLod(
        ddgi_atlas_tx, ddgi_atlas_uv(storage, N, DDGI_IRRADIANCE_RES, atlas_size), 0.0f);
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

  weight = fade;
  if (weight_sum <= 1e-6f) {
    /* Corners where every probe is disabled: they still are a better guess than the world
     * beyond the walls. */
    return (weight_sum_all > 0.0f) ? sum_all / weight_sum_all : float3(0.0f);
  }
  return sum / weight_sum;
}
