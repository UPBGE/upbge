/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Film Present — Final Viewport Blit
 *
 * The last shader in the frame.  Copies the final scene-linear HDR color
 * buffer onto the viewport backbuffer.
 *
 * In game mode there is no multi-sample accumulation (that is EEVEE's job).
 * FSR/SMAA/FXAA have already run before this pass.  There is no tone mapping
 * here: the viewport applies the scene's view transform (Standard, AgX,
 * Filmic, ACES, Khronos PBR Neutral...) and look from Color Management when
 * it draws to the screen, in the editor and in the player alike.
 * This shader performs:
 *
 *   1. Exposure adjustment (linear multiply in HDR space).
 *   2. sRGB gamma encode (only if the swapchain is sRGB-linear i.e. NOT
 *      hardware sRGB — when the framebuffer is hardware sRGB the GPU handles
 *      encoding and we skip this step).
 *
 * This is a fragment shader (not compute) because it writes directly to the
 * viewport framebuffer via rasterization.  The vertex shader is a fullscreen
 * triangle (3 vertices, no VBO needed — gl_VertexID trick).
 *
 * Uniforms:
 *   color_tx        — Final HDR color, RGBA16F.
 *   exposure        — Linear exposure multiplier (default 1.0).
 *   exposure_buf    — Automatic exposure (Film::meter_exposure()), if use_auto_exposure.
 *   do_gamma_encode — 1 = apply sRGB gamma (when hw_srgb == false).
 */

#include "infos/eevee_game_infos.hh"

FRAGMENT_SHADER_CREATE_INFO(eevee_game_film_present)

#include "eevee_reverse_z_lib.glsl"

/* ------------------------------------------------------------------ */
/* sRGB gamma encode.
 * Only applied when the swapchain is NOT a hardware sRGB surface.
 * IEC 61966-2-1 piecewise approximation:
 *   linear ≤ 0.0031308 → 12.92 × linear
 *   linear >  0.0031308 → 1.055 × linear^(1/2.4) - 0.055 */
float3 linear_to_srgb(float3 c)
{
  bool3 cutoff = lessThan(c, float3(0.0031308));
  float3  lo     = 12.92 * c;
  float3  hi     = 1.055 * pow(max(c, float3(0.0031308)), float3(1.0 / 2.4)) - 0.055;
  return mix(hi, lo, float3(cutoff));
}

/* ================================================================== */
/* Main                                                                */
/* ================================================================== */

void main()
{
  /* UV is interpolated from the fullscreen triangle vertex shader.
   * Using a varying avoids the division gl_FragCoord/textureSize which
   * produces a sub-pixel offset when the viewport origin != (0,0) — this
   * happens during split-viewport in the Blender editor and during window
   * resize transitions where the viewport rect lags the texture allocation.
   * The varying comes from the `gpu_fullscreen` vertex stage. */
  float2 uv = screen_uv;

  float4 color = texture(color_tx, uv);

  /* 1. Exposure: linear multiply in scene-linear HDR space.
   * The view transform applied afterwards expects scene-linear input. */
  color.rgb *= exposure;
  /* Automatic exposure, adapted this frame by the exposure passes. The view settings exposure
   * (Color Management) is applied after this by the view transform: the compensation. */
  if (use_auto_exposure != 0) {
    color.rgb *= uintBitsToFloat(exposure_buf[EXPOSURE_SLOT_LINEAR]);
  }

  /* 2. Gamma encode (skipped for hardware sRGB framebuffers). */
  if (do_gamma_encode != 0) {
    color.rgb = linear_to_srgb(color.rgb);
  }

  /* The pipeline carries EEVEE's alpha, transmittance (1 = nothing drawn).
   * The viewport expects coverage, so that the editor background shows
   * through where the scene left the pixel empty. */
  color.a = 1.0 - color.a;

  out_color = color;
  /* The viewport depth, in the standard convention (0 = near), for what reads it after the
   * engine: the culling gate occlusion, 2D filters, debug drawing. Nearest sample, the
   * render resolution can be lower than the viewport one. */
  gl_FragDepth = reverse_z::read(texture(depth_tx, uv).r);
}
