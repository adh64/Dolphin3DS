// Copyright 2011 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/DSPHLE/DSPHLE.h"

#include <utility>

#include "Common/ChunkFile.h"
#include "Common/CommonTypes.h"
#include "Common/MsgHandler.h"
#include "Common/Thread.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/DSPHLE/UCodes/UCodes.h"
#include "Core/HW/SystemTimers.h"
#include "Core/System.h"

#ifdef __3DS__
#include "Common/CTR/Cores.h"
#include "Common/CTR/CpuProfile.h"
#include "Common/Timer.h"
#endif

namespace DSP::HLE
{
namespace
{
// Elsewhere, the emulated CPU doesn't need help.
bool HasCoreToSpare()
{
#ifdef __3DS__
  return Common::CTR::GetHelperCore() != Common::CTR::USUAL_CORE;
#else
  return false;
#endif
}
}  // namespace

DSPHLE::DSPHLE(Core::System& system) : m_mail_handler(system.GetDSP()), m_system(system)
{
}

DSPHLE::~DSPHLE() = default;

bool DSPHLE::Initialize(bool wii, bool dsp_thread)
{
  m_wii = wii;
  m_ucode = nullptr;
  m_last_ucode = nullptr;

  SetUCode(UCODE_ROM);

  m_dsp_control.Hex = 0;
  m_dsp_control.DSPHalt = 1;
  m_dsp_control.DSPInit = 1;
  m_mail_handler.SetHalted(m_dsp_control.DSPHalt);

  m_dsp_state.Reset();

  m_event_type_finish_work = m_system.GetCoreTiming().RegisterEvent(
      "DSPHLEFinishWork", [this](Core::System&, u64, s64) { TryToFinishWork(); });
  // For games that need the same timing each time.
  m_is_in_step = !Config::Get(Config::MAIN_GAME_AHEAD_OF_VIDEO);
  if (HasCoreToSpare())
  {
#ifdef __3DS__
    Common::CTR::ExpectSoundThread();
#endif
    m_work_thread = std::thread(&DSPHLE::WorkThread, this);
  }

  return true;
}

void DSPHLE::DSP_StopSoundStream()
{
}

void DSPHLE::Shutdown()
{
  DropWork();
  if (m_work_thread.joinable())
  {
    // Nothing to do: that ends the thread.
    m_work = nullptr;
    m_work_ready.Set();
    m_work_thread.join();
  }

  m_ucode = nullptr;
}

void DSPHLE::WorkThread()
{
  Common::SetCurrentThreadName("DSP HLE work");

  while (true)
  {
    m_work_ready.Wait();
    if (!m_work)
      return;

#ifdef __3DS__
    const u64 start = Common::Timer::NowUs();
    m_work();
    const u64 end = Common::Timer::NowUs();
    Common::CTR::CpuProfile::s_sound_work.Add(static_cast<u32>(end - start),
                                              static_cast<u32>(start - m_work_ready_time));
#else
    m_work();
#endif
    m_is_work_done.store(true, std::memory_order_release);
    m_work_done.Set();
  }
}

void DSPHLE::RunBesideCPU(std::function<void()> work, std::function<void()> finish, int min_time,
                          int max_time)
{
  if (!m_work_thread.joinable())
  {
    work();
    finish();
    return;
  }

  FinishWork();
  m_work = std::move(work);
  m_finish_work = std::move(finish);
  m_mail_handler.HoldMails();
  m_is_work_done.store(false, std::memory_order_relaxed);
#ifdef __3DS__
  m_work_ready_time = Common::Timer::NowUs();
#endif
  m_work_ready.Set();

  ScheduleFinish(min_time);
  m_time_after_first_try = m_is_in_step ? 0 : max_time - min_time;
}

void DSPHLE::ScheduleFinish(int microseconds)
{
  const s64 ticks_per_microsecond = m_system.GetSystemTimers().GetTicksPerSecond() / 1'000'000;
  m_system.GetCoreTiming().ScheduleEvent(ticks_per_microsecond * microseconds,
                                         m_event_type_finish_work);
}

void DSPHLE::TryToFinishWork()
{
  // Emulated time passes quickly while the game does nothing. Then this is often too early for the
  // work, but if the game has something else to do soon, it can do that first.
  if (m_time_after_first_try != 0 && !m_is_work_done.load(std::memory_order_acquire))
  {
    ScheduleFinish(std::exchange(m_time_after_first_try, 0));
    return;
  }
  FinishWork();
}

void DSPHLE::FinishWork()
{
  if (!m_finish_work)
    return;

#ifdef __3DS__
  namespace CpuProfile = Common::CTR::CpuProfile;
  const CpuProfile::Scope scope(CpuProfile::Activity::Audio);
#endif
  {
#ifdef __3DS__
    const CpuProfile::Scope waiting(CpuProfile::Activity::Audio, CpuProfile::ON_OTHER_CORE);
#endif
    m_work_done.Wait();
  }
  m_system.GetCoreTiming().RemoveEvent(m_event_type_finish_work);
  m_mail_handler.SendHeldMails();
  std::exchange(m_finish_work, nullptr)();
}

void DSPHLE::DropWork()
{
  if (!m_finish_work)
    return;

  m_work_done.Wait();
  m_system.GetCoreTiming().RemoveEvent(m_event_type_finish_work);
  m_finish_work = nullptr;
}

void DSPHLE::DSP_Update(int cycles)
{
  // While it works, it has nothing else to do.
  if (m_ucode != nullptr && !m_finish_work)
    m_ucode->Update();
}

u32 DSPHLE::DSP_UpdateRate()
{
  // AX HLE uses 3ms (Wii) or 5ms (GC) timing period
  // But to be sure, just update the HLE every ms.
  const u32 ticks_per_ms = m_system.GetSystemTimers().GetTicksPerSecond() / 1000;
#ifdef __3DS__
  // The game's code has to stop for each update, and nearly all of them have nothing to do.
  constexpr u32 QUIET_PERIOD_MS = 100;
  if (!m_ucode || !m_ucode->NeedsUpdates())
    return ticks_per_ms * QUIET_PERIOD_MS;
#endif
  return ticks_per_ms;
}

// The new one may need updates, in contrast to the last one.
void DSPHLE::OnNewUCode()
{
#ifdef __3DS__
  auto& system_timers = m_system.GetSystemTimers();
  system_timers.RescheduleDSP(m_system.GetCoreTiming().GetTicks() +
                              system_timers.GetTicksPerSecond() / 2000);
#endif
}

void DSPHLE::SendMailToDSP(u32 mail)
{
  if (m_ucode != nullptr)
  {
#ifdef __3DS__
    const Common::CTR::CpuProfile::Scope scope(Common::CTR::CpuProfile::Activity::Audio);
#endif
    DEBUG_LOG_FMT(DSP_MAIL, "CPU writes {:#010x}", mail);
    FinishWork();
    m_ucode->HandleMail(mail);
  }
}

void DSPHLE::SetUCode(u32 crc)
{
  DropWork();
  m_mail_handler.ClearPending();
  m_ucode = UCodeFactory(crc, this, m_wii);
  m_ucode->Initialize();
  OnNewUCode();
}

// TODO do it better?
// Assumes that every odd call to this func is by the persistent ucode.
// Even callers are deleted.
void DSPHLE::SwapUCode(u32 crc)
{
  FinishWork();
  m_mail_handler.ClearPending();

  if (m_last_ucode && UCodeInterface::GetCRC(m_last_ucode.get()) == crc)
  {
    m_ucode = std::move(m_last_ucode);
  }
  else
  {
    if (!m_last_ucode)
      m_last_ucode = std::move(m_ucode);
    m_ucode = UCodeFactory(crc, this, m_wii);
    m_ucode->Initialize();
  }
  OnNewUCode();
}

void DSPHLE::DoState(PointerWrap& p)
{
  FinishWork();

  bool is_hle = true;
  p.Do(is_hle);
  if (!is_hle && p.IsReadMode())
  {
    Core::DisplayMessage("State is incompatible with current DSP engine. Aborting load state.",
                         3000);
    p.SetVerifyMode();
    return;
  }

  p.Do(m_dsp_control);
  p.Do(m_control_reg_init_code_clear_time);
  p.Do(m_dsp_state);

  int ucode_crc = UCodeInterface::GetCRC(m_ucode.get());
  int ucode_crc_before_load = ucode_crc;
  int last_ucode_crc = UCodeInterface::GetCRC(m_last_ucode.get());
  int last_ucode_crc_before_load = last_ucode_crc;

  p.Do(ucode_crc);
  p.Do(last_ucode_crc);

  // if a different type of ucode was being used when the savestate was created,
  // we have to reconstruct the old type of ucode so that we have a valid thing to call DoState on.
  const bool same_ucode = ucode_crc == ucode_crc_before_load;
  const bool same_last_ucode = last_ucode_crc == last_ucode_crc_before_load;
  auto ucode = same_ucode ? std::move(m_ucode) : UCodeFactory(ucode_crc, this, m_wii);
  auto last_ucode =
      same_last_ucode ? std::move(m_last_ucode) : UCodeFactory(last_ucode_crc, this, m_wii);

  if (ucode)
    ucode->DoState(p);
  if (last_ucode)
    last_ucode->DoState(p);

  m_ucode = std::move(ucode);
  m_last_ucode = std::move(last_ucode);

  m_mail_handler.DoState(p);
}

// Mailbox functions
u16 DSPHLE::DSP_ReadMailBoxHigh(bool cpu_mailbox)
{
  if (cpu_mailbox)
  {
    return (m_dsp_state.cpu_mailbox >> 16) & 0xFFFF;
  }
  else
  {
    return AccessMailHandler().ReadDSPMailboxHigh();
  }
}

u16 DSPHLE::DSP_ReadMailBoxLow(bool cpu_mailbox)
{
  if (cpu_mailbox)
  {
    return m_dsp_state.cpu_mailbox & 0xFFFF;
  }
  else
  {
    return AccessMailHandler().ReadDSPMailboxLow();
  }
}

void DSPHLE::DSP_WriteMailBoxHigh(bool cpu_mailbox, u16 value)
{
  if (cpu_mailbox)
  {
    m_dsp_state.cpu_mailbox = (m_dsp_state.cpu_mailbox & 0xFFFF) | (value << 16);
  }
  else
  {
    PanicAlertFmt("CPU can't write {:08x} to DSP mailbox", value);
  }
}

void DSPHLE::DSP_WriteMailBoxLow(bool cpu_mailbox, u16 value)
{
  if (cpu_mailbox)
  {
    m_dsp_state.cpu_mailbox = (m_dsp_state.cpu_mailbox & 0xFFFF0000) | value;
    SendMailToDSP(m_dsp_state.cpu_mailbox);
    // Mail sent so clear MSB to show that it is progressed
    m_dsp_state.cpu_mailbox &= 0x7FFFFFFF;
  }
  else
  {
    PanicAlertFmt("CPU can't write {:08x} to DSP mailbox", value);
  }
}

// Other DSP functions
u16 DSPHLE::DSP_WriteControlRegister(u16 value)
{
  DSP::UDSPControl temp(value);

  if (m_dsp_control.DSPHalt != temp.DSPHalt)
  {
    INFO_LOG_FMT(DSPHLE, "DSP_CONTROL halt bit changed: {:04x} -> {:04x}", m_dsp_control.Hex,
                 value);
    m_mail_handler.SetHalted(temp.DSPHalt);
  }

  if (temp.DSPReset)
  {
    SetUCode(UCODE_ROM);
    temp.DSPReset = 0;
  }

  // init - unclear if writing DSPInitCode does something. Clearing DSPInit immediately sets
  // DSPInitCode, which gets unset a bit later...
  if ((m_dsp_control.DSPInit != 0) && (temp.DSPInit == 0))
  {
    // Copy 1024(?) bytes of uCode from main memory 0x81000000 (or is it ARAM 00000000?)
    // to IMEM 0000 and jump to that code
    // TODO: Determine exactly how this initialization works
    // We could hash the input data, but this is only used for initialization purposes on licensed
    // games and by devkitpro, so there's no real point in doing so.
    // Datel has similar logic to retail games, but they clear bit 0x80 (DSP) instead of bit 0x800
    // (DSPInit) so they end up not using the init uCode.
    SetUCode(UCODE_INIT_AUDIO_SYSTEM);
    temp.DSPInitCode = 1;
    // Number obtained from real hardware on a Wii, but it's not perfectly consistent
    m_control_reg_init_code_clear_time = m_system.GetSystemTimers().GetFakeTimeBase() + 130;
  }

  m_dsp_control.Hex = temp.Hex;
  return m_dsp_control.Hex;
}

u16 DSPHLE::DSP_ReadControlRegister()
{
  if (m_dsp_control.DSPInitCode != 0)
  {
    if (m_system.GetSystemTimers().GetFakeTimeBase() >= m_control_reg_init_code_clear_time)
      m_dsp_control.DSPInitCode = 0;
    else
      m_system.GetCoreTiming().ForceExceptionCheck(50);  // Keep checking
  }
  return m_dsp_control.Hex;
}

void DSPHLE::PauseAndLock()
{
  // So that a savestate never has unfinished work.
  FinishWork();
}

void DSPHLE::UnpauseAndUnlock()
{
}
}  // namespace DSP::HLE
