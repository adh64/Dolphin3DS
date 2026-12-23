// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/GameList.h"

#include <algorithm>
#include <map>
#include <memory>
#include <sstream>
#include <string_view>

#include "Common/FileSearch.h"
#include "Common/FileUtil.h"
#include "Common/StringUtil.h"
#include "DiscIO/Enums.h"
#include "DiscIO/Volume.h"

namespace Dolphin3DS::GameList
{
namespace
{
// Opening a disc image to read its name costs several SD card reads (and, for Wii discs, an AES
// decryption), so names are kept in Cache/GameList.txt, keyed by path and file size.
// One line per game: size, platform, game ID, title, path, separated by tabs.
std::string CachePath()
{
  return File::GetUserPath(D_CACHE_IDX) + "GameList.txt";
}

std::string Sanitize(std::string text)
{
  std::replace(text.begin(), text.end(), '\t', ' ');
  std::replace(text.begin(), text.end(), '\n', ' ');
  std::replace(text.begin(), text.end(), '\r', ' ');
  return text;
}

std::map<std::string, Entry> LoadCache()
{
  std::map<std::string, Entry> cache;
  std::string contents;
  if (!File::ReadFileToString(CachePath(), contents))
    return cache;

  std::istringstream lines(contents);
  std::string line;
  while (std::getline(lines, line))
  {
    const std::vector<std::string> fields = SplitString(line, '\t');
    if (fields.size() != 5)
      continue;
    Entry entry;
    if (!TryParse(fields[0], &entry.size))
      continue;
    entry.platform = fields[1];
    entry.game_id = fields[2];
    entry.title = fields[3];
    entry.path = fields[4];
    cache.emplace(entry.path, std::move(entry));
  }
  return cache;
}

void SaveCache(const std::vector<Entry>& entries)
{
  std::string contents;
  for (const Entry& entry : entries)
  {
    contents += std::to_string(entry.size) + '\t' + Sanitize(entry.platform) + '\t' +
                Sanitize(entry.game_id) + '\t' + Sanitize(entry.title) + '\t' +
                Sanitize(entry.path) + '\n';
  }
  File::CreateFullPath(CachePath());
  File::WriteStringToFile(CachePath(), contents);
}
}  // namespace

std::vector<Entry> Scan(const std::string& directory)
{
  const std::map<std::string, Entry> cache = LoadCache();
  bool cache_changed = false;

  static constexpr std::string_view extensions[] = {".iso", ".gcm", ".ciso", ".gcz", ".rvz",
                                                    ".wia", ".tgc", ".dol",  ".elf", ".wbfs"};
  std::vector<Entry> entries;
  for (const std::string& path : Common::DoFileSearch(directory, extensions, true))
  {
    const u64 size = File::GetSize(path);
    if (const auto cached = cache.find(path);
        cached != cache.end() && cached->second.size == size && cached->second.platform != "?")
    {
      entries.push_back(cached->second);
      continue;
    }
    cache_changed = true;

    Entry entry;
    entry.path = path;
    entry.size = size;

    std::string name, extension;
    SplitPath(path, nullptr, &name, &extension);
    Common::ToLower(&extension);
    entry.title = name;

    if (extension == ".dol" || extension == ".elf")
    {
      entry.platform = "DOL";
    }
    else if (std::unique_ptr<DiscIO::Volume> volume = DiscIO::CreateVolume(path))
    {
      entry.game_id = volume->GetGameID();
      const std::string internal_name = volume->GetInternalName();
      if (!internal_name.empty())
        entry.title = internal_name;
      entry.platform = volume->GetVolumeType() == DiscIO::Platform::GameCubeDisc ? "GC" : "Wii";
    }
    else
    {
      entry.platform = "?";
    }
    entries.push_back(std::move(entry));
  }

  std::sort(entries.begin(), entries.end(),
            [](const Entry& a, const Entry& b) { return a.title < b.title; });
  if (cache_changed || entries.size() != cache.size())
    SaveCache(entries);
  return entries;
}
}  // namespace Dolphin3DS::GameList
