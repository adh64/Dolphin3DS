// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "CrossCall.h"

#include "Crash.h"
#include "Interrupts.h"
#include "Time.h"

namespace Firm
{
static volatile u32 s_joined;  // One bit per core.
static volatile u32 s_lock;
static volatile u32 s_pending;  // The cores that still have to run the function.
static void (*volatile s_function)(u32, u32);
static volatile u32 s_first;
static volatile u32 s_second;

void SendInterrupt(u32 id, u32 core_mask)
{
  SyncBarrier();
  Register(MPCORE_REGISTERS + 0x1F00) = core_mask << 16 | id;
}

void JoinCrossCalls()
{
  AtomicOr(&s_joined, 1u << GetCore());
}

void AnswerCrossCalls()
{
  const u32 bit = 1u << GetCore();
  if ((s_pending & bit) == 0)
    return;
  MemoryBarrier();
  s_function(s_first, s_second);
  SyncBarrier();
  AtomicAnd(&s_pending, ~bit);
}

void CallOnAllCores(void (*function)(u32, u32), u32 first, u32 second)
{
  const u32 state = DisableInterrupts();
  while (AtomicExchange(&s_lock, 1) != 0)
    AnswerCrossCalls();
  MemoryBarrier();

  const u32 others = s_joined & ~(1u << GetCore());
  s_function = function;
  s_first = first;
  s_second = second;
  MemoryBarrier();
  s_pending = others;
  if (others != 0)
    SendInterrupt(IPI_CROSS_CALL, others);
  function(first, second);
  // It's a matter of microseconds. A core that never answers has stopped with its interrupts off.
  // Without a message, the whole 3DS would just stand still then.
  const u64 start = GetTicks();
  while (s_pending != 0)
  {
    if (GetTicks() - start > 3ull * TICKS_PER_SECOND)
    {
      const u32 stuck = s_pending;
      const u32 core = stuck != 0 ? __builtin_ctz(stuck) : 0;
      Panic("A core doesn't answer", core << 16 | GetLastInterrupt(core));
    }
  }
  MemoryBarrier();
  s_lock = 0;
  SyncBarrier();
  RestoreInterrupts(state);
}
}  // namespace Firm
