// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/CTR/CodeMemory.h"

#include <array>

#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/Supervisor.h"
#include "Common/Logging/Log.h"

namespace Common::CTR
{
constexpr u32 LINE_SIZE = 32;

// Whether FlushLinesCallback() may be used. MakeExecutable() finds out if it works.
static bool s_flushes_lines = false;

struct NewCode
{
  // The start of the first line, and the end of the last one.
  u32 begin;
  u32 end;
  std::span<u8* const> patches;
};

// Runs in supervisor mode: cleans the code's lines in the data cache, so that they get to the L2
// cache, where instructions come from, and invalidates them in the instruction cache. The rest of
// both stays as it is.
static __attribute__((noinline, target("arm"))) u32 FlushLinesCallback(const NewCode* code)
{
  const u32 zero = 0;
  const auto clean = [](u32 line) {
    asm volatile("mcr p15, 0, %0, c7, c10, 1" : : "r"(line) : "memory");
  };
  const auto invalidate = [](u32 line) {
    asm volatile("mcr p15, 0, %0, c7, c5, 1" : : "r"(line) : "memory");
  };

  for (u32 line = code->begin; line < code->end; line += LINE_SIZE)
    clean(line);
  for (const u8* const patch : code->patches)
    clean(reinterpret_cast<u32>(patch) & ~(LINE_SIZE - 1));
  // Wait until that's done.
  asm volatile("mcr p15, 0, %0, c7, c10, 4" : : "r"(zero) : "memory");

  for (u32 line = code->begin; line < code->end; line += LINE_SIZE)
    invalidate(line);
  for (const u8* const patch : code->patches)
    invalidate(reinterpret_cast<u32>(patch) & ~(LINE_SIZE - 1));
  // Forget where branches lead, wait again, and forget the instructions that are next.
  asm volatile("mcr p15, 0, %0, c7, c5, 6\n"
               "mcr p15, 0, %0, c7, c10, 4\n"
               "mcr p15, 0, %0, c7, c5, 4\n"
               :
               : "r"(zero)
               : "memory");
  return 0;
}

// Runs in supervisor mode: the first half of FlushLinesCallback().
static __attribute__((noinline, target("arm"))) u32 CleanLinesCallback(const NewCode* code)
{
  const u32 zero = 0;
  for (u32 line = code->begin; line < code->end; line += LINE_SIZE)
    asm volatile("mcr p15, 0, %0, c7, c10, 1" : : "r"(line) : "memory");
  asm volatile("mcr p15, 0, %0, c7, c10, 4" : : "r"(zero) : "memory");
  return 0;
}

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

void CleanCode(const void* begin, const void* end)
{
  const u32 start = reinterpret_cast<u32>(begin) & ~(LINE_SIZE - 1);
  const u32 stop = (reinterpret_cast<u32>(end) + LINE_SIZE - 1) & ~(LINE_SIZE - 1);
  if (stop <= start)
    return;
  if (s_flushes_lines)
  {
    const NewCode code{start, stop, {}};
    CallSupervisor(&CleanLinesCallback, &code);
  }
  else
  {
    svcFlushProcessDataCache(CUR_PROCESS_HANDLE, start, stop - start);
  }
}

void FlushCode(const void* begin, const void* end, std::span<u8* const> patches)
{
  // Beyond this, it's faster to invalidate everything.
  constexpr u32 MAX_BYTES = 0x8000;
  constexpr size_t MAX_PATCHES = 0x800;

  const u32 start = reinterpret_cast<u32>(begin) & ~(LINE_SIZE - 1);
  const u32 stop = (reinterpret_cast<u32>(end) + LINE_SIZE - 1) & ~(LINE_SIZE - 1);
  if (stop <= start && patches.empty())
    return;
  if (s_flushes_lines && stop - start <= MAX_BYTES && patches.size() <= MAX_PATCHES)
  {
    const NewCode code{start, stop, patches};
    CallSupervisor(&FlushLinesCallback, &code);
    return;
  }

  // These take a few microseconds each, as the other cores have to do the same.
  if (stop > start)
    svcFlushProcessDataCache(CUR_PROCESS_HANDLE, start, stop - start);
  for (const u8* const patch : patches)
  {
    svcFlushProcessDataCache(CUR_PROCESS_HANDLE, reinterpret_cast<u32>(patch) & ~(LINE_SIZE - 1),
                             LINE_SIZE);
  }
  if (HasSupervisor())
  {
    InvalidateICache();
    return;
  }
  if (stop > start)
    InvalidateICacheRange(start, stop - start);
  for (const u8* const patch : patches)
    InvalidateICacheRange(reinterpret_cast<u32>(patch) & ~(LINE_SIZE - 1), LINE_SIZE);
}

// Whether new code runs, and rewritten code in its new form.
static bool RunsCode(u8* begin)
{
  constexpr u32 NOP = 0xE1A00000;         // mov r0, r0
  constexpr u32 SET_RESULT = 0xE3A00000;  // mov r0, #value
  constexpr u32 ADD_RESULT = 0xE2800000;  // add r0, r0, #value
  constexpr u32 RETURN = 0xE12FFF1E;      // bx lr
  // Three lines, and there is something to patch in the first and the last one.
  constexpr u32 LAST = 23;
  volatile u32* const code = reinterpret_cast<volatile u32*>(begin);
  u8* const end = begin + (LAST + 1) * sizeof(u32);
  const std::array<u8*, 2> patches = {begin, end - 2 * sizeof(u32)};

  bool ok = true;
  const auto expect = [&](int expected) {
    const int result = CallCode<int>(begin);
    if (result == expected)
      return;
    ERROR_LOG_FMT(DYNA_REC, "Generated code returned {}, expected {}", result, expected);
    ok = false;
  };
  // What was written before must not turn up again later, either.
  for (u32 round = 0; round < 3; ++round)
  {
    code[0] = SET_RESULT | 40;
    for (u32 i = 1; i < LAST - 1; ++i)
      code[i] = NOP;
    code[LAST - 1] = ADD_RESULT | (2 + round);
    code[LAST] = RETURN;
    FlushCode(begin, end);
    expect(42 + round);
    code[0] = SET_RESULT | 50;
    code[LAST - 1] = ADD_RESULT | (3 + round);
    FlushCode(nullptr, nullptr, patches);
    expect(53 + round);
  }

  for (u32 i = 0; i <= LAST; ++i)
    code[i] = 0;
  FlushCode(begin, end);
  return ok;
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
  s_flushes_lines = HasSupervisor();
  bool works = RunsCode(begin);
  if (!works && s_flushes_lines)
  {
    s_flushes_lines = false;
    works = RunsCode(begin);
  }
  NOTICE_LOG_FMT(DYNA_REC, "{} KiB for generated code: {} ({})", size / 1024,
                 works ? "ready" : "not usable",
                 s_flushes_lines ? "flushes lines" :
                 HasSupervisor() ? "flushes everything" :
                                   "without Luma3DS");
  return works;
}
}  // namespace Common::CTR
