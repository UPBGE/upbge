/* SPDX-License-Identifier: GPL-2.0-or-later */

/** \file VideoAudio.cpp
 *  \ingroup bgevideotex
 */

#if defined(WITH_FFMPEG) && defined(WITH_AUDASPACE)

#  include "VideoAudio.h"

#  include <cstdio>
#  include <exception>
#  include <limits>

#  include <devices/IDevice.h>
#  include <devices/IHandle.h>
#  include <file/File.h>

using namespace blender;

VideoAudio::VideoAudio(const AUD_Handle &handle)
    : m_handle(handle), m_end(std::numeric_limits<double>::max())
{
}

VideoAudio *VideoAudio::create(const std::string &path)
{
  BKE_sound_use_begin();
  try {
    AUD_Device device = BKE_sound_get_device();
    if (device) {
      /* Kept after the end, to be able to seek back. */
      AUD_Handle handle = device->play(std::make_shared<aud::File>(path), true);
      if (handle) {
        handle->pause();
        return new VideoAudio(handle);
      }
    }
  }
  catch (std::exception &error) {
    printf("VideoFFmpeg: no sound in %s (%s)\n", path.c_str(), error.what());
  }
  BKE_sound_use_end();
  return nullptr;
}

VideoAudio::~VideoAudio()
{
  m_handle->stop();
  m_handle.reset();
  BKE_sound_use_end();
}

bool VideoAudio::isPlaying() const
{
  return m_handle->getStatus() == aud::STATUS_PLAYING;
}

double VideoAudio::position() const
{
  return m_handle->getPosition();
}

void VideoAudio::start(const double position)
{
  /* Stopped on its own: the end of the sound, it can be shorter than the picture. */
  if (m_started && !isPlaying()) {
    m_end = m_handle->getPosition();
    m_started = false;
  }
  if (position < m_end - 0.25) {
    m_handle->seek(position);
    m_handle->resume();
    m_started = true;
  }
}

void VideoAudio::seek(const double position)
{
  m_handle->seek(position);
}

void VideoAudio::pause()
{
  m_handle->pause();
  m_started = false;
}

void VideoAudio::setVolume(const float volume)
{
  m_handle->setVolume(volume);
}

void VideoAudio::setPitch(const float pitch)
{
  m_handle->setPitch(pitch);
}

#endif
