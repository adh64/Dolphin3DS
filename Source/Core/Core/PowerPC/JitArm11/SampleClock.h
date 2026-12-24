// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// When the JIT's profile looks at what the game does: at random points of the emulated time, at
// which a timing slice is made to end. The other slices end where timed events are. Games tend to
// run the same code there, so that this code would seem to take far more time than it does.

#pragma once

#include <algorithm>

#include "Common/CommonTypes.h"

class SampleClock
{
public:
  // For a slice that starts `now`: returns how long it is, at most `length`. All in cycles.
  int StartSlice(s64 now, int length)
  {
    // (Loading a state can turn back the time.)
    if (now >= m_sample_time || m_sample_time - now > MAX_DISTANCE)
      m_sample_time = now + MIN_DISTANCE + NextRandom() % (MAX_DISTANCE - MIN_DISTANCE);
    const s64 timed_from = m_sample_time - TIMED_CYCLES;
    m_is_timed = now >= timed_from;
    const s64 left = (m_is_timed ? m_sample_time : timed_from) - now;
    m_ends_at_sample = m_is_timed && left <= length;
    return static_cast<int>(std::min<s64>(left, length));
  }

  // The current slice ends before the time that StartSlice() returned.
  void ShortenSlice() { m_ends_at_sample = false; }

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
  u32 m_random = 0x3D5;
  bool m_is_timed = false;
  bool m_ends_at_sample = false;
};
