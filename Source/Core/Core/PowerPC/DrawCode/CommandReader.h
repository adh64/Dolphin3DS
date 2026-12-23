// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Reads the graphics commands that a game sends while its calls are recorded, to tell which of them
// draw something.

#pragma once

#include <array>
#include <functional>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/DrawCode/CallRecord.h"
#include "VideoCommon/CPMemory.h"

namespace DrawCode
{
class CommandReader
{
public:
  // Returns nullptr if this isn't memory.
  using GetMemory = std::function<const u8*(u32 physical_address, u32 size)>;

  // `state` is what the GPU's vertex formats are set to. The next byte starts a new command.
  CommandReader(CallRecord& record, const CPState& state, GetMemory get_memory);

  // The innermost call sends these bytes.
  void Add(const u8* data, u32 size);
  // The same without the data. Returns false if it matters what that is. Most of the time, it's
  // some part of a vertex.
  bool AddToCommand(u32 size)
  {
    if (m_size < MAX_HEADER || size >= m_command_size - m_size || m_record.GetCall() != m_last_call)
    {
      return false;
    }
    m_size += size;
    return true;
  }

  // Whether the last command makes a frame visible.
  bool IsFrameEnd() const { return m_is_frame_end; }
  // There was something that isn't a command.
  bool HasFailed() const { return m_failed; }

private:
  // Which word of the record's vertex formats each register is.
  static constexpr u32 VCD_LO_WORD = 0;
  static constexpr u32 VCD_HI_WORD = 1;
  static constexpr u32 VAT_A_WORD = 2;
  static constexpr u32 VAT_B_WORD = VAT_A_WORD + CP_NUM_VAT_REG;
  static constexpr u32 VAT_C_WORD = VAT_B_WORD + CP_NUM_VAT_REG;
  void SetFormatWord(u32 word, u32 value)
  {
    m_record.SetStateWord(CallRecord::NUM_GQRS + word, value);
  }

  // The part of a command that says what it is, and how long.
  static constexpr u32 MAX_HEADER = 9;

  // Returns 0 if there aren't enough bytes to tell.
  u32 GetCommandSize(const u8* header, u32 size);
  // The command has been sent by this call and those that it has made.
  void OnCommand(const u8* command, u32 call);
  void OnFormat(u8 command, u32 value);
  void OnDraw(u8 command, u32 num_vertices, u32 call);
  void OnDisplayList(u32 address, u32 size, u32 call);

  CallRecord& m_record;
  CPState m_state;
  GetMemory m_get_memory;

  std::array<u8, MAX_HEADER> m_header{};
  // How much there is of the current command.
  u32 m_size = 0;
  // 0 as long as it isn't known.
  u32 m_command_size = 0;
  u32 m_command_call = 0;
  u32 m_last_call = 0;
  bool m_is_frame_end = false;
  bool m_failed = false;
};
}  // namespace DrawCode
