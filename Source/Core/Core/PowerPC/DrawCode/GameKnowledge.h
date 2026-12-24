// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What the recordings of a game (see FrameRecorder.h) have shown about its functions so far, and
// which calls the game can do without while it makes a frame that nobody will see.
//
// Only calls that a recording has seen are skipped: the same function may have been called from
// somewhere else for its result. Games also load parts of their code while they run, so there can
// be something else in the same place later. That's why addresses come with a checksum of the code.
//
// Some calls prepare something that others use, such as the list of the models to draw. If the
// first ones are skipped, the others have to be skipped as well, or they might go through a list
// whose models don't exist any more. No recording sees everything that a game does, so functions
// that go through such things don't run either while those are missing, whoever calls them.

#pragma once

#include <array>
#include <optional>
#include <span>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/DrawCode/CallRecord.h"

namespace PowerPC
{
class MMU;
}

namespace DrawCode
{
class DrawFunctions;

enum class CallKind : u8
{
  // It can be skipped if nobody will see the picture of the frame that it's made in, the one after
  // that, or either of them.
  ThisPicture,
  NextPicture,
  BothPictures,
  // The same for a call that has prepared something, or that uses what others have prepared.
  PreparedThisPicture,
  PreparedNextPicture,
  PreparedBothPictures,
  // The game needs it unless the call is skipped that it's a part of. It has never done anything
  // that matters outside of drawing code.
  Harmless,
  // It has to run, or nobody knows what it does.
  Other,
};
constexpr bool CanBeSkipped(CallKind kind)
{
  return kind < CallKind::Harmless;
}

// Where the program needs a check whether something is to be skipped.
struct Check
{
  u32 address = 0;
  CallKind kind = CallKind::Other;

  auto operator<=>(const Check&) const = default;
};

class GameKnowledge
{
public:
  explicit GameKnowledge(PowerPC::MMU& mmu) : m_mmu(mmu) {}

  // From a recording that has just ended. The last function is the one that ends each frame.
  void Add(const CallRecord::Recording& recording, const DrawFunctions& functions,
           u32 frame_end_function);
  void Clear();
  bool IsEmpty() const { return m_functions.empty(); }
  size_t GetNumFunctions() const { return m_functions.size(); }
  size_t GetNumCalls() const { return m_calls.size(); }

  // To keep it for the next time. Load() returns false if this isn't what Save() has returned.
  std::vector<u8> Save() const;
  bool Load(std::span<const u8> data);

  // 0 if it isn't there at the moment.
  u32 GetFrameEndFunction() const;
  // Whether such a call has ever drawn something.
  bool HasDrawn(u32 return_address, u32 function) const;
  CallKind GetCallKind(u32 return_address, u32 function) const;
  // For a function that goes through something that calls of this kind have prepared. If such calls
  // are skipped, it must not run.
  std::optional<CallKind> GetFunctionCheck(u32 function) const;

  // For all the `bl` instructions that may be skipped, by their return addresses, and for all
  // functions like that. The code that has been seen there isn't always there.
  std::vector<Check> GetCallChecks() const;
  std::vector<Check> GetFunctionChecks() const;
  // Whether there are calls that prepare something and can be skipped, or could until there was a
  // doubt about these.
  bool HasPreparations() const;
  // Whether there's anything that depends on the picture after the current one.
  bool HasCallsForNextPicture() const;

  // A function with calls through pointers may call one that no recording has seen. Then it isn't
  // known any more what the function does.
  //
  // This finds the function that was called from the instruction before return_address, and that
  // the other address is in, if there are calls of it that can be skipped.
  std::optional<u32> FindSkippableFunction(u32 return_address, u32 address) const;
  // From now on, they can't, until a recording has seen them again.
  void DoubtFunction(u32 function);
  // Something needs what others prepare, so all of those have to run until the next recording.
  void DoubtPreparations() { m_doubts_preparations = true; }

private:
  // The number of recordings that count. Something that a function has done in one of them may
  // happen again, but it may also have been in another part of the game.
  static constexpr u32 HISTORY = 4;
  // If there are more, it starts over.
  static constexpr size_t MAX_OLD_FUNCTIONS = 4 * 1024;
  static constexpr size_t MAX_OLD_CALLS = 12 * 1024;

  struct Function
  {
    u32 address = 0;
    u32 checksum = 0;
    // One bit for each of the last recordings that have seen it, with the last one in bit 0:
    // whether it has done something that matters outside of drawing code.
    u8 was_harmful : HISTORY = 0;
    // Whose pictures its calls are for (see DrawFunctions.h), if all of them were skipped.
    u8 pictures : 2 = 0;
    // See DrawFunctions::Function.
    bool needs_preparations : 1 = false;
    bool has_result : 1 = false;
    // Not all of its calls can be skipped.
    bool runs_elsewhere = false;
    u16 unused = 0;
  };
  struct Call
  {
    u32 return_address = 0;
    u32 function = 0;
    // Of the code in both places.
    u32 checksum = 0;
    // One bit for each of the last recordings, like above: whether it had to run.
    u8 was_needed : HISTORY = 0;
    u8 pictures : 2 = 0;
    // Whether a recording has found that it can be skipped, and whether the last one has.
    bool is_skippable : 1 = false;
    bool is_confirmed : 1 = false;
    // See DrawFunctions::Group.
    bool prepares : 1 = false;
    bool needs_preparations : 1 = false;
    bool has_drawn : 1 = false;
    bool through_pointer : 1 = false;
    // It has been a part of a call that can be skipped.
    bool is_part : 1 = false;
    bool is_in_doubt : 1 = false;
    u8 unused1 : 2 = 0;
    u16 unused2 = 0;
  };
  // Where the function is that ends a frame.
  struct FrameEnd
  {
    u32 address = 0;
    u32 checksum = 0;
  };

  // Of some lines of the instruction cache, from the one with this address.
  u32 GetChecksum(u32 address, u32 num_lines) const;
  u32 GetFunctionChecksum(u32 address) const { return GetChecksum(address, 2); }
  u32 GetCallChecksum(u32 return_address, u32 function) const;
  // The code is the same as it was.
  bool IsUnchanged(const Function& function) const;
  bool IsUnchanged(const Call& call) const;

  // These return nullptr if there's none, or if there's something else now.
  Function* FindFunction(u32 address);
  const Function* FindFunction(u32 address) const;
  Call* FindCall(u32 return_address, u32 function);
  const Call* FindCall(u32 return_address, u32 function) const;

  void AddFunctions(const DrawFunctions& functions);
  void AddCalls(const CallRecord::Recording& recording, const DrawFunctions& functions);

  bool CanBeSkipped(const Call& call) const;
  bool HasCheck(const Function& function) const;
  CallKind GetKind(u32 pictures, bool is_prepared) const;

  PowerPC::MMU& m_mmu;
  // Sorted by their addresses. There can be several with the same ones.
  std::vector<Function> m_functions;
  std::vector<Call> m_calls;
  FrameEnd m_frame_end;
  bool m_doubts_preparations = false;
};
}  // namespace DrawCode
