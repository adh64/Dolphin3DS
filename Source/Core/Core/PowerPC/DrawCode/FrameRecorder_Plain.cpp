// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Nearly all of a program are a few kinds of instructions, whose loads and stores are somewhere in
// the RAM or go to the gather pipe. While a game is being watched, it stands still for whoever
// plays it, so they shouldn't take longer than necessary. RunInstruction() is there for all others.
//
// The instructions up to the next branch are decoded once, as a block of small operations. All of
// them belong to the same call. So a register only has to be looked at where a block uses it for
// the first time, and what a block writes can be marked all at once.
//
// The ARM11 has only 16 KiB of cache for code. Whatever runs often should fit in there together.

#include "Core/PowerPC/DrawCode/FrameRecorder.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <type_traits>

#include "Common/Align.h"
#include "Common/CommonTypes.h"
#include "Common/FloatUtils.h"
#include "Common/Swap.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/GPFifo.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/Interpreter/Interpreter_FPUtils.h"
#include "Core/PowerPC/PPCTables.h"
#include "Core/PowerPC/PowerPC.h"
#include "VideoCommon/CommandProcessor.h"

namespace DrawCode
{
using PowerPC::PairedSingles;
using PowerPC::StoredGPR;

namespace
{
// Whatever only gets moved can stay as it is in memory: the state has the same order of bytes.
static_assert(std::is_same_v<StoredGPR, PowerPC::BigEndian<u32>>);

template <typename T>
T ReadRaw(const void* data)
{
  T value;
  std::memcpy(&value, data, sizeof(value));
  return value;
}

template <typename T>
void WriteRaw(void* data, T value)
{
  std::memcpy(data, &value, sizeof(value));
}

void CopyRaw(u8* to, const u8* from, u32 size)
{
  if (size == 1)
  {
    *to = *from;
  }
  else if (size == 2)
  {
    WriteRaw(to, ReadRaw<u16>(from));
  }
  else
  {
    for (u32 i = 0; i < size; i += sizeof(u32))
      WriteRaw(to + i, ReadRaw<u32>(from + i));
  }
}

// `bit` counts from the left, as in instructions.
bool GetBit(u64 cr_field, u32 bit)
{
  switch (bit)
  {
  case 3 - PowerPC::CR_LT_BIT:
    return ((cr_field >> PowerPC::CR_EMU_LT_BIT) & 1) != 0;
  case 3 - PowerPC::CR_GT_BIT:
    return static_cast<s64>(cr_field) > 0;
  case 3 - PowerPC::CR_EQ_BIT:
    return static_cast<u32>(cr_field) == 0;
  default:
    return ((cr_field >> PowerPC::CR_EMU_SO_BIT) & 1) != 0;
  }
}

bool IsFinite(u32 single)
{
  return (single & Common::FLOAT_EXP) != Common::FLOAT_EXP;
}

// Numbers that are too small for a normal float.
u32 FlushToZero(u32 single)
{
  return (single & Common::FLOAT_EXP) != 0 ? single : single & Common::FLOAT_SIGN;
}
}  // namespace

// Whether the CPU is in the state that games usually run in.
bool FrameRecorder::CanRunPlainly() const
{
  const auto& hid2 = HID2(m_ppc_state);
  return m_ppc_state.msr.DR && m_ppc_state.msr.IR && hid2.PSE && hid2.LSQE &&
         MMCR0(m_ppc_state).Hex == 0 && MMCR1(m_ppc_state).Hex == 0 && !m_ppc_state.m_enable_dcache;
}

// --- Running blocks ---

bool FrameRecorder::RunPlainly()
{
  if (!CanRunPlainly())
    return false;
  if (m_record->GetNumPages() != m_num_record_pages)
    ForgetPages();

  CallRecord& record = *m_record;
  PowerPC::PowerPCState& ppc_state = m_ppc_state;
  const u32 fpu_bit = ppc_state.msr.FP ? HAS_FPU : 0;
  while (true)
  {
    const u32 address = ppc_state.pc;
    const PlainBlock block = FindPlainBlock(address | fpu_bit);
    m_block_ops = &m_plain_ops[block.first_op];
    m_block_address = address;
    m_first_uncounted = address;
    const u32 end = address + block.num_instructions * sizeof(UGeckoInstruction);

    const PlainOp& last = *RunPlainOps(m_block_ops);
    u32 target = end;
    switch (last.kind)
    {
    case PlainKind::Stop:
    case PlainKind::GoOn:
      break;
    case PlainKind::Jump:
      target = last.value;
      break;
    case PlainKind::BranchIf:
      if (GetBit(ppc_state.cr.fields[last.a], last.b) == (last.c != 0))
        target = last.value;
      break;
    case PlainKind::CountAndBranch:
      CTR(ppc_state) -= 1;
      if (CTR(ppc_state) != 0)
        target = last.value;
      break;
    case PlainKind::Return:
      target = LR(ppc_state) & ~3;
      break;
    case PlainKind::OtherBranch:
      ppc_state.pc = end - 4;
      ppc_state.npc = end;
      RunFunction(last);
      target = ppc_state.npc;
      break;
    default:
      // This one can't be done here.
      ppc_state.pc = GetAddress(last);
      ppc_state.downcount -= CountCycles(last);
      CountInstructions(ppc_state.pc);
      return false;
    }

    ppc_state.pc = target;
    ppc_state.downcount -= block.num_cycles;
    CountInstructions(end);
    if (last.kind == PlainKind::Stop)
      return false;
    if (target == end)
      continue;

    record.StartInstruction(end - 4);
    switch (last.kind)
    {
    case PlainKind::Jump:
      if (static_cast<JumpKind>(last.a) != JumpKind::Jump)
      {
        LR(ppc_state) = end;
        if (static_cast<JumpKind>(last.a) == JumpKind::Call)
        {
          record.Call({.function = target,
                       .return_address = end,
                       .stack_pointer = GetStackPointer(),
                       .interrupts_on = ppc_state.msr.EE != 0});
        }
        break;
      }
      [[fallthrough]];
    case PlainKind::BranchIf:
    case PlainKind::CountAndBranch:
      record.ReturnTo(target, GetStackPointer(), ppc_state.msr.EE);
      if (target < end)
        OnLoop(target);
      break;
    case PlainKind::Return:
      record.ReturnTo(target, GetStackPointer(), ppc_state.msr.EE);
      break;
    default:
      OnJump(UGeckoInstruction(last.value), end - 4);
      break;
    }
    if (!GoesOn())
    {
      // An interrupt would want to know this.
      ppc_state.npc = target;
      return true;
    }
  }
}

const FrameRecorder::PlainOp* FrameRecorder::RunPlainOps(const PlainOp* op)
{
  CallRecord& record = *m_record;
  PowerPC::PowerPCState& ppc_state = m_ppc_state;
  auto& gpr = ppc_state.gpr;
  PairedSingles& ps = ppc_state.ps;
  for (;; ++op)
  {
    switch (op->kind)
    {
    case PlainKind::CheckRegisters:
    {
      u32 registers = op->value;
      for (u32 i = 0; i < op->a; ++i, registers >>= 8)
      {
        if (record.IsUse(registers & 0xFF))
          UseRegister(*op, registers & 0xFF);
      }
      break;
    }
    case PlainKind::MarkRegisters:
    {
      u32 registers = op->value;
      for (u32 i = 0; i < op->a; ++i, registers >>= 8)
        record.WriteRegister(registers & 0xFF);
      break;
    }

    case PlainKind::Nothing:
      break;
    case PlainKind::FlushLine:
      ForgetCode((op->b != 0 ? u32{gpr[op->b]} : 0) + gpr[op->c]);
      RunFunction(*op);
      break;
    case PlainKind::Multiply:
      // Generators of random numbers have large factors.
      if (gpr[op->b] > 0xFFFF && gpr[op->c] > 0xFFFF)
        record.NoteMultiplication();
      [[fallthrough]];
    case PlainKind::Function:
      RunFunction(*op);
      break;
    case PlainKind::SetImmediate:
      gpr[op->a] = op->value;
      break;
    case PlainKind::AddImmediate:
      gpr[op->a] = gpr[op->b] + op->value;
      break;
    case PlainKind::Add:
      gpr[op->a] = gpr[op->b] + gpr[op->c];
      break;
    case PlainKind::Copy:
    {
      u8* const state = reinterpret_cast<u8*>(&ppc_state);
      WriteRaw(state + (op->value & 0xFFFF), ReadRaw<u32>(state + (op->value >> 16)));
      break;
    }
    case PlainKind::RotateAndMask:
      gpr[op->a] = std::rotl(u32{gpr[op->b]}, op->c) & op->value;
      break;
    case PlainKind::CompareNumbers:
      CompareNumbers(*op);
      break;
    case PlainKind::Float:
      if (!RunFloatOp(*op))
        RunFunction(*op);
      break;

    case PlainKind::LoadByte:
    {
      const u8* const data = Load(*op, 1);
      if (!data)
        return op;
      gpr[op->b] = *data;
      break;
    }
    case PlainKind::LoadHalf:
    {
      const u8* const data = Load(*op, 2);
      if (!data)
        return op;
      gpr[op->b] = Common::swap16(data);
      break;
    }
    case PlainKind::LoadSignedHalf:
    {
      const u8* const data = Load(*op, 2);
      if (!data)
        return op;
      gpr[op->b] = static_cast<s16>(Common::swap16(data));
      break;
    }
    case PlainKind::LoadWord:
    {
      const u8* const data = Load(*op, 4);
      if (!data)
        return op;
      WriteRaw(&gpr[op->b], ReadRaw<u32>(data));
      break;
    }
    case PlainKind::LoadMultiple:
    {
      const u32 size = (32 - op->b) * sizeof(u32);
      const u8* const data = Load(*op, size);
      if (!data)
        return op;
      CopyRaw(reinterpret_cast<u8*>(&gpr[op->b]), data, size);
      break;
    }
    case PlainKind::LoadFloat:
    {
      const u8* const data = Load(*op, 4);
      if (!data)
        return op;
      const u32 value = ReadRaw<u32>(data);
      WriteRaw(&ps.slots[op->b].ps0_single, value);
      WriteRaw(&ps.slots[op->b].ps1, value);
      ps.doubles &= ~(1U << op->b);
      break;
    }
    case PlainKind::LoadDouble:
    {
      const u8* const data = Load(*op, 8);
      if (!data)
        return op;
      ps[op->b].SetPS0(Common::swap64(data));
      break;
    }
    case PlainKind::LoadPair:
      if (!LoadPair(*op))
        return op;
      break;

    case PlainKind::StoreByte:
      if (!Store(*op, 1, reinterpret_cast<const u8*>(&gpr[op->b]) + 3))
        return op;
      break;
    case PlainKind::StoreHalf:
      if (!Store(*op, 2, reinterpret_cast<const u8*>(&gpr[op->b]) + 2))
        return op;
      break;
    case PlainKind::StoreWord:
      if (!Store(*op, 4, &gpr[op->b]))
        return op;
      break;
    case PlainKind::StoreMultiple:
      if (!Store(*op, (32 - op->b) * sizeof(u32), &gpr[op->b]))
        return op;
      break;
    case PlainKind::StoreFloat:
    {
      const PairedSingles::Slot& slot = ps.slots[op->b];
      StoredGPR value{slot.ps0_single};
      if (((ps.doubles >> op->b) & 1) != 0)
        value = ConvertToSingle(slot.ps0_double);
      if (!Store(*op, 4, &value))
        return op;
      break;
    }
    case PlainKind::StoreDouble:
    {
      const PowerPC::BigEndian<u64> value{std::as_const(ps)[op->b].PS0AsU64()};
      if (!Store(*op, 8, &value))
        return op;
      break;
    }
    case PlainKind::StorePair:
      if (!StorePair(*op))
        return op;
      break;

    default:
      return op;
    }
  }
}

void FrameRecorder::RunFunction(const PlainOp& op)
{
  m_functions[op.a](m_interpreter, UGeckoInstruction(op.value));
}

void FrameRecorder::CompareNumbers(const PlainOp& op)
{
  u32 a = m_ppc_state.gpr[op.b];
  u32 b = (op.c & WITH_REGISTER) != 0 ? u32{m_ppc_state.gpr[op.value]} : op.value;
  if ((op.c & IS_SIGNED) != 0)
  {
    a ^= 0x80000000;
    b ^= 0x80000000;
  }
  u32 result = a < b ? PowerPC::CR_LT : a > b ? PowerPC::CR_GT : PowerPC::CR_EQ;
  if (m_ppc_state.GetXER_SO())
    result |= PowerPC::CR_SO;
  m_ppc_state.cr.SetField(op.a, result);
}

// This computes like the code of JitArm11, which is a bit less exact than the interpreter and
// doesn't care about FPSCR either.
bool FrameRecorder::RunFloatOp(const PlainOp& op)
{
  const UGeckoInstruction inst(op.value);
  PairedSingles& ps = m_ppc_state.ps;
  const PairedSingles::Slot& a = ps.slots[inst.FA];
  const PairedSingles::Slot& b = ps.slots[inst.FB];
  const PairedSingles::Slot& c = ps.slots[inst.FC];
  PairedSingles::Slot& d = ps.slots[inst.FD];
  const u32 doubles = ps.doubles;
  const auto operation = static_cast<FloatOperation>(op.b);
  const auto sign_change = static_cast<SignChange>(op.c);
  if (((doubles >> inst.FA | doubles >> inst.FB | doubles >> inst.FC) & 1) != 0)
  {
    if (operation != FloatOperation::Move || sign_change != SignChange::None)
      return false;
    // (All operands of this are the same register.)
    d.ps0_double = u64{b.ps0_double};
    ps.doubles = doubles | 1U << inst.FD;
    return true;
  }

  const auto to_float = [](u32 bits) { return std::bit_cast<float>(bits); };
  const auto change_sign = [sign_change](u32 bits) {
    switch (sign_change)
    {
    case SignChange::Negate:
      return bits ^ Common::FLOAT_SIGN;
    case SignChange::Clear:
      return bits & ~Common::FLOAT_SIGN;
    case SignChange::Set:
      return bits | Common::FLOAT_SIGN;
    default:
      return bits;
    }
  };
  const auto compute = [&](u32 bits_a, u32 bits_b, u32 bits_c) {
    const float x = to_float(bits_a);
    const float y = to_float(bits_b);
    const float z = to_float(bits_c);
    switch (operation)
    {
    case FloatOperation::Add:
      return std::bit_cast<u32>(x + y);
    case FloatOperation::Subtract:
      return std::bit_cast<u32>(x - y);
    case FloatOperation::Multiply:
      return std::bit_cast<u32>(x * z);
    case FloatOperation::MultiplyAdd:
      return std::bit_cast<u32>(x * z + y);
    case FloatOperation::MultiplySubtract:
      return std::bit_cast<u32>(x * z - y);
    case FloatOperation::NegativeMultiplyAdd:
      return std::bit_cast<u32>(-(x * z + y));
    default:
      return std::bit_cast<u32>(-(x * z - y));
    }
  };

  u32 first;
  u32 second;
  switch (operation)
  {
  case FloatOperation::Move:
    first = change_sign(b.ps0_single);
    second = d.ps1;
    break;
  case FloatOperation::MovePair:
    first = change_sign(b.ps0_single);
    second = change_sign(b.ps1);
    break;
  case FloatOperation::MakeSingle:
    first = b.ps0_single;
    second = first;
    break;
  case FloatOperation::Merge:
    first = (op.c & 1) != 0 ? a.ps1 : a.ps0_single;
    second = (op.c & 2) != 0 ? b.ps1 : b.ps0_single;
    break;
  case FloatOperation::Compare:
  {
    const float x = to_float(a.ps0_single);
    const float y = to_float(b.ps0_single);
    const u32 result = x < y  ? PowerPC::CR_LT :
                       x > y  ? PowerPC::CR_GT :
                       x == y ? PowerPC::CR_EQ :
                                PowerPC::CR_SO;
    m_ppc_state.cr.SetField(inst.CRFD, result);
    return true;
  }
  case FloatOperation::SumFirst:
  case FloatOperation::SumSecond:
  {
    const u32 sum = std::bit_cast<u32>(to_float(a.ps0_single) + to_float(b.ps1));
    if (!IsFinite(sum))
      return false;
    first = operation == FloatOperation::SumFirst ? sum : u32{c.ps0_single};
    second = operation == FloatOperation::SumFirst ? u32{c.ps1} : sum;
    break;
  }
  default:
    first = compute(a.ps0_single, b.ps0_single, (op.c & SECOND_OF_C) != 0 ? c.ps1 : c.ps0_single);
    second = (op.c & IS_PAIR) == 0 ?
                 first :
                 compute(a.ps1, b.ps1, (op.c & FIRST_OF_C) != 0 ? c.ps0_single : c.ps1);
    if (!IsFinite(first) || !IsFinite(second))
      return false;
    break;
  }
  d.ps0_single = first;
  d.ps1 = second;
  ps.doubles = doubles & ~(1U << inst.FD);
  return true;
}

// --- Memory ---

void FrameRecorder::ForgetPages()
{
  m_pages.fill({});
  m_num_record_pages = m_record->GetNumPages();
}

// Returns nullptr if there's neither memory nor the gather pipe, or if the record is full.
const FrameRecorder::Page* FrameRecorder::FindPage(u32 address, bool is_store)
{
  const u32 page_address = Common::AlignDown(address, PAGE_SIZE);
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
  if (!m_reader)
  {
    // As long as each load is of interest, all of them have to come here.
    page.load_address = NO_ADDRESS;
    if (!is_store)
      NoteLastRead(first_word + address % PAGE_SIZE / 4);
  }
  return &page;
}

u32 FrameRecorder::GetAccessAddress(const PlainOp& op) const
{
  const u32 base = op.c != 0 ? u32{m_ppc_state.gpr[op.c]} : 0;
  return base + ((op.a & IS_INDEXED) != 0 ? u32{m_ppc_state.gpr[op.value]} : op.value);
}

const u8* FrameRecorder::Load(const PlainOp& op, u32 size)
{
  const u32 address = GetAccessAddress(op);
  const Page* page = &m_pages[address / PAGE_SIZE % NUM_PAGES];
  if (page->load_address != Common::AlignDown(address, PAGE_SIZE))
  {
    page = FindPage(address, false);
    if (!page)
      return nullptr;
  }
  const u32 offset = address % PAGE_SIZE;
  if (offset + size > PAGE_SIZE)
    return nullptr;

  CallRecord& record = *m_record;
  const u32* writer = page->writers + offset / 4;
  CallRecord::Word word = page->first_word + offset / 4;
  const CallRecord::Word last_word = page->first_word + (offset + size - 1) / 4;
  const u32 moved_register = op.b + ((op.a & IS_FLOAT) != 0 ? CallRecord::FIRST_FPR : 0);
  if ((op.a & MAY_MOVE) != 0 && record.IsBelowStackPointer(word) &&
      record.IsBelowStackPointer(last_word))
  {
    record.MoveFromStack(moved_register, writer[last_word - word]);
  }
  else
  {
    for (;; ++word, ++writer)
    {
      if (record.IsSplit(*writer))
      {
        const u32 word_offset = (word - page->first_word) * 4;
        if (record.UseSplitWord(word, *writer, CallRecord::GetBytes(word_offset, offset, size)))
          record.SetLastReader(GetAddress(op));
      }
      else if (record.IsUse(word, *writer))
      {
        UseWord(op, word, *writer);
      }
      if (word == last_word)
        break;
    }
    record.NoteRead(last_word);
    if ((op.a & MAY_MOVE) != 0)
      record.WriteRegister(moved_register);
  }
  if ((op.a & IS_UPDATE) != 0)
    m_ppc_state.gpr[op.c] = address;
  return page->data + offset;
}

bool FrameRecorder::Store(const PlainOp& op, u32 size, const void* data)
{
  const u32 address = GetAccessAddress(op);
  const Page* page = &m_pages[address / PAGE_SIZE % NUM_PAGES];
  if (page->store_address != Common::AlignDown(address, PAGE_SIZE))
  {
    page = FindPage(address, true);
    if (!page)
      return false;
  }
  const u32 offset = address % PAGE_SIZE;
  if (offset + size > PAGE_SIZE)
    return false;

  CallRecord& record = *m_record;
  const u32 moved_register = op.b + ((op.a & IS_FLOAT) != 0 ? CallRecord::FIRST_FPR : 0);
  const auto use_moved_register = [&] {
    if ((op.a & MAY_MOVE) != 0 && record.IsUse(moved_register))
      UseRegister(op, moved_register);
  };
  if (page->data)
  {
    u32* writer = page->writers + offset / 4;
    CallRecord::Word word = page->first_word + offset / 4;
    const CallRecord::Word last_word = page->first_word + (offset + size - 1) / 4;
    const bool is_own_stack =
        record.IsBelowStackPointer(word) && record.IsBelowStackPointer(last_word);
    if (is_own_stack && (op.a & MAY_MOVE) != 0)
    {
      for (; word <= last_word; ++word, ++writer)
        record.MoveToStack(moved_register, writer);
    }
    else
    {
      if (!is_own_stack)
      {
        m_loop.has_changed_memory = true;
        use_moved_register();
      }
      if ((offset | size) % sizeof(u32) == 0)
      {
        for (; word <= last_word; ++word, ++writer)
          record.Write(word, writer);
      }
      else
      {
        for (u32 word_offset = offset & ~3; word <= last_word;
             ++word, ++writer, word_offset += sizeof(u32))
        {
          record.WriteBytes(word, writer, CallRecord::GetBytes(word_offset, offset, size));
        }
      }
    }
    CopyRaw(page->data + offset, static_cast<const u8*>(data), size);
  }
  else if (size <= sizeof(u64))
  {
    use_moved_register();
    SendToGatherPipe(op, size, data);
  }
  else
  {
    return false;
  }
  if ((op.a & IS_UPDATE) != 0)
    m_ppc_state.gpr[op.c] = address;
  return true;
}

bool FrameRecorder::LoadPair(const PlainOp& op)
{
  const u32 index = op.a >> GQR_SHIFT;
  // (Everything below the smallest type of integers is a float.)
  if (UGQR(m_ppc_state.spr[SPR_GQR0 + index]).ld_type >= QUANTIZE_U8)
    return false;
  UseState(op, index);
  const bool is_single = (op.a & IS_SINGLE) != 0;
  const u8* const data = Load(op, is_single ? 4 : 8);
  if (!data)
    return false;
  PairedSingles& ps = m_ppc_state.ps;
  PairedSingles::Slot& slot = ps.slots[op.b];
  WriteRaw(&slot.ps0_single, ReadRaw<u32>(data));
  if (is_single)
    slot.ps1 = std::bit_cast<u32>(1.0f);
  else
    WriteRaw(&slot.ps1, ReadRaw<u32>(data + 4));
  ps.doubles &= ~(1U << op.b);
  return true;
}

bool FrameRecorder::StorePair(const PlainOp& op)
{
  const u32 index = op.a >> GQR_SHIFT;
  if (UGQR(m_ppc_state.spr[SPR_GQR0 + index]).st_type >= QUANTIZE_U8)
    return false;
  UseState(op, index);
  const PairedSingles& ps = m_ppc_state.ps;
  const PairedSingles::Slot& slot = ps.slots[op.b];
  const bool is_double = ((ps.doubles >> op.b) & 1) != 0;
  std::array<StoredGPR, 2> values;
  values[0] = is_double ? ConvertToSingleFTZ(slot.ps0_double) : FlushToZero(slot.ps0_single);
  values[1] = FlushToZero(slot.ps1);
  return Store(op, (op.a & IS_SINGLE) != 0 ? 4 : 8, values.data());
}

void FrameRecorder::SendToGatherPipe(const PlainOp& op, u32 size, const void* data)
{
  m_loop.has_changed_memory = true;
  u8* const pipe = m_ppc_state.gather_pipe_ptr;
  CopyRaw(pipe, static_cast<const u8*>(data), size);
  m_ppc_state.gather_pipe_ptr = pipe + size;
  if (!m_reader || !m_command_processor.IsLinkedToGatherPipe() || !m_reader->AddToCommand(size))
  {
    m_record->StartInstruction(GetAddress(op));
    OnGraphicsData(pipe, size);
  }
  if (m_ppc_state.gather_pipe_ptr - m_ppc_state.gather_pipe_base_ptr >=
      static_cast<ptrdiff_t>(GPFifo::GATHER_PIPE_BATCH_SIZE))
  {
    m_gp_fifo.FastCheckGatherPipe();
  }
}

// --- What the innermost call uses ---

u32 FrameRecorder::GetAddress(const PlainOp& op) const
{
  const auto count = std::count_if(
      m_block_ops, &op, [](const PlainOp& other) { return other.kind > PlainKind::MarkRegisters; });
  return m_block_address + static_cast<u32>(count) * sizeof(UGeckoInstruction);
}

u32 FrameRecorder::CountCycles(const PlainOp& op) const
{
  u32 num_cycles = 0;
  const u32 end = GetAddress(op);
  for (u32 address = m_block_address; address != end; address += sizeof(UGeckoInstruction))
    num_cycles += PPCTables::GetOpInfo(UGeckoInstruction(ReadWord(address)), address)->num_cycles;
  return num_cycles;
}

void FrameRecorder::UseRegister(const PlainOp& op, u32 reg)
{
  if (!m_record->ReadRegister(reg))
    return;
  // It has been looked at for one of the instructions after that.
  u32 address = GetAddress(op);
  if (op.kind == PlainKind::CheckRegisters)
  {
    while (((Decode(address, ReadWord(address)).reads >> reg) & 1) == 0)
      address += sizeof(UGeckoInstruction);
  }
  m_record->SetLastReader(address);
}

void FrameRecorder::UseWord(const PlainOp& op, CallRecord::Word word, u32 writer)
{
  if (m_record->UseWord(word, writer))
    m_record->SetLastReader(GetAddress(op));
}

void FrameRecorder::UseState(const PlainOp& op, u32 index)
{
  const CallRecord::Word word = CallRecord::STATE_START + index;
  const u32 writer = m_record->GetStateWriter(index);
  if (m_record->IsUse(word, writer))
    UseWord(op, word, writer);
}

// --- Looking at instructions ---

const FrameRecorder::PlainBlock& FrameRecorder::FindPlainBlock(u32 tag)
{
  const u32 first_slot = (tag >> 2 ^ tag >> 13) % NUM_PLAIN_BLOCKS;
  u32 slot = first_slot;
  while (m_plain_blocks[slot].tag != tag)
  {
    if (m_plain_blocks[slot].tag == NO_ADDRESS)
    {
      if (m_num_plain_blocks >= NUM_PLAIN_BLOCKS / 2 || m_num_code_lines >= NUM_CODE_LINES / 2 ||
          m_num_plain_ops > NUM_PLAIN_OPS - MAX_BLOCK_OPS)
      {
        ForgetBlocks();
        slot = first_slot;
      }
      // (None of them is running now.)
      if (m_num_plain_blocks == 0)
        m_num_plain_ops = 0;
      ++m_num_plain_blocks;
      m_plain_blocks[slot] = DecodeBlock(tag);
      break;
    }
    slot = (slot + 1) % NUM_PLAIN_BLOCKS;
  }
  return m_plain_blocks[slot];
}

FrameRecorder::PlainBlock FrameRecorder::DecodeBlock(u32 tag)
{
  const bool has_fpu = (tag & HAS_FPU) != 0;
  const u32 address = tag & ~HAS_FPU;
  std::array<DecodedOp, MAX_BLOCK_SIZE> instructions;
  u32 count = 0;
  u32 num_cycles = 0;
  PlainOp end{.kind = PlainKind::GoOn};
  while (count < MAX_BLOCK_SIZE && num_cycles < MAX_BLOCK_CYCLES)
  {
    DecodedOp& instruction = instructions[count];
    if (!DecodePlainly(address + count * sizeof(UGeckoInstruction), has_fpu, &instruction))
    {
      end.kind = PlainKind::Stop;
      break;
    }
    ++count;
    num_cycles += instruction.cycles;
    if (instruction.op.kind >= PlainKind::Jump)
      break;
  }

  const u32 first_op = m_num_plain_ops;
  // Registers that others can't have written any more, and those that count as written already.
  u64 checked = 0;
  u64 marked = 0;
  for (u32 i = 0; i < count;)
  {
    // As many instructions as possible for which this can be done at once. If a register gets its
    // value from the stack, it isn't known before that who has written it. And if it goes there,
    // it still has to be known.
    u64 reads = 0;
    u64 writes = 0;
    u64 from_stack = 0;
    u64 to_stack = 0;
    u32 next = i;
    for (; next < count; ++next)
    {
      const DecodedOp& op = instructions[next];
      if (((op.reads | op.writes) & from_stack) != 0 || (op.writes & to_stack) != 0)
        break;
      reads |= op.reads & ~writes;
      writes |= op.writes;
      from_stack |= op.moves_from_stack;
      to_stack |= op.moves_to_stack;
    }
    AddRegisterOps(PlainKind::CheckRegisters, reads & ~(checked | marked));
    AddRegisterOps(PlainKind::MarkRegisters, writes & ~marked);
    checked = (checked | reads) & ~from_stack;
    marked = (marked | writes) & ~from_stack;
    for (; i < next; ++i)
      AddOp(instructions[i].op);
  }
  if (count == 0 || instructions[count - 1].op.kind < PlainKind::Jump)
    AddOp(end);

  for (u32 line = Common::AlignDown(address, LINE_SIZE);
       line < address + count * sizeof(UGeckoInstruction); line += LINE_SIZE)
  {
    u32& slot = FindCodeLine(line);
    m_num_code_lines += slot != line ? 1 : 0;
    slot = line;
  }
  return {
      .tag = tag,
      .first_op = first_op,
      .num_instructions = count,
      .num_cycles = num_cycles,
  };
}

void FrameRecorder::AddRegisterOps(PlainKind kind, u64 registers)
{
  while (registers != 0)
  {
    PlainOp op{.kind = kind};
    for (; op.a < sizeof(op.value) && registers != 0; ++op.a, registers &= registers - 1)
      op.value |= static_cast<u32>(std::countr_zero(registers)) << (op.a * 8);
    AddOp(op);
  }
}

// Where a line of the cache is in the list of those with instructions, or where it could be.
u32& FrameRecorder::FindCodeLine(u32 line)
{
  u32 slot = (line / LINE_SIZE ^ line >> 18) % NUM_CODE_LINES;
  while (m_code_lines[slot] != line && m_code_lines[slot] != NO_ADDRESS)
    slot = (slot + 1) % NUM_CODE_LINES;
  return m_code_lines[slot];
}

void FrameRecorder::ForgetCode(u32 address)
{
  const u32 line = Common::AlignDown(address, LINE_SIZE);
  if (FindCodeLine(line) == line)
    ForgetBlocks();
}

// (One of them may be running, so its operations have to stay.)
void FrameRecorder::ForgetBlocks()
{
  std::ranges::fill(m_plain_blocks, PlainBlock{});
  std::ranges::fill(m_code_lines, NO_ADDRESS);
  m_num_plain_blocks = 0;
  m_num_code_lines = 0;
}

// Returns false if the instruction isn't plain.
bool FrameRecorder::DecodePlainly(u32 address, bool has_fpu, DecodedOp* decoded)
{
  const u8* const code = GetMemory(GetPhysicalAddress(address));
  if (!code || HLE::HasHook(address, sizeof(UGeckoInstruction)))
    return false;
  const UGeckoInstruction inst(Common::swap32(code));
  const GekkoOPInfo* const info = PPCTables::GetOpInfo(inst, address);
  PlainOp op;
  switch (info->type)
  {
  case OpType::Integer:
  case OpType::CR:
  case OpType::SPR:
  case OpType::System:
  case OpType::InstructionCache:
  case OpType::DataCache:
    if (!DecodeIntegerOp(inst, info->type, &op))
      return false;
    break;
  case OpType::Load:
  case OpType::Store:
    if (!DecodeAccess(inst, &op))
      return false;
    break;
  case OpType::LoadFP:
  case OpType::StoreFP:
  case OpType::LoadPS:
  case OpType::StorePS:
    if (!has_fpu || !DecodeAccess(inst, &op))
      return false;
    break;
  case OpType::SystemFP:
  case OpType::SingleFP:
  case OpType::DoubleFP:
  case OpType::PS:
    if (!has_fpu || !SetFunction(PlainKind::Function, inst, &op))
      return false;
    DecodeFloatOp(inst, &op);
    break;
  case OpType::Branch:
    if (!DecodeBranch(address, inst, &op))
      return false;
    break;
  default:
    return false;
  }

  const Instruction& instruction = Decode(address, inst.hex);
  u64 moved = 0;
  if (instruction.moved_register != NO_REGISTER)
  {
    moved = u64{1} << instruction.moved_register;
    op.a |= MAY_MOVE;
  }
  *decoded = {
      .op = op,
      .reads = instruction.reads & ~moved,
      .writes = instruction.writes & ~moved,
      .moves_from_stack = instruction.writes & moved,
      .moves_to_stack = instruction.reads & moved,
      .cycles = info->num_cycles,
  };
  return true;
}

// Everything that has nothing to do with memory or FPRs, except branches.
bool FrameRecorder::DecodeIntegerOp(UGeckoInstruction inst, OpType type, PlainOp* op)
{
  const auto copy = [&](const StoredGPR& to, const StoredGPR& from) {
    const auto get_offset = [&](const StoredGPR& reg) {
      return static_cast<u32>(reinterpret_cast<const u8*>(&reg) -
                              reinterpret_cast<const u8*>(&m_ppc_state));
    };
    *op = {.value = get_offset(from) << 16 | get_offset(to), .kind = PlainKind::Copy};
    return true;
  };
  const u8 a = static_cast<u8>(inst.RA);
  const u8 b = static_cast<u8>(inst.RB);
  const u8 d = static_cast<u8>(inst.RD);
  const u8 crf = static_cast<u8>(inst.CRFD);
  auto& gpr = m_ppc_state.gpr;

  switch (type)
  {
  case OpType::CR:
    return SetFunction(PlainKind::Function, inst, op);

  case OpType::SPR:
  {
    const bool is_load = inst.SUBOP10 == 339;  // mfspr
    const u32 index = inst.SPRU << 5 | (inst.SPRL & 0x1F);
    if (index == SPR_XER)
      return SetFunction(PlainKind::Function, inst, op);
    if (index != SPR_LR && index != SPR_CTR)
      return false;
    StoredGPR& spr = index == SPR_LR ? LR(m_ppc_state) : CTR(m_ppc_state);
    return is_load ? copy(gpr[d], spr) : copy(spr, gpr[d]);
  }

  case OpType::InstructionCache:  // isync
    op->kind = PlainKind::Nothing;
    return true;
  case OpType::DataCache:
    if (inst.SUBOP10 == 1014)  // dcbz
      return false;
    if (inst.SUBOP10 != 86)
    {
      op->kind = PlainKind::Nothing;
      return true;
    }
    // dcbf: Dolphin's interpreter takes it as a sign that the game has changed its code.
    if (!SetFunction(PlainKind::FlushLine, inst, op))
      return false;
    op->b = a;
    op->c = b;
    return true;

  case OpType::System:
    if (inst.OPCD == 46 || inst.OPCD == 47)  // lmw, stmw
      return DecodeAccess(inst, op);
    if (inst.OPCD != 31)
      return false;
    switch (inst.SUBOP10)
    {
    case 19:   // mfcr
    case 83:   // mfmsr
    case 144:  // mtcrf
      return SetFunction(PlainKind::Function, inst, op);
    case 598:  // sync
    case 854:  // eieio
      op->kind = PlainKind::Nothing;
      return true;
    default:
      return false;
    }

  default:
    break;
  }

  switch (inst.OPCD)
  {
  case 10:  // cmpli
    *op = {.value = inst.UIMM, .kind = PlainKind::CompareNumbers, .a = crf, .b = a};
    return true;
  case 11:  // cmpi
    *op = {.value = static_cast<u32>(s32{inst.SIMM_16}),
           .kind = PlainKind::CompareNumbers,
           .a = crf,
           .b = a,
           .c = IS_SIGNED};
    return true;
  case 14:  // addi
  case 15:  // addis
  {
    const u32 value = inst.OPCD == 15 ? inst.UIMM << 16 : static_cast<u32>(s32{inst.SIMM_16});
    const PlainKind kind = a == 0 ? PlainKind::SetImmediate : PlainKind::AddImmediate;
    *op = {.value = value, .kind = kind, .a = d, .b = a};
    return true;
  }
  case 21:  // rlwinm
    if (inst.Rc)
      break;
    *op = {.value = MakeRotationMask(inst.MB, inst.ME),
           .kind = PlainKind::RotateAndMask,
           .a = a,
           .b = d,
           .c = static_cast<u8>(inst.SH)};
    return true;
  case 24:  // ori
    if (inst.hex != 0x60000000)
      break;
    op->kind = PlainKind::Nothing;
    return true;
  case 31:
    if (inst.SUBOP10 == 0 || inst.SUBOP10 == 32)  // cmp, cmpl
    {
      const u8 flags = WITH_REGISTER | (inst.SUBOP10 == 0 ? IS_SIGNED : 0);
      *op = {.value = b, .kind = PlainKind::CompareNumbers, .a = crf, .b = a, .c = flags};
      return true;
    }
    if (inst.SUBOP10 == 235)  // mullw
    {
      if (!SetFunction(PlainKind::Multiply, inst, op))
        return false;
      op->b = a;
      op->c = b;
      return true;
    }
    if (inst.SUBOP10 == 266 && !inst.Rc)  // add
    {
      *op = {.kind = PlainKind::Add, .a = d, .b = a, .c = b};
      return true;
    }
    if (inst.SUBOP10 == 444 && b == d && !inst.Rc)  // mr
      return copy(gpr[a], gpr[b]);
    break;
  default:
    break;
  }
  return SetFunction(PlainKind::Function, inst, op);
}

// Turns the call of a function into something faster, if possible.
void FrameRecorder::DecodeFloatOp(UGeckoInstruction inst, PlainOp* op)
{
  constexpr u32 A = 1;
  constexpr u32 B = 2;
  constexpr u32 C = 4;
  const auto set = [&](FloatOperation operation, u32 operands, u8 flags = 0) {
    op->kind = PlainKind::Float;
    op->b = static_cast<u8>(operation);
    op->c = flags;
    // The fields for the other operands could have any number. RunFloatOp() looks at all of them.
    const u32 reg = (operands & B) != 0 ? inst.FB : inst.FA;
    UGeckoInstruction new_inst = inst;
    if ((operands & A) == 0)
      new_inst.FA = reg;
    if ((operands & B) == 0)
      new_inst.FB = reg;
    if ((operands & C) == 0)
      new_inst.FC = reg;
    op->value = new_inst.hex;
  };
  if (inst.Rc)
    return;

  const bool is_pair = inst.OPCD == 4;
  if (inst.OPCD != 59)
  {
    const FloatOperation move = is_pair ? FloatOperation::MovePair : FloatOperation::Move;
    switch (inst.SUBOP10)
    {
    case 40:  // fneg, ps_neg
      set(move, B, static_cast<u8>(SignChange::Negate));
      return;
    case 72:  // fmr, ps_mr
      set(move, B, static_cast<u8>(SignChange::None));
      return;
    case 136:  // fnabs, ps_nabs
      set(move, B, static_cast<u8>(SignChange::Set));
      return;
    case 264:  // fabs, ps_abs
      set(move, B, static_cast<u8>(SignChange::Clear));
      return;
    default:
      break;
    }
  }
  if (inst.OPCD == 63)
  {
    if (inst.SUBOP10 == 0 || inst.SUBOP10 == 32)  // fcmpu, fcmpo
      set(FloatOperation::Compare, A | B);
    else if (inst.SUBOP10 == 12)  // frsp
      set(FloatOperation::MakeSingle, B);
    return;
  }

  if (is_pair)
  {
    switch (inst.SUBOP10)
    {
    case 528:  // ps_merge00
    case 560:  // ps_merge01
    case 592:  // ps_merge10
    case 624:  // ps_merge11
    {
      const u32 index = (inst.SUBOP10 - 528) / 32;
      set(FloatOperation::Merge, A | B, static_cast<u8>(index >> 1 | (index & 1) << 1));
      return;
    }
    default:
      break;
    }
    switch (inst.SUBOP5)
    {
    case 10:  // ps_sum0
      set(FloatOperation::SumFirst, A | B | C);
      return;
    case 11:  // ps_sum1
      set(FloatOperation::SumSecond, A | B | C);
      return;
    case 12:  // ps_muls0
    case 13:  // ps_muls1
      set(FloatOperation::Multiply, A | C,
          IS_PAIR | (inst.SUBOP5 == 12 ? FIRST_OF_C : SECOND_OF_C));
      return;
    case 14:  // ps_madds0
    case 15:  // ps_madds1
      set(FloatOperation::MultiplyAdd, A | B | C,
          IS_PAIR | (inst.SUBOP5 == 14 ? FIRST_OF_C : SECOND_OF_C));
      return;
    default:
      break;
    }
  }
  const u8 flags = is_pair ? IS_PAIR : 0;
  switch (inst.SUBOP5)
  {
  case 20:  // fsubs, ps_sub
    set(FloatOperation::Subtract, A | B, flags);
    return;
  case 21:  // fadds, ps_add
    set(FloatOperation::Add, A | B, flags);
    return;
  case 25:  // fmuls, ps_mul
    set(FloatOperation::Multiply, A | C, flags);
    return;
  case 28:  // fmsubs, ps_msub
    set(FloatOperation::MultiplySubtract, A | B | C, flags);
    return;
  case 29:  // fmadds, ps_madd
    set(FloatOperation::MultiplyAdd, A | B | C, flags);
    return;
  case 30:  // fnmsubs, ps_nmsub
    set(FloatOperation::NegativeMultiplySubtract, A | B | C, flags);
    return;
  case 31:  // fnmadds, ps_nmadd
    set(FloatOperation::NegativeMultiplyAdd, A | B | C, flags);
    return;
  default:
    return;
  }
}

bool FrameRecorder::DecodeAccess(UGeckoInstruction inst, PlainOp* op)
{
  op->b = static_cast<u8>(inst.RD);
  op->c = static_cast<u8>(inst.RA);
  op->value = static_cast<u32>(s32{inst.SIMM_16});
  u32 opcode = inst.OPCD;
  switch (opcode)
  {
  case 31:
    // Each of those with an offset has one with two registers that does the same.
    if (inst.SUBOP10 % 32 != 23)
      return false;
    opcode = 32 + inst.SUBOP10 / 32;
    if (opcode == 46 || opcode == 47)
      return false;
    op->a = IS_INDEXED;
    op->value = inst.RB;
    break;
  case 46:  // lmw
    op->kind = PlainKind::LoadMultiple;
    // (Otherwise the address would change in between.)
    return inst.RA < inst.RD;
  case 47:  // stmw
    op->kind = PlainKind::StoreMultiple;
    return true;
  case 56:  // psq_l
  case 57:  // psq_lu
  case 60:  // psq_st
  case 61:  // psq_stu
    op->kind = opcode < 60 ? PlainKind::LoadPair : PlainKind::StorePair;
    op->a = static_cast<u8>(inst.I << GQR_SHIFT | (inst.W ? IS_SINGLE : 0) |
                            ((opcode & 1) != 0 ? IS_UPDATE : 0));
    op->value = static_cast<u32>(s32{inst.SIMM_12});
    return true;
  default:
    break;
  }

  constexpr u32 FIRST_OPCODE = 32;
  // These are for lwz, lbz, stw, stb, lhz, lha, sth, lmw or stmw, lfs, lfd, stfs and stfd.
  constexpr std::array<PlainKind, 12> KINDS{
      PlainKind::LoadWord,   PlainKind::LoadByte,   PlainKind::StoreWord,
      PlainKind::StoreByte,  PlainKind::LoadHalf,   PlainKind::LoadSignedHalf,
      PlainKind::StoreHalf,  PlainKind::Stop,       PlainKind::LoadFloat,
      PlainKind::LoadDouble, PlainKind::StoreFloat, PlainKind::StoreDouble,
  };
  const u32 index = (opcode - FIRST_OPCODE) / 2;
  if (index >= KINDS.size())
    return false;
  op->kind = KINDS[index];
  if ((opcode & 1) != 0)
    op->a |= IS_UPDATE;
  if (opcode >= 48)
    op->a |= IS_FLOAT;
  return true;
}

bool FrameRecorder::DecodeBranch(u32 address, UGeckoInstruction inst, PlainOp* op)
{
  const u32 end = address + sizeof(UGeckoInstruction);
  const bool decrements = (inst.BO & BO_DONT_DECREMENT_FLAG) == 0;
  const bool is_conditional = (inst.BO & BO_DONT_CHECK_CONDITION) == 0;
  if (inst.OPCD == 18)  // b
  {
    const u32 target = static_cast<u32>(SignExt26(inst.LI << 2)) + (inst.AA ? 0 : address);
    if (!inst.LK || target != end)
    {
      const JumpKind kind = !inst.LK               ? JumpKind::Jump :
                            SavesRegisters(target) ? JumpKind::CallOfHelper :
                                                     JumpKind::Call;
      *op = {.value = target, .kind = PlainKind::Jump, .a = static_cast<u8>(kind)};
      return true;
    }
  }
  else if (inst.OPCD == 16 && !inst.LK)  // bc
  {
    const u32 target = static_cast<u32>(SignExt16(inst.BD << 2)) + (inst.AA ? 0 : address);
    if (is_conditional && !decrements)
    {
      *op = {.value = target,
             .kind = PlainKind::BranchIf,
             .a = static_cast<u8>(inst.BI >> 2),
             .b = static_cast<u8>(inst.BI & 3),
             .c = static_cast<u8>((inst.BO & BO_BRANCH_IF_TRUE) != 0)};
      return true;
    }
    if (!is_conditional && decrements && (inst.BO & BO_BRANCH_IF_CTR_0) == 0)
    {
      *op = {.value = target, .kind = PlainKind::CountAndBranch};
      return true;
    }
  }
  else if (inst.OPCD == 19 && inst.SUBOP10 == 16 && !inst.LK && !is_conditional && !decrements)
  {
    op->kind = PlainKind::Return;  // blr
    return true;
  }
  return SetFunction(PlainKind::OtherBranch, inst, op);
}

// Returns false if there are too many functions.
bool FrameRecorder::SetFunction(PlainKind kind, UGeckoInstruction inst, PlainOp* op)
{
  const Interpreter::Instruction function = Interpreter::GetInterpreterOp(inst);
  auto known = std::ranges::find(m_functions, function);
  if (known == m_functions.end())
  {
    if (m_functions.size() > 0xFF)
      return false;
    known = m_functions.insert(known, function);
  }
  *op = {.value = inst.hex,
         .kind = kind,
         .a = static_cast<u8>(std::distance(m_functions.begin(), known))};
  return true;
}
}  // namespace DrawCode
