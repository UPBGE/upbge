/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Depth of field: half resolution color and CoC, largest CoC per tile, dilation of the
 * foreground CoC, bokeh gather of the background and foreground layers, 3x3 filter of both
 * layers, full resolution composite.
 */

#include "eevee_game_shader_shared.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "gpu_shader_compat.hh"

namespace eevee_game::dof {

struct Params {
  /* (focus inverse distance, CoC scale, max radius, unused). */
  [[push_constant]] const float4 focus_params;
  [[push_constant]] const float2 z_planes;

  /* Signed CoC radius in render resolution pixels of a depth buffer value. */
  float coc_from_depth(float depth) const
  {
    const float ndc_depth = reverse_z::read(depth);
    /* The sky is at infinity. */
    float inv_z = 0.0f;
    if (ndc_depth < 0.9999f) {
      const float z_near = z_planes.x;
      const float z_far = z_planes.y;
      inv_z = (z_far - ndc_depth * (z_far - z_near)) / (z_near * z_far);
    }
    return clamp(focus_params.y * (focus_params.x - inv_z), -focus_params.z, focus_params.z);
  }
};

float dof_saturate(float x)
{
  return clamp(x, 0.0f, 1.0f);
}

/* Interleaved gradient noise (Jimenez 2014). */
float dof_ign(float2 px)
{
  return fract(52.9829189f * fract(dot(px, float2(0.06711056f, 0.00583715f))));
}

/* -------------------------------------------------------------------- */
/** \name Setup
 * \{ */

struct Setup {
  [[sampler(0)]] sampler2D in_color_tx;
  [[sampler(1)]] sampler2DDepth depth_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_setup_img;
};

[[compute, local_size(8, 8)]]
void setup_main([[resource_table]] const Params &params,
                [[resource_table]] Setup &srt,
                [[global_invocation_id]] const uint3 global_id)
{
  const int2 px = int2(global_id.xy);
  if (any(greaterThanEqual(px, imageSize(srt.out_setup_img)))) {
    return;
  }
  const int2 full_max = textureSize(srt.in_color_tx, 0) - 1;
  float3 color = float3(0.0f);
  float coc = 0.0f;
  for (int i = 0; i < 4; i++) {
    const int2 texel = min(px * 2 + int2(i & 1, i >> 1), full_max);
    color += texelFetch(srt.in_color_tx, texel, 0).rgb;
    coc += params.coc_from_depth(texelFetch(srt.depth_tx, texel, 0).r);
  }
  /* Half resolution pixels. */
  imageStore(srt.out_setup_img, px, float4(color * 0.25f, coc * 0.125f));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Tiles
 * \{ */

struct Tiles {
  [[sampler(0)]] sampler2D setup_tx;
  [[image(0, write, SFLOAT_16_16)]] image2D out_tiles_img;
};

[[compute, local_size(8, 8)]]
void tiles_main([[resource_table]] Tiles &srt, [[global_invocation_id]] const uint3 global_id)
{
  const int2 tile = int2(global_id.xy);
  if (any(greaterThanEqual(tile, imageSize(srt.out_tiles_img)))) {
    return;
  }
  const int2 texel_max = textureSize(srt.setup_tx, 0) - 1;
  float foreground = 0.0f;
  float background = 0.0f;
  for (int y = 0; y < DOF_TILE_SIZE; y++) {
    for (int x = 0; x < DOF_TILE_SIZE; x++) {
      const int2 texel = min(tile * DOF_TILE_SIZE + int2(x, y), texel_max);
      const float coc = texelFetch(srt.setup_tx, texel, 0).a;
      foreground = max(foreground, -coc);
      background = max(background, coc);
    }
  }
  imageStore(srt.out_tiles_img, tile, float4(foreground, background, 0.0f, 0.0f));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Dilate
 * \{ */

struct Dilate {
  [[sampler(0)]] sampler2D tiles_tx;
  [[image(0, write, SFLOAT_16_16)]] image2D out_tiles_img;
};

[[compute, local_size(8, 8)]]
void dilate_main([[resource_table]] const Params &params,
                 [[resource_table]] Dilate &srt,
                 [[global_invocation_id]] const uint3 global_id)
{
  const int2 tile = int2(global_id.xy);
  if (any(greaterThanEqual(tile, imageSize(srt.out_tiles_img)))) {
    return;
  }
  const int2 tile_max = textureSize(srt.tiles_tx, 0) - 1;
  /* Half resolution pixels. */
  const float max_radius = params.focus_params.z * 0.5f;
  const int reach = int(ceil(max_radius / float(DOF_TILE_SIZE)));
  float foreground = 0.0f;
  for (int y = -reach; y <= reach; y++) {
    for (int x = -reach; x <= reach; x++) {
      const int2 offset = int2(x, y);
      const float coc = texelFetch(srt.tiles_tx, clamp(tile + offset, int2(0), tile_max), 0).x;
      /* Shortest distance between the pixels of both tiles. */
      const float2 gap = max(float2(abs(offset) - 1), float2(0.0f)) * float(DOF_TILE_SIZE);
      if (coc >= length(gap)) {
        foreground = max(foreground, coc);
      }
    }
  }
  const float background = texelFetch(srt.tiles_tx, tile, 0).y;
  imageStore(srt.out_tiles_img, tile, float4(foreground, background, 0.0f, 0.0f));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Gather
 * \{ */

/* Part of a disk of the given radius that covers a sample at the given distance from its center,
 * smoothed over the sample spacing, but not wider than the disk: a disk smaller than the spacing
 * does not reach the next ring. */
float dof_coverage(float radius, float distance, float spacing)
{
  const float smoothing = clamp(radius * 0.5f, 1.0f, spacing);
  return dof_saturate((radius - distance) / smoothing + 0.5f);
}

struct DofAccum {
  float3 background;
  float background_weight;
  float3 foreground;
  float foreground_weight;
};

void dof_accumulate(
    DofAccum &acc, float4 sample_value, float center_coc, float distance, float spacing)
{
  const float coc = sample_value.a;
  /* 0: background or in focus, 1: foreground, blended over a pixel of CoC. */
  const float foreground = dof_saturate((-coc - DOF_FOREGROUND_MIN) / DOF_FOREGROUND_MIN);

  /* Background and focus layer: a neighbor covers this pixel as far as the smaller CoC of both.
   * The center sample is always counted. Under a foreground pixel what lies behind is unknown:
   * it continues what is seen past the edge of the foreground: the blurred background, gathered
   * as if this pixel were far behind, and the nearest sharp neighbors. The foreground layer
   * covers most of it. */
  const float radius = max(coc, 0.0f);
  float weight;
  if (center_coc > -DOF_FOREGROUND_MIN) {
    const float coverage = (distance > 0.0f) ? dof_coverage(min(radius, max(center_coc, 0.0f)),
                                                            distance,
                                                            spacing) :
                                               1.0f;
    weight = coverage / max(radius * radius, 1.0f);
  }
  else {
    const float in_focus = 1.0f - dof_saturate(radius / DOF_FOREGROUND_MIN);
    const float proximity = 1.0f / (1.0f + distance * distance);
    weight = dof_coverage(radius, distance, spacing) / max(radius * radius, 1.0f) +
             (in_focus + 1e-4f) * proximity * proximity;
  }
  weight *= 1.0f - foreground;
  acc.background += sample_value.rgb * weight;
  acc.background_weight += weight;

  /* Foreground layer. */
  const float foreground_radius = max(-coc, 1.0f);
  const float foreground_coverage = foreground *
                                    dof_coverage(foreground_radius, distance, spacing);
  const float density = foreground_coverage / (foreground_radius * foreground_radius);
  acc.foreground += sample_value.rgb * density;
  acc.foreground_weight += density;
}

struct Gather {
  [[sampler(0)]] sampler2D setup_tx;
  [[sampler(1)]] sampler2D tiles_tx;
  [[storage(0, read)]] const float2 (&dof_shape_buf)[];
  [[push_constant]] const float noise_offset;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_background_img;
  [[image(1, write, SFLOAT_16_16_16_16)]] image2D out_foreground_img;
};

[[compute, local_size(8, 8)]]
void gather_main([[resource_table]] Gather &srt, [[global_invocation_id]] const uint3 global_id)
{
  const int2 px = int2(global_id.xy);
  const int2 res = imageSize(srt.out_background_img);
  if (any(greaterThanEqual(px, res))) {
    return;
  }
  const float4 center = texelFetch(srt.setup_tx, px, 0);
  const float center_coc = center.a;
  /* The gather radius: this pixel's own disk, and any foreground disk that can reach it. */
  const float foreground_reach = texelFetch(srt.tiles_tx, px / DOF_TILE_SIZE, 0).x;
  const float radius = max(abs(center_coc), foreground_reach);
  if (radius < 0.5f) {
    imageStore(srt.out_background_img, px, center);
    imageStore(srt.out_foreground_img, px, float4(0.0f));
    return;
  }

  const int rings = clamp(int(ceil(radius / DOF_RING_SPACING)), 1, DOF_MAX_RINGS);
  /* Rings at radius * (ring + jitter - 0.5) / (rings + 0.5): the last one ends at the radius. */
  const float ring_scale = radius / (float(rings) + 0.5f);
  const float spacing = max(ring_scale, 1.0f);
  const float color_lod = clamp(log2(ring_scale), 0.0f, float(DOF_SETUP_MIPS - 1));
  /* Rotates along the outline and shifts across the ring, per pixel (and per frame under a
   * temporal resolve), so that the sparse rings turn into noise the filters remove. */
  const float2 noise_px = float2(px) + srt.noise_offset * float2(5.588238f, 7.0f);
  const float jitter_along = dof_ign(noise_px);
  const float jitter_across = dof_ign(noise_px.yx + float2(41.0f, 17.0f));

  DofAccum acc;
  acc.background = float3(0.0f);
  acc.background_weight = 0.0f;
  acc.foreground = float3(0.0f);
  acc.foreground_weight = 0.0f;
  /* The color averaged as the other samples, or a bright spot would stay in the bokeh center. */
  const float4 center_sample = float4(
      textureLod(srt.setup_tx, (float2(px) + 0.5f) / float2(res), color_lod).rgb, center_coc);
  dof_accumulate(acc, center_sample, center_coc, 0.0f, spacing);
  int sample_count = 1;

  const float2 pixel_center = float2(px) + 0.5f;
  for (int ring = 1; ring <= rings; ring++) {
    const int ring_count = 8 * ring;
    const float ring_radius = (float(ring) - 0.5f + jitter_across) * ring_scale;
    for (int i = 0; i < ring_count; i++) {
      const float along = (float(i) + jitter_along) / float(ring_count);
      const int index = min(int(along * float(DOF_SHAPE_LEN)), DOF_SHAPE_LEN - 1);
      /* The disk of the neighbor at -offset covers this pixel when offset lies inside it. */
      const float2 offset = srt.dof_shape_buf[index] * ring_radius;
      const float2 position = pixel_center - offset;
      const int2 texel = clamp(int2(floor(position)), int2(0), res - 1);
      /* The CoC of the pixel itself, the color averaged over the sample spacing. */
      float4 sample_value = textureLod(srt.setup_tx, position / float2(res), color_lod);
      sample_value.a = texelFetch(srt.setup_tx, texel, 0).a;
      dof_accumulate(acc, sample_value, center_coc, ring_radius, spacing);
    }
    sample_count += ring_count;
  }

  const float3 background = (acc.background_weight > 0.0f) ?
                                acc.background / acc.background_weight :
                                center.rgb;
  /* Each sample stands for 1 / sample_count of the gathered area, of radius^2 times the area of
   * a unit disk of the aperture shape; a foreground disk spreads over its own radius^2 times it:
   * coverage = sum(radius^2 / (sample_count * coc^2)) over the covering disks. That is 0.5 at the
   * edge of a foreground object, where what it hides behind is only guessed: doubled, it is
   * opaque up to its edge and fades over its CoC outside, which hides the guess. */
  const float alpha = dof_saturate(2.0f * acc.foreground_weight * radius * radius /
                                   float(sample_count));
  const float3 foreground = (acc.foreground_weight > 0.0f) ?
                                acc.foreground / acc.foreground_weight :
                                float3(0.0f);
  imageStore(srt.out_background_img, px, float4(background, center_coc));
  /* Premultiplied: the next stages filter it. */
  imageStore(srt.out_foreground_img, px, float4(foreground * alpha, alpha));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Filter
 * \{ */

struct Filter {
  [[sampler(0)]] sampler2D background_tx;
  [[sampler(1)]] sampler2D foreground_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_background_img;
  [[image(1, write, SFLOAT_16_16_16_16)]] image2D out_foreground_img;
};

[[compute, local_size(8, 8)]]
void filter_main([[resource_table]] Filter &srt, [[global_invocation_id]] const uint3 global_id)
{
  const int2 px = int2(global_id.xy);
  const int2 res = imageSize(srt.out_background_img);
  if (any(greaterThanEqual(px, res))) {
    return;
  }
  const float center_coc = texelFetch(srt.background_tx, px, 0).a;
  float4 background = float4(0.0f);
  float background_weight = 0.0f;
  float4 foreground = float4(0.0f);
  float foreground_weight = 0.0f;
  for (int y = -1; y <= 1; y++) {
    for (int x = -1; x <= 1; x++) {
      const int2 texel = clamp(px + int2(x, y), int2(0), res - 1);
      const float tent = float((2 - abs(x)) * (2 - abs(y)));
      const float4 b = texelFetch(srt.background_tx, texel, 0);
      /* Not across depth discontinuities: a sharp object keeps its outline. */
      const float w = tent / (1.0f + abs(b.a - center_coc));
      background += float4(b.rgb, 1.0f) * w;
      background_weight += w;
      foreground += texelFetch(srt.foreground_tx, texel, 0) * tent;
      foreground_weight += tent;
    }
  }
  imageStore(srt.out_background_img, px, float4(background.rgb / background_weight, center_coc));
  imageStore(srt.out_foreground_img, px, foreground / foreground_weight);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Resolve
 * \{ */

struct Resolve {
  [[sampler(0)]] sampler2D in_color_tx;
  [[sampler(1)]] sampler2DDepth depth_tx;
  [[sampler(2)]] sampler2D background_tx;
  [[sampler(3)]] sampler2D foreground_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_final_img;
};

[[compute, local_size(8, 8)]]
void resolve_main([[resource_table]] const Params &params,
                  [[resource_table]] Resolve &srt,
                  [[global_invocation_id]] const uint3 global_id)
{
  const int2 px = int2(global_id.xy);
  const int2 res = imageSize(srt.out_final_img);
  if (any(greaterThanEqual(px, res))) {
    return;
  }
  const float4 sharp = texelFetch(srt.in_color_tx, px, 0);
  /* Half resolution pixels. */
  const float coc = params.coc_from_depth(texelFetch(srt.depth_tx, px, 0).r) * 0.5f;

  /* Background layer: bilinear, but not across a CoC discontinuity (halos around sharp
   * objects). */
  const int2 half_res = textureSize(srt.background_tx, 0);
  const float2 half_pos = (float2(px) + 0.5f) * float2(half_res) / float2(res) - 0.5f;
  const int2 base = int2(floor(half_pos));
  const float2 f = half_pos - float2(base);
  float3 background = float3(0.0f);
  float background_weight = 0.0f;
  for (int i = 0; i < 4; i++) {
    const int2 o = int2(i & 1, i >> 1);
    const float4 b = texelFetch(srt.background_tx, clamp(base + o, int2(0), half_res - 1), 0);
    const float bilinear = ((o.x == 1) ? f.x : 1.0f - f.x) * ((o.y == 1) ? f.y : 1.0f - f.y);
    const float w = bilinear / (1.0f + abs(b.a - coc)) + 1e-6f;
    background += b.rgb * w;
    background_weight += w;
  }
  background /= background_weight;

  const float4 foreground = texture(srt.foreground_tx, (float2(px) + 0.5f) / float2(res));
  const float blur = smoothstep(0.5f, 1.5f, abs(coc));
  const float3 color = mix(sharp.rgb, background, blur) * (1.0f - foreground.a) + foreground.rgb;
  imageStore(srt.out_final_img, px, float4(color, sharp.a));
}

/** \} */

}  // namespace eevee_game::dof

PipelineCompute eevee_game_dof_setup(eevee_game::dof::setup_main);
PipelineCompute eevee_game_dof_tiles(eevee_game::dof::tiles_main);
PipelineCompute eevee_game_dof_dilate(eevee_game::dof::dilate_main);
PipelineCompute eevee_game_dof_gather(eevee_game::dof::gather_main);
PipelineCompute eevee_game_dof_filter(eevee_game::dof::filter_main);
PipelineCompute eevee_game_dof_resolve(eevee_game::dof::resolve_main);
