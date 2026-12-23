// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What the "CPU speed" lines of the log would say if the 3DS' CPU were like the model in timing.h:
//
//   cpu-speed [ELF]
//
// It runs Dolphin3DS::LogCpuSpeed() of the 3DS program, instruction by instruction.
#define private public
#include "elf/arm.h"
#undef private
#include "elf/guest.h"
#include "timing.h"

int main(int argc, char** argv)
{
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  auto* guest = new Guest;
  Guest& g = *guest;
  g.MakeSdCard("cpu-speed");
  g.Load(argc > 1 ? argv[1] : DEFAULT_ELF);
  g.SetUpMainThread();
  Arm& cpu = g.cpu;
  cpu.limit = 4'000'000'000ull;
  Timing timing;
  cpu.Hook(g.Find("Common::Log::LogManager::LogWithFullPath("), [&](Arm& a) {
    // this, level, type, file, line (stack), message (stack)
    const u32 x = a.Read<u32>(a.r[13] + 4), y = a.Read<u32>(a.r[13] + 8);
    if (x > 0x100000)
      std::printf("%s\n\n", a.String(x).c_str());
    else
      std::printf("%.*s\n\n", int(x), a.String(y).c_str());
  });
  const u32 manager = g.Allocate(0x1000);
  std::memset(cpu.mem + manager, 1, 0x1000);
  cpu.Write<u32>(g.Symbol("_ZN6Common3LogL13s_log_managerE"), manager);
  cpu.Hook(g.Find("Common::Log::LogManager::IsEnabled("), [&](Arm& a) { a.r[0] = 1; });
  cpu.Hook(g.Find("Common::CTR::AllocateLargeBlock("),
           [&](Arm& a) { a.r[0] = g.Allocate(a.r[0], 4096); });
  cpu.Hook(g.Find("Common::CTR::FreeLargeBlock("), [&](Arm& a) { a.r[0] = 1; });
  cpu.Hook(g.Find("Common::CTR::MakeExecutable("), [&](Arm& a) { a.r[0] = 1; });
  cpu.Hook(g.Find("Common::CTR::FlushCode("), [&](Arm&) {
    timing.l1i = Cache(16384);
    timing.l1d = Cache(16384);
    timing.l2 = Cache(2 << 20);
  });
  cpu.Hook(g.Find("CpuBenchmark_float_vector"),
           [&](Arm& a) { a.r[0] = a.r[1]; });  // (arm.h can't do these)
  cpu.Hook(g.Find("LightEvent_Wait"), [&](Arm&) {});
  cpu.Hook(g.Find("LightEvent_Signal"), [&](Arm&) {});
  cpu.Hook(g.Find("LightEvent_Init"), [&](Arm&) {});
  cpu.Hook(g.Find("std::thread::_M_start_thread("), [&](Arm&) {});
  cpu.Hook(g.Find("std::thread::join("), [&](Arm&) {});
  cpu.trace = [&](Arm& a, u32 pc) {
    const u32 insn = a.Read<u32>(pc);
    timing.Before(pc, insn, (insn >> 28) == 15 || a.Cond(insn >> 28), [&]() -> u32 {
      const int rn = (insn >> 16) & 15;
      const u32 base = rn == 15 ? pc + 8 : a.r[rn];
      const u32 k = (insn >> 25) & 7;
      if (k == 4)
        return (insn & (1 << 23)) ? base : base - 4 * __builtin_popcount(insn & 0xFFFF);
      if (k == 6)
      {
        const u32 imm = (insn & 0xFF) * 4;
        if ((insn & (1 << 24)) && !(insn & (1 << 21)))
          return (insn & (1 << 23)) ? base + imm : base - imm;
        return (insn & (1 << 23)) ? base : base - imm;
      }
      u32 off;
      if (k == 0)
        off = (insn & (1 << 22)) ? ((insn >> 4) & 0xF0) | (insn & 15) : a.r[insn & 15];
      else
        off = k == 2 ? insn & 0xFFF : a.r[insn & 15] << ((insn >> 7) & 31);
      return !(insn & (1 << 24)) ? base : (insn & (1 << 23)) ? base + off : base - off;
    });
  };
  const auto old = cpu.svc;
  cpu.svc = [&](Arm& a, u32 number) {
    if (number == 0x28)
    {
      const u64 ticks = timing.now / 3;
      a.r[0] = u32(ticks);
      a.r[1] = u32(ticks >> 32);
      return;
    }
    if (number == 0x54 || number == 0x53 || number == 0x52)
    {
      timing.l1d = Cache(16384);
      timing.l2 = Cache(2 << 20);
      a.r[0] = 0;
      return;
    }
    if (number == 0x2A)
    {
      a.r[0] = 0xD8E007F7;
      return;
    }
    old(a, number);
  };
  const u32 f = g.Find("Dolphin3DS::LogCpuSpeed()");
  cpu.Call(f, {});
  std::printf("%s, %llu instructions, %.1f ms\n", cpu.failed ? "FAILED" : "done",
              (unsigned long long)timing.insns, timing.now / 804e3);
}
