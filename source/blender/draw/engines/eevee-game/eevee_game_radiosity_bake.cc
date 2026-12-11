/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "eevee_game_radiosity_bake.hh"
#include "eevee_game_gi_radiosity.hh"
#include "eevee_game_radiosity.hh"

#include "BKE_attribute.hh"
#include "BKE_idprop.hh"
#include "BKE_image.hh"
#include "BKE_material.hh"
#include "BKE_mesh.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_object.hh"

#include "BLI_listbase.hh"
#include "BLI_map.hh"
#include "BLI_math_color_c.hh"
#include "BLI_math_matrix.hh"
#include "BLI_string.hh"
#include "BLI_vector.hh"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_query.hh"

#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_mesh_types.h"
#include "DNA_node_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"

#include "IMB_colormanagement.hh"
#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

#include "MEM_guardedalloc.h"

#include "NOD_shader.h"

#include <cmath>

#ifdef _WIN32
#  include "BLI_winstuff.hh"
#else
#  include <unistd.h>
#endif

namespace blender::eevee_game {

struct RadiosityBakeJob {
  Vector<float3> positions;
  Vector<uint3> tris;
  Vector<float3> albedo;
  Vector<float3> emission;
  gi::BakeSettings settings;
  int object_count = 0;

  std::vector<uint8_t> blob;
  gi::BakeStats stats;
  bool success = false;
  bool cancelled = false;
};

/* -------------------------------------------------------------------- */
/** \name Materials
 * \{ */

struct MaterialGI {
  float3 albedo = float3(0.8f);
  /* Radiant exitance. */
  float3 emission = float3(0.0f);
  /* Transparent: not part of the bake. */
  bool skip = false;
};

/* Average color of an image, in scene linear. */
static bool image_average(blender::Image *ima, float3 &r_color)
{
  void *lock;
  ImBuf *ibuf = BKE_image_acquire_ibuf(ima, nullptr, &lock);
  bool found = false;
  if (ibuf && ibuf->x > 0 && ibuf->y > 0) {
    const int64_t count = int64_t(ibuf->x) * ibuf->y;
    /* At most about 64k samples: an average does not need every pixel. */
    const int64_t step = math::max<int64_t>(1, count / 65536);
    double sum[3] = {0.0, 0.0, 0.0};
    int64_t n = 0;
    if (ibuf->float_buffer.data) {
      const int channels = ibuf->channels ? ibuf->channels : 4;
      for (int64_t i = 0; i < count; i += step, n++) {
        const float *p = ibuf->float_buffer.data + i * channels;
        for (int c = 0; c < 3; c++) {
          sum[c] += p[math::min(c, channels - 1)];
        }
      }
    }
    else if (ibuf->byte_buffer.data) {
      for (int64_t i = 0; i < count; i += step, n++) {
        const uchar *p = ibuf->byte_buffer.data + i * 4;
        float rgb[3] = {p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f};
        IMB_colormanagement_colorspace_to_scene_linear_v3(rgb, ibuf->byte_buffer.colorspace);
        for (int c = 0; c < 3; c++) {
          sum[c] += rgb[c];
        }
      }
    }
    if (n > 0) {
      r_color = float3(float(sum[0] / n), float(sum[1] / n), float(sum[2] / n));
      found = true;
    }
  }
  BKE_image_release_ibuf(ima, ibuf, lock);
  return found;
}

static const bNodeSocket *input_find(const bNode &node, const char *identifier)
{
  return bke::node_find_socket(node, SOCK_IN, UString(identifier));
}

/* Value of a color input: its default value, or the average of the image it is linked to
 * (directly, or through one node such as a gamma or mix, whose own first image is used). */
static float3 color_input(const bNodeSocket *sock, const float3 fallback)
{
  if (sock == nullptr) {
    return fallback;
  }
  if (sock->link == nullptr || sock->link->fromnode == nullptr) {
    if (sock->type == SOCK_RGBA) {
      const float *v = sock->default_value_typed<bNodeSocketValueRGBA>()->value;
      return float3(v[0], v[1], v[2]);
    }
    return fallback;
  }
  const bNode *from = sock->link->fromnode;
  for (int depth = 0; depth < 4 && from != nullptr; depth++) {
    if (from->type_legacy == SH_NODE_TEX_IMAGE) {
      float3 color;
      if (from->id && image_average(reinterpret_cast<blender::Image *>(from->id), color)) {
        return color;
      }
      return fallback;
    }
    /* First linked color input of the node in between. */
    const bNode *next = nullptr;
    for (const bNodeSocket &in : from->inputs) {
      if (in.link && in.link->fromnode && in.type == SOCK_RGBA) {
        next = in.link->fromnode;
        break;
      }
    }
    from = next;
  }
  return fallback;
}

static float float_input(const bNodeSocket *sock, const float fallback)
{
  if (sock == nullptr || sock->link != nullptr || sock->type != SOCK_FLOAT) {
    return fallback;
  }
  return sock->default_value_typed<bNodeSocketValueFloat>()->value;
}

static MaterialGI material_gi(Material *ma)
{
  MaterialGI gi;
  if (ma == nullptr) {
    return gi;
  }
  gi.albedo = float3(ma->r, ma->g, ma->b);
  /* Blended surfaces are the transparent ones. */
  if (ma->surface_render_method == MA_SURFACE_METHOD_FORWARD) {
    gi.skip = true;
    return gi;
  }
  if (ma->nodetree == nullptr) {
    return gi;
  }
  bNode *output = ntreeShaderOutputNode(ma->nodetree, SHD_OUTPUT_EEVEE);
  if (output == nullptr) {
    return gi;
  }
  const bNodeSocket *surface = input_find(*output, "Surface");
  if (surface == nullptr || surface->link == nullptr || surface->link->fromnode == nullptr) {
    gi.albedo = float3(0.0f);
    return gi;
  }
  const bNode &bsdf = *surface->link->fromnode;
  switch (bsdf.type_legacy) {
    case SH_NODE_BSDF_PRINCIPLED: {
      gi.albedo = color_input(input_find(bsdf, "Base Color"), gi.albedo);
      const float metallic = float_input(input_find(bsdf, "Metallic"), 0.0f);
      const float transmission = float_input(input_find(bsdf, "Transmission Weight"), 0.0f);
      const float alpha = float_input(input_find(bsdf, "Alpha"), 1.0f);
      if (transmission >= 0.5f || alpha < 0.5f) {
        gi.skip = true;
      }
      /* Metals reflect no diffuse light. */
      gi.albedo *= 1.0f - math::clamp(metallic, 0.0f, 1.0f);
      const float3 color = color_input(input_find(bsdf, "Emission Color"), float3(0.0f));
      const float strength = float_input(input_find(bsdf, "Emission Strength"), 0.0f);
      gi.emission = color * strength * float(M_PI);
      break;
    }
    case SH_NODE_BSDF_DIFFUSE:
      gi.albedo = color_input(input_find(bsdf, "Color"), gi.albedo);
      break;
    case SH_NODE_EMISSION: {
      const float3 color = color_input(input_find(bsdf, "Color"), float3(1.0f));
      const float strength = float_input(input_find(bsdf, "Strength"), 1.0f);
      gi.emission = color * strength * float(M_PI);
      gi.albedo = float3(0.0f);
      break;
    }
    default:
      break;
  }
  /* Above it the bounces barely converge. */
  gi.albedo = math::clamp(gi.albedo, float3(0.0f), float3(0.95f));
  gi.emission = math::max(gi.emission, float3(0.0f));
  return gi;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Geometry
 * \{ */

static bool object_is_static(const Object *ob)
{
  if (!ELEM(ob->type, OB_MESH, OB_CURVES_LEGACY, OB_SURF, OB_FONT)) {
    return false;
  }
  /* A decal draws no surface of its own. */
  if (ob->game_decal_flag & OB_GAME_DECAL) {
    return false;
  }
  if (ob->gameflag & (OB_DYNAMIC | OB_RIGID_BODY | OB_SOFT_BODY | OB_CHARACTER | OB_SENSOR |
                      OB_OCCLUDER | OB_NAVMESH))
  {
    return false;
  }
  if (ob->id.properties) {
    const IDProperty *exclude = IDP_GetPropertyFromGroup(ob->id.properties, "gi_exclude");
    if (exclude && IDP_coerce_to_int_or_zero(exclude) != 0) {
      return false;
    }
  }
  return true;
}

RadiosityBakeJob *radiosity_bake_job_create(Depsgraph *depsgraph,
                                            Scene *scene,
                                            std::string &r_report)
{
  RadiosityBakeJob *job = MEM_new<RadiosityBakeJob>(__func__);
  job->settings.patch_size = math::max(scene->eevee.game_gi_patch_size, 0.05f);
  job->settings.probe_spacing = math::max(scene->eevee.game_gi_probe_spacing, 0.1f);
  job->settings.parallel_for = radiosity_parallel_for;

  Map<Material *, MaterialGI> materials;

  DEGObjectIterSettings deg_iter_settings = {nullptr};
  deg_iter_settings.depsgraph = depsgraph;
  deg_iter_settings.flags = DEG_OBJECT_ITER_FOR_RENDER_ENGINE_FLAGS;
  DEG_OBJECT_ITER_BEGIN (&deg_iter_settings, ob) {
    if (!object_is_static(ob)) {
      continue;
    }
    const Mesh *mesh = BKE_object_get_evaluated_mesh(ob);
    if (mesh == nullptr || mesh->faces_num == 0) {
      continue;
    }
    const float4x4 &object_to_world = ob->object_to_world();
    const Span<float3> positions = mesh->vert_positions();
    const Span<int> corner_verts = mesh->corner_verts();
    const Span<int3> corner_tris = mesh->corner_tris();
    const Span<int> tri_faces = mesh->corner_tri_faces();
    const bke::AttributeAccessor attributes = mesh->attributes();
    const VArraySpan<int> material_indices = *attributes.lookup_or_default<int>(
        "material_index", bke::AttrDomain::Face, 0);

    const uint32_t vert_offset = uint32_t(job->positions.size());
    bool used = false;
    for (const int i : corner_tris.index_range()) {
      const int mat_nr = material_indices[tri_faces[i]];
      Material *ma = BKE_object_material_get_eval(ob, short(mat_nr + 1));
      const MaterialGI &gi = materials.lookup_or_add_cb(ma, [&]() { return material_gi(ma); });
      if (gi.skip) {
        continue;
      }
      const int3 tri = corner_tris[i];
      job->tris.append(uint3(vert_offset + uint32_t(corner_verts[tri.x]),
                             vert_offset + uint32_t(corner_verts[tri.y]),
                             vert_offset + uint32_t(corner_verts[tri.z])));
      job->albedo.append(gi.albedo);
      job->emission.append(gi.emission);
      used = true;
    }
    if (used) {
      for (const float3 &p : positions) {
        job->positions.append(math::transform_point(object_to_world, p));
      }
      job->object_count++;
    }
  }
  DEG_OBJECT_ITER_END;

  if (job->tris.is_empty()) {
    r_report = "No static geometry to bake";
    MEM_delete(job);
    return nullptr;
  }
  return job;
}

static gi::BakeInput job_input(const RadiosityBakeJob &job)
{
  static_assert(sizeof(float3) == sizeof(float[3]) && sizeof(uint3) == sizeof(uint32_t[3]));
  gi::BakeInput input;
  input.positions = reinterpret_cast<const float (*)[3]>(job.positions.data());
  input.vert_count = uint32_t(job.positions.size());
  input.tris = reinterpret_cast<const uint32_t (*)[3]>(job.tris.data());
  input.tri_count = uint32_t(job.tris.size());
  input.tri_albedo = reinterpret_cast<const float (*)[3]>(job.albedo.data());
  input.tri_emission = reinterpret_cast<const float (*)[3]>(job.emission.data());
  return input;
}

static std::string count_text(const uint64_t count)
{
  char text[32];
  if (count >= 1000000) {
    SNPRINTF(text, "%.1fM", double(count) / 1e6);
  }
  else {
    SNPRINTF(text, "%.0fk", double(count) / 1e3);
  }
  return text;
}

static std::string bytes_text(const uint64_t bytes)
{
  char text[32];
  if (bytes >= uint64_t(1000) << 20) {
    SNPRINTF(text, "%.1f GB", double(bytes) / double(1 << 30));
  }
  else {
    SNPRINTF(text, "%.0f MB", double(bytes) / double(1 << 20));
  }
  return text;
}

static std::string estimate_text(const gi::BakeEstimate &est)
{
  return "about " + count_text(est.patches) + " patches, adds " + bytes_text(est.blob_bytes) +
         " to the .blend, " + bytes_text(est.memory_bytes) + " of peak memory";
}

/* RAM of the computer in bytes, 0 when unknown. */
static uint64_t physical_memory()
{
#ifdef _WIN32
  MEMORYSTATUSEX status;
  status.dwLength = sizeof(status);
  return GlobalMemoryStatusEx(&status) ? uint64_t(status.ullTotalPhys) : 0;
#else
  const long pages = sysconf(_SC_PHYS_PAGES);
  const long page_size = sysconf(_SC_PAGESIZE);
  return pages > 0 && page_size > 0 ? uint64_t(pages) * uint64_t(page_size) : 0;
#endif
}

bool radiosity_bake_job_check(RadiosityBakeJob *job, std::string &r_report)
{
  const gi::BakeInput input = job_input(*job);
  const uint64_t ram = physical_memory();
  const uint64_t in_use = MEM_get_memory_in_use();
  /* Some of the RAM belongs to the system and the other programs. */
  const uint64_t ram_free = ram - ram / 8;
  const uint64_t memory_max = ram == 0 ? UINT64_MAX : ram_free > in_use ? ram_free - in_use : 0;
  /* The blob is a single ID property. */
  const uint64_t blob_max = uint64_t(INT32_MAX);

  auto fits = [&](const gi::BakeEstimate &est) {
    return est.patches <= est.max_patches && est.blob_bytes <= blob_max &&
           est.memory_bytes <= memory_max;
  };

  const gi::BakeEstimate est = gi::radiosity_bake_estimate(input, job->settings);
  if (fits(est)) {
    r_report = estimate_text(est);
    return true;
  }

  r_report = "Radiosity bake out of limits: " + estimate_text(est) + "\n" +
             "Limits: " + count_text(est.max_patches) + " patches, " + bytes_text(blob_max) +
             " in the .blend, " + bytes_text(ram) + " of RAM on this computer\n";
  /* The same proportion between both sizes, in steps of half a meter. */
  gi::BakeSettings larger = job->settings;
  for (float factor = 1.4f; factor < 200.0f; factor *= 1.4f) {
    larger.patch_size = std::ceil(job->settings.patch_size * factor * 2.0f) / 2.0f;
    larger.probe_spacing = std::ceil(job->settings.probe_spacing * factor * 2.0f) / 2.0f;
    const gi::BakeEstimate other = gi::radiosity_bake_estimate(input, larger);
    if (fits(other)) {
      char sizes[96];
      SNPRINTF(sizes,
               "Try Patch Size %g and Probe Spacing %g: ",
               larger.patch_size,
               larger.probe_spacing);
      r_report += sizes + estimate_text(other);
      return false;
    }
  }
  r_report += "Exclude geometry from the bake (gi_exclude property)";
  return false;
}

void radiosity_bake_job_run(RadiosityBakeJob *job, const std::function<bool(float)> &progress)
{
  const gi::BakeInput input = job_input(*job);
  if (progress) {
    job->settings.progress = [job, &progress](const float fraction) {
      job->cancelled |= !progress(fraction);
      return !job->cancelled;
    };
  }
  job->success = gi::radiosity_bake(input, job->settings, job->blob, &job->stats);
  job->settings.progress = nullptr;
}

static void info_set(IDProperty *group, const char *text)
{
  IDP_ReplaceInGroup(group, bke::idprop::create(GAME_RADIOSITY_INFO_PROP_NAME, text).release());
}

bool radiosity_bake_job_finish(RadiosityBakeJob *job, Scene *scene, std::string &r_report)
{
  if (job->cancelled) {
    r_report = "Radiosity bake canceled";
    return false;
  }
  if (!job->success || job->blob.empty() || job->blob.size() > size_t(INT32_MAX)) {
    r_report =
        "Radiosity bake failed: degenerate geometry, or too large "
        "(raise Patch Size and Probe Spacing)";
    return false;
  }
  IDProperty *group = IDP_EnsureProperties(&scene->id);
  IDPropertyTemplate val = {0};
  val.string.str = reinterpret_cast<const char *>(job->blob.data());
  val.string.len = int(job->blob.size());
  val.string.subtype = IDP_STRING_SUB_BYTE;
  IDP_ReplaceInGroup(group, IDP_New(IDP_STRING, &val, GAME_RADIOSITY_PROP_NAME));

  const gi::BakeStats &s = job->stats;
  char info[256];
  SNPRINTF(info,
           "%d objects, %u patches, %u probes, %.1f MB (%.1f s)",
           job->object_count,
           s.patches,
           s.probes,
           double(s.blob_bytes) / (1024.0 * 1024.0),
           s.seconds);
  info_set(group, info);
  r_report = info;

  DEG_id_tag_update(&scene->id, ID_RECALC_SYNC_TO_EVAL);
  return true;
}

void radiosity_bake_job_free(RadiosityBakeJob *job)
{
  MEM_delete(job);
}

void radiosity_bake_clear(Scene *scene)
{
  if (scene->id.properties == nullptr) {
    return;
  }
  for (const char *name : {GAME_RADIOSITY_PROP_NAME, GAME_RADIOSITY_INFO_PROP_NAME}) {
    if (IDProperty *prop = IDP_GetPropertyFromGroup(scene->id.properties, name)) {
      IDP_FreeFromGroup(scene->id.properties, prop);
    }
  }
  DEG_id_tag_update(&scene->id, ID_RECALC_SYNC_TO_EVAL);
}

/** \} */

}  // namespace blender::eevee_game
