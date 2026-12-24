// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Finds the calls that a game can do without while it makes a frame that nobody will see. A
// CallRecord knows what the functions have done in a few frames.
//
// Whatever has an effect on more than memory and the picture has to run, such as a call that waits
// for something, or one that writes to a hardware register. So do all calls whose results it uses,
// those whose results they use, and so on. Functions can also leave something behind for the next
// frame. If it decides what they leave behind then, such as the position in an animation, that
// matters, too. All other calls only have an influence on the picture.
//
// Among these, the ones that draw can be skipped. Others only prepare what will be drawn, such as
// the positions of all parts of a model. They can be skipped as well if everyone who uses their
// results is skipped, too. But a call like that may just have had nothing better to do in these few
// frames, so there are some more conditions for it. Some games prepare a picture before they end
// the frame with the last one, so it also matters which picture it's for.
//
// Either all calls from the same place to the same function are skipped, or none of them. A
// function that's needed in one place may not be needed in another.

#pragma once

#include <array>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/DrawCode/CallRecord.h"

namespace DrawCode
{
class DrawFunctions
{
public:
  // For masks of pictures: the one of the frame that a call is made in, and the one after that.
  static constexpr u8 THIS_PICTURE = 1 << 0;
  static constexpr u8 NEXT_PICTURE = 1 << 1;

  struct Function
  {
    u32 address = 0;
    // None of its calls has had an influence on more than the picture.
    bool is_harmless = true;
    // All of them can be skipped, or are a part of others that can be skipped.
    bool is_always_skipped = true;
    // It goes through something that others have prepared, such as a list. If those have been
    // skipped, it might get lost there. (Old numbers wouldn't do any harm.)
    bool needs_preparations = false;
    // It has left something for its caller in a register or a local variable.
    bool has_result = false;
    // Whose pictures they are for, if all of them are skipped.
    u8 pictures = 0;
  };

  enum class Verdict : u8
  {
    Skippable,
    // There isn't much to win, or it isn't clear what it's good for.
    Unimportant,
    // Something would be missing.
    Needed,
  };

  // All calls from the same places to the same function.
  struct Group
  {
    u32 function = 0;  // the address
    u32 calls = 0;
    // Of all calls, together with those of the functions that they call.
    u64 instructions = 0;
    // Bit n is set if there were calls in frame n.
    u8 frames = 0;
    // The same for calls that have drawn something.
    u8 drawn_frames = 0;
    // A mask of those that they are for.
    u8 pictures = 0;
    bool draws = false;
    bool sends_commands = false;
    // At least one of them isn't a part of another one that can be skipped.
    bool is_outermost = false;
    // It uses something that others have prepared.
    bool needs_preparations = false;
    // It hardly matters whether they are skipped.
    bool is_small = false;
    Verdict verdict = Verdict::Skippable;

    // Whether it's only about something that others draw.
    bool Prepares() const { return !draws && !sends_commands; }
  };

  // What is known about a call doesn't have to be from this recording.
  using HasDrawn = std::function<bool(u32 return_address, u32 function)>;

  // The recording has to exist as long as this does. If there's any doubt about the game, it's
  // better not to skip preparations. A call doesn't always draw something: has_drawn says whether
  // it has done so before.
  DrawFunctions(const CallRecord::Recording& recording, bool skips_preparations,
                const HasDrawn& has_drawn);

  // All that have run in these frames.
  const std::vector<Function>& GetFunctions() const { return m_functions; }
  const std::vector<Group>& GetGroups() const { return m_groups; }
  // The group that a path of the CallRecord is in, if any.
  static constexpr u16 NO_GROUP = 0xFFFF;
  u16 GetGroup(u16 path) const { return m_states[path].group; }
  // Whether the path is a call that can be skipped, or a part of one.
  bool IsSkipped(u16 path) const { return m_states[path].outermost_skipped != CallRecord::NO_PATH; }

  // How much of the game's instructions the calls take that can be skipped.
  struct Percentages
  {
    float drawing = 0;
    // For each mask of pictures.
    std::array<float, 4> preparing{};

    float GetPreparing() const;
    float GetTotal() const { return drawing + GetPreparing(); }
  };
  Percentages GetPercentages() const;
  // For the log: which functions take at least this much of the time, which of them can be skipped,
  // and why the others can't.
  std::string Describe(float min_percent) const;

private:
  using Path = CallRecord::Path;
  using Use = CallRecord::Use;

  // Why something has to run.
  enum class Reason : u8
  {
    None,
    Use,           // someone needs what it leaves behind
    State,         // it decides about itself in the next frame
    SideEffect,    // it does something else than writing to memory
    NoEnd,         // it goes on in the next frame
    Seldom,        // it isn't called in every frame
    LaterPicture,  // it's for a frame that nothing is known about yet
    NoDraw,        // it sends commands, but it doesn't draw something in every frame
    OtherCalls,    // others from the same place do something that matters
    NoPurpose,     // nobody uses what it leaves behind
    TooSmall,
  };
  struct Cause
  {
    Reason reason = Reason::None;
    // Of the use, or of the path with the side effect.
    u32 index = 0;
  };

  // What is known about each path of the CallRecord.
  struct PathState
  {
    // With those of all calls below it. 0 if it was only called before the first frame.
    u32 instructions = 0;
    u16 function = 0;
    u16 group = NO_GROUP;
    // Paths with the same number depend on each other.
    u16 cycle = 0;
    // The outermost call that can be skipped and that it's a part of, if any. It can also be that
    // call itself.
    u16 outermost_skipped = CallRecord::NO_PATH;
    // It has an influence on more than the picture.
    bool matters = false;
    Cause cause;  // if it matters
  };

  void FindFunctions();
  // Finds the paths that have an influence on each other, in both directions.
  void FindCycles();
  void FindWhatMatters();
  void FindGroups(const HasDrawn& has_drawn);

  // Decides about the groups.
  void FindSkippableGroups(bool skips_preparations);
  void ExcludeSpecialGroups();
  // Those that are needed by calls that aren't skipped.
  void ExcludeProviders();
  // Finds out what the groups are for.
  void FindPictures(bool skips_preparations);
  // Those that don't look like what they should be. Returns whether there were any.
  bool ExcludeDoubtfulGroups();
  // Those that aren't worth it. Returns whether there were any.
  bool ExcludeSmallGroups();
  void Exclude(u16 group, Verdict verdict, const Cause& cause);

  void FindSkippedPaths();
  void FindUsersOfPreparations();
  void DescribeFunctions();

  // Calls action(path) for `path` and its callers, up to the one that `other` is a part of as well.
  template <typename Action>
  void ForEachCaller(u16 path, u16 other, Action action) const;
  bool IsSkippable(u16 path) const
  {
    const u16 group = m_states[path].group;
    return group != NO_GROUP && m_groups[group].verdict == Verdict::Skippable;
  }
  // The last one of these that can be skipped, or NO_PATH.
  u16 FindOutermostSkippable(u16 path, u16 other) const;
  bool IsSmall(const Group& group) const;

  float ToPercent(u64 instructions) const;
  std::string DescribeCause(const Cause& cause) const;

  CallRecord::Recording m_recording;
  std::span<const Path> m_paths;
  std::span<const Use> m_uses;
  std::vector<PathState> m_states;
  std::vector<Function> m_functions;
  std::vector<Group> m_groups;
  std::vector<Cause> m_group_causes;  // for those that can't be skipped
  // Those with others from the same place that do something that matters.
  std::vector<bool> m_has_other_calls;
  // Those of something that a call has left behind that can still be skipped.
  std::vector<u32> m_relevant_uses;
  u64 m_instructions = 0;
};
}  // namespace DrawCode
