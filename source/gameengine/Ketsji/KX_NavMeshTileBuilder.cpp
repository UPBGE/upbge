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
 * ***** END GPL LICENSE BLOCK *****
 */

/** \file KX_NavMeshTileBuilder.cpp
 *  \ingroup ketsji
 *  Runtime Recast build of a navmesh tile, after Sample_TileMesh of the recast demo.
 */

#include "KX_NavMeshTileBuilder.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <memory>

#include "DetourNavMesh.h"
#include "DetourNavMeshBuilder.h"
#include "Recast.h"

void KX_NavMeshGeometry::ComputeBounds()
{
  bmin[0] = bmin[1] = bmin[2] = FLT_MAX;
  bmax[0] = bmax[1] = bmax[2] = -FLT_MAX;
  for (size_t i = 0; i + 2 < verts.size(); i += 3) {
    for (int k = 0; k < 3; k++) {
      bmin[k] = std::min(bmin[k], verts[i + k]);
      bmax[k] = std::max(bmax[k], verts[i + k]);
    }
  }
}

namespace {

/* owners of the recast intermediate data of one tile */
struct HeightfieldDeleter {
  void operator()(rcHeightfield *p) const
  {
    rcFreeHeightField(p);
  }
};
struct CompactDeleter {
  void operator()(rcCompactHeightfield *p) const
  {
    rcFreeCompactHeightfield(p);
  }
};
struct ContourDeleter {
  void operator()(rcContourSet *p) const
  {
    rcFreeContourSet(p);
  }
};
struct PolyMeshDeleter {
  void operator()(rcPolyMesh *p) const
  {
    rcFreePolyMesh(p);
  }
};
struct DetailDeleter {
  void operator()(rcPolyMeshDetail *p) const
  {
    rcFreePolyMeshDetail(p);
  }
};

}  // namespace

unsigned char *KX_BuildNavMeshTile(const KX_NavMeshGeometry &geom,
                                   const KX_NavMeshBuildSettings &s,
                                   int tx,
                                   int ty,
                                   const float *tileMin,
                                   const float *tileMax,
                                   const std::vector<KX_NavMeshObstacle> &obstacles,
                                   int *r_dataSize)
{
  *r_dataSize = 0;
  if (geom.tris.empty()) {
    return nullptr;
  }
  rcContext ctx(false);

  rcConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.cs = s.cellSize;
  cfg.ch = s.cellHeight;
  cfg.walkableSlopeAngle = s.maxSlope;
  cfg.walkableHeight = (int)ceilf(s.agentHeight / cfg.ch);
  cfg.walkableClimb = (int)floorf(s.agentClimb / cfg.ch);
  cfg.walkableRadius = (int)ceilf(s.agentRadius / cfg.cs);
  cfg.maxEdgeLen = (int)(s.edgeMaxLen / s.cellSize);
  cfg.maxSimplificationError = s.edgeMaxError;
  cfg.minRegionArea = (int)rcSqr(s.regionMinSize);
  cfg.mergeRegionArea = (int)rcSqr(s.regionMergeSize);
  cfg.maxVertsPerPoly = std::clamp(s.vertsPerPoly, 3, DT_VERTS_PER_POLYGON);
  cfg.tileSize = s.tileSize;
  cfg.borderSize = cfg.walkableRadius + 3;
  cfg.width = cfg.tileSize + cfg.borderSize * 2;
  cfg.height = cfg.tileSize + cfg.borderSize * 2;
  cfg.detailSampleDist = s.detailSampleDist < 0.9f ? 0 : s.cellSize * s.detailSampleDist;
  cfg.detailSampleMaxError = s.cellHeight * s.detailSampleMaxError;

  /* the tile plus a border the agent radius erodes, the whole geometry height */
  rcVcopy(cfg.bmin, tileMin);
  rcVcopy(cfg.bmax, tileMax);
  cfg.bmin[1] = geom.bmin[1];
  cfg.bmax[1] = geom.bmax[1];
  cfg.bmin[0] -= cfg.borderSize * cfg.cs;
  cfg.bmin[2] -= cfg.borderSize * cfg.cs;
  cfg.bmax[0] += cfg.borderSize * cfg.cs;
  cfg.bmax[2] += cfg.borderSize * cfg.cs;

  /* triangles overlapping the tile (xz) */
  std::vector<int> tris;
  for (size_t t = 0; t + 2 < geom.tris.size(); t += 3) {
    float tmin[2] = {FLT_MAX, FLT_MAX}, tmax[2] = {-FLT_MAX, -FLT_MAX};
    for (int k = 0; k < 3; k++) {
      const float *v = &geom.verts[geom.tris[t + k] * 3];
      tmin[0] = std::min(tmin[0], v[0]);
      tmax[0] = std::max(tmax[0], v[0]);
      tmin[1] = std::min(tmin[1], v[2]);
      tmax[1] = std::max(tmax[1], v[2]);
    }
    if (tmax[0] < cfg.bmin[0] || tmin[0] > cfg.bmax[0] || tmax[1] < cfg.bmin[2] ||
        tmin[1] > cfg.bmax[2])
    {
      continue;
    }
    tris.insert(tris.end(), geom.tris.begin() + t, geom.tris.begin() + t + 3);
  }
  if (tris.empty()) {
    return nullptr;
  }
  const int ntris = int(tris.size() / 3);
  const int nverts = int(geom.verts.size() / 3);

  std::unique_ptr<rcHeightfield, HeightfieldDeleter> solid(rcAllocHeightfield());
  if (!solid || !rcCreateHeightfield(&ctx, *solid, cfg.width, cfg.height, cfg.bmin, cfg.bmax, cfg.cs, cfg.ch))
  {
    return nullptr;
  }
  std::vector<unsigned char> areas(ntris, 0);
  rcMarkWalkableTriangles(
      &ctx, cfg.walkableSlopeAngle, geom.verts.data(), nverts, tris.data(), ntris, areas.data());
  if (!rcRasterizeTriangles(
          &ctx, geom.verts.data(), nverts, tris.data(), areas.data(), ntris, *solid, cfg.walkableClimb))
  {
    return nullptr;
  }
  rcFilterLowHangingWalkableObstacles(&ctx, cfg.walkableClimb, *solid);
  rcFilterLedgeSpans(&ctx, cfg.walkableHeight, cfg.walkableClimb, *solid);
  rcFilterWalkableLowHeightSpans(&ctx, cfg.walkableHeight, *solid);

  std::unique_ptr<rcCompactHeightfield, CompactDeleter> chf(rcAllocCompactHeightfield());
  if (!chf || !rcBuildCompactHeightfield(&ctx, cfg.walkableHeight, cfg.walkableClimb, *solid, *chf)) {
    return nullptr;
  }
  solid.reset();
  if (!rcErodeWalkableArea(&ctx, cfg.walkableRadius, *chf)) {
    return nullptr;
  }
  /* obstacles, grown by the agent radius (the erosion is done) */
  for (const KX_NavMeshObstacle &ob : obstacles) {
    if (ob.box) {
      float footprint[12], grown[12 * 4];
      memcpy(footprint, ob.corners, sizeof(footprint));
      const int n = rcOffsetPoly(footprint, 4, s.agentRadius, grown, 16);
      if (n >= 3) {
        rcMarkConvexPolyArea(
            &ctx, grown, n, ob.corners[0][1], ob.corners[0][1] + ob.height, RC_NULL_AREA, *chf);
      }
    }
    else {
      rcMarkCylinderArea(&ctx, ob.pos, ob.radius + s.agentRadius, ob.height, RC_NULL_AREA, *chf);
    }
  }
  if (!rcBuildDistanceField(&ctx, *chf) ||
      !rcBuildRegions(&ctx, *chf, cfg.borderSize, cfg.minRegionArea, cfg.mergeRegionArea))
  {
    return nullptr;
  }

  std::unique_ptr<rcContourSet, ContourDeleter> cset(rcAllocContourSet());
  if (!cset || !rcBuildContours(&ctx, *chf, cfg.maxSimplificationError, cfg.maxEdgeLen, *cset)) {
    return nullptr;
  }
  if (cset->nconts == 0) {
    return nullptr;
  }
  std::unique_ptr<rcPolyMesh, PolyMeshDeleter> pmesh(rcAllocPolyMesh());
  if (!pmesh || !rcBuildPolyMesh(&ctx, *cset, cfg.maxVertsPerPoly, *pmesh)) {
    return nullptr;
  }
  std::unique_ptr<rcPolyMeshDetail, DetailDeleter> dmesh(rcAllocPolyMeshDetail());
  if (!dmesh || !rcBuildPolyMeshDetail(&ctx, *pmesh, *chf, cfg.detailSampleDist, cfg.detailSampleMaxError, *dmesh))
  {
    return nullptr;
  }
  chf.reset();
  cset.reset();
  if (pmesh->npolys == 0 || pmesh->nverts >= 0xffff) {
    return nullptr;
  }

  /* walkable polygons: area 0 (the default of the authored navmeshes), walk flag */
  for (int i = 0; i < pmesh->npolys; i++) {
    if (pmesh->areas[i] == RC_WALKABLE_AREA) {
      pmesh->areas[i] = 0;
    }
    pmesh->flags[i] = 1;
  }

  dtNavMeshCreateParams params;
  memset(&params, 0, sizeof(params));
  params.verts = pmesh->verts;
  params.vertCount = pmesh->nverts;
  params.polys = pmesh->polys;
  params.polyAreas = pmesh->areas;
  params.polyFlags = pmesh->flags;
  params.polyCount = pmesh->npolys;
  params.nvp = pmesh->nvp;
  params.detailMeshes = dmesh->meshes;
  params.detailVerts = dmesh->verts;
  params.detailVertsCount = dmesh->nverts;
  params.detailTris = dmesh->tris;
  params.detailTriCount = dmesh->ntris;
  params.walkableHeight = s.agentHeight;
  params.walkableRadius = s.agentRadius;
  params.walkableClimb = s.agentClimb;
  params.tileX = tx;
  params.tileY = ty;
  params.tileLayer = 0;
  rcVcopy(params.bmin, pmesh->bmin);
  rcVcopy(params.bmax, pmesh->bmax);
  params.cs = cfg.cs;
  params.ch = cfg.ch;
  params.buildBvTree = true;

  unsigned char *data = nullptr;
  if (!dtCreateNavMeshData(&params, &data, r_dataSize)) {
    return nullptr;
  }
  return data;
}
