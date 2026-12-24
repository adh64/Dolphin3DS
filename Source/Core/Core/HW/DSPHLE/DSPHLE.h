// Copyright 2011 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <thread>

#include "Common/CommonTypes.h"
#include "Common/Event.h"
#include "Core/DSPEmulator.h"
#include "Core/HW/DSP.h"
#include "Core/HW/DSPHLE/MailHandler.h"

namespace Core
{
class System;
}
namespace CoreTiming
{
struct EventType;
}
class PointerWrap;

namespace DSP::HLE
{
class UCodeInterface;

class DSPHLE : public DSPEmulator
{
public:
  explicit DSPHLE(Core::System& system);
  DSPHLE(const DSPHLE& other) = delete;
  DSPHLE(DSPHLE&& other) = delete;
  DSPHLE& operator=(const DSPHLE& other) = delete;
  DSPHLE& operator=(DSPHLE&& other) = delete;
  ~DSPHLE() override;

  bool Initialize(bool wii, bool dsp_thread) override;
  void Shutdown() override;
  bool IsLLE() const override { return false; }
  void DoState(PointerWrap& p) override;
  void PauseAndLock() override;
  void UnpauseAndUnlock() override;

  void DSP_WriteMailBoxHigh(bool cpu_mailbox, u16 value) override;
  void DSP_WriteMailBoxLow(bool cpu_mailbox, u16 value) override;
  u16 DSP_ReadMailBoxHigh(bool cpu_mailbox) override;
  u16 DSP_ReadMailBoxLow(bool cpu_mailbox) override;
  u16 DSP_ReadControlRegister() override;
  u16 DSP_WriteControlRegister(u16 value) override;
  void DSP_Update(int cycles) override;
  void DSP_StopSoundStream() override;
  u32 DSP_UpdateRate() override;

  CMailHandler& AccessMailHandler() { return m_mail_handler; }
  void SetUCode(u32 crc);
  void SwapUCode(u32 crc);
  void OnNewUCode();

  // For what takes long, such as mixing the game's sounds. A real DSP does that beside the CPU. If
  // this system has a core to spare, `work` runs on a thread of its own, too: it may only use the
  // ucode's own state and the emulated memory, and send mails. The game gets those when `min_time`
  // has passed, or if the work isn't done then, after `max_time`, for which the CPU thread waits if
  // it has to. These are microseconds of the emulated time. It also gets them before its next mail
  // to the DSP. Then `finish` runs on the CPU thread.
  void RunBesideCPU(std::function<void()> work, std::function<void()> finish, int min_time,
                    int max_time);

  Core::System& GetSystem() const { return m_system; }

private:
  void SendMailToDSP(u32 mail);

  void WorkThread();
  void ScheduleFinish(int microseconds);
  // Finishes the work if it's done or has no more time.
  void TryToFinishWork();
  // Waits for the work, sends its mails and runs its `finish`.
  void FinishWork();
  // Waits for the work. That's all: the DSP is reset before it could finish.
  void DropWork();

  // Fake mailbox utility
  struct DSPState
  {
    u32 cpu_mailbox;
    u32 dsp_mailbox;

    void Reset()
    {
      cpu_mailbox = 0x00000000;
      dsp_mailbox = 0x00000000;
    }

    DSPState() { Reset(); }
  };
  DSPState m_dsp_state;

  std::unique_ptr<UCodeInterface> m_ucode;
  std::unique_ptr<UCodeInterface> m_last_ucode;

  DSP::UDSPControl m_dsp_control;
  u64 m_control_reg_init_code_clear_time = 0;
  CMailHandler m_mail_handler;

  std::function<void()> m_work;
  std::function<void()> m_finish_work;  // Only set while there is work.
  int m_time_after_first_try = 0;       // In microseconds.
  bool m_is_in_step = false;
  CoreTiming::EventType* m_event_type_finish_work = nullptr;
  std::thread m_work_thread;
  Common::Event m_work_ready;
  Common::Event m_work_done;
  std::atomic<bool> m_is_work_done{false};
  u64 m_work_ready_time = 0;

  Core::System& m_system;
};
}  // namespace DSP::HLE
