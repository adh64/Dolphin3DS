// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// How many instructions the 3DS build's own code takes for one update of the controls in a Wii
// game, function by function:
//
//   control-cost [ELF] [ROWS]
#include <algorithm>
#include "guest.h"

int main(int argc, char** argv)
{
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  auto* guest = new Guest;
  Guest& g = *guest;
  g.MakeSdCard("control-cost");
  g.Load(argc > 1 ? argv[1] : DEFAULT_ELF);
  const size_t rows = argc > 2 ? std::atoi(argv[2]) : 45;
  g.SetUpMainThread();
  Arm& cpu = g.cpu;
  cpu.limit = 2'000'000'000;
  u32 held = 0;
  cpu.Hook(g.Symbol("hidKeysHeld"), [&](Arm& a) { a.r[0] = held; });
  for (const char* name : {"hidCircleRead", "hidTouchRead", "hidCstickRead", "irrstCstickRead"})
    if (g.symbols.count(name))
      cpu.Hook(g.Symbol(name), [](Arm& a) { a.Write<u32>(a.r[0], 0); });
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
  const u32 config = cpu.Call(g.Find("Wiimote::GetConfig()"));
  const u32 remote = cpu.Call(g.Find("InputConfig::GetController(int) const"), {config, 0});
  const u32 state = g.Allocate(512);
  std::memset(cpu.mem + state, 0, 512);
  std::vector<std::pair<u32, std::string>> names;
  for (const auto& [address, name] : g.table)
    names.emplace_back(address, name);
  std::sort(names.begin(), names.end());
  std::vector<u64> own(names.size()), calls(names.size());
  const auto measure = [&](const char* what, u32 function, std::initializer_list<u32> args,
                           int times) {
    std::fill(own.begin(), own.end(), 0);
    std::fill(calls.begin(), calls.end(), 0);
    size_t current = 0;
    u32 lo = 1, hi = 0;
    u64 total = 0;
    cpu.trace = [&](Arm& a, u32 pc) {
      if (pc < lo || pc >= hi)
      {
        const auto it =
            std::upper_bound(names.begin(), names.end(), std::make_pair(pc, std::string("\xff")));
        current = it == names.begin() ? 0 : (it - names.begin()) - 1;
        lo = names[current].first;
        hi = it == names.end() ? ~0u : it->first;
      }
      ++own[current];
      ++total;
      if (pc == names[current].first)
        ++calls[current];
    };
    for (int i = 0; i < times; ++i)
      cpu.Call(function, args);
    cpu.trace = nullptr;
    if (cpu.failed)
    {
      std::printf("%s FAILED\n", what);
      std::exit(1);
    }
    std::printf("== %s: %.0f instructions per call\n", what, double(total) / times);
    std::vector<size_t> order(names.size());
    for (size_t i = 0; i < order.size(); ++i)
      order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t x, size_t y) { return own[x] > own[y]; });
    for (size_t i = 0; i < rows && own[order[i]]; ++i)
      std::printf("%8.0f %5.1f%% %6.1f calls  %s\n", double(own[order[i]]) / times,
                  own[order[i]] * 100.0 / total, double(calls[order[i]]) / times,
                  Guest::Demangle(names[order[i]].second).substr(0, 130).c_str());
  };
  cpu.Call(g.Find("ControllerInterface::UpdateInput()"), {ci});
  cpu.Call(g.Find("WiimoteEmu::Wiimote::BuildDesiredWiimoteState("), {remote, state, 1});
  measure("UpdateInput", g.Find("ControllerInterface::UpdateInput()"), {ci}, 4);
  measure("BuildDesiredWiimoteState", g.Find("WiimoteEmu::Wiimote::BuildDesiredWiimoteState("),
          {remote, state, 1}, 4);
  return 0;
}
