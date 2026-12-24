// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/CardFolders.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>

namespace Dolphin3DS::CardFolders
{
namespace
{
// A folder with more in it isn't remembered. (It could be full of textures.)
constexpr size_t MAX_ITEMS_IN_FOLDER = 1000;
// For all folders together. Each item takes about 100 bytes.
constexpr size_t MAX_ITEMS = 5000;
constexpr size_t MAX_FOLDERS = 1000;
// There can't be more in a folder on an SD card.
constexpr size_t MAX_ENTRIES = 65'536;

// Larger files are read piece by piece.
constexpr s64 MAX_SMALL_FILE = 32 * 1024;

constexpr s64 UNKNOWN_SIZE = -1;

// Upper and lower case are the same for the SD card. (Only names in ASCII get compared.)
struct NameLess
{
  using is_transparent = void;
  static char ToLower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }
  bool operator()(std::string_view a, std::string_view b) const
  {
    return std::ranges::lexicographical_compare(a, b, {}, ToLower, ToLower);
  }
};

bool StartsWith(std::string_view text, std::string_view start)
{
  return text.size() >= start.size() && std::ranges::equal(text.substr(0, start.size()), start, {},
                                                           NameLess::ToLower, NameLess::ToLower);
}

bool IsSameName(std::string_view a, std::string_view b)
{
  return a.size() == b.size() && StartsWith(a, b);
}

struct Item
{
  bool is_folder = false;
  // Of a file. It isn't known while the file is open for writing.
  s64 size = UNKNOWN_SIZE;
};
using Items = std::map<std::string, Item, NameLess>;

struct Folder
{
  // Nothing if there's no such folder, or if there's too much in it.
  std::shared_ptr<Items> items{};
  bool is_missing = false;
};

// Stands for all files that somebody writes by an unclear name.
constexpr std::string_view UNCLEAR_FILE = "";

const devoptab_t* s_card = nullptr;
std::string s_root;
ListFunction s_list = nullptr;

// The SD card changes one thing after the other.
std::mutex s_change_lock;

// For everything below. Nothing asks the SD card while it holds this.
std::mutex s_lock;
// The paths of the folders are the keys.
std::map<std::string, Folder, NameLess> s_folders;
// How often a file is open for writing. (The keys are paths, too.)
std::map<std::string, int, NameLess> s_written_files;
bool s_is_changing = false;
// Goes up when something starts to change.
std::atomic<u32> s_num_changes = 0;

int FailWith(struct _reent* r, int error)
{
  r->_errno = error;
  return -1;
}

struct Path
{
  enum class Place
  {
    Outside,
    // In the root folder, or the root folder itself.
    Inside,
    // The 3DS may know this file by another name.
    Unclear,
  };
  Place place = Place::Unclear;
  // Without the device's name, double slashes, and a slash at the end. Of an unclear path, it's
  // all that comes after the device's name, or nothing if it doesn't start with a slash.
  std::string text{};

  bool IsInside() const { return place == Place::Inside; }
};

Path ParsePath(std::string_view path)
{
  if (const size_t colon = path.find(':'); colon != path.npos)
    path.remove_prefix(colon + 1);
  if (!path.starts_with('/'))
    return {};

  const std::string_view whole_path = path;
  std::string text;
  text.reserve(path.size());
  while (!path.empty())
  {
    path.remove_prefix(1);
    const std::string_view name = path.substr(0, path.find('/'));
    path.remove_prefix(name.size());
    if (name.empty())
      continue;
    const bool is_ascii = std::ranges::all_of(name, [](char c) { return c >= ' ' && c <= '~'; });
    if (!is_ascii || name.size() > NAME_MAX || name.starts_with(' ') || name.ends_with(' ') ||
        name.ends_with('.'))
    {
      return {.text = std::string(whole_path)};
    }
    text.append("/").append(name);
  }
  const bool is_inside =
      StartsWith(text, s_root) && (text.size() == s_root.size() || text[s_root.size()] == '/');
  return {.place = is_inside ? Path::Place::Inside : Path::Place::Outside, .text = std::move(text)};
}

std::string_view GetParent(std::string_view path)
{
  return path.substr(0, path.rfind('/'));
}

std::string_view GetName(std::string_view path)
{
  return path.substr(path.rfind('/') + 1);
}

struct Answer
{
  enum class Kind
  {
    Unknown,
    Missing,
    File,
    Folder,
  };
  Kind kind = Kind::Unknown;
  s64 size = UNKNOWN_SIZE;
};

// What's known about a path without asking the SD card. This one, and those below that say so, need
// the lock.
Answer Find(std::string_view path)
{
  if (const auto folder = s_folders.find(path);
      folder != s_folders.end() && !folder->second.is_missing)
  {
    return {.kind = Answer::Kind::Folder};
  }

  // The nearest folder that something is known about decides.
  for (std::string_view part = path; part.size() > s_root.size(); part = GetParent(part))
  {
    const auto parent = s_folders.find(GetParent(part));
    if (parent == s_folders.end())
      continue;
    if (parent->second.is_missing)
      return {.kind = Answer::Kind::Missing};
    if (!parent->second.items)
      return {};
    const auto item = parent->second.items->find(GetName(part));
    if (item == parent->second.items->end())
      return {.kind = Answer::Kind::Missing};
    if (part.size() != path.size())
      return {.kind = item->second.is_folder ? Answer::Kind::Unknown : Answer::Kind::Missing};
    return {.kind = item->second.is_folder ? Answer::Kind::Folder : Answer::Kind::File,
            .size = item->second.size};
  }
  return {};
}

Answer Ask(std::string_view path)
{
  std::lock_guard lk(s_lock);
  return Find(path);
}

// (Needs the lock.) What's next to the file or folder `path`, if that's known, to change it.
Items* GetItemsAround(std::string_view path)
{
  const auto folder = s_folders.find(GetParent(path));
  if (folder == s_folders.end() || !folder->second.items)
    return nullptr;
  std::shared_ptr<Items>& items = folder->second.items;
  // Someone is going through them. That one goes on with the old ones.
  if (items.use_count() > 1)
    items = std::make_shared<Items>(*items);
  return items.get();
}

// (Needs the lock.) Forgets what's in a folder, and in the folders below it.
void Forget(std::string_view path)
{
  if (const auto folder = s_folders.find(path); folder != s_folders.end())
    s_folders.erase(folder);
  const std::string start = std::string(path) + '/';
  auto folder = s_folders.lower_bound(start);
  while (folder != s_folders.end() && StartsWith(folder->first, start))
    folder = s_folders.erase(folder);
}

// (Needs the lock.)
bool CanRememberSize(std::string_view path)
{
  return !s_written_files.contains(path) && !s_written_files.contains(UNCLEAR_FILE);
}

// Has the SD card list a folder. Returns nothing if that doesn't work, or if there's more in it.
std::shared_ptr<Items> List(struct _reent* r, const std::string& path, size_t max_items, int* error)
{
  std::vector<Entry> entries;
  *error = s_list(r, path, max_items, &entries);
  if (*error != 0 || entries.size() > max_items)
    return nullptr;
  auto items = std::make_shared<Items>();
  for (Entry& entry : entries)
  {
    items->emplace(std::move(entry.name),
                   Item{.is_folder = entry.is_folder,
                        .size = entry.is_folder ? UNKNOWN_SIZE : static_cast<s64>(entry.size)});
  }
  return items;
}

// Has the SD card list a folder, unless that isn't needed because it has done so before. Returns
// what's in it. With `needs_all`, that works for folders that are too large to be remembered, too.
std::shared_ptr<const Items> Learn(struct _reent* r, const std::string& path,
                                   bool needs_all = false)
{
  bool can_remember = false;
  u32 num_changes = 0;
  {
    std::lock_guard lk(s_lock);
    if (const auto folder = s_folders.find(path); folder != s_folders.end())
    {
      if (folder->second.items || folder->second.is_missing || !needs_all)
        return folder->second.items;
    }
    const Answer::Kind kind = Find(path).kind;
    can_remember = !s_is_changing;
    if (kind == Answer::Kind::Missing || kind == Answer::Kind::File ||
        (!can_remember && !needs_all))
    {
      return nullptr;
    }
    num_changes = s_num_changes;
  }

  int error = 0;
  const std::shared_ptr<Items> items =
      List(r, path, needs_all ? MAX_ENTRIES : MAX_ITEMS_IN_FOLDER, &error);

  std::lock_guard lk(s_lock);
  // If something has changed since then, the list may be out of date.
  if ((error != 0 && error != ENOENT) || !can_remember || s_num_changes != num_changes)
    return items;
  size_t num_items = items && items->size() <= MAX_ITEMS_IN_FOLDER ? items->size() : 0;
  for (const auto& [other_path, other_folder] : s_folders)
    num_items += other_folder.items ? other_folder.items->size() : 0;
  if (num_items > MAX_ITEMS || s_folders.size() >= MAX_FOLDERS)
    s_folders.clear();
  Folder& folder = s_folders[path];
  folder = {.is_missing = error == ENOENT};
  if (items && items->size() <= MAX_ITEMS_IN_FOLDER)
  {
    for (auto& [name, item] : *items)
    {
      if (!s_written_files.empty() && !CanRememberSize(path + '/' + name))
        item.size = UNKNOWN_SIZE;
    }
    folder.items = items;
  }
  return items;
}

// Exists while something changes on the SD card. What that means for what's remembered has to be
// noted before it ends.
class Change
{
public:
  Change() : m_lock(s_change_lock)
  {
    std::lock_guard lk(s_lock);
    s_is_changing = true;
    ++s_num_changes;
  }
  ~Change()
  {
    std::lock_guard lk(s_lock);
    s_is_changing = false;
  }
  Change(const Change&) = delete;
  Change(Change&&) = delete;
  Change& operator=(const Change&) = delete;
  Change& operator=(Change&&) = delete;

private:
  std::lock_guard<std::mutex> m_lock;
};

// Notes what a change has done to a file or folder. `apply` gets what's next to it if that's known.
template <typename Function>
void Note(const Path& path, bool has_worked, Function apply)
{
  std::lock_guard lk(s_lock);
  // It could be any file.
  if (path.place == Path::Place::Unclear)
    s_folders.clear();
  if (!path.IsInside())
    return;
  if (!has_worked)
  {
    // Perhaps a part of it has.
    Forget(GetParent(path.text));
    return;
  }
  Items* const items = GetItemsAround(path.text);
  if (items)
    apply(items, std::string(GetName(path.text)));
  // It has just turned out that the folder isn't missing.
  const auto parent = s_folders.find(GetParent(path.text));
  if (parent != s_folders.end() && parent->second.is_missing)
    s_folders.erase(parent);
}

// ---- Files ----

// Comes after what the SD card's device keeps about an open file.
struct OpenFile
{
  // Nothing if the file is outside of the root folder.
  std::string* path = nullptr;
  bool is_written = false;
  // Of a file that isn't written. It's right for as long as nothing changes on the SD card.
  s64 size = UNKNOWN_SIZE;
  u32 num_changes = 0;
  // Everything in a small file, once a part of it has been read. (It's as right as the size.)
  char* contents = nullptr;
};

OpenFile& GetOpenFile(void* file)
{
  // (For the C library, it's enough if it's aligned like a word.)
  const uintptr_t address = reinterpret_cast<uintptr_t>(file) + s_card->structSize;
  constexpr uintptr_t MASK = alignof(OpenFile) - 1;
  return *reinterpret_cast<OpenFile*>((address + MASK) & ~MASK);
}

bool HasKnownSize(const OpenFile& file)
{
  return file.size != UNKNOWN_SIZE && file.num_changes == s_num_changes;
}

// Returns whether the size of an open file is known. If it isn't, but can be, it asks the SD card.
bool FindSize(struct _reent* r, void* file)
{
  OpenFile& open_file = GetOpenFile(file);
  if (HasKnownSize(open_file))
    return true;
  if (!open_file.path || open_file.is_written)
    return false;
  u32 num_changes = 0;
  {
    std::lock_guard lk(s_lock);
    if (s_is_changing || !CanRememberSize(*open_file.path))
      return false;
    num_changes = s_num_changes;
  }
  struct stat st;
  if (s_card->fstat_r(r, file, &st) != 0)
    return false;
  open_file.size = st.st_size;
  open_file.num_changes = num_changes;
  delete[] std::exchange(open_file.contents, nullptr);
  return true;
}

void FillIn(struct stat* st, bool is_folder, s64 size)
{
  std::memset(st, 0, sizeof(*st));
  st->st_nlink = 1;
  st->st_mode = is_folder ? S_IFDIR | S_IRWXU | S_IRWXG | S_IRWXO :
                            S_IFREG | S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP | S_IROTH | S_IWOTH;
  st->st_size = is_folder ? 0 : size;
}

int OpenForReading(struct _reent* r, void* file, const char* path, int flags, int mode)
{
  const Path parsed = ParsePath(path);
  OpenFile data;
  if (parsed.IsInside())
  {
    std::lock_guard lk(s_lock);
    const Answer answer = Find(parsed.text);
    if (answer.kind == Answer::Kind::Missing)
      return FailWith(r, ENOENT);
    if (!s_is_changing)
      data.size = answer.size;
    data.num_changes = s_num_changes;
  }
  const int result = s_card->open_r(r, file, path, flags, mode);
  if (result != 0)
    return result;
  if (parsed.IsInside())
    data.path = new std::string(parsed.text);
  new (&GetOpenFile(file)) OpenFile(data);
  return result;
}

int Open(struct _reent* r, void* file, const char* path, int flags, int mode)
{
  if ((flags & O_ACCMODE) == O_RDONLY && (flags & (O_CREAT | O_TRUNC)) == 0)
    return OpenForReading(r, file, path, flags, mode);

  const Path parsed = ParsePath(path);
  const Change change;
  // There's nothing to remove from a new file.
  if (parsed.IsInside() && Ask(parsed.text).kind == Answer::Kind::Missing)
    flags &= ~O_TRUNC;
  const int result = s_card->open_r(r, file, path, flags, mode);
  Note(parsed, result == 0, [](Items* items, std::string name) {
    items->try_emplace(std::move(name)).first->second.size = UNKNOWN_SIZE;
  });
  if (result != 0)
    return result;
  OpenFile data{.is_written = true};
  if (parsed.place != Path::Place::Outside)
  {
    data.path = new std::string(parsed.IsInside() ? std::string_view(parsed.text) : UNCLEAR_FILE);
    std::lock_guard lk(s_lock);
    ++s_written_files[*data.path];
  }
  new (&GetOpenFile(file)) OpenFile(data);
  return result;
}

int Close(struct _reent* r, void* file)
{
  const OpenFile data = GetOpenFile(file);
  delete[] data.contents;
  if (!data.path)
    return s_card->close_r(r, file);
  const std::unique_ptr<std::string> path(data.path);
  if (!data.is_written)
    return s_card->close_r(r, file);
  // Its size can be remembered from now on, but not what somebody has asked for before.
  const Change change;
  const int result = s_card->close_r(r, file);
  std::lock_guard lk(s_lock);
  const auto written_file = s_written_files.find(*path);
  if (written_file != s_written_files.end() && --written_file->second == 0)
    s_written_files.erase(written_file);
  return result;
}

ssize_t Read(struct _reent* r, void* file, char* data, size_t length)
{
  OpenFile& open_file = GetOpenFile(file);
  if (!HasKnownSize(open_file))
    return s_card->read_r(r, file, data, length);
  // (This doesn't ask the SD card.)
  const off_t position = s_card->seek_r(r, file, 0, SEEK_CUR);
  if (position >= open_file.size)
    return 0;
  const size_t size = static_cast<size_t>(open_file.size);
  if (position < 0 || open_file.size > MAX_SMALL_FILE || (length >= size && !open_file.contents))
    return s_card->read_r(r, file, data, length);

  if (!open_file.contents)
  {
    auto contents = std::make_unique_for_overwrite<char[]>(size);
    s_card->seek_r(r, file, 0, SEEK_SET);
    if (s_card->read_r(r, file, contents.get(), size) != static_cast<ssize_t>(size))
    {
      s_card->seek_r(r, file, position, SEEK_SET);
      return s_card->read_r(r, file, data, length);
    }
    open_file.contents = contents.release();
  }
  length = std::min(length, size - static_cast<size_t>(position));
  std::memcpy(data, open_file.contents + position, length);
  s_card->seek_r(r, file, position + length, SEEK_SET);
  return length;
}

off_t Seek(struct _reent* r, void* file, off_t position, int whence)
{
  if (whence == SEEK_END && FindSize(r, file))
    return s_card->seek_r(r, file, GetOpenFile(file).size + position, SEEK_SET);
  return s_card->seek_r(r, file, position, whence);
}

int StatFile(struct _reent* r, void* file, struct stat* st)
{
  if (!FindSize(r, file))
    return s_card->fstat_r(r, file, st);
  FillIn(st, false, GetOpenFile(file).size);
  return 0;
}

int Stat(struct _reent* r, const char* path, struct stat* st)
{
  const Path parsed = ParsePath(path);
  if (!parsed.IsInside())
    return s_card->stat_r(r, path, st);

  Answer answer = Ask(parsed.text);
  if (answer.kind == Answer::Kind::Unknown)
  {
    // It's likely that someone asks for what's next to it, too.
    const bool is_root = parsed.text.size() == s_root.size();
    Learn(r, std::string(is_root ? parsed.text : GetParent(parsed.text)));
    answer = Ask(parsed.text);
  }
  if (answer.kind == Answer::Kind::Missing)
    return FailWith(r, ENOENT);
  if (answer.kind == Answer::Kind::Folder || answer.size != UNKNOWN_SIZE)
  {
    FillIn(st, answer.kind == Answer::Kind::Folder, answer.size);
    return 0;
  }

  bool can_remember = false;
  u32 num_changes = 0;
  {
    std::lock_guard lk(s_lock);
    can_remember = !s_is_changing && CanRememberSize(parsed.text);
    num_changes = s_num_changes;
  }
  const int result = s_card->stat_r(r, path, st);
  if (result == 0 && can_remember && S_ISREG(st->st_mode))
  {
    std::lock_guard lk(s_lock);
    Items* const items = s_num_changes == num_changes ? GetItemsAround(parsed.text) : nullptr;
    if (items)
    {
      if (const auto item = items->find(GetName(parsed.text)); item != items->end())
        item->second.size = st->st_size;
    }
  }
  return result;
}

int DeleteFile(struct _reent* r, const char* path)
{
  const Path parsed = ParsePath(path);
  if (parsed.place == Path::Place::Outside)
    return s_card->unlink_r(r, path);
  if (parsed.IsInside())
  {
    const Answer::Kind kind = Ask(parsed.text).kind;
    if (kind == Answer::Kind::Missing)
      return FailWith(r, ENOENT);
    if (kind == Answer::Kind::Folder)
      return FailWith(r, EISDIR);
  }
  const Change change;
  const int result = s_card->unlink_r(r, path);
  Note(parsed, result == 0, [](Items* items, const std::string& name) { items->erase(name); });
  return result;
}

int Rename(struct _reent* r, const char* old_path, const char* new_path)
{
  const Path from = ParsePath(old_path);
  const Path to = ParsePath(new_path);
  if (from.IsInside() && to.IsInside() && IsSameName(from.text, to.text))
  {
    // libctru would delete the file: it's in the way of the new one.
    struct stat st;
    if (Stat(r, old_path, &st) != 0)
      return -1;
    return from.text == to.text ? 0 : FailWith(r, EEXIST);
  }
  if (from.IsInside() && Ask(from.text).kind == Answer::Kind::Missing)
    return FailWith(r, ENOENT);

  const Change change;
  const int result = s_card->rename_r(r, old_path, new_path);
  std::optional<Item> moved_item;
  Note(from, result == 0, [&moved_item](Items* items, const std::string& name) {
    if (const auto item = items->find(name); item != items->end())
    {
      moved_item = item->second;
      items->erase(item);
    }
  });
  Note(to, result == 0 && moved_item, [&moved_item](Items* items, std::string name) {
    // The old name may be written in another way.
    items->erase(name);
    items->emplace(std::move(name), *moved_item);
  });
  std::lock_guard lk(s_lock);
  if (from.IsInside())
    Forget(from.text);
  if (to.IsInside())
    Forget(to.text);
  return result;
}

// ---- Folders ----

int CreateFolder(struct _reent* r, const char* path, int mode)
{
  const Path parsed = ParsePath(path);
  if (parsed.place == Path::Place::Outside)
    return s_card->mkdir_r(r, path, mode);
  if (parsed.IsInside())
  {
    const Answer::Kind kind = Ask(parsed.text).kind;
    if (kind == Answer::Kind::File || kind == Answer::Kind::Folder)
      return FailWith(r, EEXIST);
  }
  const Change change;
  const int result = s_card->mkdir_r(r, path, mode);
  Note(parsed, result == 0, [](Items* items, std::string name) {
    items->insert_or_assign(std::move(name), Item{.is_folder = true});
  });
  if (result == 0 && parsed.IsInside())
  {
    std::lock_guard lk(s_lock);
    s_folders.insert_or_assign(parsed.text, Folder{.items = std::make_shared<Items>()});
  }
  return result;
}

int DeleteFolder(struct _reent* r, const char* path)
{
  const Path parsed = ParsePath(path);
  if (parsed.place == Path::Place::Outside)
    return s_card->rmdir_r(r, path);
  if (parsed.IsInside())
  {
    const Answer::Kind kind = Ask(parsed.text).kind;
    if (kind == Answer::Kind::Missing)
      return FailWith(r, ENOENT);
    if (kind == Answer::Kind::File)
      return FailWith(r, ENOTDIR);
  }
  const Change change;
  const int result = s_card->rmdir_r(r, path);
  Note(parsed, result == 0, [](Items* items, const std::string& name) { items->erase(name); });
  if (parsed.IsInside())
  {
    std::lock_guard lk(s_lock);
    Forget(parsed.text);
  }
  return result;
}

// Someone goes through a folder. This is at the start of the C library's memory for that, before
// what the SD card's device keeps there.
struct alignas(8) OpenFolder
{
  // Nothing if the SD card has to be asked.
  std::shared_ptr<const Items> items{};
  Items::const_iterator next{};
  DIR_ITER card_state{};
};

OpenFolder& GetOpenFolder(DIR_ITER* state)
{
  return *static_cast<OpenFolder*>(state->dirStruct);
}

DIR_ITER* OpenFolderToRead(struct _reent* r, DIR_ITER* state, const char* path)
{
  const Path parsed = ParsePath(path);
  std::shared_ptr<const Items> items;
  if (!parsed.IsInside() && (parsed.place == Path::Place::Outside || !parsed.text.empty()))
  {
    int error = 0;
    items = List(r, parsed.text.empty() ? "/" : parsed.text, MAX_ENTRIES, &error);
  }
  else if (parsed.IsInside())
  {
    items = Learn(r, parsed.text, true);
    if (!items)
    {
      std::lock_guard lk(s_lock);
      const auto folder = s_folders.find(parsed.text);
      const Answer::Kind kind = folder != s_folders.end() && folder->second.is_missing ?
                                    Answer::Kind::Missing :
                                    Find(parsed.text).kind;
      if (kind == Answer::Kind::Missing || kind == Answer::Kind::File)
      {
        r->_errno = kind == Answer::Kind::Missing ? ENOENT : ENOTDIR;
        return nullptr;
      }
    }
  }

  OpenFolder* const folder = new (state->dirStruct) OpenFolder;
  // The SD card's folder isn't open any more. So it's fine to delete it right after what's in it,
  // like std::filesystem::remove_all() does. The 3DS may not answer that for an open folder.
  if (items)
  {
    folder->next = items->begin();
    folder->items = std::move(items);
    return state;
  }
  folder->card_state = {.device = state->device, .dirStruct = folder + 1};
  if (s_card->diropen_r(r, &folder->card_state, path))
    return state;
  folder->~OpenFolder();
  return nullptr;
}

int GetNextItem(struct _reent* r, DIR_ITER* state, char* name, struct stat* st)
{
  OpenFolder& folder = GetOpenFolder(state);
  if (!folder.items)
    return s_card->dirnext_r(r, &folder.card_state, name, st);
  // That's how the C library learns that there are no more.
  if (folder.next == folder.items->end())
    return FailWith(r, ENOENT);
  const auto& [item_name, item] = *folder.next++;
  if (item_name.size() > NAME_MAX)
    return FailWith(r, ENAMETOOLONG);
  std::memcpy(name, item_name.c_str(), item_name.size() + 1);
  st->st_ino = 0;
  st->st_mode = item.is_folder ? S_IFDIR : S_IFREG;
  return 0;
}

int CloseFolder(struct _reent* r, DIR_ITER* state)
{
  OpenFolder& folder = GetOpenFolder(state);
  const int result = folder.items ? 0 : s_card->dirclose_r(r, &folder.card_state);
  // (Whoever changes the items next has to see that nobody reads them any more.)
  std::lock_guard lk(s_lock);
  folder.~OpenFolder();
  return result;
}
}  // namespace

devoptab_t MakeDevice(const devoptab_t* card, std::string_view root, ListFunction list)
{
  s_card = card;
  s_root = root.substr(root.find(':') + 1);
  s_list = list;
  s_folders.clear();
  s_written_files.clear();

  devoptab_t device = *card;
  device.structSize = card->structSize + alignof(OpenFile) - 1 + sizeof(OpenFile);
  device.open_r = Open;
  device.close_r = Close;
  device.read_r = Read;
  device.seek_r = Seek;
  device.fstat_r = StatFile;
  device.stat_r = Stat;
  device.lstat_r = Stat;
  device.unlink_r = DeleteFile;
  device.rename_r = Rename;
  device.mkdir_r = CreateFolder;
  device.rmdir_r = DeleteFolder;
  device.dirStateSize = sizeof(OpenFolder) + card->dirStateSize;
  device.diropen_r = OpenFolderToRead;
  device.dirreset_r = nullptr;
  device.dirnext_r = GetNextItem;
  device.dirclose_r = CloseFolder;
  return device;
}
}  // namespace Dolphin3DS::CardFolders
