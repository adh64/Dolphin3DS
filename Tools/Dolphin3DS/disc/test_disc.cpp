// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Lets made-up games read made-up discs through the code that reads ahead. Whatever it guesses,
// games have to get what's on the disc, and the disc may only be used when that's allowed.
//
//   disc cases SEED COUNT     COUNT games, each played several times in a row
//   disc threads SEED COUNT   the same, through DVDThread
//   disc time SEED COUNT      how long games wait for a made-up SD card, with and without reading
//                             ahead
//
// With SHOW=1, it prints more about each game.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <malloc.h>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/Align.h"
#include "Common/FileUtil.h"
#include "Common/MsgHandler.h"
#include "Core/HW/DVD/DVDThread.h"
#include "Core/HW/DVD/ReadAhead.h"
#include "Core/System.h"
#include "DiscIO/Blob.h"
#include "DiscIO/Enums.h"
#include "DiscIO/Filesystem.h"
#include "DiscIO/Volume.h"
#include "disc/console.h"

// The app sets the priorities of threads in there.
extern "C" void Dolphin3DS_OnThreadNamed(const char*)
{
}

namespace
{
using DiscIO::Partition;
using DiscIO::PARTITION_NONE;
using DVD::ReadAhead;
using Random = std::mt19937;

std::atomic<int> s_num_failures = 0;
bool s_shows_more = false;

void Fail(const std::string& text)
{
  if (++s_num_failures <= 20)
    printf("%s\n", text.c_str());
}

bool Chance(Random& random, int percent)
{
  return static_cast<int>(random() % 100) < percent;
}

// ---- Memory ----

// How much the code that reads ahead uses now, and how often it doesn't get what it asks for.
std::atomic<size_t> s_memory = 0;
std::atomic<size_t> s_most_memory = 0;
int s_percent_without_memory = 0;
Random s_memory_random;

extern "C" void* __real_malloc(size_t size);
extern "C" void __real_free(void* data);

extern "C" void* __wrap_malloc(size_t size)
{
  if (s_percent_without_memory != 0 && Chance(s_memory_random, s_percent_without_memory))
    return nullptr;
  void* const data = __real_malloc(size);
  s_memory += malloc_usable_size(data);
  s_most_memory = std::max<size_t>(s_most_memory, s_memory);
  return data;
}

extern "C" void __wrap_free(void* data)
{
  s_memory -= malloc_usable_size(data);
  __real_free(data);
}

// ---- A made-up disc ----

struct File
{
  Partition partition;
  u64 offset;
  u32 size;

  u64 GetEnd() const { return offset + size; }
};

// A read that a game wants.
struct Request
{
  Partition partition;
  u64 offset;
  u32 size;
  // How much of the same command comes after it.
  u32 rest;
};

class Disc
{
public:
  struct Part
  {
    Partition partition;
    u64 size;
    u32 chunk_size;
  };

  Disc(Random& random, u32 num_files)
  {
    // All that a GameCube disc has is in no partition. A Wii disc has two or three partitions.
    const bool is_wii = Chance(random, 70);
    const u32 num_parts = is_wii ? 1 + random() % 3 : 0;
    m_parts.push_back({PARTITION_NONE, 0x40000 + random() % 16 * 0x8000, 0x20000});
    u64 position = 0x50000;
    for (u32 i = 0; i < num_parts; ++i)
      m_parts.push_back({Partition(position += 0x8000 + random() % 4 * 0x8000), 0, 0x1F000});

    // Most files are small. They follow each other, sometimes with something between them.
    for (u32 i = 0; i < num_files; ++i)
    {
      Part& part = m_parts[num_parts == 0 ? 0 : num_parts - (Chance(random, 90) ? 0 : 1)];
      u32 size = 1 + random() % 0x4000;
      if (Chance(random, 30))
        size = 1 + random() % 0x40000;
      if (Chance(random, 5))
        size = 1 + random() % 0x400000;
      if (Chance(random, 30))
        part.size += random() % 0x100 * 32;
      part.size = Common::AlignUp(part.size, Chance(random, 20) ? 0x8000 : 32);
      m_files.push_back({part.partition, part.size, size});
      part.size += size;
    }
    for (Part& part : m_parts)
      part.size = Common::AlignUp(part.size, 0x8000);
    // (Partitions don't overlap. The files of the ones before the last one are few.)
    for (u32 i = 2; i < m_parts.size(); ++i)
    {
      Part& part = m_parts[i];
      const u64 end = m_parts[i - 1].partition.offset + m_parts[i - 1].size + 0x8000;
      const Partition moved(std::max(part.partition.offset, Common::AlignUp(end, 0x8000)));
      for (File& file : m_files)
      {
        if (file.partition == part.partition)
          file.partition = moved;
      }
      part.partition = moved;
    }

    if (Chance(random, 20))
    {
      for (int i = 0; i < 3; ++i)
      {
        const Part& part = m_parts[random() % m_parts.size()];
        if (part.size != 0)
          m_bad_places.emplace_back(part.partition, random() % part.size);
      }
    }
  }

  bool IsWii() const { return m_parts.size() > 1; }
  const std::vector<File>& GetFiles() const { return m_files; }
  const Part& GetPart(const Partition& partition) const
  {
    return *std::ranges::find(m_parts, partition, &Part::partition);
  }

  // The game's other disc has the same files, but there's something else in them.
  void SetNumber(u8 number) { m_number = number; }

  u8 GetByte(u64 offset, const Partition& partition) const
  {
    const u32 word = static_cast<u32>(offset / 4) + static_cast<u32>(partition.offset);
    return static_cast<u8>((word * 0x9E3779B1) >> (offset % 4 * 7)) + m_number;
  }

  bool CanRead(u64 offset, u32 size, const Partition& partition) const
  {
    const auto part = std::ranges::find(m_parts, partition, &Part::partition);
    if (part == m_parts.end() || offset + size > part->size)
      return false;
    return std::ranges::none_of(m_bad_places, [&](const auto& place) {
      return place.first == partition && place.second >= offset && place.second < offset + size;
    });
  }

  bool Read(u64 offset, u32 size, u8* data, const Partition& partition)
  {
    const User user(this);
    // (Doesn't leave anything that looks right if it fails.)
    const bool can_read = CanRead(offset, size, partition);
    for (u32 i = 0; i < size; ++i)
      data[i] = GetByte(offset + i, partition) ^ (can_read ? 0 : 0x55);
    if (can_read)
      m_time_ms += GetReadTime(offset, offset + size, partition);
    m_last_partition = partition;
    m_last_start = offset;
    m_last_end = offset + size;
    return can_read;
  }

  std::optional<u64> GetFileEnd(u64 offset, const Partition& partition)
  {
    const User user(this);
    for (const File& file : m_files)
    {
      if (file.partition == partition && offset >= file.offset && offset < file.GetEnd())
        return file.GetEnd();
    }
    return std::nullopt;
  }

  u64 GetChunkEnd(u64 offset, const Partition& partition) const
  {
    return Common::AlignUp(offset + 1, partition == PARTITION_NONE ? 0x20000 : 0x1F000);
  }

  // Only one thread at a time may use it.
  class User
  {
  public:
    explicit User(Disc* disc) : m_disc(disc)
    {
      if (m_disc->m_is_in_use.exchange(true))
        Fail("The disc is used by two threads.");
    }
    ~User() { m_disc->m_is_in_use = false; }

  private:
    Disc* m_disc;
  };

  // How long an SD card would have needed for all reads so far.
  double GetTime() const { return m_time_ms; }
  // Whether the last read had something of this.
  bool IsLastRead(const Request& request) const
  {
    return m_last_partition == request.partition && request.offset < m_last_end &&
           request.offset + request.size > m_last_start;
  }

private:
  // Like the reader of Dolphin's compressed images, which keeps the chunk that it read last, and
  // reads as much of a chunk as it needs, in steps.
  double GetReadTime(u64 start, u64 end, const Partition& partition)
  {
    constexpr double REQUEST_MS = 3;
    constexpr double CARD_BYTES_PER_MS = 6000;
    constexpr double UNPACK_BYTES_PER_MS = 25000;
    constexpr double COPY_BYTES_PER_MS = 400000;
    constexpr double RATIO = 0.6;
    constexpr u64 STEP = 0x8000;

    double time = (end - start) / COPY_BYTES_PER_MS;
    while (start < end)
    {
      const u64 chunk_end = GetChunkEnd(start, partition);
      const u64 chunk_size = partition == PARTITION_NONE ? 0x20000 : 0x1F000;
      if (m_chunk != std::pair(partition, chunk_end))
      {
        m_chunk = {partition, chunk_end};
        m_unpacked = 0;
        m_packed = 0;
      }
      const u64 needed = std::min(end, chunk_end) - (chunk_end - chunk_size);
      if (needed > m_unpacked)
      {
        const u64 packed_size = static_cast<u64>(chunk_size * RATIO);
        while (m_packed < needed * RATIO)
        {
          const u64 bytes = needed == chunk_size ? packed_size - m_packed :
                                                   std::min(STEP, packed_size - m_packed);
          time += REQUEST_MS + bytes / CARD_BYTES_PER_MS;
          m_packed += std::max<u64>(bytes, 1);
        }
        time += (needed - m_unpacked) / UNPACK_BYTES_PER_MS;
        m_unpacked = needed;
      }
      start = std::min(end, chunk_end);
    }
    return time;
  }

  std::vector<Part> m_parts;
  std::vector<File> m_files;
  std::vector<std::pair<Partition, u64>> m_bad_places;
  std::atomic<bool> m_is_in_use = false;
  u8 m_number = 0;

  Partition m_last_partition;
  u64 m_last_start = 0;
  u64 m_last_end = 0;
  double m_time_ms = 0;
  std::pair<Partition, u64> m_chunk{PARTITION_NONE, 0};
  u64 m_unpacked = 0;
  u64 m_packed = 0;
};

// The code that reads ahead may only read as much as it's asked for, or at most a chunk.
class Source final : public ReadAhead::Source
{
public:
  explicit Source(Disc& disc) : m_disc(disc) {}
  bool Read(u64 offset, u32 size, u8* data, const Partition& partition) override
  {
    if (size == 0 || offset + size > m_disc.GetChunkEnd(offset, partition))
      Fail("It reads from two chunks at once, or nothing.");
    return m_disc.Read(offset, size, data, partition);
  }
  std::optional<u64> GetFileEnd(u64 offset, const Partition& partition) override
  {
    return m_disc.GetFileEnd(offset, partition);
  }
  u64 GetChunkEnd(u64 offset, const Partition& partition) override
  {
    return m_disc.GetChunkEnd(offset, partition);
  }

private:
  Disc& m_disc;
};

// ---- A made-up game ----

struct Command
{
  Partition partition;
  u64 offset;
  u32 size;
  // How long the game does something else before that.
  double pause_ms;
};
// All commands for one file.
using Task = std::vector<Command>;

Task MakeTask(Random& random, const Disc& disc)
{
  const auto& files = disc.GetFiles();
  const File& file = files[random() % files.size()];
  const u32 size = Common::AlignUp(file.size, 32);
  const double pause = 1.0 + random() % 4000 / 1000.0;
  const auto read = [&](u64 offset, u32 length, double pause_ms) {
    return Command{file.partition, file.offset + offset, length, pause_ms};
  };

  switch (random() % 8)
  {
  case 0:
  case 1:
  case 2:
    // The start, and then everything.
    return {read(0, 32, pause), read(0, size, 0.2)};
  case 3:
    return {read(0, size, pause)};
  case 4:
  case 5:
  {
    // Piece by piece.
    Task task;
    const u32 piece_size = 0x2000 << random() % 4;
    for (u32 offset = 0; offset < size && task.size() < 100; offset += piece_size)
      task.push_back(read(offset, std::min(piece_size, size - offset), task.empty() ? pause : 0.5));
    return task;
  }
  case 6:
  {
    // Here and there in an archive.
    Task task{read(0, std::min<u32>(size, 0x100), pause)};
    for (u32 i = 0; i < 6; ++i)
    {
      const u32 offset = Common::AlignDown(random() % size, 4);
      const u32 length = std::min<u32>(4 + random() % 0x3000 * 4, size - offset);
      task.push_back(read(offset, length, 0.5));
    }
    return task;
  }
  default:
  {
    // Any other place, even if there's nothing.
    const u64 offset = random() % disc.GetPart(file.partition).size / 4 * 4;
    return {{file.partition, offset, 1 + random() % 0x10000, pause}};
  }
  }
}

using Tasks = std::vector<Task>;

Tasks MakeGame(Random& random, const Disc& disc, u32 num_tasks)
{
  Tasks tasks;
  while (tasks.size() < num_tasks)
  {
    // Sometimes the game reads something again.
    if (!tasks.empty() && Chance(random, 10))
      tasks.push_back(tasks[tasks.size() - 1 - random() % std::min<size_t>(tasks.size(), 20)]);
    else
      tasks.push_back(MakeTask(random, disc));
  }
  return tasks;
}

// The next time, it's nearly the same.
Tasks ChangeGame(Random& random, const Disc& disc, Tasks tasks, int percent)
{
  for (size_t i = 0; i + 1 < tasks.size(); ++i)
  {
    if (!Chance(random, percent))
      continue;
    switch (random() % 3)
    {
    case 0:
      std::swap(tasks[i], tasks[i + 1]);
      break;
    case 1:
      tasks.erase(tasks.begin() + i);
      break;
    case 2:
      tasks.insert(tasks.begin() + i, MakeTask(random, disc));
      break;
    }
  }
  return tasks;
}

// Mixes the commands of all tasks with music, which goes on all the time.
std::vector<Command> MakeCommands(Random& random, const Disc& disc, const Tasks& tasks,
                                  bool has_music)
{
  std::vector<Command> commands;
  const File& music = *std::ranges::max_element(disc.GetFiles(), {}, &File::size);
  u64 position = music.offset;
  for (const Task& task : tasks)
  {
    for (const Command& command : task)
    {
      if (has_music && Chance(random, 10))
      {
        const u32 size = static_cast<u32>(std::min<u64>(0x8000, music.GetEnd() - position));
        commands.push_back({music.partition, position, Common::AlignUp(size, 32), 0.5});
        position += 0x8000;
        if (position >= music.GetEnd())
          position = music.offset;
      }
      commands.push_back(command);
    }
  }
  return commands;
}

// ---- Playing it ----

// DVDInterface gives a command to the disc thread in these parts.
std::vector<Request> GetRequests(const Command& command)
{
  const u32 block_size = command.partition == PARTITION_NONE ? 0x8000 : 0x7C00;
  std::vector<Request> requests;
  u64 offset = command.offset;
  u32 length = command.size;
  do
  {
    const u32 size =
        std::min(static_cast<u32>(Common::AlignUp(offset + 1, block_size) - offset), length);
    length -= size;
    requests.push_back({command.partition, offset, size, length});
    offset += size;
  } while (length != 0);
  return requests;
}

void Check(const Disc& disc, const Request& request, bool success, const std::vector<u8>& data)
{
  const std::string place =
      fmt::format("{:x} at {:x}:{:x}", request.size, request.partition.offset, request.offset);
  if (success != disc.CanRead(request.offset, request.size, request.partition))
    return Fail(fmt::format("Reading {}: {}", place, success ? "should fail" : "failed"));
  if (!success)
    return;
  for (u32 i = 0; i < request.size; ++i)
  {
    if (data[i] != disc.GetByte(request.offset + i, request.partition))
      return Fail(fmt::format("Reading {}: wrong at {:x}", place, i));
  }
}

std::string GetHistoryPath()
{
  return fmt::format("/tmp/dolphin3ds-disc-{}/history.bin", getpid());
}

void DamageHistory(Random& random)
{
  std::string contents;
  if (!::File::ReadFileToString(GetHistoryPath(), contents) || contents.empty())
    return;
  switch (random() % 3)
  {
  case 0:
    contents[random() % contents.size()] ^= 1 << random() % 8;
    break;
  case 1:
    contents.resize(random() % contents.size());
    break;
  case 2:
    for (char& c : contents)
      c = static_cast<char>(random());
    break;
  }
  ::File::WriteStringToFile(GetHistoryPath(), contents);
}

struct Counters
{
  Counters operator-(const Counters& before) const
  {
    return {reads - before.reads, missing_reads - before.missing_reads,
            kib_ahead - before.kib_ahead, unused_kib - before.unused_kib};
  }
  std::string Describe() const
  {
    return fmt::format("{} reads, {:.1f}% ready, {} KiB read ahead, {} of them for nothing", reads,
                       100 - missing_reads * 100.0 / std::max(reads, 1U), kib_ahead, unused_kib);
  }

  u32 reads = ReadAhead::s_reads;
  u32 missing_reads = ReadAhead::s_missing_reads;
  u32 kib_ahead = ReadAhead::s_kib_ahead;
  u32 unused_kib = ReadAhead::s_unused_kib;
};

constexpr size_t MEMORY_LIMIT = 0x100000 + 0x4000;

void RunCase(u32 seed)
{
  Random random(seed);
  Disc disc(random, 1 + random() % 400);
  Tasks tasks = MakeGame(random, disc, 1 + random() % 300);
  const bool has_music = Chance(random, 50);
  const int percent_of_changes = Chance(random, 50) ? random() % 20 : 0;
  // How much it can read ahead between two commands.
  const u32 max_steps = Chance(random, 50) ? 1 + random() % 40 : 2;
  s_percent_without_memory = Chance(random, 10) ? 1 + random() % 60 : 0;
  s_memory_random.seed(seed);

  ::File::Delete(GetHistoryPath());
  ReadAhead::SetFile(GetHistoryPath());
  ReadAhead read_ahead;
  for (int session = 0; session < 4; ++session)
  {
    if (Chance(random, 10))
      DamageHistory(random);
    tasks = ChangeGame(random, disc, std::move(tasks), session == 0 ? 0 : percent_of_changes);
    Random music_random(seed);
    const std::vector<Command> commands = MakeCommands(music_random, disc, tasks, has_music);

    const Counters before;
    const auto read_some = [&](u32 num_steps) {
      while (num_steps-- != 0)
      {
        const double time = disc.GetTime();
        const u32 kib = ReadAhead::s_kib_ahead;
        const bool result = read_ahead.ReadSome();
        // (It returns true for having loaded the history as well.)
        if (!result && (disc.GetTime() != time || ReadAhead::s_kib_ahead != kib))
          Fail("It read something, but said that it didn't.");
        if (!result)
          return true;
      }
      return false;
    };

    disc.SetNumber(0);
    read_ahead.SetSource(std::make_unique<Source>(disc), 0);
    if (Chance(random, 80))
      read_some(3);
    for (const Command& command : commands)
    {
      for (const Request& request : GetRequests(command))
      {
        const auto data = read_ahead.Get(request.offset, request.size, request.partition);
        if (Chance(random, 5))
          read_some(random() % 3);
        if (data)
        {
          read_ahead.OnRead(request.offset, request.size, request.rest, request.partition);
          Check(disc, request, true, *data);
          continue;
        }
        std::vector<u8> buffer(request.size);
        const bool success = read_ahead.Read(request.offset, request.size, request.rest,
                                             request.partition, buffer.data());
        Check(disc, request, success, buffer);
      }
      if (max_steps > 2 && !read_some(200))
        Fail("It never stops to read ahead.");
      else
        read_some(random() % max_steps);
      if (s_memory > MEMORY_LIMIT)
        Fail(fmt::format("It uses {} bytes.", s_memory.load()));
      if (Chance(random, 1))
      {
        read_ahead.Pause();
        const Disc::User user(&disc);
        read_some(3);
      }
      if (random() % 1000 == 0)
      {
        const u8 number = random() % 2;
        read_ahead.Pause();
        disc.SetNumber(number);
        read_ahead.SetSource(std::make_unique<Source>(disc), number);
      }
    }

    read_ahead.SaveHistory();
    read_ahead.Pause();
    read_ahead.SetSource(nullptr, 0);
    if (s_memory != 0)
      Fail(fmt::format("{} bytes stay in use.", s_memory.load()));
    if (s_shows_more)
      printf("%u, session %d: %s\n", seed, session, (Counters() - before).Describe().c_str());
  }
}

// ---- With threads ----

struct DiscFile final : DiscIO::FileInfo
{
  DiscFile(const File& file, u64 end) : offset(file.offset), size(static_cast<u32>(end - offset)) {}
  std::unique_ptr<FileInfo> clone() const override { return std::make_unique<DiscFile>(*this); }
  const_iterator begin() const override { return {}; }
  const_iterator end() const override { return {}; }
  u64 GetOffset() const override { return offset; }
  u32 GetSize() const override { return size; }
  bool IsRoot() const override { return false; }
  bool IsDirectory() const override { return false; }
  u32 GetTotalChildren() const override { return 0; }
  std::string GetName() const override { return {}; }
  bool NameCaseInsensitiveEquals(std::string_view) const override { return false; }
  std::string GetPath() const override { return {}; }
  uintptr_t GetAddress() const override { return offset; }
  FileInfo& operator++() override { return *this; }

  u64 offset;
  u32 size;
};

// The disc as DVDThread gets it.
class Volume final : public DiscIO::Volume
{
public:
  Volume(Disc& disc, u8 number) : m_disc(disc), m_number(number)
  {
    for (const File& file : disc.GetFiles())
      m_file_systems.try_emplace(file.partition, disc, file.partition);
  }

  bool Read(u64 offset, u64 length, u8* buffer, const Partition& partition) const override
  {
    if (offset + length > m_disc.GetChunkEnd(offset, partition))
      Fail("DVDThread reads from two chunks at once.");
    return m_disc.Read(offset, static_cast<u32>(length), buffer, partition);
  }
  bool HasWiiHashes() const override { return m_disc.IsWii(); }
  const DiscIO::FileSystem* GetFileSystem(const Partition& partition) const override
  {
    const auto file_system = m_file_systems.find(partition);
    return file_system == m_file_systems.end() ? nullptr : &file_system->second;
  }
  std::optional<u8> GetDiscNumber(const Partition&) const override
  {
    // DVDThread asks when it has made sure that nothing else uses the disc.
    const Disc::User user(&m_disc);
    std::this_thread::sleep_for(std::chrono::microseconds(100));
    m_disc.SetNumber(m_number);
    return m_number;
  }

  std::string GetGameID(const Partition&) const override { return {}; }
  std::string GetGameTDBID(const Partition&) const override { return {}; }
  std::string GetMakerID(const Partition&) const override { return {}; }
  std::optional<u16> GetRevision(const Partition&) const override { return {}; }
  std::string GetInternalName(const Partition&) const override { return {}; }
  std::vector<u32> GetBanner(u32*, u32*) const override { return {}; }
  std::string GetApploaderDate(const Partition&) const override { return {}; }
  DiscIO::Platform GetVolumeType() const override { return DiscIO::Platform::WiiDisc; }
  bool IsDatelDisc() const override { return false; }
  bool IsNKit() const override { return false; }
  DiscIO::Region GetRegion() const override { return DiscIO::Region::PAL; }
  DiscIO::Country GetCountry(const Partition&) const override { return DiscIO::Country::Europe; }
  u32 GetSimulatedMemorySize() const override { return 0; }
  DiscIO::BlobType GetBlobType() const override { return DiscIO::BlobType::RVZ; }
  u64 GetDataSize() const override { return 0; }
  DiscIO::DataSizeType GetDataSizeType() const override { return DiscIO::DataSizeType::Accurate; }
  u64 GetRawSize() const override { return 0; }
  const DiscIO::BlobReader& GetBlobReader() const override { std::abort(); }
  std::array<u8, 20> GetSyncHash() const override { return {}; }

private:
  class FileSystem final : public DiscIO::FileSystem
  {
  public:
    FileSystem(Disc& disc, const Partition& partition) : m_disc(disc), m_partition(partition) {}
    bool IsValid() const override { return true; }
    const DiscIO::FileInfo& GetRoot() const override { std::abort(); }
    std::unique_ptr<DiscIO::FileInfo> FindFileInfo(std::string_view) const override { return {}; }
    std::unique_ptr<DiscIO::FileInfo> FindFileInfo(u64 offset) const override
    {
      const std::optional<u64> end = m_disc.GetFileEnd(offset, m_partition);
      if (!end)
        return nullptr;
      return std::make_unique<DiscFile>(File{m_partition, offset, 0}, *end);
    }

  private:
    Disc& m_disc;
    Partition m_partition;
  };

  Disc& m_disc;
  u8 m_number;
  std::map<Partition, FileSystem> m_file_systems;
};

// Reads through DVDThread, like DVDInterface.
class Drive
{
public:
  explicit Drive(Disc& disc) : m_disc(disc), m_thread(Core::System::GetInstance())
  {
    Console::g_dvd_thread = &m_thread;
    Console::g_on_copy = [this](u32 address, std::span<const u8> data) {
      if (m_copied_to)
        Fail("Something is written twice, or without a reply.");
      m_copied_to = address;
      m_copied_data.assign(data.begin(), data.end());
    };
    Console::g_on_reply = std::bind_front(&Drive::OnReply, this);
  }

  void StartGame()
  {
    m_thread.Start();
    InsertDisc(0);
  }
  void EndGame()
  {
    m_thread.Stop();
    Console::ForgetEvents();
    m_reads.clear();
    if (s_memory != 0)
      Fail(fmt::format("{} bytes stay in use.", s_memory.load()));
  }

  void InsertDisc(u8 number)
  {
    m_thread.SetDisc(std::make_unique<Volume>(m_disc, number));
    if (!m_thread.m_result_map.empty() || !m_thread.m_result_queue.Empty())
      Fail("There's data left that nobody asked for.");
  }

  // There can be one command and one read for music at a time.
  void StartCommand(const Command& command)
  {
    s64 ticks = 1000;
    for (const Request& request : GetRequests(command))
    {
      const DVD::ReplyType reply_type =
          request.rest == 0 ? DVD::ReplyType::Interrupt : DVD::ReplyType::NoReply;
      const u32 address = m_next_address += 0x8000;
      ticks += request.size;
      m_reads.push_back({request, address, reply_type});
      m_thread.StartReadToEmulatedRAM(address, request.offset, request.size, request.rest,
                                      request.partition, reply_type, ticks);
    }
  }

  void StartMusic(const Partition& partition, u64 offset, u32 size)
  {
    const u64 end = std::min(offset + size, m_disc.GetChunkEnd(offset, partition));
    const Request request{partition, offset, static_cast<u32>(end - offset), 0};
    m_reads.push_back({request, std::nullopt, DVD::ReplyType::DTK});
    m_thread.StartRead(request.offset, request.size, request.partition, DVD::ReplyType::DTK, 5000);
  }
  bool IsReadingMusic() const
  {
    return std::ranges::contains(m_reads, DVD::ReplyType::DTK, &Read::reply_type);
  }

  // Waits until the command is done.
  void Finish(bool also_music)
  {
    while (m_reads.size() > (also_music || !IsReadingMusic() ? 0 : 1))
    {
      m_thread.WaitForLateRead();
      if (!Console::RunNextEvent())
      {
        Fail("A read never ends.");
        return;
      }
    }
  }

private:
  struct Read
  {
    Request request;
    std::optional<u32> address;
    DVD::ReplyType reply_type;
  };

  void OnReply(DVD::ReplyType reply_type, DVD::DIInterruptType interrupt, std::span<const u8> data)
  {
    if (m_reads.empty())
      return Fail("There's a reply to nothing.");
    // (Replies come in the order of the events, and music has its own time.)
    const bool is_music = reply_type == DVD::ReplyType::DTK;
    const auto read = std::ranges::find_if(m_reads, [&](const Read& other) {
      return (other.reply_type == DVD::ReplyType::DTK) == is_music;
    });
    if (read == m_reads.end() || read->reply_type != reply_type)
      return Fail("Replies come in the wrong order.");
    const bool success = interrupt == DVD::DIInterruptType::TCINT;
    if (m_copied_to != (success ? read->address : std::nullopt))
      Fail("Data goes to the wrong place.");
    else if (m_copied_to && !std::ranges::equal(m_copied_data, data))
      Fail("The memory gets something else than the drive.");
    else if (success && data.size() != read->request.size)
      Fail("A read has the wrong size.");
    else
      Check(m_disc, read->request, success, {data.begin(), data.end()});
    m_copied_to.reset();
    m_reads.erase(read);
  }

  Disc& m_disc;
  DVD::DVDThread m_thread;
  std::deque<Read> m_reads;
  u32 m_next_address = 0;
  std::optional<u32> m_copied_to;
  std::vector<u8> m_copied_data;
};

void RunThreads(u32 seed)
{
  Random random(seed);
  Disc disc(random, 1 + random() % 200);
  const Tasks tasks = MakeGame(random, disc, 1 + random() % 100);
  const bool has_music = !disc.IsWii() && Chance(random, 50);
  s_percent_without_memory = Chance(random, 10) ? 1 + random() % 60 : 0;
  ::File::Delete(GetHistoryPath());
  ReadAhead::SetFile(GetHistoryPath());
  Drive drive(disc);
  for (int session = 0; session < 3; ++session)
  {
    drive.StartGame();
    Random music_random(seed);
    for (const Command& command : MakeCommands(music_random, disc, tasks, true))
    {
      drive.Finish(false);
      if (Chance(random, 20))
        std::this_thread::sleep_for(std::chrono::microseconds(random() % 300));
      if (Chance(random, 2))
      {
        drive.Finish(true);
        drive.InsertDisc(random() % 2);
      }
      if (has_music && !drive.IsReadingMusic() && Chance(random, 20))
        drive.StartMusic(command.partition, command.offset, 1 + random() % 0x1000);
      drive.StartCommand(command);
      if (Chance(random, 20))
        std::this_thread::sleep_for(std::chrono::microseconds(random() % 300));
      if (Chance(random, 3))
        ReadAhead::FreeMemory();
    }
    // (A game can also end while it reads.)
    if (Chance(random, 50))
      drive.Finish(true);
    drive.EndGame();
  }
}

// ---- The time that games wait ----

// Returns how long the game waits, in milliseconds.
double Play(Disc& disc, const std::vector<Command>& commands, ReadAhead* read_ahead)
{
  // When the game does something, and until when the disc thread is busy.
  double game_time = 0;
  double disc_time = 0;
  double waiting_time = 0;
  const auto run_disc_thread = [&](auto&& function) {
    disc_time = std::max(disc_time, game_time) - disc.GetTime();
    const bool result = function();
    disc_time += disc.GetTime();
    return result;
  };

  std::vector<u8> buffer(0x8000);
  for (const Command& command : commands)
  {
    const double time = game_time + command.pause_ms;
    while (read_ahead && disc_time < time)
    {
      if (!run_disc_thread([&] { return read_ahead->ReadSome(); }))
        break;
    }
    game_time = time;

    double end_time = game_time;
    for (const Request& request : GetRequests(command))
    {
      // (What the disc thread is still reading isn't there yet.)
      if (read_ahead && (disc_time <= game_time || !disc.IsLastRead(request)) &&
          read_ahead->Get(request.offset, request.size, request.partition))
      {
        read_ahead->OnRead(request.offset, request.size, request.rest, request.partition);
        continue;
      }
      run_disc_thread([&] {
        if (!read_ahead)
          return disc.Read(request.offset, request.size, buffer.data(), request.partition);
        return read_ahead->Read(request.offset, request.size, request.rest, request.partition,
                                buffer.data());
      });
      end_time = disc_time;
    }
    waiting_time += end_time - game_time;
    game_time = end_time;
  }
  return waiting_time;
}

void MeasureTime(u32 seed, u32 count)
{
  std::array<double, 4> sums{};
  double all_pauses = 0;
  for (u32 i = 0; i < count; ++i)
  {
    Random random(seed + i);
    Disc disc(random, 1000);
    Tasks tasks = MakeGame(random, disc, 400);
    ::File::Delete(GetHistoryPath());
    ReadAhead::SetFile(GetHistoryPath());

    std::array<double, 4> times{};
    for (size_t session = 0; session < times.size(); ++session)
    {
      if (session == 3)
        tasks = ChangeGame(random, disc, std::move(tasks), 10);
      Random music_random(seed);
      const std::vector<Command> commands = MakeCommands(music_random, disc, tasks, true);
      const Counters before;
      if (session == 0)
      {
        for (const Command& command : commands)
          all_pauses += command.pause_ms;
        times[session] = Play(disc, commands, nullptr);
        continue;
      }
      ReadAhead read_ahead;
      read_ahead.SetSource(std::make_unique<Source>(disc), 0);
      times[session] = Play(disc, commands, &read_ahead);
      read_ahead.SaveHistory();
      if (s_shows_more)
      {
        printf("%u, session %zu: %.0f instead of %.0f ms, %s\n", seed + i, session, times[session],
               times[0], (Counters() - before).Describe().c_str());
      }
    }
    for (size_t session = 0; session < times.size(); ++session)
      sums[session] += times[session];
  }
  printf("%.0f ms of waiting, %.0f ms of pauses\n", sums[0] / count, all_pauses / count);
  printf("Waiting for the SD card, compared to before: first session %.1f%%, second one %.1f%%, "
         "with changes %.1f%%\n",
         sums[1] / sums[0] * 100, sums[2] / sums[0] * 100, sums[3] / sums[0] * 100);
}
}  // namespace

int main(int argc, char** argv)
{
  if (argc != 4)
  {
    fprintf(stderr, "Usage: %s cases|threads|time SEED COUNT\n", argv[0]);
    return 2;
  }
  s_shows_more = getenv("SHOW") != nullptr;
  // (DVDThread says it when something can't be read.)
  Common::RegisterMsgAlertHandler(
      [](const char*, const char*, bool, Common::MsgType) { return true; });
  const std::string mode = argv[1];
  const u32 seed = strtoul(argv[2], nullptr, 0);
  const u32 count = strtoul(argv[3], nullptr, 0);

  if (mode == "time")
  {
    MeasureTime(seed, count);
  }
  else
  {
    const Counters before;
    for (u32 i = 0; i < count; ++i)
    {
      const int failures = s_num_failures;
      if (mode == "threads")
        RunThreads(seed + i);
      else
        RunCase(seed + i);
      if (s_num_failures != failures)
        printf("^ seed %u\n", seed + i);
    }
    if ((Counters() - before).kib_ahead == 0)
      Fail("Nothing was read ahead.");
    printf("%s: %u games, %s, at most %zu KiB in memory, %d failures\n", mode.c_str(), count,
           (Counters() - before).Describe().c_str(), s_most_memory / 1024, s_num_failures.load());
  }
  ::File::DeleteDirRecursively(fmt::format("/tmp/dolphin3ds-disc-{}", getpid()));
  return s_num_failures == 0 ? 0 : 1;
}
