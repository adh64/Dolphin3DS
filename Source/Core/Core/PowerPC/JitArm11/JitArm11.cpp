// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitArm11/JitArm11.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <ostream>
#include <utility>
#include <vector>

#include "Common/Align.h"
#include "Common/Assert.h"
#include "Common/CTR/Cores.h"
#include "Common/CTR/Firm.h"
#include "Common/CommonTypes.h"
#include "Common/Hash.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"
#include "Common/ScopeGuard.h"
#include "Common/SmallVector.h"
#include "Common/Swap.h"
#include "Common/Timer.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/CPU.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/MemoryChanges.h"
#include "Core/Host.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/JitArm11/JitArm11Memory.h"
#include "Core/PowerPC/JitArm11/JitArm11Offsets.h"
#include "Core/PowerPC/PPCAnalyst.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

using namespace Arm11Gen;
using namespace JitArm11Offsets;
namespace CpuProfile = Common::CTR::CpuProfile;

static_assert(sizeof(CPUEmuFeatureFlags) == 4);

namespace
{
// Linkable branches, without their distances.
constexpr u32 BRANCH = 0xEA000000;
constexpr u32 BRANCH_IF_SLICE_LASTS = 0xCA000000;  // BGT
constexpr u32 BRANCH_WITH_LINK = 0xEB000000;

constexpr u32 CALL_ENTRY_SIZE = 8;
constexpr u32 LR_BIT = 1U << 14;
constexpr u32 PUSH_CALL_ENTRY_SIZE = 4;  // of the instruction in front of each block
// How far behind a linkable branch its destination is as long as the block for it doesn't exist.
constexpr u32 UNLINKED_CALL_OFFSET = 20;
constexpr u32 UNLINKED_RETURN_POINT_OFFSET = 4;

// The feature flags of nearly all of a game's code.
constexpr u32 USUAL_FEATURE_FLAGS = FEATURE_FLAG_MSR_DR | FEATURE_FLAG_MSR_IR | FEATURE_FLAG_MSR_FP;

// Called from generated code.
void CheckExceptionsHelper(PowerPC::PowerPCManager* power_pc)
{
  power_pc->CheckExceptions();
}

void IdleHelper(CoreTiming::CoreTimingManager* core_timing)
{
  core_timing->Idle();
}

void HLEHelper(Core::System* system, u32 address, u32 hook_index)
{
  system->GetPPCState().pc = address;
  HLE::Execute(Core::CPUThreadGuard{*system}, address, hook_index);
}

u32 CheckBreakpointHelper(PowerPC::PowerPCManager* power_pc, u32 address)
{
  power_pc->GetPPCState().pc = address;
  return power_pc->CheckAndHandleBreakPoints() ? 1 : 0;
}

u32 StartNextSliceHelper(JitArm11* jit)
{
  return jit->StartNextSlice() ? 1 : 0;
}

void SummaryOverflowHelper(JitArm11* jit)
{
  jit->OnSummaryOverflow();
}

void SpeculationFailedHelper(JitArm11* jit, const JitArm11::SpeculationExit* exit)
{
  jit->OnSpeculationFailed(*exit);
}

u32 RepairFormatsHelper(JitArm11* jit, const JitArm11::FormatCheck* check)
{
  return jit->RepairFormats(*check) ? 1 : 0;
}

// Interpreter functions that only compute: they neither look at the time nor end the timing slice.
bool IsPureComputation(const GekkoOPInfo* info)
{
  switch (info->type)
  {
  case OpType::Integer:
  case OpType::CR:
  case OpType::PS:
  case OpType::SingleFP:
  case OpType::DoubleFP:
    return true;
  default:
    return false;
  }
}

// Generated code relies on the address translation, which mtspr, mtsr and mtsrin may change, and on
// what it knows about the time base.
bool MayChangeAssumptions(UGeckoInstruction inst)
{
  if (inst.OPCD != 31)
    return false;
  if (inst.SUBOP10 == 210 || inst.SUBOP10 == 242)  // mtsr, mtsrin
    return true;
  if (inst.SUBOP10 != 467)  // mtspr
    return false;
  const u32 spr = GetSPR(inst);
  return (spr >= SPR_IBAT0U && spr <= SPR_DBAT3L) || (spr >= SPR_IBAT4U && spr <= SPR_DBAT7L) ||
         spr == SPR_SDR || spr == SPR_HID0 || spr == SPR_HID2 || spr == SPR_HID4 ||
         spr == SPR_MMCR0 || spr == SPR_MMCR1 || spr == SPR_TL_W || spr == SPR_TU_W;
}
}  // namespace

void JitArm11CodeBlock::PoisonMemory()
{
  // Nothing: blocks are only entered through the block cache, which forgets them first.
}

JitArm11BlockCache::JitArm11BlockCache(JitArm11& jit) : JitBaseBlockCache(jit), m_arm11(jit)
{
}

void JitArm11BlockCache::DestroyBlock(JitBlock& block)
{
  m_arm11.ForgetInDispatchTable(block);
  m_destroying = &block;
  JitBaseBlockCache::DestroyBlock(block);
  m_destroying = nullptr;
  if (block.near_begin != block.near_end && !block.is_kept)
    JitArm11::GetHeader(block.near_begin)->block = nullptr;
}

bool JitArm11BlockCache::KeepBlock(JitBlock& block)
{
  return m_arm11.KeepBlock(&block);
}

void JitArm11BlockCache::WriteLinkBlock(const JitBlock::LinkData& source, const JitBlock* dest)
{
  // A block being destroyed can only be entered at its entry, which WriteDestroyBlock redirects,
  // so its own exits can stay as they are.
  if (m_destroying && source.exitPtrs >= m_destroying->near_begin &&
      source.exitPtrs < m_destroying->near_end)
  {
    return;
  }
  m_arm11.LinkExit(source, dest);
}

void JitArm11BlockCache::OnCodeChange(u32 address, u32 length)
{
  m_arm11.OnCodeChange(address, length);
}

void JitArm11BlockCache::WriteDestroyBlock(const JitBlock& block)
{
  m_arm11.DestroyBlockEntry(block);
}

JitArm11::JitArm11(Core::System& system)
    : JitBase(system), m_context(m_ppc_state.jit_context),
      m_call_tree([this](u32 address) -> std::optional<u32> {
        const u32 host_address = HostAddress(address);
        if (host_address == 0)
          return std::nullopt;
        return Common::swap32(reinterpret_cast<const u8*>(host_address));
      }),
      m_skipper(system), m_block_cache(*this)
{
}

JitArm11::~JitArm11()
{
  m_worker.Stop();
  FreeDispatchTable();
  ForgetRegion();
}

bool JitArm11::Init()
{
  if (!CheckValidity())
    return false;

  // (It's still in the memory that this game gets.)
  WaitForCodeFile();
  RefreshConfig();

  size_t size = 0;
  size_t hot_size = 0;
  u8* const code_region = JitArm11Memory::GetCodeRegion(&size, &hot_size);
  if (!code_region)
    return false;
  if (!JitArm11Memory::IsEndiannessKept(code_region))
  {
    ERROR_LOG_FMT(DYNA_REC, "JitArm11: the system doesn't keep the CPU in big-endian mode");
    return false;
  }

  if (!m_dispatch_table)
  {
    m_dispatch_table = static_cast<DispatchSet*>(
        JitArm11Memory::AllocateTable(DISPATCH_SETS * sizeof(DispatchSet)));
    if (!m_dispatch_table)
      return false;
  }
  m_context.dispatch_table = m_dispatch_table;
  m_context.host_page_table = m_host_page_table.data();
  m_context.jit = this;
  m_context.interpreter = &m_system.GetInterpreter();
  m_context.mmu = &m_mmu;
  m_context.power_pc = &m_system.GetPowerPC();
  m_context.core_timing = &m_system.GetCoreTiming();
  m_context.gpfifo = &m_system.GetGPFifo();
  m_context.system = &m_system;
  m_context.exceptions = &m_system.GetPowerPC().GetExceptionHistory();
  InitTimeBase();
  m_cpu_state = m_system.GetCPU().GetStatePtr();
  m_context.globals = {};
  m_context.mark = {};
  m_context.slice_end = nullptr;
  m_context.exit = nullptr;
  m_context.skipped_kinds = 0;
  m_context.outer_draw_call = 0;
  m_context.unknown_call = 0;
  m_context.pointer_calls = nullptr;
  CpuProfile::s_mark = &m_context.mark;
  m_context.one = 1.0f;
  m_context.integer_high_word = 0xFFF80000;
  for (u32 scale = 0; scale < 64; ++scale)
  {
    // The scale is a signed 6-bit number.
    m_context.dequantize[scale] =
        std::ldexp(1.0f, scale < 32 ? -static_cast<int>(scale) : 64 - static_cast<int>(scale));
  }
  m_bat_snapshot_valid = false;
  m_ram_areas = {};
  for (auto& entry : m_host_page_table)
    entry = NO_HOST_PAGE;
  m_may_trap = false;
  m_steady = 0;
  m_steady_unchecked = 0;
  m_steady_losses = {};
  m_so_possible = false;
  m_clear_requested = false;
  m_is_compatible = Config::Get(Config::MAIN_JIT_COMPATIBLE);
  m_follows_convention = !m_is_compatible && Config::Get(Config::MAIN_JIT_CALLING_CONVENTION);
  m_live_after_return = LIVE_ALL;
  if (m_follows_convention)
    m_live_after_return &= ~GetUndefinedAfterReturn();
  m_more_after_return.clear();
  m_checked_calls = {};
  m_access_targets.clear();
  m_format_notes.clear();
  m_format_repairs.fill({});
  m_num_format_repairs = 0;
  m_num_format_changes = 0;
  m_num_known_loops = 0;
  m_num_own_rounds = 0;
  m_gqr_failures.clear();
  m_samples.clear();
  m_sample_ticks = 0;
  m_block_samples.clear();
  m_call_tree.Clear();
  m_reported_activities = {};
  m_reported_details.clear();
  m_compiled_blocks = 0;
  m_compiled_hot_blocks = 0;
  m_revived_blocks = 0;
  m_first_runs = 0;
  m_slow_dispatches = 0;
  m_background_blocks = 0;
  m_background_time = 0;
  m_block_for_here = 0;
  m_slices = 0;
  m_logged_blocks.clear();
  m_runs = {};
  m_interprets_first_runs = !m_is_compatible && !IsDebuggingEnabled();
  m_hot_blocks.clear();
  m_hot_candidates = {};
  m_slices_since_halved = 0;
  m_watches_left.clear();
  m_branch_history.Clear();
  m_step_count = 0;
  m_known_assumptions.clear();
  m_assumptions_changed = true;
  m_blocks_until_memory_check = 0;
  m_has_to_load_code = true;
  m_has_code_file = false;
  m_num_loaded_blocks = 0;
  m_num_new_blocks = 0;

  // The dispatcher and its entry and exit go at the start of the region; blocks use the rest,
  // which is all that ClearCache clears.
  m_full_region = code_region;
  m_full_region_size = size;
  UseRegion(code_region, size);
  m_has_pairs = false;
  m_catches_aborts = !m_is_compatible && TestAccessExits();
  UseRegion(code_region, size);
  GenerateAsmRoutines();
  m_routines_checksum =
      Common::ComputeCRC32(code_region, static_cast<size_t>(GetCodePtr() - code_region));
  u8* const blocks = reinterpret_cast<u8*>((reinterpret_cast<uintptr_t>(GetCodePtr()) + 63) & ~63U);
  UseRegion(blocks, size - static_cast<size_t>(blocks - code_region));
  u8* const hot_blocks = code_region + size - hot_size;
  m_usual_code = {.begin = blocks, .end = hot_blocks};
  m_hot_code = {.begin = hot_blocks, .end = code_region + size};
  m_usual_code.Reset();
  m_hot_code.Reset();
  ClearDispatchTable();
  m_pending_patches.clear();
  m_skip_patches = false;

  jo.enableBlocklink = !SConfig::GetInstance().bJITNoBlockLinking;

  // Longer blocks: continue after conditional branches (the taken side exits the block) and
  // follow short unconditional branches and calls into their targets. But not so long that the
  // same code gets compiled many times, as part of different blocks.
  analyzer.SetOption(PPCAnalyst::PPCAnalyzer::OPTION_CONDITIONAL_CONTINUE);
  analyzer.SetOption(PPCAnalyst::PPCAnalyzer::OPTION_BRANCH_FOLLOW);
  analyzer.SetJoinThreshold(24);
  analyzer.SetLoops(!m_is_compatible);
  LookForKnownLoops();
  analyzer.SetRegisterUse(false);

  if (!m_block_cache.Init())
    return false;
  m_context.lines_with_blocks = m_block_cache.GetBlockBitSet();
  m_context.memory_changes = &MemoryChanges::s_state;

  code_block.m_stats = &js.st;
  code_block.m_gpa = &js.gpa;
  code_block.m_fpa = &js.fpa;

  // Only the bare metal version has a core to spare.
  if (Common::CTR::Firm::IsBareMetal() && m_interprets_first_runs)
    StartWorker();

  NOTICE_LOG_FMT(DYNA_REC, "JitArm11 ready: {} KiB of code space, memory accesses {} checks{}{}",
                 size / 1024, m_catches_aborts ? "without" : "with",
                 m_is_compatible      ? ", compatible mode" :
                 m_follows_convention ? "" :
                                        ", stores everything at returns",
                 m_worker.IsStarted() ? ", compiles on another core" : "");
  return true;
}

void JitArm11::Shutdown()
{
  DropJob();
  m_worker.Stop();
  LogProfile();
  SaveCode();
  CpuProfile::s_mark = &CpuProfile::s_first_mark;
  m_block_cache.Shutdown();
  FreeDispatchTable();
  ForgetRegion();
}

void JitArm11::GenerateAsmRoutines()
{
  static_assert(sizeof(DispatchEntry) == 8 && sizeof(DispatchSet) == 16);

  // A return that doesn't go to where the last call came from. That's normal for functions that
  // were called before C++ was here. The entries of other calls are of no use either then.
  const u8* const no_call = GetCodePtr();
  LDR(R0, PPC_REG, PPCSTATE_OFF(lr));
  m_dispatch_return = GetCodePtr();
  BIC(R0, R0, Operand2::Imm(3));
  LDR(R1, PPC_REG, CTX_OFF(return_stack));
  REV(R1, R1);
  MOV(SP, Op(R1));
  const FixupBranch look_up = B();

  // enter_code(void* ppc_reg, const u8* entry)
  m_enter_code = GetCodePtr();
  PUSH(SAVED_REGS);
  VPUSH(8, 8);
  MOV(PPC_REG, Op(R0));
  VLDR_S(ONE_REG, PPC_REG, CTX_OFF(one));
  LDR(DOWNCOUNT_REG, PPC_REG, PPCSTATE_OFF(downcount));
  // For returns without a call: an odd return address never fits (and if it does, it's no harm).
  // Returns read this in big-endian mode.
  MOV(R2, Operand2::Imm(0x01000000));
  SUB(R3, PC, Operand2::Imm(static_cast<u32>(GetCodePtr() + 8 - no_call)));
  REV(R3, R3);
  PUSH((1U << 2) | (1U << 3));
  STR(SP, PPC_REG, CTX_OFF(return_stack));
  CMP(R1, Operand2::Imm(0));
  SETEND(true);
  BX(R1, CC_NE);

  // Goes on at pc.
  m_dispatcher = GetCodePtr();
  LDR(R0, PPC_REG, PPCSTATE_OFF(pc));
  REV(R0, R0);
  // Goes on at R0.
  SetJumpTarget(look_up);
  m_dispatch_r0 = GetCodePtr();
  CMP(DOWNCOUNT_REG, Operand2::Imm(0));
  // Goes on at R0, if the flags say that the timing slice does. Called with BL.
  m_dispatch_indirect = GetCodePtr();
  const FixupBranch slice_over = B(CC_LE);
  static_assert(FEATURE_FLAG_END_OF_ENUMERATION <= 0x100);
  LDR(R3, PPC_REG, CTX_OFF(dispatch_table));
  LDRB(R1, PPC_REG, PPCSTATE_OFF(feature_flags));
  LSL(R2, R0, 30 - DISPATCH_BITS);
  constexpr Reg SET_REG = R12;  // (no block leaves something in here)
  ADD(SET_REG, R3, Operand2::Reg(R2, ST_LSR, 28 - DISPATCH_BITS));
  LDRD(R2, SET_REG);
  EOR(R1, R1, Op(R0));
  CMP(R2, Op(R1));
  BX(R3, CC_EQ);
  LDRD(R2, SET_REG, sizeof(DispatchEntry));
  CMP(R2, Op(R1));
  BX(R3, CC_EQ);

  // Not in the table, or the end of the slice: C++ goes on at R0. Changes of the CPU state are
  // noticed there, too.
  m_exit_to_r0 = GetCodePtr();
  SETEND(false);
  const u8* const store_pc = GetCodePtr();
  STR(LR, PPC_REG, CTX_OFF(exit));  // (for the log)
  STR(R0, PPC_REG, PPCSTATE_OFF(pc));
  STR(R0, PPC_REG, PPCSTATE_OFF(npc));
  m_dispatcher_exit = GetCodePtr();
  SETEND(false);
  LDR(SP, PPC_REG, CTX_OFF(return_stack));
  STR(DOWNCOUNT_REG, PPC_REG, PPCSTATE_OFF(downcount));
  ADD(SP, SP, Operand2::Imm(CALL_ENTRY_SIZE));
  VPOP(8, 8);
  POP(RESTORED_REGS);

  // An idle loop has used up the timing slice. Goes on at R0. Called with BL.
  constexpr Reg SLICE_END_REG = R2;
  m_end_idle_slice = GetCodePtr();
  MOV(SLICE_END_REG, Operand2::Imm(0));
  const FixupBranch idle = B();

  // The end of a timing slice. Mostly, the code can go on with the next one.
  SetJumpTarget(slice_over);
  MOV(SLICE_END_REG, Op(LR));
  SetJumpTarget(idle);
  LDR(R3, PPC_REG, CTX_OFF(jit));
  SETEND(false);
  STR(LR, PPC_REG, CTX_OFF(exit));
  STR(SLICE_END_REG, PPC_REG, CTX_OFF(slice_end));
  STR(R0, PPC_REG, PPCSTATE_OFF(pc));
  STR(R0, PPC_REG, PPCSTATE_OFF(npc));
  STR(DOWNCOUNT_REG, PPC_REG, PPCSTATE_OFF(downcount));
  LDR(R1, PPC_REG, CTX_OFF(return_stack));
  SUB(R1, R1, Op(SP));
  CMP(R1, Operand2::Imm(MAX_STACK_USE));
  B(m_dispatcher_exit, CC_HI);
  MOV(R0, Op(R3));
  QuickCall(reinterpret_cast<const void*>(&StartNextSliceHelper));
  LDR(DOWNCOUNT_REG, PPC_REG, PPCSTATE_OFF(downcount));
  CMP(R0, Operand2::Imm(0));
  B(m_dispatcher_exit, CC_EQ);
  SETEND(true);
  B(m_dispatcher);

  GenerateCallDispatcher();

  // Something a block was compiled for turned out not to be so. Called with BL, after which there
  // is a SpeculationExit, with the guest registers in PowerPCState.
  m_speculation_failed = GetCodePtr();
  constexpr Reg EXIT_REG = R6;
  MOV(EXIT_REG, Op(LR));
  LDR(R0, PPC_REG, CTX_OFF(jit));
  MOV(R1, Op(EXIT_REG));
  SETEND(false);
  QuickCall(reinterpret_cast<const void*>(&SpeculationFailedHelper));
  LDR(R1, EXIT_REG, offsetof(SpeculationExit, cycles_and_speculation));
  LDR(R0, EXIT_REG, offsetof(SpeculationExit, resume_pc));
  SUB(DOWNCOUNT_REG, DOWNCOUNT_REG, Operand2::Reg(R1, ST_LSR, 8));
  MOV(LR, Op(EXIT_REG));
  B(store_pc);

  // There's at least one batch in the gather pipe. Called with BL.
  m_send_gather_pipe = GetCodePtr();
  PUSH((1U << 0) | (1U << 14));
  LDR(R0, PPC_REG, CTX_OFF(gpfifo));
  EmitTimedCall(reinterpret_cast<const void*>(&GPFifo::UpdateGatherPipe));
  POP((1U << 0) | (1U << 15));

  // Goes on at npc.
  m_dispatch_npc = GetCodePtr();
  LDR(R0, PPC_REG, PPCSTATE_OFF(npc));
  REV(R0, R0);
  B(m_dispatch_r0);

  GenerateReturnFromException();
  GenerateReadCR();

  // The FPRs don't have the formats that the block is compiled for. Called with BL, after which
  // there is a FormatCheck, with nothing in the registers yet.
  m_repair_formats = GetCodePtr();
  constexpr Reg CHECK_REG = R6;
  LDR(R0, PPC_REG, CTX_OFF(jit));
  SETEND(false);
  MOV(CHECK_REG, Op(LR));
  MOV(R1, Op(CHECK_REG));
  QuickCall(reinterpret_cast<const void*>(&RepairFormatsHelper));
  CMP(R0, Operand2::Imm(0));
  LDR(R0, CHECK_REG, offsetof(FormatCheck, block_address));
  SETEND(true);
  ADD(PC, CHECK_REG, Operand2::Imm(sizeof(FormatCheck)), CC_NE);
  B(m_exit_to_r0);

  if (!m_is_compatible)
  {
    m_loop_runner.GenerateCode(this);
    m_wii_reverb.GenerateCode(this, m_loop_runner);
    m_gamecube_reverb.GenerateCode(this, m_loop_runner);
    m_table_search.SetUp(m_loop_runner);
  }

  JitArm11Memory::FlushCode(m_enter_code, GetCodePtr());

  // Guest registers are in PowerPCState by then.
  constexpr u32 STATE = (1U << PPC_REG) | (1U << DOWNCOUNT_REG);
  constexpr u32 ADDRESS = 1U << R0;
  constexpr u32 RETURN_TAG = 1U << R1;
  m_scheduler.SetWaysOut(std::array<Scheduler::WayOut, 11>{{
      {m_dispatcher, STATE},
      {m_dispatch_r0, STATE | ADDRESS},
      {m_dispatch_npc, STATE},
      {m_dispatch_indirect, STATE | ADDRESS},
      {m_dispatch_call, STATE | ADDRESS | RETURN_TAG},
      {m_dispatch_return, STATE | ADDRESS},
      {m_exit_to_r0, STATE | ADDRESS},
      {m_dispatcher_exit, STATE},
      {m_end_idle_slice, STATE | ADDRESS},
      {m_speculation_failed, STATE},
      {m_return_from_exception, STATE | ADDRESS},
  }});
}

// Everything generated code assumes about the state of the machine.
void JitArm11::PrepareToRun()
{
  if (BatsChanged())
    RebuildHostPageTable();
  UpdateSteadyGuests();
  if (!m_so_possible && (m_ppc_state.xer_so_ov & 2) != 0)
    OnSummaryOverflow();
  if (const bool dce = HID0(m_ppc_state).DCE; dce != m_dce_snapshot)
  {
    DropJob();
    m_dce_snapshot = dce;
    m_clear_requested = true;
  }
  UpdateTimeBase();
  if (m_clear_requested)
    SetBlocksAside(false);
  if (m_assumptions_changed)
    UpdateAssumptions();
}

// At the end of a timing slice, between two blocks: does what Run() does then, or at least what
// can't wait, and starts the next slice. That's quicker, because the CPU's caches need less for it
// than for a round of Run(), and the calls on the stack still count afterwards. Returns whether the
// code can go on. (Events may have changed where.)
bool JitArm11::StartNextSlice()
{
  if (m_job.is_active && m_worker.IsDone())
    FinishJob();
  auto& core_timing = m_system.GetCoreTiming();
  const SampleClock& sample_clock = core_timing.GetSampleClock();
  if (m_short_breaks_left == 0 || m_clear_requested || sample_clock.IsTimed() ||
      m_skipper.NeedsUpdate())
  {
    return false;
  }
  --m_short_breaks_left;
  ++m_short_breaks;
  AddStep(Step::Run, m_run_start);
  CountSlice();
  if (std::exchange(m_context.slice_end, nullptr) && !IsNextBlockHot())
    CountHotCandidate(m_ppc_state.pc);

  if (!core_timing.TryStartNextSlice())
  {
    const CpuProfile::Scope events(CpuProfile::Activity::Events);
    core_timing.Advance();
  }
  m_run_start = m_ppc_state.pc;
  if (sample_clock.IsTimed())
    m_timed_since = CpuProfile::GetTicks();
  return !m_clear_requested && !m_assumptions_changed && *m_cpu_state == CPU::State::Running;
}

// Whether the dispatch table leads to a hot block at pc.
bool JitArm11::IsNextBlockHot() const
{
  const u32 address = m_ppc_state.pc;
  const u32 tag = address ^ static_cast<u32>(m_ppc_state.feature_flags);
  return std::ranges::any_of(GetDispatchSet(address).entries, [&](const DispatchEntry& entry) {
    return entry.tag == tag && m_hot_code.Contains(entry.entry);
  });
}

void JitArm11::Run()
{
  // (What runs before this only gets the game from the disc.)
  if (std::exchange(m_has_to_load_code, false))
    LoadCode();
  auto& core_timing = m_system.GetCoreTiming();
  const CpuProfile::Scope outside(CpuProfile::Activity::Compile);
  const AbortCatcher catcher(*this);
  while (*m_cpu_state == CPU::State::Running)
  {
    m_short_breaks_left = MAX_SHORT_BREAKS;
    // Start a new timing slice. Exceptions may change the PC.
    if (!core_timing.ContinueSlice())
    {
      const CpuProfile::Scope events(CpuProfile::Activity::Events);
      core_timing.Advance();
    }
    PrepareToRun();
    RunCode(nullptr);
    // Generated code came back before the end of the slice: the next block isn't in the dispatch
    // table, or something PrepareToRun looks at has changed.
    while (m_ppc_state.downcount > 0 && *m_cpu_state == CPU::State::Running)
    {
      PrepareToRun();
      RunBlock();
    }
    CountSliceEnd();
    if (CpuProfile::s_counters_due.load(std::memory_order_relaxed))
      CpuProfile::UpdateCounters();
    if (s_profile_requested.load(std::memory_order_relaxed))
      LogProfile();
    if (m_context.skipped_kinds != 0)
      UpdateSkippedKinds();
    if (m_skipper.NeedsUpdate())
      UpdateSkipper();
  }
}

void JitArm11::RunCode(const u8* entry)
{
  const CpuProfile::Scope game(CpuProfile::Activity::Game);
  m_run_start = m_ppc_state.pc;
  const SampleClock& sample_clock = m_system.GetCoreTiming().GetSampleClock();
  if (sample_clock.IsTimed())
    m_timed_since = CpuProfile::GetTicks();
  EnterCode(entry);
  if (sample_clock.IsTimed())
    m_sample_ticks += static_cast<u32>(CpuProfile::GetTicks() - m_timed_since);
  AddStep(Step::Run, m_run_start);
}

void JitArm11::RunBlock()
{
  if (m_context.skipped_kinds != 0 && SkipFunction())
    return;
  if (m_job.is_active && m_worker.IsDone())
    FinishJob();
  const u32 address = m_ppc_state.pc;
  const bool is_first_run = IsFirstRun(address);
  const u8* entry = is_first_run ? nullptr : m_block_cache.Dispatch();
  if (entry)
    ++m_slow_dispatches;
  else if (MayHaveKeptBlock(address, is_first_run))
    entry = ReviveBlock();

  if (entry)
  {
    RememberInDispatchTable(address, entry);
    RunCode(entry);
  }
  else if (is_first_run)
  {
    CompileAhead(address);
    InterpretBlock();
  }
  else
  {
    CompileOrInterpret(address);
  }
}

void JitArm11::SingleStep()
{
  const AbortCatcher catcher(*this);
  m_short_breaks_left = 0;
  m_system.GetCoreTiming().Advance();
  PrepareToRun();
  RunBlock();
}

void JitArm11::RememberInDispatchTable(u32 address, const u8* entry)
{
  auto& entries = GetDispatchSet(address).entries;
  const u32 tag = address ^ static_cast<u32>(m_ppc_state.feature_flags);
  if (entries[0].tag != tag)
    entries[1] = entries[0];
  entries[0].tag = tag;
  entries[0].entry = entry;
}

void JitArm11::ForgetInDispatchTable(const JitBlock& block)
{
  for (DispatchEntry& entry : GetDispatchSet(block.effectiveAddress).entries)
  {
    if (entry.entry == block.normalEntry)
      entry.entry = m_exit_to_r0;
  }
}

void JitArm11::ClearDispatchTable()
{
  // Whatever the tag, the dispatcher ends up in C++.
  for (u32 i = 0; i < DISPATCH_SETS; ++i)
  {
    for (DispatchEntry& entry : m_dispatch_table[i].entries)
      entry.entry = m_exit_to_r0;
  }
}

void JitArm11::FreeDispatchTable()
{
  JitArm11Memory::FreeTable(std::exchange(m_dispatch_table, nullptr));
}

JitArm11::Target JitArm11::FindRamArea(u32 address) const
{
  for (u32 i = 0; i < RAM_AREAS; ++i)
  {
    if (m_ram_areas[i].usable && address - m_ram_areas[i].address < m_ram_areas[i].size)
      return static_cast<Target>(i);
  }
  return Target::Anywhere;
}

bool JitArm11::BatsChanged() const
{
  if (!m_bat_snapshot_valid || m_dcache_snapshot != m_ppc_state.m_enable_dcache)
    return true;
  for (u32 i = 0; i < 8; ++i)
  {
    if (m_ppc_state.spr[SPR_DBAT0U + i] != m_bat_snapshot[i] ||
        m_ppc_state.spr[SPR_DBAT4U + i] != m_bat_snapshot[8 + i])
    {
      return true;
    }
  }
  return m_ppc_state.spr[SPR_HID4] != m_hid4_snapshot || m_ppc_state.spr[SPR_SDR] != m_sdr_snapshot;
}

void JitArm11::RebuildHostPageTable()
{
  DropJob();
  auto& memory = m_system.GetMemory();
  const PowerPC::BatTable& dbat = m_mmu.GetDBATTable();
  u8* const ram = memory.GetRAMForCode();
  u8* const exram = memory.GetEXRAMForCode();
  u8* const l1_cache = memory.GetL1Cache();
  const u32 ram_size = memory.GetRamSizeReal();
  const u32 exram_size = exram ? memory.GetExRamSizeReal() : 0;
  const u32 l1_cache_size = l1_cache ? memory.GetL1CacheSize() : 0;
  const bool usable = !m_ppc_state.m_enable_dcache;

  for (u32 page = 0; page < PowerPC::BAT_PAGE_COUNT; ++page)
  {
    const u32 entry = dbat[page];
    u32 value = NO_HOST_PAGE;
    if (usable && (entry & PowerPC::BAT_PHYSICAL_BIT) != 0)
    {
      const u32 physical = entry & PowerPC::BAT_RESULT_MASK;
      const u8* host = nullptr;
      if (ram && physical < ram_size)
        host = ram + physical;
      else if ((physical >> 28) == 0x1 && (physical & 0x0FFFFFFF) < exram_size)
        host = exram + (physical & 0x0FFFFFFF);
      else if ((physical >> 28) == 0xE && (physical & 0x0FFFFFFF) < l1_cache_size)
        host = l1_cache + (physical & 0x0FFFFFFF);
      // Fake VMEM stays on the slow path.
      if (host)
        value = reinterpret_cast<u32>(host) - (page << PowerPC::BAT_INDEX_SHIFT);
    }
    m_host_page_table[page] = value;
  }

  const std::array<RamArea, RAM_AREAS> old_areas = std::exchange(m_ram_areas, {});
  const auto set_area = [this](Target target, u32 address, u32 size, u32 real_size,
                               const u8* host) {
    if (!host)
      return;
    RamArea& area = m_ram_areas[static_cast<u32>(target)];
    area = {address, size, reinterpret_cast<u32>(host) - address, true};
    bool has_ended = false;
    for (u32 offset = 0; offset < real_size; offset += PowerPC::BAT_PAGE_SIZE)
    {
      const u32 page = m_host_page_table[(address + offset) >> PowerPC::BAT_INDEX_SHIFT];
      // Wii games don't map the end of MEM2, which belongs to IOS. They don't access it either, so
      // it doesn't matter that they could.
      if (target == Target::MEM2 && offset != 0 && page == NO_HOST_PAGE)
        has_ended = true;
      else if (has_ended || page != area.host_offset)
        area.usable = false;
    }
  };
  set_area(Target::MEM1, 0x80000000, memory.GetRamSize(), ram_size, ram);
  set_area(Target::MEM2, 0x90000000, memory.GetExRamSize(), exram_size, exram);
  for (const Target target : {Target::MEM1, Target::MEM2})
  {
    // Programs with a page table use virtual memory at addresses that may lead to something else in
    // the app's memory.
    RamArea& area = m_ram_areas[static_cast<u32>(target)];
    area.traps = area.usable && m_catches_aborts && m_ppc_state.spr[SPR_SDR] == 0 &&
                 HasOnlyItsOwnMemory(target, area);
  }
  m_same_addresses =
      std::ranges::any_of(m_ram_areas, &RamArea::usable) &&
      std::ranges::all_of(m_ram_areas, [](const RamArea& area) { return area.host_offset == 0; });
  if (m_ram_areas != old_areas)
    m_clear_requested = true;

  for (u32 i = 0; i < 8; ++i)
  {
    m_bat_snapshot[i] = m_ppc_state.spr[SPR_DBAT0U + i];
    m_bat_snapshot[8 + i] = m_ppc_state.spr[SPR_DBAT4U + i];
  }
  m_hid4_snapshot = m_ppc_state.spr[SPR_HID4];
  m_sdr_snapshot = m_ppc_state.spr[SPR_SDR];
  m_dcache_snapshot = m_ppc_state.m_enable_dcache;
  m_bat_snapshot_valid = true;
}

// --- Compiling ---

// Makes sure that there's this much free space for the next block, by erasing the oldest ones.
bool JitArm11::MakeRoom(CodeRing* ring, size_t size)
{
  if (size > ring->GetSize())
    return false;
  if (ring->GetFreeSpace() >= size)
    return true;

  const bool is_hot = ring == &m_hot_code;
  if (!ring->was_full)
  {
    NOTICE_LOG_FMT(DYNA_REC, "JitArm11: {} KiB of {}code; from now on, the oldest makes room",
                   ring->GetSize() / 1024, is_hot ? "hot " : "");
    ring->was_full = true;
  }

  // Not possible anymore once the blocks are gone.
  AssignSamples();

  // Erase some more than necessary, as making the changes visible takes about as long for many
  // blocks as for one.
  constexpr size_t EXTRA_ROOM = 0x10000;
  m_skip_redirects = true;
  while (ring->GetFreeSpace() < size ||
         (ring->oldest_block != ring->end && ring->GetFreeSpace() < size + EXTRA_ROOM))
  {
    if (ring->oldest_block == ring->end)
    {
      ring->last_block_end = ring->next_block;
      ring->next_block = ring->oldest_block = ring->begin;
    }
    else if (ring->oldest_block == ring->last_block_end)
    {
      ring->oldest_block = ring->end;
    }
    else
    {
      const BlockHeader& header = *GetHeader(ring->oldest_block);
      if (header.block && header.block->is_kept)
      {
        m_block_cache.EraseKeptBlock(*header.block);
      }
      else if (header.block)
      {
        // It has to prove once more that it's hot, or that it's worth compiling.
        if (is_hot)
          m_hot_blocks.erase(header.block->effectiveAddress);
        else
          CountRunsAgain(header.block->effectiveAddress);
        m_block_cache.EraseSingleBlock(*header.block);
      }
      ring->oldest_block = header.next;
    }
  }
  m_skip_redirects = false;
  return true;
}

// Nearly all blocks fit into the first of these, and any into the second.
constexpr size_t NORMAL_ROOM = 0x8000;
constexpr size_t LARGE_ROOM = 0x80000;

void JitArm11::Jit(u32 address)
{
  if (SConfig::GetInstance().bJITNoBlockCache)
    ClearCache();
  CompleteJob();

  const CompileScope compiling;
  CodeRing* const ring = BeginBlock(address);
  if (CompileBlock(address, ring, NORMAL_ROOM) || CompileBlock(address, ring, LARGE_ROOM))
    return;

  WARN_LOG_FMT(DYNA_REC, "JitArm11: flushing the code cache");
  ClearCache();
  if (CompileBlock(address, ring, ring->GetSize()))
    return;

  PanicAlertFmtT("JIT failed to find code space after a cache clear. This should never happen. "
                 "Please report this incident on the bug tracker. Dolphin will now exit.");
  std::exit(-1);
}

JitArm11::CompileScope::CompileScope()
    : m_scope(CpuProfile::Activity::Compile, COMPILING), m_start_time(Common::Timer::NowUs())
{
}

JitArm11::CompileScope::~CompileScope()
{
  s_compile_time.fetch_add(Common::Timer::NowUs() - m_start_time, std::memory_order_relaxed);
}

// Returns where the block goes.
JitArm11::CodeRing* JitArm11::BeginBlock(u32 address)
{
  ++m_compiled_blocks;
  AddStep(Step::Compile, address);
  m_is_hot = IsHot(address);
  if (m_is_hot)
    ++m_compiled_hot_blocks;
  else
    m_skipper.OnNewBlock();
  return m_is_hot ? &m_hot_code : &m_usual_code;
}

// Returns false if there wasn't enough room for the block's code.
bool JitArm11::CompileBlock(u32 address, CodeRing* ring, size_t room)
{
  switch (PrepareBlock(address, ring, room, false))
  {
  case Preparation::NoRoom:
    return false;
  case Preparation::Unreadable:
    // The address of an instruction could not be translated.
    m_ppc_state.npc = m_job.next_pc;
    m_ppc_state.Exceptions |= EXCEPTION_ISI;
    m_system.GetPowerPC().CheckExceptions();
    WARN_LOG_FMT(POWERPC, "ISI exception at {:#010x}", m_job.next_pc);
    return true;
  case Preparation::Done:
    break;
  }
  if (!DoJit(address, &m_job.block, m_job.next_pc))
    return false;
  FinishBlock();
  return true;
}

// Everything that compiled code depends on and the program may change at any time.
void JitArm11::ReadGuestState()
{
  std::ranges::copy(m_ppc_state.gpr, m_guest.gprs.begin());
  std::copy_n(&m_ppc_state.spr[SPR_GQR0], m_guest.gqrs.size(), m_guest.gqrs.begin());
  m_guest.msr.Hex = m_ppc_state.msr.Hex;
  m_guest.feature_flags = m_ppc_state.feature_flags;
  m_guest.has_quantized_access = HID2(m_ppc_state).LSQE;
  m_guest.has_data_cache = m_ppc_state.m_enable_dcache;
}

// The part of compiling a block that needs the emulated CPU to stand still at its start. All of
// this stays in m_job and the members that DoJit() uses.
JitArm11::Preparation JitArm11::PrepareBlock(u32 address, CodeRing* ring, size_t room,
                                             bool is_in_background)
{
  ReadGuestState();
  const auto it = m_format_notes.find(address);
  const FormatNotes notes = it != m_format_notes.end() ? it->second : FormatNotes{};
  m_guest.mixed_fprs = notes.mixed;
  m_guest.given_up_fprs = notes.given_up;
  m_is_in_background = is_in_background;
  if (is_in_background)
    m_guest.ps = m_ppc_state.ps;
  analyzer.SetInBackground(is_in_background);

  // The settings for games that don't work, and for finding out why, get simpler blocks.
  const bool follows_path = !m_is_compatible && !IsDebuggingEnabled() && !IsBranchWatchEnabled() &&
                            !bJITOff && !bJITIntegerOff && !bJITBranchOff;
  analyzer.SetShortSkips(follows_path ? &CanRunConditionally : nullptr);
  analyzer.SetPassesSystemCalls(!m_is_compatible && !IsDebuggingEnabled() && !bJITOff &&
                                !bJITSystemRegistersOff && IsSupervisorMode() &&
                                HasUsualSystemCallHandler());
  const u32 next_pc =
      follows_path ?
          analyzer.AnalyzeUsualPath(address, &code_block, &m_code_buffer,
                                    {.history = m_branch_history,
                                     .other_starts = m_hot_blocks,
                                     .trusts_returns = m_follows_convention,
                                     .passes_interrupt_switches = CanPassInterruptSwitches()}) :
          analyzer.Analyze(address, &code_block, &m_code_buffer, m_code_buffer.size());
  m_job.next_pc = next_pc;
  if (code_block.m_memory_exception)
    return Preparation::Unreadable;
  FindUnusualWaysBack();
  CheckCalls();
  // The way around that loop is known now. Its block may be older than that.
  if (code_block.m_leads_to_busy_wait && !IsHot(next_pc))
    MakeHot(next_pc);

  if (!MakeRoom(ring, room))
    return Preparation::NoRoom;
  m_job.ring = ring;
  m_job.begin = ring->next_block;
  SetCodePtr(m_job.begin + sizeof(BlockHeader), ring->oldest_block);
  m_may_trap = room <= MAX_ROOM_WITH_ACCESS_EXITS;

  JitBlock& b = m_job.block = JitBlock(IsProfilingEnabled());
  b.effectiveAddress = address;
  b.physicalAddress = TranslateCode(address).address;
  b.feature_flags = m_guest.feature_flags;
  b.fast_block_map_index = 0;
  b.near_begin = b.near_end = m_job.begin;
  return Preparation::Done;
}

// Comes after DoJit() for the block in m_job.
void JitArm11::FinishBlock()
{
  m_is_in_background = false;
  u8* const begin = m_job.begin;
  u8* const code_begin = begin + sizeof(BlockHeader);
  JitBlock* const b = m_block_cache.AddBlock(std::move(m_job.block));
  b->near_end = GetWritableCodePtr();

  CodeRing* const ring = m_job.ring;
  const size_t size =
      Common::AlignUp(static_cast<size_t>(b->near_end - begin), sizeof(BlockHeader));
  ring->next_block = std::min(begin + size, ring->oldest_block);
  *GetHeader(begin) = {.block = b, .next = ring->next_block};
  m_steady_unchecked |= m_unchecked_guests;
  NoteDoubles(b->effectiveAddress, b->double_operands | m_mixed_fprs);

  // Linking patches the new block's exits (flushed with the block) and other blocks' exits to it.
  // FlushCode takes care of those, and of the exits to blocks that made room for this one.
  m_new_block_begin = code_begin;
  m_new_block_end = b->near_end;
  m_block_cache.FinalizeBlock(*b, jo.enableBlocklink, code_block, m_code_buffer);
  m_new_block_begin = m_new_block_end = nullptr;
  FlushCode(code_begin, b->near_end);
  PrepareToKeep(b);
}

// --- On another core ---
//
// With a core to spare, most of the work for a block is done there, while the program goes on in
// the interpreter. There's one block at a time: PrepareBlock() runs when the emulated CPU is at its
// start, DoJit() on the other core, and FinishBlock() when this thread gets to it.
//
// DoJit() only reads what stays as it is: m_guest is a copy, and CompleteJob() or DropJob() comes
// before any change of the rest. Only the program's code and data are still the program's: if the
// code isn't the same afterwards, the block is dropped. (It isn't known to the block cache before
// that, which would erase it.)

void JitArm11::StartWorker()
{
  constexpr size_t STACK_SIZE = 96 * 1024;
  constexpr int PRIORITY = 0x2F;
  m_worker.Start([](void* jit) { static_cast<JitArm11*>(jit)->DoJob(); }, this, STACK_SIZE,
                 PRIORITY, Common::CTR::GetHelperCore());
}

bool JitArm11::CanCompileInBackground() const
{
  return m_worker.IsStarted() && m_interprets_first_runs && m_ppc_state.msr.IR &&
         m_ppc_state.msr.DR && !m_ppc_state.m_enable_dcache && m_ppc_state.spr[SPR_SDR] == 0 &&
         !jo.memcheck;
}

// For the block at pc. Returns false if it has to be compiled here.
bool JitArm11::StartJob(u32 address)
{
  const CompileScope compiling;
  CodeRing* const ring = BeginBlock(address);
  if (PrepareBlock(address, ring, NORMAL_ROOM, true) != Preparation::Done)
  {
    m_is_in_background = false;
    return false;
  }
  m_job.is_active = true;
  m_runs_meanwhile = 0;
  m_worker.Begin();
  return true;
}

// Runs on the other core.
void JitArm11::DoJob()
{
  const u64 start_time = Common::Timer::NowUs();
  m_job.is_complete = DoJit(m_job.block.effectiveAddress, &m_job.block, m_job.next_pc);
  if (m_job.is_complete)
    JitArm11Memory::CleanCode(m_job.begin + sizeof(BlockHeader), GetCodePtr());
  m_job.time = Common::Timer::NowUs() - start_time;
}

// The worker has to be done.
void JitArm11::FinishJob()
{
  const CompileScope compiling;
  m_job.is_active = false;
  m_background_time += m_job.time;
  const JitBlock& block = m_job.block;
  const u32 address = block.effectiveAddress;
  if (!m_job.is_complete || analyzer.HasCodeChanged())
  {
    // It needs more room, or the other core can't see the code as the emulated CPU does.
    m_block_for_here = address;
  }
  else if (!m_block_cache.HasBlock(block.physicalAddress, address, block.feature_flags))
  {
    FinishBlock();
    const u32 index = GetRunsIndex(address);
    m_runs[index].count = static_cast<u8>(GetMaxFirstRuns(index));
    ++m_background_blocks;
  }
  m_is_in_background = false;
}

void JitArm11::WaitForJob()
{
  if (m_worker.IsDone())
    return;
  const CpuProfile::Scope waiting(CpuProfile::Activity::Compile, WAITING);
  m_worker.Wait();
}

void JitArm11::CompleteJob()
{
  if (!m_job.is_active)
    return;
  WaitForJob();
  FinishJob();
}

void JitArm11::DropJob()
{
  if (!m_job.is_active)
    return;
  WaitForJob();
  m_job.is_active = false;
  m_is_in_background = false;
}

// For a block that's still in its first runs: so it may be done when they are over.
void JitArm11::CompileAhead(u32 address)
{
  constexpr u32 RUNS_AHEAD = 4;
  const u32 index = GetRunsIndex(address);
  if (!m_job.is_active && m_runs[index].count + RUNS_AHEAD >= GetMaxFirstRuns(index) &&
      address != m_block_for_here && CanCompileInBackground())
  {
    StartJob(address);
  }
}

// For a block without compiled code at pc.
void JitArm11::CompileOrInterpret(u32 address)
{
  if (m_job.is_active)
  {
    // That's about as long as it takes.
    constexpr u32 MAX_RUNS_MEANWHILE = 64;
    if (m_runs_meanwhile++ < MAX_RUNS_MEANWHILE)
      InterpretBlock();
    else
      CompleteJob();
    return;
  }
  if (HasToWatch(address))
  {
    WatchPath();
    return;
  }
  if (address != m_block_for_here && CanCompileInBackground() && StartJob(address))
  {
    InterpretBlock();
    return;
  }
  m_block_for_here = 0;
  Jit(address);
}

bool JitArm11::DoJit(u32 address, JitBlock* b, u32 next_pc)
{
  js.blockStart = address;
  js.compilerPC = address;
  js.op = m_code_buffer.data();
  js.downcountAmount = 0;
  js.numLoadStoreInst = 0;
  js.numFloatingPointInst = 0;
  js.curBlock = b;
  m_far_code.clear();
  m_access_exits.clear();
  m_exit_formats.clear();
  m_unchecked_guests = 0;
  m_block_ended = false;
  m_time_base_end = nullptr;

  AnalyzeBlock(next_pc);
  b->undefined_after_returns = GetUndefinedMask(m_changes & m_undefined);
  ReserveEntry();
  b->normalEntry = b->checked_entry = GetWritableCodePtr();
  InitRegCache();
  if (CompileCacheLoop())
  {
    m_block_ended = true;
  }
  else
  {
    CompileKnownLoop();
    EmitLoopEntry();
  }

  auto& cpu = m_system.GetCPU();
  auto& breakpoints = m_system.GetPowerPC().GetBreakPoints();
  for (u32 i = 0; i < code_block.m_num_instructions && !m_block_ended; ++i)
  {
    PPCAnalyst::CodeOp& op = m_code_buffer[i];
    js.op = &op;
    js.compilerPC = op.address;
    m_resume = {op.address, js.downcountAmount};
    js.instructionsLeft = (code_block.m_num_instructions - 1) - i;
    js.downcountAmount += op.opinfo->num_cycles;
    if (op.opinfo->flags & FL_LOADSTORE)
      ++js.numLoadStoreInst;
    if (op.opinfo->flags & FL_USE_FPU)
      ++js.numFloatingPointInst;
    BeginOp(i);

    if (m_info->conditional)
    {
      CompileConditional(op);
      continue;
    }

    if (m_info->hooked)
    {
      EmitFunctionCheck(op.address, m_resume.cycles);
      if (HandleFunctionHooking(op.address))
        break;
    }
    if (op.skip || m_info->merged)
      continue;

    if (IsDebuggingEnabled() && !cpu.IsStepping() && breakpoints.IsAddressBreakPoint(op.address))
      WriteCheckBreakpoint(op.address);

    if ((op.opinfo->flags & FL_USE_FPU) != 0 && !IsFPUOn())
    {
      EmitFPUUnavailable(op.address, js.downcountAmount);
      m_block_ended = true;
      break;
    }

    // Instructions that may raise a DSI or program exception go through the interpreter, followed
    // by an exception check.
    const bool check_exceptions = (jo.memcheck && (op.opinfo->flags & FL_LOADSTORE) != 0) ||
                                  (!op.canEndBlock && ShouldHandleFPExceptionForInstruction(&op));
    const bool is_native = !check_exceptions && CompileNative(op);
    if (!is_native)
      FallBackToInterpreter(op, check_exceptions);
    if (m_block_ended)
      break;

    if (m_steady_written != 0)
      EmitSteadyGuestUpdates(op.address + 4, js.downcountAmount);
    if (!is_native && MayChangeAssumptions(op.inst))
    {
      EmitPendingCompares(m_compares, m_regs);
      EmitSlowExit(m_regs, op.address + 4, js.downcountAmount);
      m_block_ended = true;
    }
  }

  m_regs.call = m_call_at_end;
  if (!m_block_ended && m_loops_at_end && m_in_loop)
    EmitLoopBack(js.downcountAmount, m_live_at_end);
  else if (!m_block_ended)
    EmitExit(m_regs, next_pc, js.downcountAmount, m_live_at_end);

  b->far_begin = GetWritableCodePtr();
  EmitFarCode();
  EmitEntry(b);
  if (!m_is_compatible && !HasWriteFailed())
    ScheduleMainPath(*b);
  EmitAccessExitTable(b->checked_entry);

  if (HasWriteFailed())
  {
    WARN_LOG_FMT(DYNA_REC, "JitArm11 ran out of space in the code region");
    return false;
  }
  return true;
}

void JitArm11::ScheduleMainPath(const JitBlock& b)
{
  const auto get_index = [&b](const u8* code) {
    return static_cast<u32>(code - b.checked_entry) / static_cast<u32>(sizeof(u32));
  };
  m_scheduled_accesses.clear();
  for (const AccessExit& access_exit : m_access_exits)
    m_scheduled_accesses.push_back({get_index(access_exit.access), get_index(access_exit.exit)});

  const std::span<u32> code{reinterpret_cast<u32*>(b.checked_entry), get_index(GetCodePtr())};
  const size_t main_count = get_index(b.far_begin);
  if (!m_is_hot)
  {
    m_scheduler.RunQuickly(code, main_count, m_scheduled_accesses);
    return;
  }

  m_scheduler.Run(code, main_count, m_scheduled_accesses);
  for (size_t i = 0; i < m_access_exits.size(); ++i)
    m_access_exits[i].access = b.checked_entry + m_scheduled_accesses[i].access * sizeof(u32);
}

// --- Block linking ---

// Without a target, it's a NOP.
void JitArm11::PatchBranch(u8* location, u32 opcode, const void* target)
{
  u32 instruction = NOP_INSTRUCTION;
  if (target)
  {
    // Always in range: the code region is only a few MiB.
    ASSERT(IsInBranchRange(location, target));
    const s32 distance = static_cast<s32>(reinterpret_cast<uintptr_t>(target) -
                                          (reinterpret_cast<uintptr_t>(location) + 8));
    instruction = opcode | ((static_cast<u32>(distance) >> 2) & 0x00FFFFFF);
  }
  std::memcpy(location, &instruction, sizeof(instruction));
  if (location < m_new_block_begin || location >= m_new_block_end)
    m_pending_patches.push_back(location);
}

void JitArm11::FlushCode(const u8* begin, const u8* end)
{
  JitArm11Memory::FlushCode(begin, end, m_pending_patches);
  m_pending_patches.clear();
}

void JitArm11::LinkExit(const JitBlock::LinkData& source, const JitBlock* dest)
{
  if (m_skip_patches)
    return;
  u8* const location = source.exitPtrs;
  if (source.call)
  {
    PatchBranch(location, BRANCH_WITH_LINK,
                dest ? dest->normalEntry - PUSH_CALL_ENTRY_SIZE : location + UNLINKED_CALL_OFFSET);
  }
  else if (source.return_point)
  {
    PatchBranch(location, BRANCH,
                dest ? dest->normalEntry : location + UNLINKED_RETURN_POINT_OFFSET);
  }
  else
  {
    const u8* entry = nullptr;
    if (dest)
    {
      // There's no need to check formats that are known here.
      const u32 unknown = dest->checked_fprs & ~source.known_fprs;
      const u32 wrong = dest->checked_fprs & (dest->double_fprs ^ source.double_fprs);
      entry = (unknown | wrong) == 0 ? dest->checked_entry : dest->normalEntry;
    }
    PatchBranch(location, BRANCH_IF_SLICE_LASTS, entry);
  }
}

void JitArm11::DestroyBlockEntry(const JitBlock& block)
{
  // (No generated code runs until MakeRoom's or EraseBlocks' changes are visible.)
  if (m_skip_patches || m_skip_redirects || block.near_begin == block.near_end)
    return;
  // Exits still linked to this block (unlinking is flushed lazily) now go on through the
  // dispatcher. That must be visible right away: the guest code may have changed.
  const auto redirect = [this, &block](u8* entry) {
    const s32 distance = static_cast<s32>(reinterpret_cast<uintptr_t>(m_dispatch_r0) -
                                          (reinterpret_cast<uintptr_t>(entry + 4) + 8));
    const std::array<u32, REDIRECT_WORDS> words = {
        0xE59F0000,  // ldr r0, [pc, #0] (the word after the branch)
        0xEA000000 | ((static_cast<u32>(distance) >> 2) & 0x00FFFFFF),  // b dispatch_r0
        Common::swap32(block.effectiveAddress),
    };
    std::memcpy(entry, words.data(), sizeof(words));
  };
  // The check between the two is longer than this. And every block has at least an exit, which is,
  // too.
  u8* const end = block.checked_entry + REDIRECT_WORDS * sizeof(u32);
  ASSERT(end <= block.near_end);
  redirect(block.checked_entry);
  if (block.normalEntry != block.checked_entry)
    redirect(block.normalEntry);
  FlushCode(block.normalEntry, end);
}

// --- Leaving a block ---

// All ways out of a block use BL, so that the log can say which one it was (see AddStep).

// The way out through the dispatcher or to C++: R0 = address, then on to target.
void JitArm11::EmitJumpWithAddress(u32 address, const u8* target)
{
  LDR(R0, PC, 0);  // the word after the branch
  BL(target);
  Write32(Common::swap32(address));
}

// On to an address if the timing slice does, by the flags of EmitSubtractCycles.
void JitArm11::EmitDispatch(u32 address)
{
  LDR(R0, PC, 0);  // the word after the branch
  BL(m_dispatch_indirect);
  Write32(Common::swap32(address));
}

// Changes the flags (GT: the timing slice goes on), R1 and R2.
void JitArm11::EmitSubtractCycles(u32 cycles)
{
  if ((m_guest.feature_flags & FEATURE_FLAG_PERFMON) != 0)
  {
    // Only while a program uses the performance monitor.
    constexpr u32 KEPT_REGS = 0x000F | BASE_REG_MASK;
    PUSH(KEPT_REGS);
    MOVI2R(R0, cycles);
    MOVI2R(R1, js.numLoadStoreInst);
    MOVI2R(R2, js.numFloatingPointInst);
    ADDI2R(R3, PPC_REG, static_cast<u32>(-PPC_BIAS), R3);
    EmitCall(reinterpret_cast<const void*>(&PowerPC::UpdatePerformanceMonitor));
    POP(KEPT_REGS);
  }
  Operand2 amount;
  if (!Operand2::TryImm(cycles, &amount))
  {
    MOVI2R(R1, cycles);
    amount = Op(R1);
  }
  SUBS(DOWNCOUNT_REG, DOWNCOUNT_REG, amount);
}

// PowerPCState gets what it doesn't have yet, and what's in the gather pipe is sent if there's
// a batch.
void JitArm11::EmitExitStores(const RegState& regs, const LiveSet& live)
{
  EmitStores(regs, live);
  if (regs.pipe_dirty)
    STR(BASE_REGS[regs.pipe_base], PPC_REG, PPCSTATE_OFF(gather_pipe_ptr));
  if (regs.pipe_unchecked == 0)
    return;
  EmitCompareWithBatch(EmitReadGatherPipePointer(regs.pipe_base, R1));
  BL(m_send_gather_pipe, CC_HS);
}

void JitArm11::EmitExit(const RegState& regs, u32 destination, u32 cycles, const LiveSet& live)
{
  EmitExitStores(regs, live);
  EmitEntriesForCalls(regs);
  EmitSubtractCycles(cycles);
  if (jo.enableBlocklink)
  {
    JitBlock::LinkData link{};
    link.exitPtrs = GetWritableCodePtr();
    link.exitAddress = destination;
    NoteExitFormats(regs, live.fprs, &link);
    js.curBlock->linkData.push_back(link);
    Write32(NOP_INSTRUCTION);  // "BGT <block>" once the destination block exists
  }
  // Not linked, or the slice is over.
  EmitDispatch(destination);
}

void JitArm11::EmitIdleExit(const RegState& regs, u32 destination, u32 cycles)
{
  EmitExitStores(regs, LIVE_ALL);
  EmitSubtractCycles(cycles);
  LDR(R0, PPC_REG, CTX_OFF(core_timing));
  EmitTimedCall(reinterpret_cast<const void*>(&IdleHelper));
  EmitJumpWithAddress(destination, m_end_idle_slice);
}

void JitArm11::EmitIndirectExit(const RegState& regs, u32 cycles)
{
  EmitExitStores(regs, LIVE_ALL);
  EmitEntriesForCalls(regs);
  EmitSubtractCycles(cycles);
  BL(m_dispatch_indirect);
}

// --- Calls and returns ---
//
// A call leaves an entry on the host's stack: the tag of its return address, and where the code
// after it is, which is LR after a BL. The function's return takes that entry. If it's for the
// address it returns to, it goes there without looking anything up, and the CPU, which keeps such
// a stack, too, knows in advance where to.
//
// If the entry is for something else, the return drops all of them and goes through the dispatcher.
// The same goes for the end of a slice, and whenever C++ takes over: so the entries never outlive
// the code they point at. (The code of a destroyed block stays until the next one is compiled, and
// where it goes on then leads to blocks or to the entries of destroyed ones, which redirect it.)

// The code after a call is only the right one for returns with the same feature flags. So calls and
// returns have those in the lowest bits of the tag, which addresses don't use.
u32 JitArm11::GetReturnTagBits(bool is_call) const
{
  const u32 unusual_flags = m_guest.feature_flags ^ USUAL_FEATURE_FLAGS;
  if (unusual_flags == 0)
    return 0;
  // Interrupt handlers run with the FPU off.
  if (unusual_flags == FEATURE_FLAG_MSR_FP)
    return 1;
  // Hardly ever used: these returns always go through the dispatcher.
  return is_call ? 2 : 3;
}

// LR and reg = the return address, then reg = its tag. Keeps the flags.
void JitArm11::EmitReturnAddress(const RegState& regs, u32 return_address, const LiveSet& live,
                                 Reg reg)
{
  MOVI2R(reg, return_address);
  if ((regs.dirty & live.regs & LiveGuest(GUEST_LR)) != 0)
    STR(reg, PPC_REG, GuestOffset(GUEST_LR));
  if (const u32 bits = GetReturnTagBits(true); bits != 0)
    ORR(reg, reg, Operand2::Imm(bits));
}

// Right after a call's BL, or after the call that comes next: the code goes on at return_address.
void JitArm11::EmitReturnPoint(u32 return_address)
{
  if (jo.enableBlocklink)
  {
    JitBlock::LinkData link{};
    link.exitPtrs = GetWritableCodePtr();
    link.exitAddress = return_address;
    link.return_point = true;
    js.curBlock->linkData.push_back(link);
  }
  B(GetCodePtr() + UNLINKED_RETURN_POINT_OFFSET);
  EmitJumpWithAddress(return_address, m_dispatch_r0);
}

// The calls that the block has followed have no entries. When it's left in one of the functions,
// that returns somewhere else, and finds an entry if this has put one there.
void JitArm11::EmitEntriesForCalls(const RegState& regs)
{
  if (regs.call == NO_CALL)
    return;
  FollowedCall& innermost = m_followed_calls[regs.call];
  if (innermost.entries_code)
  {
    BL(innermost.entries_code);
    return;
  }

  // The first exit has the code for those that come after it.
  constexpr Reg TAG_REG = R2;
  constexpr Reg BACK_REG = R3;
  BL(GetCodePtr() + 2 * sizeof(u32));
  const FixupBranch done = B();
  innermost.entries_code = GetCodePtr();
  MOV(BACK_REG, Op(LR));
  // The outermost call comes first.
  Common::SmallVector<u32, PPCAnalyst::ReturnTracker::MAX_DEPTH> return_addresses;
  for (s16 call = regs.call; call != NO_CALL; call = m_followed_calls[call].caller)
    return_addresses.push_back(m_followed_calls[call].return_address);
  for (size_t i = return_addresses.size(); i-- > 0;)
  {
    MOVI2R(TAG_REG, return_addresses[i] | GetReturnTagBits(true));
    BL(GetCodePtr() + UNLINKED_CALL_OFFSET);
    EmitReturnPoint(return_addresses[i]);
    PUSH((1U << TAG_REG) | LR_BIT);
  }
  BX(BACK_REG);
  SetJumpTarget(done);
}

void JitArm11::EmitCallExit(const RegState& regs, u32 destination, u32 return_address, u32 cycles,
                            const LiveSet& live)
{
  EmitExitStores(regs, {live.regs & ~LiveGuest(GUEST_LR), live.fprs});
  EmitEntriesForCalls(regs);
  EmitSubtractCycles(cycles);
  EmitReturnAddress(regs, return_address, live, R0);
  const FixupBranch slice_over = B(CC_LE);
  if (jo.enableBlocklink)
  {
    JitBlock::LinkData link{};
    link.exitPtrs = GetWritableCodePtr();
    link.exitAddress = destination;
    link.call = true;
    js.curBlock->linkData.push_back(link);
  }
  const u8* const unlinked_call = GetCodePtr() + UNLINKED_CALL_OFFSET;
  BL(unlinked_call);
  EmitReturnPoint(return_address);
  ASSERT(GetCodePtr() == unlinked_call || HasWriteFailed());
  PUSH(CALL_ENTRY_REGS);
  SetJumpTarget(slice_over);
  EmitDispatch(destination);
}

void JitArm11::EmitIndirectCallExit(const RegState& regs, u32 return_address, u32 cycles)
{
  EmitExitStores(regs, {LIVE_ALL.regs & ~LiveGuest(GUEST_LR), LIVE_ALL.fprs});
  EmitEntriesForCalls(regs);
  EmitSubtractCycles(cycles);
  EmitReturnAddress(regs, return_address, LIVE_ALL, R1);
  BL(m_dispatch_call);
  EmitReturnPoint(return_address);
}

void JitArm11::EmitReturnExit(const RegState& regs, u32 cycles, const LiveSet& live)
{
  Reg address = ReadStateGuest(regs, GUEST_LR, R0);
  if (((BASE_REG_MASK >> address) & 1) != 0)
  {
    MOV(R0, Op(address));
    address = R0;
  }
  // From here on, r12 and lr are for something else.
  LiveSet stored = live;
  for (u64 rest = regs.loaded & regs.dirty; rest != 0; rest &= rest - 1)
  {
    const u32 guest = static_cast<u32>(std::countr_zero(rest));
    if (regs.host[guest] >= static_cast<int>(CACHE_SIZE))
      stored.regs |= LiveGuest(guest);
  }
  EmitExitStores(regs, stored);
  EmitSubtractCycles(cycles);
  POP((1U << 2) | LR_BIT);
  Reg tag = address;
  if (const u32 bits = GetReturnTagBits(false); bits != 0)
  {
    tag = R1;
    ORR(tag, address, Operand2::Imm(bits));
  }
  // If the slice is over, the flags say "not equal". With exactly 0 cycles left they'd say "equal",
  // so the tag counts then too: the code goes on, and its next exit ends the slice.
  CMP(R2, Op(tag), CC_GE);
  // (The CPU's return stack is only for returns without a condition.)
  const FixupBranch elsewhere = B(CC_NE);
  BX(LR);
  AddFarCode(elsewhere, [this, address, regs, stored] {
    // Or somewhere else, where nobody knows what's needed.
    EmitStores(regs, LIVE_ALL & ~stored);
    if (address != R0)
      MOV(R0, Op(address));
    BL(m_dispatch_return);
  });
}

void JitArm11::EmitNpcExit(const RegState& regs, u32 cycles)
{
  EmitExitStores(regs, LIVE_ALL);
  EmitSubtractCycles(cycles);
  BL(m_dispatch_npc);
}

void JitArm11::EmitExceptionExit(const RegState& regs, u32 pc, u32 cycles)
{
  EmitExitStores(regs, LIVE_ALL);
  MOVI2R(R0, Common::swap32(pc));
  STR(R0, PPC_REG, PPCSTATE_OFF(pc));
  STR(R0, PPC_REG, PPCSTATE_OFF(npc));
  EmitSubtractCycles(cycles);
  LDR(R0, PPC_REG, CTX_OFF(power_pc));
  EmitTimedCall(reinterpret_cast<const void*>(&CheckExceptionsHelper));
  BL(m_dispatcher);
}

void JitArm11::EmitSlowExit(const RegState& regs, u32 resume_pc, u32 cycles)
{
  EmitExitStores(regs, LIVE_ALL);
  EmitSubtractCycles(cycles);
  EmitJumpWithAddress(resume_pc, m_exit_to_r0);
}

// --- Calls ---

void JitArm11::EmitCall(const void* function)
{
  SETEND(false);
  QuickCall(function);
  SETEND(true);
}

void JitArm11::EmitTimedCall(const void* function)
{
  SETEND(false);
  STR(DOWNCOUNT_REG, PPC_REG, PPCSTATE_OFF(downcount));
  QuickCall(function);
  LDR(DOWNCOUNT_REG, PPC_REG, PPCSTATE_OFF(downcount));
  SETEND(true);
}

void JitArm11::EmitPCForMessages(u32 pc)
{
  MOVI2R(R12, Common::swap32(pc));
  STR(R12, PPC_REG, PPCSTATE_OFF(pc));
}

void JitArm11::BeginCall(const KeptRegs& kept)
{
  if (kept.pipe_dirty)
    STR(BASE_REGS[kept.pipe_base], PPC_REG, PPCSTATE_OFF(gather_pipe_ptr));
  if (kept.bases)
    PUSH(BASE_REG_MASK);
  if (kept.fpr_count != 0)
    VPUSH(kept.first_fpr, kept.fpr_count);
}

void JitArm11::EndCall(const KeptRegs& kept)
{
  if (kept.fpr_count != 0)
    VPOP(kept.first_fpr, kept.fpr_count);
  if (kept.bases)
    POP(BASE_REG_MASK);
  if (kept.pipe_base >= 0)
    LDR(BASE_REGS[kept.pipe_base], PPC_REG, PPCSTATE_OFF(gather_pipe_ptr));
}

void JitArm11::StorePC(u32 pc, u32 npc)
{
  const u32 pc_value = Common::swap32(pc);
  MOVI2R(R0, pc_value);
  STR(R0, PPC_REG, PPCSTATE_OFF(pc));
  ADDI2R(R0, R0, Common::swap32(npc) - pc_value, R1);
  STR(R0, PPC_REG, PPCSTATE_OFF(npc));
}

bool JitArm11::IsFPUOn() const
{
  return (m_guest.feature_flags & FEATURE_FLAG_MSR_FP) != 0;
}

void JitArm11::EmitFPUUnavailable(u32 pc, u32 cycles)
{
  EmitPendingCompares(m_compares, m_regs);
  LDR(R0, PPC_REG, PPCSTATE_OFF(Exceptions));
  ORR(R0, R0, Operand2::Imm(Common::swap32(EXCEPTION_FPU_UNAVAILABLE)));
  STR(R0, PPC_REG, PPCSTATE_OFF(Exceptions));
  EmitExceptionExit(m_regs, pc, cycles);
}

void JitArm11::WriteCheckBreakpoint(u32 address)
{
  FlushRegs();
  ForgetBases();
  const KeptRegs kept = GetKeptRegs();
  BeginCall(kept);
  LDR(R0, PPC_REG, CTX_OFF(power_pc));
  MOVI2R(R1, address);
  EmitTimedCall(reinterpret_cast<const void*>(&CheckBreakpointHelper));
  EndCall(kept);
  CMP(R0, Operand2::Imm(0));
  AddFarCode(B(CC_NE), [this, regs = m_regs, cycles = js.downcountAmount] {
    EmitExitStores(regs, LIVE_ALL);
    EmitSubtractCycles(cycles);
    B(m_dispatcher_exit);  // pc is set
  });
}

void JitArm11::WriteHLECall(u32 address, u32 hook_index)
{
  FlushRegs();
  ForgetBases();
  LDR(R0, PPC_REG, CTX_OFF(system));
  MOVI2R(R1, address);
  MOVI2R(R2, hook_index);
  EmitTimedCall(reinterpret_cast<const void*>(&HLEHelper));
  ForgetRegs(LIVE_ALL);
  m_gqr_checked = 0;
}

bool JitArm11::HandleFunctionHooking(u32 address)
{
  const auto result = HLE::TryReplaceFunction(m_ppc_symbol_db, address, PowerPC::CoreMode::JIT);
  if (!result)
    return false;

  WriteHLECall(address, result.hook_index);

  if (result.type != HLE::HookType::Replace)
  {
    EmitSteadyGuestUpdates(address, js.downcountAmount);
    return false;
  }

  // To C++, which looks at the steady guest registers again.
  EmitExitStores(m_regs, LIVE_ALL);
  EmitSubtractCycles(js.downcountAmount + js.st.numCycles);
  LDR(R0, PPC_REG, PPCSTATE_OFF(npc));
  REV(R0, R0);
  BL(m_exit_to_r0);
  m_steady_written = 0;
  m_block_ended = true;
  return true;
}

// When the code finds XER[SO] set for the first time. All registers are in PowerPCState.
void JitArm11::EmitSummaryOverflowCall()
{
  LDR(R0, PPC_REG, CTX_OFF(jit));
  EmitCall(reinterpret_cast<const void*>(&SummaryOverflowHelper));
}

void JitArm11::EmitInterpreterCall(UGeckoInstruction inst, const GekkoOPInfo* info)
{
  const bool needs_downcount = !IsPureComputation(info);
  LDR(R0, PPC_REG, CTX_OFF(interpreter));
  MOVI2R(R1, inst.hex);
  SETEND(false);
  STR(R1, PPC_REG, CTX_OFF(mark.detail));
  MOV(R2, Operand2::Imm(static_cast<u32>(CpuProfile::Activity::Interpreter)));
  STR(R2, PPC_REG, CTX_OFF(mark.activity));
  if (needs_downcount)
    STR(DOWNCOUNT_REG, PPC_REG, PPCSTATE_OFF(downcount));
  QuickCall(reinterpret_cast<const void*>(Interpreter::GetInterpreterOp(inst)));
  MOV(R2, Operand2::Imm(static_cast<u32>(CpuProfile::Activity::Game)));
  STR(R2, PPC_REG, CTX_OFF(mark.activity));
  if (needs_downcount)
    LDR(DOWNCOUNT_REG, PPC_REG, PPCSTATE_OFF(downcount));
  SETEND(true);
}

void JitArm11::FallBackToInterpreter(const PPCAnalyst::CodeOp& op, bool check_exceptions)
{
  const Effects effects = m_info->effects;
  const u32 pc = op.address;
  const u32 cycles = js.downcountAmount;

  // The interpreter works on PowerPCState. It needs the registers the instruction uses, or all of
  // them if the program may go on somewhere else.
  FlushRegs(op.canEndBlock || check_exceptions ? LIVE_ALL : effects.in | effects.out);
  ForgetUnusedBases();
  ForgetUnusedFPRs();
  if (op.canEndBlock)
    StorePC(pc, pc + 4);
  const KeptRegs kept = GetKeptRegs();
  BeginCall(kept);
  EmitInterpreterCall(op.inst, op.opinfo);
  EndCall(kept);
  ForgetRegs(effects.out);
  m_gqr_checked &= ~WrittenGQRs(op.inst);
  if (!op.canEndBlock)
    EmitSingleGuard(static_cast<u32>(effects.out.fprs), pc + 4, cycles);

  if (!m_so_possible && MaySetSummaryOverflow(op.inst))
  {
    LDRB(R0, PPC_REG, PPCSTATE_OFF(xer_so_ov));
    TST(R0, Operand2::Imm(2));
    const SlowBranch overflow = BranchToSlow(CC_NE);
    AddFarCode(overflow.branch, [this, regs = overflow.regs, compares = m_compares, pc, cycles] {
      EmitPendingCompares(compares, regs);
      EmitExitStores(regs, LIVE_ALL);  // before the call, which doesn't keep all registers
      EmitSummaryOverflowCall();
      EmitSubtractCycles(cycles);
      EmitJumpWithAddress(pc + 4, m_exit_to_r0);
    });
  }

  if (check_exceptions)
  {
    LDR(R0, PPC_REG, PPCSTATE_OFF(Exceptions));
    TST(R0, Operand2::Imm(Common::swap32(EXCEPTION_DSI | EXCEPTION_PROGRAM)));
    const SlowBranch exception = BranchToSlow(CC_NE);
    AddFarCode(exception.branch, [this, regs = exception.regs, compares = m_compares, pc, cycles] {
      EmitPendingCompares(compares, regs);
      EmitExceptionExit(regs, pc, cycles);
    });
  }

  if (!op.canEndBlock)
    return;
  if (js.instructionsLeft == 0 || op.branchAction != PPCAnalyst::BranchAction::Normal)
  {
    EmitNpcExit(m_regs, cycles);
    m_block_ended = true;
    return;
  }
  // The analyzer went on past this conditional trap or branch. The interpreter left the next
  // address in npc: anything but pc + 4 ends the block.
  LDR(R0, PPC_REG, PPCSTATE_OFF(npc));
  MOVI2R(R1, Common::swap32(pc + 4));
  CMP(R0, Op(R1));
  const SlowBranch leaves = BranchToSlow(CC_NE);
  AddFarCode(leaves.branch, [this, regs = leaves.regs, cycles] { EmitNpcExit(regs, cycles); });
}

// --- Choosing the function that compiles an instruction ---

bool JitArm11::CompileNative(const PPCAnalyst::CodeOp& op)
{
  if (bJITOff)
    return false;

  const UGeckoInstruction inst = op.inst;
  if (m_info->cr_bit >= 0)
    return CompileReadCRBit(inst);
  switch (inst.OPCD)
  {
  case 7:   // mulli
  case 8:   // subfic
  case 10:  // cmpli
  case 11:  // cmpi
  case 12:  // addic
  case 13:  // addic.
  case 14:  // addi
  case 15:  // addis
  case 20:  // rlwimi
  case 21:  // rlwinm
  case 23:  // rlwnm
  case 24:  // ori
  case 25:  // oris
  case 26:  // xori
  case 27:  // xoris
  case 28:  // andi.
  case 29:  // andis.
    return !bJITIntegerOff && CompileInteger(inst);

  case 16:  // bc
  case 18:  // b
    return !bJITBranchOff && !IsBranchWatchEnabled() && CompileBranch(inst);

  case 17:  // sc
    return !bJITSystemRegistersOff && CompileSystemCall();

  case 19:
    switch (inst.SUBOP10)
    {
    case 16:   // bclr
    case 528:  // bcctr
      return !bJITBranchOff && !IsBranchWatchEnabled() && CompileBranch(inst);
    case 50:  // rfi
      return !bJITSystemRegistersOff && CompileRfi();
    case 150:  // isync: nothing to do
      return !bJITSystemRegistersOff;
    case 0:    // mcrf
    case 257:  // crand
    case 129:  // crandc
    case 449:  // cror
    case 417:  // crorc
    case 193:  // crxor
    case 225:  // crnand
    case 33:   // crnor
    case 289:  // creqv
      return !bJITSystemRegistersOff && CompileConditionLogic(inst);
    default:
      return false;
    }

  case 31:
    switch (inst.SUBOP10)
    {
    case 339:  // mfspr
    case 371:  // mftb
    case 467:  // mtspr
      return !bJITSystemRegistersOff && CompileSystemRegister(inst);
    case 19:  // mfcr
      return !bJITSystemRegistersOff && CompileMfcr(inst);
    case 144:  // mtcrf
      return !bJITSystemRegistersOff && CompileMtcrf(inst);
    case 83:  // mfmsr
      return !bJITSystemRegistersOff && CompileMfmsr(inst);
    case 146:  // mtmsr
      return !bJITSystemRegistersOff && CompileMtmsr(inst);
    case 598:  // sync
    case 854:  // eieio
    case 278:  // dcbt
    case 246:  // dcbtst
      // No-ops in the interpreter too.
      return !bJITSystemRegistersOff;
    case 1014:  // dcbz
      return !bJITLoadStoreOff && CompileDcbz(inst);
    case 54:  // dcbst
      return !bJITLoadStoreOff && CompileDcbst(inst);
    case 470:  // dcbi: the same, but not for user mode
      return !bJITLoadStoreOff && IsSupervisorMode() && CompileDcbst(inst);
    case 86:  // dcbf
      return !bJITLoadStoreOff && CompileDcbf(inst);
    case 534:  // lwbrx
    case 790:  // lhbrx
    case 662:  // stwbrx
    case 918:  // sthbrx
    case 23:   // lwzx
    case 55:   // lwzux
    case 87:   // lbzx
    case 119:  // lbzux
    case 279:  // lhzx
    case 311:  // lhzux
    case 343:  // lhax
    case 375:  // lhaux
    case 151:  // stwx
    case 183:  // stwux
    case 215:  // stbx
    case 247:  // stbux
    case 407:  // sthx
    case 439:  // sthux
      return !bJITLoadStoreOff && CompileLoadStore(inst);
    case 535:  // lfsx
    case 567:  // lfsux
    case 599:  // lfdx
    case 631:  // lfdux
    case 663:  // stfsx
    case 695:  // stfsux
    case 727:  // stfdx
    case 759:  // stfdux
    case 983:  // stfiwx
      return CompileFloatLoadStore(inst);
    default:
      return !bJITIntegerOff && CompileInteger(inst);
    }

  case 4:
    switch (inst.SUBOP6)
    {
    case 6:   // psq_lx
    case 7:   // psq_stx
    case 38:  // psq_lux
    case 39:  // psq_stux
      return CompilePairedLoadStore(inst);
    default:
      return CompilePaired(inst);
    }

  case 32:  // lwz
  case 33:  // lwzu
  case 34:  // lbz
  case 35:  // lbzu
  case 36:  // stw
  case 37:  // stwu
  case 38:  // stb
  case 39:  // stbu
  case 40:  // lhz
  case 41:  // lhzu
  case 42:  // lha
  case 43:  // lhau
  case 44:  // sth
  case 45:  // sthu
    return !bJITLoadStoreOff && CompileLoadStore(inst);

  case 46:  // lmw
  case 47:  // stmw
    return !bJITLoadStoreOff && CompileLoadStoreMultiple(inst);

  case 48:  // lfs
  case 49:  // lfsu
  case 50:  // lfd
  case 51:  // lfdu
  case 52:  // stfs
  case 53:  // stfsu
  case 54:  // stfd
  case 55:  // stfdu
    return CompileFloatLoadStore(inst);

  case 56:  // psq_l
  case 57:  // psq_lu
  case 60:  // psq_st
  case 61:  // psq_stu
    return CompilePairedLoadStore(inst);

  case 59:
  case 63:
    return CompileFloat(inst);

  default:
    return false;
  }
}

// --- Far code ---

void JitArm11::AddFarCode(const FixupBranch& branch, std::function<void()> emit)
{
  m_far_code.push_back({branch, std::move(emit)});
}

void JitArm11::EmitFarCode()
{
  // Far code may add more far code; index instead of iterating.
  for (size_t i = 0; i < m_far_code.size(); ++i)
  {
    SetJumpTarget(m_far_code[i].branch);
    const std::function<void()> emit = std::move(m_far_code[i].emit);
    emit();
  }
  m_far_code.clear();
}

void JitArm11::AddInterpreterFallback(const SlowBranch& slow, UGeckoInstruction inst)
{
  const u8* const done = MarkReturnPoint();
  AddFarCode(slow.branch, [this, before = slow.regs, after = m_regs, inst, info = js.op->opinfo,
                           changed = m_info->effects.out.regs, kept = GetKeptRegs(), done] {
    EmitStores(before, {LIVE_ALL_REGS, 0});
    BeginCall(kept);
    EmitInterpreterCall(inst, info);
    EndCall(kept);
    EmitReload(after, before, changed);
    B(done);
  });
}

// --- Housekeeping ---

void JitArm11::OnSummaryOverflow()
{
  CompleteJob();
  WARN_LOG_FMT(DYNA_REC, "JitArm11: the program uses XER[SO]");
  m_so_possible = true;
  m_clear_requested = true;
}

void JitArm11::EraseSingleBlock(const JitBlock& block)
{
  m_block_cache.EraseSingleBlock(block);
}

std::vector<JitBase::MemoryStats> JitArm11::GetMemoryStats() const
{
  return {{"free", {m_usual_code.GetFreeSpace(), 0.0}},
          {"free (hot)", {m_hot_code.GetFreeSpace(), 0.0}}};
}

std::size_t JitArm11::DisassembleNearCode(const JitBlock& block, std::ostream& stream) const
{
  stream << "N/A\n";
  return 0;
}

std::size_t JitArm11::DisassembleFarCode(const JitBlock& block, std::ostream& stream) const
{
  stream << "N/A\n";
  return 0;
}

void JitArm11::ClearCache()
{
  DropJob();
  AssignSamples();

  // All code goes away, so nothing needs unlinking.
  m_skip_patches = true;
  m_block_cache.Clear();
  m_skip_patches = false;
  m_pending_patches.clear();
  ClearCodeSpace();
  m_usual_code.Reset();
  m_hot_code.Reset();
  ClearDispatchTable();
  m_steady_unchecked = 0;
  m_clear_requested = false;
  RefreshConfig();
  Host_JitCacheInvalidation();
}

void JitArm11::ClearSafe()
{
  SetBlocksAside(true);
}
