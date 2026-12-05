/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee_game
 */

#include "eevee_game_shadow_bvh.hh"
#include "eevee_game_tinybvh.hh"

#include "BKE_mesh.hh"
#include "BKE_object.hh"
#include "BKE_object_types.hh"
#include "BLI_math_matrix.hh"
#include "BLI_time.h"
#include "DEG_depsgraph_query.hh"
#include "DNA_mesh_types.h"
#include "DNA_object_types.h"
#include "GPU_storage_buffer.hh"

#include <cfloat>
#include <cstdio>
#include <cstring>

namespace blender::eevee_game {

/* float4 per instance: (world box min, node offset), (world box max, triangle offset), then the
 * three rows of the world to object matrix. */
static constexpr int INSTANCE_FLOAT4 = 5;
static constexpr uint64_t STATIC_KEY_BIT = uint64_t(1) << 63;

ShadowBVH::~ShadowBVH()
{
  free_geometry_buffers();
  if (instance_buf_) {
    GPU_storagebuf_free(instance_buf_);
    instance_buf_ = nullptr;
  }
}

void ShadowBVH::free_geometry_buffers()
{
  if (node_buf_) {
    GPU_storagebuf_free(node_buf_);
    node_buf_ = nullptr;
  }
  if (tri_buf_) {
    GPU_storagebuf_free(tri_buf_);
    tri_buf_ = nullptr;
  }
}

void ShadowBVH::ensure_placeholders()
{
  if (!node_buf_) {
    const float4 node[4] = {};
    node_buf_ = GPU_storagebuf_create_ex(
        sizeof(node), node, GPU_USAGE_STATIC, "ShadowBVH.Nodes");
  }
  if (!tri_buf_) {
    const float4 tri[3] = {};
    tri_buf_ = GPU_storagebuf_create_ex(sizeof(tri), tri, GPU_USAGE_STATIC, "ShadowBVH.Tris");
  }
  if (!instance_buf_) {
    instance_buf_ = GPU_storagebuf_create_ex(sizeof(float4) * INSTANCE_FLOAT4 * max_instances,
                                             nullptr,
                                             GPU_USAGE_DYNAMIC,
                                             "ShadowBVH.Instances");
  }
}

/* Mesh objects that cast shadows; `r_moving` for the ones game physics moves. */
static bool object_is_caster(const Object *ob, bool &r_moving)
{
  if (ob->type != OB_MESH || (ob->visibility_flag & OB_HIDE_SHADOW)) {
    return false;
  }
  if (ob->gameflag & (OB_SENSOR | OB_OCCLUDER | OB_NAVMESH)) {
    return false;
  }
  r_moving = (ob->gameflag & (OB_DYNAMIC | OB_RIGID_BODY | OB_SOFT_BODY | OB_CHARACTER)) != 0;
  return true;
}

static uint64_t hash_mix(uint64_t h, uint64_t v)
{
  h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
  return h * 0xBF58476D1CE4E5B9ull;
}

/* Appends the triangles of `ob`'s evaluated mesh, through `transform`. */
static void append_triangles(const Object *ob,
                             const float4x4 &transform,
                             Vector<tinybvh::bvhvec4> &verts)
{
  const Mesh *mesh = BKE_object_get_evaluated_mesh(ob);
  if (mesh == nullptr || mesh->faces_num == 0) {
    return;
  }
  const Span<float3> positions = mesh->vert_positions();
  const Span<int> corner_verts = mesh->corner_verts();
  const Span<int3> corner_tris = mesh->corner_tris();
  verts.reserve(verts.size() + corner_tris.size() * 3);
  for (const int3 &tri : corner_tris) {
    for (int k = 0; k < 3; k++) {
      const float3 p = math::transform_point(transform, positions[corner_verts[tri[k]]]);
      verts.append(tinybvh::bvhvec4(p.x, p.y, p.z, 0.0f));
    }
  }
}

/* Builds `blas` from a triangle soup, 3 vertices per triangle. */
template<typename BlasT> static void blas_build(BlasT &blas, Vector<tinybvh::bvhvec4> &verts)
{
  blas.nodes.clear();
  blas.tris.clear();
  const uint32_t tri_count = uint32_t(verts.size() / 3);
  if (tri_count == 0) {
    return;
  }
  float3 lo(FLT_MAX), hi(-FLT_MAX);
  for (const tinybvh::bvhvec4 &v : verts) {
    lo = math::min(lo, float3(v.x, v.y, v.z));
    hi = math::max(hi, float3(v.x, v.y, v.z));
  }
  blas.bounds_min = lo;
  blas.bounds_max = hi;

  tinybvh::BVH_GPU bvh;
  bvh.Build(verts.data(), tri_count);
  static_assert(sizeof(tinybvh::BVH_GPU::BVHNode) == 4 * sizeof(float4));
  blas.nodes.resize(int64_t(bvh.usedNodes) * 4);
  memcpy(blas.nodes.data(), bvh.bvhNode, size_t(bvh.usedNodes) * 4 * sizeof(float4));
  blas.tris.resize(int64_t(bvh.orderedVerts.count));
  memcpy(blas.tris.data(), bvh.orderedVerts.data, size_t(bvh.orderedVerts.count) * sizeof(float4));
}

void ShadowBVH::upload_geometry()
{
  int64_t node_total = 0, tri_total = 0;
  for (Blas &blas : blas_.values()) {
    blas.node_offset = uint32_t(node_total / 4);
    blas.tri_offset = uint32_t(tri_total / 3);
    node_total += blas.nodes.size();
    tri_total += blas.tris.size();
  }
  free_geometry_buffers();
  if (node_total == 0 || tri_total == 0) {
    ensure_placeholders();
    return;
  }
  Vector<float4> nodes, tris;
  nodes.reserve(node_total);
  tris.reserve(tri_total);
  for (const Blas &blas : blas_.values()) {
    nodes.extend(blas.nodes);
    tris.extend(blas.tris);
  }
  node_buf_ = GPU_storagebuf_create_ex(
      size_t(node_total) * sizeof(float4), nodes.data(), GPU_USAGE_STATIC, "ShadowBVH.Nodes");
  tri_buf_ = GPU_storagebuf_create_ex(
      size_t(tri_total) * sizeof(float4), tris.data(), GPU_USAGE_STATIC, "ShadowBVH.Tris");
}

void ShadowBVH::end_sync(bool needed, Depsgraph *depsgraph)
{
  instance_count_ = 0;
  if (!needed || depsgraph == nullptr) {
    ensure_placeholders();
    return;
  }

  struct Moving {
    const Object *ob;
    uint64_t key;
  };
  Vector<const Object *> statics;
  Vector<Moving> moving;
  uint64_t static_signature = 0;

  DEGObjectIterSettings deg_iter_settings = {nullptr};
  deg_iter_settings.depsgraph = depsgraph;
  deg_iter_settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;
  DEG_OBJECT_ITER_BEGIN (&deg_iter_settings, ob) {
    bool is_moving = false;
    if (!object_is_caster(ob, is_moving)) {
      continue;
    }
    if (is_moving) {
      /* The BLAS follows the evaluated geometry, not the placement. */
      const Mesh *mesh = BKE_object_get_evaluated_mesh(ob);
      if (mesh == nullptr || mesh->faces_num == 0) {
        continue;
      }
      uint64_t key = hash_mix(0, uint64_t(uintptr_t(mesh)));
      key = hash_mix(key, uint64_t(mesh->verts_num) | (uint64_t(mesh->faces_num) << 32));
      key = hash_mix(key, uint64_t(ob->runtime->last_update_geometry));
      moving.append({ob, key & ~STATIC_KEY_BIT});
      continue;
    }
    statics.append(ob);
    /* Identity, placement and geometry evaluation stamp. */
    uint64_t key = hash_mix(0, uint64_t(uintptr_t(ob->data)));
    const float4x4 &m = ob->object_to_world();
    for (int i = 0; i < 16; i++) {
      uint32_t bits;
      memcpy(&bits, &m.base_ptr()[i], 4);
      key = hash_mix(key, bits);
    }
    key = hash_mix(key, uint64_t(ob->runtime->last_update_geometry));
    static_signature += key;
  }
  DEG_OBJECT_ITER_END;

  for (Blas &blas : blas_.values()) {
    blas.used = false;
  }

  bool geometry_changed = false;
  int built = 0;
  int64_t built_tris = 0;
  const double t0 = BLI_time_now_seconds();

  /* Static meshes: one BLAS in world space. */
  const uint64_t static_key = static_signature | STATIC_KEY_BIT;
  if (!statics.is_empty()) {
    Blas &blas = blas_.lookup_or_add_cb(static_key, [&]() {
      Blas new_blas;
      Vector<tinybvh::bvhvec4> verts;
      for (const Object *ob : statics) {
        append_triangles(ob, ob->object_to_world(), verts);
      }
      blas_build(new_blas, verts);
      geometry_changed = true;
      built++;
      built_tris += verts.size() / 3;
      return new_blas;
    });
    blas.used = true;
  }
  /* Moving meshes: one BLAS each in object space, shared by equal evaluated geometry. */
  for (const Moving &mv : moving) {
    Blas &blas = blas_.lookup_or_add_cb(mv.key, [&]() {
      Blas new_blas;
      Vector<tinybvh::bvhvec4> verts;
      append_triangles(mv.ob, float4x4::identity(), verts);
      blas_build(new_blas, verts);
      geometry_changed = true;
      built++;
      built_tris += verts.size() / 3;
      return new_blas;
    });
    blas.used = true;
  }
  /* Drop what no object uses any more (removed objects, outdated geometry). */
  const int64_t before = blas_.size();
  blas_.remove_if([](const auto &item) { return !item.value.used; });
  geometry_changed |= blas_.size() != before;

  if (geometry_changed) {
    upload_geometry();
    int64_t tri_total = 0, node_total = 0;
    for (const Blas &blas : blas_.values()) {
      tri_total += blas.tris.size() / 3;
      node_total += blas.nodes.size() / 4;
    }
    printf(
        "EEVEE-Game shadow BVH: %d static, %d moving objects; %d BLAS (%d new, %lld triangles, "
        "%.1f ms); %lld triangles, %.1f MB in all\n",
        int(statics.size()),
        int(moving.size()),
        int(blas_.size()),
        built,
        (long long)built_tris,
        (BLI_time_now_seconds() - t0) * 1000.0,
        (long long)tri_total,
        double(node_total * 64 + tri_total * 48) / (1024.0 * 1024.0));
  }
  ensure_placeholders();

  /* Instances: the static BLAS, then the moving objects, every frame. */
  Vector<float4> instances;
  instances.reserve(INSTANCE_FLOAT4 * max_instances);
  auto add_instance = [&](const Blas &blas, const float4x4 &object_to_world, bool identity) {
    if (blas.tris.is_empty() || instances.size() >= INSTANCE_FLOAT4 * max_instances) {
      return;
    }
    float3 lo = blas.bounds_min, hi = blas.bounds_max;
    float4x4 world_to_object = float4x4::identity();
    if (!identity) {
      /* World box of the local one (Arvo): center and half size through the matrix. */
      const float3 c = math::transform_point(object_to_world, (lo + hi) * 0.5f);
      const float3 e = (hi - lo) * 0.5f;
      const float3 we = math::abs(object_to_world.x_axis()) * e.x +
                        math::abs(object_to_world.y_axis()) * e.y +
                        math::abs(object_to_world.z_axis()) * e.z;
      lo = c - we;
      hi = c + we;
      world_to_object = math::invert(object_to_world);
    }
    uint32_t node_offset = blas.node_offset, tri_offset = blas.tri_offset;
    float node_bits, tri_bits;
    memcpy(&node_bits, &node_offset, 4);
    memcpy(&tri_bits, &tri_offset, 4);
    instances.append(float4(lo, node_bits));
    instances.append(float4(hi, tri_bits));
    for (int r = 0; r < 3; r++) {
      instances.append(float4(world_to_object[0][r],
                              world_to_object[1][r],
                              world_to_object[2][r],
                              world_to_object[3][r]));
    }
  };
  if (const Blas *blas = blas_.lookup_ptr(static_key)) {
    add_instance(*blas, float4x4::identity(), true);
  }
  for (const Moving &mv : moving) {
    add_instance(blas_.lookup(mv.key), mv.ob->object_to_world(), false);
  }
  instance_count_ = int(instances.size() / INSTANCE_FLOAT4);
  if (instance_count_ > 0) {
    instances.resize(INSTANCE_FLOAT4 * max_instances, float4(0.0f));
    GPU_storagebuf_update(instance_buf_, instances.data());
  }
}

}  // namespace blender::eevee_game
