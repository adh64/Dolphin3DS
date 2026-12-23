// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitArm11/CallTree.h"

#include <algorithm>
#include <functional>
#include <iterator>
#include <map>

#include <fmt/format.h>

#include "Core/PowerPC/Gekko.h"

namespace
{
constexpr size_t MAX_DEPTH = 48;
constexpr size_t MAX_NODES = 2048;
// That are looked through for the start or the end of a function.
constexpr u32 MAX_BYTES_BACK = 0x1000;
constexpr u32 MAX_FUNCTION_SIZE = 0x4000;
constexpr float MIN_PERCENT = 0.4f;
constexpr float MIN_FUNCTION_PERCENT = 1.0f;
constexpr size_t MAX_FUNCTIONS = 64;
constexpr u32 MAX_LISTED_INSTRUCTIONS = 512;

constexpr u32 BLR = 0x4E800020;
constexpr u32 RFI = 0x4C000064;

bool IsStackFrameSetup(u32 instruction)
{
  constexpr u32 STWU_R1_R1 = 0x94210000;
  constexpr u32 STWUX_R1_R1 = 0x7C21016E;
  return (instruction & 0xFFFF0000) == STWU_R1_R1 || (instruction & 0xFFFF07FE) == STWUX_R1_R1;
}

bool IsMoveFromLR(u32 instruction)
{
  constexpr u32 MFLR = 0x7C0802A6;
  return (instruction & 0xFC1FFFFF) == MFLR;
}

u32 BranchTarget(u32 address, UGeckoInstruction inst)
{
  const s32 offset = inst.OPCD == 18 ? SignExt26(inst.LI << 2) : SignExt16(inst.BD << 2);
  return inst.AA ? offset : address + offset;
}
}  // namespace

CallTree::CallTree(ReadFunction read) : m_read(std::move(read))
{
  Clear();
}

void CallTree::Clear()
{
  m_nodes.assign(1, {});
}

CallTree::Start CallTree::FindStart(u32 address) const
{
  Start start{address, false, false};
  while (address - start.address < MAX_BYTES_BACK)
  {
    const std::optional<u32> instruction = m_read(start.address - sizeof(u32));
    if (!instruction || *instruction == BLR || *instruction == RFI || *instruction == 0)
      break;
    start.address -= sizeof(u32);
    start.has_stack_frame |= IsStackFrameSetup(*instruction);
    start.saves_return_address |= IsMoveFromLR(*instruction);
  }
  return start;
}

u32 CallTree::CountInstructions(u32 function) const
{
  u32 last_target = function;
  for (u32 address = function; address - function < MAX_FUNCTION_SIZE; address += sizeof(u32))
  {
    const std::optional<u32> instruction = m_read(address);
    if (!instruction)
      return (address - function) / sizeof(u32);
    const UGeckoInstruction inst(*instruction);
    const bool is_jump = inst.OPCD == 18 && !inst.LK;
    if (inst.OPCD == 16 || is_jump)
    {
      const u32 target = BranchTarget(address, inst);
      if (target - function < MAX_FUNCTION_SIZE)
        last_target = std::max(last_target, target);
    }
    if ((is_jump || *instruction == BLR || *instruction == RFI) && address >= last_target)
      return (address - function) / sizeof(u32) + 1;
  }
  return MAX_FUNCTION_SIZE / sizeof(u32);
}

std::optional<CallTree::Call> CallTree::FindCall(u32 return_address, u32 address) const
{
  const std::optional<u32> instruction = m_read(return_address - sizeof(u32));
  if (!instruction || (return_address & 3) != 0)
    return std::nullopt;
  const UGeckoInstruction inst(*instruction);
  if (!inst.LK)
    return std::nullopt;
  if (inst.OPCD == 18)
    return Call{return_address, BranchTarget(return_address - sizeof(u32), inst)};
  // bclrl and bcctrl
  if (inst.OPCD == 19 && (inst.SUBOP10 == 16 || inst.SUBOP10 == 528))
    return Call{return_address, FindStart(address).address};
  return std::nullopt;
}

void CallTree::AddSample(u32 pc, u32 lr, u32 sp, u32 time)
{
  std::array<Call, MAX_DEPTH> calls;  // the last one first
  size_t depth = 0;
  u32 address = pc;
  u32 frame = sp;

  // Until a function has saved its return address, and if it calls nothing, that's in LR.
  if (const Start start = FindStart(pc); !start.has_stack_frame || !start.saves_return_address)
  {
    const std::optional<Call> call = FindCall(lr, pc);
    // (LR may also have something old, and the function a return instruction in its middle.)
    if (call && call->function == start.address)
    {
      calls[depth++] = *call;
      address = lr;
      if (start.has_stack_frame)
        frame = m_read(frame).value_or(0);
    }
  }
  while (depth < calls.size())
  {
    // Every stack frame starts with the address of the caller's, whose second word is where the
    // called function saves its return address.
    const std::optional<u32> caller_frame = m_read(frame);
    if (!caller_frame || *caller_frame <= frame)
      break;
    const u32 return_address = m_read(*caller_frame + sizeof(u32)).value_or(0);
    const std::optional<Call> call = FindCall(return_address, address);
    if (!call)
      break;
    calls[depth++] = *call;
    address = return_address;
    frame = *caller_frame;
  }

  u16 node = 0;
  while (depth != 0)
    node = FindNode(node, calls[--depth]);
  m_nodes[node].time += time;
}

u16 CallTree::FindNode(u16 parent, const Call& call)
{
  for (u16 child = m_nodes[parent].first_child; child != 0; child = m_nodes[child].next_sibling)
  {
    if (m_nodes[child].call == call)
      return child;
  }
  if (m_nodes.size() >= MAX_NODES)
    return parent;
  const u16 node = static_cast<u16>(m_nodes.size());
  m_nodes.push_back({call, 0, parent, 0, m_nodes[parent].first_child});
  m_nodes[parent].first_child = node;
  return node;
}

std::vector<u64> CallTree::SumUpTimes() const
{
  std::vector<u64> times(m_nodes.size());
  // Nodes come after their parents.
  for (size_t i = m_nodes.size(); i-- > 0;)
  {
    times[i] += m_nodes[i].time;
    if (i != 0)
      times[m_nodes[i].parent] += times[i];
  }
  return times;
}

std::string CallTree::Describe() const
{
  const std::vector<u64> times = SumUpTimes();
  const float percent = 100.0f / std::max<u64>(times[0], 1);
  std::string text;
  const auto describe = [&](const auto& self, u16 parent, u32 depth) -> void {
    std::vector<u16> children;
    for (u16 child = m_nodes[parent].first_child; child != 0; child = m_nodes[child].next_sibling)
    {
      if (times[child] * percent >= MIN_PERCENT)
        children.push_back(child);
    }
    std::ranges::sort(children, std::ranges::greater{}, [&](u16 child) { return times[child]; });
    for (const u16 child : children)
    {
      const Node& node = m_nodes[child];
      fmt::format_to(std::back_inserter(text), "\n {} {:08x}>{:08x} {:.1f} {:.1f}", depth,
                     node.call.return_address - sizeof(u32), node.call.function,
                     times[child] * percent, node.time * percent);
      self(self, child, depth + 1);
    }
  };
  describe(describe, 0, 0);
  return text;
}

std::vector<CallTree::Function> CallTree::TakeBusyFunctions()
{
  const std::vector<u64> times = SumUpTimes();
  std::map<u32, u64> functions;
  for (size_t i = 1; i < m_nodes.size(); ++i)
    functions[m_nodes[i].call.function] += times[i];

  const float percent = 100.0f / std::max<u64>(times[0], 1);
  std::vector<Function> busy;
  for (const auto& [address, time] : functions)
  {
    if (time * percent >= MIN_FUNCTION_PERCENT && !m_returned_functions.contains(address))
      busy.push_back({address, 0, time * percent});
  }
  std::ranges::sort(busy, std::ranges::greater{}, &Function::percent);
  busy.resize(std::min(busy.size(), MAX_FUNCTIONS));
  for (Function& function : busy)
  {
    m_returned_functions.insert(function.address);
    function.instructions = std::min(CountInstructions(function.address), MAX_LISTED_INSTRUCTIONS);
  }
  return busy;
}
