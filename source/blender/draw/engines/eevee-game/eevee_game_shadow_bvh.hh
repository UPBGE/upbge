/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee_game
 *
 * Bounding volume hierarchies of the meshes on the GPU: the occlusion queries of the ray traced
 * soft shadows (software traversal in a compute shader, no ray tracing hardware).
 *
 * Two levels. Each bottom level hierarchy (BLAS) is built on the CPU with tinybvh (binned SAH)
 * in the Aila & Laine layout of BVH_GPU: 64 bytes per node holding both children's boxes,
 * leaves as compact references in the child slots, triangles reordered to the leaves as
 * (v0, e1, e2). All of them share one node and one triangle buffer, at offsets.
 * - The static meshes (no game physics) form one BLAS in world space, rebuilt when one of them
 *   changes (added, removed, moved, deformed).
 * - Each mesh with game physics (dynamic, rigid body, character, soft body) gets a BLAS in its
 *   own space, kept while its evaluated geometry stays the same: moving it costs nothing.
 * The top level is a list of instances (world box, world to object matrix, offsets) uploaded
 * every frame, which the shader walks linearly: fine for the tens to a few hundred moving
 * objects of a game scene.
 */

#pragma once

#include "BLI_map.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_vector.hh"

#include <cstdint>

namespace blender {
struct Depsgraph;
}
namespace blender::gpu {
class StorageBuf;
}

namespace blender::eevee_game {

class ShadowBVH {
 public:
  /** Instances past this many are left out (the shadow maps still have them). */
  static constexpr int max_instances = 512;

  ShadowBVH() = default;
  ~ShadowBVH();

  /** Updates the hierarchies when `needed`. Walks the depsgraph itself: the objects the engine
   * syncs vary from frame to frame (culling). */
  void end_sync(bool needed, Depsgraph *depsgraph);

  /** Instances to walk, 0 when there is no geometry (the buffers then hold placeholders). */
  int instance_count() const
  {
    return instance_count_;
  }
  /** For PassSimple::bind_ssbo: valid after end_sync(). */
  gpu::StorageBuf **node_buf()
  {
    return &node_buf_;
  }
  gpu::StorageBuf **tri_buf()
  {
    return &tri_buf_;
  }
  gpu::StorageBuf **instance_buf()
  {
    return &instance_buf_;
  }

 private:
  struct Blas {
    /* 4 float4 per node, 3 per triangle; offsets in the shared buffers (in nodes, triangles). */
    Vector<float4> nodes;
    Vector<float4> tris;
    float3 bounds_min = float3(0.0f);
    float3 bounds_max = float3(0.0f);
    uint32_t node_offset = 0;
    uint32_t tri_offset = 0;
    bool used = false;
  };

  void ensure_placeholders();
  void free_geometry_buffers();
  /** Concatenates the BLAS into the shared buffers. */
  void upload_geometry();

  /* Key: the static signature (top bit set) or a moving mesh's evaluated geometry. */
  Map<uint64_t, Blas> blas_;

  gpu::StorageBuf *node_buf_ = nullptr;
  gpu::StorageBuf *tri_buf_ = nullptr;
  gpu::StorageBuf *instance_buf_ = nullptr;
  int instance_count_ = 0;
};

}  // namespace blender::eevee_game
