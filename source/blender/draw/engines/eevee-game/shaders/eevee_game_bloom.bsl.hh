/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Bloom, as legacy EEVEE (effect_bloom_frag.glsl, Blender 2.80 to 4.1): a chain of downsamples,
 * then of upsamples added to the finer level, then the composite into the scene color.
 * `texel` is the texel size of the sampled texture, sampled with bilinear filtering.
 *
 * Local groups 8x8.
 */

#include "gpu_shader_compat.hh"

namespace eevee_game::bloom {

float brightness(float3 c)
{
  return max(max(c.r, c.g), c.b);
}

/* 4x4 box: four bilinear taps on the texel corners. */
float3 downsample(sampler2D tex, float2 uv, float2 texel)
{
  float4 d = texel.xyxy * float4(-1.0f, -1.0f, 1.0f, 1.0f);
  float3 s = textureLod(tex, uv + d.xy, 0.0f).rgb;
  s += textureLod(tex, uv + d.zy, 0.0f).rgb;
  s += textureLod(tex, uv + d.xw, 0.0f).rgb;
  s += textureLod(tex, uv + d.zw, 0.0f).rgb;
  return s * 0.25f;
}

/* Same footprint, weighted by 1 / (1 + brightness) (Karis 2013): an isolated very bright pixel
 * moving by a texel does not make the whole bloom flicker. */
float3 downsample_antiflicker(sampler2D tex, float2 uv, float2 texel)
{
  float4 d = texel.xyxy * float4(-1.0f, -1.0f, 1.0f, 1.0f);
  float3 s1 = textureLod(tex, uv + d.xy, 0.0f).rgb;
  float3 s2 = textureLod(tex, uv + d.zy, 0.0f).rgb;
  float3 s3 = textureLod(tex, uv + d.xw, 0.0f).rgb;
  float3 s4 = textureLod(tex, uv + d.zw, 0.0f).rgb;
  float w1 = 1.0f / (brightness(s1) + 1.0f);
  float w2 = 1.0f / (brightness(s2) + 1.0f);
  float w3 = 1.0f / (brightness(s3) + 1.0f);
  float w4 = 1.0f / (brightness(s4) + 1.0f);
  return (s1 * w1 + s2 * w2 + s3 * w3 + s4 * w4) / (w1 + w2 + w3 + w4);
}

/* 9 tap tent (bilinear taps), `sample_scale` texels apart. */
float3 upsample(sampler2D tex, float2 uv, float2 texel, float sample_scale)
{
  float4 d = texel.xyxy * float4(1.0f, 1.0f, -1.0f, 0.0f) * sample_scale;
  float3 s = textureLod(tex, uv - d.xy, 0.0f).rgb;
  s += textureLod(tex, uv - d.wy, 0.0f).rgb * 2.0f;
  s += textureLod(tex, uv - d.zy, 0.0f).rgb;
  s += textureLod(tex, uv + d.zw, 0.0f).rgb * 2.0f;
  s += textureLod(tex, uv, 0.0f).rgb * 4.0f;
  s += textureLod(tex, uv + d.xw, 0.0f).rgb * 2.0f;
  s += textureLod(tex, uv + d.zy, 0.0f).rgb;
  s += textureLod(tex, uv + d.wy, 0.0f).rgb * 2.0f;
  s += textureLod(tex, uv + d.xy, 0.0f).rgb;
  return s * (1.0f / 16.0f);
}

/* The first dispatch (is_blit) filters the scene color to half resolution, keeps the part above
 * the threshold with a quadratic knee and clamps it. The other levels halve the previous one.
 * curve_threshold: (threshold - knee, 2 knee, 0.25 / knee, threshold). */
struct Downsample {
  [[sampler(0)]] sampler2D in_color_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_color_img;
  [[push_constant]] const float4 curve_threshold;
  [[push_constant]] const float clamp_intensity;
  [[push_constant]] const bool is_blit;
};

[[compute, local_size(8, 8)]]
void downsample_main([[resource_table]] Downsample &srt,
                     [[global_invocation_id]] const uint3 global_id)
{
  const int2 out_px = int2(global_id.xy);
  const int2 out_res = imageSize(srt.out_color_img);
  if (any(greaterThanEqual(out_px, out_res))) {
    return;
  }
  const float2 uv = (float2(out_px) + 0.5f) / float2(out_res);
  const float2 texel = 1.0f / float2(textureSize(srt.in_color_tx, 0));

  float3 color;
  if (srt.is_blit) {
    color = downsample_antiflicker(srt.in_color_tx, uv, texel);
    float br = brightness(color);
    /* Under the threshold: quadratic curve over the knee. */
    float rq = clamp(br - srt.curve_threshold.x, 0.0f, srt.curve_threshold.y);
    rq = srt.curve_threshold.z * rq * rq;
    color *= max(rq, br - srt.curve_threshold.w) / max(1e-5f, br);
    if (srt.clamp_intensity > 0.0f) {
      br = max(1e-5f, brightness(color));
      color *= 1.0f - max(0.0f, br - srt.clamp_intensity) / br;
    }
    /* A NaN or an infinite value in the scene would spread over the whole bloom. */
    if (!all(lessThan(abs(color), float3(65000.0f)))) {
      color = float3(0.0f);
    }
  }
  else {
    color = downsample(srt.in_color_tx, uv, texel);
  }
  imageStore(srt.out_color_img, out_px, float4(color, 1.0f));
}

/* The tent filtered coarser level is added to the finer one, in place. The finer level is only
 * read here, at the same texel. */
struct Upsample {
  [[sampler(0)]] sampler2D in_blur_tx;
  [[image(0, read_write, SFLOAT_16_16_16_16)]] image2D out_color_img;
  [[push_constant]] const float sample_scale;
};

[[compute, local_size(8, 8)]]
void upsample_main([[resource_table]] Upsample &srt,
                   [[global_invocation_id]] const uint3 global_id)
{
  const int2 out_px = int2(global_id.xy);
  const int2 out_res = imageSize(srt.out_color_img);
  if (any(greaterThanEqual(out_px, out_res))) {
    return;
  }
  const float2 uv = (float2(out_px) + 0.5f) / float2(out_res);
  const float2 texel = 1.0f / float2(textureSize(srt.in_blur_tx, 0));
  const float3 blur = upsample(srt.in_blur_tx, uv, texel, srt.sample_scale);
  const float4 base = imageLoad(srt.out_color_img, out_px);
  imageStore(srt.out_color_img, out_px, float4(base.rgb + blur, base.a));
}

/* The finest accumulated level, tent filtered, times the bloom color (color times intensity) is
 * added to the scene color in place. */
struct Composite {
  [[sampler(0)]] sampler2D bloom_tx;
  [[image(0, read_write, SFLOAT_16_16_16_16)]] image2D combined_img;
  [[push_constant]] const float3 bloom_color;
  [[push_constant]] const float sample_scale;
};

[[compute, local_size(8, 8)]]
void composite_main([[resource_table]] Composite &srt,
                    [[global_invocation_id]] const uint3 global_id)
{
  const int2 out_px = int2(global_id.xy);
  const int2 out_res = imageSize(srt.combined_img);
  if (any(greaterThanEqual(out_px, out_res))) {
    return;
  }
  const float2 uv = (float2(out_px) + 0.5f) / float2(out_res);
  const float2 texel = 1.0f / float2(textureSize(srt.bloom_tx, 0));
  const float3 blur = upsample(srt.bloom_tx, uv, texel, srt.sample_scale);
  const float4 combined = imageLoad(srt.combined_img, out_px);
  imageStore(srt.combined_img, out_px, float4(combined.rgb + blur * srt.bloom_color, combined.a));
}

}  // namespace eevee_game::bloom

PipelineCompute eevee_game_bloom_downsample(eevee_game::bloom::downsample_main);
PipelineCompute eevee_game_bloom_upsample(eevee_game::bloom::upsample_main);
PipelineCompute eevee_game_bloom_composite(eevee_game::bloom::composite_main);
