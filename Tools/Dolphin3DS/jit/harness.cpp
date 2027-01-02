// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Runs PowerPC programs with Dolphin's interpreter and with the real JitArm11 (generated ARM code
// in a simulator), and compares registers and memory.
//
//   jit ELF...                      programs of guest-programs, which end by themselves
//   jit self ROUNDS SEED ELF...     programs that check themselves, with interrupts at random times
//   jit fuzz SEED COUNT             random programs; with COUNT = 1, it shows the program
//   jit waits ELF...                programs that wait for interrupts
//   jit formats ELF...              programs with NaNs and doubles where singles are usual
//   jit time COUNT SEED             the time base register
//   jit order SEED COUNT            made-up ARM code after the scheduler has reordered it
//   jit frames ELF...               a small game whose drawing code can be skipped
//   jit functions FILE [PERCENT]    what can be skipped in a game (draw-code.py writes the file)
//   jit hot LOG [ADDRESS...]        compiles the blocks of a game that dolphin.log lists
//   jit game SEED COUNT LOG...      runs a game's functions, as far as dolphin.log lists them
//
// README.md lists the most useful settings (environment variables).
#include <array>
#include <cinttypes>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <elf.h>
#include <functional>
#include <malloc.h>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <tuple>
#include <ucontext.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Common/CTR/BackgroundLog.h"
#include "Common/CTR/Cores.h"
#include "Common/CTR/Firm.h"
#include "Common/CTR/Worker.h"
#include "Common/FileUtil.h"
#include "Common/GekkoDisassembler.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/Logging/LogManager.h"
#include "Common/MsgHandler.h"
#include "Common/Swap.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/CPU.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/MemoryChanges.h"
#include "Core/HW/SystemTimers.h"
#include "Core/PowerPC/DrawCode/CallRecord.h"
#include "Core/PowerPC/DrawCode/DrawFunctions.h"
#include "Core/PowerPC/DrawCode/Skipper.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/Interpreter/Interpreter_FPUtils.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/JitArm11/JitArm11Memory.h"
#include "Core/PowerPC/JitArm11/KnownLoops.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PPCAnalyst.h"
#include "Core/PowerPC/PPCSymbolDB.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/CPMemory.h"
#include "VideoCommon/FrameSkip.h"
#include "VideoCommon/VertexLoaderBase.h"
#include "arm/armsim.h"
#include "harness.h"

static ArmSimulator g_sim;
static u8* g_region = nullptr;
static size_t g_region_size = 4 * 1024 * 1024;
alignas(16) static u8 g_stack[0x80000];
static u32 g_flushes = 0, g_line_flushes = 0;

// FARSPLIT=1: what if the code beside the main path was somewhere else? Only for the cache model.
static const bool g_far_split = getenv("FARSPLIT");
static void PlaceBlock(const void* begin, const void* end);

namespace JitArm11Memory
{
u8* GetCodeRegion(size_t* size, size_t* hot_size)
{
  *size = g_region_size;
  *hot_size = g_region_size / 4;
  return g_region;
}
void FlushCode(const void* begin, const void* end, std::span<u8* const> patches)
{
  g_flushes++;
  g_sim.FlushCode(begin, end);
  g_line_flushes += u32(patches.size());
  for (const u8* const patch : patches)
    g_sim.FlushCode(patch, patch + 4);
  if (g_far_split)
    PlaceBlock(begin, end);
  if (getenv("DUMPALL"))  // every block as it was compiled, even if it's erased later
  {
    char name[64];
    snprintf(name, sizeof name, "/tmp/jitseq_%03u.bin", g_flushes);
    printf("jitseq_%03u: %08x, %u bytes at %08x\n", g_flushes,
           Core::System::GetInstance().GetPPCState().pc, u32((const u8*)end - (const u8*)begin),
           u32(uintptr_t(begin)));
    FILE* f = fopen(name, "wb");
    fwrite(begin, 1, (const u8*)end - (const u8*)begin, f);
    fclose(f);
  }
}
void CleanCode(const void*, const void*)
{
}
bool IsEndiannessKept(u8*)
{
  return true;
}
void* AllocateTable(size_t size)
{
  void* const table = memalign(4096, size);
  memset(table, 0, size);
  g_sim.readable.push_back(
      {u32(uintptr_t(table)), u32(uintptr_t(table)) + u32(size), "dispatch table"});
  return table;
}
void FreeTable(void* table)
{
  std::erase_if(g_sim.readable, [table](const ArmSimulator::Range& range) {
    return range.begin == u32(uintptr_t(table));
  });
  free(table);
}
void StartCatchingAborts(FindExitFunction find_exit, void* context)
{
  g_sim.find_exit = find_exit;
  g_sim.find_exit_context = context;
}
void StopCatchingAborts()
{
  g_sim.find_exit = nullptr;
}
bool BeginRiskyTest()
{
  return !getenv("NOTRAPS");
}
void EndRiskyTest()
{
}
// In the simulator, all other memory is out of reach.
bool IsUnmapped(u32 address, u32 size)
{
  for (const auto* ranges : {&g_sim.writable, &g_sim.readable})
    for (const ArmSimulator::Range& range : *ranges)
      if (range.begin < u64{address} + size && address < range.end)
      {
        fprintf(stderr, "%08x-%08x isn't free: %s\n", address, address + size, range.name);
        return false;
      }
  return true;
}
}  // namespace JitArm11Memory

// --- The other core ---
//
// With FIRSTRUNS=1, blocks are compiled there. Without threads, that happens in one go, either
// right away or when the program has gone on for a while. So a mistake shows if one of the two
// needs what the other one changes, and it's the same each time. BACKGROUND=threads is for real
// threads, and BACKGROUND=0 for none.

static std::mt19937 g_worker_rng;
static u32 g_polls_left = 0;
static bool g_has_threads = false;
// The process that the thread is in. (The random programs run in processes of their own.)
static pid_t g_worker_process = 0;
static std::thread* g_worker_thread = nullptr;
static u32 g_jobs = 0;

int Common::CTR::GetHelperCore()
{
  return 3;
}

bool Common::CTR::Worker::Start(Function function, void* context, size_t, int, int)
{
  const char* const mode = getenv("BACKGROUND");
  if (mode && !strcmp(mode, "0"))
    return false;
  g_has_threads = mode && !strcmp(mode, "threads");
  m_function = function;
  m_context = context;
  m_is_stopping = false;
  m_thread = this;
  return true;
}

void Common::CTR::Worker::Stop()
{
  if (!m_thread)
    return;
  Wait();
  if (g_worker_process == getpid())
  {
    m_is_stopping = true;
    m_has_job.Set();
    g_worker_thread->join();
    delete g_worker_thread;
    g_worker_process = 0;
  }
  m_thread = nullptr;
}

void Common::CTR::Worker::Run(void* any_worker)
{
  Worker& worker = *static_cast<Worker*>(any_worker);
  __builtin_ia32_ldmxcsr(__builtin_ia32_stmxcsr() | 0x8040);
  while (true)
  {
    worker.m_has_job.Wait();
    if (worker.m_is_stopping)
      return;
    worker.m_function(worker.m_context);
    worker.m_is_busy.store(false, std::memory_order_release);
    worker.m_has_finished.Set();
  }
}

void Common::CTR::Worker::Begin()
{
  ++g_jobs;
  g_polls_left = g_worker_rng() % 16;
  m_has_finished.Reset();
  m_is_busy.store(true, std::memory_order_release);
  if (!g_has_threads)
  {
    m_is_waiting = g_worker_rng() % 2 != 0;
    if (!m_is_waiting)
      m_function(m_context);
    return;
  }
  if (g_worker_process != getpid())
  {
    g_worker_process = getpid();
    g_worker_thread = new std::thread(Run, this);
  }
  m_has_job.Set();
}

bool Common::CTR::Worker::IsDone()
{
  if (!g_has_threads && !HasFinished() && g_polls_left-- == 0)
    Wait();
  return HasFinished();
}

void Common::CTR::Worker::Wait()
{
  if (g_has_threads)
  {
    while (!HasFinished())
      m_has_finished.Wait();
  }
  else if (!HasFinished())
  {
    if (m_is_waiting)
      m_function(m_context);
    m_is_busy.store(false, std::memory_order_release);
  }
}

// Where the reports go that would be in the dolphin.log.
static std::string* g_log;

void Common::CTR::BackgroundLog::Write(Common::Log::LogType, std::string text)
{
  if (g_log)
    *g_log += text + "\n";
}

bool g_all_hot = !getenv("TIERS");

void ArmSimEnterCode(const u8* code, void* context, const u8* entry)
{
  g_sim.r[0] = (u32)(uintptr_t)context;
  g_sim.r[1] = (u32)(uintptr_t)entry;
  g_sim.r[13] = (u32)(uintptr_t)(g_stack + sizeof(g_stack));
  for (int i = 4; i < 12; i++)
    g_sim.r[i] = 0x44440000 + i;
  g_sim.Run((u32)(uintptr_t)code);
}

static u64 g_prof[16];
static const char* const PROF_NAMES[16] = {"gprLDR", "gprSTR", "crLDR", "crSTR", "pcSTR",   "downc",
                                           "xer",    "spr",    "fprLD", "fprST", "stOther", "table",
                                           "memLD",  "memST",  "rev",   "alu/br"};
// HOTPC=1: how often each instruction ran and how many cycles went by until the next one.
struct PcCost
{
  u32 count;
  u64 cycles;
};
static std::vector<PcCost> g_pc_costs;
static u32 g_last_pc_offset = ~0u;
static u64 g_last_pc_time = 0;
static void CountPc(const ArmSimulator& sim)
{
  const u32 offset = (sim.r[15] - (u32)(uintptr_t)g_region) / 4;
  if (g_last_pc_offset < g_pc_costs.size())
  {
    g_pc_costs[g_last_pc_offset].count++;
    g_pc_costs[g_last_pc_offset].cycles += sim.now - g_last_pc_time;
  }
  g_last_pc_offset = offset;
  g_last_pc_time = sim.now;
}
static std::map<u32, u64> g_call_targets;  // CALLS=1
static u32 g_common_counts[256];           // of the instructions in the dispatcher
static std::map<std::pair<u32, u32>, u32> g_missed_returns;  // wanted and popped address -> count
static void ProfileInsn(ArmSimulator& sim, uint32_t insn)
{
  using PowerPC::PowerPCState;
  if (!g_pc_costs.empty())
    CountPc(sim);
  const u32 common_offset = sim.r[15] - (u32)(uintptr_t)g_region;
  if (common_offset < sizeof g_common_counts)
    g_common_counts[common_offset / 4]++;
  if (common_offset == 4)
    g_missed_returns[{sim.r[0], sim.r[2]}]++;
  int cat = 15;
  const bool word = (insn & 0x0C000000) == 0x04000000 && !((insn & (1u << 25)) && (insn & 0x10));
  const bool half = (insn & 0x0E000090) == 0x00000090 && ((insn >> 5) & 3) != 0;
  const bool vfp = (insn & 0x0E000E00) == 0x0C000A00 && (insn & 0x0F200000) == 0x0D000000;
  if ((insn & 0x0FFF0FF0) == 0x06BF0F30 || (insn & 0x0FFF0FF0) == 0x06BF0FB0 ||
      (insn & 0x0FFF0FF0) == 0x06FF0FB0)
    cat = 14;
  else if (word || half || vfp)
  {
    const uint32_t rn = (insn >> 16) & 0xF;
    const bool load = insn & (1u << 20), up = insn & (1u << 23);
    const uint32_t imm = word ? (insn & 0xFFF) :
                         half ? (((insn >> 4) & 0xF0) | (insn & 0xF)) :
                                (insn & 0xFF) * 4;
    const uint32_t off = up ? imm : 0u - imm;
    const bool is_state = rn == 4, is_table = rn == 6;
    const uint32_t off2 = off + (is_state ? offsetof(PowerPCState, cr) : 0);
#define off off2
    if (is_table)
      cat = 11;
    else if (is_state)
    {
#define IN(field)                                                                                  \
  (off >= offsetof(PowerPCState, field) &&                                                         \
   off < offsetof(PowerPCState, field) + sizeof(PowerPCState::field))
      if (IN(gpr))
        cat = load ? 0 : 1;
      else if (IN(cr))
        cat = load ? 2 : 3;
      else if (IN(pc) || IN(npc))
        cat = 4;
      else if (IN(downcount))
        cat = 5;
      else if (IN(xer_ca) || IN(xer_so_ov))
        cat = 6;
      else if (IN(spr) || IN(lr) || IN(ctr))
        cat = 7;
      else if (IN(ps))
        cat = load ? 8 : 9;
      else
        cat = 10;
#undef off
    }
    else if (rn == 5 || rn == 13)
      cat = 10;
    else
      cat = load ? 12 : 13;
  }
  g_prof[cat]++;
}
static void PrintProfile(u64 ticks)
{
  for (int i = 0; i < 16; ++i)
    printf("%s %.2f  ", PROF_NAMES[i], (double)g_prof[i] / ticks);
  printf("\n");
  memset(g_prof, 0, sizeof g_prof);
  if (!g_pc_costs.empty())
  {
    FILE* f = fopen("/tmp/hotpc.txt", "w");
    for (size_t i = 0; i < g_pc_costs.size(); ++i)
      if (g_pc_costs[i].count != 0)
        fprintf(f, "%08x %08x %u %llu\n", (u32)(uintptr_t)g_region + u32(i) * 4,
                ((const u32*)g_region)[i], g_pc_costs[i].count,
                (unsigned long long)g_pc_costs[i].cycles);
    fclose(f);
  }
  if (getenv("COMMON"))
  {
    // Runs of instructions that ran equally often.
    for (u32 i = 0; i < 256; ++i)
      if (g_common_counts[i] != 0 && (i == 0 || g_common_counts[i] != g_common_counts[i - 1]))
        printf("  +%03x: %u\n", i * 4, g_common_counts[i]);
    std::vector<std::pair<u32, std::pair<u32, u32>>> misses;
    for (const auto& [addresses, count] : g_missed_returns)
      misses.push_back({count, addresses});
    std::sort(misses.rbegin(), misses.rend());
    for (size_t i = 0; i < misses.size() && i < 25; ++i)
      printf("  return to %08x, but the last call came from %08x: %u\n", misses[i].second.first,
             misses[i].second.second, misses[i].first);
    g_missed_returns.clear();
    FILE* f = fopen("/tmp/common.bin", "wb");
    fwrite(g_region, 1, 0x400, f);
    fclose(f);
  }
  memset(g_common_counts, 0, sizeof g_common_counts);
}

// The profile's clock.
u64 Common::CTR::CpuProfile::GetTicks()
{
  return g_sim.now / 3;
}

// Only the game's code takes time here.
std::array<u32, Common::CTR::CpuProfile::NUM_ACTIVITIES> Common::CTR::CpuProfile::GetSamples()
{
  return {1};
}

// A sample can have the detail of another activity, so this isn't the address of an event.
std::vector<Common::CTR::CpuProfile::Detail> Common::CTR::CpuProfile::GetDetails()
{
  return {{Activity::Events, 0x10, 1}};
}

std::string Common::CTR::CpuProfile::DescribeEvents(Core)
{
  return {};
}

struct HarnessAccess
{
  static const JitBlock* BlockAt(const u8* code)
  {
    return JitArm11::GetHeader((u8*)code - sizeof(JitArm11::BlockHeader))->block;
  }
  static JitArm11BlockCache& Blocks(JitArm11& j) { return j.m_block_cache; }
  // After a change of their list.
  static void LookForKnownLoops(JitArm11& j) { j.LookForKnownLoops(); }
  // What it knows about a program's drawing code is for this one only.
  static void ResetSkipper(JitArm11& j)
  {
    std::destroy_at(&j.m_skipper);
    std::construct_at(&j.m_skipper, j.m_system);
    j.m_context.skipped_kinds = 0;
    j.m_context.outer_draw_call = 0;
    j.m_context.unknown_call = 0;
    j.m_context.pointer_calls = nullptr;
  }
  static void UpdateSkipper(JitArm11& j) { j.m_skipper.Update(); }
  static void Prepare(JitArm11& j) { j.PrepareToRun(); }
  static void Step(JitArm11& j) { j.RunBlock(); }
  // The time base stands still.
  template <typename Jit>
  static void StopTime(Jit& j)
  {
    if constexpr (requires { j.m_context.time_scale; })  // (Older ones have the interpreter do it.)
      j.m_context.time_scale = 0;
  }
  static const std::unordered_set<u32>& HotBlocks(JitArm11& j) { return j.m_hot_blocks; }
  // How many blocks were compiled, and how many were used again.
  static std::pair<u32, u32> GetBlockCounts(JitArm11& j)
  {
    return {j.m_compiled_blocks, j.m_revived_blocks};
  }
  // Usually, only a certain number of new blocks is worth the time.
  static void SaveInAnyCase(JitArm11& j) { j.m_num_new_blocks = 1000000; }
  static u32 GetLoadedBlocks(JitArm11& j) { return j.m_num_loaded_blocks; }
  static void LoadCode(JitArm11& j)
  {
    j.m_has_to_load_code = false;
    j.LoadCode();
  }
  static std::string DescribeCalls(JitArm11& j) { return j.m_call_tree.Describe(); }
  static void LogProfile(JitArm11& j) { j.LogProfile(); }
  static void LogGameState(JitArm11& j) { j.LogGameState(true); }
  // What it learned about a program elsewhere.
  static void SetPaths(JitArm11& j, const PPCAnalyst::BranchHistory& history,
                       const std::unordered_set<u32>& hot_blocks)
  {
    j.m_branch_history = history;
    j.m_hot_blocks = hot_blocks;
  }
  // What the JIT's own profile says about a block: its shares of the time and of the ticks, in %.
  static std::pair<double, double> GetProfile(JitArm11& j, u32 address)
  {
    j.AssignSamples();
    double samples = 0, ticks = 0, block_samples = 0, block_ticks = 0;
    for (const auto& [key, block] : j.m_block_samples)
    {
      samples += block.samples;
      ticks += block.ticks;
      if (key.first != address)
        continue;
      block_samples += block.samples;
      block_ticks += block.ticks;
    }
    if (block_samples == 0)
      return {};
    return {block_ticks * 100 / ticks, block_samples * 100 / samples};
  }
  // The tests are about compiled code, so everything is compiled the first time, unless
  // FIRSTRUNS=1.
  static void SkipFirstRuns(JitArm11& j)
  {
    j.m_interprets_first_runs = getenv("FIRSTRUNS") != nullptr;
    if (!j.m_interprets_first_runs)
      j.m_worker.Stop();
    else if (!j.m_worker.IsStarted())
      j.StartWorker();
  }
  static bool HasWorker(const JitArm11& j) { return j.m_worker.IsStarted(); }
  // The way that a hot block would take if it was compiled now.
  static std::string DescribePath(JitArm11& j, u32 address)
  {
    const u32 next = j.analyzer.AnalyzeUsualPath(address, &j.code_block, &j.m_code_buffer,
                                                 {j.m_branch_history, j.m_hot_blocks, true});
    std::string text;
    char part[64];
    const u32 count = j.code_block.m_num_instructions;
    for (u32 i = 0; i < count;)
    {
      u32 n = i + 1;
      while (n < count && j.m_code_buffer[n].address == j.m_code_buffer[n - 1].address + 4)
        ++n;
      snprintf(part, sizeof part, " %x-%x", j.m_code_buffer[i].address & 0xFFFFFF,
               (j.m_code_buffer[n - 1].address & 0xFFFFFF) + 4);
      text += part;
      i = n;
    }
    snprintf(part, sizeof part, ", last %08x, then %x%s", j.m_code_buffer[count - 1].inst.hex,
             next & 0xFFFFFF, j.m_hot_blocks.contains(next) ? " (hot)" : "");
    return text + part;
  }
  // Made-up memories of where branches went and who called functions: right, wrong and impossible
  // ones.
  static void GuessWays(JitArm11& j, u32 seed, u32 percent, u32 begin, u32 end, u32 (*read)(u32))
  {
    std::mt19937 rng(seed);
    const auto U = [&](u32 n) { return u32(rng() % n); };
    j.m_branch_history.Clear();
    for (u32 a = begin; a < end; a += 4)
    {
      const u32 i = read(a), op = i >> 26;
      if (U(100) >= percent)
        continue;
      static constexpr u32 COUNTS[] = {1, 4, 7, 50, 50};
      const u32 count = COUNTS[U(5)], somewhere = begin + 4 * U((end - begin) / 4);
      const u32 regularity = count == 50 ? 60 : 5;  // one of this many goes elsewhere
      if (op == 16 || op == 18)
      {
        const u32 offset = op == 16 ? u32(s32(s16(i & 0xFFFC))) : u32(s32(i << 6) >> 6) & ~3u;
        const u32 target = (i & 2) ? offset : a + offset;
        if (op == 18)
        {
          if (i & 1)
            for (u32 n = 0; n < count; ++n)
              j.m_branch_history.AddCall(target, U(5) ? a : somewhere);
          continue;
        }
        const u32 next = U(12) == 0 ? somewhere : U(2) ? target : a + 4;
        for (u32 n = 0; n < count; ++n)
          j.m_branch_history.Add(a, U(regularity) ? next : a + 4);
      }
      else if (op == 19 && ((i >> 1) & 0x3FF) % 512 == 16)
        for (u32 n = 0; n < count; ++n)
          j.m_branch_history.Add(a, U(regularity) ? somewhere : a + 4);
    }
  }
  // If a hot block at the address would be a loop: as if the program had gone around that often.
  static void RememberLoop(JitArm11& j, u32 address, u32 rounds)
  {
    using PPCAnalyst::BranchAction;
    j.m_branch_history.Clear();
    j.analyzer.AnalyzeUsualPath(address, &j.code_block, &j.m_code_buffer,
                                {j.m_branch_history, j.m_hot_blocks, true});
    const auto end = j.m_code_buffer.begin() + j.code_block.m_num_instructions;
    const auto back = std::find_if(j.m_code_buffer.begin(), end, [&](const auto& op) {
      return op.branchTo == address && op.branchAction == BranchAction::Normal;
    });
    if (back == end)
      return;
    for (auto op = j.m_code_buffer.begin(); op <= back; ++op)
    {
      if (op->inst.OPCD != 16 || op->branchAction == BranchAction::Skip)
        continue;
      const bool taken = op == back || op->branchAction == BranchAction::FollowConditional;
      for (u32 n = 0; n < rounds; ++n)
        j.m_branch_history.Add(op->address, taken ? op->branchTo : op->address + 4);
    }
  }
  static void RetryFormatsAfter(JitArm11& j, u64 ticks) { j.m_format_retry_ticks = ticks; }
  // What the code for these loops works with.
  static auto GetLoopData(JitArm11& j)
  {
    return std::tie(j.m_wii_reverb, j.m_gamecube_reverb, j.m_table_search);
  }
  static u32 GetNumOwnRounds(JitArm11& j) { return j.m_num_own_rounds; }
  static u32 GetLoopChecksum(JitArm11& j, u32 address, u32 num_instructions)
  {
    return j.GetLoopChecksum(address, num_instructions).value();
  }
  static bool IsInHotRing(JitArm11& j, const JitBlock& b)
  {
    return b.near_begin >= j.m_hot_code.begin && b.near_begin < j.m_hot_code.end;
  }
  // What it learned about the program so far. The next one is between begin and end: which of its
  // blocks are hot, which of those are still to be watched, and how often each block has run in
  // the interpreter is made up.
  static void Forget(JitArm11& j, u32 seed, u32 begin, u32 end)
  {
    j.m_format_notes.clear();
    j.m_gqr_failures.clear();
    j.m_access_targets.clear();
    j.m_steady_losses = {};
    j.m_so_possible = false;
    j.m_more_after_return.clear();
    j.m_checked_calls = {};
    j.m_live_after_return = JitArm11::LIVE_ALL;
    if (j.m_follows_convention)
      j.m_live_after_return &= ~JitArm11::GetUndefinedAfterReturn();
    j.m_branch_history.Clear();
    j.m_hot_candidates = {};
    j.m_slices_since_halved = 0;
    j.m_hot_blocks.clear();
    j.m_watches_left.clear();
    std::mt19937 rng(seed);
    for (u32 address = begin; address < end; address += 4)
    {
      if (rng() % 3 != 0)
        continue;
      j.m_hot_blocks.insert(address);
      if (rng() % 3 == 0)
        j.m_watches_left[address] = 1 + rng() % JitArm11::WATCHES;
    }
    if (j.m_interprets_first_runs)
    {
      for (JitArm11::FirstRuns& runs : j.m_runs)
        runs.count = rng() % (3 * JitArm11::MIN_FIRST_RUNS);
    }
  }
};

static void PlaceBlock(const void* begin, const void* end)
{
  const u8* const code = (const u8*)begin;
  if (code < g_region + 0x1000 || (uintptr_t(code) & 7) != 0)
    return;
  const JitBlock* const b = HarnessAccess::BlockAt(code);
  if (!b || (u8*)b < (u8*)0x10000 || b->near_begin != code - 8 || b->near_end != end ||
      !b->far_begin)
    return;
  if (g_sim.places.empty())
  {
    g_sim.places.resize(g_region_size / 4);
    for (size_t i = 0; i < g_sim.places.size(); ++i)
      g_sim.places[i] = (u32)(uintptr_t)g_region + 4 * i;
  }
  // Two rows for blocks of the usual kind and two for the hot ones, wherever the ring is.
  static u32 near_place[2]{0x50000000, 0x60000000}, far_place[2]{0x58000000, 0x68000000};
  const bool hot = code >= g_region + g_region_size * 3 / 4;
  static const int mode = atoi(getenv("FARSPLIT"));
  static bool moved = false;
  if (!std::exchange(moved, true))  // LAYOUT=seed: layouts differ by luck, so look at several
  {
    std::mt19937 rng(getenv("LAYOUT") ? atoi(getenv("LAYOUT")) : 0);
    for (u32* place : {near_place, far_place})
      for (int i = 0; i < 2; ++i)
        place[i] += (rng() & 0xFFFFF) * 4;
  }
  if (mode == 2)
    near_place[hot] = (near_place[hot] + 31 & ~31u) - 8;  // the header lies in the line before
  if (mode == 3)
    near_place[hot] = (near_place[hot] + 15 & ~15u) - 8;
  if (mode == 4)
    near_place[hot] -= 8;  // no header
  for (const u8* p = b->near_begin; p < b->near_end; p += 4)
  {
    u32& place = p < b->far_begin || mode >= 2 ? near_place[hot] : far_place[hot];
    g_sim.places[(p - g_region) / 4] = place;
    place += 4;
  }
}

static Core::System* g_system;
static PowerPC::PowerPCState* g_ppc;
static JitArm11* g_jit;
static u8* g_ram;
static u8* g_exram;
static constexpr u32 RAM_SIZE = 0x01800000, EXRAM_SIZE = 0x04000000;
static constexpr u32 END_PC = 0x80002F00;  // "b ." here ends a program

static const char* g_phase = "setup";
// The exit code for random programs that go wrong in the interpreter: they say nothing about the
// JIT.
static constexpr int WRONG_PROGRAM = 5;
static bool g_has_wrong_address = false;

// (see patch_mmu in patch.py)
void NoteWrongAddress()
{
  g_has_wrong_address = true;
}

static JitBlock* FindBlock(u32 host_pc)
{
  JitBlock* found = nullptr;
  if (!g_jit)
    return nullptr;
  HarnessAccess::Blocks(*g_jit).RunOnBlocks(
      Core::CPUThreadGuard{*g_system}, [&](const JitBlock& b) {
        if ((u32)(uintptr_t)b.near_begin <= host_pc && host_pc < (u32)(uintptr_t)b.near_end)
          found = const_cast<JitBlock*>(&b);
      });
  return found;
}

static void DumpBlock(const JitBlock& b, FILE* f)
{
  char name[64];
  snprintf(name, sizeof name, "/tmp/jitblk_%08x.bin", b.effectiveAddress);
  FILE* o = fopen(name, "wb");
  fwrite(b.near_begin, 1, b.near_end - b.near_begin, o);
  fclose(o);
  fprintf(f, "  block %08x (%u PPC instructions, %d bytes of code) saved to %s\n",
          b.effectiveAddress, b.originalSize, (int)(b.near_end - b.near_begin), name);
  auto& mmu = g_system->GetMMU();
  u32 a = b.effectiveAddress;
  for (u32 i = 0; i < b.originalSize && i < 64; i++, a += 4)
  {
    const u32 op = Common::swap32(g_ram + (a & 0x01FFFFFF));
    fprintf(f, "    %08x: %08x  %s\n", a, op,
            Common::GekkoDisassembler::Disassemble(op, a).c_str());
  }
}

static void SimFail(ArmSimulator& sim, const char* what, u32 v)
{
  fflush(stdout);
  fprintf(stderr, "ARM simulator failure in %s: %s (%08x) at %08x, PPC pc=%08x npc=%08x lr=%08x\n",
          g_phase, what, v, sim.r[15], g_ppc->pc, g_ppc->npc, (u32)LR(*g_ppc));
  for (int i = 0; i < 16; i++)
    fprintf(stderr, " r%d=%08x%s", i, sim.r[i], i % 8 == 7 ? "\n" : "");
  fprintf(stderr, " srr0=%08x srr1=%08x msr=%08x exceptions=%x ctr=%08x r1=%08x r3=%08x\n",
          g_ppc->spr[26], g_ppc->spr[27], g_ppc->msr.Hex, g_ppc->Exceptions, (u32)CTR(*g_ppc),
          (u32)g_ppc->gpr[1], (u32)g_ppc->gpr[3]);
  for (int i = 0; i < 24; i++)
  {
    const int k = (sim.hist + ArmSimulator::HIST - 24 + i) % ArmSimulator::HIST;
    fprintf(stderr, "  %08x: %08x\n", sim.hist_pc[k], sim.hist_insn[k]);
  }
  const int last = (sim.hist + ArmSimulator::HIST - 1) % ArmSimulator::HIST;
  if (JitBlock* b = FindBlock(sim.hist_pc[last]))
    DumpBlock(*b, stderr);
  fflush(stderr);
  _exit(!strcmp(g_phase, "interpreter") ? WRONG_PROGRAM : 3);
}

namespace GameCode
{
static bool OnFirstWrite(const void* address);
}

static void OnSegv(int, siginfo_t* info, void* uc)
{
  if (GameCode::OnFirstWrite(info->si_addr))
    return;
  const auto* c = static_cast<ucontext_t*>(uc);
  fprintf(stderr, "SIGSEGV at %p (eip %08x)\n", info->si_addr, (u32)c->uc_mcontext.gregs[REG_EIP]);
  SimFail(g_sim, "host segfault", (u32)(uintptr_t)info->si_addr);
}

// Timer events: stop when the program reached END_PC, and optionally raise decrementer exceptions.
static CoreTiming::EventType* g_ev_poll;
static CoreTiming::EventType* g_ev_irq;
static CPU::State* g_cpu_state;
static u64 g_irq_period = 0;
static u32 g_irq_jitter = 0;  // a seed: interrupts come at irregular times
static u64 g_max_ticks = 0;
static u64 g_irqs = 0;
static bool g_timeout;
static u32 g_poll_period = 5000;
// Between those events, slices end after this many ticks. On the 3DS, that's a lot later.
constexpr int MAX_SLICE_LENGTH = 1700;
namespace CoreTiming
{
extern int g_max_slice_length;
}
bool g_ref_nonfused = false;  // the interpreter rounds the products of multiply-adds, like the JIT
bool g_nan_to_zero = false;   // fctiw of a NaN
// ACC=1 tests the JIT's exact multiply-adds, which are slow. With FUSED=1, the simulator's CPU is
// better than the 3DS's, so that the usual ones are exact, too: the differences that are left have
// other causes.
static void ChooseMultiplyAdds(bool is_fused = false)
{
  if (const char* const fused = getenv("FUSED"))
    is_fused = atoi(fused) != 0;
  g_sim.is_fused = is_fused;
  g_ref_nonfused = !getenv("ACC") && !is_fused;
}
bool g_saw_subnormal = false;  // the interpreter had to do with a subnormal single

// (From fuzz.inc) How often the event changes the format of FPRs: the JIT has to cope with any.
static u32 g_format_changes = 0;
static u32 g_format_seed = 1;
static void ChangeFormats()
{
  const auto next = [] { return (g_format_seed = g_format_seed * 1664525 + 1013904223) >> 8; };
  if (g_format_changes == 0 || next() % 100 >= g_format_changes)
    return;
  const u32 which = next() % 3 == 0 ? next() & next() & next() :
                    next() % 3 == 0 ? ~0u :
                                      1u << (next() % 32);
  const u32 to_double = next() % 4 == 0 ? 0 : next() % 4 == 0 ? ~0u : next();
  for (u32 i = 0; i < 32; ++i)
  {
    if (!(which >> i & 1))
      continue;
    if (to_double >> i & 1)
      g_ppc->ps.MakePS0Double(i);
    else
      g_ppc->ps.MakePS0Single(i);
  }
}

// WARM=n: for the first n ticks, slices of WARMSLICE ticks, so that all the usual code gets hot
// soon, then the statistics start from 0.
static u64 g_warm_until = 0;
static u64 g_measured_since = 0;
static void ResetStatistics()
{
  g_sim.insns = g_sim.calls = g_sim.entries = g_sim.loads = g_sim.stores = 0;
  for (u64& t : g_sim.ready)
    t = 0;
  for (u64& t : g_sim.sready)
    t = 0;
  g_sim.now = 0;
  g_sim.fills.clear();
  g_sim.c_stall = g_sim.c_branch = g_sim.c_icache = g_sim.c_dcache = 0;
  g_sim.good_returns = g_sim.bad_returns = 0;
  g_sim.l1i.misses = g_sim.l1d.misses = 0;
  memset(g_prof, 0, sizeof g_prof);
  memset(g_common_counts, 0, sizeof g_common_counts);
  g_call_targets.clear();
}

static void (*g_on_poll)() = nullptr;

static void PollEvent(Core::System& system, u64, s64)
{
  if (g_on_poll)
    g_on_poll();
  ChangeFormats();
  if (g_warm_until && !strcmp(g_phase, "jit") && system.GetCoreTiming().GetTicks() > g_warm_until)
  {
    g_warm_until = 0;
    g_poll_period = 10000;
    ResetStatistics();
    g_measured_since = system.GetCoreTiming().GetTicks();
    for (PcCost& c : g_pc_costs)
      c = {};
  }
  // (If an interrupt is still to be taken, the next time.)
  if ((g_ppc->pc & 0x3FFFFFFF) == (END_PC & 0x3FFFFFFF) &&
      ((g_ppc->Exceptions & EXCEPTION_DECREMENTER) == 0 || !g_ppc->msr.EE))
  {
    *g_cpu_state = CPU::State::Stepping;
    return;
  }
  if (g_max_ticks && system.GetCoreTiming().GetTicks() > g_max_ticks)
  {
    g_timeout = true;
    *g_cpu_state = CPU::State::Stepping;
    return;
  }
  system.GetCoreTiming().ScheduleEvent(g_poll_period, g_ev_poll);
}
static void IrqEvent(Core::System& system, u64, s64)
{
  if ((g_ppc->pc & 0x3FFFFFFF) != (END_PC & 0x3FFFFFFF))
  {
    g_ppc->Exceptions |= EXCEPTION_DECREMENTER;
    g_irqs++;
  }
  u64 next = g_irq_period;
  if (g_irq_jitter)
  {
    g_irq_jitter = g_irq_jitter * 1664525 + 1013904223;
    next = 1 + next / 4 + (g_irq_jitter >> 8) % (next * 3 / 2);
  }
  system.GetCoreTiming().ScheduleEvent(next, g_ev_irq);
}

extern std::vector<unsigned char> g_gather;
struct Snapshot
{
  std::vector<u8> state, ram, exram, gather;
  // The pages of RAM that the GPU may have got to see something new in (see MemoryChanges.h).
  std::vector<u8> changes;
  void Take(size_t ram_bytes)
  {
    gather = g_gather;
    // What's still in the buffer.
    gather.insert(gather.end(), (u8*)g_ppc->gather_pipe_base_ptr, (u8*)g_ppc->gather_pipe_ptr);
    state.assign((u8*)g_ppc, (u8*)g_ppc + sizeof(*g_ppc));
    ram.assign(g_ram, g_ram + ram_bytes);
    changes.assign(MemoryChanges::s_state.pages.begin(), MemoryChanges::s_state.pages.end());
  }
  void Restore() const
  {
    g_gather.clear();
    memcpy((void*)g_ppc, state.data(), state.size());
    memcpy(g_ram, ram.data(), ram.size());
    std::ranges::copy(changes, MemoryChanges::s_state.pages.begin());
  }
  const PowerPC::PowerPCState& S() const { return *(const PowerPC::PowerPCState*)state.data(); }
};

static bool Near(u64 a, u64 b, double rel)
{
  double x, y;
  memcpy(&x, &a, 8);
  memcpy(&y, &b, 8);
  if (x != x && y != y)
    return true;
  if (x == y)
    return true;
  return std::fabs(x - y) <= std::fabs(x) * rel;
}

static double g_fp_tolerance = 0;

// Compiled programs follow the calling convention, so the JIT may leave anything in what that
// leaves undefined (as it does unless ABI=0).
static bool g_abi_compare = false;
static bool g_abi = false;

// Whether two doubles are NaNs that would be the same one as singles. For instructions that compute
// with singles, the JIT only keeps the bits that a single has.
static bool IsSameNaN(u64 a, u64 b)
{
  constexpr u64 INFINITE = 0x7FF0000000000000;
  constexpr u64 QUIET = 0x0008000000000000;
  return (a & ~Common::DOUBLE_SIGN) > INFINITE && (b & ~Common::DOUBLE_SIGN) > INFINITE &&
         ((a ^ b) & ~QUIET) >> 29 == 0;
}
// Whether this byte belongs to one, wherever that starts.
static bool IsInSameNaN(const std::vector<u8>& a, const std::vector<u8>& b, size_t index)
{
  for (size_t start = index < 8 ? 0 : index - 7; start <= index && start + 8 <= a.size(); ++start)
  {
    if (IsSameNaN(Common::swap64(&a[start]), Common::swap64(&b[start])))
      return true;
  }
  return false;
}

static std::string Compare(const Snapshot& ref, const Snapshot& jit, bool check_ram = true)
{
  std::string diff;
  char buf[256];
  static const std::set<std::string> undefined = {"r0",  "r5",  "r6",  "r7",  "r8",  "r9",
                                                  "r10", "r11", "r12", "cr0", "cr5", "cr6",
                                                  "cr7", "ca",  "lr",  "ctr"};
  const auto &a = ref.S(), &b = jit.S();
  auto add = [&](const char* name, u32 x, u32 y) {
    if (g_abi_compare && undefined.count(name))
      return;
    if (x != y)
    {
      snprintf(buf, sizeof buf, "  %s: interpreter %08x jit %08x\n", name, x, y);
      diff += buf;
    }
  };
  add("pc", a.pc, b.pc);
  for (int i = 0; i < 32; i++)
  {
    char n[8];
    snprintf(n, sizeof n, "r%d", i);
    add(n, a.gpr[i], b.gpr[i]);
  }
  for (int i = 0; i < 8; i++)
  {
    char n[8];
    snprintf(n, sizeof n, "cr%d", i);
    add(n, a.cr.GetField(i), b.cr.GetField(i));
  }
  add("ca", a.xer_ca, b.xer_ca);
  add("gather pipe bytes", ref.gather.size(), jit.gather.size());
  if (ref.gather != jit.gather && ref.gather.size() == jit.gather.size())
  {
    int shown = 0;
    for (size_t i = 0; i < ref.gather.size() && shown < 4; ++i)
      if (ref.gather[i] != jit.gather[i])
      {
        // Same exceptions as for memory, but here nothing is aligned: only small differences count.
        if (g_fp_tolerance || IsInSameNaN(ref.gather, jit.gather, i) ||
            (ref.gather[i] ^ jit.gather[i]) == 0x40 || (ref.gather[i] ^ jit.gather[i]) == 0x08 ||
            (ref.gather[i] & 0x7F) == 0 || (jit.gather[i] & 0x7F) == 0)
          continue;
        snprintf(buf, sizeof buf, "  gather pipe byte %zu: interpreter %02x jit %02x\n", i,
                 ref.gather[i], jit.gather[i]);
        diff += buf;
        shown++;
      }
  }
  add("so_ov", a.xer_so_ov, b.xer_so_ov);
  add("stringctrl", a.xer_stringctrl, b.xer_stringctrl);
  // (Interrupts, which clear POW, come at other times.)
  add("msr", a.msr.Hex & ~0x00040000, b.msr.Hex & ~0x00040000);

  add("fpscr.low", a.fpscr.Hex & 0xFF, b.fpscr.Hex & 0xFF);
  add("lr", LR(a), LR(b));
  add("ctr", CTR(a), CTR(b));
  for (u32 s : {26u, 27u, 272u, 273u, 274u, 275u, 912u, 913u, 914u, 915u, 916u, 917u, 918u, 919u,
                1008u, 268u, 269u})
  {
    if (g_irq_period && (s == 26 || s == 27 || (s >= 272 && s <= 275)))
      continue;  // depend on where the interrupts came
    if (s == 26 && g_fp_tolerance && a.spr[s] - b.spr[s] < 0x100)
      continue;  // FP unavailable: loops check for that before the first round
    snprintf(buf, sizeof buf, "spr%u", s);
    const std::string n = buf;
    add(n.c_str(), a.spr[s], b.spr[s]);
  }
  for (int i = 0; i < 32; i++)
    for (int h = 0; h < 2; h++)
    {
      if (g_abi_compare && i != 1 && i < 14)
        continue;
      const u64 x = h ? a.ps[i].PS1AsU64() : a.ps[i].PS0AsU64();
      const u64 y = h ? b.ps[i].PS1AsU64() : b.ps[i].PS0AsU64();
      if (h && g_irq_period && g_poll_period == 5000)
        continue;  // the interrupt handler only keeps ps0
      if (x == y || (g_fp_tolerance && Near(x, y, g_fp_tolerance)))
        continue;
      // (On the PC, functions that return doubles make NaNs quiet.)
      if (IsSameNaN(x, y))
        continue;
      const auto same_single = [](u32 p, u32 q) {
        return p == q || ((p ^ q) == 0x80000000 && (p & 0x7FFFFFFF) > 0x7F800000);
      };
      if (g_fp_tolerance && same_single(x >> 32, y >> 32) && same_single(u32(x), u32(y)))
        continue;  // two singles read as a double: the sign of NaNs doesn't matter
      if (g_fp_tolerance && (y << 1) == (0x7FF0000000000000ull << 1) &&
          (x & 0x7FF0000000000000ull) >= 0x5FE0000000000000ull)
        continue;  // the estimate for a subnormal double, which the JIT takes for 0
      snprintf(buf, sizeof buf, "  f%d.ps%d: interpreter %016" PRIx64 " jit %016" PRIx64 "\n", i, h,
               x, y);
      diff += buf;
    }
  if (ref.changes != jit.changes)
  {
    int shown = 0;
    for (size_t i = 0; i < ref.changes.size() && shown < 4; ++i)
    {
      if (ref.changes[i] == jit.changes[i])
        continue;
      snprintf(buf, sizeof buf, "  page %05zx: written back for the GPU by the %s only\n", i,
               ref.changes[i] > jit.changes[i] ? "interpreter" : "jit");
      diff += buf;
      shown++;
    }
  }
  if (check_ram && ref.ram != jit.ram)
  {
    int shown = 0;
    for (size_t i = 0; i < ref.ram.size() && shown < 8; i += 4)
      if (memcmp(&ref.ram[i], &jit.ram[i], 4) != 0)
      {
        if (i >= 0x1800 && i < 0x1900)
          continue;  // the interrupt handler's save area
        // The stack of functions that have returned: some save arguments they didn't get.
        if (const u32 sp = u32(a.gpr[1]) & 0x01FFFFFF; g_abi_compare && i < sp && i + 0x8000 >= sp)
          continue;
        if (g_fp_tolerance)
        {
          const u32 x = Common::swap32(&ref.ram[i]), y = Common::swap32(&jit.ram[i]);
          float f, g;
          memcpy(&f, &x, 4);
          memcpy(&g, &y, 4);
          if (std::fabs(f - g) <= std::fabs(f) * 1e-6f)
            continue;
          if (i >= 4 && memcmp(&ref.ram[i & ~7], &jit.ram[i & ~7], 4) == 0)
            continue;  // the low half of a double
        }
        snprintf(buf, sizeof buf, "  [%08x]: interpreter %08x jit %08x\n", (u32)i + 0x80000000,
                 Common::swap32(&ref.ram[i]), Common::swap32(&jit.ram[i]));
        diff += buf;
        shown++;
      }
  }
  return diff;
}

static void SetupBats(bool wii)
{
  auto& s = *g_ppc;
  s.spr[SPR_IBAT0U] = 0x80001FFF;
  s.spr[SPR_IBAT0L] = 0x00000002;
  s.spr[SPR_DBAT0U] = 0x80001FFF;
  s.spr[SPR_DBAT0L] = 0x00000002;
  // (The uncached mirrors, but without WIMG's W and I: writes there of less than a word would leave
  // more of the register in memory.)
  s.spr[SPR_DBAT1U] = 0xC0001FFF;
  s.spr[SPR_DBAT1L] = 0x00000002;
  s.spr[SPR_DBAT3U] = 0xE00001FE;
  s.spr[SPR_DBAT3L] = 0xE0000002;  // the locked cache
  if (wii)
  {
    s.spr[SPR_HID4] = 0x82000000;  // SBE: the extra BATs
    s.spr[SPR_IBAT4U] = 0x90001FFF;
    s.spr[SPR_IBAT4L] = 0x10000002;
    s.spr[SPR_DBAT4U] = 0x90001FFF;
    s.spr[SPR_DBAT4L] = 0x10000002;
    s.spr[SPR_DBAT5U] = 0xD0001FFF;
    s.spr[SPR_DBAT5L] = 0x10000002;
    // Once a game has started, it maps what it may use, in pieces: 24 MiB of MEM1 and the first 56
    // MiB of MEM2. The rest belongs to IOS.
    if (!getenv("WHOLEMAP"))
    {
      s.spr[SPR_DBAT0U] = 0x800001FF;
      s.spr[SPR_DBAT2U] = 0x810000FF;
      s.spr[SPR_DBAT2L] = 0x01000002;
      s.spr[SPR_DBAT4U] = 0x900003FF;
      s.spr[SPR_DBAT6U] = 0x920001FF;
      s.spr[SPR_DBAT6L] = 0x12000002;
      s.spr[SPR_DBAT7U] = 0x930000FF;
      s.spr[SPR_DBAT7L] = 0x13000002;
    }
  }
  s.spr[SPR_HID0] = 0x0011C464;
  s.spr[SPR_HID2] = 0xE0000000;  // LSQE | WPE | PSE
  g_system->GetMMU().DBATUpdated();
  g_system->GetMMU().IBATUpdated();
}

static u32 ReadGuest32(u32 a)
{
  return Common::swap32(g_ram + (a & 0x01FFFFFF));
}
static void WriteGuest32(u32 a, u32 v)
{
  v = Common::swap32(v);
  memcpy(g_ram + (a & 0x01FFFFFF), &v, 4);
}

extern std::vector<unsigned char> g_gather;
extern unsigned g_gather_overflows;

static void InitGuest(u32 msr)
{
  g_system->GetPowerPC().Reset();
  g_system->GetGPFifo().Init();
  SetupBats(true);
  g_ppc->msr.Hex = msr;
  g_system->GetPowerPC().MSRUpdated();
  WriteGuest32(END_PC, 0x48000000);  // b .
}

// Runs the current guest state to the end. Returns emulated ticks.
// With `step`, that runs one instruction in the interpreter.
static u64 RunCore(bool use_jit, const std::function<void()>& step = {})
{
  auto& ct = g_system->GetCoreTiming();
  ct.RemoveAllEvents(g_ev_poll);
  ct.RemoveAllEvents(g_ev_irq);
  g_ppc->downcount = 0;
  ct.GetGlobals().slice_length = 0;
  ct.ScheduleEvent(g_poll_period, g_ev_poll);
  if (g_irq_period)
    ct.ScheduleEvent(g_irq_period, g_ev_irq);
  g_timeout = false;
  const u64 start = ct.GetTicks();
  *g_cpu_state = CPU::State::Running;
  g_phase = use_jit ? "jit" : "interpreter";
  if (use_jit)
  {
    g_jit->Run();
  }
  else if (step)
  {
    while (*g_cpu_state == CPU::State::Running)
      step();
  }
  else if (const char* watch = getenv("WATCH"))  // which instructions change this word of MEM1
  {
    const u8* const word = g_ram + (strtoul(watch, nullptr, 16) & 0x01FFFFFC);
    u32 last = Common::swap32(word);
    while (*g_cpu_state == CPU::State::Running)
    {
      const u32 pc = g_ppc->pc;
      const u32 inst = Common::swap32(g_ram + (pc & 0x01FFFFFC));
      g_system->GetInterpreter().SingleStep();
      if (const u32 value = Common::swap32(word); value != last)
      {
        printf("  %08x: %-28s %08x -> %08x  (lr %08x, r1 %08x)\n", pc,
               Common::GekkoDisassembler::Disassemble(inst, pc).c_str(), last, value, LR(*g_ppc),
               u32(g_ppc->gpr[1]));
        last = value;
      }
    }
  }
  else if (getenv("TRACEPC"))  // every instruction that isn't followed by the next one
  {
    while (*g_cpu_state == CPU::State::Running)
    {
      const u32 pc = g_ppc->pc, exceptions = g_ppc->Exceptions, msr = g_ppc->msr.Hex;
      g_system->GetInterpreter().SingleStep();
      if (g_ppc->pc != pc + 4 || g_ppc->Exceptions != exceptions || g_ppc->msr.Hex != msr)
        printf("  %08x -> %08x: msr %08x -> %08x, exceptions %x -> %x, srr0 %08x, srr1 %08x, lr "
               "%08x\n",
               pc, g_ppc->pc, msr, g_ppc->msr.Hex, exceptions, g_ppc->Exceptions, g_ppc->spr[26],
               g_ppc->spr[27], LR(*g_ppc));
    }
  }
  else
    g_system->GetInterpreter().Run();
  return ct.GetTicks() - start;
}

// While the JIT tests data aborts, its code writes to variables of the function that does it.
template <typename Function>
static void StartJit(Function start)
{
  u8 here;
  const u32 stack = u32(uintptr_t(&here));
  g_sim.writable.push_back({stack - 0x10000, stack, "test"});
  start();
  g_sim.writable.pop_back();
}

// The blocks that were compiled and used again before the last StartSession().
static std::pair<u32, u32> g_old_blocks;

// (The app gives threads their priorities here.)
extern "C" void Dolphin3DS_OnThreadNamed(const char*)
{
}

// As if a game ended: the JIT saves its code to the game's file. Then as if one started: the JIT
// gets the code from its file if there is one.
static void EndSession()
{
  HarnessAccess::SaveInAnyCase(*g_jit);
  const auto [compiled, revived] = HarnessAccess::GetBlockCounts(*g_jit);
  g_old_blocks.first += compiled;
  g_old_blocks.second += revived;
  g_jit->Shutdown();
  JitArm11::WaitForCodeFile();
}
static void StartSession(std::string file)
{
  JitArm11::SetCodeFile(std::move(file), 1);
  StartJit([] {
    if (!g_jit->Init())
      _exit(4);
  });
  if (SystemTimers::TIMER_RATIO != 12)
    HarnessAccess::StopTime(*g_jit);
  HarnessAccess::SkipFirstRuns(*g_jit);
  HarnessAccess::LoadCode(*g_jit);
}

static std::string GetCodeFile(u32 number)
{
  return "/tmp/dolphin-jit-" + std::to_string(getpid()) + "-" + std::to_string(number) + ".bin";
}
static void DeleteCodeFile(u32 number)
{
  unlink(GetCodeFile(number).c_str());
  unlink((GetCodeFile(number) + ".tmp").c_str());
}

// Changes one byte in a file. Returns whether it exists.
static bool DamageFile(const std::string& path, u32 seed)
{
  File::IOFile file(path, "r+b");
  if (!file)
    return false;
  const u64 position = seed % file.GetSize();
  u8 value;
  file.Seek(position, File::SeekOrigin::Begin);
  file.ReadBytes(&value, 1);
  value ^= 1 << (seed % 8);
  file.Seek(position, File::SeekOrigin::Begin);
  return file.WriteBytes(&value, 1);
}

// The same game once more, so the JIT gets all of its code back. It has to notice if there's
// something wrong with the file.
static void RestartSession(std::optional<u32> damage_seed = {})
{
  const std::string file = GetCodeFile(0);
  JitArm11::SetCodeFile(file, 1);
  EndSession();
  const bool is_damaged = damage_seed && DamageFile(file, *damage_seed);
  StartSession(file);
  if (is_damaged && HarnessAccess::GetLoadedBlocks(*g_jit) != 0)
  {
    printf("%s: the JIT has used a damaged file\n", file.c_str());
    fflush(stdout);
    _exit(5);
  }
  JitArm11::SetCodeFile({}, 1);
  DeleteCodeFile(0);
}

static void InitSystem()
{
  struct sigaction sa
  {
  };
  sa.sa_sigaction = OnSegv;
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
  static u8 altstack[65536];
  stack_t ss{};
  ss.ss_sp = altstack;
  ss.ss_size = sizeof altstack;
  sigaltstack(&ss, nullptr);
  sigaction(SIGSEGV, &sa, nullptr);

  // In .bss, like on the 3DS: close enough to the C++ functions for BL.
  alignas(4096) static u8 region[20 * 1024 * 1024];
  if (g_region_size > sizeof region)
  {
    puts("REGION is too large");
    exit(2);
  }
  g_region = region;
  g_sim.on_fail = SimFail;
  g_sim.Init(g_region, g_region_size);
  g_sim.returns_64 = [](u32 t) {
    using namespace JitArm11Helpers;
    return t == (u32)(uintptr_t)&ReadU64Helper || t == (u32)(uintptr_t)&ReciprocalPairHelper ||
           t == (u32)(uintptr_t)&ReciprocalPairOfDoubleHelper ||
           t == (u32)(uintptr_t)&ReciprocalSquareRootHelper ||
           t == (u32)(uintptr_t)&ReciprocalSquareRootPairHelper ||
           t == (u32)(uintptr_t)&ReciprocalSquareRootPairOfDoubleHelper;
  };
  // Subnormal numbers count as 0, as in the 3DS's RunFast mode.
  __builtin_ia32_ldmxcsr(__builtin_ia32_stmxcsr() | 0x8040);

  auto& system = Core::System::GetInstance();
  g_system = &system;
  system.SetIsWii(true);
  system.GetMemory().Init();
  g_ram = system.GetMemory().GetRAM();
  g_exram = system.GetMemory().GetEXRAM();
  g_ppc = &system.GetPPCState();
  system.GetCoreTiming().Init();
  Config::Init();
  if (getenv("LOG"))
  {
    using namespace Common::Log;
    Config::SetCurrent(LOGGER_VERBOSITY, LogLevel::LWARNING);
    LogManager::Init();
    LogManager& log = *LogManager::GetInstance();
    log.EnableListener(LogListener::CONSOLE_LISTENER, true);
    for (int type = 0; type <= static_cast<int>(LAST_LOG_TYPE); ++type)
      log.SetEnable(static_cast<LogType>(type), true);
  }
  if (!getenv("ACC"))
    Config::SetCurrent(Config::MAIN_ACCURATE_FMADDS, false);
  Config::SetCurrent(Config::MAIN_JIT_CALLING_CONVENTION, g_abi);
  if (getenv("COMPAT"))
    Config::SetCurrent(Config::MAIN_JIT_COMPATIBLE, true);
  const auto range = [](const void* begin, size_t size, const char* name) {
    return ArmSimulator::Range{(u32)(uintptr_t)begin, (u32)((uintptr_t)begin + size), name};
  };
  g_sim.writable = {
      range(g_ppc, sizeof(*g_ppc), "PowerPCState"),
      range(g_ram, RAM_SIZE, "MEM1"),
      range(g_exram, EXRAM_SIZE, "MEM2"),
      range(g_stack, sizeof(g_stack), "stack"),
      range(&system.GetGPFifo(), sizeof(system.GetGPFifo()), "gather pipe"),
      range(&g_test_fifo, sizeof(g_test_fifo), "FIFO"),
      range(system.GetMemory().GetL1Cache(), system.GetMemory().GetL1CacheSize(), "L1"),
  };
  // Compiled code may have a second view of the memory, at the console's addresses.
  if (u8* const ram = system.GetMemory().GetRAMForCode(); ram != g_ram)
    g_sim.writable.push_back(range(ram, RAM_SIZE, "MEM1 for code"));
  if (u8* const exram = system.GetMemory().GetEXRAMForCode(); exram != g_exram)
    g_sim.writable.push_back(range(exram, EXRAM_SIZE, "MEM2 for code"));
  auto& exceptions = system.GetPowerPC().GetExceptionHistory();
  g_sim.writable.push_back(range(&exceptions, sizeof(exceptions), "exceptions"));
  auto& changes = MemoryChanges::s_state;
  changes.time = 1;
  g_sim.writable.push_back(range(&changes.pages, sizeof(changes.pages), "memory changes"));
  g_sim.readable = {range(g_region, g_region_size, "code"),
                    range(&changes, sizeof(changes), "memory changes")};
  auto& timing = system.GetCoreTiming().GetGlobals();
  timing.last_OC_factor_inverted = 1.0f;
  timing.fake_TB_start_value = 0x0000000123456789ull;
  g_sim.readable.push_back(range(&timing, sizeof timing, "timing"));
  StartJit([&system] { system.GetPowerPC().Init(PowerPC::CPUCore::JITARM11); });
  g_jit = static_cast<JitArm11*>(system.GetJitInterface().GetCore());
  if (!g_jit)
  {
    fprintf(stderr, "no JIT\n");
    _exit(4);
  }
  if (SystemTimers::TIMER_RATIO != 12)
    HarnessAccess::StopTime(*g_jit);
  HarnessAccess::SkipFirstRuns(*g_jit);
  g_cpu_state = const_cast<CPU::State*>(system.GetCPU().GetStatePtr());
  g_ev_poll = system.GetCoreTiming().RegisterEvent("poll", PollEvent);
  g_ev_irq = system.GetCoreTiming().RegisterEvent("irq", IrqEvent);
  g_sim.readable.push_back(range(g_jit, sizeof(*g_jit), "JitArm11"));
  std::apply(
      [&](auto&... reverb) {
        (g_sim.writable.push_back(range(&reverb, sizeof(reverb), "reverb")), ...);
      },
      HarnessAccess::GetLoopData(*g_jit));
  // (A bit for each cache line of the memory that code can be in.)
  g_sim.readable.push_back(range(static_cast<JitBase*>(g_jit)->GetBlockCache()->GetBlockBitSet(),
                                 (0x02000000 + 0x04000000 + 0x02000000 + 0x40000) / 32 / 8 + 256,
                                 "blocks"));
  if (getenv("VERBOSE"))
    for (const auto* ranges : {&g_sim.writable, &g_sim.readable})
      for (const ArmSimulator::Range& r : *ranges)
        printf("%08x-%08x %s\n", r.begin, r.end, r.name);
}

static bool LoadElf(const char* path, u32* entry)
{
  FILE* f = fopen(path, "rb");
  if (!f)
  {
    perror(path);
    return false;
  }
  std::vector<u8> d;
  u8 buf[65536];
  size_t n;
  while ((n = fread(buf, 1, sizeof buf, f)) > 0)
    d.insert(d.end(), buf, buf + n);
  fclose(f);
  const auto* eh = (const Elf32_Ehdr*)d.data();
  *entry = Common::swap32(eh->e_entry);
  const u32 phoff = Common::swap32(eh->e_phoff), phnum = Common::swap16(eh->e_phnum);
  for (u32 i = 0; i < phnum; i++)
  {
    const auto* ph = (const Elf32_Phdr*)(d.data() + phoff) + i;
    if (Common::swap32(ph->p_type) != PT_LOAD)
      continue;
    const u32 va = Common::swap32(ph->p_vaddr) & 0x01FFFFFF;
    memset(g_ram + va, 0, Common::swap32(ph->p_memsz));
    memcpy(g_ram + va, d.data() + Common::swap32(ph->p_offset), Common::swap32(ph->p_filesz));
  }
  return true;
}

static void PrintGuestOutput()
{
  // The test runtime appends characters at 0x80003000 (length at 0x80002FFC).
  const u32 len = ReadGuest32(0x80002FFC);
  if (len && len < 0x10000)
    fwrite(g_ram + 0x3000, 1, len, stdout);
}

struct Stats
{
  u64 ppc = 0;
};

static u64 g_ppc_insns;  // counted by the interpreter run

int RunElf(const char* path, bool jit_only)
{
  g_jit->ClearCache();
  memset(g_ram, 0, RAM_SIZE);
  InitGuest(0x0000A032);  // EE FP ME IR DR RI... (EE | FP | ME | IR | DR | RI)
  u32 entry;
  if (!LoadElf(path, &entry))
    return 2;
  g_ppc->pc = g_ppc->npc = entry;
  g_ppc->gpr[1] = 0x81700000;
  Snapshot init, ref, jit;
  init.Take(RAM_SIZE);

  u64 ref_ticks = 0;
  bool ref_timeout = false;
  const u64 max_ticks = g_max_ticks;
  if (!jit_only)
  {
    g_max_ticks = max_ticks ? g_system->GetCoreTiming().GetTicks() + max_ticks : 0;
    ref_ticks = RunCore(false);
    ref_timeout = g_timeout;
    ref.Take(RAM_SIZE);
  }
  init.Restore();
  g_jit->ClearCache();
  g_sim.insns = g_sim.calls = g_sim.now = g_sim.entries = g_sim.loads = g_sim.stores = 0;
  g_sim.c_stall = g_sim.c_branch = g_sim.c_icache = g_sim.c_dcache = 0;
  memset(g_sim.ready, 0, sizeof g_sim.ready);
  memset(g_sim.sready, 0, sizeof g_sim.sready);
  g_max_ticks = max_ticks ? g_system->GetCoreTiming().GetTicks() + max_ticks : 0;
  if (getenv("WARM"))
  {
    g_warm_until = g_system->GetCoreTiming().GetTicks() + strtoul(getenv("WARM"), nullptr, 0);
    g_poll_period = getenv("WARMSLICE") ? atoi(getenv("WARMSLICE")) : 300;
  }
  if (getenv("SESSIONS"))  // The second run then uses the first one's code.
  {
    RunCore(true);
    init.Restore();
    RestartSession();
    g_irqs = 0;
    g_max_ticks = max_ticks ? g_system->GetCoreTiming().GetTicks() + max_ticks : 0;
  }
  u64 jit_ticks = RunCore(true);
  if (g_measured_since)
    jit_ticks = g_system->GetCoreTiming().GetTicks() - std::exchange(g_measured_since, 0);
  g_max_ticks = max_ticks;
  if (g_timeout && !ref_timeout && !jit_only)
    printf("%s: only the JIT timed out, at pc %08x\n", path, g_ppc->pc);
  jit.Take(RAM_SIZE);
  const bool skip = ref_timeout && g_timeout;
  std::string diff = jit_only || skip ? "" : Compare(ref, jit);
  if (getenv("SHOW"))
    PrintGuestOutput();
  u64 blocks = 0, bytes = 0, ppc_size = 0;
  HarnessAccess::Blocks(*g_jit).RunOnBlocks(Core::CPUThreadGuard{*g_system},
                                            [&](const JitBlock& b) {
                                              blocks++;
                                              bytes += b.near_end - b.near_begin;
                                              ppc_size += b.originalSize;
                                            });
  const double t = (double)(jit_ticks ? jit_ticks : 1);
  if (g_sim.profile)
    PrintProfile(jit_ticks);
  if (g_sim.count_stalls)
  {
    std::vector<std::pair<u64, std::string>> rows;
    for (const auto& [who, n] : g_sim.stall_counts)
      rows.push_back({n, who.first + " -> " + who.second});
    std::sort(rows.rbegin(), rows.rend());
    for (size_t i = 0; i < std::min<size_t>(rows.size(), 40); ++i)
      printf("  %.4f %s\n", rows[i].first / t, rows[i].second.c_str());
  }
  if (getenv("TIERS"))
    printf("  %zu hot blocks\n", HarnessAccess::HotBlocks(*g_jit).size());
  if (const char* report = getenv("REPORT"))  // for HotMain
  {
    std::string log;
    g_log = &log;
    HarnessAccess::LogProfile(*g_jit);
    g_log = nullptr;
    File::WriteStringToFile(report, log);
  }
  if (getenv("TOP") &&
      !g_pc_costs.empty())  // TOP=n PROFILE=1 HOTPC=1: where the time goes, by block
  {
    struct Row
    {
      u32 address, size, entries;
      u64 insns, cycles, end_exits;
      bool hot;
      std::string ranges;
    };
    std::vector<Row> rows;
    u64 all = 0, in_blocks = 0, in_hot = 0;
    double ppc_run = 0, entries = 0, hot_entries = 0;
    for (PcCost& c : g_pc_costs)
    {
      if (c.cycles >> 40)
        c.cycles = 0;
      all += c.cycles;
    }
    HarnessAccess::Blocks(*g_jit).RunOnBlocks(
        Core::CPUThreadGuard{*g_system}, [&](const JitBlock& b) {
          Row row{b.effectiveAddress,
                  b.originalSize,
                  0,
                  0,
                  0,
                  0,
                  HarnessAccess::IsInHotRing(*g_jit, b),
                  {}};
          for (const auto& [from, to] : b.physical_addresses)
          {
            char text[32];
            snprintf(text, sizeof text, " %x-%x", from, to);
            row.ranges += text;
          }
          const u32 first = u32(b.near_begin - g_region) / 4, last = u32(b.near_end - g_region) / 4;
          for (u32 i = first; i < last; ++i)
          {
            row.insns += g_pc_costs[i].count;
            row.cycles += g_pc_costs[i].cycles;
          }
          row.entries = g_pc_costs[u32(b.checked_entry - g_region) / 4].count;
          // How often the main path was left at its end: its last instruction but the dispatcher's
          // address and call.
          row.end_exits = g_pc_costs[u32(b.far_begin - g_region) / 4 - 4].count;
          in_blocks += row.cycles;
          if (row.hot)
            in_hot += row.cycles, hot_entries += row.entries;
          entries += row.entries;
          rows.push_back(row);
        });
    std::sort(rows.begin(), rows.end(),
              [](const Row& a, const Row& b) { return a.cycles > b.cycles; });
    printf("  cycles: %.1f%% in blocks, %.1f%% in hot ones; block entries per 1,000 ticks: %.1f, "
           "of hot ones %.1f\n",
           in_blocks * 100.0 / all, in_hot * 100.0 / all, entries * 1000 / t,
           hot_entries * 1000 / t);
    for (size_t i = 0; i < rows.size() && i < strtoul(getenv("TOP"), nullptr, 0); ++i)
    {
      const auto [time, ticks] = HarnessAccess::GetProfile(*g_jit, rows[i].address);
      printf("  %08x %s %3u instructions, %8u entries, %5.2f%% (the profile says %.2f%%, and "
             "%.2f%% of the ticks), per entry %.1f ARM instructions, %.1f cycles; %.0f%% leave at "
             "the end |%s\n",
             rows[i].address, rows[i].hot ? "hot" : "   ", rows[i].size, rows[i].entries,
             rows[i].cycles * 100.0 / all, time, ticks, double(rows[i].insns) / rows[i].entries,
             double(rows[i].cycles) / rows[i].entries, rows[i].end_exits * 100.0 / rows[i].entries,
             getenv("BLOCKS") ? rows[i].ranges.c_str() :
             getenv("PATHS")  ? HarnessAccess::DescribePath(*g_jit, rows[i].address).c_str() :
                                "");
    }
    (void)ppc_run;
  }
  if (getenv("CALLTREE"))
    printf("  calls:%s\n", HarnessAccess::DescribeCalls(*g_jit).c_str());
  for (const auto& [target, count] : g_call_targets)
    printf("  call %08x: %.2f per 1,000 ticks\n", target, count * 1000.0 / t);
  if (getenv("RETURNS"))
    printf("  returns: %llu predicted, %llu not; per 1,000 ticks %.1f and %.1f\n",
           (unsigned long long)g_sim.good_returns, (unsigned long long)g_sim.bad_returns,
           g_sim.good_returns * 1000 / t, g_sim.bad_returns * 1000 / t);
  printf("%-28s %s ticks %llu/%llu irqs %llu | ARM insns/tick %.2f est cycles/tick %.2f (stall "
         "%.2f br %.2f i$ %.2f "
         "d$ %.2f) calls/ktick %.1f | %llu blocks, %.1f ARM bytes per PPC insn\n",
         strrchr(path, '/') ? strrchr(path, '/') + 1 : path,
         skip         ? "time" :
         diff.empty() ? "ok  " :
                        "FAIL",
         (unsigned long long)ref_ticks, (unsigned long long)jit_ticks, (unsigned long long)g_irqs,
         g_sim.insns / t, g_sim.now / t, g_sim.c_stall / t, g_sim.c_branch / t, g_sim.c_icache / t,
         g_sim.c_dcache / t, g_sim.calls * 1000.0 / t, (unsigned long long)blocks,
         (double)bytes / (ppc_size ? ppc_size : 1));
  if (getenv("HEAP"))
  {
    // How often the same instructions were compiled.
    std::map<u32, int> copies;
    HarnessAccess::Blocks(*g_jit).RunOnBlocks(Core::CPUThreadGuard{*g_system},
                                              [&](const JitBlock& b) {
                                                for (const auto& [from, to] : b.physical_addresses)
                                                  for (u32 a = from; a < to; a += 4)
                                                    copies[a]++;
                                              });
    printf("  %zu different instructions, compiled %.2f times each\n", copies.size(),
           double(ppc_size) / copies.size());
    if (getenv("BLOCKS"))
      HarnessAccess::Blocks(*g_jit).RunOnBlocks(
          Core::CPUThreadGuard{*g_system}, [&](const JitBlock& b) {
            printf("  %08x %3u:", b.effectiveAddress, b.originalSize);
            for (const auto& [from, to] : b.physical_addresses)
              printf(" %x-%x", from, to);
            printf("\n");
          });
    // Heap memory that goes with the blocks.
    const size_t with = mallinfo2().uordblks;
    g_jit->ClearCache();
    const size_t without = mallinfo2().uordblks;
    printf("  heap: %.0f bytes per block, %.0f bytes of code per block, %.1f instructions\n",
           double(with - without) / blocks, double(bytes) / blocks, double(ppc_size) / blocks);
    return 0;
  }
  if (getenv("JITTIME"))
  {
    // How long compiling takes: all blocks again, a few times.
    std::vector<u32> addresses;
    HarnessAccess::Blocks(*g_jit).RunOnBlocks(
        Core::CPUThreadGuard{*g_system},
        [&](const JitBlock& b) { addresses.push_back(b.effectiveAddress); });
    timespec a, b;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &a);
    const int rounds = 20;
    for (int i = 0; i < rounds; ++i)
    {
      g_jit->ClearCache();
      for (const u32 address : addresses)
      {
        g_ppc->pc = address;
        g_jit->Jit(address);
      }
    }
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &b);
    const double ns = (b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec);
    printf("  compiling: %.0f ns per PPC instruction, %.1f us per block (%.0f instructions)\n",
           ns / rounds / ppc_size, ns / 1000 / rounds / blocks, double(ppc_size) / blocks);
  }
  if (!diff.empty())
    fputs(diff.c_str(), stdout);
  g_irqs = 0;
  return diff.empty() ? 0 : 1;
}

// A report of the JIT's profile in a dolphin.log.
struct Report
{
  std::vector<std::pair<u32, std::string>> blocks;  // the lines about the busiest ones
  // Older ones don't have these.
  bool has_paths = false;
  PPCAnalyst::BranchHistory history;
  std::unordered_set<u32> hot_blocks;
};

// Also writes the instructions that it finds to the emulated RAM.
static std::vector<Report> ReadReports(FILE* f)
{
  std::vector<Report> reports;
  enum class Part
  {
    Blocks,
    Branches,
    HotBlocks
  } part = Part::Blocks;
  u32 branch = 0;
  static char line[1 << 16];
  while (fgets(line, sizeof line, f))
  {
    if (line[0] != ' ')
    {
      part = Part::Blocks;
      u32 address;
      float share;
      if (sscanf(line, "%x %f%%", &address, &share) == 2)
      {
        if (!reports.empty())
          reports.back().blocks.push_back({address, std::string(line, strcspn(line, "\n"))});
        continue;
      }
      const char* const profile = strstr(line, "Profile: ");
      if (!profile)
        continue;
      if (strstr(profile, " samples in "))
        reports.emplace_back();
      if (reports.empty())
        continue;
      if (!strncmp(profile, "Profile: branches", 17))
      {
        part = Part::Branches;
        branch = 0;
        reports.back().has_paths = true;
      }
      else if (!strncmp(profile, "Profile: hot blocks", 19))
      {
        part = Part::HotBlocks;
      }
      continue;
    }
    char* p = line;
    if (part == Part::HotBlocks)
    {
      for (char* end; strtoul(p, &end, 16), end != p; p = end)
        reports.back().hot_blocks.insert(strtoul(p, nullptr, 16));
      continue;
    }
    if (part == Part::Branches)
    {
      // From the last branch to this one, from there to where it leads, how often, and how often
      // it led elsewhere.
      u32 distance, count, count_elsewhere;
      int offset, length;
      while (sscanf(p, "%x,%x,%u,%u%n", &distance, &offset, &count, &count_elsewhere, &length) == 4)
      {
        p += length;
        branch += distance;
        for (u32 i = 0; i < count; ++i)
          reports.back().history.Add(branch, branch + offset);
        for (u32 i = 0; i < count_elsewhere; ++i)
          reports.back().history.Add(branch, 0);
      }
      continue;
    }
    // The instructions are in lines like " 005b551c: 7c001fec 38630020".
    u32 address = strtoul(p, &p, 16);
    if (p != line + 9 || *p != ':')
      continue;
    for (++p; *p && *p != '\n'; address += 4)
    {
      const u32 word = strtoul(p, &p, 16);
      WriteGuest32(0x80000000 | address, word);
      while (*p == ' ')
        ++p;
    }
  }
  return reports;
}

// Compiles the blocks of the "Profile:" lines in a dolphin.log as if a game had come to them, and
// writes their code to HOTDIR/hot_<address>.bin. LAST=1 leaves out all reports but the last one.
// PATHS=1 prints the way through each of them. With TICKS=n, runs each for about that long.
// SETUP="r24=80500000 r30=1000 80bd4f58:80600000 ..." sets registers and words. With ROUNDS=n, the
// JIT remembers that the program went along its loops that often.
static int HotMain(int argc, char** argv)
{
  FILE* f = fopen(argv[1], "r");
  if (!f)
  {
    perror(argv[1]);
    return 2;
  }
  InitGuest(0x0000A032);
  // Code that the log doesn't show returns. Most of what games load into registers are pointers.
  for (u32 i = 0; i < RAM_SIZE; i += 4)
    WriteGuest32(0x80000000 | i, i < 0x00A00000 ? 0x4E800020 : 0x80A00000 | (i & 0xFFFC));
  std::vector<Report> reports = ReadReports(f);
  fclose(f);
  if (getenv("LAST") && !reports.empty())
    reports.erase(reports.begin(), reports.end() - 1);
  std::vector<std::tuple<const Report*, u32, std::string>> blocks;
  for (const Report& report : reports)
  {
    for (const auto& [address, head] : report.blocks)
      blocks.emplace_back(&report, address, head);
  }
  Snapshot init;
  init.Take(RAM_SIZE);
  for (const auto& [report, address, head] : blocks)
  {
    bool wanted = argc <= 2;
    for (int i = 2; i < argc; ++i)
      wanted |= strtoul(argv[i], nullptr, 16) == address;
    if (!wanted)
      continue;
    init.Restore();
    g_jit->ClearCache();
    if (head.find(", FPU off") != std::string::npos)
    {
      g_ppc->msr.FP = 0;
      g_system->GetPowerPC().MSRUpdated();
    }
    g_all_hot = !report->has_paths;
    if (report->has_paths)
    {
      std::unordered_set<u32> hot_blocks = report->hot_blocks;
      if (head.find(", hot") != std::string::npos)
        hot_blocks.insert(address);
      else
        hot_blocks.erase(address);
      HarnessAccess::SetPaths(*g_jit, report->history, hot_blocks);
    }
    for (u32 i = 0; i < 32; ++i)
    {
      g_ppc->gpr[i] = 0x80E00000 + i * 0x4000;
      g_ppc->ps[i].SetPS0(1.5 + i);
      g_ppc->ps[i].SetPS1(2.5 + i);
    }
    g_ppc->gpr[1] = 0x81700000;
    if (const char* setup = getenv("SETUP"))
    {
      for (const char* p = setup; *p;)
      {
        char* end;
        if (*p == 'r')
        {
          const u32 reg = strtoul(p + 1, &end, 10);
          g_ppc->gpr[reg] = strtoul(end + 1, &end, 16);
        }
        else
        {
          const u32 a = strtoul(p, &end, 16);
          WriteGuest32(a, strtoul(end + 1, &end, 16));
        }
        while (*end == ' ')
          ++end;
        p = end;
      }
    }
    if (const char* rounds = getenv("ROUNDS"))
      HarnessAccess::RememberLoop(*g_jit, address, atoi(rounds));
    LR(*g_ppc) = END_PC;
    g_ppc->pc = g_ppc->npc = address;
    g_sim.insns = g_sim.calls = g_sim.now = g_sim.entries = g_sim.loads = g_sim.stores = 0;
    g_sim.c_stall = g_sim.c_branch = g_sim.c_icache = g_sim.c_dcache = 0;
    memset(g_sim.ready, 0, sizeof g_sim.ready);
    memset(g_sim.sready, 0, sizeof g_sim.sready);
    if (getenv("TICKS"))
    {
      g_max_ticks = g_system->GetCoreTiming().GetTicks() + strtoul(getenv("TICKS"), nullptr, 0);
      const double t = (double)RunCore(true);
      printf("%s | ran %.0f ticks, pc %08x: %.2f insns/tick, est %.2f cycles/tick (stall %.2f br "
             "%.2f i$ %.2f d$ %.2f), %.1f calls/ktick\n",
             head.c_str(), t, g_ppc->pc, g_sim.insns / t, g_sim.now / t, g_sim.c_stall / t,
             g_sim.c_branch / t, g_sim.c_icache / t, g_sim.c_dcache / t, g_sim.calls * 1000.0 / t);
    }
    else
    {
      HarnessAccess::Prepare(*g_jit);
      g_jit->Jit(address);
    }
    HarnessAccess::Blocks(*g_jit).RunOnBlocks(
        Core::CPUThreadGuard{*g_system}, [&](const JitBlock& b) {
          if (b.effectiveAddress != address)
            return;
          char name[64];
          snprintf(name, sizeof name, "%s/hot_%08x.bin",
                   getenv("HOTDIR") ? getenv("HOTDIR") : "/tmp", address);
          FILE* out = fopen(name, "wb");
          fwrite(b.near_begin, 1, b.near_end - b.near_begin, out);
          fclose(out);
          if (!getenv("TICKS"))
            printf("%s | here: %u instructions, %u bytes, %u in the main path\n", head.c_str(),
                   b.originalSize, u32(b.near_end - b.near_begin),
                   b.far_begin ? u32(b.far_begin - b.near_begin) : 0);
        });
    if (getenv("PATHS"))
      printf(" %s\n", HarnessAccess::DescribePath(*g_jit, address).c_str());
  }
  return 0;
}

int FuzzMain(int argc, char** argv);
static int GameMain(int argc, char** argv);
static int CompileMain(int argc, char** argv);
static int FormatsMain(int argc, char** argv);
static int LoopsMain(int argc, char** argv);
static int OrderMain(int argc, char** argv);
// A call of C++, with the state at the time.
static void TraceCall(uint32_t target)
{
  printf("call %08x (r0-r3 %08x %08x %08x %08x): pc %08x msr %08x srr0 %08x srr1 %08x "
         "exceptions %x\n",
         target, g_sim.r[0], g_sim.r[1], g_sim.r[2], g_sim.r[3], g_ppc->pc, g_ppc->msr.Hex,
         g_ppc->spr[26], g_ppc->spr[27], g_ppc->Exceptions);
}

// Programs that check themselves (guest/os.c), with interrupts at other times in each round. With
// INTERPRETER=1, by the interpreter. SHOW=1 prints what they say. With SESSIONS=1, the JIT keeps
// each program's code in a file. If a program gets stuck, STATE=FILE gets what would be in the log
// of a frozen game.
static int SelfMain(int argc, char** argv)
{
  const u32 count = strtoul(argv[1], nullptr, 0);
  const u32 first_seed = strtoul(argv[2], nullptr, 0);
  const bool use_interpreter = getenv("INTERPRETER") != nullptr;
  const bool has_sessions = getenv("SESSIONS") != nullptr;
  u32 failures = 0;
  u64 interrupts = 0;
  for (u32 seed = first_seed; seed < first_seed + count; ++seed)
  {
    std::mt19937 rng(seed);
    const u32 program = rng() % (argc - 3);
    const char* path = argv[3 + program];
    if (has_sessions)
    {
      EndSession();
      StartSession(GetCodeFile(program));
    }
    else
    {
      g_jit->ClearCache();
    }
    memset(g_ram, 0, RAM_SIZE);
    memset(g_exram, rng() % 3 ? 0xCD : 0, EXRAM_SIZE);
    InitGuest(0x0000A032);
    u32 entry;
    if (!LoadElf(path, &entry))
      return 2;
    g_ppc->pc = g_ppc->npc = entry;
    g_ppc->gpr[1] = 0x81700000;
    static const u32 periods[] = {300, 700, 1500, 3000, 7000, 15000, 40000};
    g_irq_period = periods[rng() % 7] + rng() % 100;
    g_irq_jitter = rng() | 1;
    static const u32 slices[] = {150, 300, 1000, 5000};
    g_poll_period = slices[rng() % 4];
    g_max_ticks = g_system->GetCoreTiming().GetTicks() + 60'000'000;
    g_irqs = 0;
    const u64 ticks = RunCore(!use_interpreter);
    interrupts += g_irqs;
    const u32 length = std::min(ReadGuest32(0x80002FFC), 0xC000u);
    const std::string text((const char*)g_ram + 0x3000, length);
    if (g_timeout || text.rfind("0 failures", 0) != 0)
    {
      ++failures;
      printf("seed %u: %s, interrupts every %llu, slices %u, %llu ticks%s, pc %08x r1 %08x\n  %s\n",
             seed, strrchr(path, '/') ? strrchr(path, '/') + 1 : path,
             (unsigned long long)g_irq_period, g_poll_period, (unsigned long long)ticks,
             g_timeout ? ", STUCK" : "", g_ppc->pc, u32(g_ppc->gpr[1]), text.c_str());
      if (const char* const state = getenv("STATE"); state && g_timeout)
      {
        std::string log;
        g_log = &log;
        HarnessAccess::LogGameState(*g_jit);
        g_log = nullptr;
        File::WriteStringToFile(state, log);
      }
    }
    else if (getenv("SHOW"))
      printf("seed %u: %s, %llu ticks, %llu interrupts: %s", seed,
             strrchr(path, '/') ? strrchr(path, '/') + 1 : path, (unsigned long long)ticks,
             (unsigned long long)g_irqs, text.c_str());
  }
  printf("self: %u rounds from seed %u, %u failures, %llu interrupts\n", count, first_seed,
         failures, (unsigned long long)interrupts);
  if (has_sessions)
  {
    const auto [compiled, revived] = HarnessAccess::GetBlockCounts(*g_jit);
    printf("  %u blocks compiled, %u used again\n", g_old_blocks.first + compiled,
           g_old_blocks.second + revived);
    for (int program = 0; program < argc - 3; ++program)
      DeleteCodeFile(program);
  }
  return failures != 0;
}

// Programs that wait for interrupts in different ways (see waits.c). The JIT has to find out when
// they do nothing else, and to skip that time. KIND=n runs only one of the ways, SHOW=1 prints the
// result of each, and PATHS=1 the way through every block that became hot.
static int WaitsMain(int argc, char** argv)
{
  constexpr u32 MIN_IDLE_PERCENT = 80;
  const char* const only_kind = getenv("KIND");
  g_irq_period = 20'000;
  u32 runs = 0, failures = 0;
  for (int i = 1; i < argc; ++i)
  {
    for (u32 kind = only_kind ? atoi(only_kind) : 0;; ++kind)
    {
      g_jit->ClearCache();
      memset(g_ram, 0, RAM_SIZE);
      InitGuest(0x0000A032);
      u32 entry;
      if (!LoadElf(argv[i], &entry))
        return 2;
      WriteGuest32(0x80002FF8, kind);
      g_ppc->pc = g_ppc->npc = entry;
      g_ppc->gpr[1] = 0x81700000;
      const auto& timing = g_system->GetCoreTiming();
      g_max_ticks = timing.GetTicks() + 60'000'000;
      const u64 idle_before = timing.GetIdleTicks();
      const u64 ticks = RunCore(true);
      const u64 idle = timing.GetIdleTicks() - idle_before;
      if (!g_timeout && ReadGuest32(0x80002FFC) == 0)
        break;
      ++runs;
      const bool is_skippable = g_ram[0x3000] == '1';
      const u64 percent = idle * 100 / ticks;
      // (After its end, the program waits for the test to notice.)
      const bool is_right =
          !g_timeout && (is_skippable ? percent >= MIN_IDLE_PERCENT : percent == 0);
      failures += !is_right;
      if (!is_right || getenv("SHOW"))
      {
        printf("%s, kind %u: %s, %llu%% of %llu ticks were skipped%s\n", argv[i], kind,
               is_right ? "ok" : "wrong", (unsigned long long)percent, (unsigned long long)ticks,
               g_timeout ? ", STUCK" : "");
      }
      if (getenv("PATHS"))
      {
        for (const u32 address : HarnessAccess::HotBlocks(*g_jit))
        {
          printf("  %08x: %s\n", address, HarnessAccess::DescribePath(*g_jit, address).c_str());
        }
      }
      if (only_kind)
        break;
    }
  }
  printf("waits: %u runs, %u failures\n", runs, failures);
  return failures != 0;
}

// The JIT's code for the time base against Dolphin's formula.
static int TimeMain(int argc, char** argv)
{
  const u32 count = argc > 1 ? strtoul(argv[1], nullptr, 0) : 100000;
  std::mt19937_64 rng(argc > 2 ? strtoul(argv[2], nullptr, 0) : 1);
  const auto U = [&](u64 n) { return rng() % n; };
  auto& ct = g_system->GetCoreTiming();
  auto& globals = ct.GetGlobals();
  InitGuest(0x0000A032);
  ct.Advance();
  constexpr u32 CODE = 0x80004000;
  // mftbu r3; mftb r4; mftbu r5; mftb r6; mtspr TBL, r7; mftb r8; b END_PC
  const u32 code[] = {0x7C6D42E6,
                      0x7C8C42E6,
                      0x7CAD42E6,
                      0x7CCC42E6,
                      0x7CFC43A6,
                      0x7D0C42E6,
                      0x48000000 | ((END_PC - (CODE + 24)) & 0x03FFFFFC)};
  WriteGuest32(END_PC, 0x48000000);
  u32 failures = 0, writes = 0;
  bool with_write = false;
  for (u32 n = 0; n < count && failures < 5; ++n)
  {
    if (n == 0 || U(5000) == 0)
    {
      with_write = !with_write;
      for (u32 i = 0; i < 7; ++i)
        WriteGuest32(CODE + i * 4, !with_write && (i == 4 || i == 5) ? 0x60000000 : code[i]);
      g_system->GetJitInterface().InvalidateICache(CODE, 0x20, true);
    }
    globals.slice_length = U(3) ? 1 + U(50000) : 1 + U(98000);
    switch (U(12))
    {
    case 0:
      globals.global_timer = rng() >> (1 + U(63));
      globals.fake_TB_start_ticks = U(2) ? 0 : U(globals.global_timer + 1);
      break;
    case 1:
      globals.fake_TB_start_value = rng() >> U(64);
      break;
    case 2:
      globals.fake_TB_start_value = (rng() << 32) - U(100000);
      break;
    default:
      globals.global_timer += U(100000);
      break;
    }
    u32 elapsed = U(globals.slice_length);
    // (It can't have been set later than now.)
    if (globals.fake_TB_start_ticks > u64(globals.global_timer) + elapsed)
      globals.fake_TB_start_ticks = globals.global_timer + elapsed - U(elapsed + 1);
    if (U(20) == 0)  // it was set in this slice
    {
      globals.fake_TB_start_ticks = globals.global_timer + U(globals.slice_length);
      elapsed = globals.fake_TB_start_ticks - globals.global_timer;
      elapsed += U(globals.slice_length - elapsed);
    }
    g_ppc->downcount = globals.slice_length - elapsed;
    g_ppc->pc = g_ppc->npc = CODE;
    g_ppc->gpr[7] = u32(rng());
    const u64 expected = globals.fake_TB_start_value +
                         (globals.global_timer + elapsed - globals.fake_TB_start_ticks) / 12;
    HarnessAccess::Prepare(*g_jit);
    for (u32 i = 0; i < 6 && g_ppc->pc != END_PC && g_ppc->downcount > 0; ++i)
    {
      HarnessAccess::Prepare(*g_jit);
      HarnessAccess::Step(*g_jit);
    }
    const u32 hi = u32(expected >> 32), lo = u32(expected);
    bool ok =
        g_ppc->gpr[3] == hi && g_ppc->gpr[4] == lo && g_ppc->gpr[5] == hi && g_ppc->gpr[6] == lo;
    if (ok && with_write && g_ppc->pc == END_PC)
    {
      ++writes;
      ok = g_ppc->gpr[8] - g_ppc->gpr[7] < 3;
    }
    if (!ok)
    {
      ++failures;
      printf("%u: timer %lld start %llu/%016llx slice %d elapsed %u: expected %08x %08x, got %08x "
             "%08x %08x %08x, written %08x, read %08x, pc %08x\n",
             n, (long long)globals.global_timer, (unsigned long long)globals.fake_TB_start_ticks,
             (unsigned long long)globals.fake_TB_start_value, globals.slice_length, elapsed, hi, lo,
             u32(g_ppc->gpr[3]), u32(g_ppc->gpr[4]), u32(g_ppc->gpr[5]), u32(g_ppc->gpr[6]),
             u32(g_ppc->gpr[7]), u32(g_ppc->gpr[8]), g_ppc->pc);
    }
  }
  printf("time base: %u rounds, %u with a new value, %u failures\n", count, writes, failures);
  return failures != 0;
}

void (*g_flush_gpu)() = nullptr;
size_t g_free_memory = MUCH_FREE_MEMORY;
#include "frames.inc"

int main(int argc, char** argv)
{
  if (getenv("PROFILE"))
    g_sim.profile = ProfileInsn;
  if (getenv("CALLS"))
    g_sim.on_call = [](uint32_t target) { ++g_call_targets[target]; };
  if (getenv("TRACECALLS"))
    g_sim.on_call = TraceCall;
  if (getenv("HOTPC"))
    g_pc_costs.resize(g_region_size / 4);
  setvbuf(stdout, nullptr, _IOLBF, 0);
  if (getenv("REGION"))
    g_region_size = strtoul(getenv("REGION"), nullptr, 0);
  g_sim.count_stalls = getenv("STALLS");
  if (getenv("FRESH_ICACHE"))
    g_sim.strict_icache = false;
  if (getenv("IRQ"))
    g_irq_period = strtoul(getenv("IRQ"), nullptr, 0);
  if (getenv("MAX"))
    g_max_ticks = strtoull(getenv("MAX"), nullptr, 0);
  CoreTiming::g_max_slice_length = getenv("MAXSLICE") ? atoi(getenv("MAXSLICE")) : MAX_SLICE_LENGTH;
  if (getenv("SAMPLES"))
  {
    SampleClock::MIN_DISTANCE = std::max(atoi(getenv("SAMPLES")), 1);
    SampleClock::MAX_DISTANCE = SampleClock::MIN_DISTANCE * 3;
    SampleClock::TIMED_CYCLES = SampleClock::MIN_DISTANCE / 3;
  }
  if (getenv("FPTOL"))
    g_fp_tolerance = atof(getenv("FPTOL"));
  ChooseMultiplyAdds();
  const bool is_fuzz = argc > 1 && !strcmp(argv[1], "fuzz");
  g_abi = getenv("ABI") ? atoi(getenv("ABI")) != 0 : !is_fuzz;
  g_abi_compare = g_abi && !is_fuzz;
  // Usually the time base stands still, as the JIT doesn't count the cycles of single instructions.
  const bool is_time = argc > 1 && (!strcmp(argv[1], "time") || !strcmp(argv[1], "loops"));
  if (!is_time)
    SystemTimers::TIMER_RATIO = 0x40000000;
  InitSystem();
  if (argc > 1 && !strcmp(argv[1], "time"))
  {
    const int rc = TimeMain(argc - 1, argv + 1);
    fflush(stdout);
    _exit(rc);
  }
  if (argc > 1 && !strcmp(argv[1], "order"))
  {
    const int rc = OrderMain(argc - 1, argv + 1);
    fflush(stdout);
    _exit(rc);
  }
  if (argc > 1 && !strcmp(argv[1], "fuzz"))
  {
    const int rc = FuzzMain(argc - 1, argv + 1);
    fflush(stdout);
    _exit(rc);
  }
  if (argc > 4 && !strcmp(argv[1], "game"))
  {
    const int rc = GameMain(argc - 1, argv + 1);
    fflush(stdout);
    _exit(rc);
  }
  if (argc > 3 && !strcmp(argv[1], "compile"))
  {
    const int rc = CompileMain(argc - 1, argv + 1);
    fflush(stdout);
    _exit(rc);
  }
  if (argc > 4 && !strcmp(argv[1], "self"))
  {
    const int rc = SelfMain(argc - 1, argv + 1);
    fflush(stdout);
    _exit(rc);
  }
  if (argc > 2 && !strcmp(argv[1], "waits"))
  {
    const int rc = WaitsMain(argc - 1, argv + 1);
    fflush(stdout);
    _exit(rc);
  }
  if (argc > 2 && !strcmp(argv[1], "formats"))
  {
    const int rc = FormatsMain(argc - 1, argv + 1);
    fflush(stdout);
    _exit(rc);
  }
  if (argc > 4 && !strcmp(argv[1], "loops"))
  {
    const int rc = LoopsMain(argc - 1, argv + 1);
    fflush(stdout);
    _exit(rc);
  }
  if (argc > 2 && !strcmp(argv[1], "hot"))
  {
    const int rc = HotMain(argc - 1, argv + 1);
    fflush(stdout);
    _exit(rc);
  }
  if (argc > 2 && (!strcmp(argv[1], "frames") || !strcmp(argv[1], "functions")))
  {
    const int rc =
        argv[1][1] == 'r' ? FramesMain(argc - 1, argv + 1) : FunctionsMain(argc - 1, argv + 1);
    fflush(stdout);
    _exit(rc);
  }
  int rc = 0;
  for (int i = 1; i < argc; i++)
    rc |= RunElf(argv[i], getenv("JITONLY") != nullptr);
  fflush(stdout);
  _exit(rc);
}

#include "formats.inc"
#include "fuzz.inc"
#include "game.inc"
#include "loops.inc"
#include "order.inc"
