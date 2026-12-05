/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Ray traced soft shadows of the local lights (eevee_game_local_shadow_comp.glsl): where the sampled shadow map
 * filter finds a penumbra, rays from the surface toward points of the emitter, against the
 * meshes' BVH (eevee_game_shadow_bvh_lib.glsl). As many rays as the filter has taps, on the same
 * rotated Vogel disk: the same grain, exact occlusion (no light leaking past thin occluders, no
 * shadow map resolution, no bias). The emitter is a disk facing the point: a sphere light's
 * silhouette; an area light is taken as the disk of its radius.
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_local_shadow_compute)

#include "eevee_game_light_lib.glsl"
#include "eevee_game_shadow_bvh_lib.glsl"

/* Lit fraction of P (surface normal N) for a local light. */
float shadow_local_raytraced(GameLightData light, float3 P, float3 N, float2 frag_coord)
{
  float3 to_light = light.position - P;
  float dist = length(to_light);
  if (dist < 1e-4f) {
    return 1.0f;
  }
  float3 l = to_light / dist;
  /* Off the surface, more at grazing angles; on the side facing the light. */
  float n_l = dot(N, l);
  float offset = (0.002f + 2e-4f * dist) * (1.0f + 2.0f * (1.0f - abs(n_l)));
  float3 origin = P + N * ((n_l >= 0.0f) ? offset : -offset);

  float radius = shadow_tile_buf[light.shadow_index].soft_radius;
  float3 T = normalize(cross(l, (abs(l.z) < 0.9f) ? float3(0.0f, 0.0f, 1.0f) :
                                                     float3(1.0f, 0.0f, 0.0f)));
  float3 B = cross(l, T);
  float phi = shadow_noise_phi(frag_coord);
  /* A third of the filter taps (3 / 4 / 8): the denoise averages their grain, and every
   * shadowed light pays them. */
  int rays = max(shadow_tile_buf[light.shadow_index].filter_taps / 3, 3);
  float lit = 0.0f;
  for (int i = 0; i < rays; i++) {
    float2 d = shadow_vogel_disk(i, rays, phi) * radius;
    float3 dir = light.position + T * d.x + B * d.y - origin;
    float len = length(dir);
    dir /= len;
    /* Up to the emitter, not through it. */
    lit += shadow_bvh_occluded(
               origin, dir, 0.0f, len * 0.999f, game_lighting_buf.shadow_rt_instance_count) ?
               0.0f :
               1.0f;
  }
  return lit / float(rays);
}
