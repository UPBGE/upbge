/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright 2007 The Zdeno Ash Miklas. */

/** \file VideoFFmpeg.h
 *  \ingroup bgevideotex
 */

#pragma once

#ifdef WITH_FFMPEG
/* this needs to be parsed with __cplusplus defined before included through ffmpeg_compat.h */
#  if defined(__FreeBSD__)
#    include <inttypes.h>
#  endif

#  include <pthread.h>

#  include "BLI_threads.hh"

namespace blender {
struct TaskPool;
}

extern "C" {
#  include "ffmpeg_compat.h"
#  include <libavcodec/avcodec.h>
}

#  include "VideoBase.h"
#  include "VideoHardware.h"

#  define CACHE_FRAME_SIZE 10
/* Frames decoded on the GPU: each one holds a shared image, about 50 MB of video memory at 8K. */
#  define HW_CACHE_FRAME_SIZE 4
#  define CACHE_PACKET_SIZE 30

// type VideoFFmpeg declaration
class VideoFFmpeg : public VideoBase {
 public:
  /// constructor
  VideoFFmpeg(HRESULT *hRslt);
  /// destructor
  virtual ~VideoFFmpeg();

  /// set initial parameters
  void initParams(short width, short height, float rate, bool image = false);
  /// open video/image file
  virtual void openFile(char *file);
  /// open video capture device
  virtual void openCam(char *driver, short camIdx);

  /// release video source
  virtual bool release(void);
  /// overwrite base refresh to handle fixed image
  virtual void refresh(void);
  /// play video
  virtual bool play(void);
  /// pause video
  virtual bool pause(void);
  /// stop video
  virtual bool stop(void);
  /// set play range
  virtual void setRange(double start, double stop);
  /// set frame rate
  virtual void setFrameRate(float rate);
  // some specific getters and setters
  int getPreseek(void)
  {
    return m_preseek;
  }
  void setPreseek(int preseek)
  {
    if (preseek >= 0)
      m_preseek = preseek;
  }
  bool getDeinterlace(void)
  {
    return m_deinterlace;
  }
  void setDeinterlace(bool deinterlace)
  {
    m_deinterlace = deinterlace;
  }
  /** Close the videos that decode on the GPU or play sound. To call before those modules are shut
   * down, python objects can live longer than them. */
  static void releaseEngineResources();

  enum SyncMode { SyncNone = 0, SyncAudio = 1, SyncActuator = 2 };

  /// play the sound of the file, only for files
  void setAudio(bool enable);
  bool getAudio(void)
  {
    return m_audioEnabled;
  }
  void setAudioVolume(float volume)
  {
    m_audioVolume = volume;
  }
  float getAudioVolume(void)
  {
    return m_audioVolume;
  }
  /// seconds the sound is delayed with respect to the picture
  void setAudioDelay(float delay)
  {
    m_audioDelay = delay;
  }
  float getAudioDelay(void)
  {
    return m_audioDelay;
  }
  /// follow the clock of a sound actuator, nullptr or None to stop
  void setActuator(PyObject *actuator);
  PyObject *getActuator(void)
  {
    return m_actuator;
  }
  SyncMode getSyncMode(void);


  /// is the video decoded on the GPU?
  bool isHardwareDecoded(void)
  {
    return m_hardware != nullptr;
  }
  virtual bool isImageAvailable(void)
  {
    return m_avail || m_gpuAvail;
  }
  virtual bool usesGPUFrames(short r_size[2]);
  virtual bool updateGPUFrame(double ts, blender::gpu::Texture *target, unsigned int &serial);
  char *getImageName(void)
  {
    return (m_isImage) ? (char *)m_imageName.c_str() : nullptr;
  }

 protected:
  AVFormatContext *m_formatCtx;
  AVCodecContext *m_codecCtx;
  // raw frame extracted from video file
  AVFrame *m_frame;
  // deinterlaced frame if codec requires it
  AVFrame *m_frameDeinterlaced;
  // decoded RGB24 frame if codec requires it
  AVFrame *m_frameRGB;
  // conversion from raw to RGB is done with sws_scale
  struct SwsContext *m_imgConvertCtx;
  // should the codec be deinterlaced?
  bool m_deinterlace;
  // number of frame of preseek
  int m_preseek;
  // order number of stream holding the video in format context
  int m_videoStream;

  // the actual frame rate
  double m_baseFrameRate;

  /// last displayed frame
  long m_lastFrame;

  /// end of file reached
  bool m_eof;

  /// flag to indicate that time is coming from application
  bool m_externTime;

  /// current file pointer position in file expressed in frame number
  long m_curPosition;

  /// time of video play start
  double m_startTime;

  /// width of capture in pixel
  short m_captWidth;

  /// height of capture in pixel
  short m_captHeight;

  /// frame rate of capture in frames per seconds
  float m_captRate;

  /// is file an image?
  bool m_isImage;

  /// is image loading done in a separate thread?
  bool m_isThreaded;

  /// is streaming or camera?
  bool m_isStreaming;

  /// keep last image name
  std::string m_imageName;

  /// image calculation
  virtual void calcImage(unsigned int texId, double ts);

  /// set actual position
  void setPositions(void);

  /// get actual framerate
  double actFrameRate(void)
  {
    return m_frameRate * m_baseFrameRate;
  }

  /// GPU decoder, nullptr when decoding on the CPU
  VideoHardware *m_hardware;
  /// frame read without the cache when decoding on the GPU
  AVFrame *m_frameHW;
  /// frame of the current time when decoding on the GPU
  AVFrame *m_frameCurrent;
  /// incremented for each new m_frameCurrent
  unsigned int m_serial;
  /// calcImage is called for a GPU frame
  bool m_gpuRequest;
  /// m_frameCurrent is valid until the next refresh
  bool m_gpuAvail;

  /// name the file was opened with
  std::string m_fileName;
  /// sound of the file, created on first use
  class VideoAudio *m_sound;
  bool m_audioEnabled;
  float m_audioVolume;
  float m_audioDelay;
  /// python proxy of the sound actuator that gives the clock, or nullptr
  PyObject *m_actuator;
  /// video time of the last call, to notice a script that holds a time
  double m_soundTime;
  /// clock time when m_soundTime last changed
  double m_soundWall;
  /* The engine takes long to draw its first frame. The clock of a file starts with the second
   * request for a picture, so that time does not count. */
  bool m_clockStarted;
  double m_firstRequest;
  /* Frames of the cache, decoded on the GPU or not. */
  int cacheSize() const;

  /// match the sound and the clock of the video, actTime is the time about to be shown
  void synchronize(double &actTime, bool externalTime);
  /// stop the sound, the video is not running
  void pauseSound();
  /// discard the cache, the next frame is found by seeking
  void forceSeek();

  /// time stamp that gives the position of the decoded m_frame
  int64_t frameTimestamp(int64_t packetDts) const;
  /// matrix and range set in m_imgConvertCtx, -1 before the first frame
  int m_convertColors;
  /// convert the decoded m_frame (input is it or its deinterlaced copy) to target
  void convertToRGB(const AVFrame *input, AVFrame *target);
  /// open the decoder of a stream, with m_hardware when it is set
  AVCodecContext *openCodec(AVStream *stream);
  /// check that the first frame of the stream is really decoded on the GPU
  bool probeHardware(AVFormatContext *formatCtx, AVCodecContext *codecCtx, int stream);
  /// release the GPU decoder and its frames
  void freeHardware();
  /// continue on the CPU, when something needs the pixels
  void switchToSoftware();

  /// common function to video file and capture
  int openStream(const char *filename, const AVInputFormat *inputFormat, AVDictionary **formatParams);

  /// check if a frame is available and load it in pFrame, return true if a frame could be
  /// retrieved
  AVFrame *grabFrame(long frame);

  /// in case of caching, put the frame back in free queue
  void releaseFrame(AVFrame *frame);

  /// start thread to load the video file/capture/stream
  bool startCache();
  void stopCache();
  /// discard the packets that the cache read and did not decode
  void dropPackets();
  /// next packet of the file, those left by the cache first
  int readPacket(AVPacket *r_packet);

 private:
  typedef struct {
    blender::Link link;
    long framePosition;
    AVFrame *frame;
  } CacheFrame;
  typedef struct {
    blender::Link link;
    AVPacket packet;
  } CachePacket;

  bool m_stopThread;
  bool m_cacheStarted;
  blender::TaskPool *m_taskPool = nullptr;
  blender::ListBaseT<CacheFrame> m_frameCacheBase;  // list of frames that are ready
  blender::ListBaseT<CacheFrame> m_frameCacheFree;  // list of frames that are unused
  blender::ListBaseT<CachePacket> m_packetCacheBase;  // list of packets that are ready for decoding
  blender::ListBaseT<CachePacket> m_packetCacheFree;  // list of packets that are unused
  pthread_mutex_t m_cacheMutex;

  AVFrame *allocFrameRGB();
  static void cacheThread(blender::TaskPool *__restrict, void *);
};

inline VideoFFmpeg *getFFmpeg(PyImage *self)
{
  return static_cast<VideoFFmpeg *>(self->m_imageBase);
}

#endif /* WITH_FFMPEG */
