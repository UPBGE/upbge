/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Light injection: the radiance each voxel reflects toward each direction its surfaces face.
 * Emission, plus the albedo times the direct light of every light (shadowed by the shadow
 * maps) and the indirect light of the probes of the previous update, which makes the bounces
 * accumulate over the frames. Also marks the occupancy blocks holding a surface.
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_ddgi_inject)

#include "eevee_game_ddgi_lib.glsl"
#include "eevee_game_light_lib.glsl"
#include "eevee_game_voxel_lib.glsl"

void main()
{
  int c = cascade;
  int3 voxel = int3(gl_GlobalInvocationID);
  int3 voxel_res = ddgi_buf.voxel_res;
  if (any(greaterThanEqual(voxel, voxel_res))) {
    return;
  }
  int3 texel = voxel_texel(c, voxel, voxel_res);

  uint faces = texelFetch(voxel_faces_tx, texel, 0).r;
  if (faces == 0u) {
    for (int f = 0; f < DDGI_FACE_COUNT; f++) {
      imageStore(voxel_radiance_img, voxel_radiance_texel(c, voxel, f, voxel_res), uint4(0u));
    }
    return;
  }
  /* voxel_res is a multiple of the block size: the blocks stack as the voxels. */
  imageStore(voxel_block_img, texel / DDGI_VOXEL_BLOCK, uint4(1u));

  float3 albedo = texelFetch(voxel_albedo_tx, texel, 0).rgb;
  float3 emission = rgb9e5_decode(texelFetch(voxel_emission_tx, texel, 0).r);
  float voxel_size = ddgi_voxel_size(c);
  float3 center = ddgi_voxel_origin(c) + (float3(voxel) + 0.5f) * voxel_size;

  for (int f = 0; f < DDGI_FACE_COUNT; f++) {
    uint radiance_packed = 0u;
    if ((faces & (1u << uint(f))) != 0u) {
      float3 N = voxel_face_normal(f);
      /* On the face, where the surface is about. */
      float3 P = center + N * (0.5f * voxel_size);

      float3 direct = float3(0.0f);
      for (int l = 0; l < game_lighting_buf.light_count; l++) {
        GameLightData light = light_buf[l];
        if (light.diffuse_specular == 0u) {
          continue;
        }
        float3 L;
        float3 incoming = light_incoming(light, P, L);
        float cos_theta = dot(N, L);
        if (cos_theta <= 0.0f || all(equal(incoming, float3(0.0f)))) {
          continue;
        }
        if (light.shadow_index >= 0) {
          incoming *= game_light_shadow_world(light, P, N);
        }
        direct += incoming * (cos_theta * M_1_PI * unpackHalf2x16(light.diffuse_specular).x);
      }

      float indirect_weight;
      float3 indirect = ddgi_irradiance(P, N, N, indirect_weight) * indirect_weight;

      radiance_packed = rgb9e5_encode(emission + albedo * (direct + indirect));
    }
    imageStore(
        voxel_radiance_img, voxel_radiance_texel(c, voxel, f, voxel_res), uint4(radiance_packed));
  }
}
