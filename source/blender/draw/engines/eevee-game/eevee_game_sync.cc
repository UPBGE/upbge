/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Scene traversal for eevee_game.
 *
 * This is the module that was missing and causing culling/lights to be empty every frame.
 * It iterates the Depsgraph objects and routes each one to the appropriate sub-module.
 *
 * Adapted from blender::eevee::SyncModule (eevee_sync.cc).
 */

#include "BKE_light.h"
#include "BKE_object.hh"
#include "BLI_math_half.hh"
#include "DEG_depsgraph_query.hh"
#include "DNA_curves_types.h"
#include "DNA_light_types.h"
#include "DNA_material_types.h"
#include "DNA_mesh_types.h"
#include "DNA_modifier_types.h"
#include "DNA_object_types.h"
#include "DNA_particle_types.h"
#include "DNA_pointcloud_types.h"
#include "DNA_volume_types.h"

#include "DRW_render.hh"
#include "draw_cache.hh"
#include "draw_common.hh" /* volume_sub_pass() */

#include "GPU_material.hh"

#include "eevee_game_material.hh"

#include "eevee_game_instance.hh"
#include "eevee_game_sync.hh"

namespace blender::eevee_game {

/* -------------------------------------------------------------------- */
/** \name Handle management
 * \{ */

ObjectHandle &SyncModule::sync_object(const ObjectRef &ob_ref)
{
  ObjectKey key(ob_ref);

  ObjectHandle &handle = ob_handles_.lookup_or_add_cb(key, [&]() {
    ObjectHandle h;
    h.object_key = key;
    return h;
  });

  /* A mesh deformed on the GPU while playing changes shape without a depsgraph geometry update:
   * a modifier property animated by an action (Wave time offset...) only tags the transform, to
   * keep the CPU evaluation off. The GPU deform pipeline (do_gpu_skinning) and the shadow caches
   * run again only when the geometry stamp moves: move it every frame, as EEVEE does. */
  if (ob_ref.object->type == OB_MESH) {
    const Mesh *me_eval = id_cast<const Mesh *>(ob_ref.object->data);
    if (me_eval->is_running_gpu_animation_playback) {
      ob_ref.object->runtime->last_update_geometry = DEG_get_update_count(inst_.depsgraph) + 1;
    }
  }

  /* Pull recalc flags directly from the evaluated ID.
   * Mirrors blender::eevee::Instance::get_recalc_flags(): the Depsgraph sets
   * ID_RECALC_TRANSFORM, ID_RECALC_GEOMETRY, etc. on ob_ref.object->id.recalc. */
  handle.recalc = uint(ob_ref.object->id.recalc);
  return handle;
}

void SyncModule::begin_sync()
{
  /* Reset per-frame state on all handles so stale objects are detectable in end_sync(). */
  for (ObjectHandle &h : ob_handles_.values()) {
    h.recalc = 0;
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Per-object routing
 * \{ */

void SyncModule::object_sync(const ObjectRef &ob_ref)
{
  Object *ob = ob_ref.object;

  /* Skip objects that are not renderable or not visible in this context. */
  if (!DRW_object_is_renderable(ob)) {
    return;
  }

  const int visibility = DRW_object_visibility_in_active_context(ob);
  if (!(visibility & OB_VISIBLE_SELF)) {
    return;
  }

  ObjectHandle &handle = sync_object(ob_ref);

  /* A decal projects its material onto the G-Buffer: no surface, no shadow. */
  if (ob->type == OB_MESH && (ob->game_decal_flag & OB_GAME_DECAL)) {
    sync_decal(ob, ob_ref);
    return;
  }

  switch (ob->type) {
    case OB_MESH:
    case OB_SURF:
    case OB_FONT:
    case OB_MBALL:
      sync_mesh(ob, handle, ob_ref);
      break;

    case OB_CURVES:
      sync_curves(ob, handle, ob_ref);
      break;

    case OB_POINTCLOUD:
      sync_pointcloud(ob, handle, ob_ref);
      break;

    case OB_VOLUME:
      sync_volume(ob, ob_ref);
      break;

    case OB_LAMP:
      sync_light(ob, handle);
      break;

    case OB_LIGHTPROBE:
      inst_.volume_probes.sync_object(ob, handle);
      inst_.sphere_probes.sync_object(ob, handle);
      inst_.planar_probes.sync_object(ob, handle);
      break;

    default:
      break;
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Mesh sync
 * \{ */

void SyncModule::sync_mesh(Object *ob, ObjectHandle &handle, const ObjectRef &ob_ref)
{
  /* Assign a stable GPU resource handle. This index is shared by:
   *   - The Manager bounds buffer read by GameView for culling
   *   - The velocity indirection buffer in VelocityModule
   *   - The per-draw resource index used by DRW for object UBO binding */
  ResourceHandleRange res_handle = inst_.manager->unique_handle(ob_ref);

  /* Velocity must be synced before material_array_get() because has_motion
   * drives the prepass pipeline choice (with/without velocity output).
   * Only FSR, HWTAA and the motion blur read motion vectors. Without them no object is
   * tracked: no matrix compare, no vertex copy of deformed meshes, no velocity variant of
   * the depth shader. The velocity map then empties itself in end_sync(), so enabling one
   * of them starts from zero motion. */
  if (inst_.temporal.enabled()) {
    inst_.temporal.object_sync(
        ob, handle.object_key, res_handle, BKE_object_is_deform_modified(inst_.scene, ob));
  }
  const bool has_motion = (inst_.upscale.is_initialized() || inst_.temporal.enabled() ||
                           inst_.motion_blur.enabled()) &&
                          inst_.velocity.step_object_sync(ob_ref, handle.recalc, res_handle);

  /* Compile or retrieve GPUMaterials for all slots and assign them to the
   * correct pipeline sub-passes (prepass, gbuffer, shadow, forward). */
  MaterialArray &mat_array = inst_.materials.material_array_get(ob, has_motion);

  /* Retrieve the per-slot GPU batches that match the compiled GPUMaterials.
   * DRW_cache_object_surface_material_get() may return nullptrs for empty slots. */
  Span<draw::Batch *> batches = DRW_cache_object_surface_material_get(ob, mat_array.gpu_materials);

  if (batches.is_empty()) {
    return;
  }

  /* Before the draws: a caster that moves is drawn apart from the ones that stay where they are
   * (the shadow maps cache those). */
  const bool shadow_dynamic = inst_.shadows.sync_object(ob_ref, handle.object_key.hash());

  bool has_volume = false;
  float inflate_bounds = 0.0f;

  for (auto i : mat_array.materials.index_range()) {
    draw::Batch *geom = batches[i];
    if (!geom) {
      continue;
    }

    Material &mat = mat_array.materials[i];
    GPUMaterial *gpu_mat = mat_array.gpu_materials[i];

    /* Constant medium, filling the bounding box of the mesh as in EEVEE
     * Legacy: evaluated analytically by the volume scatter pass, no
     * voxelization. Also as in EEVEE Legacy, only the first material slot
     * gives the object a medium of this kind: scenes made for UPBGE 0.36
     * have volume nodes in materials of other slots that never showed. The
     * cached Material is shared by other objects, so the choice stays
     * local. */
    bool use_volume_passes = mat.has_volume;
    if (mat.has_volume && ob->type == OB_MESH && !(ob->visibility_flag & OB_HIDE_CAMERA)) {
      const blender::Material *bmat = GPU_material_get_material(gpu_mat);
      const Mesh &mesh = DRW_object_get_data_for_drawing<Mesh>(*ob);
      const bool is_constant = bmat != nullptr &&
                               VolumeModule::is_constant_medium(mesh, bmat->nodetree);
      if (is_constant && (i != 0 || inst_.volume.box_add(ob, mesh, bmat->nodetree))) {
        if (!mat.has_surface) {
          continue;
        }
        use_volume_passes = false;
      }
    }

    /* Any other volume in a mesh material: voxelized, one layer per object
     * (the mesh surface bounds the medium). */
    if (use_volume_passes && mat.volume_occupancy.gpumat && mat.volume_material.gpumat) {
      inst_.volume.object_add(ob,
                              GPU_material_get_material(gpu_mat),
                              mat.volume_occupancy.gpumat,
                              mat.volume_material.gpumat,
                              geom,
                              res_handle);
      has_volume = true;
      if (!mat.has_surface) {
        continue; /* Volume-only material: no surface draw call */
      }
    }

    /* Depth/velocity prepass */
    if (mat.prepass.sub_pass) {
      mat.prepass.sub_pass->draw(geom, res_handle);
    }
    /* G-Buffer fill or forward shading */
    if (mat.shading.sub_pass) {
      mat.shading.sub_pass->draw(geom, res_handle);
    }
    /* Shadow map rendering */
    if (PassMain::Sub *shadow_sub = shadow_dynamic ? mat.shadow.dynamic_sub_pass :
                                                     mat.shadow.sub_pass)
    {
      shadow_sub->draw(geom, res_handle);
    }
    /* Transparent forward overlap masking and shading: per-instance sub-passes. */
    sync_alpha_blended_passes(
        ob_ref,
        mat,
        res_handle,
        [&](PassMain::Sub *prepass, PassMain::Sub *matpass, ResourceHandle sub_handle) {
          if (prepass != nullptr) {
            prepass->draw(geom, ResourceIDRange(ResourceHandleRange(sub_handle)));
          }
          if (matpass != nullptr) {
            matpass->draw(geom, ResourceIDRange(ResourceHandleRange(sub_handle)));
          }
        });
    /* Voxelization of the dynamic global illumination */
    if (mat.voxelize.sub_pass) {
      mat.voxelize.sub_pass->draw(geom, res_handle);
    }

    /* Displacement inflate: expand bounding volume to cover tessellation */
    if (GPU_material_has_displacement_output(gpu_mat)) {
      blender::Material *bmat = GPU_material_get_material(gpu_mat);
      if (bmat) {
        inflate_bounds = math::max(inflate_bounds, bmat->inflate_bounds);
      }
    }
  }

  /* Expand bounding box so culling is conservative with vertex displacement */
  if (inflate_bounds != 0.0f) {
    inst_.manager->update_handle_bounds(res_handle, ob_ref, inflate_bounds);
  }

  /* Volume object sync (registers the object into the froxel grid pipeline) */
  if (has_volume) {
    inst_.volume.object_sync(handle);
  }

  /* Per-draw attributes (e.g. UV maps, vertex colors used by materials) */
  inst_.manager->extract_object_attributes(res_handle, ob_ref, mat_array.gpu_materials);

  sync_hair_particles(ob, ob_ref, res_handle, shadow_dynamic);
}

/** \} */

void SyncModule::sync_decal(Object *ob, const ObjectRef &ob_ref)
{
  GPUMaterial *gpumat = inst_.materials.decal_material_get(ob);
  if (gpumat == nullptr) {
    return;
  }
  ResourceHandleRange res_handle = inst_.manager->unique_handle(ob_ref);
  inst_.pipelines.decal_add(ob, gpumat, res_handle);
  inst_.manager->extract_object_attributes(res_handle, ob_ref, gpumat);
}

/* -------------------------------------------------------------------- */
/** \name Curves, point clouds, particle hair
 *
 * Same passes as a mesh, but the geometry is expanded in the vertex shader
 * from buffer textures the draw module binds per sub-pass, so every pass of
 * the material gets its own small sub-pass. No velocity (FSR sees the camera
 * motion only) and no volume: neither has a pipeline here yet.
 * \{ */

template<typename SetupFn>
void SyncModule::surface_drawcalls(const ObjectRef &ob_ref,
                                   Material &mat,
                                   ResourceHandleRange res_handle,
                                   bool shadow_dynamic,
                                   SetupFn setup)
{
  if (mat.has_volume && !mat.has_surface) {
    return;
  }
  auto draw_pass = [&](PassMain::Sub *parent, GPUMaterial *gpumat, ResourceHandleRange handle) {
    if (parent == nullptr) {
      return;
    }
    PassMain::Sub &sub = parent->sub("Geometry");
    draw::Batch *geom = setup(sub, gpumat);
    sub.draw(geom, handle);
  };
  draw_pass(mat.prepass.sub_pass, mat.prepass.gpumat, res_handle);
  draw_pass(mat.shading.sub_pass, mat.shading.gpumat, res_handle);
  draw_pass(shadow_dynamic ? mat.shadow.dynamic_sub_pass : mat.shadow.sub_pass,
            mat.shadow.gpumat,
            res_handle);
  sync_alpha_blended_passes(
      ob_ref,
      mat,
      res_handle,
      [&](PassMain::Sub *prepass, PassMain::Sub *matpass, ResourceHandle sub_handle) {
        draw_pass(prepass, mat.overlap_masking.gpumat, ResourceHandleRange(sub_handle));
        draw_pass(matpass, mat.shading.gpumat, ResourceHandleRange(sub_handle));
      });
}

void SyncModule::sync_curves(Object *ob, ObjectHandle &handle, const ObjectRef &ob_ref)
{
  ResourceHandleRange res_handle = inst_.manager->unique_handle(ob_ref);

  bool has_motion = inst_.velocity.step_object_sync(ob_ref, handle.recalc, res_handle);

  Material &mat = inst_.materials.material_get(
      ob, has_motion, CURVES_MATERIAL_NR - 1, eevee::MAT_GEOM_CURVES);
  const bool shadow_dynamic = inst_.shadows.sync_object(ob_ref, handle.object_key.hash());
  surface_drawcalls(ob_ref, mat, res_handle, shadow_dynamic, [&](PassMain::Sub &sub, GPUMaterial *gpumat) {
    const char *error = nullptr;
    return curves_sub_pass_setup(sub, inst_.scene, ob, error, gpumat);
  });
  inst_.manager->extract_object_attributes(res_handle, ob_ref, mat.shading.gpumat);
}

void SyncModule::sync_pointcloud(Object *ob, ObjectHandle &handle, const ObjectRef &ob_ref)
{
  ResourceHandleRange res_handle = inst_.manager->unique_handle(ob_ref);
  Material &mat = inst_.materials.material_get(
      ob, false, POINTCLOUD_MATERIAL_NR - 1, to_material_geometry(ob));
  const bool shadow_dynamic = inst_.shadows.sync_object(ob_ref, handle.object_key.hash());
  const bool is_gsplat = draw::pointcloud_is_gsplat(ob);
  surface_drawcalls(ob_ref, mat, res_handle, shadow_dynamic, [&](PassMain::Sub &sub, GPUMaterial *gpumat) {
    draw::Batch *geom = pointcloud_sub_pass_setup(sub, ob_ref, res_handle, gpumat);
    /* Front-facing spheres only: back faces are for volumes. */
    sub.push_constant("ptcloud_backface", false);
    if (is_gsplat) {
      /* The splats are drawn far to near (see GSplatSortModule). */
      sub.bind_texture("sort_order_tx", inst_.gsplat_sort.order_get(ob, handle.object_key.hash()));
    }
    return geom;
  });
  inst_.manager->extract_object_attributes(res_handle, ob_ref, mat.shading.gpumat);
}

void SyncModule::sync_volume(Object *ob, const ObjectRef &ob_ref)
{
  if (ob->visibility_flag & OB_HIDE_CAMERA) {
    return;
  }
  Material &mat = inst_.materials.material_get(
      ob, false, VOLUME_MATERIAL_NR - 1, eevee::MAT_GEOM_VOLUME);
  GPUMaterial *gpumat = mat.volume_material.gpumat;
  if (gpumat == nullptr || !GPU_material_has_volume_output(gpumat)) {
    return;
  }
  /* A shader that reads no grid has nothing to show (as Cycles). */
  ListBaseT<GPUMaterialAttribute> attrs = GPU_material_attributes(gpumat);
  if (BLI_listbase_is_empty(&attrs)) {
    return;
  }
  ResourceHandleRange res_handle = inst_.manager->unique_handle(ob_ref);
  /* The volume shaders map the unit cube to the grid bounds. */
  if (inst_.volume.object_add(ob,
                              nullptr,
                              mat.volume_occupancy.gpumat,
                              gpumat,
                              inst_.volume.unit_cube_batch_get(),
                              res_handle))
  {
    inst_.manager->extract_object_attributes(res_handle, ob_ref, gpumat);
  }
}

void SyncModule::sync_hair_particles(Object *ob,
                                     const ObjectRef &ob_ref,
                                     ResourceHandleRange res_handle,
                                     bool shadow_dynamic)
{
  uint sub_key = 1;

  for (ModifierData &md : ob->modifiers) {
    if (md.type != eModifierType_ParticleSystem) {
      continue;
    }

    ParticleSystem *psys = reinterpret_cast<ParticleSystemModifierData *>(&md)->psys;
    const ParticleSettings *part = psys->part;

    if (part->ren_as != PART_DRAW_PATH ||
        !DRW_object_is_visible_psys_in_active_context(ob, psys))
    {
      continue;
    }

    /* Create a unique resource handle for this hair particle system (same as EEVEE). */
    ResourceHandleRange psys_res_handle = inst_.manager->resource_handle_for_psys(
        ob_ref, ob_ref.object_to_world());

    /* Create HairParticleInfo struct (same as EEVEE). */
    HairParticleInfo hair_particle{md, *psys, uint(psys->recalc), sub_key};

    /* Create ObjectRef with sub_key for this hair psys (same as EEVEE). */
    ObjectRef hair_ob_ref(ob_ref, sub_key);

    /* Sync velocity for this hair particle system. */
    bool has_motion = inst_.velocity.step_hair_sync(
        hair_ob_ref, &hair_particle, psys_res_handle);

    Material &mat = inst_.materials.material_get(
        ob, has_motion, part->omat - 1, eevee::MAT_GEOM_CURVES);
    surface_drawcalls(ob_ref, mat, res_handle, shadow_dynamic, [&](PassMain::Sub &sub, GPUMaterial *gpumat) {
      return hair_sub_pass_setup(sub, inst_.scene, ob_ref, psys, &md, gpumat);
    });

    sub_key++;
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Light sync
 * \{ */

void SyncModule::sync_light(Object *ob, ObjectHandle &handle)
{
  const blender::Light *la = &DRW_object_get_data_for_drawing<const blender::Light>(*ob);

  /* Build a LightEntry from the Blender light DNA and the evaluated object matrix. */
  LightEntry entry;
  entry.object_to_world = ob->object_to_world();
  entry.uid = handle.object_key.hash();

  /* Map Blender light type to our LightType enum. */
  switch (la->type) {
    case LA_SUN:
      entry.data.type = uint32_t(LightType::SUN);
      break;
    case LA_LOCAL:
      entry.data.type = uint32_t(LightType::PUNCTUAL_POINT);
      break;
    case LA_SPOT:
      entry.data.type = uint32_t(LightType::PUNCTUAL_SPOT);
      entry.spot_angle = la->spotsize;
      break;
    case LA_AREA:
      entry.data.type = uint32_t(LightType::AREA_RECT);
      break;
    default:
      entry.data.type = uint32_t(LightType::PUNCTUAL_POINT);
      break;
  }

  /* Position from world matrix translation column. */
  entry.data.position = float3(entry.object_to_world[3]);
  /* Lights shine down their local -Z axis. Normalized here so the shaders
   * do not have to, and so object scale cannot leak into the lighting. */
  entry.data.direction = -math::normalize(float3(entry.object_to_world[2]));
  /* Temperature and exposure included, like EEVEE. */
  const float3 color = BKE_light_color(*la);
  const float power = BKE_light_power(*la);
  /* Folded into the color once here instead of per pixel and light. Sun
   * strength is already an irradiance. A point light of power P has the
   * radiant intensity P / (4 pi), as in EEVEE (Light::point_radiance_get(),
   * and the sphere radiance P / (4 pi^2 r^2) of Light::shape_radiance_get()
   * gives the same irradiance P / (4 pi d^2)). An area light is a one sided
   * Lambertian panel, I(theta) = I0 cos(theta): the same power means flux
   * pi I0 = 4 pi I, four times the point intensity on its axis. */
  float intensity = power;
  if (la->type != LA_SUN) {
    intensity *= 0.25f * float(M_1_PI) * ((la->type == LA_AREA) ? 4.0f : 1.0f);
  }
  entry.data.color = color * intensity;
  entry.data.diffuse_specular = uint32_t(math::float_to_half_make_finite(la->diff_fac)) |
                                (uint32_t(math::float_to_half_make_finite(la->spec_fac)) << 16);
  entry.data.volume_factor = la->volume_fac;

  /* Emitter radius, for the specular highlight size and the light reach. */
  if (la->type == LA_SUN) {
    entry.data.radius = sinf(math::min(la->sun_angle, float(M_PI)) * 0.5f);
  }
  else if (la->type == LA_AREA) {
    /* Object scale included, as EEVEE. */
    const bool has_size_y = ELEM(la->area_shape, LA_AREA_RECT, LA_AREA_ELLIPSE);
    const float size_x = la->area_size * math::length(entry.object_to_world.x_axis());
    const float size_y = (has_size_y ? la->area_sizey : la->area_size) *
                         math::length(entry.object_to_world.y_axis());
    entry.data.radius = 0.5f * math::max(size_x, size_y);
  }
  else {
    entry.data.radius = la->radius;
  }

  /* EEVEE's spot cone: smoothstep over a band of the outer edge, the blend
   * fraction of 1 - cos(half angle) wide. */
  if (la->type == LA_SPOT) {
    const float x_outer = 1.0f - cosf(la->spotsize * 0.5f);
    entry.data.spot_shape = uint32_t(math::float_to_half_make_finite(x_outer)) |
                            (uint32_t(math::float_to_half_make_finite(x_outer * la->spotblend))
                             << 16);
  }
  else {
    entry.data.spot_shape = 0u;
  }

  /* Influence radius: the custom distance, else where the inverse square
   * falloff of the brightest channel drops under the scene light threshold.
   * Same rule as EEVEE Light::attenuation_radius_get() and the gameengine
   * KX_CullingGate, so a light culled on CPU is one that contributes nothing. */
  if (la->mode & LA_CUSTOM_ATTENUATION) {
    entry.data.attenuation = la->att_dist;
  }
  else {
    const float threshold = max_ff(1e-16f, inst_.scene->eevee.light_threshold);
    const float max_power = math::reduce_max(color) * fabsf(power / 100.0f);
    const float factor_power = max_ff(max_ff(la->diff_fac, la->spec_fac), la->volume_fac) *
                               max_power;
    entry.data.attenuation = sqrtf(factor_power / threshold);
  }

  /* Shadow: -1 means no shadow; ShadowModule::end_sync() will assign atlas slots. */
  entry.data.shadow_index = (la->mode & LA_SHADOW) ? 0 : -1;
  entry.cascade_max_dist = la->cascade_max_dist;
  entry.shadow_clip_start = la->clipsta;
  entry.shadow_bias = la->bias;
  entry.shadow_filter = math::clamp(int(la->game_shadow_filter), 0, 3);
  entry.shadow_quality = math::clamp(int(la->game_shadow_quality), 0, 2);
  entry.shadow_softness = math::max(la->game_shadow_softness, 0.0f);
  entry.cascade_exponent = la->cascade_exponent;

  inst_.lights.add(entry);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Alpha-blended transparent passes
 *
 * Per-instance sub-passes of alpha-blended materials: the draw list sorts them back-to-front,
 * so every instance (dupli-verts, particles, etc.) needs its own, at its own location.
 * \{ */

template<typename DrawFn>
void SyncModule::sync_alpha_blended_passes(const ObjectRef &ob_ref,
                                           const Material &material,
                                           ResourceHandleRange res_handle,
                                           DrawFn draw_fn)
{
  const bool hide_on_camera = ob_ref.object->visibility_flag & OB_HIDE_CAMERA;
  if (hide_on_camera || !material.is_alpha_blend_transparent) {
    return;
  }

  blender::Material *blender_mat = GPU_material_get_material(material.shading.gpumat);

  for (const int instance : IndexRange(ob_ref.instances_count())) {
    const float3 ob_location = ob_ref.object_to_world(instance).location();

    PassMain::Sub *prepass = nullptr;
    if (material.overlap_masking.gpumat != nullptr) {
      prepass = inst_.pipelines.prepass_transparent_add(
          ob_location, blender_mat, material.overlap_masking.gpumat);
    }
    PassMain::Sub *matpass = inst_.pipelines.material_transparent_add(
        ob_location, blender_mat, material.shading.gpumat);

    draw_fn(prepass, matpass, res_handle.sub_handle(instance));
  }
}

/** \} */

}  // namespace blender::eevee_game
