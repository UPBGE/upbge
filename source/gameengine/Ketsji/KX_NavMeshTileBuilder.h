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

/** \file KX_NavMeshTileBuilder.h
 *  \ingroup ketsji
 *  Recast build of one navmesh tile at runtime (tiled navigation meshes).
 */

#pragma once

#include <vector>

/** Recast settings, world units (see RecastData of the scene). */
struct KX_NavMeshBuildSettings {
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
struct KX_NavMeshGeometry {
  std::vector<float> verts;
  std::vector<int> tris;
  float bmin[3];
  float bmax[3];

  void ComputeBounds();
};

/** Dynamic obstacle in detour space, cut from the walkable area. */
struct KX_NavMeshObstacle {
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
unsigned char *KX_BuildNavMeshTile(const KX_NavMeshGeometry &geom,
                                   const KX_NavMeshBuildSettings &settings,
                                   int tx,
                                   int ty,
                                   const float *tileMin,
                                   const float *tileMax,
                                   const std::vector<KX_NavMeshObstacle> &obstacles,
                                   int *r_dataSize);
