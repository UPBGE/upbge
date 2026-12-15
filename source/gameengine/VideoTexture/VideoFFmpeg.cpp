/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright 2007 The Zdeno Ash Miklas. */

/** \file gameengine/VideoTexture/VideoFFmpeg.cpp
 *  \ingroup bgevideotex
 */

#ifdef WITH_FFMPEG

#  include "KX_Globals.h"
#  include "KX_KetsjiEngine.h"
#  include "VideoFFmpeg.h"

#  include <cmath>
#  include <iostream>
#  include <set>

#  include "SCA_SoundActuator.h"
#  include "VideoAudio.h"

// INT64_C fix for some linux machines (C99ism)
#  ifndef __STDC_CONSTANT_MACROS
#    define __STDC_CONSTANT_MACROS
#    ifdef __STDC_CONSTANT_MACROS /* quiet warning */
#    endif
#  endif

#  include <stdint.h>
#  include <string>

#  include "MEM_guardedalloc.h"

#  include "Exception.h"
#  include "BLI_listbase.hh"
#  include "BLI_string.hh"
#  include "BLI_task_c.hh"
#  include "BLI_time.hh"
#  include "MOV_read.hh"


extern "C" {
#  include <libavutil/imgutils.h>
#  include <libavcodec/avcodec.h>

using namespace blender;
}

// default framerate
const double defFrameRate = 25.0;

/* Videos that hold a GPU decoder or a sound. */
static std::set<VideoFFmpeg *> engineVideos;

// macro for exception handling and logging
#  define CATCH_EXCP \
    catch (Exception & exp) \
    { \
      exp.report(); \
      m_status = SourceError; \
    }

// class RenderVideo

// constructor
VideoFFmpeg::VideoFFmpeg(HRESULT *hRslt)
    : VideoBase(),
      m_frameRGB(nullptr),
      m_deinterlace(false),
      m_preseek(0),
      m_baseFrameRate(25.0),
      m_lastFrame(-1),
      m_eof(false),
      m_externTime(false),
      m_curPosition(-1),
      m_startTime(0),
      m_captWidth(0),
      m_captHeight(0),
      m_captRate(0.f),
      m_isImage(false),
      m_isThreaded(false),
      m_isStreaming(false),
      m_stopThread(false),
      m_cacheStarted(false)
{
  // set video format
  m_format = RGB24;
  m_hardware = nullptr;
  m_frameHW = nullptr;
  m_frameCurrent = nullptr;
  m_serial = 0;
  m_gpuRequest = false;
  m_gpuAvail = false;
  m_sound = nullptr;
  m_audioEnabled = false;
  m_audioVolume = 1.0f;
  m_audioDelay = 0.0f;
  m_actuator = nullptr;
  m_soundTime = 0.0;
  m_soundWall = 0.0;
  m_clockStarted = false;
  m_firstRequest = -1.0;
  // force flip because ffmpeg always return the image in the wrong orientation for texture
  setFlip(true);
  // construction is OK
  *hRslt = S_OK;
  pthread_mutex_init(&m_cacheMutex, nullptr);
  BLI_listbase_clear(&m_frameCacheFree);
  BLI_listbase_clear(&m_frameCacheBase);
}

// destructor
VideoFFmpeg::~VideoFFmpeg()
{
}

void VideoFFmpeg::refresh(void)
{
  // a fixed image will not refresh because it is loaded only once at creation
  if (m_isImage)
    return;
  m_avail = false;
  m_gpuAvail = false;
}

// release components
bool VideoFFmpeg::release()
{
  if (m_opening) {
    m_opening->thread.join();
    freeStream(m_opening->stream);
    m_opening.reset();
  }
  setClock(nullptr);
  setOnEnd(nullptr);
  clearCues();
  for (PyObject *callback : m_events) {
    Py_DECREF(callback);
  }
  m_events.clear();
  // release
  stopCache();
  freeReader();
  setAudio(false);
  setActuator(nullptr);
  engineVideos.erase(this);

  if (m_frameRGB) {
    MEM_delete(m_frameRGB->data[0]);
    av_frame_free(&m_frameRGB);
    m_frameRGB = nullptr;
  }
  m_status = SourceStopped;
  m_lastFrame = -1;
  return true;
}

AVFrame *VideoFFmpeg::allocFrameRGB()
{
  AVFrame *frame;
  frame = av_frame_alloc();
  const AVPixelFormat format = (m_format == RGBA32) ? AV_PIX_FMT_RGBA : AV_PIX_FMT_RGB24;
  const int width = frameWidth();
  const int height = frameHeight();
  av_image_fill_arrays(
      frame->data,
      frame->linesize,
      (uint8_t *)MEM_new_zeroed(av_image_get_buffer_size(format, width, height, 1), "ffmpeg rgb"),
      format,
      width,
      height,
      1);
  return frame;
}

/* -------------------------------------------------------------------- */
/* Reading with the movie module. */

int VideoFFmpeg::frameWidth() const
{
  return MOV_get_image_width(m_reader);
}

int VideoFFmpeg::frameHeight() const
{
  return MOV_get_image_height(m_reader);
}

void VideoFFmpeg::setDeinterlace(bool deinterlace)
{
  m_deinterlace = deinterlace;
  if (m_reader) {
    MOV_set_deinterlace(m_reader, deinterlace);
  }
}

void VideoFFmpeg::configureDecoder(AVCodecContext *codecCtx, void *data)
{
  Stream *stream = static_cast<Stream *>(data);
  AVCodecParameters *codecpar = avcodec_parameters_alloc();
  avcodec_parameters_from_context(codecpar, codecCtx);
  stream->hardware = VideoHardware::create(codecpar, *stream->renderer);
  avcodec_parameters_free(&codecpar);
  if (stream->hardware) {
    /* The GPU does the work, more threads only hold more frames. */
    codecCtx->thread_count = 1;
    /* The movie module keeps two frames, the others are released as soon as they are copied. */
    codecCtx->extra_hw_frames = 6;
    stream->hardware->attach(codecCtx);
  }
}

/* FFmpeg reports that http sources can be seeked, but it is really not desirable. */
static bool isNetworkStream(const char *filename)
{
  return !strncmp(filename, "http://", 7) || !strncmp(filename, "rtsp://", 7);
}

void VideoFFmpeg::freeStream(Stream &stream)
{
  /* The decoder of the reader holds frames of the device. */
  MOV_close(stream.reader);
  stream.reader = nullptr;
  av_buffer_unref(&stream.frames);
  delete stream.hardware;
  stream.hardware = nullptr;
}

bool VideoFFmpeg::openDecoder(const char *filename,
                              const MovieDecodeParams &device,
                              const VideoHardware::Renderer *renderer,
                              Stream &r_stream)
{
  MovieDecodeParams params = device;
  params.r_error = &r_stream.error;

  if (renderer) {
    r_stream.renderer = renderer;
    params.configure_decoder = configureDecoder;
    params.user_data = &r_stream;
    r_stream.reader = MOV_open_decoder(filename, params);
    /* The first frame tells whether the GPU really decodes. */
    if (r_stream.reader && r_stream.hardware) {
      const bool sequential = isNetworkStream(filename) || !MOV_is_seekable(r_stream.reader);
      AVFrame *first = sequential ? MOV_decode_next_frame_av(r_stream.reader) :
                                    MOV_decode_frame_av(r_stream.reader, 0);
      if (first && first->format == AV_PIX_FMT_VULKAN) {
        r_stream.frames = av_buffer_ref(first->hw_frames_ctx);
      }
      av_frame_free(&first);
    }
    if (r_stream.frames == nullptr) {
      /* Let the module choose the decoder, the native one may not decode on the CPU. */
      freeStream(r_stream);
      params.configure_decoder = nullptr;
    }
    r_stream.renderer = nullptr;
  }
  if (r_stream.reader == nullptr) {
    r_stream.reader = MOV_open_decoder(filename, params);
  }
  return r_stream.reader != nullptr;
}

bool VideoFFmpeg::finishStream(Stream &stream,
                               const char *filename,
                               const MovieDecodeParams &device)
{
  m_hardware = stream.hardware;
  stream.hardware = nullptr;
  /* Besides the cache: the current frame, and a margin so a shared image is not written right
   * after being released. */
  if (m_hardware && !m_hardware->prepare(stream.frames, cacheSize() + 3)) {
    MOV_close(stream.reader);
    av_buffer_unref(&stream.frames);
    delete m_hardware;
    m_hardware = nullptr;
    stream.reader = MOV_open_decoder(filename, device);
  }
  av_buffer_unref(&stream.frames);
  m_reader = stream.reader;
  stream.reader = nullptr;
  if (m_reader == nullptr) {
    return false;
  }

  MOV_set_deinterlace(m_reader, m_deinterlace);
  m_sequential = device.input_format != nullptr || m_isImage || isNetworkStream(filename) ||
                 !MOV_is_seekable(m_reader);
  m_readerNext = 0;
  if (m_hardware) {
    engineVideos.insert(this);
    m_frameHW = av_frame_alloc();
    m_frameCurrent = av_frame_alloc();
  }
  m_baseFrameRate = MOV_get_fps(m_reader);
  if (m_baseFrameRate <= 0.0) {
    m_baseFrameRate = defFrameRate;
  }
  m_format = RGBA32;
  m_frameRGB = allocFrameRGB();
  m_clockStarted = false;
  m_firstRequest = -1.0;
  return true;
}

bool VideoFFmpeg::openReader(const char *filename, const MovieDecodeParams &device)
{
  MovieDecodeParams params = device;
  params.ib_flags = m_deinterlace ? ImBufFlags::Deinterlace : ImBufFlags::Zero;

  /* Decode on the GPU when possible, only for files and streams. */
  VideoHardware::Renderer renderer;
  const bool gpu = params.input_format == nullptr && !m_isImage &&
                   VideoHardware::renderer(renderer);
  Stream stream;
  if (!openDecoder(filename, params, gpu ? &renderer : nullptr, stream)) {
    std::cout << "VideoTexture: " << stream.error << std::endl;
    return false;
  }
  return finishStream(stream, filename, params);
}

bool VideoFFmpeg::readFrame(long position, AVFrame *target)
{
  if (m_hardware) {
    AVFrame *frame = m_sequential ? MOV_decode_next_frame_av(m_reader) :
                                    MOV_decode_frame_av(m_reader, int(position));
    if (!frame) {
      return false;
    }
    av_frame_unref(target);
    av_frame_move_ref(target, frame);
    av_frame_free(&frame);
    m_hardware->stage(target);
    return true;
  }
  /* Top row first, the flip is done by the texture. */
  if (m_sequential) {
    return MOV_decode_next_frame_to_buffer(
        m_reader, target->data[0], frameWidth(), frameHeight(), false);
  }
  return MOV_decode_frame_to_buffer(
      m_reader, int(position), target->data[0], frameWidth(), frameHeight(), false);
}

// set initial parameters
void VideoFFmpeg::initParams(short width, short height, float rate, bool image)
{
  m_captWidth = width;
  m_captHeight = height;
  m_captRate = rate;
  m_isImage = image;
}

/*
 * Thread that decodes ahead into a cache of frames. The render thread positions the reader by
 * reading the first frame itself and then starts the thread, and does not wait for it afterwards:
 * when the video restarts or the thread is late, the last picture stays until the next one is
 * decoded. A late thread drops pictures to catch up.
 */
void VideoFFmpeg::cacheThread(TaskPool *__restrict /*task_pool*/, void *data)
{
  VideoFFmpeg *video = (VideoFFmpeg *)data;
  pthread_mutex_lock(&video->m_cacheMutex);
  unsigned int generation = video->m_generation;
  pthread_mutex_unlock(&video->m_cacheMutex);
  bool ended = false;

  while (!video->m_stopThread) {
    pthread_mutex_lock(&video->m_cacheMutex);
    if (generation != video->m_generation) {
      generation = video->m_generation;
      video->m_readerNext = video->m_seekTo;
      ended = false;
    }
    const long wanted = video->m_wanted;
    CacheFrame *frame = ended ? nullptr : video->m_frameCacheFree.first();
    if (frame != nullptr) {
      BLI_remlink(&video->m_frameCacheFree, frame);
    }
    pthread_mutex_unlock(&video->m_cacheMutex);

    bool decoded = false;
    if (frame != nullptr) {
      /* The frames in between are decoded without being converted nor copied, or skipped by a
       * seek when there is a key frame among them. */
      if (!video->m_sequential && wanted > video->m_readerNext) {
        video->m_readerNext = (wanted - video->m_readerNext > CACHE_SKIP_FAR) ?
                                  wanted :
                                  std::min(wanted, video->m_readerNext + CACHE_SKIP_STEP);
      }
      decoded = video->readFrame(video->m_readerNext, frame->frame);
      /* A file that gives no frame has ended, the others may give one later. */
      ended = !decoded && !video->m_sequential;
      frame->generation = generation;
      if (decoded) {
        frame->framePosition = video->m_readerNext;
        video->m_curPosition = video->m_readerNext++;
      }
      else if (ended) {
        frame->framePosition = -1;
      }
      pthread_mutex_lock(&video->m_cacheMutex);
      BLI_addtail((decoded || ended) ? &video->m_frameCacheBase : &video->m_frameCacheFree, frame);
      pthread_mutex_unlock(&video->m_cacheMutex);
    }
    if (!decoded) {
      /* The cache is full, the file has ended or the input has no frame yet. */
      BLI_time_sleep_ms(5);
    }
  }
}

void VideoFFmpeg::restartCache(long position)
{
  pthread_mutex_lock(&m_cacheMutex);
  m_generation++;
  m_seekTo = position;
  m_wanted = position;
  while (CacheFrame *frame = m_frameCacheBase.first()) {
    if (m_hardware) {
      av_frame_unref(frame->frame);
    }
    BLI_remlink(&m_frameCacheBase, frame);
    BLI_addtail(&m_frameCacheFree, frame);
  }
  pthread_mutex_unlock(&m_cacheMutex);
  m_lastFrame = position - 1;
  m_eof = false;
}

// start thread to cache video frame from file/capture/stream
// this function should be called only when the position in the stream is set for the
// first frame to cache
bool VideoFFmpeg::startCache()
{
  if (!m_cacheStarted && m_isThreaded) {
    m_stopThread = false;
    m_wanted = -1;
    for (int i = 0; i < cacheSize(); i++) {
      CacheFrame *frame = new CacheFrame();
      frame->frame = m_hardware ? av_frame_alloc() : allocFrameRGB();
      BLI_addtail(&m_frameCacheFree, frame);
    }
    m_taskPool = BLI_task_pool_create_background_serial(nullptr, TASK_PRIORITY_LOW);
    BLI_task_pool_push(m_taskPool, cacheThread, this, false, nullptr);
    m_cacheStarted = true;
  }
  return m_cacheStarted;
}

void VideoFFmpeg::stopCache()
{
  if (m_cacheStarted) {
    m_stopThread = true;
    BLI_task_pool_work_and_wait(m_taskPool);
    BLI_task_pool_free(m_taskPool);
    m_taskPool = nullptr;
    // now delete the cache
    CacheFrame *frame;
    while ((frame = m_frameCacheBase.first()) != nullptr) {
      BLI_remlink(&m_frameCacheBase, frame);
      if (!m_hardware) {
        MEM_delete(frame->frame->data[0]);
      }
      av_frame_free(&frame->frame);
      delete frame;
    }
    while ((frame = m_frameCacheFree.first()) != nullptr) {
      BLI_remlink(&m_frameCacheFree, frame);
      if (!m_hardware) {
        MEM_delete(frame->frame->data[0]);
      }
      av_frame_free(&frame->frame);
      delete frame;
    }
    m_cacheStarted = false;
  }
}

void VideoFFmpeg::releaseFrame(AVFrame *frame)
{
  if (frame == m_frameHW) {
    /* m_frameCurrent holds the picture, the shared image is not needed twice. */
    av_frame_unref(m_frameHW);
    return;
  }
  if (frame == m_frameRGB) {
    // this is not a frame from the cache, ignore
    return;
  }
  // this frame MUST be the first one of the queue
  pthread_mutex_lock(&m_cacheMutex);
  CacheFrame *cacheFrame = m_frameCacheBase.first();
  assert(cacheFrame != nullptr && cacheFrame->frame == frame);
  if (m_hardware) {
    // give the surface back to the decoder
    av_frame_unref(cacheFrame->frame);
  }
  BLI_remlink(&m_frameCacheBase, cacheFrame);
  BLI_addtail(&m_frameCacheFree, cacheFrame);
  pthread_mutex_unlock(&m_cacheMutex);
}

// open video file
void VideoFFmpeg::openFile(char *filename)
{
  if (!openReader(filename, MovieDecodeParams()))
    return;
  openedFile(filename);
}

void VideoFFmpeg::openFileInBackground(const char *filename)
{
  m_opening = std::make_unique<Opening>();
  m_opening->file = filename;
  m_opening->gpu = VideoHardware::renderer(m_opening->renderer);
  /* So that the properties of a file can be set while it opens. */
  m_isFile = true;
  MovieDecodeParams params;
  params.ib_flags = m_deinterlace ? ImBufFlags::Deinterlace : ImBufFlags::Zero;
  m_opening->thread = std::thread([opening = m_opening.get(), params]() {
    opening->opened = openDecoder(opening->file.c_str(),
                                  params,
                                  opening->gpu ? &opening->renderer : nullptr,
                                  opening->stream);
    opening->done = true;
  });
  engineVideos.insert(this);
}

bool VideoFFmpeg::finishOpening()
{
  if (!m_opening) {
    return true;
  }
  if (!m_opening->done) {
    return false;
  }
  /* Allocating the shared images takes a moment, one video per frame spreads it. */
  static double lastFrame = -1.0;
  const double frame = KX_GetActiveEngine()->GetClockTime();
  if (frame == lastFrame) {
    return false;
  }
  lastFrame = frame;
  std::unique_ptr<Opening> opening = std::move(m_opening);
  opening->thread.join();
  MovieDecodeParams params;
  params.ib_flags = m_deinterlace ? ImBufFlags::Deinterlace : ImBufFlags::Zero;
  if (!opening->opened || !finishStream(opening->stream, opening->file.c_str(), params)) {
    if (!opening->stream.error.empty()) {
      std::cout << "VideoTexture: " << opening->stream.error << std::endl;
    }
    std::cout << "VideoTexture: cannot open " << opening->file << std::endl;
    m_status = SourceError;
    return true;
  }
  openedFile(opening->file.c_str());
  if (m_rangeRequested) {
    setRange(m_requestedRange[0], m_requestedRange[1]);
  }
  if (m_playRequested) {
    play();
  }
  return true;
}

bool VideoFFmpeg::isReady()
{
  return finishOpening() && m_reader != nullptr;
}

void VideoFFmpeg::openedFile(const char *filename)
{
  /* The module knows how to seek, this only limits the forward steps of the actuator sync. */
  m_preseek = 25;
  // get video time range
  m_range[0] = 0.0;
  m_range[1] = MOV_get_duration_frames(m_reader) / m_baseFrameRate;

  // open base class
  VideoBase::openFile(const_cast<char *>(filename));
  m_fileName = filename;

  if (m_sequential && !m_isImage) {
    // the file is in fact a streaming source, treat as cam to prevent seeking
    m_isFile = false;
    // but it's not handled exactly like a camera.
    m_isStreaming = true;
    // for streaming it is important to do non blocking read
    MOV_set_nonblocking(m_reader);
  }

  if (m_isImage) {
    // the file is to be treated as an image, i.e. load the first frame only
    m_isFile = false;
    // in case of reload, the filename is taken from m_imageName, no need to change it
    if (m_imageName.c_str() != filename)
      m_imageName = filename;
    m_preseek = 0;
    m_avail = false;
    play();
  }
  // check if we should do multi-threading?
  if (!m_isImage && BLI_system_thread_count() > 1) {
    // never thread image: there are no frame to read ahead
    // no need to thread if the system has a single core
    m_isThreaded = true;
  }
}

// open video capture device
void VideoFFmpeg::openCam(char *file, short camIdx)
{
  // open camera source
  const AVInputFormat *inputFormat;
  MovieDecodeParams params;
  char filename[128];

#  ifdef WIN32
  inputFormat = av_find_input_format("dshow");
  if (!inputFormat)
    // dshow not supported??
    return;
  BLI_snprintf(filename, sizeof(filename), "video=%s", file);
#  elif defined(__APPLE__)
  /* AVFoundation takes a device index or name. A file name containing "screen" captures the
   * display number camIdx, another non empty one is the name of a camera. */
  inputFormat = av_find_input_format("avfoundation");
  if (!inputFormat)
    return;
  if (file && strstr(file, "screen")) {
    BLI_snprintf(filename, sizeof(filename), "Capture screen %d", camIdx);
  }
  else if (file && file[0] != '\0') {
    BLI_snprintf(filename, sizeof(filename), "%s", file);
  }
  else {
    BLI_snprintf(filename, sizeof(filename), "%d", camIdx);
  }
#  else
  // In Linux we support two types of devices: VideoForLinux and DV1394.
  // the user specify it with the filename:
  // [<device_type>][:<standard>]
  // <device_type> : 'v4l' for VideoForLinux, 'dv1394' for DV1394. By default 'v4l'
  // <standard>    : 'pal', 'secam' or 'ntsc'. By default 'ntsc'
  // The driver name is constructed automatically from the device type:
  // v4l   : /dev/video<camIdx>
  // dv1394: /dev/dv1394/<camIdx>
  // If you have different driver name, you can specify the driver name explicitly
  // instead of device type. Examples of valid filename:
  //    /dev/v4l/video0:pal
  //    /dev/ieee1394/1:ntsc
  //    dv1394:secam
  //    v4l:pal
  char *p;

  if (file && strstr(file, "1394") != nullptr) {
    // the user specifies a driver, check if it is v4l or d41394
    inputFormat = av_find_input_format("dv1394");
    sprintf(filename, "/dev/dv1394/%d", camIdx);
  }
  else {
    const char *formats[] = {"video4linux2,v4l2", "video4linux2", "video4linux"};
    int i, formatsCount = sizeof(formats) / sizeof(char *);
    for (i = 0; i < formatsCount; i++) {
      inputFormat = av_find_input_format(formats[i]);
      if (inputFormat)
        break;
    }
    sprintf(filename, "/dev/video%d", camIdx);
  }
  if (!inputFormat)
    // these format should be supported, check ffmpeg compilation
    return;
  if (file && strncmp(file, "/dev", 4) == 0) {
    // user does not specify a driver
    strncpy(filename, file, sizeof(filename));
    filename[sizeof(filename) - 1] = 0;
    if ((p = strchr(filename, ':')) != 0)
      *p = 0;
  }
  if (file && (p = strchr(file, ':')) != nullptr) {
    params.standard = p + 1;
  }
#  endif
  params.input_format = inputFormat;
  // frame rate
  if (m_captRate <= 0.f)
    m_captRate = defFrameRate;
  params.framerate = m_captRate;
  params.width = m_captWidth;
  params.height = m_captHeight;

  if (!openReader(filename, params)) {
    /* The device may not accept the format asked for. */
    MovieDecodeParams defaults;
    defaults.input_format = inputFormat;
    if (!openReader(filename, defaults))
      return;
    std::cout << "blender::Camera capture: Format not compatible. Capture in default camera format"
              << std::endl;
  }

  // Verify the driver returned a valid resolution.
  // Some devices report 0x0 if no signal is present or parameters were not accepted.
  if (frameWidth() <= 0 || frameHeight() <= 0) {
    printf("VideoFFmpeg: capture device returned invalid resolution %dx%d, aborting.\n",
           frameWidth(),
           frameHeight());
    freeReader();
    return;
  }

  // for video capture it is important to do non blocking read
  MOV_set_nonblocking(m_reader);
  // open base class
  VideoBase::openCam(file, camIdx);
  // check if we should do multi-threading?
  if (BLI_system_thread_count() > 1) {
    // no need to thread if the system has a single core
    m_isThreaded = true;
  }
}

// play video
bool VideoFFmpeg::play(void)
{
  if (m_opening) {
    m_playRequested = true;
    return true;
  }
  m_ended = false;
  try {
    // if object is able to play
    if (VideoBase::play()) {
      // set video position
      setPositions();

      if (m_isStreaming) {
        MOV_set_paused(m_reader, false);
      }

      // return success
      return true;
    }
  }
  CATCH_EXCP;
  return false;
}

// pause video
bool VideoFFmpeg::pause(void)
{
  m_playRequested = false;
  try {
    if (VideoBase::pause()) {
      pauseSound();
      if (m_isStreaming) {
        MOV_set_paused(m_reader, true);
      }
      return true;
    }
  }
  CATCH_EXCP;
  return false;
}

// stop video
bool VideoFFmpeg::stop(void)
{
  m_playRequested = false;
  m_ended = false;
  m_cueTime = -1.0;
  try {
    VideoBase::stop();
    pauseSound();
    // force restart when play
    m_lastFrame = -1;
    return true;
  }
  CATCH_EXCP;
  return false;
}

// set video range
void VideoFFmpeg::setRange(double start, double stop)
{
  if (m_opening) {
    m_rangeRequested = true;
    m_requestedRange[0] = start;
    m_requestedRange[1] = stop;
    return;
  }
  try {
    // set range
    if (m_isFile) {
      VideoBase::setRange(start, stop);
      // set range for video
      setPositions();
    }
  }
  CATCH_EXCP;
}

// set framerate
void VideoFFmpeg::setFrameRate(float rate)
{
  VideoBase::setFrameRate(rate);
}

// image calculation
// load frame from video
void VideoFFmpeg::calcImage(unsigned int texId, double ts)
{
  /* Opening ends in isReady() and usesGPUFrames(), which tell the caller what kind of picture
   * to expect. */
  if (m_opening) {
    return;
  }
  if (m_hardware && !m_gpuRequest) {
    // the pixels are needed on the CPU (script, filter, mix, deinterlace)
    switchToSoftware();
  }
  if (m_status == SourcePlaying) {
    if (m_clock) {
      m_clock->update();
      if (m_clock->waiting()) {
        /* The first pictures of the group appear together. */
        return;
      }
      ts = clockTime();
    }
    // get actual time
    double startTime = BLI_time_now_seconds();
    double actTime;
    // timestamp passed from audio actuators can sometimes be slightly negative
    if (m_isFile && ts >= -0.5) {
      // allow setting timestamp only when not streaming
      actTime = ts;
      if (actTime * actFrameRate() < m_lastFrame) {
        // user is asking to rewind, force a cache clear to make sure we will do a seek
        // note that this does not decrement m_repeat if ts didn't reach m_range[1]
        if (m_clock && m_cacheStarted) {
          /* A group started again, nobody waits for the first picture. */
          restartCache(std::max(long(actTime * actFrameRate()), 0L));
        }
        else {
          stopCache();
        }
      }
    }
    else {
      if (m_lastFrame == -1 && !m_isFile)
        m_startTime = startTime;
      if (m_isFile && !m_clockStarted) {
        if (m_firstRequest < 0.0) {
          m_firstRequest = startTime;
          /* Time since play(), spent for example opening other videos, is not part of the clip. */
          m_startTime = startTime - m_range[0];
        }
        else {
          if (startTime - m_firstRequest > 0.1) {
            m_startTime += startTime - m_firstRequest;
          }
          m_clockStarted = true;
        }
      }
      actTime = startTime - m_startTime;
    }
    const bool externalTime = m_isFile && ts >= -0.5;
    if (externalTime) {
      m_clockStarted = true;
    }
    // if video has ended
    if (m_isFile && actTime * m_frameRate >= m_range[1]) {
      passCues(m_range[1]);
      queueEvent(m_onEnd);
      m_cueTime = -1.0;
      // if repeats are set, decrease them
      if (m_repeat > 0)
        --m_repeat;
      // if video has to be replayed
      if (m_repeat != 0) {
        // reset its position
        actTime -= (m_range[1] - m_range[0]) / m_frameRate;
        m_startTime += (m_range[1] - m_range[0]) / m_frameRate;
        if (m_cacheStarted) {
          restartCache(std::max(long(actTime * actFrameRate()), 0L));
        }
      }
      // if video has to be stopped, stop it
      else {
        stopCache();
        m_status = SourceStopped;
        m_ended = true;
        pauseSound();
        return;
      }
    }
    if (m_clock && !m_clock->running()) {
      pauseSound();
    }
    else {
      synchronize(actTime, externalTime);
    }
    if (m_isFile) {
      passCues(actTime * m_frameRate);
    }
    // actual frame
    long actFrame = (m_isImage) ? m_lastFrame + 1 : long(actTime * actFrameRate());
    /* The corrections of the clock must not step back a frame, that would need a seek. */
    if (!externalTime && getSyncMode() != SyncNone && actFrame < m_lastFrame &&
        m_lastFrame - actFrame <= 3)
    {
      actFrame = m_lastFrame;
    }
    /* A script that jumps to a time, without a group, gets its picture at once. */
    m_readNow = externalTime && !m_clock &&
                (actFrame < m_lastFrame || actFrame - m_lastFrame > long(actFrameRate()));
    // if actual frame differs from last frame
    if (actFrame != m_lastFrame) {
      AVFrame *frame;
      // get image
      if ((frame = grabFrame(actFrame)) != nullptr) {
        if (!m_isFile && !m_cacheStarted) {
          // streaming without cache: detect synchronization problem
          double execTime = BLI_time_now_seconds() - startTime;
          if (execTime > 0.005) {
            // exec time is too long, it means that the function was blocking
            // resynchronize the stream from this time
            m_startTime += execTime;
          }
        }
        // save actual frame, a late picture leaves the asked one pending
        m_lastFrame = m_isFile ? m_grabbed : actFrame;
        if (m_hardware) {
          av_frame_unref(m_frameCurrent);
          av_frame_ref(m_frameCurrent, frame);
          m_serial++;
          m_gpuAvail = true;
          // size of the picture, there is no CPU buffer
          m_orgSize[0] = m_size[0] = short(frameWidth());
          m_orgSize[1] = m_size[1] = short(frameHeight());
        }
        else {
          // init image, if needed
          init(short(frameWidth()), short(frameHeight()));
          // process image
          process((BYTE *)(frame->data[0]));
        }
        // finished with the frame, release it so that cache can reuse it
        releaseFrame(frame);
        // in case it is an image, automatically stop reading it
        if (m_isImage) {
          m_status = SourceStopped;
          // close the file as we don't need it anymore
          release();
        }
      }
      else if (m_isStreaming) {
        // we didn't get a frame and we are streaming, this may be due to
        // a delay in the network or because we are getting the frame too fast.
        // In the later case, shift time by a small amount to compensate for a drift
        m_startTime += 0.001;
      }
    }
  }
}

// set actual position
void VideoFFmpeg::setPositions(void)
{
  // set video start time
  m_startTime = BLI_time_now_seconds();
  // if file is played and actual position is before end position
  if (!m_eof && m_lastFrame >= 0 && (!m_isFile || m_lastFrame < m_range[1] * actFrameRate()))
    // continue from actual position
    m_startTime -= double(m_lastFrame) / actFrameRate();
  else {
    m_startTime -= m_range[0];
    // start from beginning, stop cache just in case
    stopCache();
  }
}

// position pointer in file, position in second
AVFrame *VideoFFmpeg::grabFrame(long position)
{
  CacheFrame *frame;

  /* An actuator can ask for a time before the start, the first picture is shown then. A negative
   * position would also be taken as the end of the file mark of the cache. */
  position = std::max(position, 0L);
  m_grabbed = position;

  if (m_cacheStarted) {
    // when cache is active, we must not read the file directly
    do {
      pthread_mutex_lock(&m_cacheMutex);
      m_wanted = position;
      frame = m_frameCacheBase.first();
      while (frame != nullptr && frame->generation != m_generation) {
        if (m_hardware) {
          av_frame_unref(frame->frame);
        }
        BLI_remlink(&m_frameCacheBase, frame);
        BLI_addtail(&m_frameCacheFree, frame);
        frame = m_frameCacheBase.first();
      }
      /* A camera shows the newest frame, the older ones go back to the thread. */
      while (frame != nullptr && !m_isFile && !m_isStreaming && frame->link.next != nullptr) {
        CacheFrame *next = reinterpret_cast<CacheFrame *>(frame->link.next);
        if (m_hardware) {
          av_frame_unref(frame->frame);
        }
        BLI_remlink(&m_frameCacheBase, frame);
        BLI_addtail(&m_frameCacheFree, frame);
        frame = next;
      }
      pthread_mutex_unlock(&m_cacheMutex);
      // no need to remove the frame from the queue: the cache thread does not touch the head, only
      // the tail
      if (frame == nullptr) {
        /* The thread is late, keep showing the last picture: reading from this thread would stop
         * the game and put the decoder further behind. */
        if (m_isFile && m_readNow) {
          stopCache();
          break;
        }
        return nullptr;
      }
      if (frame->framePosition == -1) {
        // this frame mark the end of the file (only used for file)
        // leave in cache to make sure we don't miss it
        m_eof = true;
        return nullptr;
      }
      // for streaming, always return the next frame,
      // that's what grabFrame does in non cache mode anyway.
      if (!m_isFile || frame->framePosition == position) {
        return frame->frame;
      }
      if (frame->framePosition > position) {
        // this can happen after rewind if the seek didn't find the first frame
        // the frame in the buffer is ahead of time, just leave it there
        return nullptr;
      }
      /* A late picture is better than none, when there is no newer one. */
      if (frame->link.next == nullptr && !m_readNow && frame->framePosition > m_lastFrame) {
        m_grabbed = frame->framePosition;
        return frame->frame;
      }
      // this frame is not useful, release it
      if (m_hardware) {
        av_frame_unref(frame->frame);
      }
      pthread_mutex_lock(&m_cacheMutex);
      BLI_remlink(&m_frameCacheBase, frame);
      BLI_addtail(&m_frameCacheFree, frame);
      pthread_mutex_unlock(&m_cacheMutex);
    } while (true);
  }
  // come here when there is no cache or cache has been stopped
  if (!m_isFile && m_isThreaded) {
    // cache is not started but threading is possible
    // better not read the stream => make take some time, better start caching
    if (startCache())
      return nullptr;
    // Abnormal!!! could not start cache, fall back on direct read
    m_isThreaded = false;
  }

  /* The movie module seeks when the position does not follow the last one. */
  AVFrame *target = m_hardware ? m_frameHW : m_frameRGB;
  if (!readFrame(position, target)) {
    m_eof = m_isFile;
    return nullptr;
  }
  m_eof = false;
  m_curPosition = position;
  m_readerNext = position + 1;
  // normal case for file: first locate, then start cache
  if (m_isThreaded && !startCache()) {
    // Abnormal!! could not start cache, return to non-cache mode
    m_isThreaded = false;
  }
  return target;
}

/* -------------------------------------------------------------------- */
/* Sound. */

/* Beyond this difference in seconds the clocks are matched at once, below it gradually, the
 * position of a sound advances in steps of the size of the audio buffer. */
static constexpr double SYNC_JUMP = 0.25;
static constexpr double SYNC_STEP = 0.1;

void VideoFFmpeg::setAudio(bool enable)
{
  m_audioEnabled = enable;
#  ifdef WITH_AUDASPACE
  if (!enable && m_sound) {
    delete m_sound;
    m_sound = nullptr;
  }
#  endif
}

void VideoFFmpeg::setActuator(PyObject *actuator)
{
  if (actuator == Py_None) {
    actuator = nullptr;
  }
  Py_XINCREF(actuator);
  Py_XDECREF(m_actuator);
  m_actuator = actuator;
#  ifdef WITH_AUDASPACE
  /* The actuator plays the sound. */
  if (actuator && m_sound) {
    delete m_sound;
    m_sound = nullptr;
  }
#  endif
}

VideoFFmpeg::SyncMode VideoFFmpeg::getSyncMode()
{
  if (m_actuator) {
    return SyncActuator;
  }
  return (m_audioEnabled && m_isFile) ? SyncAudio : SyncNone;
}

void VideoFFmpeg::pauseSound()
{
#  ifdef WITH_AUDASPACE
  if (m_sound) {
    m_sound->pause();
  }
#  endif
}

void VideoFFmpeg::forceSeek()
{
  stopCache();
  m_curPosition = -1000;
  m_eof = false;
}

void VideoFFmpeg::synchronize(double &actTime, bool externalTime)
{
#  ifdef WITH_AUDASPACE
  if (!m_isFile || m_frameRate <= 0.0f) {
    pauseSound();
    return;
  }
  /* Position in the file, in seconds. */
  const double videoTime = actTime * m_frameRate;
  auto correctClock = [&](const double correction) {
    if (m_clock) {
      m_clock->correct(correction / m_frameRate);
    }
    m_startTime -= correction / m_frameRate;
    actTime += correction / m_frameRate;
  };

  if (m_actuator) {
    /* A script that gives the time is the clock. */
    EXP_PyObjectPlus *ref = EXP_PROXY_REF(m_actuator);
    double position;
    if (externalTime || !ref ||
        !static_cast<SCA_SoundActuator *>(ref)->GetPlaybackPosition(position))
    {
      return;
    }
    const double target = position + m_audioDelay;
    if (target >= m_range[1]) {
      return;
    }
    const double error = target - videoTime;
    if (std::fabs(error) > SYNC_JUMP) {
      const long frame = long(target * m_baseFrameRate);
      if (frame < m_lastFrame || frame - m_lastFrame > m_preseek) {
        forceSeek();
      }
      correctClock(error);
    }
    else {
      correctClock(error * SYNC_STEP);
    }
    return;
  }

  if (!m_audioEnabled) {
    return;
  }
  if (!m_sound) {
    m_sound = VideoAudio::create(m_fileName);
    if (!m_sound) {
      m_audioEnabled = false;
      return;
    }
    engineVideos.insert(this);
  }
  m_sound->setVolume(m_audioVolume);
  m_sound->setPitch(m_frameRate);

  const double now = BLI_time_now_seconds();
  if (std::fabs(videoTime - m_soundTime) > 1e-4) {
    m_soundTime = videoTime;
    m_soundWall = now;
  }
  /* The sound waits while a script holds the picture. */
  const bool held = externalTime && now - m_soundWall > 0.2;
  const double target = videoTime - m_audioDelay;
  if (held || target < 0.0 || !m_clockStarted) {
    m_sound->pause();
  }
  else if (!m_sound->isPlaying()) {
    m_sound->start(target);
  }
  else {
    const double error = m_sound->position() + m_audioDelay - videoTime;
    if (std::fabs(error) > SYNC_JUMP) {
      /* The picture jumped: seek, loop or new range. */
      m_sound->seek(target);
    }
    else if (!externalTime || (m_clock && m_clock->followsSound(this))) {
      correctClock(error * SYNC_STEP);
    }
  }
#  else
  (void)actTime;
  (void)externalTime;
#  endif
}

/* -------------------------------------------------------------------- */
/* GPU decoding. */

int VideoFFmpeg::cacheSize() const
{
  if (!m_hardware) {
    return CACHE_FRAME_SIZE;
  }
  return HW_CACHE_FRAME_SIZE;
}

void VideoFFmpeg::freeReader()
{
  if (m_frameHW) {
    av_frame_free(&m_frameHW);
  }
  if (m_frameCurrent) {
    av_frame_free(&m_frameCurrent);
  }
  /* Before the device, the decoder of the reader holds frames of it. */
  MOV_close(m_reader);
  m_reader = nullptr;
  delete m_hardware;
  m_hardware = nullptr;
  m_gpuAvail = false;
}

void VideoFFmpeg::releaseEngineResources()
{
  /* release() removes the video from the set. */
  const std::set<VideoFFmpeg *> videos = engineVideos;
  for (VideoFFmpeg *video : videos) {
    video->release();
    video->m_status = SourceEmpty;
  }
  VideoHardware::releaseDevice();
}

void VideoFFmpeg::switchToSoftware()
{
  stopCache();
  av_frame_unref(m_frameHW);
  av_frame_unref(m_frameCurrent);
  MOV_close(m_reader);
  delete m_hardware;
  m_hardware = nullptr;
  m_gpuAvail = false;
  /* The CPU buffer has not been allocated. */
  m_size[0] = m_size[1] = 0;

  MovieDecodeParams params;
  params.ib_flags = m_deinterlace ? ImBufFlags::Deinterlace : ImBufFlags::Zero;
  m_reader = MOV_open_decoder(m_fileName.c_str(), params);
  if (m_reader == nullptr) {
    m_status = SourceError;
    return;
  }
  if (m_isStreaming) {
    MOV_set_nonblocking(m_reader);
  }
  /* Force a seek to the current time. */
  m_curPosition = -1000;
  m_lastFrame = -1;
  m_eof = false;
}

bool VideoFFmpeg::usesGPUFrames(short r_size[2])
{
  if (!finishOpening() || !m_hardware || m_pyfilter || m_deinterlace) {
    return false;
  }
  r_size[0] = short(frameWidth());
  r_size[1] = short(frameHeight());
  return true;
}

bool VideoFFmpeg::updateGPUFrame(double ts, blender::gpu::Texture *target, unsigned int &serial)
{
  if (!m_hardware) {
    return false;
  }
  if (!m_gpuAvail) {
    m_gpuRequest = true;
    calcImage(0, ts);
    m_gpuRequest = false;
  }
  if (m_hardware && serial != m_serial && m_frameCurrent->data[0]) {
    if (m_hardware->convert(m_frameCurrent, target, m_flip)) {
      serial = m_serial;
    }
    else {
      switchToSoftware();
      return false;
    }
  }
  return serial != 0;
}

/* -------------------------------------------------------------------- */
/* Start without a wait, events and groups. */

bool VideoFFmpeg::preroll()
{
  if (!finishOpening() || !m_reader) {
    return false;
  }
  if (!m_isThreaded || (m_status == SourcePlaying && m_lastFrame >= 0)) {
    return true;
  }
  if (m_lastFrame >= 0 || (!m_cacheStarted && m_curPosition != -1)) {
    /* It was used, go back to the beginning. */
    stopCache();
    /* The thread starts at the first frame, the module seeks. */
    m_readerNext = 0;
    m_curPosition = -1;
    m_lastFrame = -1;
    m_eof = false;
  }
  if (!startCache()) {
    return true;
  }
  pthread_mutex_lock(&m_cacheMutex);
  const bool ready = m_frameCacheBase.first() != nullptr;
  pthread_mutex_unlock(&m_cacheMutex);
  return ready;
}

void VideoFFmpeg::rewind()
{
  stopCache();
  m_lastFrame = -1;
}

void VideoFFmpeg::playPrerolled()
{
  m_status = SourcePlaying;
  m_startTime = BLI_time_now_seconds() - m_range[0];
  m_lastFrame = -1;
  m_ended = false;
  m_cueTime = -1.0;
}

void VideoFFmpeg::setOnEnd(PyObject *callback)
{
  Py_XINCREF(callback);
  Py_XDECREF(m_onEnd);
  m_onEnd = callback;
}

void VideoFFmpeg::addCue(double time, PyObject *callback)
{
  Py_INCREF(callback);
  m_cues.emplace_back(time, callback);
  engineVideos.insert(this);
}

void VideoFFmpeg::clearCues()
{
  for (const std::pair<double, PyObject *> &cue : m_cues) {
    Py_DECREF(cue.second);
  }
  m_cues.clear();
}

void VideoFFmpeg::queueEvent(PyObject *callback)
{
  if (callback) {
    Py_INCREF(callback);
    m_events.push_back(callback);
  }
}

void VideoFFmpeg::passCues(double time)
{
  if (time < m_cueTime - 0.001) {
    /* The video went back, only the cues from here on count. */
    m_cueTime = time - 1e-6;
  }
  for (const std::pair<double, PyObject *> &cue : m_cues) {
    if (cue.first > m_cueTime && cue.first <= time) {
      queueEvent(cue.second);
    }
  }
  m_cueTime = time;
}

void VideoFFmpeg::dispatchEvents(PyObject *self)
{
  /* A callback can queue new events or close the video. */
  std::vector<PyObject *> events;
  events.swap(m_events);
  for (PyObject *callback : events) {
    PyObject *result = PyObject_CallOneArg(callback, self);
    if (result == nullptr) {
      PyErr_Print();
    }
    Py_XDECREF(result);
    Py_DECREF(callback);
  }
}

void VideoFFmpeg::setClock(std::shared_ptr<VideoClock> clock)
{
  if (m_clock) {
    m_clock->remove(this);
  }
  m_clock = std::move(clock);
  if (m_clock) {
    m_clock->add(this);
    m_clockCycle = m_clock->cycle();
  }
}

double VideoFFmpeg::clockTime()
{
  if (m_clock->cycle() != m_clockCycle) {
    /* The group started over. */
    m_clockCycle = m_clock->cycle();
    if (!m_ended) {
      passCues(m_range[1]);
      queueEvent(m_onEnd);
    }
    m_ended = false;
    m_cueTime = -1.0;
  }
  /* A video shorter than its group holds its last picture. */
  const double last = m_range[1] - 1.0 / m_baseFrameRate;
  double time = m_range[0] + m_clock->position() * m_frameRate;
  if (time < last) {
    m_ended = false;
  }
  else {
    time = last;
    if (!m_ended && m_clock->position() > 0.0) {
      m_ended = true;
      passCues(m_range[1]);
      queueEvent(m_onEnd);
    }
  }
  return time / m_frameRate;
}

// python methods

// cast blender::Image pointer to VideoFFmpeg
inline VideoFFmpeg *getVideoFFmpeg(PyImage *self)
{
  return static_cast<VideoFFmpeg *>(self->m_imageBase);
}

// object initialization
static int VideoFFmpeg_init(PyObject *pySelf, PyObject *args, PyObject *kwds)
{
  PyImage *self = reinterpret_cast<PyImage *>(pySelf);
  // parameters - video source
  // file name or format type for capture (only for Linux: video4linux or dv1394)
  char *file = nullptr;
  // capture device number
  short capt = -1;
  // capture width, only if capt is >= 0
  short width = 0;
  // capture height, only if capt is >= 0
  short height = 0;
  // capture rate, only if capt is >= 0
  float rate = 25.f;

  // open the file in a thread
  int background = 0;

  static const char *kwlist[] = {
      "file", "capture", "rate", "width", "height", "background", nullptr};

  // get parameters
  if (!PyArg_ParseTupleAndKeywords(args,
                                   kwds,
                                   "s|hfhhp",
                                   const_cast<char **>(kwlist),
                                   &file,
                                   &capt,
                                   &rate,
                                   &width,
                                   &height,
                                   &background)) {
    return -1;
  }

  try {
    // create video object
    Video_init<VideoFFmpeg>(self);

    // set thread usage
    getVideoFFmpeg(self)->initParams(width, height, rate);

    // open video source
    if (background && capt < 0) {
      getVideoFFmpeg(self)->openFileInBackground(file);
    }
    else {
      Video_open(getVideo(self), file, capt);
    }
  }
  catch (Exception &exp) {
    exp.report();
    return -1;
  }
  // initialization succeded
  return 0;
}

static PyObject *VideoFFmpeg_getPreseek(PyImage *self, void *closure)
{
  return Py_BuildValue("h", getFFmpeg(self)->getPreseek());
}

// set range
static int VideoFFmpeg_setPreseek(PyImage *self, PyObject *value, void *closure)
{
  // check validity of parameter
  if (value == nullptr || !PyLong_Check(value)) {
    PyErr_SetString(PyExc_TypeError, "The value must be an integer");
    return -1;
  }
  // set preseek
  getFFmpeg(self)->setPreseek(PyLong_AsLong(value));
  // success
  return 0;
}

// get deinterlace
static PyObject *VideoFFmpeg_getDeinterlace(PyImage *self, void *closure)
{
  if (getFFmpeg(self)->getDeinterlace())
    Py_RETURN_TRUE;
  else
    Py_RETURN_FALSE;
}

// set flip
static int VideoFFmpeg_setDeinterlace(PyImage *self, PyObject *value, void *closure)
{
  // check parameter, report failure
  if (value == nullptr || !PyBool_Check(value)) {
    PyErr_SetString(PyExc_TypeError, "The value must be a bool");
    return -1;
  }
  // set deinterlace
  getFFmpeg(self)->setDeinterlace(value == Py_True);
  // success
  return 0;
}

static PyObject *VideoFFmpeg_getReady(PyImage *self, void *closure)
{
  return PyBool_FromLong(getFFmpeg(self)->isReady());
}

static PyObject *VideoFFmpeg_getOnEnd(PyImage *self, void *closure)
{
  PyObject *callback = getFFmpeg(self)->getOnEnd();
  if (callback == nullptr) {
    Py_RETURN_NONE;
  }
  Py_INCREF(callback);
  return callback;
}

static int VideoFFmpeg_setOnEnd(PyImage *self, PyObject *value, void *closure)
{
  if (value != nullptr && value != Py_None && !PyCallable_Check(value)) {
    PyErr_SetString(PyExc_TypeError, "The value must be a function or None");
    return -1;
  }
  getFFmpeg(self)->setOnEnd(value == Py_None ? nullptr : value);
  return 0;
}

static PyObject *VideoFFmpeg_addCue(PyImage *self, PyObject *args)
{
  double time;
  PyObject *callback;
  if (!PyArg_ParseTuple(args, "dO:addCue", &time, &callback)) {
    return nullptr;
  }
  if (!PyCallable_Check(callback)) {
    PyErr_SetString(PyExc_TypeError, "The second value must be a function");
    return nullptr;
  }
  getFFmpeg(self)->addCue(time, callback);
  Py_RETURN_NONE;
}

static PyObject *VideoFFmpeg_clearCues(PyImage *self)
{
  getFFmpeg(self)->clearCues();
  Py_RETURN_NONE;
}

// methods structure
static PyMethodDef videoMethods[] = {  // methods from VideoBase class
    {"play", (PyCFunction)Video_play, METH_NOARGS, "Play (restart) video"},
    {"pause", (PyCFunction)Video_pause, METH_NOARGS, "pause video"},
    {"stop", (PyCFunction)Video_stop, METH_NOARGS, "stop video (play will replay it from start)"},
    {"refresh", (PyCFunction)Video_refresh, METH_VARARGS, "Refresh video - get its status"},
    {"addCue",
     (PyCFunction)VideoFFmpeg_addCue,
     METH_VARARGS,
     "addCue(seconds, function): call function(video) when the video passes that time"},
    {"clearCues", (PyCFunction)VideoFFmpeg_clearCues, METH_NOARGS, "remove all the cues"},
    {nullptr}};
static PyObject *VideoFFmpeg_getHardwareDecode(PyImage *self, void *closure)
{
  return PyBool_FromLong(getFFmpeg(self)->isHardwareDecoded());
}

static PyObject *VideoFFmpeg_getAudio(PyImage *self, void *closure)
{
  return PyBool_FromLong(getFFmpeg(self)->getAudio());
}

static int VideoFFmpeg_setAudio(PyImage *self, PyObject *value, void *closure)
{
  if (value == nullptr || !PyBool_Check(value)) {
    PyErr_SetString(PyExc_TypeError, "The value must be a bool");
    return -1;
  }
  getFFmpeg(self)->setAudio(value == Py_True);
  return 0;
}

static PyObject *VideoFFmpeg_getAudioVolume(PyImage *self, void *closure)
{
  return PyFloat_FromDouble(getFFmpeg(self)->getAudioVolume());
}

static int VideoFFmpeg_setAudioVolume(PyImage *self, PyObject *value, void *closure)
{
  const double volume = value ? PyFloat_AsDouble(value) : -1.0;
  if (PyErr_Occurred() || volume < 0.0 || volume > 1.0) {
    PyErr_SetString(PyExc_ValueError, "The value must be a float between 0 and 1");
    return -1;
  }
  getFFmpeg(self)->setAudioVolume(float(volume));
  return 0;
}

static PyObject *VideoFFmpeg_getAudioDelay(PyImage *self, void *closure)
{
  return PyFloat_FromDouble(getFFmpeg(self)->getAudioDelay());
}

static int VideoFFmpeg_setAudioDelay(PyImage *self, PyObject *value, void *closure)
{
  const double delay = value ? PyFloat_AsDouble(value) : 0.0;
  if (value == nullptr || PyErr_Occurred()) {
    PyErr_SetString(PyExc_TypeError, "The value must be a float");
    return -1;
  }
  getFFmpeg(self)->setAudioDelay(float(delay));
  return 0;
}

static PyObject *VideoFFmpeg_getAudioHandle(PyImage *self, void *closure)
{
  PyObject *actuator = getFFmpeg(self)->getActuator();
  if (actuator == nullptr) {
    Py_RETURN_NONE;
  }
  Py_INCREF(actuator);
  return actuator;
}

static int VideoFFmpeg_setAudioHandle(PyImage *self, PyObject *value, void *closure)
{
  if (value == nullptr ||
      (value != Py_None && !PyObject_TypeCheck(value, &SCA_SoundActuator::Type)))
  {
    PyErr_SetString(PyExc_TypeError, "The value must be a sound actuator or None");
    return -1;
  }
  getFFmpeg(self)->setActuator(value);
  return 0;
}

static PyObject *VideoFFmpeg_getSyncMode(PyImage *self, void *closure)
{
  return PyLong_FromLong(getFFmpeg(self)->getSyncMode());
}

// attributes structure
static PyGetSetDef videoGetSets[] = {
    {(char *)"ready",
     (getter)VideoFFmpeg_getReady,
     nullptr,
     (char *)"the file is open, to check after background=True",
     nullptr},
    {(char *)"onEnd",
     (getter)VideoFFmpeg_getOnEnd,
     (setter)VideoFFmpeg_setOnEnd,
     (char *)"function(video) called when the video reaches its end",
     nullptr},
    {(char *)"audio",
     (getter)VideoFFmpeg_getAudio,
     (setter)VideoFFmpeg_setAudio,
     (char *)"play the sound of the file",
     nullptr},
    {(char *)"audioVolume",
     (getter)VideoFFmpeg_getAudioVolume,
     (setter)VideoFFmpeg_setAudioVolume,
     (char *)"volume of the sound, from 0 to 1",
     nullptr},
    {(char *)"audioDelay",
     (getter)VideoFFmpeg_getAudioDelay,
     (setter)VideoFFmpeg_setAudioDelay,
     (char *)"seconds the sound is delayed with respect to the picture",
     nullptr},
    {(char *)"audioHandle",
     (getter)VideoFFmpeg_getAudioHandle,
     (setter)VideoFFmpeg_setAudioHandle,
     (char *)"sound actuator whose clock the video follows",
     nullptr},
    {(char *)"syncMode",
     (getter)VideoFFmpeg_getSyncMode,
     nullptr,
     (char *)"SYNC_NONE, SYNC_AUDIO or SYNC_ACTUATOR",
     nullptr},
    {(char *)"hardwareDecode",
     (getter)VideoFFmpeg_getHardwareDecode,
     nullptr,
     (char *)"the video is decoded on the GPU",
     nullptr},  // methods from VideoBase class
    {(char *)"status", (getter)Video_getStatus, nullptr, (char *)"video status", nullptr},
    {(char *)"range",
     (getter)Video_getRange,
     (setter)Video_setRange,
     (char *)"replay range",
     nullptr},
    {(char *)"repeat",
     (getter)Video_getRepeat,
     (setter)Video_setRepeat,
     (char *)"repeat count, -1 for infinite repeat",
     nullptr},
    {(char *)"framerate",
     (getter)Video_getFrameRate,
     (setter)Video_setFrameRate,
     (char *)"frame rate",
     nullptr},
    // attributes from ImageBase class
    {(char *)"valid",
     (getter)Image_valid,
     nullptr,
     (char *)"bool to tell if an image is available",
     nullptr},
    {(char *)"image", (getter)Image_getImage, nullptr, (char *)"image data", nullptr},
    {(char *)"size", (getter)Image_getSize, nullptr, (char *)"image size", nullptr},
    {(char *)"scale",
     (getter)Image_getScale,
     (setter)Image_setScale,
     (char *)"fast scale of image (near neighbor)",
     nullptr},
    {(char *)"flip",
     (getter)Image_getFlip,
     (setter)Image_setFlip,
     (char *)"flip image vertically",
     nullptr},
    {(char *)"filter",
     (getter)Image_getFilter,
     (setter)Image_setFilter,
     (char *)"pixel filter",
     nullptr},
    {(char *)"preseek",
     (getter)VideoFFmpeg_getPreseek,
     (setter)VideoFFmpeg_setPreseek,
     (char *)"nb of frames of preseek",
     nullptr},
    {(char *)"deinterlace",
     (getter)VideoFFmpeg_getDeinterlace,
     (setter)VideoFFmpeg_setDeinterlace,
     (char *)"deinterlace image",
     nullptr},
    {nullptr}};

// python type declaration
PyTypeObject VideoFFmpegType = {
    PyVarObject_HEAD_INIT(nullptr, 0) "VideoTexture.VideoFFmpeg", /*tp_name*/
    sizeof(PyImage),                                              /*tp_basicsize*/
    0,                                                            /*tp_itemsize*/
    (destructor)Image_dealloc,                                    /*tp_dealloc*/
    0,                                                            /*tp_print*/
    0,                                                            /*tp_getattr*/
    0,                                                            /*tp_setattr*/
    0,                                                            /*tp_compare*/
    0,                                                            /*tp_repr*/
    0,                                                            /*tp_as_number*/
    0,                                                            /*tp_as_sequence*/
    0,                                                            /*tp_as_mapping*/
    0,                                                            /*tp_hash */
    0,                                                            /*tp_call*/
    0,                                                            /*tp_str*/
    0,                                                            /*tp_getattro*/
    0,                                                            /*tp_setattro*/
    &imageBufferProcs,                                            /*tp_as_buffer*/
    Py_TPFLAGS_DEFAULT,                                           /*tp_flags*/
    "FFmpeg video source",                                        /* tp_doc */
    0,                                                            /* tp_traverse */
    0,                                                            /* tp_clear */
    0,                                                            /* tp_richcompare */
    0,                                                            /* tp_weaklistoffset */
    0,                                                            /* tp_iter */
    0,                                                            /* tp_iternext */
    videoMethods,                                                 /* tp_methods */
    0,                                                            /* tp_members */
    videoGetSets,                                                 /* tp_getset */
    0,                                                            /* tp_base */
    0,                                                            /* tp_dict */
    0,                                                            /* tp_descr_get */
    0,                                                            /* tp_descr_set */
    0,                                                            /* tp_dictoffset */
    (initproc)VideoFFmpeg_init,                                   /* tp_init */
    0,                                                            /* tp_alloc */
    Image_allocNew,                                               /* tp_new */
};

// object initialization
static int ImageFFmpeg_init(PyObject *pySelf, PyObject *args, PyObject *kwds)
{
  PyImage *self = reinterpret_cast<PyImage *>(pySelf);
  // parameters - video source
  // file name or format type for capture (only for Linux: video4linux or dv1394)
  char *file = nullptr;

  // get parameters
  if (!PyArg_ParseTuple(args, "s:ImageFFmpeg", &file))
    return -1;

  try {
    // create video object
    Video_init<VideoFFmpeg>(self);

    getVideoFFmpeg(self)->initParams(0, 0, 1.0, true);

    // open video source
    Video_open(getVideo(self), file, -1);
  }
  catch (Exception &exp) {
    exp.report();
    return -1;
  }
  // initialization succeded
  return 0;
}

static PyObject *Image_reload(PyImage *self, PyObject *args)
{
  char *newname = nullptr;
  if (!PyArg_ParseTuple(args, "|s:reload", &newname))
    return nullptr;
  if (self->m_imageBase != nullptr) {
    VideoFFmpeg *video = getFFmpeg(self);
    // check type of object
    if (!newname)
      newname = video->getImageName();
    if (!newname) {
      // if not set, retport error
      PyErr_SetString(PyExc_RuntimeError, "No image file name given");
      return nullptr;
    }
    // make sure the previous file is cleared
    video->release();
    // open the new file
    video->openFile(newname);
  }
  Py_RETURN_NONE;
}

// methods structure
static PyMethodDef imageMethods[] = {  // methods from VideoBase class
    {"refresh", (PyCFunction)Video_refresh, METH_VARARGS, "Refresh image, i.e. load it"},
    {"reload", (PyCFunction)Image_reload, METH_VARARGS, "Reload image, i.e. reopen it"},
    {nullptr}};
// attributes structure
static PyGetSetDef imageGetSets[] = {  // methods from VideoBase class
    {(char *)"status", (getter)Video_getStatus, nullptr, (char *)"video status", nullptr},
    // attributes from ImageBase class
    {(char *)"valid",
     (getter)Image_valid,
     nullptr,
     (char *)"bool to tell if an image is available",
     nullptr},
    {(char *)"image", (getter)Image_getImage, nullptr, (char *)"image data", nullptr},
    {(char *)"size", (getter)Image_getSize, nullptr, (char *)"image size", nullptr},
    {(char *)"scale",
     (getter)Image_getScale,
     (setter)Image_setScale,
     (char *)"fast scale of image (near neighbor)",
     nullptr},
    {(char *)"flip",
     (getter)Image_getFlip,
     (setter)Image_setFlip,
     (char *)"flip image vertically",
     nullptr},
    {(char *)"filter",
     (getter)Image_getFilter,
     (setter)Image_setFilter,
     (char *)"pixel filter",
     nullptr},
    {nullptr}};

// python type declaration
PyTypeObject ImageFFmpegType = {
    PyVarObject_HEAD_INIT(nullptr, 0) "VideoTexture.ImageFFmpeg", /*tp_name*/
    sizeof(PyImage),                                              /*tp_basicsize*/
    0,                                                            /*tp_itemsize*/
    (destructor)Image_dealloc,                                    /*tp_dealloc*/
    0,                                                            /*tp_print*/
    0,                                                            /*tp_getattr*/
    0,                                                            /*tp_setattr*/
    0,                                                            /*tp_compare*/
    0,                                                            /*tp_repr*/
    0,                                                            /*tp_as_number*/
    0,                                                            /*tp_as_sequence*/
    0,                                                            /*tp_as_mapping*/
    0,                                                            /*tp_hash */
    0,                                                            /*tp_call*/
    0,                                                            /*tp_str*/
    0,                                                            /*tp_getattro*/
    0,                                                            /*tp_setattro*/
    &imageBufferProcs,                                            /*tp_as_buffer*/
    Py_TPFLAGS_DEFAULT,                                           /*tp_flags*/
    "FFmpeg image source",                                        /* tp_doc */
    0,                                                            /* tp_traverse */
    0,                                                            /* tp_clear */
    0,                                                            /* tp_richcompare */
    0,                                                            /* tp_weaklistoffset */
    0,                                                            /* tp_iter */
    0,                                                            /* tp_iternext */
    imageMethods,                                                 /* tp_methods */
    0,                                                            /* tp_members */
    imageGetSets,                                                 /* tp_getset */
    0,                                                            /* tp_base */
    0,                                                            /* tp_dict */
    0,                                                            /* tp_descr_get */
    0,                                                            /* tp_descr_set */
    0,                                                            /* tp_dictoffset */
    (initproc)ImageFFmpeg_init,                                   /* tp_init */
    0,                                                            /* tp_alloc */
    Image_allocNew,                                               /* tp_new */
};

#endif  // WITH_FFMPEG
