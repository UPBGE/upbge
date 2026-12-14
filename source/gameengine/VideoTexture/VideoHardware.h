/* SPDX-License-Identifier: GPL-2.0-or-later */

/** \file VideoHardware.h
 *  \ingroup bgevideotex
 *
 * Video decoding on the GPU with the Vulkan hwaccel of FFmpeg, on a device of its own.
 * VideoBridge converts the decoded images to textures of the renderer, without going through
 * system memory.
 */

#pragma once

#ifdef WITH_FFMPEG

#  include <string>
#  include <vector>

extern "C" {
#  include "ffmpeg_compat.h"
#  include <libavcodec/avcodec.h>
}

namespace blender::gpu {
class Texture;
}

class VideoBridge;

/** YUV matrix of a frame: 0 BT.601, 1 BT.709, 2 BT.2020.
 * Used by the CPU and GPU conversions, so a video looks the same with both. */
inline int VideoColorSpace(const AVFrame *frame)
{
  switch (frame->colorspace) {
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
      return 0;
    case AVCOL_SPC_BT709:
      return 1;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL:
      return 2;
    default:
      /* Untagged: the usual assumption for high and standard definition. */
      return frame->height >= 720 ? 1 : 0;
  }
}

class VideoHardware {
 public:
  /** What is needed to find the card of the renderer from another thread. */
  struct Renderer {
    std::string name;
    std::vector<uint8_t> uuid;
  };
  /** False when the renderer cannot take GPU video. Render thread. */
  static bool renderer(Renderer &r_renderer);
  /** Returns nullptr when the codec or the card cannot decode on the GPU. Any thread. */
  static VideoHardware *create(const AVCodecParameters *codecpar, const Renderer &renderer);
  /** Forget the device that the videos share, it is created again on next use. */
  static void releaseDevice();
  /** Frames of the decoder that uses this object must have been released. */
  ~VideoHardware();

  /** Configure a codec context that is not opened yet. */
  void attach(AVCodecContext *codecCtx);

  /** Get ready for the frames of the context of a decoded frame, with `count` of them held at once
   * at most. Render thread. */
  bool prepare(AVBufferRef *framesRef, int count);

  /** Move a decoded frame out of the decoder, see VideoBridge::stage(). Any thread. */
  void stage(AVFrame *frame);

  /** Convert a staged frame to an RGBA8 texture of the size of the picture. */
  bool convert(const AVFrame *frame, blender::gpu::Texture *target, bool flip);

 private:
  AVBufferRef *m_device = nullptr;
  VideoBridge *m_bridge = nullptr;

  VideoHardware() = default;
  static AVPixelFormat getFormat(AVCodecContext *codecCtx, const AVPixelFormat *formats);
};

#endif /* WITH_FFMPEG */
