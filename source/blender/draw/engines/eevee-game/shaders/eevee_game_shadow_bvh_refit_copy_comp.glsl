/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * GPU refit of the deforming meshes' BVHs, for a mesh deformed on the GPU: its positions from the
 * deformation's output (one vec4 per vertex, object space) into its range of the positions
 * buffer, before the triangle pass.
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_shadow_bvh_refit_copy)

void main()
{
  uint i = gl_GlobalInvocationID.x;
  if (i >= uint(copy_range.y)) {
    return;
  }
  refit_pos_buf[uint(copy_range.x) + i] = float4(copy_src_buf[i].xyz, 0.0f);
}
