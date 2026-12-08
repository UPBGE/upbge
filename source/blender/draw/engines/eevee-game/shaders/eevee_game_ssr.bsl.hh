/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Screen-space reflections: trace (half resolution).
 *
 * For the first GGX reflection closure of a pixel, smooth enough to be worth it, traces the
 * mirror direction (eevee_game_ssr_lib.bsl.hh) against the previous frame's opaque radiance,
 * reprojected. The lighting pass blends the world reflection toward the result. Rough surfaces
 * fade out: one mirror ray does not stand for a wide lobe.
 */

#include "eevee_game_ssr_lib.bsl.hh"
#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "gpu_shader_compat.hh"

namespace eevee_game::ssr {

struct Trace {
  [[sampler(0)]] sampler2D scene_color_tx;
  [[sampler(1)]] sampler2DDepth depth_tx;
  [[sampler(2)]] sampler2D hiz_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2D out_ssr_img;
  [[push_constant]] const float ssr_max_roughness;
  [[push_constant]] const float ssr_thickness;
  [[push_constant]] const int ssr_max_steps;
  [[push_constant]] const float4x4 viewprojinv;
  [[push_constant]] const float4x4 viewproj;
  /* Of the frame scene_color_tx was rendered with. */
  [[push_constant]] const float4x4 viewproj_prev;
  [[push_constant]] const float3 camera_pos;
  [[push_constant]] const float2 z_planes;
  [[push_constant]] const float2 screen_res;
  [[push_constant]] const float2 hiz_uv_scale;
};

float ign(float2 px)
{
  return fract(52.9829189f * fract(dot(px, float2(0.06711056f, 0.00583715f))));
}

[[compute, local_size(8, 8)]]
void trace_main([[resource_table]] Trace &srt,
                [[resource_table]] const gbuffer::Reader &reader,
                [[global_invocation_id]] const uint3 global_id)
{
  const int2 out_px = int2(global_id.xy);
  const int2 out_res = imageSize(srt.out_ssr_img);
  if (any(greaterThanEqual(out_px, out_res))) {
    return;
  }

  const int2 texel = min(out_px * 2, int2(srt.screen_res) - 1);
  float depth = reverse_z::read(texelFetch(srt.depth_tx, texel, 0).r);
  if (depth >= 1.0f) {
    imageStore(srt.out_ssr_img, out_px, float4(0.0f));
    return;
  }
  const gbuffer::Layers gbuf = reader.read_layers(texel);
  /* First reflection closure: the one the lighting pass blends. Its roughness is data.x. */
  float roughness = 2.0f;
  float3 N = float3(0.0f, 0.0f, 1.0f);
  for (int i = 0; i < GBUFFER_LAYER_MAX; i++) {
    if (gbuf.layer[i].type == CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID) {
      roughness = gbuf.layer[i].data.x;
      N = float3(gbuf.layer[i].N);
      break;
    }
  }

  const float2 uv = (float2(texel) + 0.5f) / srt.screen_res;
  const float3 P = ssr_screen_to_world(srt.viewprojinv, uv, depth);
  float4 result = ssr_trace(srt.hiz_tx,
                            srt.scene_color_tx,
                            P,
                            N,
                            roughness,
                            ign(float2(out_px)),
                            srt.camera_pos,
                            srt.viewproj,
                            srt.viewprojinv,
                            srt.viewproj_prev,
                            srt.z_planes,
                            srt.screen_res,
                            srt.hiz_uv_scale,
                            srt.ssr_max_steps,
                            srt.ssr_thickness,
                            srt.ssr_max_roughness);
  imageStore(srt.out_ssr_img, out_px, result);
}

}  // namespace eevee_game::ssr

PipelineCompute eevee_game_ssr_trace(eevee_game::ssr::trace_main);
