/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "DNA_layer_types.h"
#include "DNA_scene_types.h"

#include "GPU_debug.hh"

#include "eevee_game_instance.hh"
#include "eevee_game_motion_blur.hh"

namespace blender::eevee_game {

void MotionBlurModule::begin_sync()
{
  const Scene *scene = inst_.scene;
  const ViewLayer *view_layer = inst_.view_layer;

  enabled_ = !inst_.is_overlay_pass && (scene->r.mode & R_MBLUR) != 0 &&
             scene->r.motion_blur_shutter > 0.0f &&
             (view_layer == nullptr || (view_layer->layflag & SCE_LAY_MOTION_BLUR) != 0);
}

void MotionBlurModule::sync()
{
  if (!enabled_) {
    return;
  }
  const Scene *scene = inst_.scene;

  /* Fraction of the last frame's motion blurred on each side of the frame. The motion buffer
   * holds previous minus current position; the gather reads it twice (RG swizzled to RGRG),
   * and the negative scale of the second read turns it into the extrapolated next motion. */
  const float shutter = scene->r.motion_blur_shutter;
  float2 scale;
  switch (scene->r.motion_blur_position) {
    case SCE_MB_START:
      scale = float2(0.0f, shutter);
      break;
    case SCE_MB_END:
      scale = float2(shutter, 0.0f);
      break;
    case SCE_MB_CENTER:
    default:
      scale = float2(0.5f * shutter);
      break;
  }

  eevee::MotionBlurData &data = data_;
  data.motion_scale = float2(scale.x, -scale.y);
  data.depth_scale = scene->eevee.motion_blur_depth_scale;
  data.target_size_inv = 1.0f / float2(inst_.film.render_extent_get());
  /* Longest blur in pixels: no limit but the image itself (the shader clamps to it). */
  data.motion_max_offset_px = math::length(float2(inst_.film.render_extent_get()));
  data_.push_update();

  /* The gather offsets its samples along the motion by a per-pixel noise. With a temporal
   * resolve (HWTAA or FSR) the offset changes every frame and converges into a smooth streak;
   * without one a fixed offset keeps the grain still instead of crawling. */
  const bool is_temporal = inst_.temporal.enabled() || inst_.upscale.is_initialized();
  eevee::SamplingData &sampling = sampling_buf_;
  sampling = {};
  sampling.dimensions[eevee::SAMPLING_TIME] =
      is_temporal ? math::fract(float(inst_.frame_state.frame_index) * 0.618034f) : 0.5f;
  sampling_buf_.push_update();

  RenderBuffers &rbufs = inst_.render_buffers;
  PipelineModule &pipelines = inst_.pipelines;
  const GPUSamplerState no_filter = GPUSamplerState::default_sampler();

  motion_blur_ps_.init();
  motion_blur_ps_.bind_ubo(VELOCITY_CAMERA_PREV_BUF, &pipelines.camera_prev_buf_get());
  motion_blur_ps_.bind_ubo(VELOCITY_CAMERA_CURR_BUF, &pipelines.camera_curr_buf_get());
  /* No next step: the velocity camera interface still declares it. */
  motion_blur_ps_.bind_ubo(VELOCITY_CAMERA_NEXT_BUF, &pipelines.camera_curr_buf_get());
  motion_blur_ps_.bind_ssbo(SAMPLING_BUF_SLOT, &sampling_buf_);
  {
    /* Max velocity tiles. Also writes back the resolved motion of the pixels still marked
     * invalid; the velocity resolve pass already handled them when the camera moved. */
    PassSimple::Sub &sub = motion_blur_ps_.sub("TilesFlatten");
    sub.shader_set(inst_.shaders.static_shader_get(SH_MOTION_BLUR_FLATTEN));
    sub.bind_ubo("motion_blur_buf", &data_);
    sub.bind_texture("depth_tx", &rbufs.depth_tx);
    sub.bind_image("velocity_img", &rbufs.vector_tx);
    sub.bind_image("out_tiles_img", &tiles_tx_);
    sub.dispatch(&dispatch_flatten_size_);
    sub.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
  }
  {
    /* Spread each tile's max velocity over the tiles it covers. */
    PassSimple::Sub &sub = motion_blur_ps_.sub("TilesDilate");
    sub.shader_set(inst_.shaders.static_shader_get(SH_MOTION_BLUR_DILATE));
    sub.bind_ssbo("tile_indirection_buf", &tile_indirection_buf_);
    sub.bind_image("in_tiles_img", &tiles_tx_);
    sub.dispatch(&dispatch_dilate_size_);
    sub.barrier(GPU_BARRIER_SHADER_STORAGE);
  }
  {
    PassSimple::Sub &sub = motion_blur_ps_.sub("ConvolveGather");
    sub.shader_set(inst_.shaders.static_shader_get(SH_MOTION_BLUR_GATHER));
    sub.bind_ubo("motion_blur_buf", &data_);
    sub.bind_ssbo("tile_indirection_buf", &tile_indirection_buf_);
    sub.bind_texture("depth_tx", &rbufs.depth_tx, no_filter);
    sub.bind_texture("velocity_tx", &rbufs.vector_tx, no_filter);
    sub.bind_texture("in_color_tx", &input_color_tx_, no_filter);
    sub.bind_image("in_tiles_img", &tiles_tx_);
    sub.bind_image("out_color_img", &output_color_tx_);
    sub.dispatch(&dispatch_gather_size_);
    /* The next post effect samples the result. */
    sub.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  }
}

void MotionBlurModule::render(View &view, gpu::Texture *input_tx, gpu::Texture *output_tx)
{
  if (!enabled_) {
    return;
  }
  BLI_assert(input_tx != output_tx);

  RenderBuffers &rbufs = inst_.render_buffers;
  const int2 extent = inst_.film.render_extent_get();
  const int2 tiles_extent = math::divide_ceil(extent, int2(MOTION_BLUR_TILE_SIZE));

  input_color_tx_ = input_tx;
  output_color_tx_ = output_tx;
  dispatch_flatten_size_ = int3(tiles_extent, 1);
  dispatch_dilate_size_ = int3(math::divide_ceil(tiles_extent, int2(MOTION_BLUR_GROUP_SIZE)), 1);
  dispatch_gather_size_ = int3(math::divide_ceil(extent, int2(MOTION_BLUR_GROUP_SIZE)), 1);

  GPU_debug_group_begin("Motion Blur");

  tiles_tx_.acquire_2d(tiles_extent, gpu::TextureFormat::SFLOAT_16_16_16_16);
  tile_indirection_buf_.clear_to_zero();

  /* The gather samples the motion as RGBA (previous, next): the RG buffer read twice, as
   * EEVEE's viewport does. Restored after, FSR and HWTAA read it as RG. */
  GPU_texture_swizzle_set(rbufs.vector_tx, "rgrg");
  inst_.manager->submit(motion_blur_ps_, view);
  GPU_texture_swizzle_set(rbufs.vector_tx, "rgba");

  tiles_tx_.release();

  GPU_debug_group_end();
}

}  // namespace blender::eevee_game
