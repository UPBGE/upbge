/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee_game
 */

#include "eevee_game_shadow_bvh.hh"
#include "eevee_game_tinybvh.hh"

#include "BKE_mesh.hh"
#include "BKE_modifier.hh"
#include "BKE_object.hh"
#include "BKE_object_types.hh"
#include "BLI_math_matrix.hh"
#include "BLI_set.hh"
#include "BLI_task.hh"
#include "BLI_time.h"
#include "DEG_depsgraph_query.hh"
#include "DNA_mesh_types.h"
#include "DNA_modifier_types.h"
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
/* On an instance's node offset: its BLAS is in the deforming meshes' buffers. */
static constexpr uint32_t DEFORM_INSTANCE_BIT = 0x80000000u;

ShadowBVH::~ShadowBVH()
{
  free_geometry_buffers();
  free_deform_buffers();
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

void ShadowBVH::free_deform_buffers()
{
  if (deform_node_buf_) {
    GPU_storagebuf_free(deform_node_buf_);
    deform_node_buf_ = nullptr;
  }
  if (deform_tri_buf_) {
    GPU_storagebuf_free(deform_tri_buf_);
    deform_tri_buf_ = nullptr;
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
  if (!deform_node_buf_) {
    const float4 node[4] = {};
    deform_node_buf_ = GPU_storagebuf_create_ex(
        sizeof(node), node, GPU_USAGE_STATIC, "ShadowBVH.DeformNodes");
  }
  if (!deform_tri_buf_) {
    const float4 tri[3] = {};
    deform_tri_buf_ = GPU_storagebuf_create_ex(
        sizeof(tri), tri, GPU_USAGE_STATIC, "ShadowBVH.DeformTris");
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

static uint32_t float_bits(float f)
{
  uint32_t u;
  memcpy(&u, &f, 4);
  return u;
}

/* Fits `blas`, built from `mesh` with the same triangles, to `mesh`'s current vertices: the
 * triangles keep their place in the leaves (v0.w holds each one's index in the mesh's corner
 * triangles), the boxes are grown again bottom up. Child nodes follow their parent in the
 * layout, so one backward sweep suffices. */
template<typename BlasT> static void blas_refit(BlasT &blas, const Mesh *mesh)
{
  const Span<float3> positions = mesh->vert_positions();
  const Span<int> corner_verts = mesh->corner_verts();
  const Span<int3> corner_tris = mesh->corner_tris();
  const int64_t tri_count = blas.tris.size() / 3;
  threading::parallel_for(IndexRange(tri_count), 4096, [&](const IndexRange range) {
    for (const int64_t i : range) {
      float4 *tri = &blas.tris[i * 3];
      const int3 &ct = corner_tris[float_bits(tri[0].w)];
      const float3 v0 = positions[corner_verts[ct[0]]];
      const float3 v1 = positions[corner_verts[ct[1]]];
      const float3 v2 = positions[corner_verts[ct[2]]];
      tri[0] = float4(v0, tri[0].w);
      tri[1] = float4(v1 - v0, 0.0f);
      tri[2] = float4(v2 - v0, 0.0f);
    }
  });

  const int64_t node_count = blas.nodes.size() / 4;
  for (int64_t n = node_count - 1; n >= 0; n--) {
    float4 *node = &blas.nodes[n * 4];
    for (int side = 0; side < 2; side++) {
      const uint32_t ref = float_bits(node[side].w);
      float3 bmin(FLT_MAX), bmax(-FLT_MAX);
      if (ref & 0x80000000u) {
        const uint32_t count = (ref >> 24u) & 127u;
        if (count == 0) {
          continue; /* The empty leaf next to a lone root leaf. */
        }
        const uint32_t first = ref & 0xFFFFFFu;
        for (uint32_t j = 0; j < count; j++) {
          const float4 *tri = &blas.tris[(first + j) * 3];
          const float3 v0 = tri[0].xyz();
          bmin = math::min(bmin, math::min(v0, math::min(v0 + tri[1].xyz(), v0 + tri[2].xyz())));
          bmax = math::max(bmax, math::max(v0, math::max(v0 + tri[1].xyz(), v0 + tri[2].xyz())));
        }
      }
      else {
        const float4 *child = &blas.nodes[int64_t(ref) * 4];
        bmin = math::min(child[0].xyz(), child[2].xyz());
        bmax = math::max(child[1].xyz(), child[3].xyz());
      }
      /* Left box in rows 0 / 1, right box in rows 2 / 3; w holds the references. */
      float4 &row_min = node[side * 2];
      float4 &row_max = node[side * 2 + 1];
      row_min = float4(bmin, row_min.w);
      row_max = float4(bmax, row_max.w);
    }
  }
  /* The root's two boxes hold everything. */
  const float4 *root = blas.nodes.data();
  blas.bounds_min = math::min(root[0].xyz(), root[2].xyz());
  blas.bounds_max = math::max(root[1].xyz(), root[3].xyz());
}

void ShadowBVH::upload_deform_geometry()
{
  int64_t node_total = 0, tri_total = 0;
  for (DeformBlas &d : deform_blas_.values()) {
    d.blas.node_offset = uint32_t(node_total / 4);
    d.blas.tri_offset = uint32_t(tri_total / 3);
    node_total += d.blas.nodes.size();
    tri_total += d.blas.tris.size();
  }
  if (node_total == 0 || tri_total == 0) {
    free_deform_buffers();
    deform_node_size_ = deform_tri_size_ = 0;
    ensure_placeholders();
    return;
  }
  /* Kept from frame to frame: no allocation for a refit. */
  Vector<float4> &nodes = deform_nodes_cat_;
  Vector<float4> &tris = deform_tris_cat_;
  nodes.resize(node_total);
  tris.resize(tri_total);
  Vector<const DeformBlas *> list;
  for (const DeformBlas &d : deform_blas_.values()) {
    list.append(&d);
  }
  threading::parallel_for(list.index_range(), 1, [&](const IndexRange range) {
    for (const int64_t i : range) {
      const Blas &blas = list[i]->blas;
      memcpy(&nodes[int64_t(blas.node_offset) * 4],
             blas.nodes.data(),
             size_t(blas.nodes.size()) * sizeof(float4));
      memcpy(&tris[int64_t(blas.tri_offset) * 3],
             blas.tris.data(),
             size_t(blas.tris.size()) * sizeof(float4));
    }
  });
  /* A refit keeps the sizes: update in place. */
  if (deform_node_buf_ && deform_tri_buf_ && node_total == deform_node_size_ &&
      tri_total == deform_tri_size_)
  {
    GPU_storagebuf_update(deform_node_buf_, nodes.data());
    GPU_storagebuf_update(deform_tri_buf_, tris.data());
    return;
  }
  free_deform_buffers();
  deform_node_size_ = node_total;
  deform_tri_size_ = tri_total;
  deform_node_buf_ = GPU_storagebuf_create_ex(size_t(node_total) * sizeof(float4),
                                              nodes.data(),
                                              GPU_USAGE_DYNAMIC,
                                              "ShadowBVH.DeformNodes");
  deform_tri_buf_ = GPU_storagebuf_create_ex(size_t(tri_total) * sizeof(float4),
                                             tris.data(),
                                             GPU_USAGE_DYNAMIC,
                                             "ShadowBVH.DeformTris");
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

/* Placement hash of an object. */
static uint64_t placement_key(const Object *ob)
{
  uint64_t key = 0;
  const float4x4 &m = ob->object_to_world();
  for (int i = 0; i < 16; i++) {
    key = hash_mix(key, float_bits(m.base_ptr()[i]));
  }
  return key;
}

/* Evaluated geometry identity and stamp. */
static uint64_t geometry_key(const Object *ob, const Mesh *mesh)
{
  uint64_t key = hash_mix(0, uint64_t(uintptr_t(mesh)));
  key = hash_mix(key, uint64_t(uintptr_t(mesh->vert_positions().data())));
  key = hash_mix(key, uint64_t(mesh->verts_num) | (uint64_t(mesh->faces_num) << 32));
  key = hash_mix(key, uint64_t(ob->runtime->last_update_geometry));
  return key;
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
  struct Deforming {
    const Object *ob;
    uint32_t uid;
  };
  Vector<const Object *> statics;
  Vector<Moving> moving;
  Vector<Deforming> deforming;
  Set<uint32_t> seen;
  uint64_t static_signature = 0;

  DEGObjectIterSettings deg_iter_settings = {nullptr};
  deg_iter_settings.depsgraph = depsgraph;
  deg_iter_settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;
  DEG_OBJECT_ITER_BEGIN (&deg_iter_settings, ob) {
    bool physics = false;
    if (!object_is_caster(ob, physics)) {
      continue;
    }
    const Mesh *mesh = BKE_object_get_evaluated_mesh(ob);
    if (mesh == nullptr || mesh->faces_num == 0) {
      continue;
    }
    bool skinned = false;
    if (const ArmatureModifierData *amd = reinterpret_cast<const ArmatureModifierData *>(
            BKE_modifiers_findby_type(ob, eModifierType_Armature)))
    {
      if (amd->modifier.mode & eModifierMode_Realtime) {
        if (amd->deform_method & ARM_DEFORM_METHOD_GPU) {
          /* Skinned on the GPU: the evaluated mesh here is the rest pose. */
          continue;
        }
        skinned = true;
      }
    }
    const bool soft = (ob->gameflag & OB_SOFT_BODY) != 0;
    const uint64_t placement = placement_key(ob);
    const uint64_t geometry = geometry_key(ob, mesh);

    /* What the object was seen doing decides where it goes. Instances of one object (duplis)
     * share its uid: only the first one keeps the state, the others go by their flags. */
    bool is_moving = physics, is_deforming = skinned || soft;
    /* The evaluated copies have none of their own. */
    const uint32_t uid = DEG_get_original_id(&ob->id)->session_uid;
    const bool first = seen.add(uid);
    if (first) {
      bool is_new = false;
      ObjectState &st = states_.lookup_or_add_cb(uid, [&]() {
        is_new = true;
        return ObjectState();
      });
      if (!is_new) {
        /* Moved without physics (parent, logic) or changed shape: so it will again. */
        st.moving |= placement != st.placement;
        st.deforming |= geometry != st.geometry;
      }
      st.placement = placement;
      st.geometry = geometry;
      st.moving |= is_moving || is_deforming;
      st.deforming |= is_deforming;
      is_moving = st.moving;
      is_deforming = st.deforming;
    }

    if (is_deforming && first) {
      deforming.append({ob, uid});
      continue;
    }
    if (is_moving || is_deforming) {
      /* The BLAS follows the evaluated geometry, not the placement. */
      moving.append({ob, geometry & ~STATIC_KEY_BIT});
      continue;
    }
    statics.append(ob);
    /* Identity, placement and geometry evaluation stamp. */
    uint64_t key = hash_mix(0, uint64_t(uintptr_t(ob->data)));
    key = hash_mix(key, placement);
    key = hash_mix(key, uint64_t(ob->runtime->last_update_geometry));
    static_signature += key;
  }
  DEG_OBJECT_ITER_END;
  /* Forget the objects gone from the scene. */
  states_.remove_if([&](const auto &item) { return !seen.contains(item.key); });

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

  /* Deforming meshes: refitted when their vertices moved, rebuilt when their topology changed. */
  bool deform_changed = false;
  int deform_built = 0;
  int64_t deform_tris = 0;
  const double t1 = BLI_time_now_seconds();
  for (DeformBlas &d : deform_blas_.values()) {
    d.blas.used = false;
  }
  struct Refit {
    uint32_t uid;
    const Mesh *mesh;
  };
  Vector<Refit> refits;
  for (const Deforming &df : deforming) {
    const Mesh *mesh = BKE_object_get_evaluated_mesh(df.ob);
    const uint64_t version = geometry_key(df.ob, mesh);
    const int tris_num = int(mesh->corner_tris().size());
    DeformBlas &d = deform_blas_.lookup_or_add_default(df.uid);
    if (d.blas.tris.is_empty() || d.tris_num != tris_num) {
      Vector<tinybvh::bvhvec4> verts;
      append_triangles(df.ob, float4x4::identity(), verts);
      blas_build(d.blas, verts);
      d.tris_num = tris_num;
      deform_changed = true;
      deform_built++;
    }
    else if (d.version != version) {
      refits.append({df.uid, mesh});
      deform_changed = true;
    }
    d.version = version;
    d.blas.used = true;
    deform_tris += tris_num;
  }
  /* The objects' refits side by side (each one parallel over its triangles too). */
  threading::parallel_for(refits.index_range(), 1, [&](const IndexRange range) {
    for (const int64_t i : range) {
      blas_refit(deform_blas_.lookup(refits[i].uid).blas, refits[i].mesh);
    }
  });
  const int64_t deform_before = deform_blas_.size();
  deform_blas_.remove_if([](const auto &item) { return !item.value.blas.used; });
  deform_changed |= deform_blas_.size() != deform_before;
  if (deform_changed) {
    upload_deform_geometry();
    if (deform_built > 0 || deform_blas_.size() != deform_before) {
      printf("EEVEE-Game shadow BVH: %d deforming objects (%d built), %lld triangles, %.1f ms\n",
             int(deforming.size()),
             deform_built,
             (long long)deform_tris,
             (BLI_time_now_seconds() - t1) * 1000.0);
    }
  }
  ensure_placeholders();

  /* Instances: the static BLAS, then the moving objects, every frame. */
  Vector<float4> instances;
  instances.reserve(INSTANCE_FLOAT4 * max_instances);
  auto add_instance = [&](const Blas &blas,
                          const float4x4 &object_to_world,
                          bool identity,
                          bool deform) {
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
    uint32_t node_offset = blas.node_offset | (deform ? DEFORM_INSTANCE_BIT : 0u);
    uint32_t tri_offset = blas.tri_offset;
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
    add_instance(*blas, float4x4::identity(), true, false);
  }
  for (const Moving &mv : moving) {
    add_instance(blas_.lookup(mv.key), mv.ob->object_to_world(), false, false);
  }
  for (const Deforming &df : deforming) {
    add_instance(deform_blas_.lookup(df.uid).blas, df.ob->object_to_world(), false, true);
  }
  instance_count_ = int(instances.size() / INSTANCE_FLOAT4);
  if (instance_count_ > 0) {
    instances.resize(INSTANCE_FLOAT4 * max_instances, float4(0.0f));
    GPU_storagebuf_update(instance_buf_, instances.data());
  }
}

}  // namespace blender::eevee_game
