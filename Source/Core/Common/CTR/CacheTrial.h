// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Nintendo 3DS: finds out which line the CPU should throw out of its caches for a new one, by
// trying both ways while a game runs. The system has set the caches to take one line after the
// other. A loop that is a bit too large for the cache finds nothing in there this way, because each
// line is thrown out just before it's needed again. A random choice leaves some of them, but it
// also throws out lines that have only just been read.

#pragma once

#include <array>
#include <string>

#include "Common/CommonTypes.h"

namespace Common::CTR
{
// Compares two settings: how many cycles does an instruction take with each of them? A game does
// different things all the time, so this takes many short intervals, and only compares neighbours.
class SettingComparison
{
public:
  // Whether the next interval is with the second setting.
  bool IsSecond() const
  {
    // First, second, second, first: if a game gets slower and slower, that's no advantage for
    // either of them.
    const u32 position = m_num_intervals % 4;
    return position == 1 || position == 2;
  }
  // That interval is over.
  void Add(u64 instructions, u64 cycles);
  bool IsDone() const { return m_num_pairs == m_changes.size(); }

  struct Result
  {
    // Of the time that an instruction takes with the second setting: 0.02 if it's 2% longer.
    float change;
    float error;
  };
  Result GetResult() const;

private:
  u32 m_num_intervals = 0;
  u32 m_num_pairs = 0;
  float m_first = 0;
  std::array<float, 240> m_changes{};
};

// All of this has to happen on the core that it's about.
class CacheTrial
{
public:
  // Puts the setting back that the system had.
  void Stop();

  // While this is true, OnInterval() needs to know what the core has done since the last call.
  bool IsRunning() const { return m_state == State::Running; }
  // Every tenth of a second. Returns what was found out if a trial is over.
  std::string OnInterval(u64 instructions, u64 cycles);

private:
  enum class State
  {
    Waiting,
    Running,
    Impossible,
  };

  void Choose(bool is_random);

  State m_state = State::Waiting;
  u32 m_intervals_left = 100;
  bool m_is_random = false;
  SettingComparison m_comparison;
};
}  // namespace Common::CTR
