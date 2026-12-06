/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Bounds of a decal: the box of the object's texture space (its mesh bounds), 12 triangles
 * built from the vertex index, no vertex buffer. The faces are wound facing inward and the pass
 * culls the back faces: each pixel the box covers is drawn once, by the far side of the box, from
 * outside the box or inside it, and as a front face, which the Bump node expects.
 */

#include "infos/eevee_game_infos.hh"
#include "infos/eevee_nodetree_infos.hh"

VERTEX_SHADER_CREATE_INFO(eevee_nodetree)
VERTEX_SHADER_CREATE_INFO(eevee_game_geom_decal)

#include "draw_model_lib.glsl"
#include "draw_object_infos_lib.glsl"
#include "draw_view_lib.glsl"
#include "eevee_reverse_z_lib.glsl"

void main()
{
  /* Corner of the 6 faces x 2 triangles, as bits of x, y and z, each face wound
   * counter-clockwise seen from inside the box. */
  constexpr int corners[36] = int_array(0, 2, 3, 0, 3, 1,  /* -X */
                                         4, 5, 7, 4, 7, 6,  /* +X */
                                         0, 1, 5, 0, 5, 4,  /* -Y */
                                         2, 6, 7, 2, 7, 3,  /* +Y */
                                         0, 4, 6, 0, 6, 2,  /* -Z */
                                         1, 3, 7, 1, 7, 5); /* +Z */
  int c = corners[gl_VertexID % 36];
  float3 orco = float3(float((c >> 2) & 1), float((c >> 1) & 1), float(c & 1));

  ObjectInfos info = drw_object_infos();
  float3 lP = (orco - info.orco_add) / info.orco_mul;

  drw_ResourceID_iface.resource_id = drw_resource_id_raw();
  interp.P = drw_point_object_to_world(lP);
  interp.N = float3(0.0f, 0.0f, 1.0f);

  gl_Position = reverse_z::transform(drw_point_world_to_homogenous(interp.P));
}
