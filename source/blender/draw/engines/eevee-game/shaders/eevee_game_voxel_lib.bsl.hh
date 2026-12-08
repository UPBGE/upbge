/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Voxelization of the scene the dynamic global illumination traces its rays in.
 *
 * Per voxel: the albedo (alpha 1 where a surface was rasterized), the emission (RGB9E5), and a
 * mask of the directions its surfaces face, one bit per axis direction (+X -X +Y -Y +Z -Z).
 * The light injection writes the radiance the voxel reflects toward each face direction
 * present: a ray entering the voxel through a face reads the radiance of that face, and a ray
 * entering through a face no surface faces hit the back of a surface.
 *
 * Each cascade has its own volume of the same resolution: the textures stack them along Z, and
 * the radiance texture stacks the six faces of each cascade after it (cascade * 6 + face).
 */

#include "eevee_game_shader_shared.hh"
#include "gpu_shader_compat.hh"
#include "gpu_shader_shared_exponent.bsl.hh"

namespace eevee_game {

/* Outward normal of face `f`. */
float3 voxel_face_normal(int f)
{
  float3 n = float3(0.0f);
  n[f >> 1] = ((f & 1) == 0) ? 1.0f : -1.0f;
  return n;
}

/* Face bits of a surface of normal N: the axis directions it faces noticeably. */
uint voxel_face_bits(float3 N)
{
  uint bits = 0u;
  for (int a = 0; a < 3; a++) {
    if (abs(N[a]) > 0.3f) {
      bits |= 1u << uint(a * 2 + ((N[a] < 0.0f) ? 1 : 0));
    }
  }
  return bits;
}

/* Texel of voxel `voxel` of cascade `c` in the albedo, emission and face textures. */
int3 voxel_texel(int c, int3 voxel, int3 voxel_res)
{
  return int3(voxel.xy, voxel.z + c * voxel_res.z);
}

int3 voxel_radiance_texel(int c, int3 voxel, int face, int3 voxel_res)
{
  return int3(voxel.xy, voxel.z + (c * DDGI_FACE_COUNT + face) * voxel_res.z);
}

}  // namespace eevee_game
