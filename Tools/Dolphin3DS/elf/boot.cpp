// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Starts the bare metal version (Source/Firm) the way a 3DS does, up to the list of games, and
// leaves it again. See machine.h for what's only pretended.
//
// boot FIRM BUILD_FOLDER [OUT_FOLDER] [SECONDS] [BUTTONS] [GAME]
//
// Buttons are presses of 0.2 seconds, such as 3:A,4.5:START, or longer ones, such as 6:HOME:1. The
// game is a .dol, .elf or .iso file.
//
// The build folder has the system's arm9.elf and arm11.elf, whose symbols tell where things are.
// The out folder gets pictures of both screens and the files that are on the card at the end.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>

#include "../../Source/Firm/Mailbox.h"
#include "elf/card.h"
#include "elf/machine.h"

// The emulated console's memory: on some page, with the exception handler of jit/guest/crt0.S.
static u32 FindEmulatedMemory(Machine& machine)
{
  for (u32 page = Machine::FCRAM; page < Machine::FCRAM + Machine::FCRAM_SIZE; page += 0x1000)
  {
    u32 words[2];
    std::memcpy(words, machine.GetPhysical(page) + 0x900, sizeof(words));
    if (words[0] == __builtin_bswap32(0x7C7043A6) && words[1] == __builtin_bswap32(0x38601800))
      return page;
  }
  return 0;
}

static void ShowCores(Machine& machine)
{
  for (u32 i = 0; i <= Machine::NUM_CORES; ++i)
  {
    const Arm& core = *machine.cores[i];
    std::printf("core %u: %s%s mode %02X, %llu instructions\n  pc %s\n", i,
                machine.IsRunning(i) ? "" : "off ", core.is_waiting ? "waiting" : "running",
                core.mode, static_cast<unsigned long long>(core.instructions),
                machine.Describe(core.r[15], i == Machine::NUM_CORES ? "9:" : "").c_str());
    std::printf("  lr %s\n",
                machine.Describe(core.r[14], i == Machine::NUM_CORES ? "9:" : "").c_str());
    if (core.failed)
    {
      for (u32 j = 0; j < 16; ++j)
        std::printf("  r%u %08X%s", j, core.r[j], j % 8 == 7 ? "\n" : "");
    }
  }
}

// Each request to the ARM9, and the answer to the one before.
static void TraceFiles(Machine& machine)
{
  u32 ask = 0;
  for (const auto& symbol : machine.symbols)
  {
    if (symbol.first.find("AskE14MailboxCommand") != std::string::npos)
      ask = symbol.second;
  }
  const auto* const mailbox =
      reinterpret_cast<const Mailbox*>(machine.GetPhysical(MAILBOX_ADDRESS));
  for (u32 i = 0; i < Machine::NUM_CORES; ++i)
  {
    machine.cores[i]->trace = [&machine, ask, mailbox](Arm& core, u32 pc) {
      if (pc != ask)
        return;
      std::string path;
      for (u32 j = 0; j < MAILBOX_MAX_PATH && mailbox->path[0][j] != 0; ++j)
        path += static_cast<char>(mailbox->path[0][j]);
      std::printf("  -> %u (%X)\n%.4f command %u: %X %X, path %s\n", mailbox->result,
                  mailbox->value[0], double(machine.now) / 268111856, core.r[0], mailbox->value[0],
                  mailbox->value[1], path.c_str());
    };
  }
}

// What the threads are doing. The distances are those of Thread in kernel/Scheduler.h.
static void ShowThreads(Machine& machine)
{
  const auto read = [&machine](u32 address) {
    u32 value = 0;
    if (machine.IsReadable(address))
      std::memcpy(&value, machine.cores[0]->mem + address, 4);
    return value;
  };
  constexpr u32 THREAD_SIZE = 360;
  const u32 threads = machine.symbols.at("_ZN4FirmL9s_threadsE");
  static constexpr const char* STATES[] = {"unused", "ready", "running", "waiting", "ended"};
  for (u32 thread = threads; (read(thread + 192) & 0xFF) != 0; thread += THREAD_SIZE)
  {
    const u32 state = read(thread + 192);
    const u32 stack_top = read(thread + THREAD_SIZE - 12) + 0x1000;
    const u32 pc = read(stack_top - 8);
    std::printf("thread %u: %s, core %u, priority %u, waits for %u objects, address %08X\n",
                read(thread + 200), STATES[state & 7], state >> 8 & 0xFF, read(thread + 196),
                read(thread + 212), read(thread + THREAD_SIZE - 16));
    if (pc < 0x00100000 || pc >= 0x02000000)
      continue;
    std::printf("    svc %02X %s\n", read(pc - 4) & 0xFF, machine.Describe(pc, "D:").c_str());
    std::printf("    %s\n", machine.Describe(read(thread + 24), "D:").c_str());
    // Return addresses on its stack, or what was one.
    const u32 stack = read(thread + 20);
    u32 shown = 0;
    for (u32 i = 0; i < 400 && shown < 14; ++i)
    {
      const u32 value = read(stack + i * 4);
      if (value < 0x00100000 || value >= 0x00751000 || (value & 3) != 0 ||
          ((read(value - 4) & 0x0F000000) != 0x0B000000 &&
           (read(value - 4) & 0x0FFFFFF0) != 0x012FFF30))
      {
        continue;
      }
      std::printf("    %s\n", machine.Describe(value, "D:").c_str());
      ++shown;
    }
  }
}

// Counts in which functions one core is, and prints the most frequent ones. PROFILE has the app's
// .elf file, the core's number, and from when to when: "Dolphin3DS.elf,0,3.5,8".
class Profile
{
public:
  Profile(Machine& machine, const std::string& settings) : m_machine(machine)
  {
    std::stringstream stream(settings);
    std::string elf, core, start, end;
    std::getline(stream, elf, ',');
    std::getline(stream, core, ',');
    std::getline(stream, start, ',');
    std::getline(stream, end, ',');
    machine.LoadSymbols(elf, "D:");
    machine.LoadSymbols(elf, "");
    m_start = std::atof(start.c_str());
    m_end = std::atof(end.c_str());
    machine.cores[std::atoi(core.c_str())]->trace = [this](Arm& arm, u32 pc) {
      // (A prime number, so that it doesn't go along with a loop.)
      constexpr u32 STEP = 997;
      if (++m_count % STEP != 0)
        return;
      const double time = double(m_machine.now) / 268111856;
      if (time >= m_start && time < m_end)
        ++m_samples[{pc, arm.r[14]}];
    };
  }

  void Print() const
  {
    std::map<u32, std::string> functions;
    for (const auto& [name, address] : m_machine.symbols)
    {
      if (name.compare(0, 2, "9:") != 0)
        functions.emplace(address & ~1u, name);
    }
    const auto get_name = [&functions](u32 address) {
      const auto it = functions.upper_bound(address);
      return it == functions.begin() ? std::string("?") : std::prev(it)->second;
    };
    std::map<std::string, u32> own, pairs;
    u32 total = 0;
    for (const auto& [place, count] : m_samples)
    {
      own[get_name(place.first)] += count;
      pairs[get_name(place.first) + "  <-  " + get_name(place.second)] += count;
      total += count;
    }
    for (const auto& [title, counts] : {std::pair{"functions", &own}, std::pair{"calls", &pairs}})
    {
      std::vector<std::pair<u32, std::string>> sorted;
      for (const auto& [name, count] : *counts)
        sorted.emplace_back(count, name);
      std::sort(sorted.rbegin(), sorted.rend());
      std::printf("%s, %u samples\n", title, total);
      for (size_t i = 0; i < sorted.size() && i < 40; ++i)
        std::printf("  %5.1f%% %s\n", 100.0 * sorted[i].first / total, sorted[i].second.c_str());
    }
  }

private:
  Machine& m_machine;
  double m_start = 0;
  double m_end = 0;
  u64 m_count = 0;
  std::map<std::pair<u32, u32>, u32> m_samples;
};

struct Press
{
  double time;
  u32 button;
  double length;
};
// The others have a bit each in the register for the buttons.
constexpr u32 HOME = 12;

static std::vector<Press> ReadPresses(const std::string& text)
{
  static constexpr const char* NAMES[] = {"A",    "B", "SELECT", "START", "RIGHT", "LEFT", "UP",
                                          "DOWN", "R", "L",      "X",     "Y",     "HOME"};
  std::vector<Press> presses;
  std::stringstream stream(text);
  for (std::string item; std::getline(stream, item, ',');)
  {
    const size_t colon = item.find(':');
    double length = 0.2;
    if (const size_t second = item.find(':', colon + 1); second != std::string::npos)
    {
      length = std::atof(item.c_str() + second + 1);
      item.resize(second);
    }
    for (u32 i = 0; i < std::size(NAMES); ++i)
    {
      if (colon != std::string::npos && item.substr(colon + 1) == NAMES[i])
        presses.push_back({std::atof(item.c_str()), i, length});
    }
  }
  return presses;
}

int main(int argc, char** argv)
{
  if (argc < 3)
  {
    std::puts("boot FIRM BUILD_FOLDER [OUT_FOLDER] [SECONDS] [BUTTONS] [GAME]");
    return 2;
  }
  const std::string build = argv[2];
  const std::string out = argc > 3 ? argv[3] : "";
  const double seconds = argc > 4 ? std::atof(argv[4]) : 6;
  const std::vector<Press> presses = argc > 5 ? ReadPresses(argv[5]) : std::vector<Press>();

  Machine machine;
  if (std::getenv("SEED"))
    machine.random = static_cast<u32>(std::atoi(std::getenv("SEED")));
  machine.verbose = std::getenv("VERBOSE") != nullptr;
  FatCard card(128);
  card.Add("3DS/DOLPHIN/README.TXT", "test");
  if (argc > 6)
  {
    std::string name =
        "3DS/DOLPHIN/GAMES/TEST" + std::filesystem::path(argv[6]).extension().string();
    std::transform(name.begin(), name.end(), name.begin(), ::toupper);
    card.Add(name, Machine::ReadFile(argv[6]));
  }
  machine.disk = std::move(card.data);
  if (!machine.LoadFirm(argv[1]))
  {
    std::puts("This isn't a .firm");
    return 2;
  }
  machine.LoadSymbols(build + "/arm11.elf", "");
  machine.LoadSymbols(build + "/arm9.elf", "9:");
  machine.HookDisk();
  if (std::getenv("FILES"))
    TraceFiles(machine);

  std::optional<Profile> profile;
  if (const char* const settings = std::getenv("PROFILE"))
    profile.emplace(machine, settings);

  // Everything the system prints, as it comes.
  const u32 printed = machine.symbols.at("_ZN4FirmL9s_printedE");
  size_t shown = 0;
  const auto show_text = [&] {
    const char* const text = reinterpret_cast<const char*>(machine.GetPhysical(printed));
    const size_t length = strnlen(text, 4096);
    std::fwrite(text + shown, 1, length - shown, stdout);
    std::fflush(stdout);
    shown = length;
  };

  constexpr u64 SECOND = 268111856;
  bool ok = true;
  // For the crash screen: a jump to where there's no code.
  if (const char* const time = std::getenv("STOP_CORE_2"))
  {
    machine.stopped_core = 2;
    machine.stop_time = static_cast<u64>(std::atof(time) * SECOND);
  }
  if (const char* const time = std::getenv("END_OF_FRAMES"))
    machine.end_of_frames = static_cast<u64>(std::atof(time) * SECOND);
  double crash_time = std::getenv("CRASH") ? std::atof(std::getenv("CRASH")) : 0;
  while (ok && !machine.restarted && machine.now < u64(seconds * SECOND))
  {
    machine.pad = 0xFFF;
    bool home = false;
    for (const Press& press : presses)
    {
      const double passed = double(machine.now) / SECOND - press.time;
      if (passed < 0 || passed >= press.length)
        continue;
      if (press.button == HOME)
        home = true;
      else
        machine.pad &= ~(1u << press.button);
    }
    machine.SetHomeButton(home);
    const bool is_crashing = crash_time != 0 && machine.now > u64(crash_time * SECOND);
    if (is_crashing && machine.cores[0]->mode == Arm::SYSTEM)
    {
      crash_time = 0;
      machine.cores[0]->r[15] = 0x00000100;
    }
    // Most of the time, the core waits. Small steps find a moment in which it doesn't.
    ok = machine.Run(machine.now + SECOND / (is_crashing ? 20000 : 20));
    show_text();
  }
  if (!ok)
    std::printf("\nstopped: %s\n", machine.failure.c_str());
  if (machine.restarted)
    std::puts("\nThe 3DS restarts.");
  std::printf("\nafter %.2f seconds:\n", double(machine.now) / SECOND);
  ShowCores(machine);
  if (profile)
    profile->Print();
  if (const char* const dolphin = std::getenv("THREADS"))
  {
    machine.LoadSymbols(dolphin, "D:");
    ShowThreads(machine);
  }
  std::printf("card: %llu requests, %llu sectors read, %llu written\n",
              static_cast<unsigned long long>(machine.card_requests),
              static_cast<unsigned long long>(machine.sectors_read),
              static_cast<unsigned long long>(machine.sectors_written));
  std::printf("GPU: %llu command lists, %llu fills, %llu transfers; new pictures: %llu and %llu\n",
              static_cast<unsigned long long>(machine.command_lists),
              static_cast<unsigned long long>(machine.fills),
              static_cast<unsigned long long>(machine.transfers),
              static_cast<unsigned long long>(machine.pictures[0]),
              static_cast<unsigned long long>(machine.pictures[1]));
  if (machine.early_copies != 0)
  {
    std::printf("%llu pictures were copied to the screen while the GPU still drew.\n",
                static_cast<unsigned long long>(machine.early_copies));
    ok = false;
  }
  // On a real 3DS, parts of the two pictures get mixed up if both are in main memory.
  const auto is_in_video_memory = [&machine](u32 display) {
    const u32 address =
        machine.registers_10[(display +
                              ((machine.registers_10[(display + 0x78) / 4] & 1) ? 0x6C : 0x68)) /
                             4];
    return address >= Machine::VRAM && address < Machine::VRAM + Machine::VRAM_SIZE;
  };
  std::printf("screens: in %s and %s memory, formats %08X and %08X\n",
              is_in_video_memory(0x400400) ? "video" : "main",
              is_in_video_memory(0x400500) ? "video" : "main", machine.registers_10[0x400470 / 4],
              machine.registers_10[0x400570 / 4]);
  for (u32 i = 0; i < 32; ++i)
  {
    const u32* const channel = &machine.registers_10[(0x103400 + i * 0x20) / 4];
    if ((channel[0] & 0x4000) == 0 || !machine.GetPhysical(channel[3]))
      continue;
    const s16* const samples = reinterpret_cast<const s16*>(machine.GetPhysical(channel[3]));
    const u32 count = channel[4] / 2;
    std::printf("sound channel %u: %.0f Hz, volume %08X, %u samples from %d to %d\n", i,
                67027964.0 / (0x10000 - (channel[0] >> 16)), channel[1], count,
                *std::min_element(samples, samples + count),
                *std::max_element(samples, samples + count));
  }
  // jit/guest/screen.c tells how far it got.
  constexpr u32 PROGRESS = 0x2F20;
  if (const u32 memory = FindEmulatedMemory(machine))
  {
    u32 progress;
    std::memcpy(&progress, machine.GetPhysical(memory + PROGRESS), 4);
    progress = __builtin_bswap32(progress);
    std::printf("game: picture %u, step %u\n", progress >> 4, progress & 15);
  }

  if (!out.empty())
  {
    std::filesystem::create_directories(out);
    machine.SaveScreen(0, out + "/top.ppm");
    machine.SaveScreen(1, out + "/bottom.ppm");
    card.data = std::move(machine.disk);
    for (const FatCard::File& file : card.List())
    {
      std::printf("%10u %s%s\n", file.size, file.path.c_str(), file.is_folder ? "/" : "");
      if (file.is_folder || file.size > 1 << 20)
        continue;
      const std::filesystem::path path = out + "/card" + file.path;
      std::filesystem::create_directories(path.parent_path());
      std::ofstream(path, std::ios::binary) << card.Read(file);
    }
  }
  return ok ? 0 : 1;
}
