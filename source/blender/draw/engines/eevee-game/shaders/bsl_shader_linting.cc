/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Compile shader files as C++ inside one compilation unit to lint syntax and get IDE integration.
 */

/* Skips the definitions that the shaders of a single material never include together. */
#define EEVEE_GAME_LINT_UNIT

#include "eevee_game_bloom.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_culling.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_ddgi.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_ddgi_common_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_ddgi_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_decal_attributes_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_deferred_light.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_dof.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_exposure.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_film.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_fxaa.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_gi_radiosity_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_geom_gsplat.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_gsplat_sort.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_gtao.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_light_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_lightprobe_display.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_lightprobe_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_local_shadow.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_shadow_bvh_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_shadow_maps.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_shadow_pcf.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_ssgi.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_ssr.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_ssr_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_surf_decal.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_surf_forward.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_surf_voxelize.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_surf_world.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_surface_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_temporal.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_temporal_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_temporal_resolve.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_velocity.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_volume.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_volume_scatter.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_voxel_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_voxel_trace_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_game_world.bsl.hh" /* IWYU pragma: export */

void main() {}
