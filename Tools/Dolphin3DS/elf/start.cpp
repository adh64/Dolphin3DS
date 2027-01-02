// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Runs the finished 3DS build from its first instruction to the list of games, through what it does
// before a Wii game starts, and out again, with an SD card that something may be wrong with. The
// app's own memory management, locks, threads and file functions are part of that. Only the
// services of the 3DS are stand-ins.
//
//   start ELF CIA first              the first start, with only games on the SD card
//   start ELF CIA second             another start, with folders that nothing uses
//   start ELF CIA slow               each request to the SD card takes ten times as long
//   start ELF CIA damaged            Dolphin's files on the SD card have become nonsense
//   start ELF CIA write-protected    the settings of the emulated Wii can't be opened for writing
//   start ELF CIA full               writing fails
//   start ELF CIA full-silently      writing stores nothing, but says that everything is all right
//   start ELF CIA stuck              the SD card never answers when a certain file gets opened
//
// In all of them, the SD card doesn't answer either when a folder is deleted while it's open. (What
// a user has reported looks like that.)
//
// With LOG=1, it prints each request to the SD card.
#include <cmath>
#include <deque>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

#include "app/discs.h"
#include "guest.h"
#include "kernel.h"

namespace
{
namespace fs = std::filesystem;

struct Card
{
  // For an average request.
  double request_ms = 3;
  bool is_full = false;
  bool loses_writes = false;
  // Parts of paths.
  std::string write_protected_file{};
  std::string stuck_file{};
};

int s_num_failures = 0;

void Check(bool is_right, const std::string& what)
{
  if (is_right)
    return;
  std::printf("FAILED: %s\n", what.c_str());
  ++s_num_failures;
}

// The functions of libctru that ask the 3DS for files on the SD card (a folder on the PC), and for
// the RomFS in the CIA.
class FileService
{
public:
  FileService(Guest& guest, Kernel& kernel, const fs::path& cia, const Card& card)
      : m_guest(guest), m_cpu(guest.cpu), m_kernel(kernel), m_card(card)
  {
    OpenRomfs(cia);
    Replace("FSUSER_OpenArchive", [this] {
      m_cpu.Write<u64>(m_cpu.r[0], 1);
      return OK;
    });
    Replace("FSUSER_IsSdmcWritable", [this] {
      m_cpu.Write<u8>(m_cpu.r[0], 1);
      return OK;
    });
    Replace("FSUSER_OpenFile", [this] { return OpenFile(ReadStackPath(), Argument(3)); });
    Replace("FSUSER_OpenFileDirectly", [this] {
      m_cpu.Write<u32>(m_cpu.r[0], AddFile(m_romfs));
      return OK;
    });
    Replace("FSUSER_CreateFile", [this] {
      const fs::path path = ReadSplitPath();
      if (fs::exists(path))
        return ALREADY_EXISTS;
      const int fd = open(path.c_str(), O_CREAT | O_RDWR, 0644);
      if (fd < 0)
        return NOT_FOUND;
      close(fd);
      return OK;
    });
    Replace("FSUSER_DeleteFile",
            [this] { return unlink(ReadSplitPath().c_str()) == 0 ? OK : NOT_FOUND; });
    Replace("FSUSER_CreateDirectory", [this] {
      const fs::path path = ReadSplitPath();
      if (fs::exists(path))
        return ALREADY_EXISTS;
      return mkdir(path.c_str(), 0755) == 0 ? OK : NOT_FOUND;
    });
    Replace("FSUSER_DeleteDirectory", [this] {
      const fs::path path = ReadSplitPath();
      for (const auto& [handle, folder] : m_folders)
      {
        if (folder.path == path)
          m_kernel.Sleep(1e6);
      }
      return rmdir(path.c_str()) == 0 ? OK : NOT_A_FILE;
    });
    for (const char* const name : {"FSUSER_RenameFile", "FSUSER_RenameDirectory"})
    {
      Replace(name, [this] {
        const fs::path from = ReadSplitPath(), to = ReadPath(Argument(4), Argument(5), Argument(6));
        if (fs::exists(to))
          return ALREADY_EXISTS;
        return rename(from.c_str(), to.c_str()) == 0 ? OK : NOT_FOUND;
      });
    }
    Replace("FSUSER_OpenDirectory", [this] {
      const fs::path path = ReadStackPath();
      if (!fs::exists(path))
        return NOT_FOUND;
      if (!fs::is_directory(path))
        return NOT_A_FILE;
      const auto range = fs::directory_iterator(path);
      m_cpu.Write<u32>(m_cpu.r[0], ++m_last_handle);
      m_folders[m_last_handle] = {.path = path, .entries = {begin(range), end(range)}};
      return OK;
    });
    Replace("FSDIR_Read", [this] { return ReadFolder(); });
    Replace("FSDIR_Close", [this] {
      m_folders.erase(m_cpu.r[0]);
      return OK;
    });
    Replace("FSFILE_Read", [this] {
      const File& file = m_files.at(m_cpu.r[0]);
      const u64 offset = static_cast<u64>(m_cpu.r[3]) << 32 | m_cpu.r[2];
      const u64 size = offset < GetSize(file) ? GetSize(file) - offset : 0;
      const ssize_t length = pread(file.fd, m_cpu.mem + Argument(0),
                                   std::min<u64>(Argument(1), size), file.start + offset);
      m_cpu.Write<u32>(m_cpu.r[1], static_cast<u32>(std::max<ssize_t>(length, 0)));
      return OK;
    });
    Replace("FSFILE_Write", [this] {
      m_cpu.Write<u32>(m_cpu.r[1], 0);
      if (m_card.is_full)
        return NO_SPACE;
      if (m_card.loses_writes)
        return OK;
      const u64 offset = static_cast<u64>(m_cpu.r[3]) << 32 | m_cpu.r[2];
      const ssize_t length =
          pwrite(m_files.at(m_cpu.r[0]).fd, m_cpu.mem + Argument(0), Argument(1), offset);
      m_cpu.Write<u32>(m_cpu.r[1], static_cast<u32>(std::max<ssize_t>(length, 0)));
      return OK;
    });
    Replace("FSFILE_GetSize", [this] {
      m_cpu.Write<u64>(m_cpu.r[1], GetSize(m_files.at(m_cpu.r[0])));
      return OK;
    });
    Replace("FSFILE_SetSize", [this] {
      const u64 size = static_cast<u64>(m_cpu.r[3]) << 32 | m_cpu.r[2];
      return ftruncate(m_files.at(m_cpu.r[0]).fd, size) == 0 ? OK : NOT_FOUND;
    });
    Replace("FSFILE_Flush", [] { return OK; });
    Replace("FSFILE_Close", [this] {
      const auto file = m_files.find(m_cpu.r[0]);
      if (file->second.fd != m_romfs.fd)
        close(file->second.fd);
      m_files.erase(file);
      return OK;
    });
  }

  u32 GetNumRequests() const { return m_num_requests; }

private:
  static constexpr u32 OK = 0;
  static constexpr u32 NOT_FOUND = 0xC8804478;
  static constexpr u32 NOT_A_FILE = 0xC92044FA;
  static constexpr u32 ALREADY_EXISTS = 0xC82044BE;
  static constexpr u32 NOT_ALLOWED = 0xC92044E6;
  static constexpr u32 NO_SPACE = 0xC86044D2;

  struct File
  {
    int fd = -1;
    u64 start = 0;
    // Of a part of a file on the PC.
    std::optional<u64> size{};
  };

  struct Folder
  {
    fs::path path;
    // Those that the app hasn't read yet.
    std::deque<fs::directory_entry> entries;
  };

  static u64 GetSize(const File& file)
  {
    struct stat info
    {
    };
    fstat(file.fd, &info);
    return file.size.value_or(info.st_size);
  }

  u32 AddFile(const File& file)
  {
    m_files[++m_last_handle] = file;
    return m_last_handle;
  }

  void Replace(const std::string& name, std::function<u32()> function)
  {
    m_guest.HookAll(name, [this, name, function = std::move(function)](Arm&) {
      ++m_num_requests;
      const double factor = 0.2 + 1.6 * (m_kernel.GetRandom() % 1000) / 1000;
      m_kernel.Sleep(m_card.request_ms / 1000 * factor);
      m_path.clear();
      m_cpu.r[0] = function();
      static const bool s_log = std::getenv("LOG");
      if (s_log)
      {
        std::printf("%8.4f %08x %s %s\n", m_kernel.GetSeconds(), m_cpu.r[0], name.c_str(),
                    m_path.c_str());
      }
    });
  }

  u32 Argument(u32 index) const { return m_cpu.Read<u32>(m_cpu.r[13] + 4 * index); }

  fs::path ReadPath(u32 type, u32 size, u32 data) const
  {
    constexpr u32 UTF16 = 4;
    std::string path;
    if ((type & 0xFF) == UTF16)
    {
      for (u32 i = 0; i + 1 < size && m_cpu.Read<u16>(data + i) != 0; i += 2)
        path += static_cast<char>(m_cpu.Read<u16>(data + i));
    }
    m_path += ' ' + path;
    return m_guest.sd_root + path;
  }
  fs::path ReadStackPath() const { return ReadPath(Argument(0), Argument(1), Argument(2)); }
  // One that starts in registers and ends on the stack.
  fs::path ReadSplitPath() const { return ReadPath(m_cpu.r[2], m_cpu.r[3], Argument(0)); }

  u32 OpenFile(const fs::path& path, u32 flags)
  {
    constexpr u32 WRITE = 2, CREATE = 4;
    const auto is_special = [&path](const std::string& part) {
      return !part.empty() && path.string().contains(part);
    };
    if (is_special(m_card.stuck_file))
      m_kernel.Sleep(1e6);
    if (fs::is_directory(path))
      return NOT_A_FILE;
    if ((flags & WRITE) != 0 && is_special(m_card.write_protected_file))
      return NOT_ALLOWED;
    const int fd = open(
        path.c_str(),
        ((flags & WRITE) != 0 ? O_RDWR : O_RDONLY) | ((flags & CREATE) != 0 ? O_CREAT : 0), 0644);
    if (fd < 0)
      return NOT_FOUND;
    m_cpu.Write<u32>(m_cpu.r[0], AddFile({.fd = fd}));
    return OK;
  }

  u32 ReadFolder()
  {
    constexpr u32 ENTRY_SIZE = 0x228, ATTRIBUTES = 0x21C, FILE_SIZE = 0x220;
    std::deque<fs::directory_entry>& folder = m_folders.at(m_cpu.r[0]).entries;
    const u32 max_entries = m_cpu.r[2];
    u32 num_entries = 0;
    for (; num_entries < max_entries && !folder.empty(); ++num_entries)
    {
      const fs::directory_entry entry = folder.front();
      folder.pop_front();
      const u32 address = m_cpu.r[3] + num_entries * ENTRY_SIZE;
      std::memset(m_cpu.mem + address, 0, ENTRY_SIZE);
      const std::string name = entry.path().filename().string();
      for (size_t i = 0; i < name.size(); ++i)
        m_cpu.Write<u16>(address + 2 * static_cast<u32>(i), static_cast<u8>(name[i]));
      m_cpu.Write<u32>(address + ATTRIBUTES, entry.is_directory() ? 1 : 0);
      m_cpu.Write<u64>(address + FILE_SIZE, entry.is_directory() ? 0 : entry.file_size());
    }
    m_cpu.Write<u32>(m_cpu.r[1], num_entries);
    return OK;
  }

  // The app gets the part of its RomFS that the files are in, without the checksums.
  void OpenRomfs(const fs::path& cia)
  {
    const int fd = open(cia.c_str(), O_RDONLY);
    const auto read = [fd](u64 offset) {
      u32 value = 0;
      if (pread(fd, &value, sizeof(value), static_cast<off_t>(offset)) != sizeof(value))
        value = 0;
      return value;
    };
    const auto align = [](u64 offset) { return (offset + 63) & ~u64(63); };
    // The header, certificates, ticket and title metadata come before the app.
    u64 app = align(read(0));
    for (const u32 size : {8, 12, 16})
      app = align(app + read(size));
    constexpr u32 NCCH = 0x4843434E, IVFC = 0x43465649, BLOCK = 0x200, FILES = 0x1000;
    const u64 romfs = app + u64(read(app + 0x1B0)) * BLOCK;
    if (read(app + 0x100) != NCCH || read(romfs) != IVFC)
    {
      std::printf("%s has no RomFS that this can read\n", cia.c_str());
      std::exit(1);
    }
    m_romfs = {.fd = fd,
               .start = romfs + FILES,
               .size = static_cast<u64>(read(romfs + 0x44 + 4)) << 32 | read(romfs + 0x44)};
  }

  Guest& m_guest;
  Arm& m_cpu;
  Kernel& m_kernel;
  const Card m_card;
  File m_romfs;
  std::map<u32, File> m_files;
  std::map<u32, Folder> m_folders;
  u32 m_last_handle = 0x1000;
  u32 m_num_requests = 0;
  // For the log.
  mutable std::string m_path;
};

// How long something took, and how often it asked for something on the SD card.
struct Use
{
  double seconds = 0;
  u32 num_requests = 0;
};

struct Result
{
  // Whether main() has returned 0.
  bool has_ended = false;
  // Until the list of games was there, and from then on until a Wii game would have started.
  // Nothing if it hasn't come to that.
  std::optional<Use> list{};
  std::optional<Use> game{};
  // The longest time until something moved on the bottom screen while the app started.
  double longest_still = 0;
  // Whether a page came up that tells what the app is waiting for.
  bool has_shown_details = false;
  std::vector<std::string> errors{};
};

Result RunApp(const char* elf, const char* cia, const std::string& sd_card, const Card& card,
              double time_limit)
{
  const auto guest = std::make_unique<Guest>();
  Guest& g = *guest;
  g.sd_root = sd_card;
  g.Load(elf, Guest::Library::Own);
  Kernel kernel(g, 1);
  const FileService files(g, kernel, cia, card);
  Result result;
  double last_picture = 0;
  // What has been used since `start`.
  const auto get_use = [&](const Use& start = {}) {
    return Use{.seconds = kernel.GetSeconds() - start.seconds,
               .num_requests = files.GetNumRequests() - start.num_requests};
  };

  // The screens.
  const auto return_0 = [](Arm& a) { a.r[0] = 0; };
  g.HookAll("gspInit", return_0);
  g.HookAll("GSPGPU_SetLcdForceBlack", return_0);
  g.HookAll("GSPGPU_FlushDataCache", return_0);
  g.HookAll("gspWaitForEvent", [&kernel](Arm&) {
    constexpr double FRAME_TIME = 1 / 59.83;
    kernel.Sleep(FRAME_TIME - std::fmod(kernel.GetSeconds(), FRAME_TIME));
  });
  g.HookAll("gspPresentBuffer", [&](Arm& a) {
    constexpr u32 BOTTOM = 1;
    if (a.r[0] == BOTTOM)
    {
      const double now = kernel.GetSeconds();
      if (!result.list)
        result.longest_still = std::max(result.longest_still, now - last_picture);
      last_picture = now;
    }
    a.r[0] = 0;
  });

  // The buttons: only A, for each error.
  size_t num_answered_errors = 0;
  g.HookAll("hidKeysDown", [&](Arm& a) {
    a.r[0] = result.errors.size() > num_answered_errors ? 1 : 0;
    num_answered_errors = result.errors.size();
  });
  for (const char* const name : {"hidScanInput", "hidKeysHeld", "hidKeysDownRepeat"})
    g.HookAll(name, return_0);
  for (const char* const name : {"hidCircleRead", "hidTouchRead"})
    g.HookAll(name, [](Arm& a) { a.Write<u32>(a.r[0], 0); });

  // The system. The user closes the app at the end.
  g.HookAll("aptMainLoop", [&](Arm& a) { a.r[0] = !result.game; });
  g.HookAll("aptShouldClose", return_0);
  g.HookAll("APT_CheckNew3DS", [](Arm& a) {
    a.Write<u8>(a.r[0], 1);
    a.r[0] = 0;
  });
  g.HookAll("osSetSpeedupEnable", return_0);
  g.HookAll("osGetMemRegionSize", [](Arm& a) { a.r[0] = 178 << 20; });
  g.HookAll("osGetTime", [&kernel](Arm& a) {
    const u64 time = 3'900'000'000'000 + static_cast<u64>(kernel.GetSeconds() * 1000);
    a.r[0] = static_cast<u32>(time);
    a.r[1] = static_cast<u32>(time >> 32);
  });

  // What the app does.
  for (const char* const name :
       {"Dolphin3DS::UI::DrawGameList(", "Dolphin3DS::UI::DrawNoGamesPage("})
  {
    kernel.Watch(g.Find(name), [&](Arm&) {
      if (!result.list)
        result.list = get_use();
    });
  }
  kernel.Watch(g.Find("Dolphin3DS::CodeInfo::DescribeCalls"),
               [&](Arm&) { result.has_shown_details = true; });
  kernel.Watch(g.Find("Dolphin3DS::Menu::ShowMessage("), [&](Arm& a) {
    // The title, a std::string_view.
    result.errors.emplace_back(reinterpret_cast<const char*>(a.mem + a.r[1]), a.r[0]);
  });

  // What happens until a Wii game starts. These functions run one after the other in the place of
  // the app's next call of aptMainLoop(). The game itself doesn't run here.
  struct Function
  {
    u32 address;
    std::array<u32, 3> arguments{};
  };
  // An empty WindowSystemInfo, or an empty std::function.
  constexpr u32 EMPTY = Guest::TLS + 0xFF00;
  constexpr u32 META_LAYER = 7;
  std::deque<Function> functions{
      {g.Find("(anonymous namespace)::PrepareForGames("), {EMPTY}},
      {g.Find("Core::BackupWiiSettings(")},
      {g.Find("ConfigLoaders::SaveToSYSCONF("), {META_LAYER, 0, EMPTY}},
  };
  const size_t num_functions = functions.size();
  u32 return_address = 0;
  Use before_game;
  const auto call_next = [&](Arm& a) {
    if (functions.empty())
    {
      if (!result.game)
        result.game = get_use(before_game);
      return;
    }
    // PrepareForGames() returns whether everything is there.
    if (functions.size() == num_functions - 1)
      Check((a.r[0] & 0xFF) == 1, "Everything has to be there for games");
    std::ranges::copy(functions.front().arguments, a.r);
    a.r[14] = return_address;
    a.r[15] = functions.front().address;
    functions.pop_front();
  };
  kernel.Watch(g.Symbol("aptMainLoop"), [&](Arm& a) {
    if (!result.list || return_address != 0)
      return;
    before_game = get_use();
    return_address = a.r[14];
    kernel.Watch(return_address, call_next);
    call_next(a);
  });

  u32 exit_code = 1;
  result.has_ended = kernel.StartProgram() &&
                     kernel.Call(g.Symbol("main"), time_limit, &exit_code) && exit_code == 0;
  const auto print = [](const char* what, const std::optional<Use>& use) {
    if (use)
      std::printf("%s: %.3f s, %u requests to the SD card\n", what, use->seconds,
                  use->num_requests);
    else
      std::printf("%s: never came\n", what);
  };
  print("list of games", result.list);
  print("a Wii game", result.game);
  std::printf("%u requests in total, up to %.2f s without a new picture\n", files.GetNumRequests(),
              result.longest_still);
  for (const std::string& error : result.errors)
    std::printf("error: %s\n", error.c_str());
  return result;
}

void Write(const fs::path& path, const std::string& contents)
{
  fs::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << contents;
}
}  // namespace

int main(int argc, char** argv)
{
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  if (argc != 4)
  {
    std::printf("Usage: start ELF CIA first|second|slow|damaged|write-protected|full|"
                "full-silently|stuck\n");
    return 1;
  }
  const std::string name = argv[3];
  const fs::path sd_card = fs::temp_directory_path() / "dolphin3ds-tests" / ("start-" + name);
  const fs::path root = sd_card / "3ds/Dolphin";
  fs::remove_all(sd_card);
  fs::create_directories(sd_card);
  const auto run = [&](const Card& card, double time_limit) {
    return RunApp(argv[1], argv[2], sd_card.string(), card, time_limit);
  };

  Discs::MakeGameCubeDisc(
      root / "Games/one.iso",
      {.game_id = "GSNE8P", .internal_name = "ONE", .title = "One", .maker = "Nobody", .hue = 1});
  Discs::MakeWiiDisc(
      root / "Games/two.iso",
      {.game_id = "SB4E01", .internal_name = "TWO", .title = "Two", .maker = "Nobody", .hue = 2});

  const auto check = [](const Result& result, double time_limit, u32 max_requests) {
    Check(result.has_ended && result.list && result.game,
          "The app has to get to the list of games, to a game, and to its end");
    if (result.list)
    {
      Check(result.list->seconds < time_limit, "The list of games has to be there in time");
      Check(result.list->num_requests <= max_requests,
            "The list of games has to be there without asking the SD card so often");
    }
    // (A short start doesn't show anything on the bottom screen.)
    Check(result.longest_still < 0.7, "Something has to move all the time");
  };
  // All the others need the files of an earlier start.
  const Result first = run({}, 60);
  check(first, 1, 100);
  Check(first.errors.empty() && !first.has_shown_details, "There's nothing wrong");
  for (const char* const file : {"Config/Dolphin.ini", "Config/GCPadNew.ini", "Cache/GameList.bin",
                                 "Saves/Wii/shared2/sys/SYSCONF", "Saves/Wii/fst.bin"})
  {
    Check(fs::exists(root / file) && fs::file_size(root / file) != 0,
          std::string(file) + " is missing");
  }
  // Games for the Wii leave this behind.
  fs::create_directories(root / "Saves/Wii/tmp/sys");
  if (name == "second")
  {
    for (const char* const folder : {"Cache/Dump/Audio", "Load/Textures", "Saves/States"})
      fs::create_directories(root / folder);
    Write(root / "Load/GraphicMods/mod.json", "Something");
    Write(root / "Cache/Logs/dolphin.log", "The last session");
    const Result result = run({}, 60);
    check(result, 0.5, 40);
    Check(result.errors.empty() && !result.has_shown_details, "There's nothing wrong");
    for (const char* const folder : {"Cache/Dump", "Load/Textures", "Saves/States"})
      Check(!fs::exists(root / folder), std::string(folder) + " is still there");
    Check(fs::exists(root / "Load/GraphicMods/mod.json"), "A file of the user is gone");
    Check(!fs::exists(root / "Cache/Logs/dolphin.log"),
          "The log of the last session is still there");
  }
  else if (name == "slow")
  {
    check(run({.request_ms = 30}, 100), 5, 40);
  }
  else if (name == "damaged")
  {
    for (const char* const file : {"Saves/Wii/shared2/sys/SYSCONF", "Saves/Wii/fst.bin",
                                   "Config/Dolphin.ini", "Config/GCPadNew.ini"})
    {
      Write(root / file, std::string(fs::file_size(root / file), '\xFF'));
    }
    check(run({}, 60), 1, 100);
  }
  else if (name == "write-protected")
  {
    check(run({.write_protected_file = "SYSCONF"}, 60), 0.5, 40);
  }
  else if (name == "full" || name == "full-silently")
  {
    // So that there's something to write.
    fs::remove(root / "Config/Dolphin.ini");
    const Result result = run({.is_full = name == "full", .loses_writes = name != "full"}, 60);
    check(result, 1, 100);
    Check(result.errors == std::vector<std::string>{"The SD card is full"},
          "The app has to say that the SD card is full");
  }
  else if (name == "stuck")
  {
    const Result result = run({.stuck_file = "GCPadNew.ini"}, 20);
    Check(!result.has_ended && !result.list, "The app can't get any further");
    Check(result.longest_still < 0.7, "Something has to move all the time");
    Check(result.has_shown_details, "The app has to say what it's waiting for");
  }
  else if (name != "first")
  {
    Check(false, "There's no test with this name");
  }
  std::printf("%d failures\n", s_num_failures);
  return s_num_failures == 0 ? 0 : 1;
}
