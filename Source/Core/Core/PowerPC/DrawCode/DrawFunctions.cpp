// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/DrawCode/DrawFunctions.h"

#include <algorithm>
#include <array>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>

#include "Common/CommonTypes.h"

namespace DrawCode
{
using Path = CallRecord::Path;
using Use = CallRecord::Use;
using UseKind = CallRecord::UseKind;
using SideEffect = CallRecord::SideEffect;

DrawFunctions::DrawFunctions(const std::vector<Path>& paths, const std::vector<Use>& uses,
                             const std::function<bool(u32 address)>& has_drawn)
    : m_paths(paths), m_uses(uses), m_states(m_paths.size())
{
  FindFunctions(has_drawn);
  FindCycles();
  FollowUses();
  FindSkippedPaths();
}

void DrawFunctions::FindFunctions(const std::function<bool(u32 address)>& has_drawn)
{
  // Calls come after the ones that they are a part of.
  for (size_t i = m_paths.size() - 1; i != CallRecord::NO_PATH; --i)
  {
    const Path& path = m_paths[i];
    PathState& state = m_states[i];
    state.instructions += path.instructions;
    state.has_side_effect |= path.side_effect > SideEffect::Interrupts;
    m_instructions += path.instructions;
    if (path.parent != CallRecord::NO_PATH)
    {
      m_states[path.parent].instructions += state.instructions;
      m_states[path.parent].has_side_effect |= state.has_side_effect;
    }
  }

  std::unordered_map<u32, u16> numbers;
  m_functions.reserve(m_paths.size() / 2);
  for (size_t i = 1; i < m_paths.size(); ++i)
  {
    const Path& path = m_paths[i];
    PathState& state = m_states[i];
    // (Some were only called before the first frame.)
    if (state.instructions == 0)
      continue;
    const auto [number, is_new] =
        numbers.try_emplace(path.function, static_cast<u16>(m_functions.size()));
    if (is_new)
    {
      m_functions.push_back(
          {.address = path.function, .draws = path.function != 0 && has_drawn(path.function)});
    }
    state.function = number->second;
    Function& function = m_functions[state.function];
    function.calls += path.calls;
    function.instructions += state.instructions;
    function.draws |= (path.flags & CallRecord::DRAWS) != 0;
  }
  for (size_t i = 1; i < m_paths.size(); ++i)
  {
    const Path& path = m_paths[i];
    PathState& state = m_states[i];
    if (state.instructions == 0)
      continue;
    state.only_draws =
        ((path.flags & CallRecord::SENDS_COMMANDS) != 0 || m_functions[state.function].draws) &&
        (path.flags & CallRecord::IS_OPEN) == 0 && path.function != 0 && !state.has_side_effect;
  }
}

// What a call does can have an influence on those that use something of it, and on the calls that
// it makes. This is Tarjan's algorithm for strongly connected components. There can be long chains,
// so it doesn't call itself.
void DrawFunctions::FindCycles()
{
  // For each path, where the others are that it has an influence on.
  std::vector<u32> starts(m_paths.size() + 1);
  const auto for_each_influence = [this](auto function) {
    for (size_t i = 1; i < m_paths.size(); ++i)
      function(m_paths[i].parent, static_cast<u16>(i));
    for (const Use& use : m_uses)
    {
      if (use.kind == UseKind::VertexFormat || use.kind == UseKind::SameCommand)
        continue;
      function(use.from, use.to);
      function(use.also, use.to);
    }
  };
  for_each_influence([&](u16 from, u16) { ++starts[from]; });
  u32 num_influences = 0;
  for (u32& start : starts)
    start = num_influences += start;
  std::vector<u16> influences(num_influences);
  for_each_influence([&](u16 from, u16 to) { influences[--starts[from]] = to; });

  // The numbers are in the order in which the paths are found, and 0 for the others.
  std::vector<u16> numbers(m_paths.size());
  std::vector<u16> lowest(m_paths.size());
  std::vector<u32> next(starts.begin(), starts.end() - 1);
  std::vector<u16> chain;
  std::vector<u16> found;
  u16 num_found = 0;
  const auto enter = [&](u16 path) {
    numbers[path] = lowest[path] = ++num_found;
    chain.push_back(path);
    found.push_back(path);
  };
  for (size_t i = 1; i < m_paths.size(); ++i)
  {
    if (numbers[i] == 0)
      enter(static_cast<u16>(i));
    while (!chain.empty())
    {
      const u16 path = chain.back();
      if (next[path] != starts[path + 1])
      {
        const u16 to = influences[next[path]++];
        if (numbers[to] == 0)
          enter(to);
        else if (m_states[to].cycle == 0)
          lowest[path] = std::min(lowest[path], numbers[to]);
        continue;
      }
      chain.pop_back();
      if (!chain.empty())
        lowest[chain.back()] = std::min(lowest[chain.back()], lowest[path]);
      if (lowest[path] != numbers[path])
        continue;
      // All that were found since then, and that aren't in another cycle, are in one with it.
      u16 last;
      do
      {
        last = found.back();
        found.pop_back();
        m_states[last].cycle = numbers[path];
      } while (last != path);
    }
  }
}

template <typename Action>
void DrawFunctions::ForEachCaller(u16 from, u16 to, Action action)
{
  while (from != to)
  {
    if (from != CallRecord::NO_PATH &&
        (to == CallRecord::NO_PATH || m_paths[from].depth >= m_paths[to].depth))
    {
      action(from);
      from = m_paths[from].parent;
    }
    else
    {
      to = m_paths[to].parent;
    }
  }
}

bool DrawFunctions::RunsWith(u16 path, u16 other)
{
  bool result = true;
  ForEachCaller(path, other, [&](u16 caller) {
    result &= !m_states[caller].only_draws || IsNeeded(caller) ||
              !m_functions[m_states[caller].function].draws;
  });
  return result;
}

u16 DrawFunctions::FindNeededCall(const Use& use)
{
  if (use.also == CallRecord::NO_PATH)
    return use.from;
  if (RunsWith(use.from, use.to) || RunsWith(use.also, use.to))
    return use.to;
  return use.also;
}

void DrawFunctions::Keep(u16 from, u16 to, u32 use)
{
  ForEachCaller(from, to, [&](u16 caller) {
    if (m_states[caller].needed_for == NO_USE)
      m_states[caller].needed_for = use;
  });
}

void DrawFunctions::FollowUses()
{
  // Those that call a function with a state have to run as well, or it wouldn't be called.
  for (u32 i = 0; i < m_uses.size(); ++i)
  {
    const Use& use = m_uses[i];
    if (use.kind != UseKind::GameState || m_states[use.from].cycle != m_states[use.to].cycle)
      continue;
    m_states[use.from].has_state = true;
    Keep(use.from, CallRecord::NO_PATH, i);
  }

  std::vector<bool> is_done(m_uses.size());
  for (bool has_changed = true; has_changed;)
  {
    has_changed = false;
    for (size_t i = 1; i < m_paths.size(); ++i)
    {
      PathState& state = m_states[i];
      state.is_harmless =
          !state.has_state && (state.only_draws || m_states[m_paths[i].parent].is_harmless);
    }
    for (u32 i = 0; i < m_uses.size(); ++i)
    {
      const Use& use = m_uses[i];
      if (is_done[i] || use.kind == UseKind::VertexFormat || use.kind == UseKind::SameCommand ||
          m_states[use.to].is_harmless)
      {
        continue;
      }
      const u16 needed = FindNeededCall(use);
      Keep(needed, use.to, i);
      ForEachCaller(needed, use.to, [this](u16 caller) { m_states[caller].only_draws = false; });
      is_done[i] = true;
      has_changed = true;
    }
  }

  // Without one of these, the other call wouldn't just use older data, but something that has never
  // been meant for it.
  for (u32 i = 0; i < m_uses.size(); ++i)
  {
    const Use& use = m_uses[i];
    if (use.kind == UseKind::Register || use.kind == UseKind::VertexFormat ||
        use.kind == UseKind::SameCommand)
    {
      Keep(FindNeededCall(use), use.to, i);
    }
  }
}

bool DrawFunctions::IsNeeded(u16 path) const
{
  constexpr u8 FLAGS = CallRecord::IS_OPEN | CallRecord::SENDS_WITHOUT_DRAW;
  return m_states[path].needed_for != NO_USE || m_states[path].has_side_effect ||
         m_paths[path].side_effect != SideEffect::None || (m_paths[path].flags & FLAGS) != 0 ||
         m_paths[path].function == 0;
}

void DrawFunctions::FindSkippedPaths()
{
  for (size_t i = 1; i < m_paths.size(); ++i)
  {
    if (m_states[i].instructions == 0)
      continue;
    Function& function = m_functions[m_states[i].function];
    function.is_needed |= IsNeeded(static_cast<u16>(i));
    function.is_harmless &= m_states[i].is_harmless;
  }
  for (size_t i = 1; i < m_paths.size(); ++i)
  {
    PathState& state = m_states[i];
    if (state.instructions == 0)
      continue;
    state.is_skipped =
        m_functions[state.function].CanBeSkipped() || m_states[m_paths[i].parent].is_skipped;
  }
}

// --- Results ---

float DrawFunctions::ToPercent(u64 instructions) const
{
  return m_instructions == 0 ? 0 : static_cast<float>(instructions) * 100 / m_instructions;
}

float DrawFunctions::GetPercent(std::optional<u32> address) const
{
  u64 instructions = 0;
  for (size_t i = 1; i < m_paths.size(); ++i)
  {
    if (m_states[i].is_skipped && !m_states[m_paths[i].parent].is_skipped &&
        (!address || m_paths[i].function == *address))
    {
      instructions += m_states[i].instructions;
    }
  }
  return ToPercent(instructions);
}

std::string DrawFunctions::DescribeReason(u16 path) const
{
  static constexpr std::array<const char*, CallRecord::NUM_USE_KINDS> USE_NAMES = {
      "memory", "register", "vertex format", "same command", "game state"};
  static constexpr std::array<const char*, CallRecord::NUM_SIDE_EFFECTS> SIDE_EFFECT_NAMES = {
      "",       "interrupts",   "hardware",        "end of frame",
      "signal", "display list", "system register", "thread switch"};

  const Path& start = m_paths[path];
  if ((start.flags & CallRecord::IS_OPEN) != 0)
    return "doesn't end";
  if ((start.flags & CallRecord::SENDS_WITHOUT_DRAW) != 0)
    return "no draw";
  if (m_states[path].has_side_effect || start.side_effect != SideEffect::None)
  {
    // The first call below it that has the side effect itself.
    for (size_t i = path; i < m_paths.size(); ++i)
    {
      if (m_paths[i].side_effect == SideEffect::None ||
          (i != path && m_paths[i].side_effect == SideEffect::Interrupts))
      {
        continue;
      }
      u16 above = static_cast<u16>(i);
      while (m_paths[above].depth > start.depth)
        above = m_paths[above].parent;
      if (above == path)
      {
        return fmt::format("{} at {:08x}",
                           SIDE_EFFECT_NAMES[static_cast<u32>(m_paths[i].side_effect)],
                           m_paths[i].side_effect_pc);
      }
    }
  }
  if (m_states[path].needed_for == NO_USE)
    return "another call";
  const Use& use = m_uses[m_states[path].needed_for];
  std::string reason = fmt::format("{} {:08x} from {:08x}", USE_NAMES[static_cast<u32>(use.kind)],
                                   use.word * 4, m_paths[use.from].function);
  if (use.also != CallRecord::NO_PATH)
    fmt::format_to(std::back_inserter(reason), " and {:08x}", m_paths[use.also].function);
  return reason + fmt::format(" read at {:08x}", use.reader_pc);
}

std::string DrawFunctions::Describe(float min_percent) const
{
  // Children in the order of their first calls.
  std::vector<std::vector<u16>> parts(m_paths.size());
  for (size_t i = m_paths.size() - 1; i != CallRecord::NO_PATH; --i)
  {
    if (m_states[i].instructions != 0 && ToPercent(m_states[i].instructions) >= min_percent)
      parts[m_paths[i].parent].push_back(static_cast<u16>(i));
  }

  std::string text;
  std::vector<u16> remaining = parts[CallRecord::NO_PATH];
  while (!remaining.empty())
  {
    const u16 index = remaining.back();
    remaining.pop_back();
    remaining.insert(remaining.end(), parts[index].begin(), parts[index].end());

    const Path& path = m_paths[index];
    const PathState& state = m_states[index];
    const Function& function = m_functions[state.function];
    const char* kind = "";
    if (function.CanBeSkipped())
      kind = " skipped";
    else if (state.is_skipped)
      kind = " part";
    else if (state.is_harmless)
      kind = " only draws";
    else if ((path.flags & CallRecord::DRAWS) != 0)
      kind = " draws";
    else if ((path.flags & CallRecord::SENDS_COMMANDS) != 0)
      kind = " sends";
    fmt::format_to(std::back_inserter(text), "\n {} {:08x} {:.1f}% {:.1f}% {}x{}", path.depth,
                   path.function, ToPercent(state.instructions), ToPercent(path.instructions),
                   path.calls, kind);
    if (function.draws && !state.is_skipped)
      text += ": " + DescribeReason(index);
  }
  return text;
}
}  // namespace DrawCode
