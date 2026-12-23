// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/CTR/CacheTrial.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <utility>

#include <fmt/format.h>

#include "Common/CTR/Supervisor.h"

namespace Common::CTR
{
namespace
{
// How long to leave it at that after a trial, in intervals. The game may be doing something else by
// then.
constexpr u32 INTERVALS_BETWEEN_TRIALS = 1800;

// In the CPU's control register: the caches throw out one line after the other.
constexpr u32 ROUND_ROBIN = 1u << 14;

// Runs in supervisor mode. Returns the control register as it is afterwards.
__attribute__((noinline, target("arm"))) u32 ChangeRoundRobin(u32* round_robin)
{
  u32 control;
  asm volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(control));
  control = (control & ~ROUND_ROBIN) | *round_robin;
  asm volatile("mcr p15, 0, %0, c1, c0, 0\n"
               "mrc p15, 0, %0, c1, c0, 0"
               : "+r"(control)
               :
               : "memory");
  return control;
}

// False if this CPU can't do that.
bool SetRandom(bool is_random)
{
  u32 round_robin = is_random ? 0 : ROUND_ROBIN;
  return (CallSupervisor(&ChangeRoundRobin, &round_robin) & ROUND_ROBIN) == round_robin;
}
}  // namespace

void SettingComparison::Add(u64 instructions, u64 cycles)
{
  if (IsDone())
    return;
  // The logarithm, so that both directions count the same.
  const float time =
      std::log(static_cast<float>(cycles + 1) / static_cast<float>(instructions + 1));
  if (m_num_intervals % 2 == 0)
    m_first = time;
  else
    m_changes[m_num_pairs++] = IsSecond() ? time - m_first : m_first - time;
  ++m_num_intervals;
}

// The mean of the middle half. The rest is where something else happened in one of the intervals,
// such as the start of a new scene.
SettingComparison::Result SettingComparison::GetResult() const
{
  std::array<float, std::tuple_size_v<decltype(m_changes)>> changes = m_changes;
  const auto end = changes.begin() + m_num_pairs;
  std::sort(changes.begin(), end);
  const u32 quarter = m_num_pairs / 4;
  const u32 half = m_num_pairs - 2 * quarter;
  if (half == 0)
    return {};
  const float mean = std::accumulate(changes.begin() + quarter, end - quarter, 0.0f) / half;
  // For normally distributed changes, the middle half is 1.35 standard deviations wide, and this
  // mean is 1.09 times as uncertain as that of all.
  const float width = changes[quarter + half - 1] - changes[quarter];
  return {std::exp(mean) - 1.0f,
          width / 1.35f * 1.09f / std::sqrt(static_cast<float>(m_num_pairs))};
}

void CacheTrial::Stop()
{
  Choose(false);
  *this = {};
}

void CacheTrial::Choose(bool is_random)
{
  if (std::exchange(m_is_random, is_random) != is_random)
    SetRandom(is_random);
}

std::string CacheTrial::OnInterval(u64 instructions, u64 cycles)
{
  switch (m_state)
  {
  case State::Impossible:
    return "";
  case State::Waiting:
    if (--m_intervals_left != 0)
      return "";
    // Whether it can be changed at all, and put back again.
    if (!HasSupervisor() || !SetRandom(true) || !SetRandom(false))
    {
      m_state = State::Impossible;
      return "they can't throw out random lines";
    }
    m_state = State::Running;
    m_comparison = {};
    m_is_random = false;
    return "";
  case State::Running:
    m_comparison.Add(instructions, cycles);
    break;
  }

  if (!m_comparison.IsDone())
  {
    Choose(m_comparison.IsSecond());
    return "";
  }
  const SettingComparison::Result result = m_comparison.GetResult();
  Choose(result.change < 0);
  m_state = State::Waiting;
  m_intervals_left = INTERVALS_BETWEEN_TRIALS;
  return fmt::format("if they throw out random lines instead of one after the other, instructions "
                     "take {:+.1f}% time (+-{:.1f}%). From now on: {}",
                     result.change * 100.0f, result.error * 100.0f,
                     m_is_random ? "random" : "one after the other");
}
}  // namespace Common::CTR
