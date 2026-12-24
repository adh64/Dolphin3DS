// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/Storage.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

#include <dirent.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <unistd.h>

#include <3ds.h>
#include <fmt/format.h>

#include "Common/CommonPaths.h"
#include "Dolphin3DS/Settings.h"

namespace Dolphin3DS::Storage
{
namespace
{
// libctru's romfs device rejects paths with an empty component ("romfs:/Sys//GC/..."), which
// a few Dolphin call sites produce and which the SD card accepts. A copy of its devoptab
// collapses repeated slashes before passing paths on.
devoptab_t s_romfs_devoptab;
const devoptab_t* s_original_romfs = nullptr;

class CleanPath
{
public:
  explicit CleanPath(const char* path)
  {
    size_t length = 0;
    for (const char* p = path; *p && length + 1 < sizeof(m_buffer); ++p)
    {
      if (*p == '/' && length > 0 && m_buffer[length - 1] == '/')
        continue;
      m_buffer[length++] = *p;
    }
    m_buffer[length] = '\0';
  }
  const char* c_str() const { return m_buffer; }

private:
  char m_buffer[PATH_MAX + 1];
};

int RomfsOpen(struct _reent* r, void* file, const char* path, int flags, int mode)
{
  return s_original_romfs->open_r(r, file, CleanPath(path).c_str(), flags, mode);
}

int RomfsStat(struct _reent* r, const char* path, struct stat* st)
{
  return s_original_romfs->stat_r(r, CleanPath(path).c_str(), st);
}

DIR_ITER* RomfsDirOpen(struct _reent* r, DIR_ITER* state, const char* path)
{
  return s_original_romfs->diropen_r(r, state, CleanPath(path).c_str());
}

void InstallPathCleaner()
{
  // Without a ':' newlib looks up the default device (sdmc), hence "romfs:".
  s_original_romfs = GetDeviceOpTab("romfs:");
  if (!s_original_romfs || !s_original_romfs->name ||
      std::strcmp(s_original_romfs->name, "romfs") != 0 || !s_original_romfs->open_r ||
      !s_original_romfs->stat_r || !s_original_romfs->diropen_r)
  {
    s_original_romfs = nullptr;
    return;
  }
  s_romfs_devoptab = *s_original_romfs;
  s_romfs_devoptab.open_r = RomfsOpen;
  s_romfs_devoptab.stat_r = RomfsStat;
  s_romfs_devoptab.diropen_r = RomfsDirOpen;
  if (s_original_romfs->lstat_r)
    s_romfs_devoptab.lstat_r = RomfsStat;
  // AddDevice replaces the device that has the same name; file handles keep working because
  // read/seek/close are unchanged and deviceData is shared.
  AddDevice(&s_romfs_devoptab);
}

bool IsDirectory(const std::string& path)
{
  struct stat st;
  return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool Exists(const std::string& path)
{
  struct stat st;
  return stat(path.c_str(), &st) == 0;
}

std::string ReadSmallFile(const std::string& path, size_t max_size = 512)
{
  std::string contents;
  if (FILE* file = std::fopen(path.c_str(), "rb"))
  {
    contents.resize(max_size);
    contents.resize(std::fread(contents.data(), 1, max_size, file));
    std::fclose(file);
  }
  return contents;
}

void MakeDirectories(const std::string& path)
{
  // mkdir -p, skipping the device prefix ("sdmc:/").
  for (size_t pos = path.find('/', path.find(':') + 2); pos != std::string::npos;
       pos = path.find('/', pos + 1))
  {
    mkdir(path.substr(0, pos).c_str(), 0777);
  }
  mkdir(path.c_str(), 0777);
}

// Deletes `path` and everything in it. Returns the number of files deleted.
size_t DeleteTree(const std::string& path)
{
  size_t deleted = 0;
  if (DIR* dir = opendir(path.c_str()))
  {
    while (dirent* entry = readdir(dir))
    {
      if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0)
        continue;
      const std::string child = path + "/" + entry->d_name;
      if (IsDirectory(child))
        deleted += DeleteTree(child);
      else if (unlink(child.c_str()) == 0)
        ++deleted;
    }
    closedir(dir);
  }
  rmdir(path.c_str());
  return deleted;
}

// Deletes the folders under `path` (and `path` itself) that hold no files. An empty .log file
// counts as nothing, as Dolphin leaves an empty Logs/dolphin.log behind. Returns true if `path`
// is gone.
bool DeleteIfEmpty(const std::string& path)
{
  bool empty = true;
  if (DIR* dir = opendir(path.c_str()))
  {
    while (dirent* entry = readdir(dir))
    {
      if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0)
        continue;
      const std::string child = path + "/" + entry->d_name;
      struct stat st;
      if (stat(child.c_str(), &st) != 0)
        empty = false;
      else if (S_ISDIR(st.st_mode))
        empty = DeleteIfEmpty(child) && empty;
      else if (st.st_size != 0 || !child.ends_with(".log") || unlink(child.c_str()) != 0)
        empty = false;
    }
    closedir(dir);
  }
  return empty && rmdir(path.c_str()) == 0;
}

// Moves a folder of the old layout to its new place, unless the new place is already in use.
void MoveFolder(const std::string& from, const std::string& to,
                const std::function<void(const std::string&)>& status)
{
  if (!IsDirectory(from))
    return;
  if (Exists(to))
  {
    // Both exist: keep the new one and leave the old one for the user to sort out, unless it's
    // only empty folders.
    DeleteIfEmpty(from);
    return;
  }
  const size_t parent_end = to.rfind('/');
  if (parent_end != std::string::npos)
    MakeDirectories(to.substr(0, parent_end));
  // libctru's sdmc rename falls back to FSUSER_RenameDirectory for folders, which moves the
  // whole tree in one step.
  if (std::rename(from.c_str(), to.c_str()) != 0)
    status(fmt::format("The folder {} couldn't be moved.", GetVisiblePath(from)));
}

constexpr std::string_view OLD_GAMES_README =
    "Put your GameCube and Wii disc images here (.iso .gcm .ciso .gcz .rvz .wia .wbfs .tgc .dol "
    ".elf).";
}  // namespace

std::string_view GetVisiblePath(std::string_view path)
{
  constexpr std::string_view SD_CARD = "sdmc:/";
  if (path.starts_with(SD_CARD))
    path.remove_prefix(SD_CARD.size());
  return path;
}

bool MountBundledFiles()
{
  if (R_FAILED(romfsInit()))
    return false;
  InstallPathCleaner();
  return true;
}

void UnmountBundledFiles()
{
  romfsExit();
  s_original_romfs = nullptr;
}

void MigrateOldLayout(const std::function<void(const std::string&)>& status)
{
  const std::string root = DOLPHIN_3DS_ROOT_DIR;
  const std::string old_sys = root + "/Sys";
  const std::string old_user = root + "/User";

  // Sys/ on the SD card is only needed if the app carries no Sys of its own.
  if (Settings::SysIsBundled() && IsDirectory(old_sys))
  {
    // Written by the first-boot unpacker of earlier CIAs, which also unpacked these two files.
    const bool unpacked_by_cia = Exists(old_sys + "/.dolphin3ds-version");
    status("Removing the folder Sys. It's inside of the app now.");
    DeleteTree(old_sys);

    if (unpacked_by_cia)
    {
      const std::string readme = root + "/Games/README.txt";
      if (ReadSmallFile(readme).starts_with(OLD_GAMES_README))
        unlink(readme.c_str());
    }
  }

  // Dolphin3DS ships only as a CIA now; a .3dsx here is an old build.
  unlink((root + "/Dolphin3DS.3dsx").c_str());

  if (!IsDirectory(old_user))
    return;

  status("Moving your data out of the folder User.");
  const std::pair<const char*, std::string> moves[] = {
      {CONFIG_DIR, Settings::ConfigDir()},
      {GAMESETTINGS_DIR, Settings::ConfigDir() + GAMESETTINGS_DIR},
      {GC_USER_DIR, Settings::SavesDir() + GC_USER_DIR},
      {WII_USER_DIR, Settings::SavesDir() + WII_USER_DIR},
      {STATESAVES_DIR, Settings::SavesDir() + "States"},
      {TRI_USER_DIR, Settings::SavesDir() + TRI_USER_DIR},
      {CACHE_DIR, Settings::CacheDir()},
      {LOAD_DIR, Settings::LoadDir()},
  };
  for (const auto& [name, to] : moves)
  {
    std::string target = to;
    while (target.ends_with('/'))
      target.pop_back();
    MoveFolder(old_user + "/" + name, target, status);
  }

  // What's left is normally empty Dump/, Logs/, ... folders.
  if (!DeleteIfEmpty(old_user))
  {
    status(fmt::format("There are still some files in {}, which Dolphin3DS no longer uses.",
                       GetVisiblePath(old_user)));
  }
}

void RemoveUnusedFolders()
{
  struct Unused
  {
    std::string_view parent;
    std::vector<std::string_view> folders;
  };
  const Unused unused_folders[] = {
      {"", {GBA_USER_DIR, LOAD_DIR, RESOURCEPACK_DIR}},
      {CONFIG_DIR, {GAMESETTINGS_DIR, GRAPHICSMOD_CONFIG_DIR}},
      {"Saves", {GC_USER_DIR, "States", TRI_USER_DIR, WFSROOT_DIR}},
      {CACHE_DIR,
       {DUMP_DIR, MAPS_DIR, SCREENSHOTS_DIR, BACKUP_DIR, ASSEMBLY_DIR, PIPES_DIR, THEMES_DIR,
        STYLES_DIR, SHADERCACHE_DIR, COVERCACHE_DIR, REDUMPCACHE_DIR}},
  };
  for (const Unused& unused : unused_folders)
  {
    std::string parent = DOLPHIN_3DS_ROOT_DIR;
    if (!unused.parent.empty())
      parent.append("/").append(unused.parent);
    std::vector<std::string> found;
    if (DIR* const dir = opendir(parent.c_str()))
    {
      while (const dirent* const entry = readdir(dir))
      {
        const std::string_view name(entry->d_name);
        if (std::ranges::find(unused.folders, name) != unused.folders.end())
          found.push_back(parent + '/' + entry->d_name);
      }
      closedir(dir);
    }
    for (const std::string& path : found)
      DeleteIfEmpty(path);
  }
}
}  // namespace Dolphin3DS::Storage
