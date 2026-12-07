/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Voxelization of the surfaces for the dynamic global illumination: replaces
 * `eevee_surf_capture` in the capture variant of the materials. The scene is rasterized along
 * each axis with an orthographic view at the voxel resolution, and every fragment writes the
 * voxel holding it: what a view sees at a grazing angle, another sees facing it.
 */
#pragma once

#include "eevee_game_ddgi_common_lib.bsl.hh"
#include "eevee_game_voxel_lib.bsl.hh"
#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_surf_common.bsl.hh"
#include "gpu_shader_math_vector_reduce.bsl.hh"
#include "gpu_shader_shared_exponent.bsl.hh"

/* Shader to RGB: the voxels hold no lighting. */
float4 closure_to_rgba_game_voxelize(KernelGlobals &kg, ShadingData &sd, Closure /*cl*/)
{
  closure_weights_reset(kg, sd, 0.0f);
  return float4(0.0f);
}

namespace eevee_game {

struct SurfVoxelize {
  [[image(0, write, UNORM_8_8_8_8)]] image3D voxel_albedo_img;
  [[image(1, write, UINT_32)]] uimage3D voxel_emission_img;
  [[image(2, read_write, UINT_32)]] uimage3DAtomic voxel_faces_img;
};

[[fragment]]
void surf_voxelize([[resource_table]] KernelGlobals &kg,
                   [[resource_table]] eevee::PipelineConstants &pipe,
                   [[resource_table]] SurfVoxelize &srt,
                   [[resource_table]] const DDGIUniform &ddgi,
                   [[resource_table]] const eevee::Uniform &uni,
                   [[resource_table]] const draw::View &views,
                   [[in]] const eevee::VertOutCommon &interp,
                   [[bary_coord]] [[condition(use_barycentric)]] const float3 bary_co,
                   [[frag_coord]] const float4 frag_co,
                   [[front_facing]] const bool front_face)
{
  const ViewMatrices view = views.get(0);

  float3 barycentric_co = float3(0.0f);
  if (pipe.use_barycentric) [[static_branch]] {
    barycentric_co = bary_co;
  }

  ShadingData sd = eevee::init_globals(pipe, uni, interp, view, front_face, frag_co);
  if (pipe.is_mesh) [[static_branch]] {
    eevee::init_globals_mesh(interp, sd, barycentric_co);
  }

  /* One cascade per pass. */
  const int c = ddgi.ddgi_buf.voxelize_cascade;
  int3 voxel = int3(floor((sd.P - ddgi.voxel_origin(c)) / ddgi.voxel_size(c)));
  if (any(lessThan(voxel, int3(0))) || any(greaterThanEqual(voxel, ddgi.ddgi_buf.voxel_res))) {
    return;
  }

  nodetree_surface(kg, sd, 0.5f);

  /* Mostly transparent (alpha clip and hash): no surface. */
  if (average(sd.transmittance) > 0.5f) {
    return;
  }

  float3 albedo = float3(0.0f);
  for (int i = 0; i < 3; i++) [[unroll]] {
    if (i < pipe.closure_bin_count) [[static_branch]] {
      ClosureUndetermined cl = sd.closure_get_resolved(pipe, uchar(i), 1.0f);
      if (cl.weight() > CLOSURE_WEIGHT_CUTOFF && cl.type != CLOSURE_BSDF_TRANSLUCENT_ID &&
          cl.type != CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID)
      {
        albedo += cl.color;
      }
    }
  }
  albedo = min(albedo, float3(1.0f));

  float3 N = front_face ? sd.Ng : -sd.Ng;

  voxel = voxel_texel(c, voxel, ddgi.ddgi_buf.voxel_res);
  imageStore(srt.voxel_albedo_img, voxel, float4(albedo, 1.0f));
  imageStore(srt.voxel_emission_img, voxel, uint4(rgb9e5_encode(sd.emission)));
  imageAtomicOr(srt.voxel_faces_img, voxel, voxel_face_bits(N));
}

}  // namespace eevee_game
