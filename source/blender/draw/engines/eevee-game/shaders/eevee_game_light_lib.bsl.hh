/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Game light evaluation shared by the deferred lighting pass and the forward surface shaders:
 * incoming light of one light, its shadow from the atlases, and the GGX lobe. Closure dispatch
 * stays in the callers, which have the closure types from their own libraries.
 */

#include "eevee_defines.hh"
#include "eevee_game_shader_shared.hh"
#include "gpu_shader_compat.hh"
#include "gpu_shader_math_base.bsl.hh"
#include "gpu_shader_math_constants.bsl.hh"

namespace eevee_game {

/* GGX / Trowbridge-Reitz microfacet lobe times N.L, without Fresnel.
 *
 * EEVEE stores the specular color already multiplied by its Fresnel and energy terms (the split
 * sum result is folded into the closure color when the material is evaluated), so the lobe must
 * not apply Fresnel again. EEVEE additionally rescales its lobe to integrate to exactly one; this
 * one integrates to slightly less on rough surfaces, so they come out marginally darker. Cheap,
 * and not visible next to the other approximations here. */
float ggx_lobe(float3 N, float3 L, float3 V, float roughness, float light_size)
{
  float NL = dot(N, L);
  if (NL <= 0.0f) {
    return 0.0f;
  }
  float NV = max(dot(N, V), 1e-4f);
  float3 H = normalize(L + V);
  float NH = clamp(dot(N, H), 0.0f, 1.0f);

  /* Perceptual roughness squared, floored: a perfect mirror has an infinitely narrow lobe that a
   * punctual light can never hit. */
  float a = max(roughness * roughness, 2e-3f);
  float a2 = a * a;

  /* D: fraction of microfacets whose normal is H, seen through the disc of the light rather than
   * a point: the lobe widened by a third of the sine of the light's angular radius (Karis 2013,
   * "Real Shading in Unreal Engine 4", eq. 10). D integrates to one at any width, so a large
   * light spreads its highlight and dims it instead of adding energy. The visibility term keeps
   * the surface's own roughness. */
  float a_light = min(a + light_size * (1.0f / 3.0f), 1.0f);
  float a2_light = a_light * a_light;
  float d = (NH * a2_light - NH) * NH + 1.0f;
  float D = a2_light / (M_PI * d * d);

  /* Height correlated Smith visibility, with the 1 / (4 NL NV) of the microfacet BRDF already
   * folded in. */
  float vis_v = NL * sqrt(NV * (NV - NV * a2) + a2);
  float vis_l = NV * sqrt(NL * (NL - NL * a2) + a2);
  float vis = 0.5f / max(vis_v + vis_l, 1e-5f);

  return D * vis * NL;
}

/* Hemispherical reflectance of the single scattering of Oren-Nayar at a cosine (Portsmouth 2024,
 * eq. 13): EEVEE's OrenNayar::E. */
float oren_nayar_albedo(float cos_theta, float A, float B)
{
  float G;
  if (cos_theta < 1e-6f) {
    G = (M_PI_2 - 2.0f / 3.0f) - cos_theta;
  }
  else {
    float sin_t = sin_from_cos(cos_theta);
    float theta = acos(clamp(cos_theta, -1.0f, 1.0f));
    G = sin_t * (theta - 2.0f / 3.0f - sin_t * cos_theta) +
        2.0f / 3.0f * (sin_t / cos_theta) * (1.0f - sin_t * sin_t * sin_t);
  }
  return A + B * M_1_PI * G;
}

/* Oren-Nayar diffuse lobe times N.L: the single and multiple scattering terms of EEVEE's
 * OrenNayar, so a Diffuse BSDF with roughness and the Diffuse Roughness of the Principled BSDF
 * shade as in EEVEE. The color is already in the closure. */
float oren_nayar_lobe(float3 N, float3 L, float3 V, float roughness)
{
  float NL = dot(N, L);
  if (NL <= 0.0f) {
    return 0.0f;
  }
  float NV = max(dot(N, V), 0.0f);
  float A = 1.0f / (1.0f + (0.5f - 2.0f / 3.0f * M_1_PI) * roughness);
  float B = roughness * A;

  float s = dot(L, V) - NL * NV;
  float s_over_t = (s > 0.0f) ? s / (max(NL, NV) + 1e-30f) : s;
  float single_scatter = A + B * s_over_t;

  /* The energy the single scattering loses, given back. */
  float Eavg = A + ((2.0f - 5.6f * M_1_PI) / 3.0f) * B;
  float denom = 1.0f - Eavg;
  float multi_scatter = 0.0f;
  if (abs(denom) > 1e-8f) {
    multi_scatter = (1.0f - oren_nayar_albedo(NV, A, B)) * (1.0f - oren_nayar_albedo(NL, A, B)) /
                    denom;
  }

  return (single_scatter + multi_scatter) * NL * M_1_PI;
}

/* Sheen lobe times N.L: the microfiber distribution of Estevez and Kulla (2017) with the
 * Neubelt visibility. EEVEE evaluates the sheen of Zeltner et al. (2022) from a lookup table,
 * a fit of the same fabric model that the pass has no slot to bind; this one has the same
 * grazing brightening and is marginally darker at the normal. */
float sheen_lobe(float3 N, float3 L, float3 V, float roughness)
{
  float NL = dot(N, L);
  if (NL <= 0.0f) {
    return 0.0f;
  }
  float NV = max(dot(N, V), 1e-4f);
  float3 H = normalize(L + V);
  float NH = clamp(dot(N, H), 0.0f, 1.0f);

  float inv_alpha = 1.0f / max(roughness, 0.07f);
  float sin_h = sin_from_cos(NH);
  float D = (2.0f + inv_alpha) * pow(sin_h, inv_alpha) * (0.5f * M_1_PI);
  float vis = 1.0f / (4.0f * (NL + NV - NL * NV));

  return D * vis * NL;
}

/* Light arriving at P from one light: direction towards the light, the irradiance on a surface
 * facing it, and the sine of the angular radius of the emitter seen from P. The color is already
 * the intensity (see GameLightData::color). */
float3 light_incoming(GameLightData light, float3 P, float3 &L, float &size)
{
  if (light.type == LIGHT_TYPE_SUN) {
    L = -float3(light.direction);
    size = light.radius;
    return light.color;
  }

  float3 to_light = float3(light.position) - P;
  float dist_sqr = max(dot(to_light, to_light), 1e-4f);
  float inv_dist = inversesqrt(dist_sqr);
  L = to_light * inv_dist;
  size = min(light.radius * inv_dist, 1.0f);

  /* Inverse square falloff, windowed so it reaches exactly zero at the light's range. A bounded
   * light is what lets it be culled later. */
  float range_sqr = light.attenuation * light.attenuation;
  float window = clamp(1.0f - square(dist_sqr / max(range_sqr, 1e-4f)), 0.0f, 1.0f);
  float falloff = square(window) / dist_sqr;

  if (light.type == LIGHT_TYPE_SPOT) {
    /* EEVEE's cone, smoothstep((cos(theta) - cos_outer) / band), written in 1 - cos units where
     * the halves are precise. */
    float2 spot = unpackHalf2x16(light.spot_shape);
    float x = 1.0f - dot(-L, float3(light.direction));
    falloff *= smoothstep(0.0f, 1.0f, (spot.x - x) / max(spot.y, 1e-7f));
  }
  else if (light.type == LIGHT_TYPE_AREA_RECT || light.type == LIGHT_TYPE_AREA_ELLIPSE) {
    /* One sided Lambertian panel seen from far enough to be its center: I(theta) = I0 cos(theta),
     * I0 in the color. Near a large panel this overestimates, the real emitter being spread
     * out. */
    falloff *= max(dot(-L, float3(light.direction)), 0.0f);
  }

  return float3(light.color) * falloff;
}

float3 light_incoming(GameLightData light, float3 P, float3 &L)
{
  float size;
  return light_incoming(light, P, L, size);
}

/* Interleaved gradient noise (Jimenez 2014). */
float shadow_ign(float2 px)
{
  return fract(52.9829189f * fract(dot(px, float2(0.06711056f, 0.00583715f))));
}

/* Depth compare of a shadow atlas, as the nearest compare sampler did it (BSL has no compare
 * samplers): lit when the reversed depth of the texel is at least tap.z (LEQUAL). */
float shadow_compare(sampler2DDepth atlas_tx, float3 tap)
{
  return step(tap.z, textureLod(atlas_tx, tap.xy, 0.0f).r);
}

float2 shadow_vogel_disk(int i, int n, float phi)
{
  float r = sqrt((float(i) + 0.5f) / float(n));
  float theta = float(i) * 2.39996323f + phi;
  return r * float2(cos(theta), sin(theta));
}

/* Game light list and shadow faces. The slots are those EEVEE's light and shadow data reserve:
 * the forward surface shaders get their material resources allocated around EEVEE's forward
 * interface, these slots are free there. */
struct LightData {
  [[uniform(SPHERE_PROBE_BUF_SLOT)]] const GameLightingData &game_lighting_buf;
  [[storage(LIGHT_BUF_SLOT, read)]] const GameLightData (&light_buf)[];
  [[storage(LIGHT_ZBIN_BUF_SLOT, read)]] const uint (&light_tile_mask_buf)[];
  [[storage(LIGHT_TILE_BUF_SLOT, read)]] const GameShadowTileData (&shadow_tile_buf)[];
  /* Bound without a compare: see shadow_compare(). */
  [[sampler(SHADOW_TILEMAPS_TEX_SLOT)]] sampler2DDepth shadow_static_atlas;
  [[sampler(SHADOW_ATLAS_TEX_SLOT)]] sampler2DDepth shadow_dynamic_atlas;
  /* World and sphere probe lighting: GGX pre-filtered radiance per mip, one cube map per layer,
   * the world's in layer 0; the L1 spherical harmonics of the world diffuse radiance, one float4
   * per channel. The slots of EEVEE's own probe inputs. */
  [[sampler(SPHERE_PROBE_TEX_SLOT)]] samplerCubeArray probe_radiance_tx;
  [[storage(IRRADIANCE_BRICK_BUF_SLOT, read)]] const float4 (&world_sh_buf)[];

  /* World light reaching a Lambertian surface of normal N, as the radiance a white diffuse
   * surface reflects: L1 spherical harmonics, clamped because a strongly directional sky rings
   * below zero on the far side. */
  float3 world_diffuse(float3 N) const
  {
    float4 n = float4(1.0f, N);
    return max(float3(dot(world_sh_buf[0], n), dot(world_sh_buf[1], n), dot(world_sh_buf[2], n)),
               float3(0.0f));
  }

  /* Radiance of layer `layer` of the probe radiance array seen in direction R, pre-filtered for
   * the GGX lobe of the given perceptual roughness. */
  float3 probe_specular(int layer, float3 R, float roughness) const
  {
    return textureLod(probe_radiance_tx, float4(R, float(layer)), roughness * WORLD_CUBE_LOD_MAX)
        .rgb;
  }

  /* World radiance seen in the mirror direction R, pre-filtered for the GGX lobe of the given
   * perceptual roughness. */
  float3 world_specular(float3 R, float roughness) const
  {
    return probe_specular(0, R, roughness);
  }

  /* First word of the light mask of the screen tile holding a fragment. The set bits of the
   * `word_count` words from there are the lights to walk. */
  int light_tile_mask_base(float2 frag_coord) const
  {
    int2 tile = int2(frag_coord) / LIGHT_TILE_SIZE;
    return (tile.y * game_lighting_buf.tile_count.x + tile.x) * game_lighting_buf.word_count;
  }

  int2 atlas_size(int atlas) const
  {
    return (atlas == 0) ? textureSize(shadow_static_atlas, 0) :
                          textureSize(shadow_dynamic_atlas, 0);
  }

  /* Compare of the atlas `atlas`: occluded fraction of the bilinear footprint. */
  float atlas_compare(int atlas, float3 tap) const
  {
    return (atlas == 0) ? shadow_compare(shadow_static_atlas, tap) :
                          shadow_compare(shadow_dynamic_atlas, tap);
  }

  /* Lit fraction of P in one shadow face: fixed PCF, 3x3 to 9x9. dist is the distance to the
   * light for a perspective face (texel size grows with it), ignored for an orthographic
   * cascade. */
  float shadow_tile_sample(int tile_index, float3 P, float3 N, float dist) const
  {
    GameShadowTileData tile = shadow_tile_buf[tile_index];
    bool is_ortho = tile.view_proj[3][3] == 1.0f;

    /* Normal offset of 1.5 texels measured at the receiver, plus the kernel's half width past
     * the 3x3 one. It removes acne without a depth bias that would detach contact shadows. */
    float texel_world = tile.texel_scale * (is_ortho ? 1.0f : dist);
    float offset = 0.5f + float(max(game_lighting_buf.shadow_pcf_kernel, 1));
    float4 clip = tile.view_proj * float4(P + N * (offset * texel_world), 1.0f);
    if (clip.w <= 0.0f) {
      return 1.0f;
    }
    float3 ndc = clip.xyz / clip.w;
    if (any(greaterThan(abs(ndc.xy), float2(1.0f)))) {
      /* Outside the spot cone or the cascade: the cone falloff or the cascade selection already
       * handled it. */
      return 1.0f;
    }

    float2 texel = 1.0f / float2(atlas_size(tile.atlas));
    float2 uv = tile.atlas_rect.xy + (ndc.xy * 0.5f + 0.5f) * tile.atlas_rect.zw;
    /* Taps stay inside the face, the guard band covers the footprint. */
    float2 lo = tile.atlas_rect.xy + 0.5f * texel;
    float2 hi = tile.atlas_rect.xy + tile.atlas_rect.zw - 0.5f * texel;
    /* The atlas holds reversed depth (1 = near the light). */
    float ref = 0.5f - 0.5f * ndc.z;

    /* `ref <= stored` (LEQUAL) holds where something at least as near as the receiver was drawn:
     * the occluded case. Explicit LOD: the atlas choice makes the control flow non uniform.
     * (2 k + 1)^2 taps one texel apart, k from the user's filter size. */
    int k = game_lighting_buf.shadow_pcf_kernel;
    float occluded = 0.0f;
    for (int y = -k; y <= k; y++) {
      for (int x = -k; x <= k; x++) {
        occluded += atlas_compare(tile.atlas,
                                  float3(clamp(uv + float2(x, y) * texel, lo, hi), ref));
      }
    }
    float side = float(2 * k + 1);
    return 1.0f - occluded / (side * side);
  }

  /* Step offset of the planar reflection march of a pixel, in [0, 1): turns every frame under a
   * temporal resolve, else a still dither. */
  float planar_noise(float2 frag_coord) const
  {
    float f = float(game_lighting_buf.shadow_noise_frame);
    return shadow_ign(frag_coord + 0.5f + float2(f * 5.588238f, f * 7.0f));
  }

  /* Rotation of the soft shadow sample disks of a pixel: turns every frame under a temporal
   * resolve, else a still dither. */
  float shadow_noise_phi(float2 frag_coord) const
  {
    float f = float(game_lighting_buf.shadow_noise_frame);
    return shadow_ign(frag_coord + float2(f * 5.588238f, f * 7.0f)) * 6.28318530718f;
  }

  /* Shadow face of a shadowed light (shadow_index >= 0) holding P, or -1 past the sun's shadow
   * distance. view_depth is the positive view space depth of P, used to pick the sun
   * cascade. */
  int shadow_tile(GameLightData light, float3 P, float view_depth) const
  {
    if (light.type == LIGHT_TYPE_SUN) {
      /* Four cascades, the first whose split covers the depth. */
      for (int c = 0; c < 4; c++) {
        int tile_index = light.shadow_index + c;
        if (view_depth < shadow_tile_buf[tile_index].split_depth) {
          return tile_index;
        }
      }
      return -1;
    }

    float3 to_p = P - float3(light.position);
    int tile_index = light.shadow_index;
    if (light.type != LIGHT_TYPE_SPOT) {
      /* Point and area lights: cube faces ordered +X -X +Y -Y +Z -Z. An area light skips the
       * faces behind it, which no lit point selects. */
      float3 a = abs(to_p);
      int face;
      if (a.x >= a.y && a.x >= a.z) {
        face = (to_p.x > 0.0f) ? 0 : 1;
      }
      else if (a.y >= a.z) {
        face = (to_p.y > 0.0f) ? 2 : 3;
      }
      else {
        face = (to_p.z > 0.0f) ? 4 : 5;
      }
      tile_index += face;
    }
    return tile_index;
  }

  /* Lit fraction of P for a shadowed light (shadow_index >= 0). */
  float shadow(GameLightData light, float3 P, float3 N, float view_depth) const
  {
    int tile_index = shadow_tile(light, P, view_depth);
    if (tile_index < 0) {
      return 1.0f;
    }
    if (light.type != LIGHT_TYPE_SUN) {
      /* Bias: the receiver moves toward the light, which removes the self shadowing of surfaces
       * at a grazing angle or with layers closer than the normal offset. */
      float3 to_light = float3(light.position) - P;
      float dist = length(to_light);
      float bias = shadow_tile_buf[tile_index].bias;
      return shadow_tile_sample(
          tile_index, P + to_light * (min(bias, dist * 0.5f) / max(dist, 1e-6f)), N, dist);
    }
    float shadow = shadow_tile_sample(tile_index, P, N, 0.0f);
    /* Over the end of its range a cascade fades into the next one, the last into no shadow: the
     * texel size jumps by the split ratio there, and a seam shows where a blend does not. Two
     * lookups in the band only. */
    float split = shadow_tile_buf[tile_index].split_depth;
    float blend = clamp((view_depth / split - (1.0f - SHADOW_CASCADE_BLEND)) *
                            (1.0f / SHADOW_CASCADE_BLEND),
                        0.0f,
                        1.0f);
    if (blend > 0.0f) {
      float next = (tile_index < light.shadow_index + 3) ?
                       shadow_tile_sample(tile_index + 1, P, N, 0.0f) :
                       1.0f;
      shadow = mix(shadow, next, blend);
    }
    return shadow;
  }

  /* Whether a light's shadow is filtered by the local soft shadow pass: a shadowed local light
   * with a soft filter (its tiles say which). The sun is soft in its own mask, the hard (PCF)
   * ones are filtered where they are read. */
  bool has_local_soft_shadow(GameLightData light) const
  {
    return light.shadow_index >= 0 && light.type != LIGHT_TYPE_SUN &&
           shadow_tile_buf[light.shadow_index].soft_filter != SHADOW_FILTER_HARD;
  }

  /* Lit fraction of a point anywhere in the world, not only in the camera's view (the voxels of
   * the dynamic global illumination): the sun picks the first cascade whose box contains P
   * instead of the one of its view depth, the cascades are fitted to the view frustum and the
   * point may be behind the camera. Past every cascade, lit. */
  float shadow_world(GameLightData light, float3 P, float3 N) const
  {
    if (light.type != LIGHT_TYPE_SUN) {
      return shadow(light, P, N, 0.0f);
    }
    for (int c = 0; c < 4; c++) {
      int tile_index = light.shadow_index + c;
      float4 clip = shadow_tile_buf[tile_index].view_proj * float4(P, 1.0f);
      if (all(lessThan(abs(clip.xyz), float3(0.98f)))) {
        return shadow_tile_sample(tile_index, P, N, 0.0f);
      }
    }
    return 1.0f;
  }

  /* Same for a point in a medium: one bilinear compare and no normal offset. There is no surface
   * to get acne on, and a froxel is far larger than the 3x3 kernel anyway; this is the cost of
   * every light in every froxel. */
  float shadow_volume(GameLightData light, float3 P, float view_depth) const
  {
    int tile_index = shadow_tile(light, P, view_depth);
    if (tile_index < 0) {
      return 1.0f;
    }
    GameShadowTileData tile = shadow_tile_buf[tile_index];
    float4 clip = tile.view_proj * float4(P, 1.0f);
    if (clip.w <= 0.0f) {
      return 1.0f;
    }
    float3 ndc = clip.xyz / clip.w;
    if (any(greaterThan(abs(ndc.xy), float2(1.0f)))) {
      return 1.0f;
    }
    float3 tap = float3(tile.atlas_rect.xy + (ndc.xy * 0.5f + 0.5f) * tile.atlas_rect.zw,
                        0.5f - 0.5f * ndc.z);
    return 1.0f - atlas_compare(tile.atlas, tap);
  }
};

/* -------------------------------------------------------------------- */
/** \name Soft shadows of the local lights
 *
 * Percentage-closer soft shadows. They need the atlases without the compare, bound by the
 * deferred lighting and the local soft shadow pass only.
 * \{ */

#define PUNCTUAL_PCSS_MAX_RADIUS 16.0f

/* Variance filter of a local light's face: the exponential variance shadow map moments of its
 * atlas (half resolution, linear distance over the far plane, see the local moments pass in
 * eevee_game_shadow_maps.bsl.hh), read at the mip level whose bilinear footprint is the penumbra
 * disk, four taps half a texel apart; Chebyshev bounds the lit fraction.
 *
 * The cube faces are packed side by side and are no power of two wide: a coarse texel straddles
 * two faces. Only levels whose texels fit five times in the face are read, and the taps stay two
 * texels of that level inside the face, where every texel they reach is the face's own. */
#define LOCAL_EVSM_BLEED_CUT 0.2f
#define LOCAL_EVSM_MIN_SIGMA 1e-4f

/* Variance filter of the local lights. The moments hold the radial distance from the light over
 * the face corner's distance (the same for the six faces of a cube), so a footprint crossing a
 * cube face edge reads on in the next face. Cube faces are a multiple of 64 (static) or 32
 * (dynamic) atlas texels at aligned origins: no texel of the mip levels the filter reads mixes
 * two faces. */
struct LocalFace {
  float3 light_pos;
  /* Light to the face's texel through NDC (x, y): x ray_x + y ray_y + F. */
  float3 ray_x;
  float3 ray_y;
  float3 F;
  /* First face of the cube in the tile buffer, -1 for a spot light. */
  int cube_base;
};

/* Chebyshev upper bound of the lit fraction for the warped receiver depth `w_r`, given the mean
 * moments `m`. `receiver_var` is the variance the receiver's own slope adds over the footprint:
 * the receiver is in the moments too, and that spread is not an occluder (it is what leaks light
 * next to a contact, where the occluder is barely in front of the receiver). */
float shadow_local_chebyshev(float2 m, float w_r, float receiver_var, float c)
{
  if (w_r <= m.x) {
    return 1.0f;
  }
  float sigma = c * w_r * LOCAL_EVSM_MIN_SIGMA;
  float variance = max(m.y - m.x * m.x - receiver_var, sigma * sigma);
  float delta = w_r - m.x;
  return variance / (variance + delta * delta);
}

struct SoftShadowData {
  [[sampler(9)]] sampler2DDepth shadow_static_atlas_depth;
  [[sampler(10)]] sampler2DDepth shadow_dynamic_atlas_depth;
  /* EVSM moments of the atlases (half resolution, mips): the variance soft filter. */
  [[sampler(11)]] sampler2D shadow_static_moments_tx;
  [[sampler(13)]] sampler2D shadow_dynamic_moments_tx;

  float2 moments_fetch(int atlas, float2 uv, float lod) const
  {
    return (atlas == 0) ? textureLod(shadow_static_moments_tx, uv, lod).rg :
                          textureLod(shadow_dynamic_moments_tx, uv, lod).rg;
  }

  int2 moments_size(int atlas) const
  {
    return (atlas == 0) ? textureSize(shadow_static_moments_tx, 0) :
                          textureSize(shadow_dynamic_moments_tx, 0);
  }

  /* Moments at `uv` (atlas UV of `tile`) at mip `lod`, through the neighbor face of a cube when
   * the point is past the edge of `tile`'s face. */
  float2 local_moments_tap(const LightData &lights,
                           int atlas,
                           GameShadowTileData tile,
                           LocalFace face,
                           float2 uv,
                           float2 lod_texel,
                           float lod) const
  {
    /* Inside: the centers of the face's own edge texels of the level. */
    float2 lo = tile.atlas_rect.xy + 0.5f * lod_texel;
    float2 hi = tile.atlas_rect.xy + tile.atlas_rect.zw - 0.5f * lod_texel;
    bool inside = all(greaterThanEqual(uv, tile.atlas_rect.xy)) &&
                  all(lessThanEqual(uv, tile.atlas_rect.xy + tile.atlas_rect.zw));
    if (!inside && face.cube_base >= 0) {
      float2 ndc = (uv - tile.atlas_rect.xy) / tile.atlas_rect.zw * 2.0f - 1.0f;
      float3 dir = ndc.x * face.ray_x + ndc.y * face.ray_y + face.F;
      float3 ad = abs(dir);
      int f = (ad.x >= ad.y && ad.x >= ad.z) ? ((dir.x > 0.0f) ? 0 : 1) :
              (ad.y >= ad.z)                 ? ((dir.y > 0.0f) ? 2 : 3) :
                                               ((dir.z > 0.0f) ? 4 : 5);
      tile = lights.shadow_tile_buf[face.cube_base + f];
      float4 clip = tile.view_proj * float4(face.light_pos + dir, 1.0f);
      uv = tile.atlas_rect.xy + (clip.xy / clip.w * 0.5f + 0.5f) * tile.atlas_rect.zw;
      lo = tile.atlas_rect.xy + 0.5f * lod_texel;
      hi = tile.atlas_rect.xy + tile.atlas_rect.zw - 0.5f * lod_texel;
    }
    return moments_fetch(atlas, clamp(uv, lo, hi), lod);
  }

  /* Mean EVSM moments over a footprint of about `radius_texels` atlas texels around `uv`, read
   * from the mip level of that width. Returns the moments and, in zw, the footprint width in
   * atlas UV. */
  float4 local_moments(const LightData &lights,
                       GameShadowTileData tile,
                       LocalFace face,
                       float2 uv,
                       float radius_texels) const
  {
    const int atlas = tile.atlas;
    float2 msize = float2(moments_size(atlas));
    float2 atlas_per_moment = 1.0f / msize;
    /* The radius is in atlas texels; the moments are at their own resolution. */
    float atlas_res = float(lights.atlas_size(atlas).x);
    float radius_moments = radius_texels * msize.x / atlas_res;
    float lod = log2(max(radius_moments, 1.0f));
    /* No coarser than a fifth of a face: the aligned levels. */
    float face_moments = tile.atlas_rect.z * msize.x;
    lod = clamp(lod, 0.0f, max(floor(log2(face_moments / 5.0f)), 0.0f));
    if (face.cube_base < 0) {
      /* A spot light has no neighbor face: narrow the footprint near the edges rather than move
       * it (taps half a texel of the level out, bilinear one more). */
      float2 to_lo = (uv - tile.atlas_rect.xy) * msize;
      float2 to_hi = (tile.atlas_rect.xy + tile.atlas_rect.zw - uv) * msize;
      float edge = min(min(to_lo.x, to_lo.y), min(to_hi.x, to_hi.y));
      lod = min(lod, max(log2(max(edge, 1.0f) / 1.5f), 0.0f));
    }
    float2 texel = exp2(lod) * atlas_per_moment;
    float2 m = float2(0.0f);
    for (int i = 0; i < 4; i++) {
      float2 offset = float2((i & 1) != 0 ? 0.5f : -0.5f, (i & 2) != 0 ? 0.5f : -0.5f) * texel;
      m += local_moments_tap(lights, atlas, tile, face, uv + offset, texel, lod);
    }
    return float4(m * 0.25f, 2.0f * texel);
  }

  /* Variance filter of a local light face: Chebyshev over the penumbra footprint, minus the
   * receiver plane's own spread. (Tried: the blocker search from the moments too, as in VSSM; it
   * misreads thin occluders as near blockers over the search footprint, their penumbra blows up
   * and they vanish.) */
  float local_evsm(const LightData &lights,
                   GameShadowTileData tile,
                   LocalFace face,
                   float2 uv,
                   float2 ndc_xy,
                   float2 ndc_per_uv,
                   float2 texel,
                   float3 N,
                   float plane_d,
                   float d_r,
                   float radius_texels,
                   float A,
                   float B) const
  {
    float c = lights.game_lighting_buf.shadow_evsm_exponent;
    /* Radial distance over the corner's: far plane times the corner ray's length. */
    float corner = sqrt(1.0f + dot(face.ray_x, face.ray_x) + dot(face.ray_y, face.ray_y));
    float inv_norm = (A + 1.0f) / (B * corner);
    float3 center_dir = ndc_xy.x * face.ray_x + ndc_xy.y * face.ray_y + face.F;
    float rad_r = d_r * length(center_dir);
    float w_r = exp(c * clamp(rad_r * inv_norm, 0.0f, 1.0f));

    /* Receiver plane slope: its radial distance through the rays one atlas texel away. */
    float2 drad_duv = float2(0.0f);
    for (int a = 0; a < 2; a++) {
      float2 step_ndc = ndc_xy +
                        ((a == 0) ? float2(ndc_per_uv.x, 0.0f) : float2(0.0f, ndc_per_uv.y)) *
                            texel;
      float3 dir = step_ndc.x * face.ray_x + step_ndc.y * face.ray_y + face.F;
      float denom = dot(dir, N);
      float t = (abs(denom) > 1e-4f) ? plane_d / denom : d_r;
      t = clamp(t, d_r * 0.5f, d_r * 2.0f);
      drad_duv[a] = (t * length(dir) - rad_r) / ((a == 0) ? texel.x : texel.y);
    }

    float4 m = local_moments(lights, tile, face, uv, radius_texels);
    /* Variance of a plane over a box footprint: g^2 W^2 / 12 per axis, warped (dw = c w dd). */
    float2 dw = c * w_r * inv_norm * drad_duv * m.zw;
    float receiver_var = dot(dw, dw) * (1.0f / 12.0f);
    float p = shadow_local_chebyshev(m.xy, w_r, receiver_var, c);
    return clamp((p - LOCAL_EVSM_BLEED_CUT) / (1.0f - LOCAL_EVSM_BLEED_CUT), 0.0f, 1.0f);
  }

  /* Lit fraction of P in one perspective face, with a penumbra from an emitter of the given
   * radius at `light_pos`: blocker search, then a filter as wide as the penumbra.
   *
   * The face matrix is P * V with V rigid and a symmetric frustum, so the rows give everything:
   * r0 = P00 R, r1 = P11 U, r3 = -V row 2 (r3.xyz is the face axis F),
   * r2 = A (-r3) + (0, 0, 0, B) with clip w the distance along F and ndc z = -A + B / w.
   *
   * Receiver plane: each tap is the point of the receiver's plane seen through that texel (a ray
   * from the light), and its reference is that point's depth: wide filters on sloped receivers
   * neither self shadow nor need a wide normal offset. */
  float tile_sample_soft(const LightData &lights,
                         int tile_index,
                         int cube_base,
                         float3 light_pos,
                         float emitter_radius,
                         float3 P,
                         float3 N,
                         float dist,
                         float phi) const
  {
    GameShadowTileData tile = lights.shadow_tile_buf[tile_index];

    float texel_world = tile.texel_scale * dist;
    float3 Pb = P + N * (1.5f * texel_world);
    float4 clip = tile.view_proj * float4(Pb, 1.0f);
    if (clip.w <= 0.0f) {
      return 1.0f;
    }
    float3 ndc = clip.xyz / clip.w;
    if (any(greaterThan(abs(ndc.xy), float2(1.0f)))) {
      return 1.0f;
    }

    float4x4 vp = tile.view_proj;
    float3 r0 = float3(vp[0][0], vp[1][0], vp[2][0]);
    float3 r1 = float3(vp[0][1], vp[1][1], vp[2][1]);
    float4 r2 = float4(vp[0][2], vp[1][2], vp[2][2], vp[3][2]);
    float4 r3 = float4(vp[0][3], vp[1][3], vp[2][3], vp[3][3]);
    float A = -dot(r2.xyz, r3.xyz);
    float B = r2.w + A * r3.w;
    float near = B / (A - 1.0f);
    float3 ray_x = r0 / dot(r0, r0);
    float3 ray_y = r1 / dot(r1, r1);
    float3 F = r3.xyz;

    float d_r = clip.w;
    /* Receiver plane through Pb, in "distance along F" per ray. */
    float plane_d = dot(Pb - light_pos, N);

    float2 atlas_size = float2(lights.atlas_size(tile.atlas));
    float2 texel = 1.0f / atlas_size;
    float2 uv = tile.atlas_rect.xy + (ndc.xy * 0.5f + 0.5f) * tile.atlas_rect.zw;
    float2 lo = tile.atlas_rect.xy + 0.5f * texel;
    float2 hi = tile.atlas_rect.xy + tile.atlas_rect.zw - 0.5f * texel;
    /* NDC units per atlas UV unit. */
    float2 ndc_per_uv = 2.0f / tile.atlas_rect.zw;
    /* World texel size at unit distance. */
    float texel_unit = tile.texel_scale;

    /* Largest penumbra: a blocker on the near plane. */
    float search_texels = clamp(
        emitter_radius * (d_r - near) / (d_r * near * texel_unit), 1.0f, PUNCTUAL_PCSS_MAX_RADIUS);

    float blocker_sum = 0.0f;
    float blocker_count = 0.0f;
    for (int i = 0; i < tile.blocker_taps; i++) {
      float2 d = shadow_vogel_disk(i, tile.blocker_taps, phi) * (search_texels * texel);
      float2 tap_ndc = ndc.xy + d * ndc_per_uv;
      float3 dir = tap_ndc.x * ray_x + tap_ndc.y * ray_y + F;
      float denom = dot(dir, N);
      float t = (abs(denom) > 1e-4f) ? plane_d / denom : d_r;
      t = clamp(t, d_r * 0.5f, d_r * 2.0f);
      float ref = 0.5f - 0.5f * (-A + B / t);
      float2 tap = clamp(uv + d, lo, hi);
      /* The atlas depth without the compare. */
      float stored = (tile.atlas == 0) ?
                         texelFetch(shadow_static_atlas_depth, int2(tap * atlas_size), 0).r :
                         texelFetch(shadow_dynamic_atlas_depth, int2(tap * atlas_size), 0).r;
      if (stored > ref) {
        /* Reversed depth to distance along F. */
        blocker_sum += B / ((1.0f - 2.0f * stored) + A);
        blocker_count += 1.0f;
      }
    }
    const bool variance = tile.soft_filter == SHADOW_FILTER_VARIANCE;
    if (blocker_count == 0.0f && !variance) {
      return 1.0f;
    }
    /* No blocker among the taps: the variance filter still looks at the texels around, at the
     * smallest penumbra (thin occluders slip between the search taps, mostly near a contact). */
    float d_b = (blocker_count > 0.0f) ? max(blocker_sum / blocker_count, near) : d_r;
    float radius_texels = clamp(emitter_radius * max(d_r - d_b, 0.0f) / (d_b * texel_unit * d_r),
                                1.0f,
                                PUNCTUAL_PCSS_MAX_RADIUS);

    if (variance) {
      LocalFace face;
      face.light_pos = light_pos;
      face.ray_x = ray_x;
      face.ray_y = ray_y;
      face.F = F;
      face.cube_base = cube_base;
      return local_evsm(
          lights, tile, face, uv, ndc.xy, ndc_per_uv, texel, N, plane_d, d_r, radius_texels, A, B);
    }

    float occluded = 0.0f;
    for (int i = 0; i < tile.filter_taps; i++) {
      float2 d = shadow_vogel_disk(i, tile.filter_taps, phi) * (radius_texels * texel);
      float2 tap_ndc = ndc.xy + d * ndc_per_uv;
      float3 dir = tap_ndc.x * ray_x + tap_ndc.y * ray_y + F;
      float denom = dot(dir, N);
      float t = (abs(denom) > 1e-4f) ? plane_d / denom : d_r;
      t = clamp(t, d_r * 0.5f, d_r * 2.0f);
      float3 tap = float3(clamp(uv + d, lo, hi), 0.5f - 0.5f * (-A + B / t));
      occluded += lights.atlas_compare(tile.atlas, tap);
    }
    return 1.0f - occluded * (1.0f / float(tile.filter_taps));
  }

  /* Same as LightData::shadow, with the light's soft filter for the local lights (the sun is
   * soft in its own mask already). frag_coord turns the sample disks per pixel. */
  float shadow_soft(const LightData &lights,
                    GameLightData light,
                    float3 P,
                    float3 N,
                    float view_depth,
                    float2 frag_coord) const
  {
    if (!lights.has_local_soft_shadow(light)) {
      return lights.shadow(light, P, N, view_depth);
    }
    int tile_index = lights.shadow_tile(light, P, view_depth);
    if (tile_index < 0) {
      return 1.0f;
    }
    float3 to_light = float3(light.position) - P;
    float dist = length(to_light);
    float bias = lights.shadow_tile_buf[tile_index].bias;
    return tile_sample_soft(lights,
                            tile_index,
                            (light.type != LIGHT_TYPE_SPOT) ? light.shadow_index : -1,
                            light.position,
                            lights.shadow_tile_buf[tile_index].soft_radius,
                            P + to_light * (min(bias, dist * 0.5f) / max(dist, 1e-6f)),
                            N,
                            dist,
                            lights.shadow_noise_phi(frag_coord));
  }
};

/** \} */

}  // namespace eevee_game
