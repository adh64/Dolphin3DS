// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "app/discs.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/IOS/ES/Formats.h"

namespace Discs
{
namespace
{
class Data
{
public:
  explicit Data(size_t size) : m_bytes(size, 0) {}

  void Put(size_t offset, std::string_view text) { std::ranges::copy(text, &m_bytes[offset]); }
  void Put16(size_t offset, u32 value)
  {
    m_bytes[offset] = static_cast<u8>(value >> 8);
    m_bytes[offset + 1] = static_cast<u8>(value);
  }
  void Put32(size_t offset, u32 value)
  {
    Put16(offset, value >> 16);
    Put16(offset + 2, value & 0xFFFF);
  }

  // A picture with 5 bits for each colour, in tiles of 4x4 pixels. It gets darker from the top to
  // the bottom, and has a bright spot at the left.
  void PutPicture(size_t offset, int width, int height, int hue)
  {
    for (int y = 0; y < height; ++y)
    {
      for (int x = 0; x < width; ++x)
      {
        const bool is_spot = std::hypot(x - height / 2, y - height / 2) < height / 3;
        const int light = is_spot ? 31 : 24 - 14 * y / height;
        const int dark = is_spot ? 28 : light / 4;
        const u32 color = 0x8000 | (hue % 3 == 0 ? light : dark) << 10 |
                          (hue % 3 == 1 || hue == 3 ? light : dark) << 5 |
                          (hue % 3 == 2 || hue >= 4 ? light : dark);
        const int tile = y / 4 * (width / 4) + x / 4;
        Put16(offset + (tile * 16 + y % 4 * 4 + x % 4) * 2, color);
      }
    }
  }

  void Write(const std::string& path) const
  {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char*>(m_bytes.data()), m_bytes.size());
  }

private:
  std::vector<u8> m_bytes;
};
}  // namespace

void MakeGameCubeDisc(const std::string& path, const Info& info)
{
  constexpr u32 LIST = 0x10000;
  constexpr u32 BANNER = 0x11000;
  constexpr u32 BANNER_SIZE = 0x1960;
  Data disc(0x20000);
  disc.Put(0, info.game_id);
  disc.Put32(0x1C, 0xC2339F3D);
  disc.Put(0x20, info.internal_name);
  disc.Put32(0x458, 1);  // North America

  // The list of files: the root with one file in it, and their names.
  constexpr std::string_view NAME = "opening.bnr";
  constexpr u32 LIST_SIZE = 2 * 12 + 12;
  disc.Put32(0x424, LIST);
  disc.Put32(0x428, LIST_SIZE);
  disc.Put32(0x42C, LIST_SIZE);
  disc.Put32(LIST, 0x01000000);
  disc.Put32(LIST + 8, 2);
  disc.Put32(LIST + 16, BANNER);
  disc.Put32(LIST + 20, BANNER_SIZE);
  disc.Put(LIST + 24, NAME);

  disc.Put(BANNER, "BNR1");
  disc.PutPicture(BANNER + 0x20, 96, 32, info.hue);
  constexpr u32 TEXTS = BANNER + 0x1820;
  disc.Put(TEXTS, info.title.substr(0, 31));
  disc.Put(TEXTS + 0x20, info.maker.substr(0, 31));
  disc.Put(TEXTS + 0x40, info.title.substr(0, 63));
  disc.Put(TEXTS + 0x80, info.maker.substr(0, 63));
  disc.Write(path);
}

void MakeWiiDisc(const std::string& path, const Info& info)
{
  constexpr u32 PARTITIONS = 0x40020;
  constexpr u32 PARTITION = 0x50000;
  constexpr u32 DATA = 0x8000;
  Data disc(0x60000);
  for (const u32 start : {0u, PARTITION + DATA})
  {
    disc.Put(start, info.game_id);
    disc.Put32(start + 0x18, 0x5D1C9EA3);
    disc.Put(start + 0x20, info.internal_name);
    // Nothing on it is encrypted or has checksums.
    disc.Put16(start + 0x60, 0x0101);
  }
  disc.Put32(0x4E000, 1);  // North America

  // One partition with the game, and a ticket that says which one it is.
  disc.Put32(0x40000, 1);
  disc.Put32(0x40004, PARTITIONS >> 2);
  disc.Put32(PARTITIONS, PARTITION >> 2);
  disc.Put32(PARTITION, static_cast<u32>(IOS::SignatureType::RSA2048));
  disc.Put32(PARTITION + offsetof(IOS::ES::Ticket, title_id), 0x00010000);
  disc.Put(PARTITION + offsetof(IOS::ES::Ticket, title_id) + 4, info.game_id.substr(0, 4));
  disc.Put32(PARTITION + 0x2B8, DATA >> 2);
  disc.Write(path);
}

void MakeWiiBanner(const std::string& path, const Info& info)
{
  constexpr u32 PICTURE = 0xA0;
  constexpr u32 ICON = PICTURE + 192 * 64 * 2;
  Data file(ICON + 48 * 48 * 2);
  file.Put(0, "WIBN");
  for (size_t i = 0; i < info.title.size(); ++i)
    file.Put16(0x20 + 2 * i, static_cast<u8>(info.title[i]));
  file.PutPicture(PICTURE, 192, 64, info.hue);
  file.PutPicture(ICON, 48, 48, info.hue);
  file.Write(path);
}
}  // namespace Discs
