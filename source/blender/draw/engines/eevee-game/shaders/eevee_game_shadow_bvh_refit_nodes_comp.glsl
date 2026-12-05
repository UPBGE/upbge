/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * GPU refit of the deforming meshes' BVHs, second pass, once per tree level from the deepest:
 * each node of the level takes for each child the box of its triangles (a leaf, triangles of the
 * first pass) or the union of its two boxes (a node of the level below, done by the previous
 * dispatch). Level entries: (node, its BLAS's node offset, triangle offset, -); child references
 * are local to the BLAS.
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_shadow_bvh_refit_nodes)

void main()
{
  uint i = gl_GlobalInvocationID.x;
  if (i >= uint(level_range.y)) {
    return;
  }
  uint4 entry = refit_level_buf[uint(level_range.x) + i];
  uint n = entry.x * 4u;
  for (uint side = 0u; side < 2u; side++) {
    uint ref = floatBitsToUint(refit_node_buf[n + side].w);
    float3 bmin = float3(1e30f);
    float3 bmax = float3(-1e30f);
    if ((ref & 0x80000000u) != 0u) {
      uint count = (ref >> 24u) & 127u;
      if (count == 0u) {
        /* The empty leaf next to a lone root leaf. */
        continue;
      }
      uint first = (ref & 0xFFFFFFu) + entry.z;
      for (uint j = 0u; j < count; j++) {
        uint t = (first + j) * 3u;
        float3 v0 = refit_tri_buf[t].xyz;
        float3 v1 = v0 + refit_tri_buf[t + 1u].xyz;
        float3 v2 = v0 + refit_tri_buf[t + 2u].xyz;
        bmin = min(bmin, min(v0, min(v1, v2)));
        bmax = max(bmax, max(v0, max(v1, v2)));
      }
    }
    else {
      uint c = (ref + entry.y) * 4u;
      bmin = min(refit_node_buf[c].xyz, refit_node_buf[c + 2u].xyz);
      bmax = max(refit_node_buf[c + 1u].xyz, refit_node_buf[c + 3u].xyz);
    }
    /* Left box in rows 0 / 1, right box in rows 2 / 3; w holds the references. */
    uint row = n + side * 2u;
    refit_node_buf[row] = float4(bmin, refit_node_buf[row].w);
    refit_node_buf[row + 1u] = float4(bmax, refit_node_buf[row + 1u].w);
  }
}
