/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * The BVHs of the ray traced shadows: one BLAS per mesh (static, or refit on the GPU for the
 * deforming ones, see eevee_game_shadow_bvh.hh) and a linear list of instances with their world
 * boxes. Storage slots above the light data's, the same in every pass that traces.
 */

#include "eevee_game_light_lib.bsl.hh"
#include "gpu_shader_compat.hh"

namespace eevee_game {

#define SHADOW_BVH_STACK_SIZE 64

/* Entry and exit distances of the ray through a box, inv_dir = 1 / dir. */
float2 shadow_bvh_slab(float3 bmin, float3 bmax, float3 origin, float3 inv_dir)
{
  float3 t1 = (bmin - origin) * inv_dir;
  float3 t2 = (bmax - origin) * inv_dir;
  float3 tmin = min(t1, t2);
  float3 tmax = max(t1, t2);
  return float2(max(max(tmin.x, tmin.y), tmin.z), min(min(tmax.x, tmax.y), tmax.z));
}

struct ShadowBVH {
  [[storage(6, read)]] const float4 (&bvh_node_buf)[];
  [[storage(8, read)]] const float4 (&bvh_tri_buf)[];
  [[storage(9, read)]] const float4 (&bvh_instance_buf)[];
  [[storage(10, read)]] const float4 (&bvh_deform_node_buf)[];
  [[storage(11, read)]] const float4 (&bvh_deform_tri_buf)[];

  float4 node(bool deform, uint i) const
  {
    return deform ? bvh_deform_node_buf[i] : bvh_node_buf[i];
  }

  float4 tri(bool deform, uint i) const
  {
    return deform ? bvh_deform_tri_buf[i] : bvh_tri_buf[i];
  }

  /* True when a triangle of one BLAS crosses the ray (in its space) between t_min and t_max. */
  bool blas_occluded(float3 origin,
                     float3 dir,
                     float t_min,
                     float t_max,
                     uint node_offset,
                     uint tri_offset,
                     bool deform) const
  {
    /* No infinities in the slabs: a zero component becomes a tiny positive one. */
    float3 safe_dir = mix(dir, float3(1e-12f), lessThan(abs(dir), float3(1e-12f)));
    float3 inv_dir = 1.0f / safe_dir;

    uint stack[SHADOW_BVH_STACK_SIZE];
    int stack_len = 0;
    uint node_ref = 0u;
    /* Bounded: a corrupt tree must not hang the GPU. */
    for (int iter = 0; iter < 4096; iter++) {
      if ((node_ref & 0x80000000u) != 0u) {
        uint count = (node_ref >> 24u) & 127u;
        uint first = (node_ref & 0xFFFFFFu) + tri_offset;
        for (uint i = 0u; i < count; i++) {
          uint base = (first + i) * 3u;
          float3 v0 = tri(deform, base).xyz;
          float3 e1 = tri(deform, base + 1u).xyz;
          float3 e2 = tri(deform, base + 2u).xyz;
          /* Moller-Trumbore, both sides. */
          float3 h = cross(dir, e2);
          float a = dot(e1, h);
          if (abs(a) < 1e-12f) {
            continue;
          }
          float f = 1.0f / a;
          float3 s = origin - v0;
          float u = f * dot(s, h);
          if (u < 0.0f || u > 1.0f) {
            continue;
          }
          float3 q = cross(s, e1);
          float v = f * dot(dir, q);
          if (v < 0.0f || u + v > 1.0f) {
            continue;
          }
          float t = f * dot(e2, q);
          if (t > t_min && t < t_max) {
            return true;
          }
        }
        if (stack_len == 0) {
          return false;
        }
        stack_len--;
        node_ref = stack[stack_len];
        continue;
      }

      uint n = (node_ref + node_offset) * 4u;
      float4 n0 = node(deform, n);
      float4 n1 = node(deform, n + 1u);
      float4 n2 = node(deform, n + 2u);
      float4 n3 = node(deform, n + 3u);
      float2 hit_l = shadow_bvh_slab(n0.xyz, n1.xyz, origin, inv_dir);
      float2 hit_r = shadow_bvh_slab(n2.xyz, n3.xyz, origin, inv_dir);
      bool in_l = hit_l.x <= hit_l.y && hit_l.y >= t_min && hit_l.x <= t_max;
      bool in_r = hit_r.x <= hit_r.y && hit_r.y >= t_min && hit_r.x <= t_max;
      uint left = floatBitsToUint(n0.w);
      uint right = floatBitsToUint(n1.w);
      if (in_l && in_r) {
        /* Nearer child first, the other one waits on the stack. */
        bool right_first = hit_r.x < hit_l.x;
        node_ref = right_first ? right : left;
        if (stack_len < SHADOW_BVH_STACK_SIZE) {
          stack[stack_len] = right_first ? left : right;
          stack_len++;
        }
      }
      else if (in_l || in_r) {
        node_ref = in_l ? left : right;
      }
      else {
        if (stack_len == 0) {
          return false;
        }
        stack_len--;
        node_ref = stack[stack_len];
      }
    }
    return false;
  }

  /* True when a triangle of any instance crosses the world space ray between t_min and t_max.
   * Linear over the instances: their world boxes cull the moving objects off the ray. */
  bool occluded(float3 origin, float3 dir, float t_min, float t_max, int instance_count) const
  {
    float3 inv_dir = 1.0f / mix(dir, float3(1e-12f), lessThan(abs(dir), float3(1e-12f)));
    for (int i = 0; i < instance_count; i++) {
      uint base = uint(i) * 5u;
      float4 box_min = bvh_instance_buf[base];
      float4 box_max = bvh_instance_buf[base + 1u];
      float2 hit = shadow_bvh_slab(box_min.xyz, box_max.xyz, origin, inv_dir);
      if (hit.x > hit.y || hit.y < t_min || hit.x > t_max) {
        continue;
      }
      float4 r0 = bvh_instance_buf[base + 2u];
      float4 r1 = bvh_instance_buf[base + 3u];
      float4 r2 = bvh_instance_buf[base + 4u];
      /* The ray in object space keeps its parameter: t stays a world distance along `dir`. */
      float3 o = float3(dot(r0, float4(origin, 1.0f)),
                        dot(r1, float4(origin, 1.0f)),
                        dot(r2, float4(origin, 1.0f)));
      float3 d = float3(dot(r0.xyz, dir), dot(r1.xyz, dir), dot(r2.xyz, dir));
      uint node_offset = floatBitsToUint(box_min.w);
      if (blas_occluded(o,
                        d,
                        t_min,
                        t_max,
                        node_offset & 0x7FFFFFFFu,
                        floatBitsToUint(box_max.w),
                        (node_offset & 0x80000000u) != 0u))
      {
        return true;
      }
    }
    return false;
  }
};

/* Lit fraction of P (surface normal N) for a local light, ray traced against the BVH. */
float shadow_local_raytraced(const LightData &lights,
                             const ShadowBVH &bvh,
                             GameLightData light,
                             float3 P,
                             float3 N,
                             float2 frag_coord)
{
  float3 to_light = float3(light.position) - P;
  float dist = length(to_light);
  if (dist < 1e-4f) {
    return 1.0f;
  }
  float3 l = to_light / dist;
  /* Off the surface, more at grazing angles; on the side facing the light. */
  float n_l = dot(N, l);
  float offset = (0.002f + 2e-4f * dist) * (1.0f + 2.0f * (1.0f - abs(n_l)));
  float3 origin = P + N * ((n_l >= 0.0f) ? offset : -offset);

  float radius = lights.shadow_tile_buf[light.shadow_index].soft_radius;
  float3 T = normalize(
      cross(l, (abs(l.z) < 0.9f) ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f)));
  float3 B = cross(l, T);
  float phi = lights.shadow_noise_phi(frag_coord);
  /* A third of the filter taps (3 / 4 / 8): the denoise averages their grain, and every
   * shadowed light pays them. */
  int rays = max(lights.shadow_tile_buf[light.shadow_index].filter_taps / 3, 3);
  float lit = 0.0f;
  for (int i = 0; i < rays; i++) {
    float2 d = shadow_vogel_disk(i, rays, phi) * radius;
    float3 dir = float3(light.position) + T * d.x + B * d.y - origin;
    float len = length(dir);
    dir /= len;
    /* Up to the emitter, not through it. */
    lit += bvh.occluded(origin,
                        dir,
                        0.0f,
                        len * 0.999f,
                        lights.game_lighting_buf.shadow_rt_instance_count) ?
               0.0f :
               1.0f;
  }
  return lit / float(rays);
}

}  // namespace eevee_game
