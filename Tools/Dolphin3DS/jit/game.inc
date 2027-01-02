// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The functions of a game that dolphin.log lists, with made-up arguments in made-up memory: run by
// the interpreter and then by the JIT, which keeps what it has compiled and learned, like in a
// game. Included by harness.cpp.

#include "Core/PowerPC/PPCTables.h"

namespace GameCode
{
using Fuzz::Rng;

constexpr u32 PAGE = 0x1000;
// What pointers lead to: words of all kinds and mostly floats.
constexpr u32 OBJECTS = 0x81000000, FLOATS = 0x81040000, HEAP_SIZE = 0x40000;
constexpr u32 STACK = 0x810C0000, STACK_SIZE = 0x40000;
constexpr u32 RETURN_WORD = 0x4E800020;
// For the exception handlers and what they save.
constexpr u32 HANDLER_PAGE = 0x80001000;

// Pages of the emulated RAM are write-protected until the first write in a run.
struct Undo
{
  u32 page;
  std::array<u8, PAGE> before;
};
static std::vector<Undo> s_undo;
static bool s_tracks_writes = false;

static bool OnFirstWrite(const void* address)
{
  const uintptr_t offset = (uintptr_t)address - (uintptr_t)g_ram;
  if (!s_tracks_writes || offset >= RAM_SIZE)
    return false;
  const u32 page = u32(offset / PAGE);
  for (const Undo& undo : s_undo)
    if (undo.page == page)
      return false;
  Undo& undo = s_undo.emplace_back();
  undo.page = page;
  memcpy(undo.before.data(), g_ram + page * PAGE, PAGE);
  return mprotect(g_ram + page * PAGE, PAGE, PROT_READ | PROT_WRITE) == 0;
}

using Pages = std::map<u32, std::array<u8, PAGE>>;

static Pages CopyChangedPages()
{
  Pages pages;
  for (const Undo& undo : s_undo)
    memcpy(pages[undo.page].data(), g_ram + undo.page * PAGE, PAGE);
  return pages;
}

static void WritePages(const Pages& pages)
{
  for (const auto& [page, data] : pages)
  {
    OnFirstWrite(g_ram + page * PAGE);
    memcpy(g_ram + page * PAGE, data.data(), PAGE);
  }
}

// What the pages have become. Then they're as they were before.
static Pages TakeChangedPages()
{
  Pages pages;
  for (const Undo& undo : s_undo)
  {
    memcpy(pages[undo.page].data(), g_ram + undo.page * PAGE, PAGE);
    memcpy(g_ram + undo.page * PAGE, undo.before.data(), PAGE);
    mprotect(g_ram + undo.page * PAGE, PAGE, PROT_READ);
  }
  s_undo.clear();
  return pages;
}

struct Program
{
  std::set<u32> known;       // the instructions
  std::set<u32> code_pages;  // which have some of them
  std::vector<u32> entries;  // functions and blocks
  std::set<u32> functions;   // the ones that are called
  std::set<u32> stubs;       // the ones that the log doesn't show
};

static u32 BranchTarget(u32 address, u32 inst)
{
  const u32 offset =
      inst >> 26 == 18 ? u32(s32(inst << 6) >> 6) & ~3u : u32(s32(s16(inst & 0xFFFC)));
  return (inst & 2) != 0 ? offset : address + offset;
}

static Program ReadProgram(int argc, char** argv)
{
  Program program;
  // (No instruction has only ones.)
  memset(g_ram, 0xFF, RAM_SIZE);
  std::set<u32> blocks;
  for (int i = 0; i < argc; ++i)
  {
    FILE* const f = fopen(argv[i], "r");
    if (!f)
    {
      perror(argv[i]);
      _exit(2);
    }
    for (const Report& report : ReadReports(f))
    {
      for (const auto& [address, _] : report.blocks)
        blocks.insert(address | 0x80000000);
    }
    fclose(f);
  }
  for (u32 address = 0x80000000; address < 0x80000000 + RAM_SIZE; address += 4)
  {
    // (What isn't an instruction belongs to the unknown.)
    const u32 inst = ReadGuest32(address);
    if (inst == 0xFFFFFFFF || PPCTables::GetOpInfo(inst, address)->type == OpType::Unknown)
      continue;
    program.known.insert(address);
    program.code_pages.insert(address / PAGE);
  }
  for (const u32 address : program.known)
  {
    const u32 inst = ReadGuest32(address);
    if (inst >> 26 != 18 || (inst & 1) == 0)
      continue;
    const u32 target = BranchTarget(address, inst);
    if (program.known.contains(target))
      program.functions.insert(target);
    else if (target - 0x80000000 < RAM_SIZE)
      program.stubs.insert(target);
  }
  for (const u32 address : program.stubs)
    program.code_pages.insert(address / PAGE);
  std::set<u32> entries = program.functions;
  for (const u32 address : blocks)
    // (A little of what a game has copied to the start of the memory, without what that goes on to,
    // is no function.)
    if (address >= 0x80004000 && program.known.contains(address))
      entries.insert(address);
  program.entries.assign(entries.begin(), entries.end());
  return program;
}

// Unknown functions return, and all other code that isn't known ends the run.
static void FillGaps(const Program& program)
{
  for (u32 page = 0; page < RAM_SIZE / PAGE; ++page)
  {
    const u32 base = 0x80000000 + page * PAGE;
    if (base < 0x80170000 || program.code_pages.contains(base / PAGE))
    {
      for (u32 address = base; address < base + PAGE; address += 4)
        if (!program.known.contains(address))
          WriteGuest32(address, program.stubs.contains(address) ?
                                    RETURN_WORD :
                                    0x48000000 | ((END_PC - address) & 0x03FFFFFC));
    }
    else
    {
      memset(g_ram + page * PAGE, 0, PAGE);
    }
  }
}

static u32 FloatWord(Rng& r)
{
  const u32 k = r.U(100);
  float value = 0;
  if (k < 15)
    value = 0;
  else if (k < 25)
    value = 1;
  else if (k < 55)
    value = (float)(s32)(r.U(2001) - 1000) / (1 << r.U(8));
  else
    value = std::ldexp(1.0f + r.g() / 4294967296.0f, (int)r.U(16) - 8) * (r.P(50) ? 1 : -1);
  u32 word;
  memcpy(&word, &value, 4);
  return word;
}
static u32 Pointer(Rng& r)
{
  const u32 heap = r.P(60) ? OBJECTS : FLOATS;
  return heap + 0x4000 + r.U((HEAP_SIZE - 0x8000) / 16) * 16 + (r.P(20) ? r.U(4) * 4 : 0);
}
static u32 ObjectWord(Rng& r)
{
  const u32 k = r.U(100);
  return k < 45 ? Pointer(r) :
         k < 60 ? r.U(17) :
         k < 70 ? 0 :
         k < 90 ? FloatWord(r) :
         k < 95 ? r.U(0x10000) * 0x10001 :
                  r.g();
}
static u32 DataWord(Rng& r, bool floats)
{
  return floats ? r.P(92) ? FloatWord(r) : ObjectWord(r) : ObjectWord(r);
}

static void Poke(const char* words)
{
  for (const char* p = words; p && *p;)
  {
    char* end;
    const u32 address = strtoul(p, &end, 16);
    const u32 value = strtoul(end + 1, &end, 16);
    WriteGuest32(address, value);
    p = *end ? end + 1 : end;
  }
}

static void FillMemory(const Program& program, Rng& r)
{
  for (u32 page = 0x80004; page < 0x80000 + RAM_SIZE / PAGE; ++page)
  {
    const bool is_code = page < 0x80170 || program.code_pages.contains(page);
    if (is_code)
      continue;
    const bool is_heap = page >= OBJECTS / PAGE && page < STACK / PAGE;
    // The rest of the memory is big. A part of it is enough.
    if (page >= 0x80400 && !is_heap)
      continue;
    const bool floats = is_heap ? page >= FLOATS / PAGE && page < STACK / PAGE : r.P(50);
    for (u32 i = 0; i < PAGE; i += 4)
      WriteGuest32(page * PAGE + i, DataWord(r, floats));
  }
  static const char* const poke = getenv("POKE");
  Poke(poke);
}

// Where a function has its return address, seen from somewhere in the middle: the offset from r1,
// or 0 if the code doesn't say.
static u32 FindReturnSlot(const Program& program, u32 address)
{
  s32 offset = 0;
  for (u32 i = 0; i < 2000 && program.known.contains(address); ++i, address += 4)
  {
    const u32 inst = ReadGuest32(address);
    if (inst >> 16 == 0x8001)  // lwz r0,offset(r1)
      offset = s16(inst);
    else if (inst == 0x7C0803A6)  // mtlr r0
      return offset;
    else if (inst == RETURN_WORD)
      return 0;
  }
  return 0;
}

static void RandomRegisters(const Program& program, Rng& r, u32 entry)
{
  auto& s = *g_ppc;
  for (int i = 0; i < 32; ++i)
  {
    const u32 k = r.U(100);
    s.gpr[i] = k < 60 ? Pointer(r) : k < 80 ? r.U(17) : k < 85 ? 0 : k < 90 ? 1 : r.g();
    const u32 single = FloatWord(r);
    s.ps[i].SetBoth(ConvertToDouble(single), ConvertToDouble(r.P(50) ? single : FloatWord(r)));
  }
  static const char* const small_data = getenv("SDA");  // r13 and r2
  u32 r13 = 0x80300000, r2 = 0x80310000;
  if (small_data)
    sscanf(small_data, "%x,%x", &r13, &r2);
  s.gpr[13] = r13;
  s.gpr[2] = r2;
  s.gpr[1] = STACK - 0x2000 - r.U(64) * 8;
  for (u32 i = 0; i < 0x2000; i += 4)
    WriteGuest32(STACK - 0x2000 + i, DataWord(r, i / 256 % 2 != 0));
  s.cr.Set(r.g());
  s.SetXER(UReg_XER{r.U(2) << 29});
  CTR(s) = 1 + r.U(40);
  LR(s) = END_PC;
  if (const u32 slot = program.functions.contains(entry) ? 0 : FindReturnSlot(program, entry))
    WriteGuest32(s.gpr[1] + slot, END_PC);
  static constexpr std::array<u32, 8> GQRS = {0,          0x00040004, 0x00050005, 0x00060006,
                                              0x00070007, 0,          0,          0};
  for (u32 i = 0; i < 8; ++i)
    s.spr[SPR_GQR0 + i] = GQRS[i];
  s.pc = s.npc = entry;
}

enum class Result
{
  Same,
  Different,
  LeftCode,
  WrongAddress,
  Endless,
  Ignored,
};

struct State
{
  std::vector<u8> cpu, l1, gather;
  void Take()
  {
    cpu.assign((u8*)g_ppc, (u8*)g_ppc + sizeof(*g_ppc));
    const u8* const c = g_system->GetMemory().GetL1Cache();
    l1.assign(c, c + g_system->GetMemory().GetL1CacheSize());
    gather = g_gather;
    gather.insert(gather.end(), (u8*)g_ppc->gather_pipe_base_ptr, (u8*)g_ppc->gather_pipe_ptr);
  }
  void Restore() const
  {
    memcpy((void*)g_ppc, cpu.data(), cpu.size());
    memcpy(g_system->GetMemory().GetL1Cache(), l1.data(), l1.size());
    g_gather.clear();
    // The time slice that this was in is over. (Otherwise, emulated time could run backwards.)
    g_ppc->downcount = 0;
    g_system->GetCoreTiming().GetGlobals().slice_length = 0;
  }
};

static std::string ComparePages(const Pages& a, const Pages& b, u32 stack_pointer)
{
  std::set<u32> pages;
  for (const auto& [page, _] : a)
    pages.insert(page);
  for (const auto& [page, _] : b)
    pages.insert(page);
  std::string diff;
  for (const u32 page : pages)
  {
    const auto get = [&](const Pages& from) {
      const auto it = from.find(page);
      const u8* const p = it != from.end() ? it->second.data() : g_ram + page * PAGE;
      return std::vector<u8>(p, p + PAGE);
    };
    std::vector<u8> x = get(a), y = get(b);
    const u32 base = 0x80000000 + page * PAGE;
    // Functions that have returned need nothing on the stack any more, and some save arguments that
    // they haven't got.
    for (u32 i = 0; i < PAGE; i += 4)
      if (base + i >= STACK - STACK_SIZE && base + i < stack_pointer)
        memcpy(&y[i], &x[i], 4);
    if (base != HANDLER_PAGE && base != 0x80000000)
      diff += Fuzz::CompareWindow(x, y, base, true);
  }
  return diff;
}

static void WriteCode(u32 address, const std::vector<u32>& code)
{
  for (const u32 inst : code)
  {
    WriteGuest32(address, inst);
    address += 4;
  }
}

// Where the game's system has the current context (physical and virtual) and the one that the FPRs
// belong to, and offsets in a context.
constexpr u32 CURRENT_CONTEXT = 0x800000C0, CURRENT_CONTEXT_VIRTUAL = 0x800000D4;
constexpr u32 FPU_CONTEXT = 0x800000D8;
constexpr u32 PROGRAM_CONTEXT = HANDLER_PAGE, INTERRUPT_CONTEXT = HANDLER_PAGE + 0x400;
constexpr u32 CONTEXT_PS0 = 144, CONTEXT_FPSCR = 400, CONTEXT_SRR1 = 412, CONTEXT_FLAGS = 418;
constexpr u32 CONTEXT_GQR1 = 424, CONTEXT_PS = 456;

constexpr u32 MFSPR = 339, MTSPR = 467;
constexpr u32 RFI = 0x4C000064, ISYNC = 0x4C00012C;
constexpr u32 FPU_OFF = 0x000004E2;  // for rlwinm: every bit but MSR.FP

static u32 Rlwinm(u32 a, u32 s, u32 rest)
{
  return Fuzz::D(21, s, a, rest);
}
static u32 Call(u32 from, u32 to)
{
  return 0x48000001 | ((to - from) & 0x03FFFFFC);
}

// An interrupt switches the FPU off, and the next instruction that needs it switches it on again.
static void WriteSimpleHandlers(bool switches_fpu_off)
{
  using namespace Fuzz;
  constexpr u32 SRR1 = 27, SPRG2 = 274, SPRG3 = 275;
  WriteCode(0x80000900,
            switches_fpu_off ?
                std::vector<u32>{Spr(MTSPR, 3, SPRG3), Spr(MFSPR, 3, SRR1), Rlwinm(3, 3, FPU_OFF),
                                 Spr(MTSPR, 3, SRR1), Spr(MFSPR, 3, SPRG3), RFI} :
                std::vector<u32>{RFI});

  // All FPRs go to memory and back.
  constexpr u32 HANDLER = HANDLER_PAGE + 0xC00, SAVED_FPRS = HANDLER_PAGE;
  std::vector<u32> code = {Spr(MTSPR, 3, SPRG3),
                           Spr(MTSPR, 4, SPRG2),
                           Spr(MFSPR, 3, SRR1),
                           D(24, 3, 3, 0x2000),
                           Spr(MTSPR, 3, SRR1),
                           X(31, 4, 0, 0, 83),
                           D(24, 4, 4, 0x2000),
                           X(31, 4, 0, 0, 146),
                           ISYNC,
                           D(15, 3, 0, 0x8000),
                           D(24, 3, 3, SAVED_FPRS & 0xFFFF)};
  for (u32 i = 0; i < 32; ++i)
    code.insert(code.end(), {D(54, i, 3, i * 8), D(60, i, 3, 0x100 + i * 8)});
  for (u32 i = 0; i < 32; ++i)
    code.insert(code.end(), {D(56, i, 3, 0x100 + i * 8), D(50, i, 3, i * 8)});
  code.insert(code.end(), {Spr(MFSPR, 4, SPRG2), Spr(MFSPR, 3, SPRG3), RFI});
  WriteCode(HANDLER, code);
  WriteGuest32(0x80000800, 0x48000000 | (HANDLER - 0x80000800));
}

// Everything happens like in the game, whose system gives the FPU to another context only when that
// needs it. The interrupt has a context of its own. The game's code at 0x500 saves some registers
// for the handler, for FPU exceptions too, and its OSLoadContext loads all of them again.
static void WriteGameHandlers(Program* program, bool uses_fpu, u32 load_context)
{
  using namespace Fuzz;
  constexpr u32 SRR0 = 26, SRR1 = 27, GQR1 = 913, HID2 = 920;
  constexpr u32 INTERRUPT = HANDLER_PAGE + 0x800, SWITCH_FPU = HANDLER_PAGE + 0x940;
  constexpr u32 SAVE_FPU = HANDLER_PAGE + 0xA00, LOAD_FPU = HANDLER_PAGE + 0xC00;

  for (const auto& [vector, exception, handler] :
       {std::array{0x80000900u, 4u, INTERRUPT}, std::array{0x80000800u, 7u, SWITCH_FPU}})
  {
    for (u32 offset = 0; offset < 0x94; offset += 4)
    {
      const u32 inst = ReadGuest32(0x80000500 + offset);
      WriteGuest32(vector + offset, inst == D(14, 3, 0, 4) ? D(14, 3, 0, exception) : inst);
    }
    WriteGuest32(vector + 0x94, RFI);
    WriteGuest32(0x80003000 + exception * 4, handler);
  }
  // The rest of that function isn't always in a log.
  u32 rfi = load_context;
  while (program->known.contains(rfi))
    rfi += 4;
  WriteGuest32(rfi, RFI);

  WriteGuest32(CURRENT_CONTEXT, PROGRAM_CONTEXT & 0x3FFFFFFF);
  WriteGuest32(CURRENT_CONTEXT_VIRTUAL, PROGRAM_CONTEXT);
  WriteGuest32(FPU_CONTEXT, PROGRAM_CONTEXT);

  // r4 = the context that needs the FPU
  std::vector<u32> code = {
      X(31, 5, 0, 0, 83),
      D(24, 5, 5, 0x2000),
      X(31, 5, 0, 0, 146),
      ISYNC,
      D(32, 5, 4, CONTEXT_SRR1),
      D(24, 5, 5, 0x2000),
      Spr(MTSPR, 5, SRR1),
      D(15, 3, 0, 0x8000),
      D(32, 5, 3, FPU_CONTEXT & 0xFFFF),
      D(36, 4, 3, FPU_CONTEXT & 0xFFFF),
      X(31, 0, 5, 4, 0),
      0x41820014,  // beq
      D(11, 0, 5, 0),
      0x41820008,  // beq
  };
  code.push_back(Call(SWITCH_FPU + u32(code.size()) * 4, SAVE_FPU));
  code.push_back(Call(SWITCH_FPU + u32(code.size()) * 4, LOAD_FPU));
  code.insert(code.end(),
              {D(32, 3, 4, 128), 0x7C6FF120, D(32, 3, 4, 132), Spr(MTSPR, 3, 8),           // CR, LR
               D(32, 3, 4, 408), Spr(MTSPR, 3, SRR0), D(32, 3, 4, 136), Spr(MTSPR, 3, 9),  // CTR
               D(32, 3, 4, 140), Spr(MTSPR, 3, 1),                                         // XER
               D(40, 3, 4, CONTEXT_FLAGS), Rlwinm(3, 3, 0x7FA), D(44, 3, 4, CONTEXT_FLAGS),
               D(32, 5, 4, 20), D(32, 3, 4, 12), D(32, 4, 4, 16), RFI});
  WriteCode(SWITCH_FPU, code);

  // r5 = the context
  code = {D(40, 3, 5, CONTEXT_FLAGS), D(24, 3, 3, 1), D(44, 3, 5, CONTEXT_FLAGS)};
  for (u32 i = 0; i < 32; ++i)
    code.push_back(D(54, i, 5, CONTEXT_PS0 + i * 8));
  code.insert(code.end(), {0xFC00048E, D(54, 0, 5, CONTEXT_FPSCR), D(50, 0, 5, CONTEXT_PS0),
                           Spr(MFSPR, 3, HID2), Rlwinm(3, 3, 0x1FFF), 0x41820084});  // beq
  for (u32 i = 0; i < 32; ++i)
    code.push_back(D(60, i, 5, CONTEXT_PS + i * 8));
  code.push_back(RETURN_WORD);
  WriteCode(SAVE_FPU, code);

  // r4 = the context
  code = {D(40, 5, 4, CONTEXT_FLAGS), Rlwinm(5, 5, 0x7FF), 0x4D820020,  // beqlr
          D(50, 0, 4, CONTEXT_FPSCR), 0xFDFE058E,          Spr(MFSPR, 5, HID2),
          Rlwinm(5, 5, 0x1FFF),       0x41820084};  // beq
  for (u32 i = 0; i < 32; ++i)
    code.push_back(D(56, i, 4, CONTEXT_PS + i * 8));
  for (u32 i = 0; i < 32; ++i)
    code.push_back(D(50, i, 4, CONTEXT_PS0 + i * 8));
  code.push_back(RETURN_WORD);
  WriteCode(LOAD_FPU, code);

  code = {D(36, 0, 4, 0), D(36, 1, 4, 4), D(36, 2, 4, 8), D(47, 6, 4, 24)};
  for (u32 i = 0; i < 7; ++i)
    code.insert(code.end(), {Spr(MFSPR, 0, GQR1 + i), D(36, 0, 4, CONTEXT_GQR1 + i * 4)});
  code.insert(code.end(), {D(37, 1, 1, u32(-16)), X(31, 4, 31, 4, 444), D(15, 30, 0, 0x8000),
                           D(24, 30, 5, INTERRUPT_CONTEXT & 0xFFFF),
                           D(36, 5, 30, CURRENT_CONTEXT_VIRTUAL & 0xFFFF), Rlwinm(6, 5, 0xBE),
                           D(36, 6, 30, CURRENT_CONTEXT & 0xFFFF),
                           // From here on, there may be another exception (MSR.RI).
                           X(31, 6, 0, 0, 83), D(24, 6, 6, 2), X(31, 6, 0, 0, 146), ISYNC});
  // The handler leaves its own values in the registers.
  code.insert(code.end(), {D(14, 0, 0, 0x5A00), Spr(MTSPR, 0, 9), Spr(MTSPR, 0, 8)});
  for (const u32 reg : {3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 29})
    code.push_back(D(14, reg, 0, 0x5A00 + reg));
  if (uses_fpu)
  {
    for (const u32 fpr : {0, 1, 2, 7, 13})
      code.push_back(D(48, fpr, 31, fpr * 4));
    code.push_back(A(4, 3, 1, 2, 7, 29));  // ps_madd
  }
  code.insert(code.end(),
              {D(36, 31, 30, CURRENT_CONTEXT_VIRTUAL & 0xFFFF), Rlwinm(6, 31, 0xBE),
               D(36, 6, 30, CURRENT_CONTEXT & 0xFFFF), D(32, 5, 30, FPU_CONTEXT & 0xFFFF),
               X(31, 0, 5, 31, 0), 0x41820010,  // beq
               D(32, 6, 31, CONTEXT_SRR1), Rlwinm(6, 6, FPU_OFF), D(36, 6, 31, CONTEXT_SRR1),
               X(31, 31, 3, 31, 444)});
  code.push_back(Call(INTERRUPT + u32(code.size()) * 4, load_context));
  WriteCode(INTERRUPT, code);
}

static void LoadFPRs(u32 context)
{
  for (u32 i = 0; i < 32; ++i)
  {
    const u32 ps0 = context + CONTEXT_PS0 + i * 8;
    const u64 value = u64(ReadGuest32(ps0)) << 32 | ReadGuest32(ps0 + 4);
    g_ppc->ps[i].SetBoth(value, ConvertToDouble(ReadGuest32(context + CONTEXT_PS + i * 8 + 4)));
  }
}

#include "repairs.inc"

static bool s_trace = false;
static u64 s_bad_accesses = 0;

static void ForgetWrongAddresses()
{
  g_has_wrong_address = false;
  s_bad_accesses = g_system->GetMMU().GetNumBadAccesses();
}

static bool HasUsedWrongAddress()
{
  return g_has_wrong_address || g_system->GetMMU().GetNumBadAccesses() != s_bad_accesses;
}

// Functions may switch the FPU off. With FPUOFF=1, interrupts do so too, and the last one may have
// come after the last instruction that needs the FPU.
static void GetFPRsBack()
{
  g_ppc->msr.FP = 1;
  if (ReadGuest32(FPU_CONTEXT) == INTERRUPT_CONTEXT)
    LoadFPRs(PROGRAM_CONTEXT);
}

// By the interpreter.
static Result RunReference(const Program& program, Tracker* tracker)
{
  constexpr u32 MAX_INSTRUCTIONS = 20000;
  auto& timing = g_system->GetCoreTiming();
  timing.RemoveAllEvents(g_ev_poll);
  timing.RemoveAllEvents(g_ev_irq);
  g_phase = "interpreter";
  tracker->Start();
  ForgetWrongAddresses();
  for (u32 i = 0; i < MAX_INSTRUCTIONS; ++i)
  {
    // (On the PC, an address that's wrong for the game may be a right one for this program.)
    if (HasUsedWrongAddress())
      return Result::WrongAddress;
    const u32 pc = g_ppc->pc;
    if (pc == END_PC)
      return Result::Same;
    if (!program.known.contains(pc) && !program.stubs.contains(pc) &&
        ReadGuest32(pc) != (0x48000000 | ((END_PC - pc) & 0x03FFFFFC)))
    {
      return Result::LeftCode;
    }
    if (s_trace)
      printf("  %08x: %s\n", pc,
             Common::GekkoDisassembler::Disassemble(ReadGuest32(pc), pc).c_str());
    if (!tracker->Note(pc, ReadGuest32(pc)))
      return Result::WrongAddress;
    g_system->GetInterpreter().SingleStep();
  }
  return Result::Endless;
}

static u32 s_repairs = 0;

static Result RunCase(const Program& program, Rng& r, u32 entry, std::string* diff)
{
  constexpr u32 MAX_REPAIRS = 200, MAX_REPAIRS_OF_LOOPS = 20;
  static Tracker tracker(program);
  s_undo.clear();
  s_tracks_writes = true;
  g_system->GetPowerPC().Reset();
  g_system->GetGPFifo().Init();
  SetupBats(false);
  // Made-up addresses should lead to nothing at all rather than to the EFB or behind the RAM's end.
  g_ppc->spr[SPR_DBAT0U] = 0x800001FF;  // 16 MiB
  g_ppc->spr[SPR_DBAT1U] = 0xC00001FF;
  g_ppc->spr[SPR_DBAT2U] = 0x810000FF;  // 8 MiB
  g_ppc->spr[SPR_DBAT2L] = 0x01000002;
  g_system->GetMMU().DBATUpdated();
  g_ppc->msr.Hex = 0x0000A032;
  g_system->GetPowerPC().MSRUpdated();
  RandomRegisters(program, r, entry);
  // (What's there now, such as the arguments on the stack, is there in both runs.)
  Pages arguments = CopyChangedPages();
  u8* const l1 = g_system->GetMemory().GetL1Cache();
  for (u32 i = 0; i < 0x4000; i += 4)
  {
    const u32 word = Common::swap32(FloatWord(r));
    memcpy(l1 + i, &word, 4);
  }
  g_gather.clear();
  State init, ref, jit;
  init.Take();
  Rng repairs{Rng(r).g()};
  Result result;
  for (u32 count = 0, loops = 0;; ++count)
  {
    g_saw_subnormal = false;
    result = RunReference(program, &tracker);
    if (result == Result::Endless)
      ++loops;
    if (result == Result::Same || count == MAX_REPAIRS || loops == MAX_REPAIRS_OF_LOOPS)
      break;
    const std::optional<Repair> repair = tracker.FindRepair(result, repairs);
    if (!repair)
      break;
    ++s_repairs;
    TakeChangedPages();
    init.Restore();
    WritePages(arguments);
    const bool is_register = repair->origin.kind == Origin::Kind::Register;
    const u32 where = repair->origin.where;
    const u32 old_value = is_register ? u32(g_ppc->gpr[where]) : ReadGuest32(where);
    const u32 value = repair->keeps_difference ? old_value + repair->difference : repair->value;
    if (s_trace)
      printf("  ==== again, with %s%08x = %08x\n", is_register ? "register " : "", where, value);
    if (is_register)
      g_ppc->gpr[where] = value;
    else
      WriteGuest32(where, value);
    arguments = CopyChangedPages();
    init.Take();
  }
  GetFPRsBack();
  ref.Take();
  const Pages ref_pages = TakeChangedPages();
  if (result != Result::Same)
    return result;
  // The JIT takes subnormal singles for zeros, which can lead it anywhere in this program.
  if (g_saw_subnormal)
    return Result::Ignored;

  init.Restore();
  WritePages(arguments);
  ForgetWrongAddresses();
  g_max_ticks = g_system->GetCoreTiming().GetTicks() + 2000000;
  g_poll_period = r.P(50) ? 1 + r.U(r.P(50) ? 30 : 400) : 5000;
  if (s_trace)
  {
    for (u32 i = 0; i < 32; ++i)
      printf("  r%-2u %08x%s", i, u32(g_ppc->gpr[i]), i % 8 == 7 ? "\n" : "");
    printf("  cr %08x, ctr %08x, lr %08x, time slices of %u\n", g_ppc->cr.Get(), CTR(*g_ppc),
           LR(*g_ppc), u32(g_poll_period));
  }
  g_sim.on_call = s_trace ? TraceCall : nullptr;
  RunCore(true);
  g_sim.on_call = nullptr;
  if (s_trace)
    HarnessAccess::Blocks(*g_jit).RunOnBlocks(Core::CPUThreadGuard{*g_system},
                                              [entry](const JitBlock& b) {
                                                if (b.effectiveAddress - entry < 0x40)
                                                  DumpBlock(b, stdout);
                                              });
  GetFPRsBack();
  jit.Take();
  const Pages jit_pages = TakeChangedPages();

  Snapshot a, b;
  a.state = ref.cpu;
  b.state = jit.cpu;
  a.gather = ref.gather;
  b.gather = jit.gather;
  g_fp_tolerance = 1e-5;
  *diff = Compare(a, b, false);
  g_fp_tolerance = 0;
  *diff += ComparePages(ref_pages, jit_pages, u32(a.S().gpr[1]));
  if (ref.l1 != jit.l1)
    *diff += Fuzz::CompareWindow(ref.l1, jit.l1, 0xE0000000, true);
  if (g_timeout)
    *diff += "  only the JIT timed out\n";
  if (HasUsedWrongAddress())
    *diff += "  only the JIT has used a wrong address\n";
  return diff->empty() ? Result::Same : Result::Different;
}
}  // namespace GameCode

// SEED COUNT LOG...: COUNT made-up memories, in each of which CASES=n calls are tried. ONLY=address
// tries only that function, and CASE=n shows what one of the calls does. UNTESTED=1 lists the
// functions that never got to their end, in spite of all repairs (see repairs.inc). With FPUOFF=1,
// each interrupt switches the FPU off. CONTEXT=address of the game's OSLoadContext lets the game's
// own code save and load the registers.
static int GameMain(int argc, char** argv)
{
  using namespace GameCode;
  if (argc < 4)
    return 2;
  const u32 first = strtoul(argv[1], nullptr, 0), count = strtoul(argv[2], nullptr, 0);
  const u32 cases = getenv("CASES") ? atoi(getenv("CASES")) : 2000;
  const u32 only = getenv("ONLY") ? strtoul(getenv("ONLY"), nullptr, 16) : 0;
  const int shown_case = getenv("CASE") ? atoi(getenv("CASE")) : -1;
  const int max_failures = getenv("FAILURES") ? atoi(getenv("FAILURES")) : 20;
  const bool has_sessions = getenv("SESSIONS") != nullptr;
  ChooseMultiplyAdds();
  g_nan_to_zero = true;
  g_abi_compare = g_abi;
  setvbuf(stdout, nullptr, _IOLBF, 0);
  s_undo.reserve(4096);
  Common::RegisterMsgAlertHandler([](const char*, const char* text, bool, Common::MsgType) {
    if (getenv("ALERTS"))
      fprintf(stderr, "%s: %s\n", g_phase, text);
    g_has_wrong_address = true;
    return true;
  });
  InitGuest(0x0000A032);
  Program program = ReadProgram(argc - 3, argv + 3);
  FillGaps(program);
  if (const char* const load_context = getenv("CONTEXT"))
    WriteGameHandlers(&program, getenv("FPUOFF") != nullptr, strtoul(load_context, nullptr, 16));
  else
    WriteSimpleHandlers(getenv("FPUOFF") != nullptr);
  WriteGuest32(END_PC, 0x48000000);
  printf("%zu instructions, %zu functions, %zu entries, %zu unknown functions\n",
         program.known.size(), program.functions.size(), program.entries.size(),
         program.stubs.size());

  std::array<u32, 6> results{};
  std::map<u32, std::array<u32, 6>> results_of_entries;
  int failures = 0;
  std::map<u32, u32> failed;
  for (u32 seed = first; seed < first + count && failures < max_failures; ++seed)
  {
    Rng r(seed);
    s_tracks_writes = false;
    mprotect(g_ram, RAM_SIZE, PROT_READ | PROT_WRITE);
    FillMemory(program, r);
    mprotect(g_ram, RAM_SIZE, PROT_READ);
    HarnessAccess::Forget(*g_jit, seed, 0x80003000, 0x80003000);
    g_jit->ClearCache();
    for (u32 i = 0; i < cases && failures < max_failures; ++i)
    {
      if (has_sessions && i % 200 == 199)
        RestartSession();
      const u32 entry = only ? only : program.entries[r.U(program.entries.size())];
      // Several calls in a row, so that the JIT finds out more and more about it.
      const u32 repeats = 1 + r.U(8);
      for (u32 n = 0; n < repeats && failures < max_failures; ++n)
      {
        std::string diff;
        s_trace = shown_case == int(i * 10 + n);
        const Result result = RunCase(program, r, entry, &diff);
        ++results[int(result)];
        ++results_of_entries[entry][int(result)];
        if (result == Result::LeftCode || result == Result::Endless)
          break;
        if (result != Result::Different)
          continue;
        if (++failed[entry] <= 2)
        {
          ++failures;
          printf("---- seed %u, case %u: %08x\n%s", seed, i * 10 + n, entry, diff.c_str());
        }
      }
    }
  }
  s_tracks_writes = false;
  mprotect(g_ram, RAM_SIZE, PROT_READ | PROT_WRITE);
  if (getenv("UNTESTED"))
  {
    for (const auto& [entry, n] : results_of_entries)
      if (n[0] == 0)
        printf("untested: %08x (left the code %u, wrong addresses %u, endless %u)\n", entry, n[2],
               n[3], n[4]);
  }
  printf(
      "%u the same, %u different, %u left the code, %u used wrong addresses, %u endless, %u with "
      "subnormal singles ignored, %u interrupts, %u repairs\n",
      results[0], results[1], results[2], results[3], results[4], results[5], u32(g_irqs),
      s_repairs);
  return failures != 0;
}

// Compiles these blocks again. (On its own, so that a profiler can tell it from the rest.)
[[gnu::noinline]] static void CompileAgain(const std::vector<u32>& addresses)
{
  for (const u32 address : addresses)
  {
    g_ppc->pc = g_ppc->npc = address;
    g_jit->Jit(address);
  }
}

// What the JIT knows about a block besides its code: which memory it depends on, where it leads,
// the calls in it, and the formats of the FPRs.
static u32 GetFactsChecksum(const JitBlock& block)
{
  u32 checksum = 0;
  const auto add = [&checksum](u32 word) { checksum = std::rotl(checksum, 5) * 33 ^ word; };
  for (const auto& [begin, end] : block.physical_addresses)
  {
    add(begin);
    add(end);
  }
  for (const JitBlock::LinkData& link : block.linkData)
  {
    add(u32(link.exitPtrs - block.near_begin));
    add(link.exitAddress);
    add(link.call * 2 + link.return_point);
    add(link.known_fprs);
    add(link.double_fprs);
  }
  std::ranges::for_each(block.calls, add);
  for (const u32 word : {block.originalSize, block.checked_fprs, block.double_fprs,
                         block.single_operands, block.double_operands, block.exact_operands,
                         u32{block.loops}, u32{block.is_hot}, u32{block.can_be_kept},
                         u32{block.unchecked_guests}, u32{block.assumptions},
                         block.undefined_after_returns, u32(block.code_checksum)})
  {
    add(word);
  }
  return checksum;
}

// How long it takes to compile a game's functions, and then its busy blocks once more. The
// checksums (of the code and of the rest of the blocks) tell whether it's all still the same after
// a change, and CODE=file writes the code to a file. (Without the addresses of the routines that
// all blocks call, and with addresses in a block counted from its start: these aren't the same in
// every build of this program.) With HISTORY=percent, there are made-up memories of that many
// branches, as from the first runs.
static int CompileMain(int argc, char** argv)
{
  using namespace GameCode;
  const int rounds = atoi(argv[1]);
  InitGuest(0x0000A032);
  const Program program = ReadProgram(argc - 2, argv + 2);
  FillGaps(program);
  FILE* const f = fopen(argv[2], "r");
  const std::vector<Report> reports = ReadReports(f);
  fclose(f);

  HarnessAccess::Prepare(*g_jit);
  if (const char* const percent = getenv("HISTORY"))
  {
    HarnessAccess::GuessWays(*g_jit, 1, atoi(percent), *program.known.begin(),
                             *program.known.rbegin() + 4, ReadGuest32);
  }
  auto& cache = HarnessAccess::Blocks(*g_jit);
  std::vector<u32> normal = program.entries;
  std::set<u32> seen(normal.begin(), normal.end());
  for (size_t i = 0; i < normal.size(); ++i)
  {
    CompileAgain({normal[i]});
    const JitBlock* const block = cache.GetBlockFromStartAddress(normal[i], g_ppc->feature_flags);
    if (!block)
      continue;
    for (const auto& link : block->linkData)
      if (program.known.contains(link.exitAddress) && seen.insert(link.exitAddress).second)
        normal.push_back(link.exitAddress);
  }
  std::vector<u32> hot;
  if (!reports.empty())
    std::ranges::copy_if(reports.back().hot_blocks, std::back_inserter(hot),
                         [&](u32 address) { return program.known.contains(address); });
  std::ranges::sort(hot);

  FILE* const code_file = getenv("CODE") ? fopen(getenv("CODE"), "w") : nullptr;
  for (const auto& [name, addresses] : {std::pair{"normal", &normal}, {"hot", &hot}})
  {
    if (addresses == &hot && !reports.empty())
      HarnessAccess::SetPaths(*g_jit, reports.back().history, reports.back().hot_blocks);
    timespec before, after;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &before);
    for (int i = 0; i < rounds; ++i)
    {
      g_jit->ClearCache();
      CompileAgain(*addresses);
    }
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &after);
    const double us = (after.tv_sec - before.tv_sec) * 1e6 + (after.tv_nsec - before.tv_nsec) / 1e3;
    u32 blocks = 0, instructions = 0, bytes = 0, checksum = 0, facts = 0;
    cache.RunOnBlocks(Core::CPUThreadGuard{*g_system}, [&](const JitBlock& block) {
      ++blocks;
      instructions += block.originalSize;
      bytes += block.near_end - block.near_begin;
      facts = std::rotl(facts, 5) * 33 ^ GetFactsChecksum(block);
      for (const u8* code = block.normalEntry; code != block.near_end; code += sizeof(u32))
      {
        u32 word = *reinterpret_cast<const u32*>(code);
        if ((word & 0x0F000000) == 0x0B000000)
          word &= 0xFF000000;
        else if (word - u32(block.near_begin) < u32(block.near_end - block.near_begin))
          word -= u32(block.near_begin);
        checksum = std::rotl(checksum, 5) * 33 ^ word;
        if (code_file)
          fprintf(code_file, "%08x+%03x %08x\n", block.effectiveAddress,
                  u32(code - block.normalEntry), word);
      }
    });
    printf("%u %s blocks, %u instructions, %u bytes (%08x, %08x): %.1f us per block\n", blocks,
           name, instructions, bytes, checksum, facts,
           us / rounds / std::max<size_t>(addresses->size(), 1));
  }
  if (code_file)
    fclose(code_file);
  return 0;
}
