/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * SMAA passes, the anti-aliasing kept in legacy GLSL (vendored algorithm, one source for the
 * three stages). Names must match ShaderModule::static_shader_name_get() (eevee_game_shader.cc).
 */

#ifdef GPU_SHADER
#  pragma once
#  include "gpu_shader_compat.hh"
#endif

#ifdef GLSL_CPP_STUBS
/* Per-variant defines, so the shader sources also parse as C++. */
#  define SMAA_STAGE 1
#  define SMAA_GLSL_3
#  define SMAA_PRESET_HIGH
#  undef SMAA_RT_METRICS
#  define SMAA_RT_METRICS smaa_rt_metrics
#  define SMAA_LUMA_WEIGHT float4(0.2126f, 0.7152f, 0.0722f, 0.0f)
#endif

#include "gpu_shader_create_info.hh"

/* SMAA: one vertex and one fragment source, three variants selected by
 * SMAA_STAGE. Varyings cannot be arrays, hence offset0..2. */
GPU_SHADER_INTERFACE_INFO(eevee_game_smaa_iface)
SMOOTH(float2, uvs)
SMOOTH(float2, pixcoord)
SMOOTH(float4, offset0)
SMOOTH(float4, offset1)
SMOOTH(float4, offset2)
GPU_SHADER_INTERFACE_END()

GPU_SHADER_CREATE_INFO(eevee_game_smaa_common)
DEFINE("SMAA_GLSL_3")
DEFINE("SMAA_PRESET_HIGH")
DEFINE_VALUE("SMAA_RT_METRICS", "smaa_rt_metrics")
DEFINE_VALUE("SMAA_LUMA_WEIGHT", "float4(0.2126f, 0.7152f, 0.0722f, 0.0f)")
VERTEX_OUT(eevee_game_smaa_iface)
/* float4(1/W, 1/H, W, H) */
PUSH_CONSTANT(float4, smaa_rt_metrics)
VERTEX_SOURCE("eevee_game_smaa_vert.glsl")
FRAGMENT_SOURCE("eevee_game_smaa_frag.glsl")
GPU_SHADER_CREATE_END()

/* Stage 0: luma edge detection. */
GPU_SHADER_CREATE_INFO(eevee_game_smaa_edge)
DO_STATIC_COMPILATION()
DEFINE_VALUE("SMAA_STAGE", "0")
SAMPLER(0, sampler2D, color_tx)
FRAGMENT_OUT(0, float2, out_edges)
ADDITIONAL_INFO(eevee_game_smaa_common)
GPU_SHADER_CREATE_END()

/* Stage 1: blending weight calculation. */
GPU_SHADER_CREATE_INFO(eevee_game_smaa_weight)
DO_STATIC_COMPILATION()
DEFINE_VALUE("SMAA_STAGE", "1")
SAMPLER(0, sampler2D, edges_tx)
SAMPLER(1, sampler2D, area_tx)
SAMPLER(2, sampler2D, search_tx)
FRAGMENT_OUT(0, float4, out_weights)
ADDITIONAL_INFO(eevee_game_smaa_common)
GPU_SHADER_CREATE_END()

/* Stage 2: neighbourhood blending. */
GPU_SHADER_CREATE_INFO(eevee_game_smaa_blend)
DO_STATIC_COMPILATION()
DEFINE_VALUE("SMAA_STAGE", "2")
SAMPLER(0, sampler2D, color_tx)
SAMPLER(1, sampler2D, blend_tx)
FRAGMENT_OUT(0, float4, out_color)
ADDITIONAL_INFO(eevee_game_smaa_common)
GPU_SHADER_CREATE_END()
