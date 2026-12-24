// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What the emulated Wii Remote and GameCube controller of a 3DS build are for a made-up sequence of
// buttons, stick, C-Stick and touch positions, to compare two builds:
//
//   wii-remote ELF [SEED] [UPDATES] [NAME] > file
//
// Now and then the remote gets another extension, or is reset, or its sensor bar is turned off. The
// configurations are made up, too, with all kinds of expressions. SHOW=1 prints them to stderr.
//
// Two of them can run at the same time with a different NAME (of a folder for their files) each.
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include "guest.h"

// Made-up configurations.
class Configurations
{
public:
  Configurations(std::mt19937& rng, std::string folder) : m_rng(rng), m_folder(std::move(folder)) {}

  void Write()
  {
    m_text << "[Wiimote1]\nSource = 1\nDevice = CTR/0/Nintendo 3DS\n";
    Add("Buttons/", {"A", "B", "1", "2", "-", "+", "Home"}, 60);
    Add("D-Pad/", DIRECTIONS, 50);
    Add("IR/", DIRECTIONS, 50);
    Add("IR/", {"Hide", "Recenter"}, 30);
    AddSettings("IR/", {"Vertical Offset", "Total Yaw", "Total Pitch"}, 30);
    // (No relative input and no auto-hide: when they get turned on while a game runs, their first
    // step depends on how long the remote has been at rest before.)
    AddMotion("");
    AddFlags("IMUIR/", {"Enabled"}, 50);
    Add("IMUIR/", {"Recenter"}, 20);
    Add("IMUGyroscope/",
        {"Pitch Up", "Pitch Down", "Roll Left", "Roll Right", "Yaw Left", "Yaw Right"},
        Pick(6) == 0 ? 50 : 0);
    AddFlags("IRPassthrough/", {"Enabled"}, 10);
    Add("IRPassthrough/", {"Object 1 X", "Object 1 Y", "Object 1 Size"}, 40);
    Add("Hotkeys/", {"Sideways Toggle", "Upright Toggle", "Sideways Hold", "Upright Hold"}, 6);
    AddFlags("Options/", {"Sideways Wiimote", "Upright Wiimote"}, 25);
    AddSettings("Options/", {"Battery", "Speaker Pan"}, 20);
    AddFlags("Extension/", {"Attach MotionPlus"}, 50);
    if (Pick(12) == 0)
      m_text << "Extension = if(" << Input() << ", 1, 2)\n";
    else
      m_text << "Extension = " << PickOne({"None", "Nunchuk", "Nunchuk", "Classic", "Guitar"})
             << "\n";
    Add("Nunchuk/Buttons/", {"C", "Z"}, 60);
    AddStick("Nunchuk/Stick/");
    AddMotion("Nunchuk/");
    Add("Classic/Buttons/", {"A", "B", "X", "Y", "ZL", "ZR", "-", "+", "Home"}, 50);
    AddStick("Classic/Left Stick/");
    AddStick("Classic/Right Stick/");
    Add("Classic/Triggers/", {"L", "R", "L-Analog", "R-Analog"}, 40);
    Add("Classic/D-Pad/", DIRECTIONS, 50);
    Add("Guitar/Frets/", {"Green", "Red", "Yellow", "Blue", "Orange"}, 50);
    AddStick("Guitar/Stick/");
    Add("Guitar/Whammy/", {"Bar"}, 50);
    WriteFile("WiimoteNew.ini");

    m_text << "[GCPad1]\nDevice = CTR/0/Nintendo 3DS\n";
    Add("Buttons/", {"A", "B", "X", "Y", "Z", "Start"}, 60);
    AddStick("Main Stick/");
    AddStick("C-Stick/");
    Add("Triggers/", {"L", "R", "L-Analog", "R-Analog"}, 50);
    AddSettings("Triggers/", {"Threshold", "Dead Zone"}, 20);
    Add("D-Pad/", DIRECTIONS, 50);
    AddFlags("Options/", {"Always Connected"}, 20);
    WriteFile("GCPadNew.ini");
  }

private:
  using Names = std::vector<const char*>;
  static inline const Names DIRECTIONS{"Up", "Down", "Left", "Right"};

  int Pick(int n) { return int(m_rng() % n); }
  const char* PickOne(const Names& names) { return names[Pick(int(names.size()))]; }

  std::string Input()
  {
    static const Names NAMES{"A",
                             "B",
                             "X",
                             "Y",
                             "L",
                             "R",
                             "ZL",
                             "ZR",
                             "Start",
                             "D-Pad Up",
                             "Touch",
                             "Circle Pad Left",
                             "Circle Pad Right",
                             "Circle Pad Up",
                             "Circle Pad Down",
                             "C-Stick Left",
                             "C-Stick Right",
                             "C-Stick Up",
                             "C-Stick Down",
                             "Touch Left",
                             "Touch Right",
                             "Touch Up",
                             "Touch Down"};
    if (Pick(100) == 0)
      return "`Nobody/0/Nothing:Button`";
    return "`" + std::string(PickOne(NAMES)) + "`";
  }

  std::string Expression(int depth = 0)
  {
    const auto part = [&] { return depth == 2 ? Input() : Expression(depth + 1); };
    // Functions that remember something or know the time are rare, because a controller with one of
    // them is never at rest.
    if (m_has_memory && Pick(12) == 0)
    {
      switch (Pick(9))
      {
      case 0:
        return "toggle(" + part() + ")";
      case 1:
        return "toggle(" + part() + ", " + part() + ")";
      case 2:
        return "onPress(" + part() + ")";
      case 3:
        return "onChange(" + part() + ")";
      case 4:
        return "hold(" + part() + ", 0.1)";
      case 5:
        return "smooth(" + part() + ", 0.2)";
      case 6:
        return "($number = " + part() + ")";
      case 7:
        return "$number";
      default:
        return "timer(0.3)";
      }
    }
    switch (Pick(24))
    {
    case 0:
      return "!" + Input();
    case 1:
    case 2:
      return "(" + part() + " | " + part() + ")";
    case 3:
      return "(" + part() + " & " + part() + ")";
    case 4:
      return "(" + part() + " * 0.5)";
    case 5:
      return "(" + part() + " + " + part() + ")";
    case 6:
      return "(" + part() + " - 0.3)";
    case 7:
      return "(" + part() + " > 0.4)";
    case 8:
      return "if(" + part() + ", " + part() + ", 0.7)";
    case 9:
      return "max(" + part() + ", " + part() + ")";
    case 10:
      return "min(" + part() + ", 0.6)";
    case 11:
      return "not(" + part() + ")";
    case 12:
      return Pick(2) ? "1" : "0.25";
    case 13:
      return depth == 0 && Pick(4) == 0 ? "@(L+" + Input() + ")" : Input();
    case 14:
      return depth == 0 && Pick(4) == 0 ? Input() + " + +" : Input();
    default:
      return Input();
    }
  }

  void Add(const std::string& group, const Names& names, int percent)
  {
    for (const char* name : names)
    {
      if (Pick(100) < percent)
        m_text << group << name << " = " << Expression() << "\n";
      if (Pick(100) < percent / 10)
        m_text << group << name << "/Range = " << 25 * (1 + Pick(6)) << "\n";
    }
  }

  void AddSettings(const std::string& group, const Names& names, int percent)
  {
    for (const char* name : names)
    {
      if (Pick(100) >= percent)
        continue;
      m_text << group << name << " = ";
      if (Pick(12) == 0)
        m_text << Input() << " * 10 + 5\n";
      else
        m_text << 1 + Pick(40) << "\n";
    }
  }

  void AddFlags(const std::string& group, const Names& names, int percent)
  {
    for (const char* name : names)
    {
      if (Pick(100) < percent)
        m_text << group << name << " = " << (Pick(12) == 0 ? Input() : PickOne({"True", "False"}))
               << "\n";
    }
  }

  void AddStick(const std::string& group)
  {
    Add(group, DIRECTIONS, 60);
    Add(group, {"Modifier"}, 20);
    AddSettings(group, {"Dead Zone"}, 20);
  }

  void AddMotion(const std::string& base)
  {
    Add(base + "Shake/", {"X", "Y", "Z"}, 30);
    AddSettings(base + "Shake/", {"Intensity", "Frequency"}, 10);
    Add(base + "Tilt/", DIRECTIONS, 15);
    Add(base + "Tilt/", {"Forward", "Backward", "Modifier"}, 15);
    AddSettings(base + "Tilt/", {"Angle", "Velocity", "Dead Zone"}, 10);
    Add(base + "Swing/", DIRECTIONS, 10);
    Add(base + "Swing/", {"Forward", "Backward"}, 10);
    AddSettings(base + "Swing/", {"Distance", "Speed", "Return Speed", "Angle"}, 10);
    const int percent = Pick(6) == 0 ? 50 : 0;
    Add(base + "IMUAccelerometer/", DIRECTIONS, percent);
    Add(base + "IMUAccelerometer/", {"Forward", "Backward"}, percent);
  }

  void WriteFile(const char* name)
  {
    if (std::getenv("SHOW"))
      std::fprintf(stderr, "--- %s\n%s", name, m_text.str().c_str());
    std::ofstream(m_folder + "/" + name) << m_text.str();
    m_text.str("");
    m_has_memory = Pick(3) == 0;
  }

  std::mt19937& m_rng;
  const std::string m_folder;
  std::ostringstream m_text;
  bool m_has_memory = false;
};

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
  // The time only depends on the number of updates, not on how long the code takes.
  u64 nanoseconds = 1'000'000'000;
  cpu.Hook(g.Symbol("_ZNSt6chrono3_V212steady_clock3nowEv"), [&](Arm& a) {
    // (It returns a class, which goes to where the caller wants it.)
    a.Write<u32>(a.r[0], u32(nanoseconds));
    a.Write<u32>(a.r[0] + 4, u32(nanoseconds >> 32));
  });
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
  step("ApplyDefaultsOnce", g.Find("Dolphin3DS::Settings::ApplyDefaultsOnce()"));
  const u32 wsi = g.Allocate(64);
  std::memset(cpu.mem + wsi, 0, 64);
  const u32 ci = g.Symbol("g_controller_interface");
  step("ControllerInterface::Initialize", g.Find("ControllerInterface::Initialize("), {ci, wsi});
  step("Pad::Initialize", g.Find("Pad::Initialize()"));
  step("Wiimote::Initialize", g.Find("Wiimote::Initialize("), {0});
  step("Wiimote::ResetAllWiimotes", g.Find("Wiimote::ResetAllWiimotes()"));
  const u32 config = cpu.Call(g.Find("Wiimote::GetConfig()"));
  const u32 remote = cpu.Call(g.Find("InputConfig::GetController(int) const"), {config, 0});
  const u32 state = g.Allocate(512), pad = g.Allocate(16);
  const u32 update_input = g.Find("ControllerInterface::UpdateInput()");
  const u32 prepare = g.Find("WiimoteEmu::Wiimote::PrepareInput(");
  const u32 get_pad = g.Find("Pad::GetStatus(int)");
  const u32 get_selected = g.Find("ControllerEmu::Attachments::GetSelectedAttachment() const");
  const u32 select = g.Find("ControllerEmu::Attachments::SetSelectedAttachment(");
  const u32 swap = g.Find("WiimoteEmu::Wiimote::HandleExtensionSwap(");
  const u32 reset = g.Find("WiimoteEmu::Wiimote::Reset()");
  const u32 set_gate = g.Find("ControlReference::SetInputGate(bool)");
  const u32 load_remotes = g.Find("Wiimote::LoadConfig()"), load_pads = g.Find("Pad::LoadConfig()");
  // Where the remote's list of extensions is.
  u32 attachments = 0;
  cpu.trace = [&](Arm& a, u32 pc) {
    if (pc == get_selected)
      attachments = a.r[0];
  };
  step("PrepareInput", prepare, {remote, state, 1});
  cpu.trace = nullptr;
  if (!attachments)
  {
    std::printf("No extensions\n");
    return 1;
  }
  const auto pick = [&](int n) { return int(rng() % n); };
  Configurations configurations(rng, g.HostPath("sdmc:/3ds/Dolphin/Config"));
  int until = 0;
  u32 sensor_bar = 1, extension = 1;
  u64 instructions = 0, rest_updates = 0, pad_instructions = 0;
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
    }
    // (In the middle of a rest, too.)
    if (pick(100) == 0)
      sensor_bar ^= 1;
    if (pick(100) == 0)
      cpu.Call(set_gate, {u32(pick(3) != 0)});
    if (pick(250) == 0)
    {
      // The same one again, or another one.
      if (pick(4))
        configurations.Write();
      cpu.Call(load_remotes);
      cpu.Call(load_pads);
    }
    if (pick(200) == 0)
    {
      // None, Nunchuk, Classic Controller, guitar
      extension = pick(4);
      cpu.Call(select, {attachments, extension});
    }
    if (pick(200) == 0)
      cpu.Call(reset, {remote});
    // (As in Wiimote::Update(). The first one only takes the old extension away.)
    extension = cpu.Call(get_selected, {attachments});
    cpu.Call(swap, {remote, extension, 0});

    nanoseconds += 5'000'000;
    cpu.Call(update_input, {ci});
    std::memset(cpu.mem + state, 0, 512);
    u64 before = cpu.instructions;
    cpu.Call(prepare, {remote, state, sensor_bar});
    const u64 used = cpu.instructions - before;
    instructions += used;
    if (used < 12000)
      ++rest_updates;
    before = cpu.instructions;
    cpu.Call(get_pad, {pad, 0});
    pad_instructions += cpu.instructions - before;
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
    std::printf(" |");
    for (int b = 0; b < 12; ++b)
      std::printf(" %02X", cpu.Read<u8>(pad + b));
    std::printf("\n");
  }
  std::fprintf(stderr,
               "%s: %.0f instructions per update, %.0f%% of the updates at rest, "
               "%.0f instructions per GameCube controller\n",
               argv[1], double(instructions) / updates, rest_updates * 100.0 / updates,
               double(pad_instructions) / updates);
  return 0;
}
