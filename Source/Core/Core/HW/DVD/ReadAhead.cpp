// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/DVD/ReadAhead.h"

#include <algorithm>
#include <cstring>

#include "Common/Align.h"
#include "Common/FileUtil.h"
#include "Common/Hash.h"
#include "Common/IOFile.h"
#include "Common/Timer.h"

namespace DVD
{
// How much is kept in memory.
constexpr u64 MAX_PIECE_BYTES = 0x100000;
constexpr size_t MAX_PIECES = 64;
// How far a plan goes. (The rest is for what the game just got, and for what it left out.)
constexpr u64 MAX_PLAN_BYTES = MAX_PIECE_BYTES - 0x20000;
constexpr u32 MAX_PLANNED_STEPS = 64;
// What the game left out isn't thrown away at once, as it may only be a bit later than usual.
constexpr u32 PLANS_TO_WAIT = 32;

constexpr size_t MAX_RUNS = 16;
// Between two files that belong together there are often some bytes that nobody reads.
constexpr u64 MAX_GAP = 0x800;
// Some games first read the start of a file, and then the whole file.
constexpr u64 MAX_HEADER_SIZE = 0x1000;

// Without knowing how far a game will go, assume that it goes on after this many commands. (Most of
// them read small files with one command for the start and one for everything.)
constexpr u32 MIN_BIG_COMMANDS = 2;
constexpr u64 BIG_COMMAND = 0x1000;
constexpr u32 MIN_COMMANDS = 4;
constexpr u32 MIN_PASSED_FILES = 2;
constexpr u64 WINDOW = 0x40000;
// Games read files in multiples of this.
constexpr u64 FILE_ALIGNMENT = 32;

constexpr size_t MAX_HISTORY = 8192;
constexpr size_t HISTORY_TO_FORGET = MAX_HISTORY / 4;
// Stands for the end of a game.
constexpr u32 NO_PLACE = 0xFFFFFFFF;

struct HistoryHeader
{
  static constexpr u32 MAGIC = 0x44524148;
  static constexpr u32 VERSION = 1;

  u32 magic = MAGIC;
  u32 version = VERSION;
  u32 num_steps = 0;
  u32 checksum = 0;
};

ReadAhead::ReadAhead()
{
  m_pieces.reserve(MAX_PIECES);
  s_instance.store(this);
}

ReadAhead::~ReadAhead()
{
  s_instance.store(nullptr);
}

bool ReadAhead::FreeMemory()
{
  ReadAhead* const instance = s_instance.load();
  if (!instance)
    return false;
  // (Another thread may be using it right now, but it's not a good time to wait.)
  const std::unique_lock lock(instance->m_pieces_lock, std::try_to_lock);
  if (!lock || instance->m_pieces.empty())
    return false;
  instance->RemoveAllPieces();
  return true;
}

void ReadAhead::Pause()
{
  m_is_paused.store(true);
  const std::lock_guard lock(m_reading);
}

void ReadAhead::SetSource(std::unique_ptr<Source> source, u32 disc_number)
{
  m_source = std::move(source);
  m_disc_number = disc_number;
  {
    const std::lock_guard lock(m_pieces_lock);
    RemoveAllPieces();
  }
  m_command_rest = {};
  m_runs.clear();
  m_last_step = {};
  m_history_position.reset();
  m_plan.clear();
}

// --- What the game read before ---

u32 ReadAhead::GetPlace(u64 offset, const DiscIO::Partition& partition) const
{
  // (Offsets in partitions leave out the checksums, so this isn't exactly where it is on the disc,
  // but it's different for everything that a disc has.)
  const u64 base = partition == DiscIO::PARTITION_NONE ? 0 : partition.offset;
  return static_cast<u32>((base + offset) / sizeof(u32)) | m_disc_number << 31;
}

std::optional<ReadAhead::Range> ReadAhead::GetRange(const Step& step,
                                                    const DiscIO::Partition& partition) const
{
  const u32 first_place = GetPlace(0, partition);
  if (step.place_in_words == NO_PLACE || step.place_in_words < first_place)
    return std::nullopt;
  const u64 start = u64(step.place_in_words - first_place) * sizeof(u32);
  return Range{partition, start, start + u64(step.size_in_words) * sizeof(u32)};
}

void ReadAhead::Remember(const Step& step)
{
  if (m_history.size() >= MAX_HISTORY)
  {
    m_history.erase(m_history.begin(), m_history.begin() + HISTORY_TO_FORGET);
    if (m_history_position && *m_history_position >= HISTORY_TO_FORGET)
      *m_history_position -= HISTORY_TO_FORGET;
    else
      m_history_position.reset();
  }
  m_history.push_back(step);
}

void ReadAhead::RememberLastStep()
{
  if (m_last_step.GetSize() == 0)
    return;
  Remember({GetPlace(m_last_step.start, m_last_step.partition),
            static_cast<u32>((m_last_step.GetSize() + sizeof(u32) - 1) / sizeof(u32))});
  m_last_step = {};
}

void ReadAhead::StartStep(const Range& range)
{
  RememberLastStep();
  m_last_step = range;

  // Mostly, the game does the same as the last time.
  const u32 place = GetPlace(range.start, range.partition);
  if (m_history_position && *m_history_position + 1 < m_history.size() &&
      m_history[*m_history_position + 1].place_in_words == place)
  {
    ++*m_history_position;
  }
  else
  {
    m_history_position = FindInHistory(place);
  }
}

std::optional<size_t> ReadAhead::FindInHistory(u32 place) const
{
  // Of all the times that the game read this, take the one with the most in common before it.
  constexpr size_t MAX_STEPS_IN_COMMON = 16;
  std::optional<size_t> result;
  size_t most_in_common = 0;
  const size_t end = m_history.size();
  for (size_t i = end; i-- > 0;)
  {
    if (m_history[i].place_in_words != place)
      continue;
    size_t in_common = 0;
    while (in_common < std::min(i, MAX_STEPS_IN_COMMON) &&
           m_history[i - 1 - in_common].place_in_words ==
               m_history[end - 1 - in_common].place_in_words)
    {
      ++in_common;
    }
    if (!result || in_common > most_in_common)
    {
      result = i;
      most_in_common = in_common;
    }
  }
  return result;
}

void ReadAhead::LoadHistory()
{
  m_is_history_loaded = true;
  m_history.reserve(MAX_HISTORY);
  if (s_file.empty())
    return;

  File::IOFile file(s_file, "rb");
  HistoryHeader header;
  if (!file || !file.ReadArray(&header, 1) || header.magic != HistoryHeader::MAGIC ||
      header.version != HistoryHeader::VERSION || header.num_steps > MAX_HISTORY)
  {
    return;
  }
  m_history.resize(header.num_steps);
  if (!file.ReadArray(m_history.data(), m_history.size()) ||
      Common::ComputeCRC32(reinterpret_cast<const u8*>(m_history.data()),
                           m_history.size() * sizeof(Step)) != header.checksum)
  {
    m_history.clear();
  }
}

void ReadAhead::SaveHistory()
{
  RememberLastStep();
  if (!s_file.empty() && !m_history.empty() && m_history.back().place_in_words != NO_PLACE)
  {
    Remember({NO_PLACE, 0});
    const size_t size = m_history.size() * sizeof(Step);
    HistoryHeader header;
    header.num_steps = static_cast<u32>(m_history.size());
    header.checksum = Common::ComputeCRC32(reinterpret_cast<const u8*>(m_history.data()), size);
    std::vector<u8> contents(sizeof(header) + size);
    std::memcpy(contents.data(), &header, sizeof(header));
    std::memcpy(contents.data() + sizeof(header), m_history.data(), size);

    File::CreateFullPath(s_file);
    File::IOFile file(s_file, "wb");
    file.WriteBytes(contents.data(), contents.size());
  }
  m_history = {};
  m_history_position.reset();
  m_is_history_loaded = false;
}

// --- What it reads now ---

void ReadAhead::OnCommand(const Range& range)
{
  const bool is_in_last_step = range.partition == m_last_step.partition &&
                               range.start >= m_last_step.start &&
                               range.start <= m_last_step.end + MAX_GAP;
  auto run = std::ranges::find_if(m_runs, [&](const Run& other) {
    return other.range.partition == range.partition && range.start >= other.range.start &&
           range.start <= other.range.end + MAX_GAP;
  });
  if (run != m_runs.end() && range.start == run->range.start &&
      run->range.GetSize() > MAX_HEADER_SIZE)
  {
    // The game starts all over again.
    m_runs.erase(run);
    run = m_runs.end();
  }
  const bool is_next_file = run != m_runs.end() && run->file_end && range.start >= *run->file_end;

  if (run == m_runs.end() || (is_next_file && !is_in_last_step))
  {
    run = OpenRun(range);
    StartStep(range);
  }
  else
  {
    // Something that has been going on for a while, like music, would only fill the history.
    const bool is_music = run->commands >= MIN_COMMANDS && range.start >= run->range.end;
    if (is_in_last_step)
      m_last_step.end = std::max(m_last_step.end, range.end);
    else if (!is_music)
      StartStep(range);
    if (is_next_file)
      ++run->passed_files;
    run->range.end = std::max(run->range.end, range.end);
  }
  ++run->commands;
  if (range.GetSize() >= BIG_COMMAND)
    ++run->big_commands;
  run->file_end = m_source->GetFileEnd(range.end - 1, range.partition);
  if (run->file_end)
    run->file_end = Common::AlignUp(*run->file_end, FILE_ALIGNMENT);
  std::rotate(m_runs.begin(), run, run + 1);
}

std::vector<ReadAhead::Run>::iterator ReadAhead::OpenRun(const Range& range)
{
  if (m_runs.size() >= MAX_RUNS)
  {
    // Rather keep music and the like, which goes on while the game reads other files.
    auto oldest = std::ranges::find_if(m_runs.rbegin(), m_runs.rend(),
                                       [](const Run& run) { return run.commands < MIN_COMMANDS; });
    if (oldest == m_runs.rend())
      oldest = m_runs.rbegin();
    m_runs.erase(std::next(oldest).base());
  }
  Run run;
  run.range = range;
  return m_runs.insert(m_runs.begin(), run);
}

// --- What it will read next ---

ReadAhead::Range ReadAhead::GetRest(const Run& run)
{
  const u64 start = run.range.end;
  if (run.big_commands < MIN_BIG_COMMANDS && run.commands < MIN_COMMANDS)
    return {run.range.partition, start, start};

  u64 end = start + WINDOW;
  if (run.file_end && (*run.file_end > start || run.passed_files < MIN_PASSED_FILES))
    end = std::clamp(*run.file_end, start, end);
  return {run.range.partition, start, end};
}

void ReadAhead::MakePlan()
{
  m_has_plan = true;
  ++m_plan_number;
  m_plan.clear();
  if (m_runs.empty())
    return;
  u64 bytes = 0;
  const auto add = [&](Range range) {
    range.end = std::min(range.end, range.start + MAX_PLAN_BYTES - bytes);
    if (range.start >= range.end)
      return;
    bytes += range.GetSize();
    m_plan.push_back(range);
  };

  // (The CPU thread asks for the parts of a command one by one.)
  add(m_command_rest);

  // Go on with this step as far as the last time, or else for as long as the game does.
  std::optional<Range> step;
  if (m_history_position)
    step = GetRange(m_history[*m_history_position], m_last_step.partition);
  const bool is_step_known = step && step->end >= m_last_step.end;
  const Run& run = m_runs.front();
  const bool is_in_last_step =
      run.range.partition == m_last_step.partition && run.range.end == m_last_step.end;
  if (!is_in_last_step || !is_step_known)
  {
    Range rest = GetRest(run);
    // Something that already goes on for longer, like music, isn't as urgent.
    if (!is_in_last_step)
      rest.end = std::min(rest.end, m_source->GetChunkEnd(rest.start, rest.partition));
    add(rest);
  }
  if (is_step_known)
    add({step->partition, m_last_step.end, step->end});

  // Then go on with what came after it the last time.
  if (!m_history_position)
    return;
  for (u32 i = 1; i <= MAX_PLANNED_STEPS && bytes < MAX_PLAN_BYTES; ++i)
  {
    if (*m_history_position + i >= m_history.size())
      break;
    step = GetRange(m_history[*m_history_position + i], m_last_step.partition);
    if (!step)
      break;
    add(*step);
  }
}

std::optional<std::pair<ReadAhead::Range, u64>> ReadAhead::FindNext()
{
  const std::lock_guard lock(m_pieces_lock);
  u64 distance = 0;
  for (const Range& range : m_plan)
  {
    u64 position = range.start;
    while (position < range.end)
    {
      Piece* const piece = FindPiece({range.partition, position, position + 1});
      if (!piece)
      {
        const u64 end = std::min(range.end, m_source->GetChunkEnd(position, range.partition));
        return std::pair(Range{range.partition, position, end}, distance);
      }
      piece->plan = m_plan_number;
      piece->distance = distance;
      distance += piece->range.end - position;
      position = piece->range.end;
    }
  }
  return std::nullopt;
}

bool ReadAhead::ReadSome()
{
  if (!m_is_history_loaded)
  {
    LoadHistory();
    return true;
  }

  const std::lock_guard lock(m_reading);
  if (m_is_paused.load())
    return false;
  if (!m_has_plan)
    MakePlan();
  const auto next = FindNext();
  if (next && ReadPiece(next->first, next->second, true))
    return true;
  m_plan.clear();
  return false;
}

// --- What's there ---

ReadAhead::Piece* ReadAhead::FindPiece(const Range& range)
{
  const auto piece = std::ranges::find_if(m_pieces, [&](const Piece& other) {
    return other.range.partition == range.partition && other.range.start <= range.start &&
           other.range.end >= range.end;
  });
  return piece == m_pieces.end() ? nullptr : &*piece;
}

void ReadAhead::RemovePiece(size_t index)
{
  const Piece& piece = m_pieces[index];
  if (piece.is_unused_ahead)
    s_unused_kib += static_cast<u32>(piece.range.GetSize() / 1024);
  m_piece_bytes -= piece.range.GetSize();
  m_pieces.erase(m_pieces.begin() + index);
}

void ReadAhead::RemoveAllPieces()
{
  while (!m_pieces.empty())
    RemovePiece(m_pieces.size() - 1);
}

bool ReadAhead::MakeRoom(u64 size, u64 distance)
{
  if (size > MAX_PIECE_BYTES)
    return false;
  const std::lock_guard lock(m_pieces_lock);
  while (m_piece_bytes + size > MAX_PIECE_BYTES || m_pieces.size() >= MAX_PIECES)
  {
    const auto get_distance = [this](const Piece& piece) {
      const bool is_expected = piece.plan != 0 && m_plan_number - piece.plan < PLANS_TO_WAIT;
      return is_expected ? piece.distance : std::numeric_limits<u64>::max();
    };
    const auto last = std::ranges::max_element(m_pieces, {}, get_distance);
    if (get_distance(*last) < distance)
      return false;
    RemovePiece(last - m_pieces.begin());
  }
  return true;
}

bool ReadAhead::ReadPiece(const Range& range, u64 distance, bool is_ahead)
{
  const u64 size = range.GetSize();
  if (!MakeRoom(size, distance))
    return false;
  Buffer data(static_cast<u8*>(std::malloc(size)));
  if (!data || !ReadSource(range, data.get()))
    return false;
  if (is_ahead)
    s_kib_ahead += static_cast<u32>(size / 1024);
  const std::lock_guard lock(m_pieces_lock);
  m_piece_bytes += size;
  m_pieces.push_back({range, std::move(data), m_plan_number, distance, is_ahead});
  return true;
}

bool ReadAhead::ReadSource(const Range& range, u8* data)
{
  const u64 start_time = Common::Timer::NowUs();
  const bool success =
      m_source->Read(range.start, static_cast<u32>(range.GetSize()), data, range.partition);
  s_source_us += static_cast<u32>(Common::Timer::NowUs() - start_time);
  ++s_source_reads;
  return success;
}

bool ReadAhead::CopyPiece(const Range& range, u8* data)
{
  const std::lock_guard lock(m_pieces_lock);
  Piece* const piece = FindPiece(range);
  if (!piece)
    return false;
  std::memcpy(data, piece->data.get() + (range.start - piece->range.start), range.GetSize());
  piece->is_unused_ahead = false;
  if (piece->range.end == range.end)
    piece->plan = 0;
  return true;
}

std::optional<std::vector<u8>> ReadAhead::Get(u64 offset, u32 size,
                                              const DiscIO::Partition& partition)
{
  const Range range{partition, offset, offset + size};
  {
    const std::lock_guard lock(m_pieces_lock);
    if (!FindPiece(range))
      return std::nullopt;
  }
  std::vector<u8> data(size);
  if (!CopyPiece(range, data.data()))
    return std::nullopt;
  return data;
}

// --- What the game reads ---

void ReadAhead::OnRead(u64 offset, u32 size, u32 rest, const DiscIO::Partition& partition)
{
  if (!m_is_history_loaded)
    LoadHistory();
  m_is_paused.store(false);
  ++s_reads;
  if (size == 0)
    return;

  const Range command{partition, offset, offset + size + rest};
  if (command != m_command_rest)
    OnCommand(command);
  m_command_rest = {partition, offset + size, command.end};
  m_has_plan = false;
}

bool ReadAhead::Read(u64 offset, u32 size, u32 rest, const DiscIO::Partition& partition, u8* data)
{
  OnRead(offset, size, rest, partition);
  ++s_missing_reads;
  // It may have been read since the CPU thread looked for it.
  const Range range{partition, offset, offset + size};
  if (CopyPiece(range, data))
    return true;
  // It's faster to read all that the game wants from a chunk at once.
  const u64 end = std::min(range.end + rest, m_source->GetChunkEnd(offset, partition));
  if (end > range.end && ReadPiece({partition, offset, end}, 0, false) && CopyPiece(range, data))
    return true;
  return ReadSource(range, data);
}
}  // namespace DVD
