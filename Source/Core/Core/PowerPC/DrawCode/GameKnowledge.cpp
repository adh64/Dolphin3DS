// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/DrawCode/GameKnowledge.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/DrawCode/CallRecord.h"
#include "Core/PowerPC/DrawCode/DrawFunctions.h"
#include "Core/PowerPC/MMU.h"

namespace DrawCode
{
using CallSite = CallRecord::CallSite;
using Verdict = DrawFunctions::Verdict;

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
  static constexpr u32 MAGIC = 0x3342524B;
  u32 magic = MAGIC;
  u32 checksum = 0;  // of the rest
  u32 num_functions = 0;
  u32 num_calls = 0;
  u32 frame_end_address = 0;
  u32 frame_end_checksum = 0;
  u32 doubts_preparations = 0;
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

u32 GameKnowledge::GetCallChecksum(u32 return_address, u32 function) const
{
  return AddToChecksum(GetChecksum(return_address - 4, 1), GetFunctionChecksum(function));
}

bool GameKnowledge::IsUnchanged(const Function& function) const
{
  return GetFunctionChecksum(function.address) == function.checksum;
}

bool GameKnowledge::IsUnchanged(const Call& call) const
{
  return GetCallChecksum(call.return_address, call.function) == call.checksum;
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

bool GameKnowledge::CanBeSkipped(const Call& call) const
{
  return call.is_skippable && call.was_needed == 0 && !call.is_in_doubt &&
         !(call.prepares && m_doubts_preparations);
}

bool GameKnowledge::HasCheck(const Function& function) const
{
  return function.needs_preparations && !function.has_result && !function.runs_elsewhere &&
         !m_doubts_preparations;
}

CallKind GameKnowledge::GetKind(u32 pictures, bool is_prepared) const
{
  static_assert(DrawFunctions::THIS_PICTURE == 1 && DrawFunctions::NEXT_PICTURE == 2);
  static_assert(static_cast<u32>(CallKind::ThisPicture) == 0);
  static_assert(static_cast<u32>(CallKind::PreparedBothPictures) == 5);
  return static_cast<CallKind>(pictures - 1 + (is_prepared && !m_doubts_preparations ? 3 : 0));
}

bool GameKnowledge::HasDrawn(u32 return_address, u32 function) const
{
  const Call* const call = FindCall(return_address, function);
  return call && call->has_drawn;
}

CallKind GameKnowledge::GetCallKind(u32 return_address, u32 address) const
{
  const Call* const call = FindCall(return_address, address);
  if (call && CanBeSkipped(*call))
    return GetKind(call->pictures, call->prepares || call->needs_preparations);
  // What is harmless in one place should be so in others.
  const Function* const function = FindFunction(address);
  if ((function && function->was_harmful == 0) || (call && call->is_part))
    return CallKind::Harmless;
  return CallKind::Other;
}

std::optional<CallKind> GameKnowledge::GetFunctionCheck(u32 address) const
{
  const Function* const function = FindFunction(address);
  if (!function || !HasCheck(*function))
    return {};
  return GetKind(function->pictures, true);
}

std::vector<Check> GameKnowledge::GetCallChecks() const
{
  std::vector<Check> checks;
  for (const Call& call : m_calls)
  {
    if (!call.through_pointer && CanBeSkipped(call))
    {
      checks.push_back(
          {call.return_address, GetKind(call.pictures, call.prepares || call.needs_preparations)});
    }
  }
  return checks;
}

std::vector<Check> GameKnowledge::GetFunctionChecks() const
{
  std::vector<Check> checks;
  for (const Function& function : m_functions)
  {
    if (HasCheck(function))
      checks.push_back({function.address, GetKind(function.pictures, true)});
  }
  return checks;
}

bool GameKnowledge::HasPreparations() const
{
  return std::ranges::any_of(m_calls, [](const Call& call) {
    return call.prepares && call.is_skippable && call.was_needed == 0;
  });
}

bool GameKnowledge::HasCallsForNextPicture() const
{
  return std::ranges::any_of(m_calls, [this](const Call& call) {
    return (call.pictures & DrawFunctions::NEXT_PICTURE) != 0 && CanBeSkipped(call);
  });
}

std::optional<u32> GameKnowledge::FindSkippableFunction(u32 return_address, u32 address) const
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
  if (!closest)
    return {};
  const u32 function = closest->function;
  const bool can_be_skipped = std::ranges::any_of(m_calls, [&](const Call& call) {
    return call.function == function && CanBeSkipped(call) && IsUnchanged(call);
  });
  return can_be_skipped ? std::optional(function) : std::nullopt;
}

void GameKnowledge::DoubtFunction(u32 function)
{
  for (Call& call : m_calls)
  {
    if (call.function != function || !CanBeSkipped(call) || !IsUnchanged(call))
      continue;
    call.is_in_doubt = true;
    // It runs in all frames now, and nobody knows who has prepared something for it.
    if (call.needs_preparations)
      m_doubts_preparations = true;
  }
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
  m_doubts_preparations = false;
}

void GameKnowledge::Add(const CallRecord::Recording& recording, const DrawFunctions& functions,
                        u32 frame_end_function)
{
  // These are a lot more than any part of a game needs.
  if (m_functions.size() > MAX_OLD_FUNCTIONS || m_calls.size() > MAX_OLD_CALLS)
    Clear();
  m_frame_end = {frame_end_function, GetFunctionChecksum(frame_end_function)};
  AddFunctions(functions);
  AddCalls(recording, functions);
}

void GameKnowledge::AddFunctions(const DrawFunctions& functions)
{
  std::vector<Function> new_functions;
  for (const DrawFunctions::Function& seen : functions.GetFunctions())
  {
    Function* function = FindFunction(seen.address);
    if (!function)
    {
      // Nobody has to know about the others.
      if (!seen.is_harmless)
        continue;
      function = &new_functions.emplace_back();
      function->address = seen.address;
      function->checksum = GetFunctionChecksum(seen.address);
    }
    function->was_harmful = function->was_harmful << 1 | (seen.is_harmless ? 0 : 1);
    function->pictures |= seen.pictures;
    function->needs_preparations |= seen.needs_preparations;
    function->has_result |= seen.has_result;
    function->runs_elsewhere |= !seen.is_always_skipped;
  }
  m_functions.insert(m_functions.end(), new_functions.begin(), new_functions.end());
  std::ranges::sort(m_functions, {}, &Function::address);
}

void GameKnowledge::AddCalls(const CallRecord::Recording& recording, const DrawFunctions& functions)
{
  for (Call& call : m_calls)
    call.is_confirmed = false;
  bool forgets_preparations = std::exchange(m_doubts_preparations, false);

  // The same call can have come about in several ways.
  std::vector<CallSite> sites;
  for (const CallSite& site : recording.call_sites)
  {
    if (functions.GetGroup(site.path) != DrawFunctions::NO_GROUP)
      sites.push_back(site);
  }
  const auto get_function = [&](const CallSite& site) {
    return functions.GetGroups()[functions.GetGroup(site.path)].function;
  };
  std::ranges::sort(sites, {}, [&](const CallSite& site) {
    return std::tuple(site.return_address, get_function(site));
  });
  std::vector<Call> new_calls;
  for (auto site = sites.begin(); site != sites.end();)
  {
    const u32 return_address = site->return_address;
    const u32 function = get_function(*site);
    const DrawFunctions::Group& group = functions.GetGroups()[functions.GetGroup(site->path)];
    const bool through_pointer = site->through_pointer;
    bool is_part = false;
    for (; site != sites.end() && site->return_address == return_address &&
           get_function(*site) == function;
         ++site)
    {
      is_part |= functions.IsSkipped(site->path);
    }

    // Something that prepares a part of another call's work is of no interest on its own.
    const bool is_skippable =
        group.verdict == Verdict::Skippable && (group.is_outermost || !group.Prepares());
    Call* call = FindCall(return_address, function);
    if (!call)
    {
      // Nobody asks about the others.
      if (!is_skippable && !group.draws && !(through_pointer && is_part) &&
          (group.verdict != Verdict::Needed || group.is_small))
      {
        continue;
      }
      call = &new_calls.emplace_back();
      call->return_address = return_address;
      call->function = function;
      call->checksum = GetCallChecksum(return_address, function);
      call->through_pointer = through_pointer;
    }
    call->has_drawn |= group.draws;
    call->is_part |= is_part;
    if (is_skippable)
    {
      call->is_skippable = call->is_confirmed = true;
      call->prepares = group.Prepares();
      call->needs_preparations |= group.needs_preparations;
      call->pictures |= group.pictures;
    }
    else if (group.verdict == Verdict::Needed)
    {
      forgets_preparations |= call->needs_preparations && CanBeSkipped(*call);
    }
    if (is_skippable || group.verdict == Verdict::Needed)
    {
      call->was_needed = call->was_needed << 1 | (is_skippable ? 0 : 1);
      call->is_in_doubt = false;
    }
  }

  // If something runs after all that uses preparations, it isn't known who has made them, except
  // that it's none of the calls that can be skipped in this recording.
  if (forgets_preparations)
  {
    for (Call& call : m_calls)
      call.is_skippable = call.is_skippable && (call.is_confirmed || !call.prepares);
  }
  m_calls.insert(m_calls.end(), new_calls.begin(), new_calls.end());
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
  header.doubts_preparations = m_doubts_preparations;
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
  m_doubts_preparations = header.doubts_preparations != 0;
  return true;
}
}  // namespace DrawCode
