/* SPDX-FileCopyrightText: 2023 Blender Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_game_defines.hh"
#include "eevee_game_shader_shared.hh"
#include "GPU_texture.hh"

namespace blender::eevee_game {

class Film {
public:
  Film(class GameInstance &inst) : inst_(inst) {}

  void init(const int2 &display_extent);
  void sync();

  /* Automatic exposure: meters the HDR color (render resolution, before the anti-aliasing) and
   * adapts the exposure the present pass applies. No-op in manual mode. */
  void meter_exposure(gpu::Texture *color_tx);
  /* Linear factor of the automatic exposure, read back from the GPU (F12), 1 in manual mode. */
  float auto_exposure_read();
  /* Draw the finished frame into the viewport color buffer. */
  void present(gpu::Texture *final_color_tx);
  /* Passes the viewport compositor reads, as EEVEE gives them: the mist only. */
  void write_viewport_compositor_passes();

  // Getters for internal logic
  int2 render_extent_get() const { return render_extent_; }
  int2 display_extent_get() const { return display_extent_; }
  float2 get_pixel_jitter() const { return jitter_; }

private:
  class GameInstance &inst_;

  int2 display_extent_ = int2(1);
  int2 render_extent_ = int2(1);
  float2 jitter_ = float2(0.0f);

  /* Bound by reference: the source changes with the upscale / AA mode. */
  gpu::Texture *present_tx_ = nullptr;
  PassSimple present_ps_{"Film.Present"};
  PassSimple mist_ps_{"Film.Mist"};

  /* Automatic exposure. See `eevee_game_exposure_adapt_comp.glsl` for the buffer layout. */
  bool use_auto_exposure_ = false;
  bool exposure_buf_initialized_ = false;
  StorageArrayBuffer<uint, EXPOSURE_BUF_LEN, false> exposure_buf_ = {"Film.Exposure"};
  PassSimple exposure_ps_{"Film.Exposure"};
  gpu::Texture *exposure_input_tx_ = nullptr;
  float exposure_delta_time_ = 0.0f;
  int exposure_snap_ = 1;
  /* Time of the last metering, steady clock seconds; negative before the first. */
  double exposure_last_time_ = -1.0;
  /* When the game started playing (steady clock seconds), negative while it does not play. */
  double exposure_play_start_time_ = -1.0;
  /* The viewport compositor of this frame reads the mist pass. */
  bool use_mist_pass_ = false;
};

} // namespace blender::eevee_game
