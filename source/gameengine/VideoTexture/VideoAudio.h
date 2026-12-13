/* SPDX-License-Identifier: GPL-2.0-or-later */

/** \file VideoAudio.h
 *  \ingroup bgevideotex
 *
 * Sound track of a video file, played by Audaspace from its own reader of the file.
 */

#pragma once

#if defined(WITH_FFMPEG) && defined(WITH_AUDASPACE)

#  include <string>

#  include "BKE_sound.hh"
#  include "BKE_sound_types.hh"

class VideoAudio {
 public:
  /** Returns nullptr when the file has no sound that can be played. */
  static VideoAudio *create(const std::string &path);
  ~VideoAudio();

  bool isPlaying() const;
  /** Position of the playback in seconds. */
  double position() const;
  /** Play from a position, unless the sound ends before it. */
  void start(double position);
  void seek(double position);
  void pause();
  void setVolume(float volume);
  void setPitch(float pitch);

 private:
  AUD_Handle m_handle;
  /** The sound ends here, as far as it is known. */
  double m_end;
  /** The playback was started and not paused since. */
  bool m_started = false;

  explicit VideoAudio(const AUD_Handle &handle);
};

#endif
