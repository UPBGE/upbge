/* SPDX-FileCopyrightText: 2016 by Mike Erwin. All rights reserved.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 */

#include "GPU_texture.hh"

#include "gpu_validation.hh"

#include "gl_context.hh"

#include "gl_vertex_buffer.hh"

namespace blender::gpu {

void GLVertBuf::acquire_data()
{
  if (usage_ == GPU_USAGE_DEVICE_ONLY) {
    return;
  }

  /* Discard previous data if any. */
  MEM_SAFE_DELETE(data_);
  data_ = MEM_new_array_uninitialized<uchar>(this->size_alloc_get(), __func__);
}

void GLVertBuf::release_data()
{
  if (is_wrapper_) {
    return;
  }

  if (read_fence_) {
    glDeleteSync(read_fence_);
    read_fence_ = 0;
  }
  if (read_vbo_id_ != 0) {
    GLContext::buffer_free(read_vbo_id_);
    read_vbo_id_ = 0;
  }

  if (vbo_id_ != 0) {
    GPU_TEXTURE_FREE_SAFE(buffer_texture_);
    GLContext::buffer_free(vbo_id_);
    vbo_id_ = 0;
    memory_usage -= vbo_size_;
  }

  MEM_SAFE_DELETE(data_);
}

bool GLVertBuf::upload_data()
{
  this->bind();
  if (vbo_id_ == 0) {
    return false;
  }
  /* Use the size of the last upload instead of querying the buffer, which can synchronize with
   * the driver. An out of memory error of #glBufferData is not detected here. */
  return is_wrapper_ || vbo_size_ >= this->size_used_get();
}

void GLVertBuf::bind()
{
  BLI_assert(GLContext::get() != nullptr);

  if (vbo_id_ == 0) {
    glGenBuffers(1, &vbo_id_);
  }

  glBindBuffer(GL_ARRAY_BUFFER, vbo_id_);

  if (flag & GPU_VERTBUF_DATA_DIRTY) {
    vbo_size_ = this->size_used_get();

    /* This is fine on some systems but will crash on others. */
    BLI_assert(vbo_size_ != 0);
    /* Orphan the vbo to avoid sync then upload data. */
    // using dynamic copy sounds to work on windows to avoid sync and not only on linux (youle) /*UPBGE*/
    glBufferData(GL_ARRAY_BUFFER, ceil_to_multiple_ul(vbo_size_, 16), nullptr, GL_DYNAMIC_COPY);
    /* Do not transfer data from host to device when buffer is device only. */
    if (usage_ != GPU_USAGE_DEVICE_ONLY) {
      glBufferSubData(GL_ARRAY_BUFFER, 0, vbo_size_, data_);
    }
    memory_usage += vbo_size_;

    if (usage_ == GPU_USAGE_STATIC) {
      MEM_SAFE_DELETE(data_);
    }
    flag &= ~GPU_VERTBUF_DATA_DIRTY;
    flag |= GPU_VERTBUF_DATA_UPLOADED;
  }
}

// upbge
bool GLVertBuf::read_if_ready(void *data)
{
  if (data == nullptr) {
    return false;
  }

  const size_t alloc_size = ceil_to_multiple_ul((size_t)vbo_size_, 16);
  /* Ensure the persistent-mapped readback buffer exists (coherent = GPU writes auto-visible). */
  if (read_vbo_id_ == 0) {
    glGenBuffers(1, &read_vbo_id_);
    glBindBuffer(GL_ARRAY_BUFFER, read_vbo_id_);
    glBufferStorage(GL_ARRAY_BUFFER,
                    alloc_size,
                    nullptr,
                    GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT | GL_MAP_READ_BIT);
    persistent_ptr_ = glMapBufferRange(GL_ARRAY_BUFFER,
                                       0,
                                       alloc_size,
                                       GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT |
                                           GL_MAP_READ_BIT);
    BLI_assert(persistent_ptr_);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
  }

  bool has_result = false;

  /* Step 1: If a fence from a PREVIOUS call is pending, check if it's done.
   * By now (next frame) it should be signaled — zero or near-zero wait. */
  if (read_fence_) {
    GLenum status = glClientWaitSync(read_fence_, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
    if (status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED) {
      /* Previous copy is complete — read from the persistent pointer. */
      memcpy(data, persistent_ptr_, vbo_size_);
      has_result = true;
      glDeleteSync(read_fence_);
      read_fence_ = 0;
      read_if_ready_in_use_ = false;
    }
    else {
      /* Still not ready (unlikely after a full frame). Don't wait — skip this readback.
       * The fence stays alive; we'll check again next frame. */
      return false;
    }
  }

  /* Step 2: Submit a NEW async copy for the next call to pick up. */
  if (GLContext::direct_state_access_support) {
    glCopyNamedBufferSubData(vbo_id_, read_vbo_id_, 0, 0, alloc_size);
  }
  else {
    glBindBuffer(GL_COPY_READ_BUFFER, vbo_id_);
    glBindBuffer(GL_COPY_WRITE_BUFFER, read_vbo_id_);
    glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, alloc_size);
    glBindBuffer(GL_COPY_READ_BUFFER, 0);
    glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
  }

  read_fence_ = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
  read_if_ready_in_use_ = true;

  return has_result;
}

void GLVertBuf::bind_as_ssbo(uint binding)
{
  bind();
  BLI_assert(vbo_id_ != 0);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, binding, vbo_id_);

  /* Track the bound slots in all builds, the shared SSBO validation reads this mask. */
  BLI_assert(binding < GPU_SSBO_TRACKING_MAX);
  if (binding < GPU_SSBO_TRACKING_MAX) {
    GLContext::get()->bound_ssbo_slots |= 1 << binding;
  }
}

void GLVertBuf::bind_as_texture(uint binding)
{
  bind();
  BLI_assert(vbo_id_ != 0);
  if (buffer_texture_ == nullptr) {
    buffer_texture_ = GPU_texture_create_from_vertbuf("vertbuf_as_texture", this);
  }
  GPU_texture_bind(buffer_texture_, binding);
}

bool GLVertBuf::read(void *data) const
{
  BLI_assert(is_active());
  BLI_assert(data != nullptr);
  if (data == nullptr || !is_active()) {
    return false;
  }

  /* Debug: ensure we don't read while mapped buffer is targeted by an async copy. */
  BLI_assert(!read_if_ready_in_use_);
  if (read_if_ready_in_use_) {
    printf("Error: Trying to read vertex buffer while an async copy is in progress.\n");
  }
  void *result = glMapBuffer(GL_ARRAY_BUFFER, GL_READ_ONLY);
  if (result == nullptr) {
    return false;
  }
  memcpy(data, result, size_used_get());
  return glUnmapBuffer(GL_ARRAY_BUFFER) == GL_TRUE;
}

void GLVertBuf::wrap_handle(uint64_t handle)
{
  BLI_assert(vbo_id_ == 0);
  BLI_assert(glIsBuffer(uint(handle)));
  is_wrapper_ = true;
  vbo_id_ = uint(handle);
  /* We assume the data is already on the device, so no need to allocate or send it. */
  flag = GPU_VERTBUF_DATA_UPLOADED;
}

bool GLVertBuf::is_active() const
{
  if (!vbo_id_) {
    return false;
  }
  int active_vbo_id = 0;
  glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &active_vbo_id);
  return vbo_id_ == active_vbo_id;
}

bool GLVertBuf::update_sub(Span<VertBufUpdateRange> ranges, const void *data)
{
  if (G.debug & G_DEBUG_GPU) {
    gpu_vertbuf_validate_non_overlapping_update_ranges(ranges);
  }
  if (vbo_id_ == 0) {
    return false;
  }
  /* This is called in loops, so check against the size of the last upload and bind the buffer
   * instead of querying the driver. The size of wrapped buffers is unknown. */
  for (const VertBufUpdateRange &range : ranges) {
    BLI_assert(data != nullptr || range.size == 0);
    BLI_assert_msg(is_wrapper_ || (range.dest_start <= vbo_size_ &&
                                   range.size <= vbo_size_ - range.dest_start),
                   "Out of bound write to vertex buffer");
    if (data == nullptr && range.size != 0) {
      return false;
    }
    if (!is_wrapper_ &&
        (range.dest_start > vbo_size_ || range.size > vbo_size_ - range.dest_start))
    {
      return false;
    }
  }
  glBindBuffer(GL_ARRAY_BUFFER, vbo_id_);
  for (const VertBufUpdateRange &range : ranges) {
    glBufferSubData(GL_ARRAY_BUFFER,
                    range.dest_start,
                    range.size,
                    static_cast<const uint8_t *>(data) + range.source_start);
  }
  return true;
}

void GLVertBuf::copy_sub(VertBuf &source_buf, Span<VertBufCopyRange> ranges)
{
  GLVertBuf &src = static_cast<GLVertBuf &>(source_buf);
#ifndef NDEBUG
  for (const VertBufCopyRange &range : ranges) {
    BLI_assert(format.stride == source_buf.format.stride);
    BLI_assert_msg(size_t(range.source_first_vertex) + range.vertex_len <= source_buf.vertex_len,
                   "Copy source range exceeds the source vertex buffer bounds");
    BLI_assert_msg(size_t(range.dest_first_vertex) + range.vertex_len <= this->vertex_len,
                   "Copy destination range exceeds the vertex buffer bounds");
  }
  BLI_assert_msg(vbo_id_, "GPU_vertbuf_use() not called on this buffer");
  BLI_assert_msg(src.vbo_id_, "GPU_vertbuf_use() not called on the source buffer");
#endif

  if (G.debug & G_DEBUG_GPU) {
    gpu_vertbuf_validate_non_overlapping_copy_ranges(*this, source_buf, ranges);
  }

  if (GLContext::direct_state_access_support) {
    for (const VertBufCopyRange &range : ranges) {
      const size_t src_offset = size_t(range.source_first_vertex) * src.format.stride;
      const size_t dst_offset = size_t(range.dest_first_vertex) * format.stride;
      const size_t copy_size = size_t(range.vertex_len) * format.stride;
      if (copy_size == 0) {
        continue;
      }
      glCopyNamedBufferSubData(src.vbo_id_, vbo_id_, src_offset, dst_offset, copy_size);
    }
    return;
  }

  bool bound = false;
  for (const VertBufCopyRange &range : ranges) {
    const size_t src_offset = size_t(range.source_first_vertex) * src.format.stride;
    const size_t dst_offset = size_t(range.dest_first_vertex) * format.stride;
    const size_t copy_size = size_t(range.vertex_len) * format.stride;
    if (copy_size == 0) {
      continue;
    }
    if (!bound) {
      glBindBuffer(GL_COPY_READ_BUFFER, src.vbo_id_);
      glBindBuffer(GL_COPY_WRITE_BUFFER, vbo_id_);
      bound = true;
    }
    glCopyBufferSubData(
        GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, src_offset, dst_offset, copy_size);
  }
  if (bound) {
    glBindBuffer(GL_COPY_READ_BUFFER, 0);
    glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
  }
}

}  // namespace blender::gpu
