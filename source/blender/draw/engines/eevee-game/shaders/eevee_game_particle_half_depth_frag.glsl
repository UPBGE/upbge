/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Half-resolution depth for the half-resolution transparent particle pass.
 * Each texel keeps the NEAREST of its 2x2 full-resolution depths (reversed Z: the largest
 * value), so particles never show over a foreground edge; the composite upsampling fills the
 * resulting 1-pixel gaps from neighbours that match the full-resolution depth.
 */

#include "infos/eevee_game_infos.hh"

FRAGMENT_SHADER_CREATE_INFO(eevee_game_particle_half_depth)

void main()
{
  int2 size = textureSize(depth_tx, 0);
  int2 base = int2(gl_FragCoord.xy) * 2;
  float d = 0.0f;
  for (int y = 0; y < 2; y++) {
    for (int x = 0; x < 2; x++) {
      d = max(d, texelFetch(depth_tx, min(base + int2(x, y), size - 1), 0).r);
    }
  }
  gl_FragDepth = d;
}
