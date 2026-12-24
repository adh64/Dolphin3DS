// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitArm11/LoopJobs.h"

#include <algorithm>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/PowerPC.h"

namespace LoopJobs
{
// An interrupt can come after the round in which the time slice ends. But if they are off, the rest
// of the loop is all that can run.
u32 GetRoundsInSlice(const PowerPC::PowerPCState& state, u32 rounds, u32 round_cycles)
{
  if (!state.msr.EE)
    return rounds;
  const u32 slice = static_cast<u32>(std::max<int>(state.downcount, 1));
  return std::min(rounds, (slice - 1) / round_cycles + 1);
}

u32 GetHostAddress(const MemoryAreas& memory, u32 address, u32 size)
{
  if (address % sizeof(u32) != 0)
    return 0;
  for (const Memory& area : memory)
  {
    const u32 offset = address - area.address;
    if (offset < area.size && size <= area.size - offset)
      return address + area.host_offset;
  }
  return 0;
}
}  // namespace LoopJobs
