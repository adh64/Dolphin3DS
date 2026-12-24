// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Leaves out a game's drawing code for frames that nobody will see.
//
// When a game runs too slowly, not all of its frames are drawn. But the game itself doesn't know,
// and a large part of its code only prepares commands for the GPU. So this has a look at what the
// game's functions do in a few frames (see FrameRecorder.h and DrawFunctions.h). From then on, the
// JIT leaves out the calls of functions that only draw, while the game makes a frame that isn't
// shown (see JitArm11_DrawCode.cpp).
//
// The decision about a frame is made here, in the function that sends the last command of the
// frame before. The video thread learns about it from a command of its own in between. Some games
// prepare the next picture before that. Then the decision has to come one frame earlier.
//
// What has been prepared for a picture has to fit what draws it. So as long as something is
// skipped, nothing changes about which calls that concerns.
//
// Each part of a game has drawing code of its own. When the frames that aren't shown take too long
// after all, this has another look. What it knows about a game is kept in a file.

#pragma once

#include <atomic>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/DrawCode/CallRecord.h"
#include "Core/PowerPC/DrawCode/GameKnowledge.h"

namespace Core
{
class CPUThreadGuard;
class System;
}  // namespace Core

namespace DrawCode
{
class DrawFunctions;

// The name of the hook in HLE.cpp.
inline constexpr char FRAME_END_HOOK[] = "DrawCodeFrameEnd";
void OnFrameEndHook(const Core::CPUThreadGuard& guard);

enum class State : u32
{
  Off,
  Recording,  // the game stands still for a moment
  On,
  NothingFound,  // it's on, but nothing can be skipped in this part of the game
  Failed,        // off, because the game doesn't work any more
};

class Skipper
{
public:
  explicit Skipper(Core::System& system);
  ~Skipper();

  // --- For other threads ---

  // Where to keep what is known about the game, and whether this is on. It has to be set before the
  // game starts. If it's empty, nothing is kept.
  static void SetFile(std::string path) { s_file = std::move(path); }
  // Switches it on or off.
  static void Toggle() { s_is_toggled.store(true, std::memory_order_relaxed); }
  static State GetState() { return s_state.load(std::memory_order_relaxed); }
  // How much less there is to do for the game in the frames in which something is skipped.
  static float GetPercent() { return s_percent.load(std::memory_order_relaxed); }
  // Whether the game that is about to be stopped was frozen. If so, this skips less the next time.
  static void SetFrozen(bool is_frozen) { s_is_frozen.store(is_frozen, std::memory_order_relaxed); }

  // --- For the CPU thread, between two timing slices ---

  bool NeedsUpdate() const;
  // Returns whether the calls and functions below may have changed. If so, the blocks with them
  // have been invalidated.
  bool Update();
  void OnNewBlock() { ++m_new_blocks; }

  // --- For the CPU thread at any time ---

  bool IsOn() const { return m_is_on; }
  CallKind GetCallKind(u32 return_address, u32 function) const
  {
    return m_is_on ? m_knowledge.GetCallKind(return_address, function) : CallKind::Other;
  }
  // See GameKnowledge.
  std::optional<CallKind> GetFunctionCheck(u32 function) const;
  // Whether there may be such a function that begins at one of these addresses.
  bool HasFunctionCheck(u32 address, u32 size) const;

  // While this address was a part of the function that has been called from return_address, there
  // was a call of something that isn't harmless. Returns whether that matters.
  bool DoubtFunction(u32 return_address, u32 address, u32 called_function);
  // The function couldn't run because of its check, but the call isn't one of those that are known.
  void OnUnknownCall(u32 function);

  // The game is about to send the last command of a frame.
  void OnFrameEnd();
  // Bit n is set if calls of the CallKind n are skipped now. That's only up to date after the end
  // of a frame, and between two timing slices.
  u32 GetSkippedKinds();

private:
  // How long the game was busy, in ticks.
  struct FrameTimes
  {
    u64 ticks = 0;
    u32 frames = 0;

    float GetAverage() const { return static_cast<float>(ticks) / frames; }
  };

  // Nothing has been skipped that the game could still miss.
  bool IsQuiet() const { return !m_is_hidden && !m_is_next_hidden; }
  // Whether there's something that has to wait for that.
  bool WantsToChange() const;
  // Returns whether there were any.
  bool ApplyDoubts();
  // Comes after all changes.
  void InvalidateChecks();
  void Fail();
  // Returns false if that's nothing new.
  bool StopSkippingPreparations();
  void TurnOff(State state);
  // Follows the game when it loads another program.
  void UpdateHook();

  void Learn(const std::string& reason);
  void LogResult(const CallRecord::Recording& recording, const DrawFunctions& functions);
  void StartToMeasure();
  void MeasureFrames();
  // Returns an empty string if it isn't time for that.
  std::string FindReasonToLearn() const;

  // Returns whether it's on now.
  bool Load();
  void Save() const;

  // What the last frame has taken.
  struct FrameTime
  {
    u64 now_us;
    u64 frame_us;
    u64 spare_us;
  };
  // Whether to hide a frame after this many others that are hidden, and `distance` frames from now.
  bool ShouldHide(const FrameTime& time, u32 num_hidden, u32 distance) const;
  void CountFrameTicks();

  Core::System& m_system;
  GameKnowledge m_knowledge;
  bool m_is_on = false;
  // It has failed once, or the game was frozen, so it only skips what draws something.
  bool m_is_careful = false;

  // What has to change as soon as it's quiet.
  bool m_has_failed = false;
  bool m_has_unknown_calls = false;
  std::vector<u32> m_doubted_functions;
  std::string m_reason_to_learn;

  // What blocks may have been compiled for.
  std::vector<Check> m_call_checks;
  std::vector<Check> m_function_checks;
  // The function with the hook, or 0.
  u32 m_frame_end_function = 0;
  u64 m_next_check = 0;  // in ticks

  // --- The frames ---

  // Nobody will see the frame that the game makes now, or the one after it.
  bool m_is_hidden = false;
  bool m_is_next_hidden = false;
  // The game prepares the next picture before the end of a frame.
  bool m_plans_ahead = false;
  // In a row, up to the last end of a frame.
  u32 m_num_hidden = 0;
  u32 m_num_shown = 0;  // all of them

  u64 m_last_frame_end = 0;  // in ticks
  u64 m_last_idle_ticks = 0;
  u64 m_last_time_us = 0;
  u64 m_last_spare_us = 0;
  u64 m_last_drawn_us = 0;
  // Those that the video thread had finished by then.
  u32 m_last_frame_count = 0;
  u64 m_num_bad_accesses = 0;
  // Those in which everything has run, and the others.
  FrameTimes m_full_frames;
  FrameTimes m_reduced_frames;

  // --- When to learn ---

  static constexpr u64 MIN_DISTANCE_MS = 15'000;
  u32 m_num_learned = 0;
  u64 m_last_learned_ms = 0;
  // Gets longer each time that it doesn't help.
  u64 m_distance_ms = MIN_DISTANCE_MS;
  // Since the last time.
  u32 m_new_blocks = 0;
  bool m_has_measured = false;
  // How long the frames take in which something is skipped, compared to the others: in the last
  // seconds, before the last time, and right after it. Before the first time, that's as good as it
  // usually gets.
  float m_ratio = 1;
  float m_ratio_before = 1;
  float m_ratio_after = 0.3f;

  u32 m_num_doubts = 0;

  static std::string s_file;
  static std::atomic<bool> s_is_toggled;
  static std::atomic<State> s_state;
  static std::atomic<float> s_percent;
  static std::atomic<bool> s_is_frozen;
};

// Writes everything that was recorded to the log, to find out more on a PC.
void LogRecording(const CallRecord::Recording& recording);
}  // namespace DrawCode
