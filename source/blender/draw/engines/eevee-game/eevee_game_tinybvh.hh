/* SPDX-FileCopyrightText: 2026 UPBGE Developers
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee_game
 *
 * Single configuration point for tinybvh (MIT, thirdparty/tinybvh, v1.9.2).
 * TINYBVH_IMPLEMENTATION is defined only in eevee_game_tinybvh.cc.
 *
 * BVH4_CPU is used instead of BVH8_CPU: BVH8 traversal needs AVX2 + FMA, which is
 * above Blender's x86-64 baseline. BVH4 runs on SSE4.2 and on NEON (Android, Apple).
 */

#pragma once

#define NO_DOUBLE_PRECISION_SUPPORT
#define NO_CUSTOM_GEOMETRY
#define NO_VOXEL_SUPPORT

#include "thirdparty/tinybvh/tiny_bvh.h"

#if !defined(BVH_USESSE) && !defined(BVH_USENEON)
#  error "eevee_game GI needs SSE4.2 or NEON for tinybvh BVH4_CPU traversal."
#endif
