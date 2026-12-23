// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/CTR/CodeMemory.h"

#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/Supervisor.h"
#include "Common/Logging/Log.h"

namespace Common::CTR
{
// Runs in supervisor mode: drain the write buffer, invalidate the whole instruction cache and the
// branch target cache, then flush the prefetch buffer. (The same sequence ctr64 uses on hardware.)
static __attribute__((noinline, target("arm"))) u32 InvalidateICacheCallback(void*)
{
  const u32 zero = 0;
  asm volatile("mcr p15, 0, %0, c7, c10, 4\n"
               "mcr p15, 0, %0, c7, c5, 0\n"
               "mcr p15, 0, %0, c7, c5, 6\n"
               "mcr p15, 0, %0, c7, c10, 4\n"
               "mcr p15, 0, %0, c7, c5, 4\n"
               :
               : "r"(zero)
               : "memory");
  return 0;
}

static void InvalidateICache()
{
  CallSupervisor<void>(&InvalidateICacheCallback, nullptr);
}

// SVC 0x93, InvalidateInstructionCacheRange: Luma3DS and the 3DS emulators implement it.
static void InvalidateICacheRange(u32 address, u32 size)
{
  register u32 r0 asm("r0") = address;
  register u32 r1 asm("r1") = size;
  asm volatile("svc 0x93" : "+r"(r0) : "r"(r1) : "r2", "r3", "r12", "memory");
}

void FlushCode(const void* begin, const void* end)
{
  const u32 start = reinterpret_cast<u32>(begin) & ~31U;
  const u32 stop = (reinterpret_cast<u32>(end) + 31U) & ~31U;
  if (stop <= start)
    return;
  svcFlushProcessDataCache(CUR_PROCESS_HANDLE, start, stop - start);
  if (HasSupervisor())
    InvalidateICache();
  else
    InvalidateICacheRange(start, stop - start);
}

void FlushCodeLines(u8* const* lines, size_t count)
{
  if (count == 0)
    return;
  for (size_t i = 0; i < count; ++i)
    svcFlushProcessDataCache(CUR_PROCESS_HANDLE, reinterpret_cast<u32>(lines[i]) & ~31U, 32);
  if (HasSupervisor())
  {
    InvalidateICache();
    return;
  }
  for (size_t i = 0; i < count; ++i)
    InvalidateICacheRange(reinterpret_cast<u32>(lines[i]) & ~31U, 32);
}

static bool RunsCode(u8* begin)
{
  // mov r0, #42 ; bx lr. Then the same instruction rewritten to mov r0, #43, to check that the
  // instruction cache really sees new code.
  volatile u32* const code = reinterpret_cast<volatile u32*>(begin);
  code[0] = 0xE3A0002A;
  code[1] = 0xE12FFF1E;
  FlushCode(begin, begin + 8);
  const int first = CallCode<int>(begin);
  code[0] = 0xE3A0002B;
  FlushCode(begin, begin + 8);
  const int second = CallCode<int>(begin);
  code[0] = 0;
  code[1] = 0;
  FlushCode(begin, begin + 8);
  if (first == 42 && second == 43)
    return true;
  ERROR_LOG_FMT(DYNA_REC, "Generated code returned {} and {}, expected 42 and 43", first, second);
  return false;
}

bool MakeExecutable(u8* begin, size_t size)
{
  Handle process = 0;
  Result result = svcDuplicateHandle(&process, CUR_PROCESS_HANDLE);
  if (R_SUCCEEDED(result))
  {
    result = svcControlProcessMemory(process, reinterpret_cast<u32>(begin), 0, size, MEMOP_PROT,
                                     MEMPERM_READ | MEMPERM_WRITE | MEMPERM_EXECUTE);
    // A handle to our own process must not stay open: the process would hold a reference to
    // itself and never be destroyed after it exits.
    svcCloseHandle(process);
  }
  if (R_FAILED(result))
  {
    ERROR_LOG_FMT(DYNA_REC, "Could not make {} KiB of memory executable ({:08x})", size / 1024,
                  static_cast<u32>(result));
    return false;
  }
  const bool works = RunsCode(begin);
  NOTICE_LOG_FMT(DYNA_REC, "{} KiB for generated code: {} ({} cache maintenance)", size / 1024,
                 works ? "ready" : "not usable", HasSupervisor() ? "Luma3DS" : "SVC 0x93");
  return works;
}
}  // namespace Common::CTR
