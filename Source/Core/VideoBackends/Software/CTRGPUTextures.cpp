// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoBackends/Software/CTRGPUInternal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Common/CTR/Assistant.h"
#include "Common/Swap.h"
#include "Core/HW/Memmap.h"
#include "Core/System.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/FrameSkip.h"

namespace SW::CTRGPU
{
namespace
{
// The game can change a texture in RAM at any time, so each one is compared with what it was when
// it was converted, once per picture. While a texture changes now and then, all of it is compared.
// Once it has stayed the same for some time, a few words all over it and one chunk (another one
// each time) have to do. What copies of the EFB write to RAM is always noticed.
constexpr u32 CHUNK_SIZE = 1024;
constexpr u32 NUM_SAMPLES = 32;
constexpr u32 STABLE_CHECKS = 8;

struct CachedTexture
{
  C3D_Tex tex{};
  bool allocated = false;
  size_t bytes = 0;
  u32 address = 0;
  u32 info = 0;  // format, width and height
  u32 palette_hash = 0;

  std::vector<u32> chunk_hashes;
  std::array<u32, NUM_SAMPLES> samples{};
  u32 stable_checks = 0;  // checks in a row that found it unchanged
  u32 next_chunk = 0;
  u32 num_writes = 0;  // s_num_writes at the last check

  u32 checked_generation = 0;
  u32 used_sync = 0;
  u32 used_picture = 0;
};

// Goes up when textures in RAM may have changed.
u32 s_generation = 1;
std::unordered_map<u64, CachedTexture> s_textures;
size_t s_texture_bytes = 0;
// For textures on their way to the GPU's formats, one for each core that converts them.
std::array<std::vector<u8>, Common::CTR::Assistant::NUM_WORKERS> s_decoded;
bool s_has_run_out = false;  // there was no room for a texture

// The places in RAM that copies of the EFB were written to: `rows` pieces of `row_size` bytes,
// `stride` bytes apart. Most games have a few places that they use again and again.
struct WrittenArea
{
  u32 address;
  u32 row_size;
  u32 stride;
  u32 rows;
  u32 number;  // s_num_writes after the last write
};
std::array<WrittenArea, 16> s_written_areas{};
u32 s_num_writes = 0;
u32 s_forgotten_write = 0;  // the newest write whose area had to make room for another one

// Draws queued since the last wait for the GPU may still read this texture. After a wait, every
// draw asks for its textures again.
bool InUse(const CachedTexture& texture)
{
  return texture.used_sync == GetSyncCount();
}

void Free(CachedTexture& texture)
{
  if (!texture.allocated)
    return;
  if (InUse(texture))
    RetireTexture(texture.tex);
  else
    C3D_TexDelete(&texture.tex);
  s_texture_bytes -= texture.bytes;
  texture.allocated = false;
  texture.bytes = 0;
}

// Throws out textures until `is_enough` returns true. Those that haven't been used for the longest
// time go first. Returns false if even all of them aren't enough.
template <typename F>
bool EvictTextures(F is_enough)
{
  if (is_enough())
    return true;
  std::vector<std::pair<u32, u64>> order;
  order.reserve(s_textures.size());
  for (const auto& [key, texture] : s_textures)
  {
    if (!InUse(texture))
      order.emplace_back(texture.used_picture, key);
  }
  std::ranges::sort(order);
  for (const auto& [picture, key] : order)
  {
    const auto it = s_textures.find(key);
    Free(it->second);
    s_textures.erase(it);
    if (is_enough())
      return true;
  }
  return false;
}

u32 GetBytesPerTexel(GPU_TEXCOLOR format)
{
  switch (format)
  {
  case GPU_RGBA8:
    return 4;
  case GPU_RGB8:
    return 3;
  default:
    return 2;
  }
}

// Gives a texture memory of this kind. What is in it doesn't matter any more. Returns false if
// there is no room.
bool Allocate(CachedTexture& texture, u32 width, u32 height, GPU_TEXCOLOR format)
{
  const size_t bytes = size_t(width) * height * GetBytesPerTexel(format);
  if (texture.tex.width != width || texture.tex.height != height || texture.bytes != bytes)
    Free(texture);
  if (texture.allocated)
  {
    texture.tex.fmt = format;
    return true;
  }

  // So that it isn't thrown out itself.
  const u32 used_sync = std::exchange(texture.used_sync, GetSyncCount());
  EvictTextures([&] { return s_texture_bytes + bytes <= g_texture_budget; });
  // More than that is fine if this picture needs it and the memory has it.
  texture.allocated =
      EvictTextures([&] { return C3D_TexInit(&texture.tex, u16(width), u16(height), format); });
  texture.used_sync = used_sync;
  if (!texture.allocated)
  {
    s_has_run_out = true;
    return false;
  }
  texture.bytes = bytes;
  s_texture_bytes += bytes;
  return true;
}

u32 Load32(const u8* p)
{
  u32 value;
  std::memcpy(&value, p, sizeof(value));
  return value;
}

// ---- Changes ----

// The chunks that FindChanges() has found, each of them once.
std::vector<u16> s_changed;

u32 HashChunk(const u8* data, u32 size, u32 chunk)
{
  const u32 start = chunk * CHUNK_SIZE;
  return HashMemory(data + start, std::min(size - start, CHUNK_SIZE));
}

// Where a word is that stands for the part of the texture around it. That's not at the same place
// in each block of texels.
u32 GetSampleOffset(u32 size, u32 sample)
{
  return std::min(sample * (size / NUM_SAMPLES) + (sample * 20) % 64, size - 4) & ~3u;
}

// Remembers the contents of a texture.
void SetContents(CachedTexture& texture, const u8* data, u32 size)
{
  const u32 num_chunks = (size + CHUNK_SIZE - 1) / CHUNK_SIZE;
  texture.chunk_hashes.resize(num_chunks);
  for (u32 chunk = 0; chunk < num_chunks; ++chunk)
    texture.chunk_hashes[chunk] = HashChunk(data, size, chunk);
  texture.stable_checks = 0;
  texture.next_chunk = 0;
  texture.num_writes = s_num_writes;
}

// Compares a chunk, and remembers what is in it now.
bool HasChanged(CachedTexture& texture, const u8* data, u32 size, u32 chunk)
{
  const u32 hash = HashChunk(data, size, chunk);
  if (std::exchange(texture.chunk_hashes[chunk], hash) == hash)
    return false;
  s_changed.push_back(u16(chunk));
  return true;
}

// Compares what copies of the EFB have written since the last check. Returns false if it isn't
// known any more where that was.
bool FindWrites(CachedTexture& texture, const u8* data, u32 size)
{
  const u32 last_write = std::exchange(texture.num_writes, s_num_writes);
  if (last_write == s_num_writes)
    return true;
  if (last_write < s_forgotten_write)
    return false;

  const u32 texture_end = texture.address + size;
  for (const WrittenArea& area : s_written_areas)
  {
    if (area.number <= last_write || area.address >= texture_end ||
        texture.address >= area.address + area.rows * area.stride)
    {
      continue;
    }
    u32 next_chunk = 0;
    for (u32 row = 0; row < area.rows; ++row)
    {
      const u32 row_address = area.address + row * area.stride;
      const u32 begin = std::max(row_address, texture.address);
      const u32 end = std::min(row_address + area.row_size, texture_end);
      if (begin >= end)
        continue;
      const u32 last_chunk = (end - 1 - texture.address) / CHUNK_SIZE;
      u32 chunk = std::max((begin - texture.address) / CHUNK_SIZE, next_chunk);
      for (; chunk <= last_chunk; ++chunk)
        HasChanged(texture, data, size, chunk);
      next_chunk = chunk;
    }
  }
  return true;
}

// Compares a texture with what is in RAM now, and remembers that. s_changed says where it differs.
void FindChanges(CachedTexture& texture, const u8* data, u32 size)
{
  s_changed.clear();
  const u32 num_chunks = u32(texture.chunk_hashes.size());
  bool compare_all = !FindWrites(texture, data, size);
  const size_t num_written = s_changed.size();
  if (texture.stable_checks < STABLE_CHECKS)
  {
    compare_all = true;
  }
  else
  {
    for (u32 i = 0; i < NUM_SAMPLES; ++i)
    {
      const u32 offset = GetSampleOffset(size, i);
      const u32 sample = Load32(data + offset);
      // If FindWrites() has already found this, it isn't a reason to compare the rest.
      if (std::exchange(texture.samples[i], sample) != sample)
        compare_all |= HasChanged(texture, data, size, offset / CHUNK_SIZE);
    }
    const u32 chunk = texture.next_chunk;
    texture.next_chunk = chunk + 1 < num_chunks ? chunk + 1 : 0;
    compare_all |= HasChanged(texture, data, size, chunk);
  }
  if (!compare_all)
    return;

  for (u32 chunk = 0; chunk < num_chunks; ++chunk)
    HasChanged(texture, data, size, chunk);
  if (s_changed.size() != num_written)
  {
    texture.stable_checks = 0;
    return;
  }
  // There's no point in looking at only a part of small ones.
  if (num_chunks > 2 && ++texture.stable_checks == STABLE_CHECKS)
  {
    for (u32 i = 0; i < NUM_SAMPLES; ++i)
      texture.samples[i] = Load32(data + GetSampleOffset(size, i));
  }
}

// ---- Conversion ----

// Morton order inside an 8x8 tile.
constexpr u8 MORTON_X[8] = {0, 1, 4, 5, 16, 17, 20, 21};
constexpr u8 MORTON_Y[8] = {0, 2, 8, 10, 32, 34, 40, 42};

// The first texel of each group of 2x2 texels in a tile, in the order in which these are in memory.
// In a group, the first row comes before the second one.
struct TexelGroup
{
  u8 x;
  u8 y;
};
constexpr std::array<TexelGroup, 16> MakeGroupOrder()
{
  std::array<TexelGroup, 16> order{};
  for (u8 y = 0; y < 8; y += 2)
  {
    for (u8 x = 0; x < 8; x += 2)
      order[(MORTON_X[x] + MORTON_Y[y]) / 4] = {x, y};
  }
  return order;
}
constexpr std::array<TexelGroup, 16> GROUP_ORDER = MakeGroupOrder();

// The GPU's texture formats: how they store a colour (0xAABBGGRR), and a number that isn't 0 if
// they have no room for its alpha.
struct Rgba8
{
  static u32 Store(u32 c) { return Common::swap32(c); }
  static u32 FindLostAlpha(u32) { return 0; }
};
struct Rgb8
{
  static std::array<u8, 3> Store(u32 c) { return {u8(c >> 16), u8(c >> 8), u8(c)}; }
  static u32 FindLostAlpha(u32 c) { return ~c >> 24; }
};
struct Rgb565
{
  static u16 Store(u32 c)
  {
    return u16(((c & 0xF8) << 8) | ((c & 0xFC00) >> 5) | ((c >> 19) & 0x1F));
  }
  static u32 FindLostAlpha(u32 c) { return ~c >> 24; }
};
struct Rgba5551
{
  static u16 Store(u32 c)
  {
    return u16(((c & 0xF8) << 8) | ((c & 0xF800) >> 5) | ((c >> 18) & 0x3E) | (c >> 31));
  }
  // 0 and 255 are fine.
  static u32 FindLostAlpha(u32 c) { return (c + 0x01000000) >> 25; }
};
struct Rgba4
{
  static u16 Store(u32 c)
  {
    return u16(((c & 0xF0) << 8) | ((c & 0xF000) >> 4) | ((c >> 16) & 0xF0) | (c >> 28));
  }
  static u32 FindLostAlpha(u32) { return 0; }
};
struct La8
{
  static u16 Store(u32 c) { return u16(((c & 0xFF) << 8) | (c >> 24)); }
  static u32 FindLostAlpha(u32) { return 0; }
};

// The GPU's formats for one of the game's, from the one with the most precise colours to the one
// with the most precise alpha.
std::span<const GPU_TEXCOLOR> GetGpuFormats(TextureFormat format, TLUTFormat palette_format)
{
  static constexpr GPU_TEXCOLOR INTENSITY[] = {GPU_LA8};
  static constexpr GPU_TEXCOLOR LARGE[] = {GPU_RGB8, GPU_RGBA8};
  static constexpr GPU_TEXCOLOR USUAL[] = {GPU_RGB565, GPU_RGBA5551, GPU_RGBA4};
  switch (format)
  {
  case TextureFormat::I4:
  case TextureFormat::I8:
  case TextureFormat::IA4:
  case TextureFormat::IA8:
    return INTENSITY;
  case TextureFormat::RGBA8:
    return LARGE;
  default:
    if (IsColorIndexed(format) && palette_format == TLUTFormat::IA8)
      return INTENSITY;
    return USUAL;
  }
}

// Some tiles that are next to each other.
struct TileRun
{
  std::array<const u8*, 8> rows;  // decoded texels, in the order in which the GPU has the rows
  u32 first_column;               // the game's column that they start with
  const u16* columns;             // the game's column for each of the tiles' columns
  u32 num_tiles;
};

// Returns 0 if the format has room for the alpha of all texels.
template <typename Format>
u32 ConvertTiles(const TileRun& run, u8* dst)
{
  u32 lost_alpha = 0;
  const auto convert = [&](const u8* src) {
    const u32 color = Load32(src);
    lost_alpha |= Format::FindLostAlpha(color);
    const auto texel = Format::Store(color);
    std::memcpy(dst, &texel, sizeof(texel));
    dst += sizeof(texel);
  };
  for (u32 tile = 0; tile < run.num_tiles; ++tile)
  {
    std::array<u32, 8> offsets;
    for (u32 x = 0; x < 8; ++x)
      offsets[x] = (run.columns[tile * 8 + x] - run.first_column) * 4;
    for (const auto [x, y] : GROUP_ORDER)
    {
      const u8* const row = run.rows[y];
      const u8* const next_row = run.rows[y + 1];
      const u32 left = offsets[x];
      const u32 right = offsets[x + 1];
      convert(row + left);
      convert(row + right);
      convert(next_row + left);
      convert(next_row + right);
    }
  }
  return lost_alpha;
}

u32 ConvertTiles(GPU_TEXCOLOR format, const TileRun& run, u8* dst)
{
  switch (format)
  {
  case GPU_RGBA8:
    return ConvertTiles<Rgba8>(run, dst);
  case GPU_RGB8:
    return ConvertTiles<Rgb8>(run, dst);
  case GPU_RGB565:
    return ConvertTiles<Rgb565>(run, dst);
  case GPU_RGBA5551:
    return ConvertTiles<Rgba5551>(run, dst);
  case GPU_RGBA4:
    return ConvertTiles<Rgba4>(run, dst);
  default:
    return ConvertTiles<La8>(run, dst);
  }
}

// For each row of tiles, starting at the top of the texture, a bit for each tile.
constexpr u32 MAX_TILES = MAX_TEXTURE_SIZE / 8;
static_assert(MAX_TILES <= std::numeric_limits<u64>::digits);
using TileMask = std::array<u64, MAX_TILES>;

// The bits from `begin` to `end` - 1.
constexpr u64 MakeMask(u32 begin, u32 end)
{
  return (~u64{0} >> (64 - (end - begin))) << begin;
}

// Decodes textures and turns them into the GPU's formats. A texture gets another size on the way if
// the GPU doesn't have that one.
class TextureConverter
{
public:
  TextureConverter(const u8* data, u32 size, TextureFormat format, u32 width, u32 height,
                   const u8* palette, TLUTFormat palette_format);

  TileMask GetAllTiles() const;
  // The tiles with texels from these chunks.
  TileMask GetTiles(std::span<const u16> chunks) const;

  // Returns false if the format of `tex` has no room for the alpha of a texel.
  bool Convert(const TileMask& tiles, const C3D_Tex& tex) const;

private:
  // What has become of some tiles.
  struct Result
  {
    // In the GPU's memory
    u32 written_begin = std::numeric_limits<u32>::max();
    u32 written_end = 0;
    u32 num_converted = 0;
    u32 lost_alpha = 0;

    void Add(const Result& other);
  };
  // The tiles of one row of them: those with a bit in `tiles`.
  void ConvertRow(u32 tile_row, u64 tiles, const C3D_Tex& tex, std::vector<u8>* decoded,
                  Result* result) const;

  // The game's textures have up to 1024x1024 texels in blocks of at least 4x4.
  static constexpr u32 MAX_BLOCKS = 1024 / 4;

  // The game's row or column at the middle of each one of the GPU's.
  using Sources = std::array<u16, MAX_TEXTURE_SIZE>;
  static void FindSources(u32 game_size, u32 gpu_size, Sources* sources);

  // For each of the game's blocks in a row or column, and for the end of the last one: the GPU's
  // first row or column that comes from there or from later on.
  using BlockStarts = std::array<u16, MAX_BLOCKS + 1>;
  static void FindBlockStarts(const Sources& sources, u32 gpu_size, u32 num_blocks, u32 block_size,
                              BlockStarts* starts);

  const u8* m_data;
  const u8* m_palette;
  TextureFormat m_format;
  TLUTFormat m_palette_format;
  u32 m_block_width;
  u32 m_block_height;
  u32 m_block_size;  // in bytes
  u32 m_blocks_per_row;
  u32 m_num_blocks;
  u32 m_gpu_width;
  u32 m_gpu_height;
  Sources m_columns;
  Sources m_rows;
};

TextureConverter::TextureConverter(const u8* data, u32 size, TextureFormat format, u32 width,
                                   u32 height, const u8* palette, TLUTFormat palette_format)
    : m_data(data), m_palette(palette), m_format(format), m_palette_format(palette_format),
      m_block_width(TexDecoder_GetBlockWidthInTexels(format)),
      m_block_height(TexDecoder_GetBlockHeightInTexels(format)),
      m_block_size(
          TexDecoder_GetTextureSizeInBytes(int(m_block_width), int(m_block_height), format)),
      m_blocks_per_row((width + m_block_width - 1) / m_block_width),
      m_num_blocks(size / m_block_size), m_gpu_width(NextPow2(width)),
      m_gpu_height(NextPow2(height))
{
  FindSources(width, m_gpu_width, &m_columns);
  FindSources(height, m_gpu_height, &m_rows);
}

void TextureConverter::FindSources(u32 game_size, u32 gpu_size, Sources* sources)
{
  // The middle of number i is at (2 * i + 1) * game_size / (2 * gpu_size). The 3DS' CPU can't
  // divide, but this always goes up by the same.
  const u32 divisor = 2 * gpu_size;
  u32 source = 0;
  u32 rest = game_size;
  for (u32 i = 0; i < gpu_size; ++i)
  {
    for (; rest >= divisor; rest -= divisor)
      ++source;
    (*sources)[i] = u16(source);
    rest += 2 * game_size;
  }
}

void TextureConverter::FindBlockStarts(const Sources& sources, u32 gpu_size, u32 num_blocks,
                                       u32 block_size, BlockStarts* starts)
{
  u32 i = 0;
  for (u32 block = 0; block <= num_blocks; ++block)
  {
    while (i < gpu_size && sources[i] < block * block_size)
      ++i;
    (*starts)[block] = u16(i);
  }
}

TileMask TextureConverter::GetAllTiles() const
{
  TileMask tiles{};
  std::fill_n(tiles.begin(), m_gpu_height / 8, MakeMask(0, m_gpu_width / 8));
  return tiles;
}

TileMask TextureConverter::GetTiles(std::span<const u16> chunks) const
{
  BlockStarts columns, rows;
  FindBlockStarts(m_columns, m_gpu_width, m_blocks_per_row, m_block_width, &columns);
  FindBlockStarts(m_rows, m_gpu_height, m_num_blocks / m_blocks_per_row, m_block_height, &rows);

  TileMask tiles{};
  for (const u32 chunk : chunks)
  {
    const u32 end = std::min((chunk + 1) * CHUNK_SIZE / m_block_size, m_num_blocks);
    for (u32 block = chunk * CHUNK_SIZE / m_block_size; block < end;)
    {
      const u32 row = block / m_blocks_per_row;
      const u32 column = block % m_blocks_per_row;
      const u32 count = std::min(end - block, m_blocks_per_row - column);
      block += count;

      const u32 left = columns[column], right = columns[column + count];
      const u32 top = rows[row], bottom = rows[row + 1];
      // When a texture gets smaller, not all of the game's texels are needed.
      if (left == right || top == bottom)
        continue;
      const u64 mask = MakeMask(left / 8, (right - 1) / 8 + 1);
      for (u32 tile_row = top / 8; tile_row <= (bottom - 1) / 8; ++tile_row)
        tiles[tile_row] |= mask;
    }
  }
  return tiles;
}

void TextureConverter::Result::Add(const Result& other)
{
  written_begin = std::min(written_begin, other.written_begin);
  written_end = std::max(written_end, other.written_end);
  num_converted += other.num_converted;
  lost_alpha |= other.lost_alpha;
}

void TextureConverter::ConvertRow(u32 tile_row, u64 tiles, const C3D_Tex& tex,
                                  std::vector<u8>* decoded, Result* result) const
{
  u8* const data = static_cast<u8*>(tex.data);
  const u32 tile_size = 64 * GetBytesPerTexel(tex.fmt);
  const u32 tiles_per_row = m_gpu_width / 8;
  const u32 num_tile_rows = m_gpu_height / 8;
  const u16* const rows = &m_rows[tile_row * 8];
  const u32 first_block_row = rows[0] / m_block_height;
  const u32 num_block_rows = rows[7] / m_block_height + 1 - first_block_row;
  while (tiles != 0 && result->lost_alpha == 0)
  {
    const u32 first_tile = std::countr_zero(tiles);
    const u32 num_tiles = std::countr_one(tiles >> first_tile);
    tiles &= ~MakeMask(first_tile, first_tile + num_tiles);

    // Only a few rows at a time, so that they fit into the caches.
    const u16* const columns = &m_columns[first_tile * 8];
    const u32 first_block = columns[0] / m_block_width;
    const u32 num_blocks = columns[num_tiles * 8 - 1] / m_block_width + 1 - first_block;
    const u32 decoded_width = num_blocks * m_block_width;
    const u32 row_size = decoded_width * 4;
    const u32 block_row_size = m_block_height * row_size;
    if (decoded->size() < num_block_rows * block_row_size)
      decoded->resize(num_block_rows * block_row_size);
    for (u32 i = 0; i < num_block_rows; ++i)
    {
      const u32 block = (first_block_row + i) * m_blocks_per_row + first_block;
      TexDecoder_Decode(decoded->data() + i * block_row_size, m_data + block * m_block_size,
                        int(decoded_width), int(m_block_height), m_format, m_palette,
                        m_palette_format);
    }

    TileRun run{
        .first_column = first_block * m_block_width, .columns = columns, .num_tiles = num_tiles};
    // The game's first row is the last one in the GPU's memory.
    for (u32 y = 0; y < 8; ++y)
    {
      const u32 row = rows[7 - y] - first_block_row * m_block_height;
      run.rows[y] = decoded->data() + row * row_size;
    }
    const u32 offset = ((num_tile_rows - 1 - tile_row) * tiles_per_row + first_tile) * tile_size;
    const u32 lost_alpha = ConvertTiles(tex.fmt, run, data + offset);
    result->Add({.written_begin = offset,
                 .written_end = offset + num_tiles * tile_size,
                 .num_converted = num_tiles,
                 .lost_alpha = lost_alpha});
  }
}

bool TextureConverter::Convert(const TileMask& tiles, const C3D_Tex& tex) const
{
  // Waking up the other core takes as long as a few tiles.
  constexpr u32 MIN_TILES_FOR_TWO = 48;

  const u32 num_tile_rows = m_gpu_height / 8;
  u32 num_tiles = 0;
  for (u32 tile_row = 0; tile_row < num_tile_rows; ++tile_row)
    num_tiles += std::popcount(tiles[tile_row]);

  Result result;
  if (num_tiles < MIN_TILES_FOR_TWO)
  {
    for (u32 tile_row = 0; tile_row < num_tile_rows && result.lost_alpha == 0; ++tile_row)
      ConvertRow(tile_row, tiles[tile_row], tex, &s_decoded[0], &result);
  }
  else
  {
    std::array<Result, Common::CTR::Assistant::NUM_WORKERS> results;
    std::atomic<bool> lost_alpha = false;
    auto convert_row = [&](u32 tile_row, Common::CTR::Assistant::Worker worker) {
      if (lost_alpha.load(std::memory_order_relaxed))
        return;
      Result& own = results[u32(worker)];
      ConvertRow(tile_row, tiles[tile_row], tex, &s_decoded[u32(worker)], &own);
      if (own.lost_alpha != 0)
        lost_alpha.store(true, std::memory_order_relaxed);
    };
    Common::CTR::Assistant::Run(num_tile_rows, convert_row);
    for (const Result& own : results)
      result.Add(own);
    FrameSkip::Count(FrameSkip::s_assistant_tiles,
                     results[u32(Common::CTR::Assistant::Worker::Assistant)].num_converted);
  }

  if (result.num_converted != 0)
  {
    FlushMemory(static_cast<const u8*>(tex.data) + result.written_begin,
                result.written_end - result.written_begin);
  }
  FrameSkip::Count(FrameSkip::s_tiles_converted, result.num_converted);
  return result.lost_alpha == 0;
}
}  // namespace

u32 NextPow2(u32 size)
{
  return std::clamp<u32>(std::bit_ceil(size), 8, MAX_TEXTURE_SIZE);
}

u32 TiledIndex(u32 x, u32 memory_row, u32 width)
{
  return (memory_row & ~7u) * width + (x & ~7u) * 8 + MORTON_X[x & 7] + MORTON_Y[memory_row & 7];
}

u32 HashMemory(const u8* data, u32 size)
{
  constexpr u32 FACTOR = 0x9E3779B1u;
  data = std::assume_aligned<4>(data);
  u32 a = size, b = 1, c = 2, d = 3;
  for (; size >= 16; size -= 16, data += 16)
  {
    a = (Load32(data) ^ std::rotr(a, 15)) * FACTOR;
    b = (Load32(data + 4) ^ std::rotr(b, 15)) * FACTOR;
    c = (Load32(data + 8) ^ std::rotr(c, 15)) * FACTOR;
    d = (Load32(data + 12) ^ std::rotr(d, 15)) * FACTOR;
  }
  a = (std::rotr(a, 7) ^ b) * FACTOR;
  a = (std::rotr(a, 15) ^ c) * FACTOR;
  a = (std::rotr(a, 15) ^ d) * FACTOR;
  return a ^ (a >> 15);
}

const C3D_Tex* LoadTexture(u32 texmap, float (&scale)[2])
{
  const auto& unit = bpmem.tex.GetUnit(texmap);
  const TextureFormat format = unit.texImage0.format;
  const u32 width = unit.texImage0.width + 1;
  const u32 height = unit.texImage0.height + 1;
  scale[0] = 1.0f / float(width);
  scale[1] = 1.0f / float(height);

  const u32 block_width = TexDecoder_GetBlockWidthInTexels(format);
  const u32 block_height = TexDecoder_GetBlockHeightInTexels(format);
  const u32 expanded_width = (width + block_width - 1) / block_width * block_width;
  const u32 expanded_height = (height + block_height - 1) / block_height * block_height;
  const u32 size =
      u32(TexDecoder_GetTextureSizeInBytes(int(expanded_width), int(expanded_height), format));

  const u8* src;
  u32 address;
  if (unit.texImage1.cache_manually_managed)
  {
    if (format == TextureFormat::RGBA8)
      return nullptr;  // split into two parts in TMEM; not handled
    address = 0x80000000u | (unit.texImage1.tmem_even * TMEM_LINE_SIZE);
    const auto span = TexDecoder_GetTmemSpan(unit.texImage1.tmem_even * TMEM_LINE_SIZE);
    if (span.size() < size)
      return nullptr;
    src = span.data();
  }
  else
  {
    address = unit.texImage3.image_base << 5;
    const auto span = Core::System::GetInstance().GetMemory().GetSpanForAddress(address);
    if (span.size() < size)
      return nullptr;
    src = span.data();
    if (const C3D_Tex* const copy = FindCopyTexture(address, size, format, width, height, scale))
      return copy;
  }

  const TLUTFormat palette_format = unit.texTlut.tlut_format;
  const u8* palette = nullptr;
  u32 palette_hash = 0;
  if (IsColorIndexed(format))
  {
    const auto span = TexDecoder_GetTmemSpan(unit.texTlut.tmem_offset << 9);
    const u32 palette_size = u32(TexDecoder_GetPaletteSize(format));
    if (span.size() < palette_size)
      return nullptr;
    palette = span.data();
    palette_hash = HashMemory(palette, palette_size) ^ u32(palette_format);
  }

  const u32 info = u32(format) | (width << 4) | (height << 16);
  const u64 key = (u64(address ^ std::rotl(palette_hash, 7)) << 32) |
                  ((info * 0x9E3779B1u) ^ palette_hash ^ (address >> 5));
  CachedTexture& texture = s_textures[key];
  const bool known = texture.allocated && texture.address == address && texture.info == info &&
                     texture.palette_hash == palette_hash;
  if (known && texture.checked_generation == s_generation)
  {
    texture.used_sync = GetSyncCount();
    texture.used_picture = GetPictureCount();
    return &texture.tex;
  }

  const FrameSkip::PhaseScope phase(FrameSkip::Phase::Textures);
  if (!unit.texImage1.cache_manually_managed)
    Core::System::GetInstance().GetFifo().OnRamRead(src, size, Fifo::LateReadCheck::Kind::Texture);
  if (known)
    FindChanges(texture, src, size);
  else
    SetContents(texture, src, size);
  if (!known || !s_changed.empty())
  {
    const TextureConverter converter(src, size, format, width, height, palette, palette_format);
    const bool is_in_use = InUse(texture);
    const bool is_mostly_the_same = known && s_changed.size() * CHUNK_SIZE <= size / 2;
    if (is_in_use || !is_mostly_the_same ||
        !converter.Convert(converter.GetTiles(s_changed), texture.tex))
    {
      if (is_in_use)
        Free(texture);
      const TileMask tiles = converter.GetAllTiles();
      for (const GPU_TEXCOLOR gpu_format : GetGpuFormats(format, palette_format))
      {
        if (!Allocate(texture, NextPow2(width), NextPow2(height), gpu_format))
          return nullptr;
        if (converter.Convert(tiles, texture.tex))
          break;
      }
    }
    texture.address = address;
    texture.info = info;
    texture.palette_hash = palette_hash;
    FrameSkip::Count(FrameSkip::s_textures_converted);
  }
  texture.checked_generation = s_generation;
  texture.used_sync = GetSyncCount();
  texture.used_picture = GetPictureCount();
  return &texture.tex;
}

std::optional<u32> GetOnlyTexel(u32 texmap)
{
  constexpr u32 MAX_TEXELS = 64;
  const auto& unit = bpmem.tex.GetUnit(texmap);
  const TextureFormat format = unit.texImage0.format;
  const u32 width = unit.texImage0.width + 1;
  const u32 height = unit.texImage0.height + 1;
  if (width * height > MAX_TEXELS || IsColorIndexed(format) ||
      unit.texImage1.cache_manually_managed)
  {
    return std::nullopt;
  }

  const u32 block_width = TexDecoder_GetBlockWidthInTexels(format);
  const u32 block_height = TexDecoder_GetBlockHeightInTexels(format);
  const u32 expanded_width = (width + block_width - 1) / block_width * block_width;
  const u32 expanded_height = (height + block_height - 1) / block_height * block_height;
  const u32 size =
      u32(TexDecoder_GetTextureSizeInBytes(int(expanded_width), int(expanded_height), format));
  const auto span =
      Core::System::GetInstance().GetMemory().GetSpanForAddress(unit.texImage3.image_base << 5);
  if (span.size() < size)
    return std::nullopt;
  Core::System::GetInstance().GetFifo().OnRamRead(span.data(), size,
                                                  Fifo::LateReadCheck::Kind::Texture);

  std::vector<u8>& decoded = s_decoded[0];
  decoded.resize(std::max(decoded.size(), size_t(expanded_width) * expanded_height * 4));
  TexDecoder_Decode(decoded.data(), span.data(), int(expanded_width), int(expanded_height), format,
                    nullptr, TLUTFormat::IA8);
  const u32 first = Load32(decoded.data());
  for (u32 y = 0; y < height; ++y)
  {
    for (u32 x = 0; x < width; ++x)
    {
      if (Load32(decoded.data() + (y * expanded_width + x) * 4) != first)
        return std::nullopt;
    }
  }
  return first;
}

bool HasRunOutOfTextureMemory()
{
  return std::exchange(s_has_run_out, false);
}

void MakeRoomForTextures()
{
  SyncGpu();
  FreeKeptMemory(false);
}

void OnTexturesMayHaveChanged()
{
  ++s_generation;
}

void OnTextureMemoryWritten(u32 address, u32 row_size, u32 stride, u32 rows)
{
  auto area = std::ranges::find_if(s_written_areas, [&](const WrittenArea& other) {
    return other.address == address && other.row_size == row_size && other.stride == stride &&
           other.rows == rows;
  });
  if (area == s_written_areas.end())
  {
    area = std::ranges::min_element(s_written_areas, {}, &WrittenArea::number);
    s_forgotten_write = area->number;
  }
  *area = {address, row_size, stride, rows, ++s_num_writes};
}

void ReleaseTextures()
{
  for (auto& [key, texture] : s_textures)
  {
    if (texture.allocated)
      C3D_TexDelete(&texture.tex);
  }
  s_textures.clear();
  s_texture_bytes = 0;
  s_written_areas.fill({});
  s_num_writes = 0;
  s_forgotten_write = 0;
  s_decoded = {};
}
}  // namespace SW::CTRGPU
