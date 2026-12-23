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
}
namespace GPFifo
{
class GPFifoManager;
}
namespace PowerPC
{
class MMU;
class PowerPCManager;
}  // namespace PowerPC

// The code reads what's BigEndian in its big-endian mode, and the rest outside of that.
struct alignas(32) JitArm11Context
{
  template <typename T>
  using BigEndian = PowerPC::BigEndian<T>;

  BigEndian<const void*> dispatch_table{};
  BigEndian<const void*> host_page_table{};
  BigEndian<JitArm11*> jit{};
  BigEndian<Interpreter*> interpreter{};
  BigEndian<PowerPC::MMU*> mmu{};
  BigEndian<PowerPC::PowerPCManager*> power_pc{};
  BigEndian<CoreTiming::CoreTimingManager*> core_timing{};
  BigEndian<GPFifo::GPFifoManager*> gpfifo{};
  BigEndian<Core::System*> system{};
  // The host addresses of what r1 (unused), r2 and r13 point at, while they point at MEM1.
  std::array<BigEndian<u32>, 3> steady_hosts{};
  // What the thread is doing, and where the code noticed that a timing slice was over: right
  // after a branch in the block that used it up.
  Common::CTR::CpuProfile::Mark mark{};
  const u8* slice_end = nullptr;
  // Where the code was left the last time.
  const u8* exit = nullptr;
  // Where the entries that calls leave on the stack begin (see JitArm11::EmitCallExit).
  const void* return_stack = nullptr;
  // For calls that don't matter while a frame isn't shown (see JitArm11_DrawCode.cpp). In such a
  // frame, this is HIDDEN_FRAME. In others, it's the stack pointer at the outermost one of these
  // calls, which may have returned already, or 0.
  BigEndian<u32> outer_draw_call{};
  static constexpr u32 HIDDEN_FRAME = 0xFFFFFFFF;
  // The last calls through pointers, or nullptr if nothing is ever left out.
  BigEndian<const void*> pointer_calls{};
  BigEndian<u32> integer_high_word{};  // of the results of fctiw and fctiwz
  float one = 0;                       // for s30: the ps1 that psq_l loads with W = 1
  // 2^-scale for psq_l; psq_st uses it backwards.
  std::array<BigEndian<float>, 64> dequantize{};
};
