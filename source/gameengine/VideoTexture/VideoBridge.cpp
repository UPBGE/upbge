/* SPDX-License-Identifier: GPL-2.0-or-later */

/** \file VideoBridge.cpp
 *  \ingroup bgevideotex
 */

#if defined(WITH_FFMPEG) && defined(WITH_VULKAN_BACKEND)

#  ifdef _WIN32
#    ifndef NOMINMAX
#      define NOMINMAX
#    endif
#    include <windows.h>
#  else
#    include <unistd.h>
#  endif

#  include "VideoBridge.h"
#  include "VideoHardware.h" /* VideoColorSpace */

#  include <cstdio>
#  include <deque>
#  include <mutex>
#  include <vector>

extern "C" {
#  include <libavutil/hwcontext_vulkan.h>
}
#  ifdef _WIN32
#    include <vulkan/vulkan_win32.h>
#  endif

#  include "BLI_math_base.hh"

#  include "GPU_compute.hh"
#  include "GPU_context.hh"
#  include "GPU_shader.hh"
#  include "GPU_state.hh"
#  include "GPU_texture.hh"
#  include "gpu_shader_create_info.hh"

using namespace blender;

#  ifdef _WIN32
static const VkExternalMemoryHandleTypeFlagBits HANDLE_TYPE =
    VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
#  else
static const VkExternalMemoryHandleTypeFlagBits HANDLE_TYPE =
    VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
#  endif

#  define DEVICE_FUNCTIONS(F) \
    F(vkCreateImage) F(vkDestroyImage) F(vkGetImageMemoryRequirements2) F(vkAllocateMemory) \
    F(vkFreeMemory) F(vkBindImageMemory) F(vkCreateCommandPool) F(vkDestroyCommandPool) \
    F(vkAllocateCommandBuffers) F(vkBeginCommandBuffer) F(vkEndCommandBuffer) \
    F(vkCmdPipelineBarrier) F(vkCmdCopyImage) F(vkCreateFence) F(vkDestroyFence) \
    F(vkWaitForFences) F(vkResetFences) F(vkGetDeviceQueue) F(vkQueueSubmit)

/* Sampled with texelFetch for luma and bilinear filtering for chroma. */
static const char *yuv_to_rgba_source = R"(
void main()
{
  int2 pixel = int2(gl_GlobalInvocationID.xy);
  if (any(greaterThanEqual(pixel, picture_size))) {
    return;
  }

  /* 4:2:0 chroma with left siting: horizontally on the even luma columns, vertically centered. */
  float2 chroma_position = float2(float(pixel.x) * 0.5f + 0.5f, float(pixel.y) * 0.5f + 0.25f);
  /* Do not filter with the padding outside of the picture. */
  chroma_position = min(chroma_position, float2((picture_size + 1) / 2) - 0.5f);
  float2 uv = chroma_position / float2(textureSize(chroma_tx, 0));

  float4 yuv = float4(texelFetch(luma_tx, pixel, 0).r, textureLod(chroma_tx, uv, 0.0f).rg, 1.0f);
  float3 rgb = float3(dot(coefficients_r, yuv), dot(coefficients_g, yuv), dot(coefficients_b, yuv));

  int2 destination = int2(pixel.x, flip ? picture_size.y - 1 - pixel.y : pixel.y);
  imageStore(out_img, destination, float4(saturate(rgb), 1.0f));
}
)";

/* Rows of the matrix converting normalized (y, u, v, 1) samples to RGB. */
static void conversion_coefficients(const int color_space,
                                    const bool full_range,
                                    const int bit_depth,
                                    float r_rows[3][4])
{
  const float kr = color_space == 0 ? 0.299f : color_space == 1 ? 0.2126f : 0.2627f;
  const float kb = color_space == 0 ? 0.114f : color_space == 1 ? 0.0722f : 0.0593f;
  const float kg = 1.0f - kr - kb;

  /* High bit depths are stored in the most significant bits of 16 bit words. */
  const float max_code = float((1 << bit_depth) - 1);
  const float sample_to_code = (bit_depth > 8) ? 65535.0f / float(1 << (16 - bit_depth)) : 255.0f;
  const float unit = float(1 << (bit_depth - 8));
  const float y_black = full_range ? 0.0f : 16.0f * unit;
  const float y_range = full_range ? max_code : 219.0f * unit;
  const float c_range = full_range ? max_code : 224.0f * unit;
  const float c_zero = 128.0f * unit;

  const float y_scale = sample_to_code / y_range;
  const float y_offset = -y_black / y_range;
  const float c_scale = sample_to_code / c_range;
  const float c_offset = -c_zero / c_range;

  const float r_v = 2.0f * (1.0f - kr);
  const float b_u = 2.0f * (1.0f - kb);
  const float g_u = -b_u * kb / kg;
  const float g_v = -r_v * kr / kg;

  const float u_factors[3] = {0.0f, g_u, b_u};
  const float v_factors[3] = {r_v, g_v, 0.0f};
  for (int i = 0; i < 3; i++) {
    r_rows[i][0] = y_scale;
    r_rows[i][1] = u_factors[i] * c_scale;
    r_rows[i][2] = v_factors[i] * c_scale;
    r_rows[i][3] = y_offset + (u_factors[i] + v_factors[i]) * c_offset;
  }
}

/** One plane: an image of the FFmpeg device and the texture of the renderer on its memory. */
struct BridgePlane {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  gpu::Texture *texture = nullptr;
};

/** The planes of one shared frame. */
struct BridgeSlot {
  BridgePlane planes[2];
  /** Where the slot goes back when the last reference to its frame is released. */
  std::mutex *mutex = nullptr;
  std::deque<BridgeSlot *> *free_slots = nullptr;
};

static void release_slot(void *opaque, uint8_t * /*data*/)
{
  BridgeSlot *slot = static_cast<BridgeSlot *>(opaque);
  std::lock_guard lock(*slot->mutex);
  slot->free_slots->push_back(slot);
}

struct VideoBridge::Impl {
  /* Keeps the FFmpeg device alive. */
  AVBufferRef *device_ref = nullptr;
  AVVulkanDeviceContext *vk = nullptr;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t family = 0;
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer command = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;

#  define DECLARE(name) PFN_##name name = nullptr;
  DEVICE_FUNCTIONS(DECLARE)
#  undef DECLARE
  PFN_vkGetPhysicalDeviceMemoryProperties get_memory_properties = nullptr;
#  ifdef _WIN32
  PFN_vkGetMemoryWin32HandleKHR get_memory_handle = nullptr;
#  else
  PFN_vkGetMemoryFdKHR get_memory_handle = nullptr;
#  endif

  std::vector<BridgeSlot> slots;
  /* Taken in the order they were released, so the one being written is not one the renderer
   * still samples. */
  std::deque<BridgeSlot *> free_slots;
  /* Guards free_slots. */
  std::mutex free_mutex;
  /* Guards the command buffer and the fence. */
  std::mutex copy_mutex;
  int width = 0, height = 0, bit_depth = 0;

  gpu::Shader *shader = nullptr;

  bool init(AVHWDeviceContext *ctx, AVBufferRef *ref);
  bool createShader();
  bool createSlots(int new_width, int new_height, int new_bit_depth, int count);
  bool createPlane(BridgePlane &plane, int plane_width, int plane_height, int index);
  void freePlanes();
  bool copy(AVHWFramesContext *ctx, AVVkFrame *vkf, BridgeSlot &slot);
  void dispatch(BridgePlane *source,
                gpu::Texture *target,
                int picture_width,
                int picture_height,
                const float rows[3][4],
                bool flip);
};

bool VideoBridge::Impl::init(AVHWDeviceContext *ctx, AVBufferRef *ref)
{
  device_ref = av_buffer_ref(ref);
  vk = static_cast<AVVulkanDeviceContext *>(ctx->hwctx);
  device = vk->act_dev;

  PFN_vkGetDeviceProcAddr get_device_proc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
      vk->get_proc_addr(vk->inst, "vkGetDeviceProcAddr"));
  get_memory_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
      vk->get_proc_addr(vk->inst, "vkGetPhysicalDeviceMemoryProperties"));
#  define LOAD(name) \
    name = reinterpret_cast<PFN_##name>(get_device_proc(device, #name)); \
    if (name == nullptr) { \
      return false; \
    }
  DEVICE_FUNCTIONS(LOAD)
#  undef LOAD
#  ifdef _WIN32
  get_memory_handle = reinterpret_cast<PFN_vkGetMemoryWin32HandleKHR>(
      get_device_proc(device, "vkGetMemoryWin32HandleKHR"));
#  else
  get_memory_handle = reinterpret_cast<PFN_vkGetMemoryFdKHR>(
      get_device_proc(device, "vkGetMemoryFdKHR"));
#  endif
  if (get_memory_handle == nullptr) {
    return false;
  }

  /* The transfer queue runs beside the renderer. On the graphics queue the card would have to
   * switch between the copy and the drawing. */
  int transfer = -1, graphics = -1;
  for (int i = 0; i < vk->nb_qf; i++) {
    const VkQueueFlags flags = vk->qf[i].flags;
    if (flags & VK_QUEUE_GRAPHICS_BIT) {
      graphics = vk->qf[i].idx;
    }
    else if ((flags & VK_QUEUE_TRANSFER_BIT) &&
             !(flags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_VIDEO_DECODE_BIT_KHR |
                        VK_QUEUE_VIDEO_ENCODE_BIT_KHR)))
    {
      transfer = vk->qf[i].idx;
    }
  }
  if (transfer < 0 && graphics < 0) {
    return false;
  }
  family = uint32_t(transfer >= 0 ? transfer : graphics);
  vkGetDeviceQueue(device, family, 0, &queue);

  VkCommandPoolCreateInfo pool_info = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pool_info.queueFamilyIndex = family;
  if (vkCreateCommandPool(device, &pool_info, nullptr, &pool) != VK_SUCCESS) {
    return false;
  }
  VkCommandBufferAllocateInfo command_info = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  command_info.commandPool = pool;
  command_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  command_info.commandBufferCount = 1;
  VkFenceCreateInfo fence_info = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  return vkAllocateCommandBuffers(device, &command_info, &command) == VK_SUCCESS &&
         vkCreateFence(device, &fence_info, nullptr, &fence) == VK_SUCCESS;
}

bool VideoBridge::Impl::createShader()
{
  using namespace gpu::shader;
  /* The name the runtime shader path declares the resources for. */
  ShaderCreateInfo info("pyGPU_Shader");
  info.local_group_size(8, 8);
  info.sampler(0, ImageType::Float2D, "luma_tx");
  info.sampler(1, ImageType::Float2D, "chroma_tx");
  info.image(
      0, gpu::TextureFormat::UNORM_8_8_8_8, Qualifier::write, ImageReadWriteType::Float2D, "out_img");
  info.push_constant(Type::float4_t, "coefficients_r");
  info.push_constant(Type::float4_t, "coefficients_g");
  info.push_constant(Type::float4_t, "coefficients_b");
  info.push_constant(Type::int2_t, "picture_size");
  info.push_constant(Type::bool_t, "flip");
  info.compute_source_generated = yuv_to_rgba_source;
  shader = GPU_shader_create_from_info_python(
      reinterpret_cast<const GPUShaderCreateInfo *>(&info), false);
  return shader != nullptr;
}

bool VideoBridge::Impl::createPlane(BridgePlane &plane,
                                    const int plane_width,
                                    const int plane_height,
                                    const int index)
{
  const bool high_depth = bit_depth > 8;
  const VkFormat format = (index == 0) ? (high_depth ? VK_FORMAT_R16_UNORM : VK_FORMAT_R8_UNORM) :
                                         (high_depth ? VK_FORMAT_R16G16_UNORM :
                                                       VK_FORMAT_R8G8_UNORM);
  const gpu::TextureFormat gpu_format =
      (index == 0) ?
          (high_depth ? gpu::TextureFormat::UNORM_16 : gpu::TextureFormat::UNORM_8) :
          (high_depth ? gpu::TextureFormat::UNORM_16_16 : gpu::TextureFormat::UNORM_8_8);

  /* Opaque handles need the same parameters on both sides: these are the ones of the import. */
  VkExternalMemoryImageCreateInfo external_info = {
      VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
  external_info.handleTypes = HANDLE_TYPE;
  VkImageCreateInfo image_info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  image_info.pNext = &external_info;
  image_info.imageType = VK_IMAGE_TYPE_2D;
  image_info.format = format;
  image_info.extent = {uint32_t(plane_width), uint32_t(plane_height), 1};
  image_info.mipLevels = 1;
  image_info.arrayLayers = 1;
  image_info.samples = VK_SAMPLE_COUNT_1_BIT;
  image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  image_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (vkCreateImage(device, &image_info, nullptr, &plane.image) != VK_SUCCESS) {
    return false;
  }

  VkMemoryDedicatedRequirements dedicated = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
  VkMemoryRequirements2 requirements = {VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated};
  VkImageMemoryRequirementsInfo2 requirements_info = {
      VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, nullptr, plane.image};
  vkGetImageMemoryRequirements2(device, &requirements_info, &requirements);

  VkPhysicalDeviceMemoryProperties properties;
  get_memory_properties(vk->phys_dev, &properties);
  uint32_t type = UINT32_MAX;
  for (uint32_t i = 0; i < properties.memoryTypeCount; i++) {
    if ((requirements.memoryRequirements.memoryTypeBits & (1u << i)) &&
        (properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
    {
      type = i;
      break;
    }
  }
  if (type == UINT32_MAX) {
    return false;
  }

  VkMemoryDedicatedAllocateInfo dedicated_info = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
  dedicated_info.image = plane.image;
  VkExportMemoryAllocateInfo export_info = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
  export_info.handleTypes = HANDLE_TYPE;
  export_info.pNext = dedicated.requiresDedicatedAllocation ? &dedicated_info : nullptr;
  VkMemoryAllocateInfo allocate_info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  allocate_info.pNext = &export_info;
  allocate_info.allocationSize = requirements.memoryRequirements.size;
  allocate_info.memoryTypeIndex = type;
  if (vkAllocateMemory(device, &allocate_info, nullptr, &plane.memory) != VK_SUCCESS ||
      vkBindImageMemory(device, plane.image, plane.memory, 0) != VK_SUCCESS)
  {
    return false;
  }

#  ifdef _WIN32
  VkMemoryGetWin32HandleInfoKHR handle_info = {
      VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR, nullptr, plane.memory, HANDLE_TYPE};
  HANDLE handle = nullptr;
  if (get_memory_handle(device, &handle_info, &handle) != VK_SUCCESS) {
    return false;
  }
  plane.texture = GPU_texture_create_from_external_memory(
      "video_plane", plane_width, plane_height, 0, gpu_format, HANDLE_TYPE, int64_t(handle));
  /* The import holds its own reference to the memory. */
  CloseHandle(handle);
#  else
  VkMemoryGetFdInfoKHR handle_info = {
      VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr, plane.memory, HANDLE_TYPE};
  int handle = -1;
  if (get_memory_handle(device, &handle_info, &handle) != VK_SUCCESS) {
    return false;
  }
  plane.texture = GPU_texture_create_from_external_memory(
      "video_plane", plane_width, plane_height, 0, gpu_format, HANDLE_TYPE, handle);
  /* A successful import owns the descriptor. */
  if (plane.texture == nullptr) {
    close(handle);
  }
#  endif
  return plane.texture != nullptr;
}

bool VideoBridge::Impl::createSlots(const int new_width,
                                    const int new_height,
                                    const int new_bit_depth,
                                    const int count)
{
  width = new_width;
  height = new_height;
  bit_depth = new_bit_depth;
  slots.resize(count);
  for (BridgeSlot &slot : slots) {
    if (!createPlane(slot.planes[0], width, height, 0) ||
        !createPlane(slot.planes[1], (width + 1) / 2, (height + 1) / 2, 1))
    {
      return false;
    }
    slot.mutex = &free_mutex;
    slot.free_slots = &free_slots;
    free_slots.push_back(&slot);
  }
  /* The renderer considers a new image undefined and changes its layout on first use, which may
   * discard the content. Do that use now, before anything is written. */
  gpu::Texture *scratch = GPU_texture_create_2d("video_scratch",
                                                8,
                                                8,
                                                1,
                                                gpu::TextureFormat::UNORM_8_8_8_8,
                                                GPU_TEXTURE_USAGE_SHADER_WRITE,
                                                nullptr);
  if (scratch == nullptr) {
    return false;
  }
  const float rows[3][4] = {};
  for (BridgeSlot &slot : slots) {
    dispatch(slot.planes, scratch, 8, 8, rows, false);
  }
  GPU_finish();
  GPU_texture_free(scratch);
  return true;
}

void VideoBridge::Impl::freePlanes()
{
  /* At engine exit no context is active, the conversions have been submitted already. */
  if (!slots.empty() && GPU_context_active_get() != nullptr) {
    GPU_finish();
  }
  for (BridgeSlot &slot : slots) {
    for (BridgePlane &plane : slot.planes) {
      if (plane.texture != nullptr) {
        GPU_texture_free(plane.texture);
      }
      if (plane.image != VK_NULL_HANDLE) {
        vkDestroyImage(device, plane.image, nullptr);
      }
      if (plane.memory != VK_NULL_HANDLE) {
        vkFreeMemory(device, plane.memory, nullptr);
      }
      plane = BridgePlane();
    }
  }
}

static VkImageMemoryBarrier layout_barrier(VkImage image,
                                           VkImageLayout old_layout,
                                           VkImageLayout new_layout,
                                           VkAccessFlags source_access,
                                           VkAccessFlags destination_access)
{
  VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  barrier.srcAccessMask = source_access;
  barrier.dstAccessMask = destination_access;
  barrier.oldLayout = old_layout;
  barrier.newLayout = new_layout;
  barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image;
  barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  return barrier;
}

/** Copy the planes of a decoded frame into a slot, and wait for it. */
bool VideoBridge::Impl::copy(AVHWFramesContext *ctx, AVVkFrame *vkf, BridgeSlot &slot)
{
  AVVulkanFramesContext *frames_ctx = static_cast<AVVulkanFramesContext *>(ctx->hwctx);
  AVHWDeviceContext *device_ctx = reinterpret_cast<AVHWDeviceContext *>(device_ref->data);
  BridgePlane *target = slot.planes;

  VkCommandBufferBeginInfo begin_info = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (vkBeginCommandBuffer(command, &begin_info) != VK_SUCCESS) {
    return false;
  }

  frames_ctx->lock_frame(ctx, vkf);

  VkImageMemoryBarrier before[3] = {
      layout_barrier(vkf->img[0],
                     vkf->layout[0],
                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     0,
                     VK_ACCESS_TRANSFER_READ_BIT),
      layout_barrier(target[0].image,
                     VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     0,
                     VK_ACCESS_TRANSFER_WRITE_BIT),
      layout_barrier(target[1].image,
                     VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     0,
                     VK_ACCESS_TRANSFER_WRITE_BIT)};
  vkCmdPipelineBarrier(command,
                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0,
                       0,
                       nullptr,
                       0,
                       nullptr,
                       3,
                       before);
  for (int plane = 0; plane < 2; plane++) {
    VkImageCopy region = {};
    region.srcSubresource = {
        VkImageAspectFlags(plane == 0 ? VK_IMAGE_ASPECT_PLANE_0_BIT : VK_IMAGE_ASPECT_PLANE_1_BIT),
        0,
        0,
        1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {uint32_t(plane == 0 ? width : (width + 1) / 2),
                     uint32_t(plane == 0 ? height : (height + 1) / 2),
                     1};
    vkCmdCopyImage(command,
                   vkf->img[0],
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   target[plane].image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1,
                   &region);
  }
  /* The layout the renderer believes these images are in. */
  VkImageMemoryBarrier after[2];
  for (int plane = 0; plane < 2; plane++) {
    after[plane] = layout_barrier(target[plane].image,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VK_ACCESS_TRANSFER_WRITE_BIT,
                                  0);
  }
  vkCmdPipelineBarrier(command,
                       VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                       0,
                       0,
                       nullptr,
                       0,
                       nullptr,
                       2,
                       after);
  bool ok = vkEndCommandBuffer(command) == VK_SUCCESS;

  if (ok) {
    const uint64_t wait_value = vkf->sem_value[0];
    const uint64_t signal_value = wait_value + 1;
    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkTimelineSemaphoreSubmitInfo timeline = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    timeline.waitSemaphoreValueCount = 1;
    timeline.pWaitSemaphoreValues = &wait_value;
    timeline.signalSemaphoreValueCount = 1;
    timeline.pSignalSemaphoreValues = &signal_value;
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.pNext = &timeline;
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &vkf->sem[0];
    submit.pWaitDstStageMask = &wait_stage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &command;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &vkf->sem[0];
#ifdef __clang__
#  pragma clang diagnostic push
#  pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif
#ifdef __GNUC__
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
    vk->lock_queue(device_ctx, family, 0);
    ok = vkQueueSubmit(queue, 1, &submit, fence) == VK_SUCCESS;
    vk->unlock_queue(device_ctx, family, 0);
#ifdef __clang__
#  pragma clang diagnostic pop
#endif
#ifdef __GNUC__
#  pragma GCC diagnostic pop
#endif
    if (ok) {
      vkf->sem_value[0] = signal_value;
      vkf->layout[0] = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      vkf->access[0] = VK_ACCESS_TRANSFER_READ_BIT;
    }
  }
  frames_ctx->unlock_frame(ctx, vkf);

  if (ok) {
    /* The renderer has no semaphore of this device to wait on. */
    ok = vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
    vkResetFences(device, 1, &fence);
  }
  return ok;
}

void VideoBridge::Impl::dispatch(BridgePlane *source,
                                 gpu::Texture *target,
                                 const int picture_width,
                                 const int picture_height,
                                 const float rows[3][4],
                                 const bool flip)
{
  GPU_shader_bind(shader);
  GPU_shader_uniform_4fv(shader, "coefficients_r", rows[0]);
  GPU_shader_uniform_4fv(shader, "coefficients_g", rows[1]);
  GPU_shader_uniform_4fv(shader, "coefficients_b", rows[2]);
  const int size[2] = {picture_width, picture_height};
  GPU_shader_uniform_int_ex(shader, GPU_shader_get_uniform(shader, "picture_size"), 2, 1, size);
  GPU_shader_uniform_1b(shader, "flip", flip);
  GPU_texture_bind(source[0].texture, 0);
  GPU_texture_bind(source[1].texture, 1);
  GPU_texture_image_bind(target, 0);
  GPU_compute_dispatch(
      shader, divide_ceil_u(picture_width, 8), divide_ceil_u(picture_height, 8), 1);
  GPU_memory_barrier(GPU_BARRIER_TEXTURE_FETCH);
  GPU_texture_image_unbind(target);
  GPU_texture_unbind(source[1].texture);
  GPU_texture_unbind(source[0].texture);
  GPU_shader_unbind();
}

VideoBridge::VideoBridge() : m_impl(new Impl())
{
}

VideoBridge::~VideoBridge()
{
  Impl &impl = *m_impl;
  if (impl.device != VK_NULL_HANDLE && impl.vkDestroyImage != nullptr) {
    impl.freePlanes();
    if (impl.fence != VK_NULL_HANDLE) {
      impl.vkDestroyFence(impl.device, impl.fence, nullptr);
    }
    if (impl.pool != VK_NULL_HANDLE) {
      impl.vkDestroyCommandPool(impl.device, impl.pool, nullptr);
    }
  }
  if (impl.shader != nullptr) {
    GPU_shader_free(impl.shader);
  }
  av_buffer_unref(&impl.device_ref);
  delete m_impl;
}

static int frames_bit_depth(const AVHWFramesContext *ctx)
{
  return ctx->sw_format == AV_PIX_FMT_NV12 ? 8 :
         ctx->sw_format == AV_PIX_FMT_P010 ? 10 :
         ctx->sw_format == AV_PIX_FMT_P012 ? 12 :
                                             0;
}

bool VideoBridge::prepare(AVBufferRef *frames_ref, const int count)
{
  Impl &impl = *m_impl;
  if (frames_ref == nullptr) {
    return false;
  }
  AVHWFramesContext *ctx = reinterpret_cast<AVHWFramesContext *>(frames_ref->data);
  const int bit_depth = frames_bit_depth(ctx);
  return bit_depth != 0 && impl.init(ctx->device_ctx, ctx->device_ref) && impl.createShader() &&
         impl.createSlots(ctx->width, ctx->height, bit_depth, count);
}

bool VideoBridge::stage(AVFrame *frame)
{
  Impl &impl = *m_impl;
  if (frame->format != AV_PIX_FMT_VULKAN || frame->hw_frames_ctx == nullptr) {
    return false;
  }
  AVHWFramesContext *ctx = reinterpret_cast<AVHWFramesContext *>(frame->hw_frames_ctx->data);
  AVVkFrame *vkf = reinterpret_cast<AVVkFrame *>(frame->data[0]);
  /* The shared images have the size the stream had when it was opened. */
  if (ctx->width != impl.width || ctx->height != impl.height ||
      frames_bit_depth(ctx) != impl.bit_depth || vkf->img[1] != VK_NULL_HANDLE)
  {
    return false;
  }

  BridgeSlot *slot = nullptr;
  {
    std::lock_guard lock(impl.free_mutex);
    if (impl.free_slots.empty()) {
      return false;
    }
    slot = impl.free_slots.front();
    impl.free_slots.pop_front();
  }

  /* A frame with the same properties, whose only buffer is the slot. */
  AVFrame *staged = av_frame_alloc();
  staged->buf[0] = av_buffer_create(
      reinterpret_cast<uint8_t *>(slot), sizeof(BridgeSlot), release_slot, slot, 0);
  if (staged->buf[0] == nullptr) {
    release_slot(slot, nullptr);
    av_frame_free(&staged);
    return false;
  }
  bool copied = false;
  {
    std::lock_guard lock(impl.copy_mutex);
    copied = impl.copy(ctx, vkf, *slot);
  }
  if (!copied || av_frame_copy_props(staged, frame) < 0) {
    av_frame_free(&staged);
    return false;
  }
  staged->data[0] = staged->buf[0]->data;
  staged->format = AV_PIX_FMT_VULKAN;
  staged->width = frame->width;
  staged->height = frame->height;
  av_frame_unref(frame);
  av_frame_move_ref(frame, staged);
  av_frame_free(&staged);
  return true;
}

bool VideoBridge::convert(const AVFrame *frame, gpu::Texture *target, const bool flip)
{
  Impl &impl = *m_impl;
  /* A staged frame has no frames context. */
  if (frame->format != AV_PIX_FMT_VULKAN || frame->hw_frames_ctx != nullptr) {
    fprintf(stderr, "VideoTexture: GPU video failed, decoding on the CPU\n");
    return false;
  }
  BridgeSlot *slot = reinterpret_cast<BridgeSlot *>(frame->data[0]);
  float rows[3][4];
  conversion_coefficients(
      VideoColorSpace(frame), frame->color_range == AVCOL_RANGE_JPEG, impl.bit_depth, rows);
  impl.dispatch(slot->planes, target, frame->width, frame->height, rows, flip);
  /* Submit, the slot is written again after a few frames. */
  GPU_flush();
  return true;
}

#endif
