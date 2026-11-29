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

/** \file recast-tiles.cpp
 *  Recast baking of navmesh tiles (editor and game engine), after Sample_TileMesh of the
 *  recast demo.
 */

#include "recast-tiles.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

#include "DetourNavMesh.h"
#include "DetourCommon.h"
#include "DetourNavMeshBuilder.h"
#include "DetourTileCache.h"
#include "DetourTileCacheBuilder.h"
#include "Recast.h"
#include "RecastAlloc.h"

#include <zstd.h>

/* recast warnings and errors of the tiles built by this thread (recast_tiles_take_log) */
static thread_local std::vector<std::string> g_tileLog;

namespace {
struct LogContext : public rcContext {
  LogContext() : rcContext(true) {}
  void doLog(const rcLogCategory category, const char *msg, const int len) override
  {
    if (category >= RC_LOG_WARNING && g_tileLog.size() < 1000) {
      g_tileLog.emplace_back(msg, len);
    }
  }
};
}  // namespace

std::vector<std::string> recast_tiles_take_log()
{
  std::vector<std::string> log;
  log.swap(g_tileLog);
  return log;
}

void RecastTileGeometry::BuildIndex(float size)
{
  cells.clear();
  cellSize = 0.0f;
  if (tris.empty() || !(size > 0.0f)) {
    return;
  }
  cellSize = size;
  cellOrigin[0] = bmin[0];
  cellOrigin[1] = bmin[2];
  cellsX = std::max(1, int(ceilf((bmax[0] - bmin[0]) / size)) + 1);
  cellsZ = std::max(1, int(ceilf((bmax[2] - bmin[2]) / size)) + 1);
  cells.resize(size_t(cellsX) * cellsZ);
  for (size_t t = 0; t + 2 < tris.size(); t += 3) {
    float tmin[2] = {FLT_MAX, FLT_MAX}, tmax[2] = {-FLT_MAX, -FLT_MAX};
    for (int k = 0; k < 3; k++) {
      const float *v = &verts[tris[t + k] * 3];
      tmin[0] = std::min(tmin[0], v[0]);
      tmax[0] = std::max(tmax[0], v[0]);
      tmin[1] = std::min(tmin[1], v[2]);
      tmax[1] = std::max(tmax[1], v[2]);
    }
    const int x0 = std::clamp(int(floorf((tmin[0] - cellOrigin[0]) / size)), 0, cellsX - 1);
    const int x1 = std::clamp(int(floorf((tmax[0] - cellOrigin[0]) / size)), 0, cellsX - 1);
    const int z0 = std::clamp(int(floorf((tmin[1] - cellOrigin[1]) / size)), 0, cellsZ - 1);
    const int z1 = std::clamp(int(floorf((tmax[1] - cellOrigin[1]) / size)), 0, cellsZ - 1);
    for (int z = z0; z <= z1; z++) {
      for (int x = x0; x <= x1; x++) {
        cells[size_t(z) * cellsX + x].push_back(int(t));
      }
    }
  }
}

void RecastTileGeometry::ComputeBounds()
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

/* Rasterizes the triangles overlapping tile tileMin..tileMax (plus its border) into an eroded
 * compact heightfield. False when the tile has nothing walkable. */
static bool tile_compact_heightfield(rcContext &ctx,
                                     const RecastTileGeometry &geom,
                                     const RecastTileSettings &s,
                                     const float *tileMin,
                                     const float *tileMax,
                                     rcConfig &cfg,
                                     std::unique_ptr<rcCompactHeightfield, CompactDeleter> &r_chf)
{
  if (geom.tris.empty()) {
    return false;
  }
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

  /* triangles overlapping the tile (xz): the candidates of the index cells, or all */
  std::vector<int> candidates;
  if (geom.cellSize > 0.0f && !geom.cells.empty()) {
    const int x0 = std::clamp(int(floorf((cfg.bmin[0] - geom.cellOrigin[0]) / geom.cellSize)), 0, geom.cellsX - 1);
    const int x1 = std::clamp(int(floorf((cfg.bmax[0] - geom.cellOrigin[0]) / geom.cellSize)), 0, geom.cellsX - 1);
    const int z0 = std::clamp(int(floorf((cfg.bmin[2] - geom.cellOrigin[1]) / geom.cellSize)), 0, geom.cellsZ - 1);
    const int z1 = std::clamp(int(floorf((cfg.bmax[2] - geom.cellOrigin[1]) / geom.cellSize)), 0, geom.cellsZ - 1);
    for (int z = z0; z <= z1; z++) {
      for (int x = x0; x <= x1; x++) {
        const std::vector<int> &cell = geom.cells[size_t(z) * geom.cellsX + x];
        candidates.insert(candidates.end(), cell.begin(), cell.end());
      }
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
  }
  else {
    for (size_t t = 0; t + 2 < geom.tris.size(); t += 3) {
      candidates.push_back(int(t));
    }
  }
  std::vector<int> tris;
  for (const int t : candidates) {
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
    return false;
  }
  const int ntris = int(tris.size() / 3);
  const int nverts = int(geom.verts.size() / 3);

  std::unique_ptr<rcHeightfield, HeightfieldDeleter> solid(rcAllocHeightfield());
  if (!solid || !rcCreateHeightfield(&ctx, *solid, cfg.width, cfg.height, cfg.bmin, cfg.bmax, cfg.cs, cfg.ch))
  {
    return false;
  }
  std::vector<unsigned char> areas(ntris, 0);
  rcMarkWalkableTriangles(
      &ctx, cfg.walkableSlopeAngle, geom.verts.data(), nverts, tris.data(), ntris, areas.data());
  if (!rcRasterizeTriangles(
          &ctx, geom.verts.data(), nverts, tris.data(), areas.data(), ntris, *solid, cfg.walkableClimb))
  {
    return false;
  }
  if (s.filterLowHanging) {
    rcFilterLowHangingWalkableObstacles(&ctx, cfg.walkableClimb, *solid);
  }
  if (s.filterLedges) {
    rcFilterLedgeSpans(&ctx, cfg.walkableHeight, cfg.walkableClimb, *solid);
  }
  if (s.filterLowHeight) {
    rcFilterWalkableLowHeightSpans(&ctx, cfg.walkableHeight, *solid);
  }

  r_chf.reset(rcAllocCompactHeightfield());
  if (!r_chf || !rcBuildCompactHeightfield(&ctx, cfg.walkableHeight, cfg.walkableClimb, *solid, *r_chf)) {
    return false;
  }
  solid.reset();
  if (!rcErodeWalkableArea(&ctx, cfg.walkableRadius, *r_chf)) {
    return false;
  }
  /* area volumes overlapping the tile (marked after the erosion, a cut is grown already) */
  for (const RecastTileVolume &vol : geom.volumes) {
    if (vol.bmax[0] < cfg.bmin[0] || vol.bmin[0] > cfg.bmax[0] || vol.bmax[2] < cfg.bmin[2] ||
        vol.bmin[2] > cfg.bmax[2])
    {
      continue;
    }
    rcMarkConvexPolyArea(
        &ctx, vol.verts.data(), int(vol.verts.size() / 3), vol.hmin, vol.hmax, vol.area, *r_chf);
  }
  return true;
}

bool recast_tiles_make_volume(const std::vector<float> &points,
                              int area,
                              float agentRadius,
                              RecastTileVolume &r_volume)
{
  /* convex hull in xz (Andrew's monotone chain) */
  struct P {
    float x, z;
  };
  std::vector<P> pts;
  float hmin = FLT_MAX, hmax = -FLT_MAX;
  for (size_t i = 0; i + 2 < points.size(); i += 3) {
    pts.push_back({points[i], points[i + 2]});
    hmin = std::min(hmin, points[i + 1]);
    hmax = std::max(hmax, points[i + 1]);
  }
  std::sort(pts.begin(), pts.end(), [](const P &a, const P &b) {
    return a.x < b.x || (a.x == b.x && a.z < b.z);
  });
  pts.erase(std::unique(pts.begin(), pts.end(), [](const P &a, const P &b) {
              return a.x == b.x && a.z == b.z;
            }),
            pts.end());
  if (pts.size() < 3) {
    return false;
  }
  auto cross = [](const P &o, const P &a, const P &b) {
    return (a.x - o.x) * (b.z - o.z) - (a.z - o.z) * (b.x - o.x);
  };
  std::vector<P> hull(pts.size() * 2);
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
  if (hull.size() < 3) {
    return false;
  }
  r_volume.verts.clear();
  for (const P &h : hull) {
    r_volume.verts.push_back(h.x);
    r_volume.verts.push_back(hmin);
    r_volume.verts.push_back(h.z);
  }
  r_volume.hmin = hmin;
  r_volume.hmax = hmax;
  r_volume.area = area < 0  ? RC_NULL_AREA :
                  area == 0 ? RC_WALKABLE_AREA :
                              (unsigned char)std::min(area, 62);
  if (r_volume.area == RC_NULL_AREA && agentRadius > 0.0f) {
    /* a cut is marked after the erosion: grown by the agent radius like any obstacle */
    std::vector<float> grown(r_volume.verts.size() * 4);
    const int n = rcOffsetPoly(r_volume.verts.data(),
                               int(r_volume.verts.size() / 3),
                               agentRadius,
                               grown.data(),
                               int(grown.size() / 3));
    if (n >= 3) {
      grown.resize(n * 3);
      r_volume.verts = grown;
    }
  }
  r_volume.bmin[0] = r_volume.bmin[2] = FLT_MAX;
  r_volume.bmax[0] = r_volume.bmax[2] = -FLT_MAX;
  for (size_t i = 0; i + 2 < r_volume.verts.size(); i += 3) {
    r_volume.bmin[0] = std::min(r_volume.bmin[0], r_volume.verts[i]);
    r_volume.bmax[0] = std::max(r_volume.bmax[0], r_volume.verts[i]);
    r_volume.bmin[2] = std::min(r_volume.bmin[2], r_volume.verts[i + 2]);
    r_volume.bmax[2] = std::max(r_volume.bmax[2], r_volume.verts[i + 2]);
  }
  r_volume.bmin[1] = hmin;
  r_volume.bmax[1] = hmax;
  return true;
}

dtNavMesh *recast_tiles_create_navmesh(const RecastTileGeometry &geom,
                                       const RecastTileSettings &s,
                                       float r_origin[3],
                                       int *r_tilesX,
                                       int *r_tilesY,
                                       int layersPerTile)
{
  const float tileWorld = s.tileSize * s.cellSize;
  dtVcopy(r_origin, geom.bmin);
  *r_tilesX = std::max(1, (int)ceilf((geom.bmax[0] - geom.bmin[0]) / tileWorld));
  *r_tilesY = std::max(1, (int)ceilf((geom.bmax[2] - geom.bmin[2]) / tileWorld));
  /* tile and polygon bits of the 22 (or 48 with DT_POLYREF64) reference bits */
  const unsigned int tiles = dtNextPow2((unsigned int)(*r_tilesX * *r_tilesY * std::max(layersPerTile, 1)));
  const int tileBits = std::min((int)dtIlog2(tiles), sizeof(dtPolyRef) == 8 ? 20 : 14);
  const int polyBits = (sizeof(dtPolyRef) == 8 ? 48 : 22) - tileBits;
  dtNavMeshParams params;
  dtVcopy(params.orig, r_origin);
  params.tileWidth = tileWorld;
  params.tileHeight = tileWorld;
  params.maxTiles = 1 << tileBits;
  params.maxPolys = 1 << std::min(polyBits, 20);
  dtNavMesh *navmesh = new dtNavMesh;
  if (dtStatusFailed(navmesh->init(&params))) {
    delete navmesh;
    return nullptr;
  }
  return navmesh;
}

/* ------------------------------------------------------------------------
 * DetourTileCache: every tile is kept as heightfield layers. Obstacles are cut from the
 * layers and the navmesh tiles built again from them, without rasterizing the geometry. */

namespace {

/* layers are a few kB: stored as they are */
struct RawTileCacheCompressor : public dtTileCacheCompressor {
  int maxCompressedSize(const int bufferSize) override
  {
    return bufferSize;
  }
  dtStatus compress(const unsigned char *buffer,
                    const int bufferSize,
                    unsigned char *compressed,
                    const int maxCompressedSize,
                    int *compressedSize) override
  {
    if (bufferSize > maxCompressedSize) {
      return DT_FAILURE | DT_BUFFER_TOO_SMALL;
    }
    memcpy(compressed, buffer, bufferSize);
    *compressedSize = bufferSize;
    return DT_SUCCESS;
  }
  dtStatus decompress(const unsigned char *compressed,
                      const int compressedSize,
                      unsigned char *buffer,
                      const int maxBufferSize,
                      int *bufferSize) override
  {
    if (compressedSize > maxBufferSize) {
      return DT_FAILURE | DT_BUFFER_TOO_SMALL;
    }
    memcpy(buffer, compressed, compressedSize);
    *bufferSize = compressedSize;
    return DT_SUCCESS;
  }
};

/* layers compressed with zstd (several times smaller, the heights and areas repeat a lot) */
struct ZstdTileCacheCompressor : public dtTileCacheCompressor {
  int maxCompressedSize(const int bufferSize) override
  {
    return int(ZSTD_compressBound(size_t(bufferSize)));
  }
  dtStatus compress(const unsigned char *buffer,
                    const int bufferSize,
                    unsigned char *compressed,
                    const int maxCompressedSize,
                    int *compressedSize) override
  {
    const size_t n = ZSTD_compress(compressed, size_t(maxCompressedSize), buffer, size_t(bufferSize), 3);
    if (ZSTD_isError(n)) {
      return DT_FAILURE | DT_BUFFER_TOO_SMALL;
    }
    *compressedSize = int(n);
    return DT_SUCCESS;
  }
  dtStatus decompress(const unsigned char *compressed,
                      const int compressedSize,
                      unsigned char *buffer,
                      const int maxBufferSize,
                      int *bufferSize) override
  {
    const size_t n = ZSTD_decompress(buffer, size_t(maxBufferSize), compressed, size_t(compressedSize));
    if (ZSTD_isError(n)) {
      return DT_FAILURE | DT_BUFFER_TOO_SMALL;
    }
    *bufferSize = int(n);
    return DT_SUCCESS;
  }
};

/* walkable polygons: area 0 (the default of the authored navmeshes), walk flag; the off-mesh
 * links of the tile cache (detour keeps those starting in the tile) */
struct LinkMeshProcess : public dtTileCacheMeshProcess {
  int compression = RECAST_LAYERS_ZSTD; /* of the tile cache layers */
  /* detail meshes (heights inside the polygons) from the layer heights, world units, 0: none */
  float detailSampleDist = 0.0f, detailSampleMaxError = 0.0f;
  dtTileCache *tc = nullptr;
  struct DetailDeleter {
    void operator()(rcPolyMeshDetail *p) const
    {
      rcFreePolyMeshDetail(p);
    }
  };
  std::unique_ptr<rcPolyMeshDetail, DetailDeleter> detail;
  void BuildDetail(dtNavMeshCreateParams *params);
  std::vector<RecastTileLink> links;
  std::vector<float> verts, rad;
  std::vector<unsigned short> flags;
  std::vector<unsigned char> areas, dirs;
  std::vector<unsigned int> ids;

  void SetLinks(const std::vector<RecastTileLink> &l)
  {
    links = l;
    verts.clear();
    rad.clear();
    flags.clear();
    areas.clear();
    dirs.clear();
    ids.clear();
    for (const RecastTileLink &link : links) {
      verts.insert(verts.end(), link.start, link.start + 3);
      verts.insert(verts.end(), link.end, link.end + 3);
      rad.push_back(link.radius);
      flags.push_back(link.flags);
      areas.push_back(link.area);
      dirs.push_back(link.bidirectional ? DT_OFFMESH_CON_BIDIR : 0);
      ids.push_back(link.userId);
    }
  }

  void process(dtNavMeshCreateParams *params, unsigned char *polyAreas, unsigned short *polyFlags) override
  {
    for (int i = 0; i < params->polyCount; i++) {
      if (polyAreas[i] == DT_TILECACHE_WALKABLE_AREA) {
        polyAreas[i] = 0;
      }
      polyFlags[i] = 1;
    }
    BuildDetail(params);
    /* only the links starting on a polygon of this layer: detour adds a link to every layer
     * whose height range holds its start, the copies away from the polygons stay unconnected */
    tverts.clear();
    trad.clear();
    tflags.clear();
    tareas.clear();
    tdirs.clear();
    tids.clear();
    for (size_t i = 0; i < links.size(); i++) {
      if (!StartsOnLayer(params, links[i])) {
        continue;
      }
      tverts.insert(tverts.end(), verts.begin() + i * 6, verts.begin() + i * 6 + 6);
      trad.push_back(rad[i]);
      tflags.push_back(flags[i]);
      tareas.push_back(areas[i]);
      tdirs.push_back(dirs[i]);
      tids.push_back(ids[i]);
    }
    if (!tids.empty()) {
      params->offMeshConVerts = tverts.data();
      params->offMeshConRad = trad.data();
      params->offMeshConFlags = tflags.data();
      params->offMeshConAreas = tareas.data();
      params->offMeshConDir = tdirs.data();
      params->offMeshConUserID = tids.data();
      params->offMeshConCount = int(tids.size());
    }
  }

  static bool StartsOnLayer(const dtNavMeshCreateParams *params, const RecastTileLink &link)
  {
    const float *p = link.start;
    const float climb = params->walkableClimb;
    for (int i = 0; i < params->polyCount; i++) {
      const unsigned short *poly = &params->polys[i * 2 * params->nvp];
      float pv[DT_VERTS_PER_POLYGON * 3];
      int n = 0;
      float ymin = FLT_MAX, ymax = -FLT_MAX;
      for (int k = 0; k < params->nvp && poly[k] != 0xffff; k++, n++) {
        const unsigned short *v = &params->verts[poly[k] * 3];
        pv[n * 3 + 0] = params->bmin[0] + v[0] * params->cs;
        pv[n * 3 + 1] = params->bmin[1] + v[1] * params->ch;
        pv[n * 3 + 2] = params->bmin[2] + v[2] * params->cs;
        ymin = std::min(ymin, pv[n * 3 + 1]);
        ymax = std::max(ymax, pv[n * 3 + 1]);
      }
      if (n < 3 || p[1] < ymin - climb || p[1] > ymax + climb) {
        continue;
      }
      if (dtPointInPolygon(p, pv, n)) {
        return true;
      }
      for (int a = 0, b = n - 1; a < n; b = a++) {
        float t;
        if (dtDistancePtSegSqr2D(p, &pv[b * 3], &pv[a * 3], t) <= link.radius * link.radius) {
          return true;
        }
      }
    }
    return false;
  }

  /* links of the tile being built */
  std::vector<float> tverts, trad;
  std::vector<unsigned short> tflags;
  std::vector<unsigned char> tareas, tdirs;
  std::vector<unsigned int> tids;
};

struct LayerSetDeleter {
  void operator()(rcHeightfieldLayerSet *p) const
  {
    rcFreeHeightfieldLayerSet(p);
  }
};

/* stateless, shared by every tile cache (only used from the main thread, the layers are
 * built with the compressor alone) */
RawTileCacheCompressor g_tileCompressor;
ZstdTileCacheCompressor g_tileZstd;
dtTileCacheAlloc g_tileAlloc;

dtTileCacheCompressor *tile_compressor(int compression)
{
  return compression == RECAST_LAYERS_RAW ? (dtTileCacheCompressor *)&g_tileCompressor :
                                            (dtTileCacheCompressor *)&g_tileZstd;
}

/* the mesh process (links) of each tile cache: dtTileCache doesn't give it back */
std::mutex g_tileProcessMutex;
std::map<const dtTileCache *, LinkMeshProcess *> g_tileProcesses;

dtTileCache *tilecache_init(const dtTileCacheParams &params,
                            const std::vector<RecastTileLink> &links,
                            int compression,
                            float detailSampleDist,
                            float detailSampleMaxError)
{
  dtTileCache *tc = dtAllocTileCache();
  LinkMeshProcess *process = new LinkMeshProcess;
  process->SetLinks(links);
  process->compression = compression;
  process->tc = tc;
  process->detailSampleDist = detailSampleDist;
  process->detailSampleMaxError = detailSampleMaxError;
  if (!tc || dtStatusFailed(tc->init(&params, &g_tileAlloc, tile_compressor(compression), process))) {
    dtFreeTileCache(tc);
    delete process;
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(g_tileProcessMutex);
  g_tileProcesses[tc] = process;
  return tc;
}

/* A detail mesh for the polygons of a tile cache tile: the layer heights as a one span per cell
 * compact heightfield (one region, so the heights are read as they are) sampled by recast. The
 * tile cache tiles have flat polygons only, wrong by up to a meter on uneven ground. */
void LinkMeshProcess::BuildDetail(dtNavMeshCreateParams *params)
{
  detail.reset();
  if (!tc || detailSampleDist <= 0.0f || params->polyCount == 0) {
    return;
  }
  const dtCompressedTile *ct = tc->getTileAt(params->tileX, params->tileY, params->tileLayer);
  if (!ct || !ct->data) {
    return;
  }
  dtTileCacheLayer *layer = nullptr;
  if (dtStatusFailed(dtDecompressTileCacheLayer(
          &g_tileAlloc, tile_compressor(compression), ct->data, ct->dataSize, &layer)))
  {
    return;
  }
  const int w = layer->header->width, h = layer->header->height;
  std::unique_ptr<rcCompactHeightfield, CompactDeleter> chf(rcAllocCompactHeightfield());
  chf->width = w;
  chf->height = h;
  chf->borderSize = 0;
  chf->walkableHeight = (int)ceilf(params->walkableHeight / params->ch);
  chf->walkableClimb = (int)floorf(params->walkableClimb / params->ch);
  chf->cs = params->cs;
  chf->ch = params->ch;
  rcVcopy(chf->bmin, layer->header->bmin);
  rcVcopy(chf->bmax, layer->header->bmax);
  int nspans = 0;
  for (int i = 0; i < w * h; i++) {
    nspans += layer->heights[i] != 0xff ? 1 : 0;
  }
  chf->spanCount = nspans;
  chf->cells = (rcCompactCell *)rcAlloc(sizeof(rcCompactCell) * w * h, RC_ALLOC_PERM);
  chf->spans = (rcCompactSpan *)rcAlloc(sizeof(rcCompactSpan) * std::max(nspans, 1), RC_ALLOC_PERM);
  chf->areas = (unsigned char *)rcAlloc(std::max(nspans, 1), RC_ALLOC_PERM);
  memset(chf->cells, 0, sizeof(rcCompactCell) * w * h);
  int si = 0;
  for (int i = 0; i < w * h; i++) {
    if (layer->heights[i] == 0xff) {
      continue;
    }
    chf->cells[i].index = si;
    chf->cells[i].count = 1;
    rcCompactSpan &s = chf->spans[si];
    s.y = layer->heights[i];
    s.reg = 1;
    s.h = 0xff;
    s.con = 0;
    chf->areas[si] = layer->areas[i];
    si++;
  }
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      const int i = x + y * w;
      if (!chf->cells[i].count) {
        continue;
      }
      rcCompactSpan &s = chf->spans[chf->cells[i].index];
      for (int dir = 0; dir < 4; dir++) {
        const int nx = x + rcGetDirOffsetX(dir), ny = y + rcGetDirOffsetY(dir);
        const bool linked = (layer->cons[i] & (1 << dir)) && nx >= 0 && ny >= 0 && nx < w && ny < h &&
                            chf->cells[nx + ny * w].count;
        rcSetCon(s, dir, linked ? 0 : RC_NOT_CONNECTED);
      }
    }
  }
  dtFreeTileCacheLayer(&g_tileAlloc, layer);

  struct PolyMeshDeleter2 {
    void operator()(rcPolyMesh *p) const
    {
      rcFreePolyMesh(p);
    }
  };
  std::unique_ptr<rcPolyMesh, PolyMeshDeleter2> pm(rcAllocPolyMesh());
  const int nvp = params->nvp;
  pm->nverts = params->vertCount;
  pm->npolys = params->polyCount;
  pm->maxpolys = params->polyCount;
  pm->nvp = nvp;
  pm->verts = (unsigned short *)rcAlloc(sizeof(unsigned short) * 3 * pm->nverts, RC_ALLOC_PERM);
  memcpy(pm->verts, params->verts, sizeof(unsigned short) * 3 * pm->nverts);
  pm->polys = (unsigned short *)rcAlloc(sizeof(unsigned short) * 2 * nvp * pm->npolys, RC_ALLOC_PERM);
  memcpy(pm->polys, params->polys, sizeof(unsigned short) * 2 * nvp * pm->npolys);
  pm->regs = (unsigned short *)rcAlloc(sizeof(unsigned short) * pm->npolys, RC_ALLOC_PERM);
  pm->flags = (unsigned short *)rcAlloc(sizeof(unsigned short) * pm->npolys, RC_ALLOC_PERM);
  pm->areas = (unsigned char *)rcAlloc(pm->npolys, RC_ALLOC_PERM);
  for (int i = 0; i < pm->npolys; i++) {
    pm->regs[i] = 1;
    pm->flags[i] = params->polyFlags[i];
    pm->areas[i] = params->polyAreas[i];
  }
  rcVcopy(pm->bmin, params->bmin);
  rcVcopy(pm->bmax, params->bmax);
  pm->cs = params->cs;
  pm->ch = params->ch;
  pm->borderSize = 0;

  rcContext ctx(false);
  detail.reset(rcAllocPolyMeshDetail());
  if (!detail || !rcBuildPolyMeshDetail(&ctx, *pm, *chf, detailSampleDist, detailSampleMaxError, *detail)) {
    detail.reset();
    return;
  }
  params->detailMeshes = detail->meshes;
  params->detailVerts = detail->verts;
  params->detailVertsCount = detail->nverts;
  params->detailTris = detail->tris;
  params->detailTriCount = detail->ntris;
}

LinkMeshProcess *tilecache_process(const dtTileCache *tc)
{
  std::lock_guard<std::mutex> lock(g_tileProcessMutex);
  auto it = g_tileProcesses.find(tc);
  return it == g_tileProcesses.end() ? nullptr : it->second;
}

}  // namespace

int recast_tiles_build_layers(const RecastTileGeometry &geom,
                              const RecastTileSettings &s,
                              int tx,
                              int ty,
                              const float *tileMin,
                              const float *tileMax,
                              std::vector<std::vector<unsigned char>> &r_layers,
                              int compression)
{
  r_layers.clear();
  LogContext ctx;
  rcConfig cfg;
  std::unique_ptr<rcCompactHeightfield, CompactDeleter> chf;
  if (!tile_compact_heightfield(ctx, geom, s, tileMin, tileMax, cfg, chf)) {
    return 0;
  }
  std::unique_ptr<rcHeightfieldLayerSet, LayerSetDeleter> lset(rcAllocHeightfieldLayerSet());
  if (!lset || !rcBuildHeightfieldLayers(&ctx, *chf, cfg.borderSize, cfg.walkableHeight, *lset)) {
    return 0;
  }
  for (int i = 0; i < lset->nlayers && r_layers.size() < 255; i++) {
    const rcHeightfieldLayer &layer = lset->layers[i];
    dtTileCacheLayerHeader header;
    memset(&header, 0, sizeof(header));
    header.magic = DT_TILECACHE_MAGIC;
    header.version = DT_TILECACHE_VERSION;
    header.tx = tx;
    header.ty = ty;
    header.tlayer = int(r_layers.size());
    dtVcopy(header.bmin, layer.bmin);
    dtVcopy(header.bmax, layer.bmax);
    header.width = (unsigned char)layer.width;
    header.height = (unsigned char)layer.height;
    header.minx = (unsigned char)layer.minx;
    header.maxx = (unsigned char)layer.maxx;
    header.miny = (unsigned char)layer.miny;
    header.maxy = (unsigned char)layer.maxy;
    header.hmin = (unsigned short)layer.hmin;
    header.hmax = (unsigned short)layer.hmax;
    unsigned char *data = nullptr;
    int size = 0;
    if (dtStatusFailed(dtBuildTileCacheLayer(
            tile_compressor(compression), &header, layer.heights, layer.areas, layer.cons, &data, &size)))
    {
      continue;
    }
    r_layers.emplace_back(data, data + size);
    dtFree(data);
  }
  return int(r_layers.size());
}

dtTileCache *recast_tilecache_create(const RecastTileSettings &s,
                                     const float origin[3],
                                     int tilesX,
                                     int tilesY,
                                     const std::vector<RecastTileLink> &links)
{
  /* the layer header stores the tile size in a byte */
  if (s.tileSize < 1 || s.tileSize > 255) {
    return nullptr;
  }
  dtTileCacheParams params;
  memset(&params, 0, sizeof(params));
  dtVcopy(params.orig, origin);
  params.cs = s.cellSize;
  params.ch = s.cellHeight;
  params.width = s.tileSize;
  params.height = s.tileSize;
  params.walkableHeight = s.agentHeight;
  params.walkableRadius = s.agentRadius;
  params.walkableClimb = s.agentClimb;
  params.maxSimplificationError = s.edgeMaxError;
  params.maxTiles = tilesX * tilesY * RECAST_TILE_LAYERS;
  params.maxObstacles = RECAST_TILE_MAX_OBSTACLES;
  return tilecache_init(params,
                        links,
                        RECAST_LAYERS_ZSTD,
                        s.detailSampleDist < 0.9f ? 0.0f : s.cellSize * s.detailSampleDist,
                        s.cellHeight * s.detailSampleMaxError);
}

int recast_tilecache_set_tile(dtTileCache *tc,
                              dtNavMesh *navmesh,
                              int tx,
                              int ty,
                              const std::vector<std::vector<unsigned char>> &layers)
{
  /* the old layers and their navmesh tiles */
  const int MAX_AT = 64;
  dtCompressedTileRef refs[MAX_AT];
  const int nold = tc->getTilesAt(tx, ty, refs, MAX_AT);
  for (int i = 0; i < nold; i++) {
    tc->removeTile(refs[i], nullptr, nullptr);
  }
  const dtMeshTile *tiles[MAX_AT];
  const int nnav = static_cast<const dtNavMesh *>(navmesh)->getTilesAt(tx, ty, tiles, MAX_AT);
  for (int i = 0; i < nnav; i++) {
    navmesh->removeTile(navmesh->getTileRef(tiles[i]), nullptr, nullptr);
  }

  for (const std::vector<unsigned char> &layer : layers) {
    unsigned char *data = (unsigned char *)dtAlloc(int(layer.size()), DT_ALLOC_PERM);
    memcpy(data, layer.data(), layer.size());
    dtCompressedTileRef ref = 0;
    if (dtStatusFailed(tc->addTile(data, int(layer.size()), DT_COMPRESSEDTILE_FREE_DATA, &ref))) {
      dtFree(data);
      continue;
    }
    tc->buildNavMeshTile(ref, navmesh);
  }
  return static_cast<const dtNavMesh *>(navmesh)->getTilesAt(tx, ty, tiles, MAX_AT);
}

void recast_tilecache_free(dtTileCache *tc)
{
  if (!tc) {
    return;
  }
  LinkMeshProcess *process = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_tileProcessMutex);
    auto it = g_tileProcesses.find(tc);
    if (it != g_tileProcesses.end()) {
      process = it->second;
      g_tileProcesses.erase(it);
    }
  }
  dtFreeTileCache(tc);
  delete process;
}

bool recast_tilecache_set_link_flags(dtTileCache *tc, unsigned int userId, unsigned short flags)
{
  LinkMeshProcess *process = tilecache_process(tc);
  if (!process) {
    return false;
  }
  bool found = false;
  for (size_t i = 0; i < process->links.size(); i++) {
    if (process->links[i].userId == userId) {
      process->links[i].flags = flags;
      process->flags[i] = flags;
      found = true;
    }
  }
  return found;
}

static const char NAVMESH_DATA_MAGIC[4] = {'K', 'X', 'N', 'M'};
/* version 2: the tile cache layers (if any) follow the navmesh tiles
 * version 3: the off-mesh link table (arc, speed) before the tile cache */
static const int NAVMESH_DATA_VERSION = 3;

struct NavMeshDataHeader {
  char magic[4];
  int version;
  int refBits; /* sizeof(dtPolyRef) * 8 */
  int tileCount;
  dtNavMeshParams params;
};

template<typename T> static void data_append(std::vector<unsigned char> &out, const T &value)
{
  out.insert(out.end(), (const unsigned char *)&value, (const unsigned char *)&value + sizeof(T));
}

void recast_navmesh_serialize(const dtNavMesh *navmesh,
                              std::vector<unsigned char> &out,
                              const dtTileCache *tc,
                              const std::vector<RecastTileLink> *links)
{
  out.clear();
  if (!navmesh) {
    return;
  }
  NavMeshDataHeader header;
  memcpy(header.magic, NAVMESH_DATA_MAGIC, 4);
  header.version = NAVMESH_DATA_VERSION;
  header.refBits = int(sizeof(dtPolyRef) * 8);
  header.tileCount = 0;
  header.params = *navmesh->getParams();
  for (int i = 0; i < navmesh->getMaxTiles(); i++) {
    const dtMeshTile *tile = navmesh->getTile(i);
    if (tile && tile->header && tile->dataSize) {
      header.tileCount++;
    }
  }
  data_append(out, header);
  for (int i = 0; i < navmesh->getMaxTiles(); i++) {
    const dtMeshTile *tile = navmesh->getTile(i);
    if (!tile || !tile->header || !tile->dataSize) {
      continue;
    }
    const int size = tile->dataSize;
    data_append(out, size);
    out.insert(out.end(), tile->data, tile->data + size);
  }

  /* off-mesh links (the tile cache builds them again, the game animates them) */
  const int linkCount = links ? int(links->size()) : 0;
  data_append(out, linkCount);
  for (int i = 0; i < linkCount; i++) {
    data_append(out, (*links)[i]);
  }

  /* tile cache: its parameters and its layers */
  int layerCount = 0;
  if (tc) {
    for (int i = 0; i < tc->getTileCount(); i++) {
      const dtCompressedTile *tile = tc->getTile(i);
      if (tile->header && tile->data && tile->dataSize) {
        layerCount++;
      }
    }
  }
  /* 0: no layers, else their compression (RECAST_LAYERS_*) */
  const LinkMeshProcess *process = tc ? tilecache_process(tc) : nullptr;
  const int hasCache = tc ? (process ? process->compression : RECAST_LAYERS_RAW) : 0;
  /* 3: zstd layers, the detail mesh settings after the tile cache parameters */
  const int marker = hasCache == RECAST_LAYERS_ZSTD ? 3 : hasCache;
  data_append(out, marker);
  if (!tc) {
    return;
  }
  data_append(out, *tc->getParams());
  if (marker == 3) {
    data_append(out, process->detailSampleDist);
    data_append(out, process->detailSampleMaxError);
  }
  data_append(out, layerCount);
  for (int i = 0; i < tc->getTileCount(); i++) {
    const dtCompressedTile *tile = tc->getTile(i);
    if (!tile->header || !tile->data || !tile->dataSize) {
      continue;
    }
    data_append(out, tile->dataSize);
    out.insert(out.end(), tile->data, tile->data + tile->dataSize);
  }
}

template<typename T>
static bool data_read(const unsigned char *data, size_t size, size_t &pos, T &r_value)
{
  if (pos + sizeof(T) > size) {
    return false;
  }
  memcpy(&r_value, data + pos, sizeof(T));
  pos += sizeof(T);
  return true;
}

dtNavMesh *recast_navmesh_deserialize(const unsigned char *data,
                                      size_t size,
                                      std::string &error,
                                      dtTileCache **r_tc,
                                      std::vector<RecastTileLink> *r_links)
{
  if (r_tc) {
    *r_tc = nullptr;
  }
  if (r_links) {
    r_links->clear();
  }
  NavMeshDataHeader header;
  size_t pos = 0;
  if (!data_read(data, size, pos, header)) {
    error = "data too short";
    return nullptr;
  }
  if (memcmp(header.magic, NAVMESH_DATA_MAGIC, 4) != 0 || header.version < 1 ||
      header.version > NAVMESH_DATA_VERSION)
  {
    error = "not navigation mesh data (getNavMeshData)";
    return nullptr;
  }
  if (header.refBits != int(sizeof(dtPolyRef) * 8)) {
    error = "data saved with another polygon reference size (WITH_GAMEENGINE_RECAST_POLYREF64)";
    return nullptr;
  }
  std::unique_ptr<dtNavMesh> navmesh(new dtNavMesh);
  if (dtStatusFailed(navmesh->init(&header.params))) {
    error = "invalid navigation mesh parameters";
    return nullptr;
  }
  for (int t = 0; t < header.tileCount; t++) {
    int tileSize = 0;
    if (!data_read(data, size, pos, tileSize) || tileSize <= 0 || pos + tileSize > size) {
      error = "truncated data";
      return nullptr;
    }
    unsigned char *tileData = (unsigned char *)dtAlloc(tileSize, DT_ALLOC_PERM);
    memcpy(tileData, data + pos, tileSize);
    pos += tileSize;
    if (dtStatusFailed(navmesh->addTile(tileData, tileSize, DT_TILE_FREE_DATA, 0, nullptr))) {
      dtFree(tileData);
      error = "invalid tile data";
      return nullptr;
    }
  }
  if (header.version < 2) {
    return navmesh.release();
  }

  std::vector<RecastTileLink> links;
  if (header.version >= 3) {
    int linkCount = 0;
    if (!data_read(data, size, pos, linkCount) || linkCount < 0) {
      error = "truncated data";
      return nullptr;
    }
    links.resize(linkCount);
    for (int i = 0; i < linkCount; i++) {
      if (!data_read(data, size, pos, links[i])) {
        error = "truncated data";
        return nullptr;
      }
    }
  }
  if (r_links) {
    *r_links = links;
  }

  int hasCache = 0;
  if (!data_read(data, size, pos, hasCache)) {
    error = "truncated data";
    return nullptr;
  }
  if (!hasCache) {
    return navmesh.release();
  }
  dtTileCacheParams params;
  int layerCount = 0;
  if (!data_read(data, size, pos, params)) {
    error = "truncated data";
    return nullptr;
  }
  /* data saved before the detail settings: the scene defaults (6 cells, 1 cell height) */
  float detailSampleDist = params.cs * 6.0f, detailSampleMaxError = params.ch;
  int compression = hasCache;
  if (hasCache == 3) {
    compression = RECAST_LAYERS_ZSTD;
    if (!data_read(data, size, pos, detailSampleDist) || !data_read(data, size, pos, detailSampleMaxError)) {
      error = "truncated data";
      return nullptr;
    }
  }
  if (!data_read(data, size, pos, layerCount) || layerCount < 0)
  {
    error = "truncated data";
    return nullptr;
  }
  if (!r_tc) {
    /* the caller doesn't use the layers */
    return navmesh.release();
  }
  dtTileCache *tc = tilecache_init(params, links, compression, detailSampleDist, detailSampleMaxError);
  if (!tc) {
    error = "invalid tile cache parameters";
    return nullptr;
  }
  for (int i = 0; i < layerCount; i++) {
    int layerSize = 0;
    if (!data_read(data, size, pos, layerSize) || layerSize <= 0 || pos + layerSize > size) {
      recast_tilecache_free(tc);
      error = "truncated data";
      return nullptr;
    }
    unsigned char *layer = (unsigned char *)dtAlloc(layerSize, DT_ALLOC_PERM);
    memcpy(layer, data + pos, layerSize);
    pos += layerSize;
    if (dtStatusFailed(tc->addTile(layer, layerSize, DT_COMPRESSEDTILE_FREE_DATA, nullptr))) {
      dtFree(layer);
      recast_tilecache_free(tc);
      error = "invalid tile cache layer";
      return nullptr;
    }
  }
  *r_tc = tc;
  return navmesh.release();
}

int recast_tiles_rebake(const unsigned char *data,
                        size_t size,
                        const RecastTileGeometry &geom,
                        RecastTileSettings s,
                        const float rmin[3],
                        const float rmax[3],
                        std::vector<unsigned char> &out,
                        std::string &error)
{
  out.clear();
  dtTileCache *tc = nullptr;
  std::unique_ptr<dtNavMesh> navmesh(recast_navmesh_deserialize(data, size, error, &tc, nullptr));
  if (!navmesh) {
    return -1;
  }
  if (!tc) {
    error = "the data has no tile cache layers, bake it again";
    return -1;
  }
  const dtTileCacheParams *p = tc->getParams();
  if (fabsf(p->cs - s.cellSize) > 1e-5f || fabsf(p->ch - s.cellHeight) > 1e-5f ||
      fabsf(p->walkableRadius - s.agentRadius) > 1e-5f ||
      fabsf(p->walkableHeight - s.agentHeight) > 1e-5f ||
      fabsf(p->walkableClimb - s.agentClimb) > 1e-5f)
  {
    recast_tilecache_free(tc);
    error = "the navmesh settings changed since the bake, bake it again";
    return -1;
  }
  s.tileSize = p->width;
  /* the links of the tiles built from now on, the layers as the stored ones */
  int compression = RECAST_LAYERS_ZSTD;
  if (LinkMeshProcess *process = tilecache_process(tc)) {
    process->SetLinks(geom.links);
    compression = process->compression;
  }
  const float tileWorld = p->width * p->cs;
  RecastTileGeometry indexed = geom;
  indexed.BuildIndex(tileWorld);
  const int x0 = (int)floorf((rmin[0] - p->orig[0]) / tileWorld);
  const int y0 = (int)floorf((rmin[2] - p->orig[2]) / tileWorld);
  const int x1 = (int)floorf((rmax[0] - p->orig[0]) / tileWorld);
  const int y1 = (int)floorf((rmax[2] - p->orig[2]) / tileWorld);
  int built = 0;
  std::vector<std::vector<unsigned char>> layers;
  for (int ty = y0; ty <= y1; ty++) {
    for (int tx = x0; tx <= x1; tx++) {
      const float tmin[3] = {p->orig[0] + tx * tileWorld, p->orig[1], p->orig[2] + ty * tileWorld};
      const float tmax[3] = {
          p->orig[0] + (tx + 1) * tileWorld, p->orig[1], p->orig[2] + (ty + 1) * tileWorld};
      recast_tiles_build_layers(indexed, s, tx, ty, tmin, tmax, layers, compression);
      recast_tilecache_set_tile(tc, navmesh.get(), tx, ty, layers);
      built++;
    }
  }
  recast_navmesh_serialize(navmesh.get(), out, tc, &geom.links);
  recast_tilecache_free(tc);
  return built;
}

bool recast_navmesh_stats(const unsigned char *data, size_t size, RecastNavMeshStats &r_stats)
{
  r_stats = RecastNavMeshStats();
  std::string error;
  dtTileCache *tc = nullptr;
  std::unique_ptr<dtNavMesh> navmesh(recast_navmesh_deserialize(data, size, error, &tc));
  if (!navmesh) {
    return false;
  }
  const dtNavMesh *cnav = navmesh.get();
  for (int i = 0; i < cnav->getMaxTiles(); i++) {
    const dtMeshTile *tile = cnav->getTile(i);
    if (tile && tile->header) {
      r_stats.tiles++;
      r_stats.polygons += tile->header->polyCount - tile->header->offMeshConCount;
      r_stats.vertices += tile->header->vertCount;
      r_stats.links += tile->header->offMeshConCount;
    }
  }
  if (tc) {
    for (int i = 0; i < tc->getTileCount(); i++) {
      r_stats.layers += tc->getTile(i)->header ? 1 : 0;
    }
    recast_tilecache_free(tc);
  }
  return true;
}

bool recast_navmesh_polygons(const unsigned char *data,
                             size_t size,
                             std::vector<float> &r_positions,
                             std::vector<int> &r_faceSizes,
                             std::vector<int> &r_corners,
                             std::vector<int> &r_flags,
                             std::vector<int> &r_areas)
{
  std::string error;
  std::unique_ptr<dtNavMesh> navmesh(recast_navmesh_deserialize(data, size, error, nullptr));
  if (!navmesh) {
    return false;
  }
  const dtNavMesh *cnav = navmesh.get();
  for (int i = 0; i < cnav->getMaxTiles(); i++) {
    const dtMeshTile *tile = cnav->getTile(i);
    if (!tile || !tile->header) {
      continue;
    }
    const int base = int(r_positions.size() / 3);
    r_positions.insert(r_positions.end(), tile->verts, tile->verts + tile->header->vertCount * 3);
    for (int p = 0; p < tile->header->polyCount; p++) {
      const dtPoly &poly = tile->polys[p];
      if (poly.getType() == DT_POLYTYPE_OFFMESH_CONNECTION || poly.vertCount < 3) {
        continue;
      }
      for (int k = 0; k < poly.vertCount; k++) {
        r_corners.push_back(base + poly.verts[k]);
      }
      r_faceSizes.push_back(poly.vertCount);
      r_flags.push_back(poly.flags);
      r_areas.push_back(poly.getArea());
    }
  }
  return true;
}

int recast_tiles_bake(const RecastTileGeometry &geom,
                      const RecastTileSettings &s,
                      std::vector<unsigned char> &out)
{
  out.clear();
  float origin[3];
  int tilesX = 0, tilesY = 0;
  std::unique_ptr<dtNavMesh> navmesh(
      recast_tiles_create_navmesh(geom, s, origin, &tilesX, &tilesY, RECAST_TILE_LAYERS));
  RecastTileGeometry indexed = geom;
  indexed.BuildIndex(s.tileSize * s.cellSize);
  if (!navmesh) {
    return 0;
  }
  dtTileCache *tc = recast_tilecache_create(s, origin, tilesX, tilesY, geom.links);
  if (!tc) {
    return 0;
  }
  /* same tiles as a runtime buildTiled: the game can cut obstacles from the stored layers */
  const float tileWorld = s.tileSize * s.cellSize;
  std::vector<std::vector<unsigned char>> layers;
  for (int ty = 0; ty < tilesY; ty++) {
    for (int tx = 0; tx < tilesX; tx++) {
      const float tmin[3] = {origin[0] + tx * tileWorld, origin[1], origin[2] + ty * tileWorld};
      const float tmax[3] = {
          origin[0] + (tx + 1) * tileWorld, origin[1], origin[2] + (ty + 1) * tileWorld};
      recast_tiles_build_layers(indexed, s, tx, ty, tmin, tmax, layers);
      recast_tilecache_set_tile(tc, navmesh.get(), tx, ty, layers);
    }
  }
  int built = 0;
  const dtNavMesh *cnav = navmesh.get();
  for (int i = 0; i < cnav->getMaxTiles(); i++) {
    const dtMeshTile *tile = cnav->getTile(i);
    if (tile && tile->header && tile->dataSize) {
      built++;
    }
  }
  if (built > 0) {
    recast_navmesh_serialize(navmesh.get(), out, tc, &geom.links);
  }
  recast_tilecache_free(tc);
  return built;
}
