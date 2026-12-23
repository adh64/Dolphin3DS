// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What the emulated Wii Remote of a 3DS build reports for a made-up sequence of buttons, stick,
// C-Stick and touch positions, to compare two builds:
//
//   wii-remote ELF [SEED] [UPDATES] [NAME] > file
//
// Two of them can run at the same time with a different NAME (of a folder for their files) each.
#include <filesystem>
#include <random>
#include "guest.h"

int main(int argc, char** argv)
{
  auto* guest = new Guest;
  Guest& g = *guest;
  // (The first start with an empty SD card writes the default controls.)
  g.MakeSdCard(argc > 4 ? argv[4] : "wii-remote");
  g.Load(argc > 1 ? argv[1] : DEFAULT_ELF);
  std::mt19937 rng(argc > 2 ? std::atoi(argv[2]) : 1);
  const int updates = argc > 3 ? std::atoi(argv[3]) : 1000;
  g.SetUpMainThread();
  Arm& cpu = g.cpu;
  cpu.limit = 20'000'000'000;
  u32 held = 0;
  int circle_x = 0, circle_y = 0, c_x = 0, c_y = 0, touch_x = 0, touch_y = 0;
  const auto write_pair = [](Arm& a, int x, int y) {
    a.Write<u16>(a.r[0], u16(x));
    a.Write<u16>(a.r[0] + 2, u16(y));
  };
  cpu.Hook(g.Symbol("hidKeysHeld"), [&](Arm& a) { a.r[0] = held; });
  cpu.Hook(g.Symbol("hidCircleRead"), [&](Arm& a) { write_pair(a, circle_x, circle_y); });
  cpu.Hook(g.Symbol("hidTouchRead"), [&](Arm& a) { write_pair(a, touch_x, touch_y); });
  for (const char* name : {"hidCstickRead", "irrstCstickRead"})
    if (g.symbols.count(name))
      cpu.Hook(g.Symbol(name), [&](Arm& a) { write_pair(a, c_x, c_y); });
  cpu.Hook(g.Find("Common::Log::LogManager::LogWithFullPath("), [&](Arm& a) {});
  const auto step = [&](const char* what, u32 function, std::initializer_list<u32> args = {}) {
    const u32 result = cpu.Call(function, args);
    if (cpu.failed)
    {
      std::printf("%s FAILED\n", what);
      std::exit(1);
    }
    return result;
  };
  step("static constructors", g.Symbol("__libc_init_array"));
  step("SetUserDirectory", g.Find("UICommon::SetUserDirectory("),
       {g.MakeString("sdmc:/3ds/Dolphin/")});
  step("ApplyUserLayout", g.Find("Dolphin3DS::Settings::ApplyUserLayout()"));
  step("UICommon::Init", g.Find("UICommon::Init()"));
  step("ApplyFirstRunDefaults", g.Find("Dolphin3DS::Settings::ApplyFirstRunDefaults()"));
  const u32 wsi = g.Allocate(64);
  std::memset(cpu.mem + wsi, 0, 64);
  const u32 ci = g.Symbol("g_controller_interface");
  step("ControllerInterface::Initialize", g.Find("ControllerInterface::Initialize("), {ci, wsi});
  step("Pad::Initialize", g.Find("Pad::Initialize()"));
  step("Wiimote::Initialize", g.Find("Wiimote::Initialize("), {0});
  step("Wiimote::ResetAllWiimotes", g.Find("Wiimote::ResetAllWiimotes()"));
  const u32 config = cpu.Call(g.Find("Wiimote::GetConfig()"));
  const u32 remote = cpu.Call(g.Find("InputConfig::GetController(int) const"), {config, 0});
  const u32 state = g.Allocate(512);
  const u32 update_input = g.Find("ControllerInterface::UpdateInput()");
  const u32 build = g.Find("WiimoteEmu::Wiimote::BuildDesiredWiimoteState(");
  const u32 update = g.symbols.count("NONE") ? 0 : g.Find("WiimoteEmu::Wiimote::Update(");
  (void)update;
  const auto pick = [&](int n) { return int(rng() % n); };
  int until = 0;
  u32 sensor_bar = 1;
  u64 instructions = 0, rest_updates = 0;
  for (int i = 0; i < updates; ++i)
  {
    if (i >= until)
    {
      // A while with the same controls, short or long.
      until = i + (pick(3) == 0 ? 1 + pick(5) : 5 + pick(120));
      const int kind = pick(6);
      held = kind == 0 ?
                 0 :
                 (rng() & 0xFFFu & rng() & rng()) | (pick(4) == 0 ? 1u << (14 + pick(2)) : 0);
      const auto stick = [&](int range) {
        return pick(3) == 0 ? 0 : (pick(2) ? 1 : -1) * (10 + pick(range - 10) / 5 * 5);
      };
      if (pick(2))
      {
        circle_x = stick(150);
        circle_y = stick(150);
      }
      if (pick(3) == 0)
      {
        c_x = stick(140);
        c_y = stick(140);
      }
      else if (pick(2))
      {
        c_x = c_y = 0;
      }
      if (pick(2))
      {
        held |= 1u << 20;
        touch_x = 10 + pick(300);
        touch_y = 10 + pick(220);
      }
      if (pick(12) == 0)
        sensor_bar ^= 1;
    }
    cpu.Call(update_input, {ci});
    std::memset(cpu.mem + state, 0, 512);
    const u64 before = cpu.instructions;
    cpu.Call(build, {remote, state, sensor_bar});
    const u64 used = cpu.instructions - before;
    instructions += used;
    if (used < 12000)
      ++rest_updates;
    if (std::getenv("COSTS"))
      std::fprintf(stderr, "%llu\n", (unsigned long long)used);
    if (cpu.failed)
    {
      std::printf("FAILED\n");
      return 1;
    }
    std::printf("%d %08X:", i, held);
    for (int b = 0; b < 72; ++b)
      std::printf(" %02X", cpu.Read<u8>(state + b));
    std::printf("\n");
  }
  std::fprintf(stderr, "%s: %.0f instructions per update, %.0f%% of the updates at rest\n", argv[1],
               double(instructions) / updates, rest_updates * 100.0 / updates);
  return 0;
}
