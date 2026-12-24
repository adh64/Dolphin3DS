// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoBackends/Software/CTRGPUInternal.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "Core/HW/Memmap.h"
#include "Core/System.h"
#include "VideoBackends/Software/CTRGPU.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/FrameSkip.h"
#include "VideoCommon/TextureCacheBase.h"
#include "VideoCommon/VideoCommon.h"
#include "VideoCommon/VideoConfig.h"

namespace SW::CTRGPU
{
namespace
{
// A copy of (a part of) the EFB that stays in VRAM, as the texture that the game would read from
// RAM.
struct EfbCopy
{
  u32 address = 0;   // in emulated RAM
  u32 size = 0;      // in bytes; 0 = unused entry
  u32 stride = 0;    // from one row of blocks to the next one, in bytes
  u32 row_size = 0;  // bytes per row of blocks: more can be between two rows
  u32 rows = 0;      // rows of blocks
  u32 width = 0;     // in the game's texels
  u32 height = 0;
  TextureFormat format = TextureFormat::I4;
  // The game uses it in a way that needs the pixels in RAM.
  bool to_ram = false;
  // For these: what the last copy has written, and whether that was still there when the next one
  // came. Then, the game itself isn't interested in this memory.
  std::optional<u32> ram_hash;
  bool is_ram_untouched = false;
  // The game has put something else in its place.
  bool overwritten = false;

  C3D_Tex tex{};
  bool allocated = false;
  float scale[2] = {0, 0};  // texture coordinates per texel
  u64 stamp = 0;
  u32 copied_frame = 0;
  u32 used_frame = 0;
};

std::array<EfbCopy, 24> s_copies;
u64 s_next_stamp = 0;

// Copies that change emulated RAM make the game wait for the video core. So there's a line in the
// log about the first ones: only one for each address, as most copies are made in every frame.
std::array<u32, 16> s_logged_addresses;
size_t s_num_logged = 0;

std::string Describe(u32 address, u32 width, u32 height, TextureFormat format)
{
  return fmt::format("{:08x} ({}x{}, format {})", address, width, height, u32(format));
}

void LogCopyToRam(const EfbCopy& copy, std::string_view reason)
{
  const auto logged = std::span(s_logged_addresses).first(s_num_logged);
  if (logged.size() == s_logged_addresses.size() ||
      std::ranges::find(logged, copy.address) != logged.end())
  {
    return;
  }
  s_logged_addresses[s_num_logged++] = copy.address;
  NOTICE_LOG_FMT(VIDEO, "EFB copy to {}: {}",
                 Describe(copy.address, copy.width, copy.height, copy.format), reason);
}

void ReleaseTexture(EfbCopy& copy)
{
  // Queued draws may still read it.
  if (copy.allocated)
    RetireTexture(copy.tex);
  copy.allocated = false;
}

// The pixels of a copy aren't written to RAM. A stamp goes there instead, so that it shows when the
// game puts something else in the same place.
std::array<u32, 3> StampOffsets(const EfbCopy& copy)
{
  return {0, copy.rows / 2 * copy.stride, (copy.rows - 1) * copy.stride};
}

void WriteStamp(EfbCopy& copy, u8* ram)
{
  copy.stamp = ++s_next_stamp * 0x9E3779B97F4A7C15ull;
  for (const u32 offset : StampOffsets(copy))
    std::memcpy(ram + offset, &copy.stamp, sizeof(copy.stamp));
}

bool HasStamp(const EfbCopy& copy)
{
  const u8* const ram =
      Core::System::GetInstance().GetMemory().GetPointerForRange(copy.address, copy.size);
  if (!ram)
    return false;
  for (const u32 offset : StampOffsets(copy))
  {
    if (std::memcmp(ram + offset, &copy.stamp, sizeof(copy.stamp)) != 0)
      return false;
  }
  return true;
}

// What is in RAM at the place of a copy.
u32 HashRam(const EfbCopy& copy)
{
  const u8* const ram =
      Core::System::GetInstance().GetMemory().GetPointerForRange(copy.address, copy.size);
  u32 hash = 0;
  for (u32 row = 0; ram && row < copy.rows; ++row)
    hash = std::rotl(hash, 5) ^ HashMemory(ram + row * copy.stride, copy.row_size);
  return hash;
}

// Whether two copies have bytes in common.
bool Overlap(const EfbCopy& a, const EfbCopy& b)
{
  if (a.address >= b.address + b.size || b.address >= a.address + a.size)
    return false;
  if (a.stride != b.stride)
    return true;
  // They can also be next to each other in a larger texture.
  const EfbCopy& first = a.address <= b.address ? a : b;
  const EfbCopy& second = a.address <= b.address ? b : a;
  const u32 distance = (second.address - first.address) % a.stride;
  return distance < first.row_size || a.stride - distance < second.row_size;
}

// Which part of an EFB pixel goes to the colour or the alpha of a copy's texels.
enum class CopyChannel
{
  Red,
  Green,
  Blue,
  Alpha,
  One,
  Color,
  Intensity,
  DepthBytes,  // high, middle and low byte of the depth as red, green and blue
};

struct CopyTexel
{
  CopyChannel color;
  CopyChannel alpha;
  bool inverted = false;  // 1 - each channel
};

CopyTexel GetCopyTexel(EFBCopyFormat format, bool intensity, bool depth)
{
  using enum CopyChannel;
  if (depth)
  {
    // The depth buffer holds 1 - depth.
    constexpr CopyChannel HIGH = Green, MIDDLE = Blue, LOW = Alpha;
    switch (format)
    {
    case EFBCopyFormat::R4:
    case EFBCopyFormat::R8_0x1:
    case EFBCopyFormat::R8:
      return {HIGH, HIGH, true};
    case EFBCopyFormat::RA4:
    case EFBCopyFormat::RA8:
      return {HIGH, One, true};
    case EFBCopyFormat::G8:
      return {MIDDLE, MIDDLE, true};
    case EFBCopyFormat::B8:
      return {LOW, LOW, true};
    case EFBCopyFormat::RG8:
      return {HIGH, MIDDLE, true};
    case EFBCopyFormat::GB8:
      return {MIDDLE, LOW, true};
    default:
      return {DepthBytes, One, true};
    }
  }

  const CopyChannel red = intensity ? Intensity : Red;
  const CopyChannel alpha = EfbHasAlpha() ? Alpha : One;
  switch (format)
  {
  case EFBCopyFormat::R4:
  case EFBCopyFormat::R8_0x1:
  case EFBCopyFormat::R8:
    return {red, red};
  case EFBCopyFormat::RA4:
  case EFBCopyFormat::RA8:
    return {red, alpha};
  case EFBCopyFormat::RGB565:
    return {Color, One};
  case EFBCopyFormat::A8:
    return {alpha, alpha};
  case EFBCopyFormat::G8:
    return {Green, Green};
  case EFBCopyFormat::B8:
    return {Blue, Blue};
  case EFBCopyFormat::RG8:
    return {Red, Green};
  case EFBCopyFormat::GB8:
    return {Green, Blue};
  default:
    return {Color, alpha};
  }
}

// The combiners that turn an EFB pixel (texture unit 0) into a copy's texel.
PicaTevConfig MakeCopyCombiners(const CopyTexel& texel)
{
  constexpr u8 TEXTURE = u8(GPU_TEXTURE0), CONSTANT = u8(GPU_CONSTANT), PREVIOUS = u8(GPU_PREVIOUS);
  constexpr u8 RGB_OPERANDS[2][4] = {
      {u8(GPU_TEVOP_RGB_SRC_R), u8(GPU_TEVOP_RGB_SRC_G), u8(GPU_TEVOP_RGB_SRC_B),
       u8(GPU_TEVOP_RGB_SRC_ALPHA)},
      {u8(GPU_TEVOP_RGB_ONE_MINUS_SRC_R), u8(GPU_TEVOP_RGB_ONE_MINUS_SRC_G),
       u8(GPU_TEVOP_RGB_ONE_MINUS_SRC_B), u8(GPU_TEVOP_RGB_ONE_MINUS_SRC_ALPHA)}};
  constexpr u8 ALPHA_OPERANDS[2][4] = {
      {u8(GPU_TEVOP_A_SRC_R), u8(GPU_TEVOP_A_SRC_G), u8(GPU_TEVOP_A_SRC_B),
       u8(GPU_TEVOP_A_SRC_ALPHA)},
      {u8(GPU_TEVOP_A_ONE_MINUS_SRC_R), u8(GPU_TEVOP_A_ONE_MINUS_SRC_G),
       u8(GPU_TEVOP_A_ONE_MINUS_SRC_B), u8(GPU_TEVOP_A_ONE_MINUS_SRC_ALPHA)}};
  const u8(&RGB_FROM)[4] = RGB_OPERANDS[texel.inverted];
  const u8(&ALPHA_FROM)[4] = ALPHA_OPERANDS[texel.inverted];

  PicaTevConfig config;
  const auto add_stage = [&config]() -> PicaTevStage& {
    PicaTevStage& stage = config.stages[config.num_stages];
    stage = PicaTevStage();
    const u8 source = config.num_stages == 0 ? CONSTANT : PREVIOUS;
    std::fill_n(stage.src_rgb, 3, source);
    std::fill_n(stage.src_alpha, 3, source);
    stage.func_rgb = stage.func_alpha = u8(GPU_REPLACE);
    ++config.num_stages;
    return stage;
  };
  // previous + texture channel * factor
  const auto add_weighted = [&](CopyChannel channel, u32 factor) {
    PicaTevStage& stage = add_stage();
    stage.func_rgb = u8(GPU_MULTIPLY_ADD);
    stage.src_rgb[0] = TEXTURE;
    stage.op_rgb[0] = RGB_FROM[int(channel)];
    stage.src_rgb[1] = CONSTANT;
    stage.color = factor;
    return &stage;
  };

  switch (texel.color)
  {
  case CopyChannel::Color:
    add_stage().src_rgb[0] = TEXTURE;
    break;
  case CopyChannel::One:
    add_stage().color = 0x00FFFFFF;
    break;
  case CopyChannel::Intensity:
  {
    // (66 r + 129 g + 25 b) / 256 + 16
    PicaTevStage* const first = add_weighted(CopyChannel::Red, 0x10424242);
    first->src_rgb[2] = CONSTANT;
    first->op_rgb[2] = u8(GPU_TEVOP_RGB_SRC_ALPHA);
    add_weighted(CopyChannel::Green, 0x00818181);
    add_weighted(CopyChannel::Blue, 0x00191919);
    break;
  }
  case CopyChannel::DepthBytes:
    // The depth texture has the high byte in green, the middle one in blue, the low one in alpha.
    add_weighted(CopyChannel::Green, 0x000000FF)->func_rgb = u8(GPU_MODULATE);
    add_weighted(CopyChannel::Blue, 0x0000FF00);
    add_weighted(CopyChannel::Alpha, 0x00FF0000);
    break;
  default:
  {
    PicaTevStage& stage = add_stage();
    stage.src_rgb[0] = TEXTURE;
    stage.op_rgb[0] = RGB_FROM[int(texel.color)];
    break;
  }
  }

  if (texel.alpha == CopyChannel::Intensity)
  {
    // The same as the colour.
    add_stage().op_alpha[0] = u8(GPU_TEVOP_A_SRC_R);
  }
  else
  {
    PicaTevStage& stage = config.stages[config.num_stages - 1];
    if (texel.alpha == CopyChannel::One)
    {
      stage.src_alpha[0] = CONSTANT;
      stage.color |= 0xFF000000;
    }
    else
    {
      stage.src_alpha[0] = TEXTURE;
      stage.op_alpha[0] = ALPHA_FROM[int(texel.alpha)];
    }
  }
  return config;
}

// An entry for a copy of the EFB. Others that this one overwrites are dropped.
EfbCopy& PrepareCopyEntry(const EfbCopy& wanted)
{
  EfbCopy* result = nullptr;
  EfbCopy* oldest = nullptr;
  for (EfbCopy& copy : s_copies)
  {
    if (copy.size != 0 && copy.address == wanted.address)
    {
      result = &copy;
      continue;
    }
    if (copy.size != 0 && Overlap(copy, wanted))
    {
      ReleaseTexture(copy);
      copy.size = 0;
    }
    if (!oldest || (oldest->size != 0 &&
                    (copy.size == 0 || std::max(copy.used_frame, copy.copied_frame) <
                                           std::max(oldest->used_frame, oldest->copied_frame))))
    {
      oldest = &copy;
    }
  }
  if (!result)
  {
    result = oldest;
    ReleaseTexture(*result);
    *result = EfbCopy();
  }
  return *result;
}

bool AllocateCopyTexture(EfbCopy& copy, u32 width, u32 height)
{
  if (copy.allocated && copy.tex.width == width && copy.tex.height == height)
    return true;
  ReleaseTexture(copy);
  if (!C3D_TexInitVRAM(&copy.tex, u16(width), u16(height), GPU_RGBA8))
  {
    // Make room: copies that haven't been needed for some time go first, then all others that
    // this frame hasn't used.
    for (const u32 age : {30u, 1u})
    {
      for (EfbCopy& other : s_copies)
      {
        if (&other != &copy && other.allocated &&
            std::max(other.used_frame, other.copied_frame) + age <= GetPictureCount())
        {
          ReleaseTexture(other);
          other.size = 0;
        }
      }
      // Once the GPU is done with them, their memory is free.
      SyncGpu();
      if (C3D_TexInitVRAM(&copy.tex, u16(width), u16(height), GPU_RGBA8))
      {
        copy.allocated = true;
        break;
      }
    }
    if (!copy.allocated)
      return false;
  }
  copy.allocated = true;
  C3D_TexSetFilter(&copy.tex, GPU_LINEAR, GPU_LINEAR);
  C3D_TexSetWrap(&copy.tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
  return true;
}

// Draws the EFB pixels from (x, y), in pixels of the half-resolution EFB, to the copy's texture.
void DrawCopy(EfbCopy& copy, const PicaTevConfig& combiners, bool depth, float x, float y,
              u32 width, u32 height)
{
  ReserveQuads(4);
  SetCopyTarget(&copy.tex);
  SetFragmentOps(FragmentOps());
  // Its pixels are new.
  ForgetTextures();
  SetTexture(0, depth ? GetDepthTexture() : GetEfbTexture());
  SetTexture(1, GetWhiteTexture());
  SetTexture(2, GetWhiteTexture());
  SetCombiners(MakeCombiners(combiners));

  // Texel rows go the other way than in the EFB: the first one is where v = 0 is, like in the
  // textures from RAM.
  const float to_x = 2.0f / float(copy.tex.width), to_y = 2.0f / float(copy.tex.height);
  const auto draw = [&](u32 x0, u32 y0, u32 x1, u32 y1, float u0, float v0, float u1, float v1) {
    DrawQuad(float(x0) * to_x - 1.0f, float(y0) * to_y - 1.0f, float(x1) * to_x - 1.0f,
             float(y1) * to_y - 1.0f, -0.5f, u0 / TARGET_SIZE, 1.0f - v0 / TARGET_SIZE,
             u1 / TARGET_SIZE, 1.0f - v1 / TARGET_SIZE);
  };
  const float right = x + float(width), bottom = y + float(height);
  draw(0, 0, width, height, x, y, right, bottom);
  // The last column and row once more past the edge, for the texture filter.
  const u32 pad_x = std::min<u32>(width + 2, copy.tex.width);
  const u32 pad_y = std::min<u32>(height + 2, copy.tex.height);
  if (pad_x > width)
    draw(width, 0, pad_x, height, right - 0.5f, y, right - 0.5f, bottom);
  if (pad_y > height)
    draw(0, height, width, pad_y, x, bottom - 0.5f, right, bottom - 0.5f);
  if (pad_x > width && pad_y > height)
    draw(width, height, pad_x, pad_y, right - 0.5f, bottom - 0.5f, right - 0.5f, bottom - 0.5f);
}
}  // namespace

const C3D_Tex* FindCopyTexture(u32 address, u32 size, TextureFormat format, u32 width, u32 height,
                               float (&scale)[2])
{
  EfbCopy* result = nullptr;
  for (EfbCopy& copy : s_copies)
  {
    if (copy.size == 0 || copy.to_ram || copy.overwritten || address >= copy.address + copy.size ||
        copy.address >= address + size)
    {
      continue;
    }
    if (!HasStamp(copy))
    {
      ReleaseTexture(copy);
      copy.overwritten = true;
      continue;
    }

    const u32 block_width = TexDecoder_GetBlockWidthInTexels(format);
    const u32 block_height = TexDecoder_GetBlockHeightInTexels(format);
    const u32 rows = (height + block_height - 1) / block_height;
    if (address == copy.address && format == copy.format &&
        (rows == 1 || size / rows == copy.stride) && rows <= copy.rows &&
        width < copy.width + block_width)
    {
      result = &copy;
      continue;
    }
    // Used in another way than as the texture it was made for (another format, or as a part of a
    // larger texture). That needs the pixels in RAM: the next copies to this place go there.
    LogCopyToRam(copy, fmt::format("used as {}, so it goes to RAM from now on",
                                   Describe(address, width, height, format)));
    ReleaseTexture(copy);
    copy.to_ram = true;
  }
  if (!result)
    return nullptr;
  result->used_frame = GetPictureCount();
  scale[0] = result->scale[0];
  scale[1] = result->scale[1];
  return &result->tex;
}

bool CopyEfb(const FramebufferCopyResolvedData& copy)
{
  if (!IsActive())
    return false;
  if (g_is_reporting)
    ReportCopy(copy);
  const FramebufferCopyRawData& raw = copy.source_data;
  u8* const ram = Core::System::GetInstance().GetMemory().GetPointerForRange(raw.dest_address,
                                                                             copy.covered_range);
  if (!ram || copy.covered_range == 0)
    return false;

  const EfbCopy wanted{.address = raw.dest_address,
                       .size = copy.covered_range,
                       .stride = raw.dest_stride,
                       .row_size = std::min(copy.bytes_per_row, raw.dest_stride),
                       .rows = copy.num_blocks_y,
                       .width = copy.memory_width,
                       .height = copy.memory_height,
                       .format = copy.memory_format};
  EfbCopy& entry = PrepareCopyEntry(wanted);
  const bool known = !entry.overwritten && entry.size == wanted.size &&
                     entry.stride == wanted.stride && entry.row_size == wanted.row_size &&
                     entry.format == wanted.format && entry.width == wanted.width &&
                     entry.height == wanted.height;
  // In a skipped frame, the EFB only has the last drawn picture. If the last drawn frame made this
  // copy too, that one is right.
  if (FrameSkip::IsSkipping() && known && entry.copied_frame + 1 >= GetPictureCount())
    return true;

  // Whether this place still has what the last copy left there.
  const bool used_before = entry.to_ram ? entry.ram_hash.has_value() : entry.stamp != 0;
  const bool is_untouched = used_before && (entry.to_ram ? HashRam(entry) == *entry.ram_hash :
                                                           !entry.overwritten && HasStamp(entry));
  Fifo::FifoManager& fifo = Core::System::GetInstance().GetFifo();
  if (used_before && !is_untouched && fifo.IsGameAhead())
  {
    // The game has put something else there. It is ahead of this copy, so that has probably come
    // after the last use of the copy.
    if (entry.to_ram)
    {
      entry.ram_hash.reset();
      OnTextureMemoryWritten(entry.address, entry.row_size, entry.stride, entry.rows);
    }
    else
    {
      ReleaseTexture(entry);
      entry = EfbCopy();
    }
    return true;
  }

  entry.address = wanted.address;
  entry.size = wanted.size;
  entry.stride = wanted.stride;
  entry.row_size = wanted.row_size;
  entry.rows = wanted.rows;
  entry.width = wanted.width;
  entry.height = wanted.height;
  entry.format = wanted.format;
  entry.overwritten = false;
  entry.copied_frame = GetPictureCount();
  if (!g_ActiveConfig.bSkipEFBCopyToRam || raw.dest_stride < copy.bytes_per_row)
  {
    LogCopyToRam(entry, "goes to RAM");
    entry.to_ram = true;
  }
  if (entry.to_ram)
  {
    ReleaseTexture(entry);
    entry.is_ram_untouched = is_untouched;
    return false;
  }

  // The copy keeps the pixels of the half-resolution EFB as they are.
  const u32 width = std::max(1, (raw.src_rect.GetWidth() + 1) / 2);
  const u32 height = std::max(1, (raw.src_rect.GetHeight() + 1) / 2);
  if (!AllocateCopyTexture(entry, NextPow2(width), NextPow2(height)))
  {
    WARN_LOG_FMT(VIDEO, "No VRAM for a {}x{} EFB copy: copying it to RAM", width, height);
    entry.to_ram = true;
    entry.is_ram_untouched = false;
    return false;
  }
  const float texel_size = raw.half_scale ? 1.0f : EFB_TO_TARGET;
  entry.scale[0] = texel_size / float(entry.tex.width);
  entry.scale[1] = texel_size / float(entry.tex.height);
  DrawCopy(entry,
           MakeCopyCombiners(
               GetCopyTexel(raw.efbcopy_format, raw.is_intensity_format, raw.is_depth_format)),
           raw.is_depth_format, float(raw.src_rect.left) * EFB_TO_TARGET,
           float(raw.src_rect.top) * EFB_TO_TARGET, width, height);
  if (!is_untouched || !known)
    WriteStamp(entry, ram);
  if (!is_untouched)
  {
    if (used_before)
      LogCopyToRam(entry, "the game has put something else there since the last one");
    fifo.OnRamWrite();
  }
  return true;
}

void OnCopiedToRam(const FramebufferCopyResolvedData& copy)
{
  const FramebufferCopyRawData& raw = copy.source_data;
  OnTextureMemoryWritten(raw.dest_address, copy.bytes_per_row, raw.dest_stride, copy.num_blocks_y);
  auto& system = Core::System::GetInstance();
  Fifo::FifoManager& fifo = system.GetFifo();
  if (const u8* const ram =
          system.GetMemory().GetPointerForRange(raw.dest_address, copy.covered_range))
  {
    fifo.OnOwnWrite(ram, copy.covered_range);
  }
  const auto entry = std::ranges::find_if(s_copies, [&raw](const EfbCopy& other) {
    return other.size != 0 && other.address == raw.dest_address && other.to_ram;
  });
  // The first copy to a place can be for something that the game does with it on the CPU. When
  // there are more of them, and the game hasn't touched the last one, it only draws with them.
  if (entry == s_copies.end() || !entry->is_ram_untouched)
    fifo.OnRamWrite();
  if (entry != s_copies.end())
    entry->ram_hash = HashRam(*entry);
}

void ReleaseCopies()
{
  for (EfbCopy& copy : s_copies)
  {
    if (copy.allocated)
      C3D_TexDelete(&copy.tex);
    copy = EfbCopy();
  }
  s_num_logged = 0;
}
}  // namespace SW::CTRGPU
