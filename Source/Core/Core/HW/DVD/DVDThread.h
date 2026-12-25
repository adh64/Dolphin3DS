// Copyright 2015 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/SPSCQueue.h"

#include "Common/WorkQueueThread.h"
#include "Core/HW/DVD/DVDInterface.h"
#include "Core/HW/DVD/FileMonitor.h"
#ifdef __3DS__
#include "Core/HW/DVD/ReadAhead.h"
#endif

#include "DiscIO/Volume.h"

class PointerWrap;
namespace Core
{
class System;
}
namespace CoreTiming
{
struct EventType;
}
namespace DiscIO
{
struct Partition;
}

namespace DiscIO
{
enum class Platform;
class Volume;
}  // namespace DiscIO

namespace IOS::ES
{
class TMDReader;
class TicketReader;
}  // namespace IOS::ES

namespace DVD
{
enum class ReplyType : u32;

class DVDThread
{
public:
  explicit DVDThread(Core::System& system);
  DVDThread(const DVDThread&) = delete;
  DVDThread(DVDThread&&) = delete;
  DVDThread& operator=(const DVDThread&) = delete;
  DVDThread& operator=(DVDThread&&) = delete;
  ~DVDThread();

  void Start();
  void Stop();
  void DoState(PointerWrap& p);

  void SetDisc(std::unique_ptr<DiscIO::Volume> disc);
  bool HasDisc() const;

  bool HasWiiHashes() const;
  DiscIO::Platform GetDiscType() const;
  u64 PartitionOffsetToRawOffset(u64 offset, const DiscIO::Partition& partition);
  IOS::ES::TMDReader GetTMD(const DiscIO::Partition& partition);
  IOS::ES::TicketReader GetTicket(const DiscIO::Partition& partition);
  bool IsInsertedDiscRunning();
  // This function returns true and calls SConfig::SetRunningGameMetadata(Volume&, Partition&)
  // if both of the following conditions are true:
  // - A disc is inserted
  // - The title_id argument doesn't contain a value, or its value matches the disc's title ID
  bool UpdateRunningGameMetadata(const DiscIO::Partition& partition,
                                 std::optional<u64> title_id = {});

  void StartRead(u64 dvd_offset, u32 length, const DiscIO::Partition& partition,
                 DVD::ReplyType reply_type, s64 ticks_until_completion);
  // `rest` is how much the same command reads right after this, with the next calls.
  void StartReadToEmulatedRAM(u32 output_address, u64 dvd_offset, u32 length, u32 rest,
                              const DiscIO::Partition& partition, DVD::ReplyType reply_type,
                              s64 ticks_until_completion);

#ifdef __3DS__
  // For the CPU thread, when the game has nothing to do until the next timed event: if a read
  // should be finished by now, waits until it is.
  void WaitForLateRead();
#endif

private:
  void WaitUntilIdle();

  void StartReadInternal(bool copy_to_ram, u32 output_address, u64 dvd_offset, u32 length, u32 rest,
                         const DiscIO::Partition& partition, DVD::ReplyType reply_type,
                         s64 ticks_until_completion);

  static void GlobalFinishRead(Core::System& system, u64 id, s64 cycles_late);
  void FinishRead(u64 id, s64 cycles_late);
#ifdef __3DS__
  bool Postpone(u64 id);
  void ScheduleLateReads();
  static void GlobalFinishLateReads(Core::System& system, u64 userdata, s64 cycles_late);
  void FinishLateReads(s64 cycles_late);
  bool HasResult(u64 id);
#endif

  struct ReadRequest
  {
    bool copy_to_ram = false;
    u32 output_address = 0;
    u64 dvd_offset = 0;
    u32 length = 0;
    DiscIO::Partition partition{};

    // This determines which code DVDInterface will run to reply
    // to the emulated software. We can't use callbacks,
    // because function pointers can't be stored in savestates.
    DVD::ReplyType reply_type = DVD::ReplyType::NoReply;

    // IDs are used to uniquely identify a request. They must not be
    // identical to IDs of any other requests that currently exist, but
    // it's fine to re-use IDs of requests that have existed in the past.
    u64 id = 0;

    // Only used for logging
    u64 time_started_ticks = 0;
    u64 realtime_started_us = 0;
    u64 realtime_done_us = 0;

#ifdef __3DS__
    // For reading ahead: how much the same command reads right after this, and whether this was
    // already there. If so, the CPU thread has the result, and the DVD thread only takes note of
    // it.
    u32 rest = 0;
    bool was_ready = false;
#endif
  };

  void ProcessReadRequest(ReadRequest&& read_request);

  using ReadResult = std::pair<ReadRequest, std::vector<u8>>;

  CoreTiming::EventType* m_finish_read = nullptr;
#ifdef __3DS__
  // Reads that should be finished by now, by their IDs, in the order in which they have to finish.
  CoreTiming::EventType* m_finish_late_reads = nullptr;
  std::deque<u64> m_late_reads;
#endif

  u64 m_next_id = 0;

  Common::WorkQueueThreadSP<ReadRequest> m_dvd_thread;

  Common::WaitableSPSCQueue<ReadResult> m_result_queue;
  std::map<u64, ReadResult> m_result_map;

  std::unique_ptr<DiscIO::Volume> m_disc;
#ifdef __3DS__
  ReadAhead m_read_ahead;
#endif

  FileMonitor::FileLogger m_file_logger;

  Core::System& m_system;
};
}  // namespace DVD
