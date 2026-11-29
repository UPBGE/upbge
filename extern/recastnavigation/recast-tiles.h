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

/** Triangle soup in detour space (navmesh local, y up). */
struct RecastTileGeometry {
  std::vector<float> verts;
  std::vector<int> tris;
  float bmin[3];
  float bmax[3];

  void ComputeBounds();
};

/** Dynamic obstacle in detour space, cut from the walkable area. */
struct RecastTileObstacle {
  bool box;            /* cylinder when false */
  float pos[3];        /* cylinder bottom center */
  float radius;        /* cylinder */
  float height;
  float corners[4][3]; /* box footprint, y = bottom */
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
                                   const std::vector<RecastTileObstacle> &obstacles,
                                   int *r_dataSize);

/**
 * A tiled navmesh (empty) covering the geometry bounds: r_origin is the corner of tile (0, 0).
 * Returns nullptr on failure.
 */
dtNavMesh *recast_tiles_create_navmesh(const RecastTileGeometry &geom,
                                       const RecastTileSettings &settings,
                                       float r_origin[3],
                                       int *r_tilesX,
                                       int *r_tilesY);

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
                       int y1,
                       const std::vector<RecastTileObstacle> &obstacles);

/** Every tile of a navmesh in one buffer (format of KX_NavMeshObject.getNavMeshData). */
void recast_navmesh_serialize(const dtNavMesh *navmesh, std::vector<unsigned char> &out);

/** The navmesh of a serialized buffer, nullptr with an error message when invalid. */
dtNavMesh *recast_navmesh_deserialize(const unsigned char *data, size_t size, std::string &error);

/** Bakes the whole tiled navmesh of the geometry and serializes it. Returns the tile count. */
int recast_tiles_bake(const RecastTileGeometry &geom,
                      const RecastTileSettings &settings,
                      std::vector<unsigned char> &out);
