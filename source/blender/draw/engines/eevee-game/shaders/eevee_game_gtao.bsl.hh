/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * GTAO: horizon based ambient occlusion (cosine weighted) at half resolution, then a joint
 * bilateral upscale to full resolution.
 *
 * For each pixel, a fixed number of directions in the tangent plane give the largest elevation
 * angle to the horizon on both sides. The AO factor is derived from the solid angle of the
 * occluded hemisphere:
 *
 *   AO = 1 - (1/N) * sum_directions [sin(h1) + sin(h2)] * 0.5
 *
 * Reference: "Practical Realtime Strategies for Accurate Indirect Occlusion", Jimenez et al.
 * 2016 (GTAO formulation).
 *
 * - 4 directions x quality_steps samples per direction (default: 4x6 = 24 taps);
 * - half resolution to cut the cost by 4, the bilateral upsample restores the edges;
 * - interleaved gradient noise turns the directions per pixel, against banding;
 * - no temporal accumulation here (the temporal resolve provides it).
 */

#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "gpu_shader_compat.hh"

namespace eevee_game::gtao {

/* -------------------------------------------------------------------- */
/** \name Main
 * \{ */

struct Main {
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[sampler(1)]] sampler2D hiz_tx;
  [[image(0, write, UNORM_8)]] image2D out_ao_img;
  [[push_constant]] const float gtao_radius;
  [[push_constant]] const float gtao_falloff;
  [[push_constant]] const float gtao_intensity;
  [[push_constant]] const int gtao_quality_steps;
  [[push_constant]] const float4x4 viewprojinv;
  [[push_constant]] const float2 z_planes;
  [[push_constant]] const float2 screen_res;
  [[push_constant]] const float2 hiz_uv_scale;
  /* Pixels covered by one world unit at a view distance of 1. */
  [[push_constant]] const float pixel_scale;

  float linear_depth(float ndc_d) const
  {
    return (z_planes.x * z_planes.y) / (z_planes.y - ndc_d * (z_planes.y - z_planes.x));
  }

  /* World-space position from UV and NDC depth. */
  float3 reconstruct_world_pos(float2 uv, float ndc_depth) const
  {
    float4 ws = viewprojinv * float4(uv * 2.0f - 1.0f, ndc_depth * 2.0f - 1.0f, 1.0f);
    return ws.xyz / ws.w;
  }

  /* Largest sine of the elevation above the tangent plane of the surface normal along a screen
   * direction, marched in the Hi-Z from the surface point's UV. In [0, 1]. */
  float horizon_search(float3 world_pos,
                       float3 world_normal,
                       float2 base_uv,
                       float2 ray_uv_dir,
                       float step_px,
                       int steps) const
  {
    float max_horizon = -1.0f;

    for (int i = 1; i <= steps; i++) {
      float2 sample_uv = base_uv + ray_uv_dir * (float(i) * step_px);
      /* Don't wrap around screen edges. */
      if (any(lessThan(sample_uv, float2(0.0f))) || any(greaterThan(sample_uv, float2(1.0f)))) {
        break;
      }

      /* One texel of the mip covers about a quarter of the distance marched: neighbouring
       * threads then read the same texels, the full resolution depth thrashed the cache. */
      float mip = clamp(log2(float(i) * step_px) - 2.0f, 0.0f, 5.0f);
      /* The pyramid is padded to a multiple of 64 px: screen UV -> pyramid UV. */
      float ndc_depth = textureLod(hiz_tx, sample_uv * hiz_uv_scale, mip).r;
      if (ndc_depth >= 0.9999f) {
        continue; /* Sky: no occlusion. */
      }

      float3 horizon_v = reconstruct_world_pos(sample_uv, ndc_depth) - world_pos;
      float len = length(horizon_v);
      if (len > gtao_radius) {
        break; /* Past influence radius: further steps can only be farther. */
      }
      /* Attenuation: falls off with distance so nearby geometry dominates. */
      float falloff = 1.0f - pow(len / gtao_radius, gtao_falloff);
      float sin_h = dot(horizon_v, world_normal) / max(len, 1e-4f) * falloff;
      max_horizon = max(max_horizon, sin_h);
    }
    return max(max_horizon, 0.0f);
  }
};

/* Interleaved gradient noise (Jimenez 2014) as an angle in [0, 2 pi). */
float noise_angle(int2 px)
{
  float magic = dot(float2(px), float2(0.06711056f, 0.00583715f));
  return fract(52.9829189f * fract(magic)) * 6.283185f;
}

[[compute, local_size(8, 8)]]
void main_main([[resource_table]] Main &srt,
               [[resource_table]] const gbuffer::Reader &reader,
               [[global_invocation_id]] const uint3 global_id)
{
  /* This pass runs at half resolution. */
  const int2 out_px = int2(global_id.xy);
  const int2 out_res = imageSize(srt.out_ao_img);
  if (any(greaterThanEqual(out_px, out_res))) {
    return;
  }

  /* The full resolution depth at the centre of the 2x2 block this pixel covers. */
  const float2 uv = (float2(out_px) * 2.0f + 1.0f) / srt.screen_res;
  float ndc_depth = reverse_z::read(texture(srt.depth_tx, uv).r);
  if (ndc_depth >= 0.9999f) {
    imageStore(srt.out_ao_img, out_px, float4(1.0f));
    return;
  }

  float3 world_pos = srt.reconstruct_world_pos(uv, ndc_depth);
  /* Shading normal of the first closure. A pixel can have depth and still no closure (emission
   * only surface): its normal layer was never written, and decoding garbage would spread NaNs
   * through the filters downstream. */
  int2 gbuf_texel = int2(uv * srt.screen_res);
  if (reader.read_header(gbuf_texel).is_empty()) {
    imageStore(srt.out_ao_img, out_px, float4(1.0f));
    return;
  }
  float3 world_normal = reader.read_normal(gbuf_texel);

  /* Step size: the radius projected at the pixel depth, split in steps, at least one full
   * resolution pixel and at most an eighth of the screen per step. The search directions are
   * in pixels, so the steps are in pixels too. */
  float radius_px = srt.gtao_radius * srt.pixel_scale / srt.linear_depth(ndc_depth);
  float step_size_px = clamp(
      radius_px / float(srt.gtao_quality_steps), 1.0f, srt.screen_res.y * 0.125f);

  /* Evenly spaced directions with per-pixel noise rotation. */
  constexpr int num_dirs = 4;
  float noise_rot = noise_angle(out_px);
  float ao_accum = 0.0f;
  for (int d = 0; d < num_dirs; d++) {
    float angle = noise_rot + float(d) * (3.14159265f / float(num_dirs));
    float2 dir_uv = float2(cos(angle), sin(angle)) / srt.screen_res;
    /* Both sides of this axis, sines of the horizons. */
    float h_pos = srt.horizon_search(
        world_pos, world_normal, uv, dir_uv, step_size_px, srt.gtao_quality_steps);
    float h_neg = srt.horizon_search(
        world_pos, world_normal, uv, -dir_uv, step_size_px, srt.gtao_quality_steps);
    ao_accum += 1.0f - (h_pos + h_neg) * 0.5f;
  }

  /* Clamped against negative values from noisy normals. */
  float ao = clamp(ao_accum / float(num_dirs) * srt.gtao_intensity, 0.0f, 1.0f);
  imageStore(srt.out_ao_img, out_px, float4(ao, 0.0f, 0.0f, 0.0f));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Upsample
 * \{ */

struct Upsample {
  [[sampler(0)]] sampler2D ao_lowres_tx;
  [[sampler(1)]] sampler2DDepth depth_tx;
  [[image(0, write, UNORM_8)]] image2D out_ao_final_img;
  [[push_constant]] const float2 z_planes;
  [[push_constant]] const float2 screen_res;

  float linear_depth(float ndc_d) const
  {
    return (z_planes.x * z_planes.y) / (z_planes.y - ndc_d * (z_planes.y - z_planes.x));
  }
};

[[compute, local_size(8, 8)]]
void upsample_main([[resource_table]] Upsample &srt,
                   [[global_invocation_id]] const uint3 global_id)
{
  /* Linear depth difference at which a neighbour's contribution fades out. */
  constexpr float depth_sigma = 0.2f;

  const int2 out_px = int2(global_id.xy);
  const int2 out_res = imageSize(srt.out_ao_final_img);

  if (any(greaterThanEqual(out_px, out_res))) {
    return;
  }

  const float2 full_uv = (float2(out_px) + 0.5f) / srt.screen_res;

  /* Reference of the bilateral weights. */
  float ref_ndc = reverse_z::read(texture(srt.depth_tx, full_uv).r);
  float ref_lin = srt.linear_depth(ref_ndc);

  /* Sky: no AO. */
  if (ref_ndc >= 0.9999f) {
    imageStore(srt.out_ao_final_img, out_px, float4(1.0f));
    return;
  }

  /* The same UV in the half resolution texture: the four half resolution texels around. */
  const float2 half_texel = 1.0f / float2(textureSize(srt.ao_lowres_tx, 0));
  const float2 half_uv = full_uv;
  const float2 half_offset = half_texel * 0.5f;

  float ao_sum = 0.0f;
  float weight_sum = 0.0f;

  for (int i = 0; i < 4; i++) {
    const float2 offset = float2((i & 1) != 0 ? half_offset.x : -half_offset.x,
                                 (i & 2) != 0 ? half_offset.y : -half_offset.y);
    float2 sample_uv = half_uv + offset;
    float sample_ao = texture(srt.ao_lowres_tx, sample_uv).r;

    float sample_ndc = reverse_z::read(texture(srt.depth_tx, sample_uv).r);
    float sample_lin = srt.linear_depth(sample_ndc);

    /* Gaussian in depth: the AO of a wall does not bleed onto the floor. */
    float depth_diff = ref_lin - sample_lin;
    float weight = exp(-(depth_diff * depth_diff) / (depth_sigma * depth_sigma));

    ao_sum += sample_ao * weight;
    weight_sum += weight;
  }

  /* Every neighbour suppressed (extreme depth discontinuity): the center sample. */
  float ao;
  if (weight_sum < 1e-4f) {
    ao = texture(srt.ao_lowres_tx, half_uv).r;
  }
  else {
    ao = ao_sum / weight_sum;
  }

  imageStore(srt.out_ao_final_img, out_px, float4(ao, 0.0f, 0.0f, 0.0f));
}

/** \} */

}  // namespace eevee_game::gtao

PipelineCompute eevee_game_gtao_main(eevee_game::gtao::main_main);
PipelineCompute eevee_game_gtao_upsample(eevee_game::gtao::upsample_main);
