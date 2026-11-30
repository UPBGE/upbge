/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * World brick of the irradiance atlas, from the world lighting harmonics.
 *
 * The world module stores, per color channel, float4(A, B) with
 *   A = c0 / (4 pi), B = c1 / (2 pi),  c0 = integral of L, c1 = integral of L w,
 * so that a white Lambertian surface reflects A + dot(B, N).
 * EEVEE's atlas holds the L1 coefficients of the radiance in its basis (see
 * `eevee_spherical_harmonics.bsl.hh`): Y00 = k0, Y1 = (-k1 y, k1 z, -k1 x) for
 * (Mn1, M0, Mp1), with k0 = 0.2820948, k1 = 0.4886025. Projecting gives
 *   L0.M0 = k0 c0,  L1.Mn1 = -k1 c1.y,  L1.M0 = k1 c1.z,  L1.Mp1 = -k1 c1.x,
 * and EEVEE's Lambert evaluation of these returns exactly A + dot(B, N). Not de-ringed: the
 * points outside of every grid then get the same light as without grids.
 *
 * One work group writes the whole brick, every texel the same value.
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_volume_probe_world)

#include "gpu_shader_math_constants_lib.glsl"

void atlas_store(float4 sh_coefficient, int layer)
{
  imageStore(irradiance_atlas_img,
             int3(brick_atlas_coord, layer * IRRADIANCE_GRID_BRICK_SIZE) +
                 int3(gl_LocalInvocationID),
             sh_coefficient);
}

void main()
{
  /* .x = A, .yzw = B, per channel. */
  float4 r = world_sh_buf[0];
  float4 g = world_sh_buf[1];
  float4 b = world_sh_buf[2];

  const float k0 = 0.282094792f * 4.0f * M_PI;
  const float k1 = 0.488602512f * 2.0f * M_PI;
  atlas_store(float4(r.x, g.x, b.x, 0.0f) * k0, 0);
  atlas_store(float4(r.z, g.z, b.z, 0.0f) * -k1, 1);
  atlas_store(float4(r.w, g.w, b.w, 0.0f) * k1, 2);
  atlas_store(float4(r.y, g.y, b.y, 0.0f) * -k1, 3);
}
