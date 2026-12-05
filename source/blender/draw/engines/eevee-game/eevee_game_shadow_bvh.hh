/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee_game
 *
 * Bounding volume hierarchy of the static meshes on the GPU: the occlusion queries of the ray
 * traced soft shadows (software traversal in a compute shader, no ray tracing hardware).
 *
 * Built on the CPU with tinybvh (binned SAH), in the Aila & Laine layout of BVH_GPU: 64 bytes
 * per node holding both children's boxes, leaves as compact references in the child slots, and
 * the triangles reordered to the leaves as (v0, e1, e2). Rebuilt when the static geometry
 * changes (an object added, removed, moved or deformed). Objects with game physics (dynamic,
 * rigid body, character...) are left out: their shadows come from the shadow maps only.
 */

#pragma once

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
  ShadowBVH() = default;
  ~ShadowBVH();

  /** Rebuilds when `needed` and the static geometry changed since the last build. Walks the
   * depsgraph itself: the objects the engine syncs vary from frame to frame (culling). */
  void end_sync(bool needed, Depsgraph *depsgraph);

  /** Triangles in the hierarchy, 0 when there is none (the buffers then hold an empty root). */
  int tri_count() const
  {
    return tri_count_;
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

 private:
  void free_buffers();
  void empty_buffers();

  uint64_t built_signature_ = ~uint64_t(0);
  bool built_ = false;

  gpu::StorageBuf *node_buf_ = nullptr;
  gpu::StorageBuf *tri_buf_ = nullptr;
  int tri_count_ = 0;
};

}  // namespace blender::eevee_game
