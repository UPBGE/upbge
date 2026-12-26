/* SPDX-FileCopyrightText: 2023 Blender Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_game_view.hh"
#include "eevee_game_instance.hh"

namespace blender::eevee_game {

/* ================================================================
 * init()
 *
 * One-time setup of persistent GPU resources that do not depend on
 * resolution. Currently a no-op beyond storing the view name, but
 * reserved for future per-view GPU buffer allocation.
 * ================================================================ */

void ShadingView::init(const char *name)
{
  name_ = name;
}

/* ================================================================
 * update_view()
 *
 * Synchronises render_view_ with the current frame's camera matrices.
 * Must be called every frame before the first submit: it invalidates the
 * view fingerprint, which is what makes the Manager call
 * GameView::compute_visibility() again.
 *
 * View::sync() takes (view matrix, window matrix) and derives the inverses
 * and the frustum planes itself.
 * ================================================================ */

void ShadingView::update_view()
{
  /* FSR sub-pixel jitter, rasterization only: the camera matrices of the
   * motion vectors stay unjittered, as FSR expects. Pre-multiplying by a clip
   * space translation moves NDC by `jitter` for any projection, since the
   * shift is scaled by w. Zero without FSR. */
  float4x4 winmat = inst_.uniform_data.projectionmat;
  const float2 jitter = inst_.uniform_data.jitter;
  for (int c = 0; c < 4; c++) {
    winmat[c][0] += jitter.x * winmat[c][3];
    winmat[c][1] += jitter.y * winmat[c][3];
  }
  render_view_.sync(inst_.uniform_data.viewmat, winmat);
}

/* ================================================================
 * render_prepass()
 *
 * Depth + velocity prepass. Runs before the G-Buffer fill so the
 * G-Buffer shaders can use DEPTH_EQUAL (no depth write, free early-Z).
 *
 * Two passes, by the outputs of their shaders:
 *   - opaque_layer_.prepass_ps          : depth and object id (prepass_static_fb_)
 *   - opaque_layer_.prepass_velocity_ps : depth, object id and velocity (prepass_fb_)
 *   Forward opaque surfaces write their depth in the two forward prepasses of the same
 *   outputs, right after (the probe captures leave them out); transparent ones never do
 *   (their overlap masks are drawn in the sorted forward pass).
 *
 * The prepass framebuffer attaches depth_tx (write) and vector_tx
 * (write, for FSR3 motion vectors). combined_tx is not attached here —
 * it is bound in the G-Buffer framebuffer in PipelineModule::sync().
 * ================================================================ */

void ShadingView::render_prepass()
{
  prepass_fb_.bind();
  /* EEVEE surface shaders write reversed depth (reverse_z::transform in the
   * vertex stage): 1 = near, 0 = far. Clear to far. */
  GPU_framebuffer_clear_depth(prepass_fb_, 0.0f);
  /* Only moving objects use the velocity variant of the depth shader; the
   * others leave the motion buffer untouched. With a still camera their
   * motion is zero, the clear value. Otherwise they are marked invalid and
   * get the camera motion after the prepass. */
  const double clear_velocity = inst_.pipelines.use_velocity_resolve() ? VELOCITY_INVALID : 0.0;
  GPU_framebuffer_clear_color(prepass_fb_, double4(clear_velocity));
  if (inst_.temporal.enabled()) {
    /* Integer texture: not with the float clear above. 0 is a resource no pixel uses. */
    const uint zero_id = 0;
    GPU_texture_clear(inst_.temporal.object_id_tx(), GPU_DATA_UINT, &zero_id);
  }

  /* Opaque depth, object id and velocity: all materials submit here in sync_mesh().
   * DRW_STATE_WRITE_DEPTH | DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_GREATER_EQUAL set per
   * sub-pass in PipelineModule::material_add(). */
  GPU_debug_group_begin("Prepass.Opaque");
  prepass_static_fb_.bind();
  inst_.manager->submit(inst_.pipelines.prepass_opaque_get(), render_view_);
  inst_.manager->submit(inst_.pipelines.prepass_forward_get(), render_view_);
  prepass_fb_.bind();
  inst_.manager->submit(inst_.pipelines.prepass_opaque_velocity_get(), render_view_);
  inst_.manager->submit(inst_.pipelines.prepass_forward_velocity_get(), render_view_);
  GPU_debug_group_end();

  /* Hi-Z from opaque depth only, so it has to run before the transparent
   * prepass writes into the same buffer: glass must not occlude what is
   * behind it, neither for next frame's culling nor for SSR / SSGI rays. */
  GPU_debug_group_begin("HiZ.Update");
  inst_.manager->submit(inst_.hiz_update_ps_);
  inst_.hiz_buffer.persmat = render_view_.persmat();
  inst_.hiz_buffer.valid = true;
  GPU_debug_group_end();

  inst_.pipelines.render_velocity_resolve(render_view_);
}

/* ================================================================
 * sync()
 *
 * Allocates all resolution-dependent textures used by the post-processing
 * chain. Must be called:
 *   - Once during GameInstance::init() before the first frame.
 *   - Whenever the render or display resolution changes (window resize,
 *     FSR mode change).
 *
 * ================================================================ */

void ShadingView::sync()
{
  const int2 render_res  = inst_.film.render_extent_get();
  const int2 display_res = inst_.film.display_extent_get();

  RenderBuffers &rbufs = inst_.render_buffers;

  /* Usage flags for intermediate post-processing targets:
   *   SHADER_READ  — sampled as a texture by the next pass in the chain.
   *   SHADER_WRITE — written by compute imageStore.
   *   ATTACHMENT   — bound as a framebuffer colour attachment (SMAA raster passes). */
  constexpr eGPUTextureUsage postfx_usage = GPU_TEXTURE_USAGE_SHADER_READ  |
                                            GPU_TEXTURE_USAGE_SHADER_WRITE |
                                            GPU_TEXTURE_USAGE_ATTACHMENT;

  /* postfx_tx_: the other half of the motion blur / DoF ping-pong with
   * combined_tx, render resolution. */
  postfx_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, render_res, postfx_usage);

  /* aa_out_tx_: FXAA/SMAA writes here at render resolution.
   * Separate from postfx_tx_ so SMAA's 3-pass chain has a stable source for each pass. */
  aa_out_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, render_res, postfx_usage);

  /* display_res_tx_: FSR3 upscale output at DISPLAY resolution.
   * Allocated at display_res (not render_res) — this is the larger of the two when
   * FSR is active. When FSR is OFF this equals render_res. */
  display_res_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, display_res, postfx_usage);

  /* Hi-Z pyramid and its single-dispatch down-sample pass. The pass binds
   * the mip views by reference, so it only needs rebuilding here. */
  inst_.hiz_buffer.ensure(render_res);
  {
    HiZBufferPair &hiz = inst_.hiz_buffer;
    PassSimple &pass = inst_.hiz_update_ps_;
    gpu::Shader *sh = inst_.shaders.static_shader_get(SH_HIZ_UPDATE);
    const bool update_mip_0 = true;
    pass.init();
    pass.specialize_constant(sh, "update_mip_0", update_mip_0);
    pass.shader_set(sh);
    pass.bind_ssbo("finished_tile_counter", hiz.tile_counter_);
    pass.bind_texture("depth_tx", &inst_.render_buffers.depth_tx);
    pass.bind_image("out_mip_0", &hiz.mip_ref_[0]);
    pass.bind_image("out_mip_1", &hiz.mip_ref_[1]);
    pass.bind_image("out_mip_2", &hiz.mip_ref_[2]);
    pass.bind_image("out_mip_3", &hiz.mip_ref_[3]);
    pass.bind_image("out_mip_4", &hiz.mip_ref_[4]);
    pass.bind_image("out_mip_5", &hiz.mip_ref_[5]);
    pass.bind_image("out_mip_6", &hiz.mip_ref_[6]);
    pass.dispatch(int3(math::divide_ceil(hiz.tx_.size().xy(), int2(HIZ_GROUP_SIZE)), 1));
    pass.barrier(GPU_BARRIER_TEXTURE_FETCH);
  }

  /* Prepass: depth, object id (HWTAA) and motion vectors (RG16F, read by FSR3 and HWTAA).
   * Attachment indices are the fragment outputs of `eevee_surf_depth`:
   * 0 = normal (unused here), 1 = object id, 2 = velocity. */
  prepass_fb_.ensure(GPU_ATTACHMENT_TEXTURE(rbufs.depth_tx),
                     GPU_ATTACHMENT_NONE,
                     inst_.temporal.enabled() ?
                         GPU_ATTACHMENT_TEXTURE(inst_.temporal.object_id_tx()) :
                         GPU_ATTACHMENT_NONE,
                     GPU_ATTACHMENT_TEXTURE(rbufs.vector_tx));
  prepass_static_fb_.ensure(GPU_ATTACHMENT_TEXTURE(rbufs.depth_tx),
                            GPU_ATTACHMENT_NONE,
                            inst_.temporal.enabled() ?
                                GPU_ATTACHMENT_TEXTURE(inst_.temporal.object_id_tx()) :
                                GPU_ATTACHMENT_NONE);

  /* Combined: HDR color for deferred lighting and forward transparency.
   * Depth is attached because the transparent pass depth tests against the
   * opaque scene; the lighting pass is a full-screen draw with no depth test. */
  combined_fb_.ensure(GPU_ATTACHMENT_TEXTURE(rbufs.depth_tx),
                      GPU_ATTACHMENT_TEXTURE(rbufs.combined_tx));
}

void ShadingView::render_capture_geometry(View &view, int2 extent, bool with_forward)
{
  GPU_debug_group_begin("Capture.Prepass");
  /* Reversed depth, cleared to far. Velocity and object ids are written too, and cleared by
   * the frame's own prepass. */
  prepass_fb_.bind();
  GPU_framebuffer_clear_depth(prepass_fb_, 0.0f);
  prepass_static_fb_.bind();
  GPU_framebuffer_viewport_set(prepass_static_fb_, 0, 0, extent.x, extent.y);
  inst_.manager->submit(inst_.pipelines.prepass_opaque_get(), view);
  /* The forward surfaces have no G-Buffer to light: only the captures that shade them draw
   * their depth. */
  if (with_forward) {
    inst_.manager->submit(inst_.pipelines.prepass_forward_get(), view);
  }
  prepass_fb_.bind();
  GPU_framebuffer_viewport_set(prepass_fb_, 0, 0, extent.x, extent.y);
  inst_.manager->submit(inst_.pipelines.prepass_opaque_velocity_get(), view);
  if (with_forward) {
    inst_.manager->submit(inst_.pipelines.prepass_forward_velocity_get(), view);
  }
  /* The viewport stays with the framebuffer: back to the whole frame. */
  GPU_framebuffer_viewport_reset(prepass_static_fb_);
  GPU_framebuffer_viewport_reset(prepass_fb_);
  GPU_debug_group_end();

  /* The G-Buffer pass adds the emission to combined_tx. */
  combined_fb_.bind();
  GPU_framebuffer_clear_color(combined_fb_, double4(0.0));
  inst_.pipelines.render_capture_gbuffer(view, extent);
}

gpu::Texture *ShadingView::get_final_texture()
{
  return final_tx_;
}

/* ================================================================
 * render()
 * ================================================================ */

void ShadingView::render()
{
  RenderBuffers &rbufs = inst_.render_buffers;

  /* Sync render_view_ with the current frame's camera matrices. */
  update_view();

  /* World lighting maps, only when the world changed. */
  inst_.world.render();
  /* Irradiance grids, after the world lighting their world brick is made from. */
  inst_.volume_probes.update();
  inst_.pipelines.volume_probe_count_set(inst_.volume_probes.grid_count());
  /* Sphere probe captures: they draw in this frame's buffers, before its prepass. */
  inst_.sphere_probes.update();
  inst_.pipelines.sphere_probe_count_set(inst_.sphere_probes.probe_count());
  /* Mirror captures: they draw in this frame's buffers too, with this frame's camera. */
  inst_.planar_probes.update(render_view_);

  /* ================================================================
   * Steps 1 + 2: Culling, Depth/Velocity Prepass, Hi-Z
   *
   * There is no explicit culling call. The first submit() with
   * render_view_ makes the Manager run GameView::compute_visibility(),
   * and every later pass submitted with the same view reuses that result.
   * The Hi-Z pyramid is rebuilt inside render_prepass(). */
  render_prepass();

  /* ================================================================
   * Step 3: Main Rendering Pipeline
   * G-Buffer -> GTAO -> SSGI -> Tiled Deferred Lighting -> Transparent Forward.
   * FIX: was called as pipelines.render(render_view_) — missing combined_fb_ argument. */
  /* Start the frame's color from the background with full transmittance: the world color, or
   * black when the world shader draws it after the lighting. The G-Buffer pass then writes
   * emission with alpha 0 for every covered pixel, and the lighting pass adds on top. */
  combined_fb_.bind();
  GPU_framebuffer_clear_color(combined_fb_, double4(inst_.world.background_clear_color()));

  inst_.pipelines.render(render_view_, combined_fb_);
  inst_.planar_probes.display_draw(render_view_, combined_fb_);

  /* The G-Buffer is fully read by the end of pipelines.render(): release its pool textures, as
   * EEVEE does after its deferred render (eevee_view.cc). Without this, the next frame's
   * gbuffer.acquire() finds the same textures already acquired and bumps their pool user count,
   * tripping the TexturePool::reset() assert. */
  rbufs.gbuffer.release();

  /* ================================================================
   * Step 4: Post-Processing chain
   *
   * combined_tx -> Motion Blur -> Bloom (in place) -> DoF -> AA or FSR3
   *
   * Motion blur and DoF ping-pong between combined_tx and postfx_tx_: a
   * compute pass must never alias its input and output, and a disabled
   * effect writes nothing, so the chain keeps reading its input instead of
   * paying a full-screen copy. Motion blur comes first, as in Blender, where
   * the glare of the compositor blooms the already blurred render. */
  gpu::Texture *color_tx = rbufs.combined_tx;
  auto other_tx = [&]() -> gpu::Texture * {
    return (color_tx == rbufs.combined_tx) ? postfx_tx_ : rbufs.combined_tx;
  };

  if (inst_.motion_blur.enabled()) {
    gpu::Texture *out_tx = other_tx();
    if (inst_.temporal.enabled()) {
      inst_.temporal.motion_blur_begin(color_tx);
    }
    inst_.motion_blur.render(render_view_, color_tx, out_tx);
    color_tx = out_tx;
    if (inst_.temporal.enabled()) {
      inst_.temporal.motion_blur_end(color_tx);
    }
  }

  /* Bloom: build the downsample/upsample pyramid, then additively composite
   * pyramid[0] back onto the color in a single READ_WRITE compute pass. */
  inst_.bloom.render(color_tx);
  inst_.bloom.composite(color_tx);

  if (inst_.dof.enabled()) {
    gpu::Texture *out_tx = other_tx();
    inst_.dof.render(color_tx, out_tx);
    color_tx = out_tx;
  }

  /* Automatic exposure: metered on the HDR image of the frame, applied when presenting. */
  inst_.film.meter_exposure(color_tx);

  /* ================================================================
   * Step 5: Upscaling / Anti-Aliasing */
  if (inst_.temporal.enabled()) {
    /* HWTAA: render resolution in, display resolution out. */
    final_tx_ = inst_.temporal.resolve(color_tx);
  }
  else if (inst_.upscale.is_initialized()) {
    /* FSR3: render resolution in, display resolution out. */
    inst_.upscale.apply_fsr3(color_tx, display_res_tx_, nullptr);
    final_tx_ = display_res_tx_;
  }
  else {
    /* Spatial AA writes aa_out_tx_; with AA off the input is the result. */
    final_tx_ = inst_.pipelines.aa.apply_aa(color_tx, aa_out_tx_, inst_.pipelines.aa_settings);
  }

  /* ================================================================
   * Step 6: Present */
  inst_.film.present(final_tx_);
  inst_.film.write_viewport_compositor_passes();
}

} // namespace blender::eevee_game
