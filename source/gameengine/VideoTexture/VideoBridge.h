/* SPDX-License-Identifier: GPL-2.0-or-later */

/** \file VideoBridge.h
 *  \ingroup bgevideotex
 *
 * Frames decoded on the Vulkan device of FFmpeg are copied, inside video memory, into images that
 * the renderer imports with GPU_texture_create_from_external_memory, then converted to RGBA with
 * the public GPU API. Nothing inside the GPU module or GHOST is specific to video.
 */

#pragma once

#if defined(WITH_FFMPEG) && defined(WITH_VULKAN_BACKEND)

extern "C" {
#  include "ffmpeg_compat.h"
#  include <libavcodec/avcodec.h>
}

namespace blender::gpu {
class Texture;
}

class VideoBridge {
 public:
  VideoBridge();
  ~VideoBridge();

  /** Create the shared images for frames of this context. Render thread, before decoding starts. */
  bool prepare(AVBufferRef *frames_ref, int count);

  /** Copy a decoded frame into a free shared image and make the frame refer to it, releasing the
   * surface of the decoder. The image is free again when the last reference to the frame is gone.
   * Any thread. On failure the frame is left as it is, and convert() rejects it. */
  bool stage(AVFrame *frame);

  /** Convert a staged frame to an RGBA8 texture of the size of the picture. Render thread. */
  bool convert(const AVFrame *frame, blender::gpu::Texture *target, bool flip);

 private:
  struct Impl;
  Impl *m_impl;
};

#endif
