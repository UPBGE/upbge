/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Constants of the game engine's shaders that size arrays or work groups: the shaders, their
 * create infos and the C++ side read them, like EEVEE's eevee_defines.hh. Shader constants that
 * size nothing stay defines of the shared headers.
 */

#pragma once

/* Sphere light probes, besides the world in layer 0 of the radiance array. */
[[maybe_unused]] static constexpr int GAME_SPHERE_PROBE_MAX = 15;
/* Planar light probes (mirrors), each a render of the scene per frame. */
[[maybe_unused]] static constexpr int GAME_PLANAR_PROBE_MAX = 16;

/* Automatic exposure (Film): bins of the histogram of log2 luminance. */
[[maybe_unused]] static constexpr int EXPOSURE_BINS = 64;

/* Nested grids around the camera, each with twice the spacing of the previous one: the
 * finest gives the detail of rooms near the camera, the coarsest reaches the GI distance. A
 * probe's linear index is cascade * DDGI_PROBE_COUNT + its index in the cascade. */
[[maybe_unused]] static constexpr int DDGI_CASCADE_COUNT = 3;
/* Texels of the octahedral visibility map of a probe, without its one texel border. */
[[maybe_unused]] static constexpr int DDGI_VISIBILITY_RES = 14;

/* Local shadows: lights a tile keeps, by rank. */
[[maybe_unused]] static constexpr int LOCAL_SHADOW_LAYERS_MAX = 8;

/* Compute groups of the temporal store, reactive and resolve passes. */
[[maybe_unused]] static constexpr int TEMPORAL_GROUP_SIZE = 8;
/* Render texels of the resolve tile per axis: ceil(7 * render scale) + 3, at most 10. */
[[maybe_unused]] static constexpr int TEMPORAL_TILE_MAX = 10;
/* Temporal window: frames at most, float4 rows per frame (age). */
[[maybe_unused]] static constexpr int TEMPORAL_WINDOW_MAX = 16;
[[maybe_unused]] static constexpr int TEMPORAL_AGE_STRIDE = 10;
/* Store pass tile: the group and a one texel border. */
[[maybe_unused]] static constexpr int STORE_TILE_SIZE = TEMPORAL_GROUP_SIZE + 2;
[[maybe_unused]] static constexpr int STORE_TILE_LEN = STORE_TILE_SIZE * STORE_TILE_SIZE;

/* Sort of the gaussian splats: a counting sort of the view depth, in this many bins, by groups of
 * this size; the prefix sum of the bins is one group, each thread summing a slice of them. */
/* Texture slot of the draw order of the splats (the vertex shader reads it). */
[[maybe_unused]] static constexpr int GSPLAT_SORT_ORDER_TEX_SLOT = 20;
[[maybe_unused]] static constexpr int GSPLAT_SORT_BINS = 65536;
[[maybe_unused]] static constexpr int GSPLAT_SORT_GROUP_SIZE = 128;
[[maybe_unused]] static constexpr int GSPLAT_SORT_SCAN_SIZE = 1024;
[[maybe_unused]] static constexpr int GSPLAT_SORT_SCAN_SLICE = GSPLAT_SORT_BINS /
                                                                GSPLAT_SORT_SCAN_SIZE;
