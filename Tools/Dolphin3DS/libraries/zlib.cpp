// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Few PCs have a 32-bit zlib. This doesn't make anything smaller, but the results can be read like
// those of the real one.

#include <algorithm>
#include <array>
#include <cstring>

#include <zlib.h>

#include "Common/CommonTypes.h"

uLong crc32_z(uLong crc, const Bytef* data, size_t size)
{
  static const std::array<u32, 256> s_table = [] {
    std::array<u32, 256> table;
    for (u32 i = 0; i < table.size(); ++i)
    {
      table[i] = i;
      for (u32 bit = 0; bit < 8; ++bit)
        table[i] = table[i] >> 1 ^ (table[i] & 1 ? 0xEDB88320 : 0);
    }
    return table;
  }();
  if (!data)
    return 0;
  crc = ~crc;
  for (; size != 0; --size)
    crc = crc >> 8 ^ s_table[(crc ^ *data++) & 0xFF];
  return ~crc;
}

uLong compressBound(uLong size)
{
  return size + (size / 0xFFFF + 1) * 5 + 6;
}

int compress2(Bytef* out, uLongf* out_size, const Bytef* in, uLong size, int)
{
  Bytef* const start = out;
  *out++ = 0x78;
  *out++ = 0x01;
  u32 a = 1, b = 0;
  for (uLong i = 0; i < size; ++i)
  {
    a = (a + in[i]) % 65521;
    b = (b + a) % 65521;
  }
  do
  {
    const u32 length = std::min<uLong>(size, 0xFFFF);
    size -= length;
    for (const u32 value : {u32(size == 0), length, length >> 8, ~length, ~length >> 8})
      *out++ = Bytef(value);
    std::memcpy(out, in, length);
    out += length;
    in += length;
  } while (size != 0);
  for (const u32 value : {b >> 8, b, a >> 8, a})
    *out++ = Bytef(value);
  *out_size = out - start;
  return Z_OK;
}
