// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/Fifo.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <optional>

#include "Common/Align.h"
#include "Common/Assert.h"
#include "Common/BlockingLoop.h"
#include "Common/ChunkFile.h"
#include "Common/Event.h"
#include "Common/FPURoundMode.h"
#include "Common/Logging/Log.h"
#include "Common/MemoryUtil.h"
#include "Common/MsgHandler.h"
#include "Common/Timer.h"

#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/CoreTiming.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SystemTimers.h"
#include "Core/Host.h"
#include "Core/System.h"

#include "VideoCommon/AsyncRequests.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/CPMemory.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/DataReader.h"
#include "VideoCommon/DirectDraw.h"
#include "VideoCommon/FrameSkip.h"
#include "VideoCommon/FrameTrace.h"
#include "VideoCommon/FramebufferManager.h"
#include "VideoCommon/OpcodeDecoding.h"
#include "VideoCommon/PixelEngine.h"
#include "VideoCommon/VertexLoaderManager.h"
#include "VideoCommon/VertexManagerBase.h"
#include "VideoCommon/VideoBackendBase.h"

#ifdef __3DS__
#include "Common/CTR/CpuProfile.h"
#endif

namespace Fifo
{
static constexpr int GPU_TIME_SLOT_SIZE = 1000;

FifoManager::FifoManager(Core::System& system) : m_system{system}
{
}

FifoManager::~FifoManager() = default;

void FifoManager::RefreshConfig()
{
  m_config_sync_gpu = Config::Get(Config::MAIN_SYNC_GPU);
  m_config_sync_gpu_max_distance = Config::Get(Config::MAIN_SYNC_GPU_MAX_DISTANCE);
  m_config_sync_gpu_min_distance = Config::Get(Config::MAIN_SYNC_GPU_MIN_DISTANCE);
  m_config_sync_gpu_overclock = Config::Get(Config::MAIN_SYNC_GPU_OVERCLOCK);
  m_config_game_ahead = Config::Get(Config::MAIN_GAME_AHEAD_OF_VIDEO);
}

void FifoManager::DoState(PointerWrap& p)
{
  p.DoArray(m_video_buffer, FIFO_SIZE);
  u8* write_ptr = m_video_buffer_write_ptr;
  if (!p.DoPointer(write_ptr, m_video_buffer, FIFO_SIZE))
    return;
  m_video_buffer_write_ptr = write_ptr;
  if (!p.DoPointer(m_video_buffer_read_ptr, m_video_buffer, FIFO_SIZE))
    return;
  if (p.IsReadMode() && m_video_buffer_read_ptr > write_ptr)
  {
    p.SetMeasureMode();
    return;
  }
  if (p.IsReadMode() && m_use_deterministic_gpu_thread)
  {
    // We're good and paused, right?
    m_video_buffer_seen_ptr = m_video_buffer_pp_read_ptr = m_video_buffer_read_ptr;
  }

  p.Do(m_sync_ticks);
  p.Do(m_syncing_suspended);
}

void FifoManager::PauseAndLock()
{
  SyncGPU(SyncGPUReason::Other);
  EmulatorState(false);

  if (!m_system.IsDualCoreMode() || m_use_deterministic_gpu_thread)
    return;

  m_gpu_mainloop.WaitYield(std::chrono::milliseconds(100), Host_YieldToUI);
}

void FifoManager::RestoreState(const bool was_running)
{
  if (was_running)
    EmulatorState(true);
}

void FifoManager::Init()
{
  if (!m_config_callback_id)
    m_config_callback_id = Config::AddConfigChangedCallback([this] { RefreshConfig(); });
  RefreshConfig();

  // Padded so that SIMD overreads in the vertex loader are safe
  m_video_buffer = static_cast<u8*>(Common::AllocateMemoryPages(FIFO_SIZE + 4));
  ResetVideoBuffer();
  if (m_system.IsDualCoreMode())
    m_gpu_mainloop.Prepare();
  m_sync_ticks.store(0);
  m_ahead_since = 0;
  m_stay_in_step = false;
  m_ram_writes = 0;
  m_changed_frames = 0;
  m_seen_ram_writes = 0;
  m_seen_changed_frames = 0;
  m_frames_in_step = 0;
  m_pause = 0;
  m_frames_ahead = 0;
  m_late_reads.Clear();
  m_late_finish = PixelEngine::PixelEngineManager::NO_ADDRESS;
  m_idle_since = 0;
  FrameSkip::Reset();
}

void FifoManager::Shutdown()
{
  if (m_gpu_mainloop.IsRunning())
    PanicAlertFmt("FIFO shutting down while active");

  Common::FreeMemoryPages(m_video_buffer, FIFO_SIZE + 4);
  m_video_buffer = nullptr;
  m_video_buffer_write_ptr = nullptr;
  m_video_buffer_pp_read_ptr = nullptr;
  m_video_buffer_read_ptr = nullptr;
  m_video_buffer_seen_ptr = nullptr;
  m_fifo_aux_write_ptr = nullptr;
  m_fifo_aux_read_ptr = nullptr;

  if (m_config_callback_id)
  {
    Config::RemoveConfigChangedCallback(*m_config_callback_id);
    m_config_callback_id = std::nullopt;
  }
}

// May be executed from any thread, even the graphics thread.
// Created to allow for self shutdown.
void FifoManager::ExitGpuLoop()
{
  auto& command_processor = m_system.GetCommandProcessor();
  auto& fifo = command_processor.GetFifo();

  // This should break the wait loop in CPU thread
  fifo.bFF_GPReadEnable.store(0, std::memory_order_relaxed);
  FlushGpu(FrameSkip::CpuWait::ReadsOff);

  // Terminate GPU thread loop
  m_emu_running_state.Set();
  m_gpu_mainloop.Stop(Common::BlockingLoop::StopMode::NonBlock);
}

void FifoManager::EmulatorState(bool running)
{
  m_emu_running_state.Set(running);
  if (running)
    m_gpu_mainloop.Wakeup();
  else
    m_gpu_mainloop.AllowSleep();
}

void FifoManager::SyncGPU(SyncGPUReason reason, bool may_move_read_ptr)
{
  if (m_use_deterministic_gpu_thread)
  {
    m_gpu_mainloop.Wait();
    if (!m_gpu_mainloop.IsRunning())
      return;

    // Opportunistically reset FIFOs so we don't wrap around.
    if (may_move_read_ptr && m_fifo_aux_write_ptr != m_fifo_aux_read_ptr)
    {
      PanicAlertFmt("Aux FIFO not synced ({}, {})", fmt::ptr(m_fifo_aux_write_ptr),
                    fmt::ptr(m_fifo_aux_read_ptr));
    }

    memmove(m_fifo_aux_data, m_fifo_aux_read_ptr, m_fifo_aux_write_ptr - m_fifo_aux_read_ptr);
    m_fifo_aux_write_ptr -= (m_fifo_aux_read_ptr - m_fifo_aux_data);
    m_fifo_aux_read_ptr = m_fifo_aux_data;

    if (may_move_read_ptr)
    {
      u8* write_ptr = m_video_buffer_write_ptr;

      // what's left over in the buffer
      size_t size = write_ptr - m_video_buffer_pp_read_ptr;

      memmove(m_video_buffer, m_video_buffer_pp_read_ptr, size);
      // This change always decreases the pointers.  We write seen_ptr
      // after write_ptr here, and read it before in RunGpuLoop, so
      // 'write_ptr > seen_ptr' there cannot become spuriously true.
      m_video_buffer_write_ptr = write_ptr = m_video_buffer + size;
      m_video_buffer_pp_read_ptr = m_video_buffer;
      m_video_buffer_read_ptr = m_video_buffer;
      m_video_buffer_seen_ptr = write_ptr;
    }
  }
}

void FifoManager::PushFifoAuxBuffer(const void* ptr, size_t size)
{
  if (size > (size_t)(m_fifo_aux_data + FIFO_SIZE - m_fifo_aux_write_ptr))
  {
    SyncGPU(SyncGPUReason::AuxSpace, /* may_move_read_ptr */ false);
    if (!m_gpu_mainloop.IsRunning())
    {
      // GPU is shutting down
      return;
    }
    if (size > (size_t)(m_fifo_aux_data + FIFO_SIZE - m_fifo_aux_write_ptr))
    {
      // That will sync us up to the last 32 bytes, so this short region
      // of FIFO would have to point to a 2MB display list or something.
      PanicAlertFmt("Absurdly large aux buffer");
      return;
    }
  }
  memcpy(m_fifo_aux_write_ptr, ptr, size);
  m_fifo_aux_write_ptr += size;
}

void* FifoManager::PopFifoAuxBuffer(size_t size)
{
  void* ret = m_fifo_aux_read_ptr;
  m_fifo_aux_read_ptr += size;
  return ret;
}

// How many bytes RunGpuLoop() takes from the FIFO at once.
u32 FifoManager::GetReadSize(u32 read_ptr) const
{
#ifdef __3DS__
  // Handling each 32 bytes on their own takes longer than what most of them do, so take what is
  // there, up to the FIFO's end or a breakpoint. The game sees the read pointer move in larger
  // steps.
  constexpr u32 MAX_SIZE = 4096;
  const auto& fifo = m_system.GetCommandProcessor().GetFifo();
  u32 size = std::min(fifo.CPReadWriteDistance.load(std::memory_order_acquire), MAX_SIZE);
  const u32 end = fifo.CPEnd.load(std::memory_order_relaxed);
  if (read_ptr > end)
    return GPFifo::GATHER_PIPE_SIZE;
  size = std::min(size, end - read_ptr + GPFifo::GATHER_PIPE_SIZE);
  if (fifo.bFF_BPEnable.load(std::memory_order_relaxed))
  {
    const u32 breakpoint = fifo.CPBreakpoint.load(std::memory_order_relaxed);
    if (breakpoint > read_ptr)
      size = std::min(size, breakpoint - read_ptr);
  }
  return std::max(Common::AlignDown(size, GPFifo::GATHER_PIPE_SIZE), GPFifo::GATHER_PIPE_SIZE);
#else
  return GPFifo::GATHER_PIPE_SIZE;
#endif
}

// Description: RunGpuLoop() sends data through this function.
void FifoManager::ReadDataFromFifo(u32 read_ptr, u32 size)
{
  if (size > static_cast<size_t>(m_video_buffer + FIFO_SIZE - m_video_buffer_write_ptr))
  {
    const size_t existing_len = m_video_buffer_write_ptr - m_video_buffer_read_ptr;
    if (size > static_cast<size_t>(FIFO_SIZE - existing_len))
    {
      PanicAlertFmt("FIFO out of bounds (existing {} + new {} > {})", existing_len, size,
                    FIFO_SIZE);
      return;
    }
    memmove(m_video_buffer, m_video_buffer_read_ptr, existing_len);
    m_video_buffer_write_ptr = m_video_buffer + existing_len;
    m_video_buffer_read_ptr = m_video_buffer;
  }
  // Copy new video instructions to m_video_buffer for future use in rendering the new picture
  auto& memory = m_system.GetMemory();
  memory.CopyFromEmu(m_video_buffer_write_ptr, read_ptr, size);
  m_video_buffer_write_ptr += size;
}

// Runs the commands in a part of the FIFO right where they are in emulated RAM. The video buffer
// only gets the start of a command that goes on in the next part. Returns the time that the console
// would take, in the CPU's cycles.
u32 FifoManager::RunFifoInPlace(u32 read_ptr, u32 size)
{
  const u8* const data = m_system.GetMemory().GetPointerForRange(read_ptr, size);
  if (!data)
    return 0;

  u32 cycles = 0;
  // Where the next command is, from the start of this part. Below zero if it's in the buffer.
  s32 next = static_cast<s32>(m_video_buffer_read_ptr - m_video_buffer_write_ptr);
  u32 copied = 0;
  while (next < 0)
  {
    if (copied == size)
      return cycles;
    // Most commands are short, so a little more is usually enough to complete one.
    constexpr u32 FIRST_COPY = 256;
    const u32 more = copied == 0 ? std::min(size, FIRST_COPY) : size - copied;
    ReadDataFromFifo(read_ptr + copied, more);
    copied += more;
    m_command_offset =
        reinterpret_cast<uintptr_t>(m_video_buffer_write_ptr.load()) - (read_ptr + copied);
    const u32 used = DirectDraw::RunCommands(
        m_video_buffer_read_ptr,
        static_cast<u32>(m_video_buffer_write_ptr - m_video_buffer_read_ptr), &cycles);
    m_video_buffer_read_ptr += used;
    next += static_cast<s32>(used);
  }

  // What is left in the buffer is a copy of what comes now.
  ResetVideoBuffer();
  m_command_offset = reinterpret_cast<uintptr_t>(data) - read_ptr;
  const u32 start = static_cast<u32>(next);
  const u32 end = start + DirectDraw::RunCommands(data + start, size - start, &cycles);
  if (end != size)
    ReadDataFromFifo(read_ptr + end, size - end);
  return cycles;
}

// The deterministic_gpu_thread version.
void FifoManager::ReadDataFromFifoOnCPU(u32 read_ptr)
{
  u8* write_ptr = m_video_buffer_write_ptr;
  if (GPFifo::GATHER_PIPE_SIZE > static_cast<size_t>(m_video_buffer + FIFO_SIZE - write_ptr))
  {
    // We can't wrap around while the GPU is working on the data.
    // This should be very rare due to the reset in SyncGPU.
    SyncGPU(SyncGPUReason::Wraparound);
    if (!m_gpu_mainloop.IsRunning())
    {
      // GPU is shutting down, so the next asserts may fail
      return;
    }

    if (m_video_buffer_pp_read_ptr != m_video_buffer_read_ptr)
    {
      PanicAlertFmt("Desynced read pointers");
      return;
    }
    write_ptr = m_video_buffer_write_ptr;
    const size_t existing_len = write_ptr - m_video_buffer_pp_read_ptr;
    if (GPFifo::GATHER_PIPE_SIZE > static_cast<size_t>(FIFO_SIZE - existing_len))
    {
      PanicAlertFmt("FIFO out of bounds (existing {} + new {} > {})", existing_len,
                    GPFifo::GATHER_PIPE_SIZE, FIFO_SIZE);
      return;
    }
  }
  auto& memory = m_system.GetMemory();
  memory.CopyFromEmu(m_video_buffer_write_ptr, read_ptr, GPFifo::GATHER_PIPE_SIZE);
  m_video_buffer_pp_read_ptr = OpcodeDecoder::RunFifo<true>(
      DataReader(m_video_buffer_pp_read_ptr, write_ptr + GPFifo::GATHER_PIPE_SIZE), nullptr);
  // This would have to be locked if the GPU thread didn't spin.
  m_video_buffer_write_ptr = write_ptr + GPFifo::GATHER_PIPE_SIZE;
}

void FifoManager::ResetVideoBuffer()
{
  m_video_buffer_read_ptr = m_video_buffer;
  m_video_buffer_write_ptr = m_video_buffer;
  m_video_buffer_seen_ptr = m_video_buffer;
  m_video_buffer_pp_read_ptr = m_video_buffer;
  m_fifo_aux_write_ptr = m_fifo_aux_data;
  m_fifo_aux_read_ptr = m_fifo_aux_data;
}

// Description: Main FIFO update loop
// Purpose: Keep the Core HW updated about the CPU-GPU distance
void FifoManager::RunGpuLoop()
{
  m_gpu_mainloop.Run(
      [this] {
        // From the first thing there is to do.
        std::optional<FrameSkip::BusyScope> busy_scope;

        // Run events from the CPU thread.
        if (AsyncRequests::GetInstance()->HasEvents())
        {
          busy_scope.emplace();
          AsyncRequests::GetInstance()->PullEvents();
        }

        // Do nothing while paused
        if (!m_emu_running_state.IsSet())
          return;

        if (m_use_deterministic_gpu_thread)
        {
          // All the fifo/CP stuff is on the CPU.  We just need to run the opcode decoder.
          u8* seen_ptr = m_video_buffer_seen_ptr;
          u8* write_ptr = m_video_buffer_write_ptr;
          // See comment in SyncGPU
          if (write_ptr > seen_ptr)
          {
            m_video_buffer_read_ptr =
                OpcodeDecoder::RunFifo(DataReader(m_video_buffer_read_ptr, write_ptr), nullptr);
            m_video_buffer_seen_ptr = write_ptr;
          }
        }
        else
        {
          auto& command_processor = m_system.GetCommandProcessor();
          auto& fifo = command_processor.GetFifo();
          command_processor.SetCPStatusFromGPU();

          // check if we are able to run this buffer
          while ((!command_processor.IsInterruptWaiting() || m_flushing.load()) &&
                 fifo.bFF_GPReadEnable.load(std::memory_order_relaxed) &&
                 fifo.CPReadWriteDistance.load(std::memory_order_relaxed) &&
                 !AtBreakpoint(m_system))
          {
            if (m_config_sync_gpu && m_sync_ticks.load() < m_config_sync_gpu_min_distance)
              break;

            if (!busy_scope)
              busy_scope.emplace();
            TraceBusy();

            u32 cyclesExecuted = 0;
            u32 readPtr = fifo.CPReadPointer.load(std::memory_order_relaxed);
            const u32 read_size = GetReadSize(readPtr);
            const bool in_place = DirectDraw::TakesCommands();
            if (in_place)
              cyclesExecuted = RunFifoInPlace(readPtr, read_size);
            else
              ReadDataFromFifo(readPtr, read_size);

            if (readPtr + read_size ==
                fifo.CPEnd.load(std::memory_order_relaxed) + GPFifo::GATHER_PIPE_SIZE)
            {
              readPtr = fifo.CPBase.load(std::memory_order_relaxed);
            }
            else
            {
              readPtr += read_size;
            }

            const s32 distance =
                static_cast<s32>(fifo.CPReadWriteDistance.load(std::memory_order_relaxed)) -
                static_cast<s32>(read_size);
            ASSERT_MSG(COMMANDPROCESSOR, distance >= 0,
                       "Negative fifo.CPReadWriteDistance = {} in FIFO Loop !\nThat can produce "
                       "instability in the game. Please report it.",
                       distance);

            u8* write_ptr = m_video_buffer_write_ptr;
            if (!in_place)
            {
              m_video_buffer_read_ptr = OpcodeDecoder::RunFifo(
                  DataReader(m_video_buffer_read_ptr, write_ptr), &cyclesExecuted);
            }

            fifo.CPReadPointer.store(readPtr, std::memory_order_relaxed);
            // Before the distance changes: once the FIFO is empty, the game may look at the
            // pointer.
            if ((write_ptr - m_video_buffer_read_ptr) == 0)
              fifo.SafeCPReadPointer.store(readPtr, std::memory_order_relaxed);
            fifo.CPReadWriteDistance.fetch_sub(read_size, std::memory_order_seq_cst);
            m_system.GetPixelEngine().OnCommandsRead();

            command_processor.SetCPStatusFromGPU();

            if (m_config_sync_gpu)
            {
              cyclesExecuted = (int)(cyclesExecuted / m_config_sync_gpu_overclock);
              int old = m_sync_ticks.fetch_sub(cyclesExecuted);
              if (old >= m_config_sync_gpu_max_distance &&
                  old - (int)cyclesExecuted < m_config_sync_gpu_max_distance)
              {
                m_sync_wakeup_event.Set();
              }
            }

            // This call is pretty important in DualCore mode and must be called in the FIFO Loop.
            // If we don't, s_swapRequested or s_efbAccessRequested won't be set to false
            // leading the CPU thread to wait in Video_OutputXFB or Video_AccessEFB thus slowing
            // things down.
            AsyncRequests::GetInstance()->PullEvents();
          }

          // fast skip remaining GPU time if fifo is empty
          if (m_sync_ticks.load() > 0)
          {
            int old = m_sync_ticks.exchange(0);
            if (old >= m_config_sync_gpu_max_distance)
              m_sync_wakeup_event.Set();
          }

          TraceIdle();

          // The fifo is empty and it's unlikely we will get any more work in the near future.
          // Make sure VertexManager finishes drawing any primitives it has stored in it's buffer.
          g_vertex_manager->Flush();
          g_framebuffer_manager->RefreshPeekCache();
        }
      },
      100);
}

// When the GPU thread has something to do again after some time without.
void FifoManager::TraceBusy()
{
  constexpr u32 MIN_IDLE_TIME = 200;
  if (m_idle_since == 0)
    return;
  const u32 idle_time = static_cast<u32>(Common::Timer::NowUs() - m_idle_since);
  if (idle_time >= MIN_IDLE_TIME)
    FrameTrace::Add(FrameTrace::Event::GpuBusy, idle_time);
  m_idle_since = 0;
}

void FifoManager::TraceIdle()
{
  if (m_idle_since == 0)
    m_idle_since = Common::Timer::NowUs();
}

void FifoManager::FlushGpu(FrameSkip::CpuWait reason)
{
  if (!m_system.IsDualCoreMode() || m_use_deterministic_gpu_thread)
    return;

  // Usually, the video thread stops while an interrupt waits for the game. But the game only gets
  // it after this.
  m_flushing.store(true);
  if (m_system.GetCommandProcessor().IsInterruptWaiting())
    m_gpu_mainloop.Wakeup();
  WaitForCommands(reason, false);
  m_flushing.store(false);
}

// Waits until the video thread is done with all commands. With or_event, only until it has raised
// an interrupt that the game may be waiting for.
void FifoManager::WaitForCommands(FrameSkip::CpuWait reason, bool or_event)
{
  if (m_gpu_mainloop.IsDone())
    return;

#ifdef __3DS__
  const Common::CTR::CpuProfile::Scope scope(Common::CTR::CpuProfile::Activity::Wait);
#endif
  const auto& fifo = m_system.GetCommandProcessor().GetFifo();
  if (fifo.bFF_HiWatermark.load(std::memory_order_relaxed))
    reason = FrameSkip::CpuWait::FullFifo;
  FrameTrace::Add(FrameTrace::Event::WaitForGpu, static_cast<u32>(reason));
  {
    const FrameSkip::CpuWaitScope wait(reason);
    if (or_event)
    {
      m_gpu_mainloop.WaitUnless([this] {
        return m_system.GetPixelEngine().IsEventRaised() ||
               m_system.GetCommandProcessor().IsInterruptWaiting();
      });
    }
    else
    {
      m_gpu_mainloop.Wait();
    }
  }
  FrameTrace::Add(FrameTrace::Event::GoOn, !m_gpu_mainloop.IsDone());
}

void FifoManager::OnEventRaised()
{
  m_gpu_mainloop.WakeWaiter();
}

void FifoManager::WaitUntilReadsStop()
{
  if (!m_system.IsDualCoreMode() || m_use_deterministic_gpu_thread)
    return;
  // Once the loop has started again, the video thread knows.
  m_gpu_mainloop.Wakeup();
  FlushGpu(FrameSkip::CpuWait::ReadsOff);
}

void FifoManager::OnIdle()
{
  if (!m_system.IsDualCoreMode() || m_use_deterministic_gpu_thread)
    return;

  if (m_gpu_mainloop.IsDone())
  {
    // Commands may still be left: the video thread doesn't go on while the game has yet to handle
    // an interrupt, or if the game has stopped it.
    const auto& fifo = m_system.GetCommandProcessor().GetFifo();
    if (fifo.CPReadWriteDistance.load(std::memory_order_acquire) == 0)
      m_system.GetPixelEngine().ForgetEarlyFinish();
    return;
  }

  if (const std::optional<FrameSkip::CpuWait> reason = LetGameGoAhead())
    WaitForCommands(*reason, true);
}

// Usually, a game waits for the GPU at the end of each frame (GXDrawDone) before it goes on. On a
// slow host, the two threads would never really work at the same time then: the video thread gets
// most of a frame's commands when the game is nearly done with it. So the game is told that the GPU
// is done as soon as it waits for that, but only once the frame before is really done.
//
// What can go wrong is that a game changes a texture, a vertex or a display list that the video
// thread has yet to read. Most games keep two copies of what they change for each frame, or send it
// through the FIFO. The others are noticed when they change something soon after it was read
// (OnRamRead), and then stay in step for a while. And what the video thread writes to emulated RAM
// comes late, so that must not happen (OnRamWrite).
//
// Returns why the game has to wait for the video thread instead, if it has to.
std::optional<FrameSkip::CpuWait> FifoManager::LetGameGoAhead()
{
  using FrameSkip::CpuWait;
  if (!m_config_game_ahead || m_stay_in_step.load(std::memory_order_relaxed) ||
      !DirectDraw::TakesCommands())
  {
    return CpuWait::InStep;
  }

  // With breakpoints, or once the FIFO is full, a game keeps track of how far the GPU really is.
  const auto& fifo = m_system.GetCommandProcessor().GetFifo();
  if (!fifo.bFF_GPReadEnable.load(std::memory_order_relaxed))
    return CpuWait::ReadsOff;
  if (fifo.bFF_BPEnable.load(std::memory_order_relaxed))
    return CpuWait::Breakpoint;
  if (fifo.bFF_HiWatermark.load(std::memory_order_relaxed))
    return CpuWait::FullFifo;

  using PixelEngine::PixelEngineManager;
  auto& pixel_engine = m_system.GetPixelEngine();
  const u64 now = m_system.GetCoreTiming().GetTicks();

  u32 bytes_before_end = 0;
  const std::optional<u32> finish = FindFinish(&bytes_before_end);
  // Without one, the game is somewhere in the middle of a frame. Even if it only waits for the next
  // field, it may then start on another frame, and must not get that far ahead.
  if (!finish)
    return CpuWait::MidFrame;
  const u32 last_finish = pixel_engine.GetEarlyFinish();
  if (*finish == last_finish)
  {
    // The game has heard of everything that it asked for, so it is waiting for something else, like
    // the next field. But emulated time passes quickly while a game does nothing, so if this takes
    // longer than a few fields, make sure that it isn't waiting for the GPU after all.
    const u64 limit = m_system.GetSystemTimers().GetTicksPerSecond() / 20;
    if (now - m_ahead_since < limit)
      return std::nullopt;
    return CpuWait::LongWait;
  }

  if (last_finish != PixelEngineManager::NO_ADDRESS)
  {
#ifdef __3DS__
    const Common::CTR::CpuProfile::Scope scope(Common::CTR::CpuProfile::Activity::Wait);
#endif
    FrameTrace::Add(FrameTrace::Event::WaitForGpu, static_cast<u32>(CpuWait::LastFrame));
    const FrameSkip::CpuWaitScope wait(CpuWait::LastFrame);
    while (!pixel_engine.WaitForEarlyFinish(std::chrono::milliseconds(20)))
    {
      if (m_gpu_mainloop.IsDone())
        return CpuWait::MidFrame;
    }
    FrameTrace::Add(FrameTrace::Event::GoOn);
  }

  // The video thread is done with the last frame, so this includes all that happened in that.
  const u32 ram_writes = m_ram_writes.load(std::memory_order_acquire);
  if (ram_writes != m_seen_ram_writes)
  {
    m_seen_ram_writes = ram_writes;
    // Not each frame writes: some are skipped.
    constexpr u32 FRAMES_IN_STEP = 8;
    if (m_frames_in_step < FRAMES_IN_STEP)
    {
      m_frames_in_step = FRAMES_IN_STEP;
      m_in_step_reason = CpuWait::RamWrite;
    }
  }
  const u32 changed_frames = m_changed_frames.load(std::memory_order_acquire);
  if (changed_frames != m_seen_changed_frames)
  {
    m_seen_changed_frames = changed_frames;
    // This can be because the game loads something new, or plays a movie, so it is worth another
    // try later. If it happens again soon, then the next one takes longer.
    constexpr u32 MIN_PAUSE = 60, MAX_PAUSE = 3600;
    const bool soon = m_pause != 0 && m_frames_ahead < 4 * m_pause;
    m_pause = soon ? std::min(m_pause * 2, MAX_PAUSE) : MIN_PAUSE;
    m_frames_ahead = 0;
    if (m_frames_in_step < m_pause)
    {
      m_frames_in_step = m_pause;
      m_in_step_reason = CpuWait::ChangedData;
    }
    INFO_LOG_FMT(VIDEO,
                 "The game changed something that had only just been read for the last frame. "
                 "It stays in step with the video thread for {} frames.",
                 m_pause);
  }
  // A game that waits for the end of its frame gets here several times if there are other
  // interrupts before that.
  const u32 frame = pixel_engine.GetFinishCount();
  if (m_frames_in_step != 0 && frame != m_counted_frame)
  {
    --m_frames_in_step;
    m_counted_frame = frame;
  }
  if (frame == m_counted_frame)
    return m_in_step_reason;

  if (!pixel_engine.SetFinishEarly(*finish, bytes_before_end))
    return CpuWait::JustPassed;
  FrameTrace::Add(FrameTrace::Event::FinishEarly, *finish);
  m_ahead_since = now;
  ++m_frames_ahead;
  return std::nullopt;
}

// Looks for the end of a frame (GXDrawDone, GXSetDrawDone) among the last commands that the video
// thread hasn't read yet.
std::optional<u32> FifoManager::FindFinish(u32* bytes_before_end) const
{
  // Enough for the zeros that push the command out of the gather pipe, and for some state changes.
  constexpr u32 MAX_BYTES = 1024;
  constexpr std::array<u8, 5> COMMAND{static_cast<u8>(OpcodeDecoder::Opcode::GX_LOAD_BP_REG),
                                      BPMEM_SETDRAWDONE, 0x00, 0x00, 0x02};

  const auto& fifo = m_system.GetCommandProcessor().GetFifo();
  const u32 base = fifo.CPBase.load(std::memory_order_relaxed);
  const u32 write_pointer = fifo.CPWritePointer.load(std::memory_order_relaxed);
  if (write_pointer <= base)
    return std::nullopt;

  // Leaves out what is before the FIFO's end if these commands go on at its start.
  const u32 bytes = std::min(
      {fifo.CPReadWriteDistance.load(std::memory_order_acquire), write_pointer - base, MAX_BYTES});
  if (bytes < COMMAND.size())
    return std::nullopt;
  const u8* const start = m_system.GetMemory().GetPointerForRange(write_pointer - bytes, bytes);
  if (!start)
    return std::nullopt;

  const u8* const end = start + bytes;
  for (const u8* data = end - COMMAND.size(); data >= start; --data)
  {
    if (*data == COMMAND[0] && std::memcmp(data, COMMAND.data(), COMMAND.size()) == 0)
    {
      *bytes_before_end = static_cast<u32>(end - data);
      return write_pointer - *bytes_before_end;
    }
  }
  return std::nullopt;
}

void FifoManager::CatchUp()
{
  if (IsGameAhead())
    FlushGpu(FrameSkip::CpuWait::Register);
}

u32 FifoManager::GetFifoAddress(const u8* command) const
{
  const auto& fifo = m_system.GetCommandProcessor().GetFifo();
  const u32 base = fifo.CPBase.load(std::memory_order_relaxed);
  const u32 address = static_cast<u32>(reinterpret_cast<uintptr_t>(command) - m_command_offset);
  // The start of a command can be at the FIFO's end, and the rest at its start.
  constexpr u32 MAX_COMMAND_START = 64;
  if (address < base && base - address < MAX_COMMAND_START)
    return address + (fifo.CPEnd.load(std::memory_order_relaxed) + GPFifo::GATHER_PIPE_SIZE - base);
  return address;
}

bool FifoManager::IsGameAhead() const
{
  return m_system.GetPixelEngine().GetEarlyFinish() != PixelEngine::PixelEngineManager::NO_ADDRESS;
}

void FifoManager::OnRamWrite()
{
  m_ram_writes.fetch_add(1, std::memory_order_release);
}

void FifoManager::OnRamRead(const u8* data, u32 size)
{
  using PixelEngine::PixelEngineManager;
  const u32 finish = m_system.GetPixelEngine().GetEarlyFinish();
  if (finish == PixelEngineManager::NO_ADDRESS)
    return;
  if (finish != m_late_finish)
  {
    // What is left is from a frame that was never finished.
    m_late_reads.Clear();
    m_late_finish = finish;
  }
  m_late_reads.Add(data, size);
}

void FifoManager::OnLateFrameDone()
{
  if (m_late_reads.HasChanged())
    m_changed_frames.fetch_add(1, std::memory_order_release);
  m_late_reads.Clear();
  m_late_finish = PixelEngine::PixelEngineManager::NO_ADDRESS;
}

void FifoManager::OnBrokenDisplayList()
{
  if (m_stay_in_step.exchange(true, std::memory_order_relaxed))
    return;
  NOTICE_LOG_FMT(VIDEO,
                 "The game changed a display list before it was drawn. From now on, it waits "
                 "for the video thread at the end of each frame.");
}

void FifoManager::GpuMaySleep()
{
  m_gpu_mainloop.AllowSleep();
}

bool AtBreakpoint(Core::System& system)
{
  auto& command_processor = system.GetCommandProcessor();
  const auto& fifo = command_processor.GetFifo();
  return fifo.bFF_BPEnable.load(std::memory_order_relaxed) &&
         (fifo.CPReadPointer.load(std::memory_order_relaxed) ==
          fifo.CPBreakpoint.load(std::memory_order_relaxed));
}

void FifoManager::RunGpu()
{
  const bool is_dual_core = m_system.IsDualCoreMode();

  // wake up GPU thread
  if (is_dual_core && !m_use_deterministic_gpu_thread)
  {
    m_gpu_mainloop.Wakeup();
  }

  // if the sync GPU callback is suspended, wake it up.
  if (!is_dual_core || m_use_deterministic_gpu_thread || m_config_sync_gpu)
  {
    if (m_syncing_suspended)
    {
      m_syncing_suspended = false;
      m_system.GetCoreTiming().ScheduleEvent(GPU_TIME_SLOT_SIZE, m_event_sync_gpu,
                                             GPU_TIME_SLOT_SIZE);
    }
  }
}

int FifoManager::RunGpuOnCpu(int ticks)
{
  auto& command_processor = m_system.GetCommandProcessor();
  auto& fifo = command_processor.GetFifo();
  bool reset_simd_state = false;
  int available_ticks = int(ticks * m_config_sync_gpu_overclock) + m_sync_ticks.load();
  while (fifo.bFF_GPReadEnable.load(std::memory_order_relaxed) &&
         fifo.CPReadWriteDistance.load(std::memory_order_relaxed) && !AtBreakpoint(m_system) &&
         available_ticks >= 0)
  {
    if (m_use_deterministic_gpu_thread)
    {
      ReadDataFromFifoOnCPU(fifo.CPReadPointer.load(std::memory_order_relaxed));
      m_gpu_mainloop.Wakeup();
    }
    else
    {
      if (!reset_simd_state)
      {
        Common::FPU::SaveSIMDState();
        Common::FPU::LoadDefaultSIMDState();
        reset_simd_state = true;
      }
      ReadDataFromFifo(fifo.CPReadPointer.load(std::memory_order_relaxed),
                       GPFifo::GATHER_PIPE_SIZE);
      u32 cycles = 0;
      m_video_buffer_read_ptr = OpcodeDecoder::RunFifo(
          DataReader(m_video_buffer_read_ptr, m_video_buffer_write_ptr), &cycles);
      available_ticks -= cycles;
    }

    if (fifo.CPReadPointer.load(std::memory_order_relaxed) ==
        fifo.CPEnd.load(std::memory_order_relaxed))
    {
      fifo.CPReadPointer.store(fifo.CPBase.load(std::memory_order_relaxed),
                               std::memory_order_relaxed);
    }
    else
    {
      fifo.CPReadPointer.fetch_add(GPFifo::GATHER_PIPE_SIZE, std::memory_order_relaxed);
    }

    fifo.CPReadWriteDistance.fetch_sub(GPFifo::GATHER_PIPE_SIZE, std::memory_order_relaxed);
  }

  command_processor.SetCPStatusFromGPU();

  if (reset_simd_state)
  {
    Common::FPU::LoadSIMDState();
  }

  // Discard all available ticks as there is nothing to do any more.
  m_sync_ticks.store(std::min(available_ticks, 0));

  // If the GPU is idle, drop the handler.
  if (available_ticks >= 0)
    return -1;

  // Always wait at least for GPU_TIME_SLOT_SIZE cycles.
  return -available_ticks + GPU_TIME_SLOT_SIZE;
}

void FifoManager::UpdateWantDeterminism(bool want)
{
  // We are paused (or not running at all yet), so
  // it should be safe to change this.
  bool gpu_thread = false;
  switch (Config::GetGPUDeterminismMode())
  {
  case Config::GPUDeterminismMode::Auto:
    gpu_thread = want;
    break;
  case Config::GPUDeterminismMode::Disabled:
    gpu_thread = false;
    break;
  case Config::GPUDeterminismMode::FakeCompletion:
    gpu_thread = true;
    break;
  }

  gpu_thread = gpu_thread && m_system.IsDualCoreMode();

  if (m_use_deterministic_gpu_thread != gpu_thread)
  {
    m_use_deterministic_gpu_thread = gpu_thread;
    if (gpu_thread)
    {
      // These haven't been updated in non-deterministic mode.
      m_video_buffer_seen_ptr = m_video_buffer_pp_read_ptr = m_video_buffer_read_ptr;
      CopyPreprocessCPStateFromMain();
      VertexLoaderManager::MarkAllDirty();
    }
  }
}

/* This function checks the emulated CPU - GPU distance and may wake up the GPU,
 * or block the CPU if required. It should be called by the CPU thread regularly.
 * @ticks The gone emulated CPU time.
 * @return A good time to call WaitForGpuThread() next.
 */
int FifoManager::WaitForGpuThread(int ticks)
{
  int old = m_sync_ticks.fetch_add(ticks);
  int now = old + ticks;

  // GPU is idle, so stop polling.
  if (old >= 0 && m_gpu_mainloop.IsDone())
    return -1;

  // Wakeup GPU
  if (old < m_config_sync_gpu_min_distance && now >= m_config_sync_gpu_min_distance)
    RunGpu();

  // If the GPU is still sleeping, wait for a longer time
  if (now < m_config_sync_gpu_min_distance)
    return GPU_TIME_SLOT_SIZE + m_config_sync_gpu_min_distance - now;

  // Wait for GPU
  if (now >= m_config_sync_gpu_max_distance)
  {
    FrameSkip::TimeScope wait_time(FrameSkip::s_cpu_wait_us);
    m_sync_wakeup_event.Wait();
  }

  return GPU_TIME_SLOT_SIZE;
}

void FifoManager::SyncGPUCallback(Core::System& system, u64 ticks, s64 cyclesLate)
{
  ticks += cyclesLate;
  int next = -1;

  auto& fifo = system.GetFifo();
  if (!system.IsDualCoreMode() || fifo.m_use_deterministic_gpu_thread)
  {
    next = fifo.RunGpuOnCpu(int(ticks));
  }
  else if (fifo.m_config_sync_gpu)
  {
    next = fifo.WaitForGpuThread(int(ticks));
  }

  fifo.m_syncing_suspended = next < 0;
  if (!fifo.m_syncing_suspended)
    system.GetCoreTiming().ScheduleEvent(next, fifo.m_event_sync_gpu, next);
}

void FifoManager::SyncGPUForRegisterAccess()
{
  SyncGPU(SyncGPUReason::Other);

  if (!m_system.IsDualCoreMode() || m_use_deterministic_gpu_thread)
    RunGpuOnCpu(GPU_TIME_SLOT_SIZE);
  else if (m_config_sync_gpu)
    WaitForGpuThread(GPU_TIME_SLOT_SIZE);
  else
    CatchUp();
}

// Initialize GPU - CPU thread syncing, this gives us a deterministic way to start the GPU thread.
void FifoManager::Prepare()
{
  m_event_sync_gpu = m_system.GetCoreTiming().RegisterEvent("SyncGPUCallback", SyncGPUCallback);
  m_syncing_suspended = true;
}
}  // namespace Fifo
