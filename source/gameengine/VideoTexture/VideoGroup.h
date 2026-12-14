/* SPDX-License-Identifier: GPL-2.0-or-later */

/** \file VideoGroup.h
 *  \ingroup bgevideotex
 *
 * Several videos that start, pause, seek and loop together, on one clock.
 */

#pragma once

#ifdef WITH_FFMPEG

#  include <Python.h>

#  include <vector>

class VideoFFmpeg;

class VideoClock {
 public:
  bool loop = false;

  void add(VideoFFmpeg *video);
  void remove(VideoFFmpeg *video);

  /** Advance to the time of the current engine frame, the same for all the videos. */
  void update();

  void play();
  void pause();
  void stop();
  void seek(double time);

  /// seconds since the start of the group
  double position() const
  {
    return m_position;
  }
  bool playing() const
  {
    return m_playing;
  }
  /// playing, but not every video has its first picture yet
  bool waiting() const
  {
    return m_playing && m_waiting;
  }
  bool running() const
  {
    return m_playing && !m_waiting;
  }
  /// times the group has started over
  unsigned int cycle() const
  {
    return m_cycle;
  }
  /// length of the longest video
  double duration() const;
  /// every video can show its first picture
  bool ready() const;
  /// the clock follows the sound of the first video that plays it
  bool followsSound(const VideoFFmpeg *video) const;
  /// move the clock forward by some seconds, to match the sound
  void correct(double seconds);

 private:
  std::vector<VideoFFmpeg *> m_videos;
  bool m_playing = false;
  bool m_waiting = false;
  double m_position = 0.0;
  double m_origin = 0.0;
  double m_stamp = -1.0;
  unsigned int m_cycle = 0;
};

extern PyTypeObject VideoGroupType;

#endif /* WITH_FFMPEG */
