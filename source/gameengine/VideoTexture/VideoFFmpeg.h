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

#  include <atomic>
#  include <memory>
#  include <thread>
#  include <utility>
#  include <vector>

#  include "BLI_threads.hh"

namespace blender {
struct MovieDecodeParams;
struct MovieReader;
struct TaskPool;
}

extern "C" {
#  include "ffmpeg_compat.h"
#  include <libavcodec/avcodec.h>
}

#  include "VideoBase.h"
#  include "VideoGroup.h"
#  include "VideoHardware.h"

#  define CACHE_FRAME_SIZE 10
/* Frames decoded on the GPU: each one holds a shared image, about 50 MB of video memory at 8K. */
#  define HW_CACHE_FRAME_SIZE 4
/* When the decoding thread is behind the game it drops pictures instead of the game waiting: a few
 * between each one shown, all of them when it is further than the second value. */
#  define CACHE_SKIP_STEP 4
#  define CACHE_SKIP_FAR 30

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
  void setDeinterlace(bool deinterlace);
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

  /** Open a file in a thread. Until isReady() the video shows nothing, play() is remembered. */
  void openFileInBackground(const char *filename);
  /** The file is open. Also finishes a background opening. Render thread. */
  bool isReady();
  /** Decode the first pictures of a video that is not playing, true when the first one is there.
   * Render thread. */
  bool preroll();
  /** Go back to the beginning, preroll() decodes it again in the background. */
  void rewind();
  /** Start from the beginning, keeping the pictures that preroll() decoded. */
  void playPrerolled();
  /** The video reached its end and will not repeat. */
  bool hasEnded() const
  {
    return m_ended;
  }

  /* Calls to python, queued while the picture is updated and made by dispatchEvents(). */
  void setOnEnd(PyObject *callback);
  PyObject *getOnEnd()
  {
    return m_onEnd;
  }
  /// call `callback` each time the video passes `time` seconds
  void addCue(double time, PyObject *callback);
  void clearCues();
  void dispatchEvents(PyObject *self);

  /// follow the clock of a group, nullptr to use its own
  void setClock(std::shared_ptr<VideoClock> clock);
  const VideoClock *getClock() const
  {
    return m_clock.get();
  }
  /// seconds the video lasts at its frame rate
  double getLength() const
  {
    return (m_range[1] - m_range[0]) / m_frameRate;
  }
  bool isVideoFile() const
  {
    return m_isFile && !m_isImage;
  }
  /// stop the sound, the video is not running
  void pauseSound();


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
  /// decoder of the movie module of Blender, for files, images, streams and cameras
  blender::MovieReader *m_reader = nullptr;
  /// images, streams and cameras are read in order, files by frame index
  bool m_sequential = false;
  /// frame the cache thread decodes next
  long m_readerNext = 0;
  // RGBA frame on the CPU
  AVFrame *m_frameRGB;
  // should the codec be deinterlaced?
  bool m_deinterlace;
  // number of frame of preseek
  int m_preseek;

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
  /// discard the cache, the next frame is found by seeking
  void forceSeek();

  /// release the decoder and its frames
  void freeReader();
  /// continue on the CPU, when something needs the pixels
  void switchToSoftware();

  /** A file or device opened with the movie module, before the video takes it. */
  struct Stream {
    blender::MovieReader *reader = nullptr;
    VideoHardware *hardware = nullptr;
    /// frames context of the pictures decoded on the GPU
    AVBufferRef *frames = nullptr;
    /// card the GPU decoder is created on
    const VideoHardware::Renderer *renderer = nullptr;
    /// why it could not be opened
    std::string error;
  };
  /** The part of an opening that does not touch the video nor the renderer. A null renderer
   * decodes on the CPU. */
  static bool openDecoder(const char *filename,
                          const blender::MovieDecodeParams &device,
                          const VideoHardware::Renderer *renderer,
                          Stream &r_stream);
  static void freeStream(Stream &stream);
  /// the rest of openReader(), on the render thread
  bool finishStream(Stream &stream,
                    const char *filename,
                    const blender::MovieDecodeParams &device);
  /// common function to video file and capture, device holds the options of a camera
  bool openReader(const char *filename, const blender::MovieDecodeParams &device);
  /// the rest of openFile(), once the decoder is open
  void openedFile(const char *filename);
  /// complete a background opening that its thread has finished
  bool finishOpening();
  /// attach the GPU decoder to the codec context that the movie module opens
  static void configureDecoder(AVCodecContext *codecCtx, void *data);
  /// decode to target, the next frame for sequential sources, else the one at position
  bool readFrame(long position, AVFrame *target);
  /// size of the picture
  int frameWidth() const;
  int frameHeight() const;

  /// check if a frame is available and load it in pFrame, return true if a frame could be
  /// retrieved
  AVFrame *grabFrame(long frame);

  /// in case of caching, put the frame back in free queue
  void releaseFrame(AVFrame *frame);

  /// start thread to load the video file/capture/stream
  bool startCache();
  void stopCache();

 private:
  /** A file being opened in a thread. */
  struct Opening {
    std::string file;
    VideoHardware::Renderer renderer;
    bool gpu = false;
    Stream stream;
    bool opened = false;
    std::atomic<bool> done = false;
    std::thread thread;
  };
  std::unique_ptr<Opening> m_opening;
  /* Asked while the file was opening. */
  bool m_playRequested = false;
  bool m_rangeRequested = false;
  double m_requestedRange[2] = {0.0, 0.0};

  bool m_ended = false;
  PyObject *m_onEnd = nullptr;
  std::vector<std::pair<double, PyObject *>> m_cues;
  std::vector<PyObject *> m_events;
  /// time of the last picture, to find the cues passed since
  double m_cueTime = -1.0;
  std::shared_ptr<VideoClock> m_clock;
  unsigned int m_clockCycle = 0;

  void queueEvent(PyObject *callback);
  void passCues(double time);
  /// time of the group as a time of this video
  double clockTime();

  typedef struct {
    blender::Link link;
    long framePosition;
    AVFrame *frame;
    /// pictures decoded before the cache was restarted are dropped
    unsigned int generation;
  } CacheFrame;

  /* Shared with the cache thread, under m_cacheMutex. */
  /// position the game is asking for
  long m_wanted = -1;
  /// where the thread continues after a restart
  long m_seekTo = 0;
  unsigned int m_generation = 0;

  /// position of the picture given by grabFrame, older than the asked one when decoding is late
  long m_grabbed = -1;
  /// a script jumped to a time, its picture is read at once
  bool m_readNow = false;
  /// continue the cache at another position without waiting for it
  void restartCache(long position);

  bool m_stopThread;
  bool m_cacheStarted;
  blender::TaskPool *m_taskPool = nullptr;
  blender::ListBaseT<CacheFrame> m_frameCacheBase;  // list of frames that are ready
  blender::ListBaseT<CacheFrame> m_frameCacheFree;  // list of frames that are unused
  pthread_mutex_t m_cacheMutex;

  AVFrame *allocFrameRGB();
  static void cacheThread(blender::TaskPool *__restrict, void *);
};

extern PyTypeObject VideoFFmpegType;

inline VideoFFmpeg *getFFmpeg(PyImage *self)
{
  return static_cast<VideoFFmpeg *>(self->m_imageBase);
}

#endif /* WITH_FFMPEG */
