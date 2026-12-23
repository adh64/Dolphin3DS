// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/DrawCode/GameKnowledge.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/DrawCode/CallRecord.h"
#include "Core/PowerPC/DrawCode/DrawFunctions.h"
#include "Core/PowerPC/MMU.h"

namespace DrawCode
{
namespace
{
// FNV-1a, but for words.
constexpr u32 CHECKSUM_START = 0x811C9DC5;
u32 AddToChecksum(u32 checksum, u32 value)
{
  return (checksum ^ value) * 0x01000193;
}

u32 GetDataChecksum(std::span<const u8> data)
{
  u32 checksum = CHECKSUM_START;
  for (const u8 byte : data)
    checksum = AddToChecksum(checksum, byte);
  return checksum;
}

// What Save() returns begins with this. The functions and the calls come after it.
struct Header
{
  // Another one if anything about the data changes, or if the recordings were wrong so far.
  static constexpr u32 MAGIC = 0x3242524B;
  u32 magic = MAGIC;
  u32 checksum = 0;  // of the rest
  u32 num_functions = 0;
  u32 num_calls = 0;
  u32 frame_end_address = 0;
  u32 frame_end_checksum = 0;
};
constexpr size_t CHECKSUM_END = offsetof(Header, num_functions);
}  // namespace

u32 GameKnowledge::GetChecksum(u32 address, u32 num_lines) const
{
  u32 checksum = CHECKSUM_START;
  for (u32 i = 0; i < num_lines; ++i)
  {
    std::array<u32, 8> line;
    if (!m_mmu.TryReadInstructionLine(address + i * sizeof(line), line).valid)
      return 0;
    for (const u32 word : line)
      checksum = AddToChecksum(checksum, word);
  }
  return checksum;
}

u32 GameKnowledge::GetCallChecksum(u32 return_address, u32 function_checksum) const
{
  return AddToChecksum(GetChecksum(return_address - 4, 1), function_checksum);
}

bool GameKnowledge::IsUnchanged(const Function& function) const
{
  return GetFunctionChecksum(function.address) == function.checksum;
}

bool GameKnowledge::IsUnchanged(const Call& call) const
{
  return GetCallChecksum(call.return_address, GetFunctionChecksum(call.function)) == call.checksum;
}

// --- Functions and calls ---

const GameKnowledge::Function* GameKnowledge::FindFunction(u32 address) const
{
  const auto functions = std::ranges::equal_range(m_functions, address, {}, &Function::address);
  const auto function = std::ranges::find_if(
      functions, [this](const Function& candidate) { return IsUnchanged(candidate); });
  return function != functions.end() ? &*function : nullptr;
}

GameKnowledge::Function* GameKnowledge::FindFunction(u32 address)
{
  return const_cast<Function*>(std::as_const(*this).FindFunction(address));
}

const GameKnowledge::Call* GameKnowledge::FindCall(u32 return_address, u32 function) const
{
  const auto calls = std::ranges::equal_range(m_calls, return_address, {}, &Call::return_address);
  const auto call = std::ranges::find_if(calls, [&](const Call& candidate) {
    return candidate.function == function && IsUnchanged(candidate);
  });
  return call != calls.end() ? &*call : nullptr;
}

GameKnowledge::Call* GameKnowledge::FindCall(u32 return_address, u32 function)
{
  return const_cast<Call*>(std::as_const(*this).FindCall(return_address, function));
}

bool GameKnowledge::Function::CanBeSkipped() const
{
  // It takes some time as well to find out whether a call is to be skipped.
  constexpr u32 MIN_INSTRUCTIONS = 32;
  return has_drawn && was_needed == 0 && !is_in_doubt && instructions >= MIN_INSTRUCTIONS;
}

bool GameKnowledge::HasDrawn(u32 address) const
{
  const Function* const function = FindFunction(address);
  return function && function->has_drawn;
}

CallKind GameKnowledge::GetCallKind(u32 return_address, u32 address) const
{
  const Function* const function = FindFunction(address);
  const Call* const call = FindCall(return_address, address);
  if (function && call && function->CanBeSkipped())
    return CallKind::Skippable;
  // What is harmless in one place should be so in others.
  if ((function && function->was_harmful == 0) || (call && call->is_part))
    return CallKind::Harmless;
  return CallKind::Other;
}

std::vector<u32> GameKnowledge::GetSkippableCalls() const
{
  std::vector<u32> addresses;
  for (const Call& call : m_calls)
  {
    const auto functions =
        std::ranges::equal_range(m_functions, call.function, {}, &Function::address);
    if (!call.through_pointer && std::ranges::any_of(functions, &Function::CanBeSkipped))
      addresses.push_back(call.return_address);
  }
  return addresses;
}

std::optional<u32> GameKnowledge::DoubtFunction(u32 return_address, u32 address)
{
  // Behind a pointer, there can be several. This one begins closest before the address.
  const auto calls = std::ranges::equal_range(m_calls, return_address, {}, &Call::return_address);
  const Call* closest = nullptr;
  for (const Call& call : calls)
  {
    // (The end of a function can be a jump to another one, wherever that is.)
    const auto get_distance = [address](const Call& other) { return address - other.function; };
    if ((!closest || get_distance(call) < get_distance(*closest)) && IsUnchanged(call))
      closest = &call;
  }
  Function* const function = closest ? FindFunction(closest->function) : nullptr;
  if (!function || !function->CanBeSkipped())
    return {};
  function->is_in_doubt = true;
  return function->address;
}

u32 GameKnowledge::GetFrameEndFunction() const
{
  const auto& [address, checksum] = m_frame_end;
  return address != 0 && GetFunctionChecksum(address) == checksum ? address : 0;
}

// --- Recordings ---

void GameKnowledge::Clear()
{
  m_functions.clear();
  m_calls.clear();
  m_frame_end = {};
}

void GameKnowledge::Add(const CallRecord& record, const DrawFunctions& functions,
                        u32 frame_end_function)
{
  // These are a lot more than any part of a game needs.
  if (m_functions.size() > MAX_OLD_FUNCTIONS || m_calls.size() > MAX_OLD_CALLS)
    Clear();
  m_frame_end = {frame_end_function, GetFunctionChecksum(frame_end_function)};

  std::vector<Function> new_functions;
  for (const DrawFunctions::Function& seen : functions.Get())
  {
    Function* function = FindFunction(seen.address);
    if (!function)
    {
      // Nobody has to know about the others.
      if (!seen.draws && !seen.is_harmless)
        continue;
      function = &new_functions.emplace_back();
      function->address = seen.address;
      function->checksum = GetFunctionChecksum(seen.address);
    }
    function->instructions =
        static_cast<u16>(std::min<u64>(seen.instructions / std::max(seen.calls, 1u), 0xFFFF));
    function->was_needed = function->was_needed << 1 | (seen.is_needed ? 1 : 0);
    function->was_harmful = function->was_harmful << 1 | (seen.is_harmless ? 0 : 1);
    function->has_drawn |= seen.draws;
    function->is_in_doubt = false;
  }
  m_functions.insert(m_functions.end(), new_functions.begin(), new_functions.end());
  std::ranges::sort(m_functions, {}, &Function::address);

  std::vector<Call> new_calls;
  for (const CallRecord::CallSite& site : record.GetCallSites())
  {
    // Nobody asks about others than those that may be skipped, and unusual ones behind pointers.
    const DrawFunctions::Function* const function = functions.GetFunction(site.path);
    const bool is_part = functions.IsSkipped(site.path);
    if (!function || (!function->draws && !(site.through_pointer && is_part)))
      continue;
    const u32 address = function->address;
    if (Call* const call = FindCall(site.return_address, address))
    {
      call->is_part |= is_part;
      continue;
    }
    new_calls.push_back(
        {.return_address = site.return_address,
         .function = address,
         .checksum = GetCallChecksum(site.return_address, GetFunctionChecksum(address)),
         .through_pointer = site.through_pointer,
         .is_part = is_part});
  }
  // The same call can have come about in several ways.
  std::ranges::sort(new_calls, {}, [](const Call& call) {
    return std::pair(u64{call.return_address} << 32 | call.function, !call.is_part);
  });
  const auto rest = std::ranges::unique(new_calls, {}, [](const Call& call) {
    return std::pair(call.return_address, call.function);
  });
  m_calls.insert(m_calls.end(), new_calls.begin(), rest.begin());
  std::ranges::sort(m_calls, {}, &Call::return_address);
}

// --- Files ---

std::vector<u8> GameKnowledge::Save() const
{
  Header header;
  header.num_functions = static_cast<u32>(m_functions.size());
  header.num_calls = static_cast<u32>(m_calls.size());
  header.frame_end_address = m_frame_end.address;
  header.frame_end_checksum = m_frame_end.checksum;
  const size_t functions_size = m_functions.size() * sizeof(Function);
  const size_t calls_size = m_calls.size() * sizeof(Call);
  std::vector<u8> data(sizeof(header) + functions_size + calls_size);
  std::memcpy(data.data(), &header, sizeof(header));
  std::memcpy(data.data() + sizeof(header), m_functions.data(), functions_size);
  std::memcpy(data.data() + sizeof(header) + functions_size, m_calls.data(), calls_size);
  header.checksum = GetDataChecksum(std::span(data).subspan(CHECKSUM_END));
  std::memcpy(data.data(), &header, sizeof(header));
  return data;
}

bool GameKnowledge::Load(std::span<const u8> data)
{
  Header header;
  if (data.size() < sizeof(header))
    return false;
  std::memcpy(&header, data.data(), sizeof(header));
  if (header.magic != Header::MAGIC ||
      header.checksum != GetDataChecksum(data.subspan(CHECKSUM_END)))
  {
    return false;
  }
  const size_t functions_size = header.num_functions * sizeof(Function);
  const size_t calls_size = header.num_calls * sizeof(Call);
  if (data.size() != sizeof(header) + functions_size + calls_size)
    return false;
  m_functions.resize(header.num_functions);
  m_calls.resize(header.num_calls);
  std::memcpy(m_functions.data(), data.data() + sizeof(header), functions_size);
  std::memcpy(m_calls.data(), data.data() + sizeof(header) + functions_size, calls_size);
  m_frame_end = {header.frame_end_address, header.frame_end_checksum};
  return true;
}
}  // namespace DrawCode
