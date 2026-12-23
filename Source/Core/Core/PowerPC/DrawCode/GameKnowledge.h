// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What the recordings of a game (see FrameRecorder.h) have shown about its functions so far, and
// which calls the game can do without while it makes a frame that nobody will see.
//
// Only calls that a recording has seen are skipped: the same function may have been called from
// somewhere else for its result. Games also load parts of their code while they run, so there can
// be something else in the same place later. That's why addresses come with a checksum of the code.

#pragma once

#include <optional>
#include <span>
#include <vector>

#include "Common/CommonTypes.h"

namespace PowerPC
{
class MMU;
}

namespace DrawCode
{
class CallRecord;
class DrawFunctions;

enum class CallKind : u8
{
  Skippable,
  // The game needs it unless the call is skipped that it's a part of. It has never done anything
  // that matters outside of drawing code.
  Harmless,
  // It has to run, or nobody knows what it does.
  Other,
};

class GameKnowledge
{
public:
  explicit GameKnowledge(PowerPC::MMU& mmu) : m_mmu(mmu) {}

  // From a recording that has just ended. The last function is the one that ends each frame.
  void Add(const CallRecord& record, const DrawFunctions& functions, u32 frame_end_function);
  void Clear();
  bool IsEmpty() const { return m_functions.empty(); }
  size_t GetNumFunctions() const { return m_functions.size(); }
  size_t GetNumCalls() const { return m_calls.size(); }

  // To keep it for the next time. Load() returns false if this isn't what Save() has returned.
  std::vector<u8> Save() const;
  bool Load(std::span<const u8> data);

  // 0 if it isn't there at the moment.
  u32 GetFrameEndFunction() const;
  // Whether the function has ever drawn something.
  bool HasDrawn(u32 function) const;
  CallKind GetCallKind(u32 return_address, u32 function) const;
  // The return addresses of `bl` instructions that may be Skippable. The code that has been seen
  // there isn't always there.
  std::vector<u32> GetSkippableCalls() const;

  // A function with calls through pointers may call one that no recording has seen. Then it isn't
  // known any more what the function does.
  //
  // For the function that was called from the instruction before return_address, and that this
  // address is in: if it could be skipped so far, it can't until a recording has seen it again, and
  // this returns where it is.
  std::optional<u32> DoubtFunction(u32 return_address, u32 address);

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
    // Of a call, with those of the functions that it calls.
    u16 instructions = 0;
    // One bit for each of the last recordings that have seen it, with the last one in bit 0:
    // whether it had to run, and whether it has done something that matters outside of drawing
    // code.
    u8 was_needed : HISTORY = 0;
    u8 was_harmful : HISTORY = 0;
    bool has_drawn = false;
    bool is_in_doubt = false;

    bool CanBeSkipped() const;
  };
  struct Call
  {
    u32 return_address = 0;
    u32 function = 0;
    // Of the code in both places.
    u32 checksum = 0;
    bool through_pointer = false;
    // It has been a part of a call that can be skipped.
    bool is_part = false;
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
  u32 GetCallChecksum(u32 return_address, u32 function_checksum) const;
  // The code is the same as it was.
  bool IsUnchanged(const Function& function) const;
  bool IsUnchanged(const Call& call) const;

  // These return nullptr if there's none, or if there's something else now.
  Function* FindFunction(u32 address);
  const Function* FindFunction(u32 address) const;
  Call* FindCall(u32 return_address, u32 function);
  const Call* FindCall(u32 return_address, u32 function) const;

  PowerPC::MMU& m_mmu;
  // Sorted by their addresses. There can be several with the same ones.
  std::vector<Function> m_functions;
  std::vector<Call> m_calls;
  FrameEnd m_frame_end;
};
}  // namespace DrawCode
