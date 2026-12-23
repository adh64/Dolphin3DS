// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Nintendo 3DS: finds out what the emulated CPU's thread spends its time on. The thread leaves a
// mark when it starts and ends a kind of work, and a thread on another core looks at the mark a
// thousand times a second. That costs next to nothing, unlike reading the clock each time, which
// takes a system call on the 3DS.

#pragma once

#include <array>
#include <atomic>
#include <span>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"

namespace Common::CTR::CpuProfile
{
enum class Activity : u32
{
  Game,         // the game's own code
  Interpreter,  // an instruction that Dolphin's interpreter runs; detail: the instruction
  Memory,       // a load or store that isn't in RAM; detail: the address
  Fifo,         // passing graphics commands on to the video thread
  Events,       // timed events: the rest of the console's hardware; detail: the CoreTiming event
  Audio,        // mixing the game's sounds
  Compile,      // the JIT
  Wait,         // for the video thread, or until it's time for the next frame
};
constexpr u32 NUM_ACTIVITIES = 8;

struct Mark
{
  u32 activity;
  u32 detail;
};

// Where the mark is: next to the JIT's data once that runs, as its code changes the mark as well.
inline Mark s_first_mark{};
inline Mark* s_mark = &s_first_mark;

// The kind of work done while this exists. On the emulated CPU's thread only.
class Scope
{
public:
  explicit Scope(Activity activity, u32 detail = 0) : m_previous(*s_mark)
  {
    Set({static_cast<u32>(activity), detail});
  }
  ~Scope() { Set(m_previous); }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

private:
  static void Set(const Mark& mark)
  {
    volatile Mark& current = *s_mark;
    current.detail = mark.detail;
    current.activity = mark.activity;
  }

  const Mark m_previous;
};

// Starts and stops looking at the mark, and at one of the video thread's: `video_phase` is below
// MAX_VIDEO_PHASES. Start() forgets what was found before.
constexpr u32 MAX_VIDEO_PHASES = 8;
void Start(const std::atomic<u32>* video_phase);
void Stop();

// How often each kind of work was found, since Start().
std::array<u32, NUM_ACTIVITIES> GetSamples();
std::array<u32, MAX_VIDEO_PHASES> GetVideoSamples();

struct Detail
{
  Activity activity;
  u32 detail;
  u32 samples;
};
// The same by detail, the most frequent first.
std::vector<Detail> GetDetails();

// The 3DS CPU counts events itself, two kinds at a time: what makes its core slow, not where. They
// take turns.
enum class Event
{
  Instructions,
  InstructionCacheMisses,
  WaitingForInstructions,  // cycles
  WaitingForData,          // cycles
  DataReadMisses,
  DataWriteMisses,
  MispredictedBranches,
  UnpredictedBranches,
  TlbMisses,
  LoadStoreFull,  // cycles
};
constexpr u32 NUM_EVENTS = 10;

// Every core has its own counters.
enum class Core
{
  EmulatedCpu,
  Video,  // and sound, and reading the disc
};

// Set when it's time for UpdateCounters(), which the emulated CPU's thread must call then.
inline std::atomic<bool> s_counters_due{false};
void UpdateCounters();

// The 3DS's clock, which ticks 268 million times a second. Reading it is a system call.
u64 GetTicks();

// Events per cycle since Start(), or negative if they aren't known.
std::array<float, NUM_EVENTS> GetEventRates(Core core);
std::string DescribeEvents(Core core);
}  // namespace Common::CTR::CpuProfile
