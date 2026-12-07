/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Attribute loaders of the decal materials (eevee_game_surf_decal.bsl.hh): the material is
 * generated as a world geometry, and the local position of its WorldPoint is the coordinate in
 * the decal box.
 */
#pragma once

#include "eevee_geom_types_lib.bsl.hh"
#include "gpu_shader_compat.hh"

/* -------------------------------------------------------------------- */
/** \name Attributes
 *
 * Replace EEVEE's world attribute loaders (eevee_attributes_world_lib.bsl.hh). Included before
 * the node tree, which calls them.
 * \{ */

/* World direction of the box's local X, for the tangent of the UV. Set before attrib_load(). */
float3 g_decal_tangent;

/* The linting unit also holds EEVEE's world loaders (eevee_game_surf_world.bsl.hh). A material
 * never includes both. */
#ifndef EEVEE_GAME_LINT_UNIT

float3 attr_load_orco(WorldPoint point, float4 /*orco*/, int /*index*/)
{
  return point.lP;
}
float4 attr_load_tangent(WorldPoint /*point*/, float4 /*tangent*/, int /*index*/)
{
  return float4(g_decal_tangent, 1.0f);
}
float4 attr_load_float4(WorldPoint point, float4 /*attr*/, int /*index*/)
{
  return float4(point.lP.xy, 0.0f, 1.0f);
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
float3 attr_load_uv(WorldPoint point, float3 /*attr*/, int /*index*/)
{
  return float3(point.lP.xy, 0.0f);
}

#endif

/** \} */
