// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// For the JIT's profile: which of the game's functions the time goes to, together with everything
// that they call. A sample follows the return addresses on the program's stack.

#pragma once

#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"

class CallTree
{
public:
  // Returns a word of the program's memory, or nothing if there's no RAM at the address.
  using ReadFunction = std::function<std::optional<u32>(u32 address)>;

  explicit CallTree(ReadFunction read);

  void Clear();
  // The program is at `pc` now. `time` is what the sample counts for.
  void AddSample(u32 pc, u32 lr, u32 sp, u32 time);

  // All calls that take a part of the time worth mentioning, one per line: how deep it is, the
  // address of the call and of the function, and how much time goes to the function in percent,
  // with and without what it calls itself.
  std::string Describe() const;

  struct Function
  {
    u32 address;
    u32 instructions;
    float percent;
  };
  // The functions that take the most time (with what they call) of those that this hasn't returned
  // before.
  std::vector<Function> TakeBusyFunctions();

private:
  struct Call
  {
    u32 return_address;
    u32 function;
    bool operator==(const Call&) const = default;
  };
  struct Node
  {
    Call call;
    u32 time = 0;  // without the calls below
    u16 parent = 0;
    u16 first_child = 0;
    u16 next_sibling = 0;
  };
  // What the code in front of an address says about the function that it's in.
  struct Start
  {
    u32 address;
    bool has_stack_frame;
    bool saves_return_address;
  };

  Start FindStart(u32 address) const;
  u32 CountInstructions(u32 function) const;
  // The call that returns to `return_address`, from a function that `address` is in.
  std::optional<Call> FindCall(u32 return_address, u32 address) const;
  u16 FindNode(u16 parent, const Call& call);
  // For all nodes, together with those below.
  std::vector<u64> SumUpTimes() const;

  ReadFunction m_read;
  std::vector<Node> m_nodes;  // the first is what everything else is called from
  std::unordered_set<u32> m_returned_functions;
};
