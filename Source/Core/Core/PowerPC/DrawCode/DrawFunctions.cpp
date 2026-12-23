// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/DrawCode/DrawFunctions.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <unordered_map>
#include <utility>

#include <fmt/format.h>

#include "Common/CommonTypes.h"

namespace DrawCode
{
using Path = CallRecord::Path;
using Use = CallRecord::Use;
using UseKind = CallRecord::UseKind;
using SideEffect = CallRecord::SideEffect;

DrawFunctions::DrawFunctions(const std::vector<Path>& paths, const std::vector<Use>& uses)
    : m_paths(paths), m_uses(uses), m_states(m_paths.size())
{
  FindCandidates();
  KeepWhatIsUsed();
}

void DrawFunctions::FindCandidates()
{
  // Calls come after the ones that they are a part of.
  for (size_t i = m_paths.size() - 1; i != CallRecord::NO_PATH; --i)
  {
    const Path& path = m_paths[i];
    PathState& state = m_states[i];
    state.instructions += path.instructions;
    state.has_side_effect |= path.side_effect > SideEffect::Interrupts;
    state.only_draws = (path.flags & CallRecord::SENDS_COMMANDS) != 0 &&
                       (path.flags & CallRecord::IS_OPEN) == 0 && !state.has_side_effect;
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
    const auto [number, is_new] =
        numbers.try_emplace(path.function, static_cast<u16>(m_functions.size()));
    if (is_new)
      m_functions.emplace_back().address = path.function;
    state.function = number->second;
    FunctionState& function = m_functions[state.function];
    function.draws |= (path.flags & CallRecord::DRAWS) != 0;
    if (state.has_side_effect || path.side_effect != SideEffect::None ||
        (path.flags & (CallRecord::SENDS_WITHOUT_DRAW | CallRecord::IS_OPEN)) != 0 ||
        path.function == 0)
    {
      function.kept_for = KEPT_FOR_SIDE_EFFECT;
      if (function.side_effect_path == CallRecord::NO_PATH)
        function.side_effect_path = static_cast<u16>(i);
    }
  }
  for (FunctionState& function : m_functions)
    function.is_skipped = function.draws && function.kept_for == NOT_KEPT;
}

void DrawFunctions::UpdateSkippedPaths()
{
  for (size_t i = 1; i < m_paths.size(); ++i)
  {
    m_states[i].is_skipped =
        m_functions[m_states[i].function].is_skipped || m_states[m_paths[i].parent].is_skipped;
  }
}

void DrawFunctions::Keep(u16 path, u32 use)
{
  for (; path != CallRecord::NO_PATH; path = m_paths[path].parent)
  {
    FunctionState& function = m_functions[m_states[path].function];
    if (function.is_skipped)
    {
      function.is_skipped = false;
      function.kept_for = use;
    }
  }
}

void DrawFunctions::SpreadUse(const Use& use)
{
  // Up to the call that both are a part of.
  u16 from = use.from;
  u16 to = use.to;
  while (from != to)
  {
    if (from != CallRecord::NO_PATH &&
        (to == CallRecord::NO_PATH || m_paths[from].depth >= m_paths[to].depth))
    {
      m_states[from].only_draws = false;
      from = m_paths[from].parent;
    }
    else
    {
      to = m_paths[to].parent;
    }
  }
}

void DrawFunctions::KeepWhatIsUsed()
{
  std::vector<bool> is_spread(m_uses.size());
  for (bool has_changed = true; has_changed;)
  {
    has_changed = false;
    UpdateSkippedPaths();
    for (u32 i = 0; i < m_uses.size(); ++i)
    {
      const Use& use = m_uses[i];
      const PathState& to = m_states[use.to];
      const bool is_command = use.kind == UseKind::VertexFormat || use.kind == UseKind::SameCommand;

      // Without the part that is skipped, would something be wrong?
      if (m_states[use.from].is_skipped)
      {
        const bool is_missing =
            !to.is_skipped && (use.also == CallRecord::NO_PATH || m_states[use.also].is_skipped) &&
            (is_command || !to.only_draws);
        if (is_missing || use.kind == UseKind::GameState)
        {
          // The reader relies on the last one that has written there.
          Keep(is_missing && use.also != CallRecord::NO_PATH ? use.also : use.from, i);
          has_changed = true;
        }
      }
      if (!to.is_skipped && !to.only_draws && !is_command && !is_spread[i])
      {
        SpreadUse(use);
        is_spread[i] = true;
        has_changed = true;
      }
    }
  }
}

// --- Results ---

bool DrawFunctions::IsOutermost(u16 path) const
{
  return m_functions[m_states[path].function].is_skipped &&
         !m_states[m_paths[path].parent].is_skipped;
}

float DrawFunctions::ToPercent(u64 instructions) const
{
  return m_instructions == 0 ? 0 : static_cast<float>(instructions) * 100 / m_instructions;
}

std::vector<DrawFunctions::Function> DrawFunctions::Get() const
{
  constexpr float MIN_PERCENT = 0.02f;
  constexpr size_t MAX_FUNCTIONS = 128;
  std::vector<u64> instructions(m_functions.size());
  for (size_t i = 1; i < m_paths.size(); ++i)
  {
    if (IsOutermost(static_cast<u16>(i)))
      instructions[m_states[i].function] += m_states[i].instructions;
  }
  std::vector<Function> functions;
  for (size_t i = 0; i < m_functions.size(); ++i)
  {
    if (const float percent = ToPercent(instructions[i]); percent >= MIN_PERCENT)
      functions.push_back({m_functions[i].address, percent});
  }
  std::ranges::sort(functions, std::ranges::greater{}, &Function::percent);
  if (functions.size() > MAX_FUNCTIONS)
    functions.resize(MAX_FUNCTIONS);
  return functions;
}

float DrawFunctions::GetPercent() const
{
  float percent = 0;
  for (const Function& function : Get())
    percent += function.percent;
  return percent;
}

bool DrawFunctions::HasSeen(u32 address) const
{
  return std::ranges::contains(m_functions, address, &FunctionState::address);
}

std::string DrawFunctions::DescribeReason(const FunctionState& function) const
{
  static constexpr std::array<const char*, CallRecord::NUM_USE_KINDS> USE_NAMES = {
      "memory", "register", "vertex format", "same command", "game state"};
  static constexpr std::array<const char*, CallRecord::NUM_SIDE_EFFECTS> SIDE_EFFECT_NAMES = {
      "",       "interrupts",   "hardware",        "end of frame",
      "signal", "display list", "system register", "thread switch"};

  if (function.kept_for == KEPT_FOR_SIDE_EFFECT)
  {
    const u16 path = function.side_effect_path;
    // The first call below it that has the side effect itself.
    for (size_t i = path; i < m_paths.size(); ++i)
    {
      if (m_paths[i].side_effect == SideEffect::None)
        continue;
      u16 above = static_cast<u16>(i);
      while (m_paths[above].depth > m_paths[path].depth)
        above = m_paths[above].parent;
      if (above == path)
      {
        return fmt::format("{} at {:08x}",
                           SIDE_EFFECT_NAMES[static_cast<u32>(m_paths[i].side_effect)],
                           m_paths[i].side_effect_pc);
      }
    }
    if ((m_paths[path].flags & CallRecord::IS_OPEN) != 0)
      return "doesn't end";
    return "no draw";
  }
  if (function.kept_for == NOT_KEPT)
    return "";
  const Use& use = m_uses[function.kept_for];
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
    // (Some were only called before the first frame.)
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
    const FunctionState& function = m_functions[state.function];
    const char* kind = "";
    if (function.is_skipped)
      kind = " skipped";
    else if (state.is_skipped)
      kind = " part";
    else if (state.only_draws)
      kind = " only draws";
    else if ((path.flags & CallRecord::DRAWS) != 0)
      kind = " draws";
    else if ((path.flags & CallRecord::SENDS_COMMANDS) != 0)
      kind = " sends";
    fmt::format_to(std::back_inserter(text), "\n {} {:08x} {:.1f}% {:.1f}% {}x{}", path.depth,
                   path.function, ToPercent(state.instructions), ToPercent(path.instructions),
                   path.calls, kind);
    if (function.draws && !state.is_skipped)
      text += ": " + DescribeReason(function);
  }
  return text;
}
}  // namespace DrawCode
