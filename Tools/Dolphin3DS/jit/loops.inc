// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// (Part of harness.cpp.) The loops that the JIT has code of its own for (see KnownLoops.h). The
// programs do the same as those of the games, each time with other data. The results have to be the
// interpreter's, to the last bit, and take the emulated console the same time. The JIT's own code
// has to be what they come from, but not if a loop only looks like a known one.

#define GetKnownLoops GetKnownLoopsOfGames
#include "Core/PowerPC/JitArm11/KnownLoops.cpp"
#undef GetKnownLoops

namespace Loops
{
static std::vector<KnownLoop> GetLoopsOfGames()
{
  const std::span<const KnownLoop> loops = GetKnownLoopsOfGames();
  return {loops.begin(), loops.end()};
}

// These, and the one of the program that's being tested.
static std::vector<KnownLoop> s_known_loops = GetLoopsOfGames();

// What a program has for the test (see guest/known_loop.inc).
struct Program
{
  static constexpr std::string_view MARK = "KNOWN LOOP: ";
  using Word = PowerPC::BigEndian<u32>;

  // How often main calls which function with which arguments (those for r3 and so on, then the ones
  // for f1 and so on), and how long that took.
  Word calls;
  Word function;
  std::array<Word, 3> arguments;
  std::array<PowerPC::BigEndian<float>, 2> float_arguments;
  Word time;

  Word main;
  std::array<Word, 2> known_functions;
  std::array<Word, 2> other_functions;
  // For KnownLoop.
  Word kind;
  Word first_index;
  Word num_instructions;
  std::array<Word, 2> constants;
  std::array<Word, 4> cycles;
};

// Everything is in these parts of MEM1 and MEM2.
constexpr u32 MEM1_SIZE = 0x200000;
constexpr u32 MEM2_SIZE = 0x100000;
constexpr u32 FIRST_DATA_MEM1 = 0x80080000;
constexpr u32 FIRST_DATA_MEM2 = 0x90000000;
constexpr u32 END_OF_MEM2 = FIRST_DATA_MEM2 + 56 * 0x100000;  // what a game may use
constexpr u32 STACK = 0x801FF000;
// Where crt0.S counts them.
constexpr u32 INTERRUPTS = 0x80001898;

static u8* GetGuestPointer(u32 address)
{
  return address < FIRST_DATA_MEM2 ? g_ram + (address - 0x80000000) :
                                     g_exram + (address - FIRST_DATA_MEM2);
}

// Data for a loop: random, or about as much as a game has.
class LoopData
{
public:
  LoopData(u64 seed, bool is_typical) : m_is_typical(is_typical), m_rng(seed) {}
  virtual ~LoopData() = default;

  // Fills the memory, and sets the arguments for the function.
  void Make(Program* program)
  {
    const std::span<u8> mem1(GetGuestPointer(FIRST_DATA_MEM1), GetGuestPointer(STACK));
    const std::span<u8> mem2(g_exram, MEM2_SIZE);
    // (Read as floating point numbers, these aren't too large.)
    for (const std::span<u8> memory : {mem1, mem2})
      std::ranges::fill(memory, static_cast<u8>(Random(0x46)));
    MakeArguments(program);
  }

  // Of each call.
  virtual u32 GetRounds() const = 0;
  // Whether the JIT's own code has to be able to do this.
  bool IsUsual() const { return m_is_usual; }

  u32 Random(u32 end) { return static_cast<u32>(m_rng() % end); }

protected:
  virtual void MakeArguments(Program* program) = 0;

  static void Write(u32 address, u32 value)
  {
    *reinterpret_cast<PowerPC::BigEndian<u32>*>(GetGuestPointer(address)) = value;
  }
  static void WriteFloat(u32 address, float value) { Write(address, std::bit_cast<u32>(value)); }
  static u32 Read(u32 address)
  {
    return *reinterpret_cast<PowerPC::BigEndian<u32>*>(GetGuestPointer(address));
  }

  u32 Allocate(u32 size)
  {
    u32& next = m_next[Random(2)];
    const u32 address = next + 4 * (Random(3) == 0 ? Random(20) : 0);
    next = address + size;
    return address;
  }

  bool HasOption() { return !m_is_typical && Random(2) != 0; }

  u32 GetLength(u32 typical_length)
  {
    if (m_is_typical)
      return typical_length;
    switch (Random(100))
    {
    case 0:
      m_is_usual = false;
      return 1 + Random(31);
    case 1:
      return 32;
    case 2:
      return GetRounds() - 1 + Random(4);
    default:
      return 32 + Random(500);
    }
  }
  // Up to the given one. (Nothing may grow forever.)
  float GetFactor(float most = 1.0f)
  {
    switch (Random(20))
    {
    case 0:
      return 0.0f;
    case 1:
      return -0.5f * most;
    default:
      return static_cast<float>(Random(1000000)) / 1000000 * most;
    }
  }
  float GetSample()
  {
    switch (Random(20))
    {
    case 0:
      return 0.0f;
    case 1:
      return -0.0f;
    default:
      return (static_cast<float>(Random(1 << 24)) - (1 << 23)) / 256;
    }
  }

  u32 AllocateLine(u32 length)
  {
    const u32 address = Allocate(4 * length);
    for (u32 i = 0; i < length; ++i)
      WriteFloat(address + 4 * i, GetSample());
    return address;
  }
  // The samples that a game has are integers.
  u32 AllocateSamples(u32 count)
  {
    const u32 address = Allocate(4 * count);
    const u32 bits = 1 + Random(24);
    for (u32 i = 0; i < count; ++i)
      Write(address + 4 * i, Random(1U << bits) - (1U << (bits - 1)));
    return address;
  }

  const bool m_is_typical;
  bool m_is_usual = true;

private:
  std::mt19937_64 m_rng;
  std::array<u32, 2> m_next{FIRST_DATA_MEM1, FIRST_DATA_MEM2};
};

class WiiReverbData final : public LoopData
{
public:
  using LoopData::LoopData;
  u32 GetRounds() const override { return 96; }

private:
  void MakeArguments(Program* program) override
  {
    // Sometimes, two lines share a part of their memory.
    const bool shares_lines = !m_is_typical && Random(40) == 0;
    const float most = shares_lines ? 0.2f : 1.0f;
    if (shares_lines)
      m_is_usual = false;

    const u32 effect = Allocate(328);
    const auto set = [&](u32 offset, u32 value) { Write(effect + offset, value); };
    const auto set_factor = [&](u32 offset) { WriteFloat(effect + offset, GetFactor(most)); };
    const auto set_line = [&](u32 offset, u32 length) { set(offset, AllocateLine(length)); };

    const u32 early_length = GetLength(2000);
    const u32 last_tap = Random(early_length);
    set(24, early_length);
    for (const u32 i : {0, 1})
    {
      const u32 delay = !m_is_typical && Random(20) == 0 ? Random(5) : Random(early_length);
      if (delay != 0 && delay < 4)
        m_is_usual = false;
      set(12 + 4 * i, (last_tap + early_length - delay) % early_length);
    }
    set(20, last_tap);

    const u32 pre_delay_length = HasOption() ? GetLength(500) : 0;
    set(56, pre_delay_length != 0 ? Random(pre_delay_length) : 0);
    set(60, pre_delay_length);
    std::array<u32, 3> combs;
    for (u32 i = 0; i < 3; ++i)
    {
      combs[i] = GetLength(1800 + 250 * i);
      set(104 + 4 * i, Random(combs[i]));
      set(116 + 4 * i, combs[i]);
      set_factor(32 + 4 * i);
      set_factor(140 + 4 * i);
    }
    std::array<u32, 2> all_passes;
    for (u32 i = 0; i < 2; ++i)
    {
      all_passes[i] = GetLength(400 / (i + 1));
      set(176 + 4 * i, Random(all_passes[i]));
      set(184 + 4 * i, all_passes[i]);
    }
    for (u32 channel = 0; channel < 3; ++channel)
    {
      const u32 last = GetLength(50 + 10 * channel);
      set(212 + 4 * channel, Random(last));
      set(224 + 4 * channel, last);
      set_line(200 + 4 * channel, last);
      set_line(0 + 4 * channel, early_length);
      set_line(44 + 4 * channel, pre_delay_length);
      for (u32 i = 0; i < 3; ++i)
        set_line(68 + 12 * channel + 4 * i, combs[i]);
      for (u32 i = 0; i < 2; ++i)
        set_line(152 + 8 * channel + 4 * i, all_passes[i]);
      WriteFloat(effect + 252 + 4 * channel, GetSample());
    }
    if (shares_lines)  // the first comb filter with an all-pass filter
      set(68, Read(effect + 156) + 4 * Random(8));
    set_factor(248);
    set_factor(264);
    set(268, 0);  // flags
    set_factor(300);
    set_factor(308);
    set(312, HasOption() ? AllocateBuffers() : 0);
    set(316, HasOption() ? AllocateBuffers() : 0);
    set_factor(320);
    set_factor(324);
    program->arguments[0] = AllocateBuffers();
    program->arguments[1] = effect;
  }

  // Three buffers for samples. Returns where their addresses are.
  u32 AllocateBuffers()
  {
    const u32 pointers = Allocate(3 * 4);
    for (u32 i = 0; i < 3; ++i)
    {
      // Some are the same as the last one, or begin a sample later.
      const u32 kind = m_is_typical || m_last_buffer == 0 ? 0 : Random(100);
      const bool is_later = kind == 99;
      if (kind < 90)
        m_last_buffer = AllocateSamples(GetRounds() + 1);
      Write(pointers + 4 * i, m_last_buffer + (is_later ? 4 : 0));
      if (is_later)
        m_is_usual = false;
    }
    return pointers;
  }

  u32 m_last_buffer = 0;
};

class GameCubeReverbData final : public LoopData
{
public:
  using LoopData::LoopData;
  u32 GetRounds() const override { return 160; }

private:
  void MakeArguments(Program* program) override
  {
    // Sometimes, two lines share a part of their memory.
    const bool shares_lines = !m_is_typical && Random(40) == 0;
    const float most = shares_lines ? 0.2f : 1.0f;
    if (shares_lines)
      m_is_usual = false;

    const u32 channel = Random(3);
    const u32 effect = Allocate(452);
    // Those of the all-pass filters, then those of the comb filters.
    constexpr std::array<u32, 6> TYPICAL_LENGTHS{435, 151, 49, 1791, 2001, 2335};
    const auto get_line = [&](u32 i) { return effect + 60 * (channel + i / 3 * 3) + 20 * (i % 3); };
    for (u32 i = 0; i < 6; ++i)
      MakeLine(get_line(i), TYPICAL_LENGTHS[i], shares_lines && i == 3 ? get_line(1) : 0);
    WriteFloat(effect + 360, GetFactor(most));
    for (u32 i = 0; i < 3; ++i)
      WriteFloat(effect + 364 + 12 * channel + 4 * i, GetFactor(most));
    WriteFloat(effect + 400 + 4 * channel, GetSample());
    WriteFloat(effect + 412, GetFactor(most));
    WriteFloat(effect + 416, GetFactor(most));
    MakePreDelay(effect, channel);

    program->arguments[0] = AllocateSamples(GetRounds());
    program->arguments[1] = effect;
    program->arguments[2] = channel;
  }

  // If there's another line, it's a part of that one.
  void MakeLine(u32 line, u32 typical_length, u32 other_line)
  {
    u32 length = GetLength(typical_length);
    u32 address;
    if (other_line != 0)
    {
      const u32 other_length = Read(other_line + 8) / 4;
      length = std::min(length, other_length);
      address = Read(other_line + 12) + 4 * Random(other_length - length + 1);
    }
    else
    {
      address = AllocateLine(length);
    }
    const u32 write_index = Random(length);
    // Mostly, a sample only takes a little less than the line's length.
    u32 delay = length - 2;
    if (length < 3 || (!m_is_typical && Random(2) == 0))
      delay = Random(20) == 0 ? Random(std::min<u32>(length, 10)) : Random(length);
    if (delay < 8)
      m_is_usual = false;
    const u32 read_index = (write_index + length - delay) % length;
    u32 last = Read(address + 4 * ((read_index + length - 1) % length));
    if (!m_is_typical && Random(200) == 0)
    {
      last ^= 1U << Random(20);
      m_is_usual = false;
    }
    Write(line, 4 * write_index);
    Write(line + 4, 4 * read_index);
    Write(line + 8, 4 * length);
    Write(line + 12, address);
    Write(line + 16, last);
  }

  void MakePreDelay(u32 effect, u32 channel)
  {
    if (!HasOption())
    {
      Write(effect + 420, 0);
      return;
    }
    // The library writes to a place in the line, but always to the same one. If the line is too
    // short, that belongs to something else.
    constexpr u32 PLACE = 440 / 4;
    const u32 length = Random(20) == 0 ? 2 + Random(PLACE) : PLACE + 1 + Random(100);
    if (length <= PLACE)
      m_is_usual = false;
    const u32 address = AllocateLine(length);
    u32 index = Random(4) == 0 ? length - 2 : Random(length);
    if (index == PLACE)
    {
      // What the library writes is an address. As a floating point number, one in MEM1 is too small
      // for the 3DS's CPU, which has a zero instead.
      if (address < FIRST_DATA_MEM2)
        index = 0;
      else
        m_is_usual = false;
    }
    float sample = static_cast<float>(static_cast<s32>(Random(1 << 24)) - (1 << 23));
    if (Random(100) == 0)
    {
      sample += 0.25f;
      m_is_usual = false;
    }
    WriteFloat(address + 4 * index, sample);
    Write(effect + 420, length);
    Write(effect + 428 + 4 * channel, address);
    Write(effect + 440 + 4 * channel, address + 4 * index);
  }
};

class GameCubeCrosstalkData final : public LoopData
{
public:
  using LoopData::LoopData;
  // (Each round is for two samples.)
  u32 GetRounds() const override { return 80; }

private:
  void MakeArguments(Program* program) override
  {
    const u32 samples = 2 * GetRounds();
    program->arguments[0] = AllocateSamples(samples);
    program->arguments[1] = AllocateSamples(samples);
    if (!m_is_typical && Random(40) == 0)
    {
      program->arguments[1] = program->arguments[0] + 4 * Random(samples);
      m_is_usual = false;
    }
    for (auto& argument : program->float_arguments)
      argument = GetFactor();
  }
};

class TableSearchData final : public LoopData
{
public:
  using LoopData::LoopData;
  // (Of all searches together.)
  u32 GetRounds() const override { return m_rounds; }

private:
  static constexpr u32 ENTRY_SIZE = 24;
  static constexpr u32 KEY_OFFSET = 20;
  static constexpr u32 OTHER_KEY_OFFSET = 16;

  void MakeArguments(Program* program) override
  {
    const u32 count = m_is_typical ? 1500 : 1 + Random(Random(3) == 0 ? 30 : 2000);
    // If the table ends where the memory does, it's shorter than the game says, and has all keys.
    const bool is_at_end = !m_is_typical && Random(8) == 0;
    const u32 entries = is_at_end ? 1 + Random(count) : count;
    // Some keys can be there several times. (All other words of the table are the same.)
    const u32 different_keys = 1 + count * (1 + Random(3)) / 2;
    const u32 table =
        is_at_end ? END_OF_MEM2 - entries * ENTRY_SIZE : Allocate(entries * ENTRY_SIZE);
    for (u32 i = 0; i < entries; ++i)
    {
      const u32 entry = table + i * ENTRY_SIZE;
      const u32 key = GetKey(Random(different_keys));
      Write(entry + KEY_OFFSET, key);
      // (The function that looks for them elsewhere must not leave the memory either.)
      if (is_at_end)
        Write(entry + OTHER_KEY_OFFSET, key);
    }

    const u32 searches = 1 + Random(8);
    const u32 info = Allocate(3 * sizeof(u32));
    const u32 keys = Allocate(searches * sizeof(u32));
    Write(info, table);
    Write(info + 4, count);
    Write(info + 8, searches);
    // How far these searches get, and whether the JIT's own code is for one of them.
    m_is_usual = false;
    for (u32 i = 0; i < searches; ++i)
    {
      const u32 key = is_at_end ? Read(table + Random(entries) * ENTRY_SIZE + KEY_OFFSET) :
                                  GetKey(Random(different_keys));
      Write(keys + 4 * i, key);
      u32 rounds = 0;
      while (rounds < count && Read(table + rounds * ENTRY_SIZE + KEY_OFFSET) != key)
        ++rounds;
      m_rounds += std::min(rounds + 1, count);
      m_is_usual |= !is_at_end && count >= 16 && rounds != 0;
    }
    program->arguments[0] = keys;
    program->arguments[1] = info;
    program->arguments[2] = Allocate(searches * 7 * sizeof(u32));
  }

  static u32 GetKey(u32 index) { return index * 0x9E3779B1; }

  u32 m_rounds = 0;
};

static std::unique_ptr<LoopData> CreateData(const Program& program, u64 seed,
                                            bool is_typical = false)
{
  switch (static_cast<KnownLoop::Kind>(u32{program.kind}))
  {
  case KnownLoop::Kind::WiiReverb:
    return std::make_unique<WiiReverbData>(seed, is_typical);
  case KnownLoop::Kind::GameCubeReverb:
    return std::make_unique<GameCubeReverbData>(seed, is_typical);
  case KnownLoop::Kind::GameCubeCrosstalk:
    return std::make_unique<GameCubeCrosstalkData>(seed, is_typical);
  case KnownLoop::Kind::TableSearch:
    return std::make_unique<TableSearchData>(seed, is_typical);
  }
  return nullptr;
}

// Sets another rounding mode, and returns whether the JIT's own code still has to be able to do the
// loop. The interpreter only uses the mode for fctiw, and the JIT never does. So nothing can be
// compared if the loop has that instruction.
static bool ChangeRounding(const Program& program, u32 value)
{
  const auto kind = static_cast<KnownLoop::Kind>(u32{program.kind});
  if (kind != KnownLoop::Kind::GameCubeCrosstalk)
    g_ppc->fpscr.RN = static_cast<Common::FPU::RoundMode>(1 + value % 3);
  PowerPC::RoundingModeUpdated(*g_ppc);
  return kind != KnownLoop::Kind::GameCubeReverb;
}

static Program* LoadProgram(const char* path)
{
  u32 entry;
  g_jit->ClearCache();
  memset(g_ram, 0, RAM_SIZE);
  InitGuest(0x0000A032);
  if (!LoadElf(path, &entry))
    return nullptr;
  const std::string_view memory(reinterpret_cast<const char*>(g_ram), MEM1_SIZE);
  const size_t mark = memory.find(Program::MARK);
  if (mark == std::string_view::npos)
  {
    fmt::print("{}: no known loop\n", path);
    return nullptr;
  }
  auto* const program = reinterpret_cast<Program*>(g_ram + mark + Program::MARK.size());

  const u32 address = program->known_functions[0];
  const u32 num_instructions = program->num_instructions;
  s_known_loops = GetLoopsOfGames();
  KnownLoop loop{};
  loop.kind = static_cast<KnownLoop::Kind>(u32{program->kind});
  loop.first_instruction = ReadGuest32(address + 4 * program->first_index);
  loop.first_index = program->first_index;
  loop.num_instructions = num_instructions;
  loop.checksum = HarnessAccess::GetLoopChecksum(*g_jit, address, num_instructions);
  // (Those of the games' loops have the same values.)
  const auto game_loop = std::ranges::find(s_known_loops, loop.kind, &KnownLoop::kind);
  for (u32 i = 0; i < loop.constants.size(); ++i)
    loop.constants[i] = {program->constants[i], game_loop->constants[i].value};
  loop.cycles.round = program->cycles[0];
  loop.cycles.pre_delay = program->cycles[1];
  loop.cycles.inputs = program->cycles[2];
  loop.cycles.outputs = program->cycles[3];
  s_known_loops.push_back(loop);
  HarnessAccess::LookForKnownLoops(*g_jit);
  if (getenv("SHOW"))
  {
    fmt::print("{}: loop at instruction {} of {}, checksum 0x{:08X}, cycles {} + {} + {} + {}\n",
               path, loop.first_index, num_instructions, loop.checksum, loop.cycles.round,
               loop.cycles.pre_delay, loop.cycles.inputs, loop.cycles.outputs);
  }
  return program;
}

static void PrepareCalls(Program* program, LoopData* data, u32 function, u32 calls)
{
  program->calls = calls;
  program->function = function;
  program->time = 0;
  data->Make(program);
}

static void PrepareRun(const Program& program, u32 msr)
{
  InitGuest(msr);
  g_ppc->gpr[1] = STACK;
  g_ppc->pc = g_ppc->npc = program.main;
  LR(*g_ppc) = END_PC;
}

static bool RunCase(Program* program, u64 seed)
{
  const std::unique_ptr<LoopData> data = CreateData(*program, seed);
  const bool is_known = data->Random(8) != 0;
  const auto& functions = is_known ? program->known_functions : program->other_functions;
  const u32 calls = 1 + data->Random(4);
  PrepareCalls(program, data.get(), functions[data->Random(2)], calls);
  const bool has_interrupts = data->Random(3) == 0;
  g_irq_period = has_interrupts ? 500 + data->Random(20000) : 0;
  g_poll_period = has_interrupts ? 5000 : 100 + data->Random(40000);
  CoreTiming::g_max_slice_length = 100 + data->Random(40000);
  PrepareRun(*program, data->Random(2) ? 0x0000A032 : 0x00002032);
  for (u32 i = 13; i < 32; ++i)
  {
    g_ppc->gpr[i] = data->Random(0x7FFFFFFF);
    g_ppc->ps[i].SetBoth(static_cast<double>(data->Random(100)), data->Random(100) * 0.5);
  }
  bool is_usual = data->IsUsual();
  if (data->Random(30) == 0)
    is_usual &= ChangeRounding(*program, data->Random(3));
  // After something else ran, registers can have doubles that were singles before.
  g_format_changes = data->Random(10) == 0 ? 50 : 0;
  g_format_seed = static_cast<u32>(seed);
  is_usual &= g_format_changes == 0;
  WriteGuest32(INTERRUPTS, 0);

  const std::span<const u8> mem2(g_exram, MEM2_SIZE);
  const std::vector<u8> first_mem2(mem2.begin(), mem2.end());
  Snapshot first, expected, result;
  auto& timing = g_system->GetCoreTiming().GetGlobals();
  first.Take(MEM1_SIZE);
  const auto take_result = [&](Snapshot* snapshot) {
    const u32 time = std::exchange(program->time, 0);
    g_ppc->spr[SPR_TL] = g_ppc->spr[SPR_TU] = 0;
    snapshot->Take(MEM1_SIZE);
    return time;
  };
  // (Each step of the time base is several ticks, so where it starts matters.)
  timing.fake_TB_start_ticks = timing.global_timer;
  RunCore(false);
  const u32 expected_time = take_result(&expected);
  const std::vector<u8> expected_mem2(mem2.begin(), mem2.end());

  first.Restore();
  std::ranges::copy(first_mem2, g_exram);
  const u32 first_own_round = HarnessAccess::GetNumOwnRounds(*g_jit);
  timing.fake_TB_start_ticks = timing.global_timer;
  RunCore(true);
  const u32 own_rounds = HarnessAccess::GetNumOwnRounds(*g_jit) - first_own_round;
  const u32 time = take_result(&result);
  const auto get_interrupts = [](const Snapshot& snapshot) {
    return Common::swap32(&snapshot.ram[INTERRUPTS - 0x80000000]);
  };

  std::string differences = Compare(expected, result);
  if (const auto place = std::ranges::mismatch(expected_mem2, mem2);
      place.in1 != expected_mem2.end())
  {
    differences += fmt::format("  [{:08x}] is different\n",
                               FIRST_DATA_MEM2 + (place.in1 - expected_mem2.begin()));
  }
  // (Reading the time base in the middle of a block, the JIT doesn't know the cycles since that
  // began. And its usual code also counts the instructions that short jumps skip.)
  constexpr u32 MAX_SKIPPED = 13;  // of a round
  const u32 usual_rounds = calls * data->GetRounds() - own_rounds;
  const u32 max_longer = 1 + usual_rounds * MAX_SKIPPED / SystemTimers::TIMER_RATIO;
  if (!has_interrupts && time - expected_time + 1 > 1 + max_longer)
  {
    differences += fmt::format("  time {} instead of {}, with {} usual rounds\n", time,
                               expected_time, usual_rounds);
  }
  // They may come up to a round later, and so does the one after. But none may get lost because the
  // one before is still waiting.
  if (has_interrupts)
  {
    constexpr u32 MAX_DELAY = 700;
    const u32 count = get_interrupts(result), expected_count = get_interrupts(expected);
    if (count + 1 < expected_count * g_irq_period / (g_irq_period + MAX_DELAY))
      differences += fmt::format("  {} interrupts instead of {}\n", count, expected_count);
  }
  if (own_rounds != 0 && !is_known)
    differences += "  has code of its own\n";
  if (own_rounds == 0 && is_known && is_usual)
    differences += "  has no code of its own\n";
  if (differences.empty())
    return true;
  fmt::print("case {}: function {:08x}, {} calls, interrupts {}, slices {} and {}\n{}", seed,
             u32(program->function), calls, g_irq_period, g_poll_period,
             CoreTiming::g_max_slice_length, differences);
  return false;
}

// About how many cycles the 3DS takes for each round, with interrupts off and as much data as a
// game has.
static double GetCost(Program* program, u32 function)
{
  constexpr u32 CALLS = 40;
  const std::unique_ptr<LoopData> data = CreateData(*program, 1, true);
  PrepareCalls(program, data.get(), function, CALLS);
  g_irq_period = g_format_changes = 0;
  g_poll_period = CoreTiming::g_max_slice_length = MAX_SLICE_LENGTH;
  // (The first time, code has to be compiled, and nothing is in the caches.)
  for (u32 i = 0; i < 2; ++i)
  {
    ResetStatistics();
    PrepareRun(*program, 0x00002032);
    RunCore(true);
  }
  return static_cast<double>(g_sim.now) / (CALLS * data->GetRounds());
}
}  // namespace Loops

std::span<const KnownLoop> GetKnownLoops()
{
  return Loops::s_known_loops;
}

// SEED COUNT ELF... (CASE=n: only that one)
static int LoopsMain(int argc, char** argv)
{
  using namespace Loops;
  const u64 seed = strtoull(argv[1], nullptr, 0);
  const u32 count = strtoul(argv[2], nullptr, 0);
  u32 failures = 0;
  for (int i = 3; i < argc; ++i)
  {
    u32 cases = 0;
    Program* const program = LoadProgram(argv[i]);
    if (!program)
      return 2;
    for (u32 n = 0; n < count && failures < 5; ++n)
    {
      if (getenv("CASE") && strtoull(getenv("CASE"), nullptr, 0) != seed + n)
        continue;
      ++cases;
      failures += !RunCase(program, seed + n);
    }
    const double cost = GetCost(program, program->known_functions[0]);
    const double usual_cost = GetCost(program, program->other_functions[0]);
    fmt::print("{}: {} cases, {} failures; about {:.0f} cycles per round instead of {:.0f}\n",
               argv[i], cases, failures, cost, usual_cost);
    failures += cost > usual_cost / 2;
  }
  return failures != 0;
}
