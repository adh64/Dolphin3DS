// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Nearly all of a program are a few kinds of instructions, whose loads and stores are somewhere in
// the RAM or go to the gather pipe. While a game is being watched, it stands still for whoever
// plays it, so they shouldn't take longer than necessary. RunInstruction() is there for all others.

#include "Core/PowerPC/DrawCode/FrameRecorder.h"

#include <algorithm>
#include <bit>
#include <cstring>

#include "Common/Align.h"
#include "Common/CommonTypes.h"
#include "Common/Inline.h"
#include "Common/Swap.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/GPFifo.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/Interpreter/Interpreter_FPUtils.h"
#include "Core/PowerPC/PPCTables.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

namespace DrawCode
{
namespace
{
u64 ByteSwap(u64 value)
{
  return Common::swap64(value);
}
u32 ByteSwap(u32 value)
{
  return Common::swap32(value);
}
u16 ByteSwap(u16 value)
{
  return Common::swap16(value);
}
u8 ByteSwap(u8 value)
{
  return value;
}

// Fills one of the lists of a PlainInstruction. Returns false if there are too many.
bool GetRegisters(u64 mask, u8 none, CallRecord::RegisterList* registers)
{
  if (std::popcount(mask) > static_cast<int>(registers->size()))
    return false;
  for (u8& reg : *registers)
  {
    reg = mask != 0 ? static_cast<u8>(std::countr_zero(mask)) : none;
    mask &= mask - 1;
  }
  return true;
}
}  // namespace

// --- Looking at instructions ---

// Whether the CPU is in the state that games usually run in.
bool FrameRecorder::CanRunPlainly() const
{
  const auto& hid2 = HID2(m_ppc_state);
  return m_ppc_state.msr.DR && m_ppc_state.msr.IR && hid2.PSE && hid2.LSQE &&
         MMCR0(m_ppc_state).Hex == 0 && MMCR1(m_ppc_state).Hex == 0 && !m_ppc_state.m_enable_dcache;
}

DOLPHIN_FORCE_INLINE FrameRecorder::PlainInstruction*
FrameRecorder::FindPlainInstruction(u32 address)
{
  const u32 line_address = Common::AlignDown(address, LINE_SIZE);
  const u32 index = address / LINE_SIZE % NUM_LINES;
  PlainInstruction* const line = &m_plain_instructions[index * LINE_INSTRUCTIONS];
  if (m_line_addresses[index] != line_address)
  {
    m_line_addresses[index] = line_address;
    ReadLine(line_address, line);
  }
  return line + address % LINE_SIZE / sizeof(UGeckoInstruction);
}

void FrameRecorder::ReadLine(u32 line_address, PlainInstruction* line)
{
  const u8* const code = GetMemory(GetPhysicalAddress(line_address), LINE_SIZE);
  for (u32 i = 0; i < LINE_INSTRUCTIONS; ++i)
  {
    line[i].inst.hex = code ? Common::swap32(code + i * sizeof(UGeckoInstruction)) : 0;
    line[i].kind = PlainKind::Unknown;
  }
}

void FrameRecorder::ForgetLine(u32 address)
{
  u32& line_address = m_line_addresses[address / LINE_SIZE % NUM_LINES];
  if (line_address == Common::AlignDown(address, LINE_SIZE))
    line_address = NO_ADDRESS;
}

FrameRecorder::PlainKind FrameRecorder::GetPlainKind(UGeckoInstruction inst,
                                                     const GekkoOPInfo& info)
{
  constexpr u32 MFCR = 19;
  constexpr u32 MFMSR = 83;
  constexpr u32 MULLW = 235;
  constexpr u32 DCBZ = 1014;
  constexpr u32 PSQ_L = 56;
  constexpr u32 PSQ_ST = 60;
  switch (info.type)
  {
  case OpType::Integer:
    return inst.OPCD == 31 && inst.SUBOP10 == MULLW ? PlainKind::Multiply : PlainKind::Integer;
  case OpType::CR:
    return PlainKind::Integer;
  case OpType::System:
    return inst.OPCD == 31 && (inst.SUBOP10 == MFCR || inst.SUBOP10 == MFMSR) ?
               PlainKind::Integer :
               PlainKind::Different;
  case OpType::SPR:
  {
    const u32 index = inst.SPRU << 5 | (inst.SPRL & 0x1F);
    return index == SPR_LR || index == SPR_CTR || index == SPR_XER ? PlainKind::Integer :
                                                                     PlainKind::Different;
  }
  case OpType::SystemFP:
  case OpType::SingleFP:
  case OpType::DoubleFP:
  case OpType::PS:
    return PlainKind::FloatingPoint;
  case OpType::Branch:
    return PlainKind::Branch;
  case OpType::DataCache:
    return inst.SUBOP10 == DCBZ ? PlainKind::Different : PlainKind::CacheLine;
  case OpType::LoadPS:
    return inst.OPCD == PSQ_L ? PlainKind::LoadPair : PlainKind::Different;
  case OpType::StorePS:
    return inst.OPCD == PSQ_ST ? PlainKind::StorePair : PlainKind::Different;
  case OpType::Load:
  case OpType::Store:
  case OpType::LoadFP:
  case OpType::StoreFP:
    break;
  default:
    return PlainKind::Different;
  }

  switch (GetLoadStoreOpcode(inst) & ~1)
  {
  case 32:
    return PlainKind::LoadWord;
  case 34:
    return PlainKind::LoadByte;
  case 36:
    return PlainKind::StoreWord;
  case 38:
    return PlainKind::StoreByte;
  case 40:
    return PlainKind::LoadHalf;
  case 42:
    return PlainKind::LoadSignedHalf;
  case 44:
    return PlainKind::StoreHalf;
  case 48:
    return PlainKind::LoadFloat;
  case 50:
    return PlainKind::LoadDouble;
  case 52:
    return PlainKind::StoreFloat;
  case 54:
    return PlainKind::StoreDouble;
  default:
    return PlainKind::Different;
  }
}

void FrameRecorder::Decode(u32 address, PlainInstruction* op)
{
  op->kind = PlainKind::Different;
  const UGeckoInstruction inst = op->inst;
  if (HLE::HasHook(address, sizeof(UGeckoInstruction)))
    return;
  const GekkoOPInfo* const info = PPCTables::GetOpInfo(inst, address);
  const PlainKind kind = GetPlainKind(inst, *info);
  if (kind == PlainKind::Different)
    return;

  const Instruction& instruction = Decode(address, inst.hex);
  op->may_move = instruction.moved_register != NO_REGISTER;
  op->moved_register = instruction.moved_register;
  const u64 others = op->may_move ? ~(u64{1} << op->moved_register) : ~u64{0};
  if (!GetRegisters(instruction.reads & others, CallRecord::READS_NOTHING, &op->reads) ||
      !GetRegisters(instruction.writes & others, CallRecord::WRITES_NOTHING, &op->writes))
  {
    return;
  }
  const bool is_pair = kind == PlainKind::LoadPair || kind == PlainKind::StorePair;
  op->is_indexed = instruction.access.is_indexed;
  op->is_update = !is_pair && (GetLoadStoreOpcode(inst) & 1) != 0;
  op->offset = static_cast<s16>(is_pair ? s32{inst.SIMM_12} : s32{inst.SIMM_16});
  op->cycles = static_cast<u8>(info->num_cycles);
  op->function = Interpreter::GetInterpreterOp(inst);
  op->kind = kind;
}

// --- Memory ---

void FrameRecorder::ForgetPages()
{
  m_pages.fill({});
  m_num_record_pages = m_record->GetNumPages();
}

// Returns nullptr if there's neither memory nor the gather pipe, or if the record is full.
const FrameRecorder::Page* FrameRecorder::FindPage(u32 page_address, bool is_store)
{
  const u32 physical_address = GetPhysicalAddress(page_address);
  Page& page = m_pages[page_address / PAGE_SIZE % NUM_PAGES];
  if (physical_address == GPFifo::GATHER_PIPE_PHYSICAL_ADDRESS)
  {
    page = {.store_address = page_address};
    return is_store ? &page : nullptr;
  }
  const u8* const data = GetMemory(physical_address, PAGE_SIZE);
  if (!data)
    return nullptr;
  const CallRecord::Word first_word = physical_address / 4;
  u32* const writers =
      is_store ? m_record->GetWriters(first_word) : m_record->FindWriters(first_word);
  if (!writers)
    return nullptr;
  // Another address may stand for the same memory. It wouldn't know about these writers.
  if (m_record->GetNumPages() != m_num_record_pages)
    ForgetPages();
  page = {
      .load_address = page_address,
      .store_address = is_store ? page_address : NO_ADDRESS,
      .data = const_cast<u8*>(data),
      .writers = writers,
      .first_word = first_word,
  };
  return &page;
}

DOLPHIN_FORCE_INLINE u32 FrameRecorder::GetAccessAddress(const PlainInstruction& op) const
{
  const u32 base = op.inst.RA != 0 ? u32{m_ppc_state.gpr[op.inst.RA]} : 0;
  return base + (op.is_indexed ? u32{m_ppc_state.gpr[op.inst.RB]} : static_cast<u32>(op.offset));
}

template <typename T, typename SetRegister>
DOLPHIN_FORCE_INLINE bool FrameRecorder::Load(const PlainInstruction& op, SetRegister set_register)
{
  const u32 address = GetAccessAddress(op);
  const Page* page = &m_pages[address / PAGE_SIZE % NUM_PAGES];
  if (page->load_address != Common::AlignDown(address, PAGE_SIZE))
  {
    page = FindPage(Common::AlignDown(address, PAGE_SIZE), false);
    if (!page)
      return false;
  }
  const u32 offset = address % PAGE_SIZE;
  constexpr u32 NUM_WORDS = sizeof(T) > sizeof(u32) ? 2 : 1;
  if (offset % 4 + sizeof(T) > NUM_WORDS * 4 || offset / 4 + NUM_WORDS > CallRecord::PAGE_WORDS)
    return false;

  const u32* const writers = page->writers + offset / 4;
  const CallRecord::Word word = page->first_word + offset / 4;
  if (op.may_move && m_record->IsBelowStackPointer(word) &&
      m_record->IsBelowStackPointer(word + NUM_WORDS - 1))
  {
    for (u32 i = 0; i < NUM_WORDS; ++i)
      m_record->MoveFromStack(op.moved_register, writers[i]);
  }
  else
  {
    if (!m_reader)
      m_last_reads[m_num_reads++ % m_last_reads.size()] = word;
    for (u32 i = 0; i < NUM_WORDS; ++i)
      m_record->Read(word + i, writers[i]);
    if (op.may_move)
      m_record->WriteRegister(op.moved_register);
  }
  T value;
  std::memcpy(&value, page->data + offset, sizeof(T));
  set_register(ByteSwap(value));
  if (op.is_update)
    m_ppc_state.gpr[op.inst.RA] = address;
  return true;
}

template <typename T>
DOLPHIN_FORCE_INLINE bool FrameRecorder::Store(const PlainInstruction& op, T value)
{
  const u32 address = GetAccessAddress(op);
  const Page* page = &m_pages[address / PAGE_SIZE % NUM_PAGES];
  if (page->store_address != Common::AlignDown(address, PAGE_SIZE))
  {
    page = FindPage(Common::AlignDown(address, PAGE_SIZE), true);
    if (!page)
      return false;
  }
  if (!page->data)
  {
    if (op.may_move)
      m_record->ReadRegister(op.moved_register);
    SendToGatherPipe(value);
    if (op.is_update)
      m_ppc_state.gpr[op.inst.RA] = address;
    return true;
  }
  const u32 offset = address % PAGE_SIZE;
  constexpr u32 NUM_WORDS = sizeof(T) > sizeof(u32) ? 2 : 1;
  if (offset % 4 + sizeof(T) > NUM_WORDS * 4 || offset / 4 + NUM_WORDS > CallRecord::PAGE_WORDS)
    return false;

  u32* const writers = page->writers + offset / 4;
  const CallRecord::Word word = page->first_word + offset / 4;
  const bool is_own_stack =
      m_record->IsBelowStackPointer(word) && m_record->IsBelowStackPointer(word + NUM_WORDS - 1);
  if (is_own_stack && op.may_move)
  {
    for (u32 i = 0; i < NUM_WORDS; ++i)
      m_record->MoveToStack(op.moved_register, writers + i);
  }
  else
  {
    m_loop.has_changed_memory |= !is_own_stack;
    if (op.may_move)
      m_record->ReadRegister(op.moved_register);
    for (u32 i = 0; i < NUM_WORDS; ++i)
      m_record->Write(word + i, writers + i);
  }
  value = ByteSwap(value);
  std::memcpy(page->data + offset, &value, sizeof(T));
  if (op.is_update)
    m_ppc_state.gpr[op.inst.RA] = address;
  return true;
}

template <typename T>
void FrameRecorder::SendToGatherPipe(T value)
{
  m_loop.has_changed_memory = true;
  u8* const data = m_ppc_state.gather_pipe_ptr;
  value = ByteSwap(value);
  std::memcpy(data, &value, sizeof(T));
  m_ppc_state.gather_pipe_ptr = data + sizeof(T);
  OnGraphicsData(data, sizeof(T));
  if (m_ppc_state.gather_pipe_ptr - m_ppc_state.gather_pipe_base_ptr >=
      static_cast<ptrdiff_t>(GPFifo::GATHER_PIPE_BATCH_SIZE))
  {
    m_system.GetGPFifo().FastCheckGatherPipe();
  }
}

bool FrameRecorder::HasFloats(const PlainInstruction& op) const
{
  const UGQR gqr(m_ppc_state.spr[SPR_GQR0 + op.inst.I]);
  // (Everything below the smallest type of integers.)
  return (op.kind == PlainKind::LoadPair ? gqr.ld_type : gqr.st_type) < QUANTIZE_U8;
}

// --- Running them ---

bool FrameRecorder::RunPlainly()
{
  if (!CanRunPlainly())
    return false;
  if (m_record->GetNumPages() != m_num_record_pages)
    ForgetPages();

  auto& interpreter = m_system.GetInterpreter();
  CallRecord& record = *m_record;
  PowerPC::PowerPCState& ppc_state = m_ppc_state;
  auto& gpr = ppc_state.gpr;
  auto& ps = ppc_state.ps;
  const bool can_use_fprs = ppc_state.msr.FP;
  u32 address = ppc_state.pc;
  m_first_uncounted = address;
  PlainInstruction* op = FindPlainInstruction(address);

  while (true)
  {
    if (op->kind <= PlainKind::Different)
    {
      if (op->kind == PlainKind::Different)
        break;
      Decode(address, op);
      continue;
    }

    record.StartInstruction(address);
    record.ReadRegisters(op->reads);

    const UGeckoInstruction& inst = op->inst;
    bool is_done = true;
    switch (op->kind)
    {
    case PlainKind::Multiply:
      // Generators of random numbers have large factors.
      if (gpr[inst.RA] > 0xFFFF && gpr[inst.RB] > 0xFFFF)
        record.NoteMultiplication();
      [[fallthrough]];
    case PlainKind::Integer:
      op->function(interpreter, inst);
      break;
    case PlainKind::FloatingPoint:
      is_done = can_use_fprs;
      if (is_done)
        op->function(interpreter, inst);
      break;

    case PlainKind::Branch:
      ppc_state.pc = address;
      ppc_state.npc = address + 4;
      op->function(interpreter, inst);
      if (ppc_state.npc != address + 4)
      {
        record.WriteRegisters(op->writes);
        ppc_state.downcount -= op->cycles;
        ppc_state.pc = ppc_state.npc;
        CountInstructions(address + 4);
        OnJump(inst, address);
        if (!GoesOn())
          return true;
        address = ppc_state.pc;
        m_first_uncounted = address;
        op = FindPlainInstruction(address);
        continue;
      }
      break;

    case PlainKind::CacheLine:
      // The game may have changed its own code.
      ForgetLine(GetAccessAddress(*op));
      break;

    case PlainKind::LoadByte:
      is_done = Load<u8>(*op, [&](u8 value) { gpr[inst.RD] = value; });
      break;
    case PlainKind::LoadHalf:
      is_done = Load<u16>(*op, [&](u16 value) { gpr[inst.RD] = value; });
      break;
    case PlainKind::LoadSignedHalf:
      is_done = Load<u16>(*op, [&](u16 value) { gpr[inst.RD] = static_cast<s16>(value); });
      break;
    case PlainKind::LoadWord:
      is_done = Load<u32>(*op, [&](u32 value) { gpr[inst.RD] = value; });
      break;
    case PlainKind::LoadFloat:
      is_done = can_use_fprs &&
                Load<u32>(*op, [&](u32 value) { ps[inst.FD].Fill(ConvertToDouble(value)); });
      break;
    case PlainKind::LoadDouble:
      is_done = can_use_fprs && Load<u64>(*op, [&](u64 value) { ps[inst.FD].SetPS0(value); });
      break;
    case PlainKind::LoadPair:
      is_done = can_use_fprs && HasFloats(*op);
      if (!is_done)
        break;
      record.Read(CallRecord::STATE_START + inst.I);
      if (inst.W != 0)
      {
        is_done = Load<u32>(*op, [&](u32 value) {
          ps[inst.RD].SetBoth(std::bit_cast<double>(ConvertToDouble(value)), 1.0);
        });
      }
      else
      {
        is_done = Load<u64>(*op, [&](u64 value) {
          ps[inst.RD].SetBoth(ConvertToDouble(static_cast<u32>(value >> 32)),
                              ConvertToDouble(static_cast<u32>(value)));
        });
      }
      break;
    case PlainKind::StoreByte:
      is_done = Store(*op, static_cast<u8>(gpr[inst.RS]));
      break;
    case PlainKind::StoreHalf:
      is_done = Store(*op, static_cast<u16>(gpr[inst.RS]));
      break;
    case PlainKind::StoreWord:
      is_done = Store(*op, u32{gpr[inst.RS]});
      break;
    case PlainKind::StoreFloat:
      is_done = can_use_fprs && Store(*op, ConvertToSingle(ps[inst.FS].PS0AsU64()));
      break;
    case PlainKind::StoreDouble:
      is_done = can_use_fprs && Store(*op, ps[inst.FS].PS0AsU64());
      break;

    case PlainKind::StorePair:
    {
      is_done = can_use_fprs && HasFloats(*op);
      if (!is_done)
        break;
      record.Read(CallRecord::STATE_START + inst.I);
      const u32 first = ConvertToSingleFTZ(ps[inst.RS].PS0AsU64());
      if (inst.W != 0)
        is_done = Store(*op, first);
      else
        is_done = Store(*op, u64{first} << 32 | ConvertToSingleFTZ(ps[inst.RS].PS1AsU64()));
      break;
    }

    default:
      is_done = false;
      break;
    }
    if (!is_done)
      break;

    record.WriteRegisters(op->writes);
    ppc_state.downcount -= op->cycles;
    address += sizeof(UGeckoInstruction);
    if (address % LINE_SIZE == 0)
      op = FindPlainInstruction(address);
    else
      ++op;
  }

  // The one that isn't plain comes next.
  ppc_state.pc = address;
  CountInstructions(address);
  return false;
}
}  // namespace DrawCode
