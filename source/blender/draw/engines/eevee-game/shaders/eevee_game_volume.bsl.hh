/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Volumetrics, the froxel grid: front to back Beer-Lambert accumulation along Z of what the
 * scatter pass (eevee_game_volume_scatter.bsl.hh) injected, and the composite over the scene.
 * The slices are spaced exponentially: z(w) = z_near (z_far / z_near)^w.
 */

#include "eevee_reverse_z_lib.bsl.hh"
#include "gpu_shader_compat.hh"

namespace eevee_game::volume {

/* -------------------------------------------------------------------- */
/** \name Integrate
 * \{ */

struct Integrate {
  [[sampler(0)]] sampler3D in_grid_tx;
  [[sampler(1)]] sampler3D in_extinction_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image3D out_integrated_img;
  [[image(1, write, UFLOAT_11_11_10)]] image3D out_transmittance_img;
  [[push_constant]] const float z_near;
  [[push_constant]] const float z_far;
  [[push_constant]] const int samples_z;

  /* View depth thickness of slice z: z_center(z) ln(z_far / z_near) / samples_z, the
   * derivative of the spacing times the slice width. Under 1% of error for the usual ranges
   * and slice counts. */
  float slice_thickness(int z) const
  {
    float log_ratio = log(z_far / z_near);
    float z_centre = z_near * exp(log_ratio * (float(z) + 0.5f) / float(samples_z));
    return z_centre * log_ratio / float(samples_z);
  }
};

[[compute, local_size(8, 8)]]
void integrate_main([[resource_table]] Integrate &srt,
                    [[global_invocation_id]] const uint3 global_id)
{
  const int2 froxel_xy = int2(global_id.xy);
  const int3 grid_size = imageSize(srt.out_integrated_img);

  if (any(greaterThanEqual(froxel_xy, grid_size.xy))) {
    return;
  }

  /* Accumulated radiance and transmittance per channel, from the near plane. */
  float3 L_accum = float3(0.0f);
  float3 T_accum = float3(1.0f);

  const float3 grid_size_f = float3(grid_size);

  for (int z = 0; z < grid_size.z; z++) {
    int3 froxel = int3(froxel_xy, z);

    /* In-scattering plus emission, and extinction, of this slice. */
    float3 uvw = (float3(froxel) + 0.5f) / grid_size_f;
    float3 in_L = texture(srt.in_grid_tx, uvw).rgb;
    float3 sigma_t = texture(srt.in_extinction_tx, uvw).rgb;

    float dz = srt.slice_thickness(z);

    /* Beer-Lambert transmittance step, per channel. */
    float3 T_step = exp(-sigma_t * dz);

    /* Radiance of the slice, homogeneous: T_before (in_L / sigma_t) (1 - exp(-sigma_t dz)).
     * Unstable for a thin or empty slice (0 / 0), where its limit in_L dz is used. */
    float3 optical = sigma_t * dz;
    float3 segment = mix((1.0f - T_step) / max(sigma_t, float3(1e-30f)),
                         float3(dz),
                         lessThan(optical, float3(1e-4f)));
    float3 delta_L = T_accum * in_L * segment;

    L_accum += delta_L;
    T_accum *= T_step;

    /* The resolve pass samples these at each pixel's depth. */
    imageStore(srt.out_integrated_img, froxel, float4(L_accum, 0.0f));
    imageStore(srt.out_transmittance_img, froxel, float4(T_accum, 0.0f));
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Resolve
 * \{ */

/* Froxel to screen composite, in place on the scene color. */
struct Resolve {
  [[sampler(0)]] sampler3D volume_integrated_tx;
  [[sampler(1)]] sampler2DDepth depth_tx;
  [[sampler(2)]] sampler3D volume_transmittance_tx;
  [[image(0, read_write, SFLOAT_16_16_16_16)]] image2D out_color_img;
  [[push_constant]] const float z_near;
  [[push_constant]] const float z_far;
  [[push_constant]] const int tile_size;
  [[push_constant]] const int samples_z;
  [[push_constant]] const float2 screen_res;

  float linear_depth(float ndc_d) const
  {
    return (z_near * z_far) / (z_far - ndc_d * (z_far - z_near));
  }

  /* Froxel W coordinate of a view depth, the inverse of the slice spacing, clamped to the
   * grid's range. */
  float depth_to_froxel_w(float z_lin) const
  {
    float log_ratio = log(z_far / z_near);
    float w = log(max(z_lin, z_near) / z_near) / log_ratio;
    return clamp(w, 0.0f, 1.0f);
  }
};

[[compute, local_size(8, 8)]]
void resolve_main([[resource_table]] Resolve &srt, [[global_invocation_id]] const uint3 global_id)
{
  const int2 px = int2(global_id.xy);
  const int2 res = imageSize(srt.out_color_img);

  if (any(greaterThanEqual(px, res))) {
    return;
  }

  const float2 uv = (float2(px) + 0.5f) / srt.screen_res;

  float ndc_depth = reverse_z::read(texture(srt.depth_tx, uv).r);

  /* The sky gets the fog to infinity: the last slice. */
  float z_lin = (ndc_depth >= 0.9999f) ? srt.z_far : srt.linear_depth(ndc_depth);

  float3 uvw = float3(uv, srt.depth_to_froxel_w(z_lin));

  /* Trilinear: smooth transitions between the slices. */
  float3 L_scatter = texture(srt.volume_integrated_tx, uvw).rgb;
  float3 transmittance = texture(srt.volume_transmittance_tx, uvw).rgb;

  float4 scene = imageLoad(srt.out_color_img, px);

  /* Beer-Lambert composite. */
  float3 composited = scene.rgb * transmittance + L_scatter;

  imageStore(srt.out_color_img, px, float4(composited, scene.a));
}

/** \} */

}  // namespace eevee_game::volume

PipelineCompute eevee_game_volume_integrate(eevee_game::volume::integrate_main);
PipelineCompute eevee_game_volume_resolve(eevee_game::volume::resolve_main);
