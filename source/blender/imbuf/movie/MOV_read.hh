/* SPDX-FileCopyrightText: 2024-2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup imbuf
 *
 * Movie file reading / playback functions.
 */

#pragma once

#include "IMB_imbuf_enums.h"

#include "BLI_function_ref.hh"
#include "BLI_set.hh"
#include "BLI_span.hh"

#include <cstdint>
#include <string>

struct AVCodecContext;
struct AVFrame;
struct AVInputFormat;

namespace blender {

struct ColorManagedColorspaceSettings;
struct IDProperty;
struct ImBuf;
struct MovieReader;
struct MovieProxyBuilder;

/**
 * Opens a movie file for reading / playback.
 * From ib_flags, ImBufFlags::Deinterlace and ImBufFlags::PoolPixels are taken into account.
 * streamindex is for multi-track movie files.
 *
 * Returned MovieReader object can be used in other playback related functions.
 * Note that a valid object will be returned even if file does not exist or is
 * not a video file. The actual initialization is delayed until
 * #MOV_decode_frame is called.
 *
 * When done with playback, use #MOV_close to delete it.
 */
MovieReader *MOV_open_file(const char *filepath,
                           ImBufFlags ib_flags,
                           int streamindex,
                           bool keep_original_colorspace,
                           ColorManagedColorspaceSettings *colorspace_settings);

/** Options for callers that keep the frames on a device or in buffers of their own. */
struct MovieDecodeParams {
  ImBufFlags ib_flags = ImBufFlags::Zero;
  /**
   * Called with the decoder context before it is opened, to attach a decoding device of the
   * caller. When set, the native decoder is used, the one with hardware support, and the user
   * preference for hardware decoding does not apply.
   */
  void (*configure_decoder)(AVCodecContext *codec_ctx, void *user_data) = nullptr;
  void *user_data = nullptr;

  /* For capture devices. */
  /** Demuxer of the device, like dshow or v4l2. Null for files and streams. */
  const AVInputFormat *input_format = nullptr;
  /** Capture size and rate, zero for those of the device. */
  int width = 0;
  int height = 0;
  double framerate = 0.0;
  /** Video standard of an analog device, like "pal". */
  const char *standard = nullptr;

  /** When opening fails, receives the reason. */
  std::string *r_error = nullptr;
};

/**
 * Open a movie, image, stream or capture device to read it with the functions below. It is opened
 * at once, null is returned when it cannot be decoded. Delete with #MOV_close. Can be called from
 * any thread, the frames come in software or on the device of `configure_decoder`.
 *
 * Files are read by frame index. Images, streams and devices have no index, they are read in
 * order with the `next` functions.
 */
MovieReader *MOV_open_decoder(const char *filepath, const MovieDecodeParams &params);

/**
 * Same seek and decode as #MOV_decode_frame, without transfer to system memory nor conversion:
 * a frame decoded by a device stays on it. The caller owns the returned reference and frees it
 * with `av_frame_free`. Null past the end or on errors.
 */
AVFrame *MOV_decode_frame_av(MovieReader *anim, int frame_index);

/**
 * Decode a frame into an RGBA buffer of the caller, 8 bits per channel, without any ImBuf
 * allocation. `dst_w` and `dst_h` must be the size of the movie. With `flip` the first row of the
 * buffer is the bottom one, as in an ImBuf. Only for readers of #MOV_open_decoder.
 */
bool MOV_decode_frame_to_buffer(MovieReader *anim,
                                int frame_index,
                                uint8_t *dst_buf,
                                int dst_w,
                                int dst_h,
                                bool flip);

/**
 * Like #MOV_decode_frame_av and #MOV_decode_frame_to_buffer for the next frame of the input.
 * Null or false at the end, on errors, or when a non blocking input has no frame yet.
 */
AVFrame *MOV_decode_next_frame_av(MovieReader *anim);
bool MOV_decode_next_frame_to_buffer(
    MovieReader *anim, uint8_t *dst_buf, int dst_w, int dst_h, bool flip);

/** False for inputs that only can be read in order, like network streams. */
bool MOV_is_seekable(const MovieReader *anim);
/** Reads return without a frame instead of waiting for it. */
void MOV_set_nonblocking(MovieReader *anim);
/** Pause or resume a network stream. */
void MOV_set_paused(MovieReader *anim, bool paused);
/** Deinterlace the frames of #MOV_decode_frame_to_buffer. */
void MOV_set_deinterlace(MovieReader *anim, bool deinterlace);

/**
 * Open a movie file like #MOV_open_file, and check that it is valid by decoding its first frame.
 * Returns null if it is not.
 */
MovieReader *MOV_open_valid_file(const char *filepath,
                                 ImBufFlags ib_flags,
                                 int streamindex,
                                 bool keep_original_colorspace,
                                 ColorManagedColorspaceSettings *colorspace_settings);

/**
 * Release memory and other resources associated with movie playback.
 */
void MOV_close(MovieReader *anim);

/**
 * Fetches a frame from a movie at given frame position.
 *
 * Internally this will seek within the movie as/if needed. For most movie
 * files, decoding frames sequentially is much more efficient than decoding
 * random frames.
 *
 * If proxy_size is not IMB_PROXY_NONE, a proxy file of given size will
 * be attempted. If it exists, the frame will be decoded from it. If the
 * proxy does not exist, original file will be used.
 *
 * Movies that are <= 8 bits/color channel are returned as byte images;
 * higher bit depth movies are returned as float images. Note that the
 * color space is returned as-is, i.e. a float image might not be in
 * linear space.
 *
 * Returned image can be null if movie file does not exist, is not supported
 * or failed decoding.
 */
ImBuf *MOV_decode_frame(MovieReader *anim,
                        int frame_index,
                        IMB_Proxy_Size preview_size /* = 0 = IMB_PROXY_NONE */);

/**
 * Fetches a frame from a movie used for preview/thumbnails.
 * The frame will be halfway into the file duration.
 * Thumbnail related metadata ("Thumb::Video::*") will be set on the
 * returned image.
 */
ImBuf *MOV_decode_preview_frame(MovieReader *anim);

/**
 * Returns the number of video streams in the movie file backing `anim`.
 * Returns 0 if the file cannot be opened or contains no video streams.
 */
int MOV_get_video_stream_count(MovieReader *anim);

/**
 * Return the length (in frames) of the movie.
 */
int MOV_get_duration_frames(const MovieReader *anim);

/**
 * Return the encoded start offset (in seconds) of the movie.
 */
double MOV_get_start_offset_seconds(const MovieReader *anim);

/**
 * Returns the frames per second of the movie, or zero if
 * the information is not available. Note that if you want the
 * most accurate representation, use #MOV_get_fps_num_denom.
 */
float MOV_get_fps(const MovieReader *anim);

/**
 * Returns the frames per second of the movie as numerator and
 * denominator. False will be returned if the information is
 * not available.
 */
bool MOV_get_fps_num_denom(const MovieReader *anim, short &r_fps_num, float &r_fps_denom);

/**
 * Get movie image width in pixels.
 */
int MOV_get_image_width(const MovieReader *anim);

/**
 * Get movie image height in pixels.
 */
int MOV_get_image_height(const MovieReader *anim);

/**
 * Returns true if movie playback has been fully initialized
 * and is supported. Note that immediately after #MOV_open_file
 * the playback is not initialized yet.
 */
bool MOV_is_initialized_and_valid(const MovieReader *anim);

/**
 * Gets filename (without the folder) part of the movie.
 */
void MOV_get_filename(const MovieReader *anim, MutableCStr filename);

/**
 * Loads metadata of the movie.
 * Metadata is only loaded for already initialized movies.
 */
IDProperty *MOV_load_metadata(MovieReader *anim);

/**
 * Sets multi-view suffix to be used when building proxies for this movie.
 */
void MOV_set_multiview_suffix(MovieReader *anim, const char *suffix);

/* -------------------------------------------------------------------- */
/** \name Movie proxy related functionality
 * \{ */

/**
 * Close any internally opened proxies of this movie.
 */
void MOV_close_proxies(MovieReader *anim);

/**
 * Custom directory to be used for loading or building proxies.
 * By default "BL_proxy" within the directory of the movie file is used.
 */
void MOV_set_custom_proxy_dir(MovieReader *anim, const char *dir);

/**
 * Queries which proxies exist for this movie.
 *
 * Note that it does not check whether proxies are up to date,
 * or valid files; just merely whether the expected files exist.
 *
 * Returns bitmask of #IMB_Proxy_Size flags.
 */
int MOV_get_existing_proxies(const MovieReader *anim);

/**
 * Initialize movie proxies builder.
 */
MovieProxyBuilder *MOV_proxy_builder_start(MovieReader *anim,
                                           int proxy_sizes_in_use,
                                           int quality,
                                           const bool overwrite,
                                           Set<std::string> *processed_paths,
                                           bool build_only_on_bad_performance);

/**
 * Will rebuild all used proxies at once.
 */
void MOV_proxy_builder_process(MovieProxyBuilder *context,
                               const bool *stop,
                               bool *do_update,
                               blender::FunctionRef<void(float progress)> set_progress_fn);

/**
 * Finish building proxies, and delete the builder.
 */
void MOV_proxy_builder_finish(MovieProxyBuilder *context, bool stop);

/** \} */

}  // namespace blender
