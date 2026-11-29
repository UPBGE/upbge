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

/** \file recast-tiles.h
 *  Tiled navmesh baking shared by the editor and the game engine.
 */

#pragma once

#include <string>
#include <vector>

class dtNavMesh;
class dtTileCache;

/** Recast settings, world units (see RecastData of the scene). */
struct RecastTileSettings {
  float cellSize = 0.3f;
  float cellHeight = 0.2f;
  float agentHeight = 2.0f;
  float agentRadius = 0.6f;
  float agentClimb = 0.9f;
  float maxSlope = 45.0f; /* degrees */
  float regionMinSize = 8.0f;
  float regionMergeSize = 20.0f;
  float edgeMaxLen = 12.0f;
  float edgeMaxError = 1.3f;
  int vertsPerPoly = 6;
  float detailSampleDist = 6.0f;
  float detailSampleMaxError = 1.0f;
  int tileSize = 32; /* cells */
};

/**
 * Off-mesh link in detour space (game KX_NavMeshObject links), stored as it is with the
 * navmesh data.
 */
struct RecastTileLink {
  float start[3], end[3];
  float radius;
  float arc, speed;    /* game only: link animation */
  unsigned int userId; /* link index */
  unsigned short flags;
  unsigned char area;
  unsigned char bidirectional;
};

/** Triangle soup in detour space (navmesh local, y up), with the off-mesh links. */
struct RecastTileGeometry {
  std::vector<float> verts;
  std::vector<int> tris;
  std::vector<RecastTileLink> links;
  float bmin[3];
  float bmax[3];

  void ComputeBounds();
};

/**
 * Builds the detour tile data of tile (tx, ty) whose xz bounds are tileMin..tileMax.
 * Returns the data (owned by the caller, dtFree) or nullptr when the tile is empty.
 */
unsigned char *recast_tiles_build_tile(const RecastTileGeometry &geom,
                                       const RecastTileSettings &settings,
                                       int tx,
                                       int ty,
                                       const float *tileMin,
                                       const float *tileMax,
                                       int *r_dataSize);

/**
 * A tiled navmesh (empty) covering the geometry bounds: r_origin is the corner of tile (0, 0),
 * room for layersPerTile tiles (layers) at each grid cell. Returns nullptr on failure.
 */
dtNavMesh *recast_tiles_create_navmesh(const RecastTileGeometry &geom,
                                       const RecastTileSettings &settings,
                                       float r_origin[3],
                                       int *r_tilesX,
                                       int *r_tilesY,
                                       int layersPerTile = 1);

/** Builds (again) the tiles x0..x1, y0..y1 of the grid. Returns the number of tiles added. */
int recast_tiles_build(dtNavMesh *navmesh,
                       const RecastTileGeometry &geom,
                       const RecastTileSettings &settings,
                       const float origin[3],
                       int tilesX,
                       int tilesY,
                       int x0,
                       int y0,
                       int x1,
                       int y1);

/**
 * Every tile of a navmesh in one buffer (format of KX_NavMeshObject.getNavMeshData), with the
 * layers of its tile cache when given.
 */
void recast_navmesh_serialize(const dtNavMesh *navmesh,
                              std::vector<unsigned char> &out,
                              const dtTileCache *tc = nullptr,
                              const std::vector<RecastTileLink> *links = nullptr);

/**
 * The navmesh of a serialized buffer, nullptr with an error message when invalid. r_tc gets the
 * tile cache of the stored layers (nullptr when the data has none).
 */
dtNavMesh *recast_navmesh_deserialize(const unsigned char *data,
                                      size_t size,
                                      std::string &error,
                                      dtTileCache **r_tc = nullptr,
                                      std::vector<RecastTileLink> *r_links = nullptr);

/**
 * Bakes the whole tiled navmesh of the geometry with a tile cache (the tiles of a runtime
 * buildTiled) and serializes it with its layers. Returns the tile count (one per layer).
 */
int recast_tiles_bake(const RecastTileGeometry &geom,
                      const RecastTileSettings &settings,
                      std::vector<unsigned char> &out);

/* DetourTileCache tiled navmeshes (runtime obstacles) */

/** Room for tile layers (floors) at each grid cell. */
#define RECAST_TILE_LAYERS 4
#define RECAST_TILE_MAX_OBSTACLES 1024

/**
 * The heightfield layers of tile (tx, ty) for a tile cache (one per floor), rasterized from the
 * geometry. Thread safe. Returns the number of layers (0: empty tile).
 */
int recast_tiles_build_layers(const RecastTileGeometry &geom,
                              const RecastTileSettings &settings,
                              int tx,
                              int ty,
                              const float *tileMin,
                              const float *tileMax,
                              std::vector<std::vector<unsigned char>> &r_layers);

/**
 * A tile cache for a navmesh of recast_tiles_create_navmesh (same origin, RECAST_TILE_LAYERS):
 * walkable polygons get area 0 and flag 1. nullptr when tileSize is over 255 cells.
 */
dtTileCache *recast_tilecache_create(const RecastTileSettings &settings,
                                     const float origin[3],
                                     int tilesX,
                                     int tilesY,
                                     const std::vector<RecastTileLink> &links = {});
void recast_tilecache_free(dtTileCache *tc);

/** Flags of off-mesh link userId in the tiles the tile cache builds from now on. */
bool recast_tilecache_set_link_flags(dtTileCache *tc, unsigned int userId, unsigned short flags);

/**
 * Replaces the layers of tile (tx, ty) and builds its navmesh tiles. Obstacles already in the
 * tile cache don't cut the new layers until they are added again. Returns the navmesh tiles
 * built.
 */
int recast_tilecache_set_tile(dtTileCache *tc,
                              dtNavMesh *navmesh,
                              int tx,
                              int ty,
                              const std::vector<std::vector<unsigned char>> &layers);
