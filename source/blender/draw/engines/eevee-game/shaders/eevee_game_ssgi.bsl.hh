/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Screen-Space Global Illumination, half resolution: trace, joint bilateral blur and temporal
 * accumulation.
 *
 * One diffuse bounce of the previous frame's opaque radiance. Each pixel marches a few cosine
 * distributed rays in world space against the depth buffer. A ray that hits takes the radiance
 * of the hit point, reprojected into the previous frame; a ray that misses sees the world, which
 * the lighting pass already has. The trace output is therefore:
 *   rgb: sum of the hit radiance / ray count,
 *   a:   fraction of the rays that hit,
 * and the lighting pass replaces that fraction of the world diffuse light with the bounce.
 * Replacing instead of adding keeps the energy right: the bounce is what the occluder sends in
 * place of the world it hides.
 *
 * The noise rotates every frame (R2 sequence): the blur smooths it in space, the temporal pass
 * averages it over the frames.
 */

#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "gpu_shader_compat.hh"

namespace eevee_game::ssgi {

/* View depth from a conventional depth buffer value. z_planes: (near, far). */
float linear_depth(float2 z_planes, float depth)
{
  return (z_planes.x * z_planes.y) / (z_planes.y - depth * (z_planes.y - z_planes.x));
}

/* -------------------------------------------------------------------- */
/** \name Trace
 * \{ */

#define SSGI_HIT_LUMA_MAX 1.0f

/* Screen UV and window depth of a world position. */
float3 world_to_screen(float4x4 vp, float3 ws)
{
  float4 clip = vp * float4(ws, 1.0f);
  return (clip.xyz / clip.w) * 0.5f + 0.5f;
}

/* Interleaved gradient noise (Jimenez 2014). */
float ign(float2 px)
{
  return fract(52.9829189f * fract(dot(px, float2(0.06711056f, 0.00583715f))));
}

float3 cosine_direction(float2 u, float3 N)
{
  float sin_theta = sqrt(u.x);
  float cos_theta = sqrt(1.0f - u.x);
  float phi = u.y * 6.2831853f;
  float3 up = abs(N.z) < 0.999f ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f);
  float3 T = normalize(cross(up, N));
  float3 B = cross(N, T);
  return T * (sin_theta * cos(phi)) + B * (sin_theta * sin(phi)) + N * cos_theta;
}

struct Trace {
  [[sampler(0)]] sampler2D scene_color_tx;
  [[sampler(1)]] sampler2DDepth depth_tx;
  [[sampler(2)]] sampler2D hiz_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_ssgi_img;
  [[push_constant]] const float ssgi_intensity;
  [[push_constant]] const float ssgi_radius;
  [[push_constant]] const float ssgi_color_saturation;
  [[push_constant]] const int ssgi_quality_steps;
  [[push_constant]] const int ssgi_ray_count;
  /* Rotates the noise: the temporal pass averages successive frames. */
  [[push_constant]] const int ssgi_frame;
  [[push_constant]] const float4x4 viewprojinv;
  [[push_constant]] const float4x4 viewproj;
  /* Of the frame scene_color_tx was rendered with. */
  [[push_constant]] const float4x4 viewproj_prev;
  [[push_constant]] const float2 z_planes;
  [[push_constant]] const float2 screen_res;
  [[push_constant]] const float2 hiz_uv_scale;

  float3 reconstruct_world_pos(float2 uv, float depth) const
  {
    float4 ws = viewprojinv * float4(uv * 2.0f - 1.0f, depth * 2.0f - 1.0f, 1.0f);
    return ws.xyz / ws.w;
  }
};

[[compute, local_size(8, 8)]]
void trace_main([[resource_table]] Trace &srt,
                [[resource_table]] const gbuffer::Reader &reader,
                [[global_invocation_id]] const uint3 global_id)
{
  const int2 out_px = int2(global_id.xy);
  const int2 out_res = imageSize(srt.out_ssgi_img);
  if (any(greaterThanEqual(out_px, out_res))) {
    return;
  }

  /* Top left texel of the 2x2 block: the G-Buffer and the depth are read at the same texel. */
  const int2 texel = min(out_px * 2, int2(srt.screen_res) - 1);
  const float2 uv = (float2(texel) + 0.5f) / srt.screen_res;

  float depth = reverse_z::read(texelFetch(srt.depth_tx, texel, 0).r);
  /* Sky, or a surface without closure (emission only): nothing to light. A pixel without
   * closure never had its normal layer written. */
  if (depth >= 1.0f || reader.read_header(texel).is_empty()) {
    imageStore(srt.out_ssgi_img, out_px, float4(0.0f));
    return;
  }

  const float3 P = srt.reconstruct_world_pos(uv, depth);
  const float3 N = reader.read_normal(texel);
  const float view_dist = linear_depth(srt.z_planes, depth);
  /* Away from the surface, against self intersection on the depth quantization. */
  const float3 origin = P + N * (0.002f * view_dist + 0.01f);

  const float2 noise = fract(
      float2(ign(float2(out_px)), ign(float2(out_px) + float2(17.0f, 59.0f))) +
      float2(0.7548777f, 0.5698403f) * float(srt.ssgi_frame % 4096));

  float3 radiance = float3(0.0f);
  float hits = 0.0f;
  for (int r = 0; r < srt.ssgi_ray_count; r++) {
    /* Stratified on the first dimension, rotated per pixel. */
    float2 u = fract(
        float2((float(r) + noise.x) / float(srt.ssgi_ray_count), noise.y + float(r) * 0.618034f));
    float3 dir = cosine_direction(u, N);

    for (int i = 0; i < srt.ssgi_quality_steps; i++) {
      /* Quadratic distribution: dense near the surface, where contact matters. */
      float s = (float(i) + noise.x) / float(srt.ssgi_quality_steps);
      float t = srt.ssgi_radius * max(s * s, 0.02f);
      float3 ray_ws = origin + dir * t;
      float3 screen = world_to_screen(srt.viewproj, ray_ws);
      if (any(lessThan(screen.xy, float2(0.0f))) || any(greaterThan(screen.xy, float2(1.0f))) ||
          screen.z >= 1.0f)
      {
        break; /* Off screen: the world is seen. */
      }
      /* The opaque depth, conventional range, at a mip whose texel covers about an eighth of
       * the screen distance marched: neighbouring threads share texels instead of thrashing
       * the cache. The coarser mips hold the farthest depth, which only loses thin hits. */
      float march_px = length((screen.xy - uv) * srt.screen_res);
      float mip = clamp(log2(max(march_px, 1.0f)) - 3.0f, 0.0f, 5.0f);
      float scene_depth = textureLod(srt.hiz_tx, screen.xy * srt.hiz_uv_scale, mip).r;
      if (scene_depth >= 1.0f) {
        continue;
      }
      float delta = linear_depth(srt.z_planes, screen.z) - linear_depth(srt.z_planes, scene_depth);
      if (delta > 0.0f) {
        /* Behind the depth buffer. A thin layer counts as a hit, more is a ray passing behind
         * an object, which the depth buffer cannot tell from a solid. */
        if (delta < 0.25f + t * 0.5f) {
          float3 prev = world_to_screen(srt.viewproj_prev, ray_ws);
          if (all(greaterThan(prev.xy, float2(0.0f))) && all(lessThan(prev.xy, float2(1.0f)))) {
            float3 hit = textureLod(srt.scene_color_tx, prev.xy, 0.0f).rgb;
            float luma = dot(hit, float3(0.2126f, 0.7152f, 0.0722f));
            /* Firefly clamp: a small bright emitter is found by one ray in many, and four rays
             * per pixel cannot average that out. Losing some of its bounce is the lesser evil. */
            hit *= min(1.0f, SSGI_HIT_LUMA_MAX / max(luma, 1e-6f));
            luma = min(luma, SSGI_HIT_LUMA_MAX);
            radiance += mix(float3(luma), hit, srt.ssgi_color_saturation);
            hits += 1.0f;
          }
        }
        break;
      }
    }
  }

  const float inv = 1.0f / float(srt.ssgi_ray_count);
  imageStore(srt.out_ssgi_img, out_px, float4(radiance * (inv * srt.ssgi_intensity), hits * inv));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Blur
 * \{ */

/* Joint bilateral 3x3 blur at half resolution. */
struct Blur {
  [[sampler(0)]] sampler2D ssgi_lowres_tx;
  /* Mip 1: depth of the half resolution texels. */
  [[sampler(1)]] sampler2D hiz_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_ssgi_img;
  [[push_constant]] const float2 z_planes;
};

[[compute, local_size(8, 8)]]
void blur_main([[resource_table]] Blur &srt, [[global_invocation_id]] const uint3 global_id)
{
  /* Depth difference (world units) at which a neighbour's weight drops to 1/e. 0.15 m keeps the
   * result from bleeding across walls and floors. */
  constexpr float depth_sigma = 0.15f;

  const int2 out_px = int2(global_id.xy);
  const int2 out_res = imageSize(srt.out_ssgi_img);
  if (any(greaterThanEqual(out_px, out_res))) {
    return;
  }

  /* Mip 1 of the pyramid: the half resolution opaque depth, conventional range. */
  float ref_depth = texelFetch(srt.hiz_tx, out_px, 1).r;
  if (ref_depth >= 1.0f) {
    imageStore(srt.out_ssgi_img, out_px, float4(0.0f));
    return;
  }
  float ref_lin = linear_depth(srt.z_planes, ref_depth);

  float4 sum = float4(0.0f);
  float weight_sum = 0.0f;
  for (int y = -1; y <= 1; y++) {
    for (int x = -1; x <= 1; x++) {
      int2 texel = clamp(out_px + int2(x, y), int2(0), out_res - 1);
      /* Gaussian sigma 1: 1/4, 1/8, 1/16 from the center out. */
      float spatial = ((x == 0) ? 2.0f : 1.0f) * ((y == 0) ? 2.0f : 1.0f) * 0.0625f;
      float delta = ref_lin - linear_depth(srt.z_planes, texelFetch(srt.hiz_tx, texel, 1).r);
      float w = spatial * exp(-(delta * delta) * (1.0f / (depth_sigma * depth_sigma)));
      sum += texelFetch(srt.ssgi_lowres_tx, texel, 0) * w;
      weight_sum += w;
    }
  }
  /* The center weighs 1/4 at least: weight_sum is never zero. */
  imageStore(srt.out_ssgi_img, out_px, sum / weight_sum);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Temporal
 * \{ */

/* Temporal accumulation of the filtered bounce at half resolution. */
struct Temporal {
  [[sampler(0)]] sampler2D ssgi_cur_tx;
  [[sampler(1)]] sampler2D history_tx;
  /* Linear depth and frame count of the history. */
  [[sampler(2)]] sampler2D history_meta_tx;
  /* Mip 1: depth of the half resolution texels. */
  [[sampler(3)]] sampler2D hiz_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_ssgi_img;
  [[image(1, write, SFLOAT_16_16_16_16)]] image2D out_history_img;
  [[image(2, write, SFLOAT_16_16)]] image2D out_meta_img;
  [[push_constant]] const float4x4 viewprojinv;
  /* Of the frame the history was made with. */
  [[push_constant]] const float4x4 viewproj_prev;
  [[push_constant]] const float2 z_planes;
  [[push_constant]] const int use_history;
  [[push_constant]] const float max_count;
  /* Spread of the neighbourhood the history is clamped to, in standard deviations; 0 = off. */
  [[push_constant]] const float clamp_sigma;
};

[[compute, local_size(8, 8)]]
void temporal_main([[resource_table]] Temporal &srt,
                   [[global_invocation_id]] const uint3 global_id)
{
  const int2 out_px = int2(global_id.xy);
  const int2 out_res = imageSize(srt.out_ssgi_img);
  if (any(greaterThanEqual(out_px, out_res))) {
    return;
  }

  /* Mip 1 of the pyramid: the half resolution opaque depth, conventional range. */
  const float depth = texelFetch(srt.hiz_tx, out_px, 1).r;
  if (depth >= 1.0f) {
    imageStore(srt.out_ssgi_img, out_px, float4(0.0f));
    imageStore(srt.out_history_img, out_px, float4(0.0f));
    imageStore(srt.out_meta_img, out_px, float4(0.0f));
    return;
  }
  const float lin = linear_depth(srt.z_planes, depth);

  const float4 cur = texelFetch(srt.ssgi_cur_tx, out_px, 0);
  float4 m1 = float4(0.0f), m2 = float4(0.0f);
  for (int y = -1; y <= 1; y++) {
    for (int x = -1; x <= 1; x++) {
      const float4 v = texelFetch(
          srt.ssgi_cur_tx, clamp(out_px + int2(x, y), int2(0), out_res - 1), 0);
      m1 += v;
      m2 += v * v;
    }
  }
  m1 *= 1.0f / 9.0f;
  m2 *= 1.0f / 9.0f;
  const float4 sigma = sqrt(max(m2 - m1 * m1, float4(0.0f)));

  float count = 0.0f;
  float4 history = cur;
  if (srt.use_history != 0) {
    /* Where this texel's surface was on the previous frame's screen. */
    const float2 uv = (float2(out_px) + 0.5f) / float2(out_res);
    const float4 ws = srt.viewprojinv * float4(uv * 2.0f - 1.0f, depth * 2.0f - 1.0f, 1.0f);
    const float4 clip = srt.viewproj_prev * float4(ws.xyz / ws.w, 1.0f);
    const float3 prev = (clip.xyz / clip.w) * 0.5f + 0.5f;
    if (all(greaterThan(prev.xy, float2(0.0f))) && all(lessThan(prev.xy, float2(1.0f)))) {
      const int2 prev_px = clamp(int2(prev.xy * float2(out_res)), int2(0), out_res - 1);
      const float2 meta = texelFetch(srt.history_meta_tx, prev_px, 0).xy;
      const float prev_lin = linear_depth(srt.z_planes, prev.z);
      if (meta.y > 0.0f && abs(meta.x - prev_lin) < 0.05f * prev_lin + 0.02f) {
        count = meta.y;
        history = textureLod(srt.history_tx, prev.xy, 0.0f);
      }
    }
  }
  if (srt.clamp_sigma > 0.0f) {
    history = clamp(history, m1 - sigma * srt.clamp_sigma, m1 + sigma * srt.clamp_sigma);
  }

  count = min(count + 1.0f, srt.max_count);
  const float4 result = mix(history, cur, 1.0f / count);
  imageStore(srt.out_ssgi_img, out_px, result);
  imageStore(srt.out_history_img, out_px, result);
  imageStore(srt.out_meta_img, out_px, float4(lin, count, 0.0f, 0.0f));
}

/** \} */

}  // namespace eevee_game::ssgi

PipelineCompute eevee_game_ssgi_main(eevee_game::ssgi::trace_main);
PipelineCompute eevee_game_ssgi_blur(eevee_game::ssgi::blur_main);
PipelineCompute eevee_game_ssgi_temporal(eevee_game::ssgi::temporal_main);
