/* SPDX-FileCopyrightText: 2023 Blender Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_game_ssgi.hh"
#include "eevee_game_instance.hh"

#include "DNA_scene_types.h"

namespace blender::eevee_game {

SSGIModule::SSGIModule(GameInstance &inst) : inst_(&inst) {}

void SSGIModule::init() {
    settings_.intensity = 1.0f;
    settings_.radius = 2.0f;
    settings_.quality_steps = 8; 
}

void SSGIModule::sync() {
    /* Quality from EEVEE's Fast GI settings, the closest equivalent: twice its rays per half
     * resolution pixel (its default of 2 gives 4) and its steps. More rays remove the sparkles
     * of small bright emitters, at a cost proportional to the ray count. */
    const SceneEEVEE &eevee = inst_->scene->eevee;
    /* Turned on again: the radiance of the previous frame was not kept while it was off. */
    const bool enabled = (eevee.game_flag & SCE_EEVEE_GAME_GI_DISABLED) == 0;
    radiance_stale_ = enabled && !settings_.enabled;
    settings_.enabled = enabled;
    settings_.ray_count = clamp_i(eevee.fast_gi_ray_count * 2, 2, 16);
    settings_.quality_steps = clamp_i(eevee.fast_gi_step_count, 4, 32);

    int2 display_res = inst_->film.render_extent_get();
    int2 half_res = math::divide_ceil(display_res, int2(2));

    // Allocate Half-Res buffer for the bounce color (RGB16F)
    ssgi_lowres_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, half_res, GPU_TEXTURE_USAGE_SHADER_WRITE | GPU_TEXTURE_USAGE_SHADER_READ);

    // Denoised result, half resolution too: the lighting pass upsamples it.
    ssgi_final_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, half_res, GPU_TEXTURE_USAGE_SHADER_WRITE | GPU_TEXTURE_USAGE_SHADER_READ);

}

void SSGIModule::render(View & /*view*/, gpu::Texture *scene_color_tx, gpu::Texture *depth_tx) {
    if (!settings_.enabled) return;

    /* On the first frame and after a camera cut the previous-frame radiance
     * cache (scene_color_tx) contains uninitialised or stale data. Skip the
     * indirect bounce rather than accumulate ghost radiance. The next frame
     * history_valid will be true and SSGI resumes normally. */
    if (!inst_->frame_state.history_valid || radiance_stale_) {
        viewproj_prev_ = inst_->uniform_data.projectionmat * inst_->uniform_data.viewmat;
        /* Clear the output to black so the lighting pass reads zero indirect
         * radiance rather than stale data from the previous frame or uninitialised
         * VRAM. A single compute clear is cheaper than a full render pass. */
        ssgi_final_tx_.clear(float4(0.0f));
        return;
    }

    // Pass 1: Main Trace (Using Hi-Z)
    // We sample the scene_color_tx (radiance) and "bounce" it based on surface normals
    ssgi_main_ps_.init();
    ssgi_main_ps_.shader_set(inst_->shaders.static_shader_get(SH_SSGI_MAIN));
    ssgi_main_ps_.bind_texture("scene_color_tx", scene_color_tx);
    ssgi_main_ps_.bind_texture("depth_tx", depth_tx);
    /* Shading normals are decoded from the G-Buffer. */
    inst_->render_buffers.gbuffer.bind_resources(ssgi_main_ps_);
    ssgi_main_ps_.bind_texture("hiz_tx", &inst_->hiz_buffer.front.ref_tx_);
    ssgi_main_ps_.bind_image("out_ssgi_img", ssgi_lowres_tx_);
    
    /* Each uniform is declared separately in the GLSL shader */
    ssgi_main_ps_.push_constant("ssgi_intensity",         settings_.intensity);
    ssgi_main_ps_.push_constant("ssgi_radius",            settings_.radius);
    ssgi_main_ps_.push_constant("ssgi_color_saturation",  settings_.color_saturation);
    ssgi_main_ps_.push_constant("ssgi_quality_steps",     settings_.quality_steps);
    ssgi_main_ps_.push_constant("ssgi_ray_count",         settings_.ray_count);

    /* Camera data for world-pos reconstruction and reprojection. */
    const float4x4 vp_inv = math::invert(
        inst_->uniform_data.projectionmat * inst_->uniform_data.viewmat);
    ssgi_main_ps_.push_constant("viewprojinv",  vp_inv);
    const float4x4 viewproj = inst_->uniform_data.projectionmat * inst_->uniform_data.viewmat;
    ssgi_main_ps_.push_constant("viewproj", viewproj);
    /* scene_color_tx is last frame's: its hits are looked up where they were then. */
    ssgi_main_ps_.push_constant("viewproj_prev", viewproj_prev_);
    viewproj_prev_ = viewproj;
    ssgi_main_ps_.push_constant("z_planes",
        float2(inst_->uniform_data.z_near, inst_->uniform_data.z_far));
    ssgi_main_ps_.push_constant("screen_res",   inst_->uniform_data.screen_res);
    /* The Hi-Z texture is padded; screen UVs must be scaled before sampling it. */
    ssgi_main_ps_.push_constant("hiz_uv_scale", inst_->hiz_buffer.uv_scale);
    
    int2 half_res = ssgi_lowres_tx_.size().xy();
    ssgi_main_ps_.dispatch(math::divide_ceil(half_res, int2(8)));
    
    ssgi_main_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    inst_->manager->submit(ssgi_main_ps_);

    // Pass 2: Bilateral blur at half resolution.
    ssgi_blur_ps_.init();
    ssgi_blur_ps_.shader_set(inst_->shaders.static_shader_get(SH_SSGI_BLUR));
    ssgi_blur_ps_.bind_texture("ssgi_lowres_tx", ssgi_lowres_tx_);
    ssgi_blur_ps_.bind_texture("hiz_tx", &inst_->hiz_buffer.front.ref_tx_);
    ssgi_blur_ps_.bind_image("out_ssgi_img", ssgi_final_tx_);
    ssgi_blur_ps_.push_constant("z_planes",
        float2(inst_->uniform_data.z_near, inst_->uniform_data.z_far));
    ssgi_blur_ps_.dispatch(math::divide_ceil(half_res, int2(8)));
    /* The lighting pass samples the result right after. */
    ssgi_blur_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    inst_->manager->submit(ssgi_blur_ps_);
}

} // namespace blender::eevee_game
