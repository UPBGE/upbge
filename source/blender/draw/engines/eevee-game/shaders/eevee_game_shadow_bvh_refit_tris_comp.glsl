/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * GPU refit of the deforming meshes' BVHs (see eevee_game_shadow_bvh.hh), first pass: each
 * triangle again from the vertex positions uploaded this frame, as v0, e1 = v1 - v0,
 * e2 = v2 - v0. Its place in the leaves stays.
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_shadow_bvh_refit_tris)

void main()
{
  uint i = gl_GlobalInvocationID.x;
  if (i >= uint(tri_total)) {
    return;
  }
  uint4 v = refit_index_buf[i];
  float3 v0 = refit_pos_buf[v.x].xyz;
  float3 v1 = refit_pos_buf[v.y].xyz;
  float3 v2 = refit_pos_buf[v.z].xyz;
  refit_tri_buf[i * 3u] = float4(v0, 0.0f);
  refit_tri_buf[i * 3u + 1u] = float4(v1 - v0, 0.0f);
  refit_tri_buf[i * 3u + 2u] = float4(v2 - v0, 0.0f);
}
