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
 *
 * The material is generated as a world geometry: its attributes load from a WorldPoint, whose
 * local position is the box coordinate here (eevee_game_decal_attributes_lib.bsl.hh).
 */
#pragma once

#include "draw_model.bsl.hh"
#include "draw_view.bsl.hh"
#include "eevee_game_decal_attributes_lib.bsl.hh" /* IWYU pragma: export */
#include "eevee_gbuffer_read.bsl.hh"
#include "eevee_gbuffer_write.bsl.hh"
#include "eevee_geom_types_lib.bsl.hh"
#include "eevee_hiz.bsl.hh"
#include "eevee_nodetree_frag_lib.bsl.hh"
#include "eevee_reverse_z_lib.bsl.hh"
#include "eevee_sampling_lib.bsl.hh"
#include "eevee_surf_common.bsl.hh"
#include "eevee_uniform.bsl.hh"

/* Shader to RGB: the decal is not lit. */
float4 closure_to_rgba_game_decal(KernelGlobals &kg, ShadingData &sd, Closure /*cl*/)
{
  closure_weights_reset(kg, sd, 0.0f);
  return float4(0.0f);
}

namespace eevee_game {

/* -------------------------------------------------------------------- */
/** \name Bounds
 * \{ */

[[vertex]] [[clip_control]] void geom_decal([[resource_table]] const draw::View &views,
                                            [[resource_table]] const draw::Model &models,
                                            [[resource_table]] const draw::Infos &infos,
                                            [[resource_table]] const draw::Resource &res_id,
                                            [[instance_index]] const int inst_index,
                                            [[out]] eevee::VertOutCommon &interp,
                                            [[vertex_id]] const int vert_id,
                                            [[position]] float4 &out_position)
{
  draw::ID id = res_id.get(inst_index);
  const uint resource_id = id.resource_id<1>();

  /* Corners of the 6 faces x 2 triangles, 3 bits (x, y, z) each, every face wound
   * counter-clockwise seen from inside the box: -X, +X, -Y, +Y, -Z, +Z. */
  uint face_corners = 0u;
  switch ((vert_id % 36) / 6) {
    case 0:
      face_corners = 45264u;
      break;
    case 1:
      face_corners = 227820u;
      break;
    case 2:
      face_corners = 151880u;
      break;
    case 3:
      face_corners = 128498u;
      break;
    case 4:
      face_corners = 90528u;
      break;
    default:
      face_corners = 193497u;
      break;
  }
  int c = int((face_corners >> uint(3 * (vert_id % 6))) & 7u);
  float3 orco = float3(float((c >> 2) & 1), float((c >> 1) & 1), float(c & 1));

  const ObjectInfos info = infos.get(resource_id);
  float3 lP = (orco - info.orco_add) / info.orco_mul;

  eevee::init_interface(interp, id.raw_id);
  interp.P = models.get(resource_id).point_object_to_world(lP);
  interp.N = float3(0.0f, 0.0f, 1.0f);

  out_position = reverse_z::transform(views.get(0).point_world_to_homogenous(interp.P));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Surface
 * \{ */

struct SurfDecal {
  /* (opacity, cosine of the max angle, depth fade, unused). */
  [[push_constant]] float4 decal_params;
  /* Weights of the color, normal, roughness and emission changes, 0 or 1. */
  [[push_constant]] float4 decal_affect;

  /* The whole G-Buffer layers, not the views the deferred surfaces write to. */
  [[image(GBUF_CLOSURE_SLOT, write, UNORM_10_10_10_2)]] image2DArray decal_closure_img;
  [[image(GBUF_NORMAL_SLOT, write, UNORM_16_16)]] image2DArray decal_normal_img;
  [[image(GBUF_HEADER_SLOT, write, UINT_32)]] uimage2DArray decal_header_img;

  void write(int2 texel, gbuffer::Packed gbuf)
  {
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
  }
};

struct SurfDecalFragOut {
  /* Emission, added to the radiance. */
  [[frag_color(0)]] float4 radiance;
};

[[fragment]]
void surf_decal([[resource_table]] KernelGlobals &kg,
                [[resource_table]] eevee::PipelineConstants &pipe,
                [[resource_table]] SurfDecal &srt,
                [[resource_table]] gbuffer::PackParameters &gbuf_params,
                [[resource_table]] const gbuffer::Reader &gbuf_reader,
                [[resource_table]] const eevee::HiZ &hiz,
                [[resource_table]] const eevee::Uniform &uni,
                [[resource_table]] const eevee::Sampling &sampling,
                [[resource_table]] const UtilityTexture &util_tx,
                [[resource_table]] const draw::View &views,
                [[resource_table]] const draw::Model &models,
                [[resource_table]] const draw::Infos &infos,
                [[in]] const eevee::VertOutCommon &interp,
                [[frag_coord]] const float4 frag_co,
                [[out]] SurfDecalFragOut &frag_out,
                [[front_facing]] const bool front_face)
{
  const ViewMatrices view = views.get(0);
  draw::ID id{interp.resource_id_raw};
  const uint resource_id = id.resource_id<1>();
  const ObjectMatrices obj = models.get(resource_id);
  const ObjectInfos info = infos.get(resource_id);

  int2 texel = int2(frag_co.xy);

  /* Nothing is discarded before the node tree: its derivatives (Bump, texture filtering) take
   * the neighbor pixels, also those outside the box or on another surface. The pixels the decal
   * does not cover are discarded once it is evaluated. */
  gbuffer::Header header = gbuf_reader.read_header(texel);
  /* Sky, or a forward surface (drawn later, over the decal). */
  bool is_covered = !header.is_empty();

  /* The surface behind the pixel. */
  float depth = texelFetch(hiz.hiz_tx, texel, 0).r;
  float2 screen_uv = (float2(texel) + 0.5f) / float2(uni.uniform_buf.film.render_extent);
  float3 P = view.point_screen_to_world(float3(screen_uv, depth));

  /* Inside the box? Same mapping as Generated coordinates. */
  float3 box = obj.point_world_to_object(P) * info.orco_mul + info.orco_add;
  is_covered = is_covered && all(greaterThanEqual(box, float3(0.0f))) &&
               all(lessThanEqual(box, float3(1.0f)));

  float3 surface_N = gbuf_reader.read_normal(texel);
  float3 Ng = header.geometry_normal(surface_N);

  /* Fades: surfaces turned away from the projection axis (the box's local +Z, the decal is
   * projected along -Z), and the top and bottom of the box. */
  float3 axis = normalize(obj.normal_object_to_world(float3(0.0f, 0.0f, 1.0f)));
  float cos_max = srt.decal_params.y;
  float fade_angle = smoothstep(cos_max, mix(cos_max, 1.0f, 0.15f), dot(Ng, axis));
  float depth_dist = 1.0f - abs(box.z * 2.0f - 1.0f);
  float fade_depth = (srt.decal_params.z > 0.0f) ? saturate(depth_dist / srt.decal_params.z) :
                                                   1.0f;
  float fade = srt.decal_params.x * fade_angle * fade_depth;

  ShadingData sd = eevee::init_globals(pipe, uni, interp, view, front_face, frag_co);
  sd.P = P;
  sd.N = surface_N;
  sd.Ni = surface_N;
  sd.Ng = Ng;
  sd.ray_length = distance(P, view.position());
  g_decal_tangent = normalize(obj.normal_object_to_world(float3(1.0f, 0.0f, 0.0f)));
  attrib_load(WorldPoint{box});

  float noise = util_tx.fetch(frag_co.xy, UTIL_BLUE_NOISE_LAYER).r;
  float closure_rand = fract(noise + sampling.rng_1D_get(SAMPLING_CLOSURE));
  nodetree_surface(kg, sd, closure_rand);

  float material_alpha = saturate(1.0f - average(sd.transmittance));
  float alpha = material_alpha * fade;
  if (!is_covered || alpha <= 1e-4f) {
    gpu_discard_fragment();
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
  for (int i = 0; i < 3; i++) [[unroll]] {
    if (i < pipe.closure_bin_count) [[static_branch]] {
      ClosureUndetermined cl = sd.closure_get_resolved(pipe, uchar(i), alpha_rcp);
      if (cl.weight() > CLOSURE_WEIGHT_CUTOFF) {
        switch (cl.type) {
          case CLOSURE_BSDF_DIFFUSE_ID:
          case CLOSURE_BSDF_OREN_NAYAR_ID:
          case CLOSURE_BSDF_SHEEN_ID:
          case CLOSURE_BSDF_TRANSLUCENT_ID:
          case CLOSURE_BSSRDF_BURLEY_ID:
            decal_diffuse += cl.color;
            decal_N = cl.N;
            has_diffuse = true;
            break;
          case CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID:
            decal_specular = cl.color;
            decal_roughness = cl.data.x;
            if (!has_diffuse) {
              decal_N = cl.N;
            }
            has_reflection = true;
            break;
          default:
            break;
        }
      }
    }
  }

  float color_weight = alpha * srt.decal_affect.x;
  float normal_weight = alpha * srt.decal_affect.y;
  float roughness_weight = alpha * srt.decal_affect.z;

  gbuffer::InputClosures surface;
  for (int i = 0; i < 3; i++) [[unroll]] {
    ClosureUndetermined cl =
        gbuf_reader.read_bin(header, texel, uchar(i)).to_closure_undetermined();
    switch (cl.type) {
      case CLOSURE_NONE_ID:
        break;
      case CLOSURE_BSDF_DIFFUSE_ID:
      case CLOSURE_BSDF_OREN_NAYAR_ID:
      case CLOSURE_BSDF_SHEEN_ID:
      case CLOSURE_BSDF_TRANSLUCENT_ID:
      case CLOSURE_BSSRDF_BURLEY_ID:
        /* A metallic decal (reflection only) leaves no diffuse color. */
        if (has_diffuse || has_reflection) {
          cl.color = mix(float3(cl.color), decal_diffuse, color_weight);
        }
        break;
      case CLOSURE_BSDF_MICROFACET_GGX_REFLECTION_ID:
        if (has_reflection) {
          cl.color = mix(float3(cl.color), decal_specular, color_weight);
          cl.data.x = mix(cl.data.x, decal_roughness, roughness_weight);
        }
        break;
      default:
        break;
    }
    if (cl.type != CLOSURE_NONE_ID) {
      cl.N = normalize(mix(float3(cl.N), decal_N, normal_weight));
    }
    surface.closure[i] = cl;
  }

  Thickness thickness = gbuf_reader.read_thickness(header, texel);
  gbuffer::Packed gbuf = gbuffer::pack(
      gbuf_params, surface, Ng, surface.closure[0].N, thickness, header.use_object_id());
  srt.write(texel, gbuf);

  frag_out.radiance = float4(sd.emission * fade * srt.decal_affect.w, 0.0f);
}

/** \} */

}  // namespace eevee_game
