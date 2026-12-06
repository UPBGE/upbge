/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * GPU refit of the deforming meshes' BVHs, for a mesh deformed on the GPU: its positions from the
 * position VBO it is drawn with (one vec4 per corner, object space), through a corner of each
 * vertex, into its range of the positions buffer, before the triangle pass.
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_shadow_bvh_refit_copy)

void main()
{
  uint i = gl_GlobalInvocationID.x;
  if (i >= uint(copy_range.y)) {
    return;
  }
  const uint vert = uint(copy_range.x) + i;
  const int corner = refit_corner_buf[vert];
  /* A loose vertex is in no triangle. */
  if (corner < 0) {
    return;
  }
  refit_pos_buf[vert] = float4(copy_src_buf[corner].xyz, 0.0f);
}
