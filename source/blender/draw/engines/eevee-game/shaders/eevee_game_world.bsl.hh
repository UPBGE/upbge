/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * World lighting: the L1 spherical harmonics of the captured radiance, the extraction of the
 * sun, the GGX pre-filtering of the cube map mips, and the world harmonics written into the
 * world brick of the irradiance atlas.
 */

#include "eevee_colorspace_lib.bsl.hh"
#include "eevee_defines.hh"
#include "eevee_game_shader_shared.hh"
#include "gpu_shader_compat.hh"
#include "gpu_shader_math_constants.bsl.hh"

namespace eevee_game::world {

/* Direction (not normalized) through the point st in [-1, 1]^2 of a cube face. s runs along the
 * texel columns, t along the rows, as the hardware selects them when sampling (OpenGL table
 * 8.19, same in Vulkan). Faces are the layers +X -X +Y -Y +Z -Z. */
float3 cube_face_direction(int face, float2 st)
{
  switch (face) {
    case 0:
      return float3(1.0f, -st.y, -st.x);
    case 1:
      return float3(-1.0f, -st.y, st.x);
    case 2:
      return float3(st.x, 1.0f, st.y);
    case 3:
      return float3(st.x, -1.0f, -st.y);
    case 4:
      return float3(st.x, -st.y, 1.0f);
    default:
      return float3(-st.x, -st.y, -1.0f);
  }
}

/* -------------------------------------------------------------------- */
/** \name Spherical harmonics
 * \{ */

/* L1 spherical harmonics of the captured radiance, one work group. */
struct SphericalHarmonics {
  [[sampler(0)]] samplerCube radiance_tx;
  [[storage(0, write)]] float4 (&out_sh_buf)[];
  /* Index of the first of the three float4 written. */
  [[push_constant]] const int out_offset;
  [[push_constant]] const float sh_lod;

  [[shared]] float4 sh_r[64];
  [[shared]] float4 sh_g[64];
  [[shared]] float4 sh_b[64];
  [[shared]] float sh_w[64];
};

[[compute, local_size(64)]]
void sh_main([[resource_table]] SphericalHarmonics &srt,
             [[local_invocation_index]] const uint local_invocation_index)
{
  int local_index = int(local_invocation_index);
  const int face_len = WORLD_SH_RES * WORLD_SH_RES;

  float4 acc_r = float4(0.0f);
  float4 acc_g = float4(0.0f);
  float4 acc_b = float4(0.0f);
  float acc_w = 0.0f;
  for (int i = local_index; i < 6 * face_len; i += 64) {
    int face = i / face_len;
    int rem = i - face * face_len;
    int2 texel = int2(rem % WORLD_SH_RES, rem / WORLD_SH_RES);
    float2 st = (float2(texel) + 0.5f) * (2.0f / float(WORLD_SH_RES)) - 1.0f;
    float3 dir = cube_face_direction(face, st);
    /* Solid angle of a texel at st on the unit cube, up to the constant texel area:
     * 1 / (1 + s^2 + t^2)^(3/2). */
    float len_sqr = dot(dir, dir);
    float w = inversesqrt(len_sqr) / len_sqr;
    float3 n = dir * inversesqrt(len_sqr);
    float3 L = textureLod(srt.radiance_tx, n, srt.sh_lod).rgb * w;
    acc_r += float4(1.0f, n) * L.r;
    acc_g += float4(1.0f, n) * L.g;
    acc_b += float4(1.0f, n) * L.b;
    acc_w += w;
  }
  srt.sh_r[local_index] = acc_r;
  srt.sh_g[local_index] = acc_g;
  srt.sh_b[local_index] = acc_b;
  srt.sh_w[local_index] = acc_w;
  barrier();

  if (local_index != 0) {
    return;
  }
  float4 r = float4(0.0f), g = float4(0.0f), b = float4(0.0f);
  float w_sum = 0.0f;
  for (int i = 0; i < 64; i++) {
    r += srt.sh_r[i];
    g += srt.sh_g[i];
    b += srt.sh_b[i];
    w_sum += srt.sh_w[i];
  }
  /* A = c0 / (4 pi), B = c1 / (2 pi), with the integrals 4 pi * sum / w_sum. */
  float4 scale = float4(1.0f, 2.0f, 2.0f, 2.0f) / w_sum;
  srt.out_sh_buf[srt.out_offset + 0] = r * scale;
  srt.out_sh_buf[srt.out_offset + 1] = g * scale;
  srt.out_sh_buf[srt.out_offset + 2] = b * scale;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Sun extraction
 * \{ */

/* Clamps the capture faces in place, sums what it removed. One group. */
struct Sun {
  [[image(0, read_write, SFLOAT_32_32_32_32)]] image2DArray radiance_img;
  [[storage(0, write)]] float4 (&out_sun_buf)[];
  [[push_constant]] const float sun_threshold;
  /* Cube face of layer 0 of the image: one face, or the six from 0. */
  [[push_constant]] const int face_offset;
  /* First of the two float4 written. */
  [[push_constant]] const int out_offset;

  [[shared]] float4 local_radiance[256];
  [[shared]] float4 local_direction[256];
};

[[compute, local_size(256)]]
void sun_main([[resource_table]] Sun &srt, [[local_invocation_index]] const uint local_index)
{
  const int3 image_size = imageSize(srt.radiance_img);
  const int size = image_size.x;
  const int face_texels = size * size;
  const float texel_size = 2.0f / float(size);

  float4 radiance_sum = float4(0.0f);
  float4 direction_sum = float4(0.0f);
  for (int i = int(local_index); i < image_size.z * face_texels; i += 256) {
    int layer = i / face_texels;
    int face = srt.face_offset + layer;
    int2 xy = int2((i % face_texels) % size, (i % face_texels) / size);
    int3 texel = int3(xy, layer);
    float2 st = (float2(xy) + 0.5f) * texel_size - 1.0f;
    float3 D = cube_face_direction(face, st);
    /* Solid angle of the texel: its area over the cube of its distance to the center. */
    float d2 = dot(D, D);
    float solid_angle = texel_size * texel_size / (d2 * sqrt(d2));

    float4 radiance = imageLoad(srt.radiance_img, texel);
    float3 clamped = colorspace::brightness_clamp_max(radiance.rgb, srt.sun_threshold);
    float3 sun = radiance.rgb - clamped;
    if (any(greaterThan(sun, float3(0.0f)))) {
      imageStore(srt.radiance_img, texel, float4(clamped, radiance.a));
      radiance_sum.rgb += sun * solid_angle;
      direction_sum += float4(normalize(D), 1.0f) * (solid_angle * length(sun));
    }
  }

  srt.local_radiance[local_index] = radiance_sum;
  srt.local_direction[local_index] = direction_sum;
  for (uint stride = 128u; stride > 0u; stride >>= 1u) {
    barrier();
    if (local_index < stride) {
      srt.local_radiance[local_index] += srt.local_radiance[local_index + stride];
      srt.local_direction[local_index] += srt.local_direction[local_index + stride];
    }
  }
  barrier();
  if (local_index == 0u) {
    srt.out_sun_buf[srt.out_offset + 0] = srt.local_radiance[0];
    srt.out_sun_buf[srt.out_offset + 1] = srt.local_direction[0];
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Pre-filter
 * \{ */

/* GGX pre-filtering of one mip of the lighting cube map, faces in Z. */
/* The output is 16 bit floats: a sun disc left in the capture (no sun extraction) would be
 * infinite there. */
float3 clamp_to_half(float3 radiance)
{
  return colorspace::brightness_clamp_max(radiance, 65504.0f);
}

struct Prefilter {
  [[sampler(0)]] samplerCube radiance_tx;
  [[image(0, write, SFLOAT_16_16_16_16)]] image2DArray out_img;
  [[push_constant]] const float roughness;
  /* First layer (6 x cube map index) of the radiance array written. */
  [[push_constant]] const int layer_offset;
  /* Solid angle of one texel of the source mip 0. */
  [[push_constant]] const float texel_solid_angle;
};

[[compute, local_size(8, 8, 1)]]
void prefilter_main([[resource_table]] Prefilter &srt,
                    [[global_invocation_id]] const uint3 global_id)
{
  constexpr int sample_count = 32;

  int3 texel = int3(global_id.xyz);
  int2 size = imageSize(srt.out_img).xy;
  /* The faces of this cube map are layers [layer_offset, layer_offset + 6) of the output. */
  if (any(greaterThanEqual(texel.xy, size))) {
    return;
  }
  float2 st = (float2(texel.xy) + 0.5f) / float2(size) * 2.0f - 1.0f;
  float3 N = normalize(cube_face_direction(texel.z, st));

  if (srt.roughness == 0.0f) {
    /* Mirror: the source itself. */
    imageStore(srt.out_img,
               texel + int3(0, 0, srt.layer_offset),
               float4(clamp_to_half(textureLod(srt.radiance_tx, N, 0.0f).rgb), 1.0f));
    return;
  }

  /* Tangent frame around N (Duff et al. 2017). */
  float sign_z = (N.z >= 0.0f) ? 1.0f : -1.0f;
  float a_ = -1.0f / (sign_z + N.z);
  float b_ = N.x * N.y * a_;
  float3 T = float3(1.0f + sign_z * N.x * N.x * a_, sign_z * b_, -sign_z * N.x);
  float3 B = float3(b_, sign_z + N.y * N.y * a_, -N.y);

  float a = srt.roughness * srt.roughness;
  float a2 = a * a;
  float3 sum = float3(0.0f);
  float weight = 0.0f;
  for (int i = 0; i < sample_count; i++) {
    /* Hammersley point set. */
    float u = (float(i) + 0.5f) / float(sample_count);
    float v = float(bitfieldReverse(uint(i))) * 2.3283064e-10f;
    /* GGX distributed half vector. */
    float cos_theta = sqrt((1.0f - v) / (1.0f + (a2 - 1.0f) * v));
    float sin_theta = sqrt(max(1.0f - cos_theta * cos_theta, 0.0f));
    float phi = 2.0f * M_PI * u;
    float3 H = T * (sin_theta * cos(phi)) + B * (sin_theta * sin(phi)) + N * cos_theta;
    float3 L = 2.0f * cos_theta * H - N;
    float NL = dot(N, L);
    if (NL <= 0.0f) {
      continue;
    }
    /* pdf(L) = D(H) NH / (4 VH) = D / 4 with V = N. */
    float d = cos_theta * cos_theta * (a2 - 1.0f) + 1.0f;
    float pdf = a2 / (4.0f * M_PI * d * d);
    float sample_solid_angle = 1.0f / (float(sample_count) * pdf);
    /* One mip up from the matching footprint: smoother at no cost. */
    float lod = max(0.5f * log2(sample_solid_angle / srt.texel_solid_angle) + 1.0f, 0.0f);
    sum += textureLod(srt.radiance_tx, L, lod).rgb * NL;
    weight += NL;
  }
  imageStore(srt.out_img,
             texel + int3(0, 0, srt.layer_offset),
             float4(clamp_to_half(sum / max(weight, 1e-6f)), 1.0f));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Volume probe world brick
 * \{ */

/* The world harmonics written into the world brick of the irradiance atlas, in EEVEE's
 * layout. One brick, one work group. */
struct VolumeProbeWorld {
  [[storage(0, read)]] const float4 (&world_sh_buf)[];
  [[image(0, write, VOLUME_PROBE_FORMAT)]] image3D irradiance_atlas_img;
  [[push_constant]] const int2 brick_atlas_coord;

  void atlas_store(uint3 local_id, float4 sh_coefficient, int layer)
  {
    imageStore(irradiance_atlas_img,
               int3(brick_atlas_coord, layer * IRRADIANCE_GRID_BRICK_SIZE) + int3(local_id),
               sh_coefficient);
  }
};

[[compute,
  local_size(IRRADIANCE_GRID_BRICK_SIZE, IRRADIANCE_GRID_BRICK_SIZE, IRRADIANCE_GRID_BRICK_SIZE)]]
void volume_probe_world_main([[resource_table]] VolumeProbeWorld &srt,
                             [[local_invocation_id]] const uint3 local_id)
{
  /* .x = A, .yzw = B, per channel. */
  float4 r = srt.world_sh_buf[0];
  float4 g = srt.world_sh_buf[1];
  float4 b = srt.world_sh_buf[2];

  const float k0 = 0.282094792f * 4.0f * M_PI;
  const float k1 = 0.488602512f * 2.0f * M_PI;
  srt.atlas_store(local_id, float4(r.x, g.x, b.x, 0.0f) * k0, 0);
  srt.atlas_store(local_id, float4(r.z, g.z, b.z, 0.0f) * -k1, 1);
  srt.atlas_store(local_id, float4(r.w, g.w, b.w, 0.0f) * k1, 2);
  srt.atlas_store(local_id, float4(r.y, g.y, b.y, 0.0f) * -k1, 3);
}

/** \} */

}  // namespace eevee_game::world

PipelineCompute eevee_game_world_sh(eevee_game::world::sh_main);
PipelineCompute eevee_game_world_sun(eevee_game::world::sun_main);
PipelineCompute eevee_game_world_prefilter(eevee_game::world::prefilter_main);
PipelineCompute eevee_game_volume_probe_world(eevee_game::world::volume_probe_world_main);
