// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/Storage.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <dirent.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fmt/format.h>

#include "Common/CTR/CTRInclude.h"
#include "Common/CommonPaths.h"
#include "Dolphin3DS/CardFolders.h"
#include "Dolphin3DS/Settings.h"

namespace Dolphin3DS::Storage
{
namespace
{
// The SD card's device, a copy of it with the functions below, and what the C library sees.
const devoptab_t* s_original_card = nullptr;
devoptab_t s_card;
devoptab_t s_card_with_folders;
std::atomic<bool> s_was_card_full = false;

struct LastRequest
{
  std::mutex lock;
  const char* action = "";
  std::array<char, 256> path{};
  u64 time = 0;
  bool is_waiting = false;
  const u32* stack = nullptr;
  CardUse card_use;

  std::string Describe() const { return fmt::format("{} {}", action, GetVisiblePath(path.data())); }
};
LastRequest s_last_request;

// Exists while the SD card answers a request. (It's on the stack, so the data of the functions that
// have led to the request comes right after it.)
class Request
{
public:
  // Without a path, it's for the same file as before.
  Request(const char* action, const char* path)
  {
    if (!m_is_main_thread)
      return;
    std::lock_guard lk(s_last_request.lock);
    s_last_request.action = action;
    if (path)
    {
      const size_t length = strnlen(path, s_last_request.path.size() - 1);
      std::copy_n(path, length, s_last_request.path.data());
      s_last_request.path[length] = '\0';
    }
    s_last_request.time = osGetTime();
    s_last_request.is_waiting = true;
    s_last_request.stack = reinterpret_cast<const u32*>(this);
  }
  ~Request()
  {
    if (!m_is_main_thread)
      return;
    std::lock_guard lk(s_last_request.lock);
    s_last_request.is_waiting = false;
    CardUse& card_use = s_last_request.card_use;
    const u64 time = osGetTime() - s_last_request.time;
    ++card_use.num_answers;
    card_use.time_ms += time;
    if (time > card_use.longest_ms)
    {
      card_use.longest_ms = time;
      card_use.longest = s_last_request.Describe();
    }
  }
  Request(const Request&) = delete;
  Request(Request&&) = delete;
  Request& operator=(const Request&) = delete;
  Request& operator=(Request&&) = delete;

private:
  const bool m_is_main_thread = threadGetCurrent() == nullptr;
};

// Has to be called after a request that has failed.
void CheckForFullCard(struct _reent* r)
{
  // libctru only knows this answer in the form that older system versions gave. If it doesn't know
  // an answer, the answer itself is the error number.
  constexpr int NO_SPACE_LEFT = static_cast<int>(0xC86044D2);
  if (r->_errno == NO_SPACE_LEFT)
    r->_errno = ENOSPC;
  if (r->_errno == ENOSPC)
    s_was_card_full = true;
}

const char* FindPath()
{
  return nullptr;
}

// (No other arguments have this type. But the data for write_r has it, too.)
template <typename First, typename... Others>
const char* FindPath(First first, Others... others)
{
  if constexpr (std::is_same_v<First, const char*>)
    return first;
  else
    return FindPath(others...);
}

// Stands for one of the device's functions.
template <auto FUNCTION>
struct Watched;

template <typename Result, typename... Arguments,
          Result (*devoptab_t::*FUNCTION)(struct _reent*, Arguments...)>
struct Watched<FUNCTION>
{
  static inline const char* s_action = "";

  static Result Call(struct _reent* r, Arguments... arguments)
  {
    const Request request(s_action, FindPath(arguments...));
    const Result result = (s_original_card->*FUNCTION)(r, arguments...);
    if constexpr (std::is_integral_v<Result>)
    {
      if (result < 0)
        CheckForFullCard(r);
    }
    return result;
  }
};

template <auto FUNCTION>
void Watch(const char* action)
{
  if (!(s_original_card->*FUNCTION))
    return;
  Watched<FUNCTION>::s_action = action;
  s_card.*FUNCTION = Watched<FUNCTION>::Call;
}

ssize_t WriteToCard(struct _reent* r, void* file, const char* data, size_t length)
{
  const Request request("Writing to", nullptr);
  ssize_t written = s_original_card->write_r(r, file, data, length);
  if (written == 0 && length != 0)
  {
    // The C++ library's file streams would try this again forever.
    r->_errno = ENOSPC;
    written = -1;
  }
  if (written < 0)
    CheckForFullCard(r);
  return written;
}

int ReadFolderOnCard(struct _reent* r, DIR_ITER* state, char* name, struct stat* st)
{
  const auto& folder = *static_cast<const archive_dir_t*>(state->dirStruct);
  // libctru asks for 32 files or folders at once.
  if (folder.index + 1 < static_cast<ssize_t>(folder.size))
    return s_original_card->dirnext_r(r, state, name, st);
  const Request request("Reading", nullptr);
  return s_original_card->dirnext_r(r, state, name, st);
}

// See CardFolders.h. The C library has no function that tells the sizes of all files in a folder,
// but libctru knows them.
int ListFolderOnCard(struct _reent* r, const std::string& path, size_t max_entries,
                     std::vector<CardFolders::Entry>* entries)
{
  const auto folder = std::make_unique<archive_dir_t>();
  DIR_ITER state{.dirStruct = folder.get()};
  if (!s_card.diropen_r(r, &state, path.c_str()))
    return r->_errno;
  char name[NAME_MAX + 1];
  struct stat st;
  r->_errno = 0;
  while (entries->size() <= max_entries && s_card.dirnext_r(r, &state, name, &st) == 0)
  {
    const std::string_view name_view(name);
    if (name_view == "." || name_view == "..")
      continue;
    entries->push_back({.name = name,
                        .is_folder = S_ISDIR(st.st_mode),
                        .size = folder->entry_data[folder->index].fileSize});
  }
  // The end of the folder counts as a file that doesn't exist.
  const int error = r->_errno == ENOENT ? 0 : r->_errno;
  s_card.dirclose_r(r, &state);
  return error;
}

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

struct FolderContents
{
  std::vector<std::string> folders;
  std::vector<std::string> files;
};

// What's in a folder. The functions below only change something in it after that.
FolderContents ListFolder(const std::string& path, size_t max_files = 10'000)
{
  FolderContents contents;
  DIR* const dir = opendir(path.c_str());
  if (!dir)
    return contents;
  // More than there are in any of Dolphin's folders. On a damaged SD card there may be no end.
  constexpr size_t MAX_FOLDERS = 10'000;
  while (contents.files.size() < max_files && contents.folders.size() < MAX_FOLDERS)
  {
    const dirent* const entry = readdir(dir);
    if (!entry)
      break;
    const std::string_view name(entry->d_name);
    if (name == "." || name == "..")
      continue;
    (entry->d_type == DT_DIR ? contents.folders : contents.files).emplace_back(name);
  }
  closedir(dir);
  return contents;
}

// Deletes `path` and everything in it.
void DeleteTree(const std::string& path)
{
  const FolderContents contents = ListFolder(path);
  for (const std::string& file : contents.files)
    unlink((path + '/' + file).c_str());
  for (const std::string& folder : contents.folders)
    DeleteTree(path + '/' + folder);
  rmdir(path.c_str());
}

// Deletes the folders under `path` (and `path` itself) that hold no files. Where there's a file, it
// doesn't look any further. Returns true if `path` is gone.
bool DeleteIfEmpty(const std::string& path)
{
  const FolderContents contents = ListFolder(path, 1);
  if (!contents.files.empty())
    return false;
  bool is_empty = true;
  for (const std::string& folder : contents.folders)
    is_empty = DeleteIfEmpty(path + '/' + folder) && is_empty;
  return is_empty && rmdir(path.c_str()) == 0;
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

void WatchCard()
{
  s_original_card = GetDeviceOpTab("sdmc:");
  if (!s_original_card || !s_original_card->name ||
      std::strcmp(s_original_card->name, "sdmc") != 0 ||
      s_original_card->dirStateSize != sizeof(archive_dir_t))
  {
    s_original_card = nullptr;
    return;
  }
  s_card = *s_original_card;
  Watch<&devoptab_t::open_r>("Opening");
  Watch<&devoptab_t::close_r>("Closing");
  Watch<&devoptab_t::read_r>("Reading");
  Watch<&devoptab_t::stat_r>("Looking for");
  Watch<&devoptab_t::lstat_r>("Looking for");
  Watch<&devoptab_t::unlink_r>("Deleting");
  Watch<&devoptab_t::rename_r>("Renaming");
  Watch<&devoptab_t::mkdir_r>("Creating");
  Watch<&devoptab_t::rmdir_r>("Deleting");
  Watch<&devoptab_t::diropen_r>("Opening");
  Watch<&devoptab_t::dirclose_r>("Closing");
  Watch<&devoptab_t::ftruncate_r>("Changing");
  Watch<&devoptab_t::fsync_r>("Writing to");
  s_card.write_r = WriteToCard;
  s_card.dirnext_r = ReadFolderOnCard;
  s_card_with_folders = CardFolders::MakeDevice(&s_card, DOLPHIN_3DS_ROOT_DIR, ListFolderOnCard);
  // This replaces the device with the same name.
  AddDevice(&s_card_with_folders);
}

CardAccess GetLastCardAccess()
{
  std::lock_guard lk(s_last_request.lock);
  return {.what = s_last_request.Describe(),
          .time = s_last_request.time,
          .is_waiting = s_last_request.is_waiting,
          .stack = s_last_request.stack};
}

CardUse TakeCardUse()
{
  std::lock_guard lk(s_last_request.lock);
  return std::exchange(s_last_request.card_use, {});
}

bool WasCardFull()
{
  return s_was_card_full.exchange(false);
}

bool MountBundledFiles()
{
  if (s_original_romfs)
    return true;
  if (R_FAILED(romfsInit()))
    return false;
  InstallPathCleaner();
  return s_original_romfs != nullptr;
}

void UnmountBundledFiles()
{
  if (!s_original_romfs)
    return;
  romfsExit();
  s_original_romfs = nullptr;
}

void LookInto(const std::string& folder)
{
  // The SD card's device remembers it (see CardFolders.h).
  ListFolder(folder);
}

void MigrateOldLayout(const std::function<void(const std::string&)>& status)
{
  const std::string root = DOLPHIN_3DS_ROOT_DIR;
  const std::string old_sys = root + "/Sys";
  const std::string old_user = root + "/User";

  if (IsDirectory(old_sys))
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

  // What's left is normally empty Dump/, Logs/, ... folders, and an empty log.
  if (const std::string log = old_user + "/Logs/dolphin.log"; ReadSmallFile(log).empty())
    unlink(log.c_str());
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
    for (const std::string& folder : ListFolder(parent).folders)
    {
      if (std::ranges::contains(unused.folders, folder))
        DeleteIfEmpty(parent + '/' + folder);
    }
  }
  // The Wii's memory has folders that are meant to be empty, but GameCube games leave none in it.
  const std::string wii_folder = DOLPHIN_3DS_ROOT_DIR "/Saves/" WII_USER_DIR;
  const FolderContents wii_contents = ListFolder(wii_folder, 1);
  if (wii_contents.files.empty() && wii_contents.folders.empty())
    rmdir(wii_folder.c_str());
}
}  // namespace Dolphin3DS::Storage
