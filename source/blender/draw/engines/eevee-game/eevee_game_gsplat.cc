/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee_game
 */

#include "eevee_game_gsplat.hh"

#include "eevee_game_instance.hh"
#include "eevee_game_shader_defines.hh"

#include "BKE_object.hh"

#include "BLI_math_base_c.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector.hh"

#include "DNA_object_types.h"
#include "DNA_pointcloud_types.h"

#include "GPU_capabilities.hh"
#include "GPU_compute.hh"
#include "GPU_debug.hh"
#include "GPU_shader.hh"
#include "GPU_state.hh"
#include "GPU_storage_buffer.hh"
#include "GPU_uniform_buffer.hh"

#include "DRW_render.hh"

#include "draw_cache_impl.hh"
#include "draw_defines.hh"
#include "draw_gsplat_private.hh"

namespace blender::eevee_game {

GSplatSortModule::~GSplatSortModule()
{
  if (histogram_ != nullptr) {
    GPU_storagebuf_free(histogram_);
  }
}

void GSplatSortModule::begin_sync()
{
  sync_index_++;
  for (auto item : entries_.items()) {
    item.value->synced = false;
  }
}

void GSplatSortModule::end_sync()
{
  /* What was not synced for a few frames is gone: free its buffer. */
  Vector<uint64_t> stale;
  for (auto item : entries_.items()) {
    if (sync_index_ - item.value->last_sync > 8) {
      stale.append(item.key);
    }
  }
  for (const uint64_t key : stale) {
    entries_.remove(key);
  }
}

gpu::VertBuf **GSplatSortModule::order_get(Object *ob, uint64_t key)
{
  PointCloud &pointcloud = DRW_object_get_data_for_drawing<PointCloud>(*ob);
  const int needed = std::max(pointcloud.totpoint, 1);

  std::unique_ptr<Entry> &entry = entries_.lookup_or_add_cb(key,
                                                            []() { return std::make_unique<Entry>(); });
  if (entry->order == nullptr || entry->capacity != needed) {
    entry->order = gpu::VertBuf::from_size<uint32_t>(
        needed, GPU_USAGE_STATIC | GPU_USAGE_DEVICE_ONLY | GPU_USAGE_FLAG_BUFFER_TEXTURE_ONLY);
    entry->order_ptr = entry->order.get();
    entry->capacity = needed;
  }
  entry->ob = ob;
  entry->synced = true;
  entry->last_sync = sync_index_;
  /* The draw binds the handle, which lives as long as the entry. */
  return &entry->order_ptr;
}

void GSplatSortModule::sort(const float4x4 &viewmat)
{
  bool any = false;
  for (auto item : entries_.items()) {
    any |= item.value->synced;
  }
  if (!any) {
    return;
  }

  GPU_debug_group_begin("GSplat.Sort");

  if (histogram_ == nullptr) {
    histogram_ = GPU_storagebuf_create(sizeof(uint32_t) * GSPLAT_SORT_BINS);
  }

  gpu::Shader *histogram_sh = inst_.shaders.static_shader_get(SH_GSPLAT_SORT_HISTOGRAM);
  gpu::Shader *scan_sh = inst_.shaders.static_shader_get(SH_GSPLAT_SORT_SCAN);
  gpu::Shader *scatter_sh = inst_.shaders.static_shader_get(SH_GSPLAT_SORT_SCATTER);

  const int64_t max_groups = GPU_max_work_group_count(0);

  for (auto item : entries_.items()) {
    Entry &entry = *item.value;
    if (!entry.synced || entry.ob == nullptr) {
      continue;
    }
    Object *ob = entry.ob;
    PointCloud &pointcloud = DRW_object_get_data_for_drawing<PointCloud>(*ob);
    const int count = pointcloud.totpoint;
    if (count <= 0 || pointcloud.type != PointCloudType::GSplat) {
      continue;
    }
    draw::GSplatEvalCache &cache = draw::GSplatEvalCache::get(pointcloud);
    gpu::VertBuf *shape_data = cache.shape_data_buf_get();
    gpu::UniformBuf *infos = cache.infos_buf_get();
    if (shape_data == nullptr || infos == nullptr) {
      continue;
    }

    /* Depth range of the object: its bounds in view space. */
    const std::optional<Bounds<float3>> bounds = BKE_object_boundbox_get(ob);
    if (!bounds) {
      continue;
    }
    const float4x4 object_to_view = viewmat * ob->object_to_world();
    float near_depth = FLT_MAX;
    float far_depth = -FLT_MAX;
    for (int i = 0; i < 8; i++) {
      const float3 corner((i & 1) ? bounds->max.x : bounds->min.x,
                          (i & 2) ? bounds->max.y : bounds->min.y,
                          (i & 4) ? bounds->max.z : bounds->min.z);
      const float depth = -math::transform_point(object_to_view, corner).z;
      near_depth = std::min(near_depth, depth);
      far_depth = std::max(far_depth, depth);
    }
    /* A little slack: the center of a splat is inside the bounds, but of the evaluated data. */
    const float span = std::max(far_depth - near_depth, 1e-4f);
    far_depth += span * 0.01f;
    const float bins_per_depth = float(GSPLAT_SORT_BINS - 1) / (span * 1.02f);

    GPU_storagebuf_clear_to_zero(histogram_);
    GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE);

    auto bind_common = [&](gpu::Shader *shader) {
      GPU_shader_bind(shader);
      GPU_uniformbuf_bind(infos, DRW_OBJ_DATA_INFO_UBO_SLOT);
      GPU_vertbuf_bind_as_ssbo(shape_data, GPU_shader_get_ssbo_binding(shader, "shape_data"));
      GPU_storagebuf_bind(histogram_, GPU_shader_get_ssbo_binding(shader, "histogram"));
      GPU_shader_uniform_mat4(shader, "object_to_view", object_to_view.ptr());
      GPU_shader_uniform_1f(shader, "far_depth", far_depth);
      GPU_shader_uniform_1f(shader, "bins_per_depth", bins_per_depth);
      GPU_shader_uniform_1i(shader, "count", count);
    };
    auto dispatch_all = [&](gpu::Shader *shader) {
      const int64_t per_dispatch = max_groups * GSPLAT_SORT_GROUP_SIZE;
      for (int64_t start = 0; start < count; start += per_dispatch) {
        GPU_shader_uniform_1i(shader, "start", int(start));
        const int64_t n = std::min<int64_t>(count - start, per_dispatch);
        GPU_compute_dispatch(shader, uint(divide_ceil_u(uint(n), GSPLAT_SORT_GROUP_SIZE)), 1, 1);
      }
    };

    bind_common(histogram_sh);
    dispatch_all(histogram_sh);
    GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE);

    GPU_shader_bind(scan_sh);
    GPU_storagebuf_bind(histogram_, GPU_shader_get_ssbo_binding(scan_sh, "histogram"));
    GPU_compute_dispatch(scan_sh, 1, 1, 1);
    GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE);

    bind_common(scatter_sh);
    GPU_vertbuf_bind_as_ssbo(entry.order.get(), GPU_shader_get_ssbo_binding(scatter_sh, "order"));
    dispatch_all(scatter_sh);
    /* Read by the vertex shader as a buffer texture. */
    GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE | GPU_BARRIER_TEXTURE_FETCH);
  }

  GPU_debug_group_end();
}

}  // namespace blender::eevee_game
