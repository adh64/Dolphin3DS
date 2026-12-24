// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/GPFifo.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

#include "Common/Align.h"
#include "Common/ChunkFile.h"
#include "Common/CommonTypes.h"
#include "Common/Swap.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/MemoryChanges.h"
#include "Core/HW/ProcessorInterface.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/FrameSkip.h"

#ifdef __3DS__
#include "Common/CTR/CpuProfile.h"
#endif

namespace GPFifo
{
GPFifoManager::GPFifoManager(Core::System& system) : m_system(system)
{
}

// 32 Byte gather pipe with extra space
// Overfilling is no problem (up to the real limit), CheckGatherPipe will blast the
// contents in nicely sized chunks
//
// Other optimizations to think about:
// - If the GP is NOT linked to the FIFO, just blast to memory byte by word
// - If the GP IS linked to the FIFO, use a fast wrapping buffer and skip writing to memory
//
// Both of these should actually work! Only problem is that we have to decide at run time,
// the same function could use both methods. Compile 2 different versions of each such block?

size_t GPFifoManager::GetGatherPipeCount()
{
  const auto& ppc_state = m_system.GetPPCState();
  return ppc_state.gather_pipe_ptr - ppc_state.gather_pipe_base_ptr;
}

void GPFifoManager::SetGatherPipe(u8* base, size_t size)
{
  auto& ppc_state = m_system.GetPPCState();
  ppc_state.gather_pipe_ptr = base + size;
  ppc_state.gather_pipe_base_ptr = base;
#ifdef __3DS__
  ppc_state.gather_pipe_limit = base + GATHER_PIPE_BATCH_SIZE;
#endif
}

void GPFifoManager::DoState(PointerWrap& p)
{
  LeaveFifo();
  p.Do(m_gather_pipe);
  u32 pipe_count = static_cast<u32>(GetGatherPipeCount());
  p.Do(pipe_count);
  SetGatherPipe(m_gather_pipe, pipe_count);
}

void GPFifoManager::Init()
{
  SetGatherPipe(m_gather_pipe, 0);
  memset(m_gather_pipe, 0, sizeof(m_gather_pipe));
}

bool GPFifoManager::IsBNE() const
{
  // TODO: It's not clear exactly when the BNE (buffer not empty) bit is set.
  // The PPC 750cl manual says in section 2.1.2.12 "Write Pipe Address Register (WPAR)" (page 78):
  // "A mfspr WPAR is used to read the BNE bit to check for any outstanding data transfers."
  // In section 9.4.2 "Write Gather Pipe Operation" (page 327) it says:
  // "Software can check WPAR[BNE] to determine if the buffer is empty or not."
  // On page 327, it also says "The only way for software to flush out a partially full 32 byte
  // block is to fill up the block with dummy data,."
  // On page 328, it says: "Before disabling the write gather pipe, the WPAR[BNE] bit should be
  // tested to insure that all outstanding transfers from the buffer to the bus have completed."
  //
  // GXRedirectWriteGatherPipe and GXRestoreWriteGatherPipe (used for display lists) wait for
  // the bit to be 0 before continuing, so it can't be a case of any data existing in the FIFO;
  // it might be a case of over 32 bytes being stored pending transfer to memory? For now, always
  // return false since that prevents hangs in games that use display lists.
  return false;
}

void GPFifoManager::ResetGatherPipe()
{
  // Whole bursts have already left the real gather pipe.
  FastCheckGatherPipe();
  SetGatherPipe(m_gather_pipe, 0);
}

void GPFifoManager::UpdateGatherPipe()
{
#ifdef __3DS__
  namespace CpuProfile = Common::CTR::CpuProfile;
  const CpuProfile::Scope scope(CpuProfile::Activity::Fifo);
#endif
  auto& system = m_system;
  auto& memory = system.GetMemory();
  auto& processor_interface = system.GetProcessorInterface();
  auto& command_processor = system.GetCommandProcessor();

  command_processor.PrepareGatherPipeBursts();

  const u8* data = system.GetPPCState().gather_pipe_base_ptr;
  const bool is_in_place = data != m_gather_pipe;
  u32 pipe_count = static_cast<u32>(GetGatherPipeCount());
  FrameSkip::Count(FrameSkip::s_fifo_bytes, pipe_count);
  FrameSkip::Count(FrameSkip::s_fifo_pieces);
  while (pipe_count >= GATHER_PIPE_SIZE)
  {
    // As many bursts as there are before the FIFO's end, which is the address of its last one.
    const u32 write_pointer = processor_interface.m_fifo_cpu_write_pointer;
    const u32 end = processor_interface.m_fifo_cpu_end;
    u32 size = pipe_count;
    if (write_pointer <= end)
      size = std::min(size, end - write_pointer + GATHER_PIPE_SIZE);
    size = Common::AlignDown(size, GATHER_PIPE_SIZE);

    // copy the GatherPipe
    if (!is_in_place)
    {
#ifdef __3DS__
      const CpuProfile::Scope copying(CpuProfile::Activity::Fifo, CpuProfile::COPYING);
#endif
      memory.CopyToEmu(write_pointer, data, size);
    }
    else
    {
      MemoryChanges::OnWritten(write_pointer, size);
    }
    pipe_count -= size;
    data += size;

    // increase the CPUWritePointer
    if (write_pointer + size - GATHER_PIPE_SIZE == end)
      processor_interface.m_fifo_cpu_write_pointer = processor_interface.m_fifo_cpu_base;
    else
      processor_interface.m_fifo_cpu_write_pointer += size;

    command_processor.GatherPipeBursted(size);
  }

  // move back the spill bytes
  u8* const place = GATHER_PIPE_IN_PLACE ? FindPlaceInFifo() : nullptr;
  u8* const next = place ? place : m_gather_pipe;
  if (next != data)
    memmove(next, data, pipe_count);
  SetGatherPipe(next, pipe_count);
}

// Where the next commands have to go, unless they could overtake what the GPU still has to read, or
// get to the FIFO's end.
u8* GPFifoManager::FindPlaceInFifo()
{
  const auto& processor_interface = m_system.GetProcessorInterface();
  const u32 write_pointer = processor_interface.m_fifo_cpu_write_pointer;
  const u32 end = processor_interface.m_fifo_cpu_end;
  if (write_pointer > end || end - write_pointer < GATHER_PIPE_EXTRA_SIZE ||
      !m_system.GetCommandProcessor().HasRoomInFifo(GATHER_PIPE_EXTRA_SIZE))
  {
    return nullptr;
  }
  return m_system.GetMemory().GetPointerForRange(write_pointer, GATHER_PIPE_EXTRA_SIZE);
}

void GPFifoManager::LeaveFifo()
{
  FastCheckGatherPipe();
  const u8* const data = m_system.GetPPCState().gather_pipe_base_ptr;
  if (data == m_gather_pipe)
    return;
  const size_t size = GetGatherPipeCount();
  memcpy(m_gather_pipe, data, size);
  SetGatherPipe(m_gather_pipe, size);
}

void GPFifoManager::FastCheckGatherPipe()
{
  if (GetGatherPipeCount() >= GATHER_PIPE_SIZE)
  {
    UpdateGatherPipe();
  }
}

void GPFifoManager::CheckGatherPipe()
{
  if (GetGatherPipeCount() >= GATHER_PIPE_BATCH_SIZE)
  {
    UpdateGatherPipe();

    // Profile where slow FIFO writes are occurring.
    m_system.GetJitInterface().CompileExceptionCheck(JitInterface::ExceptionType::FIFOWrite);
  }
}

void GPFifoManager::Write8(const u8 value)
{
  FastWrite8(value);
  CheckGatherPipe();
}

void GPFifoManager::Write16(const u16 value)
{
  FastWrite16(value);
  CheckGatherPipe();
}

void GPFifoManager::Write32(const u32 value)
{
  FastWrite32(value);
  CheckGatherPipe();
}

void GPFifoManager::Write64(const u64 value)
{
  FastWrite64(value);
  CheckGatherPipe();
}

void GPFifoManager::FastWrite8(const u8 value)
{
  auto& ppc_state = m_system.GetPPCState();
  *ppc_state.gather_pipe_ptr = value;
  ppc_state.gather_pipe_ptr += sizeof(u8);
}

void GPFifoManager::FastWrite16(u16 value)
{
  value = Common::swap16(value);
  auto& ppc_state = m_system.GetPPCState();
  std::memcpy(ppc_state.gather_pipe_ptr, &value, sizeof(u16));
  ppc_state.gather_pipe_ptr += sizeof(u16);
}

void GPFifoManager::FastWrite32(u32 value)
{
  value = Common::swap32(value);
  auto& ppc_state = m_system.GetPPCState();
  std::memcpy(ppc_state.gather_pipe_ptr, &value, sizeof(u32));
  ppc_state.gather_pipe_ptr += sizeof(u32);
}

void GPFifoManager::FastWrite64(u64 value)
{
  value = Common::swap64(value);
  auto& ppc_state = m_system.GetPPCState();
  std::memcpy(ppc_state.gather_pipe_ptr, &value, sizeof(u64));
  ppc_state.gather_pipe_ptr += sizeof(u64);
}

void UpdateGatherPipe(GPFifoManager& gpfifo)
{
  gpfifo.UpdateGatherPipe();
}

void FastCheckGatherPipe(GPFifoManager& gpfifo)
{
  gpfifo.FastCheckGatherPipe();
}
}  // namespace GPFifo
