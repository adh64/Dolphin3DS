// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Finds the functions of a game that do nothing but draw, so that they can be skipped for frames
// that nobody will see. A CallRecord knows what the functions have done in a few frames.
//
// Such a function sends graphics commands, and what it leaves behind is only used by calls that do
// nothing but draw, too. At first, all calls that draw are thought to be like that. Then those go
// whose results are used by something else, until there are no more of them.
//
// Functions that draw can also leave something behind for the next frame. If it decides what they
// leave behind then, such as the position in an animation, they have to run in every frame.
// Otherwise it's only a part of the next picture, and it doesn't matter much how old it is.
//
// Every function that is found can be skipped without the others. So they can come from different
// parts of a game, and some of them may turn out later to do more than that.

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/DrawCode/CallRecord.h"

namespace DrawCode
{
class DrawFunctions
{
public:
  struct Function
  {
    u32 address = 0;
    u32 calls = 0;
    // Of all calls, together with those of the functions that they call.
    u64 instructions = 0;
    bool draws = false;
    // Something would be missing if it was skipped, even if only for the function that calls it.
    bool is_needed = false;
    // It hasn't done anything that matters outside of drawing code.
    bool is_harmless = true;

    bool CanBeSkipped() const { return draws && !is_needed; }
  };

  // From a CallRecord. Both have to exist as long as this does. A function doesn't always draw
  // something: has_drawn says whether it has done so before.
  DrawFunctions(const std::vector<CallRecord::Path>& paths,
                const std::vector<CallRecord::Use>& uses,
                const std::function<bool(u32 address)>& has_drawn);

  // All that have run in these frames.
  const std::vector<Function>& Get() const { return m_functions; }
  // How much of the game's instructions the calls take that can be skipped, or those of one
  // function that aren't a part of another one's.
  float GetPercent(std::optional<u32> address = {}) const;

  // The function of a path of the CallRecord, or nullptr if that hasn't run in these frames.
  const Function* GetFunction(u16 path) const
  {
    return m_states[path].instructions != 0 ? &m_functions[m_states[path].function] : nullptr;
  }
  // Whether the path is a call that can be skipped, or a part of one.
  bool IsSkipped(u16 path) const { return m_states[path].is_skipped; }

  // For the log: which functions take at least this much of the time, which of them can be skipped,
  // and why the others can't.
  std::string Describe(float min_percent) const;

private:
  static constexpr u32 NO_USE = 0xFFFFFFFF;

  // What is known about each path of the CallRecord.
  struct PathState
  {
    // With those of all calls below it.
    u32 instructions = 0;
    // The use that it has to run for.
    u32 needed_for = NO_USE;
    u16 function = 0;
    // Paths with the same number depend on each other.
    u16 cycle = 0;
    // One of the calls below it has an effect that isn't about memory.
    bool has_side_effect = false;
    // It decides about itself in the next frame.
    bool has_state = false;
    // Nobody but harmless paths uses what it leaves behind.
    bool only_draws = false;
    // It's one of these, or a part of one, so it doesn't matter what it uses.
    bool is_harmless = false;
    // It's a part of a call that can be skipped.
    bool is_skipped = false;
  };

  void FindFunctions(const std::function<bool(u32 address)>& has_drawn);
  // Finds the paths that have an influence on each other, in both directions.
  void FindCycles();
  void FollowUses();
  // Calls action(path) for `from` and its callers, up to the one that `to` is a part of as well.
  template <typename Action>
  void ForEachCaller(u16 from, u16 to, Action action);
  // Whether the path can't be skipped, unless the other one is skipped as well.
  bool RunsWith(u16 path, u16 other);
  // The one that has to run for a use. If two calls have written the same, either of them will do.
  u16 FindNeededCall(const CallRecord::Use& use);
  // All of these have to run because of a use.
  void Keep(u16 from, u16 to, u32 use);
  bool IsNeeded(u16 path) const;
  void FindSkippedPaths();

  float ToPercent(u64 instructions) const;
  std::string DescribeReason(u16 path) const;

  const std::vector<CallRecord::Path>& m_paths;
  const std::vector<CallRecord::Use>& m_uses;
  std::vector<PathState> m_states;
  std::vector<Function> m_functions;
  u64 m_instructions = 0;
};
}  // namespace DrawCode
