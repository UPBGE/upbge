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
 * The Original Code is Copyright (C) 2001-2002 by NaN Holding BV.
 * All rights reserved.
 *
 * The Original Code is: all of this file.
 *
 * Contributor(s): none yet.
 *
 * ***** END GPL LICENSE BLOCK *****
 */

#include "KX_NavMeshObject.h"

#include "BKE_context.hh"
#include "BKE_idprop.hh"
#include "BKE_mesh.hh"
#include "BKE_mesh_legacy_convert.hh"
#include "BLI_sort.hh"
#include "DEG_depsgraph_query.hh"
#include "DNA_meshdata_types.h"

#include "BL_Converter.h"
#include "CM_Message.h"
#include "DetourCommon.h"
#include "DetourPathCorridor.h"
#include "DetourTileCache.h"
#include "DetourNavMeshBuilder.h"
#include "DetourNode.h"
#include "KX_Globals.h"
#include "KX_NavMeshTileBuilder.h"
#include "KX_ObstacleSimulation.h"
#include "KX_Scene.h"
#include "SCA_LogicManager.h"
#include "DNA_scene_types.h"
#include "KX_PyMath.h"
#include "KX_RayCast.h"
#include "PHY_IPhysicsEnvironment.h"
#include "RAS_IVertex.h"
#include "RAS_Polygon.h"
#include "Recast.h"
#include "recast-capi.h"

#include <algorithm>
#include <climits>
#include <array>
#include <map>
#include <memory>
#include <random>
#include <set>

using namespace blender;

#define MAX_PATH_LEN 256
static const float polyPickExt[3] = {2, 4, 2};

/* findNearestPoly that respects the search box: with a BV tree Detour clamps
 * the box to the tile bounds, so a point far above or below the navmesh still
 * got a polygon (a goal 40 m up gave a path ending in mid-air). */
static dtStatus nearestPoly(const dtNavMeshQuery *query,
                            const float *pos,
                            const float *ext,
                            const dtQueryFilter *filter,
                            dtPolyRef *ref,
                            float *nearest)
{
  float pt[3];
  const dtStatus status = query->findNearestPoly(pos, ext, filter, ref, pt);
  if (*ref && (fabsf(pt[0] - pos[0]) > ext[0] + 1e-4f || fabsf(pt[1] - pos[1]) > ext[1] + 1e-4f ||
               fabsf(pt[2] - pos[2]) > ext[2] + 1e-4f))
  {
    *ref = 0;
  }
  if (nearest)
    dtVcopy(nearest, pt);
  return status;
}

static void calcMeshBounds(const float *vert, int nverts, float *bmin, float *bmax)
{
  bmin[0] = bmax[0] = vert[0];
  bmin[1] = bmax[1] = vert[1];
  bmin[2] = bmax[2] = vert[2];
  for (int i = 1; i < nverts; i++) {
    if (bmin[0] > vert[3 * i + 0])
      bmin[0] = vert[3 * i + 0];
    if (bmin[1] > vert[3 * i + 1])
      bmin[1] = vert[3 * i + 1];
    if (bmin[2] > vert[3 * i + 2])
      bmin[2] = vert[3 * i + 2];

    if (bmax[0] < vert[3 * i + 0])
      bmax[0] = vert[3 * i + 0];
    if (bmax[1] < vert[3 * i + 1])
      bmax[1] = vert[3 * i + 1];
    if (bmax[2] < vert[3 * i + 2])
      bmax[2] = vert[3 * i + 2];
  }
}

inline void flipAxes(float *vec)
{
  std::swap(vec[1], vec[2]);
}

BLI_INLINE float area2(const float *a, const float *b, const float *c)
{
  return (b[0] - a[0]) * (c[2] - a[2]) - (c[0] - a[0]) * (b[2] - a[2]);
}

BLI_INLINE int left(const float *a, const float *b, const float *c)
{
  return area2(a, b, c) < 0;
}

static int polyNumVerts(const unsigned short *p, const int vertsPerPoly)
{
  int i, nv = 0;
  for (i = 0; i < vertsPerPoly; i++) {
    if (p[i] == 0xffff)
      break;
    nv++;
  }
  return nv;
}

// static int polyIsConvex(const unsigned short *p, const int vertsPerPoly, const float *verts)
//{
//  int j, nv = polyNumVerts(p, vertsPerPoly);
//  if (nv < 3)
//    return 0;
//  for (j = 0; j < nv; j++) {
//    const float *v = &verts[3 * p[j]];
//    const float *v_next = &verts[3 * p[(j + 1) % nv]];
//    const float *v_prev = &verts[3 * p[(nv + j - 1) % nv]];
//    if (!left(v_prev, v, v_next))
//      return 0;
//  }
//  return 1;
//}

/* XXX, could replace with #dist_to_line_segment_v3(), or add a squared version */
static float distPointToSegmentSq(const float point[3], const float a[3], const float b[3])
{
  float abx[3], dx[3];
  float d, t;

  sub_v3_v3v3(abx, b, a);
  sub_v3_v3v3(dx, point, a);

  d = abx[0] * abx[0] + abx[2] * abx[2];
  t = abx[0] * dx[0] + abx[2] * dx[2];

  if (d > 0.0f)
    t /= d;
  if (t < 0.0f)
    t = 0.0f;
  else if (t > 1.0f)
    t = 1.0f;
  dx[0] = a[0] + t * abx[0] - point[0];
  dx[2] = a[2] + t * abx[2] - point[2];

  return dx[0] * dx[0] + dx[2] * dx[2];
}

static int buildRawVertIndicesData(blender::Mesh *me,
                                   int *nverts_r,
                                   float **verts_r,
                                   int *ntris_r,
                                   unsigned short **tris_r,
                                   int **trisToFacesMap_r,
                                   int **recastData,
                                   int **recastFlags_r,
                                   int **recastAreas_r)
{
  int nverts = me->verts_num;
  if (nverts >= 0xffff) {
    printf("Converting navmesh: Error! Too many vertices. Max number of vertices %d\n", 0xffff);
    return 0;
  }
  if (nverts == 0) {
    printf("Converting navmesh: Error! There are no vertices!\n");
    return 0;
  }

  // Copie des positions avec swap Y/Z
  float(*v)[3] = (float(*)[3])MEM_new_uninitialized(sizeof(float[3]) * nverts, __func__);
  blender::MutableSpan(reinterpret_cast<blender::float3 *>(v), nverts)
      .copy_from(me->vert_positions());
  float *verts = (float *)v;
  for (int vi = 0; vi < nverts; vi++) {
    float tmp = verts[3 * vi + 1];
    verts[3 * vi + 1] = verts[3 * vi + 2];
    verts[3 * vi + 2] = tmp;
  }

  // Triangulation moderne
  const blender::Span<blender::int3> tris = me->corner_tris();
  const blender::Span<int> tri_faces = me->corner_tri_faces();

  int ntris = tris.size();
  if (ntris == 0) {
    printf("Converting navmesh: Error! There are %i vertices, but no triangles!\n", nverts);
    MEM_delete(verts);
    return 0;
  }

  unsigned short *tris_out = (unsigned short *)MEM_new_zeroed(sizeof(unsigned short) * 3 * ntris,
                                                           "buildRawVertIndicesData tris");
  int *trisToFacesMap = (int *)MEM_new_zeroed(sizeof(int) * ntris,
                                           "buildRawVertIndicesData trisToFacesMap");

  const blender::Span<int> corner_verts = me->corner_verts();

  /* Weld vertices sharing a position: the baked mesh can hold several
   * vertices at the same place (recast poly mesh and per polygon detail
   * vertices) and every adjacency below is built from vertex indices, so
   * neighbor polygons using different copies would not be connected. */
  std::vector<int> weld(nverts);
  {
    std::map<std::array<float, 3>, int> first;
    for (int vi = 0; vi < nverts; vi++) {
      const std::array<float, 3> key = {verts[3 * vi], verts[3 * vi + 1], verts[3 * vi + 2]};
      weld[vi] = first.emplace(key, vi).first->second;
    }
  }

  for (int triIdx = 0; triIdx < ntris; triIdx++) {
    const blender::int3 &tri = tris[triIdx];
    tris_out[3 * triIdx + 0] = (unsigned short)weld[corner_verts[tri[0]]];
    tris_out[3 * triIdx + 1] = (unsigned short)weld[corner_verts[tri[2]]];  // swap
    tris_out[3 * triIdx + 2] = (unsigned short)weld[corner_verts[tri[1]]];  // swap
    trisToFacesMap[triIdx] = tri_faces[triIdx];
  }

  using namespace blender;
  using namespace blender::bke;
  const AttributeAccessor attributes = me->attributes();
  GVArray recast_array = *attributes.lookup(".recast_data", AttrDomain::Face);
  *recastData = (int *)recast_array.get_internal_span().data();

  /* optional authored poly flags/area per face, copied as int whatever the
   * stored attribute type is (the caller frees them) */
  *recastFlags_r = nullptr;
  *recastAreas_r = nullptr;
  const int faces_num = me->faces_num;
  if (const VArray<int> arr = *attributes.lookup<int>(".recast_flags", AttrDomain::Face)) {
    int *data = (int *)MEM_new_uninitialized(sizeof(int) * faces_num, "recast flags");
    arr.materialize(MutableSpan<int>(data, faces_num));
    *recastFlags_r = data;
  }
  if (const VArray<int> arr = *attributes.lookup<int>(".recast_area", AttrDomain::Face)) {
    int *data = (int *)MEM_new_uninitialized(sizeof(int) * faces_num, "recast area");
    arr.materialize(MutableSpan<int>(data, faces_num));
    *recastAreas_r = data;
  }

  *nverts_r = nverts;
  *verts_r = verts;
  *ntris_r = ntris;
  *tris_r = tris_out;
  *trisToFacesMap_r = trisToFacesMap;

  return 1;
}

/* Rebuild each navigation polygon from the border of its detail triangles.
 *
 * The border loop also holds the detail edge samples (vertices on a polygon
 * edge in the xz plane that only carry height). They are dropped to get back
 * the convex polygon, but only when every polygon using them sees them as
 * collinear: removing a vertex that a neighbor keeps as a corner (a T
 * junction, frequent on slopes where the xz projection flattens the bend)
 * leaves the two polygons without a common edge, and detour's index based
 * adjacency then disconnects them. */
static int buildPolygonsByDetailedMeshes(const int vertsPerPoly,
                                         const int npolys,
                                         unsigned short *polys,
                                         const unsigned short *dmeshes,
                                         const float *verts,
                                         const unsigned short *dtris,
                                         const int *dtrisToPolysMap)
{
  std::vector<std::vector<unsigned short>> loops(npolys);
  std::vector<char> closed(npolys, 1);
  int maxVert = -1;

  for (int polyidx = 0; polyidx < npolys; polyidx++) {
    std::vector<unsigned short> &loop = loops[polyidx];
    const int dtrisNum = dmeshes[polyidx * 4 + 3];
    const int dtrisBase = dmeshes[polyidx * 4 + 2];
    std::vector<unsigned char> traversedTris(dtrisNum, 0);
    auto isBorder = [&](int tri, int k) {
      const unsigned short neighbortri = dtris[tri * 3 * 2 + 3 + k];
      return neighbortri == 0xffff || dtrisToPolysMap[neighbortri] != polyidx + 1;
    };

    /* search border */
    int btri = -1, bedge = -1;
    for (int j = 0; j < dtrisNum && btri == -1; j++) {
      for (int k = 0; k < 3; k++) {
        if (isBorder(dtrisBase + j, k)) {
          btri = dtrisBase + j;
          bedge = k;
          break;
        }
      }
    }
    if (btri == -1) {
      printf("Converting navmesh: Error! Polygon %d has no border triangle\n", polyidx);
      return 0;
    }

    loop.push_back(dtris[btri * 3 * 2 + bedge]);
    int tri = btri;
    int edge = (bedge + 1) % 3;
    traversedTris[tri - dtrisBase] = 1;
    while (tri != btri || edge != bedge) {
      if (isBorder(tri, edge)) {
        loop.push_back(dtris[tri * 3 * 2 + edge]);
        edge = (edge + 1) % 3;
      }
      else {
        /* move to next tri */
        const int neighbortri = dtris[tri * 3 * 2 + 3 + edge];
        int twinedge = -1;
        for (int k = 0; k < 3; k++) {
          if (dtris[neighbortri * 3 * 2 + 3 + k] == tri) {
            twinedge = k;
            break;
          }
        }
        if (twinedge == -1) {
          printf("Converting navmesh: Error! Can't find neighbor edge - invalid adjacency info\n");
          return 0;
        }
        tri = neighbortri;
        edge = (twinedge + 1) % 3;
        traversedTris[tri - dtrisBase] = 1;
      }
      if (loop.size() > 4096) {
        printf("Converting navmesh: Error! Polygon %d border does not close\n", polyidx);
        return 0;
      }
    }

    /* every triangle with a border edge must be on the loop (one border) */
    for (int i = 0; i < dtrisNum && closed[polyidx]; i++) {
      if (traversedTris[i] == 0) {
        for (int k = 0; k < 3; k++) {
          if (isBorder(dtrisBase + i, k)) {
            closed[polyidx] = 0;
            break;
          }
        }
      }
    }
    for (unsigned short v : loop) {
      maxVert = std::max(maxVert, (int)v);
    }
  }

  /* A border vertex is dropped only when it is collinear (in the xz plane)
   * in every polygon using it: a vertex some neighbor keeps as a corner stays
   * in all of them, so both sides of an edge keep the same vertices. */
  static const float tolerance = 0.001f;
  std::vector<unsigned char> keep(maxVert + 1, 0);
  for (const std::vector<unsigned short> &loop : loops) {
    const size_t nv = loop.size();
    for (size_t i = 0; i < nv; i++) {
      const unsigned short prev = loop[(nv + i - 1) % nv];
      const unsigned short cur = loop[i];
      const unsigned short next = loop[(i + 1) % nv];
      if (distPointToSegmentSq(&verts[3 * cur], &verts[3 * prev], &verts[3 * next]) > tolerance) {
        keep[cur] = 1;
      }
    }
  }

  for (int polyidx = 0; polyidx < npolys; polyidx++) {
    const std::vector<unsigned short> &loop = loops[polyidx];
    std::vector<unsigned short> adjusted;
    for (unsigned short v : loop) {
      if (keep[v]) {
        adjusted.push_back(v);
      }
    }
    /* a polygon must keep at least 3 vertices */
    const std::vector<unsigned short> &result = adjusted.size() >= 3 ? adjusted : loop;

    if ((int)result.size() <= vertsPerPoly && closed[polyidx]) {
      for (size_t i = 0; i < result.size(); i++) {
        polys[polyidx * vertsPerPoly * 2 + i] = result[i];
      }
    }
    else {
      printf("Converting navmesh: Warning! polygon %d dropped (%d vertices, border %s)\n",
             polyidx,
             (int)result.size(),
             closed[polyidx] ? "closed" : "open");
    }
  }

  return 1;
}

struct SortContext {
  const int *recastData;
  const int *trisToFacesMap;
};

static int compareByData(const void *a, const void *b, void *ctx)
{
  return (((struct SortContext *)ctx)
              ->recastData[((struct SortContext *)ctx)->trisToFacesMap[*(int *)a]] -
          ((struct SortContext *)ctx)
              ->recastData[((struct SortContext *)ctx)->trisToFacesMap[*(int *)b]]);
}

static int buildNavMeshData(const int nverts,
                            const float *verts,
                            const int ntris,
                            const unsigned short *tris,
                            const int *recastData,
                            const int *recastFlags,
                            const int *recastAreas,
                            const int *trisToFacesMap,
                            int *ndtris_r,
                            unsigned short **dtris_r,
                            int *npolys_r,
                            unsigned short **dmeshes_r,
                            unsigned short **polys_r,
                            int *vertsPerPoly_r,
                            int **polyFlags_r,
                            int **polyAreas_r,
                            int **dtrisToPolysMap_r,
                            int **dtrisToTrisMap_r)

{
  int *trisMapping;
  int i;
  struct SortContext context;
  int validTriStart, prevPolyIdx, curPolyIdx, newPolyIdx, prevpolyidx;
  unsigned short *dmesh;

  int ndtris, npolys, vertsPerPoly;
  unsigned short *dtris, *dmeshes, *polys;
  int *polyFlags;
  int *polyAreas;
  int *dtrisToPolysMap, *dtrisToTrisMap;

  if (!recastData) {
    printf("Converting navmesh: Error! Can't find recast custom data\n");
    return 0;
  }

  trisMapping = (int *)MEM_new_zeroed(sizeof(int) * ntris, "buildNavMeshData trisMapping");

  /* sort the triangles by polygon idx */
  for (i = 0; i < ntris; i++)
    trisMapping[i] = i;
  context.recastData = recastData;
  context.trisToFacesMap = trisToFacesMap;
  BLI_qsort_r(trisMapping, ntris, sizeof(int), compareByData, &context);

  /* search first valid triangle - triangle of convex polygon */
  validTriStart = -1;
  for (i = 0; i < ntris; i++) {
    if (recastData[trisToFacesMap[trisMapping[i]]] > 0) {
      validTriStart = i;
      break;
    }
  }

  if (validTriStart < 0) {
    printf("Converting navmesh: Error! No valid polygons in mesh\n");
    MEM_delete(trisMapping);
    return 0;
  }

  ndtris = ntris - validTriStart;
  polyFlags = (int *)MEM_new_zeroed(sizeof(int) * ntris, "buildNavMeshData polyFlags");
  polyAreas = (int *)MEM_new_zeroed(sizeof(int) * ntris, "buildNavMeshData polyAreas");
  /* fill dtris to faces mapping */
  dtrisToTrisMap = (int *)MEM_new_zeroed(sizeof(int) * ndtris, "buildNavMeshData dtrisToTrisMap");
  memcpy(dtrisToTrisMap, &trisMapping[validTriStart], ndtris * sizeof(int));
  MEM_delete(trisMapping);

  /* create detailed mesh triangles  - copy only valid triangles
   * and reserve memory for adjacency info */
  dtris = (unsigned short *)MEM_new_zeroed(sizeof(unsigned short) * 3 * 2 * ndtris,
                                        "buildNavMeshData dtris");
  memset(dtris, 0xff, sizeof(unsigned short) * 3 * 2 * ndtris);
  for (i = 0; i < ndtris; i++) {
    memcpy(dtris + 3 * 2 * i, tris + 3 * dtrisToTrisMap[i], sizeof(unsigned short) * 3);
  }

  /* create new recast data corresponded to dtris and renumber for continuous indices */
  prevPolyIdx = -1;
  newPolyIdx = 0;
  dtrisToPolysMap = (int *)MEM_new_zeroed(sizeof(int) * ndtris, "buildNavMeshData dtrisToPolysMap");
  for (i = 0; i < ndtris; i++) {
    curPolyIdx = recastData[trisToFacesMap[dtrisToTrisMap[i]]];
    if (curPolyIdx != prevPolyIdx) {
      newPolyIdx++;
      prevPolyIdx = curPolyIdx;
      /* authored flags/area of the first face of the group (defaults: walk) */
      const int faceIdx = trisToFacesMap[dtrisToTrisMap[i]];
      polyFlags[newPolyIdx - 1] = (unsigned short)(recastFlags ? recastFlags[faceIdx] : 1);
      polyAreas[newPolyIdx - 1] = (unsigned char)(recastAreas ? recastAreas[faceIdx] : 0);
    }
    dtrisToPolysMap[i] = newPolyIdx;
  }

  /* build adjacency info for detailed mesh triangles */
  /* trisMapping is already freed; everything below is released by the fail path */
  dmeshes = nullptr;
  polys = nullptr;
  if (!recast_buildMeshAdjacency(dtris, ndtris, nverts, 3)) {
    printf("Converting navmesh: Error! Unable to build mesh adjacency information\n");
    goto fail;
  }

  /* create detailed mesh description for each navigation polygon */
  npolys = dtrisToPolysMap[ndtris - 1];
  dmeshes = (unsigned short *)MEM_new_zeroed(sizeof(unsigned short) * npolys * 4,
                                          "buildNavMeshData dmeshes");
  dmesh = nullptr;
  prevpolyidx = 0;
  for (i = 0; i < ndtris; i++) {
    int curpolyidx = dtrisToPolysMap[i];
    if (curpolyidx != prevpolyidx) {
      if (curpolyidx != prevpolyidx + 1) {
        printf("Converting navmesh: Error! Wrong order of detailed mesh faces\n");
        goto fail;
      }
      dmesh = dmesh == nullptr ? dmeshes : dmesh + 4;
      dmesh[2] = (unsigned short)i; /* tbase */
      dmesh[3] = 0;                 /* tnum */
      prevpolyidx = curpolyidx;
    }
    dmesh[3]++;
  }

  /* create navigation polygons */
  vertsPerPoly = 6;
  polys = (unsigned short *)MEM_new_zeroed(sizeof(unsigned short) * npolys * vertsPerPoly * 2,
                                        "buildNavMeshData polys");
  memset(polys, 0xff, sizeof(unsigned short) * vertsPerPoly * 2 * npolys);

  if (!buildPolygonsByDetailedMeshes(
          vertsPerPoly, npolys, polys, dmeshes, verts, dtris, dtrisToPolysMap)) {
    printf("Converting navmesh: Error! Unable to build polygons from detailed mesh\n");
    goto fail;
  }

  *ndtris_r = ndtris;
  *npolys_r = npolys;
  *vertsPerPoly_r = vertsPerPoly;
  *dtris_r = dtris;
  *dmeshes_r = dmeshes;
  *polys_r = polys;
  *polyFlags_r = polyFlags;
  *polyAreas_r = polyAreas;
  *dtrisToPolysMap_r = dtrisToPolysMap;
  *dtrisToTrisMap_r = dtrisToTrisMap;

  return 1;

fail:
  MEM_SAFE_DELETE(dmeshes);
  MEM_SAFE_DELETE(polys);
  MEM_delete(dtris);
  MEM_delete(polyFlags);
  MEM_delete(polyAreas);
  MEM_delete(dtrisToPolysMap);
  MEM_delete(dtrisToTrisMap);
  return 0;
}

static int buildNavMeshDataByMesh(blender::Mesh *me,
                                  int *vertsPerPoly,
                                  int *nverts,
                                  float **verts,
                                  int *ndtris,
                                  unsigned short **dtris,
                                  int *npolys,
                                  unsigned short **dmeshes,
                                  unsigned short **polys,
                                  int **polyFlags,
                                  int **polyAreas,
                                  int **dtrisToPolysMap,
                                  int **dtrisToTrisMap,
                                  int **trisToFacesMap)
{
  int res;
  int ntris = 0, *recastData = nullptr, *recastFlags = nullptr, *recastAreas = nullptr;
  unsigned short *tris = nullptr;

  res = buildRawVertIndicesData(
      me, nverts, verts, &ntris, &tris, trisToFacesMap, &recastData, &recastFlags, &recastAreas);
  if (!res) {
    printf("Converting navmesh: Error! Can't get raw vertices and indices from mesh\n");
    goto exit;
  }

  res = buildNavMeshData(*nverts,
                         *verts,
                         ntris,
                         tris,
                         recastData,
                         recastFlags,
                         recastAreas,
                         *trisToFacesMap,
                         ndtris,
                         dtris,
                         npolys,
                         dmeshes,
                         polys,
                         vertsPerPoly,
                         polyFlags,
                         polyAreas,
                         dtrisToPolysMap,
                         dtrisToTrisMap);
  if (!res) {
    printf("Converting navmesh: Error! Can't build navmesh data from mesh\n");
    goto exit;
  }

exit:
  if (tris)
    MEM_delete(tris);
  MEM_SAFE_DELETE(recastFlags);
  MEM_SAFE_DELETE(recastAreas);
  if (!res) {
    MEM_SAFE_DELETE(*verts);
    MEM_SAFE_DELETE(*trisToFacesMap);
  }

  return res;
}

static int polyFindVertex(const unsigned short *p,
                          const int vertsPerPoly,
                          unsigned short vertexIdx)
{
  int i, res = -1;
  for (i = 0; i < vertsPerPoly; i++) {
    if (p[i] == 0xffff)
      break;
    if (p[i] == vertexIdx) {
      res = i;
      break;
    }
  }
  return res;
}

/* Off-mesh links of the navmesh mesh: its wire edges (see mesh_navmesh.cc),
 * in mesh local space. */
static void readOffMeshLinks(blender::Mesh *me, std::vector<KX_NavMeshObject::OffMeshLink> &links)
{
  using namespace blender;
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
    KX_NavMeshObject::OffMeshLink link;
    int v0 = edges[e][0], v1 = edges[e][1];
    if (oneway[e] == 2) {
      std::swap(v0, v1);
    }
    link.start = MT_Vector3(positions[v0].x, positions[v0].y, positions[v0].z);
    link.end = MT_Vector3(positions[v1].x, positions[v1].y, positions[v1].z);
    link.bidirectional = oneway[e] == 0;
    link.radius = radius[e] > 0.0f ? radius[e] : 0.5f;
    link.flags = (unsigned short)(flags[e] > 0 ? std::min(flags[e], 0xffff) : KX_NavMeshObject::NAV_POLY_WALK);
    link.area = (unsigned char)std::clamp(area[e], 0, DT_MAX_AREAS - 1);
    link.arc = std::max(arc[e], 0.0f);
    link.speed = speed[e] > 0.0f ? speed[e] : 1.0f;
    link.ref = 0;
    links.push_back(link);
  }
}

/* Default query filter authored on the navmesh object (custom properties):
 *   recast_area_costs     array, cost of each area id (index)
 *   recast_include_flags  int, polygon flags the default filter accepts
 *   recast_exclude_flags  int, polygon flags the default filter rejects */
static void readAuthoredFilter(blender::Object *ob, dtQueryFilter &filter)
{
  using namespace blender;
  if (!ob || !ob->id.properties)
    return;
  if (IDProperty *costs = IDP_GetPropertyFromGroup_null(ob->id.properties, "recast_area_costs")) {
    if (costs->type == IDP_ARRAY) {
      const int len = std::min(costs->len, DT_MAX_AREAS);
      for (int i = 0; i < len; i++) {
        double cost = 1.0;
        switch (costs->subtype) {
          case IDP_FLOAT:
            cost = IDP_array_float_get(costs)[i];
            break;
          case IDP_DOUBLE:
            cost = IDP_array_double_get(costs)[i];
            break;
          case IDP_INT:
            cost = IDP_array_int_get(costs)[i];
            break;
          default:
            break;
        }
        if (cost >= 0.0 && std::isfinite(cost))
          filter.setAreaCost(i, (float)cost);
      }
    }
  }
  auto readFlags = [&](const char *name, int &r_flags) {
    IDProperty *prop = IDP_GetPropertyFromGroup_null(ob->id.properties, name);
    if (prop && prop->type == IDP_INT && IDP_int_get(prop) >= 0 && IDP_int_get(prop) <= 0xffff) {
      r_flags = IDP_int_get(prop);
      return true;
    }
    return false;
  };
  int flags;
  if (readFlags("recast_include_flags", flags))
    filter.setIncludeFlags((unsigned short)flags);
  if (readFlags("recast_exclude_flags", flags))
    filter.setExcludeFlags((unsigned short)flags);
}

blender::Mesh *KX_NavMeshObject::GetSourceMesh()
{
  blender::bContext *C = KX_GetActiveEngine()->GetContext();
  blender::Depsgraph *depsgraph = CTX_data_depsgraph_on_load(C);
  blender::Object *ob_eval = DEG_get_evaluated(depsgraph, GetBlenderObject());
  return (blender::Mesh *)ob_eval->data;
}

KX_NavMeshObject::KX_NavMeshObject()
    : KX_GameObject(),
      m_navMesh(nullptr),
      m_navQuery(nullptr),
      m_crowd(nullptr),
      m_crowdMaxRadius(0.0f),
      m_crowdTime(-1.0),
      m_crowdGeneration(0),
      m_filterAuthored(false),
      m_crowdMaxAgents(256),
      m_tiled(false),
      m_tileCache(nullptr),
      m_obstacleOps(0),
      m_nextObstacle(0),
      m_nextPathRequest(0),
      m_nextCostZone(0),
      m_streaming(false),
      m_pendingTiles(0),
      m_asyncRebuild(false),
      m_tilesX(0),
      m_tilesY(0)
{
  m_tileOrigin[0] = m_tileOrigin[1] = m_tileOrigin[2] = 0.0f;
}

KX_NavMeshObject::~KX_NavMeshObject()
{
  ApplyTileJobs(true, true);
  TileCacheNavMeshes().erase(this);
  /* before the navmesh it uses */
  FreeCrowd();
  recast_tilecache_free(m_tileCache);
  if (m_navQuery)
    delete m_navQuery;
  if (m_navMesh)
    delete m_navMesh;
}

KX_PythonProxy *KX_NavMeshObject::NewInstance()
{
  return new KX_NavMeshObject(*this);
}

void KX_NavMeshObject::ProcessReplica()
{
  KX_GameObject::ProcessReplica();
  m_navMesh = nullptr; /* without this, building frees the navmesh we copied from */
  m_navQuery = nullptr;
  m_tileCache = nullptr; /* the obstacles are added again to the replica tile cache */
  m_obstacleOps = 0;
  m_obstacleRemovals.clear();
  /* the replica gets its own crowd, no background tiles */
  m_pendingTiles = 0;
  m_crowd = nullptr;
  m_crowdAgents.clear();
  m_crowdFilters.clear();
  m_crowdTime = -1.0;
  if (!BuildNavMesh()) {
    CM_FunctionError("unable to build navigation mesh");
    return;
  }
  KX_ObstacleSimulation *obssimulation = GetScene()->GetObstacleSimulation();
  if (obssimulation)
    obssimulation->AddObstaclesForNavMesh(this);
}

bool KX_NavMeshObject::BuildVertIndArrays(float *&vertices,
                                          int &nverts,
                                          unsigned short *&polys,
                                          int &npolys,
                                          unsigned short *&dmeshes,
                                          float *&dvertices,
                                          int &ndvertsuniq,
                                          unsigned short *&dtris,
                                          int &ndtris,
                                          int &vertsPerPoly,
                                          unsigned char *&dtrisFlags,
                                          int *&polyFlags,
                                          int *&polyAreas)
{
  blender::Mesh *final_me = GetSourceMesh();
  using namespace blender;
  using namespace blender::bke;
  const AttributeAccessor attributes = final_me->attributes();
  int *recastData = nullptr;
  if (attributes.contains(".recast_data")) {
    GVArray recast_array = *attributes.lookup(".recast_data", AttrDomain::Face);
    recastData = (int *)recast_array.get_internal_span().data();
  }
  if (recastData) {
    int *dtrisToPolysMap = nullptr, *dtrisToTrisMap = nullptr, *trisToFacesMap = nullptr;
    int nAllVerts = 0;
    float *allVerts = nullptr;
    if (!buildNavMeshDataByMesh(final_me,
                                &vertsPerPoly,
                                &nAllVerts,
                                &allVerts,
                                &ndtris,
                                &dtris,
                                &npolys,
                                &dmeshes,
                                &polys,
                                &polyFlags,
                                &polyAreas,
                                &dtrisToPolysMap,
                                &dtrisToTrisMap,
                                &trisToFacesMap))
    {
      /* nothing is returned on failure, the outputs are left unset */
      dtris = nullptr;
      dmeshes = nullptr;
      polys = nullptr;
      polyFlags = nullptr;
      polyAreas = nullptr;
      return false;
    }

    /* Detour detail tri boundary flags: an edge is a poly boundary when it has
     * no neighbor tri or the neighbor belongs to another polygon (the detail
     * tri adjacency spans polygons, detour's does not). */
    dtrisFlags = (unsigned char *)MEM_new_zeroed(sizeof(unsigned char) * ndtris,
                                               "BuildVertIndArrays dtrisFlags");
    for (int i = 0; i < ndtris; i++) {
      unsigned char flags = 0;
      for (int k = 0; k < 3; k++) {
        const unsigned short ntri = dtris[6 * i + 3 + k];
        if (ntri == 0xffff || dtrisToPolysMap[ntri] != dtrisToPolysMap[i])
          flags |= (unsigned char)(DT_DETAIL_EDGE_BOUNDARY << (k * 2));
      }
      dtrisFlags[i] = flags;
    }

    MEM_SAFE_DELETE(dtrisToPolysMap);
    MEM_SAFE_DELETE(dtrisToTrisMap);
    MEM_SAFE_DELETE(trisToFacesMap);

    unsigned short *verticesMap = (unsigned short *)MEM_new_uninitialized(sizeof(*verticesMap) * nAllVerts,
                                                                __func__);
    memset(verticesMap, 0xff, sizeof(*verticesMap) * nAllVerts);
    int curIdx = 0;
    /* vertices dropped by the polygon simplification but shared with a
     * neighbor polygon: stored again as unique detail vertices */
    std::vector<int> extraVertSrc, extraVertDst;
    // vertices - mesh verts
    // iterate over all polys and create map for their vertices first...
    for (int polyidx = 0; polyidx < npolys; polyidx++) {
      unsigned short *poly = &polys[polyidx * vertsPerPoly * 2];
      for (int i = 0; i < vertsPerPoly; i++) {
        unsigned short idx = poly[i];
        if (idx == 0xffff)
          break;
        if (verticesMap[idx] == 0xffff) {
          verticesMap[idx] = curIdx++;
        }
        poly[i] = verticesMap[idx];
      }
    }
    nverts = curIdx;
    //...then iterate over detailed meshes
    // transform indices to local ones (for each navigation polygon)
    for (int polyidx = 0; polyidx < npolys; polyidx++) {
      unsigned short *poly = &polys[polyidx * vertsPerPoly * 2];
      int nv = polyNumVerts(poly, vertsPerPoly);
      unsigned short *dmesh = &dmeshes[4 * polyidx];
      unsigned short tribase = dmesh[2];
      unsigned short trinum = dmesh[3];
      unsigned short vbase = curIdx;
      /* extra (dropped polygon) vertices already added for this polygon */
      const size_t extraBase = extraVertSrc.size();
      for (int j = 0; j < trinum; j++) {
        unsigned short *dtri = &dtris[(tribase + j) * 3 * 2];
        for (int k = 0; k < 3; k++) {
          int newVertexIdx = verticesMap[dtri[k]];
          if (newVertexIdx == 0xffff) {
            newVertexIdx = curIdx++;
            verticesMap[dtri[k]] = newVertexIdx;
          }

          int idxInPoly = -1;
          if (newVertexIdx < nverts) {
            // it's polygon vertex ("shared")
            idxInPoly = polyFindVertex(poly, vertsPerPoly, newVertexIdx);
          }
          if (idxInPoly != -1) {
            dtri[k] = idxInPoly;
          }
          else if (newVertexIdx >= vbase) {
            /* unique detail vertex of this polygon */
            dtri[k] = newVertexIdx - vbase + nv;
          }
          else {
            /* a vertex this polygon does not own: either the collinear
             * simplification removed it from the polygon while a neighbor
             * keeps it, or it is a detail vertex of a previous polygon (a
             * vertex dropped on both sides of a shared edge). Keep its exact
             * position as a unique detail vertex of this polygon, once: the
             * other tris of the polygon reuse it. */
            newVertexIdx = -1;
            for (size_t e = extraBase; e < extraVertSrc.size(); e++) {
              if (extraVertSrc[e] == dtri[k]) {
                newVertexIdx = extraVertDst[e];
                break;
              }
            }
            if (newVertexIdx == -1) {
              newVertexIdx = curIdx++;
              extraVertSrc.push_back(dtri[k]);
              extraVertDst.push_back(newVertexIdx);
            }
            dtri[k] = newVertexIdx - vbase + nv;
          }
        }
      }
      if (nv + (curIdx - vbase) > 255 || curIdx >= 0xffff) {
        /* detour stores detail tri vertex indices as bytes */
        printf("Converting navmesh: Error! Too many detail vertices in polygon %d\n", polyidx);
        MEM_SAFE_DELETE(allVerts);
        MEM_delete(verticesMap);
        MEM_SAFE_DELETE(dtrisFlags);
        MEM_SAFE_DELETE(polyFlags);
        MEM_SAFE_DELETE(polyAreas);
        MEM_SAFE_DELETE(polys);
        MEM_SAFE_DELETE(dmeshes);
        MEM_SAFE_DELETE(dtris);
        return false;
      }
      dmesh[0] = vbase - nverts;  // verts base
      dmesh[1] = curIdx - vbase;  // verts num
    }

    vertices = new float[nverts * 3];
    ndvertsuniq = curIdx - nverts;
    if (ndvertsuniq > 0) {
      dvertices = new float[ndvertsuniq * 3];
    }
    for (size_t e = 0; e < extraVertSrc.size(); e++) {
      memcpy(dvertices + 3 * (extraVertDst[e] - nverts),
             allVerts + 3 * extraVertSrc[e],
             3 * sizeof(float));
    }
    for (int vi = 0; vi < nAllVerts; vi++) {
      int newIdx = verticesMap[vi];
      if (newIdx != 0xffff) {
        if (newIdx < nverts) {
          // navigation mesh vertex
          memcpy(vertices + 3 * newIdx, allVerts + 3 * vi, 3 * sizeof(float));
        }
        else {
          // detailed mesh vertex
          memcpy(dvertices + 3 * (newIdx - nverts), allVerts + 3 * vi, 3 * sizeof(float));
        }
      }
    }

    MEM_SAFE_DELETE(allVerts);

    MEM_delete(verticesMap);
  }
  else {
    // create from RAS_MeshObject (detailed mesh is fake)
    RAS_MeshObject *meshobj = GetMesh(0);
    vertsPerPoly = 3;
    nverts = meshobj->m_sharedvertex_map.size();
    if (nverts >= 0xffff)
      return false;
    // calculate count of tris
    int nmeshpolys = meshobj->NumPolygons();
    npolys = nmeshpolys;
    for (int p = 0; p < nmeshpolys; p++) {
      int vertcount = meshobj->GetPolygon(p)->VertexCount();
      npolys += vertcount - 3;
    }

    // create verts
    vertices = new float[nverts * 3];
    float *vert = vertices;
    for (int vi = 0; vi < nverts; vi++) {
      const float *pos = !meshobj->m_sharedvertex_map[vi].empty() ?
                             meshobj->GetVertexLocation(vi) :
                             nullptr;
      if (pos)
        copy_v3_v3(vert, pos);
      else {
        memset(vert, 0, 3 * sizeof(float));  // vertex isn't in any poly, set dummy zero
                                             // coordinates
      }
      vert += 3;
    }

    // create tris
    polys = (unsigned short *)MEM_new_zeroed(sizeof(unsigned short) * 3 * 2 * npolys,
                                          "BuildVertIndArrays polys");
    memset(polys, 0xff, sizeof(unsigned short) * 3 * 2 * npolys);
    unsigned short *poly = polys;
    RAS_Polygon *raspoly;
    for (int p = 0; p < nmeshpolys; p++) {
      raspoly = meshobj->GetPolygon(p);
      for (int v = 0; v < raspoly->VertexCount() - 2; v++) {
        poly[0] = raspoly->GetVertexInfo(0).getOrigIndex();
        for (size_t i = 1; i < 3; i++) {
          poly[i] = raspoly->GetVertexInfo(v + i).getOrigIndex();
        }
        poly += 6;
      }
    }
    dmeshes = nullptr;
    dvertices = nullptr;
    ndvertsuniq = 0;
    dtris = nullptr;
    ndtris = npolys;
    dtrisFlags = nullptr;
  }

  return true;
}

bool KX_NavMeshObject::BuildNavMesh()
{
  /* the crowd, the path requests, the background tiles and the cost zones use the navmesh */
  ApplyTileJobs(true, true);
  FreeCrowd();
  m_pathRequests.clear();
  for (auto &item : m_costZones)
    m_filter.setAreaCost(item.second.area, 1.0f);
  m_costZones.clear();
  m_tileStore.clear();
  m_streaming = false;
  recast_tilecache_free(m_tileCache);
  m_tileCache = nullptr;
  m_obstacleOps = 0;
  m_obstacleRemovals.clear();
  if (m_navMesh) {
    delete m_navMesh;
    m_navMesh = nullptr;
  }
  /* free the query too: it references the navmesh we just deleted, and
   * leaving it would leak one query per rebuild() */
  if (m_navQuery) {
    delete m_navQuery;
    m_navQuery = nullptr;
  }

  /* navmesh data stored on the object: nothing to convert, the obstacles are cut again from
   * its layers */
  std::map<int, Obstacle> obstacles = m_obstacles;
  if (!m_tiled && LoadStoredNavMeshData()) {
    if (m_tileCache) {
      m_obstacles = obstacles;
      for (auto &item : m_obstacles) {
        item.second.ref = 0;
        QueueObstacle(item.first, item.second);
      }
      FlushTileCache(-1.0);
    }
    if (!m_filterAuthored) {
      readAuthoredFilter(GetBlenderObject(), m_filter);
      m_filterAuthored = true;
    }
    return true;
  }

  if (m_tiled) {
    /* runtime tiled navmesh (buildTiled): the off-mesh links are the wire edges of the
     * navmesh object mesh, built in the tiles by the tile cache */
    blender::Mesh *me = GetSourceMesh();
    if (me)
      readOffMeshLinks(me, m_links);
    else
      m_links.clear();
    if (!m_filterAuthored) {
      readAuthoredFilter(GetBlenderObject(), m_filter);
      m_filterAuthored = true;
    }
    return BuildTiledNavMesh();
  }

  if (GetMeshCount() == 0) {
    CM_Error("can't find mesh for navmesh object: " << m_name);
    return false;
  }

  float *vertices = nullptr, *dvertices = nullptr;
  unsigned short *polys = nullptr, *dtris = nullptr, *dmeshes = nullptr;
  int nverts = 0, npolys = 0, ndvertsuniq = 0, ndtris = 0;
  int vertsPerPoly = 0;
  unsigned char *dtrisFlags = nullptr;
  int *authoredFlags = nullptr;
  int *authoredAreas = nullptr;
  /* everything BuildVertIndArrays hands over, released on every exit */
  auto free_arrays = [&]() {
    delete[] vertices;
    delete[] dvertices;
    MEM_SAFE_DELETE(polys);
    MEM_SAFE_DELETE(dmeshes);
    MEM_SAFE_DELETE(dtris);
    MEM_SAFE_DELETE(dtrisFlags);
    MEM_SAFE_DELETE(authoredFlags);
    MEM_SAFE_DELETE(authoredAreas);
  };

  if (!BuildVertIndArrays(vertices,
                          nverts,
                          polys,
                          npolys,
                          dmeshes,
                          dvertices,
                          ndvertsuniq,
                          dtris,
                          ndtris,
                          vertsPerPoly,
                          dtrisFlags,
                          authoredFlags,
                          authoredAreas) ||
      vertsPerPoly < 3)
  {
    CM_Error("can't build navigation mesh data for object: " << m_name);
    free_arrays();
    return false;
  }

  if (!nverts || !npolys) {
    free_arrays();
    return false;
  }

  if (dmeshes == nullptr) {
    for (int i = 0; i < nverts; i++) {
      flipAxes(&vertices[i * 3]);
    }
    for (int i = 0; i < ndvertsuniq; i++) {
      flipAxes(&dvertices[i * 3]);
    }
  }

  if (!recast_buildMeshAdjacency(polys, npolys, nverts, vertsPerPoly)) {
    CM_FunctionError("unable to build mesh adjacency information.");
    free_arrays();
    return false;
  }

  float bmin[3], bmax[3];
  calcMeshBounds(vertices, nverts, bmin, bmax);
  /* Detour stores polygon vertices quantized on a cs grid with 16 bits per
   * axis: use the finest cell that still fits the mesh extent (the former
   * fixed 0.2 cell moved vertices up to 0.2 units and overflowed past
   * 13107 units), and round to the nearest cell instead of truncating. */
  const float extent = std::max({bmax[0] - bmin[0], bmax[1] - bmin[1], bmax[2] - bmin[2]});
  const float cs = std::max(extent / 65000.0f, 1e-4f);
  unsigned short *vertsi = new unsigned short[3 * nverts];
  const float ics = 1.f / cs;
  for (int i = 0; i < nverts; i++) {
    for (int k = 0; k < 3; k++) {
      const float q = (vertices[3 * i + k] - bmin[k]) * ics + 0.5f;
      vertsi[3 * i + k] = (unsigned short)std::min(q, 65535.0f);
    }
  }

  unsigned char *polyAreas = new unsigned char[npolys];
  unsigned short *polyFlags = new unsigned short[npolys];
  for (int i = 0; i < npolys; i++) {
    polyAreas[i] = authoredAreas ? (unsigned char)authoredAreas[i] : 0; /* walkable ground */
    polyFlags[i] = authoredFlags ? (unsigned short)authoredFlags[i] : 1; /* walk */
  }

  /* Convert the detail data to the layout expected by dtNavMeshCreateParams:
   * tris drop the adjacency components and each sub-mesh lists the polygon
   * vertices first, followed by its unique detail vertices. */
  unsigned int *detailMeshesNav = nullptr;
  float *detailVertsNav = nullptr;
  unsigned char *detailTrisNav = nullptr;
  int totalDverts = 0;
  if (dmeshes != nullptr) {
    detailTrisNav = new unsigned char[4 * ndtris];
    for (int i = 0; i < ndtris; i++) {
      detailTrisNav[4 * i + 0] = (unsigned char)dtris[6 * i + 0];
      detailTrisNav[4 * i + 1] = (unsigned char)dtris[6 * i + 1];
      detailTrisNav[4 * i + 2] = (unsigned char)dtris[6 * i + 2];
      detailTrisNav[4 * i + 3] = dtrisFlags[i];
    }
    for (int i = 0; i < npolys; i++) {
      const unsigned short *poly = &polys[i * vertsPerPoly * 2];
      totalDverts += polyNumVerts(poly, vertsPerPoly) + dmeshes[4 * i + 1];
    }
    detailVertsNav = new float[3 * totalDverts];
    detailMeshesNav = new unsigned int[4 * npolys];
    int base = 0;
    for (int i = 0; i < npolys; i++) {
      const unsigned short *poly = &polys[i * vertsPerPoly * 2];
      const int nv = polyNumVerts(poly, vertsPerPoly);
      for (int j = 0; j < nv; j++) {
        memcpy(&detailVertsNav[3 * (base + j)], &vertices[3 * poly[j]], sizeof(float) * 3);
      }
      if (dmeshes[4 * i + 1] > 0) {
        memcpy(&detailVertsNav[3 * (base + nv)],
               &dvertices[3 * dmeshes[4 * i + 0]],
               sizeof(float) * 3 * dmeshes[4 * i + 1]);
      }
      detailMeshesNav[4 * i + 0] = base;
      detailMeshesNav[4 * i + 1] = nv + dmeshes[4 * i + 1];
      detailMeshesNav[4 * i + 2] = dmeshes[4 * i + 2];
      detailMeshesNav[4 * i + 3] = dmeshes[4 * i + 3];
      base += nv + dmeshes[4 * i + 1];
    }
  }

  dtNavMeshCreateParams params;
  memset(&params, 0, sizeof(params));
  params.verts = vertsi;
  params.vertCount = nverts;
  params.polys = polys;
  params.polyAreas = polyAreas;
  params.polyFlags = polyFlags;
  params.polyCount = npolys;
  params.nvp = vertsPerPoly;
  params.detailMeshes = detailMeshesNav;
  params.detailVerts = detailVertsNav;
  params.detailVertsCount = totalDverts;
  params.detailTris = detailTrisNav;
  params.detailTriCount = detailTrisNav ? ndtris : 0;
  dtVcopy(params.bmin, bmin);
  dtVcopy(params.bmax, bmax);
  params.cs = cs;
  params.ch = cs;
  params.walkableHeight = 2.0f;
  /* the any angle search limits its raycasts to 50 agent radii */
  params.walkableRadius = GetDefaultBuildSettings().agentRadius / GetWorldScale();
  params.walkableClimb = 1.0f;
  params.buildBvTree = true;

  /* the default filter starts from the authored one (once: rebuild() keeps
   * the costs and flags set at runtime) */
  if (!m_filterAuthored) {
    readAuthoredFilter(GetBlenderObject(), m_filter);
    m_filterAuthored = true;
  }

  /* off-mesh links, in detour space */
  readOffMeshLinks(GetSourceMesh(), m_links);
  const int nlinks = (int)m_links.size();
  std::vector<float> linkVerts(6 * nlinks), linkRad(nlinks);
  std::vector<unsigned short> linkFlags(nlinks);
  std::vector<unsigned char> linkAreas(nlinks), linkDir(nlinks);
  std::vector<unsigned int> linkIds(nlinks);
  for (int i = 0; i < nlinks; i++) {
    const OffMeshLink &link = m_links[i];
    link.start.getValue(&linkVerts[6 * i]);
    link.end.getValue(&linkVerts[6 * i + 3]);
    flipAxes(&linkVerts[6 * i]);
    flipAxes(&linkVerts[6 * i + 3]);
    linkRad[i] = link.radius;
    linkFlags[i] = link.flags;
    linkAreas[i] = link.area;
    linkDir[i] = link.bidirectional ? DT_OFFMESH_CON_BIDIR : 0;
    linkIds[i] = (unsigned int)i;
  }
  if (nlinks > 0) {
    params.offMeshConVerts = linkVerts.data();
    params.offMeshConRad = linkRad.data();
    params.offMeshConFlags = linkFlags.data();
    params.offMeshConAreas = linkAreas.data();
    params.offMeshConDir = linkDir.data();
    params.offMeshConUserID = linkIds.data();
    params.offMeshConCount = nlinks;
  }

  bool ok = false;
  unsigned char *navData = nullptr;
  int navDataSize = 0;
  if (dtCreateNavMeshData(&params, &navData, &navDataSize)) {
    m_navMesh = new dtNavMesh;
    ok = dtStatusSucceed(m_navMesh->init(navData, navDataSize, DT_TILE_FREE_DATA));
    if (!ok) {
      delete m_navMesh;
      m_navMesh = nullptr;
      dtFree(navData);
    }
  }
  if (ok) {
    m_navQuery = new dtNavMeshQuery;
    /* enough A* nodes to search the whole mesh (detour caps it at 65535) */
    const int maxNodes = std::min(std::max(2048, npolys * 2), 65535);
    ok = dtStatusSucceed(m_navQuery->init(m_navMesh, maxNodes));
    if (!ok) {
      delete m_navQuery;
      m_navQuery = nullptr;
    }
  }
  if (!ok) {
    CM_FunctionError("unable to create detour navigation mesh");
  }
  else {
    /* poly reference of each created link (links out of the tile are skipped) */
    const dtNavMesh *navmesh = m_navMesh;
    const dtMeshTile *tile = navmesh->getTile(0);
    const dtPolyRef base = navmesh->getPolyRefBase(tile);
    for (int k = 0; k < tile->header->offMeshConCount; k++) {
      const dtOffMeshConnection &con = tile->offMeshCons[k];
      if (con.userId < m_links.size()) {
        m_links[con.userId].ref = base | (dtPolyRef)con.poly;
      }
    }
    for (int i = 0; i < nlinks; i++) {
      if (!IsOffMeshLinkConnected(i)) {
        CM_Warning("navmesh " << m_name << ": off-mesh link " << i
                              << " has an endpoint away from the navmesh");
      }
    }
  }

  delete[] vertsi;
  delete[] polyAreas;
  delete[] polyFlags;
  delete[] detailMeshesNav;
  delete[] detailVertsNav;
  delete[] detailTrisNav;
  free_arrays();

  return ok;
}

dtNavMesh *KX_NavMeshObject::GetNavMesh()
{
  return m_navMesh;
}

dtNavMeshQuery *KX_NavMeshObject::GetNavQuery()
{
  return m_navQuery;
}

dtQueryFilter *KX_NavMeshObject::GetFilter()
{
  return &m_filter;
}

float KX_NavMeshObject::GetWorldScale()
{
  const MT_Vector3 &scaling = NodeGetWorldScaling();
  return (fabsf(scaling[0]) + fabsf(scaling[1]) + fabsf(scaling[2])) / 3.f;
}

void KX_NavMeshObject::WorldToDetour(const MT_Vector3 &wpos, float *dpos)
{
  MT_Vector3 local = TransformToLocalCoords(wpos);
  local.getValue(dpos);
  std::swap(dpos[1], dpos[2]);
}

MT_Vector3 KX_NavMeshObject::DetourToWorld(const float *dpos)
{
  const float lpos[3] = {dpos[0], dpos[2], dpos[1]};
  return TransformToWorldCoords(MT_Vector3(lpos));
}

MT_Vector3 KX_NavMeshObject::DetourDirToWorld(const float *ddir)
{
  MT_Matrix3x3 orientation = NodeGetWorldOrientation();
  const MT_Vector3 &scaling = NodeGetWorldScaling();
  orientation.scale(scaling[0], scaling[1], scaling[2]);
  const MT_Vector3 dir(ddir[0], ddir[2], ddir[1]);
  return (orientation * dir).safe_normalized();
}

/* ------------------------------------------------------------------------
 * Detour crowd: one crowd per navmesh, created with its first agent. Steering
 * actuators in crowd mode register their object as an agent; the first one
 * updated in a logic frame steps the simulation for all of them. */


MT_Vector3 KX_NavMeshObject::DetourVecToWorld(const float *dvec)
{
  MT_Matrix3x3 orientation = NodeGetWorldOrientation();
  const MT_Vector3 &scaling = NodeGetWorldScaling();
  orientation.scale(scaling[0], scaling[1], scaling[2]);
  return orientation * MT_Vector3(dvec[0], dvec[2], dvec[1]);
}

int KX_NavMeshObject::FindNearestOffMeshLink(const float *dpos) const
{
  int best = -1;
  float bestDist = FLT_MAX;
  for (int i = 0; i < (int)m_links.size(); i++) {
    float a[3], b[3], t;
    m_links[i].start.getValue(a);
    m_links[i].end.getValue(b);
    flipAxes(a);
    flipAxes(b);
    const float d = dtDistancePtSegSqr2D(dpos, a, b, t);
    if (d < bestDist) {
      bestDist = d;
      best = i;
    }
  }
  return best;
}

void KX_NavMeshObject::FreeCrowd()
{
  if (m_crowd) {
    dtFreeCrowd(m_crowd);
    m_crowd = nullptr;
  }
  m_crowdAgents.clear();
  m_crowdFilters.clear();
  m_crowdTime = -1.0;
  /* actuators holding an agent of the former crowd register again */
  m_crowdGeneration++;
}

bool KX_NavMeshObject::EnsureCrowd(float radius)
{
  if (!m_navMesh)
    return false;
  if (m_crowd && radius <= m_crowdMaxRadius)
    return true;
  /* a larger agent needs a new crowd: the others register again */
  FreeCrowd();
  m_crowdMaxRadius = std::max(radius, 1.0f);
  m_crowd = dtAllocCrowd();
  if (!m_crowd || !m_crowd->init(m_crowdMaxAgents, m_crowdMaxRadius, m_navMesh)) {
    CM_Error("navmesh " << m_name << ": unable to create the detour crowd");
    FreeCrowd();
    return false;
  }
  m_crowdAgents.assign(m_crowdMaxAgents, CrowdAgent());
  /* obstacle avoidance qualities, as in the recast demo (agents use the last) */
  dtObstacleAvoidanceParams params;
  memcpy(&params, m_crowd->getObstacleAvoidanceParams(0), sizeof(params));
  const unsigned char qualities[4][3] = {{5, 2, 1}, {5, 2, 2}, {7, 2, 3}, {7, 3, 3}};
  for (int i = 0; i < 4; i++) {
    params.velBias = 0.5f;
    params.adaptiveDivs = qualities[i][0];
    params.adaptiveRings = qualities[i][1];
    params.adaptiveDepth = qualities[i][2];
    m_crowd->setObstacleAvoidanceParams(i, &params);
  }
  /* filter 0 is the navmesh filter */
  m_crowdFilters.push_back(std::make_pair(-1, -1));
  return true;
}

int KX_NavMeshObject::GetCrowdFilter(int includeFlags, int excludeFlags)
{
  if (!m_crowd || (includeFlags <= 0 && excludeFlags <= 0))
    return 0;
  for (size_t i = 1; i < m_crowdFilters.size(); i++) {
    if (m_crowdFilters[i].first == includeFlags && m_crowdFilters[i].second == excludeFlags)
      return (int)i;
  }
  if ((int)m_crowdFilters.size() >= DT_CROWD_MAX_QUERY_FILTER_TYPE) {
    CM_Warning("navmesh " << m_name << ": too many crowd filters, using the navmesh filter");
    return 0;
  }
  m_crowdFilters.push_back(std::make_pair(includeFlags, excludeFlags));
  RefreshCrowdFilters();
  return (int)m_crowdFilters.size() - 1;
}

bool KX_NavMeshObject::HasAreaCosts() const
{
  for (int i = 0; i < DT_MAX_AREAS; i++) {
    if (m_filter.getAreaCost(i) != 1.0f)
      return true;
  }
  return false;
}

void KX_NavMeshObject::RefreshCrowdFilters()
{
  /* the crowd filters follow the navmesh filter (area costs, flags) */
  for (size_t i = 0; i < m_crowdFilters.size(); i++) {
    dtQueryFilter *filter = m_crowd->getEditableFilter((int)i);
    *filter = m_filter;
    if (m_crowdFilters[i].first > 0)
      filter->setIncludeFlags((unsigned short)m_crowdFilters[i].first);
    if (m_crowdFilters[i].second > 0)
      filter->setExcludeFlags((unsigned short)m_crowdFilters[i].second);
  }
}

int KX_NavMeshObject::AddCrowdAgent(KX_GameObject *obj,
                                    const dtCrowdAgentParams &params,
                                    float heightOffset)
{
  if (!EnsureCrowd(params.radius))
    return -1;
  float dpos[3];
  WorldToDetour(obj->NodeGetWorldPosition() - MT_Vector3(0.0f, 0.0f, heightOffset), dpos);
  const int idx = m_crowd->addAgent(dpos, &params);
  if (idx < 0) {
    CM_Warning("navmesh " << m_name << ": crowd full or agent " << obj->GetName()
                          << " away from the navmesh");
    return -1;
  }
  m_crowdAgents[idx].object = obj;
  m_crowdAgents[idx].heightOffset = heightOffset;
  return idx;
}

void KX_NavMeshObject::RemoveCrowdAgent(int idx, unsigned int generation)
{
  if (!m_crowd || generation != m_crowdGeneration || idx < 0 || idx >= m_crowd->getAgentCount())
    return;
  m_crowd->removeAgent(idx);
  m_crowdAgents[idx] = CrowdAgent();
}

void KX_NavMeshObject::UpdateCrowd(double time)
{
  if (!m_crowd || time == m_crowdTime)
    return;
  const double dt = m_crowdTime < 0.0 ? 0.0 : time - m_crowdTime;
  m_crowdTime = time;
  if (dt <= 0.0)
    return;

  ExpireCostZones();
  RefreshCrowdFilters();
  /* objects moved by something else than the crowd (physics, scripts) */
  for (int i = 0; i < m_crowd->getAgentCount(); i++) {
    const CrowdAgent &info = m_crowdAgents[i];
    if (!info.object)
      continue;
    dtCrowdAgent *ag = m_crowd->getEditableAgent(i);
    if (!ag || !ag->active || ag->state == DT_CROWDAGENT_STATE_OFFMESH)
      continue;
    float dpos[3];
    WorldToDetour(info.object->NodeGetWorldPosition() - MT_Vector3(0.0f, 0.0f, info.heightOffset),
                  dpos);
    const float moved = dtVdist2DSqr(dpos, ag->npos);
    if (moved < 1e-8f)
      continue;
    if (moved > dtSqr(ag->params.radius * 4.0f)) {
      /* teleported: restart its corridor where it is now */
      dtPolyRef ref = 0;
      float nearest[3];
      nearestPoly(m_crowd->getNavMeshQuery(), 
          dpos, m_crowd->getQueryHalfExtents(), m_crowd->getFilter(ag->params.queryFilterType), &ref, nearest);
      if (!ref)
        continue;
      ag->corridor.reset(ref, nearest);
      dtVcopy(ag->npos, nearest);
      if (ag->targetState == DT_CROWDAGENT_TARGET_VALID) {
        const dtPolyRef targetRef = ag->targetRef;
        float targetPos[3];
        dtVcopy(targetPos, ag->targetPos);
        m_crowd->requestMoveTarget(i, targetRef, targetPos);
      }
    }
    else {
      dpos[1] = ag->npos[1];
      dtVcopy(ag->npos, dpos);
    }
  }
  m_crowd->update((float)std::min(dt, 0.1), nullptr);
}

bool KX_NavMeshObject::RequestCrowdTarget(int idx, unsigned int generation, const MT_Vector3 &target)
{
  if (!m_crowd || generation != m_crowdGeneration)
    return false;
  const dtCrowdAgent *ag = m_crowd->getAgent(idx);
  if (!ag || !ag->active)
    return false;
  float dpos[3], nearest[3];
  WorldToDetour(target, dpos);
  dtPolyRef ref = 0;
  /* targets above the navmesh (centers of objects) are found too */
  const float ext[3] = {m_crowd->getQueryHalfExtents()[0], polyPickExt[1], m_crowd->getQueryHalfExtents()[2]};
  nearestPoly(m_crowd->getNavMeshQuery(), 
      dpos, ext, m_crowd->getFilter(ag->params.queryFilterType), &ref, nearest);
  if (!ref)
    return false;
  return m_crowd->requestMoveTarget(idx, ref, nearest);
}

bool KX_NavMeshObject::RequestCrowdVelocity(int idx, unsigned int generation, const MT_Vector3 &velocity)
{
  if (!m_crowd || generation != m_crowdGeneration)
    return false;
  const dtCrowdAgent *ag = m_crowd->getAgent(idx);
  if (!ag || !ag->active)
    return false;
  float dvel[3];
  WorldVecToDetour(velocity, dvel);
  return m_crowd->requestMoveVelocity(idx, dvel);
}

/* ------------------------------------------------------------------------
 * Tiled navmesh built at runtime from game objects (buildTiled()): every tile
 * is baked by recast in the engine, tiles under moved geometry can be baked
 * again (rebuildTiles()) while agents keep using the rest of the navmesh. */

KX_NavMeshBuildSettings KX_NavMeshObject::GetDefaultBuildSettings()
{
  KX_NavMeshBuildSettings s;
  blender::Scene *scene = GetScene() ? GetScene()->GetBlenderScene() : nullptr;
  if (scene) {
    const blender::RecastData &rd = scene->gm.recastData;
    s.cellSize = rd.cellsize;
    s.cellHeight = rd.cellheight;
    s.agentHeight = rd.agentheight;
    s.agentRadius = rd.agentradius;
    s.agentClimb = rd.agentmaxclimb;
    s.maxSlope = rd.agentmaxslope * 180.0f / float(M_PI);
    s.regionMinSize = rd.regionminsize;
    s.regionMergeSize = rd.regionmergesize;
    s.edgeMaxLen = rd.edgemaxlen;
    s.edgeMaxError = rd.edgemaxerror;
    s.vertsPerPoly = rd.vertsperpoly;
    s.detailSampleDist = rd.detailsampledist;
    s.detailSampleMaxError = rd.detailsamplemaxerror;
    s.filterLowHanging = !(rd.filterflag & RECAST_FILTER_SKIP_LOW_HANGING);
    s.filterLedges = !(rd.filterflag & RECAST_FILTER_SKIP_LEDGES);
    s.filterLowHeight = !(rd.filterflag & RECAST_FILTER_SKIP_LOW_HEIGHT);
  }
  return s;
}

float KX_NavMeshObject::GetAgentRadius()
{
  using namespace blender;
  float radius = GetDefaultBuildSettings().agentRadius;
  if (m_tiled) {
    radius = m_tileSettings.agentRadius;
  }
  else if (Object *ob = GetBlenderObject()) {
    /* stored by the bake */
    IDProperty *prop = ob->id.properties ?
                           IDP_GetPropertyFromGroup_null(ob->id.properties, "recast_agent_radius") :
                           nullptr;
    if (prop && prop->type == IDP_DOUBLE)
      radius = (float)IDP_double_get(prop);
    else if (prop && prop->type == IDP_FLOAT)
      radius = IDP_float_get(prop);
  }
  return radius * GetWorldScale();
}

std::string KX_NavMeshObject::GetNavMeshGroup()
{
  using namespace blender;
  Object *ob = GetBlenderObject();
  IDProperty *prop = (ob && ob->id.properties) ?
                         IDP_GetPropertyFromGroup_null(ob->id.properties, "recast_navmesh_group") :
                         nullptr;
  if (prop && prop->type == IDP_STRING && prop->subtype != IDP_STRING_SUB_BYTE)
    return IDP_string_get(prop);
  return "";
}

bool KX_NavMeshObject::CollectTileGeometry(KX_NavMeshGeometry &geom)
{
  using namespace blender;
  geom.verts.clear();
  geom.tris.clear();
  geom.volumes.clear();
  EXP_ListValue<KX_GameObject> *objects = GetScene()->GetObjectList();
  for (KX_GameObject *gameobj : objects) {
    if (gameobj == this) {
      continue;
    }
    Object *ob = gameobj->GetBlenderObject();
    if (!ob || ob->type != OB_MESH) {
      continue;
    }
    /* area volumes of the scene (recast_area_volume property): not geometry */
    IDProperty *volumeProp = ob->id.properties ?
                                 IDP_GetPropertyFromGroup_null(ob->id.properties, "recast_area_volume") :
                                 nullptr;
    const bool isVolume = volumeProp && volumeProp->type == IDP_INT;
    if (!isVolume && std::find(m_tileSources.begin(), m_tileSources.end(), gameobj->GetName()) ==
                         m_tileSources.end())
    {
      continue;
    }
    bContext *C = KX_GetActiveEngine()->GetContext();
    Depsgraph *depsgraph = CTX_data_depsgraph_on_load(C);
    Object *ob_eval = DEG_get_evaluated(depsgraph, ob);
    const Mesh *me = (const Mesh *)ob_eval->data;
    const Span<float3> positions = me->vert_positions();
    const Span<int3> corner_tris = me->corner_tris();
    const Span<int> corner_verts = me->corner_verts();

    /* game object world transform (not the blender one) to detour space */
    MT_Matrix3x3 orientation = gameobj->NodeGetWorldOrientation();
    const MT_Vector3 &scaling = gameobj->NodeGetWorldScaling();
    orientation.scale(scaling[0], scaling[1], scaling[2]);
    const MT_Transform world(gameobj->NodeGetWorldPosition(), orientation);
    if (isVolume) {
      std::vector<float> points;
      for (const float3 &co : positions) {
        float dpos[3];
        WorldToDetour(world(MT_Vector3(co.x, co.y, co.z)), dpos);
        points.insert(points.end(), dpos, dpos + 3);
      }
      RecastTileVolume vol;
      if (recast_tiles_make_volume(points, IDP_int_get(volumeProp), m_tileSettings.agentRadius, vol))
        geom.volumes.push_back(std::move(vol));
      continue;
    }
    const int base = int(geom.verts.size() / 3);
    for (const float3 &co : positions) {
      float dpos[3];
      WorldToDetour(world(MT_Vector3(co.x, co.y, co.z)), dpos);
      geom.verts.insert(geom.verts.end(), dpos, dpos + 3);
    }
    for (const int3 &tri : corner_tris) {
      /* y/z swap flips the winding */
      geom.tris.push_back(base + corner_verts[tri[0]]);
      geom.tris.push_back(base + corner_verts[tri[2]]);
      geom.tris.push_back(base + corner_verts[tri[1]]);
    }
  }
  geom.ComputeBounds();
  geom.BuildIndex(m_tileSettings.tileSize * m_tileSettings.cellSize);
  return !geom.tris.empty();
}

/* ------------------------------------------------------------------------
 * Tiled navmeshes keep their tiles in a DetourTileCache: the geometry is rasterized into
 * heightfield layers once, the obstacles are cut from the layers and the navmesh tiles built
 * again from them (no rasterization). */

int KX_NavMeshObject::BuildTiles(const KX_NavMeshGeometry &geom, int x0, int y0, int x1, int y1)
{
  x0 = std::max(x0, 0);
  y0 = std::max(y0, 0);
  x1 = std::min(x1, m_tilesX - 1);
  y1 = std::min(y1, m_tilesY - 1);
  if (!m_navMesh || !m_tileCache || x1 < x0 || y1 < y0)
    return 0;
  const float tileWorld = m_tileSettings.tileSize * m_tileSettings.cellSize;
  if (m_asyncRebuild && GetTileCount() > 0) {
    /* rasterize the layers in a worker thread from copies, swap them in at the end of a
     * logic frame (the old tiles stay until then) */
    auto geomCopy = std::make_shared<KX_NavMeshGeometry>(geom);
    const KX_NavMeshBuildSettings settings = m_tileSettings;
    std::array<float, 3> origin = {m_tileOrigin[0], m_tileOrigin[1], m_tileOrigin[2]};
    m_tileJobs.push_back(std::async(std::launch::async, [=]() {
      std::vector<TileResult> results;
      for (int ty = y0; ty <= y1; ty++) {
        for (int tx = x0; tx <= x1; tx++) {
          const float tmin[3] = {origin[0] + tx * tileWorld, origin[1], origin[2] + ty * tileWorld};
          const float tmax[3] = {
              origin[0] + (tx + 1) * tileWorld, origin[1], origin[2] + (ty + 1) * tileWorld};
          TileResult r;
          r.tx = tx;
          r.ty = ty;
          recast_tiles_build_layers(*geomCopy, settings, tx, ty, tmin, tmax, r.layers);
          results.push_back(std::move(r));
        }
      }
      return results;
    }));
    const int count = (x1 - x0 + 1) * (y1 - y0 + 1);
    m_pendingTiles += count;
    PendingNavMeshes().insert(this);
    return count;
  }
  int built = 0;
  std::vector<std::vector<unsigned char>> layers;
  for (int ty = y0; ty <= y1; ty++) {
    for (int tx = x0; tx <= x1; tx++) {
      const float tmin[3] = {m_tileOrigin[0] + tx * tileWorld, m_tileOrigin[1], m_tileOrigin[2] + ty * tileWorld};
      const float tmax[3] = {
          m_tileOrigin[0] + (tx + 1) * tileWorld, m_tileOrigin[1], m_tileOrigin[2] + (ty + 1) * tileWorld};
      recast_tiles_build_layers(geom, m_tileSettings, tx, ty, tmin, tmax, layers);
      if (recast_tilecache_set_tile(m_tileCache, m_navMesh, tx, ty, layers) > 0)
        built++;
    }
  }
  /* the obstacles over the new layers cut them again */
  ReaddObstacles(x0, y0, x1, y1);
  FlushTileCache(-1.0);
  return built;
}

std::set<KX_NavMeshObject *> &KX_NavMeshObject::PendingNavMeshes()
{
  static std::set<KX_NavMeshObject *> pending;
  return pending;
}

void KX_NavMeshObject::ApplyTileJobs(bool wait, bool discard)
{
  /* in submission order: a later job on the same tile must win */
  bool changed = false;
  while (!m_tileJobs.empty()) {
    std::future<std::vector<TileResult>> &job = m_tileJobs.front();
    if (!wait && job.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
      break;
    std::vector<TileResult> results = job.get();
    m_tileJobs.pop_front();
    int x0 = INT_MAX, y0 = INT_MAX, x1 = INT_MIN, y1 = INT_MIN;
    for (TileResult &r : results) {
      m_pendingTiles--;
      if (discard || !m_navMesh || !m_tileCache)
        continue;
      recast_tilecache_set_tile(m_tileCache, m_navMesh, r.tx, r.ty, r.layers);
      x0 = std::min(x0, r.tx);
      y0 = std::min(y0, r.ty);
      x1 = std::max(x1, r.tx);
      y1 = std::max(y1, r.ty);
      changed = true;
    }
    if (x0 <= x1)
      ReaddObstacles(x0, y0, x1, y1);
  }
  if (m_tileJobs.empty())
    m_pendingTiles = 0;

  /* obstacle changes: a few tiles per frame, all of them when waiting */
  if (m_tileCache && ObstacleWork() > 0 && !discard) {
    FlushTileCache(wait || !m_asyncRebuild ? -1.0 : 1.0);
    changed = true;
  }
  if (changed && m_streaming)
    SyncStreamedTiles();
  if (changed)
    RefreshLinkRefs();
  if (m_tileJobs.empty() && (ObstacleWork() == 0 || discard))
    PendingNavMeshes().erase(this);
}

std::set<KX_NavMeshObject *> &KX_NavMeshObject::TileCacheNavMeshes()
{
  static std::set<KX_NavMeshObject *> navmeshes;
  return navmeshes;
}

void KX_NavMeshObject::UpdateObjectObstacles(KX_Scene *scene)
{
  const std::set<KX_NavMeshObject *> navmeshes = TileCacheNavMeshes();
  for (KX_NavMeshObject *nav : navmeshes) {
    if (nav->GetScene() == scene && nav->m_tileCache)
      nav->SyncObjectObstacles();
  }
}

/* a property defined in python (bpy.props): in the ID system properties */
static IDProperty *navmesh_python_prop(blender::ID *id, const char *name)
{
  IDProperty *prop = id->system_properties ? IDP_GetPropertyFromGroup_null(id->system_properties, name) :
                                             nullptr;
  if (!prop && id->properties)
    prop = IDP_GetPropertyFromGroup_null(id->properties, name);
  return prop;
}

static int navmesh_obstacle_shape(KX_GameObject *gameobj)
{
  blender::Object *ob = gameobj->GetBlenderObject();
  if (!ob || ob->type != blender::OB_MESH)
    return 0;
  IDProperty *prop = navmesh_python_prop(&ob->id, "navmesh_obstacle");
  return (prop && prop->type == IDP_INT) ? IDP_int_get(prop) : 0;
}

bool KX_NavMeshObject::ObjectObstacleShape(KX_GameObject *gameobj, int shape, Obstacle &ob)
{
  using namespace blender;
  bContext *C = KX_GetActiveEngine()->GetContext();
  Depsgraph *depsgraph = CTX_data_depsgraph_on_load(C);
  Object *ob_eval = DEG_get_evaluated(depsgraph, gameobj->GetBlenderObject());
  const std::optional<Bounds<float3>> bounds = ((const Mesh *)ob_eval->data)->bounds_min_max();
  if (!bounds)
    return false;
  const MT_Vector3 &scale = gameobj->NodeGetWorldScaling();
  const MT_Matrix3x3 &rot = gameobj->NodeGetWorldOrientation();
  const float3 c = (bounds->min + bounds->max) * 0.5f;
  const float3 half = (bounds->max - bounds->min) * 0.5f;
  const MT_Vector3 local(c.x * scale[0], c.y * scale[1], bounds->min.z * scale[2]);
  ob.position = gameobj->NodeGetWorldPosition() + rot * local;
  ob.height = std::max(float(2.0f * half.z * fabsf(scale[2])), 0.1f);
  ob.angle = atan2f(rot[1][0], rot[0][0]);
  ob.box = shape == 2;
  ob.halfExtents = MT_Vector3(half.x * fabsf(scale[0]), half.y * fabsf(scale[1]), half.z * fabsf(scale[2]));
  ob.radius = std::max(ob.halfExtents[0], ob.halfExtents[1]);
  ob.ref = 0;
  return ob.radius > 0.0f;
}

/* the obstacles follow their objects: added, moved (over half a cell or 2 degrees) or removed */
void KX_NavMeshObject::SyncObjectObstacles()
{
  for (auto &item : m_objectObstacles)
    item.second.seen = false;
  const float moveTolerance = 0.5f * m_tileCache->getParams()->cs * GetWorldScale();
  for (KX_GameObject *gameobj : GetScene()->GetObjectList()) {
    const int shape = navmesh_obstacle_shape(gameobj);
    if (shape != 1 && shape != 2)
      continue;
    auto it = m_objectObstacles.find(gameobj);
    Obstacle ob;
    if (!ObjectObstacleShape(gameobj, shape, ob))
      continue;
    if (it == m_objectObstacles.end()) {
      const int id = AddObstacle(ob);
      if (id >= 0)
        m_objectObstacles[gameobj] = {id, ob.position, ob.angle, true};
      continue;
    }
    ObjectObstacle &oo = it->second;
    oo.seen = true;
    const float turn = fabsf(std::remainder(ob.angle - oo.angle, float(M_PI)));
    if ((ob.position - oo.position).length() > moveTolerance || (ob.box && turn > 0.035f)) {
      MoveObstacle(oo.id, ob.position, ob.angle);
      oo.position = ob.position;
      oo.angle = ob.angle;
    }
  }
  for (auto it = m_objectObstacles.begin(); it != m_objectObstacles.end();) {
    if (!it->second.seen) {
      RemoveObstacle(it->second.id);
      it = m_objectObstacles.erase(it);
    }
    else {
      ++it;
    }
  }
}

void KX_NavMeshObject::UpdateTileJobs()
{
  const std::set<KX_NavMeshObject *> pending = PendingNavMeshes();
  for (KX_NavMeshObject *nav : pending)
    nav->ApplyTileJobs(false, false);
}

/* a few requests at a time: dtTileCache drops the tiles of the requests over its 64 tile
 * update list */
static const int TILE_CACHE_MAX_OPS = 6;

int KX_NavMeshObject::ObstacleWork() const
{
  return m_obstacleOps + int(m_obstacleRemovals.size() + m_obstacleQueue.size());
}

void KX_NavMeshObject::FlushTileCache(double budgetMs)
{
  if (!m_tileCache || !m_navMesh)
    return;
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 1000000; i++) {
    if (m_obstacleOps == 0) {
      /* the tile cache is done: its next requests, removals first (their slots are reused) */
      int n = 0;
      while (!m_obstacleRemovals.empty() && n < TILE_CACHE_MAX_OPS) {
        if (dtStatusSucceed(m_tileCache->removeObstacle(m_obstacleRemovals.front())))
          m_obstacleOps++;
        m_obstacleRemovals.pop_front();
        n++;
      }
      while (!m_obstacleQueue.empty() && n < TILE_CACHE_MAX_OPS) {
        const int id = *m_obstacleQueue.begin();
        auto it = m_obstacles.find(id);
        if (it != m_obstacles.end() && it->second.ref == 0 && !TileCacheAdd(it->second)) {
          if (m_obstacleOps > 0)
            break; /* no free obstacle slot until the removals are done */
          CM_Warning("navmesh " << m_name << ": too many obstacles, " << RECAST_TILE_MAX_OBSTACLES << " at most");
        }
        m_obstacleQueue.erase(m_obstacleQueue.begin());
        n++;
      }
      if (m_obstacleOps == 0)
        break;
    }
    /* each update builds one tile layer */
    bool upToDate = false;
    m_tileCache->update(0.0f, m_navMesh, &upToDate);
    if (upToDate)
      m_obstacleOps = 0;
    if (budgetMs >= 0.0 &&
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() > budgetMs)
    {
      break;
    }
  }
  if (m_streaming)
    SyncStreamedTiles();
  RefreshLinkRefs();
}

/* off-mesh links in detour space, for the tile cache and the navmesh data */
std::vector<RecastTileLink> KX_NavMeshObject::DetourLinks() const
{
  std::vector<RecastTileLink> links;
  for (size_t i = 0; i < m_links.size(); i++) {
    const OffMeshLink &link = m_links[i];
    RecastTileLink tl;
    memset(&tl, 0, sizeof(tl));
    tl.start[0] = link.start[0];
    tl.start[1] = link.start[2];
    tl.start[2] = link.start[1];
    tl.end[0] = link.end[0];
    tl.end[1] = link.end[2];
    tl.end[2] = link.end[1];
    tl.radius = link.radius;
    tl.arc = link.arc;
    tl.speed = link.speed;
    tl.userId = (unsigned int)i;
    tl.flags = link.flags;
    tl.area = link.area;
    tl.bidirectional = link.bidirectional ? 1 : 0;
    links.push_back(tl);
  }
  return links;
}

/* the polygon of each link in the current tiles (tiles are built again, streamed...) */
void KX_NavMeshObject::RefreshLinkRefs()
{
  for (OffMeshLink &link : m_links)
    link.ref = 0;
  if (!m_navMesh || m_links.empty())
    return;
  const dtNavMesh *navmesh = m_navMesh;
  for (int i = 0; i < navmesh->getMaxTiles(); i++) {
    const dtMeshTile *tile = navmesh->getTile(i);
    if (!tile || !tile->header)
      continue;
    const dtPolyRef base = navmesh->getPolyRefBase(tile);
    for (int k = 0; k < tile->header->offMeshConCount; k++) {
      const dtOffMeshConnection &con = tile->offMeshCons[k];
      if (con.userId < m_links.size())
        m_links[con.userId].ref = base | (dtPolyRef)con.poly;
    }
  }
}

bool KX_NavMeshObject::TileCacheAdd(Obstacle &ob)
{
  ob.ref = 0;
  if (!m_tileCache)
    return false;
  /* grown by the agent radius: the layers are eroded before the obstacles are cut */
  const dtTileCacheParams *params = m_tileCache->getParams();
  const float grow = params->walkableRadius;
  const float scale = GetWorldScale();
  float bottom[3], top[3];
  WorldToDetour(ob.position, bottom);
  WorldToDetour(ob.position + MT_Vector3(0.0f, 0.0f, ob.height), top);
  /* dtMarkBoxArea and dtMarkCylinderArea test the cell corners: half a cell back tests their
   * centers */
  const float cs = params->cs;
  dtStatus status;
  if (ob.box) {
    /* footprint corners in detour space give the size and the rotation around y */
    const float c = cosf(ob.angle), sn = sinf(ob.angle);
    const float sx[4] = {-1, 1, 1, -1}, sy[4] = {-1, -1, 1, 1};
    float corners[4][3];
    for (int k = 0; k < 4; k++) {
      const float lx = sx[k] * ob.halfExtents[0], ly = sy[k] * ob.halfExtents[1];
      WorldToDetour(ob.position + MT_Vector3(lx * c - ly * sn, lx * sn + ly * c, 0.0f), corners[k]);
    }
    const float ux = corners[1][0] - corners[0][0], uz = corners[1][2] - corners[0][2];
    const float vx = corners[3][0] - corners[0][0], vz = corners[3][2] - corners[0][2];
    const float center[3] = {(corners[0][0] + corners[2][0]) * 0.5f - 0.5f * cs,
                             (bottom[1] + top[1]) * 0.5f,
                             (corners[0][2] + corners[2][2]) * 0.5f - 0.5f * cs};
    const float half[3] = {sqrtf(ux * ux + uz * uz) * 0.5f + grow,
                           fabsf(top[1] - bottom[1]) * 0.5f,
                           sqrtf(vx * vx + vz * vz) * 0.5f + grow};
    /* dtMarkBoxArea: local x = cos(a) dx - sin(a) dz */
    const float yRadians = atan2f(-uz, ux);
    status = m_tileCache->addBoxObstacle(center, half, yRadians, &ob.ref);
  }
  else {
    const float pos[3] = {bottom[0] - 0.5f * cs, std::min(bottom[1], top[1]), bottom[2] - 0.5f * cs};
    status = m_tileCache->addObstacle(pos, ob.radius / scale + grow, fabsf(top[1] - bottom[1]), &ob.ref);
  }
  if (dtStatusFailed(status)) {
    ob.ref = 0;
    return false;
  }
  m_obstacleOps++;
  return true;
}

void KX_NavMeshObject::QueueObstacle(int id, Obstacle &ob)
{
  /* out of the tile cache first, cut again by the next requests */
  if (ob.ref)
    m_obstacleRemovals.push_back(ob.ref);
  ob.ref = 0;
  m_obstacleQueue.insert(id);
  PendingNavMeshes().insert(this);
}

void KX_NavMeshObject::ReaddObstacles(int x0, int y0, int x1, int y1)
{
  /* their tile cache entries reference the replaced layers */
  const float tileWorld = m_tileSettings.tileSize * m_tileSettings.cellSize;
  const float scale = GetWorldScale();
  for (auto &item : m_obstacles) {
    Obstacle &ob = item.second;
    const float r = (ob.box ? ob.halfExtents.length() : ob.radius) / scale + m_tileSettings.agentRadius +
                    m_tileSettings.cellSize;
    float d[3];
    WorldToDetour(ob.position, d);
    if (d[0] + r < m_tileOrigin[0] + x0 * tileWorld || d[0] - r > m_tileOrigin[0] + (x1 + 1) * tileWorld ||
        d[2] + r < m_tileOrigin[2] + y0 * tileWorld || d[2] - r > m_tileOrigin[2] + (y1 + 1) * tileWorld)
    {
      continue;
    }
    QueueObstacle(item.first, ob);
  }
}

void KX_NavMeshObject::SyncStreamedTiles()
{
  /* tiles the tile cache built again: stored, and taken out again when unloaded */
  if (!m_navMesh || !m_streaming)
    return;
  std::vector<dtTileRef> unload;
  const dtNavMesh *navmesh = m_navMesh;
  for (int i = 0; i < navmesh->getMaxTiles(); i++) {
    const dtMeshTile *tile = navmesh->getTile(i);
    if (!tile || !tile->header || !tile->dataSize)
      continue;
    auto it = m_tileStore.find({tile->header->x, tile->header->y, tile->header->layer});
    if (it == m_tileStore.end()) {
      StreamedTile st;
      dtVcopy(st.bmin, tile->header->bmin);
      dtVcopy(st.bmax, tile->header->bmax);
      st.loaded = true;
      it = m_tileStore.emplace(std::array<int, 3>{tile->header->x, tile->header->y, tile->header->layer},
                               std::move(st)).first;
    }
    if (!it->second.loaded) {
      it->second.data.assign(tile->data, tile->data + tile->dataSize);
      unload.push_back(navmesh->getTileRef(tile));
    }
  }
  for (dtTileRef ref : unload)
    m_navMesh->removeTile(ref, nullptr, nullptr);
}

int KX_NavMeshObject::BuildTiled(const std::vector<std::string> &sources,
                                 const KX_NavMeshBuildSettings &settings)
{
  m_tiled = true;
  m_tileSources = sources;
  m_tileSettings = settings;
  return BuildNavMesh() ? GetTileCount() : 0;
}

bool KX_NavMeshObject::BuildTiledNavMesh()
{
  KX_NavMeshGeometry &geom = m_tileGeometry;
  if (!CollectTileGeometry(geom)) {
    CM_Error("navmesh " << m_name << ": no mesh geometry to build the tiles from");
    return false;
  }
  m_navMesh = recast_tiles_create_navmesh(
      geom, m_tileSettings, m_tileOrigin, &m_tilesX, &m_tilesY, RECAST_TILE_LAYERS);
  if (!m_navMesh) {
    return false;
  }
  geom.links = DetourLinks();
  m_tileCache = recast_tilecache_create(m_tileSettings, m_tileOrigin, m_tilesX, m_tilesY, geom.links);
  m_objectObstacles.clear(); /* added again to the new tile cache (with new ids) */
  TileCacheNavMeshes().insert(this);
  if (!m_tileCache) {
    CM_Error("navmesh " << m_name << ": unable to create the tile cache");
    return false;
  }
  /* a rebuild (or a replica) keeps its obstacles: BuildTiles queues them all */
  for (auto &item : m_obstacles)
    item.second.ref = 0;
  const int built = BuildTiles(geom, 0, 0, m_tilesX - 1, m_tilesY - 1);
  RefreshLinkRefs();
  const float tileWorld = m_tileSettings.tileSize * m_tileSettings.cellSize;
  for (int i = 0; i < (int)m_links.size(); i++) {
    if (IsOffMeshLinkConnected(i))
      continue;
    /* detour connects a link to its own tile and the 8 around it only */
    const RecastTileLink &tl = geom.links[i];
    const int dx = abs(int(floorf((tl.end[0] - m_tileOrigin[0]) / tileWorld)) -
                       int(floorf((tl.start[0] - m_tileOrigin[0]) / tileWorld)));
    const int dz = abs(int(floorf((tl.end[2] - m_tileOrigin[2]) / tileWorld)) -
                       int(floorf((tl.start[2] - m_tileOrigin[2]) / tileWorld)));
    if (dx > 1 || dz > 1) {
      CM_Warning("navmesh " << m_name << ": off-mesh link " << i
                            << " spans more than one tile, use a larger tileSize");
    }
    else {
      CM_Warning("navmesh " << m_name << ": off-mesh link " << i << " has an endpoint away from the navmesh");
    }
  }
  m_navQuery = new dtNavMeshQuery;
  if (dtStatusFailed(m_navQuery->init(m_navMesh, 4096))) {
    delete m_navQuery;
    m_navQuery = nullptr;
    return false;
  }
  return built > 0;
}

int KX_NavMeshObject::RebuildTiles(const MT_Vector3 &wmin, const MT_Vector3 &wmax)
{
  if (!m_tiled || !m_navMesh)
    return 0;
  /* the geometry changed: collect it again */
  CollectTileGeometry(m_tileGeometry);
  return RebuildTilesCached(wmin, wmax);
}

int KX_NavMeshObject::RebuildTilesCached(const MT_Vector3 &wmin, const MT_Vector3 &wmax)
{
  if (!m_tiled || !m_navMesh)
    return 0;
  KX_NavMeshGeometry &geom = m_tileGeometry;
  /* height range of the original build, kept for the tile bounds */
  geom.bmin[1] = std::min(geom.bmin[1], m_tileOrigin[1]);
  /* detour space bounds of the world box */
  float dmin[3] = {FLT_MAX, FLT_MAX, FLT_MAX}, dmax[3] = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
  for (int c = 0; c < 8; c++) {
    const MT_Vector3 corner(c & 1 ? wmax[0] : wmin[0], c & 2 ? wmax[1] : wmin[1], c & 4 ? wmax[2] : wmin[2]);
    float d[3];
    WorldToDetour(corner, d);
    dtVmin(dmin, d);
    dtVmax(dmax, d);
  }
  const float tileWorld = m_tileSettings.tileSize * m_tileSettings.cellSize;
  const int x0 = (int)floorf((dmin[0] - m_tileOrigin[0]) / tileWorld);
  const int y0 = (int)floorf((dmin[2] - m_tileOrigin[2]) / tileWorld);
  const int x1 = (int)floorf((dmax[0] - m_tileOrigin[0]) / tileWorld);
  const int y1 = (int)floorf((dmax[2] - m_tileOrigin[2]) / tileWorld);
  const int count = (std::min(x1, m_tilesX - 1) - std::max(x0, 0) + 1) *
                    (std::min(y1, m_tilesY - 1) - std::max(y0, 0) + 1);
  BuildTiles(geom, x0, y0, x1, y1);
  return std::max(count, 0);
}

int KX_NavMeshObject::AddObstacle(const Obstacle &ob)
{
  if (!m_navMesh || !m_tileCache || m_obstacles.size() >= RECAST_TILE_MAX_OBSTACLES)
    return -1;
  const int id = m_nextObstacle++;
  Obstacle &added = m_obstacles[id];
  added = ob;
  added.ref = 0;
  QueueObstacle(id, added);
  if (!m_asyncRebuild)
    FlushTileCache(-1.0);
  return id;
}

bool KX_NavMeshObject::MoveObstacle(int id, const MT_Vector3 &position, float angle)
{
  auto it = m_obstacles.find(id);
  if (it == m_obstacles.end())
    return false;
  it->second.position = position;
  it->second.angle = angle;
  QueueObstacle(id, it->second);
  if (!m_asyncRebuild)
    FlushTileCache(-1.0);
  return true;
}

bool KX_NavMeshObject::RemoveObstacle(int id)
{
  auto it = m_obstacles.find(id);
  if (it == m_obstacles.end())
    return false;
  if (it->second.ref) {
    m_obstacleRemovals.push_back(it->second.ref);
    PendingNavMeshes().insert(this);
  }
  m_obstacleQueue.erase(id);
  m_obstacles.erase(it);
  if (!m_asyncRebuild)
    FlushTileCache(-1.0);
  return true;
}

/* ------------------------------------------------------------------------
 * Navmesh data snapshot: every Detour tile (polygons, detail meshes, off-mesh
 * links, runtime flags and areas) in one byte buffer, loaded back without
 * converting or baking anything. */

std::vector<unsigned char> KX_NavMeshObject::GetNavMeshData() const
{
  std::vector<unsigned char> out;
  /* with the tile cache layers: the loaded navmesh can have obstacles */
  const std::vector<RecastTileLink> links = DetourLinks();
  recast_navmesh_serialize(m_navMesh, out, m_tileCache, &links);
  return out;
}

bool KX_NavMeshObject::SetNavMeshData(const unsigned char *data, size_t size, std::string &error)
{
  dtTileCache *tileCache = nullptr;
  std::vector<RecastTileLink> links;
  dtNavMesh *navmesh = recast_navmesh_deserialize(data, size, error, &tileCache, &links);
  if (!navmesh)
    return false;

  /* replace the navmesh: crowd, requests, streaming and tiled sources do not apply */
  ApplyTileJobs(true, true);
  m_tileStore.clear();
  m_streaming = false;
  FreeCrowd();
  m_pathRequests.clear();
  delete m_navQuery;
  m_navQuery = nullptr;
  delete m_navMesh;
  m_navMesh = navmesh;
  m_tiled = false;
  m_obstacles.clear();
  m_obstacleQueue.clear();
  recast_tilecache_free(m_tileCache);
  m_tileCache = tileCache; /* stored layers (tiled data): obstacles can be added */
  m_objectObstacles.clear();
  if (m_tileCache)
    TileCacheNavMeshes().insert(this);
  m_obstacleOps = 0;
  m_obstacleRemovals.clear();
  m_navQuery = new dtNavMeshQuery;
  if (dtStatusFailed(m_navQuery->init(m_navMesh, 4096))) {
    error = "unable to create the query";
    delete m_navQuery;
    m_navQuery = nullptr;
    return false;
  }

  m_links.clear();
  if (!links.empty()) {
    /* link table of the data (version 3): the authored arc and speed too */
    for (const RecastTileLink &tl : links) {
      if (tl.userId >= m_links.size())
        m_links.resize(tl.userId + 1);
      OffMeshLink &link = m_links[tl.userId];
      link.start = MT_Vector3(tl.start[0], tl.start[2], tl.start[1]);
      link.end = MT_Vector3(tl.end[0], tl.end[2], tl.end[1]);
      link.radius = tl.radius;
      link.bidirectional = tl.bidirectional != 0;
      link.flags = tl.flags;
      link.area = tl.area;
      link.arc = tl.arc;
      link.speed = tl.speed > 0.0f ? tl.speed : 1.0f;
    }
    RefreshLinkRefs();
    /* flags changed at runtime are in the tiles */
    for (OffMeshLink &link : m_links) {
      if (link.ref)
        m_navMesh->getPolyFlags(link.ref, &link.flags);
    }
    return true;
  }
  /* older data: the links back from the tiles */
  const dtNavMesh *cnav = m_navMesh;
  for (int i = 0; i < cnav->getMaxTiles(); i++) {
    const dtMeshTile *tile = cnav->getTile(i);
    if (!tile || !tile->header)
      continue;
    const dtPolyRef base = cnav->getPolyRefBase(tile);
    for (int k = 0; k < tile->header->offMeshConCount; k++) {
      const dtOffMeshConnection &con = tile->offMeshCons[k];
      if (con.userId >= m_links.size())
        m_links.resize(con.userId + 1);
      OffMeshLink &link = m_links[con.userId];
      link.start = MT_Vector3(con.pos[0], con.pos[2], con.pos[1]);
      link.end = MT_Vector3(con.pos[3], con.pos[5], con.pos[4]);
      link.radius = con.rad;
      link.bidirectional = (con.flags & DT_OFFMESH_CON_BIDIR) != 0;
      const dtPoly &poly = tile->polys[con.poly];
      link.flags = poly.flags;
      link.area = poly.getArea();
      link.arc = 0.0f; /* not in the detour data */
      link.speed = 1.0f;
      link.ref = base | (dtPolyRef)con.poly;
    }
  }
  return true;
}

/* navmesh data stored in the object (recast_navmesh_data bytes property) */
bool KX_NavMeshObject::LoadStoredNavMeshData()
{
  using namespace blender;
  Object *ob = GetBlenderObject();
  if (!ob || !ob->id.properties)
    return false;
  IDProperty *prop = IDP_GetPropertyFromGroup_null(ob->id.properties, "recast_navmesh_data");
  if (!prop || prop->type != IDP_STRING || prop->subtype != IDP_STRING_SUB_BYTE)
    return false;
  std::string error;
  /* bytes properties keep their length (len includes no terminator for bytes) */
  if (!SetNavMeshData((const unsigned char *)IDP_string_get(prop), prop->len, error)) {
    CM_Warning("navmesh " << m_name << ": stored navmesh data ignored, " << error);
    return false;
  }
  return true;
}

/* ------------------------------------------------------------------------
 * Smooth path (the recast demo "Pathfind Follow"): the polygon path walked in
 * small steps along the navmesh surface, over the off-mesh links. */

static bool navmesh_in_range(const float *a, const float *b, float r, float h)
{
  const float dx = b[0] - a[0], dy = b[1] - a[1], dz = b[2] - a[2];
  return (dx * dx + dz * dz) < r * r && fabsf(dy) < h;
}

/* a later polygon of the path next to the first one: take the shortcut (U-turns at tile edges) */
static int navmesh_fixup_shortcuts(dtPolyRef *path, int npath, const dtNavMesh *navmesh)
{
  if (npath < 3)
    return npath;
  const dtMeshTile *tile = nullptr;
  const dtPoly *poly = nullptr;
  if (dtStatusFailed(navmesh->getTileAndPolyByRef(path[0], &tile, &poly)))
    return npath;
  std::vector<dtPolyRef> neis;
  for (unsigned int k = poly->firstLink; k != DT_NULL_LINK; k = tile->links[k].next) {
    if (tile->links[k].ref)
      neis.push_back(tile->links[k].ref);
  }
  int cut = 0;
  for (int i = std::min(6, npath) - 1; i > 1 && cut == 0; i--) {
    if (std::find(neis.begin(), neis.end(), path[i]) != neis.end())
      cut = i;
  }
  if (cut > 1) {
    const int offset = cut - 1;
    npath -= offset;
    for (int i = 1; i < npath; i++)
      path[i] = path[i + offset];
  }
  return npath;
}

static bool navmesh_steer_target(const dtNavMeshQuery *query,
                                 const float *start,
                                 const float *end,
                                 float minDist,
                                 const dtPolyRef *path,
                                 int npath,
                                 float *steerPos,
                                 unsigned char &steerFlag,
                                 dtPolyRef &steerRef)
{
  float pts[3 * 3];
  unsigned char flags[3];
  dtPolyRef refs[3];
  int n = 0;
  query->findStraightPath(start, end, path, npath, pts, flags, refs, &n, 3);
  int ns = 0;
  while (ns < n) {
    if ((flags[ns] & DT_STRAIGHTPATH_OFFMESH_CONNECTION) || !navmesh_in_range(&pts[ns * 3], start, minDist, 1000.0f))
      break;
    ns++;
  }
  if (ns >= n)
    return false;
  dtVcopy(steerPos, &pts[ns * 3]);
  steerPos[1] = start[1];
  steerFlag = flags[ns];
  steerRef = refs[ns];
  return true;
}

int KX_NavMeshObject::FindSmoothPath(const MT_Vector3 &from,
                                     const MT_Vector3 &to,
                                     const dtQueryFilter *filter,
                                     float step,
                                     int maxPoints,
                                     std::vector<MT_Vector3> &points)
{
  points.clear();
  if (!m_navMesh || !m_navQuery)
    return 0;
  if (!filter)
    filter = &m_filter;
  float spos[3], epos[3];
  WorldToDetour(from, spos);
  WorldToDetour(to, epos);
  dtPolyRef startRef = 0, endRef = 0;
  nearestPoly(m_navQuery, spos, polyPickExt, filter, &startRef, nullptr);
  nearestPoly(m_navQuery, epos, polyPickExt, filter, &endRef, nullptr);
  if (!startRef || !endRef)
    return 0;
  static const int MAX_POLYS = 2048;
  std::vector<dtPolyRef> polys(MAX_POLYS);
  int npolys = 0;
  m_navQuery->findPath(startRef, endRef, spos, epos, filter, polys.data(), &npolys, MAX_POLYS);
  if (!npolys)
    return 0;
  const float dstep = step / GetWorldScale();
  static const float SLOP = 0.01f;
  float iterPos[3], targetPos[3];
  m_navQuery->closestPointOnPoly(startRef, spos, iterPos, nullptr);
  m_navQuery->closestPointOnPoly(polys[npolys - 1], epos, targetPos, nullptr);
  points.push_back(DetourToWorld(iterPos));
  while (npolys && (int)points.size() < maxPoints) {
    float steerPos[3];
    unsigned char steerFlag;
    dtPolyRef steerRef;
    if (!navmesh_steer_target(m_navQuery, iterPos, targetPos, SLOP, polys.data(), npolys, steerPos, steerFlag, steerRef))
      break;
    const bool endOfPath = (steerFlag & DT_STRAIGHTPATH_END) != 0;
    const bool offMesh = (steerFlag & DT_STRAIGHTPATH_OFFMESH_CONNECTION) != 0;
    float delta[3];
    dtVsub(delta, steerPos, iterPos);
    float len = sqrtf(dtVdot(delta, delta));
    /* don't move past the end or an off-mesh link */
    len = ((endOfPath || offMesh) && len < dstep) ? 1.0f : dstep / len;
    float moveTgt[3], result[3];
    dtVmad(moveTgt, iterPos, delta, len);
    dtPolyRef visited[16];
    int nvisited = 0;
    m_navQuery->moveAlongSurface(polys[0], iterPos, moveTgt, filter, result, visited, &nvisited, 16);
    npolys = dtMergeCorridorStartMoved(polys.data(), npolys, MAX_POLYS, visited, nvisited);
    npolys = navmesh_fixup_shortcuts(polys.data(), npolys, m_navMesh);
    float h = 0.0f;
    if (dtStatusSucceed(m_navQuery->getPolyHeight(polys[0], result, &h)))
      result[1] = h;
    dtVcopy(iterPos, result);
    if (endOfPath && navmesh_in_range(iterPos, steerPos, SLOP, 1.0f)) {
      dtVcopy(iterPos, targetPos);
      points.push_back(DetourToWorld(iterPos));
      break;
    }
    if (offMesh && navmesh_in_range(iterPos, steerPos, SLOP, 1.0f)) {
      /* over the off-mesh link: its start, then its end */
      dtPolyRef prevRef = 0, polyRef = polys[0];
      int npos = 0;
      while (npos < npolys && polyRef != steerRef) {
        prevRef = polyRef;
        polyRef = polys[npos];
        npos++;
      }
      for (int i = npos; i < npolys; i++)
        polys[i - npos] = polys[i];
      npolys -= npos;
      float linkStart[3], linkEnd[3];
      if (dtStatusSucceed(m_navMesh->getOffMeshConnectionPolyEndPoints(prevRef, polyRef, linkStart, linkEnd))) {
        points.push_back(DetourToWorld(linkStart));
        dtVcopy(iterPos, linkEnd);
        float eh = 0.0f;
        if (npolys && dtStatusSucceed(m_navQuery->getPolyHeight(polys[0], iterPos, &eh)))
          iterPos[1] = eh;
      }
    }
    points.push_back(DetourToWorld(iterPos));
  }
  return (int)points.size();
}

/* ------------------------------------------------------------------------
 * Nearest target by walking distance: one Dijkstra search from the start
 * (findPolysAroundCircle), the path to each reached target read back from
 * it (getPathFromDijkstraSearch, detour 1.6). */

int KX_NavMeshObject::FindNearestTarget(const MT_Vector3 &from,
                                        const std::vector<MT_Vector3> &targets,
                                        const dtQueryFilter *filter,
                                        float maxDistance,
                                        float *r_distance,
                                        std::vector<MT_Vector3> &r_points)
{
  r_points.clear();
  if (!m_navQuery || targets.empty())
    return -1;
  if (!filter)
    filter = &m_filter;
  float spos[3], snear[3];
  WorldToDetour(from, spos);
  dtPolyRef startRef = 0;
  nearestPoly(m_navQuery, spos, polyPickExt, filter, &startRef, snear);
  if (!startRef)
    return -1;
  const float radius = maxDistance > 0.0f ? maxDistance / GetWorldScale() : FLT_MAX;
  dtPolyRef dummyRef[1];
  int count = 0;
  /* the results don't matter, the node pool keeps the search */
  m_navQuery->findPolysAroundCircle(startRef, snear, radius, filter, dummyRef, nullptr, nullptr, &count, 1);
  int best = -1;
  float bestLen = FLT_MAX;
  static const int MAX_POLYS = 2048;
  std::vector<dtPolyRef> path(MAX_POLYS);
  std::vector<std::vector<dtPolyRef>> paths(targets.size());
  for (size_t i = 0; i < targets.size(); i++) {
    float tpos[3];
    WorldToDetour(targets[i], tpos);
    dtPolyRef ref = 0;
    nearestPoly(m_navQuery, tpos, polyPickExt, filter, &ref, nullptr);
    int npath = 0;
    if (!ref || dtStatusFailed(m_navQuery->getPathFromDijkstraSearch(ref, path.data(), &npath, MAX_POLYS)) ||
        npath == 0)
      continue;
    /* walking distance along the straight path */
    float straight[3 * 256];
    int nstraight = 0;
    m_navQuery->findStraightPath(snear, tpos, path.data(), npath, straight, nullptr, nullptr, &nstraight, 256);
    float len = 0.0f;
    for (int k = 1; k < nstraight; k++)
      len += dtVdist(&straight[(k - 1) * 3], &straight[k * 3]);
    if (nstraight > 0 && len < bestLen) {
      bestLen = len;
      best = int(i);
      r_points.clear();
      for (int k = 0; k < nstraight; k++)
        r_points.push_back(DetourToWorld(&straight[k * 3]));
    }
  }
  if (best >= 0 && r_distance)
    *r_distance = bestLen * GetWorldScale();
  return best;
}

int KX_NavMeshObject::GetObstacleState(int id)
{
  auto it = m_obstacles.find(id);
  if (it == m_obstacles.end())
    return -1;
  if (!it->second.ref || m_obstacleQueue.count(id) || !m_tileCache)
    return 0;
  const dtTileCacheObstacle *ob = m_tileCache->getObstacleByRef(it->second.ref);
  return (ob && ob->state == DT_OBSTACLE_PROCESSED) ? 1 : 0;
}

/* ------------------------------------------------------------------------
 * Pruning (the recast demo prune tool): the polygons not reachable from a
 * seed, through the polygon links (off-mesh links in their direction), get
 * the given flags. */

int KX_NavMeshObject::PruneUnreachable(const MT_Vector3 &seed, unsigned short flags)
{
  if (!m_navMesh || !m_navQuery)
    return -1;
  dtPolyRef start = 0;
  float dpos[3];
  WorldToDetour(seed, dpos);
  nearestPoly(m_navQuery, dpos, polyPickExt, &m_filter, &start, nullptr);
  if (!start)
    return -1;
  const dtNavMesh *navmesh = m_navMesh;
  std::set<dtPolyRef> reached = {start};
  std::vector<dtPolyRef> todo = {start};
  while (!todo.empty()) {
    const dtPolyRef ref = todo.back();
    todo.pop_back();
    const dtMeshTile *tile;
    const dtPoly *poly;
    if (dtStatusFailed(navmesh->getTileAndPolyByRef(ref, &tile, &poly)))
      continue;
    for (unsigned int l = poly->firstLink; l != DT_NULL_LINK; l = tile->links[l].next) {
      const dtPolyRef next = tile->links[l].ref;
      if (next && reached.insert(next).second)
        todo.push_back(next);
    }
  }
  int pruned = 0;
  for (int i = 0; i < navmesh->getMaxTiles(); i++) {
    const dtMeshTile *tile = navmesh->getTile(i);
    if (!tile || !tile->header)
      continue;
    const dtPolyRef base = navmesh->getPolyRefBase(tile);
    for (int k = 0; k < tile->header->polyCount; k++) {
      const dtPolyRef ref = base | (dtPolyRef)k;
      if (reached.count(ref))
        continue;
      m_navMesh->setPolyFlags(ref, flags);
      pruned++;
    }
  }
  return pruned;
}

/* ------------------------------------------------------------------------
 * Cost zones: the polygons overlapping a zone get a reserved area id whose
 * cost is the zone cost, the crowd filters follow the navmesh area costs. */

static const unsigned char COST_ZONE_FIRST_AREA = 48;

static float navmesh_poly_distance2d(const float *pos, const dtMeshTile *tile, const dtPoly *poly)
{
  float verts[DT_VERTS_PER_POLYGON * 3];
  for (int j = 0; j < poly->vertCount; j++)
    dtVcopy(&verts[j * 3], &tile->verts[poly->verts[j] * 3]);
  if (dtPointInPolygon(pos, verts, poly->vertCount))
    return 0.0f;
  float best = FLT_MAX;
  for (int i = 0, j = poly->vertCount - 1; i < poly->vertCount; j = i++) {
    float t;
    best = std::min(best, dtDistancePtSegSqr2D(pos, &verts[j * 3], &verts[i * 3], t));
  }
  return sqrtf(best);
}

/* ------------------------------------------------------------------------
 * Cover search: points along the walls of the polygons reachable from a
 * center, moved off the wall by the agent radius, kept when a physics ray
 * from the threat eye to the point eye hits something on the way. */

int KX_NavMeshObject::FindCover(const MT_Vector3 &threat,
                                KX_GameObject *threatObject,
                                const MT_Vector3 &center,
                                float radius,
                                float eyeHeight,
                                float minThreatDistance,
                                float spacing,
                                const dtQueryFilter *filter,
                                std::vector<CoverPoint> &result)
{
  result.clear();
  if (!m_navQuery)
    return 0;
  if (!filter)
    filter = &m_filter;
  const float scale = GetWorldScale();
  float dcenter[3], dnearest[3];
  WorldToDetour(center, dcenter);
  dtPolyRef startRef = 0;
  nearestPoly(m_navQuery, dcenter, polyPickExt, filter, &startRef, dnearest);
  if (!startRef)
    return 0;
  static const int MAX_POLYS = 256;
  dtPolyRef refs[MAX_POLYS];
  float costs[MAX_POLYS];
  int npolys = 0;
  m_navQuery->findPolysAroundCircle(
      startRef, dnearest, radius / scale, filter, refs, nullptr, costs, &npolys, MAX_POLYS);

  PHY_IPhysicsEnvironment *pe = GetScene()->GetPhysicsEnvironment();
  PHY_IPhysicsController *ignore = threatObject ? threatObject->GetPhysicsController() : nullptr;
  const MT_Vector3 up(0.0f, 0.0f, eyeHeight);
  const MT_Vector3 threatEye = threat + up;
  const float offset = GetAgentRadius() + 0.05f;

  for (int i = 0; i < npolys; i++) {
    static const int MAX_SEGS = DT_VERTS_PER_POLYGON * 2;
    float segs[MAX_SEGS * 6];
    dtPolyRef segRefs[MAX_SEGS];
    int nsegs = 0;
    m_navQuery->getPolyWallSegments(refs[i], filter, segs, segRefs, &nsegs, MAX_SEGS);
    /* polygon center, the side the cover points go to */
    const dtMeshTile *tile = nullptr;
    const dtPoly *poly = nullptr;
    if (dtStatusFailed(m_navMesh->getTileAndPolyByRef(refs[i], &tile, &poly)))
      continue;
    float pc[3] = {0, 0, 0};
    for (int j = 0; j < poly->vertCount; j++)
      dtVadd(pc, pc, &tile->verts[poly->verts[j] * 3]);
    dtVscale(pc, pc, 1.0f / poly->vertCount);
    const MT_Vector3 polyCenter = DetourToWorld(pc);

    for (int k = 0; k < nsegs; k++) {
      if (segRefs[k] != 0)
        continue; /* a portal to another polygon, not a wall */
      const MT_Vector3 a = DetourToWorld(&segs[k * 6]);
      const MT_Vector3 b = DetourToWorld(&segs[k * 6 + 3]);
      MT_Vector3 along = b - a;
      along.z() = 0.0f;
      const float len = along.length();
      if (len < 1e-3f)
        continue;
      along /= len;
      MT_Vector3 normal(-along.y(), along.x(), 0.0f);
      MT_Vector3 toCenter = polyCenter - a;
      toCenter.z() = 0.0f;
      if (normal.dot(toCenter) < 0.0f)
        normal = -normal;
      const int samples = std::max(1, (int)(len / spacing));
      for (int n = 0; n < samples; n++) {
        const float t = (n + 0.5f) / samples;
        MT_Vector3 p = a + (b - a) * t + normal * offset;
        /* on the navmesh, with its height */
        MT_Vector3 onMesh;
        if (!FindNearestPoint(p, MT_Vector3(0.3f, 0.3f, 2.0f), filter, onMesh))
          continue;
        MT_Vector3 flat = onMesh - threat;
        flat.z() = 0.0f;
        if (flat.length() < minThreatDistance)
          continue;
        /* hidden: the ray from the threat eye hits something before the point
         * eye. Hits right at the ray start (the threat standing inside its own
         * collider) are skipped by casting again from behind them. */
        const MT_Vector3 eye = onMesh + up;
        MT_Vector3 from = threatEye;
        bool hidden = false;
        for (int tries = 0; tries < 3; tries++) {
          RayCastData rayData("", false, (1u << OB_MAX_COL_MASKS) - 1);
          KX_RayCast::Callback<KX_GameObject, RayCastData> callback(this, ignore, &rayData);
          if (!KX_RayCast::RayTest(pe, from, eye, callback) || !rayData.m_hitObject)
            break;
          if ((callback.m_hitPoint - from).length() < 0.6f) {
            from = callback.m_hitPoint + (eye - from).safe_normalized() * 0.6f;
            continue;
          }
          /* a hit right at the point is an object standing there, not a cover */
          hidden = (callback.m_hitPoint - eye).length() >= 0.25f;
          break;
        }
        if (!hidden)
          continue;
        CoverPoint cover;
        cover.position = onMesh;
        cover.normal = normal;
        cover.cost = costs[i] * scale + (onMesh - polyCenter).length();
        result.push_back(cover);
      }
    }
  }
  std::sort(result.begin(), result.end(), [](const CoverPoint &x, const CoverPoint &y) {
    return x.cost < y.cost;
  });
  return (int)result.size();
}

/* ------------------------------------------------------------------------
 * Tile streaming: setStreaming(True) keeps a copy of every tile, then
 * updateStreaming() only keeps the tiles near a center in the navmesh. An
 * unloaded tile is copied first, runtime flags and areas included. */

void KX_NavMeshObject::SetStreaming(bool enable)
{
  if (!m_navMesh || enable == m_streaming)
    return;
  const dtNavMesh *navmesh = m_navMesh;
  if (enable) {
    m_tileStore.clear();
    for (int i = 0; i < navmesh->getMaxTiles(); i++) {
      const dtMeshTile *tile = navmesh->getTile(i);
      if (!tile || !tile->header || !tile->dataSize)
        continue;
      StreamedTile st;
      st.data.assign(tile->data, tile->data + tile->dataSize);
      dtVcopy(st.bmin, tile->header->bmin);
      dtVcopy(st.bmax, tile->header->bmax);
      st.loaded = true;
      m_tileStore[{tile->header->x, tile->header->y, tile->header->layer}] = std::move(st);
    }
  }
  else {
    /* everything back in the navmesh */
    for (auto &item : m_tileStore) {
      StreamedTile &st = item.second;
      if (st.loaded)
        continue;
      unsigned char *data = (unsigned char *)dtAlloc((int)st.data.size(), DT_ALLOC_PERM);
      memcpy(data, st.data.data(), st.data.size());
      if (dtStatusFailed(m_navMesh->addTile(data, (int)st.data.size(), DT_TILE_FREE_DATA, 0, nullptr)))
        dtFree(data);
    }
    m_tileStore.clear();
  }
  m_streaming = enable;
  RefreshLinkRefs();
}

void KX_NavMeshObject::UpdateStreaming(const MT_Vector3 &center, float radius, int *r_loaded, int *r_unloaded)
{
  *r_loaded = *r_unloaded = 0;
  if (!m_navMesh || !m_streaming)
    return;
  float dcenter[3];
  WorldToDetour(center, dcenter);
  const float r = radius / GetWorldScale();
  for (auto &item : m_tileStore) {
    StreamedTile &st = item.second;
    const float dx = std::max(st.bmin[0] - dcenter[0], std::max(0.0f, dcenter[0] - st.bmax[0]));
    const float dz = std::max(st.bmin[2] - dcenter[2], std::max(0.0f, dcenter[2] - st.bmax[2]));
    const bool wanted = dx * dx + dz * dz <= r * r;
    if (wanted == st.loaded)
      continue;
    if (wanted) {
      unsigned char *data = (unsigned char *)dtAlloc((int)st.data.size(), DT_ALLOC_PERM);
      memcpy(data, st.data.data(), st.data.size());
      if (dtStatusFailed(m_navMesh->addTile(data, (int)st.data.size(), DT_TILE_FREE_DATA, 0, nullptr))) {
        dtFree(data);
        continue;
      }
      st.loaded = true;
      (*r_loaded)++;
    }
    else {
      const dtTileRef ref = m_navMesh->getTileRefAt(item.first[0], item.first[1], item.first[2]);
      const dtMeshTile *tile = ref ? m_navMesh->getTileByRef(ref) : nullptr;
      if (tile && tile->data && tile->dataSize) {
        /* keep its current state (runtime flags and areas) */
        st.data.assign(tile->data, tile->data + tile->dataSize);
      }
      m_navMesh->removeTile(ref, nullptr, nullptr);
      st.loaded = false;
      (*r_unloaded)++;
    }
  }  if (*r_loaded || *r_unloaded)
    RefreshLinkRefs();
}

int KX_NavMeshObject::AddCostZone(
    const MT_Vector3 &position, float radius, float height, float cost, float duration)
{
  if (!m_navMesh)
    return -1;
  ExpireCostZones();
  /* a free reserved area id */
  unsigned char area = 0;
  for (unsigned char a = COST_ZONE_FIRST_AREA; a < DT_MAX_AREAS && !area; a++) {
    bool used = false;
    for (const auto &item : m_costZones)
      used |= item.second.area == a;
    if (!used)
      area = a;
  }
  if (!area)
    return -1;
  CostZone zone;
  zone.position = position;
  zone.radius = radius;
  zone.height = height;
  zone.cost = cost;
  zone.area = area;
  zone.expiry = duration > 0.0f ? KX_GetActiveEngine()->GetFrameTime() + duration : -1.0;
  m_filter.setAreaCost(area, cost);

  const float scale = GetWorldScale();
  float dpos[3];
  WorldToDetour(position, dpos);
  const dtNavMesh *navmesh = m_navMesh;
  for (int ti = 0; ti < navmesh->getMaxTiles(); ti++) {
    const dtMeshTile *tile = navmesh->getTile(ti);
    if (!tile || !tile->header)
      continue;
    const dtPolyRef base = navmesh->getPolyRefBase(tile);
    for (int i = 0; i < tile->header->polyCount; i++) {
      const dtPoly *poly = &tile->polys[i];
      if (poly->getType() == DT_POLYTYPE_OFFMESH_CONNECTION)
        continue;
      float c[3] = {0, 0, 0};
      for (int j = 0; j < poly->vertCount; j++)
        dtVadd(c, c, &tile->verts[poly->verts[j] * 3]);
      dtVscale(c, c, 1.0f / poly->vertCount);
      if (fabsf(c[1] - dpos[1]) * scale > height || navmesh_poly_distance2d(dpos, tile, poly) * scale > radius)
        continue;
      /* another zone may own it: the most expensive one wins */
      const dtPolyRef ref = base | (dtPolyRef)i;
      unsigned char current = poly->getArea();
      if (current >= COST_ZONE_FIRST_AREA) {
        bool keep = false;
        for (auto &item : m_costZones) {
          CostZone &other = item.second;
          if (other.area != current)
            continue;
          if (other.cost >= cost) {
            keep = true;
            break;
          }
          /* take it over, the original area comes along */
          for (auto it = other.polys.begin(); it != other.polys.end(); ++it) {
            if (it->first == ref) {
              current = it->second;
              other.polys.erase(it);
              break;
            }
          }
        }
        if (keep)
          continue;
      }
      zone.polys.push_back(std::make_pair(ref, current));
      m_navMesh->setPolyArea(ref, area);
    }
  }
  const int id = m_nextCostZone++;
  m_costZones[id] = zone;
  return id;
}

void KX_NavMeshObject::ReleaseCostZone(CostZone &zone)
{
  for (const auto &item : zone.polys) {
    unsigned char area = 0;
    if (m_navMesh && dtStatusSucceed(m_navMesh->getPolyArea(item.first, &area)) && area == zone.area)
      m_navMesh->setPolyArea(item.first, item.second);
  }
  zone.polys.clear();
  m_filter.setAreaCost(zone.area, 1.0f);
}

bool KX_NavMeshObject::RemoveCostZone(int id)
{
  auto it = m_costZones.find(id);
  if (it == m_costZones.end())
    return false;
  ReleaseCostZone(it->second);
  m_costZones.erase(it);
  return true;
}

void KX_NavMeshObject::ExpireCostZones()
{
  if (m_costZones.empty())
    return;
  const double now = KX_GetActiveEngine()->GetFrameTime();
  for (auto it = m_costZones.begin(); it != m_costZones.end();) {
    if (it->second.expiry >= 0.0 && now >= it->second.expiry) {
      ReleaseCostZone(it->second);
      it = m_costZones.erase(it);
    }
    else {
      ++it;
    }
  }
}

int KX_NavMeshObject::GetTileCount() const
{
  if (!m_navMesh)
    return 0;
  const dtNavMesh *navmesh = m_navMesh;
  int count = 0;
  for (int i = 0; i < navmesh->getMaxTiles(); i++) {
    const dtMeshTile *tile = navmesh->getTile(i);
    if (tile && tile->header)
      count++;
  }
  return count;
}

bool KX_NavMeshObject::IsOffMeshLinkConnected(int index) const
{
  if (!m_navMesh || index < 0 || index >= (int)m_links.size() || !m_links[index].ref)
    return false;
  const dtMeshTile *tile = nullptr;
  const dtPoly *poly = nullptr;
  if (dtStatusFailed(m_navMesh->getTileAndPolyByRef(m_links[index].ref, &tile, &poly)))
    return false;
  /* a link connected at both ends (or at its start for a one way link) */
  int nlinks = 0;
  for (unsigned int k = poly->firstLink; k != DT_NULL_LINK; k = tile->links[k].next)
    nlinks++;
  return nlinks >= (m_links[index].bidirectional ? 2 : 1);
}

unsigned short KX_NavMeshObject::GetOffMeshLinkFlags(int index) const
{
  unsigned short flags = 0;
  if (m_navMesh && index >= 0 && index < (int)m_links.size() && m_links[index].ref)
    m_navMesh->getPolyFlags(m_links[index].ref, &flags);
  return flags;
}

bool KX_NavMeshObject::SetOffMeshLinkFlags(int index, unsigned short flags)
{
  if (!m_navMesh || index < 0 || index >= (int)m_links.size() || !m_links[index].ref)
    return false;
  /* kept for the tiles the tile cache builds again */
  m_links[index].flags = flags;
  if (m_tileCache)
    recast_tilecache_set_link_flags(m_tileCache, (unsigned int)index, flags);
  return dtStatusSucceed(m_navMesh->setPolyFlags(m_links[index].ref, flags));
}

/* debug colors of area ids and flags: a stable hue per value */
static MT_Vector4 navmesh_value_color(unsigned int value)
{
  if (value == 0)
    return MT_Vector4(0.1f, 0.8f, 1.0f, 1.0f);
  const float h = fmodf(value * 0.61803398875f, 1.0f) * 6.0f;
  const float x = 1.0f - fabsf(fmodf(h, 2.0f) - 1.0f);
  float r = 0, g = 0, b = 0;
  switch ((int)h) {
    case 0: r = 1; g = x; break;
    case 1: r = x; g = 1; break;
    case 2: g = 1; b = x; break;
    case 3: g = x; b = 1; break;
    case 4: r = x; b = 1; break;
    default: r = 1; b = x; break;
  }
  return MT_Vector4(r, g, b, 1.0f);
}

void KX_NavMeshObject::DrawNavMesh(NavMeshRenderMode renderMode)
{
  if (!m_navMesh)
    return;
  const dtNavMesh *navmesh = m_navMesh;
  MT_Vector4 color(0.0f, 1.0f, 1.0f, 1.0f);

  for (int ti = 0; ti < navmesh->getMaxTiles(); ti++) {
    const dtMeshTile *tile = navmesh->getTile(ti);
    if (!tile || !tile->header)
      continue;
    switch (renderMode) {
      case RM_POLYS:
      case RM_WALLS:
        for (int pi = 0; pi < tile->header->polyCount; pi++) {
          const dtPoly *poly = &tile->polys[pi];
          if (poly->getType() == DT_POLYTYPE_OFFMESH_CONNECTION)
            continue;

          for (int i = 0, j = (int)poly->vertCount - 1; i < (int)poly->vertCount; j = i++) {
            if (poly->neis[j] && renderMode == RM_WALLS)
              continue;
            const float *vif = &tile->verts[poly->verts[i] * 3];
            const float *vjf = &tile->verts[poly->verts[j] * 3];
            MT_Vector3 vi(vif[0], vif[2], vif[1]);
            MT_Vector3 vj(vjf[0], vjf[2], vjf[1]);
            vi = TransformToWorldCoords(vi);
            vj = TransformToWorldCoords(vj);
            KX_RasterizerDrawDebugLine(vi, vj, color);
          }
        }
        break;
      case RM_AREAS:
      case RM_FLAGS:
        /* detail triangles tinted by area id or flags (flags 0, blocked: red) */
        for (int i = 0; i < tile->header->polyCount; ++i) {
          const dtPoly *p = &tile->polys[i];
          if (p->getType() == DT_POLYTYPE_OFFMESH_CONNECTION)
            continue;
          const MT_Vector4 polyColor = renderMode == RM_AREAS ?
                                           navmesh_value_color(p->getArea()) :
                                       p->flags == 0 ? MT_Vector4(1.0f, 0.1f, 0.1f, 1.0f) :
                                                       navmesh_value_color(p->flags);
          const dtPolyDetail *pd = &tile->detailMeshes[i];
          for (int j = 0; j < pd->triCount; ++j) {
            const unsigned char *t = &tile->detailTris[(pd->triBase + j) * 4];
            MT_Vector3 tri[3];
            for (int k = 0; k < 3; ++k) {
              const float *v = t[k] < p->vertCount ?
                                   &tile->verts[p->verts[t[k]] * 3] :
                                   &tile->detailVerts[(pd->vertBase + (t[k] - p->vertCount)) * 3];
              tri[k] = DetourToWorld(v);
              tri[k].z() += 0.02f;
            }
            /* edges plus a line to the centroid fill the triangle a bit */
            const MT_Vector3 c = (tri[0] + tri[1] + tri[2]) / 3.0f;
            for (int k = 0; k < 3; k++) {
              KX_RasterizerDrawDebugLine(tri[k], tri[(k + 1) % 3], polyColor);
              KX_RasterizerDrawDebugLine(tri[k], c, polyColor * 0.6f);
            }
          }
        }
        break;
      case RM_TRIS:
        for (int i = 0; i < tile->header->polyCount; ++i) {
          const dtPoly *p = &tile->polys[i];
          if (p->getType() == DT_POLYTYPE_OFFMESH_CONNECTION)
            continue;
          const dtPolyDetail *pd = &tile->detailMeshes[i];

          for (int j = 0; j < pd->triCount; ++j) {
            const unsigned char *t = &tile->detailTris[(pd->triBase + j) * 4];
            MT_Vector3 tri[3];
            for (int k = 0; k < 3; ++k) {
              const float *v;
              if (t[k] < p->vertCount)
                v = &tile->verts[p->verts[t[k]] * 3];
              else
                v = &tile->detailVerts[(pd->vertBase + (t[k] - p->vertCount)) * 3];
              tri[k] = DetourToWorld(v);
            }

            for (int k = 0; k < 3; k++)
              KX_RasterizerDrawDebugLine(tri[k], tri[(k + 1) % 3], color);
          }
        }
        break;
      case RM_PORTALS:
        /* edges linked to another tile (portals), magenta */
        for (int pi = 0; pi < tile->header->polyCount; pi++) {
          const dtPoly *poly = &tile->polys[pi];
          if (poly->getType() == DT_POLYTYPE_OFFMESH_CONNECTION)
            continue;
          for (int i = 0, j = (int)poly->vertCount - 1; i < (int)poly->vertCount; j = i++) {
            if (!(poly->neis[j] & DT_EXT_LINK))
              continue;
            MT_Vector3 a = DetourToWorld(&tile->verts[poly->verts[j] * 3]);
            MT_Vector3 b = DetourToWorld(&tile->verts[poly->verts[i] * 3]);
            a.z() += 0.05f;
            b.z() += 0.05f;
            KX_RasterizerDrawDebugLine(a, b, MT_Vector4(1.0f, 0.2f, 1.0f, 1.0f));
          }
        }
        break;
      case RM_TILES: {
        /* tile bounds, a box per tile (layer) */
        const float *mn = tile->header->bmin, *mx = tile->header->bmax;
        MT_Vector3 c[8];
        for (int k = 0; k < 8; k++) {
          const float p[3] = {k & 1 ? mx[0] : mn[0], k & 2 ? mx[1] : mn[1], k & 4 ? mx[2] : mn[2]};
          c[k] = DetourToWorld(p);
        }
        static const int edges[12][2] = {
            {0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3}, {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
        const MT_Vector4 tileColor = navmesh_value_color(tile->header->x * 7 + tile->header->y * 13 +
                                                         tile->header->layer * 3);
        for (const auto &e : edges)
          KX_RasterizerDrawDebugLine(c[e[0]], c[e[1]], tileColor);
        break;
      }
      default:
        /* pass */
        break;
    }
  }

  if (renderMode == RM_NODES && m_navQuery) {
    /* the nodes the last search visited: lines to their parent, open nodes brighter */
    const dtNodePool *pool = m_navQuery->getNodePool();
    for (int i = 0; pool && i < pool->getHashSize(); i++) {
      for (dtNodeIndex j = pool->getFirst(i); j != DT_NULL_IDX; j = pool->getNext(j)) {
        const dtNode *node = pool->getNodeAtIdx(j + 1);
        if (!node)
          continue;
        const dtNode *parent = pool->getNodeAtIdx(node->pidx);
        const MT_Vector3 a = DetourToWorld(node->pos) + MT_Vector3(0.0f, 0.0f, 0.1f);
        const MT_Vector4 nodeColor = (node->flags & DT_NODE_OPEN) ? MT_Vector4(1.0f, 1.0f, 0.3f, 1.0f) :
                                                                    MT_Vector4(1.0f, 0.6f, 0.1f, 1.0f);
        if (parent)
          KX_RasterizerDrawDebugLine(a, DetourToWorld(parent->pos) + MT_Vector3(0.0f, 0.0f, 0.1f), nodeColor);
        KX_RasterizerDrawDebugLine(a, a + MT_Vector3(0.0f, 0.0f, 0.3f), nodeColor);
      }
    }
  }

  /* off-mesh links as arcs: yellow both ways, orange one way, red when not
   * connected to the navmesh */
  for (int li = 0; li < (int)m_links.size(); li++) {
    const OffMeshLink &link = m_links[li];
    const MT_Vector3 a = TransformToWorldCoords(link.start);
    const MT_Vector3 b = TransformToWorldCoords(link.end);
    const MT_Vector4 linkColor = !IsOffMeshLinkConnected(li) ? MT_Vector4(1.0f, 0.1f, 0.1f, 1.0f) :
                                 link.bidirectional         ? MT_Vector4(1.0f, 0.9f, 0.1f, 1.0f) :
                                                              MT_Vector4(1.0f, 0.5f, 0.0f, 1.0f);
    const float height = 0.25f * (b - a).length() + 0.2f;
    MT_Vector3 prev = a;
    static const int SEGMENTS = 12;
    for (int k = 1; k <= SEGMENTS; k++) {
      const float t = float(k) / SEGMENTS;
      MT_Vector3 cur = a + (b - a) * t;
      cur.z() += 4.0f * height * t * (1.0f - t);
      KX_RasterizerDrawDebugLine(prev, cur, linkColor);
      prev = cur;
    }
  }
}

MT_Vector3 KX_NavMeshObject::TransformToLocalCoords(const MT_Vector3 &wpos)
{
  MT_Matrix3x3 orientation = NodeGetWorldOrientation();
  const MT_Vector3 &scaling = NodeGetWorldScaling();
  orientation.scale(scaling[0], scaling[1], scaling[2]);
  MT_Transform worldtr(NodeGetWorldPosition(), orientation);
  MT_Transform invworldtr;
  invworldtr.invert(worldtr);
  MT_Vector3 lpos = invworldtr(wpos);
  return lpos;
}

MT_Vector3 KX_NavMeshObject::TransformToWorldCoords(const MT_Vector3 &lpos)
{
  MT_Matrix3x3 orientation = NodeGetWorldOrientation();
  const MT_Vector3 &scaling = NodeGetWorldScaling();
  orientation.scale(scaling[0], scaling[1], scaling[2]);
  MT_Transform worldtr(NodeGetWorldPosition(), orientation);
  MT_Vector3 wpos = worldtr(lpos);
  return wpos;
}

int KX_NavMeshObject::StraightPath(const float *spos,
                                   const float *epos,
                                   const dtPolyRef *polys,
                                   int npolys,
                                   float *path,
                                   int maxPathLen,
                                   int options,
                                   int *pathLinks)
{
  int pathLen = 0;
  std::vector<unsigned char> pointFlags(maxPathLen);
  std::vector<dtPolyRef> pointRefs(maxPathLen);
  m_navQuery->findStraightPath(spos,
                               epos,
                               polys,
                               npolys,
                               path,
                               pointFlags.data(),
                               pointRefs.data(),
                               &pathLen,
                               maxPathLen,
                               options);
  for (int i = 0; i < pathLen; i++) {
    MT_Vector3 waypoint = DetourToWorld(&path[i * 3]);
    waypoint.getValue(&path[i * 3]);
    if (pathLinks) {
      pathLinks[i] = -1;
      if (pointFlags[i] & DT_STRAIGHTPATH_OFFMESH_CONNECTION) {
        const dtOffMeshConnection *con = m_navMesh->getOffMeshConnectionByRef(pointRefs[i]);
        if (con) {
          pathLinks[i] = (int)con->userId;
        }
      }
    }
  }
  return pathLen;
}

int KX_NavMeshObject::FindPath(const MT_Vector3 &from,
                               const MT_Vector3 &to,
                               float *path,
                               int maxPathLen,
                               const dtQueryFilter *filter,
                               int options,
                               bool *partial,
                               int *pathLinks,
                               bool anyAngle)
{
  if (!m_navQuery)
    return 0;
  ExpireCostZones();
  if (!filter)
    filter = &m_filter;
  if (partial)
    *partial = false;
  float spos[3], epos[3];
  WorldToDetour(from, spos);
  WorldToDetour(to, epos);
  dtPolyRef sPolyRef = 0, ePolyRef = 0;
  float snear[3], enear[3];
  nearestPoly(m_navQuery, spos, polyPickExt, filter, &sPolyRef, snear);
  nearestPoly(m_navQuery, epos, polyPickExt, filter, &ePolyRef, enear);
  /* the path runs on the navmesh surface: the points projected on their polygons, as UPBGE
   * 0.36 did (a goal inside its polygon would keep its own height) */
  if (sPolyRef)
    dtVcopy(spos, snear);
  if (ePolyRef)
    dtVcopy(epos, enear);
  bool goalStreamedOut = false;
  if (sPolyRef && !ePolyRef && m_streaming) {
    /* the goal tile is not loaded: head for the loaded polygon closest to it,
     * the next tiles load on the way (partial path) */
    const dtNavMesh *navmesh = m_navMesh;
    float best = FLT_MAX;
    for (int ti = 0; ti < navmesh->getMaxTiles(); ti++) {
      const dtMeshTile *tile = navmesh->getTile(ti);
      if (!tile || !tile->header)
        continue;
      const dtPolyRef base = navmesh->getPolyRefBase(tile);
      for (int i = 0; i < tile->header->polyCount; i++) {
        const dtPoly *poly = &tile->polys[i];
        if (poly->getType() == DT_POLYTYPE_OFFMESH_CONNECTION || !filter->passFilter(base | (dtPolyRef)i, tile, poly))
          continue;
        float c[3] = {0, 0, 0};
        for (int j = 0; j < poly->vertCount; j++)
          dtVadd(c, c, &tile->verts[poly->verts[j] * 3]);
        dtVscale(c, c, 1.0f / poly->vertCount);
        const float d = dtVdist2DSqr(c, epos);
        if (d < best) {
          best = d;
          ePolyRef = base | (dtPolyRef)i;
        }
      }
    }
    if (ePolyRef) {
      float closest[3];
      m_navQuery->closestPointOnPoly(ePolyRef, epos, closest, nullptr);
      dtVcopy(epos, closest);
      goalStreamedOut = true;
    }
  }
  if (!sPolyRef || !ePolyRef)
    return 0;

  std::vector<dtPolyRef> polys(maxPathLen);
  int npolys = 0;
  dtStatus status;
  if (anyAngle) {
    /* the sliced search is the one offering the any angle (raycast) option */
    status = m_navQuery->initSlicedFindPath(
        sPolyRef, ePolyRef, spos, epos, filter, DT_FINDPATH_ANY_ANGLE);
    while (dtStatusInProgress(status)) {
      status = m_navQuery->updateSlicedFindPath(1 << 20, nullptr);
    }
    if (dtStatusSucceed(status))
      status = m_navQuery->finalizeSlicedFindPath(polys.data(), &npolys, maxPathLen);
  }
  else {
    status = m_navQuery->findPath(
        sPolyRef, ePolyRef, spos, epos, filter, polys.data(), &npolys, maxPathLen);
  }
  if (!npolys)
    return 0;
  if (partial)
    *partial = (status & DT_PARTIAL_RESULT) != 0 || goalStreamedOut;
  return StraightPath(spos, epos, polys.data(), npolys, path, maxPathLen, options, pathLinks);
}

float KX_NavMeshObject::Raycast(const MT_Vector3 &from,
                                const MT_Vector3 &to,
                                const dtQueryFilter *filter,
                                bool *clear,
                                float *hitPos,
                                float *hitNormal,
                                bool *onMesh,
                                float *pathCost)
{
  if (!m_navQuery) {
    if (clear)
      *clear = false;
    if (onMesh)
      *onMesh = false;
    return 0.f;
  }
  if (!filter)
    filter = &m_filter;
  float spos[3], epos[3];
  WorldToDetour(from, spos);
  WorldToDetour(to, epos);
  dtPolyRef sPolyRef = 0;
  nearestPoly(m_navQuery, spos, polyPickExt, filter, &sPolyRef, nullptr);
  if (onMesh)
    *onMesh = sPolyRef != 0;
  float t = 0;
  bool hitWall = false;
  if (sPolyRef) {
    dtPolyRef polys[MAX_PATH_LEN];
    float dnormal[3] = {0.f, 0.f, 0.f};
    dtRaycastHit hit;
    memset(&hit, 0, sizeof(hit));
    hit.path = polys;
    hit.maxPath = MAX_PATH_LEN;
    m_navQuery->raycast(sPolyRef, spos, epos, filter, pathCost ? DT_RAYCAST_USE_COSTS : 0, &hit);
    t = hit.t;
    dtVcopy(dnormal, hit.hitNormal);
    if (pathCost)
      *pathCost = hit.pathCost * GetWorldScale();
    if (t <= 1.f) {
      /* detour uses FLT_MAX when the ray reaches the end unblocked */
      hitWall = true;
      if (hitPos) {
        float lpos[3];
        dtVlerp(lpos, spos, epos, t);
        MT_Vector3 wp = DetourToWorld(lpos);
        wp.getValue(hitPos);
      }
      if (hitNormal) {
        MT_Vector3 wn = DetourDirToWorld(dnormal);
        wn.getValue(hitNormal);
      }
    }
  }
  if (!sPolyRef) {
    /* off the navmesh: blocked at the start (0, as in UPBGE 0.36) */
    if (clear)
      *clear = false;
    return 0.f;
  }
  if (clear)
    *clear = !hitWall;
  /* the API contract is a 0..1 factor (1 = clear) */
  if (!hitWall)
    t = 1.f;
  return t;
}

int KX_NavMeshObject::GetRayPolys(const MT_Vector3 &from,
                                  const MT_Vector3 &to,
                                  const dtQueryFilter *filter,
                                  std::vector<dtPolyRef> &refs)
{
  refs.clear();
  if (!m_navQuery)
    return 0;
  if (!filter)
    filter = &m_filter;
  float spos[3], epos[3];
  WorldToDetour(from, spos);
  WorldToDetour(to, epos);
  dtPolyRef sref = 0;
  nearestPoly(m_navQuery, spos, polyPickExt, filter, &sref, nullptr);
  if (!sref)
    return 0;
  dtPolyRef polys[MAX_PATH_LEN];
  dtRaycastHit hit;
  memset(&hit, 0, sizeof(hit));
  hit.path = polys;
  hit.maxPath = MAX_PATH_LEN;
  m_navQuery->raycast(sref, spos, epos, filter, 0, &hit);
  refs.assign(polys, polys + hit.pathCount);
  return (int)refs.size();
}

void KX_NavMeshObject::WorldVecToDetour(const MT_Vector3 &wvec, float *dvec)
{
  float a[3], b[3];
  WorldToDetour(NodeGetWorldPosition(), a);
  WorldToDetour(NodeGetWorldPosition() + wvec, b);
  dtVsub(dvec, b, a);
}

bool KX_NavMeshObject::FindPolyByPosition(const MT_Vector3 &pos, dtPolyRef *ref)
{
  if (ref)
    *ref = 0;
  if (!m_navMesh)
    return false;
  const dtNavMesh *navmesh = m_navMesh;
  float dpos[3];
  WorldToDetour(pos, dpos);
  dtPolyRef best = 0;
  float bestDist = FLT_MAX;
  for (int ti = 0; ti < navmesh->getMaxTiles(); ti++) {
    const dtMeshTile *tile = navmesh->getTile(ti);
    if (!tile || !tile->header)
      continue;
    const dtPolyRef base = navmesh->getPolyRefBase(tile);
    for (unsigned int i = 0; i < tile->header->polyCount; i++) {
      const dtPoly *p = &tile->polys[i];
      if (p->vertCount < 3 || p->getType() == DT_POLYTYPE_OFFMESH_CONNECTION)
        continue;
      float verts[DT_VERTS_PER_POLYGON * 3];
      for (int j = 0; j < p->vertCount; j++)
        dtVcopy(&verts[j * 3], &tile->verts[p->verts[j] * 3]);
      if (!dtPointInPolygon(dpos, verts, p->vertCount))
        continue;
      float h;
      if (!m_navQuery || !dtStatusSucceed(m_navQuery->getPolyHeight(base | (dtPolyRef)i, dpos, &h)))
        continue;
      const float dist = fabsf(h - dpos[1]);
      if (dist < bestDist) {
        bestDist = dist;
        best = base | (dtPolyRef)i;
      }
    }
  }
  if (ref)
    *ref = best;
  return best != 0;
}

bool KX_NavMeshObject::FindNearestPoint(const MT_Vector3 &pos,
                                        const MT_Vector3 &halfExtents,
                                        const dtQueryFilter *filter,
                                        MT_Vector3 &result)
{
  if (!m_navQuery)
    return false;
  if (!filter)
    filter = &m_filter;
  const float scale = GetWorldScale();
  /* world axes (z up) to detour axes (y up) */
  float dext[3] = {halfExtents[0] / scale, halfExtents[2] / scale, halfExtents[1] / scale};
  float dpos[3], dnearest[3];
  WorldToDetour(pos, dpos);
  dtPolyRef ref = 0;
  nearestPoly(m_navQuery, dpos, dext, filter, &ref, dnearest);
  if (!ref)
    return false;
  result = DetourToWorld(dnearest);
  return true;
}

bool KX_NavMeshObject::FindDistanceToWall(const MT_Vector3 &pos,
                                          float maxRadius,
                                          const dtQueryFilter *filter,
                                          float *hitDist,
                                          float *hitPos,
                                          float *hitNormal,
                                          bool *wallFound)
{
  if (!m_navQuery)
    return false;
  if (!filter)
    filter = &m_filter;
  const float scale = GetWorldScale();
  const float dmaxRadius = maxRadius / scale;
  float dpos[3];
  WorldToDetour(pos, dpos);
  dtPolyRef ref = 0;
  nearestPoly(m_navQuery, dpos, polyPickExt, filter, &ref, nullptr);
  if (!ref)
    return false;
  float ddist = 0.f;
  float dposOut[3] = {0.f, 0.f, 0.f};
  float dnormal[3] = {0.f, 0.f, 0.f};
  m_navQuery->findDistanceToWall(ref, dpos, dmaxRadius, filter, &ddist, dposOut, dnormal);
  /* walls are vertical: detour's normal points from the hit to pos and tilts
   * with any height difference, keep only its horizontal part */
  dnormal[1] = 0.f;
  /* detour reports the full search radius when no wall is within reach */
  const bool found = ddist < dmaxRadius - FLT_EPSILON;
  if (wallFound)
    *wallFound = found;
  if (hitDist)
    *hitDist = ddist * scale;
  if (hitPos) {
    MT_Vector3 wp = DetourToWorld(found ? dposOut : dpos);
    wp.getValue(hitPos);
  }
  if (hitNormal) {
    MT_Vector3 wn = DetourDirToWorld(dnormal);
    wn.getValue(hitNormal);
  }
  return true;
}

/* Random source for detour's random queries: a plain function pointer, so the
 * generator is shared by every navmesh (seedRandom() makes runs repeatable). */
static std::mt19937 &navmesh_rng()
{
  static std::mt19937 rng(5489u);
  return rng;
}

static float navmesh_frand()
{
  /* 24 random bits: uniform in [0, 1) as detour requires */
  return float(navmesh_rng()() >> 8) * (1.0f / 16777216.0f);
}

void KX_NavMeshObject::SeedRandom(unsigned int seed)
{
  navmesh_rng().seed(seed);
}

bool KX_NavMeshObject::FindRandomPoint(const dtQueryFilter *filter, MT_Vector3 &result)
{
  if (!m_navQuery)
    return false;
  if (!filter)
    filter = &m_filter;
  dtPolyRef ref = 0;
  float dpos[3];
  if (dtStatusFailed(m_navQuery->findRandomPoint(filter, navmesh_frand, &ref, dpos)) || !ref)
    return false;
  result = DetourToWorld(dpos);
  return true;
}

bool KX_NavMeshObject::FindRandomPointAroundCircle(const MT_Vector3 &center,
                                                   float radius,
                                                   const dtQueryFilter *filter,
                                                   MT_Vector3 &result)
{
  if (!m_navQuery)
    return false;
  if (!filter)
    filter = &m_filter;
  float dcenter[3], dnearest[3];
  WorldToDetour(center, dcenter);
  dtPolyRef startRef = 0;
  nearestPoly(m_navQuery, dcenter, polyPickExt, filter, &startRef, dnearest);
  if (!startRef)
    return false;
  dtPolyRef ref = 0;
  float dpos[3];
  if (dtStatusFailed(m_navQuery->findRandomPointAroundCircle(
          startRef, dnearest, radius / GetWorldScale(), filter, navmesh_frand, &ref, dpos)) ||
      !ref)
    return false;
  result = DetourToWorld(dpos);
  return true;
}

KX_NavMeshObject::PolyInfo KX_NavMeshObject::GetPolyInfo(dtPolyRef ref, float cost)
{
  PolyInfo info;
  info.flags = 0;
  info.area = 0;
  info.cost = cost * GetWorldScale();
  const dtMeshTile *tile = nullptr;
  const dtPoly *poly = nullptr;
  if (dtStatusFailed(m_navMesh->getTileAndPolyByRef(ref, &tile, &poly)))
    return info;
  float c[3] = {0.f, 0.f, 0.f};
  for (int j = 0; j < poly->vertCount; j++)
    dtVadd(c, c, &tile->verts[poly->verts[j] * 3]);
  dtVscale(c, c, 1.0f / std::max(1, (int)poly->vertCount));
  float h;
  if (dtStatusSucceed(m_navQuery->getPolyHeight(ref, c, &h)))
    c[1] = h;
  info.center = DetourToWorld(c);
  info.flags = poly->flags;
  info.area = poly->getArea();
  return info;
}

int KX_NavMeshObject::FindPolysAroundShape(const std::vector<MT_Vector3> &shape,
                                           const dtQueryFilter *filter,
                                           std::vector<PolyInfo> &polys)
{
  polys.clear();
  if (!m_navQuery || shape.size() < 3)
    return 0;
  if (!filter)
    filter = &m_filter;
  std::vector<float> verts(shape.size() * 3);
  MT_Vector3 centroid(0.0f, 0.0f, 0.0f);
  for (size_t i = 0; i < shape.size(); i++) {
    WorldToDetour(shape[i], &verts[3 * i]);
    centroid += shape[i];
  }
  centroid /= float(shape.size());
  float dcentroid[3], dnearest[3];
  WorldToDetour(centroid, dcentroid);
  dtPolyRef startRef = 0;
  nearestPoly(m_navQuery, dcentroid, polyPickExt, filter, &startRef, dnearest);
  if (!startRef)
    return 0;
  static const int MAX_RESULT = 512;
  dtPolyRef refs[MAX_RESULT];
  float costs[MAX_RESULT];
  int count = 0;
  m_navQuery->findPolysAroundShape(
      startRef, verts.data(), int(shape.size()), filter, refs, nullptr, costs, &count, MAX_RESULT);
  for (int i = 0; i < count; i++)
    polys.push_back(GetPolyInfo(refs[i], costs[i]));
  return (int)polys.size();
}

int KX_NavMeshObject::GetWallSegments(const MT_Vector3 &position,
                                      float radius,
                                      const dtQueryFilter *filter,
                                      std::vector<std::pair<MT_Vector3, MT_Vector3>> &walls)
{
  walls.clear();
  if (!m_navQuery)
    return 0;
  if (!filter)
    filter = &m_filter;
  const float scale = GetWorldScale();
  float dpos[3], dnearest[3];
  WorldToDetour(position, dpos);
  dtPolyRef startRef = 0;
  nearestPoly(m_navQuery, dpos, polyPickExt, filter, &startRef, dnearest);
  if (!startRef)
    return 0;
  /* the polygons around without overlapping each other, like a local boundary */
  static const int MAX_POLYS = 64;
  dtPolyRef refs[MAX_POLYS];
  int npolys = 0;
  m_navQuery->findLocalNeighbourhood(startRef, dnearest, radius / scale, filter, refs, nullptr, &npolys, MAX_POLYS);
  const float r2 = dtSqr(radius / scale);
  for (int i = 0; i < npolys; i++) {
    static const int MAX_SEGS = DT_VERTS_PER_POLYGON * 2;
    float segs[MAX_SEGS * 6];
    dtPolyRef segRefs[MAX_SEGS];
    int nsegs = 0;
    m_navQuery->getPolyWallSegments(refs[i], filter, segs, segRefs, &nsegs, MAX_SEGS);
    for (int k = 0; k < nsegs; k++) {
      if (segRefs[k] != 0)
        continue;
      float t;
      if (dtDistancePtSegSqr2D(dnearest, &segs[k * 6], &segs[k * 6 + 3], t) > r2)
        continue;
      walls.push_back(std::make_pair(DetourToWorld(&segs[k * 6]), DetourToWorld(&segs[k * 6 + 3])));
    }
  }
  return (int)walls.size();
}

int KX_NavMeshObject::FindPolysAroundCircle(const MT_Vector3 &center,
                                            float radius,
                                            const dtQueryFilter *filter,
                                            std::vector<PolyInfo> &polys)
{
  polys.clear();
  if (!m_navQuery)
    return 0;
  if (!filter)
    filter = &m_filter;
  float dcenter[3], dnearest[3];
  WorldToDetour(center, dcenter);
  dtPolyRef startRef = 0;
  nearestPoly(m_navQuery, dcenter, polyPickExt, filter, &startRef, dnearest);
  if (!startRef)
    return 0;
  static const int MAX_RESULT = 512;
  dtPolyRef refs[MAX_RESULT];
  float costs[MAX_RESULT];
  int count = 0;
  const float scale = GetWorldScale();
  m_navQuery->findPolysAroundCircle(
      startRef, dnearest, radius / scale, filter, refs, nullptr, costs, &count, MAX_RESULT);
  for (int i = 0; i < count; i++) {
    const dtMeshTile *tile = nullptr;
    const dtPoly *poly = nullptr;
    if (dtStatusFailed(m_navMesh->getTileAndPolyByRef(refs[i], &tile, &poly)) ||
        poly->getType() == DT_POLYTYPE_OFFMESH_CONNECTION)
      continue;
    float c[3] = {0.f, 0.f, 0.f};
    for (int j = 0; j < poly->vertCount; j++)
      dtVadd(c, c, &tile->verts[poly->verts[j] * 3]);
    dtVscale(c, c, 1.0f / poly->vertCount);
    float h;
    if (dtStatusSucceed(m_navQuery->getPolyHeight(refs[i], c, &h)))
      c[1] = h;
    PolyInfo info;
    info.center = DetourToWorld(c);
    info.flags = poly->flags;
    info.area = poly->getArea();
    info.cost = costs[i] * scale;
    polys.push_back(info);
  }
  return (int)polys.size();
}

bool KX_NavMeshObject::MoveAlongSurface(const MT_Vector3 &start,
                                        const MT_Vector3 &end,
                                        const dtQueryFilter *filter,
                                        MT_Vector3 &result)
{
  if (!m_navQuery)
    return false;
  if (!filter)
    filter = &m_filter;
  float dstart[3], dend[3], dnearest[3];
  WorldToDetour(start, dstart);
  WorldToDetour(end, dend);
  dtPolyRef startRef = 0;
  nearestPoly(m_navQuery, dstart, polyPickExt, filter, &startRef, dnearest);
  if (!startRef)
    return false;
  static const int MAX_VISITED = 64;
  dtPolyRef visited[MAX_VISITED];
  int nvisited = 0;
  float dres[3];
  if (dtStatusFailed(m_navQuery->moveAlongSurface(
          startRef, dnearest, dend, filter, dres, visited, &nvisited, MAX_VISITED)))
    return false;
  /* the result keeps the start height: put it on the surface it ended on */
  float h;
  if (nvisited > 0 && dtStatusSucceed(m_navQuery->getPolyHeight(visited[nvisited - 1], dres, &h)))
    dres[1] = h;
  result = DetourToWorld(dres);
  return true;
}

void KX_NavMeshObject::DrawPath(const float *path, int pathLen, const MT_Vector4 &color)
{
  MT_Vector3 a, b;
  for (int i = 0; i < pathLen - 1; i++) {
    a.setValue(&path[3 * i]);
    b.setValue(&path[3 * (i + 1)]);
    KX_RasterizerDrawDebugLine(a, b, color);
  }
}

#ifdef WITH_PYTHON
//----------------------------------------------------------------------------
// Python

/* Parse an optional includeFlags/excludeFlags argument: missing or None
 * keeps the navmesh filter value (-1), otherwise an int within 0..65535. */
static bool navmesh_parse_flags(PyObject *value, const char *func, const char *name, int *r_flags)
{
  *r_flags = -1;
  if (value == nullptr || value == Py_None) {
    return true;
  }
  const long flags = PyLong_AsLong(value);
  if (flags == -1 && PyErr_Occurred()) {
    PyErr_Format(PyExc_TypeError, "%s(%s): expected an int or None", func, name);
    return false;
  }
  if (flags < 0 || flags > 0xffff) {
    PyErr_Format(PyExc_ValueError, "%s(%s): flags must be within 0..65535", func, name);
    return false;
  }
  *r_flags = (int)flags;
  return true;
}

/* Query filter calling python functions (DT_VIRTUAL_QUERYFILTER):
 *   passFunction(center, area, flags) -> bool, polygons it rejects are not used
 *   costFunction(start, end, area, flags) -> float, multiplier of the segment cost
 * Positions are world space. An exception (or a bad return value) stops the
 * query: the filter then rejects everything and the caller raises it. */
class KX_PythonQueryFilter : public dtQueryFilter {
 public:
  KX_PythonQueryFilter(const dtQueryFilter &base,
                       KX_NavMeshObject *navmesh,
                       PyObject *passFunction,
                       PyObject *costFunction)
      : dtQueryFilter(base),
        m_navmesh(navmesh),
        m_passFunction(passFunction),
        m_costFunction(costFunction),
        m_failed(false)
  {
  }

  bool Failed() const
  {
    return m_failed;
  }

  bool passFilter(const dtPolyRef ref, const dtMeshTile *tile, const dtPoly *poly) const override
  {
    if (m_failed || !dtQueryFilter::passFilter(ref, tile, poly))
      return false;
    if (!m_passFunction)
      return true;
    float c[3] = {0.0f, 0.0f, 0.0f};
    for (int j = 0; j < poly->vertCount; j++)
      dtVadd(c, c, &tile->verts[poly->verts[j] * 3]);
    dtVscale(c, c, 1.0f / std::max(1, (int)poly->vertCount));
    PyObject *result = PyObject_CallFunction(m_passFunction,
                                             "Nii",
                                             PyObjectFrom(m_navmesh->DetourToWorld(c)),
                                             (int)poly->getArea(),
                                             (int)poly->flags);
    if (!result) {
      m_failed = true;
      return false;
    }
    const int pass = PyObject_IsTrue(result);
    Py_DECREF(result);
    if (pass < 0) {
      m_failed = true;
      return false;
    }
    return pass != 0;
  }

  float getCost(const float *pa,
                const float *pb,
                const dtPolyRef prevRef,
                const dtMeshTile *prevTile,
                const dtPoly *prevPoly,
                const dtPolyRef curRef,
                const dtMeshTile *curTile,
                const dtPoly *curPoly,
                const dtPolyRef nextRef,
                const dtMeshTile *nextTile,
                const dtPoly *nextPoly) const override
  {
    const float cost = dtQueryFilter::getCost(
        pa, pb, prevRef, prevTile, prevPoly, curRef, curTile, curPoly, nextRef, nextTile, nextPoly);
    if (!m_costFunction || m_failed)
      return cost;
    PyObject *result = PyObject_CallFunction(m_costFunction,
                                             "NNii",
                                             PyObjectFrom(m_navmesh->DetourToWorld(pa)),
                                             PyObjectFrom(m_navmesh->DetourToWorld(pb)),
                                             (int)curPoly->getArea(),
                                             (int)curPoly->flags);
    if (!result) {
      m_failed = true;
      return FLT_MAX;
    }
    const double factor = PyFloat_AsDouble(result);
    Py_DECREF(result);
    if (factor == -1.0 && PyErr_Occurred()) {
      m_failed = true;
      return FLT_MAX;
    }
    if (!(factor >= 0.0) || !std::isfinite(factor)) {
      PyErr_SetString(PyExc_ValueError, "costFunction must return a finite value >= 0");
      m_failed = true;
      return FLT_MAX;
    }
    return cost * (float)factor;
  }

 private:
  KX_NavMeshObject *m_navmesh;
  PyObject *m_passFunction;
  PyObject *m_costFunction;
  mutable bool m_failed;
};

static bool navmesh_check_callable(PyObject *func, const char *name)
{
  if (func && func != Py_None && !PyCallable_Check(func)) {
    PyErr_Format(PyExc_TypeError, "%s must be callable or None", name);
    return false;
  }
  return true;
}

/* Filter for one query: the navmesh filter with the given flags overridden,
 * or nullptr (use the navmesh filter) when none is given. */
static const dtQueryFilter *navmesh_filter_override(const dtQueryFilter &base,
                                                    int includeFlags,
                                                    int excludeFlags,
                                                    dtQueryFilter &r_filter)
{
  if (includeFlags < 0 && excludeFlags < 0) {
    return nullptr;
  }
  r_filter = base;
  if (includeFlags >= 0)
    r_filter.setIncludeFlags((unsigned short)includeFlags);
  if (excludeFlags >= 0)
    r_filter.setExcludeFlags((unsigned short)excludeFlags);
  return &r_filter;
}

/* wrap the query filter in a python filter when callbacks are given */
#define NAVMESH_PYTHON_FILTER(pass, cost) \
  std::unique_ptr<KX_PythonQueryFilter> pyfilter; \
  if ((pass && pass != Py_None) || (cost && cost != Py_None)) { \
    pyfilter.reset(new KX_PythonQueryFilter(filter ? *filter : m_filter, \
                                            this, \
                                            pass != Py_None ? pass : nullptr, \
                                            cost != Py_None ? cost : nullptr)); \
    filter = pyfilter.get(); \
  }

/* a python callback raised: stop with its exception */
#define NAVMESH_PYTHON_FILTER_CHECK() \
  if (pyfilter && pyfilter->Failed()) { \
    if (!PyErr_Occurred()) \
      PyErr_SetString(PyExc_RuntimeError, "navmesh query callback failed"); \
    return nullptr; \
  }

PyObject *KX_NavMeshObject::game_object_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
  /* Legacy subclassing: if an existing object is passed as argument, delegate to py_base_new. */
  if (PyTuple_GET_SIZE(args) > 0) {
    return py_base_new(type, args, kwds);
  }

  KX_NavMeshObject *obj = new KX_NavMeshObject();

  PyObject *proxy = py_base_new(type, PyTuple_Pack(1, obj->GetProxy()), kwds);
  if (!proxy) {
    delete obj;
    return nullptr;
  }

  return proxy;
}

PyTypeObject KX_NavMeshObject::Type = {PyVarObject_HEAD_INIT(nullptr, 0) "KX_NavMeshObject",
                                       sizeof(EXP_PyObjectPlus_Proxy),
                                       0,
                                       py_base_dealloc,
                                       0,
                                       0,
                                       0,
                                       0,
                                       py_base_repr,
                                       0,
                                       0,
                                       0,
                                       0,
                                       0,
                                       0,
                                       0,
                                       0,
                                       0,
                                       Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE,
                                       0,
                                       0,
                                       0,
                                       0,
                                       0,
                                       0,
                                       0,
                                       Methods,
                                       0,
                                       0,
                                       &KX_GameObject::Type,
                                       0,
                                       0,
                                       0,
                                       0,
                                       0,
                                       0,
                                       game_object_new};

PyAttributeDef KX_NavMeshObject::Attributes[] = {
    EXP_PYATTRIBUTE_RW_FUNCTION("includeFlags", KX_NavMeshObject, pyattr_get_includeFlags, pyattr_set_includeFlags),
    EXP_PYATTRIBUTE_RW_FUNCTION("excludeFlags", KX_NavMeshObject, pyattr_get_excludeFlags, pyattr_set_excludeFlags),
    EXP_PYATTRIBUTE_RO_FUNCTION("tileCount", KX_NavMeshObject, pyattr_get_tileCount),
    EXP_PYATTRIBUTE_RO_FUNCTION("streamedTileCount", KX_NavMeshObject, pyattr_get_streamedTileCount),
    EXP_PYATTRIBUTE_RO_FUNCTION("pendingTiles", KX_NavMeshObject, pyattr_get_pendingTiles),
    EXP_PYATTRIBUTE_BOOL_RW("asyncRebuild", KX_NavMeshObject, m_asyncRebuild),
    EXP_PYATTRIBUTE_INT_RW("crowdMaxAgents", 1, 4096, true, KX_NavMeshObject, m_crowdMaxAgents),
    EXP_PYATTRIBUTE_RO_FUNCTION("flagNames", KX_NavMeshObject, pyattr_get_flagNames),
    EXP_PYATTRIBUTE_RO_FUNCTION("areaNames", KX_NavMeshObject, pyattr_get_areaNames),
    EXP_PYATTRIBUTE_RO_FUNCTION("agentRadius", KX_NavMeshObject, pyattr_get_agentRadius),
    EXP_PYATTRIBUTE_RO_FUNCTION("navmeshGroup", KX_NavMeshObject, pyattr_get_navmeshGroup),
    EXP_PYATTRIBUTE_RO_FUNCTION("obstacleCount", KX_NavMeshObject, pyattr_get_obstacleCount),
    EXP_PYATTRIBUTE_NULL  // Sentinel
};

PyObject *KX_NavMeshObject::pyattr_get_includeFlags(EXP_PyObjectPlus *self_v,
                                                    const EXP_PYATTRIBUTE_DEF *attrdef)
{
  KX_NavMeshObject *self = static_cast<KX_NavMeshObject *>(self_v);
  (void)attrdef;
  return PyLong_FromLong(self->m_filter.getIncludeFlags());
}

int KX_NavMeshObject::pyattr_set_includeFlags(EXP_PyObjectPlus *self_v,
                                              const EXP_PYATTRIBUTE_DEF *attrdef,
                                              PyObject *value)
{
  KX_NavMeshObject *self = static_cast<KX_NavMeshObject *>(self_v);
  (void)attrdef;
  const int flags = PyLong_AsLong(value);
  if (flags == -1 && PyErr_Occurred()) {
    PyErr_SetString(PyExc_TypeError, "includeFlags = int: expected an int");
    return PY_SET_ATTR_FAIL;
  }
  if (flags < 0 || flags > 0xffff) {
    PyErr_SetString(PyExc_ValueError, "includeFlags: value must be within 0..65535");
    return PY_SET_ATTR_FAIL;
  }
  self->m_filter.setIncludeFlags((unsigned short)flags);
  return PY_SET_ATTR_SUCCESS;
}

PyObject *KX_NavMeshObject::pyattr_get_excludeFlags(EXP_PyObjectPlus *self_v,
                                                    const EXP_PYATTRIBUTE_DEF *attrdef)
{
  KX_NavMeshObject *self = static_cast<KX_NavMeshObject *>(self_v);
  (void)attrdef;
  return PyLong_FromLong(self->m_filter.getExcludeFlags());
}

int KX_NavMeshObject::pyattr_set_excludeFlags(EXP_PyObjectPlus *self_v,
                                              const EXP_PYATTRIBUTE_DEF *attrdef,
                                              PyObject *value)
{
  KX_NavMeshObject *self = static_cast<KX_NavMeshObject *>(self_v);
  (void)attrdef;
  const int flags = PyLong_AsLong(value);
  if (flags == -1 && PyErr_Occurred()) {
    PyErr_SetString(PyExc_TypeError, "excludeFlags = int: expected an int");
    return PY_SET_ATTR_FAIL;
  }
  if (flags < 0 || flags > 0xffff) {
    PyErr_SetString(PyExc_ValueError, "excludeFlags: value must be within 0..65535");
    return PY_SET_ATTR_FAIL;
  }
  self->m_filter.setExcludeFlags((unsigned short)flags);
  return PY_SET_ATTR_SUCCESS;
}

// EXP_PYMETHODTABLE_NOARGS(KX_GameObject, getD),
PyMethodDef KX_NavMeshObject::Methods[] = {
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, findPath),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, findNearestPoint),
    EXP_PYMETHODTABLE(KX_NavMeshObject, getPolyFlags),
    EXP_PYMETHODTABLE(KX_NavMeshObject, setPolyFlags),
    EXP_PYMETHODTABLE(KX_NavMeshObject, getPolyArea),
    EXP_PYMETHODTABLE(KX_NavMeshObject, setPolyArea),
    EXP_PYMETHODTABLE(KX_NavMeshObject, getAreaCost),
    EXP_PYMETHODTABLE(KX_NavMeshObject, setAreaCost),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, findDistanceToWall),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, formationSlots),
    EXP_PYMETHODTABLE(KX_NavMeshObject, setStreaming),
    EXP_PYMETHODTABLE(KX_NavMeshObject, updateStreaming),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, findCover),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, findPolysAroundShape),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, pruneUnreachable),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, findSmoothPath),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, findNearestTarget),
    EXP_PYMETHODTABLE(KX_NavMeshObject, getObstacleState),
    EXP_PYMETHODTABLE_NOARGS(KX_NavMeshObject, getStats),
    EXP_PYMETHODTABLE(KX_NavMeshObject, flagsFromNames),
    EXP_PYMETHODTABLE(KX_NavMeshObject, areaFromName),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, getWallSegments),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, pathDistance),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, reachable),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, findPaths),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, addCostZone),
    EXP_PYMETHODTABLE(KX_NavMeshObject, removeCostZone),
    EXP_PYMETHODTABLE_NOARGS(KX_NavMeshObject, getCostZones),
    EXP_PYMETHODTABLE_NOARGS(KX_NavMeshObject, getNavMeshData),
    EXP_PYMETHODTABLE(KX_NavMeshObject, setNavMeshData),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, requestPath),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, pollPath),
    EXP_PYMETHODTABLE(KX_NavMeshObject, cancelPath),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, buildTiled),
    EXP_PYMETHODTABLE(KX_NavMeshObject, rebuildTiles),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, addObstacle),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, addBoxObstacle),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, moveObstacle),
    EXP_PYMETHODTABLE(KX_NavMeshObject, removeObstacle),
    EXP_PYMETHODTABLE_NOARGS(KX_NavMeshObject, getOffMeshLinks),
    EXP_PYMETHODTABLE(KX_NavMeshObject, setOffMeshLinkFlags),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, findRandomPoint),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, findRandomPointAroundCircle),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, findPolysAroundCircle),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, moveAlongSurface),
    EXP_PYMETHODTABLE(KX_NavMeshObject, seedRandom),
    EXP_PYMETHODTABLE_KEYWORDS(KX_NavMeshObject, raycast),
    EXP_PYMETHODTABLE(KX_NavMeshObject, draw),
    EXP_PYMETHODTABLE(KX_NavMeshObject, rebuild),
    {nullptr, nullptr}  // Sentinel
};

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    findPath,
                    "findPath(start, goal, options=0, includeFlags=None, excludeFlags=None, info=False): find path from start to goal points\n"
                    "Returns a path as list of points; with info=True a dict {'points', 'partial',\n"
                    "'offMeshLinks'} (off-mesh link starting at each point, or -1), None if unreachable\n"
                    "options: 0, PATH_AREA_CROSSINGS or PATH_ALL_CROSSINGS\n")
{
  PyObject *ob_from, *ob_to, *ob_include = nullptr, *ob_exclude = nullptr;
  PyObject *passFunction = nullptr, *costFunction = nullptr;
  int options = 0, includeFlags = -1, excludeFlags = -1, info = 0;
  static const char *kwlist[] = {"start",
                                 "goal",
                                 "options",
                                 "includeFlags",
                                 "excludeFlags",
                                 "info",
                                 "passFunction",
                                 "costFunction",
                                 "anyAngle",
                                 nullptr};
  int anyAngle = 0;
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "OO|iOOpOOp:findPath",
                                   const_cast<char **>(kwlist),
                                   &ob_from,
                                   &ob_to,
                                   &options,
                                   &ob_include,
                                   &ob_exclude,
                                   &info,
                                   &passFunction,
                                   &costFunction,
                                   &anyAngle))
    return nullptr;
  if (!navmesh_check_callable(passFunction, "findPath(passFunction)") ||
      !navmesh_check_callable(costFunction, "findPath(costFunction)"))
    return nullptr;
  if (options != 0 && options != PATH_AREA_CROSSINGS && options != PATH_ALL_CROSSINGS) {
    PyErr_Format(PyExc_ValueError, "findPath(options): invalid options value %d", options);
    return nullptr;
  }
  if (!navmesh_parse_flags(ob_include, "findPath", "includeFlags", &includeFlags) ||
      !navmesh_parse_flags(ob_exclude, "findPath", "excludeFlags", &excludeFlags))
    return nullptr;
  MT_Vector3 from, to;
  if (!PyVecTo(ob_from, from) || !PyVecTo(ob_to, to))
    return nullptr;

  dtQueryFilter filterOverride;
  const dtQueryFilter *filter = navmesh_filter_override(
      m_filter, includeFlags, excludeFlags, filterOverride);

  bool partial = false;
  float path[MAX_PATH_LEN * 3];
  int links[MAX_PATH_LEN];
  NAVMESH_PYTHON_FILTER(passFunction, costFunction)
  int pathLen = FindPath(
      from, to, path, MAX_PATH_LEN, filter, options, &partial, links, anyAngle != 0);
  NAVMESH_PYTHON_FILTER_CHECK()

  if (info && pathLen == 0)
    Py_RETURN_NONE;

  PyObject *pathList = PyList_New(pathLen);
  for (int i = 0; i < pathLen; i++) {
    MT_Vector3 point(&path[3 * i]);
    PyList_SET_ITEM(pathList, i, PyObjectFrom(point));
  }

  if (info) {
    PyObject *linkList = PyList_New(pathLen);
    for (int i = 0; i < pathLen; i++) {
      PyList_SET_ITEM(linkList, i, PyLong_FromLong(links[i]));
    }
    return Py_BuildValue("{s:N,s:O,s:N}",
                         "points",
                         pathList,
                         "partial",
                         partial ? Py_True : Py_False,
                         "offMeshLinks",
                         linkList);
  }

  return pathList;
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    findNearestPoint,
                    "findNearestPoint(pos, halfExtents=(2, 4, 2), includeFlags=None, excludeFlags=None):\n"
                    "Returns the closest point on the navigation mesh as a Vector, or None\n")
{
  PyObject *ob_pos, *ob_ext = nullptr, *ob_include = nullptr, *ob_exclude = nullptr;
  int includeFlags = -1, excludeFlags = -1;
  static const char *kwlist[] = {"pos", "halfExtents", "includeFlags", "excludeFlags", nullptr};
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "O|OOO:findNearestPoint",
                                   const_cast<char **>(kwlist),
                                   &ob_pos,
                                   &ob_ext,
                                   &ob_include,
                                   &ob_exclude))
    return nullptr;
  if (!navmesh_parse_flags(ob_include, "findNearestPoint", "includeFlags", &includeFlags) ||
      !navmesh_parse_flags(ob_exclude, "findNearestPoint", "excludeFlags", &excludeFlags))
    return nullptr;
  MT_Vector3 pos, ext(2.f, 2.f, 4.f);
  if (!PyVecTo(ob_pos, pos))
    return nullptr;
  if (ob_ext && ob_ext != Py_None && !PyVecTo(ob_ext, ext))
    return nullptr;
  if (ext[0] <= 0.f || ext[1] <= 0.f || ext[2] <= 0.f) {
    PyErr_SetString(PyExc_ValueError, "findNearestPoint(halfExtents): values must be > 0");
    return nullptr;
  }

  dtQueryFilter filterOverride;
  const dtQueryFilter *filter = navmesh_filter_override(
      m_filter, includeFlags, excludeFlags, filterOverride);

  MT_Vector3 result;
  if (!FindNearestPoint(pos, ext, filter, result))
    Py_RETURN_NONE;
  return PyObjectFrom(result);
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    getPolyFlags,
                    "getPolyFlags(pos): flags of the polygon under pos (None if not on the mesh)\n")
{
  PyObject *ob_pos;
  if (!PyArg_ParseTuple(args, "O:getPolyFlags", &ob_pos))
    return nullptr;
  MT_Vector3 pos;
  if (!PyVecTo(ob_pos, pos))
    return nullptr;
  dtPolyRef ref;
  if (!FindPolyByPosition(pos, &ref))
    Py_RETURN_NONE;
  unsigned short flags = 0;
  if (!dtStatusSucceed(m_navMesh->getPolyFlags(ref, &flags)))
    Py_RETURN_NONE;
  return PyLong_FromLong(flags);
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    setPolyFlags,
                    "setPolyFlags(pos, flags): set the flags of the polygon under pos (0 blocks everyone)\n"
                    "Returns whether the polygon was found and updated\n")
{
  PyObject *ob_pos;
  int flags;
  if (!PyArg_ParseTuple(args, "Oi:setPolyFlags", &ob_pos, &flags))
    return nullptr;
  if (flags < 0 || flags > 0xffff) {
    PyErr_Format(PyExc_ValueError, "setPolyFlags: flags must be within 0..65535");
    return nullptr;
  }
  MT_Vector3 pos;
  if (!PyVecTo(ob_pos, pos))
    return nullptr;
  dtPolyRef ref;
  if (!FindPolyByPosition(pos, &ref))
    Py_RETURN_FALSE;
  return PyBool_FromLong(dtStatusSucceed(m_navMesh->setPolyFlags(ref, (unsigned short)flags)));
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    getPolyArea,
                    "getPolyArea(pos): area id of the polygon under pos (None if not on the mesh)\n")
{
  PyObject *ob_pos;
  if (!PyArg_ParseTuple(args, "O:getPolyArea", &ob_pos))
    return nullptr;
  MT_Vector3 pos;
  if (!PyVecTo(ob_pos, pos))
    return nullptr;
  dtPolyRef ref;
  if (!FindPolyByPosition(pos, &ref))
    Py_RETURN_NONE;
  unsigned char area = 0;
  if (!dtStatusSucceed(m_navMesh->getPolyArea(ref, &area)))
    Py_RETURN_NONE;
  return PyLong_FromLong(area);
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    setPolyArea,
                    "setPolyArea(pos, area): set the area id (0..63) of the polygon under pos\n"
                    "Returns whether the polygon was found and updated\n")
{
  PyObject *ob_pos;
  int area;
  if (!PyArg_ParseTuple(args, "Oi:setPolyArea", &ob_pos, &area))
    return nullptr;
  if (area < 0 || area >= DT_MAX_AREAS) {
    PyErr_Format(PyExc_ValueError, "setPolyArea: area must be within 0..%d", DT_MAX_AREAS - 1);
    return nullptr;
  }
  MT_Vector3 pos;
  if (!PyVecTo(ob_pos, pos))
    return nullptr;
  dtPolyRef ref;
  if (!FindPolyByPosition(pos, &ref))
    Py_RETURN_FALSE;
  return PyBool_FromLong(dtStatusSucceed(m_navMesh->setPolyArea(ref, (unsigned char)area)));
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    getAreaCost,
                    "getAreaCost(area): cost multiplier of an area id (0..63)\n")
{
  int area;
  if (!PyArg_ParseTuple(args, "i:getAreaCost", &area))
    return nullptr;
  if (area < 0 || area >= DT_MAX_AREAS) {
    PyErr_Format(PyExc_ValueError, "getAreaCost: area must be within 0..%d", DT_MAX_AREAS - 1);
    return nullptr;
  }
  return PyFloat_FromDouble(m_filter.getAreaCost(area));
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    setAreaCost,
                    "setAreaCost(area, cost): set the cost multiplier of an area id (0..63)\n")
{
  int area;
  float cost;
  if (!PyArg_ParseTuple(args, "if:setAreaCost", &area, &cost))
    return nullptr;
  if (area < 0 || area >= DT_MAX_AREAS) {
    PyErr_Format(PyExc_ValueError, "setAreaCost: area must be within 0..%d", DT_MAX_AREAS - 1);
    return nullptr;
  }
  if (cost < 0.f || !isfinite(cost)) {
    PyErr_SetString(PyExc_ValueError, "setAreaCost: cost must be a finite value >= 0");
    return nullptr;
  }
  m_filter.setAreaCost(area, cost);
  Py_RETURN_NONE;
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    findDistanceToWall,
                    "findDistanceToWall(pos, maxRadius=2.0, includeFlags=None, excludeFlags=None):\n"
                    "Returns (distance, position, normal) to the nearest wall filtered by the query\n"
                    "flags, (maxRadius, None, None) if no wall is within maxRadius, or None if pos\n"
                    "is not over the navigation mesh\n")
{
  PyObject *ob_pos, *ob_include = nullptr, *ob_exclude = nullptr;
  float maxRadius = 2.0f;
  int includeFlags = -1, excludeFlags = -1;
  static const char *kwlist[] = {"pos", "maxRadius", "includeFlags", "excludeFlags", nullptr};
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "O|fOO:findDistanceToWall",
                                   const_cast<char **>(kwlist),
                                   &ob_pos,
                                   &maxRadius,
                                   &ob_include,
                                   &ob_exclude))
    return nullptr;
  if (!navmesh_parse_flags(ob_include, "findDistanceToWall", "includeFlags", &includeFlags) ||
      !navmesh_parse_flags(ob_exclude, "findDistanceToWall", "excludeFlags", &excludeFlags))
    return nullptr;
  if (!(maxRadius > 0.f) || !isfinite(maxRadius)) {
    PyErr_SetString(PyExc_ValueError, "findDistanceToWall(maxRadius): must be a finite value > 0");
    return nullptr;
  }
  MT_Vector3 pos;
  if (!PyVecTo(ob_pos, pos))
    return nullptr;

  dtQueryFilter filterOverride;
  const dtQueryFilter *filter = navmesh_filter_override(
      m_filter, includeFlags, excludeFlags, filterOverride);

  float dist = 0.f, hitPos[3], hitNormal[3];
  bool wallFound = false;
  if (!FindDistanceToWall(pos, maxRadius, filter, &dist, hitPos, hitNormal, &wallFound))
    Py_RETURN_NONE;

  if (!wallFound)
    return Py_BuildValue("(fOO)", maxRadius, Py_None, Py_None);

  return Py_BuildValue("(fNN)",
                       dist,
                       PyObjectFrom(MT_Vector3(hitPos)),
                       PyObjectFrom(MT_Vector3(hitNormal)));
}

/* parse the optional includeFlags/excludeFlags pair of a query */
#define NAVMESH_PARSE_FILTER(func) \
  int includeFlags = -1, excludeFlags = -1; \
  if (!navmesh_parse_flags(ob_include, func, "includeFlags", &includeFlags) || \
      !navmesh_parse_flags(ob_exclude, func, "excludeFlags", &excludeFlags)) \
    return nullptr; \
  dtQueryFilter filterOverride; \
  const dtQueryFilter *filter = navmesh_filter_override( \
      m_filter, includeFlags, excludeFlags, filterOverride);

EXP_PYMETHODDEF_DOC_NOARGS(KX_NavMeshObject,
                    getOffMeshLinks,
                    "getOffMeshLinks(): the off-mesh links of the navigation mesh as a list of dicts\n"
                    "{'start', 'end', 'radius', 'bidirectional', 'flags', 'area', 'connected'}\n")
{
  const float scale = GetWorldScale();
  PyObject *list = PyList_New(m_links.size());
  for (size_t i = 0; i < m_links.size(); i++) {
    const OffMeshLink &link = m_links[i];
    PyList_SET_ITEM(list,
                    i,
                    Py_BuildValue("{s:N,s:N,s:f,s:O,s:i,s:i,s:O,s:f,s:f}",
                                  "start",
                                  PyObjectFrom(TransformToWorldCoords(link.start)),
                                  "end",
                                  PyObjectFrom(TransformToWorldCoords(link.end)),
                                  "radius",
                                  link.radius * scale,
                                  "bidirectional",
                                  link.bidirectional ? Py_True : Py_False,
                                  "flags",
                                  (int)GetOffMeshLinkFlags((int)i),
                                  "area",
                                  (int)link.area,
                                  "connected",
                                  IsOffMeshLinkConnected((int)i) ? Py_True : Py_False,
                                  "arc",
                                  link.arc * scale,
                                  "speed",
                                  link.speed));
  }
  return list;
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    setOffMeshLinkFlags,
                    "setOffMeshLinkFlags(index, flags): set the flags of an off-mesh link (0 closes it)\n"
                    "Returns whether the link exists and was updated\n")
{
  int index, flags;
  if (!PyArg_ParseTuple(args, "ii:setOffMeshLinkFlags", &index, &flags))
    return nullptr;
  if (flags < 0 || flags > 0xffff) {
    PyErr_SetString(PyExc_ValueError, "setOffMeshLinkFlags: flags must be within 0..65535");
    return nullptr;
  }
  if (index < 0 || index >= (int)m_links.size()) {
    PyErr_Format(PyExc_IndexError, "setOffMeshLinkFlags: no off-mesh link %d", index);
    return nullptr;
  }
  return PyBool_FromLong(SetOffMeshLinkFlags(index, (unsigned short)flags));
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    buildTiled,
                    "buildTiled(objects, settings=None): build a tiled navigation mesh at runtime\n"
                    "from the meshes of the given game objects (or object names, every object with\n"
                    "that name is used). settings: dict overriding the scene recast settings\n"
                    "(cellSize, cellHeight, agentHeight, agentRadius, agentClimb, maxSlope,\n"
                    "regionMinSize, regionMergeSize, edgeMaxLen, edgeMaxError, vertsPerPoly,\n"
                    "detailSampleDist, detailSampleMaxError, tileSize). Returns the tile count\n")
{
  PyObject *ob_objects, *ob_settings = nullptr;
  static const char *kwlist[] = {"objects", "settings", nullptr};
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "O|O:buildTiled",
                                   const_cast<char **>(kwlist),
                                   &ob_objects,
                                   &ob_settings))
    return nullptr;

  PyObject *seq = PySequence_Fast(ob_objects, "buildTiled(objects): expected a sequence");
  if (!seq)
    return nullptr;
  std::vector<std::string> sources;
  for (Py_ssize_t i = 0; i < PySequence_Fast_GET_SIZE(seq); i++) {
    PyObject *item = PySequence_Fast_GET_ITEM(seq, i);
    if (PyUnicode_Check(item)) {
      sources.push_back(PyUnicode_AsUTF8(item));
      continue;
    }
    KX_GameObject *gameobj;
    if (!ConvertPythonToGameObject(GetScene()->GetLogicManager(),
                                   item,
                                   &gameobj,
                                   false,
                                   "buildTiled(objects): KX_NavMeshObject"))
    {
      Py_DECREF(seq);
      return nullptr;
    }
    sources.push_back(gameobj->GetName());
  }
  Py_DECREF(seq);

  KX_NavMeshBuildSettings settings = GetDefaultBuildSettings();
  if (ob_settings && ob_settings != Py_None) {
    if (!PyDict_Check(ob_settings)) {
      PyErr_SetString(PyExc_TypeError, "buildTiled(settings): expected a dict");
      return nullptr;
    }
    struct {
      const char *name;
      float *value;
    } floats[] = {{"cellSize", &settings.cellSize},
                  {"cellHeight", &settings.cellHeight},
                  {"agentHeight", &settings.agentHeight},
                  {"agentRadius", &settings.agentRadius},
                  {"agentClimb", &settings.agentClimb},
                  {"maxSlope", &settings.maxSlope},
                  {"regionMinSize", &settings.regionMinSize},
                  {"regionMergeSize", &settings.regionMergeSize},
                  {"edgeMaxLen", &settings.edgeMaxLen},
                  {"edgeMaxError", &settings.edgeMaxError},
                  {"detailSampleDist", &settings.detailSampleDist},
                  {"detailSampleMaxError", &settings.detailSampleMaxError}};
    PyObject *key, *value;
    Py_ssize_t pos = 0;
    while (PyDict_Next(ob_settings, &pos, &key, &value)) {
      const char *name = PyUnicode_Check(key) ? PyUnicode_AsUTF8(key) : "";
      bool found = false;
      for (auto &f : floats) {
        if (STREQ(name, f.name)) {
          const double v = PyFloat_AsDouble(value);
          if ((v == -1.0 && PyErr_Occurred()) || !(v >= 0.0)) {
            PyErr_Format(PyExc_ValueError, "buildTiled(settings): %s must be a number >= 0", name);
            return nullptr;
          }
          *f.value = (float)v;
          found = true;
        }
      }
      struct {
        const char *name;
        bool *value;
      } bools[] = {{"filterLowHanging", &settings.filterLowHanging},
                   {"filterLedges", &settings.filterLedges},
                   {"filterLowHeight", &settings.filterLowHeight}};
      for (auto &b : bools) {
        if (STREQ(name, b.name)) {
          const int v = PyObject_IsTrue(value);
          if (v == -1)
            return nullptr;
          *b.value = v != 0;
          found = true;
        }
      }
      if (STREQ(name, "vertsPerPoly") || STREQ(name, "tileSize")) {
        const long v = PyLong_AsLong(value);
        if (v == -1 && PyErr_Occurred())
          return nullptr;
        (STREQ(name, "tileSize") ? settings.tileSize : settings.vertsPerPoly) = (int)v;
        found = true;
      }
      if (!found) {
        PyErr_Format(PyExc_KeyError, "buildTiled(settings): unknown setting '%s'", name);
        return nullptr;
      }
    }
  }
  if (settings.cellSize <= 0.0f || settings.cellHeight <= 0.0f || settings.tileSize < 8 ||
      settings.tileSize > 255 || settings.vertsPerPoly < 3)
  {
    PyErr_SetString(PyExc_ValueError,
                    "buildTiled(settings): cellSize and cellHeight must be > 0, tileSize within "
                    "8..255 (tile cache layers), vertsPerPoly >= 3");
    return nullptr;
  }
  return PyLong_FromLong(BuildTiled(sources, settings));
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    rebuildTiles,
                    "rebuildTiles(min, max): build again the tiles of a tiled navigation mesh\n"
                    "overlapping the world box min..max from the current geometry of its objects\n"
                    "(moved, added or removed). Returns the number of tiles rebuilt\n")
{
  PyObject *ob_min, *ob_max;
  if (!PyArg_ParseTuple(args, "OO:rebuildTiles", &ob_min, &ob_max))
    return nullptr;
  if (!m_tiled) {
    PyErr_SetString(PyExc_RuntimeError, "rebuildTiles(): the navigation mesh is not tiled (buildTiled)");
    return nullptr;
  }
  MT_Vector3 wmin, wmax;
  if (!PyVecTo(ob_min, wmin) || !PyVecTo(ob_max, wmax))
    return nullptr;
  return PyLong_FromLong(RebuildTiles(wmin, wmax));
}

PyObject *KX_NavMeshObject::pyattr_get_agentRadius(EXP_PyObjectPlus *self_v,
                                                   const EXP_PYATTRIBUTE_DEF *attrdef)
{
  (void)attrdef;
  return PyFloat_FromDouble(static_cast<KX_NavMeshObject *>(self_v)->GetAgentRadius());
}

PyObject *KX_NavMeshObject::pyattr_get_navmeshGroup(EXP_PyObjectPlus *self_v,
                                                    const EXP_PYATTRIBUTE_DEF *attrdef)
{
  (void)attrdef;
  return PyUnicode_FromString(static_cast<KX_NavMeshObject *>(self_v)->GetNavMeshGroup().c_str());
}

PyObject *KX_NavMeshObject::pyattr_get_tileCount(EXP_PyObjectPlus *self_v,
                                                 const EXP_PYATTRIBUTE_DEF *attrdef)
{
  KX_NavMeshObject *self = static_cast<KX_NavMeshObject *>(self_v);
  (void)attrdef;
  return PyLong_FromLong(self->GetTileCount());
}

static bool navmesh_check_tiled(bool tiled, const char *func)
{
  if (!tiled) {
    PyErr_Format(PyExc_RuntimeError,
                 "%s(): obstacles need a tiled navigation mesh (buildTiled or tiled navmesh data)",
                 func);
    return false;
  }
  return true;
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    addObstacle,
                    "addObstacle(position, radius, height=2.0): cut a cylinder (bottom center at\n"
                    "position) out of a tiled navigation mesh. Returns the obstacle id\n")
{
  PyObject *ob_pos;
  float radius, height = 2.0f;
  static const char *kwlist[] = {"position", "radius", "height", nullptr};
  if (!PyArg_ParseTupleAndKeywords(
          args, kwds, "Of|f:addObstacle", const_cast<char **>(kwlist), &ob_pos, &radius, &height))
    return nullptr;
  if (!navmesh_check_tiled(m_tileCache != nullptr, "addObstacle"))
    return nullptr;
  if (!(radius > 0.0f) || !(height > 0.0f)) {
    PyErr_SetString(PyExc_ValueError, "addObstacle(): radius and height must be > 0");
    return nullptr;
  }
  Obstacle ob;
  if (!PyVecTo(ob_pos, ob.position))
    return nullptr;
  ob.box = false;
  ob.radius = radius;
  ob.height = height;
  ob.halfExtents = MT_Vector3(0.0f, 0.0f, 0.0f);
  ob.angle = 0.0f;
  return PyLong_FromLong(AddObstacle(ob));
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    addBoxObstacle,
                    "addBoxObstacle(position, halfExtents, angle=0.0): cut a box (bottom center at\n"
                    "position, halfExtents x, y, z, rotated by angle around z) out of a tiled navigation\n"
                    "mesh. Returns the obstacle id\n")
{
  PyObject *ob_pos, *ob_ext;
  float angle = 0.0f;
  static const char *kwlist[] = {"position", "halfExtents", "angle", nullptr};
  if (!PyArg_ParseTupleAndKeywords(
          args, kwds, "OO|f:addBoxObstacle", const_cast<char **>(kwlist), &ob_pos, &ob_ext, &angle))
    return nullptr;
  if (!navmesh_check_tiled(m_tileCache != nullptr, "addBoxObstacle"))
    return nullptr;
  Obstacle ob;
  MT_Vector3 ext;
  if (!PyVecTo(ob_pos, ob.position) || !PyVecTo(ob_ext, ext))
    return nullptr;
  if (!(ext[0] > 0.0f) || !(ext[1] > 0.0f) || !(ext[2] > 0.0f)) {
    PyErr_SetString(PyExc_ValueError, "addBoxObstacle(): halfExtents must be > 0");
    return nullptr;
  }
  ob.box = true;
  ob.halfExtents = ext;
  ob.height = ext[2] * 2.0f;
  ob.radius = 0.0f;
  ob.angle = angle;
  return PyLong_FromLong(AddObstacle(ob));
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    moveObstacle,
                    "moveObstacle(id, position, angle=None): move an obstacle (box angle unchanged when\n"
                    "None). Returns whether the obstacle exists\n")
{
  int id;
  PyObject *ob_pos, *ob_angle = nullptr;
  static const char *kwlist[] = {"id", "position", "angle", nullptr};
  if (!PyArg_ParseTupleAndKeywords(
          args, kwds, "iO|O:moveObstacle", const_cast<char **>(kwlist), &id, &ob_pos, &ob_angle))
    return nullptr;
  MT_Vector3 pos;
  if (!PyVecTo(ob_pos, pos))
    return nullptr;
  auto it = m_obstacles.find(id);
  if (it == m_obstacles.end())
    Py_RETURN_FALSE;
  float angle = it->second.angle;
  if (ob_angle && ob_angle != Py_None) {
    angle = (float)PyFloat_AsDouble(ob_angle);
    if (angle == -1.0f && PyErr_Occurred())
      return nullptr;
  }
  return PyBool_FromLong(MoveObstacle(id, pos, angle));
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    removeObstacle,
                    "removeObstacle(id): remove an obstacle. Returns whether it existed\n")
{
  int id;
  if (!PyArg_ParseTuple(args, "i:removeObstacle", &id))
    return nullptr;
  return PyBool_FromLong(RemoveObstacle(id));
}

PyObject *KX_NavMeshObject::pyattr_get_obstacleCount(EXP_PyObjectPlus *self_v,
                                                     const EXP_PYATTRIBUTE_DEF *attrdef)
{
  KX_NavMeshObject *self = static_cast<KX_NavMeshObject *>(self_v);
  (void)attrdef;
  return PyLong_FromLong((long)self->m_obstacles.size());
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    requestPath,
                    "requestPath(start, goal, includeFlags=None, excludeFlags=None, anyAngle=False):\n"
                    "start a path search spread over several pollPath() calls. Returns its id\n")
{
  PyObject *ob_from, *ob_to, *ob_include = nullptr, *ob_exclude = nullptr;
  int anyAngle = 0;
  static const char *kwlist[] = {"start", "goal", "includeFlags", "excludeFlags", "anyAngle", nullptr};
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "OO|OOp:requestPath",
                                   const_cast<char **>(kwlist),
                                   &ob_from,
                                   &ob_to,
                                   &ob_include,
                                   &ob_exclude,
                                   &anyAngle))
    return nullptr;
  NAVMESH_PARSE_FILTER("requestPath")
  MT_Vector3 from, to;
  if (!PyVecTo(ob_from, from) || !PyVecTo(ob_to, to))
    return nullptr;
  if (!m_navMesh) {
    PyErr_SetString(PyExc_RuntimeError, "requestPath(): no navigation mesh");
    return nullptr;
  }

  /* the sliced search keeps a pointer to the filter: use the stored request */
  const int id = m_nextPathRequest++;
  PathRequest &request = m_pathRequests[id];
  request.filter = filter ? *filter : m_filter;
  request.valid = false;
  WorldToDetour(from, request.spos);
  WorldToDetour(to, request.epos);
  request.query.reset(dtAllocNavMeshQuery(), dtFreeNavMeshQuery);
  /* as many nodes as the direct searches, for the same results */
  const int maxNodes = m_navQuery ? m_navQuery->getNodePool()->getMaxNodes() : 2048;
  if (request.query && dtStatusSucceed(request.query->init(m_navMesh, maxNodes))) {
    dtPolyRef sref = 0, eref = 0;
    float snear[3], enear[3];
    nearestPoly(request.query.get(), request.spos, polyPickExt, &request.filter, &sref, snear);
    nearestPoly(request.query.get(), request.epos, polyPickExt, &request.filter, &eref, enear);
    if (sref && eref) {
      /* on the navmesh surface, as findPath */
      dtVcopy(request.spos, snear);
      dtVcopy(request.epos, enear);
      request.valid = !dtStatusFailed(request.query->initSlicedFindPath(
          sref, eref, request.spos, request.epos, &request.filter, anyAngle ? DT_FINDPATH_ANY_ANGLE : 0));
    }
  }
  return PyLong_FromLong(id);
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    pollPath,
                    "pollPath(id, maxIterations=100): advance a requested path search by at most\n"
                    "maxIterations nodes. Returns None while it searches, then a dict {'points',\n"
                    "'partial', 'offMeshLinks', 'failed'} (the request is then forgotten)\n")
{
  int id, maxIterations = 100;
  static const char *kwlist[] = {"id", "maxIterations", nullptr};
  if (!PyArg_ParseTupleAndKeywords(
          args, kwds, "i|i:pollPath", const_cast<char **>(kwlist), &id, &maxIterations))
    return nullptr;
  auto it = m_pathRequests.find(id);
  if (it == m_pathRequests.end()) {
    PyErr_Format(PyExc_KeyError, "pollPath(): no path request %d (done, cancelled or the navigation mesh was rebuilt)", id);
    return nullptr;
  }
  PathRequest &request = it->second;
  float path[MAX_PATH_LEN * 3];
  int links[MAX_PATH_LEN];
  int pathLen = 0;
  bool partial = true;
  bool failed = !request.valid;
  if (request.valid) {
    int done = 0;
    dtStatus status = request.query->updateSlicedFindPath(std::max(1, maxIterations), &done);
    if (dtStatusInProgress(status))
      Py_RETURN_NONE;
    dtPolyRef polys[MAX_PATH_LEN];
    int npolys = 0;
    if (dtStatusSucceed(status))
      status = request.query->finalizeSlicedFindPath(polys, &npolys, MAX_PATH_LEN);
    failed = dtStatusFailed(status) || npolys == 0;
    if (!failed) {
      partial = (status & DT_PARTIAL_RESULT) != 0;
      pathLen = StraightPath(request.spos, request.epos, polys, npolys, path, MAX_PATH_LEN, 0, links);
    }
  }
  m_pathRequests.erase(it);

  PyObject *pointList = PyList_New(pathLen);
  PyObject *linkList = PyList_New(pathLen);
  for (int i = 0; i < pathLen; i++) {
    PyList_SET_ITEM(pointList, i, PyObjectFrom(MT_Vector3(&path[3 * i])));
    PyList_SET_ITEM(linkList, i, PyLong_FromLong(links[i]));
  }
  return Py_BuildValue("{s:N,s:O,s:N,s:O}",
                       "points",
                       pointList,
                       "partial",
                       partial ? Py_True : Py_False,
                       "offMeshLinks",
                       linkList,
                       "failed",
                       failed ? Py_True : Py_False);
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    cancelPath,
                    "cancelPath(id): forget a requested path search. Returns whether it existed\n")
{
  int id;
  if (!PyArg_ParseTuple(args, "i:cancelPath", &id))
    return nullptr;
  return PyBool_FromLong(m_pathRequests.erase(id) > 0);
}

EXP_PYMETHODDEF_DOC_NOARGS(KX_NavMeshObject,
                           getNavMeshData,
                           "getNavMeshData(): the navigation mesh data (every tile, with the runtime\n"
                           "flags and areas) as bytes, for setNavMeshData() or the recast_navmesh_data\n"
                           "property of the navigation mesh object\n")
{
  const std::vector<unsigned char> data = GetNavMeshData();
  return PyBytes_FromStringAndSize((const char *)data.data(), (Py_ssize_t)data.size());
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    setNavMeshData,
                    "setNavMeshData(data): replace the navigation mesh by data from getNavMeshData()\n")
{
  Py_buffer buffer;
  if (!PyArg_ParseTuple(args, "y*:setNavMeshData", &buffer))
    return nullptr;
  std::string error;
  const bool ok = SetNavMeshData((const unsigned char *)buffer.buf, (size_t)buffer.len, error);
  PyBuffer_Release(&buffer);
  if (!ok) {
    PyErr_Format(PyExc_ValueError, "setNavMeshData(): %s", error.c_str());
    return nullptr;
  }
  Py_RETURN_NONE;
}

/* walking distance of a full path, -1 when there is none */
static float navmesh_path_length(const float *path, int len)
{
  float total = 0.0f;
  for (int i = 0; i + 1 < len; i++) {
    total += (MT_Vector3(&path[3 * (i + 1)]) - MT_Vector3(&path[3 * i])).length();
  }
  return total;
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    pathDistance,
                    "pathDistance(start, goal, includeFlags=None, excludeFlags=None, anyAngle=False):\n"
                    "walking distance along the path from start to goal, None when goal can't be reached\n")
{
  PyObject *ob_from, *ob_to, *ob_include = nullptr, *ob_exclude = nullptr;
  int anyAngle = 0;
  static const char *kwlist[] = {"start", "goal", "includeFlags", "excludeFlags", "anyAngle", nullptr};
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "OO|OOp:pathDistance",
                                   const_cast<char **>(kwlist),
                                   &ob_from,
                                   &ob_to,
                                   &ob_include,
                                   &ob_exclude,
                                   &anyAngle))
    return nullptr;
  NAVMESH_PARSE_FILTER("pathDistance")
  MT_Vector3 from, to;
  if (!PyVecTo(ob_from, from) || !PyVecTo(ob_to, to))
    return nullptr;
  float path[MAX_PATH_LEN * 3];
  bool partial = false;
  const int len = FindPath(from, to, path, MAX_PATH_LEN, filter, 0, &partial, nullptr, anyAngle != 0);
  if (len == 0 || partial)
    Py_RETURN_NONE;
  return PyFloat_FromDouble(navmesh_path_length(path, len));
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    reachable,
                    "reachable(start, goal, maxDistance=None, includeFlags=None, excludeFlags=None):\n"
                    "whether goal can be reached from start, within maxDistance walking when given\n")
{
  PyObject *ob_from, *ob_to, *ob_max = nullptr, *ob_include = nullptr, *ob_exclude = nullptr;
  static const char *kwlist[] = {"start", "goal", "maxDistance", "includeFlags", "excludeFlags", nullptr};
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "OO|OOO:reachable",
                                   const_cast<char **>(kwlist),
                                   &ob_from,
                                   &ob_to,
                                   &ob_max,
                                   &ob_include,
                                   &ob_exclude))
    return nullptr;
  NAVMESH_PARSE_FILTER("reachable")
  double maxDistance = -1.0;
  if (ob_max && ob_max != Py_None) {
    maxDistance = PyFloat_AsDouble(ob_max);
    if (maxDistance == -1.0 && PyErr_Occurred())
      return nullptr;
  }
  MT_Vector3 from, to;
  if (!PyVecTo(ob_from, from) || !PyVecTo(ob_to, to))
    return nullptr;
  float path[MAX_PATH_LEN * 3];
  bool partial = false;
  const int len = FindPath(from, to, path, MAX_PATH_LEN, filter, 0, &partial, nullptr);
  if (len == 0 || partial)
    Py_RETURN_FALSE;
  return PyBool_FromLong(maxDistance < 0.0 || navmesh_path_length(path, len) <= maxDistance);
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    findPaths,
                    "findPaths(pairs, options=0, includeFlags=None, excludeFlags=None, anyAngle=False):\n"
                    "paths of several (start, goal) pairs at once, a list of point lists\n")
{
  PyObject *ob_pairs, *ob_include = nullptr, *ob_exclude = nullptr;
  int options = 0, anyAngle = 0;
  static const char *kwlist[] = {"pairs", "options", "includeFlags", "excludeFlags", "anyAngle", nullptr};
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "O|iOOp:findPaths",
                                   const_cast<char **>(kwlist),
                                   &ob_pairs,
                                   &options,
                                   &ob_include,
                                   &ob_exclude,
                                   &anyAngle))
    return nullptr;
  if (options != 0 && options != PATH_AREA_CROSSINGS && options != PATH_ALL_CROSSINGS) {
    PyErr_Format(PyExc_ValueError, "findPaths(options): invalid options value %d", options);
    return nullptr;
  }
  NAVMESH_PARSE_FILTER("findPaths")
  PyObject *seq = PySequence_Fast(ob_pairs, "findPaths(pairs): expected a sequence of (start, goal)");
  if (!seq)
    return nullptr;
  const Py_ssize_t n = PySequence_Fast_GET_SIZE(seq);
  PyObject *result = PyList_New(n);
  float path[MAX_PATH_LEN * 3];
  for (Py_ssize_t i = 0; i < n; i++) {
    PyObject *pair = PySequence_Fast_GET_ITEM(seq, i);
    MT_Vector3 from, to;
    if (!PySequence_Check(pair) || PySequence_Size(pair) != 2) {
      PyErr_SetString(PyExc_TypeError, "findPaths(pairs): each item must be (start, goal)");
      Py_DECREF(seq);
      Py_DECREF(result);
      return nullptr;
    }
    PyObject *a = PySequence_GetItem(pair, 0), *b = PySequence_GetItem(pair, 1);
    const bool ok = PyVecTo(a, from) && PyVecTo(b, to);
    Py_DECREF(a);
    Py_DECREF(b);
    if (!ok) {
      Py_DECREF(seq);
      Py_DECREF(result);
      return nullptr;
    }
    const int len = FindPath(from, to, path, MAX_PATH_LEN, filter, options, nullptr, nullptr, anyAngle != 0);
    PyObject *points = PyList_New(len);
    for (int k = 0; k < len; k++)
      PyList_SET_ITEM(points, k, PyObjectFrom(MT_Vector3(&path[3 * k])));
    PyList_SET_ITEM(result, i, points);
  }
  Py_DECREF(seq);
  return result;
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    findSmoothPath,
                    "findSmoothPath(start, goal, stepSize=0.5, maxPoints=2048, includeFlags=None,\n"
                    "excludeFlags=None): the path walked along the navmesh surface in steps\n")
{
  PyObject *ob_from, *ob_to, *ob_include = nullptr, *ob_exclude = nullptr;
  float step = 0.5f;
  int maxPoints = 2048;
  static const char *kwlist[] = {
      "start", "goal", "stepSize", "maxPoints", "includeFlags", "excludeFlags", nullptr};
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "OO|fiOO:findSmoothPath",
                                   const_cast<char **>(kwlist),
                                   &ob_from,
                                   &ob_to,
                                   &step,
                                   &maxPoints,
                                   &ob_include,
                                   &ob_exclude))
    return nullptr;
  NAVMESH_PARSE_FILTER("findSmoothPath")
  MT_Vector3 from, to;
  if (!PyVecTo(ob_from, from) || !PyVecTo(ob_to, to))
    return nullptr;
  if (!(step > 0.0f) || maxPoints < 2) {
    PyErr_SetString(PyExc_ValueError, "findSmoothPath(): stepSize must be > 0, maxPoints >= 2");
    return nullptr;
  }
  std::vector<MT_Vector3> points;
  FindSmoothPath(from, to, filter, step, maxPoints, points);
  PyObject *list = PyList_New(points.size());
  for (size_t i = 0; i < points.size(); i++)
    PyList_SET_ITEM(list, i, PyObjectFrom(points[i]));
  return list;
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    findNearestTarget,
                    "findNearestTarget(start, targets, maxDistance=0.0, includeFlags=None,\n"
                    "excludeFlags=None): the target nearest by walking, one graph search for all.\n"
                    "Returns a dict {'index', 'distance', 'points'} or None\n")
{
  PyObject *ob_from, *ob_targets, *ob_include = nullptr, *ob_exclude = nullptr;
  float maxDistance = 0.0f;
  static const char *kwlist[] = {
      "start", "targets", "maxDistance", "includeFlags", "excludeFlags", nullptr};
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "OO|fOO:findNearestTarget",
                                   const_cast<char **>(kwlist),
                                   &ob_from,
                                   &ob_targets,
                                   &maxDistance,
                                   &ob_include,
                                   &ob_exclude))
    return nullptr;
  NAVMESH_PARSE_FILTER("findNearestTarget")
  MT_Vector3 from;
  if (!PyVecTo(ob_from, from))
    return nullptr;
  PyObject *seq = PySequence_Fast(ob_targets, "findNearestTarget(targets): expected a sequence");
  if (!seq)
    return nullptr;
  std::vector<MT_Vector3> targets;
  for (Py_ssize_t i = 0; i < PySequence_Fast_GET_SIZE(seq); i++) {
    MT_Vector3 v;
    if (!PyVecTo(PySequence_Fast_GET_ITEM(seq, i), v)) {
      Py_DECREF(seq);
      return nullptr;
    }
    targets.push_back(v);
  }
  Py_DECREF(seq);
  float distance = 0.0f;
  std::vector<MT_Vector3> points;
  const int index = FindNearestTarget(from, targets, filter, maxDistance, &distance, points);
  if (index < 0)
    Py_RETURN_NONE;
  PyObject *list = PyList_New(points.size());
  for (size_t i = 0; i < points.size(); i++)
    PyList_SET_ITEM(list, i, PyObjectFrom(points[i]));
  return Py_BuildValue("{s:i,s:f,s:N}", "index", index, "distance", distance, "points", list);
}

EXP_PYMETHODDEF_DOC_NOARGS(KX_NavMeshObject,
                           getStats,
                           "getStats(): navigation mesh statistics as a dict {'tiles', 'polygons',\n"
                           "'vertices', 'offMeshLinks', 'layers', 'dataSize', 'obstacles'}\n")
{
  int tiles = 0, polys = 0, verts = 0, links = 0, size = 0, layers = 0;
  if (m_navMesh) {
    const dtNavMesh *navmesh = m_navMesh;
    for (int i = 0; i < navmesh->getMaxTiles(); i++) {
      const dtMeshTile *tile = navmesh->getTile(i);
      if (!tile || !tile->header)
        continue;
      tiles++;
      polys += tile->header->polyCount - tile->header->offMeshConCount;
      verts += tile->header->vertCount;
      links += tile->header->offMeshConCount;
      size += tile->dataSize;
    }
  }
  if (m_tileCache) {
    for (int i = 0; i < m_tileCache->getTileCount(); i++) {
      const dtCompressedTile *tile = m_tileCache->getTile(i);
      if (tile->header && tile->data) {
        layers++;
        size += tile->dataSize;
      }
    }
  }
  return Py_BuildValue("{s:i,s:i,s:i,s:i,s:i,s:i,s:i}",
                       "tiles",
                       tiles,
                       "polygons",
                       polys,
                       "vertices",
                       verts,
                       "offMeshLinks",
                       links,
                       "layers",
                       layers,
                       "dataSize",
                       size,
                       "obstacles",
                       (int)m_obstacles.size());
}

std::vector<std::string> KX_NavMeshObject::SceneNames(const char *prop, const char *defaults)
{
  std::string text = defaults;
  blender::Scene *scene = GetScene() ? GetScene()->GetBlenderScene() : nullptr;
  if (scene) {
    IDProperty *p = navmesh_python_prop(&scene->id, prop);
    if (p && p->type == IDP_STRING)
      text = IDP_string_get(p);
  }
  std::vector<std::string> names;
  size_t start = 0;
  while (start <= text.size()) {
    size_t end = text.find(',', start);
    if (end == std::string::npos)
      end = text.size();
    std::string name = text.substr(start, end - start);
    const size_t a = name.find_first_not_of(" \t"), b = name.find_last_not_of(" \t");
    names.push_back(a == std::string::npos ? std::string() : name.substr(a, b - a + 1));
    start = end + 1;
  }
  return names;
}

static const char *NAVMESH_FLAG_NAMES = "Walk,Swim,Door,Jump";
static const char *NAVMESH_AREA_NAMES = "Ground,Water,Road,Door,Grass,Jump";

PyObject *KX_NavMeshObject::pyattr_get_flagNames(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef)
{
  std::vector<std::string> names = static_cast<KX_NavMeshObject *>(self_v)->SceneNames(
      "navmesh_flag_names", NAVMESH_FLAG_NAMES);
  names.resize(16);
  PyObject *list = PyList_New(16);
  for (int i = 0; i < 16; i++)
    PyList_SET_ITEM(list, i, PyUnicode_FromString(names[i].c_str()));
  return list;
}

PyObject *KX_NavMeshObject::pyattr_get_areaNames(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef)
{
  const std::vector<std::string> names = static_cast<KX_NavMeshObject *>(self_v)->SceneNames(
      "navmesh_area_names", NAVMESH_AREA_NAMES);
  PyObject *list = PyList_New(names.size());
  for (size_t i = 0; i < names.size(); i++)
    PyList_SET_ITEM(list, i, PyUnicode_FromString(names[i].c_str()));
  return list;
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    flagsFromNames,
                    "flagsFromNames(names): the poly flags mask of flag names of the scene\n")
{
  PyObject *ob_names;
  if (!PyArg_ParseTuple(args, "O:flagsFromNames", &ob_names))
    return nullptr;
  PyObject *seq = PySequence_Fast(ob_names, "flagsFromNames(names): expected a sequence of names");
  if (!seq)
    return nullptr;
  const std::vector<std::string> names = SceneNames("navmesh_flag_names", NAVMESH_FLAG_NAMES);
  int mask = 0;
  for (Py_ssize_t i = 0; i < PySequence_Fast_GET_SIZE(seq); i++) {
    const char *name = PyUnicode_AsUTF8(PySequence_Fast_GET_ITEM(seq, i));
    int bit = -1;
    for (int k = 0; name && k < (int)names.size() && k < 16; k++) {
      if (!names[k].empty() && names[k] == name)
        bit = k;
    }
    if (bit < 0) {
      PyErr_Format(PyExc_ValueError, "flagsFromNames(): unknown flag name '%s'", name ? name : "?");
      Py_DECREF(seq);
      return nullptr;
    }
    mask |= 1 << bit;
  }
  Py_DECREF(seq);
  return PyLong_FromLong(mask);
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    areaFromName,
                    "areaFromName(name): the area id of an area name of the scene\n")
{
  const char *name;
  if (!PyArg_ParseTuple(args, "s:areaFromName", &name))
    return nullptr;
  const std::vector<std::string> names = SceneNames("navmesh_area_names", NAVMESH_AREA_NAMES);
  for (int k = 0; k < (int)names.size() && k < 64; k++) {
    if (!names[k].empty() && names[k] == name)
      return PyLong_FromLong(k);
  }
  PyErr_Format(PyExc_ValueError, "areaFromName(): unknown area name '%s'", name);
  return nullptr;
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    getObstacleState,
                    "getObstacleState(id): 'pending' (its tiles are not built yet), 'built' or\n"
                    "None (no such obstacle)\n")
{
  int id;
  if (!PyArg_ParseTuple(args, "i:getObstacleState", &id))
    return nullptr;
  const int state = GetObstacleState(id);
  if (state < 0)
    Py_RETURN_NONE;
  return PyUnicode_FromString(state ? "built" : "pending");
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    pruneUnreachable,
                    "pruneUnreachable(seed, flags=0): the polygons agents can't reach from seed get\n"
                    "flags (0 blocks every filter). Returns the number of polygons changed\n")
{
  PyObject *ob_seed;
  int flags = 0;
  static const char *kwlist[] = {"seed", "flags", nullptr};
  if (!PyArg_ParseTupleAndKeywords(
          args, kwds, "O|i:pruneUnreachable", const_cast<char **>(kwlist), &ob_seed, &flags))
    return nullptr;
  MT_Vector3 seed;
  if (!PyVecTo(ob_seed, seed))
    return nullptr;
  if (flags < 0 || flags > 0xffff) {
    PyErr_SetString(PyExc_ValueError, "pruneUnreachable(): flags within 0..65535");
    return nullptr;
  }
  const int pruned = PruneUnreachable(seed, (unsigned short)flags);
  if (pruned < 0) {
    PyErr_SetString(PyExc_ValueError, "pruneUnreachable(): seed is not on the navigation mesh");
    return nullptr;
  }
  return PyLong_FromLong(pruned);
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    findPolysAroundShape,
                    "findPolysAroundShape(points, includeFlags=None, excludeFlags=None): polygons\n"
                    "reached by a graph search from the center of a convex world polygon and touching\n"
                    "it, as dicts {'center', 'flags', 'area', 'cost'}\n")
{
  PyObject *ob_points, *ob_include = nullptr, *ob_exclude = nullptr;
  static const char *kwlist[] = {"points", "includeFlags", "excludeFlags", nullptr};
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "O|OO:findPolysAroundShape",
                                   const_cast<char **>(kwlist),
                                   &ob_points,
                                   &ob_include,
                                   &ob_exclude))
    return nullptr;
  NAVMESH_PARSE_FILTER("findPolysAroundShape")
  PyObject *seq = PySequence_Fast(ob_points, "findPolysAroundShape(points): expected a sequence");
  if (!seq)
    return nullptr;
  std::vector<MT_Vector3> shape;
  for (Py_ssize_t i = 0; i < PySequence_Fast_GET_SIZE(seq); i++) {
    MT_Vector3 v;
    if (!PyVecTo(PySequence_Fast_GET_ITEM(seq, i), v)) {
      Py_DECREF(seq);
      return nullptr;
    }
    shape.push_back(v);
  }
  Py_DECREF(seq);
  if (shape.size() < 3 || shape.size() > DT_VERTS_PER_POLYGON * 4) {
    PyErr_SetString(PyExc_ValueError, "findPolysAroundShape(points): 3 to 24 points of a convex polygon");
    return nullptr;
  }
  std::vector<PolyInfo> polys;
  FindPolysAroundShape(shape, filter, polys);
  PyObject *list = PyList_New(polys.size());
  for (size_t i = 0; i < polys.size(); i++) {
    PyList_SET_ITEM(list,
                    i,
                    Py_BuildValue("{s:N,s:i,s:i,s:f}",
                                  "center",
                                  PyObjectFrom(polys[i].center),
                                  "flags",
                                  (int)polys[i].flags,
                                  "area",
                                  (int)polys[i].area,
                                  "cost",
                                  polys[i].cost));
  }
  return list;
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    getWallSegments,
                    "getWallSegments(position, radius, includeFlags=None, excludeFlags=None): the\n"
                    "navmesh wall segments within radius of position, as (start, end) tuples\n")
{
  PyObject *ob_pos, *ob_include = nullptr, *ob_exclude = nullptr;
  float radius;
  static const char *kwlist[] = {"position", "radius", "includeFlags", "excludeFlags", nullptr};
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "Of|OO:getWallSegments",
                                   const_cast<char **>(kwlist),
                                   &ob_pos,
                                   &radius,
                                   &ob_include,
                                   &ob_exclude))
    return nullptr;
  if (!(radius > 0.0f)) {
    PyErr_SetString(PyExc_ValueError, "getWallSegments(radius): must be > 0");
    return nullptr;
  }
  NAVMESH_PARSE_FILTER("getWallSegments")
  MT_Vector3 pos;
  if (!PyVecTo(ob_pos, pos))
    return nullptr;
  std::vector<std::pair<MT_Vector3, MT_Vector3>> walls;
  GetWallSegments(pos, radius, filter, walls);
  PyObject *list = PyList_New(walls.size());
  for (size_t i = 0; i < walls.size(); i++) {
    PyList_SET_ITEM(list, i, Py_BuildValue("(NN)", PyObjectFrom(walls[i].first), PyObjectFrom(walls[i].second)));
  }
  return list;
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    setStreaming,
                    "setStreaming(enable): tile streaming: keep a copy of every tile so that\n"
                    "updateStreaming() loads only the tiles near a position. False loads every tile back\n")
{
  int enable;
  if (!PyArg_ParseTuple(args, "p:setStreaming", &enable))
    return nullptr;
  SetStreaming(enable != 0);
  Py_RETURN_NONE;
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    updateStreaming,
                    "updateStreaming(center, radius): load the streamed tiles within radius of center\n"
                    "and unload the others. Returns (loaded, unloaded) tile counts\n")
{
  PyObject *ob_center;
  float radius;
  if (!PyArg_ParseTuple(args, "Of:updateStreaming", &ob_center, &radius))
    return nullptr;
  if (!m_streaming) {
    PyErr_SetString(PyExc_RuntimeError, "updateStreaming(): call setStreaming(True) first");
    return nullptr;
  }
  if (!(radius >= 0.0f)) {
    PyErr_SetString(PyExc_ValueError, "updateStreaming(radius): must be >= 0");
    return nullptr;
  }
  MT_Vector3 center;
  if (!PyVecTo(ob_center, center))
    return nullptr;
  int loaded, unloaded;
  UpdateStreaming(center, radius, &loaded, &unloaded);
  return Py_BuildValue("(ii)", loaded, unloaded);
}

PyObject *KX_NavMeshObject::pyattr_get_pendingTiles(EXP_PyObjectPlus *self_v,
                                                    const EXP_PYATTRIBUTE_DEF *attrdef)
{
  (void)attrdef;
  const KX_NavMeshObject *self = static_cast<KX_NavMeshObject *>(self_v);
  return PyLong_FromLong(self->m_pendingTiles + self->ObstacleWork());
}

PyObject *KX_NavMeshObject::pyattr_get_streamedTileCount(EXP_PyObjectPlus *self_v,
                                                         const EXP_PYATTRIBUTE_DEF *attrdef)
{
  (void)attrdef;
  return PyLong_FromLong((long)static_cast<KX_NavMeshObject *>(self_v)->m_tileStore.size());
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    findCover,
                    "findCover(threat, center, radius, eyeHeight=1.5, minDistance=0.0, spacing=1.0,\n"
                    "maxResults=8, includeFlags=None, excludeFlags=None): navmesh points along walls,\n"
                    "reachable from center within radius, hidden from threat (a position or a game\n"
                    "object, physics rays at eye height). Returns dicts {'position', 'normal', 'cost'}\n"
                    "sorted by path cost from center\n")
{
  PyObject *ob_threat, *ob_center, *ob_include = nullptr, *ob_exclude = nullptr;
  float radius, eyeHeight = 1.5f, minDistance = 0.0f, spacing = 1.0f;
  int maxResults = 8;
  static const char *kwlist[] = {"threat", "center", "radius", "eyeHeight", "minDistance", "spacing",
                                 "maxResults", "includeFlags", "excludeFlags", nullptr};
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "OOf|fffiOO:findCover",
                                   const_cast<char **>(kwlist),
                                   &ob_threat,
                                   &ob_center,
                                   &radius,
                                   &eyeHeight,
                                   &minDistance,
                                   &spacing,
                                   &maxResults,
                                   &ob_include,
                                   &ob_exclude))
    return nullptr;
  if (!(radius > 0.0f) || !(spacing > 0.05f) || maxResults < 1) {
    PyErr_SetString(PyExc_ValueError, "findCover(): radius > 0, spacing > 0.05, maxResults >= 1");
    return nullptr;
  }
  NAVMESH_PARSE_FILTER("findCover")
  MT_Vector3 threat, center;
  KX_GameObject *threatObject = nullptr;
  if (!PyVecTo(ob_threat, threat)) {
    PyErr_Clear();
    if (!ConvertPythonToGameObject(GetScene()->GetLogicManager(),
                                   ob_threat,
                                   &threatObject,
                                   false,
                                   "findCover(threat): a position or a KX_GameObject"))
      return nullptr;
    threat = threatObject->NodeGetWorldPosition();
  }
  if (!PyVecTo(ob_center, center))
    return nullptr;
  std::vector<CoverPoint> covers;
  FindCover(threat, threatObject, center, radius, eyeHeight, minDistance, spacing, filter, covers);
  const int n = std::min((int)covers.size(), maxResults);
  PyObject *list = PyList_New(n);
  for (int i = 0; i < n; i++) {
    PyList_SET_ITEM(list,
                    i,
                    Py_BuildValue("{s:N,s:N,s:f}",
                                  "position",
                                  PyObjectFrom(covers[i].position),
                                  "normal",
                                  PyObjectFrom(covers[i].normal),
                                  "cost",
                                  covers[i].cost));
  }
  return list;
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    addCostZone,
                    "addCostZone(position, radius, cost, duration=0.0, height=4.0): make the navmesh\n"
                    "polygons within radius of position cost 'cost' (area cost) for every query and\n"
                    "agent, for duration seconds (0: until removeCostZone). Returns the zone id\n")
{
  PyObject *ob_pos;
  float radius, cost, duration = 0.0f, height = 4.0f;
  static const char *kwlist[] = {"position", "radius", "cost", "duration", "height", nullptr};
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "Off|ff:addCostZone",
                                   const_cast<char **>(kwlist),
                                   &ob_pos,
                                   &radius,
                                   &cost,
                                   &duration,
                                   &height))
    return nullptr;
  if (!(radius > 0.0f) || !(cost >= 0.0f) || !std::isfinite(cost) || duration < 0.0f || !(height > 0.0f)) {
    PyErr_SetString(PyExc_ValueError, "addCostZone(): radius and height > 0, cost >= 0, duration >= 0");
    return nullptr;
  }
  MT_Vector3 pos;
  if (!PyVecTo(ob_pos, pos))
    return nullptr;
  const int id = AddCostZone(pos, radius, height, cost, duration);
  if (id < 0) {
    PyErr_SetString(PyExc_RuntimeError, "addCostZone(): 16 cost zones at most (area ids 48..63)");
    return nullptr;
  }
  return PyLong_FromLong(id);
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    removeCostZone,
                    "removeCostZone(id): remove a cost zone. Returns whether it existed\n")
{
  int id;
  if (!PyArg_ParseTuple(args, "i:removeCostZone", &id))
    return nullptr;
  return PyBool_FromLong(RemoveCostZone(id));
}

EXP_PYMETHODDEF_DOC_NOARGS(KX_NavMeshObject,
                           getCostZones,
                           "getCostZones(): the active cost zones as dicts {'id', 'position', 'radius',\n"
                           "'cost', 'remaining', 'polygons'} (remaining: seconds, -1 when permanent)\n")
{
  ExpireCostZones();
  const double now = KX_GetActiveEngine()->GetFrameTime();
  PyObject *list = PyList_New(0);
  for (const auto &item : m_costZones) {
    const CostZone &z = item.second;
    PyObject *d = Py_BuildValue("{s:i,s:N,s:f,s:f,s:f,s:i}",
                                "id",
                                item.first,
                                "position",
                                PyObjectFrom(z.position),
                                "radius",
                                z.radius,
                                "cost",
                                z.cost,
                                "remaining",
                                z.expiry < 0.0 ? -1.0f : float(std::max(0.0, z.expiry - now)),
                                "polygons",
                                (int)z.polys.size());
    PyList_Append(list, d);
    Py_DECREF(d);
  }
  return list;
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    formationSlots,
                    "formationSlots(shape, count, spacing=1.5): formation offsets for steering\n"
                    "actuators (formationOffset), in the leader frame (x right, y forward).\n"
                    "shape: 'LINE', 'COLUMN', 'WEDGE', 'CIRCLE' or 'BOX'\n")
{
  const char *shape;
  int count;
  float spacing = 1.5f;
  static const char *kwlist[] = {"shape", "count", "spacing", nullptr};
  if (!PyArg_ParseTupleAndKeywords(
          args, kwds, "si|f:formationSlots", const_cast<char **>(kwlist), &shape, &count, &spacing))
    return nullptr;
  if (count < 0 || count > 10000 || !(spacing > 0.0f)) {
    PyErr_SetString(PyExc_ValueError, "formationSlots(): count within 0..10000, spacing > 0");
    return nullptr;
  }
  std::vector<MT_Vector3> slots;
  const std::string s(shape);
  for (int i = 0; i < count; i++) {
    float x = 0.0f, y = 0.0f;
    if (s == "LINE") {
      x = (i - (count - 1) * 0.5f) * spacing;
      y = -spacing;
    }
    else if (s == "COLUMN") {
      y = -(i + 1) * spacing;
    }
    else if (s == "WEDGE") {
      const int row = i / 2 + 1;
      x = (i % 2 ? 1.0f : -1.0f) * row * spacing * 0.7f;
      y = -row * spacing;
    }
    else if (s == "CIRCLE") {
      const float radius = std::max(spacing, count * spacing / (2.0f * float(M_PI)));
      const float a = 2.0f * float(M_PI) * i / std::max(count, 1);
      x = radius * sinf(a);
      y = radius * cosf(a);
    }
    else if (s == "BOX") {
      const int cols = std::max(1, (int)ceilf(sqrtf((float)count)));
      x = (i % cols - (cols - 1) * 0.5f) * spacing;
      y = -(i / cols + 1) * spacing;
    }
    else {
      PyErr_Format(PyExc_ValueError,
                   "formationSlots(): unknown shape '%s' (LINE, COLUMN, WEDGE, CIRCLE, BOX)",
                   shape);
      return nullptr;
    }
    slots.push_back(MT_Vector3(x, y, 0.0f));
  }
  PyObject *list = PyList_New(slots.size());
  for (size_t i = 0; i < slots.size(); i++)
    PyList_SET_ITEM(list, i, PyObjectFrom(slots[i]));
  return list;
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    findRandomPoint,
                    "findRandomPoint(includeFlags=None, excludeFlags=None):\n"
                    "Returns a random point on the navigation mesh (polygons weighted by area) or None\n")
{
  PyObject *ob_include = nullptr, *ob_exclude = nullptr;
  static const char *kwlist[] = {"includeFlags", "excludeFlags", nullptr};
  if (!PyArg_ParseTupleAndKeywords(
          args, kwds, "|OO:findRandomPoint", const_cast<char **>(kwlist), &ob_include, &ob_exclude))
    return nullptr;
  NAVMESH_PARSE_FILTER("findRandomPoint")
  MT_Vector3 result;
  if (!FindRandomPoint(filter, result))
    Py_RETURN_NONE;
  return PyObjectFrom(result);
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    findRandomPointAroundCircle,
                    "findRandomPointAroundCircle(center, radius, includeFlags=None, excludeFlags=None):\n"
                    "Returns a random point reachable from center within about radius, or None\n")
{
  PyObject *ob_center, *ob_include = nullptr, *ob_exclude = nullptr;
  float radius;
  static const char *kwlist[] = {"center", "radius", "includeFlags", "excludeFlags", nullptr};
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "Of|OO:findRandomPointAroundCircle",
                                   const_cast<char **>(kwlist),
                                   &ob_center,
                                   &radius,
                                   &ob_include,
                                   &ob_exclude))
    return nullptr;
  if (!(radius > 0.f) || !isfinite(radius)) {
    PyErr_SetString(PyExc_ValueError, "findRandomPointAroundCircle(radius): must be > 0");
    return nullptr;
  }
  NAVMESH_PARSE_FILTER("findRandomPointAroundCircle")
  MT_Vector3 center;
  if (!PyVecTo(ob_center, center))
    return nullptr;
  MT_Vector3 result;
  if (!FindRandomPointAroundCircle(center, radius, filter, result))
    Py_RETURN_NONE;
  return PyObjectFrom(result);
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    findPolysAroundCircle,
                    "findPolysAroundCircle(center, radius, includeFlags=None, excludeFlags=None):\n"
                    "Returns the polygons reachable from center whose path cost is within radius,\n"
                    "as a list of dicts {'center', 'flags', 'area', 'cost'}\n")
{
  PyObject *ob_center, *ob_include = nullptr, *ob_exclude = nullptr;
  PyObject *passFunction = nullptr, *costFunction = nullptr;
  float radius;
  static const char *kwlist[] = {
      "center", "radius", "includeFlags", "excludeFlags", "passFunction", "costFunction", nullptr};
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "Of|OOOO:findPolysAroundCircle",
                                   const_cast<char **>(kwlist),
                                   &ob_center,
                                   &radius,
                                   &ob_include,
                                   &ob_exclude,
                                   &passFunction,
                                   &costFunction))
    return nullptr;
  if (!navmesh_check_callable(passFunction, "findPolysAroundCircle(passFunction)") ||
      !navmesh_check_callable(costFunction, "findPolysAroundCircle(costFunction)"))
    return nullptr;
  if (!(radius > 0.f) || !isfinite(radius)) {
    PyErr_SetString(PyExc_ValueError, "findPolysAroundCircle(radius): must be > 0");
    return nullptr;
  }
  NAVMESH_PARSE_FILTER("findPolysAroundCircle")
  MT_Vector3 center;
  if (!PyVecTo(ob_center, center))
    return nullptr;
  std::vector<PolyInfo> polys;
  NAVMESH_PYTHON_FILTER(passFunction, costFunction)
  FindPolysAroundCircle(center, radius, filter, polys);
  NAVMESH_PYTHON_FILTER_CHECK()
  PyObject *list = PyList_New(polys.size());
  for (size_t i = 0; i < polys.size(); i++) {
    PyList_SET_ITEM(list,
                    i,
                    Py_BuildValue("{s:N,s:i,s:i,s:f}",
                                  "center",
                                  PyObjectFrom(polys[i].center),
                                  "flags",
                                  (int)polys[i].flags,
                                  "area",
                                  (int)polys[i].area,
                                  "cost",
                                  polys[i].cost));
  }
  return list;
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    moveAlongSurface,
                    "moveAlongSurface(start, goal, includeFlags=None, excludeFlags=None):\n"
                    "Moves from start towards goal constrained to the navigation mesh (sliding along\n"
                    "walls). Returns the reached position or None if start is not over the mesh\n")
{
  PyObject *ob_start, *ob_goal, *ob_include = nullptr, *ob_exclude = nullptr;
  static const char *kwlist[] = {"start", "goal", "includeFlags", "excludeFlags", nullptr};
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "OO|OO:moveAlongSurface",
                                   const_cast<char **>(kwlist),
                                   &ob_start,
                                   &ob_goal,
                                   &ob_include,
                                   &ob_exclude))
    return nullptr;
  NAVMESH_PARSE_FILTER("moveAlongSurface")
  MT_Vector3 start, goal;
  if (!PyVecTo(ob_start, start) || !PyVecTo(ob_goal, goal))
    return nullptr;
  MT_Vector3 result;
  if (!MoveAlongSurface(start, goal, filter, result))
    Py_RETURN_NONE;
  return PyObjectFrom(result);
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    seedRandom,
                    "seedRandom(seed): seeds the random generator of the random point queries\n"
                    "(shared by every navigation mesh)\n")
{
  long long seed;
  if (!PyArg_ParseTuple(args, "L:seedRandom", &seed))
    return nullptr;
  SeedRandom((unsigned int)(seed & 0xffffffff));
  Py_RETURN_NONE;
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    raycast,
                    "raycast(start, goal, includeFlags=None, excludeFlags=None, info=False): raycast from start to goal points\n"
                    "Returns a 0..1 hit factor (1 = clear); with info=True a dict {'t', 'clear', 'position', 'normal'}\n"
                    "or None if start is not over the navigation mesh\n")
{
  PyObject *ob_from, *ob_to, *ob_include = nullptr, *ob_exclude = nullptr;
  PyObject *passFunction = nullptr, *costFunction = nullptr;
  int includeFlags = -1, excludeFlags = -1, info = 0;
  static const char *kwlist[] = {
      "start", "goal", "includeFlags", "excludeFlags", "info", "passFunction", "useCosts", nullptr};
  int useCosts = 0;
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "OO|OOpOp:raycast",
                                   const_cast<char **>(kwlist),
                                   &ob_from,
                                   &ob_to,
                                   &ob_include,
                                   &ob_exclude,
                                   &info,
                                   &passFunction,
                                   &useCosts))
    return nullptr;
  if (!navmesh_check_callable(passFunction, "raycast(passFunction)"))
    return nullptr;
  if (!navmesh_parse_flags(ob_include, "raycast", "includeFlags", &includeFlags) ||
      !navmesh_parse_flags(ob_exclude, "raycast", "excludeFlags", &excludeFlags))
    return nullptr;
  MT_Vector3 from, to;
  if (!PyVecTo(ob_from, from) || !PyVecTo(ob_to, to))
    return nullptr;

  dtQueryFilter filterOverride;
  const dtQueryFilter *filter = navmesh_filter_override(
      m_filter, includeFlags, excludeFlags, filterOverride);

  bool clear = false, onMesh = false;
  float hitPos[3], hitNormal[3], cost = 0.0f;
  NAVMESH_PYTHON_FILTER(passFunction, costFunction)
  float hit = Raycast(from,
                      to,
                      filter,
                      &clear,
                      info ? hitPos : nullptr,
                      info ? hitNormal : nullptr,
                      &onMesh,
                      useCosts ? &cost : nullptr);
  NAVMESH_PYTHON_FILTER_CHECK()
  if (info) {
    if (!onMesh)
      Py_RETURN_NONE;
    PyObject *result;
    if (clear) {
      result = Py_BuildValue(
          "{s:f,s:O,s:O,s:O}", "t", hit, "clear", Py_True, "position", Py_None, "normal", Py_None);
    }
    else {
      result = Py_BuildValue("{s:f,s:O,s:N,s:N}",
                             "t",
                             hit,
                             "clear",
                             Py_False,
                             "position",
                             PyObjectFrom(MT_Vector3(hitPos)),
                             "normal",
                             PyObjectFrom(MT_Vector3(hitNormal)));
    }
    if (useCosts && result) {
      PyObject *pycost = PyFloat_FromDouble(cost);
      PyDict_SetItemString(result, "cost", pycost);
      Py_DECREF(pycost);
    }
    return result;
  }
  return PyFloat_FromDouble(hit);
}

EXP_PYMETHODDEF_DOC(KX_NavMeshObject,
                    draw,
                    "draw(mode=RM_TRIS): navigation mesh debug drawing\n"
                    "mode: RM_WALLS, RM_POLYS, RM_TRIS, RM_AREAS or RM_FLAGS\n")
{
  int arg = RM_TRIS;
  /* a failed parse must not return a value with the exception still set */
  if (!PyArg_ParseTuple(args, "|i:draw", &arg))
    return nullptr;
  /* out of range modes keep drawing tris, as before */
  DrawNavMesh((arg >= 0 && arg < RM_MAX) ? (NavMeshRenderMode)arg : RM_TRIS);
  Py_RETURN_NONE;
}

EXP_PYMETHODDEF_DOC_NOARGS(KX_NavMeshObject, rebuild, "rebuild(): rebuild navigation mesh\n")
{
  BuildNavMesh();
  Py_RETURN_NONE;
}

#endif  // WITH_PYTHON
