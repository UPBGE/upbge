/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file gameengine/Converter/BL_StaticBatch.cpp
 *  \ingroup bgeconv
 */

#include "BL_StaticBatch.h"

#include <cmath>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#include "BKE_collection.hh"
#include "BKE_geometry_set.hh"
#include "BKE_instances.hh"
#include "BKE_layer.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_mesh.h"
#include "BKE_object.hh"
#include "BLI_listbase.hh"
#include "BLI_listbase_iterator.hh"
#include "BLI_math_matrix.hh"
#include "BLI_set.hh"
#include "BLI_task.hh"
#include "BLI_time.hh"
#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_build.hh"
#include "DEG_depsgraph_query.hh"
#include "DNA_layer_types.h"
#include "DNA_material_types.h"
#include "DNA_mesh_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "GEO_realize_instances.hh"
#include "MEM_guardedalloc.h"

#include "CM_Message.h"

using namespace blender;

namespace {

/* Objects of one batch: same materials, same cell. */
using BatchKey = std::tuple<std::vector<Material *>, int, int, int>;

bool is_batchable(const Object *ob)
{
  return ob->type == OB_MESH && (ob->gameflag2 & OB_STATIC_BATCH) &&
         !(ob->gameflag & OB_DUPLI_UPBGE) && !(ob->visibility_flag & OB_HIDE_RENDER) &&
         ob->instance_collection == nullptr &&
         /* A merged mesh cannot change its level of detail. */
         BLI_listbase_count_at_most(&ob->lodlevels, 2) <= 1;
}

/* A batch is skipped, and its objects drawn as they are, when it could not be converted or
 * drawn safely. Merging one huge group would also stall the loading. */
constexpr int64_t max_batch_verts = 1000000;
constexpr int64_t max_batch_faces = 1000000;
constexpr size_t max_batch_materials = 64;

/** Cell size of the automatic mode: a grid of about 64 objects per cell over the largest extent of
 * the objects, 16 cells per side at most. Big cells make few, big draws; small ones keep the
 * culling of the parts out of view. 0, one batch per material set, when there are too few objects
 * for two cells per side. */
float auto_cell_size(Span<float3> centers)
{
  constexpr float objects_per_cell = 64.0f;
  constexpr int max_cells_per_side = 16;
  if (centers.is_empty()) {
    return 0.0f;
  }
  float3 min = centers[0];
  float3 max = centers[0];
  for (const float3 &center : centers) {
    min = math::min(min, center);
    max = math::max(max, center);
  }
  const float3 size = max - min;
  const float extent = math::max(size.x, math::max(size.y, size.z));
  const int cells_per_side = math::clamp(
      int(std::sqrt(float(centers.size()) / objects_per_cell)), 1, max_cells_per_side);
  if (cells_per_side < 2 || !(extent > 0.0f)) {
    return 0.0f;
  }
  return extent / float(cells_per_side);
}

/** Empty when the merged mesh is usable, else why it is not. */
std::string batch_mesh_problem(const Mesh &mesh)
{
  if (mesh.verts_num <= 0 || mesh.faces_num <= 0) {
    return "empty mesh";
  }
  if (mesh.verts_num > max_batch_verts || mesh.faces_num > max_batch_faces) {
    return "too many vertices or faces";
  }
  if (mesh.totcol < 0 || size_t(mesh.totcol) > max_batch_materials) {
    return "too many materials";
  }
  for (const float3 &co : mesh.vert_positions()) {
    if (!std::isfinite(co.x) || !std::isfinite(co.y) || !std::isfinite(co.z)) {
      return "vertex position is not finite";
    }
  }
  for (const int vert : mesh.corner_verts()) {
    if (vert < 0 || vert >= mesh.verts_num) {
      return "corner vertex index out of range";
    }
  }
  return "";
}

/** A group of objects merged into one mesh. */
struct BatchJob {
  const std::vector<Material *> *materials;
  std::vector<Object *> *objects;
  /** The merged mesh, owned by the job until it is moved into Main. Null when not merged. */
  Mesh *merged;
  /** Why the group is not merged. */
  std::string problem;
};

/** Merges the objects of a group. Runs on any thread: only reads the depsgraph, and does not
 * touch Main. Sets `job.merged`, or `job.problem`. */
void merge_group(Depsgraph *depsgraph, BatchJob &job)
{
  const std::vector<Material *> &materials = *job.materials;
  const std::vector<Object *> &objects = *job.objects;

  /* Before merging anything: a group that is too big, or has a mesh that is not valid, stays as
   * separate objects. */
  if (materials.size() > max_batch_materials) {
    job.problem = "too many materials";
    return;
  }
  int64_t group_verts = 0;
  int64_t group_faces = 0;
  for (const Object *src : objects) {
    const Mesh *src_mesh = BKE_object_get_evaluated_mesh(DEG_get_evaluated(depsgraph, src));
    if (!src_mesh) {
      job.problem = "object without an evaluated mesh";
      return;
    }
    group_verts += src_mesh->verts_num;
    group_faces += src_mesh->faces_num;
    if (group_verts > max_batch_verts || group_faces > max_batch_faces) {
      job.problem = "too many vertices or faces";
      return;
    }
  }

  /* One instance per object: its evaluated mesh, with the object's own materials (they can be
   * linked to the object rather than the mesh), at its world transform. realize_instances()
   * merges the material lists and remaps the material indices. */
  auto instances = std::make_unique<bke::Instances>();
  instances->resize(int(objects.size()));
  MutableSpan<int> handles = instances->reference_handles_for_write();
  MutableSpan<float4x4> transforms = instances->transforms_for_write();
  for (int i = 0; i < int(objects.size()); i++) {
    const Object *ob_eval = DEG_get_evaluated(depsgraph, objects[i]);
    Mesh *mesh = BKE_mesh_copy_for_eval(*BKE_object_get_evaluated_mesh(ob_eval));
    MEM_SAFE_DELETE(mesh->mat);
    mesh->totcol = short(materials.size());
    mesh->mat = MEM_new_array_zeroed<Material *>(materials.size() + 1, __func__);
    for (size_t m = 0; m < materials.size(); m++) {
      mesh->mat[m] = materials[m];
    }
    handles[i] = instances->add_new_reference(
        bke::InstanceReference(bke::GeometrySet::from_mesh(mesh)));
    transforms[i] = ob_eval->object_to_world();
  }

  geometry::RealizeInstancesOptions options;
  options.keep_original_ids = true;
  options.realize_instance_attributes = false;
  bke::GeometrySet realized = geometry::realize_instances(
                                  bke::GeometrySet::from_instances(std::move(instances)), options)
                                  .geometry;
  Mesh *merged = realized.get_component_for_write<bke::MeshComponent>().release();
  if (!merged) {
    job.problem = "no mesh after merging";
    return;
  }
  job.problem = batch_mesh_problem(*merged);
  if (!job.problem.empty()) {
    BKE_id_free(nullptr, merged);
    return;
  }
  job.merged = merged;
}

}  // namespace

BL_StaticBatchResult BL_BuildStaticBatches(Main *bmain, Scene *scene, Depsgraph *depsgraph)
{
  BL_StaticBatchResult result;
  ViewLayer *view_layer = BKE_view_layer_default_view(scene);
  BKE_view_layer_synced_ensure(*bmain, scene, view_layer);

  /* The objects that can be batched, with their materials and the center of their bounds. */
  struct Candidate {
    Object *ob;
    std::vector<Material *> materials;
    float3 center;
  };
  std::vector<Candidate> candidates;
  /* The level of detail switch reads the evaluated mesh of the object of the level, which a merged
   * (hidden) object no longer has. */
  Set<const Object *> lod_sources;
  for (const Object &ob : bmain->objects) {
    if (BLI_listbase_count_at_most(&ob.lodlevels, 2) > 1) {
      for (const LodLevel &level : ob.lodlevels) {
        lod_sources.add(level.source);
      }
    }
  }
  for (Base &base : *BKE_view_layer_object_bases_get(view_layer)) {
    Object *ob = base.object;
    if (!(base.flag & BASE_ENABLED_AND_MAYBE_VISIBLE_IN_VIEWPORT) || !is_batchable(ob) ||
        lod_sources.contains(ob))
    {
      continue;
    }
    Object *ob_eval = DEG_get_evaluated(depsgraph, ob);
    if (!ob_eval || ob_eval == ob || !BKE_object_get_evaluated_mesh(ob_eval)) {
      continue;
    }
    std::vector<Material *> materials;
    const int material_len = BKE_object_material_count_eval(ob_eval);
    for (int i = 0; i < material_len; i++) {
      /* The batch mesh lives in Main: original materials, not their evaluated copies. */
      Material *mat = BKE_object_material_get_eval(ob_eval, short(i + 1));
      materials.push_back(mat ? DEG_get_original(mat) : nullptr);
    }
    /* The cell of the bounds center, so an object belongs to one cell only. */
    float3 center = ob_eval->object_to_world().location();
    if (const std::optional<Bounds<float3>> bounds = BKE_object_boundbox_eval_cached_get(ob_eval)) {
      center = math::transform_point(ob_eval->object_to_world(),
                                     math::midpoint(bounds->min, bounds->max));
    }
    candidates.push_back({ob, std::move(materials), center});
  }

  const bool cell_auto = scene->eevee.game_batch_cell_mode == SCE_EEVEE_GAME_BATCH_CELL_AUTO;
  float cell = scene->eevee.game_batch_cell_size;
  if (cell_auto) {
    Array<float3> centers(candidates.size());
    for (const int64_t i : centers.index_range()) {
      centers[i] = candidates[i].center;
    }
    cell = auto_cell_size(centers);
  }
  std::map<BatchKey, std::vector<Object *>> groups;
  for (Candidate &candidate : candidates) {
    int3 cell_index(0);
    if (cell > 0.0f) {
      for (int k = 0; k < 3; k++) {
        cell_index[k] = int(std::floor(candidate.center[k] / cell));
      }
    }
    groups[BatchKey(std::move(candidate.materials), cell_index.x, cell_index.y, cell_index.z)]
        .push_back(candidate.ob);
  }

  /* The groups that can be merged, in the order of the map: the batch names do not depend on
   * the threads. */
  std::vector<BatchJob> jobs;
  for (auto &[key, objects] : groups) {
    if (objects.size() >= 2) {
      jobs.push_back({&std::get<0>(key), &objects, nullptr, ""});
    }
  }

  /* Every group is merged on its own: nothing here touches Main, so they run in parallel. The
   * depsgraph is only read. */
  const double start_time = BLI_time_now_seconds();
  threading::parallel_for(IndexRange(jobs.size()), 1, [&](const IndexRange range) {
    for (const int64_t i : range) {
      merge_group(depsgraph, jobs[i]);
    }
  });
  const double merge_time = BLI_time_now_seconds() - start_time;

  /* Main is not thread safe: the objects of the batches are added one after the other. */
  int batch_index = 0;
  int skipped_groups = 0;
  for (BatchJob &job : jobs) {
    const std::vector<Object *> &objects = *job.objects;
    if (!job.merged) {
      CM_Warning("Static batching: " << objects.size() << " objects left unmerged ("
                                      << job.problem << ", first: " << objects[0]->id.name + 2
                                      << ")");
      skipped_groups++;
      continue;
    }
    Mesh *merged = job.merged;

    const std::string name = "StaticBatch." + std::to_string(batch_index++);
    Mesh *mesh = BKE_mesh_add(bmain, name.c_str());
    Vector<Material *> merged_materials(Span<Material *>(merged->mat, merged->totcol));
    BKE_mesh_nomain_to_mesh(merged, mesh, nullptr);

    Object *ob = BKE_object_add_only_object(bmain, OB_MESH, name.c_str());
    ob->data = &mesh->id;
    /* Drawn only: the merged objects keep their own physics and logic. */
    ob->body_type = OB_BODY_TYPE_NO_COLLISION;
    ob->gameflag &= ~OB_COLLISION;
    Material **material_array = merged_materials.data();
    BKE_object_material_array_assign(
        bmain, ob, &material_array, int(merged_materials.size()), false);
    BKE_collection_object_add(bmain, scene->master_collection, ob);

    result.batches.push_back(ob);
    result.merged.insert(result.merged.end(), objects.begin(), objects.end());
  }

  if (!result.batches.empty()) {
    BKE_view_layer_synced_ensure(*bmain, scene, view_layer);
    DEG_relations_tag_update(bmain);
    CM_Message("Static batching: " << (cell_auto ? "automatic" : "manual") << " cell size " << cell
                                   << " m, " << result.merged.size() << " objects merged into "
                                   << result.batches.size() << " batches in "
                                   << int(merge_time * 1000.0) << " ms"
                                   << (skipped_groups ? ", " + std::to_string(skipped_groups) +
                                                            " groups left unmerged" :
                                                        ""));
  }
  return result;
}

void BL_FreeStaticBatches(Main *bmain, Scene *scene, std::vector<Object *> &batches)
{
  for (Object *ob : batches) {
    ID *mesh = static_cast<ID *>(ob->data);
    BKE_collection_object_remove(bmain, scene->master_collection, ob, false);
    BKE_id_free(bmain, ob);
    if (mesh) {
      BKE_id_free(bmain, mesh);
    }
  }
  batches.clear();
  DEG_relations_tag_update(bmain);
}
