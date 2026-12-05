/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Voxelization of the surfaces for the dynamic global illumination: replaces
 * `eevee_surf_capture` in the capture variant of the materials. The scene is rasterized along
 * each axis with an orthographic view at the voxel resolution, and every fragment writes the
 * voxel holding it: what a view sees at a grazing angle, another sees facing it.
 */

#include "infos/eevee_geom_infos.hh"
#include "infos/eevee_nodetree_infos.hh"
#include "infos/eevee_game_infos.hh"

FRAGMENT_SHADER_CREATE_INFO(eevee_nodetree)
FRAGMENT_SHADER_CREATE_INFO(eevee_geom_mesh)
FRAGMENT_SHADER_CREATE_INFO(eevee_game_surf_voxelize)

#include "draw_view_lib.glsl"
#include "eevee_nodetree_frag_lib.glsl"
#include "eevee_surf_lib.glsl"
#include "eevee_game_voxel_lib.glsl"
#include "gpu_shader_math_vector_reduce_lib.glsl"

float4 closure_to_rgba(Closure /*cl*/)
{
  return float4(0.0f);
}

void main()
{
  init_globals();

  /* One cascade per pass. */
  int c = ddgi_buf.voxelize_cascade;
  int3 voxel = int3(
      floor((g_data.P - ddgi_buf.voxel_origin[c].xyz) / ddgi_buf.cascade_params[c].y));
  if (any(lessThan(voxel, int3(0))) || any(greaterThanEqual(voxel, ddgi_buf.voxel_res))) {
    return;
  }

  nodetree_surface(0.5f);

  /* Mostly transparent (alpha clip and hash): no surface. */
  if (average(g_transmittance) > 0.5f) {
    return;
  }

  float3 albedo = float3(0.0f);
  for (int i = 0; i < CLOSURE_BIN_COUNT; i++) {
    ClosureUndetermined cl = g_closure_get_resolved(uchar(i), 1.0f);
    if (cl.weight <= CLOSURE_WEIGHT_CUTOFF) {
      continue;
    }
    if (cl.type != CLOSURE_BSDF_TRANSLUCENT_ID &&
        cl.type != CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID)
    {
      albedo += cl.color;
    }
  }
  albedo = min(albedo, float3(1.0f));

  float3 N = gl_FrontFacing ? g_data.Ng : -g_data.Ng;

  voxel = voxel_texel(c, voxel, ddgi_buf.voxel_res);
  imageStore(voxel_albedo_img, voxel, float4(albedo, 1.0f));
  imageStore(voxel_emission_img, voxel, uint4(rgb9e5_encode(g_emission)));
  imageAtomicOr(voxel_faces_img, voxel, voxel_face_bits(N));
}
