// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Leaves out a game's drawing code for frames that nobody will see.
//
// When a game runs too slowly, not all of its frames are drawn. But the game itself doesn't know,
// and a large part of its code only prepares commands for the GPU. So this has a look at what the
// game's functions do in a few frames (see FrameRecorder.h and DrawFunctions.h). From then on, the
// JIT returns from the functions that only draw as soon as they're called, while the game makes a
// frame that isn't shown.
//
// The decision about a frame is made here, in the function that sends the last command of the
// frame before. The video thread learns about it from a command of its own in between.

#pragma once

#include <atomic>
#include <map>
#include <vector>

#include "Common/CommonTypes.h"

namespace Core
{
class CPUThreadGuard;
class System;
}  // namespace Core

namespace DrawCode
{
class DrawFunctions;
class CallRecord;

// The names of the hooks in HLE.cpp.
inline constexpr char SKIP_HOOK[] = "DrawCodeSkip";
inline constexpr char FRAME_END_HOOK[] = "DrawCodeFrameEnd";
void OnSkipHook(const Core::CPUThreadGuard& guard);
void OnFrameEndHook(const Core::CPUThreadGuard& guard);

enum class State : u32
{
  Nothing,
  Recording,  // the game stands still for some seconds
  Skipping,
  NothingFound,
  Failed,
};

class Skipper
{
public:
  explicit Skipper(Core::System& system);

  // Any thread can ask for Learn().
  static void Request() { s_is_requested.store(true, std::memory_order_relaxed); }
  static bool IsRequested() { return s_is_requested.load(std::memory_order_relaxed); }
  static State GetState() { return s_state.load(std::memory_order_relaxed); }
  // How much of the game's code can be skipped.
  static float GetPercent() { return s_percent.load(std::memory_order_relaxed); }

  // The CPU thread calls this between two timing slices. Afterwards, all code has to be compiled
  // again.
  void Learn();

  // Whether there's one of the functions, and whether that's still the same code.
  bool HasFunction(u32 address) const { return m_functions.contains(address); }
  bool IsUnchanged(u32 address) const;

  // The game is about to send the last command of a frame. Returns whether it makes the next one
  // for nothing.
  bool OnFrameEnd();
  // Whether a decision still counts. The game may do something else in the meantime.
  bool IsFrameRecent() const;

private:
  using FunctionMap = std::map<u32, u32>;

  u32 GetChecksum(u32 address) const;
  void AddFunctions(const DrawFunctions& functions);
  void AddHooks();
  void RemoveHooks();
  bool ShouldSkip(u64 now, u64 frame_time, u64 spare_time) const;

  Core::System& m_system;
  // With a checksum of the first instructions of each.
  FunctionMap m_functions;
  u32 m_frame_end_function = 0;
  u64 m_last_frame_end = 0;  // in ticks
  u64 m_last_time_us = 0;
  u64 m_last_spare_us = 0;
  u64 m_last_drawn_us = 0;
  // Since the last one that was drawn.
  int m_num_skipped = 0;
  u64 m_num_bad_accesses = 0;

  static std::atomic<bool> s_is_requested;
  static std::atomic<State> s_state;
  static std::atomic<float> s_percent;
};

// Writes everything that was recorded to the log, to find out more on a PC.
void LogRecord(const CallRecord& record);
}  // namespace DrawCode
