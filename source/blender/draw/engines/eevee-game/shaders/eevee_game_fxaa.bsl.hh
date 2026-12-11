/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * FXAA 3.11 (quality preset 25, adapted for HDR linear), one full-screen pass.
 */

#include "gpu_shader_compat.hh"
#include "gpu_shader_fullscreen.bsl.hh"

namespace eevee_game::fxaa {

/* The FXAA thresholds are contrasts of perceptual luma, as on a display. Linear luminance made
 * them far too high for every dark pixel: the edges of a dark scene were nearly all skipped.
 * Rec.709 luminance, HDR compressed to [0, 1) (Reinhard), then square rooted, the gamma 2
 * approximation of the original FXAA. */
float rgb_to_luma(float3 c)
{
  float l = max(dot(c, float3(0.2126f, 0.7152f, 0.0722f)), 0.0f);
  return sqrt(l / (1.0f + l));
}

struct Resources {
  [[sampler(0)]] sampler2D color_tx;
  [[push_constant]] const float fxaa_quality_subpix;
  [[push_constant]] const float fxaa_quality_edge_threshold;
  [[push_constant]] const float fxaa_quality_edge_threshold_min;

  float luma_at(float2 uv) const
  {
    return rgb_to_luma(texture(color_tx, uv).rgb);
  }

  /* Average luma of the two pixels around uv, which sits between them, half_step apart. */
  float luma_across_at(float2 uv, float2 half_step) const
  {
    return 0.5f * (luma_at(uv - half_step) + luma_at(uv + half_step));
  }
};

[[vertex]]
void fullscreen_vert([[vertex_id]] const int vert_id, [[position]] float4 &out_position)
{
  fullscreen_vertex(vert_id, out_position);
}

struct FragOut {
  [[frag_color(0)]] float4 color;
};

[[fragment]]
void fxaa_frag([[resource_table]] const Resources &srt,
               [[frag_coord]] const float4 frag_co,
               [[out]] FragOut &frag_out)
{
  float2 inv_res = 1.0f / float2(textureSize(srt.color_tx, 0));
  float2 uv = frag_co.xy * inv_res;

  /* Luma at the current pixel and its 4 cardinal neighbours. */
  float luma_m = srt.luma_at(uv);
  float luma_n = srt.luma_at(uv + float2(0.0f, inv_res.y));
  float luma_s = srt.luma_at(uv + float2(0.0f, -inv_res.y));
  float luma_e = srt.luma_at(uv + float2(inv_res.x, 0.0f));
  float luma_w = srt.luma_at(uv + float2(-inv_res.x, 0.0f));

  float range_max = max(max(luma_n, luma_s), max(luma_e, max(luma_w, luma_m)));
  float range_min = min(min(luma_n, luma_s), min(luma_e, min(luma_w, luma_m)));
  float range = range_max - range_min;

  /* Contrast below the threshold: no anti-aliasing. */
  if (range <
      max(srt.fxaa_quality_edge_threshold_min, range_max * srt.fxaa_quality_edge_threshold))
  {
    frag_out.color = texture(srt.color_tx, uv);
    return;
  }

  /* Diagonal neighbours, for the edge direction. */
  float luma_nw = srt.luma_at(uv + float2(-inv_res.x, inv_res.y));
  float luma_ne = srt.luma_at(uv + float2(inv_res.x, inv_res.y));
  float luma_sw = srt.luma_at(uv + float2(-inv_res.x, -inv_res.y));
  float luma_se = srt.luma_at(uv + float2(inv_res.x, -inv_res.y));

  /* Sub-pixel blend: how much the center deviates from the weighted 3x3 average. A high
   * deviation is an isolated thin feature (sub-pixel aliasing), blended more. */
  float luma_nswe = luma_n + luma_s + luma_e + luma_w;
  float luma_corners = luma_nw + luma_ne + luma_sw + luma_se;
  float luma_average = (luma_nswe * 2.0f + luma_corners) / 12.0f;
  float sub_pixel_offset_raw = clamp(abs(luma_average - luma_m) / range, 0.0f, 1.0f);
  float sub_pixel_offset = sub_pixel_offset_raw * sub_pixel_offset_raw * srt.fxaa_quality_subpix;

  /* Edge orientation, Sobel like. */
  float edge_h = abs(-2.0f * luma_w + luma_nw + luma_sw) +
                 abs(-2.0f * luma_m + luma_n + luma_s) * 2.0f +
                 abs(-2.0f * luma_e + luma_ne + luma_se);
  float edge_v = abs(-2.0f * luma_n + luma_nw + luma_ne) +
                 abs(-2.0f * luma_m + luma_w + luma_e) * 2.0f +
                 abs(-2.0f * luma_s + luma_sw + luma_se);

  bool is_horizontal = (edge_h >= edge_v);

  /* Step direction, across the edge. */
  float step_len = is_horizontal ? inv_res.y : inv_res.x;

  float luma_pos = is_horizontal ? luma_n : luma_e;
  float luma_neg = is_horizontal ? luma_s : luma_w;
  float gradient_pos = abs(luma_pos - luma_m);
  float gradient_neg = abs(luma_neg - luma_m);

  bool step_positive = (gradient_pos >= gradient_neg);
  float step_sign = step_positive ? 1.0f : -1.0f;

  float2 step_uv = is_horizontal ? float2(0.0f, step_sign * step_len) :
                                   float2(step_sign * step_len, 0.0f);

  /* Average luma across the edge. */
  float luma_local_avg = 0.5f * (luma_m + (step_positive ? luma_pos : luma_neg));
  float gradient_scaled = 0.25f * max(gradient_pos, gradient_neg);

  /* End of edge search. It walks along the edge, between the pixel and its neighbour across it.
   * The reference reads their average with one bilinear tap; here both pixels are read at their
   * centres and averaged, so the result does not depend on the sampler: with nearest sampling
   * the search stopped at once and only the sub-pixel blend was left. */
  float2 half_step = step_uv * 0.5f;
  float2 uv_p = uv + half_step;
  float2 uv_n = uv + half_step;
  float2 edge_step = is_horizontal ? float2(inv_res.x, 0.0f) : float2(0.0f, inv_res.y);

  bool done_p = false, done_n = false;
  float luma_end_p = 0.0f, luma_end_n = 0.0f;

  /* Step lengths of the search. */
  const float steps[10] = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.5f, 2.0f, 2.0f, 2.0f, 4.0f};

  for (int i = 0; i < 10; i++) {
    float s = steps[i];
    if (!done_p) {
      luma_end_p = srt.luma_across_at(uv_p + edge_step * s, half_step);
      done_p = abs(luma_end_p - luma_local_avg) >= gradient_scaled;
      uv_p += edge_step * s;
    }
    if (!done_n) {
      luma_end_n = srt.luma_across_at(uv_n - edge_step * s, half_step);
      done_n = abs(luma_end_n - luma_local_avg) >= gradient_scaled;
      uv_n -= edge_step * s;
    }
    if (done_p && done_n) {
      break;
    }
  }

  /* Blend amount from the position along the edge. */
  float dist_p = is_horizontal ? abs(uv_p.x - uv.x) : abs(uv_p.y - uv.y);
  float dist_n = is_horizontal ? abs(uv_n.x - uv.x) : abs(uv_n.y - uv.y);

  bool is_near_pos = (dist_p <= dist_n);
  float span = dist_p + dist_n;
  float pixel_offset = -(is_near_pos ? dist_p : dist_n) / span + 0.5f;

  /* Reject offsets that would blend in the wrong direction. */
  bool luma_m_smaller = (luma_m < luma_local_avg);
  bool correct_variation = ((is_near_pos ? (luma_end_p - luma_local_avg) :
                                           (luma_end_n - luma_local_avg)) < 0.0f) !=
                           luma_m_smaller;

  float final_offset = max(correct_variation ? pixel_offset : 0.0f, sub_pixel_offset);

  /* The color final_offset of a pixel toward the neighbour across the edge: the reference is
   * one bilinear tap there, here an explicit mix, for the same reason as the search. Alpha is
   * kept. */
  float4 center = texture(srt.color_tx, uv);
  float4 across = texture(srt.color_tx, uv + step_uv);
  /* Alpha too: an overlay is composited with it. */
  frag_out.color = mix(center, across, final_offset);
}

}  // namespace eevee_game::fxaa

PipelineGraphic eevee_game_fxaa(eevee_game::fxaa::fullscreen_vert, eevee_game::fxaa::fxaa_frag);
