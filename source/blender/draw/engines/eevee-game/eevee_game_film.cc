/* SPDX-FileCopyrightText: 2023 Blender Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_game_film.hh"
#include "eevee_game_instance.hh"
#include "eevee_game_upscaling.hh"

#include "BKE_compositor.hh"
#include "BLI_time.h"
#include "GPU_state.hh"
#include "IMB_colormanagement.hh"
#include "DNA_camera_types.h"
#include "DNA_world_types.h"
#include "DRW_render.hh"
#include "draw_view_data.hh" /* DefaultFramebufferList */

namespace blender::eevee_game {

void Film::init(const int2 &display_extent)
{
  /* A minimised window reports a zero extent. */
  display_extent_ = math::max(display_extent, int2(1));

  /* Render resolution is either full display resolution (FSR OFF)
   * or the reduced resolution of the FSR mode. */
  render_extent_ = math::max(
      inst_.temporal.enabled() ?
          inst_.temporal.render_res_get(display_extent_) :
          UpscaleModule::calculate_render_res(display_extent_, inst_.upscale_settings.mode),
      int2(1));
}

void Film::sync()
{
  /* No accumulation in game mode, so no film jitter of its own. With FSR the
   * projection jitter comes from UpscaleModule::advance_jitter(). */
  jitter_ = float2(0.0f);

  PassSimple &pass = present_ps_;
  pass.init();
  pass.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_WRITE_DEPTH | DRW_STATE_DEPTH_ALWAYS);
  pass.shader_set(inst_.shaders.static_shader_get(SH_FILM_PRESENT));
  pass.bind_texture("color_tx", &present_tx_);
  pass.bind_texture("depth_tx", &inst_.render_buffers.depth_tx);
  pass.push_constant("exposure", &inst_.uniform_data.exposure);
  /* The viewport color buffer is scene linear: Blender applies the scene's view
   * transform and look (Color Management) when it composites the viewport. */
  pass.push_constant("do_gamma_encode", 0);

  /* Automatic exposure. */
  const SceneEEVEE &eevee = inst_.scene->eevee;
  use_auto_exposure_ = eevee.game_exposure_mode == SCE_EEVEE_GAME_EXPOSURE_AUTO;
  if (!exposure_buf_initialized_) {
    for (uint &value : exposure_buf_) {
      value = 0u;
    }
    exposure_buf_.push_update();
    exposure_buf_initialized_ = true;
  }
  pass.bind_ssbo("exposure_buf", &exposure_buf_);
  pass.push_constant("use_auto_exposure", use_auto_exposure_ ? 1 : 0);
  pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);

  if (!use_auto_exposure_) {
    /* Adapts again from the image when it is turned back on. */
    exposure_last_time_ = -1.0;
    return;
  }

  float3 luminance_coefficients;
  IMB_colormanagement_get_luminance_coefficients(luminance_coefficients);
  const float min_stops = std::min(eevee.game_exposure_min, eevee.game_exposure_max);
  const float max_stops = std::max(eevee.game_exposure_min, eevee.game_exposure_max);

  PassSimple &meter = exposure_ps_;
  meter.init();
  meter.shader_set(inst_.shaders.static_shader_get(SH_EXPOSURE_HISTOGRAM));
  meter.bind_texture("color_tx", &exposure_input_tx_);
  meter.bind_ssbo("exposure_buf", &exposure_buf_);
  meter.push_constant("luminance_coefficients", luminance_coefficients);
  meter.dispatch(math::divide_ceil(render_extent_, int2(2 * 16)));
  meter.barrier(GPU_BARRIER_SHADER_STORAGE);
  meter.shader_set(inst_.shaders.static_shader_get(SH_EXPOSURE_ADAPT));
  meter.bind_ssbo("exposure_buf", &exposure_buf_);
  meter.push_constant("limits",
                      float4(min_stops,
                             max_stops,
                             std::max(eevee.game_exposure_speed_up, 0.0f),
                             std::max(eevee.game_exposure_speed_down, 0.0f)));
  meter.push_constant("delta_time", &exposure_delta_time_);
  meter.push_constant("snap", &exposure_snap_);
  meter.dispatch(int2(1));
  meter.barrier(GPU_BARRIER_SHADER_STORAGE);
}

void Film::meter_exposure(gpu::Texture *color_tx)
{
  if (!use_auto_exposure_) {
    return;
  }
  /* The adaptation runs over time only while the game plays. The editor viewport draws on
   * changes only and an F12 render is a still: both take the metered exposure at once, as does
   * the first frame after a cut (new camera, resize, first frame of the game). */
  const double now = BLI_time_now_seconds();
  const bool playing = (inst_.scene->flag & SCE_INTERACTIVE) != 0 &&
                       inst_.render_engine_ == nullptr;
  if (!playing) {
    exposure_play_start_time_ = -1.0;
  }
  else if (exposure_play_start_time_ < 0.0) {
    exposure_play_start_time_ = now;
  }
  /* While the game starts, the scene is still settling: follow it at once. */
  const bool warming_up = playing && now - exposure_play_start_time_ < EXPOSURE_WARMUP_TIME;
  exposure_snap_ = (!playing || warming_up || exposure_last_time_ < 0.0 ||
                    !inst_.frame_state.history_valid) ?
                       1 :
                       0;
  /* A long hitch (loading) does not jump to the target either. */
  exposure_delta_time_ = exposure_last_time_ < 0.0 ?
                             0.0f :
                             float(std::clamp(now - exposure_last_time_, 0.0, 0.25));
  exposure_last_time_ = now;

  exposure_input_tx_ = color_tx;
  inst_.manager->submit(exposure_ps_);
}

float Film::auto_exposure_read()
{
  if (!use_auto_exposure_) {
    return 1.0f;
  }
  GPU_memory_barrier(GPU_BARRIER_BUFFER_UPDATE);
  exposure_buf_.read();
  if (exposure_buf_[EXPOSURE_SLOT_VALID] == 0u) {
    return 1.0f;
  }
  float linear;
  memcpy(&linear, &exposure_buf_[EXPOSURE_SLOT_LINEAR], sizeof(float));
  return linear;
}

void Film::write_viewport_compositor_passes()
{
  const DRWContext *draw_ctx = inst_.draw_ctx;
  use_mist_pass_ = draw_ctx != nullptr && draw_ctx->viewport != nullptr &&
                   draw_ctx->is_viewport_compositor_enabled() &&
                   bke::compositor::get_used_passes(*inst_.scene, inst_.view_layer)
                       .contains(RE_PASSNAME_MIST);
  if (!use_mist_pass_) {
    return;
  }

  /* EEVEE's mist mapping (Film::sync_mist()): the world settings, else the clip range. */
  const World *world = inst_.scene->world;
  const UniformData &ud = inst_.uniform_data;
  const float clip_near = ud.z_near;
  const float clip_far = ud.z_far;
  const float mist_start = world ? world->miststa : clip_near;
  const float mist_distance = max_ff(world ? world->mistdist : fabsf(clip_far - clip_near),
                                     1e-8f);
  float exponent = 1.0f;
  switch (world ? world->mistype : int(WO_MIST_LINEAR)) {
    case WO_MIST_QUADRATIC:
      exponent = 2.0f;
      break;
    case WO_MIST_INVERSE_QUADRATIC:
      exponent = 0.5f;
      break;
    default:
      break;
  }
  const bool is_persp = ud.projectionmat[3][3] == 0.0f;

  /* The compositor expects its passes at the viewport size. */
  draw::TextureFromPool &mist_tx = DRW_viewport_pass_texture_get(RE_PASSNAME_MIST);
  mist_tx.acquire(display_extent_, gpu::TextureFormat::SFLOAT_16);

  PassSimple &pass = mist_ps_;
  pass.init();
  pass.shader_set(inst_.shaders.static_shader_get(SH_FILM_MIST));
  pass.bind_texture("depth_tx", &inst_.render_buffers.depth_tx);
  pass.bind_image("out_mist_img", mist_tx);
  pass.push_constant("mist_params",
                     float4(1.0f / mist_distance,
                            -mist_start / mist_distance,
                            exponent,
                            is_persp ? 1.0f : 0.0f));
  pass.push_constant("ray_scale",
                     float2(1.0f / ud.projectionmat[0][0], 1.0f / ud.projectionmat[1][1]));
  pass.push_constant("z_planes", float2(clip_near, clip_far));
  pass.dispatch(math::divide_ceil(display_extent_, int2(8)));
  pass.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
  inst_.manager->submit(pass);
}

void Film::present(gpu::Texture *final_color_tx)
{
  /* Offline (F12) renders have no viewport; the result is read back from
   * the final texture in GameInstance::render_frame(). */
  if (inst_.draw_ctx == nullptr || inst_.draw_ctx->viewport == nullptr) {
    return;
  }

  present_tx_ = final_color_tx;

  DefaultFramebufferList *dfbl = inst_.draw_ctx->viewport_framebuffer_list_get();
  GPU_framebuffer_bind(dfbl->default_fb);
  inst_.manager->submit(present_ps_);
}

} // namespace blender::eevee_game
