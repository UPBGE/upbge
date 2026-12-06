/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Attributes of a decal material (eevee_game_surf_decal_frag.glsl), generated as a world
 * material: loaded in the fragment shader, from the point of the decal box the fragment sets.
 */

#include "eevee_geom_types_lib.glsl"
#include "gpu_shader_codegen_lib.glsl"

/* Point in the decal box, (0, 0, 0) to (1, 1, 1), and its X axis in world space. */
float3 g_decal_coord;
float3 g_decal_tangent;

/* The attributes of the material, loaded in the fragment shader (world geometry domain). */
float3 attr_load_orco(WorldPoint /*point*/, float4 /*orco*/, int /*index*/)
{
  return g_decal_coord;
}
float4 attr_load_tangent(WorldPoint /*point*/, float4 /*tangent*/, int /*index*/)
{
  return float4(g_decal_tangent, 1.0f);
}
/* Every other mesh attribute (UV maps by name or the default one, colors) reads the decal UV:
 * the decal has none of its own, and this is how an Image Texture without a vector input, or a
 * UV Map node, maps the image onto the box. */
float4 attr_load_float4(WorldPoint /*point*/, float4 /*attr*/, int /*index*/)
{
  return float4(g_decal_coord.xy, 0.0f, 1.0f);
}
float3 attr_load_float3(WorldPoint /*point*/, float3 /*attr*/, int /*index*/)
{
  return float3(0.0f);
}
float2 attr_load_float2(WorldPoint /*point*/, float2 /*attr*/, int /*index*/)
{
  return float2(0.0f);
}
float attr_load_float(WorldPoint /*point*/, float /*attr*/, int /*index*/)
{
  return 0.0f;
}
float4 attr_load_color(WorldPoint /*point*/, float4 /*attr*/, int /*index*/)
{
  return float4(1.0f);
}
float3 attr_load_uv(WorldPoint /*point*/, float3 /*attr*/, int /*index*/)
{
  return float3(g_decal_coord.xy, 0.0f);
}

