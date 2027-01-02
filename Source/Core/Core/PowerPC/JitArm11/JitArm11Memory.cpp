// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitArm11/JitArm11Memory.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <string>

#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/CTRMemory.h"
#include "Common/CTR/CodeMemory.h"
#include "Common/CTR/Firm.h"
#include "Common/CommonPaths.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Common/Swap.h"

namespace JitArm11Memory
{
// The code region lives in .bss, like the dynarecs of other 3DS homebrew: the kernel then maps
// it with the app, and Luma3DS lets the app make those pages executable.
// 8 MiB hold roughly half a million compiled PowerPC instructions. Once they are full, the oldest
// blocks make room for new ones, and those that still run have to be compiled again.
constexpr size_t CODE_REGION_SIZE = 8 * 1024 * 1024;
// This section has no place in the linker script, so it ends up behind everything else.
[[gnu::section(".sbss.code_region")]] alignas(4096) static u8 s_code_region[CODE_REGION_SIZE];

// The bare metal version has memory to spare, and large games compile more than 8 MiB again and
// again. There, the region goes on behind the program, as far as branches from its end still reach
// the program's start.
constexpr uintptr_t PROGRAM_START = 0x00100000;
constexpr size_t BRANCH_REACH = 32 * 1024 * 1024;
static size_t s_region_size = CODE_REGION_SIZE;
static size_t s_hot_size = CODE_REGION_SIZE / 4;

static bool s_initialized = false;
static bool s_usable = false;

void FlushCode(const void* begin, const void* end, std::span<u8* const> patches)
{
  Common::CTR::FlushCode(begin, end, patches);
}

void CleanCode(const void* begin, const void* end)
{
  Common::CTR::CleanCode(begin, end);
}

void* AllocateTable(size_t size)
{
  return Common::CTR::AllocateLargeBlock(size);
}

void FreeTable(void* table)
{
  Common::CTR::FreeLargeBlock(table);
}

bool IsEndiannessKept(u8* code)
{
  // Stays big-endian for about 25 ms, while interrupts and other threads come in between, and
  // returns whether the CPU still is.
  static constexpr u32 SPIN[] = {
      0xF1010200,  // setend be
      0xE2500001,  // subs r0, r0, #1
      0x1AFFFFFD,  // bne to the subs
      0xE10F0000,  // mrs r0, cpsr
      0xF1010000,  // setend le
      0xE12FFF1E,  // bx lr
  };
  constexpr u32 CPSR_E = 1U << 9;
  std::memcpy(code, SPIN, sizeof(SPIN));
  FlushCode(code, code + sizeof(SPIN));
  return (Common::CTR::CallCode<u32>(code, 10'000'000U) & CPSR_E) != 0;
}

u8* GetCodeRegion(size_t* size, size_t* hot_size)
{
  if (!s_initialized)
  {
    s_initialized = true;
    s_usable = Common::CTR::MakeExecutable(s_code_region, CODE_REGION_SIZE);
    if (s_usable && Common::CTR::Firm::IsBareMetal())
    {
      u8* const end = s_code_region + CODE_REGION_SIZE;
      const uintptr_t start = reinterpret_cast<uintptr_t>(end);
      constexpr uintptr_t LIMIT = PROGRAM_START + BRANCH_REACH;
      constexpr size_t OUT_OF_REACH = 4096;
      if (start < LIMIT && Common::CTR::Firm::AllocateCode(end, LIMIT - start))
      {
        // What runs most goes into the memory that the GPU and the screens leave alone.
        s_region_size += LIMIT - start - OUT_OF_REACH;
        s_hot_size = Common::CTR::Firm::EXTRA_MEMORY_SIZE - OUT_OF_REACH;
      }
      else
        WARN_LOG_FMT(DYNA_REC, "No more memory for code behind {:08x}", start);
    }
  }
  if (!s_usable)
    return nullptr;
  *size = s_region_size;
  *hot_size = s_hot_size;
  return s_code_region;
}

// --- Data aborts ---

// What the thread local storage says about exceptions: the handler, its stack, and where it finds
// what the system knows about the exception.
struct ExceptionSettings
{
  std::array<u32, 3> words{};
};
constexpr u32 TLS_EXCEPTION_HANDLER = 0x40;

static FindExitFunction s_find_exit = nullptr;
static void* s_find_exit_context = nullptr;
static ExceptionSettings s_old_settings;
static ExceptionSettings s_settings;
constexpr size_t HANDLER_STACK_SIZE = 4096;
// (Luma3DS wants the address of the top to be in there, too.)
alignas(8) static std::array<u8, HANDLER_STACK_SIZE + 64> s_handler_stack;

static ExceptionSettings GetExceptionSettings()
{
  ExceptionSettings settings;
  std::memcpy(&settings, static_cast<const u8*>(getThreadLocalStorage()) + TLS_EXCEPTION_HANDLER,
              sizeof(settings));
  return settings;
}

static void SetExceptionSettings(const ExceptionSettings& settings)
{
  std::memcpy(static_cast<u8*>(getThreadLocalStorage()) + TLS_EXCEPTION_HANDLER, &settings,
              sizeof(settings));
  __dsb();
}

extern "C" {
// The system goes on here with a thread that raised an exception.
void JitArm11ExceptionEntry(ERRF_ExceptionInfo* info, CpuRegisters* registers);
// Returns where the thread goes on. nullptr: with JitArm11ThreadRegisters.
const u8* JitArm11HandleException(const ERRF_ExceptionInfo* info, const CpuRegisters* registers);
// r0-r12, lr and pc, as the thread will load them.
std::array<u32, 15> JitArm11ThreadRegisters;
}

static_assert(offsetof(CpuRegisters, sp) == 52 && offsetof(CpuRegisters, lr) == 56 &&
              offsetof(CpuRegisters, pc) == 60 && offsetof(CpuRegisters, cpsr) == 64);
static_assert(offsetof(ERRF_ExceptionInfo, fsr) == 4);
constexpr u32 CPSR_THUMB = 1U << 5;
constexpr u32 CPSR_BIG_ENDIAN = 1U << 9;

// r4 is where the C++ code leaves it. d8-d15 are, too.
asm(R"(
  .section .text.JitArm11ExceptionEntry, "ax", %progbits
  .arm
  .balign 4
  .global JitArm11ExceptionEntry
  .type JitArm11ExceptionEntry, %function
JitArm11ExceptionEntry:
  setend le
  bic sp, sp, #7
  mov r4, r1
  vpush {d0-d7}
  bl JitArm11HandleException
  vpop {d0-d7}
  ldr sp, [r4, #52]
  cmp r0, #0
  beq 1f
  ldr lr, [r4, #56]
  add r1, r4, #16
  ldm r1, {r4-r12}
  setend be
  bx r0
1:
  ldr r0, [r4, #64]
  ldr lr, =JitArm11ThreadRegisters
  tst r0, #0x200
  beq 2f
  msr cpsr_fs, r0
  setend be
  ldm lr, {r0-r12, lr, pc}
2:
  msr cpsr_fs, r0
  ldm lr, {r0-r12, lr, pc}
  .ltorg
  .size JitArm11ExceptionEntry, . - JitArm11ExceptionEntry
  .previous
)");

const u8* JitArm11HandleException(const ERRF_ExceptionInfo* info, const CpuRegisters* registers)
{
  // Whatever goes wrong in here is for the system, and so is what this doesn't know.
  SetExceptionSettings(s_old_settings);
  if (info->type == ERRF_EXCEPTION_DATA_ABORT)
  {
    if (const u8* const exit =
            s_find_exit(s_find_exit_context, reinterpret_cast<const u8*>(registers->pc)))
    {
      SetExceptionSettings(s_settings);
      return exit;
    }
  }

  // The instruction runs again, with everything as it was. What the system then writes about its
  // exception is right.
  std::memcpy(JitArm11ThreadRegisters.data(), registers->r, sizeof(registers->r));
  JitArm11ThreadRegisters[13] = registers->lr;
  JitArm11ThreadRegisters[14] = registers->pc | ((registers->cpsr & CPSR_THUMB) != 0 ? 1 : 0);
  if ((registers->cpsr & CPSR_BIG_ENDIAN) != 0)
  {
    for (u32& value : JitArm11ThreadRegisters)
      value = Common::swap32(value);
  }
  return nullptr;
}

void StartCatchingAborts(FindExitFunction find_exit, void* context)
{
  s_find_exit = find_exit;
  s_find_exit_context = context;
  s_old_settings = GetExceptionSettings();
  threadOnException(&JitArm11ExceptionEntry, s_handler_stack.data() + HANDLER_STACK_SIZE,
                    WRITE_DATA_TO_HANDLER_STACK);
  s_settings = GetExceptionSettings();
}

void StopCatchingAborts()
{
  SetExceptionSettings(s_old_settings);
}

static std::string GetTestMarker()
{
  return File::GetUserPath(D_CONFIG_IDX) + "Dolphin3DS.abort-test";
}

bool BeginRiskyTest()
{
  const std::string marker = GetTestMarker();
  return !File::Exists(marker) && File::CreateEmptyFile(marker);
}

void EndRiskyTest()
{
  File::Delete(GetTestMarker());
}

bool IsUnmapped(u32 address, u32 size)
{
  // From here on, only the system has memory.
  constexpr u64 APP_END = 0x40000000;
  const u64 end = std::min<u64>(u64{address} + size, APP_END);
  for (u64 next = address; next < end;)
  {
    MemInfo info{};
    PageInfo page{};
    if (R_FAILED(svcQueryMemory(&info, &page, static_cast<u32>(next))) ||
        info.state != MEMSTATE_FREE || info.size == 0)
    {
      return false;
    }
    next = u64{info.base_addr} + info.size;
  }
  return true;
}
}  // namespace JitArm11Memory
