/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Temporal reactive mask and store.
 *
 * Reactive: the tone mapped difference between the opaque scene (captured before the
 * transparent surfaces) and the final color, where the transparent surfaces changed the pixel.
 *
 * Store: writes this frame's render samples into one layer of the sample ring, once, at render
 * resolution, so the resolve can read any of the last frames at the same cost. Per render texel:
 * - color, sanitized, and the median of the tone mapped luma of the 3x3 around it, in 8 bits per
 *   channel (ring_color_encode). The window reads the color of past frames (the current frame
 *   comes from the full precision input). The resolve compares the median across frames to drop
 *   the frames whose shading changed (moving shadows) and to kill locks;
 * - stable object key and inverse depth, the sign flagging surfaces that are not static. The
 *   resolve validates against them without the resource id tables of past frames;
 * - whether transparent surfaces cover it (reactive mask, TEMPORAL_INFO_TRANSPARENT_BIT).
 */

#include "eevee_game_shader_defines.hh"
#include "eevee_game_temporal_lib.bsl.hh"
#include "eevee_game_temporal_shared.hh"
#include "gpu_shader_compat.hh"

namespace eevee_game::temporal {

/* -------------------------------------------------------------------- */
/** \name Reactive
 * \{ */

struct Reactive {
  [[sampler(0)]] sampler2D color_tx;
  [[image(0, read_write, UNORM_8_8_8_8)]] image2D opaque_img;
  [[image(1, write, UNORM_8)]] image2D reactive_img;
  [[push_constant]] const int2 render_size;
  [[push_constant]] const bool capture;
};

[[compute, local_size(TEMPORAL_GROUP_SIZE, TEMPORAL_GROUP_SIZE)]]
void reactive_main([[resource_table]] Reactive &srt,
                   [[global_invocation_id]] const uint3 global_id)
{
  const int2 texel = int2(global_id.xy);
  if (any(greaterThanEqual(texel, srt.render_size))) {
    return;
  }
  const float3 color = sanitize_color(texelFetch(srt.color_tx, texel, 0).rgb);
  const float3 mapped = color * (1.0f / (1.0f + max3(color)));
  if (srt.capture) {
    imageStore(srt.opaque_img, texel, float4(mapped, 0.0f));
    return;
  }
  const float3 opaque = imageLoad(srt.opaque_img, texel).rgb;
  const float reactive = min(max3(abs(mapped - opaque)) * TEMPORAL_REACTIVE_SCALE, 1.0f);
  imageStore(srt.reactive_img, texel, float4(reactive));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Store
 * \{ */

struct Store {
  [[sampler(0)]] sampler2D color_tx;
  [[sampler(1)]] sampler2D depth_tx;
  [[sampler(2)]] usampler2D object_id_tx;
  [[sampler(3)]] sampler2D reactive_tx;
  [[storage(0, read)]] const uint (&motion_buf)[];
  [[image(0, write, UINT_32_32)]] uimage2DArray ring_img;
  [[push_constant]] const float4 depth_params;
  [[push_constant]] const int2 render_size;
  [[push_constant]] const int motion_len;
  [[push_constant]] const int ring_layer;

  /* Tone mapped luma (median) and linear color (the center's ring color) of the 10x10 tile. */
  [[shared]] float tile_luma[STORE_TILE_LEN];
  [[shared]] float3 tile_color[STORE_TILE_LEN];

  /* Texel i of the tile: (i mod 10, i / 10), the quotient in float ((i + 0.5) / 10 stays 0.05
   * away from an integer). */
  int2 tile_texel(int2 tile_origin, int i) const
  {
    const float row = floor((float(i) + 0.5f) * (1.0f / float(STORE_TILE_SIZE)));
    const int2 local = int2(float(i) - row * float(STORE_TILE_SIZE), row);
    return clamp(tile_origin + local, int2(0), render_size - 1);
  }

  void tile_store(int i, float3 color)
  {
    color = sanitize_color(color);
    tile_color[i] = color;
    tile_luma[i] = color_to_space(color, 1.0f).x;
  }
};

[[compute, local_size(TEMPORAL_GROUP_SIZE, TEMPORAL_GROUP_SIZE)]]
void store_main([[resource_table]] Store &srt,
                [[global_invocation_id]] const uint3 global_id,
                [[local_invocation_id]] const uint3 local_id,
                [[work_group_id]] const uint3 group_id,
                [[local_invocation_index]] const uint local_index)
{
  /* Every load first, so their latencies overlap: the 100 tile texels in two rounds (the second
   * one for 36 threads; the others load a valid texel and drop it), this texel's depth and id. */
  const int2 tile_origin = int2(group_id.xy) * TEMPORAL_GROUP_SIZE - 1;
  const int i_0 = int(local_index);
  const int STORE_GROUP_LEN = TEMPORAL_GROUP_SIZE * TEMPORAL_GROUP_SIZE;
  const int i_1 = min(i_0 + STORE_GROUP_LEN, STORE_TILE_LEN - 1);
  const float3 color_0 = texelFetch(srt.color_tx, srt.tile_texel(tile_origin, i_0), 0).rgb;
  const float3 color_1 = texelFetch(srt.color_tx, srt.tile_texel(tile_origin, i_1), 0).rgb;
  const int2 texel = int2(global_id.xy);
  const int2 texel_clamped = min(texel, srt.render_size - 1);
  const float depth = texelFetch(srt.depth_tx, texel_clamped, 0).r;
  const uint resource_id = texelFetch(srt.object_id_tx, texel_clamped, 0).r;
  const uint entry = srt.motion_buf[min(resource_id, uint(srt.motion_len - 1))];
  /* By coordinates: without a mask the 1x1 dummy is bound. */
  const float reactive = textureLod(srt.reactive_tx,
                                    (float2(texel_clamped) + 0.5f) / float2(srt.render_size),
                                    0.0f)
                             .r;

  srt.tile_store(i_0, color_0);
  if (i_0 + STORE_GROUP_LEN < STORE_TILE_LEN) {
    srt.tile_store(i_1, color_1);
  }
  barrier();

  if (any(greaterThanEqual(texel, srt.render_size))) {
    return;
  }

  const int2 local = int2(local_id.xy);
  const int center = (local.y + 1) * STORE_TILE_SIZE + local.x + 1;
  float luma[9];
  for (int i = 0; i < 9; i++) {
    luma[i] = srt.tile_luma[center + (i / 3 - 1) * STORE_TILE_SIZE + i % 3 - 1];
  }

  const bool unstable = (entry & (TEMPORAL_DEFORM_BIT |
                                  (TEMPORAL_SLOT_MASK << TEMPORAL_SLOT_SHIFT))) != 0u;
  uint info = (depth != 0.0f) ?
                  info_pack(entry, inverse_depth_buffer(depth, srt.depth_params), unstable) :
                  0u;
  info |= (reactive > TEMPORAL_REACTIVE_THRESHOLD) ? TEMPORAL_INFO_TRANSPARENT_BIT : 0u;
  imageStore(srt.ring_img,
             int3(texel, srt.ring_layer),
             ring_texel_pack(info, srt.tile_color[center], median9(luma)));
}

/** \} */

}  // namespace eevee_game::temporal

PipelineCompute eevee_game_temporal_reactive(eevee_game::temporal::reactive_main);
PipelineCompute eevee_game_temporal_store(eevee_game::temporal::store_main);
