// Copyright 2015 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/DVD/DVDThread.h"

#include <map>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Common/Align.h"
#include "Common/ChunkFile.h"
#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"
#include "Common/SPSCQueue.h"
#include "Common/Timer.h"

#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/DVD/DVDInterface.h"
#include "Core/HW/DVD/FileMonitor.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SystemTimers.h"
#include "Core/IOS/ES/Formats.h"
#include "Core/System.h"

#include "DiscIO/Enums.h"
#include "DiscIO/Filesystem.h"
#include "DiscIO/Volume.h"
#include "DiscIO/VolumeWii.h"

#include "VideoCommon/FrameTrace.h"

#ifdef __3DS__
#include "Common/CTR/CpuProfile.h"
#endif

namespace DVD
{
#ifdef __3DS__
namespace
{
// The disc, for reading ahead.
class ReadAheadSource final : public ReadAhead::Source
{
public:
  explicit ReadAheadSource(const DiscIO::Volume& disc) : m_disc(disc) {}

  bool Read(u64 offset, u32 size, u8* data, const DiscIO::Partition& partition) override
  {
    return m_disc.Read(offset, size, data, partition);
  }

  std::optional<u64> GetFileEnd(u64 offset, const DiscIO::Partition& partition) override
  {
    const DiscIO::FileSystem* const file_system = m_disc.GetFileSystem(partition);
    if (!file_system)
      return std::nullopt;
    const std::unique_ptr<DiscIO::FileInfo> file = file_system->FindFileInfo(offset);
    if (!file)
      return std::nullopt;
    return file->GetOffset() + file->GetSize();
  }

  u64 GetChunkEnd(u64 offset, const DiscIO::Partition& partition) override
  {
    // Most disc images are compressed in chunks of 128 KiB.
    constexpr u64 BLOCKS_PER_CHUNK = 4;
    const bool has_hashes = partition != DiscIO::PARTITION_NONE && m_disc.HasWiiHashes();
    const u64 block_size =
        has_hashes ? DiscIO::VolumeWii::BLOCK_DATA_SIZE : DiscIO::VolumeWii::BLOCK_TOTAL_SIZE;
    return Common::AlignUp(offset + 1, BLOCKS_PER_CHUNK * block_size);
  }

private:
  const DiscIO::Volume& m_disc;
};
}  // namespace
#endif

DVDThread::DVDThread(Core::System& system) : m_system(system)
{
}

DVDThread::~DVDThread() = default;

void DVDThread::Start()
{
  m_finish_read = m_system.GetCoreTiming().RegisterEvent("FinishReadDVDThread", GlobalFinishRead);
#ifdef __3DS__
  m_finish_late_reads =
      m_system.GetCoreTiming().RegisterEvent("FinishLateReads", GlobalFinishLateReads);
  m_late_reads.clear();
#endif

  // This is reset on every launch for determinism, but it doesn't matter
  // much, because this will never get exposed to the emulated game.
  m_next_id = 0;

#ifdef __3DS__
  m_dvd_thread.Reset("DVD thread", std::bind_front(&DVDThread::ProcessReadRequest, this),
                     std::bind_front(&ReadAhead::ReadSome, &m_read_ahead));
#else
  m_dvd_thread.Reset("DVD thread", std::bind_front(&DVDThread::ProcessReadRequest, this));
#endif
}

void DVDThread::Stop()
{
  m_dvd_thread.Cancel();
  m_dvd_thread.Shutdown();

  m_result_queue.Clear();
  m_result_map.clear();

#ifdef __3DS__
  m_read_ahead.SaveHistory();
  m_read_ahead.SetSource(nullptr, 0);
#endif
  m_disc.reset();
}

void DVDThread::DoState(PointerWrap& p)
{
  // Ensure all requests are completed with results Push'd to m_result_queue.
  WaitUntilIdle();

  // Move all results from result_queue to result_map because
  // PointerWrap::Do supports std::map but not Common::WaitableSPSCQueue.
  // This won't affect the behavior of FinishRead.
  ReadResult result;
  while (m_result_queue.Pop(result))
    m_result_map.emplace(result.first.id, std::move(result));

  p.Do(m_result_map);
  p.Do(m_next_id);
#ifdef __3DS__
  p.Do(m_late_reads);
#endif

  // m_disc isn't savestated (because it points to files on the
  // local system). Instead, we check that the status of the disc
  // is the same as when the savestate was made. This won't catch
  // cases of having the wrong disc inserted, though.
  // TODO: Check the game ID, disc number, revision?
  bool had_disc = HasDisc();
  p.Do(had_disc);
  if (had_disc != HasDisc())
  {
    if (had_disc)
      PanicAlertFmtT("An inserted disc was expected but not found.");
    else
      SetDisc(nullptr);
  }

  // TODO: Savestates can be smaller if the buffers of results aren't saved,
  // but instead get re-read from the disc when loading the savestate.

  // TODO: It would be possible to create a savestate faster by stopping
  // the DVD thread regardless of whether there are pending requests.

  // After loading a savestate, the debug log in FinishRead will report
  // screwed up times for requests that were submitted before the savestate
  // was made. Handling that properly may be more effort than it's worth.
}

void DVDThread::SetDisc(std::unique_ptr<DiscIO::Volume> disc)
{
  WaitUntilIdle();
#ifdef __3DS__
  m_read_ahead.SetSource(disc ? std::make_unique<ReadAheadSource>(*disc) : nullptr,
                         disc ? disc->GetDiscNumber().value_or(0) : 0);
#endif
  m_disc = std::move(disc);
}

bool DVDThread::HasDisc() const
{
  return m_disc != nullptr;
}

bool DVDThread::HasWiiHashes() const
{
  // HasWiiHashes is thread-safe, so calling WaitUntilIdle isn't necessary.
  return m_disc->HasWiiHashes();
}

DiscIO::Platform DVDThread::GetDiscType() const
{
  // GetVolumeType is thread-safe, so calling WaitUntilIdle isn't necessary.
  return m_disc->GetVolumeType();
}

u64 DVDThread::PartitionOffsetToRawOffset(u64 offset, const DiscIO::Partition& partition)
{
  // PartitionOffsetToRawOffset is thread-safe, so calling WaitUntilIdle isn't necessary.
  return m_disc->PartitionOffsetToRawOffset(offset, partition);
}

IOS::ES::TMDReader DVDThread::GetTMD(const DiscIO::Partition& partition)
{
  WaitUntilIdle();
  return m_disc->GetTMD(partition);
}

IOS::ES::TicketReader DVDThread::GetTicket(const DiscIO::Partition& partition)
{
  WaitUntilIdle();
  return m_disc->GetTicket(partition);
}

bool DVDThread::IsInsertedDiscRunning()
{
  if (!m_disc)
    return false;

  WaitUntilIdle();

  return SConfig::GetInstance().GetGameID() == m_disc->GetGameID();
}

bool DVDThread::UpdateRunningGameMetadata(const DiscIO::Partition& partition,
                                          std::optional<u64> title_id)
{
  if (!m_disc)
    return false;

  WaitUntilIdle();

  if (title_id)
  {
    const std::optional<u64> volume_title_id = m_disc->GetTitleID(partition);
    if (!volume_title_id || *volume_title_id != *title_id)
      return false;
  }

  SConfig::GetInstance().SetRunningGameMetadata(*m_disc, partition);
  return true;
}

void DVDThread::WaitUntilIdle()
{
  ASSERT(Core::IsCPUThread());

  m_dvd_thread.WaitForCompletion();
#ifdef __3DS__
  m_read_ahead.Pause();
#endif
}

void DVDThread::StartRead(u64 dvd_offset, u32 length, const DiscIO::Partition& partition,
                          DVD::ReplyType reply_type, s64 ticks_until_completion)
{
  StartReadInternal(false, 0, dvd_offset, length, 0, partition, reply_type, ticks_until_completion);
}

void DVDThread::StartReadToEmulatedRAM(u32 output_address, u64 dvd_offset, u32 length, u32 rest,
                                       const DiscIO::Partition& partition,
                                       DVD::ReplyType reply_type, s64 ticks_until_completion)
{
  StartReadInternal(true, output_address, dvd_offset, length, rest, partition, reply_type,
                    ticks_until_completion);
}

void DVDThread::StartReadInternal(bool copy_to_ram, u32 output_address, u64 dvd_offset, u32 length,
                                  [[maybe_unused]] u32 rest, const DiscIO::Partition& partition,
                                  DVD::ReplyType reply_type, s64 ticks_until_completion)
{
  ASSERT(Core::IsCPUThread());

  auto& core_timing = m_system.GetCoreTiming();

  ReadRequest request;

  request.copy_to_ram = copy_to_ram;
  request.output_address = output_address;
  request.dvd_offset = dvd_offset;
  request.length = length;
  request.partition = partition;
  request.reply_type = reply_type;

  u64 id = m_next_id++;
  request.id = id;

  request.time_started_ticks = core_timing.GetTicks();
  request.realtime_started_us = Common::Timer::NowUs();
  FrameTrace::Add(FrameTrace::Event::DiscRead, length);

#ifdef __3DS__
  request.rest = rest;
  if (std::optional<std::vector<u8>> data = m_read_ahead.Get(dvd_offset, length, partition))
  {
    // (The DVD thread may be busy with something else, so this doesn't wait for it.)
    request.was_ready = true;
    request.realtime_done_us = request.realtime_started_us;
    m_result_map.emplace(id, ReadResult(request, std::move(*data)));
  }
#endif

  m_dvd_thread.Push(std::move(request));
  core_timing.ScheduleEvent(ticks_until_completion, m_finish_read, id);
}

void DVDThread::GlobalFinishRead(Core::System& system, u64 id, s64 cycles_late)
{
  auto& dvd_thread = system.GetDVDThread();
#ifdef __3DS__
  if (dvd_thread.Postpone(id))
    return;
#endif
  dvd_thread.FinishRead(id, cycles_late);
}

#ifdef __3DS__
// The game's drive is meant to be fast, so the data is often not there yet when the game should get
// it. Rather than wait for it, let the game do whatever else it has to do. Once there's nothing
// left, CoreTiming waits after all (WaitForLateRead).
//
// Returns false if there's no need to.
bool DVDThread::Postpone(u64 id)
{
  // Only the last part of a read tells the game that it's finished, so reads stay in order.
  if (m_late_reads.empty() && HasResult(id))
    return false;

  m_late_reads.push_back(id);
  if (m_late_reads.size() == 1)
    ScheduleLateReads();
  return true;
}

void DVDThread::ScheduleLateReads()
{
  // Looks again every quarter of a millisecond.
  constexpr u32 LOOKS_PER_SECOND = 4000;
  m_system.GetCoreTiming().ScheduleEvent(
      m_system.GetSystemTimers().GetTicksPerSecond() / LOOKS_PER_SECOND, m_finish_late_reads);
}

void DVDThread::GlobalFinishLateReads(Core::System& system, u64 userdata, s64 cycles_late)
{
  system.GetDVDThread().FinishLateReads(cycles_late);
}

void DVDThread::FinishLateReads(s64 cycles_late)
{
  while (!m_late_reads.empty() && HasResult(m_late_reads.front()))
  {
    const u64 id = m_late_reads.front();
    m_late_reads.pop_front();
    FinishRead(id, cycles_late);
  }
  if (!m_late_reads.empty())
    ScheduleLateReads();
}

bool DVDThread::HasResult(u64 id)
{
  ReadResult result;
  while (m_result_queue.Pop(result))
    m_result_map.emplace(result.first.id, std::move(result));
  return m_result_map.contains(id);
}

void DVDThread::WaitForLateRead()
{
  if (m_late_reads.empty())
    return;

  if (HasResult(m_late_reads.front()))
    return;

  namespace CpuProfile = Common::CTR::CpuProfile;
  const CpuProfile::Scope scope(CpuProfile::Activity::Wait, CpuProfile::FOR_DISC);
  FrameTrace::Add(FrameTrace::Event::WaitForDisc);
  do
    m_result_queue.WaitForData();
  while (!HasResult(m_late_reads.front()));
  FrameTrace::Add(FrameTrace::Event::GoOn);
}
#endif

void DVDThread::FinishRead(u64 id, s64 cycles_late)
{
  // We can't simply pop result_queue and always get the ReadResult
  // we want, because the DVD thread may add ReadResults to the queue
  // in a different order than we want to get them. What we do instead
  // is to pop the queue until we find the ReadResult we want (the one
  // whose ID matches userdata), which means we may end up popping
  // ReadResults that we don't want. We can't add those unwanted results
  // back to the queue, because the queue can only have one writer.
  // Instead, we add them to a map that only is used by the CPU thread.
  // When this function is called again later, it will check the map for
  // the wanted ReadResult before it starts searching through the queue.
  ReadResult result;
  auto it = m_result_map.find(id);
  if (it != m_result_map.end())
  {
    result = std::move(it->second);
    m_result_map.erase(it);
  }
  else
  {
    while (true)
    {
      m_result_queue.WaitForData();
      m_result_queue.Pop(result);
      if (result.first.id == id)
        break;

      m_result_map.emplace(result.first.id, std::move(result));
    }
  }
  // We have now obtained the right ReadResult.

  const ReadRequest& request = result.first;
  const std::vector<u8>& buffer = result.second;
  FrameTrace::Add(FrameTrace::Event::DiscReadDone, request.length);

  DEBUG_LOG_FMT(DVDINTERFACE,
                "Disc has been read. Real time: {} us. "
                "Real time including delay: {} us. "
                "Emulated time including delay: {} us.",
                request.realtime_done_us - request.realtime_started_us,
                Common::Timer::NowUs() - request.realtime_started_us,
                (m_system.GetCoreTiming().GetTicks() - request.time_started_ticks) /
                    (m_system.GetSystemTimers().GetTicksPerSecond() / 1000000));

  auto& dvd_interface = m_system.GetDVDInterface();
  DVD::DIInterruptType interrupt;
  if (buffer.size() != request.length)
  {
    PanicAlertFmtT("The disc could not be read (at {0:#x} - {1:#x}).", request.dvd_offset,
                   request.dvd_offset + request.length);

    dvd_interface.SetDriveError(DVD::DriveError::ReadError);
    interrupt = DVD::DIInterruptType::DEINT;
  }
  else
  {
    if (request.copy_to_ram)
    {
      auto& memory = m_system.GetMemory();
      memory.CopyToEmu(request.output_address, buffer.data(), request.length);
    }

    interrupt = DVD::DIInterruptType::TCINT;
  }

  // Notify the emulated software that the command has been executed
  dvd_interface.FinishExecutingCommand(request.reply_type, interrupt, cycles_late, buffer);
}

void DVDThread::ProcessReadRequest(ReadRequest&& request)
{
  m_file_logger.Log(*m_disc, request.partition, request.dvd_offset);

#ifdef __3DS__
  if (request.was_ready)
  {
    m_read_ahead.OnRead(request.dvd_offset, request.length, request.rest, request.partition);
    return;
  }
  std::vector<u8> buffer(request.length);
  if (!m_read_ahead.Read(request.dvd_offset, request.length, request.rest, request.partition,
                         buffer.data()))
  {
    buffer.resize(0);
  }
#else
  std::vector<u8> buffer(request.length);
  if (!m_disc->Read(request.dvd_offset, request.length, buffer.data(), request.partition))
    buffer.resize(0);
#endif

  request.realtime_done_us = Common::Timer::NowUs();

  m_result_queue.Push(ReadResult(std::move(request), std::move(buffer)));
}
}  // namespace DVD
