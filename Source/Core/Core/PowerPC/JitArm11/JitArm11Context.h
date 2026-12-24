// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What JitArm11's code needs besides the registers. It's right in front of them in PowerPCState,
// so one pointer reaches both.

#pragma once

#include <array>

#include "Common/CTR/CpuProfile.h"
#include "Common/CommonTypes.h"
#include "Core/PowerPC/BigEndianState.h"

class Interpreter;
class JitArm11;

namespace Core
{
class System;
}
namespace CoreTiming
{
class CoreTimingManager;
struct Globals;
}  // namespace CoreTiming
namespace GPFifo
{
class GPFifoManager;
}
namespace PowerPC
{
class ExceptionHistory;
class MMU;
class PowerPCManager;
}  // namespace PowerPC

// The code reads what's BigEndian in its big-endian mode, and the rest outside of that.
struct alignas(32) JitArm11Context
{
  template <typename T>
  using BigEndian = PowerPC::BigEndian<T>;

  // For the time base (see JitArm11_System.cpp): what it was at a time that's not too long ago (the
  // low word comes first), and the low word of that time, in ticks.
  BigEndian<const CoreTiming::Globals*> timing{};
  BigEndian<u32> known_ticks{};
  BigEndian<u32> time_scale{};
  std::array<BigEndian<u32>, 2> known_time{};
  BigEndian<PowerPC::ExceptionHistory*> exceptions{};
  // r2 and r13 point at up to 64 KiB of global variables each, from 32 KiB before them on. While
  // they point at MEM1, these are the host addresses of every 2 KiB of that. So there's one for
  // each variable from where all loads and stores but those of halfwords reach it.
  static constexpr u32 GLOBALS_STEP = 0x800;
  static constexpr u32 GLOBALS_START = 0x8000;
  using Globals = std::array<BigEndian<u32>, 2 * GLOBALS_START / GLOBALS_STEP>;
  alignas(32) std::array<Globals, 2> globals{};
  BigEndian<const void*> dispatch_table{};
  BigEndian<const void*> host_page_table{};
  // JitBaseBlockCache::GetBlockBitSet()
  BigEndian<const void*> lines_with_blocks{};
  // MemoryChanges::s_state
  BigEndian<void*> memory_changes{};
  BigEndian<JitArm11*> jit{};
  BigEndian<Interpreter*> interpreter{};
  BigEndian<PowerPC::MMU*> mmu{};
  BigEndian<PowerPC::PowerPCManager*> power_pc{};
  BigEndian<CoreTiming::CoreTimingManager*> core_timing{};
  BigEndian<GPFifo::GPFifoManager*> gpfifo{};
  BigEndian<Core::System*> system{};
  // What the thread is doing, and where the code noticed that a timing slice was over: right
  // after a branch in the block that used it up.
  Common::CTR::CpuProfile::Mark mark{};
  const u8* slice_end = nullptr;
  // Where the code was left the last time.
  const u8* exit = nullptr;
  // Where the entries that calls leave on the stack begin (see JitArm11::EmitCallExit).
  const void* return_stack = nullptr;
  // For calls that don't matter while a frame isn't shown (see JitArm11_DrawCode.cpp). Bit n is set
  // if those of the DrawCode::CallKind n are skipped now.
  BigEndian<u32> skipped_kinds{};
  // The stack pointer at the outermost one that wasn't skipped. It may have returned already. 0 if
  // there was none yet.
  BigEndian<u32> outer_draw_call{};
  // The function that should have been skipped with its caller, or 0.
  BigEndian<u32> unknown_call{};
  // The last calls through pointers, or nullptr if nothing is ever skipped.
  BigEndian<const void*> pointer_calls{};
  BigEndian<u32> integer_high_word{};  // of the results of fctiw and fctiwz
  float one = 0;                       // for s30: the ps1 that psq_l loads with W = 1
  // 2^-scale for psq_l; psq_st uses it backwards.
  std::array<BigEndian<float>, 64> dequantize{};
};
