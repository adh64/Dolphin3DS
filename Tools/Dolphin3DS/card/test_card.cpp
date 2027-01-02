// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Tests the part of the bare metal version between FatFs and the SD card (Disk.c and FreeSpace.c in
// Source/Firm/arm9) with a made-up card.
//
//   card random SEED COUNT   files and folders come, change and go; then another mount has to find
//                            exactly the same ones, and the card's tables have to be right
//   card time                what the first new file and folder cost on a large, well filled card

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <vector>

extern "C" {
#include "ff.h"

#include "diskio.h"

#include "Card.h"
}

namespace
{
constexpr uint32_t BLOCK_SECTORS = 64;
using Block = std::array<uint8_t, BLOCK_SECTORS * SECTOR_SIZE>;

struct FakeCard
{
  uint32_t sectors = 0;
  std::map<uint32_t, std::unique_ptr<Block>> blocks;
  // For parts that nobody has written.
  uint32_t full_fat_start = 0;
  uint32_t full_fat_end = 0;
  uint64_t commands = 0;
  uint64_t moved_sectors = 0;
  int failures_in = -1;

  uint8_t* Find(uint32_t sector, bool create)
  {
    const auto it = blocks.find(sector / BLOCK_SECTORS);
    if (it != blocks.end())
      return &(*it->second)[sector % BLOCK_SECTORS * SECTOR_SIZE];
    if (!create)
      return nullptr;
    auto block = std::make_unique<Block>();
    for (uint32_t i = 0; i < BLOCK_SECTORS; ++i)
      Fill(&(*block)[i * SECTOR_SIZE], sector - sector % BLOCK_SECTORS + i);
    return &(*blocks.emplace(sector / BLOCK_SECTORS, std::move(block))
                  .first->second)[sector % BLOCK_SECTORS * SECTOR_SIZE];
  }

  void Fill(uint8_t* data, uint32_t sector) const
  {
    std::memset(data, 0, SECTOR_SIZE);
    if (sector < full_fat_start || sector >= full_fat_end)
      return;
    for (uint32_t i = 0; i < SECTOR_SIZE; i += 4)
      std::memcpy(data + i, "\xFF\xFF\xFF\x0F", 4);
  }

  // From Cemu3DS's log of a real card: about half a millisecond for a command, and 15 MB/s.
  double GetMilliseconds() const { return commands * 0.5 + moved_sectors * 0.033; }
  void ResetTime() { commands = moved_sectors = 0; }

  bool Start(uint32_t sector, uint32_t count)
  {
    if (count == 0 || sector + count > sectors)
    {
      std::printf("A transfer of %u sectors at %u, beyond the end\n", count, sector);
      std::exit(1);
    }
    ++commands;
    moved_sectors += count;
    return failures_in < 0 || failures_in-- != 0;
  }
};

FakeCard s_card;

[[noreturn]] void Fail(const std::string& text)
{
  std::printf("FAILED: %s\n", text.c_str());
  std::exit(1);
}

void Check(FRESULT result, const std::string& what)
{
  if (result != FR_OK)
    Fail(what + ": " + std::to_string(result));
}

void Put16(uint8_t* to, uint32_t value)
{
  to[0] = value;
  to[1] = value >> 8;
}

void Put32(uint8_t* to, uint32_t value)
{
  Put16(to, value);
  Put16(to + 2, value >> 16);
}

// An empty FAT32 card without any hints about free space.
uint32_t Format(uint32_t sectors, uint32_t cluster_sectors, double filled)
{
  s_card = {};
  s_card.sectors = sectors;
  constexpr uint32_t RESERVED = 32;
  const uint32_t clusters = sectors / cluster_sectors;
  const uint32_t fat_sectors = (clusters + 2 + 127) / 128;
  const uint32_t first_fat_sectors = static_cast<uint32_t>(fat_sectors * filled);
  s_card.full_fat_start = RESERVED;
  s_card.full_fat_end = RESERVED + first_fat_sectors;

  uint8_t* const boot = s_card.Find(0, true);
  std::memcpy(boot, "\xEB\x58\x90MSDOS5.0", 11);
  Put16(boot + 11, SECTOR_SIZE);
  boot[13] = cluster_sectors;
  Put16(boot + 14, RESERVED);
  boot[16] = 2;
  boot[21] = 0xF8;
  Put32(boot + 32, sectors);
  Put32(boot + 36, fat_sectors);
  Put32(boot + 44, 2);
  Put16(boot + 48, 1);
  boot[66] = 0x29;
  std::memcpy(boot + 82, "FAT32   ", 8);
  Put16(boot + 510, 0xAA55);
  for (const uint32_t fat : {RESERVED, RESERVED + fat_sectors})
  {
    uint8_t* const table = s_card.Find(fat, true);
    Put32(table, 0x0FFFFFF8);
    Put32(table + 4, 0x0FFFFFFF);
    Put32(table + 8, 0x0FFFFFFF);
  }
  return clusters;
}

// FatFs wants UTF-16 in its own type. (The result stays until the next call but one.)
const TCHAR* ToPath(const std::string& path)
{
  static std::array<std::vector<TCHAR>, 2> s_paths;
  std::swap(s_paths[0], s_paths[1]);
  s_paths[0].assign(path.begin(), path.end());
  s_paths[0].push_back(0);
  return s_paths[0].data();
}

class Files
{
public:
  explicit Files(uint32_t seed) : m_random(seed) { Mount(); }

  void Mount()
  {
    f_unmount(ToPath(""));
    Check(f_mount(&m_file_system, ToPath(""), 1), "Mounting");
    StartLookingForSpace(&m_file_system);
  }

  void Step()
  {
    // Sometimes there's time between two requests.
    for (uint32_t i = m_random() % 4; i != 0; --i)
      LookForSpace();
    switch (m_random() % 12)
    {
    case 0:
      MakeFolder();
      break;
    case 1:
    case 2:
      Delete();
      break;
    case 3:
      Rename();
      break;
    case 4:
      Cut();
      break;
    case 5:
    case 6:
      Compare(PickFile());
      break;
    default:
      Write();
      break;
    }
  }

  void CompareAll()
  {
    uint32_t count = 0;
    CountEntries("", &count);
    if (count != m_files.size() + m_folders.size() - 1)
      Fail("Another number of files: " + std::to_string(count));
    for (const auto& [path, contents] : m_files)
      Compare(path);
    // Free space has to be what the files leave. (FatFs counts it from scratch.)
    m_file_system.free_clst = 0xFFFFFFFF;
    DWORD free = 0;
    FATFS* file_system;
    Check(f_getfree(ToPath(""), &free, &file_system), "Counting the free space");
    uint32_t used = static_cast<uint32_t>(m_folders.size());
    const uint32_t cluster_size = m_file_system.csize * SECTOR_SIZE;
    for (const auto& [path, contents] : m_files)
      used += (contents.size() + cluster_size - 1) / cluster_size;
    // (Folders with many entries have more than one.)
    const uint32_t really_used = m_file_system.n_fatent - 2 - free;
    if (really_used < used || really_used > used + m_folders.size() * 8)
      Fail("Clusters: " + std::to_string(really_used) + " instead of " + std::to_string(used));
  }

private:
  std::string PickFolder() { return m_folders[m_random() % m_folders.size()]; }

  std::string PickFile()
  {
    if (m_files.empty())
      return {};
    return std::next(m_files.begin(), m_random() % m_files.size())->first;
  }

  std::string MakeName()
  {
    return PickFolder() + "/a file with number " + std::to_string(m_random() % 100000) + ".bin";
  }

  void MakeFolder()
  {
    if (m_folders.size() == 12)
      return;
    const std::string path = PickFolder() + "/folder " + std::to_string(m_random() % 100000);
    if (std::count(m_folders.begin(), m_folders.end(), path) != 0)
      return;
    Check(f_mkdir(ToPath(path)), "Making " + path);
    m_folders.push_back(path);
  }

  void Delete()
  {
    const std::string path = PickFile();
    if (path.empty())
      return;
    Check(f_unlink(ToPath(path)), "Deleting " + path);
    m_files.erase(path);
  }

  void Rename()
  {
    const std::string from = PickFile();
    const std::string to = MakeName();
    if (from.empty() || m_files.contains(to))
      return;
    Check(f_rename(ToPath(from), ToPath(to)), "Renaming " + from);
    m_files[to] = std::move(m_files[from]);
    m_files.erase(from);
  }

  void Write()
  {
    const bool is_new = m_files.size() < 40 && m_random() % 2 == 0;
    const std::string path = is_new ? MakeName() : PickFile();
    if (path.empty())
      return;
    std::vector<uint8_t>& contents = m_files[path];
    FIL file;
    Check(f_open(&file, ToPath(path), FA_WRITE | FA_OPEN_ALWAYS), "Opening " + path);
    for (uint32_t i = 1 + m_random() % 3; i != 0; --i)
    {
      const uint32_t offset = m_random() % (contents.size() + 1);
      const uint32_t size = 1 + m_random() % (m_random() % 2 == 0 ? 200 : 100000);
      std::vector<uint8_t> data(size + 4);
      for (uint8_t& byte : data)
        byte = m_random();
      // Not all buffers start at a whole word.
      const uint8_t* const source = data.data() + m_random() % 4;
      Check(f_lseek(&file, offset), "Seeking in " + path);
      UINT done = 0;
      Check(f_write(&file, source, size, &done), "Writing " + path);
      if (done != size)
        Fail("The card is full");
      contents.resize(std::max<size_t>(contents.size(), offset + size));
      std::copy_n(source, size, contents.begin() + offset);
      if (m_random() % 4 == 0)
        Check(f_sync(&file), "Flushing " + path);
      LookForSpace();
    }
    Check(f_close(&file), "Closing " + path);
  }

  void Cut()
  {
    const std::string path = PickFile();
    if (path.empty())
      return;
    std::vector<uint8_t>& contents = m_files[path];
    const uint32_t size = m_random() % (contents.size() + 1);
    FIL file;
    Check(f_open(&file, ToPath(path), FA_WRITE), "Opening " + path);
    Check(f_lseek(&file, size), "Seeking in " + path);
    Check(f_truncate(&file), "Cutting " + path);
    Check(f_close(&file), "Closing " + path);
    contents.resize(size);
  }

  void Compare(const std::string& path)
  {
    if (path.empty())
      return;
    const std::vector<uint8_t>& contents = m_files.at(path);
    FIL file;
    Check(f_open(&file, ToPath(path), FA_READ), "Opening " + path);
    if (f_size(&file) != contents.size())
      Fail("Another size: " + path);
    for (size_t offset = 0; offset < contents.size();)
    {
      const uint32_t size = 1 + m_random() % (m_random() % 4 == 0 ? 700 : 70000);
      std::vector<uint8_t> data(size + 4);
      uint8_t* const to = data.data() + m_random() % 4;
      UINT done = 0;
      Check(f_read(&file, to, size, &done), "Reading " + path);
      if (done != std::min<size_t>(size, contents.size() - offset) ||
          !std::equal(to, to + done, contents.begin() + offset))
      {
        Fail("Other contents: " + path);
      }
      offset += done;
    }
    Check(f_close(&file), "Closing " + path);
  }

  void CountEntries(const std::string& path, uint32_t* count)
  {
    DIR folder;
    Check(f_opendir(&folder, ToPath(path + "/")), "Opening the folder " + path);
    FILINFO info;
    while (true)
    {
      Check(f_readdir(&folder, &info), "Reading the folder " + path);
      if (info.fname[0] == 0)
        break;
      ++*count;
      const std::u16string_view name(reinterpret_cast<const char16_t*>(info.fname));
      if ((info.fattrib & AM_DIR) != 0)
        CountEntries(path + "/" + std::string(name.begin(), name.end()), count);
    }
    Check(f_closedir(&folder), "Closing the folder " + path);
  }

  std::mt19937 m_random;
  FATFS m_file_system{};
  std::vector<std::string> m_folders{""};
  std::map<std::string, std::vector<uint8_t>> m_files;
};

void TestRandom(uint32_t seed, int count)
{
  for (int i = 0; i < count; ++i)
  {
    std::mt19937 random(seed + i);
    Format(300000 + random() % 1000, 1 << (random() % 3), random() % 2 == 0 ? 0 : 0.3);
    const bool is_full = s_card.full_fat_end > s_card.full_fat_start;
    Files files(seed + i);
    for (int step = 0; step < 300; ++step)
      files.Step();
    files.Mount();
    if (!is_full)
      files.CompareAll();
  }
  std::printf("%d cards: every file is right\n", count);
}

// Returns how long the first file, its first words and a folder take, in milliseconds.
std::array<double, 2> MeasureFirst(bool looks_ahead)
{
  Format(62'000'000 * 2, 64, 0.6);
  FATFS file_system{};
  Check(f_mount(&file_system, ToPath(""), 1), "Mounting");
  StartLookingForSpace(&file_system);
  s_card.ResetTime();
  while (looks_ahead && LookForSpace())
  {
  }
  if (looks_ahead)
    std::printf("Looking for free space takes %.0f ms\n", s_card.GetMilliseconds());
  s_card.ResetTime();
  FIL file;
  UINT done;
  Check(f_open(&file, ToPath("/first.ini"), FA_WRITE | FA_CREATE_ALWAYS), "Opening");
  Check(f_write(&file, "hello", 5, &done), "Writing");
  Check(f_close(&file), "Closing");
  const double file_time = s_card.GetMilliseconds();
  s_card.ResetTime();
  Check(f_mkdir(ToPath("/folder")), "Making a folder");
  return {file_time, s_card.GetMilliseconds()};
}

void TestTime()
{
  const auto without = MeasureFirst(false);
  const auto with = MeasureFirst(true);
  std::printf("The first file: %.0f ms, looked ahead %.0f ms\n", without[0], with[0]);
  std::printf("A folder: %.0f ms, looked ahead %.0f ms\n", without[1], with[1]);
  if (with[0] > 20 || with[1] > 20 || without[0] > 1500)
    Fail("Too slow");
}
}  // namespace

extern "C" {
bool InitializeCard(void)
{
  return true;
}

bool IsCardWriteProtected(void)
{
  return false;
}

uint32_t GetCardSectors(void)
{
  return s_card.sectors;
}

bool ReadCard(void* buffer, uint32_t sector, uint32_t count)
{
  if (reinterpret_cast<uintptr_t>(buffer) % 4 != 0)
    Fail("A buffer between two words");
  if (!s_card.Start(sector, count))
    return false;
  for (uint32_t i = 0; i < count; ++i)
  {
    uint8_t* const to = static_cast<uint8_t*>(buffer) + i * SECTOR_SIZE;
    if (const uint8_t* const from = s_card.Find(sector + i, false))
      std::memcpy(to, from, SECTOR_SIZE);
    else
      s_card.Fill(to, sector + i);
  }
  return true;
}

bool WriteCard(const void* buffer, uint32_t sector, uint32_t count)
{
  if (reinterpret_cast<uintptr_t>(buffer) % 4 != 0)
    Fail("A buffer between two words");
  if (!s_card.Start(sector, count))
    return false;
  for (uint32_t i = 0; i < count; ++i)
  {
    std::memcpy(s_card.Find(sector + i, true),
                static_cast<const uint8_t*>(buffer) + i * SECTOR_SIZE, SECTOR_SIZE);
  }
  return true;
}

DWORD get_fattime(void)
{
  return 47 << 25 | 1 << 21 | 2 << 16;
}
}

int main(int argc, char** argv)
{
  const std::string mode = argc > 1 ? argv[1] : "";
  if (mode == "random" && argc == 4)
    TestRandom(std::atoi(argv[2]), std::atoi(argv[3]));
  else if (mode == "time")
    TestTime();
  else
    return std::printf("card random SEED COUNT, or card time\n"), 1;
  return 0;
}
