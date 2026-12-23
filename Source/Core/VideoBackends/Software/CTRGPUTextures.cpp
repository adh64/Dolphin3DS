// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoBackends/Software/CTRGPUInternal.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Core/HW/Memmap.h"
#include "Core/System.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/FrameSkip.h"

namespace SW::CTRGPU
{
namespace
{
constexpr size_t TEXTURE_BUDGET = 19u << 19;  // of the linear heap: see HeapCTR.cpp

// The game can change a texture in RAM at any time, so each one is compared with what it was when
// it was converted, once per picture. While a texture changes now and then, all of it is compared.
// Once it has stayed the same for some time, a few words all over it and one chunk (another one
// each time) have to do.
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
  u32 sample_hash = 0;
  u32 stable_checks = 0;  // checks in a row that found it unchanged
  u32 next_chunk = 0;

  u32 checked_generation = 0;
  u32 used_sync = 0;
  u32 used_picture = 0;
};

// Goes up when textures in RAM may have changed.
u32 s_generation = 1;
std::unordered_map<u64, CachedTexture> s_textures;
size_t s_texture_bytes = 0;
std::vector<u8> s_decoded;
bool s_has_run_out = false;  // there was no room for a texture

// Draws queued since the last wait for the GPU (or just before it, in a draw that needed one) may
// still read this texture.
bool InUse(const CachedTexture& texture)
{
  return texture.used_sync != 0 && GetSyncCount() - texture.used_sync < 2;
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

u32 Load32(const u8* p)
{
  u32 value;
  std::memcpy(&value, p, sizeof(value));
  return value;
}

// `data` is aligned to 32 bytes.
u32 Hash(const u8* data, u32 size)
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

u32 HashChunk(const u8* data, u32 size, u32 chunk)
{
  const u32 start = chunk * CHUNK_SIZE;
  return Hash(data + start, std::min(size - start, CHUNK_SIZE));
}

u32 HashSamples(const u8* data, u32 size)
{
  u32 hash = size;
  const u32 step = size / NUM_SAMPLES;
  for (u32 i = 0; i < NUM_SAMPLES; ++i)
  {
    // Not the same place in each block of texels.
    const u32 offset = std::min(i * step + (i * 20) % 64, size - 4) & ~3u;
    hash = (Load32(data + offset) ^ std::rotr(hash, 15)) * 0x9E3779B1u;
  }
  return hash;
}

// Remembers the contents of a texture.
void SetContents(CachedTexture& texture, const u8* data, u32 size)
{
  const u32 num_chunks = (size + CHUNK_SIZE - 1) / CHUNK_SIZE;
  texture.chunk_hashes.resize(num_chunks);
  for (u32 i = 0; i < num_chunks; ++i)
    texture.chunk_hashes[i] = HashChunk(data, size, i);
  texture.sample_hash = HashSamples(data, size);
  texture.stable_checks = 0;
  texture.next_chunk = 0;
}

bool HasContents(CachedTexture& texture, const u8* data, u32 size)
{
  const u32 num_chunks = u32(texture.chunk_hashes.size());
  if (texture.stable_checks < STABLE_CHECKS || num_chunks <= 2)
  {
    for (u32 i = 0; i < num_chunks; ++i)
    {
      if (HashChunk(data, size, i) != texture.chunk_hashes[i])
        return false;
    }
    ++texture.stable_checks;
    return true;
  }
  if (HashSamples(data, size) != texture.sample_hash)
    return false;
  const u32 chunk = texture.next_chunk;
  texture.next_chunk = chunk + 1 < num_chunks ? chunk + 1 : 0;
  return HashChunk(data, size, chunk) == texture.chunk_hashes[chunk];
}

// ---- Conversion ----

// Morton order inside an 8x8 tile.
constexpr u8 MORTON_X[8] = {0, 1, 4, 5, 16, 17, 20, 21};
constexpr u8 MORTON_Y[8] = {0, 2, 8, 10, 32, 34, 40, 42};

// x and y (times 8) of the texels of a tile, in the order in which they are in memory.
constexpr std::array<u8, 64> MakeTileOrder()
{
  std::array<u8, 64> order{};
  for (u32 y = 0; y < 8; ++y)
  {
    for (u32 x = 0; x < 8; ++x)
      order[MORTON_X[x] + MORTON_Y[y]] = u8(x | (y << 3));
  }
  return order;
}
constexpr std::array<u8, 64> TILE_ORDER = MakeTileOrder();

GPU_TEXCOLOR ChooseFormat(TextureFormat format, TLUTFormat palette_format, const u8* rgba,
                          u32 width, u32 height, u32 pitch)
{
  const bool intensity = format == TextureFormat::I4 || format == TextureFormat::I8 ||
                         format == TextureFormat::IA4 || format == TextureFormat::IA8 ||
                         (IsColorIndexed(format) && palette_format == TLUTFormat::IA8);
  if (intensity)
    return GPU_LA8;

  bool opaque = true, binary = true;
  for (u32 y = 0; y < height && (opaque || binary); ++y)
  {
    const u8* row = rgba + size_t(y) * pitch * 4;
    for (u32 x = 0; x < width; ++x)
    {
      const u8 alpha = row[x * 4 + 3];
      opaque &= alpha == 255;
      binary &= alpha == 0 || alpha == 255;
    }
  }
  if (format == TextureFormat::RGBA8)
    return opaque ? GPU_RGB8 : GPU_RGBA8;
  if (opaque)
    return GPU_RGB565;
  return binary ? GPU_RGBA5551 : GPU_RGBA4;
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

// `write` stores a texel, given as 0xAABBGGRR, and moves on to the next one.
template <typename Write>
void ConvertTiles(const u8* rgba, u32 width, u32 height, u32 pitch, const C3D_Tex& tex, Write write)
{
  const u32 tex_width = tex.width, tex_height = tex.height;
  const int width_shift = std::countr_zero(tex_width), height_shift = std::countr_zero(tex_height);
  // The source texel at the middle of each texel. First, the offset of each column in a row.
  std::array<u16, MAX_TEXTURE_SIZE> columns;
  for (u32 x = 0; x < tex_width; ++x)
    columns[x] = u16((((2 * x + 1) * width) >> (width_shift + 1)) * 4);

  u8* dst = static_cast<u8*>(tex.data);
  for (u32 tile_y = 0; tile_y < tex_height; tile_y += 8)
  {
    // The GameCube's first row is the last one in memory.
    const u8* rows[8];
    for (u32 i = 0; i < 8; ++i)
    {
      const u32 row = ((2 * (tex_height - 1 - tile_y - i) + 1) * height) >> (height_shift + 1);
      rows[i] = rgba + size_t(row) * pitch * 4;
    }
    for (u32 tile_x = 0; tile_x < tex_width; tile_x += 8)
    {
      const u16* const tile_columns = &columns[tile_x];
      for (const u8 position : TILE_ORDER)
        write(Load32(rows[position >> 3] + tile_columns[position & 7]), dst);
    }
  }
}

// Scales the texture to the GPU texture's size, if it has another one, and turns it into the GPU's
// format.
void ConvertTexture(const u8* rgba, u32 width, u32 height, u32 pitch, const C3D_Tex& tex)
{
  const auto convert = [&](auto write) { ConvertTiles(rgba, width, height, pitch, tex, write); };
  const auto store16 = [](u8*& dst, u32 value) {
    const u16 texel = u16(value);
    std::memcpy(dst, &texel, sizeof(texel));
    dst += 2;
  };
  switch (tex.fmt)
  {
  case GPU_RGBA8:
    convert([](u32 c, u8*& dst) {
      const u32 texel = Common::swap32(c);
      std::memcpy(dst, &texel, sizeof(texel));
      dst += 4;
    });
    break;
  case GPU_RGB8:
    convert([](u32 c, u8*& dst) {
      dst[0] = u8(c >> 16);
      dst[1] = u8(c >> 8);
      dst[2] = u8(c);
      dst += 3;
    });
    break;
  case GPU_RGB565:
    convert([store16](u32 c, u8*& dst) {
      store16(dst, ((c & 0xF8) << 8) | ((c & 0xFC00) >> 5) | ((c >> 19) & 0x1F));
    });
    break;
  case GPU_RGBA5551:
    convert([store16](u32 c, u8*& dst) {
      store16(dst, ((c & 0xF8) << 8) | ((c & 0xF800) >> 5) | ((c >> 18) & 0x3E) | (c >> 31));
    });
    break;
  case GPU_RGBA4:
    convert([store16](u32 c, u8*& dst) {
      store16(dst, ((c & 0xF0) << 8) | ((c & 0xF000) >> 4) | ((c >> 16) & 0xF0) | (c >> 28));
    });
    break;
  default:  // GPU_LA8: alpha, then luminance
    convert([store16](u32 c, u8*& dst) { store16(dst, ((c & 0xFF) << 8) | (c >> 24)); });
    break;
  }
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
    palette_hash = Hash(palette, palette_size) ^ u32(palette_format);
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
  if (!known || !HasContents(texture, src, size))
  {
    s_decoded.resize(std::max(s_decoded.size(), size_t(expanded_width) * expanded_height * 4));
    TexDecoder_Decode(s_decoded.data(), src, int(expanded_width), int(expanded_height), format,
                      palette, palette_format);
    const GPU_TEXCOLOR gpu_format =
        ChooseFormat(format, palette_format, s_decoded.data(), width, height, expanded_width);
    const u32 tex_width = NextPow2(width), tex_height = NextPow2(height);
    if (InUse(texture) || texture.tex.width != tex_width || texture.tex.height != tex_height ||
        texture.tex.fmt != gpu_format)
    {
      Free(texture);
    }
    if (!texture.allocated)
    {
      const size_t bytes = size_t(tex_width) * tex_height * GetBytesPerTexel(gpu_format);
      // So that it isn't thrown out itself.
      texture.used_sync = GetSyncCount();
      EvictTextures([&] { return s_texture_bytes + bytes <= TEXTURE_BUDGET; });
      // More than that is fine if this picture needs it and the memory has it.
      if (!EvictTextures([&] {
            return C3D_TexInit(&texture.tex, u16(tex_width), u16(tex_height), gpu_format);
          }))
      {
        texture.used_sync = 0;
        s_has_run_out = true;
        return nullptr;
      }
      texture.allocated = true;
      texture.bytes = bytes;
      s_texture_bytes += bytes;
    }
    ConvertTexture(s_decoded.data(), width, height, expanded_width, texture.tex);
    FlushMemory(texture.tex.data, texture.tex.size);
    texture.address = address;
    texture.info = info;
    texture.palette_hash = palette_hash;
    SetContents(texture, src, size);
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

  s_decoded.resize(std::max(s_decoded.size(), size_t(expanded_width) * expanded_height * 4));
  TexDecoder_Decode(s_decoded.data(), span.data(), int(expanded_width), int(expanded_height),
                    format, nullptr, TLUTFormat::IA8);
  const u32 first = Load32(s_decoded.data());
  for (u32 y = 0; y < height; ++y)
  {
    for (u32 x = 0; x < width; ++x)
    {
      if (Load32(s_decoded.data() + (y * expanded_width + x) * 4) != first)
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
  SyncGpu();  // see InUse()
}

void OnTexturesMayHaveChanged()
{
  ++s_generation;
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
  s_decoded.clear();
  s_decoded.shrink_to_fit();
}
}  // namespace SW::CTRGPU
