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
#pragma once

#include <vector>

#include "DetourNavMesh.h"
#include "DetourCrowd.h"
#include "DetourNavMeshQuery.h"
#include "EXP_PyObjectPlus.h"
#include "KX_GameObject.h"
#include "KX_NavMeshTileBuilder.h"

class dtTileCache;

#include <array>
#include <deque>
#include <future>
#include <map>
#include <set>
#include <memory>
#include <string>

class KX_NavMeshObject : public KX_GameObject {
  Py_Header

      protected : dtNavMesh *m_navMesh;
  dtNavMeshQuery *m_navQuery;
  dtQueryFilter m_filter;
  bool m_filterAuthored; /* m_filter got the authored costs and flags */

 public:
  /** off-mesh link (wire edge of the navmesh mesh), positions in mesh local space */
  struct OffMeshLink {
    MT_Vector3 start;
    MT_Vector3 end;
    float radius;
    bool bidirectional;
    unsigned short flags;
    unsigned char area;
    float arc;   /* jump arc height, mesh units (0: straight) */
    float speed; /* speed factor along the link */
    dtPolyRef ref; /* 0 when detour did not create it */
  };

 protected:
  std::vector<OffMeshLink> m_links;

  /* detour crowd, see AddCrowdAgent() */
  struct CrowdAgent {
    KX_GameObject *object = nullptr;
    float heightOffset = 0.0f; /* object origin height above the navmesh */
  };
  dtCrowd *m_crowd;
  float m_crowdMaxRadius;
  double m_crowdTime;
  unsigned int m_crowdGeneration;
  std::vector<CrowdAgent> m_crowdAgents;
  std::vector<std::pair<int, int>> m_crowdFilters; /* include/exclude flags of each filter */
  bool EnsureCrowd(float radius);
  void FreeCrowd();
  void RefreshCrowdFilters();

  blender::Mesh *GetSourceMesh();

  /* runtime tiled navmesh (buildTiled) */
  int m_crowdMaxAgents; /* agents of the next crowd created */
  bool m_tiled;
  KX_NavMeshBuildSettings m_tileSettings;
  std::vector<std::string> m_tileSources; /* names of the objects baked */
  float m_tileOrigin[3];
  int m_tilesX, m_tilesY;
  KX_NavMeshGeometry m_tileGeometry; /* cached geometry of the sources */
  bool CollectTileGeometry(KX_NavMeshGeometry &geom);
  int BuildTiles(const KX_NavMeshGeometry &geom, int x0, int y0, int x1, int y1);
  bool BuildTiledNavMesh();

 public:
  /** dynamic obstacle, world space */
  struct Obstacle {
    bool box;
    MT_Vector3 position; /* bottom center */
    float radius;        /* cylinder */
    float height;
    MT_Vector3 halfExtents; /* box, x and y */
    float angle;            /* box rotation around z */
    unsigned int ref;       /* dtObstacleRef in the tile cache, 0 when not in it */
  };

 protected:
  std::map<int, Obstacle> m_obstacles;

  /* cost zones: their polygons get a reserved area id (48..63) with the zone cost */
  struct CostZone {
    MT_Vector3 position;
    float radius;
    float height;
    float cost;
    double expiry; /* < 0: permanent */
    unsigned char area;
    std::vector<std::pair<dtPolyRef, unsigned char>> polys; /* polygon, original area */
  };
  std::map<int, CostZone> m_costZones;

  /* tile streaming: a copy of every tile, only the ones near the streaming
   * center are in the navmesh */
  struct StreamedTile {
    std::vector<unsigned char> data;
    float bmin[3], bmax[3];
    bool loaded;
  };
  bool m_streaming;

  /* tiles baked in the background (asyncRebuild), applied in order at the end of
   * the logic frames */
  struct TileResult {
    int tx, ty;
    std::vector<std::vector<unsigned char>> layers; /* tile cache layers, none: empty tile */
  };
  /* futures can't be copied: a replica starts without jobs */
  struct TileJobQueue : std::deque<std::future<std::vector<TileResult>>> {
    TileJobQueue() = default;
    TileJobQueue(const TileJobQueue &) {}
    TileJobQueue &operator=(const TileJobQueue &)
    {
      return *this;
    }
  };
  TileJobQueue m_tileJobs;
  int m_pendingTiles;
  bool m_asyncRebuild;
  void ApplyTileJobs(bool wait, bool discard);
  static std::set<KX_NavMeshObject *> &PendingNavMeshes();
  std::map<std::array<int, 3>, StreamedTile> m_tileStore;
  int m_nextCostZone;
  void ExpireCostZones();
  void ReleaseCostZone(CostZone &zone);

  /* path searches spread over frames (requestPath/pollPath) */
  struct PathRequest {
    std::shared_ptr<dtNavMeshQuery> query;
    dtQueryFilter filter;
    float spos[3], epos[3];
    bool valid;
  };
  std::map<int, PathRequest> m_pathRequests;
  int m_nextPathRequest;
  int m_nextObstacle;
  /* tile cache of the tiled navmesh, obstacle requests not built yet */
  dtTileCache *m_tileCache;
  int m_obstacleOps;
  /* waiting to be sent to the tile cache, a few at a time */
  std::deque<unsigned int> m_obstacleRemovals;
  std::set<int> m_obstacleQueue;
  int ObstacleWork() const;
  bool TileCacheAdd(Obstacle &ob);
  /* the obstacle (moved or on new layers) is cut again */
  void QueueObstacle(int id, Obstacle &ob);
  void ReaddObstacles(int x0, int y0, int x1, int y1);
  /* builds the requested tile cache tiles, budgetMs < 0: all of them */
  void FlushTileCache(double budgetMs);
  void SyncStreamedTiles();
  std::vector<RecastTileLink> DetourLinks() const;
  /* obstacles of the objects with the navmesh_obstacle property, by object */
  struct ObjectObstacle {
    int id;
    MT_Vector3 position;
    float angle;
    bool seen;
  };
  std::map<KX_GameObject *, ObjectObstacle> m_objectObstacles;
  void SyncObjectObstacles();
  bool ObjectObstacleShape(KX_GameObject *gameobj, int shape, Obstacle &ob);
  static std::set<KX_NavMeshObject *> &TileCacheNavMeshes();
  std::vector<std::string> SceneNames(const char *prop, const char *defaults);
  void RefreshLinkRefs();
  int RebuildTilesCached(const MT_Vector3 &wmin, const MT_Vector3 &wmax);

  bool BuildVertIndArrays(float *&vertices,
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
                          int *&polyAreas);

 public:
  KX_NavMeshObject();
  ~KX_NavMeshObject();

  virtual KX_PythonProxy *NewInstance();
  virtual void ProcessReplica();

  bool BuildNavMesh();
  dtNavMesh *GetNavMesh();
  dtNavMeshQuery *GetNavQuery();
  dtQueryFilter *GetFilter();
  int FindPath(const MT_Vector3 &from,
               const MT_Vector3 &to,
               float *path,
               int maxPathLen,
               const dtQueryFilter *filter = nullptr,
               int options = 0,
               bool *partial = nullptr,
               int *pathLinks = nullptr,
               bool anyAngle = false);
  /** straight path (world space) along a polygon corridor */
  int StraightPath(const float *spos,
                   const float *epos,
                   const dtPolyRef *polys,
                   int npolys,
                   float *path,
                   int maxPathLen,
                   int options,
                   int *pathLinks);
  float Raycast(const MT_Vector3 &from,
                const MT_Vector3 &to,
                const dtQueryFilter *filter = nullptr,
                bool *clear = nullptr,
                float *hitPos = nullptr,
                float *hitNormal = nullptr,
                bool *onMesh = nullptr,
                float *pathCost = nullptr);

  bool FindPolyByPosition(const MT_Vector3 &pos, dtPolyRef *ref);
  /** polygons crossed by a navmesh ray from 'from' towards 'to', the start one first */
  int GetRayPolys(const MT_Vector3 &from,
                  const MT_Vector3 &to,
                  const dtQueryFilter *filter,
                  std::vector<dtPolyRef> &refs);
  void WorldVecToDetour(const MT_Vector3 &wvec, float *dvec);
  bool FindNearestPoint(const MT_Vector3 &pos,
                        const MT_Vector3 &halfExtents,
                        const dtQueryFilter *filter,
                        MT_Vector3 &result);
  bool FindDistanceToWall(const MT_Vector3 &pos,
                          float maxRadius,
                          const dtQueryFilter *filter,
                          float *hitDist,
                          float *hitPos,
                          float *hitNormal,
                          bool *wallFound);

  /* runtime tiled navmesh: built from the meshes of the named objects, the
   * tiles under moved geometry can be built again */
  KX_NavMeshBuildSettings GetDefaultBuildSettings();
  /** radius of the agents the navmesh is for (world units) */
  float GetAgentRadius();
  /** navmeshes of one group serve different agent sizes */
  std::string GetNavMeshGroup();
  int BuildTiled(const std::vector<std::string> &sources, const KX_NavMeshBuildSettings &settings);
  int RebuildTiles(const MT_Vector3 &wmin, const MT_Vector3 &wmax);
  int GetTileCount() const;
  /* every tile in one buffer, loaded back without baking */
  std::vector<unsigned char> GetNavMeshData() const;
  bool SetNavMeshData(const unsigned char *data, size_t size, std::string &error);
  bool LoadStoredNavMeshData();
  /* cover: navmesh points along walls hidden from a threat (physics rays) */
  struct CoverPoint {
    MT_Vector3 position;
    MT_Vector3 normal; /* away from the wall that hides it */
    float cost;        /* path cost from the search center */
  };
  int FindCover(const MT_Vector3 &threat,
                KX_GameObject *threatObject,
                const MT_Vector3 &center,
                float radius,
                float eyeHeight,
                float minThreatDistance,
                float spacing,
                const dtQueryFilter *filter,
                std::vector<CoverPoint> &result);
  /** applies the finished background tiles of every navmesh (end of a logic frame) */
  static void UpdateTileJobs();
  /* object obstacles (navmesh_obstacle property) of the tiled navmeshes of a scene */
  static void UpdateObjectObstacles(KX_Scene *scene);
  /* tile streaming (large worlds): load only the tiles around a position */
  void SetStreaming(bool enable);
  void UpdateStreaming(const MT_Vector3 &center, float radius, int *r_loaded, int *r_unloaded);
  /* cost zones (danger, crowds, smoke...): temporary path costs over an area */
  int AddCostZone(const MT_Vector3 &position, float radius, float height, float cost, float duration);
  bool RemoveCostZone(int id);
  /* dynamic obstacles of a tiled navmesh (DetourTileCache): their tiles are built again from
   * the tile cache layers, at once or over the next frames with asyncRebuild */
  int AddObstacle(const Obstacle &ob);
  bool MoveObstacle(int id, const MT_Vector3 &position, float angle);
  bool RemoveObstacle(int id);
  bool IsTiled() const
  {
    return m_tiled;
  }

  /* off-mesh links */
  int GetOffMeshLinkCount() const
  {
    return (int)m_links.size();
  }
  const OffMeshLink &GetOffMeshLink(int index) const
  {
    return m_links[index];
  }
  bool IsOffMeshLinkConnected(int index) const;
  unsigned short GetOffMeshLinkFlags(int index) const;
  bool SetOffMeshLinkFlags(int index, unsigned short flags);

  /* detour crowd: agents in navmesh local space, the crowd is created with
   * its first agent and stepped once per logic frame by UpdateCrowd() */
  dtCrowd *GetCrowd()
  {
    return m_crowd;
  }
  unsigned int GetCrowdGeneration() const
  {
    return m_crowdGeneration;
  }
  int GetCrowdFilter(int includeFlags, int excludeFlags);
  /** whether some area costs differ from 1 (crowd visibility shortcuts ignore them) */
  bool HasAreaCosts() const;
  int AddCrowdAgent(KX_GameObject *obj, const dtCrowdAgentParams &params, float heightOffset);
  void RemoveCrowdAgent(int idx, unsigned int generation);
  bool RequestCrowdTarget(int idx, unsigned int generation, const MT_Vector3 &target);
  /* move the crowd agent with a world velocity instead of a target */
  bool RequestCrowdVelocity(int idx, unsigned int generation, const MT_Vector3 &velocity);
  void UpdateCrowd(double time);
  int FindNearestOffMeshLink(const float *dpos) const;

  /* random and area queries */
  struct PolyInfo {
    MT_Vector3 center;
    unsigned short flags;
    unsigned char area;
    float cost;
  };
  static void SeedRandom(unsigned int seed);
  bool FindRandomPoint(const dtQueryFilter *filter, MT_Vector3 &result);
  bool FindRandomPointAroundCircle(const MT_Vector3 &center,
                                   float radius,
                                   const dtQueryFilter *filter,
                                   MT_Vector3 &result);
  PolyInfo GetPolyInfo(dtPolyRef ref, float cost);
  /* the path walked in steps along the surface (recast demo "Pathfind Follow") */
  int FindSmoothPath(const MT_Vector3 &from,
                     const MT_Vector3 &to,
                     const dtQueryFilter *filter,
                     float step,
                     int maxPoints,
                     std::vector<MT_Vector3> &points);
  /* index of the target nearest by walking (one Dijkstra search), -1 when none is reached */
  int FindNearestTarget(const MT_Vector3 &from,
                        const std::vector<MT_Vector3> &targets,
                        const dtQueryFilter *filter,
                        float maxDistance,
                        float *r_distance,
                        std::vector<MT_Vector3> &r_points);
  /* -1 no obstacle, 0 pending, 1 built */
  int GetObstacleState(int id);
  /* flags of the polygons not reachable from seed, -1 when seed is off the navmesh */
  int PruneUnreachable(const MT_Vector3 &seed, unsigned short flags);
  int FindPolysAroundShape(const std::vector<MT_Vector3> &shape,
                           const dtQueryFilter *filter,
                           std::vector<PolyInfo> &polys);
  int GetWallSegments(const MT_Vector3 &position,
                      float radius,
                      const dtQueryFilter *filter,
                      std::vector<std::pair<MT_Vector3, MT_Vector3>> &walls);
  int FindPolysAroundCircle(const MT_Vector3 &center,
                            float radius,
                            const dtQueryFilter *filter,
                            std::vector<PolyInfo> &polys);
  bool MoveAlongSurface(const MT_Vector3 &start,
                        const MT_Vector3 &end,
                        const dtQueryFilter *filter,
                        MT_Vector3 &result);

  /* coordinate helpers: detour space is local + y/z swapped */
  float GetWorldScale();
  void WorldToDetour(const MT_Vector3 &wpos, float *dpos);
  MT_Vector3 DetourToWorld(const float *dpos);
  MT_Vector3 DetourDirToWorld(const float *ddir);
  MT_Vector3 DetourVecToWorld(const float *dvec);

  enum NavMeshRenderMode {
    RM_WALLS,
    RM_POLYS,
    RM_TRIS,
    RM_AREAS,
    RM_FLAGS,
    RM_PORTALS, /* polygon edges between tiles */
    RM_TILES,   /* tile bounds */
    RM_NODES,   /* nodes of the last path search */
    RM_MAX
  };

  /* findPath() straight-path options (match DT_STRAIGHTPATH_* values) */
  enum NavMeshPathOption { PATH_AREA_CROSSINGS = 1, PATH_ALL_CROSSINGS = 2 };

  /* default poly flag; flags = 0 blocks every filter */
  enum { NAV_POLY_WALK = 1 };
  void DrawNavMesh(NavMeshRenderMode mode);
  void DrawPath(const float *path, int pathLen, const MT_Vector4 &color);

  MT_Vector3 TransformToLocalCoords(const MT_Vector3 &wpos);
  MT_Vector3 TransformToWorldCoords(const MT_Vector3 &lpos);
#ifdef WITH_PYTHON
  /* --------------------------------------------------------------------- */
  /* Python interface ---------------------------------------------------- */
  /* --------------------------------------------------------------------- */

  static PyObject *game_object_new(PyTypeObject *type, PyObject *args, PyObject *kwds);

  EXP_PYMETHOD_DOC(KX_NavMeshObject, findPath);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, findNearestPoint);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, getPolyFlags);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, setPolyFlags);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, getPolyArea);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, setPolyArea);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, getAreaCost);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, setAreaCost);
  static PyObject *pyattr_get_includeFlags(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef);
  static int pyattr_set_includeFlags(EXP_PyObjectPlus *self_v,
                                     const EXP_PYATTRIBUTE_DEF *attrdef,
                                     PyObject *value);
  static PyObject *pyattr_get_excludeFlags(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef);
  static int pyattr_set_excludeFlags(EXP_PyObjectPlus *self_v,
                                     const EXP_PYATTRIBUTE_DEF *attrdef,
                                     PyObject *value);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, findDistanceToWall);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, formationSlots);
  static PyObject *pyattr_get_pendingTiles(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, setStreaming);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, updateStreaming);
  static PyObject *pyattr_get_streamedTileCount(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, findCover);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, findPolysAroundShape);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, pruneUnreachable);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, findSmoothPath);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, findNearestTarget);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, getObstacleState);
  EXP_PYMETHOD_DOC_NOARGS(KX_NavMeshObject, getStats);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, flagsFromNames);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, areaFromName);
  static PyObject *pyattr_get_flagNames(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef);
  static PyObject *pyattr_get_areaNames(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, getWallSegments);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, pathDistance);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, reachable);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, findPaths);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, addCostZone);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, removeCostZone);
  EXP_PYMETHOD_DOC_NOARGS(KX_NavMeshObject, getCostZones);
  EXP_PYMETHOD_DOC_NOARGS(KX_NavMeshObject, getNavMeshData);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, setNavMeshData);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, requestPath);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, pollPath);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, cancelPath);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, buildTiled);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, rebuildTiles);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, addObstacle);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, addBoxObstacle);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, moveObstacle);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, removeObstacle);
  static PyObject *pyattr_get_obstacleCount(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef);
  static PyObject *pyattr_get_agentRadius(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef);
  static PyObject *pyattr_get_navmeshGroup(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef);
  static PyObject *pyattr_get_tileCount(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef);
  EXP_PYMETHOD_DOC_NOARGS(KX_NavMeshObject, getOffMeshLinks);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, setOffMeshLinkFlags);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, findRandomPoint);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, findRandomPointAroundCircle);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, findPolysAroundCircle);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, moveAlongSurface);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, seedRandom);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, raycast);
  EXP_PYMETHOD_DOC(KX_NavMeshObject, draw);
  EXP_PYMETHOD_DOC_NOARGS(KX_NavMeshObject, rebuild);
#endif /* WITH_PYTHON */
};
