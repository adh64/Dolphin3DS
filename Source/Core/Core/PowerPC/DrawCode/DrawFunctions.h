// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Finds the functions of a game that do nothing but draw, so that they can be skipped for frames
// that nobody will see. A CallRecord knows what the functions have done in a few frames.
//
// Such a function sends graphics commands, and nobody uses what it leaves behind apart from other
// functions like it. At first, all functions that draw are thought to be like that. Then those
// go whose results are used by something that isn't skipped, until there are no more of them.

#pragma once

#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/DrawCode/CallRecord.h"

namespace DrawCode
{
class DrawFunctions
{
public:
  // From a CallRecord. Both have to exist as long as this does.
  DrawFunctions(const std::vector<CallRecord::Path>& paths,
                const std::vector<CallRecord::Use>& uses);

  struct Function
  {
    u32 address = 0;
    // How much of the game's instructions it runs, together with the functions that it calls.
    float percent = 0;
  };
  // The ones that are worth skipping, without those that are only called by others here. The first
  // one takes the most time.
  std::vector<Function> Get() const;
  // How much all of them take together.
  float GetPercent() const;
  // Whether the game has called the function at all.
  bool HasSeen(u32 address) const;

  // For the log: which functions take at least this much of the time, which of them can be skipped,
  // and why the others can't.
  std::string Describe(float min_percent) const;

private:
  static constexpr u32 NOT_KEPT = 0xFFFFFFFF;
  static constexpr u32 KEPT_FOR_SIDE_EFFECT = 0xFFFFFFFE;

  // All paths to a function together.
  struct FunctionState
  {
    u32 address = 0;
    // The use that needs it to run, or one of the constants above.
    u32 kept_for = NOT_KEPT;
    // A path with the side effect, if it has one.
    u16 side_effect_path = CallRecord::NO_PATH;
    bool draws = false;
    bool is_skipped = false;
  };

  void FindCandidates();
  void KeepWhatIsUsed();
  void UpdateSkippedPaths();
  void Keep(u16 path, u32 use);
  // Something else than drawing uses what these calls leave behind.
  void SpreadUse(const CallRecord::Use& use);
  bool IsOutermost(u16 path) const;
  float ToPercent(u64 instructions) const;
  std::string DescribeReason(const FunctionState& function) const;

  const std::vector<CallRecord::Path>& m_paths;
  const std::vector<CallRecord::Use>& m_uses;

  std::vector<FunctionState> m_functions;
  // For each path: the function, the instructions with those of all calls below it, whether one
  // of these has a side effect, whether it's part of a call that is skipped, and whether it
  // sends graphics commands and has no other effect on the game.
  struct PathState
  {
    u32 instructions = 0;
    u16 function = 0;
    bool has_side_effect = false;
    bool is_skipped = false;
    bool only_draws = false;
  };
  std::vector<PathState> m_states;
  u64 m_instructions = 0;
};
}  // namespace DrawCode
