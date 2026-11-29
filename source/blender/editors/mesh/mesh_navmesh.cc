/*
 * ***** BEGIN GPL LICENSE BLOCK *****
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
 *
 * The Original Code is Copyright (C) 2011 by Blender Foundation
 * All rights reserved.
 *
 * The Original Code is: all of this file.
 *
 * Contributor(s): Benoit Bolsee,
 *                 Nick Samarin
 *
 * ***** END GPL LICENSE BLOCK *****
 */

/** \file blender/editors/mesh/mesh_navmesh.c
 *  \ingroup edmesh
 */

#include <set>
#include <sstream>
#include <string>

#include "MEM_guardedalloc.h"

#include "DNA_meshdata_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"

#include "BLI_linklist.hh"
#include "BLI_listbase.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_rotation_c.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_set.hh"

#include "BKE_attribute.hh"
#include "BKE_context.hh"
#include "BKE_idprop.hh"
#include "BKE_editmesh.hh"
#include "BKE_layer.hh"
#include "BKE_collection.hh"
#include "BKE_lib_id.hh"
#include "BKE_object.hh"
#include "BLI_string.hh"
#include "BLI_time.hh"
#include "BKE_library.hh"
#include "BKE_main.hh"
#include "BKE_mesh.hh"
#include "BKE_mesh_legacy_convert.hh"
#include "BKE_mesh_runtime.hh"
#include "BKE_report.hh"

#include "RNA_access.hh"
#include "RNA_define.hh"
#include "BKE_scene.hh"

#include "DEG_depsgraph_build.hh"
#include "DEG_depsgraph_query.hh"

#include "ED_mesh.hh"
#include "ED_object.hh"
#include "ED_screen.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "recast-capi.h"
#include "recast-tiles.h"

#include "mesh_intern.hh" /* own include */

namespace blender {
using namespace blender::ed::object;

static void createVertsTrisData(
    bContext *C, LinkNode *obs, int *nverts_r, float **verts_r, int *ntris_r, int **tris_r)
{
  Object *ob;
  Mesh *me = nullptr;
  LinkNode *oblink;
  Depsgraph *depsgraph = CTX_data_ensure_evaluated_depsgraph(C);

  std::vector<float> verts_vec;
  std::vector<int> tris_vec;

  for (oblink = obs; oblink; oblink = oblink->next) {
    ob = (Object *)oblink->link;
    Object *ob_eval = DEG_get_evaluated(depsgraph, ob);
    me = (Mesh *)ob_eval->data;

    const blender::Span<blender::float3> positions = me->vert_positions();
    const blender::Span<blender::int3> tris_span = me->corner_tris();
    const blender::Span<int> corner_verts = me->corner_verts();

    std::vector<int> vert_map(me->verts_num, -1);

    for (int t = 0; t < tris_span.size(); t++) {
      int tri_indices[3];
      for (int j = 0; j < 3; ++j) {
        int corner = tris_span[t][j];
        int vert_i = corner_verts[corner];

        if (vert_map[vert_i] == -1) {
          float co[3], wco[3];
          const float *v = &positions[vert_i][0];
          copy_v3_v3(co, v);
          mul_v3_m4v3(wco, ob->object_to_world().ptr(), co);
          verts_vec.push_back(wco[0]);
          verts_vec.push_back(wco[2]);  // swap Y/Z
          verts_vec.push_back(wco[1]);
          /* verts_vec already holds all previous objects' verts */
          vert_map[vert_i] = (int)(verts_vec.size() / 3) - 1;
        }
        tri_indices[j] = vert_map[vert_i];
      }
      tris_vec.push_back(tri_indices[0]);
      tris_vec.push_back(tri_indices[2]);
      tris_vec.push_back(tri_indices[1]);
    }
  }

  int nverts = (int)(verts_vec.size() / 3);
  int ntris = (int)(tris_vec.size() / 3);

  float *verts = (float *)MEM_new_uninitialized(sizeof(float) * 3 * nverts, "createVertsTrisData verts");
  int *tris = (int *)MEM_new_uninitialized(sizeof(int) * 3 * ntris, "createVertsTrisData faces");

  std::copy(verts_vec.begin(), verts_vec.end(), verts);
  std::copy(tris_vec.begin(), tris_vec.end(), tris);

  *nverts_r = nverts;
  *verts_r = verts;
  *ntris_r = ntris;
  *tris_r = tris;
}

/* ------------------------------------------------------------------------
 * Area volumes: a mesh object with the "recast_area_volume" custom property
 * is not baked as geometry, the walkable area inside its convex hull (in the
 * xy plane, within its height range) gets that area id instead: 0..62, or -1
 * to cut the navmesh. */

static const unsigned char RECAST_NULL_AREA = 0;      /* RC_NULL_AREA */
static const unsigned char RECAST_WALKABLE_AREA = 63; /* RC_WALKABLE_AREA */

struct NavmeshVolume {
  std::vector<float> verts; /* convex hull, recast space (x, height, y) */
  float hmin, hmax;
  unsigned char area; /* recast area id */
};

static bool navmesh_volume_area(Object *ob, int *r_area)
{
  if (!ob->id.properties) {
    return false;
  }
  IDProperty *prop = IDP_GetPropertyFromGroup_null(ob->id.properties, "recast_area_volume");
  if (!prop || prop->type != IDP_INT) {
    return false;
  }
  *r_area = IDP_int_get(prop);
  return true;
}

/* Andrew's monotone chain, counter clockwise */
static std::vector<float2> convex_hull_2d(std::vector<float2> pts)
{
  std::sort(pts.begin(), pts.end(), [](const float2 &a, const float2 &b) {
    return a.x < b.x || (a.x == b.x && a.y < b.y);
  });
  pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
  if (pts.size() < 3) {
    return pts;
  }
  auto cross = [](const float2 &o, const float2 &a, const float2 &b) {
    return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
  };
  std::vector<float2> hull(pts.size() * 2);
  size_t k = 0;
  for (size_t i = 0; i < pts.size(); i++) {
    while (k >= 2 && cross(hull[k - 2], hull[k - 1], pts[i]) <= 0.0f) {
      k--;
    }
    hull[k++] = pts[i];
  }
  for (size_t i = pts.size() - 1, t = k + 1; i > 0; i--) {
    while (k >= t && cross(hull[k - 2], hull[k - 1], pts[i - 1]) <= 0.0f) {
      k--;
    }
    hull[k++] = pts[i - 1];
  }
  hull.resize(k - 1);
  return hull;
}

static bool navmesh_volume_build(
    Depsgraph *depsgraph, Object *ob, int area, float agent_radius, NavmeshVolume &vol)
{
  Object *ob_eval = DEG_get_evaluated(depsgraph, ob);
  const Mesh *me = (const Mesh *)ob_eval->data;
  const Span<float3> positions = me->vert_positions();
  if (positions.size() < 3) {
    return false;
  }
  std::vector<float2> pts;
  vol.hmin = FLT_MAX;
  vol.hmax = -FLT_MAX;
  for (const float3 &co : positions) {
    float wco[3];
    mul_v3_m4v3(wco, ob->object_to_world().ptr(), co);
    pts.push_back(float2(wco[0], wco[1]));
    vol.hmin = std::min(vol.hmin, wco[2]);
    vol.hmax = std::max(vol.hmax, wco[2]);
  }
  const std::vector<float2> hull = convex_hull_2d(pts);
  if (hull.size() < 3) {
    return false;
  }
  for (const float2 &h : hull) {
    vol.verts.push_back(h.x);
    vol.verts.push_back(vol.hmin); /* swap Y/Z */
    vol.verts.push_back(h.y);
  }
  vol.area = area < 0  ? RECAST_NULL_AREA :
             area == 0 ? RECAST_WALKABLE_AREA :
                         (unsigned char)std::min(area, 62);
  if (vol.area == RECAST_NULL_AREA && agent_radius > 0.0f) {
    /* areas are marked after the erosion: grow a cut by the agent radius so
     * agents keep clear of it like of any other obstacle */
    std::vector<float> grown(vol.verts.size() * 4);
    const int n = recast_offsetPoly(vol.verts.data(),
                                    int(vol.verts.size() / 3),
                                    agent_radius,
                                    grown.data(),
                                    int(grown.size() / 3));
    if (n >= 3) {
      grown.resize(n * 3);
      vol.verts = grown;
    }
  }
  return true;
}

static bool buildNavMesh(const RecastData *recastParams,
                         int nverts,
                         float *verts,
                         int ntris,
                         int *tris,
                         struct recast_polyMesh **pmesh,
                         struct recast_polyMeshDetail **dmesh,
                         const std::vector<NavmeshVolume> &volumes,
                         ReportList *reports)
{
  float bmin[3], bmax[3];
  struct recast_heightfield *solid;
  unsigned char *triflags;
  struct recast_compactHeightfield *chf;
  struct recast_contourSet *cset;
  int width, height, walkableHeight, walkableClimb, walkableRadius;
  int minRegionArea, mergeRegionArea, maxEdgeLen;
  float detailSampleDist, detailSampleMaxError;

  recast_calcBounds(verts, nverts, bmin, bmax);

  /* ** Step 1. Initialize build config ** */
  walkableHeight = (int)ceilf(recastParams->agentheight / recastParams->cellheight);
  walkableClimb = (int)floorf(recastParams->agentmaxclimb / recastParams->cellheight);
  walkableRadius = (int)ceilf(recastParams->agentradius / recastParams->cellsize);
  minRegionArea = (int)(recastParams->regionminsize * recastParams->regionminsize);
  mergeRegionArea = (int)(recastParams->regionmergesize * recastParams->regionmergesize);
  maxEdgeLen = (int)(recastParams->edgemaxlen / recastParams->cellsize);
  detailSampleDist = recastParams->detailsampledist < 0.9f ?
                         0 :
                         recastParams->cellsize * recastParams->detailsampledist;
  detailSampleMaxError = recastParams->cellheight * recastParams->detailsamplemaxerror;

  /* Set the area where the navigation will be build. */
  recast_calcGridSize(bmin, bmax, recastParams->cellsize, &width, &height);

  /* zero dimensions cause zero alloc later on [#33758] */
  if (width <= 0 || height <= 0) {
    BKE_report(reports, RPT_ERROR, "Object has a width or height of zero");
    return false;
  }

  /* ** Step 2: Rasterize input polygon soup ** */
  /* Allocate voxel heightfield where we rasterize our input data to */
  solid = recast_newHeightfield();

  if (!recast_createHeightfield(
          solid, width, height, bmin, bmax, recastParams->cellsize, recastParams->cellheight)) {
    recast_destroyHeightfield(solid);
    BKE_report(reports, RPT_ERROR, "Failed to create height field");
    return false;
  }

  /* Allocate array that can hold triangle flags */
  triflags = (unsigned char *)MEM_new_zeroed(sizeof(unsigned char) * ntris, "buildNavMesh triflags");

  /* Find triangles which are walkable based on their slope and rasterize them */
  recast_markWalkableTriangles(
      RAD2DEGF(recastParams->agentmaxslope), verts, nverts, tris, ntris, triflags);
  recast_rasterizeTriangles(verts, nverts, tris, triflags, ntris, solid, 1);
  MEM_delete(triflags);

  /* ** Step 3: Filter walkables surfaces ** */
  if (!(recastParams->filterflag & RECAST_FILTER_SKIP_LOW_HANGING)) {
    recast_filterLowHangingWalkableObstacles(walkableClimb, solid);
  }
  if (!(recastParams->filterflag & RECAST_FILTER_SKIP_LEDGES)) {
    recast_filterLedgeSpans(walkableHeight, walkableClimb, solid);
  }
  if (!(recastParams->filterflag & RECAST_FILTER_SKIP_LOW_HEIGHT)) {
    recast_filterWalkableLowHeightSpans(walkableHeight, solid);
  }

  /* ** Step 4: Partition walkable surface to simple regions ** */

  chf = recast_newCompactHeightfield();
  if (!recast_buildCompactHeightfield(walkableHeight, walkableClimb, solid, chf)) {
    recast_destroyHeightfield(solid);
    recast_destroyCompactHeightfield(chf);

    BKE_report(reports, RPT_ERROR, "Failed to create compact height field");
    return false;
  }

  recast_destroyHeightfield(solid);
  solid = nullptr;

  if (!recast_erodeWalkableArea(walkableRadius, chf)) {
    recast_destroyCompactHeightfield(chf);

    BKE_report(reports, RPT_ERROR, "Failed to erode walkable area");
    return false;
  }

  /* area volumes (regions, contours and polygons then follow the areas) */
  for (const NavmeshVolume &vol : volumes) {
    recast_markConvexPolyArea(vol.verts.data(),
                              int(vol.verts.size() / 3),
                              vol.hmin,
                              vol.hmax,
                              vol.area,
                              chf);
  }

  if (recastParams->partitioning == RC_PARTITION_WATERSHED) {
    /* Prepare for region partitioning, by calculating distance field along the walkable surface */
    if (!recast_buildDistanceField(chf)) {
      recast_destroyCompactHeightfield(chf);

      BKE_report(reports, RPT_ERROR, "Failed to build distance field");
      return false;
    }

    /* Partition the walkable surface into simple regions without holes */
    if (!recast_buildRegions(chf, 0, minRegionArea, mergeRegionArea)) {
      recast_destroyCompactHeightfield(chf);

      BKE_report(reports, RPT_ERROR, "Failed to build watershed regions");
      return false;
    }
  }
  else if (recastParams->partitioning == RC_PARTITION_MONOTONE) {
    /* Partition the walkable surface into simple regions without holes */
    /* Monotone partitioning does not need distancefield. */
    if (!recast_buildRegionsMonotone(chf, 0, minRegionArea, mergeRegionArea)) {
      recast_destroyCompactHeightfield(chf);

      BKE_report(reports, RPT_ERROR, "Failed to build monotone regions");
      return false;
    }
  }
  else { /* RC_PARTITION_LAYERS */
    /* Partition the walkable surface into simple regions without holes */
    if (!recast_buildLayerRegions(chf, 0, minRegionArea)) {
      recast_destroyCompactHeightfield(chf);

      BKE_report(reports, RPT_ERROR, "Failed to build layer regions");
      return false;
    }
  }

  /* ** Step 5: Trace and simplify region contours ** */
  /* Create contours */
  cset = recast_newContourSet();

  if (!recast_buildContours(
          chf, recastParams->edgemaxerror, maxEdgeLen, cset, RECAST_CONTOUR_TESS_WALL_EDGES)) {
    recast_destroyCompactHeightfield(chf);
    recast_destroyContourSet(cset);

    BKE_report(reports, RPT_ERROR, "Failed to build contours");
    return false;
  }

  /* ** Step 6: Build polygons mesh from contours ** */
  *pmesh = recast_newPolyMesh();
  if (!recast_buildPolyMesh(cset, recastParams->vertsperpoly, *pmesh)) {
    recast_destroyCompactHeightfield(chf);
    recast_destroyContourSet(cset);
    recast_destroyPolyMesh(*pmesh);

    BKE_report(reports, RPT_ERROR, "Failed to build poly mesh");
    return false;
  }

  /* ** Step 7: Create detail mesh which allows to access approximate height on each polygon ** */

  *dmesh = recast_newPolyMeshDetail();
  if (!recast_buildPolyMeshDetail(*pmesh, chf, detailSampleDist, detailSampleMaxError, *dmesh)) {
    recast_destroyCompactHeightfield(chf);
    recast_destroyContourSet(cset);
    recast_destroyPolyMesh(*pmesh);
    recast_destroyPolyMeshDetail(*dmesh);

    BKE_report(reports, RPT_ERROR, "Failed to build poly mesh detail");
    return false;
  }

  recast_destroyCompactHeightfield(chf);
  recast_destroyContourSet(cset);

  return true;
}

/* ------------------------------------------------------------------------
 * Off-mesh links: a wire edge (no face) of the navmesh is a link between its
 * two vertices, read by the game engine as a detour off-mesh connection.
 * Edge attributes (a missing attribute or a 0 value means the default):
 *   .recast_link_oneway  0 both ways, 1 from v1 to v2, 2 from v2 to v1
 *   .recast_link_radius  endpoint snap radius, <= 0: 0.5
 *   .recast_link_flags   poly flags, 0: walk (1)
 *   .recast_link_area    area id
 *   .recast_link_arc     jump arc height (0: straight)
 *   .recast_link_speed   speed factor along the link (<= 0: 1) */

struct NavmeshLinkLayers {
  int oneway, radius, flags, area, arc, speed;
};

static NavmeshLinkLayers navmesh_link_layers_ensure(BMesh *bm)
{
  /* add every missing layer first: adding a layer moves the offsets of the others */
  auto ensure = [&](eCustomDataType type, const char *name) {
    if (CustomData_get_offset_named(&bm->edata, type, name) == -1) {
      BM_data_layer_add_named(bm, &bm->edata, type, name);
    }
  };
  ensure(CD_PROP_INT32, ".recast_link_oneway");
  ensure(CD_PROP_FLOAT, ".recast_link_radius");
  ensure(CD_PROP_INT32, ".recast_link_flags");
  ensure(CD_PROP_INT32, ".recast_link_area");
  ensure(CD_PROP_FLOAT, ".recast_link_arc");
  ensure(CD_PROP_FLOAT, ".recast_link_speed");
  NavmeshLinkLayers l;
  l.oneway = CustomData_get_offset_named(&bm->edata, CD_PROP_INT32, ".recast_link_oneway");
  l.radius = CustomData_get_offset_named(&bm->edata, CD_PROP_FLOAT, ".recast_link_radius");
  l.flags = CustomData_get_offset_named(&bm->edata, CD_PROP_INT32, ".recast_link_flags");
  l.area = CustomData_get_offset_named(&bm->edata, CD_PROP_INT32, ".recast_link_area");
  l.arc = CustomData_get_offset_named(&bm->edata, CD_PROP_FLOAT, ".recast_link_arc");
  l.speed = CustomData_get_offset_named(&bm->edata, CD_PROP_FLOAT, ".recast_link_speed");
  return l;
}

struct NavmeshLink {
  float co[2][3];
  int oneway;
  float radius;
  int flags;
  int area;
  float arc;
  float speed;
};

/* keep the links of a navmesh that is baked again */
static void navmesh_links_save(BMesh *bm, std::vector<NavmeshLink> &links)
{
  const int oneway = CustomData_get_offset_named(&bm->edata, CD_PROP_INT32, ".recast_link_oneway");
  const int radius = CustomData_get_offset_named(&bm->edata, CD_PROP_FLOAT, ".recast_link_radius");
  const int flags = CustomData_get_offset_named(&bm->edata, CD_PROP_INT32, ".recast_link_flags");
  const int area = CustomData_get_offset_named(&bm->edata, CD_PROP_INT32, ".recast_link_area");
  const int arc = CustomData_get_offset_named(&bm->edata, CD_PROP_FLOAT, ".recast_link_arc");
  const int speed = CustomData_get_offset_named(&bm->edata, CD_PROP_FLOAT, ".recast_link_speed");
  BMIter iter;
  BMEdge *e;
  BM_ITER_MESH (e, &iter, bm, BM_EDGES_OF_MESH) {
    if (e->l != nullptr) {
      continue;
    }
    NavmeshLink link;
    copy_v3_v3(link.co[0], e->v1->co);
    copy_v3_v3(link.co[1], e->v2->co);
    link.oneway = oneway != -1 ? BM_ELEM_CD_GET_INT(e, oneway) : 0;
    link.radius = radius != -1 ? BM_ELEM_CD_GET_FLOAT(e, radius) : 0.0f;
    link.flags = flags != -1 ? BM_ELEM_CD_GET_INT(e, flags) : 0;
    link.area = area != -1 ? BM_ELEM_CD_GET_INT(e, area) : 0;
    link.arc = arc != -1 ? BM_ELEM_CD_GET_FLOAT(e, arc) : 0.0f;
    link.speed = speed != -1 ? BM_ELEM_CD_GET_FLOAT(e, speed) : 0.0f;
    links.push_back(link);
  }
}

static void navmesh_links_restore(BMesh *bm, const std::vector<NavmeshLink> &links)
{
  if (links.empty()) {
    return;
  }
  const NavmeshLinkLayers l = navmesh_link_layers_ensure(bm);
  for (const NavmeshLink &link : links) {
    BMVert *v1 = BM_vert_create(bm, link.co[0], nullptr, BM_CREATE_NOP);
    BMVert *v2 = BM_vert_create(bm, link.co[1], nullptr, BM_CREATE_NOP);
    BMEdge *e = BM_edge_create(bm, v1, v2, nullptr, BM_CREATE_NOP);
    BM_ELEM_CD_SET_INT(e, l.oneway, link.oneway);
    BM_ELEM_CD_SET_FLOAT(e, l.radius, link.radius);
    BM_ELEM_CD_SET_INT(e, l.flags, link.flags);
    BM_ELEM_CD_SET_INT(e, l.area, link.area);
    BM_ELEM_CD_SET_FLOAT(e, l.arc, link.arc);
    BM_ELEM_CD_SET_FLOAT(e, l.speed, link.speed);
  }
}

static wmOperatorStatus navmesh_link_add_exec(bContext *C, wmOperator *op)
{
  Object *obedit = CTX_data_edit_object(C);
  BMEditMesh *em = BKE_editmesh_from_object(obedit);
  BMesh *bm = em->bm;

  /* the two selected vertices, in selection order when known */
  BMVert *verts[2] = {nullptr, nullptr};
  int nsel = 0;
  for (BMEditSelection *ese = (BMEditSelection *)bm->selected.first; ese; ese = ese->next) {
    if (ese->htype == BM_VERT && BM_elem_flag_test(ese->ele, BM_ELEM_SELECT)) {
      if (nsel < 2) {
        verts[nsel] = (BMVert *)ese->ele;
      }
      nsel++;
    }
  }
  if (nsel != 2 || bm->totvertsel != 2) {
    nsel = 0;
    BMIter iter;
    BMVert *v;
    BM_ITER_MESH (v, &iter, bm, BM_VERTS_OF_MESH) {
      if (BM_elem_flag_test(v, BM_ELEM_SELECT)) {
        if (nsel < 2) {
          verts[nsel] = v;
        }
        nsel++;
      }
    }
  }
  if (nsel != 2) {
    BKE_report(op->reports, RPT_ERROR, "Select the two vertices to link (start then end)");
    return OPERATOR_CANCELLED;
  }

  BMEdge *e = BM_edge_exists(verts[0], verts[1]);
  if (e && e->l) {
    BKE_report(op->reports, RPT_ERROR, "The vertices share a face edge, link vertices apart");
    return OPERATOR_CANCELLED;
  }
  if (!e) {
    e = BM_edge_create(bm, verts[0], verts[1], nullptr, BM_CREATE_NOP);
  }

  const NavmeshLinkLayers l = navmesh_link_layers_ensure(bm);
  int oneway = 0;
  if (RNA_boolean_get(op->ptr, "one_way")) {
    oneway = e->v1 == verts[0] ? 1 : 2;
  }
  BM_ELEM_CD_SET_INT(e, l.oneway, oneway);
  BM_ELEM_CD_SET_FLOAT(e, l.radius, RNA_float_get(op->ptr, "radius"));
  BM_ELEM_CD_SET_INT(e, l.flags, RNA_int_get(op->ptr, "flags"));
  BM_ELEM_CD_SET_INT(e, l.area, RNA_int_get(op->ptr, "area"));
  BM_ELEM_CD_SET_FLOAT(e, l.arc, RNA_float_get(op->ptr, "arc_height"));
  BM_ELEM_CD_SET_FLOAT(e, l.speed, RNA_float_get(op->ptr, "speed"));

  EDBMUpdate_Params params{};
  params.calc_looptris = true;
  params.calc_normals = false;
  params.is_destructive = true;
  EDBM_update((Mesh *)obedit->data, &params);
  return OPERATOR_FINISHED;
}

void MESH_OT_navmesh_link_add(struct wmOperatorType *ot)
{
  /* identifiers */
  ot->name = "NavMesh Add Off-Mesh Link";
  ot->description =
      "Link the two selected vertices with an off-mesh connection (jump, ladder, teleport...)";
  ot->idname = "MESH_OT_navmesh_link_add";

  /* api callbacks */
  ot->poll = ED_operator_editmesh;
  ot->exec = navmesh_link_add_exec;

  /* properties */
  RNA_def_boolean(ot->srna,
                  "one_way",
                  false,
                  "One Way",
                  "Only travel from the first selected vertex to the second");
  RNA_def_float(ot->srna,
                "radius",
                0.5f,
                0.01f,
                100.0f,
                "Radius",
                "Distance within which the link endpoints connect to the navmesh",
                0.01f,
                10.0f);
  RNA_def_int(ot->srna, "flags", 1, 1, 65535, "Flags", "Poly flags of the link", 1, 65535);
  RNA_def_int(ot->srna, "area", 0, 0, 63, "Area", "Area id of the link (path cost)", 0, 63);
  RNA_def_float(ot->srna,
                "arc_height",
                0.0f,
                0.0f,
                100.0f,
                "Arc Height",
                "Height of the jump arc agents follow along the link (0: straight line)",
                0.0f,
                10.0f);
  RNA_def_float(ot->srna,
                "speed",
                1.0f,
                0.01f,
                100.0f,
                "Speed",
                "Speed factor of the agents along the link (slow ladders, fast slides)",
                0.05f,
                5.0f);

  /* flags */
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

static Object *createRepresentation(bContext *C,
                                    struct recast_polyMesh *pmesh,
                                    struct recast_polyMeshDetail *dmesh,
                                    Base *base)
{
  float co[3], rot[3];
  EditMesh *em;
  int i, j, k;
  unsigned short *v;
  int face[3];
  ViewLayer *view_layer = CTX_data_view_layer(C);
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  Object *obedit;
  int createob = base == nullptr;
  int nverts, nmeshes, nvp;
  unsigned short *verts, *polys;
  unsigned int *meshes;
  float bmin[3], cs, ch, *dverts;
  unsigned char *tris;

  zero_v3(co);
  zero_v3(rot);

  if (createob) {
    /* create new object */
    obedit = blender::ed::object::add_type(C, OB_MESH, "Navmesh", co, rot, false, 0);
  }
  else {
    obedit = base->object;
    BKE_view_layer_base_deselect_all(*bmain, scene, view_layer);
    BKE_view_layer_base_select_and_set_active(view_layer, base);
    copy_v3_v3(obedit->loc, co);
    copy_v3_v3(obedit->rot, rot);
  }

  blender::ed::object::editmode_enter_ex(bmain, scene, obedit, 0);
  em = BKE_editmesh_from_object(obedit);

  std::vector<NavmeshLink> links;
  if (!createob) {
    /* clear, keeping the off-mesh links */
    navmesh_links_save(em->bm, links);
    BM_mesh_clear(em->bm);
  }

  /* create verts for polygon mesh */
  verts = recast_polyMeshGetVerts(pmesh, &nverts);
  recast_polyMeshGetBoundbox(pmesh, bmin, nullptr);
  recast_polyMeshGetCell(pmesh, &cs, &ch);

  for (i = 0; i < nverts; i++) {
    v = &verts[3 * i];
    co[0] = bmin[0] + v[0] * cs;
    co[1] = bmin[1] + v[1] * ch;
    co[2] = bmin[2] + v[2] * cs;
    SWAP(float, co[1], co[2]);
    BM_vert_create(em->bm, co, nullptr, BM_CREATE_NOP);
  }

  /* create custom data layer to save polygon idx */
  CustomData_add_layer_named(
      &em->bm->pdata, CD_RECAST, CD_SET_DEFAULT, 0, "createRepresentation recastData");
  CustomData_bmesh_init_pool(&em->bm->pdata, 0, BM_FACE);

  /* polygon areas other than the default walkable one (area volumes) */
  int nareas = 0;
  const unsigned char *areas = recast_polyMeshGetAreas(pmesh, &nareas);
  int area_offset = -1;
  for (i = 0; i < nareas; i++) {
    if (areas[i] != RECAST_WALKABLE_AREA) {
      BM_data_layer_add_named(em->bm, &em->bm->pdata, CD_PROP_INT32, ".recast_area");
      area_offset = CustomData_get_offset_named(&em->bm->pdata, CD_PROP_INT32, ".recast_area");
      break;
    }
  }

  /* create verts and faces for detailed mesh */
  meshes = recast_polyMeshDetailGetMeshes(dmesh, &nmeshes);
  polys = recast_polyMeshGetPolys(pmesh, nullptr, &nvp);
  dverts = recast_polyMeshDetailGetVerts(dmesh, nullptr);
  tris = recast_polyMeshDetailGetTris(dmesh, nullptr);

  for (i = 0; i < nmeshes; i++) {
    int uniquevbase = em->bm->totvert;
    unsigned int vbase = meshes[4 * i + 0];
    unsigned short ndv = meshes[4 * i + 1];
    unsigned short tribase = meshes[4 * i + 2];
    unsigned short trinum = meshes[4 * i + 3];
    const unsigned short *p = &polys[i * nvp * 2];
    int nv = 0;

    for (j = 0; j < nvp; ++j) {
      if (p[j] == 0xffff)
        break;
      nv++;
    }

    /* create unique verts  */
    for (j = nv; j < ndv; j++) {
      copy_v3_v3(co, &dverts[3 * (vbase + j)]);
      SWAP(float, co[1], co[2]);
      BM_vert_create(em->bm, co, nullptr, BM_CREATE_NOP);
    }

    /* need to rebuild entirely because array size changes */
    BM_mesh_elem_table_init(em->bm, BM_VERT);

    /* create faces */
    for (j = 0; j < trinum; j++) {
      unsigned char *tri = &tris[4 * (tribase + j)];
      BMFace *newFace;
      int *polygonIdx;

      for (k = 0; k < 3; k++) {
        if (tri[k] < nv)
          face[k] = p[tri[k]]; /* shared vertex */
        else
          face[k] = uniquevbase + tri[k] - nv; /* unique vertex */
      }
      newFace = BM_face_create_quad_tri(em->bm,
                                        BM_vert_at_index(em->bm, face[0]),
                                        BM_vert_at_index(em->bm, face[2]),
                                        BM_vert_at_index(em->bm, face[1]),
                                        nullptr,
                                        nullptr,
                                        BM_CREATE_NOP);

      /* set navigation polygon idx to the custom layer */
      polygonIdx = (int *)CustomData_bmesh_get(&em->bm->pdata, newFace->head.data, CD_RECAST);
      *polygonIdx = i + 1; /* add 1 to avoid zero idx */
      if (area_offset != -1) {
        BM_ELEM_CD_SET_INT(newFace, area_offset, areas[i] == RECAST_WALKABLE_AREA ? 0 : areas[i]);
      }
    }
  }

  navmesh_links_restore(em->bm, links);

  recast_destroyPolyMesh(pmesh);
  recast_destroyPolyMeshDetail(dmesh);

  DEG_id_tag_update((ID *)obedit->data, ID_RECALC_GEOMETRY);
  WM_event_add_notifier(C, NC_GEOM | ND_DATA, obedit->data);

  blender::ed::object::editmode_exit(C, EM_FREEDATA);
  WM_event_add_notifier(C, NC_OBJECT | ND_DRAW, obedit);

  if (createob) {
    obedit->gameflag &= ~OB_COLLISION;
    obedit->gameflag |= OB_NAVMESH;
    obedit->body_type = OB_BODY_TYPE_NAVMESH;
  }

  BKE_mesh_ensure_navmesh((Mesh *)obedit->data);

  return obedit;
}

static wmOperatorStatus navmesh_create_exec(bContext *C, wmOperator *op)
{
  Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  LinkNode *obs = nullptr;
  Base *navmeshBase = nullptr;

  Depsgraph *depsgraph = CTX_data_ensure_evaluated_depsgraph(C);
  std::vector<NavmeshVolume> volumes;
  CTX_DATA_BEGIN (C, Base *, base, selected_editable_bases) {
    if (base->object->type == OB_MESH) {
      int area;
      if (base->object->body_type == OB_BODY_TYPE_NAVMESH) {
        if (!navmeshBase || base == view_layer->basact) {
          navmeshBase = base;
        }
      }
      else if (navmesh_volume_area(base->object, &area)) {
        NavmeshVolume vol;
        if (navmesh_volume_build(
                depsgraph, base->object, area, scene->gm.recastData.agentradius, vol))
        {
          volumes.push_back(std::move(vol));
        }
      }
      else {
        BLI_linklist_prepend(&obs, base->object);
      }
    }
  }
  CTX_DATA_END;

  if (obs) {
    struct recast_polyMesh *pmesh = nullptr;
    struct recast_polyMeshDetail *dmesh = nullptr;
    bool ok;

    int nverts = 0, ntris = 0;
    int *tris = nullptr;
    float *verts = nullptr;

    createVertsTrisData(C, obs, &nverts, &verts, &ntris, &tris);
    BLI_linklist_free(obs, nullptr);
    if ((ok = buildNavMesh(
             &scene->gm.recastData, nverts, verts, ntris, tris, &pmesh, &dmesh, volumes, op->reports)))
    {
      Object *nav = createRepresentation(C, pmesh, dmesh, navmeshBase);
      /* the agent size the navmesh is for (game engine: one navmesh per agent size) */
      IDProperty *props = IDP_EnsureProperties(&nav->id);
      IDP_ReplaceInGroup(props,
                         blender::bke::idprop::create("recast_agent_radius",
                                                      double(scene->gm.recastData.agentradius))
                             .release());
      IDP_ReplaceInGroup(props,
                         blender::bke::idprop::create("recast_agent_height",
                                                      double(scene->gm.recastData.agentheight))
                             .release());
    }

    MEM_delete(verts);
    MEM_delete(tris);

    return ok ? OPERATOR_FINISHED : OPERATOR_CANCELLED;
  }
  else {
    BKE_report(op->reports, RPT_ERROR, "No mesh objects found");

    return OPERATOR_CANCELLED;
  }
}

void MESH_OT_navmesh_make(wmOperatorType *ot)
{
  /* identifiers */
  ot->name = "Create Navigation Mesh";
  ot->description = "Create navigation mesh for selected objects";
  ot->idname = "MESH_OT_navmesh_make";

  /* api callbacks */
  ot->exec = navmesh_create_exec;

  /* flags */
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

/* ------------------------------------------------------------------------
 * Tiled navmesh data baked in the editor: the selected geometry is baked by
 * tiles (recast-tiles, the same code as KX_NavMeshObject.buildTiled) and the
 * Detour data is stored on the navmesh object (recast_navmesh_data), which the
 * game engine loads without converting or baking anything. */

static void navmesh_set_bytes_property(Object *ob, const char *name, const std::vector<unsigned char> &data)
{
  IDPropertyTemplate val = {};
  val.string.str = (const char *)data.data();
  val.string.len = int(data.size());
  val.string.subtype = IDP_STRING_SUB_BYTE;
  IDP_ReplaceInGroup(IDP_EnsureProperties(&ob->id), IDP_New(IDP_STRING, &val, name));
}

/* off-mesh links of the navmesh object (its wire edges, see navmesh_link_add), detour space */
static void navmesh_tiled_links(const Mesh *me, std::vector<RecastTileLink> &links)
{
  using namespace blender::bke;
  links.clear();
  const Span<int2> edges = me->edges();
  if (edges.is_empty()) {
    return;
  }
  std::vector<int> faceUsers(edges.size(), 0);
  for (const int e : me->corner_edges()) {
    faceUsers[e]++;
  }
  const AttributeAccessor attributes = me->attributes();
  const VArray<int> oneway = *attributes.lookup_or_default<int>(".recast_link_oneway", AttrDomain::Edge, 0);
  const VArray<float> radius = *attributes.lookup_or_default<float>(".recast_link_radius", AttrDomain::Edge, 0.0f);
  const VArray<int> flags = *attributes.lookup_or_default<int>(".recast_link_flags", AttrDomain::Edge, 0);
  const VArray<int> area = *attributes.lookup_or_default<int>(".recast_link_area", AttrDomain::Edge, 0);
  const VArray<float> arc = *attributes.lookup_or_default<float>(".recast_link_arc", AttrDomain::Edge, 0.0f);
  const VArray<float> speed = *attributes.lookup_or_default<float>(".recast_link_speed", AttrDomain::Edge, 0.0f);
  const Span<float3> positions = me->vert_positions();
  for (const int e : edges.index_range()) {
    if (faceUsers[e] != 0) {
      continue;
    }
    int v0 = edges[e][0], v1 = edges[e][1];
    if (oneway[e] == 2) {
      std::swap(v0, v1);
    }
    RecastTileLink link;
    memset(&link, 0, sizeof(link));
    /* swap Y/Z */
    link.start[0] = positions[v0].x;
    link.start[1] = positions[v0].z;
    link.start[2] = positions[v0].y;
    link.end[0] = positions[v1].x;
    link.end[1] = positions[v1].z;
    link.end[2] = positions[v1].y;
    link.radius = radius[e] > 0.0f ? radius[e] : 0.5f;
    link.arc = std::max(arc[e], 0.0f);
    link.speed = speed[e] > 0.0f ? speed[e] : 1.0f;
    link.userId = (unsigned int)links.size();
    link.flags = (unsigned short)(flags[e] > 0 ? std::min(flags[e], 0xffff) : 1);
    link.area = (unsigned char)std::clamp(area[e], 0, 63);
    link.bidirectional = oneway[e] == 0 ? 1 : 0;
    links.push_back(link);
  }
}

/* a mesh object baked into tiled navmesh data: geometry or area volume */
struct NavmeshTiledSource {
  Object *ob;
  bool volume;
  int area;
};

/* the sources of a tiled bake, recorded on the navmesh object (recast_tile_sources): one line
 * per object, "G|V xmin ymin zmin xmax ymax zmax name", bounds in detour space */
struct NavmeshTiledRecord {
  bool volume;
  float bmin[3], bmax[3];
  std::string name;
};

static std::vector<NavmeshTiledRecord> navmesh_tiled_records(Object *nav)
{
  std::vector<NavmeshTiledRecord> records;
  IDProperty *prop = nav->id.properties ?
                         IDP_GetPropertyFromGroup_null(nav->id.properties, "recast_tile_sources") :
                         nullptr;
  if (!prop || prop->type != IDP_STRING) {
    return records;
  }
  std::istringstream lines(IDP_string_get(prop));
  std::string line;
  while (std::getline(lines, line)) {
    std::istringstream in(line);
    std::string kind;
    NavmeshTiledRecord r;
    if (!(in >> kind >> r.bmin[0] >> r.bmin[1] >> r.bmin[2] >> r.bmax[0] >> r.bmax[1] >> r.bmax[2])) {
      continue;
    }
    std::getline(in, r.name);
    if (!r.name.empty() && r.name[0] == ' ') {
      r.name.erase(0, 1);
    }
    r.volume = kind == "V";
    if (!r.name.empty()) {
      records.push_back(r);
    }
  }
  return records;
}

static void navmesh_tiled_set_records(Object *nav, const std::vector<NavmeshTiledRecord> &records)
{
  std::ostringstream out;
  for (const NavmeshTiledRecord &r : records) {
    out << (r.volume ? "V" : "G") << " " << r.bmin[0] << " " << r.bmin[1] << " " << r.bmin[2]
        << " " << r.bmax[0] << " " << r.bmax[1] << " " << r.bmax[2] << " " << r.name << "\n";
  }
  const std::string text = out.str();
  IDP_ReplaceInGroup(
      IDP_EnsureProperties(&nav->id),
      blender::bke::idprop::create("recast_tile_sources", StringRefNull(text.c_str())).release());
}

/* the sources in the navmesh object space, y up (detour space), with their bounds */
static void navmesh_tiled_geometry(Depsgraph *depsgraph,
                                   Object *nav,
                                   const std::vector<NavmeshTiledSource> &sources,
                                   float agent_radius,
                                   RecastTileGeometry &geom,
                                   std::vector<NavmeshTiledRecord> &r_records)
{
  float imat[4][4];
  invert_m4_m4(imat, nav->object_to_world().ptr());
  r_records.clear();
  for (const NavmeshTiledSource &src : sources) {
    Object *ob_eval = DEG_get_evaluated(depsgraph, src.ob);
    const Mesh *me = (const Mesh *)ob_eval->data;
    float mat[4][4];
    mul_m4_m4m4(mat, imat, src.ob->object_to_world().ptr());
    std::vector<float> points;
    for (const float3 &co : me->vert_positions()) {
      float lco[3];
      mul_v3_m4v3(lco, mat, co);
      points.push_back(lco[0]);
      points.push_back(lco[2]);
      points.push_back(lco[1]);
    }
    NavmeshTiledRecord rec;
    rec.volume = src.volume;
    rec.name = src.ob->id.name + 2;
    copy_v3_fl(rec.bmin, FLT_MAX);
    copy_v3_fl(rec.bmax, -FLT_MAX);
    for (size_t i = 0; i + 2 < points.size(); i += 3) {
      minmax_v3v3_v3(rec.bmin, rec.bmax, &points[i]);
    }
    if (points.empty()) {
      continue;
    }
    r_records.push_back(rec);
    if (src.volume) {
      RecastTileVolume vol;
      if (recast_tiles_make_volume(points, src.area, agent_radius, vol)) {
        geom.volumes.push_back(std::move(vol));
      }
      continue;
    }
    const int base = int(geom.verts.size() / 3);
    geom.verts.insert(geom.verts.end(), points.begin(), points.end());
    const Span<int3> corner_tris = me->corner_tris();
    const Span<int> corner_verts = me->corner_verts();
    for (const int3 &tri : corner_tris) {
      geom.tris.push_back(base + corner_verts[tri[0]]);
      geom.tris.push_back(base + corner_verts[tri[2]]);
      geom.tris.push_back(base + corner_verts[tri[1]]);
    }
  }
  geom.ComputeBounds();
  /* the off-mesh links of the navmesh object, built in the tiles and stored with the data */
  if (nav->data) {
    navmesh_tiled_links((const Mesh *)nav->data, geom.links);
  }
}

/* the recast warnings of the tile builds, the first ones in the operator report */
static void navmesh_report_log(wmOperator *op)
{
  const std::vector<std::string> log = recast_tiles_take_log();
  std::set<std::string> seen;
  for (const std::string &msg : log) {
    if (seen.insert(msg).second && seen.size() <= 5) {
      BKE_reportf(op->reports, RPT_WARNING, "Recast: %s", msg.c_str());
    }
  }
  if (seen.size() > 5) {
    BKE_reportf(op->reports, RPT_WARNING, "Recast: %d more warnings", int(seen.size() - 5));
  }
}

/* statistics of the baked data (recast_bake_stats, shown in the navmesh panel) */
static void navmesh_set_stats(Object *nav, const std::vector<unsigned char> &data, double ms)
{
  RecastNavMeshStats st;
  if (!recast_navmesh_stats(data.data(), data.size(), st)) {
    return;
  }
  char text[256];
  SNPRINTF(text,
           "%d tiles, %d polygons, %d vertices, %d links, %d KB, %.0f ms",
           st.tiles,
           st.polygons,
           st.vertices,
           st.links,
           int(data.size() / 1024),
           ms);
  IDP_ReplaceInGroup(IDP_EnsureProperties(&nav->id),
                     blender::bke::idprop::create("recast_bake_stats", StringRefNull(text)).release());
}

static RecastTileSettings navmesh_tile_settings(const RecastData &rd, int tile_size)
{
  RecastTileSettings settings;
  settings.cellSize = rd.cellsize;
  settings.cellHeight = rd.cellheight;
  settings.agentHeight = rd.agentheight;
  settings.agentRadius = rd.agentradius;
  settings.agentClimb = rd.agentmaxclimb;
  settings.maxSlope = RAD2DEGF(rd.agentmaxslope);
  settings.regionMinSize = rd.regionminsize;
  settings.regionMergeSize = rd.regionmergesize;
  settings.edgeMaxLen = rd.edgemaxlen;
  settings.edgeMaxError = rd.edgemaxerror;
  settings.vertsPerPoly = rd.vertsperpoly;
  settings.detailSampleDist = rd.detailsampledist;
  settings.detailSampleMaxError = rd.detailsamplemaxerror;
  settings.tileSize = tile_size;
  settings.filterLowHanging = !(rd.filterflag & RECAST_FILTER_SKIP_LOW_HANGING);
  settings.filterLedges = !(rd.filterflag & RECAST_FILTER_SKIP_LEDGES);
  settings.filterLowHeight = !(rd.filterflag & RECAST_FILTER_SKIP_LOW_HEIGHT);
  return settings;
}

static wmOperatorStatus navmesh_bake_tiled_exec(bContext *C, wmOperator *op)
{
  Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  Depsgraph *depsgraph = CTX_data_ensure_evaluated_depsgraph(C);

  Object *nav = nullptr;
  std::vector<NavmeshTiledSource> sources;
  bool has_geometry = false;
  CTX_DATA_BEGIN (C, Base *, base, selected_editable_bases) {
    Object *ob = base->object;
    if (ob->type != OB_MESH) {
      continue;
    }
    int area = 0;
    if (ob->body_type == OB_BODY_TYPE_NAVMESH) {
      if (!nav || base == view_layer->basact) {
        nav = ob;
      }
    }
    else {
      const bool volume = navmesh_volume_area(ob, &area);
      sources.push_back({ob, volume, area});
      has_geometry |= !volume;
    }
  }
  CTX_DATA_END;
  if (!has_geometry) {
    BKE_report(op->reports, RPT_ERROR, "Select the mesh objects to bake (and the navmesh object)");
    return OPERATOR_CANCELLED;
  }
  if (!nav) {
    float co[3] = {0.0f, 0.0f, 0.0f}, rot[3] = {0.0f, 0.0f, 0.0f};
    nav = blender::ed::object::add_type(C, OB_MESH, "Navmesh", co, rot, false, 0);
    nav->gameflag &= ~OB_COLLISION;
    nav->gameflag |= OB_NAVMESH;
    nav->body_type = OB_BODY_TYPE_NAVMESH;
  }

  const RecastData &rd = scene->gm.recastData;
  RecastTileGeometry geom;
  std::vector<NavmeshTiledRecord> records;
  navmesh_tiled_geometry(depsgraph, nav, sources, rd.agentradius, geom, records);
  const RecastTileSettings settings = navmesh_tile_settings(rd, RNA_int_get(op->ptr, "tile_size"));

  /* detour connects an off-mesh link to its own tile and the 8 around it only */
  const float tileWorld = settings.tileSize * settings.cellSize;
  int longLinks = 0;
  for (const RecastTileLink &link : geom.links) {
    const int dx = abs(int(floorf((link.end[0] - geom.bmin[0]) / tileWorld)) -
                       int(floorf((link.start[0] - geom.bmin[0]) / tileWorld)));
    const int dz = abs(int(floorf((link.end[2] - geom.bmin[2]) / tileWorld)) -
                       int(floorf((link.start[2] - geom.bmin[2]) / tileWorld)));
    longLinks += (dx > 1 || dz > 1) ? 1 : 0;
  }
  if (longLinks) {
    BKE_reportf(op->reports,
                RPT_WARNING,
                "%d off-mesh links span more than one tile and won't connect, use a larger tile size",
                longLinks);
  }

  std::vector<unsigned char> data;
  recast_tiles_take_log();
  const double t0 = BLI_time_now_seconds();
  const int tiles = recast_tiles_bake(geom, settings, data);
  const double ms = (BLI_time_now_seconds() - t0) * 1000.0;
  navmesh_report_log(op);
  if (tiles == 0) {
    BKE_report(op->reports, RPT_ERROR, "Nothing walkable to bake");
    return OPERATOR_CANCELLED;
  }
  navmesh_set_bytes_property(nav, "recast_navmesh_data", data);
  navmesh_tiled_set_records(nav, records);
  navmesh_set_stats(nav, data, ms);
  IDProperty *props = IDP_EnsureProperties(&nav->id);
  IDP_ReplaceInGroup(props, blender::bke::idprop::create("recast_agent_radius", double(rd.agentradius)).release());
  IDP_ReplaceInGroup(props, blender::bke::idprop::create("recast_agent_height", double(rd.agentheight)).release());
  DEG_id_tag_update(&nav->id, ID_RECALC_SYNC_TO_EVAL);
  WM_event_add_notifier(C, NC_OBJECT | ND_DRAW, nav);
  BKE_reportf(op->reports,
              RPT_INFO,
              "Baked %d navmesh tiles, %d off-mesh links, %d area volumes (%d KB) into %s",
              tiles,
              int(geom.links.size()),
              int(geom.volumes.size()),
              int(data.size() / 1024),
              nav->id.name + 2);
  return OPERATOR_FINISHED;
}

void MESH_OT_navmesh_bake_tiled(wmOperatorType *ot)
{
  /* identifiers */
  ot->name = "Bake Tiled Navmesh Data";
  ot->description =
      "Bake the selected mesh objects into tiled navmesh data stored on the selected (or a new) "
      "navmesh object, loaded by the game engine as it is, with the tile cache layers the game "
      "cuts obstacles from";
  ot->idname = "MESH_OT_navmesh_bake_tiled";

  /* api callbacks */
  ot->exec = navmesh_bake_tiled_exec;

  /* flags */
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;

  RNA_def_int(ot->srna, "tile_size", 32, 8, 255, "Tile Size", "Tile side in cells (255 at most: tile cache layers)", 16, 255);
}

/* Rebake the tiles under the selected objects (where they were baked and where they are now),
 * or under the 3D cursor, from the sources recorded by the tiled bake. */
static wmOperatorStatus navmesh_rebake_tiles_exec(bContext *C, wmOperator *op)
{
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  Depsgraph *depsgraph = CTX_data_ensure_evaluated_depsgraph(C);
  Object *nav = CTX_data_active_object(C);
  if (!nav || nav->body_type != OB_BODY_TYPE_NAVMESH || !nav->id.properties ||
      !IDP_GetPropertyFromGroup_null(nav->id.properties, "recast_navmesh_data"))
  {
    BKE_report(op->reports, RPT_ERROR, "The active object must be a navmesh with tiled navmesh data");
    return OPERATOR_CANCELLED;
  }
  std::vector<NavmeshTiledRecord> old_records = navmesh_tiled_records(nav);
  if (old_records.empty()) {
    BKE_report(op->reports, RPT_ERROR, "The navmesh data has no source list: bake it with Bake Tiled first");
    return OPERATOR_CANCELLED;
  }

  /* the current sources: the recorded objects still there and the selected meshes */
  std::vector<NavmeshTiledSource> sources;
  std::set<std::string> names;
  float rmin[3], rmax[3];
  copy_v3_fl(rmin, FLT_MAX);
  copy_v3_fl(rmax, -FLT_MAX);
  std::set<std::string> selected;
  CTX_DATA_BEGIN (C, Base *, base, selected_editable_bases) {
    Object *ob = base->object;
    if (ob != nav && ob->type == OB_MESH && ob->body_type != OB_BODY_TYPE_NAVMESH) {
      selected.insert(ob->id.name + 2);
    }
  }
  CTX_DATA_END;
  for (const NavmeshTiledRecord &r : old_records) {
    Object *ob = (Object *)BKE_libblock_find_name(bmain, ID_OB, r.name.c_str());
    if (!ob || ob->type != OB_MESH) {
      /* removed: its old place is built again without it */
      minmax_v3v3_v3(rmin, rmax, r.bmin);
      minmax_v3v3_v3(rmin, rmax, r.bmax);
      continue;
    }
    if (selected.count(r.name)) {
      minmax_v3v3_v3(rmin, rmax, r.bmin);
      minmax_v3v3_v3(rmin, rmax, r.bmax);
    }
    int area = 0;
    const bool volume = navmesh_volume_area(ob, &area);
    sources.push_back({ob, volume, area});
    names.insert(r.name);
  }
  for (const std::string &name : selected) {
    if (!names.count(name)) {
      Object *ob = (Object *)BKE_libblock_find_name(bmain, ID_OB, name.c_str());
      int area = 0;
      const bool volume = navmesh_volume_area(ob, &area);
      sources.push_back({ob, volume, area});
    }
  }

  const RecastData &rd = scene->gm.recastData;
  RecastTileGeometry geom;
  std::vector<NavmeshTiledRecord> records;
  navmesh_tiled_geometry(depsgraph, nav, sources, rd.agentradius, geom, records);
  for (const NavmeshTiledRecord &r : records) {
    if (selected.count(r.name)) {
      minmax_v3v3_v3(rmin, rmax, r.bmin);
      minmax_v3v3_v3(rmin, rmax, r.bmax);
    }
  }
  if (rmin[0] > rmax[0]) {
    /* nothing selected or removed: the tiles under the 3D cursor */
    float imat[4][4], lco[3];
    invert_m4_m4(imat, nav->object_to_world().ptr());
    mul_v3_m4v3(lco, imat, scene->cursor.location);
    const float d[3] = {lco[0], lco[2], lco[1]};
    copy_v3_v3(rmin, d);
    copy_v3_v3(rmax, d);
  }
  /* the agent radius erodes the walkable area around the objects too */
  const float margin = rd.agentradius + rd.cellsize;
  rmin[0] -= margin;
  rmin[2] -= margin;
  rmax[0] += margin;
  rmax[2] += margin;

  IDProperty *prop = IDP_GetPropertyFromGroup_null(nav->id.properties, "recast_navmesh_data");
  std::vector<unsigned char> data;
  std::string error;
  recast_tiles_take_log();
  const double t0 = BLI_time_now_seconds();
  const int tiles = recast_tiles_rebake((const unsigned char *)IDP_string_get(prop),
                                        size_t(prop->len),
                                        geom,
                                        navmesh_tile_settings(rd, 0),
                                        rmin,
                                        rmax,
                                        data,
                                        error);
  if (tiles < 0) {
    BKE_reportf(op->reports, RPT_ERROR, "Unable to rebake the tiles: %s", error.c_str());
    return OPERATOR_CANCELLED;
  }
  navmesh_report_log(op);
  navmesh_set_bytes_property(nav, "recast_navmesh_data", data);
  navmesh_tiled_set_records(nav, records);
  navmesh_set_stats(nav, data, (BLI_time_now_seconds() - t0) * 1000.0);
  DEG_id_tag_update(&nav->id, ID_RECALC_SYNC_TO_EVAL);
  WM_event_add_notifier(C, NC_OBJECT | ND_DRAW, nav);
  BKE_reportf(op->reports, RPT_INFO, "Rebaked %d navmesh tiles of %s", tiles, nav->id.name + 2);
  return OPERATOR_FINISHED;
}

/* the polygons of the stored navmesh data as a mesh object: inspect, export (OBJ...), edit */
static wmOperatorStatus navmesh_data_to_mesh_exec(bContext *C, wmOperator *op)
{
  Main *bmain = CTX_data_main(C);
  Object *nav = CTX_data_active_object(C);
  IDProperty *prop = (nav && nav->id.properties) ?
                         IDP_GetPropertyFromGroup_null(nav->id.properties, "recast_navmesh_data") :
                         nullptr;
  if (!prop) {
    BKE_report(op->reports, RPT_ERROR, "The active object has no stored navmesh data");
    return OPERATOR_CANCELLED;
  }
  std::vector<float> dpos;
  std::vector<int> face_sizes, dcorners, flags, areas;
  if (!recast_navmesh_polygons((const unsigned char *)IDP_string_get(prop),
                               size_t(prop->len),
                               dpos,
                               face_sizes,
                               dcorners,
                               flags,
                               areas))
  {
    BKE_report(op->reports, RPT_ERROR, "Invalid navmesh data");
    return OPERATOR_CANCELLED;
  }
  /* y and z swapped back, so the winding is reversed */
  std::vector<float3> positions;
  for (size_t i = 0; i + 2 < dpos.size(); i += 3) {
    positions.push_back(float3(dpos[i], dpos[i + 2], dpos[i + 1]));
  }
  std::vector<int> corners;
  for (size_t f = 0, c = 0; f < face_sizes.size(); c += face_sizes[f], f++) {
    for (int k = face_sizes[f] - 1; k >= 0; k--) {
      corners.push_back(dcorners[c + k]);
    }
  }
  if (face_sizes.empty()) {
    BKE_report(op->reports, RPT_ERROR, "The navmesh data has no polygons");
    return OPERATOR_CANCELLED;
  }
  Mesh *mesh = BKE_mesh_new_nomain(int(positions.size()), 0, int(face_sizes.size()), int(corners.size()));
  mesh->vert_positions_for_write().copy_from(positions);
  MutableSpan<int> offsets = mesh->face_offsets_for_write();
  int offset = 0;
  for (size_t f = 0; f < face_sizes.size(); f++) {
    offsets[f] = offset;
    offset += face_sizes[f];
  }
  offsets.last() = offset;
  mesh->corner_verts_for_write().copy_from(corners);
  blender::bke::mesh_calc_edges(*mesh, false, false);
  blender::bke::MutableAttributeAccessor attributes = mesh->attributes_for_write();
  blender::bke::SpanAttributeWriter<int> fl = attributes.lookup_or_add_for_write_only_span<int>(
      ".recast_flags", blender::bke::AttrDomain::Face);
  blender::bke::SpanAttributeWriter<int> ar = attributes.lookup_or_add_for_write_only_span<int>(
      ".recast_area", blender::bke::AttrDomain::Face);
  fl.span.copy_from(flags);
  ar.span.copy_from(areas);
  fl.finish();
  ar.finish();

  char name[MAX_ID_NAME];
  SNPRINTF(name, "%s Data", nav->id.name + 2);
  Mesh *me_dst = BKE_mesh_add(bmain, name);
  BKE_mesh_nomain_to_mesh(mesh, me_dst, nullptr);
  Object *ob = BKE_object_add_only_object(bmain, OB_MESH, name);
  ob->data = &me_dst->id;
  copy_m4_m4(ob->runtime->object_to_world.ptr(), nav->object_to_world().ptr());
  BKE_object_apply_mat4(ob, nav->object_to_world().ptr(), false, false);
  BKE_collection_object_add(bmain, CTX_data_collection(C), ob);
  DEG_relations_tag_update(bmain);
  DEG_id_tag_update(&ob->id, ID_RECALC_TRANSFORM | ID_RECALC_GEOMETRY);
  WM_event_add_notifier(C, NC_SCENE | ND_OB_ACTIVE, nullptr);
  BKE_reportf(op->reports, RPT_INFO, "%s: %d polygons", name, int(face_sizes.size()));
  return OPERATOR_FINISHED;
}

void MESH_OT_navmesh_data_to_mesh(wmOperatorType *ot)
{
  ot->name = "Navmesh Data to Mesh";
  ot->description =
      "Make a mesh object of the polygons of the stored navmesh data (flags and areas as face "
      "attributes): inspect it, export it, edit it";
  ot->idname = "MESH_OT_navmesh_data_to_mesh";
  ot->exec = navmesh_data_to_mesh_exec;
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

void MESH_OT_navmesh_rebake_tiles(wmOperatorType *ot)
{
  /* identifiers */
  ot->name = "Rebake Tiles";
  ot->description =
      "Bake again the tiles of the active navmesh data under the selected objects (moved, added "
      "or removed since the bake), or under the 3D cursor";
  ot->idname = "MESH_OT_navmesh_rebake_tiles";

  /* api callbacks */
  ot->exec = navmesh_rebake_tiles_exec;

  /* flags */
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

/* Detour polygons take the flags and area of one of their faces, so keep
 * every face of a navigation polygon in sync with the source face. */
static void navmesh_face_attributes_copy(BMesh *bm, const BMFace *src, BMFace *dst)
{
  for (const char *name : {".recast_flags", ".recast_area"}) {
    const int offset = CustomData_get_offset_named(&bm->pdata, CD_PROP_INT32, name);
    if (offset != -1) {
      BM_ELEM_CD_SET_INT(dst, offset, BM_ELEM_CD_GET_INT(src, offset));
    }
  }
}

static wmOperatorStatus navmesh_face_copy_exec(bContext *C, wmOperator *op)
{
  Object *obedit = CTX_data_edit_object(C);
  EditMesh *em = BKE_editmesh_from_object(obedit);

  /* do work here */
  BMFace *efa_act = BM_mesh_active_face_get(em->bm, false, false);

  if (efa_act) {
    if (CustomData_has_layer(&em->bm->pdata, CD_RECAST)) {
      BMFace *efa;
      BMIter iter;
      int targetPolyIdx = *(int *)CustomData_bmesh_get(
          &em->bm->pdata, efa_act->head.data, CD_RECAST);
      targetPolyIdx = targetPolyIdx >= 0 ? targetPolyIdx : -targetPolyIdx;

      if (targetPolyIdx > 0) {
        /* set target poly idx to other selected faces */
        BM_ITER_MESH (efa, &iter, em->bm, BM_FACES_OF_MESH) {
          if (BM_elem_flag_test(efa, BM_ELEM_SELECT) && efa != efa_act) {
            int *recastDataBlock = (int *)CustomData_bmesh_get(
                &em->bm->pdata, efa->head.data, CD_RECAST);
            *recastDataBlock = targetPolyIdx;
            navmesh_face_attributes_copy(em->bm, efa_act, efa);
          }
        }
      }
      else {
        BKE_report(op->reports, RPT_ERROR, "Active face has no index set");
      }
    }
  }

  DEG_id_tag_update((ID *)obedit->data, ID_RECALC_GEOMETRY);
  WM_event_add_notifier(C, NC_GEOM | ND_DATA, obedit->data);

  return OPERATOR_FINISHED;
}

void MESH_OT_navmesh_face_copy(struct wmOperatorType *ot)
{
  /* identifiers */
  ot->name = "NavMesh Copy Face Index";
  ot->description = "Copy the index from the active face";
  ot->idname = "MESH_OT_navmesh_face_copy";

  /* api callbacks */
  ot->poll = ED_operator_editmesh;
  ot->exec = navmesh_face_copy_exec;

  /* flags */
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

/* Ensure the named int face attribute exists (defaults: all walkable).
 * Returns its BMesh custom-data offset or -1. */
static int navmesh_face_layer_ensure(BMesh *bm, const char *name, int default_value)
{
  int offset = CustomData_get_offset_named(&bm->pdata, CD_PROP_INT32, name);
  if (offset != -1) {
    return offset;
  }
  BM_data_layer_add_named(bm, &bm->pdata, CD_PROP_INT32, name);
  offset = CustomData_get_offset_named(&bm->pdata, CD_PROP_INT32, name);
  if (offset == -1) {
    return -1;
  }
  /* untouched faces keep the walkable default */
  BMIter iter;
  BMFace *efa;
  BM_ITER_MESH (efa, &iter, bm, BM_FACES_OF_MESH) {
    BM_ELEM_CD_SET_INT(efa, offset, default_value);
  }
  return offset;
}

static wmOperatorStatus navmesh_face_set_exec(bContext *C, wmOperator *op)
{
  Object *obedit = CTX_data_edit_object(C);
  BMEditMesh *em = BKE_editmesh_from_object(obedit);
  BMesh *bm = em->bm;

  const int flags = RNA_int_get(op->ptr, "flags");
  const int area = RNA_int_get(op->ptr, "area");
  if (flags < 0 && area < 0) {
    BKE_report(op->reports, RPT_ERROR, "Nothing to set");
    return OPERATOR_CANCELLED;
  }
  if (bm->totfacesel == 0) {
    BKE_report(op->reports, RPT_ERROR, "No selected faces");
    return OPERATOR_CANCELLED;
  }

  int flags_offset = -1, area_offset = -1;
  if (flags >= 0) {
    flags_offset = navmesh_face_layer_ensure(bm, ".recast_flags", 1);
    if (flags_offset == -1) {
      BKE_report(op->reports, RPT_ERROR, "Failed to create flags layer");
      return OPERATOR_CANCELLED;
    }
  }
  if (area >= 0) {
    area_offset = navmesh_face_layer_ensure(bm, ".recast_area", 0);
    if (area_offset == -1) {
      BKE_report(op->reports, RPT_ERROR, "Failed to create area layer");
      return OPERATOR_CANCELLED;
    }
  }

  /* adding the area layer moves the offset of the flags layer */
  if (flags_offset != -1) {
    flags_offset = CustomData_get_offset_named(&bm->pdata, CD_PROP_INT32, ".recast_flags");
  }

  /* a navigation polygon is made of every face sharing its recast index:
   * update all of them, not only the selected ones */
  const int recast_offset = CustomData_get_offset(&bm->pdata, CD_RECAST);
  blender::Set<int> polys;
  BMIter iter;
  BMFace *efa;
  if (recast_offset != -1) {
    BM_ITER_MESH (efa, &iter, bm, BM_FACES_OF_MESH) {
      if (BM_elem_flag_test(efa, BM_ELEM_SELECT)) {
        polys.add(BM_ELEM_CD_GET_INT(efa, recast_offset));
      }
    }
  }

  int changed = 0;
  BM_ITER_MESH (efa, &iter, bm, BM_FACES_OF_MESH) {
    const bool in_poly = recast_offset != -1 &&
                         polys.contains(BM_ELEM_CD_GET_INT(efa, recast_offset));
    if (!in_poly && !BM_elem_flag_test(efa, BM_ELEM_SELECT)) {
      continue;
    }
    if (flags_offset != -1) {
      BM_ELEM_CD_SET_INT(efa, flags_offset, flags);
    }
    if (area_offset != -1) {
      BM_ELEM_CD_SET_INT(efa, area_offset, area);
    }
    changed++;
  }

  if (!changed) {
    BKE_report(op->reports, RPT_ERROR, "No selected faces");
    return OPERATOR_CANCELLED;
  }

  DEG_id_tag_update((ID *)obedit->data, ID_RECALC_GEOMETRY);
  WM_event_add_notifier(C, NC_GEOM | ND_DATA, obedit->data);
  return OPERATOR_FINISHED;
}

void MESH_OT_navmesh_face_set(struct wmOperatorType *ot)
{
  /* identifiers */
  ot->name = "NavMesh Set Face Flags/Area";
  ot->description = "Set navigation flags and area of the selected faces";
  ot->idname = "MESH_OT_navmesh_face_set";

  /* api callbacks */
  ot->poll = ED_operator_editmesh;
  ot->exec = navmesh_face_set_exec;

  /* properties */
  RNA_def_int(ot->srna,
              "flags",
              -1,
              -1,
              65535,
              "Flags",
              "Poly flags mask (0 blocks every filter, -1 keeps current)",
              -1,
              65535);
  RNA_def_int(ot->srna,
              "area",
              -1,
              -1,
              63,
              "Area",
              "Area id (0..63, -1 keeps current)",
              -1,
              63);

  /* flags */
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

static int compare(const void *a, const void *b)
{
  return (*(int *)a - *(int *)b);
}

static int findFreeNavPolyIndex(EditMesh *em)
{
  /* construct vector of indices */
  int numfaces = em->bm->totface;
  int *indices = (int *)MEM_new_zeroed(sizeof(int) * numfaces, "findFreeNavPolyIndex(indices)");
  BMFace *ef;
  BMIter iter;
  int i, idx = em->bm->totface - 1, freeIdx = 1;

  /*XXX this originally went last to first, but that isn't possible anymore*/
  BM_ITER_MESH (ef, &iter, em->bm, BM_FACES_OF_MESH) {
    int polyIdx = *(int *)CustomData_bmesh_get(&em->bm->pdata, ef->head.data, CD_RECAST);
    indices[idx] = polyIdx;
    idx--;
  }

  qsort(indices, numfaces, sizeof(int), compare);

  /* search first free index */
  freeIdx = 1;
  for (i = 0; i < numfaces; i++) {
    if (indices[i] == freeIdx)
      freeIdx++;
    else if (indices[i] > freeIdx)
      break;
  }

  MEM_delete(indices);

  return freeIdx;
}

static wmOperatorStatus navmesh_face_add_exec(bContext *C, wmOperator */*op*/)
{
  Object *obedit = CTX_data_edit_object(C);
  EditMesh *em = BKE_editmesh_from_object(obedit);
  BMFace *ef;
  BMIter iter;

  if (CustomData_has_layer(&em->bm->pdata, CD_RECAST)) {
    int targetPolyIdx = findFreeNavPolyIndex(em);

    if (targetPolyIdx > 0) {
      /* set target poly idx to selected faces */
      /*XXX this originally went last to first, but that isn't possible anymore*/

      /* the new polygon takes the flags/area of the active (or first selected) face */
      BMFace *ef_src = BM_mesh_active_face_get(em->bm, false, false);
      BM_ITER_MESH (ef, &iter, em->bm, BM_FACES_OF_MESH) {
        if (BM_elem_flag_test(ef, BM_ELEM_SELECT)) {
          int *recastDataBlock = (int *)CustomData_bmesh_get(
              &em->bm->pdata, ef->head.data, CD_RECAST);
          *recastDataBlock = targetPolyIdx;
          if (ef_src == nullptr || !BM_elem_flag_test(ef_src, BM_ELEM_SELECT)) {
            ef_src = ef;
          }
          else if (ef != ef_src) {
            navmesh_face_attributes_copy(em->bm, ef_src, ef);
          }
        }
      }
    }
  }

  DEG_id_tag_update((ID *)obedit->data, ID_RECALC_GEOMETRY);
  WM_event_add_notifier(C, NC_GEOM | ND_DATA, obedit->data);

  return OPERATOR_FINISHED;
}

void MESH_OT_navmesh_face_add(struct wmOperatorType *ot)
{
  /* identifiers */
  ot->name = "NavMesh New Face Index";
  ot->description = "Add a new index and assign it to selected faces";
  ot->idname = "MESH_OT_navmesh_face_add";

  /* api callbacks */
  ot->poll = ED_operator_editmesh;
  ot->exec = navmesh_face_add_exec;

  /* flags */
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

static bool navmesh_obmode_data_poll(bContext *C)
{
  Object *ob = blender::ed::object::context_active_object(C);
  if (ob && (ob->mode == OB_MODE_OBJECT) && (ob->type == OB_MESH)) {
    Mesh *me = (Mesh *)ob->data;
    return me->attributes().contains(".recast_data");
  }
  return false;
}

static bool navmesh_obmode_poll(bContext *C)
{
  Object *ob = blender::ed::object::context_active_object(C);
  if (ob && (ob->mode == OB_MODE_OBJECT) && (ob->type == OB_MESH)) {
    return true;
  }
  return false;
}

static wmOperatorStatus navmesh_reset_exec(bContext *C, wmOperator */*op*/)
{
  Object *ob = blender::ed::object::context_active_object(C);
  Mesh *me = (Mesh *)ob->data;

  me->attributes_for_write().remove(".recast_data");

  BKE_mesh_ensure_navmesh(me);

  DEG_id_tag_update(&me->id, ID_RECALC_GEOMETRY);
  WM_event_add_notifier(C, NC_GEOM | ND_DATA, &me->id);

  return OPERATOR_FINISHED;
}

void MESH_OT_navmesh_reset(struct wmOperatorType *ot)
{
  /* identifiers */
  ot->name = "NavMesh Reset Index Values";
  ot->description = "Assign a new index to every face";
  ot->idname = "MESH_OT_navmesh_reset";

  /* api callbacks */
  ot->poll = navmesh_obmode_poll;
  ot->exec = navmesh_reset_exec;

  /* flags */
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

static wmOperatorStatus navmesh_clear_exec(bContext *C, wmOperator */*op*/)
{
  Object *ob = blender::ed::object::context_active_object(C);
  Mesh *me = (Mesh *)ob->data;

  me->attributes_for_write().remove(".recast_data");
  ob->gameflag &= ~OB_NAVMESH;

  DEG_id_tag_update(&me->id, ID_RECALC_GEOMETRY);
  WM_event_add_notifier(C, NC_GEOM | ND_DATA, &me->id);

  return OPERATOR_FINISHED;
}

void MESH_OT_navmesh_clear(struct wmOperatorType *ot)
{
  /* identifiers */
  ot->name = "Remove NavMesh";
  ot->description = "Remove navmesh data from this mesh";
  ot->idname = "MESH_OT_navmesh_clear";

  /* api callbacks */
  ot->poll = navmesh_obmode_data_poll;
  ot->exec = navmesh_clear_exec;

  /* flags */
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

}  // namespace blender
