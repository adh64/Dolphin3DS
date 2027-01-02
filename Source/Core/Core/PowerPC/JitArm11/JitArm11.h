// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// JitArm11: a PowerPC to 32-bit ARM (ARMv6K) recompiler for the Nintendo 3DS.
//
// Blocks are compiled like the cached interpreter builds its callback lists (same block
// boundaries, same exception and timing checks), but into ARM code: common integer, compare,
// load/store and branch instructions become native code that works on PowerPCState directly,
// and everything else is a direct call to the interpreter's function for that instruction.
//
// Generated code runs between enter_code and the dispatcher (both generated once, at the start of
// the code region): enter_code saves registers and jumps to the dispatcher or straight to a
// block, the dispatcher looks the PC up in a table and jumps to the block, and every block ends
// with a jump back to the dispatcher, or straight to the next block once that block exists
// ("block linking"). The dispatcher returns to C++ at the end of the timing slice, when the CPU
// state changes, or when the next block isn't in the table.
//
// In generated code:
//   r4 = &PowerPCState.cr (the other members and the JIT's own data are at small offsets from
//   there), r5 = the downcount.
//   r6-r11 hold guest registers (the GPRs, CTR and LR): the register cache. Values are loaded on
//   first use, and changed ones are written back before anything that reads PowerPCState
//   (interpreter calls, HLE, block exits).
//   r12 and lr hold host addresses of guest base registers (the base cache), for all the loads and
//   stores through that register.
//   r0-r3 are scratch.
//   d3-d14 hold FPRs (the FPR cache), d0-d2 are scratch, and s30 has a constant.
//
// The CPU is in big-endian mode there, except around calls: games' data is big-endian, so loads
// and stores just work. What generated code reads and writes in PowerPCState is big-endian, too
// (see BigEndianState.h). Values that everyone else uses as they are, like pc and msr, get reversed
// by the code, or by the compiler if it knows them.
//
// Memory: MEM1 and MEM2 are each in one piece in host memory, and all programs map them to the same
// addresses, so (guest address) + (a constant) is the host address. A block is compiled for where
// its loads and stores went when it ran first: usually MEM1. If one goes elsewhere, the block is
// left there, and compiled again for that. Nothing has to be checked to notice: there's no memory
// at the host address then, so the load or store raises a data abort, which leads to its access
// exit (see JitArm11_AccessExits.cpp). On systems where that doesn't work, the code compares the
// address, but only once for each value of a register, whatever small constants get added to it.
// What goes elsewhere is looked up in a page table, or left to the MMU.
//
// Floating point: PowerPC registers hold doubles, but nearly all values in games are singles, and
// the 3DS computes with singles much faster. So singles stay singles: in the VFP registers, where
// both halves of a paired single fit into one D register, and in PowerPCState, which has room for
// both formats (see PowerPC::PairedSingles). A block is compiled for the formats that the FPRs have
// when it runs first. Its entry checks those it relies on, all at once. Blocks that go on in this
// one skip that if they know the formats already.
//
// What keeps the code short:
//   - AnalyzeBlock finds out which registers, CR fields and carries are still needed at every
//     point, looking a little past the block's exits too: results nobody reads aren't stored.
//     After functions return, that's most registers (see JitArm11_Returns.cpp).
//   - Known values (li, lis and what follows from them) aren't computed when the block runs.
//   - A compare is done right at the branch that tests it, which then uses the ARM flags.
//   - A block that loops to itself keeps its registers from one round to the next.
//   - r1, r2 and r13 point at the stack and at small data for good, which is checked where they
//     change instead of where they are used. For r2 and r13, the host addresses of all that data
//     are kept ready.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <map>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Common/CTR/CpuProfile.h"
#include "Common/CTR/Worker.h"
#include "Common/CodeBlock.h"
#include "Common/CommonTypes.h"
#include "Common/FlatRangeSet.h"
#include "Core/HW/CPU.h"
#include "Core/PowerPC/BigEndianState.h"
#include "Core/PowerPC/BranchHistory.h"
#include "Core/PowerPC/DrawCode/Skipper.h"
#include "Core/PowerPC/JitArm11/Arm11Emitter.h"
#include "Core/PowerPC/JitArm11/Arm11Scheduler.h"
#include "Core/PowerPC/JitArm11/CallTree.h"
#include "Core/PowerPC/JitArm11/GameCubeReverb.h"
#include "Core/PowerPC/JitArm11/JitArm11Context.h"
#include "Core/PowerPC/JitArm11/LoopJobs.h"
#include "Core/PowerPC/JitArm11/LoopStages.h"
#include "Core/PowerPC/JitArm11/TableSearch.h"
#include "Core/PowerPC/JitArm11/WiiReverb.h"
#include "Core/PowerPC/JitCommon/JitBase.h"
#include "Core/PowerPC/JitCommon/JitCache.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PPCAnalyst.h"

// Slow paths of loads and stores, called from generated code.
namespace JitArm11Helpers
{
u32 ReadU8Helper(PowerPC::MMU* mmu, u32 address);
u32 ReadU16Helper(PowerPC::MMU* mmu, u32 address);
u32 ReadU32Helper(PowerPC::MMU* mmu, u32 address);
void WriteU8Helper(PowerPC::MMU* mmu, u32 value, u32 address);
void WriteU16Helper(PowerPC::MMU* mmu, u32 value, u32 address);
void WriteU32Helper(PowerPC::MMU* mmu, u32 value, u32 address);
u64 ReadU64Helper(PowerPC::MMU* mmu, u32 address);
void WriteU64Helper(PowerPC::MMU* mmu, u32 address, u32 low, u32 high);
// The interpreter's exact double to single conversion, for stfs of a double.
u32 ConvertToSingleHelper(u32 low, u32 high);
u32 ConvertToSingleFTZHelper(u32 low, u32 high);
// The estimate instructions. Values are passed as their bits: singles (two for paired ones), or
// the words of a double. "OfDouble": where ps0 is a double instead of a single.
u32 ReciprocalHelper(u32 value);
u32 ReciprocalOfDoubleHelper(u32 low, u32 high);
u64 ReciprocalPairHelper(u32 ps0, u32 ps1);
u64 ReciprocalPairOfDoubleHelper(u32 ps0_low, u32 ps0_high, u32 ps1);
u64 ReciprocalSquareRootHelper(u32 low, u32 high);
u64 ReciprocalSquareRootPairHelper(u32 ps0, u32 ps1);
u64 ReciprocalSquareRootPairOfDoubleHelper(u32 ps0_low, u32 ps0_high, u32 ps1);
}  // namespace JitArm11Helpers

class JitArm11CodeBlock : public Common::CodeBlock<Arm11Gen::Arm11Emitter, false>
{
public:
  void UseRegion(u8* code_region, size_t size)
  {
    region = code_region;
    region_size = size;
    total_region_size = size;
    ResetCodePtr();
  }
  void ForgetRegion()
  {
    // The region is static memory, not something CodeBlock may free.
    region = nullptr;
    region_size = 0;
    total_region_size = 0;
  }

private:
  void PoisonMemory() override;
};

class JitArm11;

class JitArm11BlockCache final : public JitBaseBlockCache
{
public:
  explicit JitArm11BlockCache(JitArm11& jit);

  void DestroyBlock(JitBlock& block) override;

private:
  void OnCodeChange(u32 address, u32 length) override;
  bool KeepBlock(JitBlock& block) override;
  void WriteLinkBlock(const JitBlock::LinkData& source, const JitBlock* dest) override;
  void WriteDestroyBlock(const JitBlock& block) override;

  JitArm11& m_arm11;
  // The block DestroyBlock is working on: its own exits need no unlinking.
  const JitBlock* m_destroying = nullptr;
};

class JitArm11 : public JitBase, public JitArm11CodeBlock
{
public:
  // Blocks by address, for the dispatcher: a table in front of the block cache. Each address has a
  // set of two entries, with the last one that was added first. Aligned so that a set never lies in
  // two cache lines.
  struct DispatchEntry
  {
    PowerPC::BigEndian<u32> tag;  // effective address ^ feature flags
    PowerPC::BigEndian<const u8*> entry;
  };
  struct alignas(16) DispatchSet
  {
    std::array<DispatchEntry, 2> entries;
  };
  // (A big game has some ten thousand blocks.)
  static constexpr u32 DISPATCH_BITS = 14;
  static constexpr u32 DISPATCH_SETS = 1U << DISPATCH_BITS;

  explicit JitArm11(Core::System& system);
  JitArm11(const JitArm11&) = delete;
  JitArm11(JitArm11&&) = delete;
  JitArm11& operator=(const JitArm11&) = delete;
  JitArm11& operator=(JitArm11&&) = delete;
  ~JitArm11() override;

  [[nodiscard]] bool Init() override;
  void Shutdown() override;

  bool HandleFault(uintptr_t access_address, SContext* ctx) override { return false; }
  void ClearCache() override;
  void ClearSafe() override;

  void Run() override;
  void SingleStep() override;

  void Jit(u32 address) override;
  // Microseconds spent compiling so far.
  static u64 GetCompileTime() { return s_compile_time.load(std::memory_order_relaxed); }

  // Details of CpuProfile::Activity::Compile. The rest of that is the way from block to block.
  static constexpr u32 COMPILING = 1;
  static constexpr u32 WATCHING = 2;
  static constexpr u32 INTERPRETING = 3;
  static constexpr u32 REPORTING = 4;
  static constexpr u32 REVIVING = 5;
  static constexpr u32 LEARNING = 6;
  static constexpr u32 WAITING = 7;
  // Asks for a report in dolphin.log of what the CPU thread spends its time on, and of the game's
  // busiest code. There's one at the end, too.
  static void RequestProfile() { s_profile_requested.store(true, std::memory_order_relaxed); }
  // The next report starts with what the game is doing at that time. `is_frozen`: in detail.
  static void RequestGameState(bool is_frozen)
  {
    s_requested_state.store(is_frozen ? GameState::InDetail : GameState::Threads,
                            std::memory_order_relaxed);
  }

  // Where the compiled code of the next game is between two sessions, or nothing. It's only used by
  // the same build.
  static void SetCodeFile(std::string path, u32 build)
  {
    s_code_file = std::move(path);
    s_build = build;
  }
  // The last game's code may still be on its way to the SD card.
  static void WaitForCodeFile();

  void EraseSingleBlock(const JitBlock& block) override;
  std::vector<MemoryStats> GetMemoryStats() const override;
  std::string DescribeLastSteps() const override;

  std::size_t DisassembleNearCode(const JitBlock& block, std::ostream& stream) const override;
  std::size_t DisassembleFarCode(const JitBlock& block, std::ostream& stream) const override;

  JitBaseBlockCache* GetBlockCache() override { return &m_block_cache; }
  const char* GetName() const override { return "JitArm11"; }
  const CommonAsmRoutinesBase* GetAsmRoutines() override { return nullptr; }

  // What a block may be compiled for, though it's not certain.
  enum class Speculation : u32
  {
    Address,  // a load or store goes to a part of the RAM, or to the gather pipe
    GQR,      // a GQR has the value it had then
  };
  // What generated code says when that wasn't so. This follows the call in the code.
  struct SpeculationExit
  {
    u32 pc;  // the instruction that needs to be compiled differently
    u32 block_address;
    u32 resume_pc;               // where the program goes on
    u32 cycles_and_speculation;  // (the cycles until then) * 256 + speculation
  };
  // What a block's entry has checked, if the FPRs' formats are different. This follows a call in
  // the code, and is followed by the way back into the block.
  struct FormatCheck
  {
    u32 block_address;
    u32 checked_fprs;
    u32 double_fprs;  // those of them that have to be doubles
    u32 exact_fprs;   // those of the others that have to keep all of their bits
  };
  // Called from generated code.
  void OnSpeculationFailed(const SpeculationExit& exit);
  bool RepairFormats(const FormatCheck& check);
  void OnSummaryOverflow();
  bool StartNextSlice();
  // Called by the hook in the function that ends a frame (see DrawCode::Skipper).
  void OnFrameEnd();
  bool CheckPointerCall(u32 function, u32 tag);

  // --- What instructions do (JitArm11_Analysis.cpp) ---

  // Guest registers the register cache can hold: r0-r31, CTR and LR.
  static constexpr u32 GUEST_CTR = 32;
  static constexpr u32 GUEST_LR = 33;
  static constexpr u32 GUEST_COUNT = 34;

  // Liveness masks: a bit for each guest register, then CR fields 0-7 and XER[CA].
  static constexpr u64 LIVE_GPRS = 0xFFFFFFFF;
  static constexpr u64 LIVE_GUESTS = (u64{1} << GUEST_COUNT) - 1;
  static constexpr u64 LIVE_CA = u64{1} << (GUEST_COUNT + 8);
  static constexpr u64 LIVE_ALL_REGS = (u64{1} << (GUEST_COUNT + 9)) - 1;
  static constexpr u64 LiveGuest(u32 guest) { return u64{1} << guest; }
  // (Shifting a 32-bit number is a lot faster, and these are used all the time.)
  static constexpr u64 LiveGPR(u32 gpr) { return u64{1U << gpr}; }
  static constexpr u64 LiveCR(u32 field) { return u64{1U << (GUEST_COUNT - 32 + field)} << 32; }
  // And a second mask for the FPRs: their ps0 in bits 0-31, their ps1 in bits 32-63.
  static constexpr u64 LivePS0(u32 fpr) { return u64{1U << fpr}; }
  static constexpr u64 LivePS1(u32 fpr) { return u64{1U << fpr} << 32; }
  static constexpr u64 LivePS(u32 fpr) { return LivePS0(fpr) | LivePS1(fpr); }

  struct LiveSet
  {
    u64 regs = 0;
    u64 fprs = 0;
    constexpr LiveSet operator|(const LiveSet& other) const
    {
      return {regs | other.regs, fprs | other.fprs};
    }
    constexpr LiveSet operator&(const LiveSet& other) const
    {
      return {regs & other.regs, fprs & other.fprs};
    }
    constexpr LiveSet operator~() const { return {~regs, ~fprs}; }
    LiveSet& operator|=(const LiveSet& other) { return *this = *this | other; }
    LiveSet& operator&=(const LiveSet& other) { return *this = *this & other; }
    bool operator==(const LiveSet&) const = default;
    constexpr bool IsEmpty() const { return (regs | fprs) == 0; }
  };
  static constexpr LiveSet LIVE_ALL = {LIVE_ALL_REGS, ~u64{0}};

  // What an instruction reads and overwrites.
  struct Effects
  {
    LiveSet in;
    LiveSet out;
  };
  static Effects GetEffects(UGeckoInstruction inst, const GekkoOPInfo* info);

private:
  friend class JitArm11BlockCache;
  using Reg = Arm11Gen::Reg;
  using FixupBranch = Arm11Gen::FixupBranch;
  using EnterCodeFunction = void (*)(void* ppc_reg, const u8* entry);

  static constexpr Reg PPC_REG = Arm11Gen::R4;
  static constexpr Reg DOWNCOUNT_REG = Arm11Gen::R5;
  // What a call leaves on the stack: the tag of its return address, and LR.
  static constexpr u32 CALL_ENTRY_REGS = (1U << 0) | (1U << 14);
  // How much of a destroyed block's entries gets overwritten.
  static constexpr size_t REDIRECT_WORDS = 3;
  // r3-r11 and lr: ten registers keep the stack 8-byte aligned for calls.
  static constexpr u32 SAVED_REGS = 0x0FF8 | (1U << 14);
  static constexpr u32 RESTORED_REGS = 0x0FF8 | (1U << 15);

  bool DoJit(u32 address, JitBlock* b, u32 next_pc);
  void GenerateAsmRoutines();
  // Runs generated code from the dispatcher (entry == nullptr) or from a block's entry.
  void EnterCode(const u8* entry)
  {
    reinterpret_cast<EnterCodeFunction>(const_cast<u8*>(m_enter_code))(&m_ppc_state.cr, entry);
  }
  void RunCode(const u8* entry);
  void PrepareToRun();
  void RunBlock();
  // More entries of calls than this on the stack are left by calls that don't return.
  static constexpr u32 MAX_STACK_USE = 0x1000;
  // How many slices StartNextSlice() may start before it's Run()'s turn again.
  static constexpr u32 MAX_SHORT_BREAKS = 16;
  u32 m_short_breaks_left = 0;
  const CPU::State* m_cpu_state = nullptr;

  // --- Memory for blocks ---

  // This is in front of each block's code.
  struct BlockHeader
  {
    JitBlock* block;  // nullptr once it's been erased
    u8* next;         // the header after the block's code
  };
  static BlockHeader* GetHeader(u8* begin) { return reinterpret_cast<BlockHeader*>(begin); }
  static constexpr u32 CACHE_LINE_SIZE = 32;
  static constexpr u32 GUEST_LINE_SIZE = 32;

  // A part of the code region that's filled from its start to its end, again and again: the oldest
  // blocks make room for new ones.
  struct CodeRing
  {
    u8* begin = nullptr;
    u8* end = nullptr;
    // Free space: from where the next block goes to the oldest one that's still there.
    u8* next_block = nullptr;
    u8* oldest_block = nullptr;
    // The end of the last block before the free space at the end of the ring (while newer blocks
    // are being placed at its start).
    u8* last_block_end = nullptr;
    bool was_full = false;

    bool Contains(const u8* code) const { return code >= begin && code < end; }
    size_t GetSize() const { return static_cast<size_t>(end - begin); }
    size_t GetFreeSpace() const { return static_cast<size_t>(oldest_block - next_block); }
    // Where there are BlockHeaders, one after the other.
    std::array<std::pair<u8*, u8*>, 2> GetUsedParts() const
    {
      u8* const last_end = oldest_block != end ? last_block_end : end;
      return {{{begin, next_block}, {oldest_block, last_end}}};
    }
    void Reset()
    {
      next_block = last_block_end = begin;
      oldest_block = end;
    }
  };
  // Calls function(BlockHeader*) for each header in the rings, which may erase its block.
  template <typename Function>
  void ForEachHeader(const Function& function) const
  {
    for (const CodeRing* const ring : {&m_usual_code, &m_hot_code})
    {
      for (const auto& [part_begin, part_end] : ring->GetUsedParts())
      {
        for (u8* begin = part_begin; begin != part_end; begin = GetHeader(begin)->next)
          function(GetHeader(begin));
      }
    }
  }
  bool MakeRoom(CodeRing* ring, size_t size);
  // Measures how long this thread compiles.
  class CompileScope
  {
  public:
    CompileScope();
    ~CompileScope();
    CompileScope(const CompileScope&) = delete;
    CompileScope& operator=(const CompileScope&) = delete;

  private:
    const Common::CTR::CpuProfile::Scope m_scope;
    const u64 m_start_time;
  };
  enum class Preparation
  {
    Done,
    NoRoom,
    Unreadable,  // there's no code at the address
  };
  CodeRing* BeginBlock(u32 address);
  bool CompileBlock(u32 address, CodeRing* ring, size_t room);
  void ReadGuestState();
  Preparation PrepareBlock(u32 address, CodeRing* ring, size_t room, bool is_in_background);
  void FinishBlock();

  // On another core.
  void StartWorker();
  bool CanCompileInBackground() const;
  bool StartJob(u32 address);
  void DoJob();
  void FinishJob();
  void WaitForJob();
  void CompleteJob();  // waits for the block that's being compiled, if there's one
  void DropJob();      // does so, too, but there will be no block
  void CompileAhead(u32 address);
  void CompileOrInterpret(u32 address);

  // The physical address of code that the block depends on.
  PowerPC::TranslateResult TranslateCode(u32 address) const
  {
    return m_is_in_background ? m_mmu.TranslateCodeWithBats(address) :
                                m_mmu.JitCache_TranslateAddress(address);
  }

  // Much of a game's code runs only a few times, above all while it's loading. Compiling a block
  // takes as long as some dozens of runs in the interpreter, so that's where the first runs go.
  // They also show where the branches lead: each block becomes the way that the program usually
  // goes from there.
  bool IsFirstRun(u32 address);
  void CountRunsAgain(u32 address);
  void ForgetRuns(u32 address, u32 length);
  void InterpretBlock();

  // A game spends most of its time in a few hundred blocks. Those are compiled a second time, with
  // more effort. The way that the program goes may have changed since the first runs, so the
  // interpreter runs it for a while the next times it gets there. Hot blocks have a ring of their
  // own, so that they're close to each other, and don't have to make room for code that runs only
  // once.
  bool IsHot(u32 address) const { return m_hot_blocks.contains(address); }
  bool IsNextBlockHot() const;
  void CountHotCandidate(u32 address);
  void MakeHot(u32 address);
  bool HasToWatch(u32 address);
  void WatchPath();

  // --- What happened last (JitArm11_LastSteps.cpp) ---

  // Whenever C++ code has done something about the program, it leaves a note, for the log of a game
  // that has crashed.
  enum class Step : u8
  {
    Run,        // generated code
    Interpret,  // the first runs of a block
    Watch,      // in the interpreter, too
    Compile,
    Revive,
  };
  struct LastStep
  {
    Step step;
    u32 from;        // where the program was
    u32 to;          // and where it is afterwards
    u32 lr;          // the program's
    u32 exceptions;  // how many there have been (see ExceptionHistory)
    const u8* exit;  // where generated code was left
  };
  void AddStep(Step step, u32 from);
  // The block that this code belongs to, or nullptr.
  const JitBlock* FindBlock(const u8* code) const;

  // --- Memory ---

  // Where a load or store goes, as far as the code is compiled for that.
  enum class Target : u8
  {
    MEM1,
    MEM2,
    GatherPipe,
    Anywhere,
  };
  // The parts of the RAM that the code reaches by adding a constant to the guest address.
  static constexpr u32 RAM_AREAS = 2;
  static constexpr bool IsRamArea(Target target) { return target <= Target::MEM2; }
  struct RamArea
  {
    u32 address = 0;  // the cached one, which programs use
    u32 size = 0;
    u32 host_offset = 0;  // (host address) - (guest address)
    bool usable = false;  // whether the data BATs map it there, except for the end of MEM2
    bool traps = false;   // whether accesses that go elsewhere raise data aborts, which get caught
    bool operator==(const RamArea&) const = default;
  };
  const RamArea& GetRamArea(Target target) const { return m_ram_areas[static_cast<u32>(target)]; }
  // MEM1 or MEM2 if the address is there, else Anywhere.
  Target FindRamArea(u32 address) const;
  // Where a load or store goes when its registers have these values.
  Target FindTarget(UGeckoInstruction inst, u32 ra_value, u32 rb_value) const;

  // In the table of host pages: there's no RAM. (A distance of 0 is a valid one.)
  static constexpr u32 NO_HOST_PAGE = 1;
  void RebuildHostPageTable();
  bool BatsChanged() const;
  // The host address for an effective address in RAM (by the data BATs), or 0.
  u32 HostAddress(u32 address) const
  {
    const u32 page = m_host_page_table[address >> PowerPC::BAT_INDEX_SHIFT];
    return page != NO_HOST_PAGE ? page + address : 0;
  }

  // --- Blocks that are used again (JitArm11_KeptBlocks.cpp) ---

  // What blocks are compiled for, apart from the program's code: they have to go when one of these
  // changes.
  struct Assumptions
  {
    std::array<RamArea, RAM_AREAS> ram_areas{};
    std::array<u32, 32> bats{};
    u32 hid4 = 0;
    u32 steady_guests = 0;
    bool is_data_cache_on = false;
    bool is_so_possible = false;
    bool is_clock_usual = false;
    bool operator==(const Assumptions&) const = default;
  };
  void UpdateAssumptions();
  // Takes all blocks out of use.
  void SetBlocksAside(bool is_code_running);
  void PrepareToKeep(JitBlock* block);
  bool CanBeKept(const JitBlock& block) const;
  bool KeepBlock(JitBlock* block);
  void EraseKeptBlocks();
  u32 EraseBlocks(const std::function<bool(const JitBlock&)>& is_wrong);
  static bool HasHook(const JitBlock& block);
  u64 GetCodeChecksum(const JitBlock& block) const;
  bool MayHaveKeptBlock(u32 address, bool is_first_run) const;
  bool CanRevive(const JitBlock& block) const;
  // Returns the entry of a block for the code at pc that can be used again, or nullptr.
  const u8* ReviveBlock();
  static std::array<u8*, 2> GetRedirectedCode(const JitBlock& block)
  {
    return {block.checked_entry, block.normalEntry};
  }
  static void RestoreEntries(JitBlock* block);

  // --- Compiled code on the SD card (JitArm11_CodeFile.cpp) ---

  struct CodeFileHeader;
  struct SavedReturn;
  struct CodeToSave;
  struct SavedBlock;
  CodeFileHeader MakeCodeFileHeader() const;
  static u32 GetFileChecksum(const CodeFileHeader& header, std::span<const u8> records,
                             std::span<const u8> code);
  void LoadCode();
  bool ReadCode(CodeFileHeader* header, std::vector<u8>* records);
  void PlaceCode(std::span<JitBlock* const> blocks, const u8* packed_end);
  void SaveCode();
  bool CollectCode(CodeToSave* result);
  static bool WriteCode(CodeToSave* data, const std::string& path);
  std::vector<JitBlock*> FindBlocksToSave() const;
  static u32 GetNumRanges(const JitBlock& block)
  {
    return static_cast<u32>(std::ranges::distance(block.physical_addresses));
  }

  // --- The profile (JitArm11_Profile.cpp) ---

  void CountSlice();
  void CountSliceEnd();
  void AssignSamples();
  std::string DescribeActivities();
  void LogFormatRepairs();
  using PhysicalRange = Common::FlatRangeSet<u32>::Range;
  std::vector<PhysicalRange> LogBusyBlocks();
  void LogPaths(std::vector<PhysicalRange> code);
  void LogCalls();
  void LogSystemCallHandler() const;
  void LogProfile();
  void LogGameState(bool is_frozen);

  void RememberInDispatchTable(u32 address, const u8* entry);
  void ForgetInDispatchTable(const JitBlock& block);
  void ClearDispatchTable();
  void FreeDispatchTable();

  // --- What AnalyzeBlock finds out (JitArm11_Analysis.cpp) ---

  static constexpr u16 NEVER = 0xFFFF;
  static constexpr s16 NO_CALL = -1;

  static void AddFlagEffects(UGeckoInstruction inst, const GekkoOPInfo* info, Effects* effects);
  static void AddFloatEffects(UGeckoInstruction inst, Effects* effects);

  struct OpInfo
  {
    Effects effects;
    LiveSet live_after;   // still needed when the block goes on after this instruction
    LiveSet live_exit;    // still needed at the target of this (branch) instruction
    LiveSet live_target;  // the same, before counting what the block itself says about a loop
    // Guest registers this instruction uses (0xFF: more than four), and when each is read next.
    u8 guest_count = 0;
    bool hooked = false;     // HLE replaces or watches this instruction
    bool can_leave = false;  // a branch or other instruction that may end the block
    bool always_leaves = false;
    bool loops = false;  // branches back to the start of the block
    std::array<u8, 4> guests{};
    std::array<u16, 4> next_read{};
    // The same for the FPRs, of which no instruction uses more.
    u8 fpr_count = 0;
    std::array<u8, 4> fprs{};
    std::array<std::array<u16, 2>, 4> fpr_next_read{};
    // A compare that's left to the branch testing it: how many instructions later that is.
    u8 compare_distance = 0;
    bool compare_again = false;  // the next instruction is another branch testing it
    // For an fcmpu or fcmpo that's left to the branch: a cror on the way there that adds this bit
    // of the CR field (0: less, 1: greater) to its EQ bit; -1: none.
    s8 compare_or = -1;
    // For a rlwinm that takes one bit of what a mfcr has read: that bit of the CR; -1: none.
    s8 cr_bit = -1;
    // Where a load or store goes.
    Target target = Target::Anywhere;
    bool loads_double = false;  // lfd: the value most likely isn't a single's
    // Loads and stores from here on through the same (possibly moving) base register. For an
    // indexed access, that's rA or rB, whichever has more of them.
    u16 base_uses = 0;
    bool goes_through_rb = false;
    u16 base_region = 0;
    bool base_again = false;  // not the first access of its region
    bool merged = false;      // done together with the instruction before
    // In a short skip: only runs if the branch before says so. And the guest registers it writes
    // whose old values are needed if it doesn't.
    bool conditional = false;
    u64 kept = 0;
    // The function it's in, if the block has followed the call: an index into m_followed_calls.
    s16 call = NO_CALL;
    // mtlr, and the lwz before it: the address that this function returns to comes back from the
    // stack.
    bool restores_return_address = false;
    // A load in a loop: how far from its address the data for a later round is, or 0.
    s16 prefetch = 0;
  };
  // For each guest register and half of an FPR, the index of the next instruction that reads it.
  struct NextReads
  {
    std::array<u16, GUEST_COUNT> guests;
    std::array<std::array<u16, 2>, 32> fprs;
    NextReads()
    {
      guests.fill(NEVER);
      fprs.fill({NEVER, NEVER});
    }
    bool operator==(const NextReads&) const = default;
  };
  void AnalyzeBlock(u32 next_pc);
  void AnalyzeCalls();
  OpInfo* FindReturnAddressLoad(u32 mtlr);
  void FindCompareBranch(u32 index);
  void FindCRBitRead(u32 index);
  bool IsReadAfter(u32 index, u32 guest) const;
  bool IsWayBackUsual(const PPCAnalyst::CodeOp& op) const;
  void FindUnusualWaysBack();
  void AnalyzeLoop(u32 next_pc);
  static u32 ExitAddress(const PPCAnalyst::CodeOp& op);
  void AnalyzeBases();
  using Steps = std::array<std::optional<s32>, 32>;  // see JitArm11_Prefetch.cpp
  static std::optional<s32> GetResultStep(UGeckoInstruction inst, const Effects& effects,
                                          const Steps& steps);
  void AnalyzePrefetches();
  // What the GPRs will have at some point of a block that's about to run for the first time, as far
  // as that's easy to tell. Only good for guesses.
  struct ValueHints
  {
    std::array<u32, 32> value;
    u32 known;  // bit mask
    bool IsKnown(u32 guest) const { return ((known >> guest) & 1) != 0; }
  };
  void UpdateHints(UGeckoInstruction inst, const Effects& effects, ValueHints* hints) const;
  Target GuessTarget(UGeckoInstruction inst, const ValueHints& hints) const;
  bool GuessLoadsDouble(UGeckoInstruction inst, const ValueHints& hints) const;
  LiveSet AnalyzeLiveness(const LiveSet& loop_live, const NextReads& loop_next_read,
                          NextReads* next_read);
  // A compare whose operands still have their values, but which hasn't been done yet.
  struct Compare
  {
    bool valid = false;
    bool is_signed = false;
    bool is_float = false;
    u8 field = 0;
    u8 a = 0;        // guest register, or FPR
    s8 b = -1;       // guest register, or -1: compare with imm; or FPR
    u8 half = 0;     // of FPRs
    s8 or_bit = -1;  // see OpInfo::compare_or
    u32 imm = 0;
  };
  // At most one for each CR field.
  using Compares = std::array<Compare, 8>;
  static bool DecodeCompare(UGeckoInstruction inst, Compare* compare);
  static bool MaySetSummaryOverflow(UGeckoInstruction inst);
  static LiveSet CompareOperands(const Compare& compare);

  // --- What's needed after the block (JitArm11_Returns.cpp) ---

  // Where the program may leave the block.
  struct BlockExit
  {
    u32 index;             // of the instruction; after the last one: their number
    u16 code_ahead;        // what comes next: an index into m_code_ahead
    LiveSet unused_loads;  // see GetLoads
  };
  // A piece of the code after that, up to the next branch.
  static constexpr u16 NO_CODE = 0xFFFF;
  struct CodeAhead
  {
    u32 address = 0xFFFFFFFF;  // not known
    PPCAnalyst::ReturnTracker returns{};
    bool is_waiting = false;
    bool is_read = false;
    std::array<u16, 2> next = {NO_CODE, NO_CODE};  // where it leads to: indices of m_code_ahead
    LiveSet undecided{};  // what the program may get here with, not read or overwritten yet
    LiveSet decided{};    // what this code reads or overwrites
    LiveSet live{};       // what's needed at its start
    LiveSet returned{};   // what it may return to an unknown caller, needed or not
  };
  u16 FindCodeAhead(u32 address, const PPCAnalyst::ReturnTracker& returns);
  u16 FindCodeAtExit(const PPCAnalyst::CodeOp& op, PPCAnalyst::ReturnTracker returns);
  void VisitCodeAhead(u16 index, const LiveSet& undecided);
  void ReadCodeAhead(u16 index, int* instructions_left);
  void LookAhead();
  LiveSet LiveAt(const BlockExit& exit) const;
  void CheckCalls();
  bool CheckCallsOf(const JitBlock& block);
  bool CheckCall(UGeckoInstruction inst, u32 address);
  void CheckInterpretedCall(u32 address);
  struct ReadsAfterCall
  {
    LiveSet known;
    LiveSet interrupted;  // what the program that was interrupted gets back
  };
  ReadsAfterCall FindReads(u32 address, LiveSet registers, int branches, bool has_jumped = false);
  LiveSet LiveAfterReturn(u32 address);
  struct SimpleFunction
  {
    LiveSet writes;
    std::vector<u32> returns;  // the addresses of its return instructions
  };
  std::optional<SimpleFunction> LookAtFunction(u32 address) const;
  u32 EraseBlocksThatLeaveOut(const LiveSet& registers, const SimpleFunction* function);

  // The registers for arguments, apart from those that are for results, too: r5-r10 and f2-f8.
  static constexpr LiveSet GetArguments() { return {0x000007E0, 0x000001FC000001FC}; }
  // What a function leaves undefined: r0, r5-r12, f0, f2-f13, CTR, LR, XER[CA], and all CR fields
  // but CR1 (not worth it: only set before calls) to CR4.
  static constexpr LiveSet GetUndefinedAfterReturn()
  {
    return {0x00001FE1 | LiveGuest(GUEST_CTR) | LiveGuest(GUEST_LR) | LIVE_CA | LiveCR(0) |
                LiveCR(5) | LiveCR(6) | LiveCR(7),
            0x00003FFD00003FFD};
  }
  // A short form of a set of these registers. Some of them share a bit.
  static constexpr u32 GetUndefinedMask(const LiveSet& registers)
  {
    const auto get_bit = [&](u64 guests, u32 bit) {
      return (registers.regs & guests) != 0 ? 1U << bit : 0;
    };
    // (r1 to r4 are none of them.)
    return (static_cast<u32>(registers.regs) & 0x1FE1) | get_bit(LiveGuest(GUEST_LR), 1) |
           get_bit(LiveGuest(GUEST_CTR), 2) | get_bit(LIVE_CA, 3) |
           get_bit(LiveCR(0) | LiveCR(5) | LiveCR(6) | LiveCR(7), 4) |
           (static_cast<u32>(registers.fprs | (registers.fprs >> 32)) & 0x3FFD) << 16;
  }

  // --- The register cache (JitArm11_RegCache.cpp) ---

  // Where the guest registers live: the first ones are the register cache, which C++ keeps. The
  // others belong to the base cache.
  static constexpr std::array<Reg, 8> HOME_REGS = {Arm11Gen::R6,  Arm11Gen::R7,  Arm11Gen::R8,
                                                   Arm11Gen::R9,  Arm11Gen::R10, Arm11Gen::R11,
                                                   Arm11Gen::R12, Arm11Gen::LR};
  static constexpr u32 CACHE_SIZE = 6;
  // What a VFP register has of an FPR. The first single is in the high half, which is where VLDR
  // puts it when it loads a pair in big-endian mode.
  enum class FPForm : u8
  {
    None,
    Double,     // D: ps0
    Single,     // high S: ps0
    Duplicate,  // high S: both ps0 and ps1, which are the same
    Pair,       // high S: ps0, low S: ps1
  };
  static constexpr bool IsSingleForm(FPForm form) { return form >= FPForm::Single; }
  static constexpr bool HasPS1(FPForm form) { return form >= FPForm::Duplicate; }
  // The S register for a half of an FPR.
  static constexpr u32 HalfReg(u32 dreg, u32 half) { return dreg * 2 + 1 - half; }
  // How PowerPCState has an FPR's ps0. (ps1 is always a single.)
  enum class FPFormat : u8
  {
    Single,
    Double,
    Unknown,  // that's only known when the code runs
  };

  // Where the values of the guest registers are at some point of the block. Code that leaves the
  // main path (far code) works with a copy of the state at the branch.
  struct RegState
  {
    // The current value is that of a home register (this is its index, or -1) plus an offset. So
    // copies, and what's only a bit further on, can share one.
    std::array<s8, GUEST_COUNT> host;
    std::array<u32, GUEST_COUNT> offset{};
    std::array<u32, GUEST_COUNT> value{};  // for constants
    u64 loaded = 0;                        // those that have a home register
    u64 constant = 0;                      // the value is known: value[guest]
    u64 dirty = 0;                         // PowerPCState doesn't have the current value yet
    // GPRs that are known to have an address in MEM1 or MEM2, and those with a multiple of 4.
    std::array<u32, RAM_AREAS> in_ram{};
    u32 aligned = 0;

    std::array<s8, 32> fpr_host;  // D register, or -1
    std::array<FPForm, 32> fpr_form{};
    u32 fpr_dirty = 0;  // PowerPCState doesn't have what the VFP register has yet
    // The formats that PowerPCState has the FPRs in, for those where that may have changed since
    // the block's entry. (Each bit is only in one of these.)
    u32 fpr_single = 0;
    u32 fpr_double = 0;
    u32 fpr_unknown = 0;

    // The gather pipe: the index of the base register that has its write pointer, or -1; whether
    // PowerPCState has an older one; and how many bytes were written since the last check.
    s8 pipe_base = -1;
    bool pipe_dirty = false;
    u16 pipe_unchecked = 0;

    s16 call = NO_CALL;  // see OpInfo

    RegState()
    {
      host.fill(-1);
      fpr_host.fill(-1);
    }
  };
  // A branch out of the main path, with the register state there.
  struct SlowBranch
  {
    FixupBranch branch;
    RegState regs;
  };
  SlowBranch BranchToSlow(Arm11Gen::Cond cond) { return {B(cond), m_regs}; }
  void InitRegCache();
  void BeginOp(u32 index);
  u16 NextRead(u32 guest) const { return m_next_read.guests[guest]; }
  // Whether anything reads one of these from the current instruction on, before it's overwritten.
  bool IsNeeded(const LiveSet& set) const
  {
    const LiveSet needed = m_info->effects.in | m_info->live_after | m_info->live_exit;
    return !(needed & set).IsEmpty();
  }
  // How far away the next read of the guest register is, if that's what NextRead says. In a loop,
  // what comes after the usual end of a round is further away than the next round.
  u16 GetDistance(u32 guest, u16 next_read) const;
  // How little a home register would be missed: more than any distance if it's free.
  u32 GetHomeRank(u32 index) const;
  bool IsLastUse(u32 index, u32 result) const;
  bool CanChangeHome(u32 index) const;
  // The index of a home register for the guest register, which doesn't have it yet, or -1. For the
  // result of an instruction, that may be one of its operands' registers.
  int AllocateHome(u32 guest) { return AllocateHome(guest, NextRead(guest)); }
  int AllocateHome(u32 guest, u16 next_use, bool is_result = false, bool is_address = false);
  void AttachGuest(u32 guest, u32 index, u32 offset);  // the value is there now
  void DetachGuest(u32 guest);
  void DetachGuests(u64 guests);
  void EvictGuests(u32 index);  // all that this home register has go back to PowerPCState
  // Loads two GPRs at once, if both are read soon and there's room. The registers of r6-r11 that
  // LDRD and STRD take together are for GPRs that are next to each other, where possible.
  bool LoadGuestPair(u32 guest);
  void LockCacheRegs() { m_cache_locked = (1U << HOME_REGS.size()) - 1; }  // no more allocations
  bool IsConstant(u32 guest) const { return (m_regs.constant & LiveGuest(guest)) != 0; }
  u32 ConstantValue(u32 guest) const { return m_regs.value[guest]; }
  // The guest register's value as an operand: an immediate if it's a suitable constant.
  Arm11Gen::Operand2 ReadOperand(u32 guest, Reg scratch);
  Reg ReadGuest(u32 guest, Reg scratch);      // a register holding the guest register
  Reg ReadGuestOnce(u32 guest, Reg scratch);  // doesn't take a cache register for it
  // Gets the value itself, without an offset, into a register of the cache. Returns false if it
  // isn't worth one, or there's none, and has done nothing then.
  bool CacheGuest(u32 guest);
  // For far code: from the given state, which stays as it is.
  Reg ReadStateGuest(const RegState& regs, u32 guest, Reg scratch);
  // The home register that has the value but for the offset. If it's in none, it's loaded: into the
  // scratch register if it isn't worth one.
  struct LazyValue
  {
    Reg reg;
    u32 offset;
  };
  LazyValue ReadLazyGuest(u32 guest, Reg scratch);
  // Whether a guest register may be this far from its home register's value.
  bool IsLazyOffset(u32 offset) const;
  // Adds to a home register. What it has stays the same.
  void MoveHome(u32 index, u32 amount);
  void OnHomeMoved(u32 index, u32 amount);
  // dest = source + offset, most of the time without any code.
  void CopyGuest(u32 dest, u32 source, u32 offset = 0, bool keep_base = false);
  // Where to compute a new value of the guest register, and what to do once it's there. A slow
  // path must be branched to before the first FinishGuest of an instruction.
  Reg DestGuest(u32 guest, Reg scratch);
  void PrepareDest(u32 guest, bool is_address = false);
  void FinishGuest(u32 guest, Reg reg, bool keep_base = false);
  void FinishGuestInState(u32 guest);  // PowerPCState has the new value already
  void FinishConstant(u32 guest, u32 value, bool keep_base = false);
  static void SetConstant(RegState* regs, u32 guest, u32 value);
  void MarkWritten(u32 guest);
  // Writes the changed values among these to PowerPCState. Uses R3.
  void EmitStores(const RegState& regs, const LiveSet& live);
  void EmitGuestStores(const RegState& regs, u64 guests);
  void EmitReload(const RegState& regs, const RegState& before, u64 changed);
  void FlushRegs(const LiveSet& set = LIVE_ALL);  // write back changed values; they stay cached
  void FlushGuests(u64 guests);
  void ForgetRegs(const LiveSet& set);  // PowerPCState's values may have changed

  // What's known about an address in a guest register.
  struct Facts
  {
    Target area = Target::Anywhere;  // MEM1 or MEM2: it's there
    bool aligned = false;            // it's a multiple of 4
  };
  Facts GetFacts(u32 guest) const;
  void SetFacts(u32 guest, const Facts& facts);
  // The same for the value plus an offset. Programs don't go from the RAM to somewhere else that
  // way.
  static Facts MoveFacts(const Facts& facts, u32 offset);

  // Registers that programs point at MEM1 for good: r1, r2 and r13.
  static constexpr std::array<u8, 3> STEADY_GUESTS = {1, 2, 13};
  static constexpr u64 STEADY_GUEST_MASK = (u64{1} << 1) | (u64{1} << 2) | (u64{1} << 13);
  static constexpr int SteadyIndex(u32 guest)
  {
    return guest == 13 ? 2 : guest == 1 || guest == 2 ? static_cast<int>(guest) - 1 : -1;
  }
  bool IsSteady(u32 guest) const;
  // Where the JIT's context has the host address of what's this far from what r2 or r13 points at
  // (while that's steady), if it does. The offset includes the one of MEM1's host addresses.
  std::optional<s32> FindGlobals(u32 guest, u32 offset) const;
  // Which of these host addresses is best for the current instruction and the next ones that go
  // through the guest register: how far that is from what it points at.
  s32 ChooseGlobals(u32 guest) const;
  // After instructions that change them. If one doesn't point there anymore, the block is left at
  // resume_pc.
  void EmitSteadyGuestUpdates(u32 resume_pc, u32 cycles);
  void UpdateSteadyGuests();

  // --- The FPR cache (JitArm11_FPRCache.cpp) ---

  static constexpr u32 FPR_CACHE_FIRST = 3;
  static constexpr u32 FIRST_KEPT_FPR = 8;  // calls keep d8-d15
  static constexpr u32 FPR_CACHE_LAST = 14;
  static constexpr u32 ONE_REG = 30;  // s30 = 1.0f

  void InitFPRCache();
  void FindSingleOperands();
  FPForm GetForm(u32 fpr) const { return m_regs.fpr_form[fpr]; }
  bool IsFPRDirty(u32 fpr) const { return ((m_regs.fpr_dirty >> fpr) & 1) != 0; }
  u16 NextFPRRead(u32 fpr) const
  {
    return std::min(m_next_read.fprs[fpr][0], m_next_read.fprs[fpr][1]);
  }
  static constexpr u64 LiveHalf(u32 fpr, u32 half) { return LivePS0(fpr) << (half * 32); }
  static constexpr u64 HalvesOf(FPForm form, u32 fpr)
  {
    return HasPS1(form) ? LivePS(fpr) : LivePS0(fpr);
  }
  // Whether anything reads these after the current instruction.
  bool IsFPRLive(u64 halves) const
  {
    return ((m_info->live_after.fprs | m_info->live_exit.fprs) & halves) != 0;
  }
  // Whether the instruction has to work with ps0 as a double, because it is or may be one.
  bool IsDoubleOperand(u32 fpr);
  u32 AllocateFPReg(u32 fpr);
  void ReleaseFPR(u32 fpr);
  void SetFPReg(u32 fpr, u32 dreg, FPForm form);  // the D register has the FPR's value now
  void LockFPReg(u32 dreg)
  {
    m_fpr_cache_locked |= 1U << dreg;
    m_fpr_last_use[dreg] = m_op_index;
  }
  void LockFPR(u32 fpr) { LockFPReg(m_regs.fpr_host[fpr]); }
  // Each of these gets a value into a VFP register, in a form that has it as a single (LoadSingle),
  // that has both halves (LoadPair), or in any form (LoadDouble), unless it's there already. Uses
  // R2, R3 and the scratch VFP registers.
  void LoadSingle(u32 fpr);
  void LoadPair(u32 fpr);
  void LoadDouble(u32 fpr);
  // Then these name the register: S for a half of a single form, D for ps0 as a double, which may
  // first have to be converted into the scratch register.
  u32 SingleReg(u32 fpr, u32 half = 0) const
  {
    return HalfReg(static_cast<u32>(m_regs.fpr_host[fpr]), GetForm(fpr) == FPForm::Pair ? half : 0);
  }
  u32 DoubleReg(u32 fpr, u32 scratch);
  // D[dreg] = a half of the FPR as a double, whatever it is, from PowerPCState. Changes the flags.
  void EmitLoadAnyAsDouble(const RegState& regs, u32 fpr, u32 half, u32 dreg);
  // For far code: a D register with a half of the FPR as a double, which may be the scratch one.
  u32 EmitReadStateFPR(const RegState& regs, u32 fpr, u32 half, u32 scratch);
  // Before an instruction that only writes ps0: ps1 goes to PowerPCState.
  void KeepPS1(u32 fpr);
  // The register for a new value of the FPR. The current value may be in it.
  u32 DestFPR(u32 fpr);
  // The same, but not a register that has one of these singles.
  u32 DestFPRExcept(u32 fpr, std::initializer_list<u32> sregs);
  // A register for a new value of dest that has source's ps0 (both halves if pair) already. It
  // isn't one that has these singles.
  u32 DestFPRWithCopy(u32 dest, u32 source, bool pair, std::initializer_list<u32> sregs);
  void FinishFPR(u32 fpr, u32 dreg, FPForm form);
  // The same for a loaded double that nothing in the block reads: D[dreg]. PowerPCState gets it as
  // a single if it has one's value. Uses R0-R3, d1 and d2, and changes the flags.
  void FinishLoadedDouble(u32 fpr, u32 dreg);
  void FlushFPRs(u64 halves);
  void ForgetFPRs(u64 halves);
  void ForgetUnusedFPRs();

  // --- The formats of the FPRs ---

  // Bit masks of FPRs whose ps0 PowerPCState has in another format from now on.
  struct FormatChanges
  {
    u32 to_single = 0;
    u32 to_double = 0;
  };
  // The format of ps0 in PowerPCState. If that's the one from the block's entry, UseFormat makes
  // sure that the entry checks it, while PeekFormat says "unknown" if it doesn't do so already.
  FPFormat UseFormat(const RegState& regs, u32 fpr);
  FPFormat PeekFormat(const RegState& regs, u32 fpr) const;
  // PowerPCState is to have ps0 in this format: adds that to the changes if it isn't so already.
  void AddFormatChange(const RegState& regs, u32 fpr, FPFormat format, FormatChanges* changes);
  void EmitFormatChanges(const FormatChanges& changes);  // uses R3
  static void ApplyFormatChanges(RegState* regs, const FormatChanges& changes);
  void ForgetFormats(u32 fprs);
  // Writes what the VFP register has of the FPR to PowerPCState, but only these halves.
  void EmitFPRStore(const RegState& regs, u32 fpr, u64 halves, FormatChanges* changes);
  void EmitFPRStores(const RegState& regs, u64 halves);
  // The code between the block's start and its main path has room for the entry for calls and the
  // check. It's written once all other code exists.
  void ReserveEntry();
  void EmitEntry(JitBlock* b);
  // After the interpreter has written these FPRs, whose format isn't known then: if it's much
  // better for what comes next to have a single, the block is left at resume_pc if it's a double.
  void EmitSingleGuard(u32 fprs, u32 resume_pc, u32 cycles);
  void EmitTestAny(Reg reg, u32 mask);
  // For linking: the formats of the FPRs after such an exit, which comes next in the link data.
  void NoteExitFormats(const RegState& regs, u64 halves, JitBlock::LinkData* link);

  // What to save around a call: registers it doesn't keep, but the code after it needs.
  struct KeptRegs
  {
    bool bases = false;
    u8 first_fpr = 0;  // D registers
    u8 fpr_count = 0;
    // The gather pipe's write pointer, as in RegState. C++ may need it, and move it.
    s8 pipe_base = -1;
    bool pipe_dirty = false;
  };
  KeptRegs GetKeptRegs() const;

  // --- The base cache ---

  struct HostBase
  {
    s8 guest = -1;
    bool pinned = false;             // kept for the whole loop
    Target area = Target::Anywhere;  // where it's right; an access through it finds out if it is
    u32 offset = 0;                  // the guest register's host address is so much further on
  };
  // In place of a guest register: the base register has the gather pipe's write pointer.
  static constexpr s8 GATHER_PIPE_BASE = GUEST_COUNT;
  static constexpr std::array<Reg, 2> BASE_REGS = {HOME_REGS[CACHE_SIZE],
                                                   HOME_REGS[CACHE_SIZE + 1]};
  static constexpr u32 BASE_REG_MASK = (1U << 12) | (1U << 14);
  static bool IsBaseAccess(UGeckoInstruction inst);     // rA plus a constant
  static bool IsIndexedAccess(UGeckoInstruction inst);  // (rA|0) + rB
  static bool IsBaseStore(UGeckoInstruction inst);
  static bool ReadsBaseValue(UGeckoInstruction inst);
  static bool ReadsOnlyAddress(UGeckoInstruction inst);
  static bool IsIndexedUpdate(UGeckoInstruction inst);
  static bool IsIndexedIntegerStore(UGeckoInstruction inst);
  static bool IsCopyOrSum(UGeckoInstruction inst);
  static bool IsBaseUpdate(UGeckoInstruction inst, u32 guest);
  static s32 BaseUpdateOffset(UGeckoInstruction inst);
  // Whether a load or store is much better, or only possible, with an address that's a multiple of
  // 4: those of floating point values, which the VFP can do itself then, and of many registers.
  bool NeedsAlignment(UGeckoInstruction inst) const;
  bool NeedsOnlyAddress(u32 index, u32 guest) const;
  int FindBase(u32 guest) const;
  u16 NextBaseUse(u32 guest) const { return NextBaseUse(LiveGuest(guest)); }
  u16 NextBaseUse(u64 guests) const;  // the first one of any of these
  u16 NextGatherPipeUse() const;
  u16 NextUseOfBaseReg(u32 index, bool only_addresses) const;
  // What the block needs what the guest register has after the instruction at index for: only for
  // the addresses of loads and stores, or for something else.
  enum class Need : u8
  {
    Nothing,
    Address,
    Value,
  };
  Need FindNeed(u32 guest, u32 index, u32 depth = 1) const;
  bool IsNeededAtEnd(u32 guest) const;
  bool IsBaseRegFree(u32 index) const
  {
    return m_bases[index].guest < 0 && m_guests_in[CACHE_SIZE + index] == 0;
  }
  int AllocateBase(u32 guest);
  void ReleaseBase(u32 index);
  // A home register that has a guest register's host address, but for an offset.
  struct HostPlace
  {
    Reg reg = Arm11Gen::R1;
    u32 offset = 0;
    int home = -1;  // the home register's index
  };
  // Not only the base cache may have it: a value that's the host address but for an offset is as
  // good.
  static constexpr u32 MAX_PLACE_OFFSET = 0xFFF;
  static bool IsPlaceOffset(u32 offset)
  {
    return offset + MAX_PLACE_OFFSET <= 2 * MAX_PLACE_OFFSET;
  }
  static bool IsHostForm(u32 offset) { return !IsPlaceOffset(offset); }  // of a value
  std::optional<HostPlace> FindPlace(u32 guest, Target area) const;
  // For the current instruction, which goes through the guest register: gets the host address into
  // a home register, if it's worth one.
  std::optional<HostPlace> TakePlace(u32 guest, Target area);
  // Goes on only if the address is in that part of the RAM and (if aligned) a multiple of 4, by
  // leaving the block otherwise. access_pc: the access this is for. Changes R1.
  void EmitRamCheck(Reg address, Target area, bool aligned, u32 access_pc);
  // host = the host address, right after such a check or without one.
  void EmitCheckedHostAddress(Reg host, Reg address, Target area);
  void EmitHostAddress(Reg host, Reg address, Target area);
  // host = the host address for the guest register's value, but for the returned offset. Changes
  // R0.
  u32 EmitBaseLookup(Reg host, u32 guest, Target area);
  // Makes sure of what isn't known yet about a guest register, if accesses can't find that out.
  void EmitFactsCheck(u32 guest, Target area, bool aligned, u32 access_pc);
  // Goes on only if the guest register makes the access go to the gather pipe, as it did before:
  // its value is known then.
  void EmitGatherPipeGuard(UGeckoInstruction inst, u32 access_pc);
  void ForgetBase(u32 guest);  // before it gets another value
  // These two come before the call or whatever else is the reason for them.
  void ForgetUnusedBases();
  void ForgetBases();
  // Whether r12 or lr, which calls don't keep, have something (the pipe's write pointer aside).
  bool HaveBases(bool except_pipe) const;

  // --- Speculation ---

  // Where the program goes on if the block has to be left at this point, because something it was
  // compiled for turned out not to be so.
  struct ResumePoint
  {
    u32 pc = 0;
    u32 cycles = 0;  // until then
  };
  // pc: the instruction that needs to be compiled differently.
  void AddSpeculationExit(const SlowBranch& failed, Speculation speculation, u32 pc);
  void EmitSpeculationExit(const RegState& regs, const Compares& compares, Speculation speculation,
                           u32 pc, const ResumePoint& resume);

  // --- Access exits (JitArm11_AccessExits.cpp) ---

  // Whether data aborts lead to the exits, with all registers as they were. Runs some generated
  // code to find out.
  bool TestAccessExits();
  bool RunAccessExitTest();
  // Whether LDRD and STRD take addresses that are only a multiple of 4.
  bool RunPairTest();
  // Whether the other addresses that programs use don't lead to any memory of the app's, at the
  // distance of this part of the RAM.
  bool HasOnlyItsOwnMemory(Target target, const RamArea& area) const;
  // Whether an access that was meant for this part of the RAM, but goes elsewhere, can be left to
  // its access exit.
  bool CanTrap(Target target) const
  {
    return m_may_trap && IsRamArea(target) && GetRamArea(target).traps;
  }
  // The next instruction in the main path is a load or store that may turn out to go somewhere
  // else. If it raises a data abort, the block is left there, like with AddSpeculationExit.
  void AddAccessExit();
  void EmitAccessExitTable(const u8* entry);  // after the far code, which has the exits
  // How much code a block may have for its table to work.
  static constexpr size_t MAX_ROOM_WITH_ACCESS_EXITS = 0x40000;
  // Called when there was a data abort: returns the exit, or nullptr if the instruction has none.
  static const u8* FindAccessExit(void* jit, const u8* abort_pc);
  // While one of these exists, the current thread's data aborts lead to the access exits.
  class AbortCatcher
  {
  public:
    explicit AbortCatcher(JitArm11& jit);
    ~AbortCatcher();
    AbortCatcher(const AbortCatcher&) = delete;
    AbortCatcher& operator=(const AbortCatcher&) = delete;

  private:
    const bool m_active;
  };

  // --- Loops (JitArm11_Loops.cpp) ---

  // Which of the GPRs that come into a loop's rounds are only needed for the addresses of loads
  // and stores (a bit mask), and in which part of the RAM those are.
  struct LoopNeeds
  {
    u32 pointers = 0;
    std::array<Target, 32> areas{};
  };
  LoopNeeds FindLoopNeeds() const;
  void EmitLoopEntry();
  void EmitLoopEntryFPRs();
  bool CompileCacheLoop();
  static u32 RunCacheLoop(JitArm11* jit, u32 guest, u32 cycles, bool is_dcbf);
  void FlushLines(u32 address, u32 count);
  void EmitLoopBack(u32 cycles, const LiveSet& live);
  void EmitLoopBackMoves();
  bool CanLoopBackFPRs(const LiveSet& live);
  void EmitLoopBackFPRs(const LiveSet& live);

  // --- Loops that have code of their own (JitArm11_KnownLoops.cpp) ---

  std::optional<u32> GetLinkedBase(UGeckoInstruction before, UGeckoInstruction inst) const;
  std::optional<u32> GetLoopChecksum(u32 address, u32 num_instructions) const;
  bool LoadsConstant(u32 address, double value) const;
  std::optional<u32> FindKnownLoop(u32 address, UGeckoInstruction first) const;
  void LookForKnownLoops();
  void CompileKnownLoop();
  static const LoopJobs::Job* PrepareKnownLoop(JitArm11* jit, u32 index);

  // --- Block exits (JitArm11.cpp) ---

  // Block linking. A linkable exit is a NOP until its destination block exists, then
  // "BGT destination" (taken while the timing slice lasts); after it comes the way through the
  // dispatcher.
  void EmitExitStores(const RegState& regs, const LiveSet& live);  // comes first; keeps R0
  void EmitExit(const RegState& regs, u32 destination, u32 cycles, const LiveSet& live);
  void EmitIdleExit(const RegState& regs, u32 destination, u32 cycles);
  void EmitIndirectExit(const RegState& regs, u32 cycles);  // to the address in R0
  // Calls and returns of functions.
  void EmitCallExit(const RegState& regs, u32 destination, u32 return_address, u32 cycles,
                    const LiveSet& live);
  void EmitIndirectCallExit(const RegState& regs, u32 return_address, u32 cycles);  // to R0
  void EmitReturnExit(const RegState& regs, u32 cycles, const LiveSet& live);       // to LR
  void EmitReturnAddress(const RegState& regs, u32 return_address, const LiveSet& live, Reg reg);
  void EmitReturnPoint(u32 return_address);
  void EmitEntriesForCalls(const RegState& regs);  // comes after the stores; keeps R0 and R1
  u32 GetReturnTagBits(bool is_call) const;
  void EmitNpcExit(const RegState& regs, u32 cycles);  // to PowerPCState's npc
  void EmitExceptionExit(const RegState& regs, u32 pc, u32 cycles);
  // To resume_pc, by way of C++ (blocks may have been erased).
  void EmitSlowExit(const RegState& regs, u32 resume_pc, u32 cycles);
  void EmitSubtractCycles(u32 cycles);
  void EmitJumpWithAddress(u32 address, const u8* target);  // R0 = address, B target
  void EmitDispatch(u32 address);
  void LinkExit(const JitBlock::LinkData& source, const JitBlock* dest);
  void DestroyBlockEntry(const JitBlock& block);
  void PatchBranch(u8* location, u32 opcode, const void* target);
  // Makes new code and patched exits visible to instruction fetch.
  void FlushCode(const u8* begin, const u8* end);

  // Calls from generated code into C++, which wants the CPU in little-endian mode. Anything that
  // may look at the time, or change how long the slice lasts, needs the downcount.
  void EmitCall(const void* function);
  void EmitTimedCall(const void* function);
  // Tells the MMU which instruction it works for: where that may turn out to be a wrong address.
  // Uses R12.
  void EmitPCForMessages(u32 pc);
  bool IsFPUOn() const;
  void EmitFPUUnavailable(u32 pc, u32 cycles);  // ends the block
  void WriteCheckBreakpoint(u32 address);
  void WriteHLECall(u32 address, u32 hook_index);
  bool HandleFunctionHooking(u32 address);
  bool DependOnFunction(u32 function);
  void EmitDrawCallCheck(u32 function, u32 return_address, u32 cycles);
  void EmitFunctionCheck(u32 function, u32 cycles);
  void FallBackToInterpreter(const PPCAnalyst::CodeOp& op, bool check_exceptions);
  void EmitInterpreterCall(UGeckoInstruction inst, const GekkoOPInfo* info);
  void EmitSummaryOverflowCall();
  void StorePC(u32 pc, u32 npc);

  // Code placed after the block's main code (slow paths), reached by a branch.
  void AddFarCode(const Arm11Gen::FixupBranch& branch, std::function<void()> emit);
  void EmitFarCode();
  // Once all code that branches into the main path exists.
  void ScheduleMainPath(const JitBlock& b);

  // The slow path runs the whole instruction again in the interpreter, then goes on after it.
  void AddInterpreterFallback(const SlowBranch& slow, UGeckoInstruction inst);
  void BeginCall(const KeptRegs& kept);
  void EndCall(const KeptRegs& kept);
  // The place in the main path where far code comes back to: no peephole optimization across it.
  const u8* MarkReturnPoint() { return m_return_point = GetCodePtr(); }

  // Native instructions. Each returns false to fall back to the interpreter, and must not have
  // changed any state then.
  bool CompileNative(const PPCAnalyst::CodeOp& op);
  // The instructions in short skips become conditional ARM instructions, instead of being branched
  // over.
  static bool CanRunConditionally(UGeckoInstruction inst);
  void CompileConditional(const PPCAnalyst::CodeOp& op);
  bool IsConditional() const { return GetCondition() != Arm11Gen::CC_AL; }
  bool CompileInteger(UGeckoInstruction inst);
  bool CompileAdd(UGeckoInstruction inst);
  void FinishSum(u32 rd, bool is_address, const LazyValue& a, const Arm11Gen::Operand2& b,
                 u32 b_offset);
  bool CompileShiftedOperand(UGeckoInstruction inst);
  bool CompileRotate(UGeckoInstruction inst);
  bool FoldInteger(UGeckoInstruction inst);  // when the result is known
  bool CompileCompare(UGeckoInstruction inst);
  bool CompileLoadStore(UGeckoInstruction inst);
  bool CompileLoadStorePair(UGeckoInstruction inst);      // two lwz, two stw
  bool CompileLoadStoreMultiple(UGeckoInstruction inst);  // lmw, stmw
  bool CompileDcbz(UGeckoInstruction inst);
  void EmitFindLine(UGeckoInstruction inst);
  void EmitMemoryChange();
  bool CompileDcbst(UGeckoInstruction inst);  // and dcbi
  bool CompileDcbf(UGeckoInstruction inst);
  bool CompileBranch(UGeckoInstruction inst);
  bool CompileConditionLogic(UGeckoInstruction inst);  // crand and friends, mcrf
  bool CompileFloatLoadStore(UGeckoInstruction inst);
  bool CompileFloat(UGeckoInstruction inst);            // opcodes 59 and 63
  bool CompilePaired(UGeckoInstruction inst);           // opcode 4 arithmetic and moves
  bool CompilePairedLoadStore(UGeckoInstruction inst);  // psq_l, psq_st and their forms

  bool CompileShiftRightAlgebraic(UGeckoInstruction inst);
  bool CompileDivideByPowerOf2(UGeckoInstruction inst);

  // --- System instructions (JitArm11_System.cpp) ---

  bool IsSupervisorMode() const;
  bool CanPassInterruptSwitches() const;
  bool CompileSystemRegister(UGeckoInstruction inst);  // mfspr, mtspr, mftb
  bool CompileReadXER(UGeckoInstruction inst);
  bool CompileWriteXER(UGeckoInstruction inst);
  bool CompileWriteHID0(UGeckoInstruction inst);
  void EmitLoadSPR(Reg dest, u32 spr);
  bool CompileMfmsr(UGeckoInstruction inst);
  bool CompileMtmsr(UGeckoInstruction inst);
  void EmitInterruptSwitch(UGeckoInstruction inst);
  bool CompileRfi();
  void GenerateReturnFromException();
  bool HasUsualSystemCallHandler() const;
  Effects GetSystemCallEffects(bool is_passed);
  bool CompileSystemCall();
  void InitTimeBase();
  void SetTimeBase();
  void UpdateTimeBase();
  void EmitReadTimeBase();
  bool CompileReadTimeBase(UGeckoInstruction inst);
  void GenerateReadCR();
  bool CompileMfcr(UGeckoInstruction inst);
  bool CompileMtcrf(UGeckoInstruction inst);
  bool CompileReadCRBit(UGeckoInstruction inst);
  // Where the block goes on after the interpreter has done what the code can't.
  enum class AfterInterpreter
  {
    Recheck,   // at the next instruction, by way of C++
    SetsSO,    // the same, and XER[SO] is set now
    Dispatch,  // at npc
  };
  void AddInterpreterExit(const SlowBranch& slow, AfterInterpreter after);

  // Integer helpers.
  void FinishResult(u32 guest, Reg reg, bool rc);  // FinishGuest, and CR0 for the Rc forms
  void FinishRecordForm(u32 guest, Reg reg);
  bool NeedsCarry() const { return (m_info->live_after.regs & LIVE_CA) != 0; }
  void LoadCarry(Reg scratch);   // host C flag = XER[CA]
  void StoreCarry(Reg scratch);  // XER[CA] = host C flag, if anything reads it
  bool MoveBaseWithGuest(u32 rd, u32 ra, u32 value);
  enum class Product
  {
    Low,
    SignedHigh,
    UnsignedHigh,
  };
  void EmitProduct(Product product, Reg d, Reg a, Reg b);
  void EmitMultiply(Reg d, Reg a, u32 value);
  void EmitRotateAndMask(Reg d, Reg s, u32 shift, u32 mask);

  // Condition register helpers.
  // Stores CR[field] from the flags of a compare; low is 0 if it came out equal. Keeps the flags.
  void EmitCRField(u32 field, bool is_signed, Reg low);
  void EmitCRFromResult(Reg value);  // CR0 from a result, without the flags
  Arm11Gen::Cond EmitTestCRBit(u32 bit);
  void EmitReadCRBit(u32 bit, Reg dest);
  void EmitWriteCRBit(u32 bit, Reg value, int known);
  void EmitTakenBranch(const PPCAnalyst::CodeOp& op, u32 cycles);
  void EmitBranchToRegister(RegState* regs, u32 guest, bool link, u32 pc, u32 cycles,
                            const LiveSet& live);

  // Does the compare and returns the register that is 0 if it came out equal; it's only right if
  // needs_low. Uses R0-R2.
  Reg EmitCompareFlags(const Compare& compare, bool needs_low);
  void EmitFloatCompareFlags(const Compare& compare);
  void EmitCompareField(const Compare& compare, Reg low);  // stores the CR field from the flags
  void EmitFloatCRField(const Compare& compare);
  bool SetFlagsWithLastResult(u32 guest);
  // In far code that leaves the block: the CR fields of the compares still to be done.
  void EmitPendingCompares(const Compares& compares, const RegState& regs);

  // Memory access helpers.
  struct Address
  {
    enum class Kind
    {
      Base,      // the host address reg + offset
      Constant,  // the guest address value
      General,   // the guest address reg + offset
    };
    Kind kind = Kind::General;
    Reg reg = Arm11Gen::R0;
    s32 offset = 0;
    s32 step = 0;          // what an update form adds to rA
    int home = -1;         // Base: the index of the home register that reg is, or -1
    u32 home_offset = 0;   // Base: the part of the offset that comes from there
    bool moves = false;    // Base: it's best if the access moves that register, by its offset ...
    s32 moves_after = 0;   // ... or by this much after an access without one
    bool aligned = false;  // Base: the address is a multiple of 4 ...
    bool trap = false;     // ... or in RAM only if the access raises no data abort
    bool indexed = false;  // Base: the host address is reg + index + offset
    Reg index = Arm11Gen::R0;
    u32 value = 0;
  };
  // The part of the RAM where the current instruction's access through the guest register goes, as
  // far as that's known or worth assuming, else Anywhere.
  Target GetAccessArea(u32 guest);
  // may_trap: the instruction does nothing before the first access, which raises a data abort if it
  // needs an aligned address and hasn't one. (Checks that were left to it aren't repeated.)
  Address GetAddress(u32 ra, s32 offset, bool update, bool may_trap = true);
  // rA gets the address, for the update forms with a constant offset. This comes after the access,
  // except where rA has it already: if it isn't known where that goes.
  void FinishUpdate(u32 ra, const Address& address);
  bool IsUpdatedFirst(u32 ra) { return !IsConstant(ra) && !IsRamArea(GetAccessArea(ra)); }
  Address GetIndexedAddress(u32 ra, u32 rb, bool update);
  Address GetTrappingIndexedAddress(u32 ra, u32 rb);
  Address GetGuestAddress(u32 ra, u32 rb);  // (rA|0) + rB, and never as a host address
  // Whether each round of the current loop begins with the guest register's host address there.
  bool IsLoopHome(u32 guest, int home) const;
  s32 GetDistanceToNextRound(u32 guest, int home) const;
  // Comes right before the first instruction that accesses the RAM.
  void BeginAccess(const Address& address)
  {
    if (address.trap)
      AddAccessExit();
  }
  bool CanUseFastMemory() const;
  bool CanUseRealAddresses() const;
  // For a known address of a load or store: its host address, or 0 if it isn't in RAM.
  u32 GetKnownHostAddress(u32 address) const;
  // Whether the block cache's bit set of lines with blocks can be used with the game's addresses.
  bool CanCheckForBlocks() const;
  Arm11Gen::Indexing PrepareBaseAccess(const Address& address, u32 size, Reg* base, s32* offset);
  // Brings an offset that got too big, but wouldn't be without the home register's, into range.
  void LimitPlaceOffset(const Address& address, s32 limit, s32* offset);
  Reg FoldOffset(Reg base, s32* offset, s32 limit, Reg scratch);
  Reg EmitPageLookup(Reg reg, s32 offset);
  Arm11Gen::FixupBranch EmitBranchIfNotRam(Reg guest_address);
  void EmitPrefetch(Reg base, s32 offset);

  // Loads leave the value in dest. byte_reverse is for lwbrx and lhbrx.
  void EmitLoad(const Address& address, u32 size, bool sign_extend, bool byte_reverse, Reg dest);
  void EmitReadCall(u32 size, bool sign_extend, bool byte_reverse, Reg dest, const KeptRegs& kept,
                    std::optional<u32> pc = {});

  struct StoreValue
  {
    Reg reg = Arm11Gen::R2;
    bool byte_reverse = false;  // the instruction stores the bytes in reverse: stwbrx, sthbrx
    bool is_known = false;
    u32 known = 0;  // what to store, in the low bits of this
  };
  StoreValue ReadStoreValue(u32 guest, u32 size, bool byte_reverse);
  Reg EmitStoreOperand(const StoreValue& value, u32 size);
  void EmitStore(const Address& address, u32 size, const StoreValue& value);
  void EmitWriteCall(const StoreValue& value, u32 size, const KeptRegs& kept,
                     std::optional<u32> pc = {});

  // For an lwz or stw: the index of a later one that may just as well be done now, and does the
  // same for the guest register and the word next to this one's. -1 if there's none.
  int FindPair(UGeckoInstruction inst) const;

  // The effective address that all programs use for the write gather pipe.
  static constexpr u32 GATHER_PIPE_ADDRESS = 0xCC008000;
  bool IsGatherPipe(u32 address) const;
  // A write in the main path: this returns the register with the write pointer, EmitAppend stores
  // the value there and moves the pointer, and then comes FinishGatherPipeWrite.
  Reg PrepareGatherPipeWrite();
  void EmitAppend(Reg pointer, const StoreValue& value, u32 size);
  void FinishGatherPipeWrite(Reg pointer, u32 bytes);
  // The same in the far code of a store whose address turned out to be the gather pipe's, with
  // EmitReadGatherPipePointer first. Goes on at done.
  void FinishFarGatherPipeWrite(Reg pointer, const KeptRegs& kept, const u8* done);
  int UseGatherPipeBase();
  Reg EmitReadGatherPipePointer(int pipe_base, Reg scratch);
  void EmitCompareWithBatch(Arm11Gen::Reg pointer);
  void EmitGatherPipeCheck();
  void EmitGatherPipeCall(const KeptRegs& kept);
  static s32 AccessOffset(UGeckoInstruction inst);  // of a load or store with a constant offset

  // Floating point helpers (JitArm11_FloatingPoint.cpp).
  enum class FPArith
  {
    Add,
    Sub,
    Mul,
    Div,
    MAdd,
    MSub,
    NMAdd,
    NMSub,
  };
  static bool DecodeArith(UGeckoInstruction inst, FPArith* op);
  static constexpr bool IsMultiplyAdd(FPArith op) { return op >= FPArith::MAdd; }
  static constexpr bool UsesB(FPArith op) { return op != FPArith::Mul; }
  static constexpr bool UsesC(FPArith op) { return op == FPArith::Mul || IsMultiplyAdd(op); }
  // One operation: S registers in, S register out. For the multiply-adds, d has the value of b
  // already if in_place.
  void EmitSingleArith(FPArith op, u32 d, u32 a, u32 b, u32 c, bool in_place);
  void EmitDoubleArith(FPArith op, u32 d, u32 a, u32 b, u32 c);
  void EmitForce25Bit(u32 d, u32 source);
  FPForm FormOfSingleResult(u32 fpr) const;
  // The register for a new pair, whose halves are written by two operations that read these S
  // registers. ps1_first: the order that needs, so that neither destroys what the other reads.
  u32 DestForHalves(u32 fpr, std::initializer_list<u32> sources0,
                    std::initializer_list<u32> sources1, bool* ps1_first);
  bool LoadPairOperands(std::initializer_list<u32> fprs);
  bool CompileArith(UGeckoInstruction inst, FPArith op);
  void EmitHalfWithDoubles(FPArith op, u32 sreg, u32 fa, u32 fb, u32 fc, u32 half, u32 c_half);
  void CompilePairedArithWithDoubles(FPArith op, u32 fd, u32 fa, u32 fb, u32 fc, u32 c_half_0,
                                     u32 c_half_1);
  bool CompilePairedArith(FPArith op, u32 fd, u32 fa, u32 fb, u32 fc, u32 c_half_0, u32 c_half_1);
  bool CompilePairedSum(UGeckoInstruction inst);
  void EmitPairOfMoves(u32 fd, u32 fa, u32 a_half, u32 fb, u32 b_half);
  bool CopyFPRInMemory(u32 dest, u32 source);
  void EmitSignChange(u32 op, u32 d, u32 source);  // S registers
  bool CompileFloatMove(UGeckoInstruction inst);
  bool CompilePairedMove(UGeckoInstruction inst);
  bool CompilePairedMerge(UGeckoInstruction inst);
  bool CompileFloatCompare(UGeckoInstruction inst);
  bool CompileFloatSelect(UGeckoInstruction inst);
  bool CompilePairedSelect(UGeckoInstruction inst);
  bool CompileFloatToInteger(UGeckoInstruction inst);
  bool CompileRoundToSingle(UGeckoInstruction inst);
  bool CompileEstimate(UGeckoInstruction inst);
  // Whether the next instruction that reads the FPR computes with doubles.
  bool IsNextUseDouble(u32 fpr) const;

  // FP loads and stores (JitArm11_LoadStoreFloating.cpp): of one or two words, or a doubleword.
  enum class FPSize
  {
    Word,        // S
    TwoWords,    // any two S, for stores
    DoubleWord,  // D: a double or a pair of singles
  };
  // Where an access goes in host memory, if that's known to be in RAM.
  struct HostAccess
  {
    bool in_ram = false;
    bool aligned = false;  // the address is a multiple of 4 (or the access traps)
    Reg base = Arm11Gen::R1;
    s32 offset = 0;
  };
  HostAccess PrepareFloatAccess(const Address& address, FPSize size);
  // A word goes to the register's high half.
  void EmitFloatLoad(const Address& address, FPSize size, u32 dreg);
  void EmitFloatReadCall(FPSize size, u32 dreg, const KeptRegs& kept, std::optional<u32> pc = {});
  // What a store writes: two S registers for TwoWords, else only the first counts (for DoubleWord
  // either half of the D register).
  struct FloatValue
  {
    u32 first = 0;
    u32 second = 0;
  };
  void EmitFloatStore(const Address& address, FPSize size, const FloatValue& value);
  void EmitFloatToRegs(FPSize size, const FloatValue& value);  // R2, and R3 for the second word
  void EmitFloatWriteCall(FPSize size, const FloatValue& value, const KeptRegs& kept,
                          std::optional<u32> pc = {});
  void EmitFloatAppend(Reg pointer, FPSize size, const FloatValue& value);
  // How a double that isn't a single's value becomes one: as stfs does it, as psq_st does it, or
  // rounded, for psq_st with integers.
  enum class ToSingle
  {
    Truncate,
    FlushToZero,
    Round,
  };
  // An S register with half of the FPR as a single, for a store: where it is, or the scratch one.
  u32 ReadSingleToStore(u32 fpr, u32 half, u32 scratch, ToSingle conversion);
  // Both halves. The scratch registers are those of d0.
  FloatValue ReadPairToStore(u32 fpr, ToSingle conversion);
  static FPSize SizeOfPair(const FloatValue& value);
  // R0, R1 = the words of a double. bases: the base registers are in use.
  void EmitToSingle(u32 sreg, ToSingle conversion, bool bases);
  u32 ReadDoubleToStore(u32 fpr);  // the same as a D register; scratch: d0
  void CompileQuantizedLoad(UGeckoInstruction inst, const Address& address, bool with_ps1, u32 type,
                            u32 scale);
  static int UsedGQR(UGeckoInstruction inst);      // by psq_l, psq_st and their forms, or -1
  static u32 WrittenGQRs(UGeckoInstruction inst);  // by mtspr: a bit mask
  // Makes sure that the GQR has the value the block is compiled for, m_gqr_value, by leaving the
  // block otherwise. Returns false if that keeps changing for the instruction at pc.
  bool PrepareGQR(u32 index, u32 pc);

  JitArm11Context& m_context;
  DispatchSet& GetDispatchSet(u32 address) const
  {
    return m_dispatch_table[(address >> 2) % DISPATCH_SETS];
  }
  DispatchSet* m_dispatch_table = nullptr;
  // For every 128 KiB page of effective addresses, (host pointer of the page) - (page address) if
  // data accesses there may go straight to host memory, else 0.
  std::array<PowerPC::BigEndian<u32>, PowerPC::BAT_PAGE_COUNT> m_host_page_table{};
  std::array<RamArea, RAM_AREAS> m_ram_areas{};
  // Whether compiled code finds the RAM where programs do. Then a guest register's value is its
  // host address, too, and no register is needed for the latter.
  bool m_same_addresses = false;
  std::array<u32, 16> m_bat_snapshot{};
  u32 m_hid4_snapshot = 0;
  u32 m_sdr_snapshot = 0;
  bool m_dcache_snapshot = false;
  bool m_dce_snapshot = false;  // HID0[DCE], which dcbz needs
  bool m_bat_snapshot_valid = false;
  // Bit masks of STEADY_GUESTS: whether they point at MEM1, and blocks make sure of that when they
  // change them; and whether there are blocks that don't.
  u32 m_steady = 0;
  u32 m_steady_unchecked = 0;
  std::array<u32, STEADY_GUESTS.size()> m_steady_losses{};  // how often a program changed that

  struct FarCode
  {
    Arm11Gen::FixupBranch branch;
    std::function<void()> emit;
  };
  std::vector<FarCode> m_far_code;
  const u8* m_return_point = nullptr;
  // The end of the code that has put the time base into R2 and R3, or of a move from there.
  const u8* m_time_base_end = nullptr;

  // The loads and stores of the block that may raise a data abort, and where to go on then.
  struct AccessExit
  {
    const u8* access;
    const u8* exit;
  };
  std::vector<AccessExit> m_access_exits;
  Arm11Gen::Scheduler m_scheduler{PPC_REG, 0x000F};
  std::vector<Arm11Gen::Scheduler::AccessExit> m_scheduled_accesses;  // the same as indices
  bool m_catches_aborts = false;
  bool m_has_pairs = false;  // LDRD and STRD can be used for any two words
  bool m_may_trap = false;   // for the current block
  // For the current block: guest registers may be some way from their home registers' values.
  bool m_is_lazy = false;
  // How far behind the instruction that raised a data abort the system says that it happened.
  u32 m_abort_pc_offset = 0;

  std::vector<OpInfo> m_op_info;
  // Runs of loads and stores through the same base register.
  struct BaseRegion
  {
    Target target = Target::Anywhere;
    bool is_guess = true;
    bool aligned = false;  // some need a multiple of 4: those of the VFP, lmw and stmw
  };
  std::vector<BaseRegion> m_base_regions;
  LiveSet m_live_at_end;  // still needed after the block's last instruction
  // The calls that the block has followed.
  struct FollowedCall
  {
    u32 return_address;
    s16 caller;  // the call that this one is inside of
    // Where the block has code that leaves entries for this call and those around it.
    const u8* entries_code = nullptr;
  };
  std::vector<FollowedCall> m_followed_calls;
  // The addresses of all the calls in the block, plus one of these if there's a check in front of
  // it (see EmitDrawCallCheck).
  static constexpr u32 CHECKED_DRAW_CALL = 1;   // for CallKind::ThisPicture
  static constexpr u32 OTHER_CHECKED_CALL = 2;  // for others
  static constexpr u32 CALL_CHECKS = CHECKED_DRAW_CALL | OTHER_CHECKED_CALL;
  std::vector<u32> m_calls;
  s16 m_call_at_end = NO_CALL;
  u32 m_op_index = 0;
  const OpInfo* m_info = nullptr;
  // Physical addresses of the code LiveAt looked at: the block depends on it.
  struct AddressRange
  {
    u32 start;
    u32 end;
  };
  std::vector<AddressRange> m_looked_at;
  std::vector<BlockExit> m_exits;
  std::vector<CodeAhead> m_code_ahead;
  std::vector<u16> m_waiting_code;  // the pieces that LookAhead still has to go through
  LiveSet m_changes;                // the registers that the block may change
  LiveSet m_undefined;              // what LiveAfterReturn hasn't returned for the block

  RegState m_regs;
  std::array<u64, HOME_REGS.size()> m_guests_in{};  // the guests that each home register has
  std::array<u32, HOME_REGS.size()> m_last_use{};   // the instruction that used each of them
  u32 m_cache_locked = 0;                           // cache registers this instruction uses
  u32 m_values_in_use = 0;  // home registers whose values the instruction still needs as they are
  // The register for the new value of a guest register that's being computed: an index, or -1. The
  // guest register only gets it with FinishGuest.
  struct PreparedDest
  {
    s8 guest = -1;
    s8 index = -1;
  };
  PreparedDest m_dest;
  NextReads m_next_read;
  NextReads m_first_read;      // m_next_read at the start of the block
  u32 m_steady_written = 0;    // which of STEADY_GUESTS still have to be checked
  u32 m_unchecked_guests = 0;  // which of them the block changes without a check

  std::array<s8, 16> m_fpr_cache_guest{};  // the FPR in each D register, or -1
  std::array<u32, 16> m_fpr_last_use{};    // the instruction that used each D register
  u32 m_fpr_cache_locked = 0;              // D registers this instruction uses

  // The FPRs (bit masks) at the block's entry: those that PowerPCState has as doubles, those that
  // it has in either format, those that the entry has to check (which are none of the latter),
  // those that instructions for singles compute with, and those of these that others need all bits
  // of.
  u32 m_entry_doubles = 0;
  u32 m_mixed_fprs = 0;
  u32 m_checked_fprs = 0;
  u32 m_single_operands = 0;
  u32 m_exact_operands = 0;
  // The exits (indices into the block's link data) and the FPRs that have the formats from the
  // block's entry there. Those are only known if they get checked.
  struct ExitFormats
  {
    size_t link;
    u32 unchanged_fprs;
  };
  std::vector<ExitFormats> m_exit_formats;
  // How often something has happened recently: it's forgotten at this rate.
  template <u64 TICKS_PER_EVENT>
  struct RecentCount
  {
    u64 time = 0;
    u32 count = 0;

    u32 Add(u64 now)
    {
      const u64 forgotten = now > time ? (now - time) / TICKS_PER_EVENT : 0;
      count = forgotten < count ? count - static_cast<u32>(forgotten) : 0;
      time = now;
      return ++count;
    }
  };
  // The repairs of a block. Other blocks can take its place here: games have thousands of blocks,
  // but only a few with many repairs.
  struct FormatRepairs
  {
    u32 address = 0;
    u32 total = 0;  // since the last report
    RecentCount<(1U << 14)> recent;
  };
  static constexpr u32 FORMAT_REPAIRS_BITS = 9;
  std::array<FormatRepairs, 1U << FORMAT_REPAIRS_BITS> m_format_repairs;
  FormatRepairs& GetFormatRepairs(u32 address);
  // What's known from earlier failures of a block's check, by the block's address. It doesn't take
  // much time to compile it a few times a second.
  struct FormatNotes
  {
    RecentCount<(1U << 26)> changes;  // how often the block was compiled again
    u32 given_up = 0;                 // the FPRs that were the reason
    u32 mixed = 0;                    // those that it's compiled for both formats of
    // It may only be necessary for a while that the block computes with doubles: if it's busy after
    // this time (if any), it's compiled for singles again.
    u64 retry_time = 0;
    u32 retries = 0;
  };
  FormatNotes& GetFormatNotes(u32 address);
  u64 GetFormatRetryTime(u32 retries) const;
  void NoteDoubles(u32 address, u32 fprs);
  bool RetryFormats(u32 address);
  void RetryFormatsBefore(u32 address);
  std::unordered_map<u32, FormatNotes> m_format_notes;
  u32 m_often_repaired = 0;  // since the last time slice: the address of a block, or 0
  u64 m_format_retry_ticks = u64{1} << 29;  // for the first time, then longer and longer
  u32 m_num_format_repairs = 0;             // since the last report
  u32 m_num_format_changes = 0;

  LoopJobs::Runner m_loop_runner;
  WiiReverb m_wii_reverb;
  GameCubeReverb m_gamecube_reverb;
  TableSearch m_table_search;
  // Since the last report: how often C++ got to look at one, and how many rounds that saved.
  u32 m_num_known_loops = 0;
  u32 m_num_own_rounds = 0;

  // GQRs the block has checked, and the values it's compiled for.
  u32 m_gqr_checked = 0;
  std::array<u32, 8> m_gqr_value{};
  std::unordered_map<u32, u32> m_gqr_failures;  // by address of the instruction

  // Loops to the start of the block.
  static constexpr u32 NO_LOOP = 0xFFFFFFFF;
  u32 m_loop_end = NO_LOOP;     // index of the last instruction before a way back
  u32 m_round_end = NO_LOOP;    // the same for the first usual one: most rounds end there
  bool m_loops_at_end = false;  // the block's end is its start
  bool m_in_loop = false;
  const u8* m_loop_entry = nullptr;
  RegState m_loop_regs;  // at the loop entry
  std::array<HostBase, 2> m_loop_bases{};

  std::array<HostBase, 2> m_bases{};
  // Where loads and stores went that turned out not to go where the code expected.
  std::unordered_map<u32, Target> m_access_targets;

  ResumePoint m_resume;
  Compares m_compares;
  // The next instruction is a branch that tests the same compare as this one, whose flags are still
  // there, and EmitCompareFlags returned this register.
  bool m_compare_flags_valid = false;
  Reg m_compare_low = Arm11Gen::R2;
  // In a short skip: when the current part of it runs.
  Arm11Gen::Cond m_skip_condition = Arm11Gen::CC_AL;
  bool m_carry_in_flags = false;  // the ARM carry flag is XER[CA], for the next instruction
  // The constant that the last store left in R3, if that's the last thing the main path did.
  u32 m_stored_constant = 0;
  const u8* m_stored_constant_end = nullptr;
  bool m_block_ended = false;  // the instruction just compiled wrote the block's last exit

  // What the code after a call may need, if it isn't known where a function returns to. Starts
  // without what the calling convention leaves undefined.
  bool m_follows_convention = false;
  // Config::MAIN_JIT_COMPATIBLE: no hot blocks, loops, short skips or accesses without checks, and
  // nothing is taken for granted about calls and returns.
  bool m_is_compatible = false;
  LiveSet m_live_after_return = LIVE_ALL;
  // What more is needed after some of the return instructions, by their addresses.
  std::unordered_map<u32, LiveSet> m_more_after_return;
  // Calls that don't need to be looked at again until some code changes.
  struct CheckedCall
  {
    u32 address = 0;
    u32 code_changes = 0;
  };
  std::array<CheckedCall, 2048> m_checked_calls;
  u32 m_code_changes = 0;  // how often it did

  // Code is compiled for XER[SO] = 0 until it's seen set (games never do that).
  bool m_so_possible = false;
  bool m_clear_requested = false;

  // Code only reads the time base by itself while this is 1.
  float m_clock_factor = 1.0f;
  // When the game set the time base, in ticks, and to what.
  std::pair<u64, u64> m_time_base_start;
  u64 m_known_ticks = 0;  // see JitArm11Context

  const u8* m_enter_code = nullptr;
  const u8* m_dispatcher = nullptr;          // goes on at pc
  const u8* m_dispatch_r0 = nullptr;         // goes on at R0
  const u8* m_dispatch_npc = nullptr;        // goes on at npc
  const u8* m_dispatch_indirect = nullptr;   // goes on at R0; flags: whether the slice goes on
  const u8* m_dispatch_call = nullptr;       // the same, for calls: R1 = tag of the return address
  const u8* m_dispatch_return = nullptr;     // goes on at LR (in R0): it isn't the last call's
  const u8* m_end_idle_slice = nullptr;      // the slice is over because of an idle loop at R0
  const u8* m_exit_to_r0 = nullptr;          // pc = npc = R0, then back to C++
  const u8* m_dispatcher_exit = nullptr;     // back to C++
  const u8* m_speculation_failed = nullptr;  // called with BL in front of a SpeculationExit
  const u8* m_send_gather_pipe = nullptr;    // called with BL when a block is left; keeps R0
  const u8* m_return_from_exception = nullptr;  // called with BL at the address in R0
  const u8* m_read_cr = nullptr;                // called with BL; R0 = the CR
  // Where a block's check goes if it fails: called with BL in front of a FormatCheck.
  const u8* m_repair_formats = nullptr;
  u8* m_full_region = nullptr;
  size_t m_full_region_size = 0;

  // Patched exits not yet made visible to instruction fetch, and the block being compiled (whose
  // code is flushed as a whole after linking).
  std::vector<u8*> m_pending_patches;
  u8* m_new_block_begin = nullptr;
  u8* m_new_block_end = nullptr;
  bool m_skip_patches = false;
  bool m_skip_redirects = false;
  static inline std::atomic<u64> s_compile_time{0};

  // Where the code was at the SampleClock's samples, until they're assigned to blocks, and how long
  // the code in front of them took.
  struct Sample
  {
    const u8* address;
    u32 ticks;
  };
  std::vector<Sample> m_samples;
  u32 m_sample_ticks = 0;  // of the next one, so far
  struct BlockSamples
  {
    u32 samples = 0;
    u64 ticks = 0;
    u64 hot_ticks = 0;
  };
  // Since the last report, too, by the blocks' address and feature flags.
  std::map<std::pair<u32, CPUEmuFeatureFlags>, BlockSamples> m_block_samples;
  CallTree m_call_tree;

  // --- Drawing code that isn't needed (JitArm11_DrawCode.cpp) ---

  // Calls through pointers, by hashes of the function's address and the return address.
  struct PointerCall
  {
    PowerPC::BigEndian<u32> function;
    PowerPC::BigEndian<u32> tag;   // of the return address
    PowerPC::BigEndian<u32> kind;  // the bit for its DrawCode::CallKind
    u32 unused;
  };
  static constexpr u32 POINTER_CALL_BITS = 10;
  static constexpr u32 POINTER_CALL_TAG_SHIFT = 5;

  static constexpr u32 GetMask(DrawCode::CallKind kind) { return 1U << static_cast<u32>(kind); }

  void GenerateCallDispatcher();
  // Whether something in it depends on a check at the start of a function.
  bool HasFunctionCheck(const JitBlock& block) const;
  PointerCall& GetPointerCall(u32 function, u32 tag);
  void ForgetPointerCalls();
  void OnCodeChange(u32 address, u32 length);
  void CheckInterpretedDrawCall(u32 address);
  bool SkipFunction();
  bool CheckCall(DrawCode::CallKind kind, u32 return_address, u32 function, bool through_pointer);
  bool IsInInterruptHandler() const;
  void DoubtCallers(u32 return_address, u32 function);
  // A word in emulated RAM, or 0 if the address is somewhere else.
  u32 ReadRam(u32 address) const;
  void UpdateSkipper();
  void UpdateSkippedKinds();

  DrawCode::Skipper m_skipper;
  std::array<PointerCall, 1U << POINTER_CALL_BITS> m_pointer_calls;
  // What the last report has said about the time.
  std::array<u32, Common::CTR::CpuProfile::NUM_ACTIVITIES> m_reported_activities{};
  std::map<std::pair<u32, u32>, u32> m_reported_details;  // by activity and detail
  // Since the last report.
  u32 m_compiled_blocks = 0;
  u32 m_compiled_hot_blocks = 0;
  u32 m_revived_blocks = 0;
  u32 m_first_runs = 0;
  u32 m_slow_dispatches = 0;  // blocks that weren't in the dispatch table
  u32 m_slices = 0;
  u32 m_short_breaks = 0;                   // between two of those slices, by StartNextSlice()
  std::unordered_set<u32> m_logged_blocks;  // their code is in the log
  static inline std::atomic<bool> s_profile_requested{false};
  enum class GameState
  {
    Unwanted,
    Threads,
    InDetail,
  };
  static inline std::atomic<GameState> s_requested_state{GameState::Unwanted};

  // How often blocks ran in the interpreter, by a part of their addresses. This many are enough, or
  // up to twice as many: if the number was the same for all blocks, everything that a new scene
  // needs would be compiled for the same frame.
  static constexpr u32 MIN_FIRST_RUNS = 16;
  static constexpr u32 RUNS_TO_RETURN = 8;  // of a block that has made room for others
  static constexpr u32 MAX_INTERPRETED_INSTRUCTIONS = 512;
  struct FirstRuns
  {
    u8 count : 7;
    bool has_kept_block : 1;  // or had one: it's worth looking for it
  };
  static_assert(sizeof(FirstRuns) == 1);
  std::array<FirstRuns, 0x10000> m_runs;
  static u32 GetRunsIndex(u32 address) { return ((address >> 2) ^ (address >> 18)) & 0xFFFF; }
  static u32 GetMaxFirstRuns(u32 index) { return MIN_FIRST_RUNS + index % MIN_FIRST_RUNS; }
  bool m_interprets_first_runs = false;
  // Where the last ones started. In the log of a frozen game, that's what it did before it froze.
  std::array<u32, 0x2000> m_interpreted_blocks{};
  u32 m_num_interpreted = 0;

  // The block that's being compiled.
  struct Job
  {
    bool is_active = false;  // on the other core, or done there, but not finished here
    bool is_complete = false;
    CodeRing* ring = nullptr;
    u8* begin = nullptr;
    u32 next_pc = 0;
    u64 time = 0;  // in microseconds
    JitBlock block{false};
  };
  Job m_job;
  Common::CTR::Worker m_worker;
  bool m_is_in_background = false;  // the block that's being compiled is one for the other core
  u32 m_runs_meanwhile = 0;  // in the interpreter, of blocks that should have been compiled by then
  u32 m_block_for_here = 0;  // its address, if it couldn't be compiled on the other core
  u32 m_background_blocks = 0;  // since the last report
  u64 m_background_time = 0;

  // The state of the program at the start of the block that's being compiled.
  struct GuestState
  {
    std::array<u32, 32> gprs{};
    std::array<u32, 8> gqrs{};
    UReg_MSR msr;
    CPUEmuFeatureFlags feature_flags{};
    bool has_quantized_access = false;  // HID2[LSQE]
    bool has_data_cache = false;        // it's emulated
    PowerPC::PairedSingles ps;          // only for the other core
    // What's noted about the block's FPRs: see FormatNotes.
    u32 mixed_fprs = 0;
    u32 given_up_fprs = 0;
  };
  GuestState m_guest;
  std::vector<u32> m_unusual_ways_back;  // branches to the block's start that are seldom taken
  // For code that's looked at while a block may be compiled. (The analyzer belongs to that then.)
  mutable PPCAnalyst::InstructionReader m_code_reader;

  CodeRing m_usual_code;
  CodeRing m_hot_code;
  std::unordered_set<u32> m_hot_blocks;  // their addresses
  bool m_is_hot = false;                 // the block being compiled
  // Hot blocks that aren't compiled yet, and how often the program is still to be watched there.
  std::unordered_map<u32, u32> m_watches_left;
  static constexpr u32 WATCHES = 3;
  static constexpr u32 WATCHED_INSTRUCTIONS = 128;
  PPCAnalyst::BranchHistory m_branch_history;

  std::array<LastStep, 64> m_last_steps{};
  u32 m_step_count = 0;
  u32 m_run_start = 0;    // where the generated code went on after the last step
  u64 m_timed_since = 0;  // if the timing slice is a timed one: when the code went on, in ticks

  // Blocks in which timing slices ended, and how many (more than in others that share the place).
  // This many make a block hot, but old ones count less and less: all code of a game takes that
  // long sooner or later, and there's only room for the blocks that take up most of the time.
  static constexpr u32 HOT_SLICES = 6;
  static constexpr u32 SLICES_UNTIL_HALVED = 18'000;  // about 3 seconds
  struct HotCandidate
  {
    u32 address = 0;
    u32 slices = 0;
  };
  std::array<HotCandidate, 4096> m_hot_candidates;
  u32 m_slices_since_halved = 0;

  JitArm11BlockCache m_block_cache;
  // All that blocks were compiled for since the cache was cleared, and which of these counts now.
  std::vector<Assumptions> m_known_assumptions;
  u16 m_assumptions = 0;
  bool m_assumptions_changed = false;
  // Whether there's enough free memory for blocks that aren't in use.
  bool m_has_memory_for_kept_blocks = false;
  u32 m_blocks_until_memory_check = 0;

  static std::string s_code_file;
  static u32 s_build;
  u32 m_routines_checksum = 0;
  bool m_has_to_load_code = false;
  bool m_has_code_file = false;
  u32 m_num_loaded_blocks = 0;
  u32 m_num_new_blocks = 0;
};
