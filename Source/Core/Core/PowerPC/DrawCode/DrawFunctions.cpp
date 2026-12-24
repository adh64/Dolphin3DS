// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/DrawCode/DrawFunctions.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <numeric>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>

#include "Common/CommonTypes.h"

namespace DrawCode
{
using CallSite = CallRecord::CallSite;
using SideEffect = CallRecord::SideEffect;
using UseKind = CallRecord::UseKind;
constexpr u16 NO_PATH = CallRecord::NO_PATH;

namespace
{
// Whether it's about graphics commands. Nothing else in the game notices if they are wrong.
bool IsAboutCommands(UseKind kind)
{
  return kind == UseKind::VertexFormat || kind == UseKind::SameCommand;
}
}  // namespace

DrawFunctions::DrawFunctions(const CallRecord::Recording& recording, bool skips_preparations,
                             const HasDrawn& has_drawn)
    : m_recording(recording), m_paths(recording.paths), m_uses(recording.uses),
      m_states(m_paths.size())
{
  FindFunctions();
  FindCycles();
  FindWhatMatters();
  FindGroups(has_drawn);
  FindSkippableGroups(skips_preparations);
  FindSkippedPaths();
  FindUsersOfPreparations();
  DescribeFunctions();
}

void DrawFunctions::FindFunctions()
{
  // Calls come after the ones that they are a part of.
  for (size_t i = m_paths.size() - 1; i != NO_PATH; --i)
  {
    const Path& path = m_paths[i];
    PathState& state = m_states[i];
    state.instructions += path.instructions;
    m_instructions += path.instructions;
    if (path.parent != NO_PATH)
      m_states[path.parent].instructions += state.instructions;
  }

  std::unordered_map<u32, u16> numbers;
  m_functions.reserve(m_paths.size() / 2);
  for (size_t i = 1; i < m_paths.size(); ++i)
  {
    const Path& path = m_paths[i];
    PathState& state = m_states[i];
    if (state.instructions == 0)
      continue;
    const auto [number, is_new] =
        numbers.try_emplace(path.function, static_cast<u16>(m_functions.size()));
    if (is_new)
      m_functions.push_back({.address = path.function});
    state.function = number->second;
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
      if (IsAboutCommands(use.kind))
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

void DrawFunctions::FindWhatMatters()
{
  std::vector<u16> remaining;
  const auto add = [&](u16 path, const Cause& cause) {
    // Without its callers, it wouldn't be called.
    for (; path != NO_PATH && !m_states[path].matters; path = m_paths[path].parent)
    {
      m_states[path].matters = true;
      m_states[path].cause = cause;
      remaining.push_back(path);
    }
  };
  for (size_t i = 1; i < m_paths.size(); ++i)
  {
    const Path& path = m_paths[i];
    const u16 index = static_cast<u16>(i);
    if (path.function == 0 || (path.flags & CallRecord::IS_OPEN) != 0)
      add(index, {Reason::NoEnd});
    else if (path.side_effect > SideEffect::Interrupts)
      add(index, {Reason::SideEffect, index});
  }
  for (u32 i = 0; i < m_uses.size(); ++i)
  {
    const Use& use = m_uses[i];
    if (use.kind == UseKind::GameState && m_states[use.from].cycle == m_states[use.to].cycle)
      add(use.from, {Reason::State, i});
  }

  // Now for everything that these need. The uses of each path are next to each other here.
  std::vector<u32> starts(m_paths.size() + 1);
  for (const Use& use : m_uses)
    ++starts[use.to];
  std::partial_sum(starts.begin(), starts.end(), starts.begin());
  std::vector<u32> uses(m_uses.size());
  for (u32 i = 0; i < m_uses.size(); ++i)
    uses[--starts[m_uses[i].to]] = i;

  std::vector<u32> choices;
  while (!remaining.empty() || !choices.empty())
  {
    if (!remaining.empty())
    {
      const u16 path = remaining.back();
      remaining.pop_back();
      for (u32 i = starts[path]; i < starts[path + 1]; ++i)
      {
        const Use& use = m_uses[uses[i]];
        if (use.also != NO_PATH)
          choices.push_back(uses[i]);
        else if (!IsAboutCommands(use.kind))
          add(use.from, {Reason::Use, uses[i]});
      }
      continue;
    }

    // Two calls have written the same, so either of them will do. If none of them has to run
    // anyway, it's the one that costs less.
    const u32 index = choices.back();
    choices.pop_back();
    const Use& use = m_uses[index];
    if (IsAboutCommands(use.kind) || m_states[use.from].matters || m_states[use.also].matters)
      continue;
    const auto get_costs = [this](u16 path) {
      u32 instructions = 0;
      for (; path != NO_PATH && !m_states[path].matters; path = m_paths[path].parent)
        instructions = m_states[path].instructions;
      return instructions;
    };
    add(get_costs(use.also) <= get_costs(use.from) ? use.also : use.from, {Reason::Use, index});
  }
}

// --- Groups ---

void DrawFunctions::FindGroups(const HasDrawn& has_drawn)
{
  // If a path has calls from several places, they are in the same group. If several paths have a
  // call from the same place, they are, too.
  std::vector<CallSite> sites(m_recording.call_sites.begin(), m_recording.call_sites.end());
  const auto get_call = [this](const CallSite& site) {
    return std::tuple(site.return_address, m_paths[site.path].function);
  };
  std::ranges::sort(sites, {}, get_call);
  std::vector<u16> leaders(m_paths.size());
  std::iota(leaders.begin(), leaders.end(), u16{0});
  const auto find_leader = [&](u16 path) {
    while (leaders[path] != path)
      path = leaders[path] = leaders[leaders[path]];
    return path;
  };
  for (size_t i = 1; i < sites.size(); ++i)
  {
    if (get_call(sites[i - 1]) == get_call(sites[i]))
      leaders[find_leader(sites[i].path)] = find_leader(sites[i - 1].path);
  }

  for (const CallSite& site : sites)
  {
    u16& group = m_states[find_leader(site.path)].group;
    if (group == NO_GROUP)
    {
      group = static_cast<u16>(m_groups.size());
      m_groups.push_back({.function = m_paths[site.path].function});
    }
    m_states[site.path].group = group;
  }
  for (size_t i = 1; i < m_paths.size(); ++i)
  {
    const Path& path = m_paths[i];
    const PathState& state = m_states[i];
    if (state.group == NO_GROUP)
      continue;
    Group& group = m_groups[state.group];
    group.calls += path.calls;
    group.instructions += state.instructions;
    group.frames |= path.frames;
    group.drawn_frames |= path.drawn_frames;
    group.draws |= (path.flags & CallRecord::DRAWS) != 0;
    group.sends_commands |= (path.flags & CallRecord::SENDS_COMMANDS) != 0;
  }
  for (const CallSite& site : sites)
  {
    Group& group = m_groups[m_states[site.path].group];
    group.draws = group.draws || has_drawn(site.return_address, group.function);
  }

  // What the other functions do that are called through the same pointer is a hint at what may
  // happen there the next time.
  m_has_other_calls.resize(m_groups.size());
  for (auto first = sites.begin(); first != sites.end();)
  {
    const auto end = std::find_if(first, sites.end(), [&](const CallSite& site) {
      return site.return_address != first->return_address;
    });
    if (first->through_pointer && std::any_of(first, end, [this](const CallSite& site) {
          return m_states[site.path].matters;
        }))
    {
      for (auto site = first; site != end; ++site)
        m_has_other_calls[m_states[site->path].group] = true;
    }
    first = end;
  }
}

template <typename Action>
void DrawFunctions::ForEachCaller(u16 path, u16 other, Action action) const
{
  while (path != other)
  {
    if (path != NO_PATH && (other == NO_PATH || m_paths[path].depth >= m_paths[other].depth))
    {
      action(path);
      path = m_paths[path].parent;
    }
    else
    {
      other = m_paths[other].parent;
    }
  }
}

u16 DrawFunctions::FindOutermostSkippable(u16 path, u16 other) const
{
  u16 result = NO_PATH;
  ForEachCaller(path, other, [&](u16 caller) {
    if (IsSkippable(caller))
      result = caller;
  });
  return result;
}

void DrawFunctions::Exclude(u16 group, Verdict verdict, const Cause& cause)
{
  m_groups[group].verdict = verdict;
  m_group_causes[group] = cause;
}

void DrawFunctions::FindSkippableGroups(bool skips_preparations)
{
  m_group_causes.resize(m_groups.size());
  ExcludeSpecialGroups();
  m_relevant_uses.resize(m_uses.size());
  std::iota(m_relevant_uses.begin(), m_relevant_uses.end(), 0);
  do
  {
    ExcludeProviders();
    FindPictures(skips_preparations);
  } while (ExcludeDoubtfulGroups() || ExcludeSmallGroups());
}

void DrawFunctions::ExcludeSpecialGroups()
{
  for (size_t i = 1; i < m_paths.size(); ++i)
  {
    const PathState& state = m_states[i];
    if (!IsSkippable(static_cast<u16>(i)))
      continue;
    if (state.matters)
      Exclude(state.group, Verdict::Needed, state.cause);
    // The caller expects that this switches interrupts on or off.
    else if (m_paths[i].side_effect != SideEffect::None)
      Exclude(state.group, Verdict::Needed, {Reason::SideEffect, static_cast<u32>(i)});
  }
}

void DrawFunctions::ExcludeProviders()
{
  for (bool has_changed = true; has_changed;)
  {
    has_changed = false;
    std::erase_if(m_relevant_uses, [&](u32 index) {
      const Use& use = m_uses[index];
      const u16 from = FindOutermostSkippable(use.from, use.to);
      const u16 also = FindOutermostSkippable(use.also, use.to);
      if (from == NO_PATH && also == NO_PATH)
        return true;
      if (FindOutermostSkippable(use.to, use.from) != NO_PATH ||
          (use.also != NO_PATH && FindOutermostSkippable(use.to, use.also) != NO_PATH))
      {
        return false;
      }

      // If the user runs, it needs everything that it uses, or it might go through a list that
      // nobody has filled for this frame, for example. But if it doesn't draw anything itself, and
      // what it does doesn't matter to anyone else either, then old numbers are good enough that
      // drawing code has left behind. (Among them is what games remember about the state of the
      // GPU. That's right in any case: neither of the two changes if a call is skipped.)
      const bool can_use_old_numbers = use.kind != UseKind::Result && !IsAboutCommands(use.kind) &&
                                       !use.is_address &&
                                       (m_paths[use.to].flags & CallRecord::DRAWS) == 0;
      const auto exclude = [&](u16 path) {
        ForEachCaller(path, use.to, [&](u16 caller) {
          const u16 group = m_states[caller].group;
          if (IsSkippable(caller) && (!can_use_old_numbers || m_groups[group].Prepares()))
            Exclude(group, Verdict::Needed, {Reason::Use, index});
        });
      };
      // If two calls have written the same, either of them will do.
      if (use.also == NO_PATH)
        exclude(use.from);
      else if (from != NO_PATH && also != NO_PATH)
        exclude(m_states[also].instructions <= m_states[from].instructions ? use.also : use.from);
      has_changed = true;
      return true;
    });
  }
}

// Whatever sends commands is for the picture of the frame that it's called in. A call that prepares
// something is for the same pictures as those that use it, or for the next ones if they use it in
// the next frame.
void DrawFunctions::FindPictures(bool skips_preparations)
{
  for (Group& group : m_groups)
    group.pictures = group.Prepares() ? 0 : THIS_PICTURE;
  for (bool has_changed = skips_preparations; has_changed;)
  {
    has_changed = false;
    for (const u32 index : m_relevant_uses)
    {
      const Use& use = m_uses[index];
      // This isn't something that it does for each picture. If it's skipped when it wants to do it,
      // it will do so the next time.
      if (use.kind == UseKind::OlderFrame)
        continue;
      const bool is_from_last_frame =
          use.kind == UseKind::LastFrame || use.kind == UseKind::GameState;
      for (const u16 from : {use.from, use.also})
      {
        // (Those that aren't for anything will not be skipped.)
        u8 pictures = 0;
        ForEachCaller(use.to, from, [&](u16 path) {
          if (pictures == 0 && IsSkippable(path))
            pictures = m_groups[m_states[path].group].pictures;
        });
        if (is_from_last_frame)
          pictures <<= 1;
        ForEachCaller(from, use.to, [&](u16 path) {
          if (!IsSkippable(path))
            return;
          Group& group = m_groups[m_states[path].group];
          if (group.Prepares() && (pictures & ~group.pictures) != 0)
          {
            group.pictures |= pictures;
            has_changed = true;
          }
        });
      }
    }
  }
}

bool DrawFunctions::ExcludeDoubtfulGroups()
{
  // A call that has nothing to draw at the moment does less than this.
  constexpr u32 MAX_IDLE_INSTRUCTIONS = 3000;

  bool has_excluded = false;
  const auto exclude = [&](u16 group, Verdict verdict, const Cause& cause) {
    Exclude(group, verdict, cause);
    has_excluded = true;
  };
  std::vector<bool> sends_without_draw(m_groups.size());
  for (size_t i = 1; i < m_paths.size(); ++i)
  {
    if (IsSkippable(static_cast<u16>(i)) &&
        (m_paths[i].flags & CallRecord::SENDS_WITHOUT_DRAW) != 0)
      sends_without_draw[m_states[i].group] = true;
  }
  std::vector<bool> uses_preparations(m_groups.size());
  for (const u32 index : m_relevant_uses)
  {
    const Use& use = m_uses[index];
    for (const u16 from : {use.from, use.also})
    {
      bool is_prepared = false;
      ForEachCaller(from, use.to, [&](u16 path) {
        is_prepared |= IsSkippable(path) && m_groups[m_states[path].group].Prepares();
      });
      if (!is_prepared)
        continue;
      ForEachCaller(use.to, from, [&](u16 path) {
        if (IsSkippable(path))
          uses_preparations[m_states[path].group] = true;
      });
    }
  }
  const u32 all_frames = (1U << m_recording.num_frames) - 1;
  for (size_t i = 0; i < m_groups.size(); ++i)
  {
    const Group& group = m_groups[i];
    const u16 index = static_cast<u16>(i);
    if (group.verdict != Verdict::Skippable)
      continue;
    if (group.pictures == 0)
      exclude(index, Verdict::Unimportant, {Reason::NoPurpose});
    else if ((group.pictures & ~(THIS_PICTURE | NEXT_PICTURE)) != 0)
      exclude(index, Verdict::Needed, {Reason::LaterPicture});
    // Sometimes it has nothing to draw. It might empty a list, for example, that still gets filled
    // in hidden frames.
    else if (group.sends_commands && group.frames != group.drawn_frames && !uses_preparations[i] &&
             group.instructions < u64{MAX_IDLE_INSTRUCTIONS} * group.calls)
    {
      exclude(index, Verdict::Unimportant, {Reason::NoDraw});
    }
    // It may have been for more than one frame.
    else if ((group.Prepares() || sends_without_draw[i]) &&
             (group.frames & all_frames) != all_frames)
      exclude(index, Verdict::Needed, {Reason::Seldom});
    else if (group.Prepares() && m_has_other_calls[i])
      exclude(index, Verdict::Needed, {Reason::OtherCalls});
  }
  return has_excluded;
}

bool DrawFunctions::IsSmall(const Group& group) const
{
  // It takes some time as well to find out whether a call is to be skipped.
  constexpr u32 MIN_INSTRUCTIONS = 32;
  // There's also a risk that such a function does something else later on.
  constexpr float MIN_PERCENT_OF_PREPARATION = 0.1f;
  return group.instructions < u64{MIN_INSTRUCTIONS} * group.calls ||
         (group.Prepares() && ToPercent(group.instructions) < MIN_PERCENT_OF_PREPARATION);
}

bool DrawFunctions::ExcludeSmallGroups()
{
  bool has_excluded = false;
  for (bool has_changed = true; has_changed;)
  {
    // Others may only be skippable because the ones that use them are.
    std::vector<bool> is_necessary(m_groups.size());
    std::erase_if(m_relevant_uses, [&](u32 index) {
      const Use& use = m_uses[index];
      bool is_relevant = false;
      for (const u16 from : {use.from, use.also})
      {
        if (from == NO_PATH || FindOutermostSkippable(from, use.to) == NO_PATH)
          continue;
        is_relevant = true;
        if (const u16 to = FindOutermostSkippable(use.to, from); to != NO_PATH)
          is_necessary[m_states[to].group] = true;
      }
      return !is_relevant;
    });

    has_changed = false;
    for (size_t i = 0; i < m_groups.size(); ++i)
    {
      if (m_groups[i].verdict == Verdict::Skippable && !is_necessary[i] && IsSmall(m_groups[i]))
      {
        Exclude(static_cast<u16>(i), Verdict::Unimportant, {Reason::TooSmall});
        has_changed = has_excluded = true;
      }
    }
  }
  return has_excluded;
}

// --- Results ---

void DrawFunctions::FindSkippedPaths()
{
  // Calls come after the ones that they are a part of.
  for (size_t i = 1; i < m_paths.size(); ++i)
  {
    const u16 index = static_cast<u16>(i);
    PathState& state = m_states[i];
    state.outermost_skipped = m_states[m_paths[i].parent].outermost_skipped;
    if (state.outermost_skipped == NO_PATH && IsSkippable(index))
    {
      state.outermost_skipped = index;
      m_groups[state.group].is_outermost = true;
    }
  }
  for (Group& group : m_groups)
    group.is_small = IsSmall(group);
}

void DrawFunctions::FindUsersOfPreparations()
{
  for (const u32 index : m_relevant_uses)
  {
    const Use& use = m_uses[index];
    for (const u16 from : {use.from, use.also})
    {
      bool is_prepared = false;
      ForEachCaller(from, use.to, [&](u16 path) {
        is_prepared |= IsSkippable(path) && m_groups[m_states[path].group].Prepares();
      });
      if (!is_prepared)
        continue;
      const u16 user = FindOutermostSkippable(use.to, from);
      for (u16 path = use.to; user != NO_PATH; path = m_paths[path].parent)
      {
        if (IsSkippable(path))
          m_groups[m_states[path].group].needs_preparations = true;
        if (use.is_address)
          m_functions[m_states[path].function].needs_preparations = true;
        if (path == user)
          break;
      }
    }
  }
}

void DrawFunctions::DescribeFunctions()
{
  for (size_t i = 1; i < m_paths.size(); ++i)
  {
    const PathState& state = m_states[i];
    if (state.instructions == 0)
      continue;
    Function& function = m_functions[state.function];
    function.is_harmless &= !state.matters;
    if (state.outermost_skipped == NO_PATH)
      function.is_always_skipped = false;
    else
      function.pictures |= m_groups[m_states[state.outermost_skipped].group].pictures;
  }
  for (const Use& use : m_uses)
  {
    if (use.kind != UseKind::Result)
      continue;
    ForEachCaller(use.from, use.to,
                  [this](u16 path) { m_functions[m_states[path].function].has_result = true; });
  }
}

float DrawFunctions::ToPercent(u64 instructions) const
{
  return m_instructions == 0 ? 0 : static_cast<float>(instructions) * 100 / m_instructions;
}

DrawFunctions::Percentages DrawFunctions::GetPercentages() const
{
  Percentages result;
  for (size_t i = 1; i < m_paths.size(); ++i)
  {
    if (m_states[i].outermost_skipped != i)
      continue;
    const Group& group = m_groups[m_states[i].group];
    (group.Prepares() ? result.preparing[group.pictures] : result.drawing) +=
        ToPercent(m_states[i].instructions);
  }
  return result;
}

float DrawFunctions::Percentages::GetPreparing() const
{
  return std::accumulate(preparing.begin(), preparing.end(), 0.0f);
}

std::string DrawFunctions::DescribeCause(const Cause& cause) const
{
  static constexpr std::array<const char*, CallRecord::NUM_USE_KINDS> USE_NAMES = {
      "memory",     "result",     "vertex format", "same command",
      "game state", "last frame", "older frame"};
  static constexpr std::array<const char*, CallRecord::NUM_SIDE_EFFECTS> SIDE_EFFECT_NAMES = {
      "",       "interrupts",   "hardware",        "end of frame",
      "signal", "display list", "system register", "thread switch"};

  switch (cause.reason)
  {
  case Reason::Use:
  case Reason::State:
  {
    const Use& use = m_uses[cause.index];
    std::string text = fmt::format("{} {:08x} from {:08x}", USE_NAMES[static_cast<u32>(use.kind)],
                                   use.word * 4, m_paths[use.from].function);
    if (use.also != NO_PATH)
      fmt::format_to(std::back_inserter(text), " and {:08x}", m_paths[use.also].function);
    return text + fmt::format(" read at {:08x}", use.reader_pc);
  }
  case Reason::SideEffect:
  {
    const Path& path = m_paths[cause.index];
    return fmt::format("{} at {:08x}", SIDE_EFFECT_NAMES[static_cast<u32>(path.side_effect)],
                       path.side_effect_pc);
  }
  case Reason::NoEnd:
    return "doesn't end";
  case Reason::Seldom:
    return "not in every frame";
  case Reason::LaterPicture:
    return "for a later picture";
  case Reason::OtherCalls:
    return "others from there";
  case Reason::NoDraw:
    return "doesn't always draw";
  case Reason::NoPurpose:
    return "no purpose";
  case Reason::TooSmall:
    return "too small";
  case Reason::None:
    break;
  }
  return "unknown";
}

std::string DrawFunctions::Describe(float min_percent) const
{
  // Children in the order of their first calls.
  std::vector<std::vector<u16>> parts(m_paths.size());
  for (size_t i = m_paths.size() - 1; i != NO_PATH; --i)
  {
    if (m_states[i].instructions != 0 && ToPercent(m_states[i].instructions) >= min_percent)
      parts[m_paths[i].parent].push_back(static_cast<u16>(i));
  }

  std::string text;
  std::vector<u16> remaining = parts[NO_PATH];
  while (!remaining.empty())
  {
    const u16 index = remaining.back();
    remaining.pop_back();
    remaining.insert(remaining.end(), parts[index].begin(), parts[index].end());

    const Path& path = m_paths[index];
    const PathState& state = m_states[index];
    static constexpr std::array<const char*, 4> PREPARING = {"", " skipped (for this picture)",
                                                             " skipped (for the next picture)",
                                                             " skipped (for both pictures)"};
    const bool is_skipped = state.outermost_skipped != NO_PATH;
    const char* kind = "";
    if (IsSkippable(index))
    {
      const Group& group = m_groups[state.group];
      kind = group.Prepares() ? PREPARING[group.pictures] : " skipped";
    }
    else if (is_skipped)
      kind = " part";
    else if (!state.matters)
      kind = " harmless";
    else if ((path.flags & CallRecord::DRAWS) != 0)
      kind = " draws";
    else if ((path.flags & CallRecord::SENDS_COMMANDS) != 0)
      kind = " sends";
    fmt::format_to(std::back_inserter(text), "\n {} {:08x} {:.1f}% {:.1f}% {}x{}", path.depth,
                   path.function, ToPercent(state.instructions), ToPercent(path.instructions),
                   path.calls, kind);
    if (is_skipped)
      continue;
    if (state.matters)
    {
      if ((path.flags & CallRecord::DRAWS) != 0)
        text += ": " + DescribeCause(state.cause);
    }
    else if (state.group != NO_GROUP)
    {
      text += ": " + DescribeCause(m_group_causes[state.group]);
    }
  }
  return text;
}
}  // namespace DrawCode
