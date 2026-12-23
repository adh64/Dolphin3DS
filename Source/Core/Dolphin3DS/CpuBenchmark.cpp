// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/CpuBenchmark.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <initializer_list>
#include <span>
#include <string>
#include <thread>
#include <utility>

#include <fmt/format.h>

#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/CTRMemory.h"
#include "Common/CTR/CodeMemory.h"
#include "Common/CTR/Cores.h"
#include "Common/CTR/Supervisor.h"
#include "Common/CommonPaths.h"
#include "Common/CommonTypes.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Core/PowerPC/JitArm11/JitArm11Memory.h"

// The code to measure. Each function repeats it for a number of rounds (r0), gets up to two
// pointers (r1 and r2), and returns r1. All floating-point registers start as 1.0 (as double
// numbers: half of the singles are 0, and the others 1.875).
asm(R"(
  .syntax unified
  .arm
  .section .text.CpuBenchmark, "ax", %progbits

  .macro BENCHMARK name
  .align 5
  .type CpuBenchmark_\name, %function
CpuBenchmark_\name:
  push {r3-r11, lr}
  vpush {d8-d15}
  mov r4, #0
  mov r3, #0x3FC00000
  orr r3, r3, #0x300000
  .irp number, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
  vmov d\number, r4, r3
  .endr
  mov r3, #1
1:
  .endm

  .macro END
  subs r0, r0, #1
  bne 1b
  mov r0, r1
  vpop {d8-d15}
  pop {r3-r11, pc}
  .endm

  @ ---- Integers ----

  BENCHMARK add
  .rept 64
  add r3, r3, #1
  .endr
  END

  BENCHMARK add_shifted
  .rept 64
  add r3, r3, r3, lsl #3
  .endr
  END

  BENCHMARK mul_chain
  .rept 32
  mul r3, r4, r3
  .endr
  END

  BENCHMARK mul
  .rept 8
  mul r6, r3, r3
  mul r7, r3, r3
  mul r8, r3, r3
  mul r9, r3, r3
  .endr
  END

  BENCHMARK umull
  .rept 16
  umull r6, r7, r3, r3
  umull r8, r9, r3, r3
  .endr
  END

  BENCHMARK ssat_chain
  .rept 32
  ssat r3, #16, r3
  .endr
  END

  BENCHMARK rev_chain
  .rept 32
  rev r3, r3
  .endr
  END

  BENCHMARK setend
  .rept 16
  setend be
  setend le
  .endr
  END

  BENCHMARK flags
  .rept 16
  mrs r6, cpsr
  msr cpsr_f, r6
  .endr
  END

  @ ---- Loads and stores ----

  BENCHMARK load_chain
  .rept 64
  ldr r1, [r1]
  .endr
  END

  BENCHMARK load
  .rept 16
  ldr r6, [r1]
  ldr r7, [r1, #4]
  ldr r8, [r1, #8]
  ldr r9, [r1, #12]
  .endr
  END

  BENCHMARK load_shifted
  .rept 16
  ldr r6, [r1, r4, lsl #3]
  ldr r7, [r1, r4, lsl #3]
  ldr r8, [r1, r4, lsl #3]
  ldr r9, [r1, r4, lsl #3]
  .endr
  END

  BENCHMARK load_half
  .rept 16
  ldrh r6, [r1]
  ldrh r7, [r1, #4]
  ldrh r8, [r1, #8]
  ldrh r9, [r1, #12]
  .endr
  END

  BENCHMARK load_unaligned
  .rept 16
  ldr r6, [r1, #1]
  ldr r7, [r1, #9]
  .endr
  END

  BENCHMARK load_split
  .rept 16
  ldr r6, [r1, #6]
  ldr r7, [r1, #14]
  .endr
  END

  BENCHMARK load_use
  .rept 32
  ldr r6, [r1]
  add r3, r3, r6
  .endr
  END

  BENCHMARK load_two
  .rept 16
  ldrd r6, r7, [r1]
  ldrd r8, r9, [r1, #8]
  .endr
  END

  BENCHMARK load_eight
  .rept 16
  ldmia r1, {r4-r11}
  .endr
  END

  BENCHMARK store
  .rept 64
  str r3, [r1]
  .endr
  END

  BENCHMARK store_two
  .rept 32
  strd r6, r7, [r1]
  .endr
  END

  BENCHMARK store_eight
  .rept 16
  stmia r1, {r4-r11}
  .endr
  END

  @ Loads of what was stored this many instructions before.
  .macro LOAD_STORED name, distance
  BENCHMARK \name
  .rept 16
  str r3, [r1]
  .rept \distance
  add r4, r4, #1
  .endr
  ldr r3, [r1]
  .endr
  END
  .endm
  LOAD_STORED load_stored, 0
  LOAD_STORED load_stored_4, 4
  LOAD_STORED load_stored_16, 16

  @ ---- Branches ----

  @ (Within a round, the flags are those of the subs at its end: not zero.)
  BENCHMARK jump
  .rept 64
  b 2f
  nop
2:
  .endr
  END

  BENCHMARK jump_many
  .rept 512
  b 2f
  nop
2:
  .endr
  END

  BENCHMARK no_jump
  .rept 64
  beq 3f
  .endr
3:
  END

  @ In the code of the JIT, there are other instructions between the jumps. The next ones are at the
  @ start of a line then.
  .macro JUMP_AFTER_ADD name, count, jump
  BENCHMARK \name
  .align 5
  .rept \count
  .rept 6
  add r3, r3, #1
  .endr
  \jump 2f
  nop
2:
  .endr
  END
  .endm
  JUMP_AFTER_ADD add_jump, 64, b
  JUMP_AFTER_ADD add_jump_many, 256, b
  JUMP_AFTER_ADD add_jump_if, 256, bne
  JUMP_AFTER_ADD add_no_jump, 256, beq

  @ Random directions: a jump over an instruction, half of the time.
  BENCHMARK jump_random
  ldr r6, =0xEDB88320
  .rept 32
  lsrs r3, r3, #1
  eorcs r3, r3, r6
  bcs 2f
  nop
2:
  .endr
  END

  @ The same without the branch.
  BENCHMARK no_jump_random
  ldr r6, =0xEDB88320
  .rept 32
  lsrs r3, r3, #1
  eorcs r3, r3, r6
  nop
  nop
  .endr
  END

  .align 5
CpuBenchmark_Return:
  bx lr
  .align 5
CpuBenchmark_PushAndReturn:
  push {r3, lr}
  pop {r3, pc}

  BENCHMARK call
  .rept 32
  bl CpuBenchmark_Return
  .endr
  END

  BENCHMARK call_push
  .rept 32
  bl CpuBenchmark_PushAndReturn
  .endr
  END

  BENCHMARK jump_register
  .rept 32
  add r6, pc, #0
  bx r6
  .endr
  END

  BENCHMARK jump_loaded
  .rept 32
  ldr pc, [pc, #-4]
  .word . + 4
  .endr
  END

  .ltorg

  @ ---- Floating point ----

  BENCHMARK float_add_chain
  .rept 32
  vadd.f32 s4, s4, s0
  .endr
  END

  BENCHMARK float_add
  .rept 4
  vadd.f32 s4, s0, s1
  vadd.f32 s5, s0, s1
  vadd.f32 s6, s0, s1
  vadd.f32 s7, s0, s1
  vadd.f32 s8, s0, s1
  vadd.f32 s9, s0, s1
  vadd.f32 s10, s0, s1
  vadd.f32 s11, s0, s1
  .endr
  END

  BENCHMARK float_mla_chain
  .rept 32
  vmla.f32 s4, s0, s1
  .endr
  END

  BENCHMARK float_mla
  .rept 4
  vmla.f32 s4, s0, s1
  vmla.f32 s5, s0, s1
  vmla.f32 s6, s0, s1
  vmla.f32 s7, s0, s1
  vmla.f32 s8, s0, s1
  vmla.f32 s9, s0, s1
  vmla.f32 s10, s0, s1
  vmla.f32 s11, s0, s1
  .endr
  END

  @ Four products with each instruction.
  BENCHMARK float_vector
  vmrs r6, fpscr
  orr r7, r6, #0x30000
  vmsr fpscr, r7
  .rept 8
  vmul.f32 s8, s16, s24
  vmul.f32 s12, s20, s28
  .endr
  vmsr fpscr, r6
  END

  BENCHMARK double_mul_chain
  .rept 16
  vmul.f64 d4, d4, d0
  .endr
  END

  BENCHMARK double_mul
  .rept 4
  vmul.f64 d4, d0, d1
  vmul.f64 d5, d0, d1
  vmul.f64 d6, d0, d1
  vmul.f64 d7, d0, d1
  .endr
  END

  BENCHMARK double_add_chain
  .rept 16
  vadd.f64 d4, d4, d0
  .endr
  END

  BENCHMARK float_divide
  .rept 4
  vdiv.f32 s4, s0, s1
  vdiv.f32 s5, s0, s1
  .endr
  END

  BENCHMARK float_compare
  .rept 16
  vcmp.f32 s0, s1
  vmrs APSR_nzcv, fpscr
  .endr
  END

  BENCHMARK float_to_core
  .rept 16
  vmov r6, s4
  vmov s4, r6
  .endr
  END

  BENCHMARK float_load
  .rept 16
  vldr s4, [r1]
  vldr s5, [r1, #4]
  vldr s6, [r1, #8]
  vldr s7, [r1, #12]
  .endr
  END

  BENCHMARK float_load_use
  .rept 16
  vldr s4, [r1]
  vadd.f32 s5, s5, s4
  .endr
  END

  BENCHMARK float_load_eight
  .rept 16
  vldmia r1, {s8-s15}
  .endr
  END

  BENCHMARK float_store_eight
  .rept 16
  vstmia r1, {s8-s15}
  .endr
  END

  @ ---- Caches ----

  BENCHMARK load_chains
  .rept 32
  ldr r1, [r1]
  ldr r2, [r2]
  .endr
  END

  @ Whether the CPU gets anything done while a load waits for memory.
  BENCHMARK load_chain_and_work
  .rept 32
  ldr r1, [r1]
  .rept 16
  add r3, r3, #1
  .endr
  .endr
  END

  .macro READ_LINES name, distance
  BENCHMARK \name
  .rept 16
  .if \distance
  pld [r1, #\distance]
  .endif
  ldmia r1!, {r4-r11}
  .endr
  END
  .endm
  READ_LINES read, 0
  READ_LINES read_ahead_64, 64
  READ_LINES read_ahead_128, 128
  READ_LINES read_ahead_256, 256

  BENCHMARK write
  .rept 16
  stmia r1!, {r4-r11}
  .endr
  END

  BENCHMARK write_ahead
  .rept 16
  pld [r1, #128]
  stmia r1!, {r4-r11}
  .endr
  END

  @ One word of each line
  BENCHMARK write_words
  .rept 16
  str r4, [r1], #32
  .endr
  END

  .text
)");

namespace Dolphin3DS
{
namespace
{
using Function = u8* (*)(u32 rounds, void* first, void* second);

#define CTR_BENCHMARK(name)                                                                        \
  extern "C" u8* CpuBenchmark_##name(u32 rounds, void* first, void* second);
CTR_BENCHMARK(add)
CTR_BENCHMARK(add_shifted)
CTR_BENCHMARK(mul_chain)
CTR_BENCHMARK(mul)
CTR_BENCHMARK(umull)
CTR_BENCHMARK(ssat_chain)
CTR_BENCHMARK(rev_chain)
CTR_BENCHMARK(setend)
CTR_BENCHMARK(flags)
CTR_BENCHMARK(load_chain)
CTR_BENCHMARK(load)
CTR_BENCHMARK(load_shifted)
CTR_BENCHMARK(load_half)
CTR_BENCHMARK(load_unaligned)
CTR_BENCHMARK(load_split)
CTR_BENCHMARK(load_use)
CTR_BENCHMARK(load_two)
CTR_BENCHMARK(load_eight)
CTR_BENCHMARK(store)
CTR_BENCHMARK(store_two)
CTR_BENCHMARK(store_eight)
CTR_BENCHMARK(load_stored)
CTR_BENCHMARK(load_stored_4)
CTR_BENCHMARK(load_stored_16)
CTR_BENCHMARK(jump)
CTR_BENCHMARK(jump_many)
CTR_BENCHMARK(no_jump)
CTR_BENCHMARK(jump_random)
CTR_BENCHMARK(no_jump_random)
CTR_BENCHMARK(add_jump)
CTR_BENCHMARK(add_jump_many)
CTR_BENCHMARK(add_jump_if)
CTR_BENCHMARK(add_no_jump)
CTR_BENCHMARK(call)
CTR_BENCHMARK(call_push)
CTR_BENCHMARK(jump_register)
CTR_BENCHMARK(jump_loaded)
CTR_BENCHMARK(float_add_chain)
CTR_BENCHMARK(float_add)
CTR_BENCHMARK(float_mla_chain)
CTR_BENCHMARK(float_mla)
CTR_BENCHMARK(float_vector)
CTR_BENCHMARK(double_mul_chain)
CTR_BENCHMARK(double_mul)
CTR_BENCHMARK(double_add_chain)
CTR_BENCHMARK(float_divide)
CTR_BENCHMARK(float_compare)
CTR_BENCHMARK(float_to_core)
CTR_BENCHMARK(float_load)
CTR_BENCHMARK(float_load_use)
CTR_BENCHMARK(float_load_eight)
CTR_BENCHMARK(float_store_eight)
CTR_BENCHMARK(load_chains)
CTR_BENCHMARK(load_chain_and_work)
CTR_BENCHMARK(read)
CTR_BENCHMARK(read_ahead_64)
CTR_BENCHMARK(read_ahead_128)
CTR_BENCHMARK(read_ahead_256)
CTR_BENCHMARK(write)
CTR_BENCHMARK(write_ahead)
CTR_BENCHMARK(write_words)
#undef CTR_BENCHMARK

struct Test
{
  const char* name;
  Function function;
  u32 items;  // of a round
};

constexpr u32 LINE = 32;
constexpr u32 PAGE = 4096;
constexpr u32 CYCLES_PER_TICK = 3;  // at 804 MHz

u32 GetTicks()
{
  return static_cast<u32>(svcGetSystemTick());
}

// The cycles for each item, from the best of a few runs: other threads may get in the way. A run
// goes on where the last one has ended.
float Measure(Function function, u32 rounds, u32 items, void* first = nullptr,
              void* second = nullptr, int runs = 3)
{
  u32 best = ~0u;
  for (int run = 0; run < runs; ++run)
  {
    const u32 start = GetTicks();
    first = function(rounds, first, second);
    best = std::min(best, GetTicks() - start);
  }
  return static_cast<float>(best * CYCLES_PER_TICK) / static_cast<float>(rounds * items);
}

std::string MeasureAll(std::span<const Test> tests, void* memory)
{
  std::string text;
  for (const Test& test : tests)
  {
    const u32 rounds = std::max(10'000 / test.items, 10u);
    text +=
        fmt::format(" {} {:.1f}", test.name, Measure(test.function, rounds, test.items, memory));
  }
  return text;
}

u8*& NextOf(u8* line)
{
  return *reinterpret_cast<u8**>(line);
}

// Makes each line of a block of memory point to the next one to read, in one big ring that goes all
// over the place. The number of lines has to be a power of two.
void MakeRing(u8* memory, u32 size, bool by_page)
{
  // Odd numbers get to all lines, or to all lines of a page and to all pages.
  constexpr u32 FAR = 0x9E3779B1u, LINES = 45, PAGES = 37;
  for (u32 i = 0; i < size; i += LINE)
  {
    u32 next = i + FAR * LINE;
    if (by_page)
    {
      next = (i & ~(PAGE - 1)) | ((i + LINES * LINE) & (PAGE - 1));
      if ((next & (PAGE - 1)) == 0)
        next += PAGES * PAGE;
    }
    NextOf(memory + i) = memory + (next & (size - 1));
  }
}

// Takes memory out of both caches.
void Forget(u8* memory, u32 size)
{
  svcFlushProcessDataCache(CUR_PROCESS_HANDLE, reinterpret_cast<u32>(memory), size);
}

std::string MeasureCaches(u8* memory, u32 size)
{
  struct Ring
  {
    const char* name;
    u32 size;
    bool by_page;
  };
  std::string text = "a load that needs the one before it (two at a time, one with 16 additions):";
  for (const Ring& ring : {Ring{"8 KiB", 8 << 10, false}, Ring{"64 KiB", 64 << 10, true},
                           Ring{"1 MiB", 1 << 20, false}, Ring{"4 MiB by page", 4 << 20, true},
                           Ring{"4 MiB", 4 << 20, false}})
  {
    if (ring.size > size)
      continue;
    MakeRing(memory, ring.size, ring.by_page);
    const u32 lines = ring.size / LINE;
    // Smaller ones should be in a cache, and the others shouldn't.
    if (ring.size <= (1 << 20))
      CpuBenchmark_load_chain(lines / 64, memory, nullptr);
    else
      Forget(memory, ring.size);
    const u32 rounds = std::min(lines / 16, 64u);
    // They start at different parts of the ring, so that nothing gets read twice.
    const u32 quarter = ring.size / 4;
    text += fmt::format(
        " {} {:.1f} ({:.1f}, {:.1f})", ring.name,
        Measure(CpuBenchmark_load_chain, rounds, 64, memory),
        Measure(CpuBenchmark_load_chains, rounds, 32, memory + quarter, memory + quarter * 2, 1),
        Measure(CpuBenchmark_load_chain_and_work, rounds, 32, memory + quarter * 3));
  }
  return text;
}

std::string MeasureLines(u8* memory, u32 size)
{
  // Parts of a big block that nothing has used for a while.
  constexpr u32 ROUNDS = 64, RUNS = 3;
  constexpr u32 PART = ROUNDS * 16 * LINE * RUNS;
  static constexpr Test TESTS[] = {
      {"read", CpuBenchmark_read, 16},
      {"read with PLD 64", CpuBenchmark_read_ahead_64, 16},
      {"PLD 128", CpuBenchmark_read_ahead_128, 16},
      {"PLD 256", CpuBenchmark_read_ahead_256, 16},
      {"write", CpuBenchmark_write, 16},
      {"write with PLD 128", CpuBenchmark_write_ahead, 16},
      {"write one word", CpuBenchmark_write_words, 16},
  };
  std::string text = "a line of 32 bytes, from memory (from the L2 cache):";
  Forget(memory, size);
  u32 position = 0;
  for (const Test& test : TESTS)
  {
    if (position + PART + PAGE > size)
      break;
    u8* const part = memory + position;
    position += PART;
    const float from_memory = Measure(test.function, ROUNDS, test.items, part, nullptr, RUNS);
    // That was 96 KiB: six times the L1 cache.
    text += fmt::format(" {} {:.1f} ({:.1f})", test.name, from_memory,
                        Measure(test.function, ROUNDS, test.items, part, nullptr, RUNS));
  }
  return text;
}

// What it takes to write back memory that the CPU has changed, for the GPU or as new code.
std::string MeasureFlushes(u8* memory, u32 size)
{
  const auto measure = [](u32 times, const auto& function) {
    const u32 start = GetTicks();
    for (u32 i = 0; i < times; ++i)
      function(i);
    return static_cast<float>(GetTicks() - start) / 268.0f / static_cast<float>(times);
  };
  std::memset(memory, 1, size);
  const float block = measure(1, [&](u32) { Forget(memory, size); });
  const float unused = measure(1, [&](u32) { Forget(memory, size); });
  const float line = measure(100, [&](u32 i) { Forget(memory + i * LINE, LINE); });
  const float code =
      measure(20, [&](u32 i) { Common::CTR::FlushCode(memory + i * LINE, memory + i * LINE + 1); });
  return fmt::format("flushing {} MiB of changed memory takes {:.0f} us, without changes {:.0f}, "
                     "a single line {:.1f}, a line of code {:.1f}",
                     size >> 20, block, unused, line, code);
}

// Code that has nothing but additions, and a jump to another line at the end of each one if `far`.
// Returns the cycles for each line without the first run, and those of the first one.
std::array<float, 2> MeasureCode(u32* code, u32 size, bool far)
{
  constexpr u32 ADD = 0xE2833001;   // add r3, r3, #1
  constexpr u32 SUBS = 0xE2500001;  // subs r0, r0, #1
  constexpr u32 BNE = 0x1A000000;
  constexpr u32 B = 0xEA000000;
  constexpr u32 BX_LR = 0xE12FFF1E;
  constexpr u32 WORDS = LINE / 4;
  const auto branch = [code](u32 instruction, u32 from, u32 to) {
    code[from] = instruction | ((to - from - 2) & 0xFFFFFF);
  };

  // The last line isn't one of the others.
  const u32 lines = size / LINE;
  std::fill_n(code, (lines + 1) * WORDS, ADD);
  const u32 last = lines * WORDS;
  if (far)
  {
    constexpr u32 FAR = 0x9E3779B1u;
    for (u32 i = 0; i < lines; ++i)
    {
      const u32 next = (i + FAR) & (lines - 1);
      branch(B, i * WORDS + WORDS - 1, next == 0 ? last : next * WORDS);
    }
  }
  code[last] = SUBS;
  branch(BNE, last + 1, 0);
  code[last + 2] = BX_LR;
  Common::CTR::FlushCode(code, code + last + WORDS);

  const auto run = [&](u32 rounds) {
    const u32 start = GetTicks();
    Common::CTR::CallCode<u32>(code, rounds, 0u, 0u, 0u);
    return static_cast<float>((GetTicks() - start) * CYCLES_PER_TICK) /
           static_cast<float>(rounds * lines);
  };
  const float first = run(1);
  const u32 rounds = std::max(8192 / lines, 1u);
  return {std::min(run(rounds), run(rounds)), first};
}

std::string MeasureCodeSizes()
{
  size_t size = 0;
  u32* const code = reinterpret_cast<u32*>(JitArm11Memory::GetCodeRegion(&size));
  if (!code)
    return "";
  std::string text = "a line of 8 instructions, by the size of the code (first run):";
  for (const u32 code_size : {8u << 10, 64u << 10, 512u << 10})
  {
    for (const bool far : {false, true})
    {
      if (code_size + LINE > size)
        break;
      const auto [cycles, first] = MeasureCode(code, code_size, far);
      text += fmt::format(" {} KiB{} {:.1f} ({:.1f})", code_size >> 10, far ? " with jumps" : "",
                          cycles, first);
    }
  }
  return text;
}

// Runs in supervisor mode.
__attribute__((noinline, target("arm"))) u32 ReadSettings(std::array<u32, 8>* settings)
{
  std::array<u32, 8>& values = *settings;
  // The registers of the L2 cache's controller.
  const volatile u32* const l2 = Common::CTR::SupervisorPointer<const volatile u32>(0x17E10000);
  asm volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(values[0]));
  asm volatile("mrc p15, 0, %0, c1, c0, 1" : "=r"(values[1]));
  values[2] = l2[0x000 / 4];
  values[3] = l2[0x100 / 4];
  values[4] = l2[0x104 / 4];
  values[5] = l2[0x108 / 4];
  values[6] = l2[0x10C / 4];
  values[7] = l2[0xF60 / 4];
  return 0;
}

// How the system has set up the CPU and its L2 cache. Only Luma3DS tells.
std::string DescribeSettings()
{
  s64 l2_enabled = 0;
  if (!Common::CTR::HasSupervisor() || R_FAILED(svcGetSystemInfo(&l2_enabled, 0x10001, 2)) ||
      l2_enabled == 0)
  {
    return "";
  }
  std::array<u32, 8> values{};
  Common::CTR::CallSupervisor(&ReadSettings, &values);
  return fmt::format("CPU control {:08x}, auxiliary {:08x}; L2 cache {:08x}: control {:08x}, "
                     "auxiliary {:08x}, latencies {:08x} {:08x}, prefetch {:08x}",
                     values[0], values[1], values[2], values[3], values[4], values[5], values[6],
                     values[7]);
}

// How long it takes until a thread on the video core has noticed something, and this one has
// noticed the answer, in microseconds.
float MeasureWakeUp()
{
  constexpr int TIMES = 40;
  LightEvent question, answer;
  LightEvent_Init(&question, RESET_ONESHOT);
  LightEvent_Init(&answer, RESET_ONESHOT);
  Common::CTR::ExpectVideoThread();
  std::thread other([&] {
    for (int i = 0; i < TIMES; ++i)
    {
      LightEvent_Wait(&question);
      LightEvent_Signal(&answer);
    }
  });
  u32 start = 0;
  for (int i = 0; i < TIMES; ++i)
  {
    // (The first one waits for the thread's start.)
    if (i == 1)
      start = GetTicks();
    LightEvent_Signal(&question);
    LightEvent_Wait(&answer);
  }
  const u32 ticks = GetTicks() - start;
  other.join();
  return static_cast<float>(ticks) / 268.0f / static_cast<float>(TIMES - 1);
}

void LogMeasurements()
{
  constexpr u32 SIZE = 4 << 20;
  u8* const memory = static_cast<u8*>(Common::CTR::AllocateLargeBlock(SIZE));
  if (!memory)
    return;
  const u32 start = GetTicks();

  static constexpr Test INTEGERS[] = {
      {"add", CpuBenchmark_add, 64},
      {"shifted", CpuBenchmark_add_shifted, 64},
      {"mul", CpuBenchmark_mul, 32},
      {"chain", CpuBenchmark_mul_chain, 32},
      {"umull", CpuBenchmark_umull, 32},
      {"ssat chain", CpuBenchmark_ssat_chain, 32},
      {"rev chain", CpuBenchmark_rev_chain, 32},
      {"setend", CpuBenchmark_setend, 32},
      {"mrs+msr", CpuBenchmark_flags, 16},
  };
  static constexpr Test LOADS[] = {
      {"ldr", CpuBenchmark_load, 64},
      {"shifted", CpuBenchmark_load_shifted, 64},
      {"ldrh", CpuBenchmark_load_half, 64},
      {"unaligned", CpuBenchmark_load_unaligned, 32},
      {"split", CpuBenchmark_load_split, 32},
      {"ldr+add", CpuBenchmark_load_use, 32},
      {"ldrd", CpuBenchmark_load_two, 32},
      {"ldm 8", CpuBenchmark_load_eight, 16},
      {"str", CpuBenchmark_store, 64},
      {"strd", CpuBenchmark_store_two, 32},
      {"stm 8", CpuBenchmark_store_eight, 16},
      {"str+ldr", CpuBenchmark_load_stored, 16},
      {"with 4 add", CpuBenchmark_load_stored_4, 16},
      {"with 16 add", CpuBenchmark_load_stored_16, 16},
  };
  static constexpr Test BRANCHES[] = {
      {"64 taken", CpuBenchmark_jump, 64},
      {"512 taken", CpuBenchmark_jump_many, 512},
      {"not taken", CpuBenchmark_no_jump, 64},
      {"random", CpuBenchmark_jump_random, 32},
      {"without", CpuBenchmark_no_jump_random, 32},
      {"call+return", CpuBenchmark_call, 32},
      {"with push+pop", CpuBenchmark_call_push, 32},
      {"add+bx", CpuBenchmark_jump_register, 32},
      {"ldr pc", CpuBenchmark_jump_loaded, 32},
      {"64 b after 6 add", CpuBenchmark_add_jump, 64},
      {"256 b", CpuBenchmark_add_jump_many, 256},
      {"256 bne", CpuBenchmark_add_jump_if, 256},
      {"256 not taken", CpuBenchmark_add_no_jump, 256},
  };
  static constexpr Test FLOATS[] = {
      {"add", CpuBenchmark_float_add, 32},
      {"chain", CpuBenchmark_float_add_chain, 32},
      {"mla", CpuBenchmark_float_mla, 32},
      {"chain", CpuBenchmark_float_mla_chain, 32},
      {"4 mul", CpuBenchmark_float_vector, 16},
      {"div", CpuBenchmark_float_divide, 8},
      {"double mul", CpuBenchmark_double_mul, 16},
      {"chain", CpuBenchmark_double_mul_chain, 16},
      {"double add chain", CpuBenchmark_double_add_chain, 16},
      {"cmp+vmrs", CpuBenchmark_float_compare, 16},
      {"to core and back", CpuBenchmark_float_to_core, 16},
      {"vldr", CpuBenchmark_float_load, 64},
      {"vldr+add", CpuBenchmark_float_load_use, 16},
      {"vldm 8", CpuBenchmark_float_load_eight, 16},
      {"vstm 8", CpuBenchmark_float_store_eight, 16},
  };
  NOTICE_LOG_FMT(COMMON, "CPU speed, in cycles:{}", MeasureAll(INTEGERS, memory));
  NOTICE_LOG_FMT(COMMON, "CPU speed, loads and stores:{}", MeasureAll(LOADS, memory));
  NOTICE_LOG_FMT(COMMON, "CPU speed, jumps:{}", MeasureAll(BRANCHES, memory));
  // (What's stored there now might not be a normal number.)
  std::memset(memory, 0, LINE);
  NOTICE_LOG_FMT(COMMON, "CPU speed, floats:{}", MeasureAll(FLOATS, memory));
  NOTICE_LOG_FMT(COMMON, "CPU speed, {}", MeasureCaches(memory, SIZE));
  NOTICE_LOG_FMT(COMMON, "CPU speed, {}", MeasureLines(memory, SIZE));
  NOTICE_LOG_FMT(COMMON, "CPU speed, {}", MeasureCodeSizes());
  NOTICE_LOG_FMT(COMMON, "CPU speed, {}", MeasureFlushes(memory, SIZE));
  NOTICE_LOG_FMT(COMMON, "CPU settings: {}", DescribeSettings());
  const float wake_up = MeasureWakeUp();
  NOTICE_LOG_FMT(COMMON,
                 "Waking up a thread on another core and back takes {:.1f} us. Measuring all this "
                 "took {:.0f} ms",
                 wake_up, static_cast<float>(GetTicks() - start) / 268e3f);
  Common::CTR::FreeLargeBlock(memory);
}
}  // namespace

void LogCpuSpeed()
{
  static bool s_done = false;
  if (std::exchange(s_done, true))
    return;

  // If it ever crashes, it won't do so again.
  const std::string marker = File::GetUserPath(D_CONFIG_IDX) + "Dolphin3DS.speed-test";
  if (File::Exists(marker) || !File::CreateEmptyFile(marker))
  {
    NOTICE_LOG_FMT(COMMON,
                   "CPU speed: not measured, as Dolphin3DS stopped while doing that before");
    return;
  }
  LogMeasurements();
  File::Delete(marker);
}
}  // namespace Dolphin3DS
