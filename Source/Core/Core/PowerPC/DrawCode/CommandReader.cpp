// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/DrawCode/CommandReader.h"

#include <algorithm>
#include <utility>

#include "Common/CommonTypes.h"
#include "Common/Swap.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/OpcodeDecoding.h"
#include "VideoCommon/VertexLoaderBase.h"

namespace DrawCode
{
using OpcodeDecoder::Opcode;

CommandReader::CommandReader(CallRecord& record, const CPState& state, GetMemory get_memory)
    : m_record(record), m_state(state), m_get_memory(std::move(get_memory))
{
  SetFormatWord(VCD_LO_WORD, state.vtx_desc.low.Hex);
  SetFormatWord(VCD_HI_WORD, state.vtx_desc.high.Hex);
  for (u32 i = 0; i < CP_NUM_VAT_REG; ++i)
  {
    SetFormatWord(VAT_A_WORD + i, state.vtx_attr[i].g0.Hex);
    SetFormatWord(VAT_B_WORD + i, state.vtx_attr[i].g1.Hex);
    SetFormatWord(VAT_C_WORD + i, state.vtx_attr[i].g2.Hex);
  }
}

void CommandReader::Add(const u8* data, u32 size)
{
  const u32 call = m_record.GetCall();
  m_is_frame_end = false;
  while (size != 0 && !m_failed)
  {
    if (m_size == 0)
    {
      m_command_call = call;
      m_command_size = 0;
      if (static_cast<Opcode>(*data) != Opcode::GX_NOP)
        m_record.SendCommands();
    }
    else if (call != m_last_call)
    {
      m_record.SendCommands();
      m_record.ShareCommand(m_command_call);
      m_command_call = m_record.FindCommonCall(m_command_call);
    }
    m_last_call = call;

    // Byte by byte until the size is known, then as much as there is.
    u32 amount = m_command_size == 0 ? 1 : std::min(size, m_command_size - m_size);
    if (m_size < MAX_HEADER)
    {
      amount = std::min(amount, MAX_HEADER - m_size);
      std::copy_n(data, amount, m_header.begin() + m_size);
    }
    m_size += amount;
    data += amount;
    size -= amount;
    if (m_command_size == 0)
      m_command_size = GetCommandSize(m_header.data(), m_size);
    if (m_size == m_command_size)
    {
      OnCommand(m_header.data(), m_command_call);
      m_size = 0;
    }
  }
}

u32 CommandReader::GetCommandSize(const u8* header, u32 size)
{
  const auto opcode = static_cast<Opcode>(header[0]);
  switch (opcode)
  {
  case Opcode::GX_NOP:
  case Opcode::GX_CMD_UNKNOWN_METRICS:
  case Opcode::GX_CMD_INVL_VC:
    return 1;
  case Opcode::GX_LOAD_CP_REG:
    return 6;
  case Opcode::GX_LOAD_XF_REG:
    return size < 3 ? 0 : 5 + ((header[2] & 0xF) + 1) * 4;
  case Opcode::GX_LOAD_INDX_A:
  case Opcode::GX_LOAD_INDX_B:
  case Opcode::GX_LOAD_INDX_C:
  case Opcode::GX_LOAD_INDX_D:
  case Opcode::GX_LOAD_BP_REG:
    return 5;
  case Opcode::GX_CMD_CALL_DL:
    return 9;
  default:
    if (opcode < Opcode::GX_PRIMITIVE_START || opcode > Opcode::GX_PRIMITIVE_END)
    {
      m_failed = true;
      return 0;
    }
    if (size < 3)
      return 0;
    const VAT& format = m_state.vtx_attr[header[0] & OpcodeDecoder::GX_VAT_MASK];
    const u32 vertex_size = VertexLoaderBase::GetVertexSize(m_state.vtx_desc, format);
    return 3 + Common::swap16(header + 1) * vertex_size;
  }
}

void CommandReader::OnCommand(const u8* command, u32 call)
{
  switch (static_cast<Opcode>(command[0]))
  {
  case Opcode::GX_LOAD_CP_REG:
    OnFormat(command[1], Common::swap32(command + 2));
    break;
  case Opcode::GX_CMD_CALL_DL:
    // (Nintendo's library sends the address that the CPU uses. The GPU ignores the upper bits.)
    OnDisplayList(Common::swap32(command + 1) & 0x3FFFFFE0, Common::swap32(command + 5) & ~31,
                  call);
    break;
  case Opcode::GX_LOAD_BP_REG:
    switch (command[1])
    {
    case BPMEM_SETDRAWDONE:
    case BPMEM_PE_TOKEN_ID:
    case BPMEM_PE_TOKEN_INT_ID:
      m_record.AddSideEffect(CallRecord::SideEffect::GpuSignal);
      break;
    case BPMEM_TRIGGER_EFB_COPY:
      if (UPE_Copy{.Hex = Common::swap24(command + 2)}.copy_to_xfb)
      {
        m_record.AddSideEffect(CallRecord::SideEffect::FrameEnd);
        m_is_frame_end = true;
      }
      break;
    default:
      break;
    }
    break;
  default:
    if (static_cast<Opcode>(command[0]) >= Opcode::GX_PRIMITIVE_START)
      OnDraw(command[0], Common::swap16(command + 1), call);
    break;
  }
}

void CommandReader::OnFormat(u8 command, u32 value)
{
  const u32 vat = command & CP_VAT_MASK;
  u32 word;
  switch (command & CP_COMMAND_MASK)
  {
  case VCD_LO:
    word = VCD_LO_WORD;
    break;
  case VCD_HI:
    word = VCD_HI_WORD;
    break;
  case CP_VAT_REG_A:
    word = VAT_A_WORD + vat;
    break;
  case CP_VAT_REG_B:
    word = VAT_B_WORD + vat;
    break;
  case CP_VAT_REG_C:
    word = VAT_C_WORD + vat;
    break;
  default:
    return;
  }
  m_state.LoadCPReg(command, value);
  SetFormatWord(word, value);
}

void CommandReader::OnDraw(u8 command, u32 num_vertices, u32 call)
{
  if (num_vertices == 0)
    return;
  const u32 vat = command & OpcodeDecoder::GX_VAT_MASK;
  for (const u32 word :
       {VCD_LO_WORD, VCD_HI_WORD, VAT_A_WORD + vat, VAT_B_WORD + vat, VAT_C_WORD + vat})
  {
    m_record.UseFormat(word);
  }
  m_record.Draw(call);
}

void CommandReader::OnDisplayList(u32 address, u32 size, u32 call)
{
  const u8* data = m_get_memory(address, size);
  while (data && size != 0)
  {
    const u32 command_size = GetCommandSize(data, size);
    if (command_size == 0 || command_size > size)
    {
      // The GPU would do something odd here, but that has nothing to do with the commands after it.
      m_failed = false;
      return;
    }
    // (There are no display lists in display lists.)
    if (static_cast<Opcode>(data[0]) != Opcode::GX_CMD_CALL_DL)
      OnCommand(data, call);
    data += command_size;
    size -= command_size;
  }
}
}  // namespace DrawCode
