/* SPDX-FileCopyrightText: 2023 Blender Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_game_defines.hh"
#include "GPU_texture.hh"

namespace blender::eevee_game {

struct SSGISettings {
    float intensity = 1.0f;       // Strength of the indirect bounce
    float radius = 2.0f;          // Max distance for screen-space bounces
    float color_saturation = 1.0f; // Boosts or reduces the "bleed" effect
    int quality_steps = 8;        // Ray-marching steps per direction
    int ray_count = 4;            // Rays per half resolution pixel
    bool enabled = true;
};

class SSGIModule {
public:
    SSGIModule(class GameInstance &inst);
    
    void init();
    void sync();
    
    /**
     * Executes SSGI computation.
     * @param scene_color_tx The lighting result from the previous frame or current pass.
     * @param depth_tx Normal/Depth info for geometric validation.
     */
    void render(View &view, gpu::Texture *scene_color_tx, gpu::Texture *depth_tx);

    /* When false the result texture holds nothing meaningful. */
    bool enabled() const { return settings_.enabled; }

    gpu::Texture *get_result() { return ssgi_final_tx_; }

private:
    GameInstance *inst_;
    SSGISettings settings_;
    /* Just turned on: the radiance of the previous frame is out of date, skip one frame. */
    bool radiance_stale_ = false;
    /* Camera of the frame whose radiance is traced, and of the history. */
    /* Last frame's camera, without and with its jitter. */
    float4x4 viewproj_prev_ = float4x4::identity();
    float4x4 radiance_viewproj_prev_ = float4x4::identity();
    /* Rotates the noise of the trace. */
    int frame_ = 0;
    /* The history holds the previous frame's result. */
    bool history_valid_ = false;
    int history_index_ = 0;
    
    // Low-res buffer for the diffuse bounce (SFLOAT_16 for color)
    Texture ssgi_lowres_tx_ = {"ssgi_lowres_tx_"};
    // Spatially filtered buffer
    Texture ssgi_blur_tx_ = {"ssgi_blur_tx_"};
    // Final buffer, temporally accumulated, read by the lighting pass
    Texture ssgi_final_tx_ = {"ssgi_final_tx_"};
    /* Ping-pong: the result of the previous frame, and its linear depth and frame count. */
    Texture history_tx_[2] = {{"ssgi_history_a"}, {"ssgi_history_b"}};
    Texture history_meta_tx_[2] = {{"ssgi_history_meta_a"}, {"ssgi_history_meta_b"}};

    PassSimple ssgi_main_ps_{"SSGI.Compute"};
    PassSimple ssgi_blur_ps_{"SSGI.BilateralBlur"};
    PassSimple ssgi_temporal_ps_{"SSGI.Temporal"};
};

} // namespace blender::eevee_game