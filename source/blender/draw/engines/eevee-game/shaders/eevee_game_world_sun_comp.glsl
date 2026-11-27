/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Sun extraction from the captured world, as EEVEE's sphere probe remap: the radiance above the
 * world sun threshold is taken out of the capture, which keeps the rest for the diffuse and
 * specular world lighting, and becomes a sun light.
 *
 * One work group walks every texel of mip 0 of the six faces, clamps it in place and sums the
 * removed radiance times the solid angle of the texel (an irradiance, the strength of a sun
 * light), plus its direction weighted by the same amount. out_sun_buf[0].rgb is the irradiance,
 * out_sun_buf[1] the weighted direction sum (xyz) and the weight sum (w).
 *
 * Run only when the world changes.
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_world_sun)

#include "eevee_colorspace_lib.glsl"
#include "eevee_game_world_lib.glsl"

shared float4 local_radiance[256];
shared float4 local_direction[256];

void main()
{
  const uint local_index = gl_LocalInvocationIndex;
  const int size = imageSize(radiance_img).x;
  const int face_texels = size * size;
  const float texel_size = 2.0f / float(size);

  float4 radiance_sum = float4(0.0f);
  float4 direction_sum = float4(0.0f);
  for (int i = int(local_index); i < 6 * face_texels; i += 256) {
    int face = i / face_texels;
    int2 xy = int2((i % face_texels) % size, (i % face_texels) / size);
    int3 texel = int3(xy, face);
    float2 st = (float2(xy) + 0.5f) * texel_size - 1.0f;
    float3 D = cube_face_direction(face, st);
    /* Solid angle of the texel: its area over the cube of its distance to the center. */
    float d2 = dot(D, D);
    float solid_angle = texel_size * texel_size / (d2 * sqrt(d2));

    float4 radiance = imageLoad(radiance_img, texel);
    float3 clamped = colorspace_brightness_clamp_max(radiance.rgb, sun_threshold);
    float3 sun = radiance.rgb - clamped;
    if (any(greaterThan(sun, float3(0.0f)))) {
      imageStore(radiance_img, texel, float4(clamped, radiance.a));
      radiance_sum.rgb += sun * solid_angle;
      direction_sum += float4(normalize(D), 1.0f) * (solid_angle * length(sun));
    }
  }

  local_radiance[local_index] = radiance_sum;
  local_direction[local_index] = direction_sum;
  for (uint stride = 128u; stride > 0u; stride >>= 1u) {
    barrier();
    if (local_index < stride) {
      local_radiance[local_index] += local_radiance[local_index + stride];
      local_direction[local_index] += local_direction[local_index + stride];
    }
  }
  barrier();
  if (local_index == 0u) {
    out_sun_buf[0] = local_radiance[0];
    out_sun_buf[1] = local_direction[0];
  }
}
