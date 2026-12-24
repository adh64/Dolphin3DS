// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Uses the emulated Wii's file system like IOS and games do, with random requests, and starts it
// again and again. Everything has to be as it was before, also what's only in fst.bin: who owns a
// file, who may use it, and the order of the files. A thread writes that some time later. Without
// that file, at least the files themselves have to be there.
//
//   nand SEED COUNT     COUNT file systems, each of which starts 6 times
//   nand time           when fst.bin is written

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fmt/format.h>

#include "Common/CTR/BackgroundFile.h"
#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/Cores.h"
#include "Common/CommonTypes.h"
#include "Common/FileUtil.h"
#include "Common/MsgHandler.h"
#include "Core/IOS/FS/FileSystem.h"
#include "Core/IOS/FS/HostBackend/FS.h"

// ---- Stand-ins for libctru's threads ----

static bool s_has_no_threads = false;

int Common::CTR::GetHelperCore()
{
  return 3;
}

Thread threadCreate(ThreadFunc function, void* arg, size_t, int, int, bool)
{
  return s_has_no_threads ? nullptr : reinterpret_cast<Thread>(new std::thread(function, arg));
}

Result threadJoin(Thread thread, u64)
{
  reinterpret_cast<std::thread*>(thread)->join();
  return 0;
}

void threadFree(Thread thread)
{
  delete reinterpret_cast<std::thread*>(thread);
}

namespace
{
using namespace IOS::HLE::FS;
using namespace std::chrono_literals;
using Random = std::mt19937;

constexpr Uid ROOT_USER = 0;

std::atomic<int> s_num_failures = 0;

void Check(bool is_right, const std::string& what)
{
  if (is_right)
    return;
  std::printf("FAILED: %s\n", what.c_str());
  ++s_num_failures;
}

// What has to be in a file or folder.
struct Item
{
  std::string name;
  Metadata metadata{};
  std::string data{};
  // The newest one comes first, as in the Wii's file system.
  std::vector<Item> items{};
};

class Session
{
public:
  Session(u32 seed, const std::string& folder) : m_random(seed), m_folder(folder) {}

  void Run()
  {
    for (int start = 0; start < 6; ++start)
    {
      s_has_no_threads = m_random() % 4 == 0;
      const std::string index = m_folder + "/fst.bin";
      if (m_random() % 6 == 0)
        File::Delete(index, File::IfAbsentBehavior::NoConsoleWarning);
      // (After that, there's only a new one if something has changed.)
      const bool has_lost_index = !File::Exists(index);
      m_file_system = std::make_unique<HostFileSystem>(m_folder);
      if (has_lost_index)
        ExpectDefaults("/", &m_root);
      else
        CheckFolder("/", m_root);
      const int num_requests = m_random() % 60;
      for (int i = 0; i < num_requests; ++i)
        RunRequest();
      CheckFolder("/", m_root);
      m_file_system.reset();
    }
  }

private:
  static std::string Join(const std::string& folder, const std::string& name)
  {
    return folder == "/" ? folder + name : folder + '/' + name;
  }

  struct Place
  {
    Item* folder;
    std::string path;
  };

  // The root folder, or one below it.
  Place ChooseFolder()
  {
    Place place{&m_root, "/"};
    for (int depth = 0; depth < 5; ++depth)
    {
      std::vector<Item*> folders;
      for (Item& item : place.folder->items)
      {
        if (!item.metadata.is_file)
          folders.push_back(&item);
      }
      if (folders.empty() || m_random() % 3 == 0)
        break;
      Item* const folder = folders[m_random() % folders.size()];
      place = {folder, Join(place.path, folder->name)};
    }
    return place;
  }

  std::string ChooseName() { return fmt::format("f{}", m_random() % 8); }

  Metadata MakeMetadata(bool is_file)
  {
    const auto choose_mode = [this] { return static_cast<Mode>(m_random() % 4); };
    return {.uid = static_cast<Uid>(m_random() % 5000),
            .gid = static_cast<Gid>(m_random() % 5000),
            .attribute = static_cast<FileAttribute>(m_random() % 256),
            .modes = {choose_mode(), choose_mode(), choose_mode()},
            .is_file = is_file};
  }

  void RunRequest()
  {
    Place place = ChooseFolder();
    const std::string name = ChooseName();
    const std::string path = Join(place.path, name);
    std::vector<Item>& items = place.folder->items;
    const auto item = std::ranges::find(items, name, &Item::name);
    const bool exists = item != items.end();
    switch (m_random() % 12)
    {
    case 0:
    case 1:
    case 2:
    case 3:
    {
      // (Files in the root folder aren't listed.)
      const bool is_file = place.path != "/" && m_random() % 2 == 0;
      Metadata metadata = MakeMetadata(is_file);
      metadata.uid = 0;
      metadata.gid = 0;
      const ResultCode result =
          is_file ?
              m_file_system->CreateFile(ROOT_USER, 0, path, metadata.attribute, metadata.modes) :
              m_file_system->CreateDirectory(ROOT_USER, 0, path, metadata.attribute,
                                             metadata.modes);
      Expect(result, exists ? ResultCode::AlreadyExists : ResultCode::Success, "creating " + path);
      if (!exists)
        items.insert(items.begin(), {.name = name, .metadata = metadata});
      break;
    }
    case 4:
    case 5:
    {
      const Metadata metadata = MakeMetadata(exists && item->metadata.is_file);
      const ResultCode result = m_file_system->SetMetadata(
          ROOT_USER, path, metadata.uid, metadata.gid, metadata.attribute, metadata.modes);
      if (!exists)
      {
        Expect(result, ResultCode::NotFound, "changing " + path);
        break;
      }
      // A file with something in it keeps its owner.
      const bool keeps_owner =
          item->metadata.is_file && !item->data.empty() && item->metadata.uid != metadata.uid;
      Expect(result, keeps_owner ? ResultCode::FileNotEmpty : ResultCode::Success,
             "changing " + path);
      if (!keeps_owner)
        item->metadata = metadata;
      break;
    }
    case 6:
    case 7:
    {
      if (!exists || !item->metadata.is_file)
        break;
      const auto file = m_file_system->OpenFile(ROOT_USER, 0, path, Mode::ReadWrite);
      Check(file.has_value(), "opening " + path);
      if (!file)
        break;
      const std::string data(m_random() % 300, static_cast<char>('a' + m_random() % 26));
      Check(file->Write(data.data(), data.size()).has_value(), "writing " + path);
      item->data = data + (item->data.size() > data.size() ? item->data.substr(data.size()) : "");
      break;
    }
    case 8:
      Expect(m_file_system->Delete(ROOT_USER, 0, path),
             exists ? ResultCode::Success : ResultCode::NotFound, "deleting " + path);
      if (exists)
        items.erase(item);
      break;
    case 9:
    case 10:
      if (exists)
        Rename(*item, path);
      break;
    case 11:
      if (m_random() % 20 != 0)
        break;
      Expect(m_file_system->Format(ROOT_USER), ResultCode::Success, "deleting everything");
      m_root.items.clear();
      break;
    }
  }

  void Rename(const Item& item, const std::string& path)
  {
    const Item moved = item;
    const Place place = ChooseFolder();
    // Not into itself.
    if ((place.path + '/').starts_with(path + '/'))
      return;
    if (moved.metadata.is_file && place.path == "/")
      return;
    // Nor to where the Wii can't reach everything in it.
    const size_t depth = place.path == "/" ? 0 : std::ranges::count(place.path, '/');
    if (depth + GetNumLevels(moved) > MaxPathDepth)
      return;
    // A file keeps its name when it moves.
    const std::string new_name = moved.metadata.is_file ? moved.name : ChooseName();
    const std::string new_path = Join(place.path, new_name);
    if (new_path == path)
      return;
    const auto target = std::ranges::find(place.folder->items, new_name, &Item::name);
    if (target != place.folder->items.end())
      return;
    Expect(m_file_system->Rename(ROOT_USER, 0, path, new_path), ResultCode::Success,
           "moving " + path + " to " + new_path);
    Erase(path);
    // (That may have moved the folders in memory.)
    Item* folder = &m_root;
    for (size_t start = 1; start < place.path.size();)
    {
      const size_t end = std::min(place.path.find('/', start), place.path.size());
      folder =
          &*std::ranges::find(folder->items, place.path.substr(start, end - start), &Item::name);
      start = end + 1;
    }
    folder->items.insert(folder->items.begin(), moved);
    folder->items.front().name = new_name;
  }

  static size_t GetNumLevels(const Item& item)
  {
    size_t num_levels = 0;
    for (const Item& child : item.items)
      num_levels = std::max(num_levels, GetNumLevels(child));
    return num_levels + 1;
  }

  void Erase(const std::string& path)
  {
    Item* folder = &m_root;
    size_t start = 1;
    for (size_t end; (end = path.find('/', start)) != path.npos; start = end + 1)
      folder = &*std::ranges::find(folder->items, path.substr(start, end - start), &Item::name);
    folder->items.erase(std::ranges::find(folder->items, path.substr(start), &Item::name));
  }

  void Expect(ResultCode result, ResultCode right_result, const std::string& what)
  {
    Check(result == right_result,
          fmt::format("{}: result {} instead of {}", what, static_cast<int>(result),
                      static_cast<int>(right_result)));
  }

  // Without fst.bin, everybody may use everything, and the files are in another order.
  void ExpectDefaults(const std::string& path, Item* folder)
  {
    for (Item& item : folder->items)
    {
      item.metadata = {.modes = {Mode::ReadWrite, Mode::ReadWrite, Mode::ReadWrite},
                       .is_file = item.metadata.is_file};
      // It has a place in the order from now on.
      m_file_system->GetMetadata(ROOT_USER, 0, Join(path, item.name));
      if (!item.metadata.is_file)
        ExpectDefaults(Join(path, item.name), &item);
    }
    std::ranges::reverse(folder->items);
  }

  void CheckFolder(const std::string& path, const Item& folder)
  {
    const auto names = m_file_system->ReadDirectory(ROOT_USER, 0, path);
    Check(names.has_value(), "listing " + path);
    if (!names)
      return;
    Check(std::ranges::equal(*names, folder.items, {}, {}, &Item::name),
          fmt::format("what's in {}: {} instead of {} items, or in another order", path,
                      names->size(), folder.items.size()));
    for (const Item& item : folder.items)
      CheckItem(Join(path, item.name), item);
  }

  void CheckItem(const std::string& path, const Item& item)
  {
    const auto metadata = m_file_system->GetMetadata(ROOT_USER, 0, path);
    Check(metadata && metadata->uid == item.metadata.uid && metadata->gid == item.metadata.gid &&
              metadata->attribute == item.metadata.attribute &&
              metadata->modes == item.metadata.modes &&
              metadata->is_file == item.metadata.is_file && metadata->size == item.data.size(),
          "the owner, modes or size of " + path);
    if (!item.metadata.is_file)
    {
      CheckFolder(path, item);
      return;
    }
    const auto file = m_file_system->OpenFile(ROOT_USER, 0, path, Mode::Read);
    std::string data(item.data.size(), '\0');
    Check(file && file->Read(data.data(), data.size()) && data == item.data,
          "the contents of " + path);
  }

  Random m_random;
  const std::string m_folder;
  std::unique_ptr<HostFileSystem> m_file_system;
  Item m_root{.name = "/", .metadata = {.is_file = false}};
};

// How often fst.bin is written, and when.
void TestTime(const std::string& folder)
{
  const std::string path = folder + "/fst.bin";
  const auto read = [&path] {
    std::string contents;
    File::ReadFileToString(path, contents);
    return contents;
  };
  HostFileSystem file_system(folder);
  const auto create = [&file_system](int i) {
    file_system.CreateFile(ROOT_USER, 0, fmt::format("/file{}", i), 0,
                           {Mode::Read, Mode::Read, Mode::Read});
  };

  create(0);
  Check(!File::Exists(path), "It has to wait for more changes");
  for (int i = 0; i < 200 && !File::Exists(path); ++i)
    std::this_thread::sleep_for(10ms);
  std::this_thread::sleep_for(50ms);
  const std::string first = read();
  Check(!first.empty(), "It has to write the file while it's in use, too");

  // Changes that come one after the other.
  std::string last = first;
  int num_files = 0;
  for (int i = 1; i <= 300; ++i)
  {
    create(i);
    std::this_thread::sleep_for(10ms);
    if (const std::string contents = read(); !contents.empty() && contents != last)
    {
      last = contents;
      ++num_files;
    }
  }
  Check(num_files >= 1 && num_files <= 2,
        fmt::format("{} files in 3 seconds, instead of one every 2 seconds", num_files));
  std::this_thread::sleep_for(500ms);
  Check(read().size() > last.size(), "The last changes are missing");
}

// A change that comes while the file is being written.
void TestLateChange(const std::string& folder)
{
  constexpr size_t LARGE_SIZE = 32 * 1024 * 1024;
  std::vector<std::thread> threads;
  for (int i = 0; i < 6; ++i)
  {
    threads.emplace_back([i, path = fmt::format("{}/large{}", folder, i)] {
      {
        Common::CTR::BackgroundFile file(path);
        file.Replace(std::vector<u8>(LARGE_SIZE));
        std::this_thread::sleep_for(302ms + i * 4ms);
        file.Replace({1, 2, 3});
      }
      Check(File::GetSize(path) == 3, "The change that came late is missing");
    });
  }
  for (std::thread& thread : threads)
    thread.join();
}
}  // namespace

int main(int argc, char** argv)
{
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  Common::RegisterMsgAlertHandler([](const char*, const char* text, bool, Common::MsgType) {
    Check(false, std::string("message: ") + text);
    return true;
  });
  const std::string folder = "/tmp/dolphin3ds-tests/nand";
  if (argc == 2 && std::string_view(argv[1]) == "time")
  {
    std::filesystem::remove_all(folder);
    TestTime(folder);
    TestLateChange(folder);
  }
  else if (argc == 3)
  {
    const u32 seed = std::strtoul(argv[1], nullptr, 0);
    const int count = std::atoi(argv[2]);
    for (int i = 0; i < count; ++i)
    {
      const std::string session_folder = fmt::format("{}{}", folder, seed);
      std::filesystem::remove_all(session_folder);
      const int num_failures = s_num_failures;
      Session(seed + i, session_folder).Run();
      if (s_num_failures != num_failures)
        std::printf("(seed %u)\n", seed + i);
    }
  }
  else
  {
    std::printf("nand SEED COUNT, or nand time\n");
    return 2;
  }
  std::printf("%d failures\n", s_num_failures.load());
  return s_num_failures == 0 ? 0 : 1;
}
