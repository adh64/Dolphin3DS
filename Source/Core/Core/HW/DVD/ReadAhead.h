// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "DiscIO/Volume.h"

namespace DVD
{
// Reads from the disc image before the game asks for it, while the disc thread has nothing else to
// do.
//
// An SD card needs several milliseconds for each read, however small it is, and games load hundreds
// of small files, and large ones piece by piece. Waiting for one after the other takes up a good
// part of the loading time, although it's mostly clear what comes next: the rest of the same file,
// or whatever came next the last time. That order is kept on the SD card.
//
// What this gives to the game always comes from the disc image. Only the time that it takes depends
// on whether it was right about what comes next.
class ReadAhead final
{
public:
  // What there is to read.
  class Source
  {
  public:
    virtual ~Source() = default;
    virtual bool Read(u64 offset, u32 size, u8* data, const DiscIO::Partition& partition) = 0;
    // Where the file ends that has this offset, if there is one.
    virtual std::optional<u64> GetFileEnd(u64 offset, const DiscIO::Partition& partition) = 0;
    // Where to stop, as disc images are compressed in chunks, and only one of them is kept.
    virtual u64 GetChunkEnd(u64 offset, const DiscIO::Partition& partition) = 0;
  };

  // How well this works, for reports.
  static inline std::atomic<u32> s_reads = 0;
  static inline std::atomic<u32> s_missing_reads = 0;  // the ones that Get() didn't have
  static inline std::atomic<u32> s_kib_ahead = 0;
  static inline std::atomic<u32> s_unused_kib = 0;  // of those, the ones the game never asked for
  // How often it read from the disc image, and how long that took.
  static inline std::atomic<u32> s_source_reads = 0;
  static inline std::atomic<u32> s_source_us = 0;

  // Where to keep the order in which the next game reads. If it's empty, nothing is kept.
  // Any thread, before the game starts.
  static void SetFile(std::string path) { s_file = std::move(path); }

  // For any thread that runs out of memory: gives back what this has. Returns false if there's
  // nothing.
  static bool FreeMemory();

  ReadAhead();
  ~ReadAhead();
  ReadAhead(const ReadAhead&) = delete;
  ReadAhead(ReadAhead&&) = delete;
  ReadAhead& operator=(const ReadAhead&) = delete;
  ReadAhead& operator=(ReadAhead&&) = delete;

  // --- For the CPU thread ---

  // Returns what the game wants to read if it's already there, even if the disc thread is busy.
  // The disc thread has to be told in both cases.
  std::optional<std::vector<u8>> Get(u64 offset, u32 size, const DiscIO::Partition& partition);

  // The disc thread may not have anything to do for these.

  // Returns once nothing is being read. After that, nothing is read ahead until the next read.
  void Pause();
  // Forgets everything about the last disc. This has to be paused, or the disc thread stopped.
  void SetSource(std::unique_ptr<Source> source, u32 disc_number);
  // For the end of the game, when the disc thread is stopped.
  void SaveHistory();

  // --- For the disc thread ---

  // One of these for each read of the game, in the same order: the first one if it got the data
  // from Get(), or else the second one. `rest` is how much it wants to have right after this, as a
  // part of the same command.
  void OnRead(u64 offset, u32 size, u32 rest, const DiscIO::Partition& partition);
  bool Read(u64 offset, u32 size, u32 rest, const DiscIO::Partition& partition, u8* data);
  // Reads something ahead. This can take a few hundredths of a second. Returns false if there's
  // nothing to do until the next read.
  bool ReadSome();

private:
  // A part of the disc.
  struct Range
  {
    bool operator==(const Range&) const = default;
    u64 GetSize() const { return end - start; }

    DiscIO::Partition partition = DiscIO::PARTITION_NONE;
    u64 start = 0;
    u64 end = 0;
  };

  // (Running out of memory is no reason to stop, unlike it is for `new`.)
  struct Free
  {
    void operator()(u8* data) const { std::free(data); }
  };
  using Buffer = std::unique_ptr<u8[], Free>;

  // Something that was read and that the game may ask for.
  struct Piece
  {
    Range range;
    Buffer data;
    // The last plan that has it (0 if the game got it), and how much comes before it there.
    u32 plan = 0;
    u64 distance = 0;
    bool is_unused_ahead = false;
  };

  // Commands that read one part after the other, mostly a file.
  struct Run
  {
    Range range;
    // Where the file ends that was read last, if there is one.
    std::optional<u64> file_end;
    u32 commands = 0;
    u32 big_commands = 0;
    // How often it went on with the file behind the last one.
    u32 passed_files = 0;
  };

  // What the game reads before it goes on somewhere else. Places are offsets on the whole disc.
  struct Step
  {
    u32 place_in_words = 0;
    u32 size_in_words = 0;
  };

  u32 GetPlace(u64 offset, const DiscIO::Partition& partition) const;
  std::optional<Range> GetRange(const Step& step, const DiscIO::Partition& partition) const;

  void LoadHistory();
  void Remember(const Step& step);
  // Ends the last step.
  void RememberLastStep();
  void StartStep(const Range& range);
  std::optional<size_t> FindInHistory(u32 place) const;

  void OnCommand(const Range& range);
  std::vector<Run>::iterator OpenRun(const Range& range);

  static Range GetRest(const Run& run);
  void MakePlan();
  // Returns the first part of the plan that isn't there yet, and how much comes before it.
  std::optional<std::pair<Range, u64>> FindNext();

  // These return false if everything that's there will be needed sooner.
  bool MakeRoom(u64 size, u64 distance);
  bool ReadPiece(const Range& range, u64 distance, bool is_ahead);
  bool ReadSource(const Range& range, u8* data);
  // Returns false if this isn't there.
  bool CopyPiece(const Range& range, u8* data);

  // While m_pieces_lock is held:
  // Returns the one that has all of this.
  Piece* FindPiece(const Range& range);
  void RemovePiece(size_t index);
  void RemoveAllPieces();

  static inline std::string s_file;
  static inline std::atomic<ReadAhead*> s_instance = nullptr;

  // Never held for long, and never while allocating memory (see FreeMemory).
  std::mutex m_pieces_lock;
  std::vector<Piece> m_pieces;
  u64 m_piece_bytes = 0;

  // Held while something is read ahead.
  std::mutex m_reading;
  std::atomic<bool> m_is_paused = true;

  // The rest is only for the disc thread, as long as this isn't paused.
  std::unique_ptr<Source> m_source;
  u32 m_disc_number = 0;

  // What's still missing of the command that the game gave last.
  Range m_command_rest;
  // The one that was read last comes first.
  std::vector<Run> m_runs;
  // What the game reads since it went on somewhere else.
  Range m_last_step;

  // What the game may read next, in this order.
  std::vector<Range> m_plan;
  bool m_has_plan = false;
  u32 m_plan_number = 0;

  // Everything that this game read before the last step, also when it was played before.
  std::vector<Step> m_history;
  bool m_is_history_loaded = false;
  // The place in there where the game did the same as now.
  std::optional<size_t> m_history_position;
};
}  // namespace DVD
