// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "Common/BlockingLoop.h"
#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/Event.h"
#include "Common/Flag.h"
#include "VideoCommon/FrameSkip.h"
#include "VideoCommon/LateReadCheck.h"

class PointerWrap;

namespace Core
{
class System;
}
namespace CoreTiming
{
struct EventType;
}
namespace PixelEngine
{
enum class EarlyToken;
}

namespace Fifo
{
// Used for diagnostics.
enum class SyncGPUReason
{
  Other,
  Wraparound,
  EFBPoke,
  PerfQuery,
  BBox,
  Swap,
  AuxSpace,
};

// What the game does with a register that says how far the GPU is.
enum class RegisterAccess
{
  Read,
  Write,
};

class FifoManager final
{
public:
  explicit FifoManager(Core::System& system);
  FifoManager(const FifoManager& other) = delete;
  FifoManager(FifoManager&& other) = delete;
  FifoManager& operator=(const FifoManager& other) = delete;
  FifoManager& operator=(FifoManager&& other) = delete;
  ~FifoManager();

  void Init();
  void Shutdown();
  void Prepare();  // Must be called from the CPU thread.
  void DoState(PointerWrap& f);
  void PauseAndLock();
  void RestoreState(bool was_running);
  void UpdateWantDeterminism(bool want);
  bool UseDeterministicGPUThread() const { return m_use_deterministic_gpu_thread; }
  bool UseSyncGPU() const { return m_config_sync_gpu; }

  // In deterministic GPU thread mode this waits for the GPU to be done with pending work.
  void SyncGPU(SyncGPUReason reason, bool may_move_read_ptr = true);

  // In single core mode, this runs the GPU for a single slice.
  // In dual core mode, this synchronizes with the GPU thread.
  void SyncGPUForRegisterAccess(RegisterAccess access = RegisterAccess::Read);

  void PushFifoAuxBuffer(const void* ptr, size_t size);
  void* PopFifoAuxBuffer(size_t size);

  // For the CPU thread: waits until the GPU thread is done with all commands.
  void FlushGpu(FrameSkip::CpuWait reason);
  void RunGpu();

  // For the CPU thread, after the game has switched off that the GPU reads the FIFO. The video
  // thread may still be in the middle of some commands, and changes the FIFO's registers after
  // them.
  void WaitUntilReadsStop();

  // For the CPU thread, when the game has nothing to do until the next timed event. It may be
  // waiting for the video thread. This gives the video thread the time to finish or to raise an
  // interrupt, or lets the game go ahead with its next frame while the last one is still being
  // drawn.
  void OnIdle();

  // For the video thread, after it has scheduled an event for the CPU thread.
  void OnEventRaised();

  // For the CPU thread, when the game gets to know of a token or a finish from the GPU.
  void OnTokenOrFinish(bool is_finish, u32 last_command);

  // For the video thread, when it has come to a breakpoint that the game doesn't know of yet.
  void OnBreakpoint();

  // For the video thread, when it comes to a token after the game got to know of a later one.
  void OnTokenOutOfOrder(u16 token);

  // For the CPU thread, before something that depends on how far the video thread is: waits for it
  // if the game has gone ahead of it, or has gone on in the middle of a frame.
  void CatchUp();

  // For the video thread: where one of the commands that it is running is in the game's FIFO.
  u32 GetFifoAddress(const u8* command) const;

  // Whether the game may have gone on already although the commands that the video thread is
  // running are from before that: with its next frame, or in the middle of a frame.
  bool IsGameAhead() const;

  // For the video thread, when it writes something to emulated RAM that wasn't there after the last
  // frame. If the game went ahead, it could use this memory for something else by then, so it
  // doesn't for the next few frames.
  void OnRamWrite();
  // It has written there, so whatever is different now, it wasn't the game that has changed it.
  void OnOwnWrite(const u8* data, u32 size);

  // For the video thread, when a command makes it read `size` bytes of emulated RAM.
  void OnRamRead(const u8* data, u32 size, LateReadCheck::Kind kind);

  // For the video thread, when it comes to the end of a frame, before the game can hear of that
  // from it.
  void OnFrameDone();

  // For the video thread, when a display list makes no sense and the game has gone ahead. That may
  // be the reason, so the game doesn't do it in this way any more.
  void OnBrokenDisplayList();

  void GpuMaySleep();
  void RunGpuLoop();
  void ExitGpuLoop();
  void EmulatorState(bool running);
  void ResetVideoBuffer();

private:
  // After something has gone wrong, it isn't tried again for some frames: for more of them each
  // time, if it goes wrong again soon.
  class Pause
  {
  public:
    void Start();
    void OnFrame();
    bool IsOver() const { return m_frames_left == 0; }
    u32 GetLength() const { return m_length; }

  private:
    u32 m_length = 0;
    u32 m_frames_left = 0;
    u32 m_frames_since = 0;
  };

  // The end of a frame (GXSetDrawDone) in the FIFO.
  struct FinishCommand
  {
    u32 bytes_before_end;  // from the start of the command to the FIFO's write pointer
    bool is_last;          // there are only zeros after it
  };

  // The commands for a token with an interrupt (GXSetDrawSync) in the FIFO.
  struct TokenCommand
  {
    static constexpr u32 SIZE = 10;
    u32 bytes_before_end;
    u16 token;
  };

  void RefreshConfig();
  u32 GetReadSize(u32 read_ptr) const;
  void ReadDataFromFifo(u32 read_ptr, u32 size);
  u32 RunFifoInPlace(u32 read_ptr, u32 size);
  void ReadDataFromFifoOnCPU(u32 read_ptr);
  void SetSafeReadPointer(u32 read_pointer, u32 bytes_left);
  int RunGpuOnCpu(int ticks);
  int WaitForGpuThread(int ticks);
  void WaitForCommands(FrameSkip::CpuWait reason, bool or_event);
  bool WaitForLastFrame();
  std::optional<FrameSkip::CpuWait> LetGameGoAhead();
  std::optional<FrameSkip::CpuWait> LetGamePassBreakpoint(u64 now);
  std::optional<PixelEngine::EarlyToken> LetGameHearOfToken(u32 bytes_after);
  PixelEngine::EarlyToken RaiseEarly(const TokenCommand& command);
  bool LetGameGoOnInMidFrame(u64 now);
  bool CanGoOnInMidFrame(u64 now);
  void OnRegisterRead();
  const u8* GetLastCommands(u32 bytes_before_end, u32 size, u8* buffer) const;
  std::optional<FinishCommand> FindFinish() const;
  std::optional<TokenCommand> FindToken(u32 bytes_before_end, u32 bytes_after) const;
  void TraceBusy();
  void TraceIdle();
  static void SyncGPUCallback(Core::System& system, u64 ticks, s64 cyclesLate);

  static constexpr u32 FIFO_SIZE = 2 * 1024 * 1024;

  Common::BlockingLoop m_gpu_mainloop;

  Common::Flag m_emu_running_state;

  // Most of this array is unlikely to be faulted in...
  u8 m_fifo_aux_data[FIFO_SIZE]{};
  u8* m_fifo_aux_write_ptr = nullptr;
  u8* m_fifo_aux_read_ptr = nullptr;

  // This could be in SConfig, but it depends on multiple settings
  // and can change at runtime.
  bool m_use_deterministic_gpu_thread = false;

  CoreTiming::EventType* m_event_sync_gpu = nullptr;

  // STATE_TO_SAVE
  u8* m_video_buffer = nullptr;
  u8* m_video_buffer_read_ptr = nullptr;
  std::atomic<u8*> m_video_buffer_write_ptr = nullptr;
  std::atomic<u8*> m_video_buffer_seen_ptr = nullptr;
  u8* m_video_buffer_pp_read_ptr = nullptr;
  // The read_ptr is always owned by the GPU thread.  In normal mode, so is the
  // write_ptr, despite it being atomic.  In deterministic GPU thread mode,
  // things get a bit more complicated:
  // - The seen_ptr is written by the GPU thread, and points to what it's already
  // processed as much of as possible - in the case of a partial command which
  // caused it to stop, not the same as the read ptr.  It's written by the GPU,
  // under the lock, and updating the cond.
  // - The write_ptr is written by the CPU thread after it copies data from the
  // FIFO.  Maybe someday it will be under the lock.  For now, because RunGpuLoop
  // polls, it's just atomic.
  // - The pp_read_ptr is the CPU preprocessing version of the read_ptr.

  // Host address minus FIFO address of the commands that the video thread is running. Only for
  // commands that a backend takes straight from the FIFO.
  uintptr_t m_command_offset = 0;

  // The emulated time when the game last went ahead of the video thread.
  u64 m_ahead_since = 0;
  // This game changes what the video thread still has to read: at the end of a frame, or in the
  // middle.
  std::atomic<bool> m_stay_in_step = false;
  std::atomic<bool> m_wait_in_mid_frame = false;
  // While the CPU thread waits in FlushGpu().
  std::atomic<bool> m_flushing = false;
  // How often the video thread has written to emulated RAM, and in how many frames the game has
  // changed something that the video thread had only just read. Then how much of that the CPU
  // thread knows of.
  std::atomic<u32> m_ram_writes = 0;
  std::atomic<u32> m_changed_frames = 0;
  u32 m_seen_ram_writes = 0;
  u32 m_seen_changed_frames = 0;
  // For how many more frames the game stays in step because of that, how long the last pause for a
  // changed frame was, and how many frames the game has gone ahead of since then.
  u32 m_frames_in_step = 0;
  u32 m_counted_frame = 0;  // the last frame in step, by the number of frames that came before it
  FrameSkip::CpuWait m_in_step_reason = FrameSkip::CpuWait::InStep;
  u32 m_pause = 0;
  u32 m_frames_ahead = 0;
  // The game went on in the middle of a frame, and doesn't know of the end of this frame yet.
  std::atomic<bool> m_went_on_in_mid_frame = false;
  // How much it had sent when it did, as long as it hasn't heard of the GPU since then.
  std::optional<u32> m_went_on_at;
  // How many breakpoints in a row the video thread has come to without a token on the way that the
  // game would have to know of first, apart from one right before the breakpoint.
  std::atomic<u32> m_plain_breakpoints = 0;
  // Once the game has gone on past such a breakpoint, the place in the FIFO up to which it knows of
  // all tokens.
  std::optional<u32> m_tokens_known_until;
  // How often the game has looked at how far the GPU is without sending anything, and how much it
  // had sent by then.
  u32 m_looks = 0;
  u32 m_looks_position = 0;
  // The emulated time when the game last got to know that the GPU is done.
  u64 m_last_finish_time = 0;
  // While the game waits in the middle of a frame after all.
  Pause m_mid_frame_pause;
  // How often something went wrong because the game went on in the middle of a frame: it changed
  // what the video thread had only just read, or missed a token. Then how much of that the CPU
  // thread knows of.
  std::atomic<u32> m_mid_frame_mistakes = 0;
  u32 m_seen_mid_frame_mistakes = 0;
  // Only for the video thread: what it has read in the frame that ends at m_late_finish, and
  // whether that began in the middle of the frame.
  LateReadCheck m_late_reads;
  u32 m_late_finish = 0;
  bool m_late_from_mid_frame = false;
  // Only for the video thread: when it ran out of commands, in microseconds, or 0 if it hasn't.
  u64 m_idle_since = 0;

  std::atomic<int> m_sync_ticks = 0;
  bool m_syncing_suspended = false;
  Common::Event m_sync_wakeup_event;

  std::optional<Config::ConfigChangedCallbackID> m_config_callback_id = std::nullopt;
  bool m_config_sync_gpu = false;
  int m_config_sync_gpu_max_distance = 0;
  int m_config_sync_gpu_min_distance = 0;
  float m_config_sync_gpu_overclock = 0.0f;
  bool m_config_game_ahead = false;

  Core::System& m_system;
};

bool AtBreakpoint(Core::System& system);
}  // namespace Fifo
