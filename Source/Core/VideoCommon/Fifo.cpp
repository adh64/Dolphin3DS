// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/Fifo.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include "Common/Align.h"
#include "Common/Assert.h"
#include "Common/BlockingLoop.h"
#include "Common/ChunkFile.h"
#include "Common/Event.h"
#include "Common/FPURoundMode.h"
#include "Common/Logging/Log.h"
#include "Common/MemoryUtil.h"
#include "Common/MsgHandler.h"
#include "Common/Swap.h"
#include "Common/Timer.h"

#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/CoreTiming.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/MemoryChanges.h"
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
#include "Common/CTR/BackgroundLog.h"
#include "Common/CTR/CpuProfile.h"
#endif

namespace Fifo
{
static constexpr int GPU_TIME_SLOT_SIZE = 1000;

static constexpr u32 BP_COMMAND_SIZE = 5;
static constexpr std::array<u8, BP_COMMAND_SIZE> FINISH_COMMAND{
    static_cast<u8>(OpcodeDecoder::Opcode::GX_LOAD_BP_REG), BPMEM_SETDRAWDONE, 0x00, 0x00, 0x02};

// A token this close to a breakpoint belongs to it: after the token, a game pushes all commands out
// of the gather pipe to get an address for the breakpoint.
static constexpr u32 MAX_TOKEN_DISTANCE = 64;

namespace
{
// Says something about the game. That's no reason to stop it until the message is written.
void LogNotice(std::string text)
{
#ifdef __3DS__
  Common::CTR::BackgroundLog::Write(Common::Log::LogType::VIDEO, std::move(text));
#else
  NOTICE_LOG_FMT(VIDEO, "{}", text);
#endif
}

std::string_view GetName(LateReadCheck::Kind kind)
{
  switch (kind)
  {
  case LateReadCheck::Kind::DisplayList:
    return "a display list";
  case LateReadCheck::Kind::Vertices:
    return "vertices";
  case LateReadCheck::Kind::Matrices:
    return "matrices";
  case LateReadCheck::Kind::Texture:
    return "a texture";
  }
  return "something";
}

// Where the game has it.
u32 GetVirtualAddress(Memory::MemoryManager& memory, const u8* data)
{
  const u8* const ram = memory.GetRAM();
  if (data >= ram && data < ram + memory.GetRamSizeReal())
    return 0x80000000 + static_cast<u32>(data - ram);
  return 0x90000000 + static_cast<u32>(data - memory.GetEXRAM());
}
}  // namespace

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
  m_wait_in_mid_frame = false;
  m_ram_writes = 0;
  m_changed_frames = 0;
  m_seen_ram_writes = 0;
  m_seen_changed_frames = 0;
  m_frames_in_step = 0;
  m_pause = 0;
  m_frames_ahead = 0;
  m_went_on_in_mid_frame = false;
  m_went_on_at.reset();
  m_plain_breakpoints = 0;
  m_tokens_known_until.reset();
  m_looks = 0;
  m_looks_position = 0;
  m_last_finish_time = 0;
  m_mid_frame_pause = {};
  m_mid_frame_mistakes = 0;
  m_seen_mid_frame_mistakes = 0;
  m_late_reads.Clear();
  m_late_finish = PixelEngine::PixelEngineManager::NO_ADDRESS;
  m_late_from_mid_frame = false;
  m_idle_since = 0;
  FrameSkip::Reset();
  MemoryChanges::Reset();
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
                 fifo.CPReadWriteDistance.load(std::memory_order_acquire) &&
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
            // What the game sees is a place before which all commands are done. This changes before
            // the distance does: once the FIFO is empty, the game may look at the pointer.
            SetSafeReadPointer(readPtr, static_cast<u32>(write_ptr - m_video_buffer_read_ptr));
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

// The last bytes before the read pointer can be the start of a command that goes on after it.
void FifoManager::SetSafeReadPointer(u32 read_pointer, u32 bytes_left)
{
  auto& fifo = m_system.GetCommandProcessor().GetFifo();
  const u32 base = fifo.CPBase.load(std::memory_order_relaxed);
  const u32 size = fifo.CPEnd.load(std::memory_order_relaxed) + GPFifo::GATHER_PIPE_SIZE - base;
  const u32 distance = Common::AlignUp(bytes_left, GPFifo::GATHER_PIPE_SIZE);
  // A command can be longer than the FIFO.
  if (distance >= size)
    return;
  const u32 safe_pointer = read_pointer - distance + (read_pointer - base < distance ? size : 0);
  fifo.SafeCPReadPointer.store(safe_pointer, std::memory_order_relaxed);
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
  {
    m_idle_since = Common::Timer::NowUs();
    return;
  }
#ifdef __3DS__
  // The game would have to stop for a timed event that does this. While the video thread sleeps, it
  // takes the game longer to give it something to do.
  constexpr u32 MAX_BUSY_WAIT_US = 2000;
  if (Common::Timer::NowUs() - m_idle_since >= MAX_BUSY_WAIT_US)
    GpuMaySleep();
#endif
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

  const auto& fifo = m_system.GetCommandProcessor().GetFifo();
  if (fifo.bFF_HiWatermark.load(std::memory_order_relaxed))
    reason = FrameSkip::CpuWait::FullFifo;
#ifdef __3DS__
  namespace CpuProfile = Common::CTR::CpuProfile;
  const CpuProfile::Scope scope(CpuProfile::Activity::Wait,
                                CpuProfile::FOR_VIDEO + static_cast<u32>(reason));
#endif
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

  m_system.GetCommandProcessor().StopReads();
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
// Games also have nothing to do for a while in the middle of a frame, mostly because they wait for
// the next field. The video thread needn't be done for that either (LetGameGoOnInMidFrame). Or a
// game has the GPU stop somewhere in the frame, for example to look at a pixel, and lets it go on
// in the handler of the interrupt for that (LetGamePassBreakpoint).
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

  // Once the FIFO is full, a game keeps track of how far the GPU really is.
  auto& command_processor = m_system.GetCommandProcessor();
  const auto& fifo = command_processor.GetFifo();
  if (!fifo.bFF_GPReadEnable.load(std::memory_order_relaxed))
    return CpuWait::ReadsOff;
  if (fifo.bFF_HiWatermark.load(std::memory_order_relaxed))
    return CpuWait::FullFifo;

  using PixelEngine::EarlyToken;
  auto& pixel_engine = m_system.GetPixelEngine();
  const u64 now = m_system.GetCoreTiming().GetTicks();
  if (fifo.bFF_BPEnable.load(std::memory_order_relaxed))
    return LetGamePassBreakpoint(now);

  const std::optional<FinishCommand> finish = FindFinish();
  if (m_tokens_known_until)
  {
    const std::optional<EarlyToken> token =
        LetGameHearOfToken(finish ? finish->bytes_before_end : 0);
    if (token == EarlyToken::Raised)
      return std::nullopt;
    if (token)
      return CpuWait::JustPassed;
  }
  if (!finish)
  {
    // After the FIFO was full, the game waits until it's nearly empty.
    if (fifo.bFF_LoWatermarkInt.load(std::memory_order_relaxed))
      return CpuWait::FullFifo;
    if (LetGameGoOnInMidFrame(now))
      return std::nullopt;
    return CpuWait::MidFrame;
  }
  const u32 finish_address = command_processor.GetAddressBefore(finish->bytes_before_end);
  if (finish_address == pixel_engine.GetEarlyFinish())
  {
    // The game has heard of everything that it asked for, so it is waiting for something else, like
    // the next field. But emulated time passes quickly while a game does nothing, so if this takes
    // longer than a few fields, make sure that it isn't waiting for the GPU after all.
    const u64 limit = m_system.GetSystemTimers().GetTicksPerSecond() / 20;
    if (now - m_ahead_since < limit)
      return std::nullopt;
    return CpuWait::LongWait;
  }

  if (!WaitForLastFrame())
    return CpuWait::MidFrame;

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

  if (!pixel_engine.SetFinishEarly(finish_address, finish->bytes_before_end))
    return CpuWait::JustPassed;
  FrameTrace::Add(FrameTrace::Event::FinishEarly, finish_address);
  // The game can't know how much of what comes after that the GPU has read by now, but if there is
  // nothing, then the GPU must be idle.
  const u32 position = command_processor.GetWritePosition();
  command_processor.SetKnownPosition(
      finish->is_last ? position : position - finish->bytes_before_end + BP_COMMAND_SIZE);
  m_ahead_since = now;
  ++m_frames_ahead;
  return std::nullopt;
}

// Returns false if the video thread has stopped before the end of the last frame.
bool FifoManager::WaitForLastFrame()
{
  using PixelEngine::PixelEngineManager;
  constexpr auto REASON = FrameSkip::CpuWait::LastFrame;
  auto& pixel_engine = m_system.GetPixelEngine();
  if (pixel_engine.GetEarlyFinish() == PixelEngineManager::NO_ADDRESS)
    return true;
#ifdef __3DS__
  namespace CpuProfile = Common::CTR::CpuProfile;
  const CpuProfile::Scope scope(CpuProfile::Activity::Wait,
                                CpuProfile::FOR_VIDEO + static_cast<u32>(REASON));
#endif
  FrameTrace::Add(FrameTrace::Event::WaitForGpu, static_cast<u32>(REASON));
  const FrameSkip::CpuWaitScope wait(REASON);
  while (!pixel_engine.WaitForEarlyFinish(std::chrono::milliseconds(20)))
  {
    if (m_gpu_mainloop.IsDone())
      return false;
  }
  FrameTrace::Add(FrameTrace::Event::GoOn);
  return true;
}

// The game has set a breakpoint, and may have sent more after that. If it only ever sees that the
// GPU has got there, it can see that now, and lets the GPU go on before the video thread is there.
// Returns why it has to wait for the video thread instead, if it has to.
std::optional<FrameSkip::CpuWait> FifoManager::LetGamePassBreakpoint(u64 now)
{
  using FrameSkip::CpuWait;
  using PixelEngine::EarlyToken;
  auto& command_processor = m_system.GetCommandProcessor();
  const auto& fifo = command_processor.GetFifo();
  if (command_processor.IsBreakpointEarly())
  {
    // It knows already, and does something else first.
    if (LetGameGoOnInMidFrame(now))
      return std::nullopt;
    return CpuWait::Breakpoint;
  }

  constexpr u32 MIN_PLAIN_BREAKPOINTS = 8;
  if (m_plain_breakpoints.load(std::memory_order_relaxed) < MIN_PLAIN_BREAKPOINTS ||
      !fifo.bFF_BPInt.load(std::memory_order_relaxed) || !WaitForLastFrame() ||
      !CanGoOnInMidFrame(now))
  {
    return CpuWait::Breakpoint;
  }

  const u32 breakpoint = fifo.CPBreakpoint.load(std::memory_order_relaxed);
  const u32 bytes_after = command_processor.GetBytesAfter(breakpoint);
  const u32 distance = fifo.CPReadWriteDistance.load(std::memory_order_acquire);
  if (bytes_after >= distance)
    return CpuWait::Breakpoint;
  // The game hears of the token first, unless it has already.
  u32 bytes_left = bytes_after + MAX_TOKEN_DISTANCE;
  while (const std::optional<TokenCommand> token = FindToken(bytes_left, bytes_after))
  {
    if (RaiseEarly(*token) == EarlyToken::NotYet)
      return CpuWait::JustPassed;
    bytes_left = token->bytes_before_end - TokenCommand::SIZE;
  }
  if (!command_processor.SetBreakpointEarly())
    return CpuWait::JustPassed;
  FrameTrace::Add(FrameTrace::Event::BreakpointEarly, breakpoint);

  const u32 position = command_processor.GetWritePosition() - bytes_after;
  command_processor.SetKnownPosition(position);
  m_tokens_known_until = position;
  m_went_on_at.reset();
  m_went_on_in_mid_frame.store(true, std::memory_order_release);
  return std::nullopt;
}

// After the game has gone on past a breakpoint, it hears of all tokens before the last bytes that
// it has sent, before anything else happens. One at a time, or it would only see the last one.
std::optional<PixelEngine::EarlyToken> FifoManager::LetGameHearOfToken(u32 bytes_after)
{
  using PixelEngine::EarlyToken;
  auto& command_processor = m_system.GetCommandProcessor();
  const u32 position = command_processor.GetWritePosition();
  u32 bytes_left = std::min(position - *m_tokens_known_until, command_processor.GetBytesLeft());
  while (const std::optional<TokenCommand> token = FindToken(bytes_left, bytes_after))
  {
    const EarlyToken result = RaiseEarly(*token);
    if (result == EarlyToken::NotYet)
      return result;
    bytes_left = token->bytes_before_end - TokenCommand::SIZE;
    m_tokens_known_until = position - bytes_left;
    if (result == EarlyToken::Raised)
      return result;
  }
  // What comes next can be the rest of a token.
  if (bytes_left >= bytes_after + TokenCommand::SIZE)
    m_tokens_known_until = position - bytes_after - (TokenCommand::SIZE - 1);
  return std::nullopt;
}

PixelEngine::EarlyToken FifoManager::RaiseEarly(const TokenCommand& command)
{
  auto& command_processor = m_system.GetCommandProcessor();
  const auto result = m_system.GetPixelEngine().SetTokenEarly(
      command.token, command_processor.GetAddressBefore(command.bytes_before_end),
      command.bytes_before_end);
  if (result == PixelEngine::EarlyToken::Raised)
  {
    FrameTrace::Add(FrameTrace::Event::TokenEarly, command.token);
    command_processor.SetKnownPosition(command_processor.GetWritePosition() -
                                       command.bytes_before_end + TokenCommand::SIZE);
  }
  return result;
}

void FifoManager::OnBreakpoint()
{
  const auto& pixel_engine = m_system.GetPixelEngine();
  const u32 num_tokens = pixel_engine.GetTokensInFrame();
  const u32 last_token = pixel_engine.GetLastToken();
  bool is_plain = num_tokens == 0;
  if (num_tokens == 1 && last_token != PixelEngine::PixelEngineManager::NO_ADDRESS)
  {
    const auto& fifo = m_system.GetCommandProcessor().GetFifo();
    const u32 base = fifo.CPBase.load(std::memory_order_relaxed);
    const u32 end = fifo.CPEnd.load(std::memory_order_relaxed) + GPFifo::GATHER_PIPE_SIZE;
    const u32 breakpoint = fifo.CPBreakpoint.load(std::memory_order_relaxed);
    const u32 bytes = breakpoint - last_token + (breakpoint < last_token ? end - base : 0);
    is_plain = bytes <= MAX_TOKEN_DISTANCE;
  }
  // Only this thread changes it.
  const u32 count = m_plain_breakpoints.load(std::memory_order_relaxed);
  m_plain_breakpoints.store(is_plain ? count + 1 : 0, std::memory_order_relaxed);
}

void FifoManager::OnTokenOutOfOrder(u16 token)
{
  m_plain_breakpoints.store(0, std::memory_order_relaxed);
  m_mid_frame_mistakes.fetch_add(1, std::memory_order_release);
  LogNotice(
      fmt::format("The game hears of token {:x} too late. For a while, it waits for the video "
                  "thread in the middle of each frame.",
                  token));
}

// The game has nothing to do somewhere in the middle of a frame. If it waits for the next field, or
// for the disc, it can go on: at the end of this frame, it waits until the last one is done, so it
// doesn't get further ahead. But it may also wait for a token, or for a finish that it sent a while
// ago. Then, nothing happens until the video thread gets there, and OnTokenOrFinish() notices.
bool FifoManager::LetGameGoOnInMidFrame(u64 now)
{
  // The game gets to know of a token or a finish next.
  if (m_system.GetPixelEngine().IsEventRaised())
    return true;
  if (!CanGoOnInMidFrame(now))
    return false;

  const u32 position = m_system.GetCommandProcessor().GetWritePosition();
  if (m_went_on_at != position)
  {
    FrameTrace::Add(FrameTrace::Event::NoWait);
    m_went_on_at = position;
    m_went_on_in_mid_frame.store(true, std::memory_order_release);
  }
  return true;
}

bool FifoManager::CanGoOnInMidFrame(u64 now)
{
  // Emulated time passes quickly while a game does nothing, so it doesn't get much of it. And if a
  // game never asks for the end of its frames, it could get any number of them ahead.
  const u64 limit = m_system.GetSystemTimers().GetTicksPerSecond() / 20;
  if (now - m_last_finish_time >= limit)
    return false;

  if (m_frames_in_step != 0 || m_ram_writes.load(std::memory_order_acquire) != m_seen_ram_writes ||
      m_changed_frames.load(std::memory_order_acquire) != m_seen_changed_frames)
  {
    return false;
  }
  const u32 mistakes = m_mid_frame_mistakes.load(std::memory_order_acquire);
  if (mistakes != m_seen_mid_frame_mistakes)
  {
    m_seen_mid_frame_mistakes = mistakes;
    m_mid_frame_pause.Start();
  }
  return m_mid_frame_pause.IsOver() && !m_wait_in_mid_frame.load(std::memory_order_relaxed);
}

// The video thread may be done with one more of them, the last command. It has no address if that
// was before the last bytes that the video thread has read.
void FifoManager::OnTokenOrFinish(bool is_finish, u32 last_command)
{
  using PixelEngine::PixelEngineManager;
  auto& command_processor = m_system.GetCommandProcessor();
  const u32 position = command_processor.GetWritePosition();
  // The distance to the write pointer only changes once some more commands are done.
  if (last_command != PixelEngineManager::NO_ADDRESS)
  {
    command_processor.SetKnownPosition(position - command_processor.GetBytesAfter(last_command) +
                                       BP_COMMAND_SIZE);
  }

  // If the game hasn't sent anything since it went on, it may have been waiting for just this. It
  // isn't waiting for a token from the last frame if it knows that this frame is done.
  if (m_went_on_at == position &&
      (is_finish || m_system.GetPixelEngine().GetEarlyFinish() == PixelEngineManager::NO_ADDRESS))
  {
    m_mid_frame_pause.Start();
    m_went_on_at.reset();
    LogNotice(fmt::format("The game may have been waiting for this {} in the middle of a frame. It "
                          "does that properly for {} frames.",
                          is_finish ? "finish" : "token", m_mid_frame_pause.GetLength()));
  }
  if (is_finish)
  {
    m_last_finish_time = m_system.GetCoreTiming().GetTicks();
    m_mid_frame_pause.OnFrame();
    m_tokens_known_until.reset();
    m_went_on_at.reset();
    m_went_on_in_mid_frame.store(false, std::memory_order_release);
  }
}

void FifoManager::Pause::Start()
{
  // It can be because the game loads something new, for example, so it is worth another try later.
  constexpr u32 MIN_LENGTH = 60, MAX_LENGTH = 3600;
  const bool soon = m_length != 0 && m_frames_since < 4 * m_length;
  m_length = soon ? std::min(m_length * 2, MAX_LENGTH) : MIN_LENGTH;
  m_frames_left = m_length;
  m_frames_since = 0;
}

void FifoManager::Pause::OnFrame()
{
  if (m_frames_left != 0)
    --m_frames_left;
  else
    ++m_frames_since;
}

// Some of what the game has sent, from so many bytes before the FIFO's write pointer on. This is in
// the FIFO itself, or in the buffer if it goes on from the FIFO's end to its start.
const u8* FifoManager::GetLastCommands(u32 bytes_before_end, u32 size, u8* buffer) const
{
  auto& command_processor = m_system.GetCommandProcessor();
  const auto& fifo = command_processor.GetFifo();
  const u32 base = fifo.CPBase.load(std::memory_order_relaxed);
  const u32 end = fifo.CPEnd.load(std::memory_order_relaxed) + GPFifo::GATHER_PIPE_SIZE;
  const u32 write_pointer = fifo.CPWritePointer.load(std::memory_order_relaxed);
  if (write_pointer < base || write_pointer > end || bytes_before_end > end - base)
    return nullptr;

  const auto& memory = m_system.GetMemory();
  const u32 address = command_processor.GetAddressBefore(bytes_before_end);
  const u32 size_at_end = end - address;
  if (size <= size_at_end)
    return memory.GetPointerForRange(address, size);
  memory.CopyFromEmu(buffer, address, size_at_end);
  memory.CopyFromEmu(buffer + size_at_end, base, size - size_at_end);
  return buffer;
}

// Looks for the end of a frame (GXDrawDone, GXSetDrawDone) among the last commands that the video
// thread hasn't read yet.
std::optional<FifoManager::FinishCommand> FifoManager::FindFinish() const
{
  // Enough for the zeros that push the command out of the gather pipe, and for some state changes.
  constexpr u32 MAX_SIZE = 1024;
  const auto& fifo = m_system.GetCommandProcessor().GetFifo();
  const u32 size = std::min(fifo.CPReadWriteDistance.load(std::memory_order_acquire), MAX_SIZE);
  if (size < BP_COMMAND_SIZE)
    return std::nullopt;
  std::array<u8, MAX_SIZE> buffer;
  const u8* const commands = GetLastCommands(size, size, buffer.data());
  if (!commands)
    return std::nullopt;

  for (u32 offset = size - BP_COMMAND_SIZE + 1; offset-- != 0;)
  {
    if (commands[offset] == FINISH_COMMAND[0] &&
        std::memcmp(commands + offset, FINISH_COMMAND.data(), BP_COMMAND_SIZE) == 0)
    {
      const bool is_last = std::all_of(commands + offset + BP_COMMAND_SIZE, commands + size,
                                       [](u8 value) { return value == 0; });
      return FinishCommand{size - offset, is_last};
    }
  }
  return std::nullopt;
}

// Looks for the first token with an interrupt between two places in the FIFO, given by the number
// of bytes from there to the write pointer.
std::optional<FifoManager::TokenCommand> FifoManager::FindToken(u32 bytes_before_end,
                                                                u32 bytes_after) const
{
  constexpr u8 LOAD_BP_REG = static_cast<u8>(OpcodeDecoder::Opcode::GX_LOAD_BP_REG);
  constexpr u32 MAX_SIZE = 1024;
  std::array<u8, MAX_SIZE> buffer;
  while (bytes_before_end >= bytes_after + TokenCommand::SIZE)
  {
    const u32 size = std::min(bytes_before_end - bytes_after, MAX_SIZE);
    const u8* const commands = GetLastCommands(bytes_before_end, size, buffer.data());
    if (!commands)
      return std::nullopt;
    const u8* const last = commands + size - TokenCommand::SIZE;
    for (const u8* command = commands; command <= last; ++command)
    {
      // Once for the interrupt, and once for the register.
      if (command[0] == LOAD_BP_REG && command[1] == BPMEM_PE_TOKEN_INT_ID &&
          command[5] == LOAD_BP_REG && command[6] == BPMEM_PE_TOKEN_ID &&
          std::memcmp(command + 2, command + 7, 3) == 0)
      {
        return TokenCommand{bytes_before_end - static_cast<u32>(command - commands),
                            Common::swap16(command + 3)};
      }
    }
    // The next part begins with what could be the start of a token.
    bytes_before_end -= size - (TokenCommand::SIZE - 1);
  }
  return std::nullopt;
}

void FifoManager::CatchUp()
{
  if (!IsGameAhead())
    return;
  FlushGpu(FrameSkip::CpuWait::Register);
  m_went_on_at.reset();
  m_went_on_in_mid_frame.store(false, std::memory_order_release);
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
  return m_system.GetPixelEngine().GetEarlyFinish() !=
             PixelEngine::PixelEngineManager::NO_ADDRESS ||
         m_went_on_in_mid_frame.load(std::memory_order_acquire);
}

void FifoManager::OnRamWrite()
{
  m_ram_writes.fetch_add(1, std::memory_order_release);
}

void FifoManager::OnOwnWrite(const u8* data, u32 size)
{
  m_late_reads.Update(data, size);
}

void FifoManager::OnRamRead(const u8* data, u32 size, LateReadCheck::Kind kind)
{
  if (!IsGameAhead())
    return;
  using PixelEngine::PixelEngineManager;
  const u32 finish = m_system.GetPixelEngine().GetEarlyFinish();
  if (finish != m_late_finish)
  {
    // What is left is from a frame that was never finished, unless it's from the middle of this
    // one.
    if (m_late_finish != PixelEngineManager::NO_ADDRESS)
    {
      m_late_reads.Clear();
      m_late_from_mid_frame = false;
    }
    m_late_finish = finish;
  }
  m_late_from_mid_frame |= finish == PixelEngineManager::NO_ADDRESS;
  m_late_reads.Add(data, size, kind);
}

void FifoManager::OnFrameDone()
{
  if (const LateReadCheck::Read* const read = m_late_reads.FindChanged())
  {
    (m_late_from_mid_frame ? m_mid_frame_mistakes : m_changed_frames)
        .fetch_add(1, std::memory_order_release);
    LogNotice(fmt::format(
        "The game changed {} (at {:08x}, {} bytes) that had only just been read. For a while, it "
        "waits for the video thread {}.",
        GetName(read->kind), GetVirtualAddress(m_system.GetMemory(), read->data), read->size,
        m_late_from_mid_frame ? "in the middle of each frame" : "at the end of each frame"));
  }
  m_late_reads.Clear();
  m_late_finish = PixelEngine::PixelEngineManager::NO_ADDRESS;
  m_late_from_mid_frame = false;
}

void FifoManager::OnBrokenDisplayList()
{
  auto& is_noticed = m_late_from_mid_frame ? m_wait_in_mid_frame : m_stay_in_step;
  if (is_noticed.exchange(true, std::memory_order_relaxed))
    return;
  NOTICE_LOG_FMT(VIDEO,
                 "The game changed a display list before it was drawn. From now on, it waits "
                 "for the video thread {}.",
                 m_late_from_mid_frame ? "in the middle of a frame" : "at the end of each frame");
}

void FifoManager::GpuMaySleep()
{
  m_gpu_mainloop.AllowSleep();
}

bool AtBreakpoint(Core::System& system)
{
  auto& command_processor = system.GetCommandProcessor();
  const auto& fifo = command_processor.GetFifo();
  return fifo.bFF_BPEnable.load(std::memory_order_acquire) &&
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

// The game looks at how far the GPU is. That's no reason to wait for the video thread: it sees the
// place that it knows of (CommandProcessorManager::SetKnownPosition), or how far the video thread
// is.
void FifoManager::OnRegisterRead()
{
  const u32 position = m_system.GetCommandProcessor().GetWritePosition();
  if (m_went_on_at == position)
  {
    // But when the game went on in the middle of the frame, it may have been waiting for this.
    CatchUp();
    return;
  }

  // If it looks again and again, nothing else happens until the GPU gets somewhere.
  constexpr u32 MAX_LOOKS = 64;
  if (m_looks_position != position)
  {
    m_looks_position = position;
    m_looks = 0;
  }
  if (++m_looks == MAX_LOOKS)
  {
    m_looks = 0;
    FlushGpu(FrameSkip::CpuWait::Register);
  }
}

void FifoManager::SyncGPUForRegisterAccess(RegisterAccess access)
{
  SyncGPU(SyncGPUReason::Other);

  if (!m_system.IsDualCoreMode() || m_use_deterministic_gpu_thread)
    RunGpuOnCpu(GPU_TIME_SLOT_SIZE);
  else if (m_config_sync_gpu)
    WaitForGpuThread(GPU_TIME_SLOT_SIZE);
  else if (access == RegisterAccess::Write)
    CatchUp();
  else
    OnRegisterRead();
}

// Initialize GPU - CPU thread syncing, this gives us a deterministic way to start the GPU thread.
void FifoManager::Prepare()
{
  m_event_sync_gpu = m_system.GetCoreTiming().RegisterEvent("SyncGPUCallback", SyncGPUCallback);
  m_syncing_suspended = true;
}
}  // namespace Fifo
