/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw
 */

#include "BLI_array_utils.hh"
#include "BLI_math_vector_c.hh"

#include "extract_mesh.hh"

#include "draw_subdivision.hh"

namespace blender::draw {

// === Utilitary function for FLOAT4 (GPU DEFORM) ===

static void extract_positions_mesh_float4(const MeshRenderData &mr, MutableSpan<float4> vbo_data)
{
  MutableSpan corners_data = vbo_data.take_front(mr.corners_num);
  MutableSpan loose_edge_data = vbo_data.slice(mr.corners_num, mr.loose_edges.size() * 2);
  MutableSpan loose_vert_data = vbo_data.take_back(mr.loose_verts.size());

  threading::memory_bandwidth_bound_task(
      mr.vert_positions.size_in_bytes() + mr.corner_verts.size_in_bytes() +
          vbo_data.size_in_bytes() + mr.loose_edges.size(),
      [&]() {
        for (int i = 0; i < corners_data.size(); ++i) {
          const float3 &pos = mr.vert_positions[mr.corner_verts[i]];
          corners_data[i] = float4(pos.x, pos.y, pos.z, 1.0f);
        }
        // Loose edges
        for (int i = 0; i < mr.loose_edges.size(); ++i) {
          const int2 &edge = mr.edges[mr.loose_edges[i]];
          const float3 &pos0 = mr.vert_positions[edge[0]];
          const float3 &pos1 = mr.vert_positions[edge[1]];
          loose_edge_data[i * 2 + 0] = float4(pos0.x, pos0.y, pos0.z, 1.0f);
          loose_edge_data[i * 2 + 1] = float4(pos1.x, pos1.y, pos1.z, 1.0f);
        }
        // Loose vertices
        for (int i = 0; i < mr.loose_verts.size(); ++i) {
          const float3 &pos = mr.vert_positions[mr.loose_verts[i]];
          loose_vert_data[i] = float4(pos.x, pos.y, pos.z, 1.0f);
        }
      });
}

static void extract_positions_bm_float4(const MeshRenderData &mr, MutableSpan<float4> vbo_data)
{
  const BMesh &bm = *mr.bm;
  MutableSpan corners_data = vbo_data.take_front(mr.corners_num);
  MutableSpan loose_edge_data = vbo_data.slice(mr.corners_num, mr.loose_edges.size() * 2);
  MutableSpan loose_vert_data = vbo_data.take_back(mr.loose_verts.size());

  threading::parallel_for(IndexRange(bm.totface), 2048, [&](const IndexRange range) {
    for (const int face_index : range) {
      const BMFace &face = *BM_face_at_index(&const_cast<BMesh &>(bm), face_index);
      const BMLoop *loop = BM_FACE_FIRST_LOOP(&face);
      for ([[maybe_unused]] const int i : IndexRange(face.len)) {
        const int index = BM_elem_index_get(loop);
        const float3 pos = bm_vert_co_get(mr, loop->v);
        corners_data[index] = float4(pos.x, pos.y, pos.z, 1.0f);
        loop = loop->next;
      }
    }
  });

  const IndexMask &loose_edges = mr.loose_edges;
  threading::parallel_for(loose_edges.index_range(), 4096, [&](const IndexRange range) {
    for (const int i : range) {
      const BMEdge &edge = *BM_edge_at_index(&const_cast<BMesh &>(bm), loose_edges[i]);
      const float3 pos0 = bm_vert_co_get(mr, edge.v1);
      const float3 pos1 = bm_vert_co_get(mr, edge.v2);
      loose_edge_data[i * 2 + 0] = float4(pos0.x, pos0.y, pos0.z, 1.0f);
      loose_edge_data[i * 2 + 1] = float4(pos1.x, pos1.y, pos1.z, 1.0f);
    }
  });

  const IndexMask &loose_verts = mr.loose_verts;
  threading::parallel_for(loose_verts.index_range(), 2048, [&](const IndexRange range) {
    for (const int i : range) {
      const BMVert &vert = *BM_vert_at_index(&const_cast<BMesh &>(bm), loose_verts[i]);
      const float3 pos = bm_vert_co_get(mr, &vert);
      loose_vert_data[i] = float4(pos.x, pos.y, pos.z, 1.0f);
    }
  });
}

/* Original Blender code */

static void extract_vert_positions_mesh(const MeshRenderData &mr,
                                        MutableSpan<float3> vert_data,
                                        MutableSpan<float3> loose_data)
{
  MutableSpan loose_edge_data = loose_data.take_front(mr.loose_edges.size() * 2);
  MutableSpan loose_vert_data = loose_data.take_back(mr.loose_verts.size());
  threading::memory_bandwidth_bound_task(
      mr.vert_positions.size_in_bytes() * 2 + loose_data.size_in_bytes(), [&]() {
        array_utils::copy(mr.vert_positions, vert_data);
        extract_mesh_loose_edge_data(mr.vert_positions, mr.edges, mr.loose_edges, loose_edge_data);
        array_utils::gather(mr.vert_positions, mr.loose_verts, loose_vert_data);
      });
}

static void extract_vert_positions_bmesh(const MeshRenderData &mr,
                                         MutableSpan<float3> vert_data,
                                         MutableSpan<float3> loose_data)
{
  const BMesh &bm = *mr.bm;
  MutableSpan loose_edge_data = loose_data.take_front(mr.loose_edges.size() * 2);
  MutableSpan loose_vert_data = loose_data.take_back(mr.loose_verts.size());

  threading::parallel_for(IndexRange(bm.totvert), 4096, [&](const IndexRange range) {
    for (const int i : range) {
      vert_data[i] = bm_vert_co_get(mr, BM_vert_at_index(&const_cast<BMesh &>(bm), i));
    }
  });

  mr.loose_edges.foreach_index(
      [&](const int i, const int pos) {
        const BMEdge &edge = *BM_edge_at_index(&const_cast<BMesh &>(bm), i);
        loose_edge_data[pos * 2 + 0] = bm_vert_co_get(mr, edge.v1);
        loose_edge_data[pos * 2 + 1] = bm_vert_co_get(mr, edge.v2);
      },
      exec_mode::grain_size(4096));

  mr.loose_verts.foreach_index(
      [&](const int i, const int pos) {
        const BMVert &vert = *BM_vert_at_index(&const_cast<BMesh &>(bm), i);
        loose_vert_data[pos] = bm_vert_co_get(mr, &vert);
      },
      exec_mode::grain_size(2048));
}

gpu::VertBufPtr extract_positions(const MeshRenderData &mr, MeshBufferCache &cache)
{
  /* UPBGE: When GPU deform playback is active we need a float4 position VBO for compute shaders. */
  const bool use_gpu_deform = mr.mesh && mr.mesh->is_running_gpu_animation_playback;

  if (use_gpu_deform) {
    static const GPUVertFormat format_gpu_deform = GPU_vertformat_from_attribute(
        "pos", gpu::VertAttrType::SFLOAT_32_32_32_32);

    gpu::VertBufPtr vbo = gpu::VertBufPtr(GPU_vertbuf_create_with_format(format_gpu_deform));
    GPU_vertbuf_data_alloc(*vbo, mr.corners_num + mr.loose_indices_num);

    MutableSpan<float4> vbo_data = vbo->data<float4>();
    if (mr.extract_type == MeshExtractType::Mesh) {
      extract_positions_mesh_float4(mr, vbo_data);
    }
    else {
      extract_positions_bm_float4(mr, vbo_data);
    }
    return vbo;
  }

  /* Standard Blender path. */
  static const GPUVertFormat format = GPU_vertformat_from_attribute(
      "pos", gpu::VertAttrType::SFLOAT_32_32_32);

  gpu::VertBufPtr vert_vbo = gpu::VertBufPtr(GPU_vertbuf_create_with_format(format));
  GPU_vertbuf_data_alloc(*vert_vbo, mr.verts_num);
  Array<float3> loose_data(mr.loose_indices_num);

  if (mr.extract_type == MeshExtractType::Mesh) {
    extract_vert_positions_mesh(mr, vert_vbo->data<float3>(), loose_data);
  }
  else {
    extract_vert_positions_bmesh(mr, vert_vbo->data<float3>(), loose_data);
  }

  gpu::VertBufPtr vbo = gpu::VertBufPtr(
      GPU_vertbuf_create_on_device(format, mr.corners_num + mr.loose_indices_num));
  gather_vert_to_corner_gpu(mr, cache, *vert_vbo, *vbo);
  loose_data_upload(mr, loose_data.as_span(), *vbo);
  return vbo;
}

static void extract_loose_positions_subdiv(const DRWSubdivCache &subdiv_cache,
                                           const MeshRenderData &mr,
                                           gpu::VertBuf &vbo)
{
  const IndexMask &loose_verts = mr.loose_verts;
  const int loose_edges_num = mr.loose_edges.size();
  if (loose_verts.is_empty() && loose_edges_num == 0) {
    return;
  }

  /* Make sure buffer is active for sending loose data. */
  GPU_vertbuf_use(&vbo);

  const int resolution = subdiv_cache.resolution;
  const Span<float3> cached_positions = subdiv_cache.loose_edge_positions;
  const int verts_per_edge = subdiv_verts_per_coarse_edge(subdiv_cache);
  const int edges_per_edge = subdiv_edges_per_coarse_edge(subdiv_cache);

  const int loose_geom_start = subdiv_cache.num_subdiv_loops;

  /* Loose edges */
  Vector<gpu::VertBufUpdateRange> edge_ranges;
  edge_ranges.reserve(loose_edges_num * edges_per_edge);
  for (const int i : IndexRange(loose_edges_num)) {
    const int edge_offset = loose_geom_start + i * verts_per_edge;
    for (const int edge : IndexRange(edges_per_edge)) {
      edge_ranges.append(
          gpu::VertBufUpdateRange{.source_start = uint((i * resolution + edge) * sizeof(float3)),
                                  .dest_start = uint((edge_offset + edge * 2) * sizeof(float3)),
                                  .size = uint(2 * sizeof(float3))});
    }
  }
  if (!edge_ranges.is_empty()) {
    vbo.update_sub(edge_ranges, cached_positions.data());
  }

  /* Loose verts. */
  const int loose_verts_start = loose_geom_start + loose_edges_num * verts_per_edge;
  const Span<float3> positions = mr.vert_positions;
  Vector<gpu::VertBufUpdateRange> vert_ranges;
  vert_ranges.reserve(loose_verts.size());
  loose_verts.foreach_index([&](const int i, const int pos) {
    vert_ranges.append(
        gpu::VertBufUpdateRange{.source_start = uint(i * sizeof(float3)),
                                .dest_start = uint((loose_verts_start + pos) * sizeof(float3)),
                                .size = uint(sizeof(float3))});
  });
  if (!vert_ranges.is_empty()) {
    vbo.update_sub(vert_ranges, positions.data());
  }
}

gpu::VertBufPtr extract_positions_subdiv(const DRWSubdivCache &subdiv_cache,
                                         const MeshRenderData &mr,
                                         gpu::VertBufPtr *orco_vbo)
{
  static const GPUVertFormat format = GPU_vertformat_from_attribute(
      "pos", gpu::VertAttrType::SFLOAT_32_32_32);
  gpu::VertBufPtr vbo = gpu::VertBufPtr(
      GPU_vertbuf_create_on_device(format, subdiv_full_vbo_size(mr, subdiv_cache)));

  if (subdiv_cache.num_subdiv_loops == 0) {
    extract_loose_positions_subdiv(subdiv_cache, mr, *vbo);
    return vbo;
  }

  if (orco_vbo) {
    /* FIXME(fclem): We use the last component as a way to differentiate from generic vertex
     * attributes. This is a substantial waste of video-ram and should be done another way.
     * Unfortunately, at the time of writing, I did not found any other "non disruptive"
     * alternative. */
    static const GPUVertFormat format = GPU_vertformat_from_attribute(
        "orco", gpu::VertAttrType::SFLOAT_32_32_32_32);
    *orco_vbo = gpu::VertBufPtr(
        GPU_vertbuf_create_on_device(format, subdiv_cache.num_subdiv_loops));
  }

  draw_subdiv_extract_pos(subdiv_cache, vbo.get(), orco_vbo ? orco_vbo->get() : nullptr);

  extract_loose_positions_subdiv(subdiv_cache, mr, *vbo);
  return vbo;
}

}  // namespace blender::draw
