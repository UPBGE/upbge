/* SPDX-FileCopyrightText: 2024 Blender Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Deterministic 3x3 PCF Shadow Filter — Compute Shader
 *
 * This runs as a full-screen compute dispatch after the G-Buffer fill and before
 * the deferred lighting pass. It writes one float (shadow factor [0,1]) per pixel
 * into shadow_mask_img, which the lighting pass samples as a plain texture.
 *
 * Why compute, not fragment:
 *   Each pixel has its own world-space position and light-space coordinate derived
 *   from the depth buffer. These cannot be passed as interpolated varyings from a
 *   vertex shader (that is only valid for geometry shading, not for a deferred filter).
 *   A compute shader reconstructs position from depth per-thread, exactly like
 *   GTAO, SSGI, and SSR do in the same pipeline.
 *
 * Filters:
 *   Soft shadows (default): percentage-closer soft shadows. A blocker search gives the
 *   distance from the occluder to the receiver, and the penumbra is that distance times the
 *   tangent of the sun's angular radius: hard at the contact, soft far from it. 12 blocker taps
 *   and 16 hardware compares over a Vogel disk turned per pixel; the disk also turns every
 *   frame when a temporal resolve (HWTAA, FSR) averages the frames. The taps follow the
 *   receiver plane (receiver plane depth bias), so the wide filter needs no wide normal offset.
 *   Off: a fixed PCF grid of 3x3 to 9x9 deterministic taps (the user's filter size).
 *
 * Contact shadows:
 *   A short ray toward the sun marched in the depth buffer catches the occluders the shadow
 *   map is too coarse for, and the ones the normal offset steps over.
 *
 * Slope-scaled bias:
 *   Normal bias is added in the normal direction before projecting to light space,
 *   which eliminates shadow acne on steep surfaces without over-darkening flat ones.
 *   The bias magnitude is proportional to (1 - dot(N, L)), clamped to [min, max].
 *
 * Layout (must match eevee_game_shadow_pcf_compute ShaderCreateInfo):
 *   sampler 0 : depth_tx       — scene depth, R32F or D32F
 *   gbuffer   : world-space normals, decoded with eevee_gbuffer_read_lib.glsl
 *   sampler 1 : shadow_atlas   — fixed 4096x4096 depth atlas, D32F, compare sampler
 *   sampler 2 : shadow_atlas_depth — same atlas, plain sampler (PCSS blocker search)
 *   image   0 : shadow_mask    — output RG16F (R = shadow factor, G = view depth)
 *   UBO/SSBO  : shadow_data    — ShadowUniformData (cascade matrices, splits, bias)
 *   UBO/SSBO  : uniform_data   — per-frame camera matrices (viewprojinv for reconstruct)
 *
 * Local group 8x8 = 64 threads: fills one NVIDIA warp-pair or one AMD wavefront.
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_shadow_pcf_compute)

#include "eevee_reverse_z_lib.glsl"
#include "eevee_gbuffer_read_lib.glsl"
#include "eevee_game_shadow_bvh_lib.glsl"

/* ------------------------------------------------------------------ */
/* Inputs                                                               */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Constants                                                            */
/* ------------------------------------------------------------------ */

/* Maximum PCF filter radius in shadow-map texels (fixed filter). */
#define MAX_PCF_RADIUS 8.0

/* Soft shadows: largest penumbra half width, in texels of the cascade. Past it the far
 * cascades hand over (their texels are larger); 24 texels of the first cascade is a wide
 * penumbra already. */
#define PCSS_MAX_RADIUS 24.0
/* Steepest receiver slope the receiver plane bias follows (tan of 79 degrees). */
#define PCSS_MAX_SLOPE 5.0

#define CONTACT_STEPS 12

/* Interleaved gradient noise (Jimenez 2014). */
float ign(float2 px)
{
  return fract(52.9829189 * fract(dot(px, float2(0.06711056, 0.00583715))));
}

/* Sample i of n of a Vogel disk of unit radius, rotated by phi. */
float2 vogel_disk(int i, int n, float phi)
{
  float r = sqrt((float(i) + 0.5) / float(n));
  float theta = float(i) * 2.39996323 + phi;
  return r * float2(cos(theta), sin(theta));
}

/* Rotation of the sample disks of this pixel. Turns every frame when a temporal resolve
 * averages the frames, else stays put: a still dither instead of a crawling one. */
float noise_phi(int2 px, float offset)
{
  float2 p = float2(px) + float2(float(noise_frame) * 5.588238, float(noise_frame) * 7.0);
  return fract(ign(p) + offset) * 6.28318530718;
}

/* ------------------------------------------------------------------ */
/* Cascade selection
 *
 * Returns the cascade index [0, 3] whose split depth covers the fragment.
 * cascade_splits.xyzw stores the camera-space far depth of cascades 0..3.
 * Fragments beyond the last cascade return -1 (no shadow). */
int select_cascade(float view_depth)
{
  if (view_depth < cascade_splits.x) {
    return 0;
  }
  if (view_depth < cascade_splits.y) {
    return 1;
  }
  if (view_depth < cascade_splits.z) {
    return 2;
  }
  if (view_depth < cascade_splits.w) {
    return 3;
  }
  return -1; /* Beyond shadow distance. */
}

float4x4 cascade_matrix(int cascade_idx)
{
  return (cascade_idx == 0) ? cascade_viewproj_0 :
         (cascade_idx == 1) ? cascade_viewproj_1 :
         (cascade_idx == 2) ? cascade_viewproj_2 :
                              cascade_viewproj_3;
}

/* Direction toward the light, for N.L: the light's +Z axis in world space. It is the third
 * row of the cascade matrix up to the orthographic depth scale, which is negative, hence the
 * sign flip. */
float3 cascade_light_dir(float4x4 lvp)
{
  return normalize(float3(-lvp[0][2], -lvp[1][2], -lvp[2][2]));
}

/* ------------------------------------------------------------------ */
/* Slope-scaled normal bias: receiver offset in world units, scaled by the texel size of the cascade: one texel covers a
 * depth range that grows with the slope of the receiver as seen from the light, and the filter
 * reads pcf_radius texels away, so a fixed offset is either acne on the far cascades or
 * peter-panning on the near ones. Along the normal mostly, toward the light a little. */
float3 apply_normal_bias(float3 world_pos, float3 world_normal, float3 light_dir, float texel,
                       float pcf_radius)
{
  float n_dot_l = clamp(dot(world_normal, light_dir), 0.0, 1.0);
  float slope = 1.0 - n_dot_l; /* 0 facing the light, 1 at grazing angles. */
  float footprint = texel * (1.0 + pcf_radius);
  return world_pos + world_normal * (footprint * (0.5 + 1.5 * slope)) +
         light_dir * (texel * 0.5 + shadow_bias);
}

/* ------------------------------------------------------------------ */
/* Fixed PCF, (2 k + 1)^2 taps (pcf_kernel = k, the user's filter size)
 *
 * A grid of hardware shadow comparisons centred on uv, `spacing` texels apart. Hardware
 * shadow comparison (sampler2DShadow + texture()) performs bilinear interpolation of the depth
 * comparison result, giving smooth sub-texel transitions for free; the grid extends this over
 * a wider area. */
float pcf_grid(float3 shadow_coord, float2 tile_min, float2 tile_max, float spacing)
{
  float2 offset = spacing / float2(shadow_map_res);

  float sum = 0.0;
  for (int y = -pcf_kernel; y <= pcf_kernel; y++) {
    for (int x = -pcf_kernel; x <= pcf_kernel; x++) {
      /* Offset only XY; Z (depth) is the same for all taps — the comparison
       * value does not change with filter position, only the occluder sample. */
      float2 tap_uv  = shadow_coord.xy + float2(float(x), float(y)) * offset;
      /* Taps must not leak into the neighbouring cascade tile. */
      tap_uv = clamp(tap_uv, tile_min, tile_max);
      /* The compare is `ref <= stored` (LEQUAL, fixed by the GPU module).
       * With reversed depth the stored value is the nearest surface to the
       * light, so the compare is true when something at least as near as the
       * receiver is there: that is the occluded case. The normal bias moves
       * the receiver toward the light, past its own stored depth. */
      sum += 1.0 - texture(shadow_atlas, float3(tap_uv, shadow_coord.z));
    }
  }
  float side = float(2 * pcf_kernel + 1);
  return sum / (side * side);
}

/* ------------------------------------------------------------------ */
/* Percentage-closer soft shadows
 *
 * 1. Blocker search: the stored depths nearer to the light than the receiver, within the
 *    largest penumbra the receiver can have, give the mean blocker depth.
 * 2. The penumbra half width is the distance from the blocker to the receiver times the
 *    tangent of the sun's angular radius (parallel light: no division by the blocker depth).
 * 3. Filter: hardware compares over a Vogel disk of that radius.
 *
 * A filter wider than a texel reads the shadow map where the receiver plane is nearer or
 * farther from the light than at the pixel: each tap moves its reference along the plane
 * (receiver plane depth bias) instead of a normal offset grown to the filter width, which
 * would detach the shadows from their casters. `ref_grad` is the reference change per atlas
 * UV unit. */
/* Variance filter: the exponential variance shadow map moments of the cascades (bottom row of
 * the atlas, stretched to their own texture: one moments texel per atlas texel) read at the mip
 * level whose texels span the penumbra. Chebyshev's inequality bounds the lit fraction from the
 * mean and variance of the warped depth e^(c d) over that footprint; the exponential warp keeps
 * the bound tight where occluders overlap (light bleeding), the last of it is cut by remapping
 * [EVSM_BLEED_CUT, 1] to [0, 1]. Constant cost, no noise, whatever the penumbra width. */
#define EVSM_BLEED_CUT 0.2
/* Smallest standard deviation of the linear depth: the precision of the moments. */
#define EVSM_MIN_SIGMA 1e-4
/* Coarsest level read: 64 texel footprints, past the widest penumbra (PCSS_MAX_RADIUS). */
#define EVSM_MAX_LOD 6.0

float evsm_visibility(float3 coord, float radius_texels, float2 tile_min)
{
  /* Atlas UV to moments UV: the cascade row is the bottom quarter of the atlas. */
  float2 uv = float2(coord.x, coord.y * 4.0);
  /* A bilinear tap at level L spans 2^(L+1) texels: level log2(r) covers the disk's diameter.
   * Four taps half a texel of that level apart turn the bilinear tent into a smoother kernel,
   * without the blocky edges of the coarse levels. */
  float lod = clamp(log2(max(radius_texels, 1.0)), 0.0, EVSM_MAX_LOD);
  float2 texel = exp2(lod) / float2(textureSize(cascade_moments_tx, 0));
  /* Stay inside the cascade's tile at that level: bilinear taps would read the next one. */
  float2 lo = float2(tile_min.x, 0.0) + texel;
  float2 hi = float2(tile_min.x + 0.25, 1.0) - texel;
  float2 m = float2(0.0);
  for (int i = 0; i < 4; i++) {
    float2 offset = float2((i & 1) != 0 ? 0.5 : -0.5, (i & 2) != 0 ? 0.5 : -0.5) * texel;
    m += textureLod(cascade_moments_tx, clamp(uv + offset, lo, hi), lod).rg;
  }
  m *= 0.25;

  /* The receiver's warped depth; coord.z is reversed. */
  float w_r = exp(evsm_exponent * (1.0 - coord.z));
  if (w_r <= m.x) {
    return 1.0;
  }
  float min_var = (evsm_exponent * w_r * EVSM_MIN_SIGMA) * (evsm_exponent * w_r * EVSM_MIN_SIGMA);
  float variance = max(m.y - m.x * m.x, min_var);
  float delta = w_r - m.x;
  float p = variance / (variance + delta * delta);
  return clamp((p - EVSM_BLEED_CUT) / (1.0 - EVSM_BLEED_CUT), 0.0, 1.0);
}

/* Farthest blocker the PCSS searches found from this pixel, world units along the light: the
 * ray traced penumbra stops its rays a little past it. Occluders beyond it would have shown in
 * the search region, which spans the widest penumbra they could cast. */
float pcss_max_blocker_dist = 0.0;

float pcss(float3 coord,
           float2 ref_grad,
           float2 tile_min,
           float2 tile_max,
           float texel_world,
           float depth_range,
           float phi)
{
  float texel_uv = 1.0 / float(shadow_map_res);
  /* Largest possible blocker distance: the whole depth above the receiver. */
  float receiver_dist = (1.0 - coord.z) * depth_range;
  float search_texels = clamp(
      sun_tan_radius * receiver_dist / texel_world, 1.0, PCSS_MAX_RADIUS);
  float search_uv = search_texels * texel_uv;

  float blocker_sum = 0.0;
  float blocker_count = 0.0;
  float blocker_max = 0.0;
  for (int i = 0; i < pcss_blocker_taps; i++) {
    float2 d = vogel_disk(i, pcss_blocker_taps, phi) * search_uv;
    float2 uv = clamp(coord.xy + d, tile_min, tile_max);
    float stored = textureLod(shadow_atlas_depth, uv, 0.0).r;
    float ref = coord.z + dot(ref_grad, d);
    /* Reversed depth: larger is nearer to the light. */
    if (stored > ref) {
      blocker_sum += stored;
      blocker_count += 1.0;
      blocker_max = max(blocker_max, stored);
    }
  }
  if (blocker_count == 0.0) {
    return 0.0;
  }
  pcss_max_blocker_dist = max(pcss_max_blocker_dist,
                              max(blocker_max - coord.z, 0.0) * depth_range);
  float blocker = blocker_sum / blocker_count;
  float blocker_dist = max(blocker - coord.z, 0.0) * depth_range;
  float radius_texels = clamp(sun_tan_radius * blocker_dist / texel_world,
                              max(pcf_offset_scale, 1.0),
                              PCSS_MAX_RADIUS);
  float radius_uv = radius_texels * texel_uv;

  if (soft_filter_variance != 0) {
    return 1.0 - evsm_visibility(coord, radius_texels, tile_min);
  }

  float sum = 0.0;
  for (int i = 0; i < pcss_filter_taps; i++) {
    float2 d = vogel_disk(i, pcss_filter_taps, phi) * radius_uv;
    float2 uv = clamp(coord.xy + d, tile_min, tile_max);
    sum += texture(shadow_atlas, float3(uv, coord.z + dot(ref_grad, d)));
  }
  return sum / float(pcss_filter_taps);
}

/* ------------------------------------------------------------------ */
/* Lit fraction of a world position in one cascade: 1 outside its tile. */
float cascade_shadow(int cascade_idx, float3 world_pos, float3 world_normal, float phi)
{
  float4x4 lvp = cascade_matrix(cascade_idx);
  float3 light_dir = cascade_light_dir(lvp);
  float texel_world = cascade_texel_size[cascade_idx];

  /* Filter radius: pcf_offset_scale (1.0 = 2 texels), at least one texel per kernel step.
   * The 3x3 kernel keeps its 2 texel spacing, the larger ones put their taps one texel apart.
   * The soft filter keeps the normal offset of a narrow one, its taps follow the receiver plane
   * instead. */
  float pcf_radius = clamp(
      max(pcf_offset_scale * 2.0, float(pcf_kernel)), 1.0, MAX_PCF_RADIUS);
  float3 biased_pos = apply_normal_bias(
      world_pos, world_normal, light_dir, texel_world, (soft_shadows != 0) ? 1.0 : pcf_radius);

  /* Project biased world position into shadow-atlas UV space. */
  float4 light_clip  = lvp * float4(biased_pos, 1.0);
  float3 shadow_coord = light_clip.xyz / light_clip.w;
  shadow_coord      = shadow_coord * 0.5 + 0.5; /* NDC [-1,1] → UV [0,1] */

  /* Reject samples outside the cascade tile boundary. */
  if (any(lessThan(shadow_coord.xy, float2(0.0))) ||
      any(greaterThan(shadow_coord.xy, float2(1.0))))
  {
    return 1.0;
  }

  /* Tile-local [0,1] to atlas UV: the cascades are the bottom row of the
   * 4x4 tile grid, cascade i in column i. */
  float2 tile_min = float2(float(cascade_idx), 0.0) * 0.25;
  float2 half_texel = float2(0.5) / float2(shadow_map_res);
  float3 atlas_coord;
  atlas_coord.xy = tile_min + shadow_coord.xy * 0.25;
  /* The atlas stores reversed depth (1 = near the light): reverse the
   * reference to compare in the same space. */
  atlas_coord.z = 1.0 - shadow_coord.z;
  float2 lo = tile_min + half_texel;
  float2 hi = tile_min + float2(0.25) - half_texel;

  if (soft_shadows == 0) {
    return pcf_grid(atlas_coord, lo, hi, pcf_radius / float(max(pcf_kernel, 1)));
  }

  /* Rows of the orthographic matrix: the light axes scaled by the projection. A world step
   * along the receiver plane that moves the atlas UV by d changes the reversed depth by
   * 4 |r2| (N.R d.x / |r0| + N.U d.y / |r1|) / (N.F) (8 NDC units per atlas UV unit, half a
   * depth unit per NDC unit, sign of the reversal included). */
  float3 r0 = float3(lvp[0][0], lvp[1][0], lvp[2][0]);
  float3 r1 = float3(lvp[0][1], lvp[1][1], lvp[2][1]);
  float3 r2 = float3(lvp[0][2], lvp[1][2], lvp[2][2]);
  float l0 = length(r0), l1 = length(r1), l2 = length(r2);
  float n_f = dot(world_normal, r2) / l2;
  float2 n_ru = float2(dot(world_normal, r0) / l0, dot(world_normal, r1) / l1);
  /* tan of the slope, bounded: grazing receivers would get unbounded offsets. */
  float denom = max(abs(n_f), 1.0 / PCSS_MAX_SLOPE) * ((n_f < 0.0) ? -1.0 : 1.0);
  float2 slope = clamp(n_ru / denom, float2(-PCSS_MAX_SLOPE), float2(PCSS_MAX_SLOPE));
  float2 ref_grad = 4.0 * l2 * slope / float2(l0, l1);
  /* Depth range of the cascade, world units per unit of [0, 1] depth. */
  float depth_range = 2.0 / l2;

  return 1.0 - pcss(atlas_coord, ref_grad, lo, hi, texel_world, depth_range, phi);
}

/* ------------------------------------------------------------------ */
/* Contact shadows
 *
 * A short ray toward the light marched in the depth buffer: it finds the occluders closer
 * than the shadow map can resolve (and those the normal offset steps over). A sample behind
 * the depth buffer by less than the thickness is a hit. */
float contact_shadow(float3 world_pos, float3 world_normal, float3 light_dir, float view_depth,
                     float jitter)
{
  /* Off the surface by a little more than the depth precision at that distance. */
  float3 origin = world_pos + world_normal * (view_depth * 0.002);
  for (int i = 0; i < CONTACT_STEPS; i++) {
    /* Denser near the origin, where the contact is. */
    float x = (float(i) + jitter) / float(CONTACT_STEPS);
    float t = x * x * contact_distance;
    float3 q = origin + light_dir * t;
    float4 clip = viewprojmat * float4(q, 1.0);
    if (clip.w <= 0.0) {
      break;
    }
    float2 uv = clip.xy / clip.w * 0.5 + 0.5;
    if (any(lessThan(uv, float2(0.0))) || any(greaterThan(uv, float2(1.0)))) {
      break;
    }
    float depth = reverse_z::read(textureLod(depth_tx, uv, 0.0).r);
    if (depth >= 0.9999) {
      continue;
    }
    float4 h = viewprojinv * float4(uv * 2.0 - 1.0, depth * 2.0 - 1.0, 1.0);
    float scene_depth = 1.0 / h.w;
    float delta = clip.w - scene_depth;
    if (delta > view_depth * 0.001 && delta < contact_thickness) {
      /* Fade out toward the end of the ray: the ray length is a cut, not a feature. */
      return x * x;
    }
  }
  return 1.0;
}

/* ------------------------------------------------------------------ */
/* Main                                                                 */
/* ------------------------------------------------------------------ */

void main()
{
  const int2 px     = int2(gl_GlobalInvocationID.xy);
  const int2 res    = imageSize(shadow_mask_img);

  if (any(greaterThanEqual(px, res))) {
    return;
  }

  const float2 uv = (float2(px) + 0.5) / float2(res);

  /* Early-out: sky pixels carry depth = 1.0 (far plane).
   * They receive no shadow; write 1.0 (fully lit) and exit. */
  float depth = reverse_z::read(texture(depth_tx, uv).r);
  if (depth >= 0.9999) {
    imageStore(shadow_mask_img, px, float4(1.0, 0.0, 0.0, 0.0));
    return;
  }

  /* Reconstruct world-space position. Unprojecting an NDC point gives
   * (world, 1) / clip.w, so the homogeneous w is the reciprocal of clip.w,
   * and for a perspective camera clip.w is the view-space depth. The split
   * distances are view-space depths too, so cascade selection costs nothing
   * beyond the unprojection that is needed anyway. */
  float4 world_h = viewprojinv * float4(uv * 2.0 - 1.0, depth * 2.0 - 1.0, 1.0);
  float3 world_pos = world_h.xyz / world_h.w;
  float view_depth = 1.0 / world_h.w;

  /* Shading normal of the first closure, decoded from EEVEE's G-Buffer.
   * A pixel can have depth and still no closure (emission only surface): its
   * normal layer was never written, and decoding garbage would spread NaNs
   * through the filters downstream. */
  int2 gbuf_texel = px;
  if (gbuffer::read_header(gbuf_texel).is_empty()) {
    imageStore(shadow_mask_img, px, float4(1.0, 0.0, 0.0, 0.0));
    return;
  }
  float3 world_normal = gbuffer::read_normal(gbuf_texel);

  int cascade_idx = select_cascade(view_depth);
  if (cascade_idx < 0) {
    imageStore(shadow_mask_img, px, float4(1.0, 0.0, 0.0, 0.0)); /* Beyond shadow range. */
    return;
  }

  float phi = noise_phi(px, 0.0);
  float shadow_factor = cascade_shadow(cascade_idx, world_pos, world_normal, phi);
  /* Over the end of its range a cascade fades into the next one, the last
   * into no shadow: the texel size jumps by the split ratio there, and a seam
   * shows where a blend does not. Two lookups in the band only; each cascade
   * is fitted to also cover the band of the previous one. */
  float split = cascade_splits[cascade_idx];
  float blend = clamp((view_depth / split - (1.0 - SHADOW_CASCADE_BLEND)) *
                          (1.0 / SHADOW_CASCADE_BLEND),
                      0.0,
                      1.0);
  if (blend > 0.0) {
    float next = (cascade_idx < 3) ? cascade_shadow(cascade_idx + 1, world_pos, world_normal, phi) :
                                     1.0;
    shadow_factor = mix(shadow_factor, next, blend);
  }

  /* Ray traced penumbra: the shadow maps settle the lit and umbra pixels, rays toward points
   * of the sun's disk the ones in between (the static meshes only: a moving object's shadow
   * keeps the shadow map's penumbra where no ray finds it). */
  if (rt_ray_count > 0 && shadow_factor > 0.002 && shadow_factor < 0.998) {
    float3 light_dir = cascade_light_dir(cascade_viewproj_0);
    float n_dot_l = dot(world_normal, light_dir);
    if (n_dot_l > 0.0) {
      /* Off the surface: a little along the normal, more on grazing slopes and far away
       * (float precision of the world position). */
      float offset = 0.002 + 2e-4 * view_depth;
      float3 origin = world_pos + world_normal * offset * (1.0 + 2.0 * (1.0 - n_dot_l));
      float3 T = normalize(abs(light_dir.z) < 0.9 ? cross(light_dir, float3(0.0, 0.0, 1.0)) :
                                                     cross(light_dir, float3(1.0, 0.0, 0.0)));
      float3 Bt = cross(light_dir, T);
      float ray_phi = noise_phi(px, 0.25);
      /* Past the farthest blocker the shadow map knows of, with a margin for its depth
       * quantization and the tilt of the rays. */
      float t_max = pcss_max_blocker_dist * 1.25 + 0.5;
      float lit = 0.0;
      for (int i = 0; i < rt_ray_count; i++) {
        /* Vogel disk on the sun's disk, turned per pixel. */
        float r = sqrt((float(i) + 0.5) / float(rt_ray_count));
        float a = float(i) * 2.39996323 + ray_phi;
        float3 dir = normalize(light_dir + (T * cos(a) + Bt * sin(a)) * (r * sun_tan_radius));
        lit += shadow_bvh_occluded(origin, dir, 0.0, t_max) ? 0.0 : 1.0;
      }
      shadow_factor = lit / float(rt_ray_count);
    }
  }

  if (contact_distance > 0.0 && shadow_factor > 0.0) {
    float3 light_dir = cascade_light_dir(cascade_viewproj_0);
    if (dot(world_normal, light_dir) > 0.0) {
      float jitter = noise_phi(px, 0.5) * (1.0 / 6.28318530718);
      shadow_factor = min(shadow_factor,
                          contact_shadow(world_pos, world_normal, light_dir, view_depth, jitter));
    }
  }

  /* G: view depth, the edge stop of the denoise pass after this one. */
  imageStore(shadow_mask_img, px, float4(shadow_factor, view_depth, 0.0, 0.0));
}
