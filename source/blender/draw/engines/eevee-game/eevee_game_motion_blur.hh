/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * Post-process motion blur of EEVEE, run on EEVEE-Game's motion buffer.
 *
 * The passes and shaders are EEVEE's (eevee_motion_blur_*): max velocity tiles, their dilation,
 * then the gather of "A Fast and Stable Feature-Aware Motion Blur Filter" (Guertin, McGuire,
 * Nowrouzezahrai). Like EEVEE in the viewport there is only the previous step: the blur toward
 * the next frame extrapolates the motion of the last one.
 *
 * The shutter is relative to the rendered frame, not to the scene frame rate: a shutter of 0.5
 * blurs half of what moved since the previous rendered frame (a 180 degree shutter). The
 * position puts that interval before the frame (End), around it (Center) or after it (Start).
 * EEVEE's accumulation steps and shutter curve are offline-only and not used here.
 */

#include "DRW_gpu_wrapper.hh"
#include "draw_pass.hh"

#include "../eevee/eevee_motion_blur_shared.hh"
#include "../eevee/eevee_sampling_shared.hh"

namespace blender::eevee_game {

using namespace draw;

class MotionBlurModule {
 public:
  MotionBlurModule(class GameInstance &inst) : inst_(inst) {}

  /* Reads whether it is enabled. Before the object sync: objects are only tracked when
   * something reads their motion. */
  void begin_sync();

  /* Builds the passes. Before PipelineModule::sync(): the motion buffer only gets the camera
   * motion of the static pixels when something reads it. */
  void sync();

  bool enabled() const
  {
    return enabled_;
  }

  /* Blurs input_tx into output_tx, render resolution. Both must be distinct. Does nothing when
   * disabled: the caller keeps reading input_tx. */
  void render(View &view, gpu::Texture *input_tx, gpu::Texture *output_tx);

 private:
  GameInstance &inst_;
  bool enabled_ = false;

  draw::UniformBuffer<eevee::MotionBlurData> data_;
  draw::StorageBuffer<eevee::MotionBlurTileIndirection, true> tile_indirection_buf_;
  /* Only SAMPLING_TIME is read: the gather noise offset. */
  draw::StorageBuffer<eevee::SamplingData> sampling_buf_;

  /* Max velocity of each MOTION_BLUR_TILE_SIZE square. */
  TextureFromPool tiles_tx_ = {"motion_blur_tiles"};

  gpu::Texture *input_color_tx_ = nullptr;
  gpu::Texture *output_color_tx_ = nullptr;
  int3 dispatch_flatten_size_ = int3(0);
  int3 dispatch_dilate_size_ = int3(0);
  int3 dispatch_gather_size_ = int3(0);

  PassSimple motion_blur_ps_ = {"MotionBlur"};
};

}  // namespace blender::eevee_game
