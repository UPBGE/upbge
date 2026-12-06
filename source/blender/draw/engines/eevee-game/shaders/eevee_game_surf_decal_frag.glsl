/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Decal: blends a material into the G-Buffer of the opaque surfaces inside the bounds of the
 * decal object, after the G-Buffer pass and before anything reads it.
 *
 * Each pixel the back faces of the bounds cover finds the surface behind it in the depth, and
 * evaluates the node tree there, in the space of the box: Generated coordinates go from 0 to 1
 * across it, the UV is its X and Y (projected along -Z), Object coordinates are its local ones.
 * The surface closures keep their types: the decal moves their color, normal and roughness
 * toward its own, by its alpha (material alpha x opacity x the angle and depth fades), and adds
 * its emission. It adds no closure: a decal reflection on a surface without one is lost.
 */

#include "infos/eevee_game_infos.hh"
#include "infos/eevee_nodetree_infos.hh"

FRAGMENT_SHADER_CREATE_INFO(eevee_nodetree)
FRAGMENT_SHADER_CREATE_INFO(eevee_game_geom_decal)
FRAGMENT_SHADER_CREATE_INFO(eevee_game_surf_decal)

#include "draw_model_lib.glsl"
#include "draw_object_infos_lib.glsl"
#include "draw_view_lib.glsl"
#include "eevee_game_decal_attributes_lib.glsl"
#include "eevee_gbuffer_read_lib.glsl"
#include "eevee_gbuffer_write_lib.glsl"
#include "eevee_nodetree_frag_lib.glsl"
#include "eevee_sampling_lib.glsl"
#include "eevee_surf_lib.glsl"
#include "eevee_utility_tx_lib.glsl"

float4 closure_to_rgba(Closure /*cl*/)
{
  return float4(0.0f);
}

void main()
{
  int2 texel = int2(gl_FragCoord.xy);

  /* Nothing is discarded before the node tree: its derivatives (Bump, texture filtering) take
   * the neighbor pixels, also those outside the box or on another surface. The pixels the decal
   * does not cover are discarded once it is evaluated. */
  gbuffer::Header header = gbuffer::read_header(texel);
  /* Sky, or a forward surface (drawn later, over the decal). */
  bool is_covered = !header.is_empty();

  /* The surface behind the pixel. */
  float depth = texelFetch(hiz_tx, texel, 0).r;
  float2 screen_uv = (float2(texel) + 0.5f) / float2(uniform_buf.film.render_extent);
  float3 P = drw_point_screen_to_world(float3(screen_uv, depth));

  /* Inside the box? Same mapping as Generated coordinates. */
  float3 box = drw_object_orco(drw_point_world_to_object(P));
  is_covered = is_covered && all(greaterThanEqual(box, float3(0.0f))) &&
               all(lessThanEqual(box, float3(1.0f)));

  float3 surface_N = gbuffer::read_normal(texel);
  float3 Ng = header.geometry_normal(surface_N);

  /* Fades: surfaces turned away from the projection axis (the box's local +Z, the decal is
   * projected along -Z), and the top and bottom of the box. */
  float3 axis = normalize(drw_normal_object_to_world(float3(0.0f, 0.0f, 1.0f)));
  float cos_max = decal_params.y;
  float fade_angle = smoothstep(cos_max, mix(cos_max, 1.0f, 0.15f), dot(Ng, axis));
  float depth_dist = 1.0f - abs(box.z * 2.0f - 1.0f);
  float fade_depth = (decal_params.z > 0.0f) ? clamp(depth_dist / decal_params.z, 0.0f, 1.0f) :
                                               1.0f;
  float fade = decal_params.x * fade_angle * fade_depth;

  init_globals();
  g_data.P = P;
  g_data.N = g_data.Ni = surface_N;
  g_data.Ng = Ng;
  g_data.ray_length = distance(P, drw_view_position());
  g_decal_coord = box;
  g_decal_tangent = normalize(drw_normal_object_to_world(float3(1.0f, 0.0f, 0.0f)));
  attrib_load(WorldPoint(0));

  float noise = utility_tx_fetch(utility_tx, gl_FragCoord.xy, UTIL_BLUE_NOISE_LAYER).r;
  float closure_rand = fract(noise + sampling_rng_1D_get(SAMPLING_CLOSURE));
  nodetree_surface(closure_rand);

  float material_alpha = clamp(1.0f - average(g_transmittance), 0.0f, 1.0f);
  float alpha = material_alpha * fade;
  if (!is_covered || alpha <= 1e-4f) {
    discard;
    return;
  }

  /* What the decal material is, its transparency removed. */
  float alpha_rcp = safe_rcp(material_alpha);
  float3 decal_diffuse = float3(0.0f);
  float3 decal_specular = float3(0.0f);
  float decal_roughness = 0.5f;
  float3 decal_N = surface_N;
  bool has_diffuse = false;
  bool has_reflection = false;
  for (int i = 0; i < CLOSURE_BIN_COUNT; i++) {
    ClosureUndetermined cl = g_closure_get_resolved(uchar(i), alpha_rcp);
    if (cl.weight <= CLOSURE_WEIGHT_CUTOFF) {
      continue;
    }
    switch (cl.type) {
      case CLOSURE_BSDF_DIFFUSE_ID:
      case CLOSURE_BSDF_TRANSLUCENT_ID:
      case CLOSURE_BSSRDF_BURLEY_ID:
        decal_diffuse += cl.color;
        decal_N = cl.N;
        has_diffuse = true;
        break;
      case CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID:
        decal_specular = cl.color;
        decal_roughness = to_closure_reflection(cl).roughness;
        if (!has_diffuse) {
          decal_N = cl.N;
        }
        has_reflection = true;
        break;
      default:
        break;
    }
  }

  float color_weight = alpha * decal_affect.x;
  float normal_weight = alpha * decal_affect.y;
  float roughness_weight = alpha * decal_affect.z;

  gbuffer::InputClosures surface;
  for (int i = 0; i < GBUFFER_LAYER_MAX; i++) {
    ClosureUndetermined cl = gbuffer::read_bin(header, texel, uchar(i));
    cl.weight = (cl.type == CLOSURE_NONE_ID) ? 0.0f : 1.0f;
    if (cl.type != CLOSURE_NONE_ID) {
      switch (cl.type) {
        case CLOSURE_BSDF_DIFFUSE_ID:
        case CLOSURE_BSDF_TRANSLUCENT_ID:
        case CLOSURE_BSSRDF_BURLEY_ID:
          /* A metallic decal (reflection only) leaves no diffuse color. */
          if (has_diffuse || has_reflection) {
            cl.color = mix(cl.color, decal_diffuse, color_weight);
          }
          break;
        case CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID:
          if (has_reflection) {
            cl.color = mix(cl.color, decal_specular, color_weight);
            cl.data.x = mix(cl.data.x, decal_roughness, roughness_weight);
          }
          break;
        default:
          break;
      }
      cl.N = normalize(mix(cl.N, decal_N, normal_weight));
    }
    surface.closure[i] = cl;
  }

  Thickness thickness = gbuffer::read_thickness(header, texel);
  gbuffer::Packed gbuf = gbuffer::pack(
      surface, Ng, surface.closure[0].N, thickness, header.use_object_id());

  imageStore(decal_header_img, int3(texel, 0), uint4(gbuf.header));
  imageStore(decal_normal_img, int3(texel, 0), gbuf.normal[0].xyyy);
  imageStore(decal_closure_img, int3(texel, 0), gbuf.closure[0]);
  imageStore(decal_closure_img, int3(texel, 1), gbuf.closure[1]);
  if (flag_test(gbuf.used_layers, CLOSURE_DATA_2)) {
    imageStore(decal_closure_img, int3(texel, 2), gbuf.closure[2]);
  }
  if (flag_test(gbuf.used_layers, CLOSURE_DATA_3)) {
    imageStore(decal_closure_img, int3(texel, 3), gbuf.closure[3]);
  }
  if (flag_test(gbuf.used_layers, CLOSURE_DATA_4)) {
    imageStore(decal_closure_img, int3(texel, 4), gbuf.closure[4]);
  }
  if (flag_test(gbuf.used_layers, CLOSURE_DATA_5)) {
    imageStore(decal_closure_img, int3(texel, 5), gbuf.closure[5]);
  }
  if (flag_test(gbuf.used_layers, NORMAL_DATA_1)) {
    imageStore(decal_normal_img, int3(texel, 1), gbuf.normal[1].xyyy);
  }
  if (flag_test(gbuf.used_layers, NORMAL_DATA_2)) {
    imageStore(decal_normal_img, int3(texel, 2), gbuf.normal[2].xyyy);
  }
  /* The thickness (additional data layer) and the object id are left as they are. */

  out_radiance = float4(g_emission * fade * decal_affect.w, 0.0f);
}
