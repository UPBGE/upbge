/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Camera motion of the pixels the velocity prepass did not write (static geometry and
 * background), from depth and the previous / current cameras.
 */

#include "draw_view.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_velocity.bsl.hh"
#include "gpu_shader_compat.hh"

namespace eevee_game::velocity {

struct Resolve {
  [[sampler(0)]] sampler2DDepth depth_tx;
  [[image(0, read_write, SFLOAT_16_16)]] image2D vector_img;
};

[[compute, local_size(8, 8)]]
void resolve_main([[resource_table]] Resolve &srt,
                  [[resource_table]] const eevee::CameraVelocity &camera,
                  [[resource_table]] const draw::View &views,
                  [[global_invocation_id]] const uint3 global_id)
{
  int2 texel = int2(global_id.xy);
  int2 extent = imageSize(srt.vector_img);
  if (any(greaterThanEqual(texel, extent))) {
    return;
  }

  /* Written by a moving surface: already object + camera motion. */
  if (imageLoad(srt.vector_img, texel).x != VELOCITY_INVALID) {
    return;
  }

  /* The render view is the jittered one the depth was rasterized with, so the reconstructed
   * point is exact; the camera matrices are not jittered, so the motion carries no jitter. */
  float depth = reverse_z::read(texelFetch(srt.depth_tx, texel, 0).r);
  float2 uv = (float2(texel) + 0.5f) / float2(extent);
  float4 motion = camera.resolve_local(views.get(0), float4(VELOCITY_INVALID), uv, depth);
  imageStore(srt.vector_img, texel, eevee::velocity::pack(motion));
}

}  // namespace eevee_game::velocity

PipelineCompute eevee_game_velocity_resolve(eevee_game::velocity::resolve_main);
