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
 * - Each moving mesh gets a BLAS in its own space, kept while its evaluated geometry stays the
 *   same: moving it costs nothing. Moving means game physics (dynamic, rigid body, character,
 *   soft body), or a mesh without physics seen to move (parented to an armature or another
 *   object, moved by logic): it stops being part of the static BLAS, which would otherwise be
 *   rebuilt every frame.
 * - Each deforming mesh (armature modifier deformed on the CPU, soft body, or a mesh seen to
 *   change shape) gets a BLAS in its own space that is refitted when its vertices move: the
 *   triangles are recomputed and the boxes grown again bottom up, same tree. A refit is linear in
 *   the triangles; the tree is rebuilt only when the topology changes. These live in their own
 *   pair of buffers, uploaded again when one of them changed, so a character playing an action
 *   does not upload the static geometry every frame.
 *   Armatures deformed on the GPU (the experimental option of the modifier) are left out: their
 *   evaluated mesh stays in the rest pose on the CPU.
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
  gpu::StorageBuf **deform_node_buf()
  {
    return &deform_node_buf_;
  }
  gpu::StorageBuf **deform_tri_buf()
  {
    return &deform_tri_buf_;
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

  /** A deforming mesh's BLAS and what it was last fitted to. */
  struct DeformBlas {
    Blas blas;
    int tris_num = 0;
    uint64_t version = 0;
  };

  /** What was seen of an object in the previous frames. */
  struct ObjectState {
    uint64_t placement = 0;
    uint64_t geometry = 0;
    bool moving = false;
    bool deforming = false;
  };

  void ensure_placeholders();
  void free_geometry_buffers();
  void free_deform_buffers();
  /** Concatenates the BLAS into the shared buffers. */
  void upload_geometry();
  /** Concatenates the deforming meshes' BLAS into their buffers. */
  void upload_deform_geometry();

  /* Key: the static signature (top bit set) or a moving mesh's evaluated geometry. */
  Map<uint64_t, Blas> blas_;
  /* Key: the object's session uid. */
  Map<uint32_t, DeformBlas> deform_blas_;
  Map<uint32_t, ObjectState> states_;

  gpu::StorageBuf *node_buf_ = nullptr;
  gpu::StorageBuf *tri_buf_ = nullptr;
  gpu::StorageBuf *deform_node_buf_ = nullptr;
  gpu::StorageBuf *deform_tri_buf_ = nullptr;
  /* The deforming meshes' BLAS laid end to end, as uploaded. */
  Vector<float4> deform_nodes_cat_;
  Vector<float4> deform_tris_cat_;
  int64_t deform_node_size_ = 0;
  int64_t deform_tri_size_ = 0;
  gpu::StorageBuf *instance_buf_ = nullptr;
  int instance_count_ = 0;
};

}  // namespace blender::eevee_game
