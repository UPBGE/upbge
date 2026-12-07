/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * World radiance for the lighting capture: EEVEE's world surface without the probe based
 * background blur and the render pass outputs. Drawn into the faces of a cube map, one
 * full-screen triangle per face view.
 */
#pragma once

#include "eevee_attributes_world_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_colorspace_lib.bsl.hh"
#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_pipeline.bsl.hh"
#include "eevee_surf_common.bsl.hh"

/* Shader to RGB: nothing lights the world. */
float4 closure_to_rgba_game_world(KernelGlobals &kg, ShadingData &sd, Closure /*cl*/)
{
  closure_weights_reset(kg, sd, 0.0f);
  return float4(0.0f);
}

namespace eevee_game {

struct SurfWorldFragOut {
  [[frag_color(0)]] float4 background;
};

[[fragment]] [[early_fragment_tests]]
void surf_world([[resource_table]] KernelGlobals &kg,
                [[resource_table]] eevee::PipelineConstants &pipe,
                [[resource_table]] const eevee::Uniform &uni,
                [[resource_table]] const draw::View &views,
                [[frag_coord]] const float4 frag_co,
                [[in]] const eevee::VertOutCommon &interp,
                [[out]] SurfWorldFragOut &frag_out,
                [[front_facing]] const bool front_face)
{
  const ViewMatrices view = views.get(0);

  ShadingData sd = eevee::init_globals(pipe, uni, interp, view, front_face, frag_co);

  /* View position is passed to keep accuracy. */
  sd.N = view.normal_view_to_world(view.view_incident_vector(interp.P));
  sd.Ng = sd.N;
  sd.P = -sd.N;
  attrib_load(WorldPoint{sd.P});

  nodetree_surface(kg, sd, 0.0f);

  sd.holdout = saturate(sd.holdout);
  frag_out.background.rgb = colorspace::safe_color(sd.emission) * (1.0f - sd.holdout);
  /* Alpha is transmittance, as in EEVEE's world shader: 0, opaque, unless a Holdout cuts the
   * sky out. 1 everywhere gave the sky no coverage in Film present, and the editor background
   * showed through it with the spatial anti-aliasing (the temporal ones write 0). */
  frag_out.background.a = saturate(average(sd.transmittance)) * sd.holdout;

  if (sd.ray_type == RAY_TYPE_CAMERA) {
    /* The film holds 16 bit floats: a sun disc is far above their 65504. The capture of the
     * world lighting is not clamped, the sun extraction needs the real value. */
    frag_out.background.rgb = colorspace::brightness_clamp_max(frag_out.background.rgb, 65504.0f);
  }
}

}  // namespace eevee_game
