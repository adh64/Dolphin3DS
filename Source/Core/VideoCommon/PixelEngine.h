// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <mutex>

#include "Common/BitField.h"
#include "Common/CommonTypes.h"
#include "Common/Event.h"

class PointerWrap;

namespace Core
{
class System;
}
namespace CoreTiming
{
struct EventType;
}
namespace MMIO
{
class Mapping;
}

namespace PixelEngine
{
// internal hardware addresses
enum
{
  PE_ZCONF = 0x00,          // Z Config
  PE_ALPHACONF = 0x02,      // Alpha Config
  PE_DSTALPHACONF = 0x04,   // Destination Alpha Config
  PE_ALPHAMODE = 0x06,      // Alpha Mode Config
  PE_ALPHAREAD = 0x08,      // Alpha Read
  PE_CTRL_REGISTER = 0x0a,  // Control
  PE_TOKEN_REG = 0x0e,      // Token
  PE_BBOX_LEFT = 0x10,      // Bounding Box Left Pixel
  PE_BBOX_RIGHT = 0x12,     // Bounding Box Right Pixel
  PE_BBOX_TOP = 0x14,       // Bounding Box Top Pixel
  PE_BBOX_BOTTOM = 0x16,    // Bounding Box Bottom Pixel

  // NOTE: Order not verified
  // These indicate the number of quads that are being used as input/output for each particular
  // stage
  PE_PERF_ZCOMP_INPUT_ZCOMPLOC_L = 0x18,
  PE_PERF_ZCOMP_INPUT_ZCOMPLOC_H = 0x1a,
  PE_PERF_ZCOMP_OUTPUT_ZCOMPLOC_L = 0x1c,
  PE_PERF_ZCOMP_OUTPUT_ZCOMPLOC_H = 0x1e,
  PE_PERF_ZCOMP_INPUT_L = 0x20,
  PE_PERF_ZCOMP_INPUT_H = 0x22,
  PE_PERF_ZCOMP_OUTPUT_L = 0x24,
  PE_PERF_ZCOMP_OUTPUT_H = 0x26,
  PE_PERF_BLEND_INPUT_L = 0x28,
  PE_PERF_BLEND_INPUT_H = 0x2a,
  PE_PERF_EFB_COPY_CLOCKS_L = 0x2c,
  PE_PERF_EFB_COPY_CLOCKS_H = 0x2e,
};

// ReadMode specifies the returned alpha channel for EFB peeks
enum class AlphaReadMode : u16
{
  Read00 = 0,    // Always read 0x00
  ReadFF = 1,    // Always read 0xFF
  ReadNone = 2,  // Always read the real alpha value
};

// Note: These enums are (assumed to be) identical to the one in BPMemory, but the base type is set
// to u16 instead of u32 for BitField
enum class CompareMode : u16
{
  Never = 0,
  Less = 1,
  Equal = 2,
  LEqual = 3,
  Greater = 4,
  NEqual = 5,
  GEqual = 6,
  Always = 7
};

union UPEZConfReg
{
  u16 hex = 0;
  BitField<0, 1, bool, u16> z_comparator_enable;
  BitField<1, 3, CompareMode, u16> function;
  BitField<4, 1, bool, u16> z_update_enable;
};

enum class SrcBlendFactor : u16
{
  Zero = 0,
  One = 1,
  DstClr = 2,
  InvDstClr = 3,
  SrcAlpha = 4,
  InvSrcAlpha = 5,
  DstAlpha = 6,
  InvDstAlpha = 7
};

enum class DstBlendFactor : u16
{
  Zero = 0,
  One = 1,
  SrcClr = 2,
  InvSrcClr = 3,
  SrcAlpha = 4,
  InvSrcAlpha = 5,
  DstAlpha = 6,
  InvDstAlpha = 7
};

enum class LogicOp : u16
{
  Clear = 0,
  And = 1,
  AndReverse = 2,
  Copy = 3,
  AndInverted = 4,
  NoOp = 5,
  Xor = 6,
  Or = 7,
  Nor = 8,
  Equiv = 9,
  Invert = 10,
  OrReverse = 11,
  CopyInverted = 12,
  OrInverted = 13,
  Nand = 14,
  Set = 15
};

union UPEAlphaConfReg
{
  u16 hex = 0;
  BitField<0, 1, bool, u16> blend;  // Set for GX_BM_BLEND or GX_BM_SUBTRACT
  BitField<1, 1, bool, u16> logic;  // Set for GX_BM_LOGIC
  BitField<2, 1, bool, u16> dither;
  BitField<3, 1, bool, u16> color_update_enable;
  BitField<4, 1, bool, u16> alpha_update_enable;
  BitField<5, 3, DstBlendFactor, u16> dst_factor;
  BitField<8, 3, SrcBlendFactor, u16> src_factor;
  BitField<11, 1, bool, u16> subtract;  // Set for GX_BM_SUBTRACT
  BitField<12, 4, LogicOp, u16> logic_op;
};

union UPEDstAlphaConfReg
{
  u16 hex = 0;
  BitField<0, 8, u8, u16> alpha;
  BitField<8, 1, bool, u16> enable;
};

union UPEAlphaModeConfReg
{
  u16 hex = 0;
  BitField<0, 8, u8, u16> threshold;
  // Yagcd and libogc use 8 bits for this, but the enum only needs 3
  BitField<8, 3, CompareMode, u16> compare_mode;
};

union UPEAlphaReadReg
{
  u16 hex = 0;
  BitField<0, 2, AlphaReadMode, u16> read_mode;
};

// fifo Control Register
union UPECtrlReg
{
  u16 hex = 0;
  BitField<0, 1, bool, u16> pe_token_enable;
  BitField<1, 1, bool, u16> pe_finish_enable;
  BitField<2, 1, bool, u16> pe_token;   // Write only
  BitField<3, 1, bool, u16> pe_finish;  // Write only
};

// What happens when the game is to know of a token before the video thread comes to it.
enum class EarlyToken
{
  Raised,
  Passed,  // the video thread has come to it already
  NotYet,  // the game has yet to handle an older one
};

class PixelEngineManager
{
public:
  explicit PixelEngineManager(Core::System& system);

  void Init();
  void DoState(PointerWrap& p);

  void RegisterMMIO(MMIO::Mapping* mmio, u32 base);

  static constexpr u32 NO_ADDRESS = 0xFFFFFFFF;

  // gfx backend support
  // The last parameter is where the command is in the game's FIFO, if that's known.
  void SetToken(const u16 token, const bool interrupt, int cycle_delay,
                u32 fifo_address = NO_ADDRESS);
  void SetFinish(int cycle_delay, u32 fifo_address = NO_ADDRESS);
  AlphaReadMode GetAlphaReadMode() const { return m_alpha_read.read_mode; }

  // A game can go on with its next frame while the video thread still draws the last one (see
  // Fifo::FifoManager::OnIdle). It then gets the interrupt for the end of the frame, or for a token
  // before that, before the video thread comes to the command for it.

  // The command that the video thread has yet to come to although the game has had the interrupt.
  u32 GetEarlyFinish() const { return m_early_finish.load(std::memory_order_acquire); }

  // For the CPU thread: raises the interrupt for the command at this address in the FIFO, this many
  // bytes before the FIFO's end. Returns false if the video thread has come to it already, and then
  // raises the interrupt itself.
  bool SetFinishEarly(u32 fifo_address, u32 bytes_before_end);
  // The same for a token with an interrupt. The game gets to know of one at a time.
  EarlyToken SetTokenEarly(u16 token, u32 fifo_address, u32 bytes_before_end);

  // For the CPU thread: gives the video thread this long to come to the early finish. Returns
  // whether it has.
  bool WaitForEarlyFinish(std::chrono::milliseconds time);

  // For the CPU thread, when there is nothing left in the FIFO.
  void ForgetEarlyFinish();

  // For the video thread: the last token with an interrupt that it has come to, and how many there
  // were since the end of the last frame.
  u32 GetLastToken() const { return m_last_token; }
  u32 GetTokensInFrame() const { return m_tokens_in_frame; }

  // Whether the CPU thread has yet to handle a token or finish from the video thread.
  bool IsEventRaised() const { return m_event_raised.load(std::memory_order_acquire); }

  // How many of these commands the video thread has come to.
  u32 GetFinishCount() const { return m_finish_count.load(std::memory_order_acquire); }

  // For the video thread, once the game's FIFO doesn't count the commands that it has run any more.
  void OnCommandsRead();

private:
  bool HasPassed(u32 bytes_before_end) const;
  bool HasDone(u32 bytes_before_end) const;
  void RaiseEvent(int cycles_into_future);
  void UpdateInterrupts();
  void SetTokenFinish_OnMainThread(u64 userdata, s64 cycles_late);

  static void SetTokenFinish_OnMainThread_Static(Core::System& system, u64 userdata,
                                                 s64 cycles_late);

  // STATE_TO_SAVE
  UPEZConfReg m_z_conf;
  UPEAlphaConfReg m_alpha_conf;
  UPEDstAlphaConfReg m_dst_alpha_conf;
  UPEAlphaModeConfReg m_alpha_mode_conf;
  UPEAlphaReadReg m_alpha_read;
  UPECtrlReg m_control;

  std::mutex m_token_finish_mutex;
  // The video thread only changes it where it passes a finish that the game knows of already.
  std::atomic<u16> m_token = 0;
  u16 m_token_pending = 0;
  bool m_token_interrupt_pending = false;
  bool m_finish_interrupt_pending = false;
  std::atomic<bool> m_event_raised = false;

  // These change with m_token_finish_mutex locked: the finish and the tokens that the game knows of
  // though the video thread has yet to come to them, in the order in which it does.
  std::atomic<u32> m_early_finish = NO_ADDRESS;
  std::array<u32, 4> m_early_tokens{};
  u32 m_num_early_tokens = 0;
  // The last finish or token with an interrupt that the video thread has come to, as long as the
  // FIFO still counts it as unread.
  u32 m_passed = NO_ADDRESS;
  Common::Event m_early_finish_passed;
  std::atomic<u32> m_finish_count = 0;

  // Only for the video thread.
  u32 m_last_token = NO_ADDRESS;
  u32 m_tokens_in_frame = 0;

  bool m_signal_token_interrupt = false;
  bool m_signal_finish_interrupt = false;

  CoreTiming::EventType* m_event_type_set_token_finish = nullptr;

  Core::System& m_system;
};

}  // namespace PixelEngine
