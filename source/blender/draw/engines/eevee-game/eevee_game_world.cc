/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_game_world.hh"
#include "eevee_game_instance.hh"

#include "../eevee/eevee_camera.hh" /* cubeface_mat */

#include "BLI_math_constants.hh"
#include "DEG_depsgraph_query.hh"
#include "DNA_world_types.h"

namespace blender::eevee_game {

void WorldModule::sync()
{
  World *world = inst_.scene->world;

  gpumat_ = nullptr;
  constant_color_ = float3(0.0f);
  if (world != nullptr) {
    constant_color_ = float3(world->horr, world->horg, world->horb);
    if (world->nodetree != nullptr) {
      /* Compiled in the background: the constant color lights the scene
       * until the shader is ready, then the maps are made once. */
      GPUMaterial *gpumat = inst_.shaders.world_shader_get(world, world->nodetree, true);
      if (GPU_material_status(gpumat) == GPU_MAT_SUCCESS) {
        gpumat_ = gpumat;
      }
    }
  }

  const World *world_orig = (world != nullptr) ? DEG_get_original(world) : nullptr;
  const uint64_t world_update = (world != nullptr) ? world->last_update : 0;
  needs_update_ |= (world_orig != captured_world_) || (world_update != captured_update_) ||
                   (gpumat_ != captured_gpumat_) ||
                   (gpumat_ == nullptr && constant_color_ != captured_color_);
  captured_world_ = world_orig;
  captured_update_ = world_update;
  captured_gpumat_ = gpumat_;
  captured_color_ = constant_color_;

  if (gpumat_ != nullptr) {
    /* Background: the world shader per pixel, where the prepass left the clear depth. The
     * full-screen triangle is at the far plane, 0 in reversed depth like the clear. */
    PassSimple &pass = background_ps_;
    pass.init();
    pass.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_EQUAL |
                   DRW_STATE_CLIP_CONTROL_UNIT_RANGE);
    inst_.pipelines.eevee_globals_bind(pass);
    inst_.pipelines.render_pass_outputs_bind(pass);
    pass.material_set(*inst_.manager, gpumat_);
    pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }

  if (!needs_update_) {
    return;
  }

  /* A new capture, a new sun: none until it is read back. Not from the constant color. */
  has_sun_ = false;
  sun_readback_ = false;
  use_sun_ = (gpumat_ != nullptr) && (world->sun_threshold > 0.0f);

  /* Full chain on the source: the filtering reads it at the footprint of
   * each sample. */
  const int source_mips = int(log2f(float(capture_res_))) + 1;
  /* 32 bit floats: a sky sun disc is far above the 65504 of 16 bit floats, and the sun
   * extraction needs its real radiance. */
  radiance_tx_.ensure_cube(gpu::TextureFormat::SFLOAT_32_32_32_32,
                           capture_res_,
                           GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_ATTACHMENT |
                               GPU_TEXTURE_USAGE_SHADER_WRITE,
                           nullptr,
                           source_mips);
  /* Mip 0 as 6 layers, clamped in place by the sun extraction. */
  radiance_tx_.ensure_mip_views(true);
  /* Written into layer 0 of the probe radiance array, allocated by the sphere probes before. */
  Texture &prefilter_tx = inst_.sphere_probes.radiance_tx();

  const GPUSamplerState filter = {GPU_SAMPLER_FILTERING_MIPMAP | GPU_SAMPLER_FILTERING_LINEAR};

  if (gpumat_ != nullptr) {
    PassSimple &pass = capture_ps_;
    pass.init();
    pass.state_set(DRW_STATE_WRITE_COLOR);
    inst_.pipelines.eevee_globals_bind(pass);
    inst_.pipelines.render_pass_outputs_bind(pass);
    pass.material_set(*inst_.manager, gpumat_);
    pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }

  if (use_sun_) {
    /* As EEVEE, which extracts the sun from its world probe at this resolution. */
    sun_capture_res_ = 1 << clamp_i(int(world->probe_resolution), 7, 11);
    sun_capture_tx_.ensure_2d_array(gpu::TextureFormat::SFLOAT_32_32_32_32,
                                    int2(sun_capture_res_),
                                    1,
                                    GPU_TEXTURE_USAGE_SHADER_READ |
                                        GPU_TEXTURE_USAGE_ATTACHMENT |
                                        GPU_TEXTURE_USAGE_SHADER_WRITE);
    {
      PassSimple &pass = sun_ps_;
      pass.init();
      pass.shader_set(inst_.shaders.static_shader_get(SH_WORLD_SUN));
      pass.bind_image("radiance_img", sun_capture_tx_);
      pass.bind_ssbo("out_sun_buf", &sun_buf_);
      pass.push_constant("sun_threshold", world->sun_threshold);
      pass.push_constant("face_offset", &sun_face_);
      pass.push_constant("out_offset", &sun_out_offset_);
      pass.dispatch(int3(1));
      /* Before the next face is rendered over it, and before the read back. */
      pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_FRAMEBUFFER |
                   GPU_BARRIER_BUFFER_UPDATE);
    }
    {
      PassSimple &pass = sun_clamp_ps_;
      pass.init();
      pass.shader_set(inst_.shaders.static_shader_get(SH_WORLD_SUN));
      pass.bind_image("radiance_img", radiance_tx_.mip_view(0));
      pass.bind_ssbo("out_sun_buf", &sun_buf_);
      pass.push_constant("sun_threshold", world->sun_threshold);
      pass.push_constant("face_offset", 0);
      pass.push_constant("out_offset", 12);
      pass.dispatch(int3(1));
      /* Before the mip chain is built from mip 0. */
      pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH |
                   GPU_BARRIER_TEXTURE_UPDATE);
    }
  }

  {
    PassSimple &pass = sh_ps_;
    pass.init();
    pass.shader_set(inst_.shaders.static_shader_get(SH_WORLD_SH));
    pass.bind_texture("radiance_tx", &radiance_tx_, filter);
    pass.bind_ssbo("out_sh_buf", &sh_buf_);
    pass.push_constant("out_offset", 0);
    pass.push_constant("sh_lod", log2f(float(capture_res_ / WORLD_SH_RES)));
    pass.dispatch(int3(1));
    pass.barrier(GPU_BARRIER_SHADER_STORAGE);
  }

  {
    PassSimple &pass = prefilter_ps_;
    pass.init();
    pass.shader_set(inst_.shaders.static_shader_get(SH_WORLD_PREFILTER));
    pass.bind_texture("radiance_tx", &radiance_tx_, filter);
    /* 4 pi over the texels of the six faces. */
    pass.push_constant("texel_solid_angle",
                       float(4.0 * M_PI) / float(6 * capture_res_ * capture_res_));
    pass.push_constant("layer_offset", 0);
    for (int mip = 0; mip < WORLD_CUBE_MIP_COUNT; mip++) {
      const int size = max_ii(GPU_texture_width(prefilter_tx) >> mip, 1);
      pass.bind_image("out_img", prefilter_tx.mip_view(mip));
      pass.push_constant("roughness", float(mip) / WORLD_CUBE_LOD_MAX);
      pass.dispatch(int3((size + 7) / 8, (size + 7) / 8, 6));
    }
    pass.barrier(GPU_BARRIER_TEXTURE_FETCH);
  }
}

bool WorldModule::sun_get(float3 &r_direction, float3 &r_irradiance)
{
  if (sun_readback_) {
    /* Once per world update: waits for the extraction of the previous frame. */
    sun_readback_ = false;
    sun_buf_.read();
    /* The sums of the six faces. */
    float3 irradiance = float3(0.0f);
    float4 direction_sum = float4(0.0f);
    for (int face = 0; face < 6; face++) {
      irradiance += sun_buf_[2 * face].xyz();
      direction_sum += sun_buf_[2 * face + 1];
    }
    float len = 0.0f;
    const float3 direction = math::normalize_and_get_length(direction_sum.xyz(), len);
    has_sun_ = (direction_sum.w > 0.0f) && (len > 0.0f) && (math::reduce_max(irradiance) > 0.0f);
    sun_direction_ = direction;
    sun_irradiance_ = irradiance;
  }
  r_direction = sun_direction_;
  r_irradiance = sun_irradiance_;
  return has_sun_;
}

float4 WorldModule::background_clear_color() const
{
  /* Alpha is transmittance: an overlay stays transparent where it draws nothing. */
  const bool black = gpumat_ != nullptr || inst_.is_overlay_pass;
  return float4(black ? float3(0.0f) : constant_color_, 1.0f);
}

void WorldModule::render_background(View &view)
{
  if (gpumat_ == nullptr || inst_.is_overlay_pass) {
    return;
  }
  GPU_debug_group_begin("World.Background");
  inst_.manager->submit(background_ps_, view);
  GPU_debug_group_end();
}

void WorldModule::render()
{
  if (!needs_update_) {
    return;
  }
  needs_update_ = false;
  lighting_version_++;

  GPU_debug_group_begin("World.Lighting");
  if (gpumat_ != nullptr) {
    /* The capture lights the scene: a Light Path node sees a reflection ray, as in EEVEE's
     * world probe, not a camera ray. A world that shows a backdrop to the camera and lights
     * the scene with something else otherwise lit it with the backdrop. */
    inst_.pipelines.ray_type_set(eevee::RAY_TYPE_GLOSSY);
    /* The world shader only uses the view rotation. The projection is the 90
     * degree frustum of a cube face; its depth range is irrelevant. */
    const float4x4 winmat = math::projection::perspective(-0.1f, 0.1f, -0.1f, 0.1f, 0.1f, 1.0f);
    for (int face = 0; face < 6; face++) {
      capture_view_.sync(eevee::cubeface_mat(face), winmat);
      capture_fb_.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE_CUBEFACE(radiance_tx_, face));
      capture_fb_.bind();
      inst_.manager->submit(capture_ps_, capture_view_);
    }
    if (use_sun_) {
      for (int face = 0; face < 6; face++) {
        capture_view_.sync(eevee::cubeface_mat(face), winmat);
        capture_fb_.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE_LAYER(sun_capture_tx_, 0));
        capture_fb_.bind();
        inst_.manager->submit(capture_ps_, capture_view_);
        sun_face_ = face;
        sun_out_offset_ = 2 * face;
        inst_.manager->submit(sun_ps_);
      }
      inst_.manager->submit(sun_clamp_ps_);
      sun_readback_ = true;
      /* Only needed again at the next world update. */
      sun_capture_tx_.free();
    }
    inst_.pipelines.ray_type_set(eevee::RAY_TYPE_CAMERA);
  }
  else {
    const float4 color = float4(constant_color_, 1.0f);
    GPU_texture_clear(radiance_tx_, GPU_DATA_FLOAT, &color);
  }
  GPU_texture_update_mipmap_chain(radiance_tx_);
  inst_.manager->submit(sh_ps_);
  inst_.manager->submit(prefilter_ps_);
  GPU_debug_group_end();
}

}  // namespace blender::eevee_game
