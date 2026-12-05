/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee_game
 */

#include "eevee_game_shadow_bvh.hh"
#include "eevee_game_tinybvh.hh"

#include "BKE_mesh.hh"
#include "BKE_object_types.hh"
#include "BLI_vector.hh"
#include "DEG_depsgraph_query.hh"
#include "BKE_object.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector_types.hh"
#include "DNA_mesh_types.h"
#include "DNA_object_types.h"
#include "GPU_storage_buffer.hh"
#include "BLI_time.h"

#include <cstdio>
#include <cstring>

namespace blender::eevee_game {

ShadowBVH::~ShadowBVH()
{
  free_buffers();
}

void ShadowBVH::free_buffers()
{
  if (node_buf_) {
    GPU_storagebuf_free(node_buf_);
    node_buf_ = nullptr;
  }
  if (tri_buf_) {
    GPU_storagebuf_free(tri_buf_);
    tri_buf_ = nullptr;
  }
  tri_count_ = 0;
}

void ShadowBVH::empty_buffers()
{
  free_buffers();
  /* A root whose two child boxes are inverted (missed by every ray), and one null triangle. */
  float4 node[4];
  for (int i = 0; i < 4; i++) {
    node[i] = float4((i & 1) ? -1e30f : 1e30f);
  }
  node_buf_ = GPU_storagebuf_create_ex(sizeof(node), node, GPU_USAGE_STATIC, "ShadowBVH.Nodes");
  const float4 tri[3] = {};
  tri_buf_ = GPU_storagebuf_create_ex(sizeof(tri), tri, GPU_USAGE_STATIC, "ShadowBVH.Tris");
}

/* Static as in the radiosity bake: no game physics that moves it. */
static bool object_is_static_mesh(const Object *ob)
{
  if (ob->type != OB_MESH || (ob->visibility_flag & OB_HIDE_SHADOW)) {
    return false;
  }
  return (ob->gameflag & (OB_DYNAMIC | OB_RIGID_BODY | OB_SOFT_BODY | OB_CHARACTER | OB_SENSOR |
                          OB_OCCLUDER | OB_NAVMESH)) == 0;
}

static uint64_t hash_mix(uint64_t h, uint64_t v)
{
  h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
  return h * 0xBF58476D1CE4E5B9ull;
}

void ShadowBVH::end_sync(bool needed, Depsgraph *depsgraph)
{
  if (!needed || depsgraph == nullptr) {
    if (!node_buf_) {
      empty_buffers();
    }
    return;
  }

  /* The static meshes and their signature: identity, placement, geometry evaluation stamp. */
  Vector<Object *> objects;
  uint64_t signature = 0;
  DEGObjectIterSettings deg_iter_settings = {nullptr};
  deg_iter_settings.depsgraph = depsgraph;
  deg_iter_settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;
  DEG_OBJECT_ITER_BEGIN (&deg_iter_settings, ob) {
    if (!object_is_static_mesh(ob)) {
      continue;
    }
    objects.append(ob);
    uint64_t key = hash_mix(0, uint64_t(uintptr_t(ob->data)));
    const float4x4 &m = ob->object_to_world();
    for (int i = 0; i < 16; i++) {
      uint32_t bits;
      memcpy(&bits, &m.base_ptr()[i], 4);
      key = hash_mix(key, bits);
    }
    key = hash_mix(key, uint64_t(ob->runtime->last_update_geometry));
    signature += key;
  }
  DEG_OBJECT_ITER_END;

  if (built_ && signature == built_signature_) {
    return;
  }
  built_ = true;
  built_signature_ = signature;

  const double t0 = BLI_time_now_seconds();
  /* Three vertices per triangle, world space: tinybvh builds over an unindexed soup. */
  Vector<tinybvh::bvhvec4> verts;
  for (Object *ob : objects) {
    const Mesh *mesh = BKE_object_get_evaluated_mesh(ob);
    if (mesh == nullptr || mesh->faces_num == 0) {
      continue;
    }
    const float4x4 &object_to_world = ob->object_to_world();
    const Span<float3> positions = mesh->vert_positions();
    const Span<int> corner_verts = mesh->corner_verts();
    const Span<int3> corner_tris = mesh->corner_tris();
    verts.reserve(verts.size() + corner_tris.size() * 3);
    for (const int3 &tri : corner_tris) {
      for (int k = 0; k < 3; k++) {
        const float3 p = math::transform_point(object_to_world, positions[corner_verts[tri[k]]]);
        verts.append(tinybvh::bvhvec4(p.x, p.y, p.z, 0.0f));
      }
    }
  }

  const int tri_count = int(verts.size() / 3);
  if (tri_count == 0) {
    empty_buffers();
    return;
  }

  tinybvh::BVH_GPU bvh;
  bvh.Build(verts.data(), uint32_t(tri_count));
  const double t1 = BLI_time_now_seconds();

  free_buffers();
  static_assert(sizeof(tinybvh::BVH_GPU::BVHNode) == 64);
  node_buf_ = GPU_storagebuf_create_ex(size_t(bvh.usedNodes) * 64,
                                       bvh.bvhNode,
                                       GPU_USAGE_STATIC,
                                       "ShadowBVH.Nodes");
  tri_buf_ = GPU_storagebuf_create_ex(size_t(bvh.orderedVerts.count) * sizeof(tinybvh::bvhvec4),
                                      bvh.orderedVerts.data,
                                      GPU_USAGE_STATIC,
                                      "ShadowBVH.Tris");
  tri_count_ = tri_count;

  printf("EEVEE-Game shadow BVH: %d objects, %d triangles, %u nodes, %.1f MB, built in %.1f ms\n",
         int(objects.size()),
         tri_count,
         uint32_t(bvh.usedNodes),
         (double(bvh.usedNodes) * 64.0 + double(bvh.orderedVerts.count) * 16.0) / (1024.0 * 1024.0),
         (t1 - t0) * 1000.0);
}

}  // namespace blender::eevee_game
