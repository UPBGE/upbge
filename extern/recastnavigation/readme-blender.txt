Recast, Detour, DetourCrowd and DetourTileCache are taken from recastnavigation master
(v1.6.0-367-g9f4ce64):
https://github.com/recastnavigation/recastnavigation
Local change: Detour/Source/DetourNavMesh.cpp flushes stderr after its
tile warning.

The Recast/, Detour/, DetourCrowd/ and DetourTileCache/ libraries are
vendored (Include/ and Source/). DebugUtils and RecastDemo are not included.

The following additional files were added:
  * recast-capi.cpp
  * recast-capi.h
These expose a C interface to the Recast library, which has only C++ headers.
buildMeshAdjacency() is no longer public in Recast, recast-capi.cpp keeps a
local copy of it (from RecastMesh.cpp) for the navmesh conversion code.

The CMakeLists.txt file in this directory is Blender's own and builds both
libraries plus the C API as extern_recastnavigation.
