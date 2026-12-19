/* SPDX-License-Identifier: GPL-2.0-or-later */

/** \file VideoHardware.cpp
 *  \ingroup bgevideotex
 */

#ifdef WITH_FFMPEG

#  include "VideoHardware.h"

#  include <cstring>
#  include <mutex>

#  include "BLI_utildefines.hh"

#  ifdef WITH_VULKAN_BACKEND
#    include "GPU_context.hh"
#    include "GPU_platform.hh"
#    include "VideoBridge.h"

extern "C" {
#    include <libavutil/hwcontext_vulkan.h>
#    include <libavutil/pixdesc.h>
}

using namespace blender;

/* Creating a device takes a quarter of a second, all the videos use the same one. */
static std::mutex shared_mutex;
static AVBufferRef *shared_device = nullptr;

/** True when the FFmpeg device runs on the graphics card that renders. */
static bool isRenderDevice(AVBufferRef *ref, const std::vector<uint8_t> &uuid)
{
  if (uuid.size() != VK_UUID_SIZE) {
    return true;
  }
  AVHWDeviceContext *ctx = reinterpret_cast<AVHWDeviceContext *>(ref->data);
  AVVulkanDeviceContext *vk = static_cast<AVVulkanDeviceContext *>(ctx->hwctx);
  PFN_vkGetPhysicalDeviceProperties2 get_properties =
      reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
          vk->get_proc_addr(vk->inst, "vkGetPhysicalDeviceProperties2"));
  if (get_properties == nullptr) {
    return false;
  }
  VkPhysicalDeviceIDProperties id = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
  VkPhysicalDeviceProperties2 properties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
  get_properties(vk->phys_dev, &properties);
  return memcmp(id.deviceUUID, uuid.data(), VK_UUID_SIZE) == 0;
}

/** Memory can only be shared between devices of the same card. */
static AVBufferRef *createDevice(const VideoHardware::Renderer &renderer)
{
  /* By name first, then by index for cards that share the name. */
  const char *names[] = {renderer.name.c_str(), "0", "1", "2", "3"};
  for (const char *name : names) {
    AVBufferRef *device = nullptr;
    if (av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VULKAN, name, nullptr, 0) < 0) {
      continue;
    }
    if (isRenderDevice(device, renderer.uuid)) {
      return device;
    }
    av_buffer_unref(&device);
  }
  return nullptr;
}

#  endif /* WITH_VULKAN_BACKEND */

bool VideoHardware::renderer(Renderer &r_renderer)
{
#  ifdef WITH_VULKAN_BACKEND
  if (GPU_backend_get_type() != GPU_BACKEND_VULKAN || GPU_context_active_get() == nullptr) {
    return false;
  }
  r_renderer.name = GPU_platform_renderer();
  const Span<uint8_t> uuid = GPU_platform_uuid();
  r_renderer.uuid.assign(uuid.begin(), uuid.end());
  return true;
#  else
  (void)r_renderer;
  return false;
#  endif
}

void VideoHardware::releaseDevice()
{
#  ifdef WITH_VULKAN_BACKEND
  std::lock_guard lock(shared_mutex);
  av_buffer_unref(&shared_device);
#  endif
}

VideoHardware *VideoHardware::create(const AVCodecParameters *codecpar, const Renderer &renderer)
{
#  ifdef WITH_VULKAN_BACKEND
  if (!ELEM(codecpar->codec_id,
            AV_CODEC_ID_H264,
            AV_CODEC_ID_HEVC,
            AV_CODEC_ID_AV1,
            AV_CODEC_ID_VP9))
  {
    return nullptr;
  }
  /* Only 4:2:0 without alpha, the conversion shader expects two planes. */
  const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(AVPixelFormat(codecpar->format));
  if (desc == nullptr || desc->log2_chroma_w != 1 || desc->log2_chroma_h != 1 ||
      (desc->flags & AV_PIX_FMT_FLAG_ALPHA))
  {
    return nullptr;
  }
  AVBufferRef *device = nullptr;
  {
    std::lock_guard lock(shared_mutex);
    if (shared_device == nullptr) {
      shared_device = createDevice(renderer);
    }
    if (shared_device != nullptr) {
      device = av_buffer_ref(shared_device);
    }
  }
  if (device == nullptr) {
    return nullptr;
  }
  VideoHardware *hardware = new VideoHardware();
  hardware->m_device = device;
  hardware->m_bridge = new VideoBridge();
  return hardware;
#  else
  (void)codecpar;
  (void)renderer;
  return nullptr;
#  endif
}

VideoHardware::~VideoHardware()
{
#  ifdef WITH_VULKAN_BACKEND
  delete m_bridge;
#  endif
  av_buffer_unref(&m_device);
}

void VideoHardware::attach(AVCodecContext *codecCtx)
{
  codecCtx->hw_device_ctx = av_buffer_ref(m_device);
  codecCtx->get_format = getFormat;
}

AVPixelFormat VideoHardware::getFormat(AVCodecContext *codecCtx, const AVPixelFormat *formats)
{
#  ifdef WITH_VULKAN_BACKEND
  for (const AVPixelFormat *format = formats; *format != AV_PIX_FMT_NONE; format++) {
    if (*format != AV_PIX_FMT_VULKAN) {
      continue;
    }
    AVBufferRef *frames = nullptr;
    if (avcodec_get_hw_frames_parameters(
            codecCtx, codecCtx->hw_device_ctx, AV_PIX_FMT_VULKAN, &frames) < 0)
    {
      break;
    }
    AVHWFramesContext *ctx = reinterpret_cast<AVHWFramesContext *>(frames->data);
    AVVulkanFramesContext *vk = static_cast<AVVulkanFramesContext *>(ctx->hwctx);
    /* The planes are copied from the decoded images. */
    vk->usage = VkImageUsageFlagBits(vk->usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (av_hwframe_ctx_init(frames) < 0) {
      av_buffer_unref(&frames);
      break;
    }
    av_buffer_unref(&codecCtx->hw_frames_ctx);
    codecCtx->hw_frames_ctx = frames;
    return AV_PIX_FMT_VULKAN;
  }
#  endif
  /* The stream cannot be decoded by the device (profile, size). */
  return avcodec_default_get_format(codecCtx, formats);
}

bool VideoHardware::prepare(AVBufferRef *framesRef, const int count)
{
#  ifdef WITH_VULKAN_BACKEND
  return m_bridge->prepare(framesRef, count);
#  else
  (void)framesRef;
  (void)count;
  return false;
#  endif
}

void VideoHardware::stage(AVFrame *frame)
{
#  ifdef WITH_VULKAN_BACKEND
  m_bridge->stage(frame);
#  else
  (void)frame;
#  endif
}

bool VideoHardware::convert(const AVFrame *frame, blender::gpu::Texture *target, const bool flip)
{
#  ifdef WITH_VULKAN_BACKEND
  return m_bridge->convert(frame, target, flip);
#  else
  (void)frame;
  (void)target;
  (void)flip;
  return false;
#  endif
}

#endif /* WITH_FFMPEG */
