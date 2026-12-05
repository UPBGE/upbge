/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Clear of the voxels of cascade `cascade` before it is voxelized again: the other cascades
 * keep the voxels and radiance of their last refresh.
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_ddgi_clear)

#include "eevee_game_voxel_lib.glsl"

void main()
{
  int3 voxel = int3(gl_GlobalInvocationID);
  int3 voxel_res = ddgi_buf.voxel_res;
  if (any(greaterThanEqual(voxel, voxel_res))) {
    return;
  }
  int3 texel = voxel_texel(cascade, voxel, voxel_res);
  imageStore(voxel_albedo_img, texel, float4(0.0f));
  imageStore(voxel_emission_img, texel, uint4(0u));
  imageStore(voxel_faces_img, texel, uint4(0u));
  /* voxel_res is a multiple of the block size: the blocks stack as the voxels. */
  if (all(equal(voxel % DDGI_VOXEL_BLOCK, int3(0)))) {
    imageStore(voxel_block_img, texel / DDGI_VOXEL_BLOCK, uint4(0u));
  }
}
