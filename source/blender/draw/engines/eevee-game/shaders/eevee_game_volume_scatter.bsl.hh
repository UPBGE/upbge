/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Volumetric scatter: froxel light injection, the first pass of the volumetrics (the
 * integration and the resolve are in eevee_game_volume.bsl.hh).
 *
 * Each thread processes one froxel column (frustum-aligned voxels) and computes how much light
 * the froxels scatter toward the camera, from the lights of the screen tiles the column covers.
 *
 * Froxel grid layout:
 *   X, Y: screen tiles of tile_size pixels
 *   Z:    exponentially-spaced depth slices (denser near camera)
 *   Exponential Z gives higher sample density near the camera where volumetric detail matters
 *   most (fog near the ground, godrays) and coarser sampling in the far field where the effect
 *   integrates to a smooth average anyway.
 *
 * Phase function: Henyey-Greenstein (single-parameter).
 *   HG(cos(theta), g) = (1 - g^2) / (4 pi (1 + g^2 - 2 g cos(theta))^(3/2))
 *   g=0: isotropic; g>0: forward-scattering (fog); g<0: back-scattering.
 *
 * Dispatch: ceil(grid_x/8) x ceil(grid_y/8) x 1. The Z dimension is the shader's inner loop:
 * all Z slices share the same XY screen tile data.
 */

#include "eevee_game_light_lib.bsl.hh"
#include "eevee_game_shader_shared.hh"
#include "gpu_shader_compat.hh"

namespace eevee_game::volume {

/* One entry per froxel:
 *   out_grid_img       RGB = sigma_s * L_in + emission
 *   out_extinction_img RGB = sigma_t = sigma_s + sigma_a, per channel
 *
 * The lights are those of the screen tiles the froxel column covers, from
 * the tiled light culling of the surfaces. */

/* Henyey-Greenstein phase function
 *
 * Gives the probability density of scattering light from direction L
 * into direction V.  cos_theta = dot(-V, L).
 * Result is normalised to integrate to 1 over the sphere. */
float hg_phase(float cos_theta, float g)
{
  float g2 = g * g;
  float denom = 1.0f + g2 - 2.0f * g * cos_theta;
  return (1.0f - g2) / (12.566370f * pow(max(denom, 1e-4f), 1.5f));
}

struct Scatter {
  [[image(0, write, SFLOAT_16_16_16_16)]] image3D out_grid_img;
  /* Extinction per channel: colored absorption tints what is behind. */
  [[image(1, write, UFLOAT_11_11_10)]] image3D out_extinction_img;
  [[storage(0, read)]] const VolumeBoxData (&volume_box_buf)[];
  [[push_constant]] const int volume_box_count;
  /* Properties summed by the voxelized volume shaders (EEVEE's grids). Slots around the light
   * data ones. */
  [[push_constant]] const int use_voxels;
  /* Half size of a froxel per unit of view depth: 1 / (grid * projection). */
  [[push_constant]] const float2 froxel_half_tan;
  [[sampler(0)]] sampler3D prop_scattering_tx;
  [[sampler(1)]] sampler3D prop_extinction_tx;
  [[sampler(2)]] sampler3D prop_emission_tx;
  [[sampler(3)]] sampler3D prop_phase_tx;
  [[sampler(6)]] sampler3D prop_phase_weight_tx;
  [[push_constant]] const float4x4 viewmat;
  [[push_constant]] const float4x4 viewprojinv;
  [[push_constant]] const float z_near;
  [[push_constant]] const float z_far;
  /* Temporal accumulation: sub froxel jitter (NDC xy, depth noise offset) and last frame's
   * grids with its unjittered camera. 0 opacity: no history. */
  [[push_constant]] const float3 jitter;
  [[push_constant]] const float history_opacity;
  [[push_constant]] const float4x4 history_viewmat;
  [[push_constant]] const float4x4 history_viewproj;
  [[push_constant]] const float history_z_near;
  [[push_constant]] const float history_z_far;
  [[sampler(8)]] sampler3D scatter_history_tx;
  [[sampler(9)]] sampler3D extinction_history_tx;

  /* Froxel world-space position reconstruction
   *
   * Exponential Z spacing: the normalized slice coordinate w maps to the view
   * depth d = z_near * (z_far / z_near)^w, as in the integration pass.
   *
   * Along the column of a screen position the world position is linear in d,
   * for both projections: origin + ray * d. Two unprojections per column, at
   * the clip planes (NDC -1 and 1 are depth z_near and z_far), replace one per
   * froxel; in perspective origin is the camera. */
  void froxel_column(float2 uv, float3 &origin, float3 &ray) const
  {
    float2 ndc = uv * 2.0f - 1.0f;
    float4 p_near = viewprojinv * float4(ndc, -1.0f, 1.0f);
    float4 p_far = viewprojinv * float4(ndc, 1.0f, 1.0f);
    float3 near_ws = p_near.xyz / p_near.w;
    float3 far_ws = p_far.xyz / p_far.w;
    ray = (far_ws - near_ws) / (z_far - z_near);
    origin = near_ws - ray * z_near;
  }

  void run(const LightData &lights, uint3 global_id)
  {
    /* XY dispatch; Z is the inner loop. */
    const int2 froxel_xy = int2(global_id.xy);

    /* Grid dimensions in froxels. */
    const int3 grid_size = imageSize(out_grid_img);

    if (any(greaterThanEqual(froxel_xy, grid_size.xy))) {
      return;
    }

    /* Light tiles under this column. The grid splits the render extent in
     * ceil(extent / 16) cells, a bit under the 16 px of a light tile, so a
     * column straddles at most 2x2 tiles: the union of their masks. The light
     * culling slab of a tile ends at its farthest opaque surface, behind which
     * no froxel is ever seen. */
    int2 extent = lights.game_lighting_buf.render_extent;
    int2 px_lo = (froxel_xy * extent) / grid_size.xy;
    int2 px_hi = ((froxel_xy + 1) * extent + grid_size.xy - 1) / grid_size.xy - 1;
    int2 tile_lo = min(px_lo / LIGHT_TILE_SIZE, lights.game_lighting_buf.tile_count - 1);
    int2 tile_hi = min(px_hi / LIGHT_TILE_SIZE, lights.game_lighting_buf.tile_count - 1);
    int word_count = lights.game_lighting_buf.word_count;
    float log_ratio = log(z_far / z_near);

    /* Sample of this frame: the whole column moves by the NDC jitter, as the
     * projection of the voxelized media, and each froxel toward the camera by
     * a depth noise in [0, 1) slice: EEVEE's eval_froxel and
     * volume_froxel_jitter, so the voxels and the lights are sampled at the
     * same points. */
    float2 uv_center = (float2(froxel_xy) + 0.5f) / float2(grid_size.xy);
    float2 uv = uv_center - 0.5f * jitter.xy;
    float depth_noise = fract(jitter.z + 52.9829189f * fract(0.06711056f * float(froxel_xy.x) +
                                                             0.00583715f * float(froxel_xy.y)));
    /* d_jittered = d_center * (z_far / z_near)^(-noise / grid_z). */
    float depth_jitter_scale = exp(-log_ratio * depth_noise / float(grid_size.z));

    /* The jittered column can leave the column span by half a froxel: add the
     * tile it samples. */
    int2 tile_sample = clamp(int2(uv * float2(extent)) / LIGHT_TILE_SIZE,
                             int2(0),
                             lights.game_lighting_buf.tile_count - 1);
    tile_lo = min(tile_lo, tile_sample);
    tile_hi = max(tile_hi, tile_sample);

    /* Centers place the boxes, whose edge coverage is already a filter, and
     * the history lookup; the jittered samples the lights. */
    float3 origin_center, ray_center, origin, ray;
    froxel_column(uv_center, origin_center, ray_center);
    froxel_column(uv, origin, ray);
    /* Toward the camera, constant along a column. */
    float3 view_dir = -normalize(ray);

    /* History: depth in the previous view is the dot with its view z row. */
    float4 history_depth_row = -float4(history_viewmat[0][2],
                                       history_viewmat[1][2],
                                       history_viewmat[2][2],
                                       history_viewmat[3][2]);
    float history_inv_log_ratio = 1.0f / log(history_z_far / history_z_near);

    /* Camera axes in world space: rows of the view rotation. */
    float3 cam_right = float3(viewmat[0][0], viewmat[1][0], viewmat[2][0]);
    float3 cam_up = float3(viewmat[0][1], viewmat[1][1], viewmat[2][1]);
    float3 cam_back = float3(viewmat[0][2], viewmat[1][2], viewmat[2][2]);

    for (int z = 0; z < grid_size.z; z++) {
      int3 froxel = int3(froxel_xy, z);
      float depth_center = z_near * exp(log_ratio * (float(z) + 0.5f) / float(grid_size.z));
      float4 center_pos4 = float4(origin_center + ray_center * depth_center, 1.0f);
      float view_depth = depth_center * depth_jitter_scale;
      float3 ws_pos = origin + ray * view_depth;

      /* Half extents of the froxel along the camera axes: a 1 / grid fraction
       * of the screen laterally, half a slice in depth. */
      float3 froxel_half = float3(depth_center * froxel_half_tan,
                                  0.5f * depth_center * log_ratio / float(grid_size.z));

      /* Medium of the froxel: sum of the constant media, each weighted by the
       * fraction of the froxel inside its box, so edges ramp over one froxel
       * instead of stepping at its center. The anisotropy is averaged over the
       * scattering media. */
      float3 sigma_s = float3(0.0f);
      float3 sigma_a = float3(0.0f);
      float3 emission = float3(0.0f);
      float g_sum = 0.0f;
      float g_weight = 0.0f;
      for (int b = 0; b < volume_box_count; b++) {
        VolumeBoxData box = volume_box_buf[b];
        float3 unit = float3(dot(box.world_to_unit_x, center_pos4),
                             dot(box.world_to_unit_y, center_pos4),
                             dot(box.world_to_unit_z, center_pos4));
        /* Froxel half extent along each box axis, in unit box coordinates:
         * support of the camera aligned froxel box, |J_a . e_i| h_i summed. */
        float3 radius = float3(dot(abs(float3(dot(box.world_to_unit_x.xyz, cam_right),
                                              dot(box.world_to_unit_x.xyz, cam_up),
                                              dot(box.world_to_unit_x.xyz, cam_back))),
                                   froxel_half),
                               dot(abs(float3(dot(box.world_to_unit_y.xyz, cam_right),
                                              dot(box.world_to_unit_y.xyz, cam_up),
                                              dot(box.world_to_unit_y.xyz, cam_back))),
                                   froxel_half),
                               dot(abs(float3(dot(box.world_to_unit_z.xyz, cam_right),
                                              dot(box.world_to_unit_z.xyz, cam_up),
                                              dot(box.world_to_unit_z.xyz, cam_back))),
                                   froxel_half));
        /* Unbounded medium: zero matrix, zero radius. */
        radius = max(radius, float3(1e-6f));
        /* Overlap of [unit - r, unit + r] with [-1, 1] per axis; the product
         * is exact for an axis aligned froxel, close otherwise. */
        float3 overlap = min(unit + radius, float3(1.0f)) - max(unit - radius, float3(-1.0f));
        float3 cover3 = clamp(overlap / (2.0f * radius), 0.0f, 1.0f);
        float coverage = cover3.x * cover3.y * cover3.z;
        if (coverage <= 0.0f) {
          continue;
        }
        sigma_s += box.scattering.rgb * coverage;
        sigma_a += box.absorption.rgb * coverage;
        emission += box.emission.rgb * coverage;
        if (any(greaterThan(box.scattering.rgb, float3(0.0f)))) {
          g_sum += box.scattering.a * coverage;
          g_weight += coverage;
        }
      }
      /* Voxelized media, written by their shaders at this same froxel. The
       * extinction grid holds scattering + absorption. */
      float3 sigma_e_voxels = float3(0.0f);
      if (use_voxels != 0) {
        float3 voxel_s = texelFetch(prop_scattering_tx, froxel, 0).rgb;
        sigma_e_voxels = texelFetch(prop_extinction_tx, froxel, 0).rgb;
        sigma_s += voxel_s;
        emission += texelFetch(prop_emission_tx, froxel, 0).rgb;
        g_sum += texelFetch(prop_phase_tx, froxel, 0).r;
        g_weight += texelFetch(prop_phase_weight_tx, froxel, 0).r;
        /* sigma_s now includes voxel_s, which the extinction grid has too. */
        sigma_e_voxels -= voxel_s;
      }
      /* Clamp g to [-0.99, 0.99]: the Henyey-Greenstein denominator
       *   (1 + g^2 - 2g cos(theta))^(3/2)
       * reaches zero at g = +-1, and the Inf would spread through the whole
       * column in the integration. */
      float g = clamp(g_sum / max(g_weight, 1.0f), -0.99f, 0.99f);
      float3 sigma_t = sigma_s + sigma_a + sigma_e_voxels;

      float3 in_scatter = emission;

      if (any(greaterThan(sigma_s, float3(0.0f)))) {
        for (int w = 0; w < word_count; w++) {
          uint bits = 0u;
          for (int ty = tile_lo.y; ty <= tile_hi.y; ty++) {
            for (int tx = tile_lo.x; tx <= tile_hi.x; tx++) {
              int tile = ty * lights.game_lighting_buf.tile_count.x + tx;
              bits |= lights.light_tile_mask_buf[tile * word_count + w];
            }
          }
          while (bits != 0u) {
            int bit = findLSB(bits);
            bits &= bits - 1u;
            GameLightData light = lights.light_buf[w * 32 + bit];

            float3 L;
            float3 irradiance = light_incoming(light, ws_pos, L) * light.volume_factor;
            if (all(equal(irradiance, float3(0.0f)))) {
              continue;
            }
            /* theta between the travel direction of the light (-L) and the
             * way to the camera: forward scattering (g > 0) peaks when looking
             * toward the light. */
            float phase = hg_phase(dot(-L, view_dir), g);
            float shadow = (light.shadow_index >= 0) ?
                               lights.shadow_volume(light, ws_pos, view_depth) :
                               1.0f;
            in_scatter += sigma_s * irradiance * phase * shadow;
          }
        }
      }

      /* Exponential moving average with last frame at the same world point:
       * the jitter of the 8 or so frames it holds spreads the samples over
       * the froxel. Off the previous grid, this frame alone. */
      if (history_opacity > 0.0f) {
        float4 hs = history_viewproj * center_pos4;
        float history_depth = dot(history_depth_row, center_pos4);
        if (hs.w > 0.0f && history_depth > 0.0f) {
          float3 uvw_history = float3(hs.xy / hs.w * 0.5f + 0.5f,
                                      log(history_depth / history_z_near) * history_inv_log_ratio);
          if (all(greaterThanEqual(uvw_history, float3(0.0f))) &&
              all(lessThanEqual(uvw_history, float3(1.0f))))
          {
            float3 scatter_history = textureLod(scatter_history_tx, uvw_history, 0.0f).rgb;
            float3 extinction_history = textureLod(extinction_history_tx, uvw_history, 0.0f).rgb;
            in_scatter = mix(in_scatter, scatter_history, history_opacity);
            sigma_t = mix(sigma_t, extinction_history, history_opacity);
          }
        }
        /* A NaN or Inf would otherwise live in the history forever and leak
         * to the neighbors through the filtering. */
        if (any(isnan(in_scatter)) || any(isinf(in_scatter)) || any(isnan(sigma_t)) ||
            any(isinf(sigma_t)))
        {
          in_scatter = float3(0.0f);
          sigma_t = float3(0.0f);
        }
      }

      imageStore(out_grid_img, froxel, float4(in_scatter, 0.0f));
      imageStore(out_extinction_img, froxel, float4(sigma_t, 0.0f));
    }
  }
};

[[compute, local_size(8, 8)]]
void scatter_main([[resource_table]] Scatter &srt,
                  [[resource_table]] const LightData &lights,
                  [[global_invocation_id]] const uint3 global_id)
{
  srt.run(lights, global_id);
}

}  // namespace eevee_game::volume

PipelineCompute eevee_game_volume_scatter(eevee_game::volume::scatter_main);
