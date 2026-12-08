/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Preview plane of a planar probe (Show Preview Plane of the light probe, while the overlays are
 * shown), as EEVEE draws it: the probe rectangle showing its reflection capture.
 */

#include "draw_view.bsl.hh"
#include "eevee_game_shader_defines.hh"
#include "eevee_game_shader_shared.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "gpu_shader_compat.hh"
#include "gpu_shader_math_matrix_transform.bsl.hh"

namespace eevee_game::lightprobe_display {

struct VertOut {
  [[flat]] int layer;
};

struct FragOut {
  [[frag_color(0)]] float4 color;
};

struct PlanarDisplay {
  [[push_constant]] const float4x4 plane_to_world;
  [[push_constant]] const int layer;
  [[sampler(0)]] sampler2DArray planar_radiance_tx;
};

[[vertex]] [[clip_control]]
void planar_vert([[resource_table]] const PlanarDisplay &srt,
                 [[resource_table]] const draw::View &views,
                 [[vertex_id]] const int vert_id,
                 [[position]] float4 &out_position,
                 [[out]] VertOut &v_out)
{
  const float2 pos[6] = {float2(-1.0f, -1.0f),
                         float2(1.0f, -1.0f),
                         float2(-1.0f, 1.0f),

                         float2(1.0f, -1.0f),
                         float2(1.0f, 1.0f),
                         float2(-1.0f, 1.0f)};

  const float3 P = transform_point(srt.plane_to_world, float3(pos[vert_id % 6], 0.0f));
  out_position = views.get(0).point_world_to_homogenous(P);
  /* Small bias to let the probe draw without Z-fighting. */
  out_position.z -= 0.0001f;
  out_position = reverse_z::transform(out_position);
  v_out.layer = srt.layer;
}

[[fragment]]
void planar_frag([[resource_table]] const PlanarDisplay &srt,
                 [[frag_coord]] const float4 frag_co,
                 [[in]] const VertOut &v_out,
                 [[out]] FragOut &frag_out)
{
  /* The capture has the size of the frame, upside down. */
  const float2 uv = frag_co.xy / float2(textureSize(srt.planar_radiance_tx, 0).xy);
  const float3 radiance =
      textureLod(srt.planar_radiance_tx, float3(uv.x, 1.0f - uv.y, float(v_out.layer)), 0.0f).rgb;
  /* Alpha 0: covered, as the surfaces. */
  frag_out.color = float4(radiance, 0.0f);
}

}  // namespace eevee_game::lightprobe_display

PipelineGraphic eevee_game_planar_probe_display(eevee_game::lightprobe_display::planar_vert,
                                                eevee_game::lightprobe_display::planar_frag);
