/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Create infos for every static shader of eevee_game.
 *
 * Names must match ShaderModule::static_shader_name_get() (eevee_game_shader.cc).
 * Resource names must match the bind / push_constant calls of the module that
 * builds the pass; a name that exists on one side only is silently ignored.
 *
 * Not here on purpose:
 *  - Hi-Z update: EEVEE's `eevee_hiz_update` is used directly.
 *  - Geometry shaders: generated per material by EEVEE's codegen.
 *
 * Shaders that need a surface normal pull in `eevee_gbuffer_data` and decode
 * it with `eevee_gbuffer_read_lib.glsl`. That info owns sampler slots 16-18;
 * everything declared here stays below that.
 */

#ifdef GPU_SHADER
#  pragma once
#  include "gpu_shader_compat.hh"

#  include "draw_view_infos.hh"
#  include "eevee_common_infos.hh" /* eevee_gbuffer_data */
#  include "eevee_geom_infos.hh" /* eevee_surf_iface */
#  include "eevee_sampling_infos.hh"
#  include "eevee_uniform_infos.hh"
#  include "eevee_velocity_infos.hh" /* eevee_velocity_camera */
#  include "gpu_shader_fullscreen_infos.hh"

#  include "eevee_game_shader_shared.hh"
#endif

#ifdef GLSL_CPP_STUBS
/* Per-variant defines, so the shader sources also parse as C++. */
#  define DOF_STAGE 0
#  define SMAA_STAGE 1
#  define SMAA_GLSL_3
#  define SMAA_PRESET_HIGH
#  define SMAA_RT_METRICS smaa_rt_metrics
#  define SMAA_LUMA_WEIGHT float4(0.2126f, 0.7152f, 0.0722f, 0.0f)
#endif

#include "draw_defines.hh"
#include "eevee_defines.hh" /* HIZ_MIP_COUNT */
#include "gpu_shader_create_info.hh"

/* -------------------------------------------------------------------- */
/** \name Culling
 * \{ */

/* Same interface as `draw_visibility_compute` plus the Hi-Z inputs, so the
 * output bitmask can be consumed by `draw_command_generate` unchanged. */
GPU_SHADER_CREATE_INFO(eevee_game_culling_compute)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(DRW_VISIBILITY_GROUP_SIZE)
DEFINE_VALUE("DRW_VIEW_LEN", STRINGIFY(DRW_VIEW_MAX))
STORAGE_BUF(0, read, ObjectBounds, bounds_buf[])
STORAGE_BUF(1, read_write, uint, visibility_buf[])
SAMPLER(0, sampler2D, hiz_tx)
PUSH_CONSTANT(int, resource_len)
PUSH_CONSTANT(bool, use_occlusion)
PUSH_CONSTANT(float4x4, hiz_persmat)
PUSH_CONSTANT(float2, hiz_uv_scale)
COMPUTE_SOURCE("eevee_game_culling_comp.glsl")
ADDITIONAL_INFO(draw_view)
ADDITIONAL_INFO(draw_view_culling)
GPU_SHADER_CREATE_END()

/** \} */

/* -------------------------------------------------------------------- */
/** \name Lights
 * \{ */

/* Game light list and shadow faces, read by `eevee_game_light_lib.glsl`.
 * The slots are those EEVEE's `eevee_light_data` and `eevee_shadow_data`
 * reserve: the forward surface shaders get their material resources
 * allocated around EEVEE's forward interface, these slots are free there. */
GPU_SHADER_CREATE_INFO(eevee_game_light_data)
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
UNIFORM_BUF(SPHERE_PROBE_BUF_SLOT, GameLightingData, game_lighting_buf)
STORAGE_BUF(LIGHT_BUF_SLOT, read, GameLightData, light_buf[])
STORAGE_BUF(LIGHT_ZBIN_BUF_SLOT, read, uint, light_tile_mask_buf[])
STORAGE_BUF(LIGHT_TILE_BUF_SLOT, read, GameShadowTileData, shadow_tile_buf[])
SAMPLER(SHADOW_TILEMAPS_TEX_SLOT, sampler2DShadow, shadow_static_atlas)
SAMPLER(SHADOW_ATLAS_TEX_SLOT, sampler2DShadow, shadow_dynamic_atlas)
/* World and sphere probe lighting: GGX pre-filtered radiance per mip, one cube map per layer,
 * the world's in layer 0; the L1 spherical harmonics of the world diffuse radiance, one float4
 * per channel. The slots of EEVEE's own probe inputs. */
SAMPLER(SPHERE_PROBE_TEX_SLOT, samplerCubeArray, probe_radiance_tx)
STORAGE_BUF(IRRADIANCE_BRICK_BUF_SLOT, read, float4, world_sh_buf[])
GPU_SHADER_CREATE_END()

/* Irradiance grids of the light probes (VolumeProbeModule): EEVEE's atlas, read with EEVEE's
 * `eevee_lightprobe_volume_eval_lib.glsl`. EEVEE's slots, except the brick list, which goes
 * to 5 (GAME_VOLUME_PROBE_BRICK_BUF_SLOT): its own slot holds the world harmonics here. Without
 * EEVEE's IRRADIANCE_GRID_SAMPLING, the random transition between grids, which needs a new
 * random number per sample. */
GPU_SHADER_CREATE_INFO(eevee_game_volume_probe_data)
TYPEDEF_SOURCE("eevee_lightprobe_shared.hh")
UNIFORM_BUF(IRRADIANCE_GRID_BUF_SLOT, VolumeProbeData, grids_infos_buf[IRRADIANCE_GRID_MAX])
STORAGE_BUF(5, read, uint, bricks_infos_buf[])
SAMPLER(VOLUME_PROBE_TEX_SLOT, sampler3D, irradiance_atlas_tx)
GPU_SHADER_CREATE_END()

/* Sphere probes (SphereProbeModule): their placement and the harmonics of their captures (4
 * float4 per radiance layer, see `eevee_game_world_sh_comp.glsl`), for the normalization of the
 * reflections. Their radiance is in the array of eevee_game_light_data. EEVEE's planar probe
 * buffer slot and its light culling storage slot, unused here. */
GPU_SHADER_CREATE_INFO(eevee_game_sphere_probe_data)
DEFINE("GAME_SPHERE_PROBES")
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
UNIFORM_BUF(PLANAR_PROBE_BUF_SLOT, GameSphereProbeData, sphere_probe_buf[GAME_SPHERE_PROBE_MAX])
STORAGE_BUF(LIGHT_CULL_BUF_SLOT, read, float4, sphere_probe_sh_buf[])
GPU_SHADER_CREATE_END()

/* Dynamic global illumination (DDGIModule): the placement of the probes. A uniform buffer slot
 * neither the draw manager nor EEVEE's surface interface uses. */
GPU_SHADER_CREATE_INFO(eevee_game_ddgi_uniform)
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
UNIFORM_BUF(8, GameDDGIData, ddgi_buf)
GPU_SHADER_CREATE_END()

/* The probe maps, for the sampling of `eevee_game_ddgi_lib.glsl`: EEVEE's planar probe depth
 * slot, which no game shader uses. The material textures of the forward surfaces are moved off
 * it (see ShaderModule). */
GPU_SHADER_CREATE_INFO(eevee_game_ddgi_data)
DEFINE("GAME_DDGI")
SAMPLER(PLANAR_PROBE_DEPTH_TEX_SLOT, sampler2D, ddgi_atlas_tx)
ADDITIONAL_INFO(eevee_game_ddgi_uniform)
GPU_SHADER_CREATE_END()

/* Patch radiosity (RadiosityModule), for `eevee_game_gi_radiosity_lib.glsl`: the probe volume
 * (brick atlas and coarse grid of the three channels stacked along Z) in EEVEE's object id slot,
 * the static data (header, bricks, patch hash) and the patch irradiance in EEVEE's cryptomatte
 * storage slot and one above the draw manager's. None is used by the game passes, the material
 * textures of the forward surfaces are moved off the sampler slot (see ShaderModule). */
GPU_SHADER_CREATE_INFO(eevee_game_radiosity_data)
DEFINE("GAME_RADIOSITY")
SAMPLER(12, sampler3D, gi_volume_tx)
STORAGE_BUF(12, read, uint, gi_data_buf[])
STORAGE_BUF(7, read, uint, gi_patch_buf[])
GPU_SHADER_CREATE_END()

/* The voxelized scene, for `eevee_game_voxel_trace_lib.glsl`. */
GPU_SHADER_CREATE_INFO(eevee_game_voxel_data)
SAMPLER(0, usampler3D, voxel_faces_tx)
SAMPLER(1, usampler3D, voxel_radiance_tx)
SAMPLER(2, usampler3D, voxel_block_tx)
ADDITIONAL_INFO(eevee_game_ddgi_uniform)
GPU_SHADER_CREATE_END()

/* One thread per (screen tile, word of 32 lights): tests the bounding
 * sphere of each light against the tile frustum, clipped to the farthest
 * opaque depth of the tile. */
GPU_SHADER_CREATE_INFO(eevee_game_light_cull)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(64)
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
UNIFORM_BUF(0, GameLightingData, game_lighting_buf)
STORAGE_BUF(0, read, GameLightData, light_buf[])
STORAGE_BUF(1, write, uint, light_tile_mask_out_buf[])
/* Conventional depth, the pyramid keeps the farthest value. */
SAMPLER(0, sampler2D, hiz_tx)
COMPUTE_SOURCE("eevee_game_light_cull_comp.glsl")
ADDITIONAL_INFO(draw_view)
GPU_SHADER_CREATE_END()

/** \} */

/* -------------------------------------------------------------------- */
/** \name Forward surfaces
 * \{ */

/* Replaces `eevee_surf_forward` in the forward materials (blended render
 * method): EEVEE's generated node tree, lit by the game light loop. The
 * swap is done by ShaderModule::material_shader_get() after EEVEE's codegen
 * amended the create info. One output, premultiplied: radiance and
 * 1 - average transmittance. */
GPU_SHADER_CREATE_INFO(eevee_game_surf_forward)
DEFINE("MAT_FORWARD")
EARLY_FRAGMENT_TEST(true)
FRAGMENT_OUT(0, float4, out_radiance)
FRAGMENT_SOURCE("eevee_game_surf_forward_frag.glsl")
/* Integrated fog grid from the camera: in-scatter and transmittance (RGB).
 * The slots of EEVEE's own forward volume inputs. */
SAMPLER(VOLUME_SCATTERING_TEX_SLOT, sampler3D, volume_tx)
SAMPLER(VOLUME_TRANSMITTANCE_TEX_SLOT, sampler3D, volume_transmittance_tx)
/* Opaque radiance of this frame, for the screen-space reflections. A slot EEVEE only uses for
 * ray tracing, never by the generated forward shaders. */
SAMPLER(PLANAR_PROBE_RADIANCE_TEX_SLOT, sampler2D, scene_color_tx)
ADDITIONAL_INFO(eevee_game_light_data)
ADDITIONAL_INFO(eevee_game_volume_probe_data)
ADDITIONAL_INFO(eevee_game_sphere_probe_data)
ADDITIONAL_INFO(eevee_game_ddgi_data)
ADDITIONAL_INFO(eevee_game_radiosity_data)
ADDITIONAL_INFO(eevee_global_ubo)
ADDITIONAL_INFO(eevee_utility_texture)
ADDITIONAL_INFO(eevee_sampling_data)
ADDITIONAL_INFO(eevee_hiz_data)
ADDITIONAL_INFO(draw_view_culling)
GPU_SHADER_CREATE_END()

/** \} */

/* -------------------------------------------------------------------- */
/** \name Deferred lighting
 * \{ */

/* Full-screen pass, additive over the emission already in combined_tx. */
GPU_SHADER_CREATE_INFO(eevee_game_deferred_light)
DO_STATIC_COMPILATION()
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
/* Mip 0 = opaque depth, conventional range. */
SAMPLER(0, sampler2D, hiz_tx)
SAMPLER(1, sampler2D, ao_tx)
/* SSGI and SSR are half resolution, upsampled here with the depth of mip 1 of hiz_tx. */
SAMPLER(2, sampler2D, ssgi_tx)
SAMPLER(3, sampler2D, shadow_mask_tx)
/* Above the light data slots (4, 5, 7). */
SAMPLER(8, sampler2D, ssr_tx)
/* The shadow atlases without the compare, for the soft shadows of the local lights. */
DEFINE("GAME_SHADOW_SOFT")
SAMPLER(9, sampler2DDepth, shadow_static_atlas_depth)
SAMPLER(10, sampler2DDepth, shadow_dynamic_atlas_depth)
/* EVSM moments of the atlases (half resolution, mips): the variance soft filter. */
SAMPLER(11, sampler2D, shadow_static_moments_tx)
SAMPLER(13, sampler2D, shadow_dynamic_moments_tx)
/* The local lights' soft shadows (eevee_game_local_shadow_compute), one layer per shadowed local
 * light of the tile, GameLightingData::local_shadow_layers of them. */
SAMPLER(15, sampler2DArray, local_shadow_tx)
PUSH_CONSTANT(int, use_ao)
PUSH_CONSTANT(int, use_ssgi)
PUSH_CONSTANT(int, use_ssr)
FRAGMENT_OUT(0, float4, out_radiance)
FRAGMENT_SOURCE("eevee_game_deferred_light_frag.glsl")
ADDITIONAL_INFO(eevee_game_light_data)
ADDITIONAL_INFO(eevee_game_volume_probe_data)
ADDITIONAL_INFO(eevee_game_sphere_probe_data)
ADDITIONAL_INFO(eevee_game_ddgi_data)
ADDITIONAL_INFO(eevee_game_radiosity_data)
ADDITIONAL_INFO(eevee_gbuffer_data)
ADDITIONAL_INFO(draw_view)
ADDITIONAL_INFO(gpu_fullscreen)
GPU_SHADER_CREATE_END()

/* Soft shadows of the local lights ahead of the deferred lighting, the penumbra ray traced: the
 * deferred pass's inputs of these (same slots), and the layers it reads. */
GPU_SHADER_CREATE_INFO(eevee_game_local_shadow_compute)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
SAMPLER(0, sampler2D, hiz_tx)
DEFINE("GAME_SHADOW_SOFT")
SAMPLER(9, sampler2DDepth, shadow_static_atlas_depth)
SAMPLER(10, sampler2DDepth, shadow_dynamic_atlas_depth)
SAMPLER(11, sampler2D, shadow_static_moments_tx)
SAMPLER(13, sampler2D, shadow_dynamic_moments_tx)
/* The BVH of the ray traced soft shadows, in slots the light data does not take. */
STORAGE_BUF(6, read, float4, bvh_node_buf[])
STORAGE_BUF(8, read, float4, bvh_tri_buf[])
STORAGE_BUF(9, read, float4, bvh_instance_buf[])
STORAGE_BUF(10, read, float4, bvh_deform_node_buf[])
STORAGE_BUF(11, read, float4, bvh_deform_tri_buf[])
IMAGE(0, UNORM_8, write, image2DArray, local_shadow_img)
COMPUTE_SOURCE("eevee_game_local_shadow_comp.glsl")
ADDITIONAL_INFO(eevee_game_light_data)
ADDITIONAL_INFO(eevee_gbuffer_data)
ADDITIONAL_INFO(draw_view)
GPU_SHADER_CREATE_END()

/* Cross bilateral filter of the local soft shadow layers. */
GPU_SHADER_CREATE_INFO(eevee_game_local_shadow_denoise_compute)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
UNIFORM_BUF(0, GameLightingData, game_lighting_buf)
STORAGE_BUF(0, read, GameLightData, light_buf[])
STORAGE_BUF(1, read, uint, light_tile_mask_buf[])
/* The filter of each light, in its shadow tiles. */
STORAGE_BUF(2, read, GameShadowTileData, shadow_tile_buf[])
SAMPLER(0, sampler2D, hiz_tx)
SAMPLER(1, sampler2DArray, local_shadow_raw_tx)
IMAGE(0, UNORM_8, write, image2DArray, local_shadow_img)
COMPUTE_SOURCE("eevee_game_local_shadow_denoise_comp.glsl")
ADDITIONAL_INFO(draw_view)
GPU_SHADER_CREATE_END()

/** \} */

/* -------------------------------------------------------------------- */
/** \name Shadow
 * \{ */

/* PCF 3x3 sun shadow mask. Reads depth + G-Buffer normal, writes one factor
 * per pixel. The atlas holds reversed depth (1 = near the light). */
/* The static meshes' BVH of the ray traced shadows (see eevee_game_shadow_bvh_lib.glsl). */
GPU_SHADER_CREATE_INFO(eevee_game_shadow_bvh_data)
STORAGE_BUF(0, read, float4, bvh_node_buf[])
STORAGE_BUF(1, read, float4, bvh_tri_buf[])
STORAGE_BUF(2, read, float4, bvh_instance_buf[])
STORAGE_BUF(3, read, float4, bvh_deform_node_buf[])
STORAGE_BUF(4, read, float4, bvh_deform_tri_buf[])
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_game_shadow_pcf_compute)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
TYPEDEF_SOURCE("eevee_game_shader_shared.hh") /* SHADOW_CASCADE_BLEND */
SAMPLER(0, sampler2DDepth, depth_tx)
SAMPLER(1, sampler2DShadow, shadow_atlas)
/* The same atlas without the compare: the depths of the PCSS blocker search. */
SAMPLER(2, sampler2DDepth, shadow_atlas_depth)
/* EVSM moments of the cascades, with mips: the variance soft filter. */
SAMPLER(3, sampler2D, cascade_moments_tx)
ADDITIONAL_INFO(eevee_gbuffer_data)
IMAGE(0, SFLOAT_16_16, write, image2D, shadow_mask_img)
PUSH_CONSTANT(float4x4, viewprojinv)
PUSH_CONSTANT(float4x4, viewprojmat)
PUSH_CONSTANT(float4x4, cascade_viewproj_0)
PUSH_CONSTANT(float4x4, cascade_viewproj_1)
PUSH_CONSTANT(float4x4, cascade_viewproj_2)
PUSH_CONSTANT(float4x4, cascade_viewproj_3)
PUSH_CONSTANT(float4, cascade_splits)
/* World size of a shadow map texel, per cascade. */
PUSH_CONSTANT(float4, cascade_texel_size)
PUSH_CONSTANT(float, shadow_bias)
PUSH_CONSTANT(float, pcf_offset_scale)
PUSH_CONSTANT(int, shadow_map_res)
/* Soft shadows: on/off, tangent of the sun's angular radius times the softness. */
PUSH_CONSTANT(int, soft_shadows)
PUSH_CONSTANT(float, sun_tan_radius)
/* Contact shadows: ray length (0 = off) and thickness, world units. */
PUSH_CONSTANT(float, contact_distance)
PUSH_CONSTANT(float, contact_thickness)
/* Rotates the sample disks every frame under a temporal resolve, else 0. */
PUSH_CONSTANT(int, noise_frame)
/* Fixed filter half width in taps (1 = 3x3 ... 4 = 9x9); soft filter tap counts. */
PUSH_CONSTANT(int, pcf_kernel)
PUSH_CONSTANT(int, pcss_blocker_taps)
PUSH_CONSTANT(int, pcss_filter_taps)
/* Soft filter: 0 sampled (compares on a disk), 1 variance (EVSM moments, see shadow moments). */
PUSH_CONSTANT(int, soft_filter_variance)
PUSH_CONSTANT(float, evsm_exponent)
/* Ray traced soft shadows: rays per penumbra pixel (0 = off) against the static BVH. */
ADDITIONAL_INFO(eevee_game_shadow_bvh_data)
PUSH_CONSTANT(int, rt_ray_count)
PUSH_CONSTANT(int, rt_instance_count)
COMPUTE_SOURCE("eevee_game_shadow_pcf_comp.glsl")
GPU_SHADER_CREATE_END()

/* EVSM moments of the sun cascades (bottom row of the static atlas). */
GPU_SHADER_CREATE_INFO(eevee_game_shadow_moments_compute)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
SAMPLER(0, sampler2DDepth, atlas_depth_tx)
IMAGE(0, SFLOAT_32_32, write, image2D, moments_img)
PUSH_CONSTANT(float, evsm_exponent)
COMPUTE_SOURCE("eevee_game_shadow_moments_comp.glsl")
GPU_SHADER_CREATE_END()

/* GPU refit of the deforming meshes' BVHs (eevee_game_shadow_bvh.hh): triangles, then nodes. */
GPU_SHADER_CREATE_INFO(eevee_game_shadow_bvh_refit_tris)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(64)
STORAGE_BUF(0, read, float4, refit_pos_buf[])
STORAGE_BUF(1, read, uint4, refit_index_buf[])
STORAGE_BUF(2, write, float4, refit_tri_buf[])
PUSH_CONSTANT(int, tri_total)
COMPUTE_SOURCE("eevee_game_shadow_bvh_refit_tris_comp.glsl")
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_game_shadow_bvh_refit_copy)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(64)
STORAGE_BUF(0, read, float4, copy_src_buf[])
STORAGE_BUF(1, write, float4, refit_pos_buf[])
STORAGE_BUF(2, read, int, refit_corner_buf[])
PUSH_CONSTANT(int2, copy_range)
COMPUTE_SOURCE("eevee_game_shadow_bvh_refit_copy_comp.glsl")
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_game_shadow_bvh_refit_nodes)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(64)
STORAGE_BUF(0, read, uint4, refit_level_buf[])
STORAGE_BUF(1, read, float4, refit_tri_buf[])
STORAGE_BUF(2, read_write, float4, refit_node_buf[])
PUSH_CONSTANT(int2, level_range)
COMPUTE_SOURCE("eevee_game_shadow_bvh_refit_nodes_comp.glsl")
GPU_SHADER_CREATE_END()

/* EVSM moments of the local lights' faces in one atlas, half resolution. */
GPU_SHADER_CREATE_INFO(eevee_game_shadow_local_moments_compute)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
SAMPLER(0, sampler2DDepth, atlas_depth_tx)
STORAGE_BUF(0, read, GameShadowTileData, shadow_tile_buf[])
IMAGE(0, SFLOAT_32_32, write, image2D, moments_img)
PUSH_CONSTANT(int, atlas_id)
PUSH_CONSTANT(float, evsm_exponent)
COMPUTE_SOURCE("eevee_game_shadow_local_moments_comp.glsl")
GPU_SHADER_CREATE_END()

/* 5x5 cross bilateral filter of the soft sun shadow mask (shadow, view depth). */
GPU_SHADER_CREATE_INFO(eevee_game_shadow_denoise_compute)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
SAMPLER(0, sampler2D, shadow_raw_tx)
IMAGE(0, SFLOAT_16, write, image2D, shadow_mask_img)
/* 0: copy (fixed PCF, nothing to denoise). */
PUSH_CONSTANT(int, use_filter)
COMPUTE_SOURCE("eevee_game_shadow_denoise_comp.glsl")
GPU_SHADER_CREATE_END()

/** \} */

/* -------------------------------------------------------------------- */
/** \name GTAO
 * \{ */

/* Horizon search at half resolution. */
GPU_SHADER_CREATE_INFO(eevee_game_gtao_main)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
SAMPLER(0, sampler2DDepth, depth_tx)
SAMPLER(1, sampler2D, hiz_tx)
ADDITIONAL_INFO(eevee_gbuffer_data)
IMAGE(0, UNORM_8, write, image2D, out_ao_img)
PUSH_CONSTANT(float, gtao_radius)
PUSH_CONSTANT(float, gtao_falloff)
PUSH_CONSTANT(float, gtao_intensity)
PUSH_CONSTANT(int, gtao_quality_steps)
PUSH_CONSTANT(float4x4, viewprojinv)
PUSH_CONSTANT(float2, z_planes)
PUSH_CONSTANT(float2, screen_res)
PUSH_CONSTANT(float2, hiz_uv_scale)
/* Pixels covered by one world unit at a view distance of 1. */
PUSH_CONSTANT(float, pixel_scale)
COMPUTE_SOURCE("eevee_game_gtao_main_comp.glsl")
GPU_SHADER_CREATE_END()

/* Joint bilateral half to full resolution upscale. */
GPU_SHADER_CREATE_INFO(eevee_game_gtao_upsample)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
SAMPLER(0, sampler2D, ao_lowres_tx)
SAMPLER(1, sampler2DDepth, depth_tx)
IMAGE(0, UNORM_8, write, image2D, out_ao_final_img)
PUSH_CONSTANT(float2, z_planes)
PUSH_CONSTANT(float2, screen_res)
COMPUTE_SOURCE("eevee_game_gtao_upsample_comp.glsl")
GPU_SHADER_CREATE_END()

/** \} */

/* -------------------------------------------------------------------- */
/** \name SSGI
 * \{ */

/* Hi-Z accelerated hemisphere ray march at half resolution. */
GPU_SHADER_CREATE_INFO(eevee_game_ssgi_main)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
SAMPLER(0, sampler2D, scene_color_tx)
SAMPLER(1, sampler2DDepth, depth_tx)
SAMPLER(2, sampler2D, hiz_tx)
ADDITIONAL_INFO(eevee_gbuffer_data)
IMAGE(0, SFLOAT_16_16_16_16, write, image2D, out_ssgi_img)
PUSH_CONSTANT(float, ssgi_intensity)
PUSH_CONSTANT(float, ssgi_radius)
PUSH_CONSTANT(float, ssgi_color_saturation)
PUSH_CONSTANT(int, ssgi_quality_steps)
PUSH_CONSTANT(int, ssgi_ray_count)
/* Rotates the noise: the temporal pass averages successive frames. */
PUSH_CONSTANT(int, ssgi_frame)
PUSH_CONSTANT(float4x4, viewprojinv)
PUSH_CONSTANT(float4x4, viewproj)
/* Of the frame scene_color_tx was rendered with. */
PUSH_CONSTANT(float4x4, viewproj_prev)
PUSH_CONSTANT(float2, z_planes)
PUSH_CONSTANT(float2, screen_res)
PUSH_CONSTANT(float2, hiz_uv_scale)
COMPUTE_SOURCE("eevee_game_ssgi_main_comp.glsl")
GPU_SHADER_CREATE_END()

/* Screen-space reflection of the first GGX reflection closure, half resolution. Upsampled by
 * the lighting pass. */
GPU_SHADER_CREATE_INFO(eevee_game_ssr_trace)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
SAMPLER(0, sampler2D, scene_color_tx)
SAMPLER(1, sampler2DDepth, depth_tx)
SAMPLER(2, sampler2D, hiz_tx)
ADDITIONAL_INFO(eevee_gbuffer_data)
IMAGE(0, SFLOAT_16_16_16_16, write, image2D, out_ssr_img)
PUSH_CONSTANT(float, ssr_max_roughness)
PUSH_CONSTANT(float, ssr_thickness)
PUSH_CONSTANT(int, ssr_max_steps)
PUSH_CONSTANT(float4x4, viewprojinv)
PUSH_CONSTANT(float4x4, viewproj)
/* Of the frame scene_color_tx was rendered with. */
PUSH_CONSTANT(float4x4, viewproj_prev)
PUSH_CONSTANT(float3, camera_pos)
PUSH_CONSTANT(float2, z_planes)
PUSH_CONSTANT(float2, screen_res)
PUSH_CONSTANT(float2, hiz_uv_scale)
COMPUTE_SOURCE("eevee_game_ssr_trace_comp.glsl")
GPU_SHADER_CREATE_END()

/* Joint bilateral 3x3 blur at half resolution. */
GPU_SHADER_CREATE_INFO(eevee_game_ssgi_blur)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
SAMPLER(0, sampler2D, ssgi_lowres_tx)
/* Mip 1: depth of the half resolution texels. */
SAMPLER(1, sampler2D, hiz_tx)
IMAGE(0, SFLOAT_16_16_16_16, write, image2D, out_ssgi_img)
PUSH_CONSTANT(float2, z_planes)
COMPUTE_SOURCE("eevee_game_ssgi_blur_comp.glsl")
GPU_SHADER_CREATE_END()

/* Temporal accumulation of the filtered bounce at half resolution. */
GPU_SHADER_CREATE_INFO(eevee_game_ssgi_temporal)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
SAMPLER(0, sampler2D, ssgi_cur_tx)
SAMPLER(1, sampler2D, history_tx)
/* Linear depth and frame count of the history. */
SAMPLER(2, sampler2D, history_meta_tx)
/* Mip 1: depth of the half resolution texels. */
SAMPLER(3, sampler2D, hiz_tx)
IMAGE(0, SFLOAT_16_16_16_16, write, image2D, out_ssgi_img)
IMAGE(1, SFLOAT_16_16_16_16, write, image2D, out_history_img)
IMAGE(2, SFLOAT_16_16, write, image2D, out_meta_img)
PUSH_CONSTANT(float4x4, viewprojinv)
/* Of the frame the history was made with. */
PUSH_CONSTANT(float4x4, viewproj_prev)
PUSH_CONSTANT(float2, z_planes)
PUSH_CONSTANT(int, use_history)
PUSH_CONSTANT(float, max_count)
/* Spread of the neighbourhood the history is clamped to, in standard deviations; 0 = off. */
PUSH_CONSTANT(float, clamp_sigma)
COMPUTE_SOURCE("eevee_game_ssgi_temporal_comp.glsl")
GPU_SHADER_CREATE_END()

/** \} */

/* -------------------------------------------------------------------- */
/** \name Bloom
 * \{ */

/* Legacy EEVEE bloom. The first dispatch (is_blit) filters the scene color to half resolution
 * and applies the brightness curve and clamp, the others are 4 tap box downsamples. */
GPU_SHADER_CREATE_INFO(eevee_game_bloom_downsample)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
SAMPLER(0, sampler2D, in_color_tx)
IMAGE(0, SFLOAT_16_16_16_16, write, image2D, out_color_img)
PUSH_CONSTANT(float4, curve_threshold)
PUSH_CONSTANT(float, clamp_intensity)
PUSH_CONSTANT(bool, is_blit)
COMPUTE_SOURCE("eevee_game_bloom_downsample_comp.glsl")
GPU_SHADER_CREATE_END()

/* 9 tap tent upsample of the coarser level, added to the finer one in place. */
GPU_SHADER_CREATE_INFO(eevee_game_bloom_upsample)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
SAMPLER(0, sampler2D, in_blur_tx)
IMAGE(0, SFLOAT_16_16_16_16, read_write, image2D, out_color_img)
PUSH_CONSTANT(float, sample_scale)
COMPUTE_SOURCE("eevee_game_bloom_upsample_comp.glsl")
GPU_SHADER_CREATE_END()

/* combined_img += tent(bloom_tx) * bloom_color, in place. */
GPU_SHADER_CREATE_INFO(eevee_game_bloom_composite)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
SAMPLER(0, sampler2D, bloom_tx)
IMAGE(0, SFLOAT_16_16_16_16, read_write, image2D, combined_img)
PUSH_CONSTANT(float3, bloom_color)
PUSH_CONSTANT(float, sample_scale)
COMPUTE_SOURCE("eevee_game_bloom_composite_comp.glsl")
GPU_SHADER_CREATE_END()

/** \} */

/* -------------------------------------------------------------------- */
/** \name Depth of Field
 *
 * One source file, one variant per DOF_STAGE (see eevee_game_dof_comp.glsl).
 * \{ */

GPU_SHADER_CREATE_INFO(eevee_game_dof_common)
LOCAL_GROUP_SIZE(8, 8)
PUSH_CONSTANT(float4, focus_params)
PUSH_CONSTANT(float2, z_planes)
COMPUTE_SOURCE("eevee_game_dof_comp.glsl")
GPU_SHADER_CREATE_END()

/* Half resolution color and CoC. */
GPU_SHADER_CREATE_INFO(eevee_game_dof_setup)
DO_STATIC_COMPILATION()
DEFINE_VALUE("DOF_STAGE", "0")
SAMPLER(0, sampler2D, in_color_tx)
SAMPLER(1, sampler2DDepth, depth_tx)
IMAGE(0, SFLOAT_16_16_16_16, write, image2D, out_setup_img)
ADDITIONAL_INFO(eevee_game_dof_common)
GPU_SHADER_CREATE_END()

/* Largest foreground and background CoC per tile. */
GPU_SHADER_CREATE_INFO(eevee_game_dof_tiles)
DO_STATIC_COMPILATION()
DEFINE_VALUE("DOF_STAGE", "1")
SAMPLER(0, sampler2D, setup_tx)
IMAGE(0, SFLOAT_16_16, write, image2D, out_tiles_img)
ADDITIONAL_INFO(eevee_game_dof_common)
GPU_SHADER_CREATE_END()

/* Foreground CoC reaching each tile. */
GPU_SHADER_CREATE_INFO(eevee_game_dof_dilate)
DO_STATIC_COMPILATION()
DEFINE_VALUE("DOF_STAGE", "2")
SAMPLER(0, sampler2D, tiles_tx)
IMAGE(0, SFLOAT_16_16, write, image2D, out_tiles_img)
ADDITIONAL_INFO(eevee_game_dof_common)
GPU_SHADER_CREATE_END()

/* Bokeh gather of the background and foreground layers. */
GPU_SHADER_CREATE_INFO(eevee_game_dof_gather)
DO_STATIC_COMPILATION()
DEFINE_VALUE("DOF_STAGE", "3")
SAMPLER(0, sampler2D, setup_tx)
SAMPLER(1, sampler2D, tiles_tx)
STORAGE_BUF(0, read, float2, dof_shape_buf[])
PUSH_CONSTANT(float, noise_offset)
IMAGE(0, SFLOAT_16_16_16_16, write, image2D, out_background_img)
IMAGE(1, SFLOAT_16_16_16_16, write, image2D, out_foreground_img)
ADDITIONAL_INFO(eevee_game_dof_common)
GPU_SHADER_CREATE_END()

/* 3x3 filter of both layers. */
GPU_SHADER_CREATE_INFO(eevee_game_dof_filter)
DO_STATIC_COMPILATION()
DEFINE_VALUE("DOF_STAGE", "4")
SAMPLER(0, sampler2D, background_tx)
SAMPLER(1, sampler2D, foreground_tx)
IMAGE(0, SFLOAT_16_16_16_16, write, image2D, out_background_img)
IMAGE(1, SFLOAT_16_16_16_16, write, image2D, out_foreground_img)
ADDITIONAL_INFO(eevee_game_dof_common)
GPU_SHADER_CREATE_END()

/* Full resolution composite. */
GPU_SHADER_CREATE_INFO(eevee_game_dof_resolve)
DO_STATIC_COMPILATION()
DEFINE_VALUE("DOF_STAGE", "5")
SAMPLER(0, sampler2D, in_color_tx)
SAMPLER(1, sampler2DDepth, depth_tx)
SAMPLER(2, sampler2D, background_tx)
SAMPLER(3, sampler2D, foreground_tx)
IMAGE(0, SFLOAT_16_16_16_16, write, image2D, out_final_img)
ADDITIONAL_INFO(eevee_game_dof_common)
GPU_SHADER_CREATE_END()

/** \} */

/* -------------------------------------------------------------------- */
/** \name Volumetrics
 * \{ */

/* Froxel light injection. */
GPU_SHADER_CREATE_INFO(eevee_game_volume_scatter)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
IMAGE(0, SFLOAT_16_16_16_16, write, image3D, out_grid_img)
/* Extinction per channel: colored absorption tints what is behind. */
IMAGE(1, UFLOAT_11_11_10, write, image3D, out_extinction_img)
STORAGE_BUF(0, read, VolumeBoxData, volume_box_buf[])
PUSH_CONSTANT(int, volume_box_count)
/* Properties summed by the voxelized volume shaders (EEVEE's grids). Slots
 * around the light data ones. */
PUSH_CONSTANT(int, use_voxels)
/* Half size of a froxel per unit of view depth: 1 / (grid * projection). */
PUSH_CONSTANT(float2, froxel_half_tan)
SAMPLER(0, sampler3D, prop_scattering_tx)
SAMPLER(1, sampler3D, prop_extinction_tx)
SAMPLER(2, sampler3D, prop_emission_tx)
SAMPLER(3, sampler3D, prop_phase_tx)
SAMPLER(6, sampler3D, prop_phase_weight_tx)
/* Lights by screen tile and their shadows, as the surfaces. */
ADDITIONAL_INFO(eevee_game_light_data)
PUSH_CONSTANT(int, tile_size)
PUSH_CONSTANT(int, samples_z)
PUSH_CONSTANT(float4x4, viewmat)
PUSH_CONSTANT(float4x4, viewprojinv)
PUSH_CONSTANT(float, z_near)
PUSH_CONSTANT(float, z_far)
PUSH_CONSTANT(float2, screen_res)
/* Temporal accumulation: sub froxel jitter (NDC xy, depth noise offset) and
 * last frame's grids with its unjittered camera. 0 opacity: no history. */
PUSH_CONSTANT(float3, jitter)
PUSH_CONSTANT(float, history_opacity)
PUSH_CONSTANT(float4x4, history_viewmat)
PUSH_CONSTANT(float4x4, history_viewproj)
PUSH_CONSTANT(float, history_z_near)
PUSH_CONSTANT(float, history_z_far)
SAMPLER(8, sampler3D, scatter_history_tx)
SAMPLER(9, sampler3D, extinction_history_tx)
COMPUTE_SOURCE("eevee_game_volume_scatter_comp.glsl")
GPU_SHADER_CREATE_END()

/* Front to back Beer-Lambert accumulation along Z. */
GPU_SHADER_CREATE_INFO(eevee_game_volume_integrate)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
SAMPLER(0, sampler3D, in_grid_tx)
SAMPLER(1, sampler3D, in_extinction_tx)
IMAGE(0, SFLOAT_16_16_16_16, write, image3D, out_integrated_img)
IMAGE(1, UFLOAT_11_11_10, write, image3D, out_transmittance_img)
PUSH_CONSTANT(float, z_near)
PUSH_CONSTANT(float, z_far)
PUSH_CONSTANT(int, samples_z)
COMPUTE_SOURCE("eevee_game_volume_integrate_comp.glsl")
GPU_SHADER_CREATE_END()

/* Froxel to screen composite, in place on the scene color. */
GPU_SHADER_CREATE_INFO(eevee_game_volume_resolve)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
SAMPLER(0, sampler3D, volume_integrated_tx)
SAMPLER(1, sampler2DDepth, depth_tx)
SAMPLER(2, sampler3D, volume_transmittance_tx)
IMAGE(0, SFLOAT_16_16_16_16, read_write, image2D, out_color_img)
PUSH_CONSTANT(float, z_near)
PUSH_CONSTANT(float, z_far)
PUSH_CONSTANT(int, tile_size)
PUSH_CONSTANT(int, samples_z)
PUSH_CONSTANT(float2, screen_res)
COMPUTE_SOURCE("eevee_game_volume_resolve_comp.glsl")
GPU_SHADER_CREATE_END()

/** \} */

/* -------------------------------------------------------------------- */
/** \name Anti-Aliasing
 * \{ */

/* FXAA 3.11, single full-screen pass. */
GPU_SHADER_CREATE_INFO(eevee_game_fxaa)
DO_STATIC_COMPILATION()
SAMPLER(0, sampler2D, color_tx)
PUSH_CONSTANT(float, fxaa_quality_subpix)
PUSH_CONSTANT(float, fxaa_quality_edge_threshold)
PUSH_CONSTANT(float, fxaa_quality_edge_threshold_min)
FRAGMENT_OUT(0, float4, out_color)
FRAGMENT_SOURCE("eevee_game_fxaa_frag.glsl")
ADDITIONAL_INFO(gpu_fullscreen)
GPU_SHADER_CREATE_END()

/* SMAA: one vertex and one fragment source, three variants selected by
 * SMAA_STAGE. Varyings cannot be arrays, hence offset0..2. */
GPU_SHADER_INTERFACE_INFO(eevee_game_smaa_iface)
SMOOTH(float2, uvs)
SMOOTH(float2, pixcoord)
SMOOTH(float4, offset0)
SMOOTH(float4, offset1)
SMOOTH(float4, offset2)
GPU_SHADER_INTERFACE_END()

GPU_SHADER_CREATE_INFO(eevee_game_smaa_common)
DEFINE("SMAA_GLSL_3")
DEFINE("SMAA_PRESET_HIGH")
DEFINE_VALUE("SMAA_RT_METRICS", "smaa_rt_metrics")
DEFINE_VALUE("SMAA_LUMA_WEIGHT", "float4(0.2126f, 0.7152f, 0.0722f, 0.0f)")
VERTEX_OUT(eevee_game_smaa_iface)
/* float4(1/W, 1/H, W, H) */
PUSH_CONSTANT(float4, smaa_rt_metrics)
VERTEX_SOURCE("eevee_game_smaa_vert.glsl")
FRAGMENT_SOURCE("eevee_game_smaa_frag.glsl")
GPU_SHADER_CREATE_END()

/* Stage 0: luma edge detection. */
GPU_SHADER_CREATE_INFO(eevee_game_smaa_edge)
DO_STATIC_COMPILATION()
DEFINE_VALUE("SMAA_STAGE", "0")
SAMPLER(0, sampler2D, color_tx)
FRAGMENT_OUT(0, float2, out_edges)
ADDITIONAL_INFO(eevee_game_smaa_common)
GPU_SHADER_CREATE_END()

/* Stage 1: blending weight calculation. */
GPU_SHADER_CREATE_INFO(eevee_game_smaa_weight)
DO_STATIC_COMPILATION()
DEFINE_VALUE("SMAA_STAGE", "1")
SAMPLER(0, sampler2D, edges_tx)
SAMPLER(1, sampler2D, area_tx)
SAMPLER(2, sampler2D, search_tx)
FRAGMENT_OUT(0, float4, out_weights)
ADDITIONAL_INFO(eevee_game_smaa_common)
GPU_SHADER_CREATE_END()

/* Stage 2: neighbourhood blending. */
GPU_SHADER_CREATE_INFO(eevee_game_smaa_blend)
DO_STATIC_COMPILATION()
DEFINE_VALUE("SMAA_STAGE", "2")
SAMPLER(0, sampler2D, color_tx)
SAMPLER(1, sampler2D, blend_tx)
FRAGMENT_OUT(0, float4, out_color)
ADDITIONAL_INFO(eevee_game_smaa_common)
GPU_SHADER_CREATE_END()

/** \} */

/* -------------------------------------------------------------------- */
/** \name World lighting
 * \{ */

/* Replaces `eevee_surf_world` in the world capture: the world radiance only,
 * none of EEVEE's probe, blur or render pass inputs. */
GPU_SHADER_CREATE_INFO(eevee_game_surf_world)
FRAGMENT_OUT(0, float4, out_background)
FRAGMENT_SOURCE("eevee_game_surf_world_frag.glsl")
ADDITIONAL_INFO(eevee_global_ubo)
ADDITIONAL_INFO(eevee_sampling_data)
ADDITIONAL_INFO(eevee_utility_texture)
GPU_SHADER_CREATE_END()

/* L1 spherical harmonics of the captured radiance, one work group. */
GPU_SHADER_CREATE_INFO(eevee_game_world_sh)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(64)
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
SAMPLER(0, samplerCube, radiance_tx)
STORAGE_BUF(0, write, float4, out_sh_buf[])
/* Index of the first of the three float4 written. */
PUSH_CONSTANT(int, out_offset)
PUSH_CONSTANT(float, sh_lod)
COMPUTE_SOURCE("eevee_game_world_sh_comp.glsl")
GPU_SHADER_CREATE_END()

/* Sun extraction: clamps mip 0 of the capture in place, sums what it removed. One group. */
GPU_SHADER_CREATE_INFO(eevee_game_world_sun)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(256)
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
IMAGE(0, SFLOAT_16_16_16_16, read_write, image2DArray, radiance_img)
STORAGE_BUF(0, write, float4, out_sun_buf[])
PUSH_CONSTANT(float, sun_threshold)
COMPUTE_SOURCE("eevee_game_world_sun_comp.glsl")
GPU_SHADER_CREATE_END()

/* GGX pre-filtering of one mip of the lighting cube map, faces in Z. */
GPU_SHADER_CREATE_INFO(eevee_game_world_prefilter)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8, 1)
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
SAMPLER(0, samplerCube, radiance_tx)
IMAGE(0, SFLOAT_16_16_16_16, write, image2DArray, out_img)
PUSH_CONSTANT(float, roughness)
/* First layer (6 x cube map index) of the radiance array written. */
PUSH_CONSTANT(int, layer_offset)
/* Solid angle of one texel of the source mip 0. */
PUSH_CONSTANT(float, texel_solid_angle)
COMPUTE_SOURCE("eevee_game_world_prefilter_comp.glsl")
GPU_SHADER_CREATE_END()

/* Lighting of one face of a sphere probe capture, from the prepass depth and G-Buffer drawn in
 * the corner of the frame's buffers. */
GPU_SHADER_CREATE_INFO(eevee_game_sphere_capture_light)
DO_STATIC_COMPILATION()
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
/* Reversed depth of the prepass. */
SAMPLER(0, sampler2D, depth_tx)
/* Emission written by the G-Buffer pass. */
SAMPLER(1, sampler2D, emission_tx)
/* Third row of the camera view matrix: selects the sun cascades. */
PUSH_CONSTANT(float4, main_view_z)
FRAGMENT_OUT(0, float4, out_radiance)
FRAGMENT_SOURCE("eevee_game_sphere_capture_frag.glsl")
ADDITIONAL_INFO(eevee_game_light_data)
ADDITIONAL_INFO(eevee_game_volume_probe_data)
ADDITIONAL_INFO(eevee_game_ddgi_data)
ADDITIONAL_INFO(eevee_game_radiosity_data)
ADDITIONAL_INFO(eevee_gbuffer_data)
ADDITIONAL_INFO(draw_view)
ADDITIONAL_INFO(gpu_fullscreen)
GPU_SHADER_CREATE_END()

/* The world harmonics written into the world brick of the irradiance atlas, in EEVEE's
 * layout. One brick, one work group. */
GPU_SHADER_CREATE_INFO(eevee_game_volume_probe_world)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(IRRADIANCE_GRID_BRICK_SIZE, IRRADIANCE_GRID_BRICK_SIZE, IRRADIANCE_GRID_BRICK_SIZE)
STORAGE_BUF(0, read, float4, world_sh_buf[])
IMAGE(0, VOLUME_PROBE_FORMAT, write, image3D, irradiance_atlas_img)
PUSH_CONSTANT(int2, brick_atlas_coord)
COMPUTE_SOURCE("eevee_game_volume_probe_world_comp.glsl")
GPU_SHADER_CREATE_END()

/** \} */

/* -------------------------------------------------------------------- */
/** \name Camera motion
 * \{ */

/* Motion of the pixels the velocity prepass did not write (static geometry
 * and background), from depth and the previous / current cameras. */
GPU_SHADER_CREATE_INFO(eevee_game_velocity_resolve)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
SAMPLER(0, sampler2DDepth, depth_tx)
IMAGE(0, SFLOAT_16_16, read_write, image2D, vector_img)
COMPUTE_SOURCE("eevee_game_velocity_resolve_comp.glsl")
ADDITIONAL_INFO(eevee_velocity_camera)
ADDITIONAL_INFO(draw_view)
GPU_SHADER_CREATE_END()

/** \} */

/* -------------------------------------------------------------------- */
/** \name Film
 * \{ */

/* Mist pass of the viewport compositor, display resolution. */
GPU_SHADER_CREATE_INFO(eevee_game_film_mist)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(8, 8)
/* Opaque scene depth, reversed (1 = near), render resolution. */
SAMPLER(0, sampler2DDepth, depth_tx)
IMAGE(0, SFLOAT_16, write, image2D, out_mist_img)
PUSH_CONSTANT(float4, mist_params)
PUSH_CONSTANT(float2, ray_scale)
PUSH_CONSTANT(float2, z_planes)
COMPUTE_SOURCE("eevee_game_film_mist_comp.glsl")
GPU_SHADER_CREATE_END()

/* Final draw into the viewport: exposure, optional sRGB encode. */
GPU_SHADER_CREATE_INFO(eevee_game_film_present)
DO_STATIC_COMPILATION()
SAMPLER(0, sampler2D, color_tx)
/* Opaque scene depth, reversed (1 = near), render resolution. */
SAMPLER(1, sampler2DDepth, depth_tx)
DEPTH_WRITE(DepthWrite::ANY)
PUSH_CONSTANT(float, exposure)
PUSH_CONSTANT(int, do_gamma_encode)
/* Automatic exposure: the adapted value is read from the buffer. */
STORAGE_BUF(0, read, uint, exposure_buf[])
PUSH_CONSTANT(int, use_auto_exposure)
FRAGMENT_OUT(0, float4, out_color)
FRAGMENT_SOURCE("eevee_game_film_present_frag.glsl")
ADDITIONAL_INFO(gpu_fullscreen)
GPU_SHADER_CREATE_END()

/* Automatic exposure: luminance histogram of the HDR color, 2x2 pixels a thread. */
GPU_SHADER_CREATE_INFO(eevee_game_exposure_histogram)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(16, 16)
SAMPLER(0, sampler2D, color_tx)
STORAGE_BUF(0, read_write, uint, exposure_buf[])
PUSH_CONSTANT(float3, luminance_coefficients)
COMPUTE_SOURCE("eevee_game_exposure_histogram_comp.glsl")
GPU_SHADER_CREATE_END()

/* Automatic exposure: average of the histogram and adaptation, one group of 64 (the bins). */
GPU_SHADER_CREATE_INFO(eevee_game_exposure_adapt)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(64)
STORAGE_BUF(0, read_write, uint, exposure_buf[])
/* Minimum and maximum (stops), rates toward a brighter and a darker image (1/s). */
PUSH_CONSTANT(float4, limits)
PUSH_CONSTANT(float, delta_time)
PUSH_CONSTANT(int, snap)
COMPUTE_SOURCE("eevee_game_exposure_adapt_comp.glsl")
GPU_SHADER_CREATE_END()

/** \} */

/* -------------------------------------------------------------------- */
/** \name Dynamic global illumination
 * \{ */

/* Replaces `eevee_surf_capture` in the capture variant of the materials (see
 * ShaderModule::material_shader_get()): writes the voxels of the surfaces. No fragment output,
 * the images are the result. */
GPU_SHADER_CREATE_INFO(eevee_game_surf_voxelize)
DEFINE("MAT_CAPTURE")
IMAGE(0, UNORM_8_8_8_8, write, image3D, voxel_albedo_img)
IMAGE(1, UINT_32, write, uimage3D, voxel_emission_img)
IMAGE(2, UINT_32, read_write, uimage3DAtomic, voxel_faces_img)
FRAGMENT_SOURCE("eevee_game_surf_voxelize_frag.glsl")
ADDITIONAL_INFO(eevee_game_ddgi_uniform)
ADDITIONAL_INFO(eevee_global_ubo)
ADDITIONAL_INFO(eevee_utility_texture)
GPU_SHADER_CREATE_END()

/* Clear of the voxels of one cascade before it is voxelized again, one thread per voxel. */
GPU_SHADER_CREATE_INFO(eevee_game_ddgi_clear)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(4, 4, 4)
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
PUSH_CONSTANT(int, cascade)
IMAGE(0, UNORM_8_8_8_8, write, image3D, voxel_albedo_img)
IMAGE(1, UINT_32, write, uimage3D, voxel_emission_img)
IMAGE(2, UINT_32, write, uimage3D, voxel_faces_img)
IMAGE(3, UINT_32, write, uimage3D, voxel_block_img)
COMPUTE_SOURCE("eevee_game_ddgi_clear_comp.glsl")
ADDITIONAL_INFO(eevee_game_ddgi_uniform)
GPU_SHADER_CREATE_END()

/* Radiance of the voxel faces of one cascade, one thread per voxel. Samplers below the light
 * data slots. */
GPU_SHADER_CREATE_INFO(eevee_game_ddgi_inject)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(4, 4, 4)
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
PUSH_CONSTANT(int, cascade)
SAMPLER(0, sampler3D, voxel_albedo_tx)
SAMPLER(1, usampler3D, voxel_emission_tx)
SAMPLER(2, usampler3D, voxel_faces_tx)
IMAGE(0, UINT_32, write, uimage3D, voxel_radiance_img)
IMAGE(1, UINT_32, write, uimage3D, voxel_block_img)
COMPUTE_SOURCE("eevee_game_ddgi_inject_comp.glsl")
ADDITIONAL_INFO(eevee_game_light_data)
ADDITIONAL_INFO(eevee_game_ddgi_data)
GPU_SHADER_CREATE_END()

/* Rays of the probes of the update list, one work group per probe. */
GPU_SHADER_CREATE_INFO(eevee_game_ddgi_trace)
DO_STATIC_COMPILATION()
LOCAL_GROUP_SIZE(64)
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
STORAGE_BUF(0, read, uint, ddgi_update_buf[])
STORAGE_BUF(1, write, float4, ddgi_ray_buf[])
/* The world radiance, for the rays leaving the voxels. */
SAMPLER(SPHERE_PROBE_TEX_SLOT, samplerCubeArray, probe_radiance_tx)
COMPUTE_SOURCE("eevee_game_ddgi_trace_comp.glsl")
ADDITIONAL_INFO(eevee_game_voxel_data)
/* The probe offsets. */
ADDITIONAL_INFO(eevee_game_ddgi_data)
GPU_SHADER_CREATE_END()

/* Blend of the rays into the probe maps, one work group per probe, one thread per texel. */
GPU_SHADER_CREATE_INFO(eevee_game_ddgi_blend_irradiance)
DO_STATIC_COMPILATION()
/* DDGI_IRRADIANCE_RES + 2: one thread per texel of a tile, border included. */
LOCAL_GROUP_SIZE(8, 8)
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
STORAGE_BUF(0, read, uint, ddgi_update_buf[])
STORAGE_BUF(1, read, float4, ddgi_ray_buf[])
IMAGE(0, SFLOAT_16_16_16_16, read_write, image2D, atlas_img)
COMPUTE_SOURCE("eevee_game_ddgi_blend_comp.glsl")
/* The relocation of the probes. */
ADDITIONAL_INFO(eevee_game_voxel_data)
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_game_ddgi_blend_visibility)
DO_STATIC_COMPILATION()
/* DDGI_VISIBILITY_RES + 2. */
LOCAL_GROUP_SIZE(16, 16)
DEFINE("DDGI_BLEND_VISIBILITY")
TYPEDEF_SOURCE("eevee_game_shader_shared.hh")
STORAGE_BUF(0, read, uint, ddgi_update_buf[])
STORAGE_BUF(1, read, float4, ddgi_ray_buf[])
IMAGE(0, SFLOAT_16_16_16_16, read_write, image2D, atlas_img)
COMPUTE_SOURCE("eevee_game_ddgi_blend_comp.glsl")
ADDITIONAL_INFO(eevee_game_ddgi_uniform)
GPU_SHADER_CREATE_END()

/** \} */

/* -------------------------------------------------------------------- */
/** \name Decals
 *
 * A decal object's material, generated by EEVEE's codegen as a world material (its attributes
 * are loaded in the fragment shader), with these two infos in place of the world ones: the back
 * faces of its bounds are drawn, each pixel finds the opaque surface behind it in the depth and
 * blends the material into that surface's G-Buffer closures (eevee_game_surf_decal_frag.glsl).
 * \{ */

GPU_SHADER_CREATE_INFO(eevee_game_geom_decal)
TYPEDEF_SOURCE("eevee_defines.hh")
VERTEX_SOURCE("eevee_game_geom_decal_vert.glsl")
VERTEX_OUT(eevee_surf_iface)
ADDITIONAL_INFO(draw_modelmat)
ADDITIONAL_INFO(draw_object_infos)
ADDITIONAL_INFO(draw_resource_id_varying)
ADDITIONAL_INFO(draw_view)
GPU_SHADER_CREATE_END()

GPU_SHADER_CREATE_INFO(eevee_game_surf_decal)
DEFINE("MAT_DECAL")
/* The G-Buffer is rewritten whole: every closure type is packed and read. The material keeps its
 * own MAT_TRANSLUCENT, which only places its closures in their bins. */
DEFINE("MAT_REFLECTION")
DEFINE("MAT_REFRACTION")
DEFINE("MAT_SUBSURFACE")
DEFINE_VALUE("GBUFFER_LAYER_MAX", "3")
/* (opacity, cosine of the max angle, depth fade, unused). */
PUSH_CONSTANT(float4, decal_params)
/* Weights of the color, normal, roughness and emission changes, 0 or 1. */
PUSH_CONSTANT(float4, decal_affect)
/* Emission, added to the radiance. */
FRAGMENT_OUT(0, float4, out_radiance)
IMAGE(GBUF_CLOSURE_SLOT, UNORM_10_10_10_2, write, image2DArray, decal_closure_img)
IMAGE(GBUF_NORMAL_SLOT, UNORM_16_16, write, image2DArray, decal_normal_img)
IMAGE(GBUF_HEADER_SLOT, UINT_32, write, uimage2DArray, decal_header_img)
FRAGMENT_SOURCE("eevee_game_surf_decal_frag.glsl")
ADDITIONAL_INFO(eevee_gbuffer_data)
ADDITIONAL_INFO(eevee_hiz_data)
ADDITIONAL_INFO(eevee_global_ubo)
ADDITIONAL_INFO(eevee_sampling_data)
ADDITIONAL_INFO(eevee_utility_texture)
GPU_SHADER_CREATE_END()

/** \} */
