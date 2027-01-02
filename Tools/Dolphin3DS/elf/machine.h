// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What the small system of the bare metal version (Source/Firm) needs to run on a PC: four cores of
// arm.h and the ARM9, page tables, interrupts, timers, and stand-ins for the devices that its
// drivers talk to. They answer, but they don't do anything: the GPU draws nothing, and the sound
// hardware only counts. There are no caches either, so mistakes with those don't show up here.
#pragma once

#include <algorithm>
#include <array>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include <elf.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "arm.h"

class Machine
{
public:
  static constexpr u32 NUM_CORES = 4;
  static constexpr u32 FCRAM = 0x20000000, FCRAM_SIZE = 0x10000000;
  static constexpr u32 VRAM = 0x18000000, VRAM_SIZE = 0x600000;
  static constexpr u32 EXTRA_RAM = 0x1F000000, EXTRA_RAM_SIZE = 0x400000;
  static constexpr u32 AXI = 0x1FF80000, AXI_SIZE = 0x80000;
  static constexpr u32 ARM9_RAM = 0x08000000, ARM9_RAM_SIZE = 0x180000;
  static constexpr u64 TICKS_PER_LINE = 24 * 451;
  static constexpr u64 TICKS_PER_FRAME = TICKS_PER_LINE * 414;
  // The lines in which each display reads its picture from memory.
  static constexpr u32 PICTURE_START[]{2, 82};
  static constexpr u32 PICTURE_END = 402;

  // Ticks of 268 MHz. Each round of instructions on all cores takes the same time.
  u64 now = 0;
  static constexpr u32 STEPS = 48, TICKS_PER_ROUND = 24;

  std::vector<u8> disk;
  // Of the system, the ARM9's with "9:" in front, and Dolphin's with "D:".
  std::map<std::string, u32> symbols;
  u32 pad = 0xFFF;  // Low bits are pressed buttons.
  void SetHomeButton(bool is_pressed)
  {
    if (is_pressed != m_is_home_pressed)
      m_power_events |= is_pressed ? 1u << 2 : 1u << 3;
    m_is_home_pressed = is_pressed;
  }
  bool restarted = false;
  std::string failure;
  std::vector<Arm*> cores;  // The last one is the ARM9.
  u32 registers_10[0x500000 / 4]{};
  bool verbose = false;
  // If it's not 0, the cores don't run at the same speed all the time, and not always alike.
  u32 random = 0;

  Machine()
  {
    m_memory_file = memfd_create("3ds", 0);
    if (ftruncate(m_memory_file, OFFSET_FCRAM + FCRAM_SIZE) != 0)
      std::abort();
    m_memory = static_cast<u8*>(mmap(nullptr, OFFSET_FCRAM + FCRAM_SIZE, PROT_READ | PROT_WRITE,
                                     MAP_SHARED, m_memory_file, 0));
    for (u32 i = 0; i < 2; ++i)
    {
      m_view[i] = static_cast<u8*>(mmap(nullptr, size_t(1) << 32, PROT_READ | PROT_WRITE,
                                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
      m_rights[i].resize(1 << 20);
    }
    for (u32 i = 0; i <= NUM_CORES; ++i)
    {
      Arm* const core = new Arm(m_view[i / NUM_CORES], m_rights[i / NUM_CORES].data());
      core->mode = Arm::SUPERVISOR;
      core->interrupts_off = true;
      core->on_fail = [this, i](Arm&, const std::string& what) {
        failure = "core " + std::to_string(i) + ": " + what;
      };
      core->on_access = [this, i](Arm& arm, u32 address, u32 size, bool write) {
        return i == NUM_CORES ? AccessArm9(arm, address, size, write) :
                                Access(arm, i, address, size, write);
      };
      core->on_system_register = [this, i](Arm& arm, u32 insn) { SystemRegister(arm, i, insn); };
      if (i != NUM_CORES)
      {
        core->on_misaligned = [this](Arm&, u32 address) {
          m_fault_address = address;
          m_fault_status = 1;
        };
      }
      cores.push_back(core);
    }
    // The ARM9 sees everything where it is.
    MapArm9(AXI, AXI_SIZE, OFFSET_AXI);
    MapArm9(FCRAM, FCRAM_SIZE, OFFSET_FCRAM);
    for (u32 page = 0; page < ARM9_RAM_SIZE >> 12; ++page)
      m_rights[1][(ARM9_RAM >> 12) + page] = 7;
    for (u32 page = 0x1FF8; page < 0x2000; ++page)
      m_rights[1][page] = 7;
    for (u32 page = 0xFFF00; page < 0xFFF04; ++page)
      m_rights[1][page] = 7;
    SetUpRegisters();
  }

  u8* GetPhysical(u32 address)
  {
    if (address >= FCRAM && address - FCRAM < FCRAM_SIZE)
      return m_memory + OFFSET_FCRAM + (address - FCRAM);
    if (address >= AXI && address - AXI < AXI_SIZE)
      return m_memory + OFFSET_AXI + (address - AXI);
    if (address >= VRAM && address - VRAM < VRAM_SIZE)
      return m_memory + OFFSET_VRAM + (address - VRAM);
    if (address >= EXTRA_RAM && address - EXTRA_RAM < EXTRA_RAM_SIZE)
      return m_memory + OFFSET_EXTRA + (address - EXTRA_RAM);
    return nullptr;
  }

  // Does what the program does that starts a .firm.
  bool LoadFirm(const std::string& path)
  {
    const std::string data = ReadFile(path);
    if (data.size() < 0x200 || data.compare(0, 4, "FIRM") != 0)
      return false;
    const auto word = [&data](size_t offset) {
      u32 value;
      std::memcpy(&value, data.data() + offset, 4);
      return value;
    };
    for (u32 i = 0; i < 4; ++i)
    {
      const u32 offset = word(0x40 + i * 0x30), address = word(0x44 + i * 0x30);
      const u32 size = word(0x48 + i * 0x30);
      u8* const to = address >= ARM9_RAM && address < ARM9_RAM + ARM9_RAM_SIZE ?
                         m_view[1] + address :
                         GetPhysical(address);
      if (!to || offset + size > data.size())
        return false;
      std::memcpy(to, data.data() + offset, size);
    }
    // Memory that nobody has cleared.
    for (u32 i = 0; i < FCRAM_SIZE; i += 0x1000)
    {
      if (i < 0x4000000 || i >= 0x8000000)
        std::memset(m_memory + OFFSET_FCRAM + i, 0xA5, 64);
    }
    cores[0]->r[15] = word(8);
    cores[NUM_CORES]->r[15] = word(12);
    m_running = 1 | 1 << NUM_CORES;
    return true;
  }

  void LoadSymbols(const std::string& path, const std::string& prefix)
  {
    const std::string data = ReadFile(path);
    const auto* header = reinterpret_cast<const Elf32_Ehdr*>(data.data());
    const auto* sections = reinterpret_cast<const Elf32_Shdr*>(data.data() + header->e_shoff);
    for (u32 i = 0; i < header->e_shnum; ++i)
    {
      if (sections[i].sh_type != SHT_SYMTAB)
        continue;
      const char* const names = data.data() + sections[sections[i].sh_link].sh_offset;
      const auto* symbol = reinterpret_cast<const Elf32_Sym*>(data.data() + sections[i].sh_offset);
      for (u32 j = 0; j < sections[i].sh_size / sizeof(Elf32_Sym); ++j, ++symbol)
      {
        if (symbol->st_name != 0 && names[symbol->st_name] != '$')
          symbols[prefix + (names + symbol->st_name)] = symbol->st_value;
      }
    }
  }

  // The name of the function around an address.
  std::string Describe(u32 address, const std::string& prefix = "") const
  {
    const std::pair<const std::string, u32>* best = nullptr;
    for (const auto& symbol : symbols)
    {
      const size_t colon = symbol.first.find(':');
      if (symbol.first.compare(0, colon + 1, prefix) == 0 && symbol.second <= address &&
          (!best || symbol.second > best->second))
      {
        best = &symbol;
      }
    }
    char text[256];
    std::snprintf(text, sizeof(text), "%08X %s+%X", address, best ? best->first.c_str() : "?",
                  best ? address - best->second : 0);
    return text;
  }

  // The ARM9's driver for the card isn't tested: its functions read and write an image instead.
  void HookDisk()
  {
    Arm& arm9 = *cores[NUM_CORES];
    arm9.Hook(symbols.at("9:InitializeCard"), [](Arm& arm) { arm.r[0] = 1; });
    arm9.Hook(symbols.at("9:IsCardWriteProtected"), [](Arm& arm) { arm.r[0] = 0; });
    arm9.Hook(symbols.at("9:GetCardSectors"), [this](Arm& arm) { arm.r[0] = disk.size() / 512; });
    const auto transfer = [this](Arm& arm, bool write) {
      const u64 position = u64(arm.r[1]) * 512;
      const u64 size = u64(arm.r[2]) * 512;
      if (position + size > disk.size())
      {
        arm.r[0] = 0;
        return;
      }
      u8* const memory = arm.mem + arm.r[0];
      for (u32 a = arm.r[0]; a < arm.r[0] + size; a += 512)
      {
        if (!(m_rights[1][a >> 12] & 1))
          return arm.Fail("the card's driver gets a bad address");
      }
      if (write)
        std::memcpy(disk.data() + position, memory, size);
      else
        std::memcpy(memory, disk.data() + position, size);
      (write ? sectors_written : sectors_read) += arm.r[2];
      ++card_requests;
      arm.r[0] = 1;
    };
    arm9.Hook(symbols.at("9:ReadCard"), [transfer](Arm& arm) { transfer(arm, false); });
    arm9.Hook(symbols.at("9:WriteCard"), [transfer](Arm& arm) { transfer(arm, true); });
    // Thumb code that does nothing.
    arm9.Hook(symbols.at("9:_init") & ~1u, [](Arm&) {});
    // This one touches registers of the card's controller only.
    arm9.Hook(symbols.at("9:TMIO_init"), [](Arm&) {});
  }
  u64 sectors_read = 0, sectors_written = 0, card_requests = 0;
  // What the GPU was asked to do, and how often a screen got another picture.
  u64 command_lists = 0, fills = 0, transfers = 0, pictures[2]{};
  // How often the GPU got something new before it was done with what came before. Programs rely on
  // the system for that: otherwise, half-drawn pictures are copied to the screen.
  u64 early_copies = 0;
  // A core that doesn't do anything any more from this time on, as if it waited with its interrupts
  // off.
  u32 stopped_core = ~0u;
  u64 stop_time = 0;
  // From then on, the screens don't say any more that they have shown a picture.
  u64 end_of_frames = ~0ull;

  bool IsReadable(u32 address) { return (m_rights[0][address >> 12] & 1) != 0 || Use(address); }
  bool IsRunning(u32 core) const { return (m_running >> core & 1) != 0; }

  // Until that time, a failure, or a restart.
  bool Run(u64 end)
  {
    while (now < end && failure.empty() && !restarted)
    {
      bool busy = false;
      for (u32 i = 0; i <= NUM_CORES; ++i)
      {
        if (!IsRunning(i) || (i == stopped_core && now >= stop_time))
          continue;
        Arm& core = *cores[i];
        m_core = i;
        const u32 steps = random == 0 ? STEPS : GetRandomSteps();
        for (u32 step = 0; step < steps; ++step)
        {
          const bool interrupt = i == NUM_CORES ? HasArm9Interrupt() : HasInterrupt(i);
          if (interrupt)
          {
            core.is_waiting = false;
            if (!core.interrupts_off)
              Interrupt(core, i);
          }
          if (core.is_waiting)
            break;
          busy = true;
          if (!(core.page_rights[core.r[15] >> 12] & 4) && !Fetch(core, i))
            break;
          core.Step();
          if (core.has_aborted)
            Abort(core);
          if (m_written_size != 0)
            FinishWrite(core);
          if (!failure.empty())
            return false;
        }
      }
      now += TICKS_PER_ROUND;
      if (!busy)
        now = std::max(now, std::min(GetNextEvent(), end));
      RunDevices();
    }
    return failure.empty();
  }

  // What a screen shows, as a PPM picture.
  bool SaveScreen(u32 screen, const std::string& path)
  {
    const u32 base = screen == 0 ? 0x400400 : 0x400500;
    const u32 address = Reg(base + ((Reg(base + 0x78) & 1) != 0 ? 0x6C : 0x68));
    const u32 stride = Reg(base + 0x90), format = Reg(base + 0x70) & 7;
    const u32 width = screen == 0 ? 400 : 320;
    const u32 bytes = format == 0 ? 4 : format == 1 ? 3 : 2;
    if (!GetPhysical(address))
      return false;
    std::ofstream file(path, std::ios::binary);
    file << "P6\n" << width << " 240\n255\n";
    for (u32 y = 0; y < 240; ++y)
    {
      for (u32 x = 0; x < width; ++x)
      {
        const u8* p = GetPhysical(address + x * stride + (239 - y) * bytes);
        u8 rgb[3];
        if (bytes == 2)
        {
          const u32 v = p[0] | p[1] << 8;
          rgb[0] = u8((v >> 11) * 255 / 31);
          rgb[1] = u8((v >> 5 & 63) * 255 / 63);
          rgb[2] = u8((v & 31) * 255 / 31);
        }
        else
        {
          p += bytes - 3;
          rgb[0] = p[2];
          rgb[1] = p[1];
          rgb[2] = p[0];
        }
        file.write(reinterpret_cast<const char*>(rgb), 3);
      }
    }
    return true;
  }

  static std::string ReadFile(const std::string& path)
  {
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), {});
  }

private:
  static constexpr u32 OFFSET_AXI = 0, OFFSET_VRAM = 0x100000;
  static constexpr u32 OFFSET_EXTRA = 0x800000, OFFSET_FCRAM = 0x1000000;
  static constexpr u32 IRQ_TIMER = 29;

  int m_memory_file;
  u8* m_memory;
  u8* m_view[2];
  std::vector<u8> m_rights[2];
  // What the page tables said when a page was used first, as the TLBs remember it.
  std::vector<u32> m_seen = std::vector<u32>(1 << 20);
  std::vector<bool> m_used_sections = std::vector<bool>(4096);
  bool m_has_mmu = false;
  // A New 3DS's memory is as large as an old one's until the processor's mode gets switched.
  bool m_has_all_memory = false;
  u32 m_running = 0;
  u32 m_core = 0;
  u32 m_written = 0, m_written_size = 0;

  u32 GetRandomSteps()
  {
    random ^= random << 13;
    random ^= random >> 17;
    random ^= random << 5;
    // Now and then, one of them falls behind for a while.
    return (random & 0xF000) == 0 ? 1 : 1 + random % (2 * STEPS);
  }

  u32& Reg(u32 offset) { return registers_10[offset / 4]; }

  void MapArm9(u32 address, u32 size, u32 offset)
  {
    if (mmap(m_view[1] + address, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
             m_memory_file, offset) == MAP_FAILED)
    {
      std::abort();
    }
    for (u32 page = address >> 12; page < (address + size) >> 12 && page < 1 << 20; ++page)
      m_rights[1][page] = 7;
  }

  // ---------------------------------------------------------------------------------------------
  // Memory

  // The entry for a page: physical address, and the rights in the lowest bits. 0 if there's none.
  u32 Translate(u32 address, bool* section)
  {
    *section = false;
    if (!m_has_mmu)
      return (address & ~0xFFFu) | 7;
    u32 entry;
    std::memcpy(&entry, GetPhysical(0x1FF84000) + (address >> 20) * 4, 4);
    if ((entry & 3) == 2)
    {
      *section = true;
      return (entry & 0xFFF00000) | (address & 0xFF000) | 1 | ((entry & 1 << 15) != 0 ? 0 : 2) |
             ((entry & 1 << 4) != 0 ? 0 : 4);
    }
    if ((entry & 3) != 1)
      return 0;
    const u8* const table = GetPhysical(entry & ~0x3FFu);
    if (!table)
      return 0;
    std::memcpy(&entry, table + (address >> 12 & 0xFF) * 4, 4);
    if ((entry & 2) == 0)
      return 0;
    return (entry & 0xFFFFF000) | 1 | ((entry & 1 << 9) != 0 ? 0 : 2) | ((entry & 1) != 0 ? 0 : 4);
  }

  // Makes memory appear where the page tables say. False if it isn't memory.
  bool Use(u32 address)
  {
    bool section;
    const u32 entry = Translate(address, &section);
    const u32 physical = entry & ~0xFFFu;
    u8* const memory = entry != 0 ? GetPhysical(physical) : nullptr;
    if (!memory)
      return false;
    if (physical >= FCRAM + FCRAM_SIZE / 2 && physical < FCRAM + FCRAM_SIZE && !m_has_all_memory)
    {
      char text[64];
      std::snprintf(text, sizeof(text), "%08X: the second half of the memory isn't on yet",
                    address);
      failure = text;
      return false;
    }
    const u32 page = address >> 12;
    const u32 pages = section ? 256 : 1;
    const u32 first = section ? page & ~0xFFu : page;
    const u32 start = section ? physical & ~0xFFFFFu : physical;
    if (mmap(m_view[0] + (size_t(first) << 12), size_t(pages) << 12, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_FIXED, m_memory_file, GetPhysical(start) - m_memory) == MAP_FAILED)
    {
      failure = "mmap failed";
      return false;
    }
    for (u32 i = 0; i < pages; ++i)
    {
      m_rights[0][first + i] = entry & 7;
      m_seen[first + i] = (start + (i << 12)) | (entry & 7);
    }
    m_used_sections[address >> 20] = true;
    return true;
  }

  void ForgetPages(bool all)
  {
    for (u32 i = 0; i < 4096; ++i)
    {
      if (!m_used_sections[i])
        continue;
      bool any = false;
      for (u32 page = i << 8; page < (i + 1) << 8; ++page)
      {
        if (m_rights[0][page] == 0)
          continue;
        bool section;
        if (all || Translate(page << 12, &section) != m_seen[page])
          m_rights[0][page] = 0;
        else
          any = true;
      }
      m_used_sections[i] = any;
    }
  }

  bool Access(Arm& arm, u32 core, u32 address, u32 size, bool write)
  {
    const u8 need = write ? 2 : 1;
    bool ok = true;
    for (u32 page = address >> 12; page <= (address + size - 1) >> 12; ++page)
    {
      if ((m_rights[0][page] & need) == 0)
        ok = Use(page << 12) && (m_rights[0][page] & need) != 0 && ok;
    }
    if (ok)
      return true;
    bool section;
    const u32 entry = Translate(address, &section);
    const u32 physical = (entry & ~0xFFFu) | (address & 0xFFF);
    if (entry == 0 || GetPhysical(physical))
      return Fault(address, write, entry == 0);
    if (!write)
    {
      for (u32 i = 0; i < size; i += 4)
      {
        const u32 value = ReadRegister(core, (physical & ~3u) + i);
        arm.Write<u32>((address & ~3u) + i, value);
      }
      return true;
    }
    m_written = address;
    m_written_size = size;
    return true;
  }

  // After the instruction.
  void FinishWrite(Arm& arm)
  {
    const u32 address = m_written, size = m_written_size;
    m_written_size = 0;
    if (m_core == NUM_CORES)
      return WriteArm9(arm, address, size);
    bool section;
    const u32 physical = (Translate(address, &section) & ~0xFFFu) | (address & 0xFFF);
    if (size >= 4)
    {
      for (u32 i = 0; i < size; i += 4)
        WriteRegister(m_core, physical + i, arm.Read<u32>(address + i), 0xFFFFFFFF);
      return;
    }
    const u32 shift = (address & 3) * 8;
    const u32 mask = (size == 1 ? 0xFF : 0xFFFF) << shift;
    WriteRegister(m_core, physical & ~3u, arm.Read<u32>(address & ~3u) & mask, mask);
  }

  u32 m_fault_address = 0, m_fault_status = 0;
  bool Fault(u32 address, bool write, bool missing)
  {
    m_fault_address = address;
    m_fault_status = (write ? 0x800 : 0) | (missing ? 7 : 15);
    return false;
  }
  void Abort(Arm& core)
  {
    core.has_aborted = false;
    m_written_size = 0;
    if (m_core == NUM_CORES)
    {
      core.Fail("data abort");
      return;
    }
    if (verbose)
      std::printf("data abort at %08X, address %08X\n", core.r[15] - 4, m_fault_address);
    core.EnterException(Arm::ABORT, 0x10, core.r[15] + 4);
  }

  // Before an instruction from a page that hasn't been used.
  bool Fetch(Arm& core, u32 index)
  {
    const u32 pc = core.r[15];
    if (index == NUM_CORES)
    {
      core.Fail("the ARM9 left its memory: " + Describe(pc));
      return false;
    }
    if (Use(pc) && (m_rights[0][pc >> 12] & 4) != 0)
      return true;
    if (verbose)
      std::printf("prefetch abort at %08X\n", pc);
    m_fault_status = 7;
    core.EnterException(Arm::ABORT, 0xC, pc + 4);
    return false;
  }

  void SystemRegister(Arm& arm, u32 core, u32 insn)
  {
    const bool read = (insn >> 20) & 1;
    const u32 n = (insn >> 16) & 15, m = insn & 15, op2 = (insn >> 5) & 7;
    u32& r = arm.r[(insn >> 12) & 15];
    if (n == 7 && m == 0 && op2 == 4)
    {
      arm.is_waiting = true;
      return;
    }
    if (core == NUM_CORES)
    {
      if (n == 1)
      {
        if (read)
          r = m_control[core];
        else
          m_control[core] = r;
      }
      else if (read)
      {
        r = 0;
      }
      return;
    }
    if (read)
    {
      switch (n)
      {
      case 0:
        r = m == 0 && op2 == 5 ? core : 0;
        return;
      case 1:
        r = op2 == 0 ? m_control[core] : 0;
        return;
      case 5:
        r = m_fault_status;
        return;
      case 6:
        r = m_fault_address;
        return;
      case 15:
        r = m == 12 && op2 != 0 ? static_cast<u32>(now) : 0;
        return;
      default:
        r = 0;
        return;
      }
    }
    if (n == 1 && op2 == 0)
    {
      m_control[core] = r;
      if ((r & 1) != 0 && !m_has_mmu)
      {
        m_has_mmu = true;
        ForgetPages(true);
      }
    }
    else if (n == 8)
    {
      ForgetPages(false);
    }
  }
  u32 m_control[NUM_CORES + 1]{};

  // ---------------------------------------------------------------------------------------------
  // Interrupts and timers

  struct Private
  {
    u32 enabled = 0xFFFF;
    u32 pending = 0;
    u8 senders[16]{};
    u32 timer_load = 0, timer_control = 0, timer_status = 0;
    u64 timer_start = 0;
  };
  Private m_private[NUM_CORES];
  u32 m_enabled[8]{}, m_pending[8]{};
  u8 m_target[256]{};
  bool m_distributor_on = false;
  // The counter of core 0's watchdog.
  u32 m_counter_control = 0, m_counter_load = 0;
  u64 m_counter_start = 0;
  // How much faster than half the ticks the timers run, as at 804 MHz.
  static constexpr u64 TIMER_SPEED = 3;

  void Raise(u32 id) { m_pending[id / 32] |= 1u << id % 32; }

  u32 FindInterrupt(u32 core) const
  {
    if (!m_distributor_on)
      return 1023;
    const Private& own = m_private[core];
    if (const u32 pending = own.pending & own.enabled)
      return static_cast<u32>(__builtin_ctz(pending));
    for (u32 i = 1; i < 4; ++i)
    {
      for (u32 pending = m_pending[i] & m_enabled[i]; pending != 0; pending &= pending - 1)
      {
        const u32 id = i * 32 + static_cast<u32>(__builtin_ctz(pending));
        if ((m_target[id] >> core & 1) != 0)
          return id;
      }
    }
    return 1023;
  }
  bool HasInterrupt(u32 core) const { return FindInterrupt(core) != 1023; }

  void Interrupt(Arm& core, u32 index)
  {
    core.EnterException(Arm::IRQ, 0x18, core.r[15] + 4);
    if (index == NUM_CORES)
      core.r[15] = ARM9_RAM;  // Where the boot ROM's vector jumps to.
  }

  static u64 ToTicks(u64 counts, u32 control)
  {
    return counts * ((control >> 8 & 0xFF) + 1) * 2 / TIMER_SPEED;
  }
  static u64 ToCounts(u64 ticks, u32 control)
  {
    return ticks * TIMER_SPEED / 2 / ((control >> 8 & 0xFF) + 1);
  }
  u64 GetTimerEnd(const Private& own) const
  {
    return (own.timer_control & 1) != 0 ?
               own.timer_start + ToTicks(own.timer_load, own.timer_control) :
               ~0ull;
  }

  // ---------------------------------------------------------------------------------------------
  // Devices

  struct Event
  {
    u64 time;
    u32 interrupt;
  };
  std::vector<Event> m_events;
  u64 m_next_frame = TICKS_PER_LINE * PICTURE_END;
  void RaiseLater(u32 interrupt, u64 ticks) { m_events.push_back({now + ticks, interrupt}); }
  // Interrupts 40, 41, 44 and 45 are the ends of two fills, a transfer and a command list. Two
  // fills may run at the same time.
  void StartGpuUnit(u32 interrupt, u64 ticks)
  {
    // A picture that gets copied to the screen has to be finished. (Copies from texture to texture
    // have this bit, and are parts of what the GPU draws.)
    constexpr u32 TEXTURE_COPY = 1 << 3;
    const bool is_for_screen = interrupt == 44 && (Reg(0x400C10) & TEXTURE_COPY) == 0;
    for (const Event& event : m_events)
    {
      if (is_for_screen && event.interrupt == 45)
        ++early_copies;
    }
    RaiseLater(interrupt, ticks);
  }

  u64 GetNextEvent() const
  {
    u64 next = m_next_frame;
    for (const Private& own : m_private)
      next = std::min(next, GetTimerEnd(own));
    for (const Event& event : m_events)
      next = std::min(next, event.time);
    return next;
  }

  void RunDevices()
  {
    for (Private& own : m_private)
    {
      if (now < GetTimerEnd(own))
        continue;
      own.timer_control &= ~1u;
      own.timer_status = 1;
      own.pending |= 1u << IRQ_TIMER;
    }
    for (size_t i = 0; i < m_events.size();)
    {
      if (m_events[i].time > now)
      {
        ++i;
        continue;
      }
      if (m_events[i].interrupt == 45)
        Reg(0x400034) |= 1u << 31;
      Raise(m_events[i].interrupt);
      m_events.erase(m_events.begin() + static_cast<long>(i));
    }
    if (now >= m_next_frame)
    {
      m_next_frame += TICKS_PER_FRAME;
      for (u32 screen = 0; screen < 2; ++screen)
      {
        if ((Reg(0x400474 + screen * 0x100) & 0x201) == 1 && now < end_of_frames)
          Raise(42 + screen);
      }
    }
  }

  void SetUpRegisters()
  {
    Reg(0x140FFC) = 7;       // A New 3DS.
    Reg(0x141300) = 0x0001;  // 268 MHz, one core pair.
    Reg(0x400474) = 0x10501;
    Reg(0x400574) = 0x10501;
    Reg(0x400464) = 0;
    m_scu[1] = 0x5013 | 3;
  }

  std::array<u32, 0x100> m_scu{};
  std::array<u32, 0x400> m_l2{};
  u32 m_pxi_from_11 = 0, m_pxi_from_9 = 0;  // The bytes that each side sent last.
  bool m_pxi_irq_11 = false, m_pxi_irq_9 = false;

  u32 ReadRegister(u32 core, u32 address)
  {
    if (address >= 0x17E10000 && address < 0x17E11000)
    {
      const u32 offset = address & 0xFFF;
      return offset == 0x77C || offset == 0x7BC || offset == 0x7FC ? 0 : m_l2[offset / 4];
    }
    if (address >= 0x17E00000 && address < 0x17E02000)
      return ReadPrivate(core, address - 0x17E00000);
    if (address < 0x10000000 || address >= 0x10500000)
      return 0;
    const u32 offset = address - 0x10000000;
    switch (offset)
    {
    case 0x146000:
      return pad;
    case 0x163000:
      return m_pxi_from_9 | (m_pxi_irq_11 ? 1u << 31 : 0);
    case 0x400454:
    case 0x400554:
      return static_cast<u32>(now % TICKS_PER_FRAME / TICKS_PER_LINE);
    case 0x16080C:  // From the sound chip: the pen is up, both sticks are in the middle.
    case 0x14280C:
    case 0x14380C:
      return 0x00180018;
    case 0x161000:
    case 0x144000:
    case 0x148000:
      return ReadI2c(offset);
    default:
      break;
    }
    if (offset >= 0x103400 && offset < 0x103800 && (offset & 0x1F) == 0xC)
      return ReadSoundChannel(offset);
    return Reg(offset);
  }

  // On a real 3DS, the displays may not survive it if something other than the next picture's
  // address changes while they read from memory.
  void CheckDisplays(u32 offset)
  {
    const bool is_shared =
        offset == 0x141200 || offset == 0x400004 || offset == 0x400050 || offset == 0x400054;
    for (u32 screen = 0; screen < 2; ++screen)
    {
      const u32 base = 0x400400 + screen * 0x100;
      const u32 own = offset - base;
      const bool is_own =
          own < 0x50 || (own >= 0x5C && own < 0x68) || own == 0x70 || own == 0x74 || own == 0x90;
      const u32 line = static_cast<u32>(now % TICKS_PER_FRAME / TICKS_PER_LINE);
      if ((is_shared || is_own) && (Reg(base + 0x74) & 1) != 0 && line >= PICTURE_START[screen] &&
          line < PICTURE_END)
      {
        failure = "display " + std::to_string(screen) + " was changed while it read line " +
                  std::to_string(line) + " (register " + std::to_string(offset) + ")";
      }
    }
  }

  void WriteRegister(u32 core, u32 address, u32 value, u32 mask)
  {
    if (address >= 0x17E10000 && address < 0x17E11000)
    {
      m_l2[(address & 0xFFF) / 4] = value;
      return;
    }
    if (address >= 0x17E00000 && address < 0x17E02000)
      return WritePrivate(core, address - 0x17E00000, value, mask);
    if (address < 0x10000000 || address >= 0x10500000)
      return;
    const u32 offset = address - 0x10000000;
    CheckDisplays(offset);
    u32& reg = Reg(offset);
    const u32 old = reg;
    reg = (reg & ~mask) | value;
    switch (offset)
    {
    case 0x141300:  // The clock: takes a moment, then tells that it's done.
      if ((mask & 0xFF) != 0 && (value & 0x8000) == 0)
      {
        reg |= 0x8000;
        m_has_all_memory = (value & 1) != 0;
        RaiseLater(88, 2000);
      }
      else
      {
        reg &= ~0x8000u;
      }
      return;
    case 0x141310:  // Cores 2 and 3.
      for (u32 i = 2; i < 4; ++i)
      {
        const u32 shift = i * 8;
        if ((mask >> shift & 0xFF) == 0)
          continue;
        const u32 byte = value >> shift & 0xFF;
        if (byte == 3)
        {
          // It starts in the boot ROM, where our address is laid over the vector.
          m_running |= 1u << i;
          cores[i]->r[15] = Reg(0x140424);
          reg = (old & ~mask) | 0x13u << shift;
        }
        else
        {
          reg = (old & ~mask) | (0x10u | (byte & 1)) << shift;
        }
      }
      return;
    case 0x163000:
      if ((mask & 0xFF00) != 0)
        m_pxi_from_11 = value >> 8 & 0xFF;
      if ((mask & 0xFF000000) != 0)
      {
        m_pxi_irq_11 = (value & 1u << 31) != 0;
        if ((value & 1u << 30) != 0 && m_pxi_irq_9)
          m_arm9_pending |= 1u << 12;
      }
      return;
    case 0x40001C:
    case 0x40002C:
      if ((value & 1) != 0)
      {
        ++fills;
        reg = (reg & ~1u) | 2;
        StartGpuUnit(offset == 0x40001C ? 40 : 41, 20000);
      }
      return;
    case 0x400C18:
      if ((value & 1) != 0)
      {
        ++transfers;
        reg = 0x100;
        StartGpuUnit(44, 30000);
      }
      return;
    case 0x401000:
      Reg(0x400034) &= ~(1u << 31);
      return;
    case 0x4018F0:
    case 0x4018F4:
      if ((value & 1) != 0)
      {
        ++command_lists;
        StartGpuUnit(45, 50000);
      }
      return;
    case 0x400478:
    case 0x400578:
      pictures[offset == 0x400578] += ((old ^ reg) & 1);
      reg &= 1;  // The others are only commands.
      return;
    case 0x161000:
    case 0x144000:
    case 0x148000:
      if ((mask & 0xFF00) != 0 && (reg & 0x8000) != 0)
        RunI2c(offset, reg);
      return;
    case 0x160800:
    case 0x142800:
    case 0x143800:
      reg &= ~0x8000u;  // Done already.
      return;
    default:
      break;
    }
    if (offset >= 0x103400 && offset < 0x103800 && (offset & 0x1F) == 0)
    {
      if ((value & mask & 1u << 14) != 0 || (value & 1u << 15) != 0)
        m_sound_start[(offset - 0x103400) / 0x20] = now;
    }
  }

  // Each channel plays its samples again and again.
  u64 m_sound_start[32]{};
  u32 ReadSoundChannel(u32 offset)
  {
    const u32 channel = (offset - 0x103400) / 0x20;
    const u32 base = offset & ~0x1Fu;
    const u32 rate = 0x10000 - (Reg(base) >> 16);
    const u32 size = Reg(base + 0x10);
    if (size == 0 || rate == 0)
      return Reg(offset);
    const u64 samples = (now - m_sound_start[channel]) / 4 / rate;
    return Reg(offset) + static_cast<u32>(samples * 2 % size);
  }

  u32 ReadPrivate(u32 core, u32 offset)
  {
    Private& own = m_private[core];
    switch (offset)
    {
    case 0x10C:
    {
      const u32 id = FindInterrupt(core);
      if (id >= 1020)
        return id;
      if (id >= 32)
      {
        m_pending[id / 32] &= ~(1u << id % 32);
        return id;
      }
      u32 sender = 0;
      if (id < 16)
      {
        sender = static_cast<u32>(__builtin_ctz(own.senders[id]));
        own.senders[id] &= own.senders[id] - 1;
        if (own.senders[id] != 0)
          return id | sender << 10;
      }
      own.pending &= ~(1u << id);
      return id | sender << 10;
    }
    case 0x604:
    {
      if ((own.timer_control & 1) == 0)
        return 0;
      const u64 counts = ToCounts(now - own.timer_start, own.timer_control);
      return counts >= own.timer_load ? 0 : own.timer_load - static_cast<u32>(counts);
    }
    case 0x608:
      return own.timer_control;
    case 0x60C:
      return own.timer_status;
    case 0x724:
      return m_counter_load - static_cast<u32>(ToCounts(now - m_counter_start, m_counter_control));
    default:
      break;
    }
    if (offset < 0x100)
      return m_scu[offset / 4];
    if (offset >= 0x1100 && offset < 0x1120)
      return offset == 0x1100 ? own.enabled : m_enabled[(offset - 0x1100) / 4];
    if (offset >= 0x1800 && offset < 0x1900)
    {
      u32 value;
      std::memcpy(&value, m_target + (offset - 0x1800), 4);
      return value;
    }
    return 0;
  }

  void WritePrivate(u32 core, u32 offset, u32 value, u32 mask)
  {
    Private& own = m_private[core];
    switch (offset)
    {
    case 0x600:
      own.timer_load = value;
      own.timer_start = now;
      return;
    case 0x608:
      own.timer_control = value;
      own.timer_start = now;
      return;
    case 0x60C:
      own.timer_status &= ~value;
      return;
    case 0x720:
      m_counter_load = value;
      m_counter_start = now;
      return;
    case 0x728:
      m_counter_control = value;
      m_counter_start = now;
      return;
    case 0x1000:
      m_distributor_on = (value & 1) != 0;
      return;
    case 0x1F00:
      for (u32 i = 0; i < NUM_CORES; ++i)
      {
        if ((value >> (16 + i) & 1) == 0)
          continue;
        // Core 1 waits in the boot ROM for its first one.
        if (i == 1 && !IsRunning(1))
        {
          std::memcpy(&cores[1]->r[15], GetPhysical(0x1FFFFFDC), 4);
          m_running |= 2;
          continue;
        }
        m_private[i].pending |= 1u << (value & 15);
        m_private[i].senders[value & 15] |= 1u << core;
      }
      return;
    default:
      break;
    }
    if (offset < 0x100)
    {
      m_scu[offset / 4] = value;
      return;
    }
    const u32 index = (offset & 0x7F) / 4;
    if (offset >= 0x1100 && offset < 0x1120)
      (index == 0 ? own.enabled : m_enabled[index]) |= value;
    else if (offset >= 0x1180 && offset < 0x11A0)
      (index == 0 ? own.enabled : m_enabled[index]) &= ~value | (index == 0 ? 0xFFFF : 0);
    else if (offset >= 0x1280 && offset < 0x12A0)
      (index == 0 ? own.pending : m_pending[index]) &= ~value;
    else if (offset >= 0x1800 && offset < 0x1900)
    {
      u32 old;
      std::memcpy(&old, m_target + (offset - 0x1800), 4);
      old = (old & ~mask) | value;
      std::memcpy(m_target + (offset - 0x1800), &old, 4);
    }
  }

  // Chips on the slow buses. Each transfer of a byte ends with an interrupt.
  struct I2cBus
  {
    u8 device = 0;
    u8 position = 0;
    u32 state = 0;  // 0: the next byte is the device's address, 1: a register, 2: data
    u32 count = 0;
  };
  I2cBus m_i2c[3];
  // The power chip's events, which are gone once they have been read.
  u32 m_power_events = 0;
  bool m_is_home_pressed = false;
  static u32 GetBus(u32 offset) { return offset == 0x161000 ? 0 : offset == 0x144000 ? 1 : 2; }
  u32 ReadI2c(u32 offset) { return Reg(offset); }
  void RunI2c(u32 offset, u32& reg)
  {
    I2cBus& bus = m_i2c[GetBus(offset)];
    const u8 control = u8(reg >> 8);
    u8 data = u8(reg);
    if ((control & 0x20) == 0 && (control & 2) != 0)
    {
      bus.device = data;
      if ((data & 1) == 0)
        bus.state = 1;
      bus.count = 0;
    }
    else if ((control & 0x20) == 0)
    {
      if (bus.state == 1)
      {
        bus.position = data;
        bus.state = 2;
      }
      else
      {
        if (bus.device == 0x4A && bus.position == 0x20 && offset == 0x144000)
          restarted = true;
        ++bus.position;
      }
    }
    else
    {
      data = ReadChip(bus, offset);
      ++bus.count;
      ++bus.position;
    }
    reg = (reg & 0xFFFF0000) | u32((control & ~0x80) | 0x10) << 8 | data;
    if ((control & 0x40) != 0)
      RaiseLater(offset == 0x161000 ? 84 : offset == 0x144000 ? 85 : 92, 6000);
  }
  u8 ReadChip(const I2cBus& bus, u32)
  {
    if (bus.device == 0x55)  // The second stick.
      return bus.count == 0 ? 0x80 : 0;
    if (bus.device == 0x4B)
    {
      static constexpr u8 CLOCK[] = {0x12, 0x34, 0x09, 0x05, 0x01, 0x01, 0x27};
      if (bus.position >= 0x30 && bus.position < 0x37)
        return CLOCK[bus.position - 0x30];
      if (bus.position >= 0x10 && bus.position < 0x14)
      {
        const u32 shift = (bus.position - 0x10) * 8;
        const u8 events = u8(m_power_events >> shift);
        m_power_events &= ~(0xFFu << shift);
        return events;
      }
      if (bus.position == 0x0B)
        return 80;  // Battery
      if (bus.position == 0x7F)
        return 4;
    }
    return 0;
  }

  // ---------------------------------------------------------------------------------------------
  // The ARM9's side

  u32 m_arm9_enabled = 0, m_arm9_pending = 0;
  bool HasArm9Interrupt() const { return (m_arm9_enabled & m_arm9_pending) != 0; }

  bool AccessArm9(Arm& arm, u32 address, u32 size, bool write)
  {
    if (address < 0x10000000 || address >= 0x10200000)
      return Fault(address, write, true);
    if (write)
    {
      m_written = address;
      m_written_size = size;
      return true;
    }
    for (u32 i = 0; i < size; i += 4)
    {
      const u32 a = (address & ~3u) + i;
      u32 value = 0;
      if (a == 0x10001000)
        value = m_arm9_enabled;
      else if (a == 0x10001004)
        value = m_arm9_pending;
      else if (a == 0x10008000)
        value = m_pxi_from_11 | (m_pxi_irq_9 ? 1u << 31 : 0);
      arm.Write<u32>(a, value);
    }
    return true;
  }

  void WriteArm9(Arm& arm, u32 address, u32 size)
  {
    for (u32 i = 0; i < size; ++i)
    {
      const u32 a = address + i;
      const u32 byte = arm.Read<u8>(a);
      const u32 shift = (a & 3) * 8;
      if ((a & ~3u) == 0x10001000)
      {
        m_arm9_enabled = (m_arm9_enabled & ~(0xFFu << shift)) | byte << shift;
      }
      else if ((a & ~3u) == 0x10001004)
      {
        m_arm9_pending &= ~(byte << shift);
      }
      else if (a == 0x10008001)
      {
        m_pxi_from_9 = byte;
      }
      else if (a == 0x10008003)
      {
        m_pxi_irq_9 = (byte & 0x80) != 0;
        if ((byte & 0x20) != 0 && m_pxi_irq_11)
          Raise(80);
      }
    }
  }
};
