// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Does the same things with files on two made-up SD cards: on one of them directly, and on the
// other one through the layer that remembers what's in the folders. The answers have to be the
// same, and so do the SD cards at the end.
//
//   folders cases 0 0             special cases, and how many requests the SD card gets
//   folders random SEED COUNT     COUNT sessions with random requests
//   folders threads SEED COUNT    the same with several threads at once
//
// With SHOW=1, it prints each request.

#include <algorithm>
#include <atomic>
#include <barrier>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

#include <fmt/format.h>

#include "Dolphin3DS/CardFolders.h"

namespace
{
using Dolphin3DS::CardFolders::Entry;
using Dolphin3DS::CardFolders::MakeDevice;
using Random = std::mt19937;

std::atomic<int> s_num_failures = 0;
bool s_shows_requests = false;

bool Chance(Random& random, int percent)
{
  return static_cast<int>(random() % 100) < percent;
}

// ---- A made-up SD card ----

struct Node
{
  std::string name;
  bool is_folder = false;
  std::string data{};
  Node* parent = nullptr;
  std::vector<std::unique_ptr<Node>> children{};
  // How often it's open now.
  int num_open = 0;
};

bool IsSameName(std::string_view a, std::string_view b)
{
  return a.size() == b.size() && strncasecmp(a.data(), b.data(), a.size()) == 0;
}

// What the 3DS says that libctru doesn't know.
constexpr int NOT_EMPTY = static_cast<int>(0xC86044E8);
constexpr int IN_USE = static_cast<int>(0xE0C04702);

struct Card
{
  // Of all requests that change something.
  std::atomic<bool> fails_changes = false;
  bool fails_lists = false;
  // Lists say that there's no such folder.
  bool hides_folders = false;
  // For several threads.
  std::atomic<bool> takes_breaks = false;
  // Whether a folder may be deleted while it's open.
  bool is_picky = false;
  std::recursive_mutex lock{};
  Node root{.is_folder = true};
  std::atomic<u32> num_requests = 0;

  // Repeated slashes don't matter for the SD card, and neither do dots or spaces at the end of
  // a name. Returns the folder that it's in and the name for a file that doesn't exist.
  Node* Find(const char* path, Node** folder = nullptr, std::string* missing_name = nullptr)
  {
    std::string_view rest(path);
    rest.remove_prefix(rest.find(':') + 1);
    Node* node = &root;
    while (true)
    {
      while (rest.starts_with('/'))
        rest.remove_prefix(1);
      if (rest.empty())
        return node;
      std::string_view name = rest.substr(0, rest.find('/'));
      rest.remove_prefix(name.size());
      while (rest.starts_with('/'))
        rest.remove_prefix(1);
      if (name == ".")
        continue;
      if (name == "..")
      {
        node = node->parent ? node->parent : node;
        continue;
      }
      while (name.ends_with('.') || name.ends_with(' '))
        name.remove_suffix(1);
      const auto child = std::ranges::find_if(
          node->children, [name](const auto& other) { return IsSameName(other->name, name); });
      if (child == node->children.end())
      {
        if (rest.empty() && node->is_folder && folder && !name.empty())
        {
          *folder = node;
          *missing_name = name;
        }
        return nullptr;
      }
      node = child->get();
    }
  }

  static Node* Add(Node* folder, const std::string& name, bool is_folder)
  {
    folder->children.push_back(
        std::make_unique<Node>(Node{.name = name, .is_folder = is_folder, .parent = folder}));
    return folder->children.back().get();
  }

  static std::unique_ptr<Node> Remove(Node* node)
  {
    auto& children = node->parent->children;
    const auto child =
        std::ranges::find_if(children, [node](const auto& other) { return other.get() == node; });
    std::unique_ptr<Node> result = std::move(*child);
    children.erase(child);
    return result;
  }
};

bool IsInUse(const Node& node)
{
  return node.num_open != 0 ||
         std::ranges::any_of(node.children, [](const auto& child) { return IsInUse(*child); });
}

// Exists for one request.
class CardLock
{
public:
  explicit CardLock(struct _reent* r, int num_requests = 1)
      : m_card(*static_cast<Card*>(r->deviceData))
  {
    TakeBreak();
    m_card.lock.lock();
    m_card.num_requests += num_requests;
  }
  ~CardLock()
  {
    m_card.lock.unlock();
    TakeBreak();
  }
  Card* operator->() { return &m_card; }

private:
  void TakeBreak()
  {
    static thread_local Random s_random(std::hash<std::thread::id>()(std::this_thread::get_id()));
    if (!m_card.takes_breaks)
      return;
    if (Chance(s_random, 20))
      std::this_thread::sleep_for(std::chrono::microseconds(s_random() % 40));
    else if (Chance(s_random, 3))
      std::this_thread::sleep_for(std::chrono::microseconds(300));
    else
      std::this_thread::yield();
  }

  Card& m_card;
};

int FailWith(struct _reent* r, int error)
{
  r->_errno = error;
  return -1;
}

// The functions of libctru's device for the SD card, as far as Dolphin can tell.
struct CardFile
{
  Node* node;
  int flags;
  off_t offset;
};

struct CardFolder
{
  Node* node;
  size_t next;
};

int OpenOnCard(struct _reent* r, void* file, const char* path, int flags, int)
{
  CardLock card(r);
  const bool can_write = (flags & O_ACCMODE) != O_RDONLY;
  if (!can_write && (flags & O_APPEND) != 0)
    return FailWith(r, EINVAL);
  if ((can_write || (flags & O_CREAT) != 0) && card->fails_changes)
    return FailWith(r, EIO);
  Node* folder = nullptr;
  std::string name;
  Node* node = card->Find(path, &folder, &name);
  if (node && (flags & O_CREAT) != 0 && (flags & O_EXCL) != 0)
    return FailWith(r, EEXIST);
  if (!node && folder && (flags & O_CREAT) != 0)
    node = Card::Add(folder, name, false);
  if (!node || node->is_folder)
    return FailWith(r, ENOENT);
  if (can_write && (flags & O_TRUNC) != 0)
  {
    node->data.clear();
    ++card->num_requests;
  }
  ++node->num_open;
  *static_cast<CardFile*>(file) = {.node = node, .flags = flags, .offset = 0};
  return 0;
}

int CloseOnCard(struct _reent* r, void* file)
{
  CardLock card(r);
  --static_cast<CardFile*>(file)->node->num_open;
  return 0;
}

ssize_t WriteOnCard(struct _reent* r, void* file, const char* data, size_t length)
{
  CardLock card(r);
  CardFile& f = *static_cast<CardFile*>(file);
  if ((f.flags & O_ACCMODE) == O_RDONLY)
    return FailWith(r, EBADF);
  if ((f.flags & O_APPEND) != 0)
    f.offset = f.node->data.size();
  if (f.node->data.size() < f.offset + length)
    f.node->data.resize(f.offset + length);
  f.node->data.replace(f.offset, length, data, length);
  f.offset += length;
  return length;
}

ssize_t ReadOnCard(struct _reent* r, void* file, char* data, size_t length)
{
  CardLock card(r);
  CardFile& f = *static_cast<CardFile*>(file);
  if ((f.flags & O_ACCMODE) == O_WRONLY)
    return FailWith(r, EBADF);
  const size_t offset = std::min<size_t>(f.offset, f.node->data.size());
  length = f.node->data.copy(data, length, offset);
  f.offset += length;
  return length;
}

off_t SeekOnCard(struct _reent* r, void* file, off_t position, int whence)
{
  CardLock card(r, whence == SEEK_END ? 1 : 0);
  CardFile& f = *static_cast<CardFile*>(file);
  const off_t start = whence == SEEK_SET ? 0 :
                      whence == SEEK_CUR ? f.offset :
                                           static_cast<off_t>(f.node->data.size());
  if (start + position < 0)
    return FailWith(r, EINVAL);
  return f.offset = start + position;
}

void FillIn(struct stat* st, const Node& node)
{
  std::memset(st, 0, sizeof(*st));
  st->st_nlink = 1;
  st->st_mode = node.is_folder ? S_IFDIR | 0777 : S_IFREG | 0666;
  st->st_size = node.data.size();
}

int StatFileOnCard(struct _reent* r, void* file, struct stat* st)
{
  CardLock card(r);
  FillIn(st, *static_cast<CardFile*>(file)->node);
  return 0;
}

int StatOnCard(struct _reent* r, const char* path, struct stat* st)
{
  CardLock card(r, 3);
  const Node* const node = card->Find(path);
  if (!node)
    return FailWith(r, ENOENT);
  FillIn(st, *node);
  return 0;
}

int DeleteFileOnCard(struct _reent* r, const char* path)
{
  CardLock card(r);
  Node* const node = card->Find(path);
  if (card->fails_changes)
    return FailWith(r, EIO);
  if (!node || node->is_folder)
    return FailWith(r, ENOENT);
  if (IsInUse(*node))
    return FailWith(r, IN_USE);
  Card::Remove(node);
  return 0;
}

int DeleteFolderOnCard(struct _reent* r, const char* path)
{
  CardLock card(r);
  Node* const node = card->Find(path);
  if (card->fails_changes)
    return FailWith(r, EIO);
  if (!node || !node->is_folder || !node->parent)
    return FailWith(r, ENOENT);
  if (!node->children.empty())
    return FailWith(r, NOT_EMPTY);
  if (IsInUse(*node))
  {
    if (card->is_picky)
    {
      std::printf("FAILED: %s is deleted while it's open\n", path);
      ++s_num_failures;
    }
    return FailWith(r, IN_USE);
  }
  Card::Remove(node);
  return 0;
}

int CreateFolderOnCard(struct _reent* r, const char* path, int)
{
  CardLock card(r);
  Node* folder = nullptr;
  std::string name;
  if (card->fails_changes)
    return FailWith(r, EIO);
  if (card->Find(path, &folder, &name))
    return FailWith(r, EEXIST);
  if (!folder)
    return FailWith(r, ENOENT);
  Card::Add(folder, name, true);
  return 0;
}

int RenameOnCard(struct _reent* r, const char* old_path, const char* new_path)
{
  CardLock card(r);
  Node* const node = card->Find(old_path);
  Node* folder = nullptr;
  std::string name;
  Node* const target = card->Find(new_path, &folder, &name);
  if (!node || !node->parent || (!target && !folder))
    return FailWith(r, card->fails_changes ? EIO : ENOENT);
  if (IsInUse(*node) || (target && IsInUse(*target)))
    return FailWith(r, IN_USE);
  for (const Node* above = target ? target : folder; above; above = above->parent)
  {
    if (above == node)
      return FailWith(r, EINVAL);
  }
  if (target)
  {
    if (target->is_folder != node->is_folder || !target->children.empty() || !target->parent)
      return FailWith(r, NOT_EMPTY);
    // It's deleted before the other one gets its name.
    folder = target->parent;
    name = std::string_view(new_path).substr(std::string_view(new_path).rfind('/') + 1);
    if (name.empty() || name.ends_with('.') || name.ends_with(' '))
      name = target->name;
    Card::Remove(target);
  }
  if (card->fails_changes)
    return FailWith(r, EIO);
  std::unique_ptr<Node> moved = Card::Remove(node);
  moved->name = name;
  moved->parent = folder;
  folder->children.push_back(std::move(moved));
  return 0;
}

DIR_ITER* OpenFolderOnCard(struct _reent* r, DIR_ITER* state, const char* path)
{
  CardLock card(r);
  Node* const node = card->Find(path);
  if (!node || !node->is_folder)
  {
    r->_errno = ENOENT;
    return nullptr;
  }
  ++node->num_open;
  *static_cast<CardFolder*>(state->dirStruct) = {.node = node, .next = 0};
  return state;
}

int GetNextItemOnCard(struct _reent* r, DIR_ITER* state, char* name, struct stat* st)
{
  CardFolder& folder = *static_cast<CardFolder*>(state->dirStruct);
  CardLock card(r, folder.next % 32 == 0 ? 1 : 0);
  if (folder.next >= folder.node->children.size())
    return FailWith(r, ENOENT);
  const Node& node = *folder.node->children[folder.next++];
  std::strcpy(name, node.name.c_str());
  st->st_ino = 0;
  st->st_mode = node.is_folder ? S_IFDIR : S_IFREG;
  return 0;
}

int CloseFolderOnCard(struct _reent* r, DIR_ITER* state)
{
  CardLock card(r);
  --static_cast<CardFolder*>(state->dirStruct)->node->num_open;
  return 0;
}

devoptab_t MakeCardDevice(Card* card)
{
  return {.name = "sd",
          .structSize = sizeof(CardFile),
          .open_r = OpenOnCard,
          .close_r = CloseOnCard,
          .write_r = WriteOnCard,
          .read_r = ReadOnCard,
          .seek_r = SeekOnCard,
          .fstat_r = StatFileOnCard,
          .stat_r = StatOnCard,
          .unlink_r = DeleteFileOnCard,
          .rename_r = RenameOnCard,
          .mkdir_r = CreateFolderOnCard,
          .dirStateSize = sizeof(CardFolder),
          .diropen_r = OpenFolderOnCard,
          .dirnext_r = GetNextItemOnCard,
          .dirclose_r = CloseFolderOnCard,
          .deviceData = card,
          .rmdir_r = DeleteFolderOnCard,
          .lstat_r = StatOnCard};
}

int ListOnCard(struct _reent* r, const std::string& path, size_t max_entries,
               std::vector<Entry>* entries)
{
  CardLock card(r, 3);
  const Node* const node = card->Find(path.c_str());
  if (card->fails_lists)
    return EIO;
  if (card->hides_folders || !node || !node->is_folder)
    return ENOENT;
  for (const auto& child : node->children)
  {
    if (entries->size() > max_entries)
      break;
    entries->push_back(
        {.name = child->name, .is_folder = child->is_folder, .size = child->data.size()});
  }
  return 0;
}

// ---- What a program does with a device through the C library ----

class Device
{
public:
  explicit Device(const devoptab_t& device) : m_device(device) {}

  struct Result
  {
    int value = 0;
    int error = 0;
    struct stat st
    {
    };
    std::string data{};
    std::multimap<std::string, bool> list{};
  };

  // The C library puts 12 bytes in front of what belongs to the device.
  struct File
  {
    std::vector<u64> memory;
    void* Get() { return reinterpret_cast<u8*>(memory.data()) + 12; }
  };

  std::unique_ptr<File> Open(const std::string& path, int flags, Result* result)
  {
    auto file = std::make_unique<File>();
    file->memory.resize((m_device.structSize + 12 + 7) / 8 + 1, 0xA5A5A5A5A5A5A5A5);
    *result = Call(m_device.open_r, file->Get(), path.c_str(), flags, 0666);
    return result->value == 0 ? std::move(file) : nullptr;
  }
  Result Close(File* file) { return Call(m_device.close_r, file->Get()); }
  Result Write(File* file, const std::string& data)
  {
    return Call(m_device.write_r, file->Get(), data.data(), data.size());
  }
  Result Read(File* file, size_t length)
  {
    std::string data(length, '\0');
    Result result = Call(m_device.read_r, file->Get(), data.data(), length);
    data.resize(std::max(result.value, 0));
    result.data = std::move(data);
    return result;
  }
  Result Seek(File* file, off_t position, int whence)
  {
    return Call(m_device.seek_r, file->Get(), position, whence);
  }
  Result Stat(File* file)
  {
    struct stat st
    {
    };
    Result result = Call(m_device.fstat_r, file->Get(), &st);
    result.st = st;
    return result;
  }
  Result Stat(const std::string& path)
  {
    struct stat st
    {
    };
    Result result = Call(m_device.stat_r, path.c_str(), &st);
    result.st = st;
    return result;
  }
  Result Delete(const std::string& path) { return Call(m_device.unlink_r, path.c_str()); }
  Result DeleteFolder(const std::string& path) { return Call(m_device.rmdir_r, path.c_str()); }
  Result CreateFolder(const std::string& path)
  {
    return Call(m_device.mkdir_r, path.c_str(), 0777);
  }
  Result Rename(const std::string& from, const std::string& to)
  {
    return Call(m_device.rename_r, from.c_str(), to.c_str());
  }

  // Calls `visit` for each thing in a folder, while it's open.
  Result List(const std::string& path,
              const std::function<void(const std::string&, bool)>& visit = nullptr)
  {
    std::vector<u64> memory((m_device.dirStateSize + 7) / 8 + 1, 0xA5A5A5A5A5A5A5A5);
    DIR_ITER state{.device = 7, .dirStruct = memory.data()};
    struct _reent r
    {
      ._errno = 0, .deviceData = m_device.deviceData
    };
    Result result;
    if (!m_device.diropen_r(&r, &state, path.c_str()))
    {
      result.value = -1;
      result.error = r._errno;
      return result;
    }
    char name[NAME_MAX + 1];
    struct stat st
    {
    };
    while (m_device.dirnext_r(&r, &state, name, &st) == 0)
    {
      result.list.emplace(name, S_ISDIR(st.st_mode));
      if (visit)
        visit(name, S_ISDIR(st.st_mode));
    }
    // The end of the folder.
    result.value = r._errno == ENOENT ? 0 : -2;
    if (m_device.dirclose_r(&r, &state) != 0)
      result.value = -3;
    return result;
  }

private:
  template <typename Function, typename... Arguments>
  Result Call(Function function, Arguments... arguments)
  {
    struct _reent r
    {
      ._errno = 0, .deviceData = m_device.deviceData
    };
    Result result;
    result.value = static_cast<int>(function(&r, arguments...));
    if (result.value < 0)
      result.error = r._errno;
    return result;
  }

  devoptab_t m_device;
};

std::string Describe(const Device::Result& result)
{
  std::string text = std::to_string(result.value);
  if (result.error)
    text += " (error " + std::to_string(result.error) + ")";
  if (result.st.st_mode)
  {
    text += S_ISDIR(result.st.st_mode) ? " folder" :
                                         " file of " + std::to_string(result.st.st_size) + " bytes";
  }
  if (!result.data.empty())
    text += " data " + result.data.substr(0, 20);
  for (const auto& [name, is_folder] : result.list)
    text += " " + name + (is_folder ? "/" : "");
  return text;
}

// Everything on a made-up SD card.
void Describe(const Node& node, const std::string& path, std::map<std::string, std::string>* result)
{
  for (const auto& child : node.children)
  {
    const std::string child_path = path + "/" + child->name;
    result->emplace(child_path, child->is_folder ? "folder" : "file " + child->data);
    Describe(*child, child_path, result);
  }
}

// ---- A session with random requests ----

constexpr const char* ROOT = "/3ds/Dolphin";

class Session
{
public:
  // Everything happens below `start`, or almost everything if the session is alone.
  Session(u32 seed, Device* plain, Card* plain_card, Device* layered, Card* layered_card,
          std::string start, bool is_alone)
      : m_random(seed), m_seed(seed), m_plain(*plain), m_plain_card(*plain_card),
        m_layered(*layered), m_layered_card(*layered_card), m_start(std::move(start)),
        m_is_alone(is_alone)
  {
  }

  void Run(int num_steps, bool has_failures)
  {
    for (m_step = 0; m_step < num_steps && !m_has_failed; ++m_step)
    {
      m_fails = has_failures && Chance(m_random, 4);
      m_plain_card.fails_changes = m_layered_card.fails_changes = m_fails;
      m_layered_card.fails_lists = has_failures && Chance(m_random, 4);
      Step();
    }
    m_plain_card.fails_changes = m_layered_card.fails_changes = false;
    m_layered_card.fails_lists = false;
    while (!m_files.empty())
      CloseFile(0);
    CheckEverything(m_start);
  }

  bool HasFailed() const { return m_has_failed; }

private:
  struct OpenFile
  {
    std::string path;
    std::unique_ptr<Device::File> plain;
    std::unique_ptr<Device::File> layered;
  };

  void Compare(const std::string& what, const Device::Result& plain, const Device::Result& layered)
  {
    if (s_shows_requests)
      std::printf("%d %s: %s\n", m_step, what.c_str(), Describe(plain).c_str());
    // Dolphin only wants to know whether something doesn't exist.
    const bool has_right_error =
        plain.error == layered.error || m_fails ||
        (plain.error == ENOENT && (layered.error == ENOTDIR || layered.error == EISDIR)) ||
        // (Two names for the same file.)
        (plain.error != ENOENT && layered.error == EEXIST);
    if (plain.value == layered.value && has_right_error && plain.data == layered.data &&
        plain.list == layered.list && plain.st.st_mode == layered.st.st_mode &&
        plain.st.st_size == layered.st.st_size && plain.st.st_nlink == layered.st.st_nlink)
    {
      return;
    }
    std::printf("FAILED: seed %u, step %d, %s: %s, but the layer says %s\n", m_seed, m_step,
                what.c_str(), Describe(plain).c_str(), Describe(layered).c_str());
    ++s_num_failures;
    m_has_failed = true;
  }

  std::string MakeName()
  {
    static constexpr const char* NAMES[] = {"a",     "b",     "tmp",  "sys",           "Abc",
                                            "x.txt", "y.bin", "File", "long name.dat", "0001"};
    std::string name = NAMES[m_random() % std::size(NAMES)];
    if (Chance(m_random, 10))
      name[0] ^= name[0] >= 'A' ? 0x20 : 0;
    if (Chance(m_random, 3))
    {
      static constexpr const char* UNUSUAL_NAMES[] = {"b.", "a ", ".", "..", "\u00e9", "File.."};
      name = UNUSUAL_NAMES[m_random() % std::size(UNUSUAL_NAMES)];
      if (name == ".." && !m_is_alone)
        name = ".";
    }
    return name;
  }

  std::string MakePath()
  {
    // Most of the time, it's one from before, or next to it.
    if (!m_paths.empty() && Chance(m_random, 50))
      return m_paths[m_random() % m_paths.size()];
    std::string path = m_start;
    if (m_is_alone && Chance(m_random, 3))
      path = "/other";
    if (Chance(m_random, 5))
      std::ranges::transform(path, path.begin(), ::toupper);
    if (!m_paths.empty() && Chance(m_random, 30))
      path = m_paths[m_random() % m_paths.size()];
    else if (Chance(m_random, 2))
      return "sd:" + path;
    for (int depth = Chance(m_random, 50) ? 1 : 1 + m_random() % 3; depth > 0; --depth)
      path += (Chance(m_random, 5) ? "//" : "/") + MakeName();
    if (path.size() > 100)
      return MakePath();
    if (!path.starts_with("sd:"))
      path.insert(0, "sd:");
    m_paths.push_back(path);
    if (m_paths.size() > 40)
      m_paths.erase(m_paths.begin() + m_random() % m_paths.size());
    return path;
  }

  void Step()
  {
    const int kind = m_random() % 100;
    if (kind < 25)
    {
      const std::string path = MakePath();
      Compare("stat " + path, m_plain.Stat(path), m_layered.Stat(path));
    }
    else if (kind < 45)
    {
      OpenFiles();
    }
    else if (kind < 65)
    {
      UseFile();
    }
    else if (kind < 72)
    {
      const std::string path = MakePath();
      Compare("mkdir " + path, m_plain.CreateFolder(path), m_layered.CreateFolder(path));
    }
    else if (kind < 77)
    {
      const std::string path = MakePath();
      Compare("rmdir " + path, m_plain.DeleteFolder(path), m_layered.DeleteFolder(path));
    }
    else if (kind < 82)
    {
      const std::string path = MakePath();
      Compare("unlink " + path, m_plain.Delete(path), m_layered.Delete(path));
    }
    else if (kind < 88)
    {
      const std::string from = MakePath(), to = MakePath();
      // (That would delete the file.)
      if (const Node* const node = m_plain_card.Find(from.c_str());
          node && node == m_plain_card.Find(to.c_str()))
      {
        return;
      }
      Compare("rename " + from + " " + to, m_plain.Rename(from, to), m_layered.Rename(from, to));
    }
    else if (kind < 96)
    {
      const std::string path = MakePath();
      Compare("list " + path, m_plain.List(path), m_layered.List(path));
    }
    else if (kind < 98)
    {
      DeleteTree(MakePath());
    }
    else if (kind == 98)
    {
      CheckEverything(m_start);
    }
    else
    {
      // Many files in one folder.
      const std::string path = MakePath();
      const int count = Chance(m_random, 10) ? 1200 : 20;
      Device::Result plain, layered;
      for (int i = 0; i < count; ++i)
      {
        const std::string file = path + "/" + std::to_string(i);
        auto plain_file = m_plain.Open(file, O_CREAT | O_WRONLY | O_TRUNC, &plain);
        auto layered_file = m_layered.Open(file, O_CREAT | O_WRONLY | O_TRUNC, &layered);
        if (plain_file && layered_file)
        {
          m_plain.Close(plain_file.get());
          m_layered.Close(layered_file.get());
        }
        if (plain.value != layered.value)
          break;
      }
      Compare("many files in " + path, plain, layered);
    }
  }

  void OpenFiles()
  {
    static constexpr int FLAGS[] = {O_RDONLY,
                                    O_RDONLY,
                                    O_RDONLY,
                                    O_WRONLY | O_CREAT | O_TRUNC,
                                    O_WRONLY | O_CREAT | O_TRUNC,
                                    O_WRONLY | O_CREAT | O_APPEND,
                                    O_RDWR,
                                    O_RDWR | O_CREAT,
                                    O_RDWR | O_CREAT | O_EXCL,
                                    O_RDWR | O_CREAT | O_TRUNC};
    if (m_files.size() > 6)
      return;
    OpenFile file{.path = MakePath()};
    const int flags = FLAGS[m_random() % std::size(FLAGS)];
    Device::Result plain, layered;
    file.plain = m_plain.Open(file.path, flags, &plain);
    file.layered = m_layered.Open(file.path, flags, &layered);
    Compare("open " + file.path + " " + std::to_string(flags), plain, layered);
    if (!file.plain || !file.layered)
      return;
    m_files.push_back(std::move(file));
    // What a program does with a file that it reads.
    if (flags == O_RDONLY && Chance(m_random, 60))
    {
      OpenFile& new_file = m_files.back();
      Compare("size of " + new_file.path, m_plain.Stat(new_file.plain.get()),
              m_layered.Stat(new_file.layered.get()));
      for (int i = 0; i < 2; ++i)
      {
        Compare("read all of " + new_file.path, m_plain.Read(new_file.plain.get(), 200),
                m_layered.Read(new_file.layered.get(), 200));
      }
      CloseFile(m_files.size() - 1);
    }
  }

  void UseFile()
  {
    if (m_files.empty())
      return;
    const size_t index = m_random() % m_files.size();
    OpenFile& file = m_files[index];
    Device::File* const plain = file.plain.get();
    Device::File* const layered = file.layered.get();
    switch (m_random() % 8)
    {
    case 0:
    case 1:
    {
      std::string data(m_random() % 60, '\0');
      for (char& c : data)
        c = static_cast<char>('a' + m_random() % 26);
      Compare("write to " + file.path, m_plain.Write(plain, data), m_layered.Write(layered, data));
      break;
    }
    case 2:
    case 3:
    {
      const size_t length = m_random() % 100;
      Compare("read " + file.path, m_plain.Read(plain, length), m_layered.Read(layered, length));
      break;
    }
    case 4:
    {
      const off_t position = static_cast<off_t>(m_random() % 100) - 40;
      const int whence = m_random() % 3;
      Compare("seek " + std::to_string(position) + " " + std::to_string(whence) + " in " +
                  file.path,
              m_plain.Seek(plain, position, whence), m_layered.Seek(layered, position, whence));
      break;
    }
    case 5:
      Compare("size of " + file.path, m_plain.Stat(plain), m_layered.Stat(layered));
      break;
    default:
      CloseFile(index);
      break;
    }
  }

  void CloseFile(size_t index)
  {
    OpenFile& file = m_files[index];
    Compare("close " + file.path, m_plain.Close(file.plain.get()),
            m_layered.Close(file.layered.get()));
    m_files.erase(m_files.begin() + index);
  }

  // Like std::filesystem::remove_all(): it deletes what's in a folder while it goes through it. The
  // SD card without the layer needs a list first.
  void DeleteTree(const std::string& path)
  {
    // (Something like "folder/.." would never end.)
    if (path.contains(".."))
      return;
    m_layered_card.fails_lists = false;
    const std::function<void(Device&, const std::string&, bool)> remove =
        [&remove](Device& device, const std::string& folder, bool lists_first) {
          const auto visit = [&](const std::string& name, bool is_folder) {
            const std::string child = folder + "/" + name;
            if (is_folder)
              remove(device, child, lists_first);
            else
              device.Delete(child);
          };
          if (lists_first)
          {
            for (const auto& [name, is_folder] : device.List(folder).list)
              visit(name, is_folder);
          }
          else
          {
            device.List(folder, visit);
          }
          device.DeleteFolder(folder);
        };
    remove(m_plain, path, true);
    remove(m_layered, path, false);
    Compare("delete all of " + path, m_plain.Stat(path), m_layered.Stat(path));
  }

  // Looks at everything on the SD card, and everywhere that something was.
  void CheckEverything(const std::string& start)
  {
    std::map<std::string, std::string> plain, layered;
    {
      std::lock_guard lk(m_plain_card.lock);
      if (const Node* const node = m_plain_card.Find(start.c_str()))
        Describe(*node, start, &plain);
    }
    {
      std::lock_guard lk(m_layered_card.lock);
      if (const Node* const node = m_layered_card.Find(start.c_str()))
        Describe(*node, start, &layered);
    }
    if (plain != layered)
    {
      std::printf("FAILED: seed %u, step %d: the SD cards aren't the same\n", m_seed, m_step);
      ++s_num_failures;
      m_has_failed = true;
    }
    for (const auto& [path, contents] : plain)
    {
      if (m_has_failed)
        return;
      Compare("stat " + path, m_plain.Stat(path), m_layered.Stat(path));
      if (contents == "folder")
        Compare("list " + path, m_plain.List(path), m_layered.List(path));
    }
    const std::vector<std::string> paths = m_paths;
    for (const std::string& path : paths)
    {
      if (!m_has_failed)
        Compare("stat " + path, m_plain.Stat(path), m_layered.Stat(path));
    }
  }

  Random m_random;
  const u32 m_seed;
  Device& m_plain;
  Card& m_plain_card;
  Device& m_layered;
  Card& m_layered_card;
  const std::string m_start;
  const bool m_is_alone;
  int m_step = 0;
  bool m_fails = false;
  bool m_has_failed = false;
  std::vector<OpenFile> m_files;
  std::vector<std::string> m_paths;
};

void MakeFolders(Card* card, const std::string& path)
{
  Node* node = &card->root;
  for (size_t start = 1; start < path.size();)
  {
    const size_t end = std::min(path.find('/', start), path.size());
    node = Card::Add(node, path.substr(start, end - start), true);
    start = end + 1;
  }
}

void TestRandom(u32 seed, int count)
{
  u64 num_plain_requests = 0, num_layered_requests = 0;
  for (int i = 0; i < count; ++i)
  {
    const auto plain_card = std::make_unique<Card>();
    const auto layered_card = std::make_unique<Card>();
    layered_card->is_picky = true;
    for (Card* const card : {plain_card.get(), layered_card.get()})
    {
      // In the first session with a new SD card, there's nothing.
      if ((seed + i) % 8 != 0)
        MakeFolders(card, ROOT);
      Card::Add(&card->root, "other", true);
    }
    const devoptab_t card_device = MakeCardDevice(layered_card.get());
    Device plain(MakeCardDevice(plain_card.get()));
    Device layered(MakeDevice(&card_device, ROOT, ListOnCard));
    Session session(seed + i, &plain, plain_card.get(), &layered, layered_card.get(), ROOT, true);
    session.Run(1500, (seed + i) % 2 != 0);
    num_plain_requests += plain_card->num_requests;
    num_layered_requests += layered_card->num_requests;
  }
  std::printf("%d sessions: %llu requests to the SD card instead of %llu\n", count,
              static_cast<unsigned long long>(num_layered_requests),
              static_cast<unsigned long long>(num_plain_requests));
}

// ---- Several threads ----

// Files and folders that all threads use at once. There are only a few names, so they meet often.
constexpr int NUM_SHARED_NAMES = 4;

std::string GetSharedPath(int kind, int index)
{
  return std::string(ROOT) + (kind == 0 ? "/shared" : "/shared/") + std::to_string(index);
}

void UseSharedFiles(Random& random, Device* device)
{
  const std::string path =
      "sd:" + GetSharedPath(Chance(random, 70) ? 1 : 0, random() % NUM_SHARED_NAMES);
  const std::string path_inside = path + "/" + std::to_string(random() % NUM_SHARED_NAMES);
  Device::Result result;
  switch (random() % 12)
  {
  case 0:
    device->CreateFolder(path);
    break;
  case 1:
    device->DeleteFolder(path);
    break;
  case 2:
    device->Delete(path_inside);
    break;
  case 3:
    device->Rename(path, path_inside);
    break;
  case 4:
    device->Rename(path_inside, path);
    break;
  case 5:
    device->List(path);
    break;
  case 6:
  case 7:
    if (const auto file = device->Open(path_inside, O_WRONLY | O_CREAT, &result))
    {
      device->Write(file.get(), std::string(random() % 30, 'x'));
      device->Close(file.get());
    }
    break;
  case 8:
    if (const auto file = device->Open(path_inside, O_RDONLY, &result))
    {
      device->Stat(file.get());
      device->Read(file.get(), 10);
      device->Close(file.get());
    }
    break;
  default:
    device->Stat(path_inside);
    break;
  }
}

// What the layer believes now has to be what's on the SD card.
bool CheckSharedFiles(Device* card, Device* layered, const std::string& where)
{
  for (int i = 0; i < NUM_SHARED_NAMES * 2; ++i)
  {
    const std::string folder = "sd:" + GetSharedPath(i / NUM_SHARED_NAMES, i % NUM_SHARED_NAMES);
    for (const std::string& path :
         {folder, folder + "/0", folder + "/1", folder + "/2", folder + "/3"})
    {
      const Device::Result right = card->Stat(path);
      const Device::Result believed = layered->Stat(path);
      const Device::Result right_list = card->List(path);
      const Device::Result believed_list = layered->List(path);
      if (right.value == believed.value && right.st.st_mode == believed.st.st_mode &&
          right.st.st_size == believed.st.st_size && right_list.list == believed_list.list)
      {
        continue;
      }
      std::printf("FAILED: %s, %s: %s, but the layer says %s\n", where.c_str(), path.c_str(),
                  Describe(right).c_str(), Describe(believed).c_str());
      ++s_num_failures;
      return false;
    }
  }
  return true;
}

// Each thread also has a folder of its own, where everything has to be as if it were alone.
void TestThreads(u32 seed, int count)
{
  constexpr int NUM_THREADS = 5;
  constexpr int NUM_ROUNDS = 120;
  for (int i = 0; i < count; ++i)
  {
    const auto layered_card = std::make_unique<Card>();
    layered_card->takes_breaks = true;
    MakeFolders(layered_card.get(), ROOT);
    const devoptab_t card_device = MakeCardDevice(layered_card.get());
    const devoptab_t layered_device = MakeDevice(&card_device, ROOT, ListOnCard);

    std::barrier barrier(NUM_THREADS);
    std::atomic<bool> has_failed = false;
    std::vector<std::thread> threads;
    for (int k = 0; k < NUM_THREADS; ++k)
    {
      threads.emplace_back([&, k] {
        Random random(seed + i * NUM_THREADS + k);
        Device layered(layered_device);
        const std::string own_folder = std::string(ROOT) + "/thread" + std::to_string(k);
        const auto plain_card = std::make_unique<Card>();
        MakeFolders(plain_card.get(), own_folder);
        layered.CreateFolder("sd:" + own_folder);
        Device plain(MakeCardDevice(plain_card.get()));
        for (int round = 0; round < NUM_ROUNDS && !has_failed; ++round)
        {
          // In some rounds, there are failures. Nobody uses their own folder then.
          const bool has_failures = round % 4 == 3;
          if (!has_failures && (round / 4 + k) % 10 == 0)
          {
            Session session(random(), &plain, plain_card.get(), &layered, layered_card.get(),
                            own_folder, false);
            session.Run(30, false);
          }
          else
          {
            for (int n = 0; n < 8; ++n)
            {
              layered_card->fails_changes = has_failures && Chance(random, 10);
              UseSharedFiles(random, &layered);
            }
          }
          barrier.arrive_and_wait();
          if (k == 0)
          {
            layered_card->fails_changes = false;
            layered_card->takes_breaks = false;
            Device card(card_device);
            const std::string where = fmt::format("seed {}, run {}, round {}", seed, i, round);
            if (!CheckSharedFiles(&card, &layered, where))
              has_failed = true;
            layered_card->takes_breaks = true;
          }
          barrier.arrive_and_wait();
        }
      });
    }
    for (std::thread& thread : threads)
      thread.join();
  }
  std::printf("%d runs with %d threads\n", count, NUM_THREADS);
}

// ---- Special cases ----

class Cases
{
public:
  void Run()
  {
    MakeFolders(&m_card, ROOT);
    WriteFile("file", std::string(5000, 'x'));

    // How many requests the SD card gets.
    m_card.num_requests = 0;
    CheckSize("file", 5000);
    Check("the size of a file in a new folder", m_card.num_requests, 3);
    for (int i = 0; i < 100; ++i)
    {
      CheckSize("FILE", 5000);
      CheckSize("no file " + std::to_string(i), -1);
      CheckSize("no folder/file", -1);
    }
    Device::Result result;
    m_device.Open(GetPath("no file"), O_RDONLY, &result);
    m_device.Open(GetPath("no folder/file"), O_RDONLY, &result);
    m_device.Delete(GetPath("no file"));
    m_device.List(GetPath("no folder"));
    m_device.List(GetPath("."));
    Check("nothing that's known already", m_card.num_requests, 3 + 3);
    m_card.num_requests = 0;
    Check("a small file", ReadFile("file").size(), 5000);
    Check("requests for a small file", m_card.num_requests, 3);

    // A folder that changes while someone goes through it.
    m_device.CreateFolder(GetPath("folder"));
    for (const char* const name : {"a", "b", "c", "d", "e"})
      WriteFile(std::string("folder/") + name, "x");
    int num_visits = 0;
    const size_t num_items = m_device
                                 .List(GetPath("folder"),
                                       [&](const std::string&, bool) {
                                         if (num_visits++ != 0)
                                           return;
                                         for (const char* const name : {"a", "b", "c", "d", "e"})
                                           m_device.Delete(GetPath(std::string("folder/") + name));
                                         for (int i = 0; i < 100; ++i)
                                           WriteFile("folder/new" + std::to_string(i), "x");
                                       })
                                 .list.size();
    Check("files in a folder that changes", num_items, 5);
    Check("files in it after that", m_device.List(GetPath("folder")).list.size(), 100);

    // A file that changes while it's open for reading.
    WriteFile("new", "aaaa");
    Device::Result reader_result, writer_result;
    const auto reader = m_device.Open(GetPath("new"), O_RDONLY, &reader_result);
    Check("size of a file", m_device.Stat(reader.get()).st.st_size, 4);
    Check("a part of a file", m_device.Read(reader.get(), 1).data == "a", true);
    const auto writer = m_device.Open(GetPath("new"), O_WRONLY, &writer_result);
    m_device.Write(writer.get(), "bbbbbb");
    Check("size of a file that's written", m_device.Stat(reader.get()).st.st_size, 6);
    m_device.Write(writer.get(), "bb");
    Check("size of a file that's written", m_device.Stat(reader.get()).st.st_size, 8);
    m_device.Close(writer.get());
    Check("size of a file after that", m_device.Stat(reader.get()).st.st_size, 8);
    Check("the rest of the file", m_device.Read(reader.get(), 6).data == "bbbbbb", true);
    m_device.Seek(reader.get(), 0, SEEK_SET);
    Check("the start of the file", m_device.Read(reader.get(), 1).data == "b", true);
    m_device.Close(reader.get());

    // A file that gets its own name.
    Check("rename to itself", m_device.Rename(GetPath("file"), GetPath("/file")).value, 0);
    Check("rename to itself", m_device.Rename(GetPath("file"), GetPath("File")).value, -1);
    Check("rename of nothing to itself", m_device.Rename(GetPath("x"), GetPath("x")).value, -1);
    Check("the file after that", ReadFile("file").size(), 5000);

    // The SD card's answer was wrong: there is such a folder.
    m_device = Device(MakeDevice(&m_card_device, ROOT, ListOnCard));
    m_card.hides_folders = true;
    CheckSize("folder/new", -1);
    m_card.hides_folders = false;
    WriteFile("folder/new", "xx");
    CheckSize("folder/new", 2);
  }

private:
  static std::string GetPath(const std::string& name)
  {
    return "sd:" + std::string(ROOT) + "/" + name;
  }

  void Check(const std::string& what, s64 value, s64 right_value)
  {
    if (value == right_value)
      return;
    std::printf("FAILED: %s: %lld instead of %lld\n", what.c_str(), static_cast<long long>(value),
                static_cast<long long>(right_value));
    ++s_num_failures;
  }

  void CheckSize(const std::string& name, s64 right_size)
  {
    const Device::Result result = m_device.Stat(GetPath(name));
    Check("size of " + name, result.value == 0 ? result.st.st_size : -1, right_size);
  }

  void WriteFile(const std::string& name, const std::string& data)
  {
    Device::Result result;
    const auto file = m_device.Open(GetPath(name), O_WRONLY | O_CREAT | O_TRUNC, &result);
    Check("opening " + name, result.value, 0);
    if (!file)
      return;
    m_device.Write(file.get(), data);
    m_device.Close(file.get());
  }

  // Like the C library.
  std::string ReadFile(const std::string& name)
  {
    Device::Result result;
    std::string data;
    const auto file = m_device.Open(GetPath(name), O_RDONLY, &result);
    if (!file)
      return data;
    m_device.Stat(file.get());
    do
    {
      result = m_device.Read(file.get(), 1024);
      data += result.data;
    } while (result.value > 0);
    m_device.Close(file.get());
    return data;
  }

  Card m_card;
  devoptab_t m_card_device = MakeCardDevice(&m_card);
  Device m_device{MakeDevice(&m_card_device, ROOT, ListOnCard)};
};
}  // namespace

int main(int argc, char** argv)
{
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  s_shows_requests = std::getenv("SHOW") != nullptr;
  const std::string name = argc == 4 ? argv[1] : "";
  if (name == "cases")
  {
    std::make_unique<Cases>()->Run();
  }
  else if (name == "random")
  {
    TestRandom(std::strtoul(argv[2], nullptr, 0), std::atoi(argv[3]));
  }
  else if (name == "threads")
  {
    TestThreads(std::strtoul(argv[2], nullptr, 0), std::atoi(argv[3]));
  }
  else
  {
    std::printf("Usage: folders cases|random|threads SEED COUNT\n");
    return 1;
  }
  std::printf("%d failures\n", s_num_failures.load());
  return s_num_failures == 0 ? 0 : 1;
}
