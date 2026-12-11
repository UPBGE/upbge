/* SPDX-FileCopyrightText: 2023 Blender Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "BKE_camera.h"
#include "BLI_math_rotation_c.hh"

#include "eevee_game_depth_of_field.hh"
#include "eevee_game_instance.hh"

namespace blender::eevee_game {

DepthOfField::DepthOfField(GameInstance &inst) : inst_(&inst) {}

void DepthOfField::init() {}

void DepthOfField::shape_update(const int blades, const float rotation, const float ratio)
{
  const float3 key = float3(float(blades), rotation, ratio);
  if (key == shape_key_) {
    return;
  }
  shape_key_ = key;

  /* Anamorphic ratio as EEVEE: squeezes one axis, the CoC was scaled up by the other. */
  const float2 scale = float2(clamp_f(1.0f / ratio, 1e-5f, 1.0f), clamp_f(ratio, 1e-5f, 1.0f));
  for (int i = 0; i < DOF_SHAPE_LEN; i++) {
    const float along = float(i) / float(DOF_SHAPE_LEN);
    float2 point;
    if (blades < 3) {
      const float angle = along * 2.0f * float(M_PI);
      point = float2(cosf(angle), sinf(angle));
    }
    else {
      /* Evenly along the sides of the polygon, the first corner at the rotation, as EEVEE. */
      const float side = floorf(along * float(blades));
      const float t = along * float(blades) - side;
      const float side_angle = 2.0f * float(M_PI) / float(blades);
      const float a0 = rotation + side * side_angle;
      const float a1 = a0 + side_angle;
      point = math::interpolate(float2(cosf(a0), sinf(a0)), float2(cosf(a1), sinf(a1)), t);
    }
    shape_buf_[i] = point * scale;
  }
  shape_buf_.push_update();
}

void DepthOfField::sync()
{
  /* Camera settings can be animated or changed by game logic, so they are
   * read every frame and not once at startup. */
  enabled_ = false;
  const Object *cam_ob = inst_->camera_eval_object;
  if (inst_->is_overlay_pass || cam_ob == nullptr || cam_ob->type != OB_CAMERA) {
    return;
  }
  const blender::Camera &cam = DRW_object_get_data_for_drawing<const blender::Camera>(*cam_ob);
  /* Perspective cameras only: there is no orthographic CoC model. */
  if ((cam.dof.flag & CAM_DOF_ENABLED) == 0 || cam.type != CAM_PERSP) {
    return;
  }
  const int2 render_res = inst_->film.render_extent_get();

  /* Thin lens, as EEVEE: aperture radius = focal length / (2 * f-stop) in scene units, and the
   * CoC radius in pixels at view distance z is coc_scale * (1 / focus - 1 / z), positive behind
   * the focus plane. The focus object, when set, gives the focus distance. */
  const float focus_distance = max_ff(BKE_camera_object_dof_distance(cam_ob), 1e-4f);
  float aperture = cam.lens * 1e-3f / (2.0f * max_ff(cam.dof.aperture_fstop, 1e-5f));
  if (cam.dof.aperture_ratio < 1.0f) {
    /* The ratio squeezes the other axis: the CoC is the size of the largest one. */
    aperture /= max_ff(cam.dof.aperture_ratio, 1e-5f);
  }
  const float px_per_unit = inst_->uniform_data.projectionmat[0][0] * 0.5f * render_res.x;
  const float coc_scale = aperture * px_per_unit;
  const float max_radius = clamp_f(inst_->scene->eevee.bokeh_max_size, 0.0f, DOF_MAX_RADIUS);
  const float z_near = max_ff(inst_->uniform_data.z_near, 1e-4f);
  /* The largest CoC on screen is the background one, at infinity, or the one at the near clip
   * plane. Below one pixel the effect is invisible: skip the passes. */
  const float inv_focus = 1.0f / focus_distance;
  const float max_coc = coc_scale * max_ff(inv_focus, fabsf(inv_focus - 1.0f / z_near));
  enabled_ = min_ff(max_coc, max_radius) > 1.0f;
  if (!enabled_) {
    return;
  }

  focus_params_ = float4(inv_focus, coc_scale, max_radius, 0.0f);
  z_planes_ = float2(inst_->uniform_data.z_near, inst_->uniform_data.z_far);
  /* The gather noise changes every frame only when a temporal resolve averages the frames. */
  const bool temporal = inst_->temporal.enabled() ||
                        inst_->upscale_settings.mode != UpscaleMode::OFF;
  noise_offset_ = temporal ? float(inst_->frame_state.frame_index & 1023u) : 0.0f;
  shape_update(cam.dof.aperture_blades, cam.dof.aperture_rotation, cam.dof.aperture_ratio);

  const GPUSamplerState linear = {GPU_SAMPLER_FILTERING_LINEAR};
  RenderBuffers &rbufs = inst_->render_buffers;
  ShaderModule &shaders = inst_->shaders;
  {
    PassSimple &sub = setup_ps_;
    sub.init();
    sub.shader_set(shaders.static_shader_get(SH_DOF_SETUP));
    sub.push_constant("focus_params", &focus_params_);
    sub.push_constant("z_planes", &z_planes_);
    sub.bind_texture("in_color_tx", &input_color_tx_);
    sub.bind_texture("depth_tx", &rbufs.depth_tx);
    sub.bind_image("out_setup_img", &setup_tx_);
    sub.dispatch(&dispatch_half_);
    sub.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_TEXTURE_UPDATE);
  }
  PassSimple &pass = dof_ps_;
  pass.init();
  {
    PassSimple::Sub &sub = pass.sub("Tiles");
    sub.shader_set(shaders.static_shader_get(SH_DOF_TILES));
    sub.push_constant("focus_params", &focus_params_);
    sub.push_constant("z_planes", &z_planes_);
    sub.bind_texture("setup_tx", &setup_tx_);
    sub.bind_image("out_tiles_img", &tiles_tx_);
    sub.dispatch(&dispatch_tiles_);
    sub.barrier(GPU_BARRIER_TEXTURE_FETCH);
  }
  {
    PassSimple::Sub &sub = pass.sub("Dilate");
    sub.shader_set(shaders.static_shader_get(SH_DOF_DILATE));
    sub.push_constant("focus_params", &focus_params_);
    sub.push_constant("z_planes", &z_planes_);
    sub.bind_texture("tiles_tx", &tiles_tx_);
    sub.bind_image("out_tiles_img", &tiles_dilated_tx_);
    sub.dispatch(&dispatch_tiles_);
    sub.barrier(GPU_BARRIER_TEXTURE_FETCH);
  }
  {
    PassSimple::Sub &sub = pass.sub("Gather");
    sub.shader_set(shaders.static_shader_get(SH_DOF_GATHER));
    sub.push_constant("focus_params", &focus_params_);
    sub.push_constant("z_planes", &z_planes_);
    sub.push_constant("noise_offset", &noise_offset_);
    sub.bind_texture(
        "setup_tx", &setup_tx_, {GPU_SAMPLER_FILTERING_LINEAR | GPU_SAMPLER_FILTERING_MIPMAP});
    sub.bind_texture("tiles_tx", &tiles_dilated_tx_);
    sub.bind_ssbo("dof_shape_buf", &shape_buf_);
    sub.bind_image("out_background_img", &background_tx_[0]);
    sub.bind_image("out_foreground_img", &foreground_tx_[0]);
    sub.dispatch(&dispatch_half_);
    sub.barrier(GPU_BARRIER_TEXTURE_FETCH);
  }
  {
    PassSimple::Sub &sub = pass.sub("Filter");
    sub.shader_set(shaders.static_shader_get(SH_DOF_FILTER));
    sub.push_constant("focus_params", &focus_params_);
    sub.push_constant("z_planes", &z_planes_);
    sub.bind_texture("background_tx", &background_tx_[0]);
    sub.bind_texture("foreground_tx", &foreground_tx_[0]);
    sub.bind_image("out_background_img", &background_tx_[1]);
    sub.bind_image("out_foreground_img", &foreground_tx_[1]);
    sub.dispatch(&dispatch_half_);
    sub.barrier(GPU_BARRIER_TEXTURE_FETCH);
  }
  {
    PassSimple::Sub &sub = pass.sub("Resolve");
    sub.shader_set(shaders.static_shader_get(SH_DOF_RESOLVE));
    sub.push_constant("focus_params", &focus_params_);
    sub.push_constant("z_planes", &z_planes_);
    sub.bind_texture("in_color_tx", &input_color_tx_);
    sub.bind_texture("depth_tx", &rbufs.depth_tx);
    sub.bind_texture("background_tx", &background_tx_[1]);
    sub.bind_texture("foreground_tx", &foreground_tx_[1], linear);
    sub.bind_image("out_final_img", &output_color_tx_);
    sub.dispatch(&dispatch_full_);
    /* The AA / upscale pass samples the result right after. */
    sub.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  }
}

void DepthOfField::render(gpu::Texture *input_color_tx, gpu::Texture *output_color_tx)
{
  if (!enabled_) {
    return;
  }
  BLI_assert(input_color_tx != output_color_tx);

  const int2 extent = inst_->film.render_extent_get();
  const int2 half_extent = math::divide_ceil(extent, int2(2));
  const int2 tiles_extent = math::divide_ceil(half_extent, int2(DOF_TILE_SIZE));
  input_color_tx_ = input_color_tx;
  output_color_tx_ = output_color_tx;
  dispatch_half_ = int3(math::divide_ceil(half_extent, int2(8)), 1);
  dispatch_tiles_ = int3(math::divide_ceil(tiles_extent, int2(8)), 1);
  dispatch_full_ = int3(math::divide_ceil(extent, int2(8)), 1);

  GPU_debug_group_begin("Depth of Field");

  const gpu::TextureFormat color_format = gpu::TextureFormat::SFLOAT_16_16_16_16;
  setup_tx_.ensure_2d(color_format,
                      half_extent,
                      GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_SHADER_WRITE,
                      nullptr,
                      DOF_SETUP_MIPS);
  tiles_tx_.acquire_2d(tiles_extent, gpu::TextureFormat::SFLOAT_16_16);
  tiles_dilated_tx_.acquire_2d(tiles_extent, gpu::TextureFormat::SFLOAT_16_16);
  for (int i = 0; i < 2; i++) {
    background_tx_[i].acquire_2d(half_extent, color_format);
    foreground_tx_[i].acquire_2d(half_extent, color_format);
  }

  inst_->manager->submit(setup_ps_);
  GPU_texture_update_mipmap_chain(setup_tx_);
  inst_->manager->submit(dof_ps_);

  tiles_tx_.release();
  tiles_dilated_tx_.release();
  for (int i = 0; i < 2; i++) {
    background_tx_[i].release();
    foreground_tx_[i].release();
  }

  GPU_debug_group_end();
}

}  // namespace blender::eevee_game
