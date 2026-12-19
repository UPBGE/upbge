/* SPDX-License-Identifier: GPL-2.0-or-later */

/** \file VideoGroup.cpp
 *  \ingroup bgevideotex
 */

#ifdef WITH_FFMPEG

#  include "VideoGroup.h"

#  include <algorithm>
#  include <cmath>
#  include <memory>

#  include "KX_Globals.h"
#  include "KX_KetsjiEngine.h"

#  include "VideoFFmpeg.h"

/* -------------------------------------------------------------------- */
/* Clock. */

static double engineTime()
{
  return KX_GetActiveEngine()->GetClockTime();
}

void VideoClock::add(VideoFFmpeg *video)
{
  m_videos.push_back(video);
}

void VideoClock::remove(VideoFFmpeg *video)
{
  m_videos.erase(std::remove(m_videos.begin(), m_videos.end(), video), m_videos.end());
}

double VideoClock::duration() const
{
  double duration = 0.0;
  for (const VideoFFmpeg *video : m_videos) {
    duration = std::max(duration, video->getLength());
  }
  return duration;
}

bool VideoClock::ready() const
{
  bool ready = true;
  for (VideoFFmpeg *video : m_videos) {
    /* All of them are asked, each call moves its video forward. A video that failed does not
     * stop the others. */
    if (!video->preroll() && video->getStatus() != SourceError) {
      ready = false;
    }
  }
  return ready;
}

bool VideoClock::followsSound(const VideoFFmpeg *video) const
{
  for (VideoFFmpeg *member : m_videos) {
    if (member->getAudio()) {
      return member == video;
    }
  }
  return false;
}

void VideoClock::correct(double seconds)
{
  m_origin -= seconds;
  m_position += seconds;
}

void VideoClock::update()
{
  const double now = engineTime();
  if (now == m_stamp) {
    return;
  }
  m_stamp = now;
  if (!m_playing) {
    return;
  }
  if (m_waiting) {
    if (!ready()) {
      return;
    }
    m_waiting = false;
    m_origin = now - m_position;
  }
  m_position = now - m_origin;
  const double length = duration();
  if (length > 0.0 && m_position >= length) {
    if (loop) {
      /* The videos go back in their decode threads and start again together, seeking here
       * would stall the game. */
      for (VideoFFmpeg *video : m_videos) {
        video->rewind();
      }
      m_position = 0.0;
      m_waiting = true;
      m_cycle++;
    }
    else {
      m_position = length;
      m_playing = false;
    }
  }
}

void VideoClock::play()
{
  if (m_playing) {
    return;
  }
  if (m_position >= duration()) {
    m_position = 0.0;
  }
  for (VideoFFmpeg *video : m_videos) {
    if (video->getStatus() != SourcePlaying) {
      video->play();
    }
  }
  m_playing = true;
  m_waiting = true;
  m_stamp = -1.0;
}

void VideoClock::pause()
{
  update();
  m_playing = false;
  for (VideoFFmpeg *video : m_videos) {
    video->pauseSound();
  }
}

void VideoClock::stop()
{
  pause();
  m_position = 0.0;
}

void VideoClock::seek(double time)
{
  const double length = duration();
  m_position = std::max(time, 0.0);
  if (length > 0.0) {
    m_position = std::min(m_position, length);
  }
  m_origin = engineTime() - m_position;
}

/* -------------------------------------------------------------------- */
/* Python. */

struct PyVideoGroup {
  PyObject_HEAD
  std::shared_ptr<VideoClock> *clock;
  /* Tuple of the videos. */
  PyObject *videos;
};

static void VideoGroup_clear(PyVideoGroup *self)
{
  if (self->videos) {
    for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(self->videos); i++) {
      VideoFFmpeg *video = getFFmpeg(
          reinterpret_cast<PyImage *>(PyTuple_GET_ITEM(self->videos, i)));
      /* It may belong to a newer group by now. */
      if (self->clock && video->getClock() == self->clock->get()) {
        video->setClock(nullptr);
      }
    }
    Py_CLEAR(self->videos);
  }
}

static int VideoGroup_init(PyObject *pySelf, PyObject *args, PyObject *kwds)
{
  PyVideoGroup *self = reinterpret_cast<PyVideoGroup *>(pySelf);
  static const char *kwlist[] = {"videos", nullptr};
  PyObject *sequence;
  if (!PyArg_ParseTupleAndKeywords(
          args, kwds, "O", const_cast<char **>(kwlist), &sequence))
  {
    return -1;
  }
  PyObject *videos = PySequence_Tuple(sequence);
  if (videos == nullptr) {
    return -1;
  }
  for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(videos); i++) {
    PyObject *item = PyTuple_GET_ITEM(videos, i);
    if (!PyObject_TypeCheck(item, &VideoFFmpegType) ||
        !getFFmpeg(reinterpret_cast<PyImage *>(item))->isVideoFile())
    {
      PyErr_SetString(PyExc_TypeError, "VideoGroup takes a list of VideoFFmpeg of video files");
      Py_DECREF(videos);
      return -1;
    }
  }
  VideoGroup_clear(self);
  delete self->clock;
  self->clock = new std::shared_ptr<VideoClock>(std::make_shared<VideoClock>());
  self->videos = videos;
  for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(videos); i++) {
    getFFmpeg(reinterpret_cast<PyImage *>(PyTuple_GET_ITEM(videos, i)))->setClock(*self->clock);
  }
  return 0;
}

static void VideoGroup_dealloc(PyObject *pySelf)
{
  PyVideoGroup *self = reinterpret_cast<PyVideoGroup *>(pySelf);
  VideoGroup_clear(self);
  delete self->clock;
  Py_TYPE(pySelf)->tp_free(pySelf);
}

static VideoClock *getClock(PyObject *self)
{
  std::shared_ptr<VideoClock> *clock = reinterpret_cast<PyVideoGroup *>(self)->clock;
  if (clock == nullptr) {
    PyErr_SetString(PyExc_RuntimeError, "VideoGroup is not initialized");
    return nullptr;
  }
  return clock->get();
}

#  define GROUP_METHOD(name, call) \
    static PyObject *VideoGroup_##name(PyObject *self, PyObject * /*args*/) \
    { \
      VideoClock *clock = getClock(self); \
      if (clock == nullptr) { \
        return nullptr; \
      } \
      clock->call(); \
      Py_RETURN_NONE; \
    }
GROUP_METHOD(play, play)
GROUP_METHOD(pause, pause)
GROUP_METHOD(stop, stop)
#  undef GROUP_METHOD

static PyObject *VideoGroup_seek(PyObject *self, PyObject *args)
{
  double time;
  VideoClock *clock = getClock(self);
  if (clock == nullptr || !PyArg_ParseTuple(args, "d:seek", &time)) {
    return nullptr;
  }
  clock->seek(time);
  Py_RETURN_NONE;
}

static PyObject *VideoGroup_getTime(PyObject *self, void * /*closure*/)
{
  VideoClock *clock = getClock(self);
  if (clock == nullptr) {
    return nullptr;
  }
  clock->update();
  return PyFloat_FromDouble(clock->position());
}

static PyObject *VideoGroup_getDuration(PyObject *self, void * /*closure*/)
{
  VideoClock *clock = getClock(self);
  return clock ? PyFloat_FromDouble(clock->duration()) : nullptr;
}

static PyObject *VideoGroup_getReady(PyObject *self, void * /*closure*/)
{
  VideoClock *clock = getClock(self);
  return clock ? PyBool_FromLong(clock->ready()) : nullptr;
}

static PyObject *VideoGroup_getPlaying(PyObject *self, void * /*closure*/)
{
  VideoClock *clock = getClock(self);
  if (clock == nullptr) {
    return nullptr;
  }
  clock->update();
  return PyBool_FromLong(clock->playing());
}

static PyObject *VideoGroup_getLoop(PyObject *self, void * /*closure*/)
{
  VideoClock *clock = getClock(self);
  return clock ? PyBool_FromLong(clock->loop) : nullptr;
}

static int VideoGroup_setLoop(PyObject *self, PyObject *value, void * /*closure*/)
{
  VideoClock *clock = getClock(self);
  if (clock == nullptr) {
    return -1;
  }
  if (value == nullptr || !PyBool_Check(value)) {
    PyErr_SetString(PyExc_TypeError, "The value must be a bool");
    return -1;
  }
  clock->loop = value == Py_True;
  return 0;
}

static PyMethodDef VideoGroup_methods[] = {
    {"play", VideoGroup_play, METH_NOARGS, "start or resume all the videos together"},
    {"pause", VideoGroup_pause, METH_NOARGS, "pause all the videos"},
    {"stop", VideoGroup_stop, METH_NOARGS, "stop and go back to the first picture"},
    {"seek", VideoGroup_seek, METH_VARARGS, "seek(seconds): move all the videos to that time"},
    {nullptr, nullptr, 0, nullptr}};

static PyGetSetDef VideoGroup_getsets[] = {
    {"time", VideoGroup_getTime, nullptr, "seconds since the start of the group", nullptr},
    {"duration", VideoGroup_getDuration, nullptr, "length of the longest video", nullptr},
    {"ready", VideoGroup_getReady, nullptr, "all the videos can start", nullptr},
    {"playing", VideoGroup_getPlaying, nullptr, "the clock of the group runs", nullptr},
    {"loop", VideoGroup_getLoop, VideoGroup_setLoop, "start over at the end", nullptr},
    {nullptr, nullptr, nullptr, nullptr, nullptr}};

PyTypeObject VideoGroupType = [] {
  PyTypeObject type = {PyVarObject_HEAD_INIT(nullptr, 0)};
  type.tp_name = "VideoTexture.VideoGroup";
  type.tp_basicsize = sizeof(PyVideoGroup);
  type.tp_flags = Py_TPFLAGS_DEFAULT;
  type.tp_doc = "VideoGroup(videos): videos that share one clock";
  type.tp_new = PyType_GenericNew;
  type.tp_init = VideoGroup_init;
  type.tp_dealloc = VideoGroup_dealloc;
  type.tp_methods = VideoGroup_methods;
  type.tp_getset = VideoGroup_getsets;
  return type;
}();

#endif /* WITH_FFMPEG */
