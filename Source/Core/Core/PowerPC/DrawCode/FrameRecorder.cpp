// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/DrawCode/FrameRecorder.h"

#include <algorithm>
#include <memory>

#include "Common/CommonTypes.h"
#include "Common/Swap.h"
#include "Common/Timer.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/CPU.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SystemTimers.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PPCTables.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/CPMemory.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/FrameSkip.h"

namespace DrawCode
{
namespace
{
constexpr u32 INSTRUCTION_CACHE_SIZE = 512;
// All handlers of exceptions start below this.
constexpr u32 VECTORS_END = 0x3000;
// Where Nintendo's operating system keeps the address of its structure for the current thread, and
// where that has the thread's stack.
constexpr u32 OS_CURRENT_THREAD = 0x800000E4;
constexpr u32 OS_THREAD_STACK_END = 0x304;
constexpr u32 OS_THREAD_STACK_START = 0x308;

bool IsVector(u32 address)
{
  return address >= 0x100 && address < 0x1800 && (address & 0xFF) == 0;
}

// GPRs, FPRs, CR fields, CTR and the carry as a CallRecord counts them, but only those that a
// function doesn't have to restore.
u64 GetVolatileRegisters(const JitArm11::LiveSet& set)
{
  constexpr u32 VOLATILE_GPRS = 0x1FF9;     // all up to r12 but r1 and r2
  constexpr u32 VOLATILE_FPRS = 0x3FFF;     // f0 to f13
  constexpr u32 VOLATILE_CR_FIELDS = 0xE3;  // all but 2, 3 and 4
  const u32 fprs = static_cast<u32>(set.fprs | set.fprs >> 32);
  const u32 cr_fields = static_cast<u32>(set.regs >> JitArm11::GUEST_COUNT);
  u64 mask = static_cast<u32>(set.regs) & VOLATILE_GPRS;
  mask |= u64{fprs & VOLATILE_FPRS} << CallRecord::FIRST_FPR;
  mask |= u64{cr_fields & VOLATILE_CR_FIELDS} << CallRecord::FIRST_CR_FIELD;
  if ((set.regs & JitArm11::LiveGuest(JitArm11::GUEST_CTR)) != 0)
    mask |= u64{1} << CallRecord::CTR;
  if ((set.regs & JitArm11::LIVE_CA) != 0)
    mask |= u64{1} << CallRecord::CARRY;
  return mask;
}

// ps_sum0 and ps_sum1 set one half of a register, and the other half to that of C. If C is the same
// register, that half stays what it was. The usual functions for matrices and vectors do this with
// halves that nobody uses.
bool IsSumInPlace(UGeckoInstruction inst)
{
  return inst.OPCD == 4 && (inst.SUBOP5 == 10 || inst.SUBOP5 == 11) && inst.FC == inst.FD &&
         inst.FA != inst.FD && inst.FB != inst.FD;
}
}  // namespace

FrameRecorder::FrameRecorder(Core::System& system)
    : m_system(system), m_interpreter(system.GetInterpreter()),
      m_command_processor(system.GetCommandProcessor()), m_gp_fifo(system.GetGPFifo()),
      m_ppc_state(system.GetPPCState()), m_dbat_table(system.GetMMU().GetDBATTable()),
      m_instructions(INSTRUCTION_CACHE_SIZE), m_plain_blocks(NUM_PLAIN_BLOCKS),
      m_plain_ops(NUM_PLAIN_OPS), m_code_lines(NUM_CODE_LINES, NO_ADDRESS)
{
  auto& memory = system.GetMemory();
  m_record = std::make_unique<CallRecord>(CallRecord::MemoryAreas{
      .mem1 = memory.GetRAM(),
      .mem1_size = memory.GetRamSizeReal(),
      .mem2 = memory.GetEXRAM(),
      .mem2_size = memory.GetEXRAM() ? memory.GetExRamSizeReal() : 0,
      .locked_cache = memory.GetL1Cache(),
      .locked_cache_size = memory.GetL1CacheSize(),
  });
}

const char* FrameRecorder::Run()
{
  auto& core_timing = m_system.GetCoreTiming();
  const CPU::State* const state = m_system.GetCPU().GetStatePtr();
  // No game takes a second for a frame.
  const u64 last_tick = core_timing.GetTicks() + m_system.GetSystemTimers().GetTicksPerSecond();
  // The game stands still for this long at most.
  constexpr u64 MAX_TIME_MS = 8'000;
  const u64 start = Common::Timer::NowMs();

  m_gp_fifo.FastCheckGatherPipe();
  SelectOSThread();
  while (!m_is_done && !m_record->HasFailed() && Common::Timer::NowMs() - start < MAX_TIME_MS)
  {
    if (*state != CPU::State::Running)
      return "the game was stopped";
    if (core_timing.GetTicks() > last_tick)
      return "there are no frames";

    const u32 address = m_ppc_state.pc;
    core_timing.Advance();
    if (m_ppc_state.pc != address)
      OnInterrupt();
    while (!RunPlainly() && (!RunInstruction() || GoesOn()))
    {
    }
  }
  if (m_error)
    return m_error;
  if (m_num_frame_ends <= MIN_FRAMES)
    return m_record->HasFailed() ? "there's too much to remember" : "the frames take too long";
  return FindFrameEndFunction() ? nullptr : "it isn't clear when a frame ends";
}

// --- Memory ---

const u8* FrameRecorder::GetMemory(u32 physical_address, u32 size) const
{
  auto& memory = m_system.GetMemory();
  const auto get = [&](const u8* data, u32 start, u32 area_size) {
    const u32 offset = physical_address - start;
    return data && offset < area_size && area_size - offset >= size ? data + offset : nullptr;
  };
  if (const u8* const data = get(memory.GetRAM(), 0, memory.GetRamSizeReal()))
    return data;
  if (const u8* const data = get(memory.GetEXRAM(), 0x10000000, memory.GetExRamSizeReal()))
    return data;
  return get(memory.GetL1Cache(), 0xE0000000, memory.GetL1CacheSize());
}

u32 FrameRecorder::ReadWord(u32 address) const
{
  const u8* const data = GetMemory(GetPhysicalAddress(address));
  return data ? Common::swap32(data) : 0;
}

u32 FrameRecorder::GetStackPointer() const
{
  return GetPhysicalAddress(m_ppc_state.gpr[1]);
}

// --- Instructions ---

FrameRecorder::AccessInfo FrameRecorder::GetAccess(UGeckoInstruction inst)
{
  const u8 num_registers = static_cast<u8>(32 - inst.RD);
  // (0 means 32 bytes.)
  const u8 string_size = static_cast<u8>((inst.NB - 1) % 32 + 1);
  switch (inst.OPCD)
  {
  case 4:
    if (inst.SUBOP10 == 1014)  // dcbz_l
      return {Access::ClearLine, 32, true};
    if (inst.SUBOP6 == 6 || inst.SUBOP6 == 38)  // psq_lx, psq_lux
      return {Access::QuantizedLoad, 0, true};
    if (inst.SUBOP6 == 7 || inst.SUBOP6 == 39)  // psq_stx, psq_stux
      return {Access::QuantizedStore, 0, true};
    return {};
  case 31:
    switch (inst.SUBOP10)
    {
    case 87:   // lbzx
    case 119:  // lbzux
      return {Access::Load, 1, true};
    case 279:  // lhzx
    case 311:  // lhzux
    case 343:  // lhax
    case 375:  // lhaux
    case 790:  // lhbrx
      return {Access::Load, 2, true};
    case 20:   // lwarx
    case 23:   // lwzx
    case 55:   // lwzux
    case 534:  // lwbrx
    case 535:  // lfsx
    case 567:  // lfsux
      return {Access::Load, 4, true};
    case 599:  // lfdx
    case 631:  // lfdux
      return {Access::Load, 8, true};
    case 597:  // lswi
      return {Access::Load, string_size, false};
    case 215:  // stbx
    case 247:  // stbux
      return {Access::Store, 1, true};
    case 407:  // sthx
    case 439:  // sthux
    case 918:  // sthbrx
      return {Access::Store, 2, true};
    case 150:  // stwcx.
    case 151:  // stwx
    case 183:  // stwux
    case 662:  // stwbrx
    case 663:  // stfsx
    case 695:  // stfsux
    case 983:  // stfiwx
      return {Access::Store, 4, true};
    case 727:  // stfdx
    case 759:  // stfdux
      return {Access::Store, 8, true};
    case 725:  // stswi
      return {Access::Store, string_size, false};
    case 1014:  // dcbz
      return {Access::ClearLine, 32, true};
    default:
      return {};
    }
  case 32:  // lwz
  case 33:  // lwzu
  case 48:  // lfs
  case 49:  // lfsu
    return {Access::Load, 4, false};
  case 34:  // lbz
  case 35:  // lbzu
    return {Access::Load, 1, false};
  case 36:  // stw
  case 37:  // stwu
  case 52:  // stfs
  case 53:  // stfsu
    return {Access::Store, 4, false};
  case 38:  // stb
  case 39:  // stbu
    return {Access::Store, 1, false};
  case 40:  // lhz
  case 41:  // lhzu
  case 42:  // lha
  case 43:  // lhau
    return {Access::Load, 2, false};
  case 44:  // sth
  case 45:  // sthu
    return {Access::Store, 2, false};
  case 46:  // lmw
    return {Access::Load, static_cast<u8>(num_registers * 4), false};
  case 47:  // stmw
    return {Access::Store, static_cast<u8>(num_registers * 4), false};
  case 50:  // lfd
  case 51:  // lfdu
    return {Access::Load, 8, false};
  case 54:  // stfd
  case 55:  // stfdu
    return {Access::Store, 8, false};
  case 56:  // psq_l
  case 57:  // psq_lu
    return {Access::QuantizedLoad, 0, false};
  case 60:  // psq_st
  case 61:  // psq_stu
    return {Access::QuantizedStore, 0, false};
  default:
    return {};
  }
}

const FrameRecorder::Instruction& FrameRecorder::Decode(u32 address, u32 hex)
{
  Instruction& op = m_instructions[address / 4 % INSTRUCTION_CACHE_SIZE];
  if (op.address == address && op.inst.hex == hex)
    return op;

  op = {.address = address, .inst = UGeckoInstruction(hex)};
  const UGeckoInstruction inst = op.inst;
  op.access = GetAccess(inst);
  JitArm11::Effects effects = JitArm11::GetEffects(inst, PPCTables::GetOpInfo(inst, address));
  if (IsSumInPlace(inst))
    effects.in.fprs &= ~effects.out.fprs;
  op.reads = GetVolatileRegisters(effects.in);
  op.writes = GetVolatileRegisters(effects.out);

  switch (inst.OPCD)
  {
  case 19:
    // An operation of a CR bit with itself sets or clears it.
    if ((inst.SUBOP10 == 193 || inst.SUBOP10 == 289) && inst.CRBA == inst.CRBB)  // crxor, creqv
      op.reads = 0;
    break;
  case 31:
    // mfcr, mfspr: to restore the CR fields that have to be, or to save the state of a thread.
    if (inst.SUBOP10 == 19 || inst.SUBOP10 == 339)
      op.reads = 0;
    op.is_special = inst.SUBOP10 == 467 || inst.SUBOP10 == 210 || inst.SUBOP10 == 242 ||
                    inst.SUBOP10 == 235 || inst.SUBOP10 == 982;  // mtspr, mtsr, mtsrin, mullw, icbi
    break;
  case 32:  // lwz
    if (IsPivotCounter(address, inst))
      m_record->IgnoreWord(Translate(m_ppc_state.gpr[inst.RA] + inst.SIMM_16) / 4);
    op.moved_register = static_cast<u8>(inst.RD);
    break;
  case 36:  // stw
    op.moved_register = static_cast<u8>(inst.RD);
    break;
  case 48:  // lfs
  case 50:  // lfd
  case 52:  // stfs
  case 54:  // stfd
    op.moved_register = static_cast<u8>(CallRecord::FIRST_FPR + inst.RD);
    break;
  default:
    break;
  }
  // Only some registers are of interest, and compilers save them relative to the stack pointer.
  if (op.moved_register != NO_REGISTER &&
      (inst.RA != 1 || (((op.reads | op.writes) >> op.moved_register) & 1) == 0))
  {
    op.moved_register = NO_REGISTER;
  }
  return op;
}

// The function that sorts things in the library of Metrowerks' compiler has a counter that goes
// from -4 to 4. It decides which of the things it begins with, but in the end, they are sorted in
// any case. This is about the instruction that loads the counter.
bool FrameRecorder::IsPivotCounter(u32 address, UGeckoInstruction inst) const
{
  constexpr u32 SMALL_DATA_POINTER = 13;
  if (inst.RA != SMALL_DATA_POINTER)
    return false;
  // addi next, counter, 1; cmpwi next, 5; li next, -4
  constexpr u32 MAX_DISTANCE = 20;
  u32 next = 0;
  u32 num_found = 0;
  for (u32 i = 1; i <= MAX_DISTANCE && num_found < 3; ++i)
  {
    const UGeckoInstruction other(ReadWord(address + i * sizeof(UGeckoInstruction)));
    if (num_found == 0 && other.OPCD == 14 && other.RA == inst.RD && other.SIMM_16 == 1)
    {
      next = other.RD;
      ++num_found;
    }
    else if (num_found == 1 && other.OPCD == 11 && other.RA == next && other.SIMM_16 == 5)
    {
      ++num_found;
    }
    else if (num_found == 2 && other.OPCD == 14 && other.RA == 0 && other.RD == next &&
             other.SIMM_16 == -4)
    {
      ++num_found;
    }
  }
  return num_found == 3;
}

bool FrameRecorder::RunInstruction()
{
  const u32 address = m_ppc_state.pc;
  const u8* const code = GetMemory(m_ppc_state.msr.IR ? GetPhysicalAddress(address) : address);
  if (!code)
  {
    Fail("the game uses virtual memory");
    return true;
  }
  const Instruction& op = Decode(address, Common::swap32(code));
  u64 reads = op.reads;
  u64 writes = op.writes;
  m_record->StartInstruction(address);
  m_first_uncounted = address;
  CountInstructions(address + 4);
  if (HLE::HasHook(address, sizeof(UGeckoInstruction)))
  {
    // This runs the hook, and the instruction too unless the hook replaces the function.
    m_interpreter.RunUntilJump(1);
  }
  else
  {
    if (op.access.access != Access::None)
      OnMemoryAccess(op, &reads, &writes);
    if (op.is_special)
      BeforeSpecial(op.inst);
    for (; reads != 0; reads &= reads - 1)
      m_record->ReadRegister(std::countr_zero(reads));
    m_ppc_state.downcount -= m_interpreter.RunInstruction(op.inst);
    if (m_sends_data)
    {
      m_sends_data = false;
      const u8* const data = m_ppc_state.gather_pipe_base_ptr + m_pipe_size;
      OnGraphicsData(data, static_cast<u32>(m_ppc_state.gather_pipe_ptr - data));
    }
  }
  for (; writes != 0; writes &= writes - 1)
    m_record->WriteRegister(std::countr_zero(writes));
  if (m_ppc_state.pc == address + 4)
    return false;
  OnJump(op.inst, address);
  return true;
}

void FrameRecorder::OnMemoryAccess(const Instruction& op, u64* reads, u64* writes)
{
  const UGeckoInstruction inst = op.inst;
  const bool is_quantized =
      op.access.access == Access::QuantizedLoad || op.access.access == Access::QuantizedStore;
  const bool is_load =
      op.access.access == Access::Load || op.access.access == Access::QuantizedLoad;
  // Those with an update always have a base register.
  u32 address = inst.RA != 0 ? u32{m_ppc_state.gpr[inst.RA]} : 0;
  if (op.access.is_indexed)
    address += m_ppc_state.gpr[inst.RB];
  else if (is_quantized)
    address += static_cast<s32>(inst.SIMM_12);
  else if (inst.OPCD != 31)
    address += static_cast<s32>(inst.SIMM_16);

  u32 size = op.access.size;
  if (is_quantized)
  {
    const u32 index = op.access.is_indexed ? inst.Ix : inst.I;
    const bool is_single = (op.access.is_indexed ? inst.Wx : inst.W) != 0;
    m_record->Read(CallRecord::STATE_START + index);
    const UGQR gqr(m_ppc_state.spr[SPR_GQR0 + index]);
    const u32 type = static_cast<u32>(is_load ? gqr.ld_type.Value() : gqr.st_type.Value());
    size = (type < 4 ? 4 : type % 2 == 0 ? 1 : 2) * (is_single ? 1 : 2);
  }
  else if (op.access.access == Access::ClearLine)
  {
    address &= ~31;
  }

  const u32 physical_address = GetPhysicalAddress(address);
  if (GetMemory(physical_address))
  {
    const CallRecord::Word first = physical_address / 4;
    const CallRecord::Word last = (physical_address + size - 1) / 4;
    const bool is_own_stack =
        m_record->IsBelowStackPointer(first) && m_record->IsBelowStackPointer(last);
    if (is_own_stack && op.moved_register != NO_REGISTER)
    {
      for (CallRecord::Word word = first; word <= last; ++word)
      {
        const u32 index = word % CallRecord::PAGE_WORDS;
        if (is_load)
          m_record->MoveFromStack(op.moved_register, m_record->FindWriters(word - index)[index]);
        else if (u32* const writers = m_record->GetWriters(word - index))
          m_record->MoveToStack(op.moved_register, writers + index);
      }
      (is_load ? *writes : *reads) &= ~(u64{1} << op.moved_register);
      return;
    }
    if (is_load)
    {
      NoteLastRead(first);
      for (CallRecord::Word word = first; word <= last; ++word)
        m_record->Read(word, CallRecord::GetBytes(word * 4, physical_address, size));
      return;
    }
    m_loop.has_changed_memory |= !is_own_stack;
    for (CallRecord::Word word = first; word <= last; ++word)
      m_record->Write(word, CallRecord::GetBytes(word * 4, physical_address, size));
    return;
  }

  // Reading a hardware register doesn't change anything that matters. Neither does the EFB.
  if (is_load || (physical_address >= 0x08000000 && physical_address < 0x0C000000))
    return;
  m_loop.has_changed_memory = true;
  if ((physical_address & ~0xFFF) == GPFifo::GATHER_PIPE_PHYSICAL_ADDRESS)
  {
    // (If the instruction itself emptied the pipe, the data would be gone.)
    m_gp_fifo.FastCheckGatherPipe();
    m_sends_data = true;
    m_pipe_size = static_cast<u32>(m_ppc_state.gather_pipe_ptr - m_ppc_state.gather_pipe_base_ptr);
  }
  else
  {
    m_record->AddSideEffect(CallRecord::SideEffect::Hardware);
  }
}

// The instruction hasn't run yet.
void FrameRecorder::BeforeSpecial(UGeckoInstruction inst)
{
  switch (inst.SUBOP10)
  {
  case 235:  // mullw
    // Generators of random numbers have large factors.
    if (m_ppc_state.gpr[inst.RA] > 0xFFFF && m_ppc_state.gpr[inst.RB] > 0xFFFF)
      m_record->NoteMultiplication();
    break;
  case 467:  // mtspr
  {
    const u32 index = inst.SPRU << 5 | (inst.SPRL & 0x1F);
    const u32 value = m_ppc_state.gpr[inst.RS];
    if (index >= SPR_GQR0 && index < SPR_GQR0 + CallRecord::NUM_GQRS)
      m_record->SetStateWord(index - SPR_GQR0, value);
    else if (index == SPR_DMAL)
      OnTransfer(value);
    else if (index != SPR_LR && index != SPR_CTR && index != SPR_XER && index != SPR_SRR0 &&
             index != SPR_SRR1 && (index < SPR_SPRG0 || index > SPR_SPRG3) && index != SPR_HID0 &&
             index != SPR_DMAU)
    {
      m_record->AddSideEffect(CallRecord::SideEffect::SystemRegister);
      // It might be one that says where the memory is.
      ForgetPages();
      ForgetBlocks();
    }
    break;
  }
  case 982:  // icbi
    ForgetCode((inst.RA != 0 ? u32{m_ppc_state.gpr[inst.RA]} : 0) + m_ppc_state.gpr[inst.RB]);
    break;
  default:  // mtsr, mtsrin
    m_record->AddSideEffect(CallRecord::SideEffect::SystemRegister);
    break;
  }
}

// Between memory and the locked cache.
void FrameRecorder::OnTransfer(u32 dmal_value)
{
  const UReg_DMAU dmau(m_ppc_state.spr[SPR_DMAU]);
  const UReg_DMAL dmal(dmal_value);
  if (!dmal.DMA_T)
    return;
  u32 num_words = (dmau.DMA_LEN_U << 2 | dmal.DMA_LEN_L) * 8;
  if (num_words == 0)
    num_words = 128 * 8;
  const CallRecord::Word memory = GetPhysicalAddress(dmau.MEM_ADDR << 5) / 4;
  const CallRecord::Word cache = GetPhysicalAddress(dmal.LC_ADDR << 5) / 4;
  // Only whole lines can be copied. If the data ends somewhere in the last one, what comes after it
  // is left from something else that was in the cache before.
  constexpr u32 WORDS_PER_LINE = 8;
  const u32 num_certain_words = dmal.DMA_LD ? num_words : num_words - WORDS_PER_LINE;
  for (u32 i = 0; i < num_words; ++i)
  {
    const CallRecord::Word from = (dmal.DMA_LD ? memory : cache) + i;
    const CallRecord::Word to = (dmal.DMA_LD ? cache : memory) + i;
    if (i < num_certain_words)
    {
      m_record->Read(from);
      m_record->Write(to);
    }
    else
    {
      m_record->CopyDoubtfulWord(from, to);
    }
  }
  m_loop.has_changed_memory = true;
}

void FrameRecorder::OnJump(UGeckoInstruction inst, u32 address)
{
  const u32 target = m_ppc_state.pc;
  if (IsVector(target))
  {
    OnInterrupt();
    return;
  }
  if (inst.OPCD == 19 && inst.SUBOP10 == 50)  // rfi
  {
    OnReturnFromInterrupt(address);
    return;
  }

  const bool is_direct = inst.OPCD == 16 || inst.OPCD == 18;  // bc, b
  const bool is_branch = is_direct || inst.OPCD == 19;
  if (is_branch && inst.LK)
  {
    if (!SavesRegisters(target))
    {
      m_record->Call({.function = target,
                      .return_address = address + 4,
                      .stack_pointer = GetStackPointer(),
                      .through_pointer = !is_direct,
                      .interrupts_on = m_ppc_state.msr.EE != 0});
    }
    return;
  }
  m_record->ReturnTo(target, GetStackPointer(), m_ppc_state.msr.EE);
  if (is_direct && target <= address)
    OnLoop(target);
}

// Compilers have functions that save the registers for others, or get them back. They belong to
// those as if they were a part of them.
bool FrameRecorder::SavesRegisters(u32 function) const
{
  // Such a function gets the end of the other one's part of the stack in r11, where no other
  // function gets anything.
  const UGeckoInstruction inst(ReadWord(function));
  const bool is_access = inst.OPCD == 32 || inst.OPCD == 36 || inst.OPCD == 50 || inst.OPCD == 54;
  return is_access && inst.RA == 11 && inst.SIMM_16 < 0;  // lwz, stw, lfd, stfd
}

// If the program goes round in circles without changing anything, it waits for something.
void FrameRecorder::OnLoop(u32 target)
{
  // Most loops end soon.
  constexpr u32 MIN_ROUNDS = 16;
  const bool is_same_loop = m_loop.target == target && !m_loop.has_changed_memory;
  m_loop.target = target;
  m_loop.has_changed_memory = false;
  m_loop.num_rounds = is_same_loop ? m_loop.num_rounds + 1 : 0;
  if (m_loop.num_rounds < MIN_ROUNDS)
    return;
  bool is_waiting = m_loop.num_rounds > MIN_ROUNDS;
  const auto check = [&](u32 index, u32 value) {
    is_waiting &= m_loop.registers[index] == value;
    m_loop.registers[index] = value;
  };
  for (u32 i = 0; i < 32; ++i)
    check(i, m_ppc_state.gpr[i]);
  check(32, CTR(m_ppc_state));
  if (is_waiting)
    m_system.GetCoreTiming().Idle();
  else if (m_loop.num_rounds > MIN_ROUNDS)
    m_loop.num_rounds = 0;
}

// --- Threads ---

u32 FrameRecorder::GetOSThread() const
{
  const u8* const data = GetMemory(OS_CURRENT_THREAD & 0x3FFFFFFF);
  return data ? Common::swap32(data) : 0;
}

CallRecord::Stack FrameRecorder::FindStack(u32 os_thread) const
{
  const u32 stack_pointer = GetStackPointer();
  constexpr u32 MAX_SIZE = 0x100000;
  if (os_thread != 0)
  {
    const CallRecord::Stack stack{
        .start = GetPhysicalAddress(ReadWord(os_thread + OS_THREAD_STACK_START)),
        .end = GetPhysicalAddress(ReadWord(os_thread + OS_THREAD_STACK_END)),
    };
    if (stack.start < stack_pointer && stack.end >= stack_pointer &&
        stack.end - stack.start <= MAX_SIZE)
    {
      return stack;
    }
  }

  // Some other operating system: follow the frames up to the last one.
  constexpr u32 MIN_ROOM = 0x2000;
  constexpr u32 LAST_FRAME_SIZE = 0x40;
  u32 end = stack_pointer;
  for (u32 frame = m_ppc_state.gpr[1];;)
  {
    const u32 next = ReadWord(frame);
    if (next <= frame || next - frame > MAX_SIZE)
      break;
    frame = next;
    end = GetPhysicalAddress(frame);
  }
  return {.start = stack_pointer - MIN_ROOM, .end = end + LAST_FRAME_SIZE};
}

void FrameRecorder::SelectOSThread()
{
  const u32 os_thread = GetOSThread();
  const u32 stack_pointer = GetStackPointer();
  const auto known = std::ranges::find(m_os_threads, os_thread, &std::pair<u32, u32>::first);
  if (known != m_os_threads.end())
  {
    m_thread = known->second;
    m_record->SwitchThread(m_thread);
    const CallRecord::Stack stack = m_record->GetStack();
    // Another thread may have got the same structure.
    if (stack_pointer < stack.start || stack_pointer > stack.end)
      m_record->RestartThread(m_thread, FindStack(os_thread));
  }
  else
  {
    m_thread = m_record->AddThread(FindStack(os_thread));
    m_os_threads.emplace_back(os_thread, m_thread);
    m_record->SwitchThread(m_thread);
  }
  m_record->ReturnTo(m_ppc_state.pc, stack_pointer, m_ppc_state.msr.EE);
}

void FrameRecorder::OnInterrupt()
{
  if (m_num_interrupts == MAX_INTERRUPTS)
  {
    Fail("there are too many interrupts at once");
    return;
  }
  const CallRecord::Stack stack = m_record->GetStack();
  Interrupt& interrupt = m_interrupts[m_num_interrupts];
  // (The handler starts without address translation.)
  const u32 stack_pointer = Translate(m_ppc_state.gpr[1]);
  if (m_num_interrupts == m_num_interrupt_threads)
  {
    interrupt.thread = m_record->AddThread(stack, stack_pointer);
    ++m_num_interrupt_threads;
  }
  else
  {
    m_record->RestartThread(interrupt.thread, stack, stack_pointer);
  }
  ++m_num_interrupts;
  interrupt.interrupted_thread = m_thread;
  interrupt.os_thread = GetOSThread();
  interrupt.address = SRR0(m_ppc_state);
  interrupt.stack_pointer = m_ppc_state.gpr[1];
  m_thread = interrupt.thread;
  m_record->SwitchThread(m_thread);
}

void FrameRecorder::OnReturnFromInterrupt(u32 address)
{
  if (m_num_interrupts != 0)
  {
    const Interrupt& interrupt = m_interrupts[m_num_interrupts - 1];
    // (If the game was about to switch interrupts off, it starts over with that.)
    constexpr u32 MAX_DISTANCE = 16;
    const u32 distance = interrupt.address - m_ppc_state.pc;
    if (distance <= MAX_DISTANCE && interrupt.stack_pointer == m_ppc_state.gpr[1] &&
        interrupt.os_thread == GetOSThread())
    {
      --m_num_interrupts;
      m_thread = interrupt.interrupted_thread;
      m_record->SwitchThread(m_thread);
      return;
    }
    // The first part of a handler gets to the rest of it like this.
    if (address < VECTORS_END)
      return;
  }
  else
  {
    m_record->AddSideEffect(CallRecord::SideEffect::ThreadSwitch);
  }
  // The operating system goes on with another thread.
  m_num_interrupts = 0;
  SelectOSThread();
}

// --- Graphics commands ---

// The last instruction has put this into the gather pipe.
void FrameRecorder::OnGraphicsData(const u8* data, u32 size)
{
  if (!m_command_processor.IsLinkedToGatherPipe())
  {
    m_record->AddSideEffect(CallRecord::SideEffect::DisplayList);
  }
  else if (m_reader)
  {
    m_reader->Add(data, size);
    if (m_reader->HasFailed())
      Fail("the graphics commands make no sense");
    else if (m_reader->IsFrameEnd())
      OnFrameEnd();
  }
  else if (IsCopyToScreen(data, size))
  {
    // From here on, it's known where each command starts.
    m_gp_fifo.FastCheckGatherPipe();
    m_system.GetFifo().FlushGpu(FrameSkip::CpuWait::InStep);
    IgnoreLibraryState();
    for (u32 i = 0; i < CallRecord::NUM_GQRS; ++i)
      m_record->SetStateWord(i, m_ppc_state.spr[SPR_GQR0 + i]);
    m_reader = std::make_unique<CommandReader>(
        *m_record, g_main_cp_state,
        [this](u32 address, u32 length) { return GetMemory(address, length); });
    OnFrameEnd();
  }
}

// While it isn't known yet where commands start: the library's function always sends the address
// for the picture and the command for the copy one after the other.
bool FrameRecorder::IsCopyToScreen(const u8* data, u32 size)
{
  for (u32 i = 0; i < size; ++i)
  {
    std::ranges::rotate(m_last_data, m_last_data.begin() + 1);
    m_last_data.back() = data[i];
  }
  constexpr u8 LOAD_BP_REG = 0x61;
  constexpr u8 COPY_TO_XFB = 0x40;
  return m_last_data[0] == LOAD_BP_REG && m_last_data[1] == BPMEM_EFB_ADDR &&
         m_last_data[5] == LOAD_BP_REG && m_last_data[6] == BPMEM_TRIGGER_EFB_COPY &&
         (m_last_data[8] & COPY_TO_XFB) != 0;
}

// Nintendo's graphics library remembers what it has set the GPU to. If a function is skipped, its
// changes to that are missing as well as its commands, so everything still fits together. The
// function that sends the last command has just read it from there.
void FrameRecorder::IgnoreLibraryState()
{
  constexpr u32 SIZE_BEFORE = 0x240;
  constexpr u32 SIZE_AFTER = 0x400;
  for (const CallRecord::Word word : m_last_reads)
  {
    const u8* const data = GetMemory(word * 4);
    if (word >= SIZE_BEFORE / 4 && data && std::equal(data, data + 4, m_last_data.begin() + 6))
      m_record->IgnoreWords(word - SIZE_BEFORE / 4, (SIZE_BEFORE + SIZE_AFTER) / 4);
  }
}

void FrameRecorder::OnFrameEnd()
{
  // (At first, the functions that were running already aren't known.)
  const u16 path = m_record->GetPath();
  if (m_num_frame_ends > 1 && path != m_frame_end_path)
    Fail("the frames end in different functions");
  m_frame_end_path = path;
  CountInstructions(m_record->GetPC() + 4);
  m_record->StartFrame();
  ForgetPages();
  ++m_num_frame_ends;
  m_is_done |= m_num_frame_ends > NUM_FRAMES;
}

// The one that has sent the command may have done so for something that isn't the end of a frame as
// well, so it can also be one that has called it.
bool FrameRecorder::FindFrameEndFunction()
{
  const std::vector<CallRecord::Path>& paths = m_record->GetPaths();
  for (u16 end = m_frame_end_path; paths[end].function != 0; end = paths[end].parent)
  {
    u32 num_calls = 0;
    bool draws = false;
    for (const CallRecord::Path& path : paths)
    {
      if (path.function != paths[end].function)
        continue;
      num_calls += path.calls;
      draws |= (path.flags & CallRecord::DRAWS) != 0;
    }
    // Whatever it draws would be a part of another frame.
    if (draws)
      return false;
    if (num_calls == GetNumFrames())
    {
      m_frame_end_function = paths[end].function;
      return true;
    }
  }
  return false;
}
}  // namespace DrawCode
