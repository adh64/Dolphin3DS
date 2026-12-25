// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// When the JIT's profile looks at what the game does: at random points of the emulated time, for
// which timing slices are divided. The other slices end where timed events are. Games tend to run
// the same code there, so that this code would seem to take far more time than it does.

#pragma once

#include <algorithm>

#include "Common/CommonTypes.h"

class SampleClock
{
public:
  // For a slice that starts `now`: returns how long it is, at most `length`. All in cycles.
  int StartSlice(s64 now, int length)
  {
    if (now >= m_sample_time)
      m_sample_time = now + MIN_DISTANCE + NextRandom() % (MAX_DISTANCE - MIN_DISTANCE);
    const s64 timed_from = m_sample_time - TIMED_CYCLES;
    m_is_timed = now >= timed_from;
    const s64 left = (m_is_timed ? m_sample_time : timed_from) - now;
    m_ends_at_sample = m_is_timed && left <= length;
    m_wanted_end = now + length;
    return static_cast<int>(std::min<s64>(left, length));
  }

  // The current slice must not last longer than until `time`.
  void LimitSlice(s64 time)
  {
    if (time < m_sample_time)
      m_ends_at_sample = false;
    m_wanted_end = std::min(m_wanted_end, time);
  }

  // At the end of a slice: how much of the length that was given to StartSlice() is left.
  s64 GetRest(s64 now) const { return m_wanted_end - now; }

  bool EndsAtSample() const { return m_ends_at_sample; }
  // Whether to find out how long the current slice takes: it's right in front of a sample.
  bool IsTimed() const { return m_is_timed; }

private:
  static constexpr s64 MIN_DISTANCE = 800000;
  static constexpr s64 MAX_DISTANCE = 2800000;
  static constexpr s64 TIMED_CYCLES = 1000;

  u32 NextRandom()
  {
    m_random ^= m_random << 13;
    m_random ^= m_random >> 17;
    m_random ^= m_random << 5;
    return m_random;
  }

  s64 m_sample_time = 0;
  s64 m_wanted_end = 0;
  u32 m_random = 0x3D5;
  bool m_is_timed = false;
  bool m_ends_at_sample = false;
};
