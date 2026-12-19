/* SPDX-FileCopyrightText: 2023 Blender Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_game_shader.hh"

#include "DNA_material_types.h"
#include "DNA_world_types.h"
#include "GPU_material.hh"

/* Delegate material shaders to EEVEE's ShaderModule singleton.
 * eevee::ShaderModule owns codegen_callback and pass_replacement_cb closures
 * required for correct material shader compilation. GPUMaterials are cached
 * per-nodetree in blender_mat->gpumaterial with key GPU_MAT_EEVEE. */
#include "../eevee/eevee_material.hh"
#include "../eevee/eevee_shader.hh"

#include "gpu_shader_create_info.hh"

namespace blender::eevee_game {

/* Tags the forward materials of eevee_game. EEVEE packs its material type in
 * bits 0..10 of the uuid and decodes them with masks, so bit 16 is ignored by
 * its codegen. It has to stay below bit 32: the GPU pass cache hashes the
 * uuid as a 32 bit seed, and the game pass must never be mistaken for the
 * EEVEE pass of the same node tree (they differ only by the create info). */
static constexpr uint64_t GAME_FORWARD_UUID_BIT = uint64_t(1) << 16;
/* Same for the world of the lighting capture. */
static constexpr uint64_t GAME_WORLD_UUID_BIT = uint64_t(1) << 17;
/* Same for the voxelization (capture variant) of the dynamic global illumination. */
static constexpr uint64_t GAME_VOXELIZE_UUID_BIT = uint64_t(1) << 18;
/* Same for the decals (generated as world materials, see game_decal_codegen()). */
static constexpr uint64_t GAME_DECAL_UUID_BIT = uint64_t(1) << 19;

/* Sampler slots of an info and of everything it includes. */
static uint64_t sampler_slots_get(const gpu::shader::ShaderCreateInfo &info)
{
  using namespace gpu::shader;
  uint64_t slots = 0;
  for (const Vector<ShaderCreateInfo::Resource, 0> *resources :
       {&info.pass_resources_, &info.geometry_resources_})
  {
    for (const ShaderCreateInfo::Resource &res : *resources) {
      if (res.bind_type == ShaderCreateInfo::Resource::BindType::SAMPLER && res.slot >= 0 &&
          res.slot < 64)
      {
        slots |= uint64_t(1) << res.slot;
      }
    }
  }
  for (const ShaderCreateInfo::AdditionalInfo &additional : info.additional_infos_) {
    const ShaderCreateInfo *other = reinterpret_cast<const ShaderCreateInfo *>(
        GPU_shader_create_info_get(additional.name.c_str()));
    if (other != nullptr) {
      slots |= sampler_slots_get(*other);
    }
  }
  return slots;
}

/**
 * EEVEE gives the material textures the sampler slots its own interface leaves free, before the
 * game swaps that interface for its own, which uses other slots. Moves the textures that landed
 * on a slot of the game interface to a slot nothing uses.
 */
static void material_samplers_relocate(gpu::shader::ShaderCreateInfo &info)
{
  using namespace gpu::shader;
  uint64_t used = sampler_slots_get(info);
  for (const ShaderCreateInfo::Resource &res : info.batch_resources_) {
    if (res.bind_type == ShaderCreateInfo::Resource::BindType::SAMPLER && res.slot >= 0 &&
        res.slot < 64)
    {
      used |= uint64_t(1) << res.slot;
    }
  }
  const uint64_t pass_used = sampler_slots_get(info);
  for (ShaderCreateInfo::Resource &res : info.batch_resources_) {
    if (res.bind_type != ShaderCreateInfo::Resource::BindType::SAMPLER || res.slot < 0 ||
        res.slot >= 64 || (pass_used & (uint64_t(1) << res.slot)) == 0)
    {
      continue;
    }
    for (int slot = 0; slot < 64; slot++) {
      if ((used & (uint64_t(1) << slot)) == 0) {
        res.slot = slot;
        used |= uint64_t(1) << slot;
        break;
      }
    }
  }
}

/* Sets compilation constant `name` of the info, replacing the value EEVEE gave it. */
static void constant_set(gpu::shader::ShaderCreateInfo &info,
                         gpu::shader::Type type,
                         StringRefNull name,
                         int value)
{
  for (gpu::shader::CompilationConstant &constant : info.compilation_constants_) {
    if (constant.name == name) {
      if (type == gpu::shader::Type::int_t) {
        constant.value.i = value;
      }
      else {
        constant.value.u = uint(value);
      }
      return;
    }
  }
  info.compilation_constant(type, name, value);
}

static void bool_set(gpu::shader::ShaderCreateInfo &info, StringRefNull name, bool value)
{
  constant_set(info, gpu::shader::Type::bool_t, name, value);
}

/* Removes the defines `name` from the info. */
static void define_remove(gpu::shader::ShaderCreateInfo &info, StringRef name)
{
  info.defines_.remove_if(
      [&](const std::array<StringRefNull, 2> &define) { return define[0] == name; });
}

/* Swaps EEVEE's pipeline info `from` for the game's `to`. */
static void additional_info_swap(gpu::shader::ShaderCreateInfo &info,
                                 StringRefNull from,
                                 StringRefNull to)
{
  for (gpu::shader::ShaderCreateInfo::AdditionalInfo &additional : info.additional_infos_) {
    if (additional.name == from) {
      additional.name = to;
    }
  }
}

/* The fragment entry point `function` of `source`, and its Shader to RGB. */
static void fragment_set(gpu::shader::ShaderCreateInfo &info,
                         StringRefNull source,
                         StringRefNull function,
                         StringRefNull closure_to_rgba)
{
  info.fragment_source(source);
  info.fragment_function(function);
  define_remove(info, "closure_to_rgba");
  info.define("closure_to_rgba", closure_to_rgba);
}

static gpu::shader::ShaderCreateInfo &create_info_get(GPUCodegenOutput *codegen)
{
  return *reinterpret_cast<gpu::shader::ShaderCreateInfo *>(codegen->create_info);
}

/* Runs EEVEE's codegen, then swaps EEVEE's forward surface for the game one: same node tree
 * code, same closure setup, lit by the game lights instead of EEVEE's light culling, virtual
 * shadow maps and probes. The game lighting reaches the node tree through KernelGlobals::game
 * (use_game_lighting), for the Shader to RGB. Can run on a compilation thread: touches nothing
 * but the create info. */
static void game_forward_codegen(void *thunk, GPUMaterial *mat, GPUCodegenOutput *codegen)
{
  static_cast<eevee::ShaderModule *>(thunk)->material_create_info_amend(mat, codegen);

  gpu::shader::ShaderCreateInfo &info = create_info_get(codegen);
  bool_set(info, "use_forward_lighting", false);
  bool_set(info, "use_lighting_nodes", false);
  bool_set(info, "use_game_lighting", true);
  /* The screen-space reflections read the HiZ of KernelGlobals. The forward pipeline always
   * reserves its slot. */
  bool_set(info, "use_ambient_occlusion", true);
  additional_info_swap(info, "eevee_surf_forward_infos_", "eevee_game_surf_forward_infos_");
  if (info.vertex_source_ == "eevee_geom_gsplat.bsl.hh") {
    /* The splats are blended: drawn far to near, in the order of the sort of the view. */
    additional_info_swap(info, "eevee_geom_gsplat_infos_", "eevee_game_geom_gsplat_infos_");
    info.vertex_source("eevee_game_geom_gsplat.bsl.hh");
    info.vertex_function("eevee_game_geom_gsplat");
  }
  fragment_set(info,
               "eevee_game_surf_forward.bsl.hh",
               "eevee_game_surf_forward",
               "closure_to_rgba_game_forward");
  material_samplers_relocate(info);
  info.name_ += "_game";
}

/* Same swap for the capture variant: the voxelization of the dynamic global illumination. */
static void game_voxelize_codegen(void *thunk, GPUMaterial *mat, GPUCodegenOutput *codegen)
{
  static_cast<eevee::ShaderModule *>(thunk)->material_create_info_amend(mat, codegen);

  gpu::shader::ShaderCreateInfo &info = create_info_get(codegen);
  additional_info_swap(info, "eevee_surf_capture_infos_", "eevee_game_surf_voxelize_infos_");
  info.builtins(gpu::shader::BuiltinBits::TEXTURE_ATOMIC);
  fragment_set(info,
               "eevee_game_surf_voxelize.bsl.hh",
               "eevee_game_surf_voxelize",
               "closure_to_rgba_game_voxelize");
  material_samplers_relocate(info);
  info.name_ += "_game";
}

/* Same swap for the world: only the radiance, without EEVEE's probes. */
static void game_world_codegen(void *thunk, GPUMaterial *mat, GPUCodegenOutput *codegen)
{
  static_cast<eevee::ShaderModule *>(thunk)->material_create_info_amend(mat, codegen);

  gpu::shader::ShaderCreateInfo &info = create_info_get(codegen);
  additional_info_swap(info, "eevee_surf_world_infos_", "eevee_game_surf_world_infos_");
  fragment_set(
      info, "eevee_game_surf_world.bsl.hh", "eevee_game_surf_world", "closure_to_rgba_game_world");
  info.name_ += "_game";
}

/* A decal is generated as a world material: EEVEE's codegen then loads the attributes in the
 * fragment shader, from the WorldPoint loaders of eevee_game_surf_decal.bsl.hh for the decal
 * box, instead of reading interpolated vertex attributes that a box drawn around the surface
 * does not have. The world surface and geometry are swapped for the decal ones, which read and
 * rewrite the whole G-Buffer: every closure type, three layers. */
static void game_decal_codegen(void *thunk, GPUMaterial *mat, GPUCodegenOutput *codegen)
{
  static_cast<eevee::ShaderModule *>(thunk)->material_create_info_amend(mat, codegen);

  gpu::shader::ShaderCreateInfo &info = create_info_get(codegen);
  additional_info_swap(info, "eevee_surf_world_infos_", "eevee_game_surf_decal_infos_");
  additional_info_swap(info, "eevee_geom_world_infos_", "eevee_game_geom_decal_infos_");
  info.vertex_source("eevee_game_surf_decal.bsl.hh");
  info.vertex_function("eevee_game_geom_decal");
  fragment_set(
      info, "eevee_game_surf_decal.bsl.hh", "eevee_game_surf_decal", "closure_to_rgba_game_decal");
  for (const char *name : {"gbuffer_has_reflection",
                           "gbuffer_has_refraction",
                           "gbuffer_has_subsurface",
                           "gbuffer_has_translucent"})
  {
    bool_set(info, name, true);
  }
  /* The shading point is a surface position, not a world direction: the view vector of the BSDF
   * fresnel and the camera, window and reflection coordinates are those of a surface. */
  bool_set(info, "is_world", false);
  bool_set(info, "gbuffer_reflection_colorless", false);
  bool_set(info, "gbuffer_refraction_colorless", false);
  bool_set(info, "gbuffer_simple_layout", false);
  constant_set(info, gpu::shader::Type::int_t, "gbuffer_layer_max", 3);
  material_samplers_relocate(info);
  info.name_ += "_game_decal";
}

ShaderModule::ShaderModule()
{
  for (int i = 0; i < MAX_SHADER_TYPE; i++) {
    shaders_[i].name = static_shader_name_get(static_cast<eShaderType>(i));
    shaders_[i].shader = nullptr;
  }
}

ShaderModule::~ShaderModule()
{
  for (int i = 0; i < MAX_SHADER_TYPE; i++) {
    if (shaders_[i].shader) {
      GPU_shader_free(shaders_[i].shader);
      shaders_[i].shader = nullptr;
    }
  }
}

/* static */
void ShaderModule::module_free()
{
  /* Instance destructor frees per-shader objects.
   * This hook exists for Engine::free_static() at Blender shutdown. */
}

gpu::Shader *ShaderModule::static_shader_get(eShaderType type)
{
  BLI_assert(type >= 0 && type < MAX_SHADER_TYPE);
  if (shaders_[type].name == nullptr) {
    return nullptr;
  }
  if (shaders_[type].shader == nullptr) {
    /* Synchronous fallback compile, only hit if static_shaders_load() was not
     * called at init time. It stalls the render thread for the whole
     * compilation. */
    shaders_[type].shader = GPU_shader_create_from_info_name(shaders_[type].name);
    BLI_assert_msg(shaders_[type].shader != nullptr,
                   "eevee_game: shader compilation failed, check the create info name");
  }
  return shaders_[type].shader;
}

/* static */
const char *ShaderModule::static_shader_name_get(eShaderType type)
{
  switch (type) {
    case SH_DEFERRED_LIGHT:
      return "eevee_game_deferred_light";

    case SH_SSR_TRACE:
      return "eevee_game_ssr_trace";

    case SH_SHADOW_PCF_FILTER:
      return "eevee_game_shadow_pcf_compute";
    case SH_SHADOW_DENOISE:
      return "eevee_game_shadow_denoise_compute";
    case SH_SHADOW_MOMENTS:
      return "eevee_game_shadow_moments_compute";
    case SH_SHADOW_LOCAL_MOMENTS:
      return "eevee_game_shadow_local_moments_compute";
    case SH_SHADOW_BVH_REFIT_COPY:
      return "eevee_game_shadow_bvh_refit_copy";
    case SH_SHADOW_BVH_REFIT_TRIS:
      return "eevee_game_shadow_bvh_refit_tris";
    case SH_SHADOW_BVH_REFIT_NODES:
      return "eevee_game_shadow_bvh_refit_nodes";
    case SH_LOCAL_SHADOW:
      return "eevee_game_local_shadow_compute";
    case SH_LOCAL_SHADOW_DENOISE:
      return "eevee_game_local_shadow_denoise_compute";

    case SH_GTAO_MAIN:
      return "eevee_game_gtao_main";
    case SH_GTAO_UPSAMPLE:
      return "eevee_game_gtao_upsample";

    case SH_SSGI_MAIN:
      return "eevee_game_ssgi_main";
    case SH_SSGI_BLUR:
      return "eevee_game_ssgi_blur";
    case SH_SSGI_TEMPORAL:
      return "eevee_game_ssgi_temporal";

    case SH_BLOOM_DOWNSAMPLE:
      return "eevee_game_bloom_downsample";
    case SH_BLOOM_UPSAMPLE:
      return "eevee_game_bloom_upsample";
    case SH_BLOOM_COMPOSITE:
      return "eevee_game_bloom_composite";

    case SH_VOLUME_SCATTER:
      return "eevee_game_volume_scatter";
    case SH_VOLUME_INTEGRATE:
      return "eevee_game_volume_integrate";
    case SH_VOLUME_RESOLVE:
      return "eevee_game_volume_resolve";

    case SH_CULLING_COMPUTE:
      return "eevee_game_culling_compute";

    case SH_GSPLAT_SORT_HISTOGRAM:
      return "eevee_game_gsplat_sort_histogram";
    case SH_GSPLAT_SORT_SCAN:
      return "eevee_game_gsplat_sort_scan";
    case SH_GSPLAT_SORT_SCATTER:
      return "eevee_game_gsplat_sort_scatter";

    case SH_FXAA:
      return "eevee_game_fxaa";
    case SH_SMAA_EDGE:
      return "eevee_game_smaa_edge";
    case SH_SMAA_WEIGHT:
      return "eevee_game_smaa_weight";
    case SH_SMAA_BLEND:
      return "eevee_game_smaa_blend";

    case SH_DOF_SETUP:
      return "eevee_game_dof_setup";
    case SH_DOF_TILES:
      return "eevee_game_dof_tiles";
    case SH_DOF_DILATE:
      return "eevee_game_dof_dilate";
    case SH_DOF_GATHER:
      return "eevee_game_dof_gather";
    case SH_DOF_FILTER:
      return "eevee_game_dof_filter";
    case SH_DOF_RESOLVE:
      return "eevee_game_dof_resolve";

    /* EEVEE's own info, used as is: the Hi-Z pyramid follows its layout. */
    case SH_HIZ_UPDATE:
      return "eevee_hiz_update";
    case SH_LIGHT_CULL:
      return "eevee_game_light_cull";
    case SH_VELOCITY_RESOLVE:
      return "eevee_game_velocity_resolve";
    case SH_VOLUME_OCCUPANCY_CONVERT:
      return "eevee_volume_occupancy_convert";
    case SH_WORLD_SH:
      return "eevee_game_world_sh";
    case SH_WORLD_PREFILTER:
      return "eevee_game_world_prefilter";
    case SH_WORLD_SUN:
      return "eevee_game_world_sun";
    /* Only compiled for a scene with baked grids, on first use. */
    case SH_VOLUME_PROBE_WORLD:
      return "eevee_game_volume_probe_world";
    case SH_VOLUME_PROBE_LOAD:
      return "eevee_lightprobe_volume_load";
    case SH_SPHERE_PROBE_CAPTURE_LIGHT:
      return "eevee_game_sphere_capture_light";
    /* Only compiled when a planar probe shows its preview plane, on first use. */
    case SH_PLANAR_PROBE_DISPLAY:
      return "eevee_game_planar_probe_display";
    /* Only compiled when the dynamic global illumination is used, on first use. */
    case SH_DDGI_CLEAR:
      return "eevee_game_ddgi_clear";
    case SH_DDGI_INJECT:
      return "eevee_game_ddgi_inject";
    case SH_DDGI_TRACE:
      return "eevee_game_ddgi_trace";
    case SH_DDGI_BLEND_IRRADIANCE:
      return "eevee_game_ddgi_blend_irradiance";
    case SH_DDGI_BLEND_VISIBILITY:
      return "eevee_game_ddgi_blend_visibility";
    case SH_FILM_PRESENT:
      return "eevee_game_film_present";
    case SH_FILM_MIST:
      return "eevee_game_film_mist";
    case SH_EXPOSURE_HISTOGRAM:
      return "eevee_game_exposure_histogram";
    case SH_EXPOSURE_ADAPT:
      return "eevee_game_exposure_adapt";

    case SH_FSR3_PREPARE_INPUTS:
      return "eevee_game_fsr3_prepare_inputs";
    case SH_FSR3_LUMA_PYRAMID:
      return "eevee_game_fsr3_luma_pyramid";
    case SH_FSR3_SHADING_CHANGE_PYRAMID:
      return "eevee_game_fsr3_shading_change_pyramid";
    case SH_FSR3_SHADING_CHANGE:
      return "eevee_game_fsr3_shading_change";
    case SH_FSR3_PREPARE_REACTIVITY:
      return "eevee_game_fsr3_prepare_reactivity";
    case SH_FSR3_LUMA_INSTABILITY:
      return "eevee_game_fsr3_luma_instability";
    case SH_FSR3_ACCUMULATE:
      return "eevee_game_fsr3_accumulate";
    case SH_FSR3_ACCUMULATE_SHARPEN:
      return "eevee_game_fsr3_accumulate_sharpen";
    case SH_FSR3_RCAS:
      return "eevee_game_fsr3_rcas";
    case SH_FSR3_AUTOGEN_REACTIVE:
      return "eevee_game_fsr3_autogen_reactive";
    case SH_TEMPORAL_REACTIVE:
      return "eevee_game_temporal_reactive";
    case SH_TEMPORAL_STORE:
      return "eevee_game_temporal_store";
    case SH_TEMPORAL_RESOLVE:
      return "eevee_game_temporal_resolve";

    /* The motion buffer is RG: the flatten variant that reads it as such. */
    case SH_MOTION_BLUR_FLATTEN:
      return "eevee_motion_blur_tiles_flatten_rg";
    case SH_MOTION_BLUR_DILATE:
      return "eevee_motion_blur_tiles_dilate";
    case SH_MOTION_BLUR_GATHER:
      return "eevee_motion_blur_gather";

    default:
      BLI_assert_unreachable();
      return nullptr;
  }
}

void ShaderModule::static_shaders_load(ShaderGroups groups)
{
  /* Compile all shaders in the requested groups synchronously, so the cost
   * is paid at startup and not on first use in the middle of a frame.
   * Group membership is defined here; add new shaders to the appropriate
   * group when they are added to eShaderType. */
  struct ShaderGroupEntry {
    eShaderType type;
    ShaderGroups group;
  };

  static const ShaderGroupEntry entries[] = {
      /* Lighting */
      {SH_DEFERRED_LIGHT, SG_LIGHTING},
      {SH_LIGHT_CULL, SG_LIGHTING},

      /* Shadow: PCF compute filter */
      {SH_SHADOW_PCF_FILTER, SG_SHADOW},
      {SH_SHADOW_DENOISE, SG_SHADOW},
      {SH_SHADOW_MOMENTS, SG_SHADOW},
      {SH_SHADOW_LOCAL_MOMENTS, SG_SHADOW},
      {SH_SHADOW_BVH_REFIT_COPY, SG_SHADOW},
      {SH_SHADOW_BVH_REFIT_TRIS, SG_SHADOW},
      {SH_SHADOW_BVH_REFIT_NODES, SG_SHADOW},
      {SH_LOCAL_SHADOW, SG_SHADOW},
      {SH_LOCAL_SHADOW_DENOISE, SG_SHADOW},

      /* Post FX */
      {SH_BLOOM_DOWNSAMPLE, SG_POST_FX},
      {SH_BLOOM_UPSAMPLE, SG_POST_FX},
      {SH_BLOOM_COMPOSITE, SG_POST_FX},
      {SH_DOF_SETUP, SG_POST_FX},
      {SH_DOF_TILES, SG_POST_FX},
      {SH_DOF_DILATE, SG_POST_FX},
      {SH_DOF_GATHER, SG_POST_FX},
      {SH_DOF_FILTER, SG_POST_FX},
      {SH_DOF_RESOLVE, SG_POST_FX},
      {SH_VOLUME_SCATTER, SG_POST_FX},
      {SH_VOLUME_INTEGRATE, SG_POST_FX},
      {SH_VOLUME_RESOLVE, SG_POST_FX},
      {SH_FILM_PRESENT, SG_POST_FX},
      {SH_FILM_MIST, SG_POST_FX},
      {SH_EXPOSURE_HISTOGRAM, SG_POST_FX},
      {SH_EXPOSURE_ADAPT, SG_POST_FX},
      {SH_VELOCITY_RESOLVE, SG_POST_FX},
      {SH_MOTION_BLUR_FLATTEN, SG_POST_FX},
      {SH_MOTION_BLUR_DILATE, SG_POST_FX},
      {SH_MOTION_BLUR_GATHER, SG_POST_FX},
      {SH_VOLUME_OCCUPANCY_CONVERT, SG_LIGHTING},
      {SH_WORLD_SH, SG_LIGHTING},
      {SH_WORLD_PREFILTER, SG_LIGHTING},
      {SH_WORLD_SUN, SG_LIGHTING},

      /* AA */
      {SH_FXAA, SG_AA},
      {SH_SMAA_EDGE, SG_AA},
      {SH_SMAA_WEIGHT, SG_AA},
      {SH_SMAA_BLEND, SG_AA},
      {SH_FSR3_PREPARE_INPUTS, SG_AA},
      {SH_FSR3_LUMA_PYRAMID, SG_AA},
      {SH_FSR3_SHADING_CHANGE_PYRAMID, SG_AA},
      {SH_FSR3_SHADING_CHANGE, SG_AA},
      {SH_FSR3_PREPARE_REACTIVITY, SG_AA},
      {SH_FSR3_LUMA_INSTABILITY, SG_AA},
      {SH_FSR3_ACCUMULATE, SG_AA},
      {SH_FSR3_ACCUMULATE_SHARPEN, SG_AA},
      {SH_FSR3_RCAS, SG_AA},
      {SH_FSR3_AUTOGEN_REACTIVE, SG_AA},
      {SH_TEMPORAL_REACTIVE, SG_AA},
      {SH_TEMPORAL_STORE, SG_AA},
      {SH_TEMPORAL_RESOLVE, SG_AA},

      /* Screen space effects */
      {SH_SSR_TRACE, SG_REFLECT},
      {SH_GTAO_MAIN, SG_REFLECT},
      {SH_GTAO_UPSAMPLE, SG_REFLECT},
      {SH_SSGI_MAIN, SG_REFLECT},
      {SH_SSGI_BLUR, SG_REFLECT},
      {SH_SSGI_TEMPORAL, SG_REFLECT},

      /* Infrastructure (always compile) */
      {SH_HIZ_UPDATE, SG_LIGHTING},
      {SH_CULLING_COMPUTE, SG_LIGHTING},
  };

  for (const ShaderGroupEntry &e : entries) {
    if ((groups & e.group) == 0) {
      continue;
    }
    /* Null for types without a create info; nothing to compile. */
    static_shader_get(e.type);
  }
}

GPUMaterial *ShaderModule::material_shader_get(blender::Material *material,
                                               bNodeTree *ntree,
                                               eevee::eMaterialPipeline pipeline_type,
                                               eevee::eMaterialGeometry geometry_type,
                                               bool deferred,
                                               blender::Material *default_mat)
{
  eevee::ShaderModule *eevee_shaders = eevee::ShaderModule::module_get();
  if (!ELEM(pipeline_type, eevee::MAT_PIPE_FORWARD, eevee::MAT_PIPE_CAPTURE)) {
    /* Depth, deferred and volume shaders are EEVEE's, unchanged. */
    return eevee_shaders->material_shader_get(
        material, ntree, pipeline_type, geometry_type, deferred, default_mat);
  }
  const bool is_voxelize = pipeline_type == eevee::MAT_PIPE_CAPTURE;

  const uint64_t shader_uuid = eevee::shader_uuid_from_material_type(
                                   pipeline_type,
                                   geometry_type,
                                   eevee::to_displacement_type(material->displacement_method),
                                   eevee::to_thickness_type(material->thickness_mode),
                                   material->blend_flag) |
                               (is_voxelize ? GAME_VOXELIZE_UUID_BIT : GAME_FORWARD_UUID_BIT);
  /* No pass replacement: EEVEE's replacement callback decodes the uuid and
   * would hand back its own default forward pass. */
  GPUMaterialFromNodeTreeResult result = GPU_material_from_nodetree(
      material,
      ntree,
      &material->gpumaterial,
      material->id.name,
      GPU_MAT_EEVEE,
      shader_uuid,
      deferred,
      is_voxelize ? game_voxelize_codegen : game_forward_codegen,
      eevee_shaders,
      nullptr);
  return result.material;
}

GPUMaterial *ShaderModule::world_shader_get(blender::World *world, bNodeTree *ntree, bool deferred)
{
  eevee::ShaderModule *eevee_shaders = eevee::ShaderModule::module_get();
  const uint64_t shader_uuid = eevee::shader_uuid_from_material_type(eevee::MAT_PIPE_DEFERRED,
                                                                     eevee::MAT_GEOM_WORLD) |
                               GAME_WORLD_UUID_BIT;
  GPUMaterialFromNodeTreeResult result = GPU_material_from_nodetree(nullptr,
                                                                    ntree,
                                                                    &world->gpumaterial,
                                                                    world->id.name,
                                                                    GPU_MAT_EEVEE,
                                                                    shader_uuid,
                                                                    deferred,
                                                                    game_world_codegen,
                                                                    eevee_shaders,
                                                                    nullptr);
  return result.material;
}

GPUMaterial *ShaderModule::decal_shader_get(blender::Material *material,
                                            bNodeTree *ntree,
                                            bool deferred)
{
  eevee::ShaderModule *eevee_shaders = eevee::ShaderModule::module_get();
  const uint64_t shader_uuid = eevee::shader_uuid_from_material_type(eevee::MAT_PIPE_DEFERRED,
                                                                     eevee::MAT_GEOM_WORLD) |
                               GAME_DECAL_UUID_BIT;
  GPUMaterialFromNodeTreeResult result = GPU_material_from_nodetree(material,
                                                                    ntree,
                                                                    &material->gpumaterial,
                                                                    material->id.name,
                                                                    GPU_MAT_EEVEE,
                                                                    shader_uuid,
                                                                    deferred,
                                                                    game_decal_codegen,
                                                                    eevee_shaders,
                                                                    nullptr);
  return result.material;
}

}  // namespace blender::eevee_game
