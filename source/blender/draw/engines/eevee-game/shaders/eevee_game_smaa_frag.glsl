/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * SMAA — Subpixel Morphological Anti-Aliasing
 *
 * Three-pass fragment shader for eevee_game.
 * Controlled by the SMAA_STAGE preprocessor define (set by ShaderCreateInfo).
 *
 *   SMAA_STAGE == 0  EDGE DETECTION
 *     Input:  color_tx (HDR linear RGBA16F after tonemapping to [0,1] LDR).
 *     Output: RG8 edge texture.
 *     Method: Luma-based edge detection (faster than colour-based; equivalent
 *             quality for AA purposes since luma dominates perceived edges).
 *             Luma computed in linear space with Rec.709 coefficients.
 *
 *   SMAA_STAGE == 1  BLENDING WEIGHT CALCULATION
 *     Input:  edges_tx (from stage 0), area_tx, search_tx (look-up tables).
 *     Output: RGBA8 blend weight texture.
 *     SMAA_MAX_SEARCH_STEPS 16 gives good quality at reasonable cost.
 *
 *   SMAA_STAGE == 2  NEIGHBOURHOOD BLENDING
 *     Input:  color_tx, blend_tx (from stage 1).
 *     Output: Anti-aliased colour.
 *     Note: We operate in linear HDR space (not log or gamma) because
 *           eevee_game's SMAA runs before tonemapping or immediately after
 *           FSR output.  Linear blending is correct for HDR content.
 *
 * SMAA configuration:
 *   SMAA_PRESET_HIGH is used (SMAA_MAX_SEARCH_STEPS=16, SMAA_MAX_SEARCH_STEPS_DIAG=8).
 *   For lower-end targets, SMAA_PRESET_MEDIUM (steps=8) can be substituted.
 *
 * Integration notes:
 *   - The vertex shader (eevee_game_smaa_vert.glsl) sets up uvs, pixcoord,
 *     and the offset arrays required by the SMAA lib.
 *   - area_tx and search_tx are static look-up tables loaded once at init.
 *   - The SMAA library header is included from gpu_shader_smaa_lib.glsl
 *     (the same version Workbench uses — no modifications needed).
 */

/* ------------------------------------------------------------------ */
/* SMAA                                                                 */
/* ------------------------------------------------------------------ */

#include "infos/eevee_game_smaa_infos.hh"

/* Adjust according to SMAA_STAGE for C++ compilation. */
FRAGMENT_SHADER_CREATE_INFO(eevee_game_smaa_weight)

/* SMAA_GLSL_3, SMAA_PRESET_HIGH and SMAA_RT_METRICS come from the create info.
 * Edges are found on luma, the cheapest mode and enough for geometric aliasing,
 * perceptual luma of the scene linear HDR input (smaa_luma_edge_detection()). */
#include "gpu_shader_smaa_lib.glsl"

#if SMAA_STAGE == 0
/* SMAA_THRESHOLD is a contrast of perceptual luma, as on a display: on linear luminance it
 * was too high for every dark pixel and SMAA found almost no edge in a dark scene. Rec.709
 * luminance, HDR compressed to [0, 1) (Reinhard), square rooted (gamma 2). */
float smaa_perceptual_luma(float4 color)
{
  float l = max(dot(color.rgb, float3(0.2126f, 0.7152f, 0.0722f)), 0.0f);
  return sqrt(l / (1.0f + l));
}

/* SMAALumaEdgeDetectionPS() of the SMAA library, on perceptual luma. */
float2 smaa_luma_edge_detection(float2 texcoord, float4 offset[3], sampler2D color_tex)
{
  float2 threshold = float2(SMAA_THRESHOLD, SMAA_THRESHOLD);

  float L = smaa_perceptual_luma(SMAASamplePoint(color_tex, texcoord));
  float Lleft = smaa_perceptual_luma(SMAASamplePoint(color_tex, offset[0].xy));
  float Ltop = smaa_perceptual_luma(SMAASamplePoint(color_tex, offset[0].zw));

  float4 delta;
  delta.xy = abs(L - float2(Lleft, Ltop));
  float2 edges = step(threshold, delta.xy);
  if (dot(edges, float2(1.0f, 1.0f)) == 0.0f) {
    return float2(0.0f);
  }

  float Lright = smaa_perceptual_luma(SMAASamplePoint(color_tex, offset[1].xy));
  float Lbottom = smaa_perceptual_luma(SMAASamplePoint(color_tex, offset[1].zw));
  delta.zw = abs(L - float2(Lright, Lbottom));
  float2 max_delta = max(delta.xy, delta.zw);

  float Lleftleft = smaa_perceptual_luma(SMAASamplePoint(color_tex, offset[2].xy));
  float Ltoptop = smaa_perceptual_luma(SMAASamplePoint(color_tex, offset[2].zw));
  delta.zw = abs(float2(Lleft, Ltop) - float2(Lleftleft, Ltoptop));
  max_delta = max(max_delta.xy, delta.zw);
  float final_delta = max(max_delta.x, max_delta.y);

  /* Local contrast adaptation. */
  edges.xy *= step(final_delta, SMAA_LOCAL_CONTRAST_ADAPTATION_FACTOR * delta.xy);
  return edges;
}
#endif

void main()
{
  /* Varyings cannot be arrays. */
  float4 offset[3];
  offset[0] = offset0;
  offset[1] = offset1;
  offset[2] = offset2;

#if SMAA_STAGE == 0
  /* ---- Edge Detection ---- */
  out_edges = smaa_luma_edge_detection(uvs, offset, color_tx);

  /* Discard pixels with no edges to save the weight-pass bandwidth.
   * gpu_discard_fragment() is used rather than `discard` for compatibility
   * with the Blender GPU backend (Metal, Vulkan do not support bare `discard`
   * in a well-defined way without early fragment tests). */
  if (dot(out_edges, float2(1.0)) == 0.0) {
    gpu_discard_fragment();
    return;
  }

#elif SMAA_STAGE == 1
  /* ---- Blend Weight Calculation ---- */
  out_weights = SMAABlendingWeightCalculationPS(uvs,
                                                pixcoord,
                                                offset,
                                                edges_tx,
                                                area_tx,
                                                search_tx,
                                                /* subsample_indices */ float4(0.0));

#elif SMAA_STAGE == 2
  /* ---- Neighbourhood Blending ---- */
  /* Linear HDR blending: SMAA operates in whatever colour space the input
   * is in.  In eevee_game this pass runs after tonemapping on LDR [0,1]
   * data for stage 2.  The linear blend is correct in that space. */
  out_color = SMAANeighborhoodBlendingPS(uvs, offset[0], color_tx, blend_tx);

  /* Clamp negative values that can arise from the bilinear weight blending
   * in HDR content (theoretically impossible in LDR but guard anyway). */
  out_color.rgb = max(out_color.rgb, float3(0.0));

  /* Normalise alpha: game overlays expect either 0 (transparent) or 1 (opaque).
   * SMAA blending can produce fractional alpha near geometry edges; force it. */
  out_color.a = (out_color.a > 0.5) ? 1.0 : 0.0;

#endif
}
