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
 *   change shape) gets a BLAS in its own space that is refitted on the GPU when its vertices
 *   move: same tree, only the vertex positions are uploaded. One compute pass rebuilds the
 *   triangles from them, then one pass per tree level grows the boxes again, deepest level first
 *   (see refit_levels()). The tree is rebuilt on the CPU only when the topology changes. These
 *   live in their own buffers, so a character playing an action does not upload the static
 *   geometry either.
 *   Meshes deformed on the GPU while playing (GPU skinning, the experimental option of the
 *   armature modifier, and the other GPU deform modifiers) keep their rest pose on the CPU: their
 *   positions are copied on the GPU from their position VBO (what is drawn, written by the
 *   built-in deformation or by a Python script) before the refit, every frame, and their instance
 *   has no bounds: the evaluated mesh's bounds come a frame late, the tree's root is exact.
 * The top level is a list of instances (world box, world to object matrix, offsets) uploaded
 * every frame, which the shader walks linearly: fine for the tens to a few hundred moving
 * objects of a game scene.
 */

#pragma once

#include "BLI_map.hh"
#include "BLI_span.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_vector.hh"

#include <cstdint>
#include <utility>

namespace blender {
struct Depsgraph;
struct Mesh;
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

  /** GPU refit of the deforming meshes, to run before the shadow queries when pending:
   * the triangle pass over refit_tri_count() triangles (positions, vertex indices -> triangles),
   * then the node pass once per level range (first entry, count) of the level buffer. */
  bool refit_pending() const
  {
    return refit_pending_;
  }
  void refit_submitted()
  {
    refit_pending_ = false;
  }
  int refit_tri_count() const
  {
    return int(deform_tri_size_ / 3);
  }
  Span<int2> refit_levels() const
  {
    return deform_levels_;
  }
  gpu::StorageBuf **deform_pos_buf()
  {
    return &deform_pos_buf_;
  }
  gpu::StorageBuf **deform_index_buf()
  {
    return &deform_index_buf_;
  }
  gpu::StorageBuf **deform_level_buf()
  {
    return &deform_level_buf_;
  }
  gpu::StorageBuf **deform_corner_buf()
  {
    return &deform_corner_buf_;
  }
  /** A mesh deformed on the GPU: its positions go to the positions buffer before the refit, from
   * the positions it is drawn with (the position VBO of its batch cache, one per corner). */
  struct GpuSource {
    /* The evaluated mesh, which owns the batch cache. */
    const Mesh *mesh;
    int vert_offset;
    int verts_num;
  };
  Span<GpuSource> gpu_sources() const
  {
    return gpu_sources_;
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
    /* The mesh's vertex indices of each triangle, in leaf order (3 per triangle). */
    Vector<uint32_t> tri_verts;
    /* Depth of each node in its tree. */
    Vector<uint16_t> node_depth;
    int tris_num = 0;
    int verts_num = 0;
    /* First vertex in the positions buffer. */
    uint32_t vert_offset = 0;
    /* A corner of each vertex (-1 for a loose vertex): where a mesh deformed on the GPU has the
     * position of the vertex in its position VBO. */
    Vector<int> vert_corner;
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
  /** Lays the deforming meshes' BLAS end to end in their buffers, with the refit's vertex
   * indices and node levels. `meshes`: each one's evaluated mesh. */
  void upload_deform_layout(const Map<uint32_t, const Mesh *> &meshes);
  /** Uploads the vertex positions of all deforming meshes, `changed` ones read again. */
  void upload_deform_positions(Span<std::pair<uint32_t, const Mesh *>> changed);

  /* Key: the static signature (top bit set) or a moving mesh's evaluated geometry. */
  Map<uint64_t, Blas> blas_;
  /* Key: the object's session uid. */
  Map<uint32_t, DeformBlas> deform_blas_;
  Map<uint32_t, ObjectState> states_;

  gpu::StorageBuf *node_buf_ = nullptr;
  gpu::StorageBuf *tri_buf_ = nullptr;
  gpu::StorageBuf *deform_node_buf_ = nullptr;
  gpu::StorageBuf *deform_tri_buf_ = nullptr;
  gpu::StorageBuf *deform_pos_buf_ = nullptr;
  /* DeformBlas::vert_corner of every deforming mesh, at its vertex offset. */
  gpu::StorageBuf *deform_corner_buf_ = nullptr;
  gpu::StorageBuf *deform_index_buf_ = nullptr;
  gpu::StorageBuf *deform_level_buf_ = nullptr;
  /* All deforming meshes' vertex positions, as uploaded. */
  Vector<float4> deform_pos_cat_;
  /* Ranges of the level buffer, deepest level first. */
  Vector<int2> deform_levels_;
  int64_t deform_tri_size_ = 0;
  bool refit_pending_ = false;
  Vector<GpuSource> gpu_sources_;
  gpu::StorageBuf *instance_buf_ = nullptr;
  int instance_count_ = 0;
};

}  // namespace blender::eevee_game
