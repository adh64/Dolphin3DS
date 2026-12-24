// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Loads a compiled 3DS program for function-level tests: symbols, a main thread, a heap and files
// mapped to a folder on the PC. See arm.h.
#pragma once

#include <algorithm>
#include <cxxabi.h>
#include <elf.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <sys/stat.h>
#include <unistd.h>

#include "arm.h"

class Guest
{
public:
  Arm cpu;
  std::map<std::string, u32> symbols;              // mangled name -> address
  std::vector<std::pair<u32, std::string>> table;  // functions by address, mangled
  std::string sd_root, romfs_root = ROMFS_DIRECTORY;
  u32 heap_next = 0x20000000;
  static constexpr u32 HEAP_END = 0x30000000;
  static constexpr u32 STACK_TOP = 0x10000000;
  static constexpr u32 TLS = 0x1FF80000;
  std::map<u32, std::vector<u32>> free_lists;
  u64 allocations = 0, allocated_bytes = 0;
  bool verbose = false;

  static std::string Demangle(const std::string& name)
  {
    int status = 0;
    char* text = abi::__cxa_demangle(name.c_str(), nullptr, nullptr, &status);
    std::string result = status == 0 ? text : name;
    std::free(text);
    return result;
  }

  std::string Where(u32 address) const
  {
    auto it =
        std::upper_bound(table.begin(), table.end(), std::make_pair(address, std::string("\x7f")));
    if (it == table.begin())
      return "?";
    --it;
    char offset[16];
    std::snprintf(offset, sizeof(offset), "+%X", address - it->first);
    return Demangle(it->second).substr(0, 120) + offset;
  }

  // Finds a function by the start of its demangled name.
  u32 Find(const std::string& prefix) const
  {
    for (const auto& [address, name] : table)
    {
      if (name == prefix || Demangle(name).rfind(prefix, 0) == 0)
        return address;
    }
    std::printf("symbol not found: %s\n", prefix.c_str());
    std::exit(1);
  }
  u32 Symbol(const std::string& name) const
  {
    const auto it = symbols.find(name);
    if (it != symbols.end())
      return it->second;
    std::printf("symbol not found: %s\n", name.c_str());
    std::exit(1);
  }

  // Whether the program uses its own memory management and file functions, or the ones in here.
  // Its own need the whole system (see kernel.h).
  enum class Library
  {
    Replaced,
    Own,
  };

  void Load(const char* path, Library library = Library::Replaced)
  {
    std::ifstream file(path, std::ios::binary);
    std::vector<char> data((std::istreambuf_iterator<char>(file)), {});
    const auto* eh = reinterpret_cast<const Elf32_Ehdr*>(data.data());
    const auto* ph = reinterpret_cast<const Elf32_Phdr*>(data.data() + eh->e_phoff);
    for (int i = 0; i < eh->e_phnum; ++i)
    {
      if (ph[i].p_type != PT_LOAD)
        continue;
      std::memcpy(cpu.mem + ph[i].p_vaddr, data.data() + ph[i].p_offset, ph[i].p_filesz);
      cpu.ranges.push_back({ph[i].p_vaddr, (ph[i].p_vaddr + ph[i].p_memsz + 4095) & ~4095u,
                            (ph[i].p_flags & PF_W) != 0});
    }
    const auto* sh = reinterpret_cast<const Elf32_Shdr*>(data.data() + eh->e_shoff);
    for (int i = 0; i < eh->e_shnum; ++i)
    {
      if (sh[i].sh_type != SHT_SYMTAB)
        continue;
      const char* strings = data.data() + sh[sh[i].sh_link].sh_offset;
      const auto* sym = reinterpret_cast<const Elf32_Sym*>(data.data() + sh[i].sh_offset);
      for (u32 k = 0; k < sh[i].sh_size / sizeof(Elf32_Sym); ++k)
      {
        const std::string name = strings + sym[k].st_name;
        if (name.empty() || name[0] == '$' || ELF32_ST_TYPE(sym[k].st_info) == STT_TLS)
          continue;
        symbols.emplace(name, sym[k].st_value);
        if (ELF32_ST_TYPE(sym[k].st_info) == STT_FUNC)
          table.emplace_back(sym[k].st_value, name);
      }
    }
    std::sort(table.begin(), table.end());
    cpu.ranges.push_back({STACK_TOP - 0x200000, STACK_TOP, true});
    cpu.ranges.push_back({TLS, TLS + 0x1000, true});
    cpu.ranges.push_back({heap_next, HEAP_END, true});
    cpu.r[13] = STACK_TOP - 64;
    cpu.tls_register = TLS;
    cpu.on_fail = [this](Arm& arm, const std::string& what) { Report(arm, what); };
    cpu.svc = [this](Arm& arm, u32 number) { SystemCall(arm, number); };
    HookAll("abort", [](Arm& a) { a.Fail("abort()"); });
    HookAll("_exit", [](Arm& a) { a.Fail("_exit()"); });
    if (library == Library::Replaced)
      InstallHooks();
  }

  // Replaces all functions with this name. (Compilers can make several versions of one.)
  void HookAll(const std::string& name, const std::function<void(Arm&)>& function)
  {
    for (const auto& [address, function_name] : table)
    {
      if (function_name == name || function_name.starts_with(name + '.'))
        cpu.Hook(address, function);
    }
  }

  void Report(Arm& arm, const std::string& what)
  {
    std::printf("FAILED: %s\n", what.c_str());
    for (int i = 0; i < 16; ++i)
      std::printf("r%-2d %08X%s", i, arm.r[i], i % 8 == 7 ? "\n" : " ");
    std::printf("  lr %s\n", Where(arm.r[14]).c_str());
    std::string last;
    for (u32 i = 64; i-- > 0;)
    {
      const u32 pc = arm.trace_ring[(arm.trace_pos - 1 - i) & 63];
      const std::string where = Where(pc);
      if (where.substr(0, where.rfind('+')) != last)
        std::printf("  %08X %s\n", pc, where.c_str());
      last = where.substr(0, where.rfind('+'));
    }
    std::printf("stack:\n");
    int shown = 0;
    for (u32 a = arm.r[13] & ~3u; a < STACK_TOP - 64 && shown < 24; a += 4)
    {
      const u32 v = arm.Read<u32>(a);
      if (v >= 0x100000 && v < table.back().first && (v & 3) == 0 && !table.empty())
      {
        const u32 before = arm.Read<u32>(v - 4);
        if ((before & 0x0F000000) == 0x0B000000 || (before & 0x0FFFFFF0) == 0x012FFF30)
        {
          std::printf("  %08X %s\n", v, Where(v).c_str());
          ++shown;
        }
      }
    }
  }

  u32 Allocate(u32 size, u32 align = 8)
  {
    ++allocations;
    allocated_bytes += size;
    align = std::max(align, 8u);
    const u32 rounded = (std::max(size, 8u) + 7) & ~7u;
    if (align == 8)
    {
      auto& list = free_lists[rounded];
      if (!list.empty())
      {
        const u32 a = list.back();
        list.pop_back();
        return a;
      }
    }
    u32 a = (heap_next + 8 + align - 1) & ~(align - 1);
    if (u64(a) + rounded > HEAP_END)
      return 0;
    heap_next = a + rounded;
    cpu.Write<u32>(a - 8, rounded);
    return a;
  }
  void Free(u32 a)
  {
    if (!a)
      return;
    free_lists[cpu.Read<u32>(a - 8)].push_back(a);
  }

  // An empty SD card. Programs that run at the same time need a different `name` each.
  void MakeSdCard(const std::string& name)
  {
    sd_root = (std::filesystem::temp_directory_path() / "dolphin3ds-tests" / name).string();
    std::filesystem::remove_all(sd_root);
    std::filesystem::create_directories(sd_root + "/3ds/Dolphin/Config");
  }

  std::string HostPath(std::string path) const
  {
    if (path.rfind("sdmc:", 0) == 0)
      return sd_root + path.substr(5);
    if (path.rfind("romfs:", 0) == 0)
      return romfs_root + path.substr(6);
    return sd_root + "/" + path;
  }

  // Calls a function that takes no `this`, with a std::string built in guest memory.
  u32 MakeString(const std::string& text)
  {
    const u32 object = Allocate(24);
    const u32 data = text.size() < 16 ? object + 8 : Allocate(u32(text.size()) + 1);
    std::memcpy(cpu.mem + data, text.c_str(), text.size() + 1);
    cpu.Write<u32>(object, data);
    cpu.Write<u32>(object + 4, u32(text.size()));
    if (text.size() >= 16)
      cpu.Write<u32>(object + 8, u32(text.size()));
    return object;
  }
  std::string ReadString(u32 object) const
  {
    return std::string(reinterpret_cast<const char*>(cpu.mem + cpu.Read<u32>(object)),
                       cpu.Read<u32>(object + 4));
  }

  void SetUpMainThread()
  {
    // ThreadVars of libctru: magic, thread, reent, thread-local storage.
    const u32 reent = symbols.count("_impure_data") ? symbols["_impure_data"] : Allocate(512);
    const u32 tls_start = Symbol("__tls_start");
    // As __system_initSyscalls does: the initial values of the main thread's variables.
    const u32 values = Symbol("__tdata_lma"), values_end = Symbol("__tdata_lma_end");
    std::memcpy(cpu.mem + tls_start, cpu.mem + values, values_end - values);
    cpu.Write<u32>(TLS, 0x21545624);
    cpu.Write<u32>(TLS + 4, 0);
    cpu.Write<u32>(TLS + 8, reent);
    cpu.Write<u32>(TLS + 12, tls_start - 8);
  }

  void SetErrno(u32 reent, int host_errno)
  {
    // The usual numbers agree between newlib and Linux for the ones that matter here.
    cpu.Write<u32>(reent, u32(host_errno));
  }

private:
  void HookName(const char* name, std::function<void(Arm&)> function)
  {
    const auto it = symbols.find(name);
    if (it != symbols.end())
      cpu.Hook(it->second, std::move(function));
  }

  void WriteStat(u32 buffer, const struct stat& st)
  {
    std::memset(cpu.mem + buffer, 0, 96);
    cpu.Write<u32>(buffer + 8, S_ISDIR(st.st_mode) ? 0x41FF : 0x81FF);
    cpu.Write<u64>(buffer + 24, u64(st.st_size));
    cpu.Write<u32>(buffer + 80, 1024);
  }

  void InstallHooks()
  {
    HookName("malloc", [this](Arm& a) { a.r[0] = Allocate(a.r[0]); });
    HookName("_malloc_r", [this](Arm& a) { a.r[0] = Allocate(a.r[1]); });
    HookName("__wrap_malloc", [this](Arm& a) { a.r[0] = Allocate(a.r[0]); });
    HookName("__wrap__malloc_r", [this](Arm& a) { a.r[0] = Allocate(a.r[1]); });
    HookName("free", [this](Arm& a) { Free(a.r[0]); });
    HookName("_free_r", [this](Arm& a) { Free(a.r[1]); });
    HookName("__wrap_free", [this](Arm& a) { Free(a.r[0]); });
    HookName("__wrap__free_r", [this](Arm& a) { Free(a.r[1]); });
    const auto calloc_hook = [this](Arm& a, u32 n) {
      const u32 p = Allocate(n);
      if (p)
        std::memset(a.mem + p, 0, n);
      a.r[0] = p;
    };
    HookName("calloc", [=](Arm& a) { calloc_hook(a, a.r[0] * a.r[1]); });
    HookName("_calloc_r", [=](Arm& a) { calloc_hook(a, a.r[1] * a.r[2]); });
    HookName("__wrap_calloc", [=](Arm& a) { calloc_hook(a, a.r[0] * a.r[1]); });
    HookName("__wrap__calloc_r", [=](Arm& a) { calloc_hook(a, a.r[1] * a.r[2]); });
    const auto realloc_hook = [this](Arm& a, u32 old, u32 n) {
      const u32 p = Allocate(n);
      if (old)
      {
        std::memcpy(a.mem + p, a.mem + old, std::min(n, a.Read<u32>(old - 8)));
        Free(old);
      }
      a.r[0] = p;
    };
    HookName("realloc", [=](Arm& a) { realloc_hook(a, a.r[0], a.r[1]); });
    HookName("_realloc_r", [=](Arm& a) { realloc_hook(a, a.r[1], a.r[2]); });
    HookName("__wrap_realloc", [=](Arm& a) { realloc_hook(a, a.r[0], a.r[1]); });
    HookName("__wrap__realloc_r", [=](Arm& a) { realloc_hook(a, a.r[1], a.r[2]); });
    HookName("memalign", [this](Arm& a) { a.r[0] = Allocate(a.r[1], a.r[0]); });
    HookName("_memalign_r", [this](Arm& a) { a.r[0] = Allocate(a.r[2], a.r[1]); });
    HookName("__wrap_memalign", [this](Arm& a) { a.r[0] = Allocate(a.r[1], a.r[0]); });
    HookName("__wrap__memalign_r", [this](Arm& a) { a.r[0] = Allocate(a.r[2], a.r[1]); });

    HookName("_open_r", [this](Arm& a) {
      const std::string path = a.String(a.r[1]);
      const u32 flags = a.r[2];
      int host = int(flags & 3);
      if (flags & 0x8)
        host |= O_APPEND;
      if (flags & 0x200)
        host |= O_CREAT;
      if (flags & 0x400)
        host |= O_TRUNC;
      if (flags & 0x800)
        host |= O_EXCL;
      struct stat st;
      int fd = -1;
      if (::stat(HostPath(path).c_str(), &st) == 0 && S_ISDIR(st.st_mode))
        errno = EISDIR;
      else
        fd = ::open(HostPath(path).c_str(), host, 0644);
      if (verbose)
        std::printf("    open %s (%X) = %d\n", path.c_str(), flags, fd);
      if (fd < 0)
        SetErrno(a.r[0], errno);
      a.r[0] = u32(fd);
    });
    HookName("_close_r", [](Arm& a) { a.r[0] = u32(::close(int(a.r[1]))); });
    HookName("_read_r", [](Arm& a) { a.r[0] = u32(::read(int(a.r[1]), a.mem + a.r[2], a.r[3])); });
    HookName("_write_r",
             [](Arm& a) { a.r[0] = u32(::write(int(a.r[1]), a.mem + a.r[2], a.r[3])); });
    HookName("_lseek_r", [this](Arm& a) {
      // off_t is 64 bits: r2:r3, whence on the stack.
      const s64 offset = s64((u64(a.r[3]) << 32) | a.r[2]);
      const s64 result = ::lseek64(int(a.r[1]), offset, int(a.Read<u32>(a.r[13])));
      a.r[0] = u32(result);
      a.r[1] = u32(u64(result) >> 32);
    });
    HookName("_fstat_r", [this](Arm& a) {
      struct stat st;
      const int result = ::fstat(int(a.r[1]), &st);
      if (result == 0)
        WriteStat(a.r[2], st);
      a.r[0] = u32(result);
    });
    HookName("_stat_r", [this](Arm& a) {
      struct stat st;
      const std::string path = a.String(a.r[1]);
      const int result = ::stat(HostPath(path).c_str(), &st);
      if (verbose)
        std::printf("    stat %s = %d\n", path.c_str(), result);
      if (result == 0)
        WriteStat(a.r[2], st);
      else
        SetErrno(a.r[0], errno);
      a.r[0] = u32(result);
    });
    HookName("_rename_r", [this](Arm& a) {
      const std::string from = a.String(a.r[1]), to = a.String(a.r[2]);
      int result = -1;
      if (::access(HostPath(to).c_str(), F_OK) == 0)
        errno = EEXIST;  // as the 3DS file system does
      else
        result = ::rename(HostPath(from).c_str(), HostPath(to).c_str());
      if (verbose)
        std::printf("    rename %s -> %s = %d\n", from.c_str(), to.c_str(), result);
      if (result)
        SetErrno(a.r[0], errno);
      a.r[0] = u32(result);
    });
    HookName("_unlink_r", [this](Arm& a) {
      const std::string path = a.String(a.r[1]);
      a.r[0] = u32(::unlink(HostPath(path).c_str()));
    });
    HookName("mkdir", [this](Arm& a) {
      const std::string path = a.String(a.r[0]);
      a.r[0] = u32(::mkdir(HostPath(path).c_str(), 0755));
    });
    HookName("fsync", [](Arm& a) { a.r[0] = 0; });
    HookName("opendir", [](Arm& a) { a.r[0] = 0; });
  }

  void SystemCall(Arm& a, u32 number)
  {
    switch (number)
    {
    case 0x28:  // GetSystemTick
    {
      const u64 ticks = a.instructions;
      a.r[0] = u32(ticks);
      a.r[1] = u32(ticks >> 32);
      return;
    }
    case 0x22:  // ArbitrateAddress (nobody else runs)
    case 0x0A:  // SleepThread
    case 0x23:  // CloseHandle
      a.r[0] = 0;
      return;
    case 0x3C:
      return a.Fail("svcBreak");
    default:
      std::printf("system call %02X (r0 %08X r1 %08X) from %s\n", number, a.r[0], a.r[1],
                  Where(a.r[14]).c_str());
      a.r[0] = 0;
      return;
    }
  }
};
