// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// How JitArm11's own code for loops of games works. (KnownLoops.h has the loops.)
//
// These loops send one sample of a sound after the other through a long chain of computations, each
// of which needs the last one's result. The console's CPU has it after three or four cycles, but
// the 3DS's needs eight. So such a loop takes ten times as long here, most of which goes into
// waiting.
//
// The code here does the same as the loop, to the last bit, but in another order: all samples go
// through one stage before the next one begins. Then the results that the next computation needs
// are those of other samples, and four of them at a time leave hardly any cycle unused. A delay
// line that ends splits a stage's work into two jobs. C++ makes the list of jobs, and generated
// code works on them (see LoopStages.h): in the CPU's big-endian mode, like the JIT's other code,
// as all samples are in the guest's memory.

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <initializer_list>
#include <span>

#include "Common/CommonTypes.h"
#include "Common/SmallVector.h"

namespace PowerPC
{
struct PowerPCState;
}

namespace LoopJobs
{
constexpr u32 SAMPLE_SIZE = sizeof(u32);

// A part of a stage: where its code is, and what that gets in r0-r3 and r6-r12.
struct Job
{
  std::array<u32, 11> registers;
  const u8* code;
};

// What code of our own can do for a loop now.
struct Work
{
  const Job* jobs = nullptr;  // nullptr: nothing, so the usual code has to go on.
  u32 rounds = 0;             // That's how many rounds of the loop the jobs are.
};

inline u32 ToU32(const void* pointer)
{
  return static_cast<u32>(reinterpret_cast<uintptr_t>(pointer));
}

template <size_t MAX_JOBS>
class JobList
{
public:
  void Clear() { m_count = 0; }

  // r0 and so on get these. All stages have the number of samples and what they multiply by in the
  // same places.
  void Add(const u8* code, u32 count, const void* factors, std::initializer_list<u32> registers)
  {
    Job& job = m_jobs[m_count++];
    const auto next = std::ranges::copy(registers, job.registers.begin()).out;
    std::fill(next, job.registers.end() - 2, 0);
    job.registers[job.registers.size() - 2] = ToU32(factors);
    job.registers[job.registers.size() - 1] = count;
    job.code = code;
  }

  const Job* GetFirst() const { return m_jobs.data(); }

private:
  std::array<Job, MAX_JOBS> m_jobs;
  u32 m_count = 0;
};

// How long the console needs for a round of a loop, and for what's only in some of them.
struct Cycles
{
  u16 round;
  u16 pre_delay = 0;
  u16 inputs = 0;
  u16 outputs = 0;
};

// How many of these rounds the loop can do until something else gets its turn.
u32 GetRoundsInSlice(const PowerPC::PowerPCState& state, u32 rounds, u32 round_cycles);

// --- The guest's memory ---

struct Memory
{
  u32 address;
  u32 size;
  u32 host_offset;  // (host address) - (guest address)
  bool operator==(const Memory&) const = default;
};
using MemoryAreas = std::array<Memory, 2>;

// The host address of something, or 0 if it isn't in one of these areas.
u32 GetHostAddress(const MemoryAreas& memory, u32 address, u32 size);

template <typename T>
T* GetPointer(const MemoryAreas& memory, u32 address)
{
  return reinterpret_cast<T*>(uintptr_t{GetHostAddress(memory, address, sizeof(T))});
}

inline bool Overlap(u32 begin, u32 size, u32 other_begin, u32 other_size)
{
  return begin - other_begin < other_size || other_begin - begin < size;
}

// Parts of the memory that must not overlap with each other.
template <size_t MAX_PARTS>
class SeparateParts
{
public:
  explicit SeparateParts(const MemoryAreas& memory) : m_memory(memory) {}

  // Returns the host address, or 0 if it can't be one of them.
  u32 Add(u32 address, u32 size)
  {
    const u32 host_address = GetHostAddress(m_memory, address, size);
    if (host_address == 0 || std::ranges::any_of(m_parts, [&](const Part& part) {
          return Overlap(address, size, part.address, part.size);
        }))
    {
      return 0;
    }
    m_parts.push_back({address, size});
    return host_address;
  }

  template <typename T>
  T* Add(u32 address)
  {
    return reinterpret_cast<T*>(uintptr_t{Add(address, sizeof(T))});
  }

private:
  struct Part
  {
    u32 address;
    u32 size;
  };

  const MemoryAreas& m_memory;
  Common::SmallVector<Part, MAX_PARTS> m_parts;
};

// --- Delay lines ---

// Where a stage is in one.
struct Position
{
  u32 value = 0;
  u32 length = ~0U;
};

template <size_t COUNT>
using Positions = std::array<Position, COUNT>;

inline bool AreValid(std::span<const Position> positions)
{
  return std::ranges::all_of(
      positions, [](const Position& position) { return position.value < position.length; });
}

// Calls function(first sample, number of samples) for all of them, where in between a line ends.
// Moves the positions on, and returns how many ends there were.
template <typename Function>
u32 ForEachPart(std::span<Position> positions, u32 samples, Function function)
{
  u32 ends = 0;
  for (u32 sample = 0; sample < samples;)
  {
    u32 count = samples - sample;
    for (const Position& position : positions)
      count = std::min(count, position.length - position.value);
    function(sample, count);
    sample += count;
    for (Position& position : positions)
    {
      position.value += count;
      if (position.value == position.length)
      {
        position.value = 0;
        ++ends;
      }
    }
  }
  return ends;
}
}  // namespace LoopJobs
