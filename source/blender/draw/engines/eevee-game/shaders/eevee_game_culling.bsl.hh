/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Culling: the visibility of the draw resources (frustum and Hi-Z occlusion), with the interface
 * of `draw::visibility` so that the output bitmask is consumed by `draw_command_generate`
 * unchanged; and the light lists of the screen tiles.
 */

#include "draw_intersect.bsl.hh"
#include "draw_view.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_game_shader_shared.hh"
#include "gpu_shader_compat.hh"

namespace eevee_game::culling {

/* -------------------------------------------------------------------- */
/** \name Resource visibility
 * \{ */

struct Visibility {
  [[storage(0, read)]] const ObjectBounds (&bounds_buf)[];
  [[storage(1, read_write)]] uint (&visibility_buf)[];
  [[sampler(0)]] sampler2D hiz_tx;
  [[push_constant]] const int resource_len;
  [[push_constant]] const bool use_occlusion;
  [[push_constant]] const float4x4 hiz_persmat;
  [[push_constant]] const float2 hiz_uv_scale;

  /* One word per work group: 32 threads, 32 bits. */
  void mask_visibility_bit(const uint3 local_id, const uint3 workgroup_id)
  {
    atomicAnd(visibility_buf[workgroup_id.x], ~(1u << local_id.x));
  }

  bool hiz_occluded(IsectBox box) const
  {
    /* Largest footprint, in texels of the coarsest mip, that is still tested. A box of N pixels
     * lands on mip ceil(log2(N)), where it touches at most 2x2 texels. Only boxes bigger than one
     * texel of the last mip (64 px) need more, and those are rarely fully hidden, so the loop is
     * capped instead of adding mips to the pyramid. 4x4 covers footprints up to 256 px. */
    constexpr int max_span = 4;
    /* The box depth comes from 8 matrix products here, the stored depth from the rasterizer
     * interpolating the same surface. A camera facing quad that fills its own bounds (sprite,
     * decal, wall) gives two values that differ only by rounding, and without slack it would
     * cull itself on alternate frames. A few float32 ulps near 1.0, where perspective depth is
     * the least precise. */
    constexpr float depth_bias = 1e-6f;

    float2 ndc_min = float2(1e30f);
    float2 ndc_max = float2(-1e30f);
    float ndc_z_min = 1e30f;

    for (int i = 0; i < 8; i++) {
      float4 hs = hiz_persmat * float4(box.corners[i], 1.0f);
      if (hs.w <= 0.0f) {
        /* Behind the previous camera: the projection is not a rectangle. */
        return false;
      }
      float3 ndc = hs.xyz / hs.w;
      ndc_min = min(ndc_min, ndc.xy);
      ndc_max = max(ndc_max, ndc.xy);
      ndc_z_min = min(ndc_z_min, ndc.z);
    }

    /* Any part outside the previous frame has no depth to compare against. This also keeps
     * objects entering the screen from popping in late. */
    if (any(lessThan(ndc_min, float2(-1.0f))) || any(greaterThan(ndc_max, float2(1.0f))) ||
        ndc_z_min < -1.0f || ndc_z_min > 1.0f)
    {
      return false;
    }

    /* The pyramid stores non reversed depth (0 = near, 1 = far) and each texel holds the
     * farthest value it covers. Matrices keep the GL convention. */
    float box_depth = ndc_z_min * 0.5f + 0.5f;

    /* The texture is padded to a multiple of 64; only this part holds depth. */
    float2 render_extent = float2(textureSize(hiz_tx, 0)) * hiz_uv_scale;
    float2 px_max = min((ndc_max * 0.5f + 0.5f) * render_extent, render_extent - 1.0f);
    float2 px_min = min((ndc_min * 0.5f + 0.5f) * render_extent, px_max);
    float2 px_size = px_max - px_min;

    int mip = int(ceil(log2(max(max(px_size.x, px_size.y), 1.0f))));
    mip = clamp(mip, 0, HIZ_MIP_COUNT - 1);

    int2 texel_min = int2(px_min) >> mip;
    int2 texel_max = int2(px_max) >> mip;
    if (any(greaterThan(texel_max - texel_min, int2(max_span - 1)))) {
      return false;
    }

    float occluder_depth = 0.0f;
    for (int y = texel_min.y; y <= texel_max.y; y++) {
      for (int x = texel_min.x; x <= texel_max.x; x++) {
        occluder_depth = max(occluder_depth, texelFetch(hiz_tx, int2(x, y), mip).r);
      }
    }

    /* Hidden only if the nearest point of the box is behind the farthest occluder under its
     * whole footprint. */
    return box_depth > occluder_depth + depth_bias;
  }
};

[[compute, local_size(DRW_VISIBILITY_GROUP_SIZE)]]
void visibility_main([[resource_table]] Visibility &srt,
                     [[resource_table]] const draw::ViewCulling &view_culling,
                     [[global_invocation_id]] const uint3 global_id,
                     [[local_invocation_id]] const uint3 local_id,
                     [[work_group_id]] const uint3 workgroup_id)
{
  if (int(global_id.x) >= srt.resource_len) {
    return;
  }

  ObjectBounds bounds = srt.bounds_buf[global_id.x];

  if (!drw_bounds_are_valid(bounds)) {
    /* Culling is disabled for this resource. */
    return;
  }

  IsectBox box = isect_box_setup(bounds.bounding_corners[0].xyz,
                                 bounds.bounding_corners[1].xyz,
                                 bounds.bounding_corners[2].xyz,
                                 bounds.bounding_corners[3].xyz);
  Sphere bounding_sphere = shape_sphere(bounds.bounding_sphere.xyz, bounds.bounding_sphere.w);
  Sphere inscribed_sphere = shape_sphere(bounds.bounding_sphere.xyz, bounds.inner_sphere_radius());

  /* Frustum: same cheap to expensive cascade as `draw::visibility`. */
  if (view_culling.intersect_view(inscribed_sphere, 0u) == false) {
    if (view_culling.intersect_view(bounding_sphere, 0u) == false ||
        view_culling.intersect_view(box, 0u) == false)
    {
      srt.mask_visibility_bit(local_id, workgroup_id);
      return;
    }
  }

  if (srt.use_occlusion && srt.hiz_occluded(box)) {
    srt.mask_visibility_bit(local_id, workgroup_id);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Light tiles
 * \{ */

/* One thread per (screen tile, word of 32 lights): tests the bounding sphere of each light
 * against the tile frustum, clipped to the farthest opaque depth of the tile. */
struct LightCull {
  [[uniform(0)]] const GameLightingData &game_lighting_buf;
  [[storage(0, read)]] const GameLightData (&light_buf)[];
  [[storage(1, write)]] uint (&light_tile_mask_out_buf)[];
  /* Conventional depth, the pyramid keeps the farthest value. */
  [[sampler(0)]] sampler2D hiz_tx;
};

/* View space point of a screen position: NDC xy, conventional depth. */
float3 view_point(const ViewMatrices &view, float2 ndc_xy, float depth)
{
  float4 p = view.wininv * float4(ndc_xy, depth * 2.0f - 1.0f, 1.0f);
  return p.xyz / p.w;
}

/* Plane through a, b, c (xyz normal, w offset) with `inside` on its positive side. */
float4 plane_from_points(float3 a, float3 b, float3 c, float3 inside)
{
  float3 n = normalize(cross(b - a, c - a));
  float4 plane = float4(n, -dot(n, a));
  return (dot(plane.xyz, inside) + plane.w < 0.0f) ? -plane : plane;
}

/* Bounding sphere of what a light can reach, in view space. */
float4 light_bound_view(const ViewMatrices &view, GameLightData light)
{
  float3 center = light.position;
  /* The emitter size widens the reach of area and soft lights. */
  float radius = light.attenuation + light.radius;
  if (light.type == LIGHT_TYPE_SPOT) {
    /* Circumsphere of the cone of length `attenuation` and half angle h, the same h as the
     * shading: x = 1 - cos(h). Past 90 degrees (x > 1) the hemisphere bound is kept. */
    float x = min(unpackHalf2x16(light.spot_shape).x, 1.0f);
    float c = 1.0f - x;
    if (c >= 0.7071068f) {
      float r = light.attenuation / (2.0f * c);
      center += float3(light.direction) * r;
      radius = r + light.radius;
    }
    else {
      center += float3(light.direction) * (light.attenuation * c);
      radius = light.attenuation * sqrt(x * (2.0f - x)) + light.radius;
    }
  }
  return float4((view.viewmat * float4(center, 1.0f)).xyz, radius);
}

[[compute, local_size(64)]]
void light_cull_main([[resource_table]] LightCull &srt,
                     [[resource_table]] const draw::View &views,
                     [[global_invocation_id]] const uint3 global_id)
{
  const ViewMatrices view = views.get(0);

  int gid = int(global_id.x);
  int word_count = srt.game_lighting_buf.word_count;
  int2 tile_count = srt.game_lighting_buf.tile_count;
  int tile_index = gid / word_count;
  int word = gid - tile_index * word_count;
  if (tile_index >= tile_count.x * tile_count.y) {
    return;
  }
  int2 tile = int2(tile_index % tile_count.x, tile_index / tile_count.x);

  /* Tile rectangle in NDC. */
  float2 extent = float2(srt.game_lighting_buf.render_extent);
  float2 px0 = float2(tile * LIGHT_TILE_SIZE);
  float2 px1 = min(px0 + float(LIGHT_TILE_SIZE), extent);
  float2 ndc0 = px0 / extent * 2.0f - 1.0f;
  float2 ndc1 = px1 / extent * 2.0f - 1.0f;

  /* Kept off the near plane: a zero depth slab would make the side planes degenerate. */
  float far_depth = max(texelFetch(srt.hiz_tx, tile, LIGHT_TILE_HIZ_LOD).r, 1e-3f);

  /* Corners: near (depth 0) and far (farthest opaque depth). */
  float3 n00 = view_point(view, float2(ndc0.x, ndc0.y), 0.0f);
  float3 n10 = view_point(view, float2(ndc1.x, ndc0.y), 0.0f);
  float3 n01 = view_point(view, float2(ndc0.x, ndc1.y), 0.0f);
  float3 n11 = view_point(view, float2(ndc1.x, ndc1.y), 0.0f);
  float3 f00 = view_point(view, float2(ndc0.x, ndc0.y), far_depth);
  float3 f11 = view_point(view, float2(ndc1.x, ndc1.y), far_depth);
  float3 inside = view_point(view, (ndc0 + ndc1) * 0.5f, far_depth * 0.5f);

  /* Side planes from three corners each: valid for perspective and orthographic projections
   * alike. Left, right, bottom, top. */
  float4 planes[4];
  planes[0] = plane_from_points(n00, n01, f00, inside);
  planes[1] = plane_from_points(n10, n11, f11, inside);
  planes[2] = plane_from_points(n00, n10, f00, inside);
  planes[3] = plane_from_points(n01, n11, f11, inside);
  /* The view looks down -Z. */
  float z_near = n00.z;
  float z_far = f00.z;

  uint mask = 0u;
  int first = word * 32;
  int last = min(first + 32, srt.game_lighting_buf.light_count);
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Warray-bounds"
#endif
  for (int l = first; l < last; l++) {
    GameLightData light = srt.light_buf[l];
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif
    bool visible = true;
    if (light.type != LIGHT_TYPE_SUN) {
      float4 s = light_bound_view(view, light);
      visible = (s.z + s.w >= z_far) && (s.z - s.w <= z_near);
      for (int p = 0; p < 4 && visible; p++) {
        visible = dot(planes[p].xyz, s.xyz) + planes[p].w >= -s.w;
      }
    }
    if (visible) {
      mask |= 1u << uint(l - first);
    }
  }
  srt.light_tile_mask_out_buf[tile_index * word_count + word] = mask;
}

/** \} */

}  // namespace eevee_game::culling

PipelineCompute eevee_game_culling_compute(eevee_game::culling::visibility_main);
PipelineCompute eevee_game_light_cull(eevee_game::culling::light_cull_main);
