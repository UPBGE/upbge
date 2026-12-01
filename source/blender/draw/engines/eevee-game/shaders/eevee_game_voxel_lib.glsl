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
 * The radiance texture holds the six faces as six stacked volumes along Z.
 */

#include "gpu_shader_shared_exponent_lib.glsl"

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

int3 voxel_radiance_texel(int3 voxel, int face, int3 voxel_res)
{
  return int3(voxel.xy, voxel.z + face * voxel_res.z);
}
