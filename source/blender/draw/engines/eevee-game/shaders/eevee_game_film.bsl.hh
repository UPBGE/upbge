/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Film: the mist pass of the viewport compositor, and the final draw into the viewport
 * (exposure, optional sRGB encode, depth).
 */

#include "eevee_game_shader_shared.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "gpu_shader_compat.hh"
#include "gpu_shader_fullscreen.bsl.hh"

namespace eevee_game::film {

/* -------------------------------------------------------------------- */
/** \name Mist
 * \{ */

struct Mist {
  /* Opaque scene depth, reversed (1 = near), render resolution. */
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[image(0, write, SFLOAT_16)]] image2D out_mist_img;
  [[push_constant]] const float4 mist_params;
  [[push_constant]] const float2 ray_scale;
  [[push_constant]] const float2 z_planes;
};

[[compute, local_size(8, 8)]]
void mist_main([[resource_table]] Mist &srt, [[global_invocation_id]] const uint3 global_id)
{
  const int2 px = int2(global_id.xy);
  const int2 size = imageSize(srt.out_mist_img);
  if (any(greaterThanEqual(px, size))) {
    return;
  }
  const float2 uv = (float2(px) + 0.5f) / float2(size);
  const float depth = reverse_z::read(texture(srt.depth_tx, uv).r);

  float distance;
  if (depth >= 0.9999f) {
    /* Background: at the far plane, as EEVEE reads it. */
    distance = srt.z_planes.y;
  }
  else {
    /* Same reconstruction as the depth of field. */
    const float view_z = (srt.z_planes.x * srt.z_planes.y) /
                         (srt.z_planes.y - depth * (srt.z_planes.y - srt.z_planes.x));
    distance = view_z;
    if (srt.mist_params.w > 0.0f) {
      const float2 ray = (uv * 2.0f - 1.0f) * srt.ray_scale;
      distance = view_z * sqrt(1.0f + dot(ray, ray));
    }
  }
  float mist = clamp(distance * srt.mist_params.x + srt.mist_params.y, 0.0f, 1.0f);
  /* Higher exponent gives a sharper transition, EEVEE's falloff shapes. */
  mist = pow(mist, srt.mist_params.z);
  imageStore(srt.out_mist_img, px, float4(mist));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Present
 * \{ */

struct Present {
  [[sampler(0)]] sampler2D color_tx;
  /* Opaque scene depth, reversed (1 = near), render resolution. */
  [[sampler(1)]] sampler2DDepth depth_tx;
  [[push_constant]] const float exposure;
  [[push_constant]] const int do_gamma_encode;
  /* Automatic exposure: the adapted value is read from the buffer. */
  [[storage(0, read)]] const uint (&exposure_buf)[];
  [[push_constant]] const int use_auto_exposure;
};

/* sRGB gamma encode, only when the swapchain is not a hardware sRGB surface.
 * IEC 61966-2-1: 12.92 x below 0.0031308, else 1.055 x^(1/2.4) - 0.055. */
float3 linear_to_srgb(float3 c)
{
  bool3 cutoff = lessThan(c, float3(0.0031308f));
  float3 lo = 12.92f * c;
  float3 hi = 1.055f * pow(max(c, float3(0.0031308f)), float3(1.0f / 2.4f)) - 0.055f;
  return mix(hi, lo, float3(cutoff));
}

struct VertOut {
  [[smooth]] float2 screen_uv;
};

[[vertex]]
void fullscreen_vert([[vertex_id]] const int vert_id,
                     [[position]] float4 &out_position,
                     [[out]] VertOut &v_out)
{
  fullscreen_vertex(vert_id, out_position, v_out.screen_uv);
}

struct PresentOut {
  [[frag_color(0)]] float4 color;
};

[[fragment]]
void present_frag([[resource_table]] const Present &srt,
                  [[in]] const VertOut v_in,
                  [[out]] PresentOut &frag_out,
                  [[frag_depth(any)]] float &out_depth)
{
  /* The interpolated UV, not frag_coord / texture size: the viewport origin is not always 0
   * (split viewports, window resize, where the viewport lags the texture allocation). */
  const float2 uv = v_in.screen_uv;

  float4 color = texture(srt.color_tx, uv);

  /* Exposure, a linear multiply in scene linear space: the view transform comes after. */
  color.rgb *= srt.exposure;
  /* Automatic exposure, adapted this frame by the exposure passes. The view settings exposure
   * (Color Management) is applied after this by the view transform: the compensation. */
  if (srt.use_auto_exposure != 0) {
    color.rgb *= uintBitsToFloat(srt.exposure_buf[EXPOSURE_SLOT_LINEAR]);
  }

  /* Gamma encode (skipped for hardware sRGB framebuffers). */
  if (srt.do_gamma_encode != 0) {
    color.rgb = linear_to_srgb(color.rgb);
  }

  /* The pipeline carries EEVEE's alpha, transmittance (1 = nothing drawn). The viewport expects
   * coverage, so that the editor background shows through where the scene left the pixel
   * empty. */
  color.a = 1.0f - color.a;

  frag_out.color = color;
  /* The viewport depth, in the standard convention (0 = near), for what reads it after the
   * engine: the culling gate occlusion, 2D filters, debug drawing. Nearest sample, the render
   * resolution can be lower than the viewport one. */
  out_depth = reverse_z::read(texture(srt.depth_tx, uv).r);
}

/** \} */

}  // namespace eevee_game::film

PipelineCompute eevee_game_film_mist(eevee_game::film::mist_main);
PipelineGraphic eevee_game_film_present(eevee_game::film::fullscreen_vert,
                                        eevee_game::film::present_frag);
