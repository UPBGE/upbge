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
    const bool enabled = !inst_->is_overlay_pass &&
                         (eevee.game_flag &
                          (SCE_EEVEE_GAME_GI_DISABLED | SCE_EEVEE_GAME_SSGI_DISABLED)) == 0;
    radiance_stale_ = enabled && !settings_.enabled;
    settings_.enabled = enabled;
    settings_.ray_count = clamp_i(eevee.fast_gi_ray_count * 2, 2, 16);
    settings_.quality_steps = clamp_i(eevee.fast_gi_step_count, 4, 32);

    int2 display_res = inst_->film.render_extent_get();
    int2 half_res = math::divide_ceil(display_res, int2(2));

    // Allocate Half-Res buffer for the bounce color (RGB16F)
    ssgi_lowres_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, half_res, GPU_TEXTURE_USAGE_SHADER_WRITE | GPU_TEXTURE_USAGE_SHADER_READ);

    // Denoised result, half resolution too: the lighting pass upsamples it.
    const eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_WRITE | GPU_TEXTURE_USAGE_SHADER_READ;
    ssgi_blur_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, half_res, usage);
    ssgi_final_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, half_res, usage);
    for (int i = 0; i < 2; i++) {
        /* A new size has no history. */
        if (history_tx_[i].ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, half_res, usage)) {
            history_valid_ = false;
        }
        if (history_meta_tx_[i].ensure_2d(gpu::TextureFormat::SFLOAT_16_16, half_res, usage)) {
            history_valid_ = false;
        }
    }

}

void SSGIModule::render(View & /*view*/, gpu::Texture *scene_color_tx, gpu::Texture *depth_tx) {
    if (!settings_.enabled) return;

    /* On the first frame and after a camera cut the previous-frame radiance
     * cache (scene_color_tx) contains uninitialised or stale data. Skip the
     * indirect bounce rather than accumulate ghost radiance. The next frame
     * history_valid will be true and SSGI resumes normally. */
    if (!inst_->frame_state.history_valid || radiance_stale_) {
        viewproj_prev_ = inst_->uniform_data.projectionmat * inst_->uniform_data.viewmat;
        radiance_viewproj_prev_ = inst_->jittered(viewproj_prev_);
        /* Clear the output to black so the lighting pass reads zero indirect
         * radiance rather than stale data from the previous frame or uninitialised
         * VRAM. A single compute clear is cheaper than a full render pass. */
        ssgi_final_tx_.clear(float4(0.0f));
        history_valid_ = false;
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
    ssgi_main_ps_.push_constant("ssgi_frame",             frame_++);

    /* Camera data for world-pos reconstruction and reprojection. */
    const float4x4 unjittered = inst_->uniform_data.projectionmat * inst_->uniform_data.viewmat;
    const float4x4 viewproj = inst_->jittered(unjittered);
    const float4x4 vp_inv = math::invert(viewproj);
    ssgi_main_ps_.push_constant("viewprojinv",  vp_inv);
    ssgi_main_ps_.push_constant("viewproj", viewproj);
    /* scene_color_tx is last frame's: its hits are looked up where they were rasterized then. */
    ssgi_main_ps_.push_constant("viewproj_prev", radiance_viewproj_prev_);
    radiance_viewproj_prev_ = viewproj;
    /* The history keeps this frame's pixel grid: a still surface reprojects onto its own texel,
     * so the jitter of this frame on both sides. */
    const float4x4 history_viewproj = inst_->jittered(viewproj_prev_);
    viewproj_prev_ = unjittered;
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
    ssgi_blur_ps_.bind_image("out_ssgi_img", ssgi_blur_tx_);
    ssgi_blur_ps_.push_constant("z_planes",
        float2(inst_->uniform_data.z_near, inst_->uniform_data.z_far));
    ssgi_blur_ps_.dispatch(math::divide_ceil(half_res, int2(8)));
    ssgi_blur_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    inst_->manager->submit(ssgi_blur_ps_);

    // Pass 3: Temporal accumulation at half resolution.
    const int prev = history_index_, next = 1 - history_index_;
    history_index_ = next;
    /* The samples of an F12 render are the same image: a plain average of up to 64 of them. A
     * game frame weighs at least 1/16, so the lighting follows a change within a few frames. */
    const bool image_render = inst_->render_engine_ != nullptr;
    const float max_count = image_render ? 64.0f : 16.0f;
    ssgi_temporal_ps_.init();
    ssgi_temporal_ps_.shader_set(inst_->shaders.static_shader_get(SH_SSGI_TEMPORAL));
    ssgi_temporal_ps_.bind_texture("ssgi_cur_tx", ssgi_blur_tx_);
    ssgi_temporal_ps_.bind_texture("history_tx", history_tx_[prev]);
    ssgi_temporal_ps_.bind_texture("history_meta_tx", history_meta_tx_[prev]);
    ssgi_temporal_ps_.bind_texture("hiz_tx", &inst_->hiz_buffer.front.ref_tx_);
    ssgi_temporal_ps_.bind_image("out_ssgi_img", ssgi_final_tx_);
    ssgi_temporal_ps_.bind_image("out_history_img", history_tx_[next]);
    ssgi_temporal_ps_.bind_image("out_meta_img", history_meta_tx_[next]);
    ssgi_temporal_ps_.push_constant("viewprojinv", vp_inv);
    ssgi_temporal_ps_.push_constant("viewproj_prev", history_viewproj);
    ssgi_temporal_ps_.push_constant("z_planes",
        float2(inst_->uniform_data.z_near, inst_->uniform_data.z_far));
    ssgi_temporal_ps_.push_constant("use_history", history_valid_ ? 1 : 0);
    ssgi_temporal_ps_.push_constant("max_count", max_count);
    ssgi_temporal_ps_.push_constant("clamp_sigma", image_render ? 0.0f : 2.5f);
    ssgi_temporal_ps_.dispatch(math::divide_ceil(half_res, int2(8)));
    /* The lighting pass samples the result right after. */
    ssgi_temporal_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS | GPU_BARRIER_TEXTURE_FETCH);
    inst_->manager->submit(ssgi_temporal_ps_);
    history_valid_ = true;
}

} // namespace blender::eevee_game
