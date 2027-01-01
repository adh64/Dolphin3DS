// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// An SD card in memory with a FAT32 file system, for machine.h: makes an empty one with some files,
// and reads what a program has left there.
#pragma once

#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

class FatCard
{
public:
  std::vector<uint8_t> data;

  explicit FatCard(uint32_t megabytes) : data(size_t(megabytes) << 20)
  {
    const uint32_t sectors = static_cast<uint32_t>(data.size() / 512) - START;
    m_fat_sectors = (sectors / SECTORS_PER_CLUSTER + 2 + 127) / 128;
    m_first_cluster = START + RESERVED + 2 * m_fat_sectors;
    // One partition.
    uint8_t* const table = &data[0x1BE];
    table[4] = 0x0C;
    Put32(table + 8, START);
    Put32(table + 12, sectors);
    Put16(&data[510], 0xAA55);
    for (const uint32_t sector : {START, START + 6})
    {
      uint8_t* const boot = &data[size_t(sector) * 512];
      const uint8_t jump[] = {0xEB, 0x58, 0x90, 'T', 'E', 'S', 'T', ' ', ' ', ' ', ' '};
      std::memcpy(boot, jump, sizeof(jump));
      Put16(boot + 11, 512);
      boot[13] = SECTORS_PER_CLUSTER;
      Put16(boot + 14, RESERVED);
      boot[16] = 2;
      boot[21] = 0xF8;
      Put32(boot + 28, START);
      Put32(boot + 32, sectors);
      Put32(boot + 36, m_fat_sectors);
      Put32(boot + 44, 2);
      Put16(boot + 48, 1);
      Put16(boot + 50, 6);
      boot[66] = 0x29;
      std::memcpy(boot + 71, "TEST       FAT32   ", 19);
      Put16(boot + 510, 0xAA55);
    }
    uint8_t* const info = &data[size_t(START + 1) * 512];
    Put32(info, 0x41615252);
    Put32(info + 484, 0x61417272);
    Put32(info + 488, 0xFFFFFFFF);
    Put32(info + 492, 0xFFFFFFFF);
    Put16(info + 510, 0xAA55);
    SetNext(0, 0x0FFFFFF8);
    SetNext(1, 0x0FFFFFFF);
    SetNext(2, 0x0FFFFFFF);
  }

  // Short names in capitals only, with the folders in front. The folders get made.
  void Add(const std::string& path, const std::string& contents)
  {
    uint32_t folder = 2;
    size_t start = 0;
    while (true)
    {
      const size_t slash = path.find('/', start);
      const std::string name = path.substr(start, slash - start);
      if (slash == std::string::npos)
      {
        const uint32_t first = Allocate(contents.size());
        if (first != 0)
          std::memcpy(GetCluster(first), contents.data(), contents.size());
        AddEntry(folder, name, 0x20, first, static_cast<uint32_t>(contents.size()));
        return;
      }
      uint32_t next = Find(folder, name);
      if (next == 0)
      {
        next = Allocate(CLUSTER);
        AddEntry(next, ".", 0x10, next, 0);
        AddEntry(next, "..", 0x10, folder == 2 ? 0 : folder, 0);
        AddEntry(folder, name, 0x10, next, 0);
      }
      folder = next;
      start = slash + 1;
    }
  }

  struct File
  {
    std::string path;
    uint32_t cluster;
    uint32_t size;
    bool is_folder;
  };
  std::vector<File> List() const
  {
    std::vector<File> files;
    List(2, "", &files);
    return files;
  }
  std::string Read(const File& file) const
  {
    std::string contents;
    for (uint32_t cluster = file.cluster; contents.size() < file.size && IsValid(cluster);
         cluster = GetNext(cluster))
    {
      contents.append(reinterpret_cast<const char*>(GetCluster(cluster)),
                      std::min<size_t>(CLUSTER, file.size - contents.size()));
    }
    return contents;
  }
  std::string Read(const std::string& path) const
  {
    for (const File& file : List())
    {
      if (strcasecmp(file.path.c_str(), path.c_str()) == 0)
        return Read(file);
    }
    return {};
  }

private:
  static constexpr uint32_t START = 2048, RESERVED = 32, SECTORS_PER_CLUSTER = 2;
  static constexpr uint32_t CLUSTER = SECTORS_PER_CLUSTER * 512;
  uint32_t m_fat_sectors;
  uint32_t m_first_cluster;
  uint32_t m_next_free = 3;

  static void Put16(uint8_t* p, uint32_t v)
  {
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
  }
  static void Put32(uint8_t* p, uint32_t v)
  {
    Put16(p, v);
    Put16(p + 2, v >> 16);
  }
  static uint32_t Get16(const uint8_t* p) { return p[0] | p[1] << 8; }
  static uint32_t Get32(const uint8_t* p) { return Get16(p) | Get16(p + 2) << 16; }

  const uint8_t* GetCluster(uint32_t cluster) const
  {
    return &data[(size_t(m_first_cluster) + size_t(cluster - 2) * SECTORS_PER_CLUSTER) * 512];
  }
  uint8_t* GetCluster(uint32_t cluster)
  {
    return const_cast<uint8_t*>(static_cast<const FatCard*>(this)->GetCluster(cluster));
  }
  bool IsValid(uint32_t cluster) const
  {
    return cluster >= 2 && cluster < 0x0FFFFFF8 &&
           (size_t(m_first_cluster) + size_t(cluster - 1) * SECTORS_PER_CLUSTER) * 512 <=
               data.size();
  }
  uint32_t GetNext(uint32_t cluster) const
  {
    return Get32(&data[size_t(START + RESERVED) * 512 + size_t(cluster) * 4]) & 0x0FFFFFFF;
  }
  void SetNext(uint32_t cluster, uint32_t next)
  {
    for (uint32_t i = 0; i < 2; ++i)
      Put32(&data[size_t(START + RESERVED + i * m_fat_sectors) * 512 + size_t(cluster) * 4], next);
  }
  uint32_t Allocate(size_t size)
  {
    const uint32_t count = static_cast<uint32_t>((size + CLUSTER - 1) / CLUSTER);
    const uint32_t first = m_next_free;
    for (uint32_t i = 0; i < count; ++i)
      SetNext(first + i, i + 1 == count ? 0x0FFFFFFF : first + i + 1);
    m_next_free += count;
    return count != 0 ? first : 0;
  }
  static std::string MakeShortName(const std::string& name)
  {
    std::string out(11, ' ');
    if (name == "." || name == "..")
      return name + out.substr(name.size());
    const size_t dot = name.find('.');
    out.replace(0, std::min(dot, name.size()), name.substr(0, dot));
    if (dot != std::string::npos)
      out.replace(8, name.size() - dot - 1, name.substr(dot + 1));
    return out;
  }
  void AddEntry(uint32_t folder, const std::string& name, uint8_t attributes, uint32_t cluster,
                uint32_t size)
  {
    for (uint32_t i = 0; i < CLUSTER; i += 32)
    {
      uint8_t* const entry = GetCluster(folder) + i;
      if (entry[0] != 0)
        continue;
      std::memcpy(entry, MakeShortName(name).data(), 11);
      entry[11] = attributes;
      Put16(entry + 20, cluster >> 16);
      Put16(entry + 22, 0x6000);
      Put16(entry + 24, 0x5A21);
      Put16(entry + 26, cluster);
      Put32(entry + 28, size);
      return;
    }
  }
  uint32_t Find(uint32_t folder, const std::string& name) const
  {
    for (uint32_t i = 0; i < CLUSTER; i += 32)
    {
      const uint8_t* const entry = GetCluster(folder) + i;
      if (std::memcmp(entry, MakeShortName(name).data(), 11) == 0)
        return Get16(entry + 20) << 16 | Get16(entry + 26);
    }
    return 0;
  }
  void List(uint32_t folder, const std::string& path, std::vector<File>* files) const
  {
    std::string long_name;
    for (uint32_t cluster = folder; IsValid(cluster); cluster = GetNext(cluster))
    {
      for (uint32_t i = 0; i < CLUSTER; i += 32)
      {
        const uint8_t* const entry = GetCluster(cluster) + i;
        if (entry[0] == 0)
          return;
        if (entry[0] == 0xE5)
          continue;
        if (entry[11] == 0x0F)
        {
          if ((entry[0] & 0x40) != 0)
            long_name.clear();
          std::string part;
          for (const uint32_t at : {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30})
          {
            const uint32_t c = Get16(entry + at);
            if (c == 0 || c == 0xFFFF)
              break;
            part += static_cast<char>(c < 128 ? c : '?');
          }
          long_name = part + long_name;
          continue;
        }
        std::string name = long_name;
        long_name.clear();
        if (name.empty())
        {
          name.assign(reinterpret_cast<const char*>(entry), 8);
          name.erase(name.find_last_not_of(' ') + 1);
          std::string type(reinterpret_cast<const char*>(entry) + 8, 3);
          type.erase(type.find_last_not_of(' ') + 1);
          if (!type.empty())
            name += "." + type;
        }
        if (name == "." || name == "..")
          continue;
        const bool is_folder = (entry[11] & 0x10) != 0;
        const uint32_t first = Get16(entry + 20) << 16 | Get16(entry + 26);
        files->push_back({path + "/" + name, first, Get32(entry + 28), is_folder});
        if (is_folder)
          List(first, path + "/" + name, files);
      }
    }
  }
};
