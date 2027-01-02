// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>

#include "Common/CommonTypes.h"

// Makes a game's sound last as long as it takes the game to make it. On a 3DS, many games don't run
// at full speed, and then there are fewer samples than needed. This plays them in their usual pitch
// but slower: every now and then, it goes back by some milliseconds, to a place that sounds the
// same as where it was. At full speed, the samples stay as they are.
//
// One thread pushes samples, another one reads them.
class TimeStretcher
{
public:
  struct Pair
  {
    s16 left;
    s16 right;
  };

  void Push(s16 left, s16 right)
  {
    // Nobody reads.
    if (m_write_position - m_oldest_position.load(std::memory_order_relaxed) >= SIZE)
      return;
    m_samples[m_write_position % SIZE] = {left, right};
    ++m_write_position;
    if (m_write_position % PIECE == 0)
      m_end_position.store(m_write_position, std::memory_order_release);
  }

  // `delay` is how many samples should be waiting to be played. Without `can_repeat`, there's
  // silence when there's nothing new. Returns whether there has been nothing new for so long that
  // the sound should fade out.
  bool Read(float (*out)[2], u32 count, u32 sample_rate, u32 delay, bool can_repeat);

private:
  static constexpr u32 SIZE = 8192;
  static constexpr u32 PIECE = 32;

  void SetSampleRate(u32 sample_rate);
  bool ReadPiece(float (*out)[2], u32 count, u32 delay, bool can_repeat);
  struct Place
  {
    u32 distance;
    float similarity;  // up to 1, and less than 0 if a beat would be heard twice
  };
  Place FindSimilar(u32 first_distance, u32 last_distance, bool forward);
  void GoTo(u32 position, u32 available);
  void GoToSilence(u32 available);
  void PlanJump(u32 count, u32 available, u32 delay, bool can_repeat);
  const Pair& At(u32 position) const { return m_samples[position % SIZE]; }

  std::array<Pair, SIZE> m_samples{};
  u32 m_write_position = 0;
  std::atomic<u32> m_end_position{0};
  // Everything from here on may still be read.
  std::atomic<u32> m_oldest_position{0};

  // The rest is for the thread that reads.
  u32 m_sample_rate = 0;
  u32 m_overlap = 0;
  u32 m_min_distance = 0;
  u32 m_max_distance = 0;
  u32 m_step = 1;  // for the first, rough search

  u32 m_position = 0;
  u32 m_last_end = 0;
  bool m_is_silent = true;
  // After a jump, what was played before fades out.
  u32 m_old_position = 0;
  bool m_was_silent = false;
  u32 m_overlap_length = 0;
  u32 m_overlap_left = 0;
  // New samples for each one that is played, in two steps to get a smooth average.
  float m_fast_average = 1.0f;
  float m_speed = 1.0f;
  // By how many samples it should go back.
  float m_debt = 0.0f;
  u32 m_time_without_samples = 0;
};
