// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The 3DS build's own button path: writes the default controls, loads them, presses each button
// and reads GameCube controller 1 and Wii Remote 1, as Main3DS.cpp and the emulation thread do.
//
//   buttons [ELF]
//   buttons ELF trace     every function that takes part in reading the A button
#include "guest.h"

namespace
{
// Each button of the 3DS, and what a game has to see of it with the default controls: the buttons
// of the GameCube controller (PadButton), of the Wii Remote (WiimoteCommon::ButtonData), and of the
// Nunchuk (1 = Z, 2 = C).
struct Button
{
  const char* name;
  u32 key;
  u16 pad;
  u16 remote;
  u8 nunchuk;
};
constexpr Button BUTTONS[] = {
    {"nothing", 0, 0, 0, 0},
    {"A", 1u << 0, 0x0100, 0x0800, 0},
    {"B", 1u << 1, 0x0200, 0x0400, 0},
    {"X", 1u << 10, 0x0400, 0x0200, 0},
    {"Y", 1u << 11, 0x0800, 0x0100, 0},
    {"L", 1u << 9, 0x0040, 0, 1},
    {"R", 1u << 8, 0x0020, 0, 2},
    {"ZL", 1u << 14, 0x0010, 0x1000, 0},
    {"ZR", 1u << 15, 0x0010, 0x8000, 0},
    {"Select", 1u << 2, 0, 0x1000, 0},
    {"Start", 1u << 3, 0x1000, 0x0010, 0},
    {"Up", 1u << 6, 0x0008, 0x0008, 0},
    {"Down", 1u << 7, 0x0004, 0x0004, 0},
    {"Left", 1u << 5, 0x0001, 0x0001, 0},
    {"Right", 1u << 4, 0x0002, 0x0002, 0},
};
}  // namespace

int main(int argc, char** argv)
{
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  auto* guest = new Guest;
  Guest& g = *guest;
  g.MakeSdCard("buttons");
  g.Load(argc > 1 ? argv[1] : DEFAULT_ELF);
  g.verbose = argc > 2;
  g.SetUpMainThread();
  Arm& cpu = g.cpu;
  cpu.limit = 2'000'000'000;

  u32 held = 0;
  cpu.Hook(g.Symbol("hidKeysHeld"), [&](Arm& a) { a.r[0] = held; });
  for (const char* name : {"hidCircleRead", "hidTouchRead", "hidCstickRead", "irrstCstickRead"})
  {
    if (g.symbols.count(name))
      cpu.Hook(g.Symbol(name), [](Arm& a) { a.Write<u32>(a.r[0], 0); });
  }
  // Log lines, wherever they would have gone.
  cpu.Hook(g.Find("Common::Log::LogManager::LogWithFullPath("), [&](Arm& a) {
    const u32 length = a.Read<u32>(a.r[13] + 4), text = a.Read<u32>(a.r[13] + 8);
    std::printf("  log: %s:%u %s\n", a.String(a.r[3]).c_str(), a.Read<u32>(a.r[13]),
                std::string(reinterpret_cast<const char*>(a.mem + text), length).c_str());
  });

  const auto step = [&](const char* what, u32 function, std::initializer_list<u32> args = {}) {
    const u64 before = cpu.instructions;
    const u32 result = cpu.Call(function, args);
    std::printf("%s: %s, %.2f million instructions\n", what, cpu.failed ? "FAILED" : "ok",
                double(cpu.instructions - before) / 1e6);
    if (cpu.failed)
      std::exit(1);
    return result;
  };

  step("static constructors", g.Symbol("__libc_init_array"));
  step("SetUserDirectory", g.Find("UICommon::SetUserDirectory("),
       {g.MakeString("sdmc:/3ds/Dolphin/")});
  step("ApplyUserLayout", g.Find("Dolphin3DS::Settings::ApplyUserLayout()"));
  step("UICommon::Init", g.Find("UICommon::Init()"));
  step("ApplyDefaultsOnce", g.Find("Dolphin3DS::Settings::ApplyDefaultsOnce()"));

  const u32 wsi = g.Allocate(64);
  std::memset(cpu.mem + wsi, 0, 64);
  const u32 ci = g.Symbol("g_controller_interface");
  step("ControllerInterface::Initialize", g.Find("ControllerInterface::Initialize("), {ci, wsi});
  step("Pad::Initialize", g.Find("Pad::Initialize()"));
  u32 num_wrong = 0;
  const auto press = [&](const char* when) {
    std::printf("%s\n", when);
    for (const Button& button : BUTTONS)
    {
      held = button.key;
      cpu.Call(g.Find("ControllerInterface::UpdateInput()"), {ci});
      const u32 status = g.Allocate(16);
      cpu.Call(g.Find("Pad::GetStatus(int)"), {status, 0});
      if (cpu.failed)
        std::exit(1);
      const u32 seen = cpu.Read<u16>(status), connected = cpu.Read<u8>(status + 11);
      const bool right = seen == button.pad && connected == 1;
      num_wrong += !right;
      std::printf("  %-8s -> buttons %04X, connected %u%s\n", button.name, seen, connected,
                  right ? "" : "  WRONG");
    }
  };
  if (argc > 2)
  {
    // Follow one read of A: every function entered, with its result.
    held = 1;
    cpu.Call(g.Find("ControllerInterface::UpdateInput()"), {ci});
    const u32 status = g.Allocate(16);
    std::map<u32, std::string> names;
    for (const auto& [address, name] : g.table)
      names[address] = Guest::Demangle(name).substr(0, 110);
    u32 depth = 0;
    std::vector<u32> returns;
    cpu.trace = [&](Arm& a, u32 pc) {
      while (!returns.empty() && pc == returns.back())
      {
        returns.pop_back();
        std::printf("%*s= r0 %08X d0 %g\n", int(returns.size() * 2 + 2), "", a.r[0],
                    *(double*)&a.d[0]);
      }
      const auto it = names.find(pc);
      if (it != names.end() && returns.size() < 9)
      {
        std::printf("%*s%s (r0 %08X r1 %08X)\n", int(returns.size() * 2), "", it->second.c_str(),
                    a.r[0], a.r[1]);
        returns.push_back(a.r[14]);
      }
    };
    cpu.Call(g.Find("Pad::GetStatus(int)"), {status, 0});
    cpu.trace = nullptr;
    return 0;
  }
  press("after start-up");
  step("Wiimote::Initialize", g.Find("Wiimote::Initialize("), {0});
  const auto press_wii = [&](const char* when) {
    std::printf("%s\n", when);
    // InputConfig::GetController(0) of the Wii Remotes: a WiimoteEmu::Wiimote.
    const u32 config = cpu.Call(g.Find("Wiimote::GetConfig()"));
    const u32 remote = cpu.Call(g.Find("InputConfig::GetController(int) const"), {config, 0});
    for (const Button& button : BUTTONS)
    {
      held = button.key;
      cpu.Call(g.Find("ControllerInterface::UpdateInput()"), {ci});
      const u32 state = g.Allocate(512);
      std::memset(cpu.mem + state, 0, 512);
      cpu.Call(g.Find("WiimoteEmu::Wiimote::PrepareInput("), {remote, state, 1});
      if (cpu.failed)
        std::exit(1);
      const u32 seen = cpu.Read<u16>(state);
      // The last byte of the Nunchuk's report has a 0 for each button that is down.
      const u32 nunchuk = ~cpu.Read<u8>(state + 47) & 3u;
      const bool right = seen == button.remote && nunchuk == button.nunchuk;
      num_wrong += !right;
      std::printf("  %-8s -> buttons %04X, Nunchuk %u%s\n", button.name, seen, nunchuk,
                  right ? "" : "  WRONG");
    }
  };
  press_wii("Wii Remote after start-up");
  step("ChangeWindow", g.Find("ControllerInterface::ChangeWindow("), {ci, 0, 1});
  step("Pad::LoadConfig", g.Find("Pad::LoadConfig()"));
  press("after starting a game");
  std::printf("%u buttons are wrong\n", num_wrong);
  return num_wrong != 0;
}
