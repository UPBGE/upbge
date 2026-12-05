/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Occlusion queries against the meshes' BVHs (see eevee_game_shadow_bvh.hh), in software: no
 * ray tracing hardware needed.
 *
 * Instances (5 float4 each): (world box min, node offset), (world box max, triangle offset),
 * then the three rows of the world to object matrix. The static meshes' instance has the
 * identity, each moving object its own. The top bit of the node offset marks a deforming mesh,
 * whose BLAS is in the deform buffers (refitted every frame its vertices move).
 *
 * Nodes (4 float4 each, Aila & Laine): (left box min, left), (left box max, right),
 * (right box min, -), (right box max, -). A child reference with the top bit set is a leaf:
 * bits 24..30 its triangle count, 0..23 its first triangle. Child and triangle indices are
 * local to their BLAS: the instance's offsets come on top. Triangles are 3 float4:
 * v0, e1 = v1 - v0, e2 = v2 - v0.
 *
 * Any hit ends the query: a shadow ray needs no closest hit, and the near child is visited
 * first so occluded rays stop early.
 */

#include "infos/eevee_game_infos.hh"

SHADER_LIBRARY_CREATE_INFO(eevee_game_shadow_bvh_data)

#define SHADOW_BVH_STACK_SIZE 64

float4 shadow_bvh_node(bool deform, uint i)
{
  return deform ? bvh_deform_node_buf[i] : bvh_node_buf[i];
}

float4 shadow_bvh_tri(bool deform, uint i)
{
  return deform ? bvh_deform_tri_buf[i] : bvh_tri_buf[i];
}

/* Entry and exit distances of the ray through a box, inv_dir = 1 / dir. */
float2 shadow_bvh_slab(float3 bmin, float3 bmax, float3 origin, float3 inv_dir)
{
  float3 t1 = (bmin - origin) * inv_dir;
  float3 t2 = (bmax - origin) * inv_dir;
  float3 tmin = min(t1, t2);
  float3 tmax = max(t1, t2);
  return float2(max(max(tmin.x, tmin.y), tmin.z), min(min(tmax.x, tmax.y), tmax.z));
}

/* True when a triangle of one BLAS crosses the ray (in its space) between t_min and t_max. */
bool shadow_blas_occluded(float3 origin,
                          float3 dir,
                          float t_min,
                          float t_max,
                          uint node_offset,
                          uint tri_offset,
                          bool deform)
{
  /* No infinities in the slabs: a zero component becomes a tiny positive one. */
  float3 safe_dir = mix(dir, float3(1e-12f), lessThan(abs(dir), float3(1e-12f)));
  float3 inv_dir = 1.0f / safe_dir;

  uint stack[SHADOW_BVH_STACK_SIZE];
  int stack_len = 0;
  uint node = 0u;
  /* Bounded: a corrupt tree must not hang the GPU. */
  for (int iter = 0; iter < 4096; iter++) {
    if ((node & 0x80000000u) != 0u) {
      uint count = (node >> 24u) & 127u;
      uint first = (node & 0xFFFFFFu) + tri_offset;
      for (uint i = 0u; i < count; i++) {
        uint base = (first + i) * 3u;
        float3 v0 = shadow_bvh_tri(deform, base).xyz;
        float3 e1 = shadow_bvh_tri(deform, base + 1u).xyz;
        float3 e2 = shadow_bvh_tri(deform, base + 2u).xyz;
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
      node = stack[--stack_len];
      continue;
    }

    uint n = (node + node_offset) * 4u;
    float4 n0 = shadow_bvh_node(deform, n);
    float4 n1 = shadow_bvh_node(deform, n + 1u);
    float4 n2 = shadow_bvh_node(deform, n + 2u);
    float4 n3 = shadow_bvh_node(deform, n + 3u);
    float2 hit_l = shadow_bvh_slab(n0.xyz, n1.xyz, origin, inv_dir);
    float2 hit_r = shadow_bvh_slab(n2.xyz, n3.xyz, origin, inv_dir);
    bool in_l = hit_l.x <= hit_l.y && hit_l.y >= t_min && hit_l.x <= t_max;
    bool in_r = hit_r.x <= hit_r.y && hit_r.y >= t_min && hit_r.x <= t_max;
    uint left = floatBitsToUint(n0.w);
    uint right = floatBitsToUint(n1.w);
    if (in_l && in_r) {
      /* Nearer child first, the other one waits on the stack. */
      bool right_first = hit_r.x < hit_l.x;
      node = right_first ? right : left;
      if (stack_len < SHADOW_BVH_STACK_SIZE) {
        stack[stack_len++] = right_first ? left : right;
      }
    }
    else if (in_l || in_r) {
      node = in_l ? left : right;
    }
    else {
      if (stack_len == 0) {
        return false;
      }
      node = stack[--stack_len];
    }
  }
  return false;
}

/* True when a triangle of any instance crosses the world space ray between t_min and t_max.
 * Linear over the instances: their world boxes cull the moving objects off the ray. */
bool shadow_bvh_occluded(float3 origin, float3 dir, float t_min, float t_max, int instance_count)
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
    if (shadow_blas_occluded(o,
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
