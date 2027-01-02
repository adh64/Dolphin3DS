// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Textures that change after the renderer has converted them: it only converts the parts that are
// different. (A part of test_gpu.cpp)

// What a colour (0xAABBGGRR) becomes in one of the 3DS GPU's formats.
static u32 StoreTexel(GPU_TEXCOLOR format, u32 c)
{
  const u32 r = c & 255, g = (c >> 8) & 255, b = (c >> 16) & 255, a = c >> 24;
  switch (format)
  {
  case GPU_RGBA8:
    return r << 24 | g << 16 | b << 8 | a;
  case GPU_RGB8:
    return r << 16 | g << 8 | b;
  case GPU_RGB565:
    return r >> 3 << 11 | g >> 2 << 5 | b >> 3;
  case GPU_RGBA5551:
    return r >> 3 << 11 | g >> 3 << 6 | b >> 3 << 1 | a >> 7;
  case GPU_RGBA4:
    return r >> 4 << 12 | g >> 4 << 8 | b >> 4 << 4 | a >> 4;
  case GPU_LA8:
    return r << 8 | a;
  default:
    printf("texture format %d\n", int(format));
    return 0;
  }
}

static bool HasRoomForAlpha(GPU_TEXCOLOR format, u32 c)
{
  const u32 a = c >> 24;
  if (format == GPU_RGB8 || format == GPU_RGB565)
    return a == 255;
  return format != GPU_RGBA5551 || a == 0 || a == 255;
}

// Compares the renderer's texture for texture map 0 with what is in the game's memory.
static bool CheckTexture(const Texture& t, const C3D_Tex& tex)
{
  static std::vector<u8> decoded(1024 * 1024 * 4 + 64);
  const auto& unit = bpmem.tex.GetUnit(0);
  const u32 block_width = TexDecoder_GetBlockWidthInTexels(t.format);
  const u32 block_height = TexDecoder_GetBlockHeightInTexels(t.format);
  const u32 width = (t.width + block_width - 1) / block_width * block_width;
  const u32 height = (t.height + block_height - 1) / block_height * block_height;
  TexDecoder_Decode(decoded.data(), Core::System::GetInstance().GetMemory().m_ram + t.address,
                    width, height, t.format,
                    TexDecoder_GetTmemSpan(unit.texTlut.tmem_offset << 9).data(),
                    unit.texTlut.tlut_format);
  const u32 texel_size = tex.fmt == GPU_RGBA8 ? 4 : tex.fmt == GPU_RGB8 ? 3 : 2;
  for (u32 y = 0; y < tex.height; ++y)
  {
    for (u32 x = 0; x < tex.width; ++x)
    {
      const u32 column = (2 * x + 1) * t.width / (2 * tex.width);
      const u32 row = (2 * y + 1) * t.height / (2 * tex.height);
      u32 color, got = 0;
      std::memcpy(&color, &decoded[(row * width + column) * 4], 4);
      std::memcpy(&got,
                  static_cast<const u8*>(tex.data) +
                      SW::CTRGPU::TiledIndex(x, tex.height - 1 - y, tex.width) * texel_size,
                  texel_size);
      const u32 want = StoreTexel(tex.fmt, color);
      if (got == want && HasRoomForAlpha(tex.fmt, color))
        continue;
      printf("  format %d, %ux%u, 3DS format %d: %x instead of %x (%08x) at (%u, %u)\n",
             int(t.format), t.width, t.height, int(tex.fmt), got, want, color, x, y);
      return false;
    }
  }
  return true;
}

// The GPU reads all of the texture.
static bool CheckFlushed(const C3D_Tex& tex)
{
  const u32 errors = pica::g_errors;
  pica::ReadByGpu(tex.data, tex.size);
  return pica::g_errors == errors;
}

static const C3D_Tex* LoadChangedTexture()
{
  float scale[2];
  SW::CTRGPU::EnsureFrame();
  SW::CTRGPU::OnTexturesMayHaveChanged();
  const C3D_Tex* tex = SW::CTRGPU::LoadTexture(0, scale);
  if (!tex && SW::CTRGPU::HasRunOutOfTextureMemory())
  {
    SW::CTRGPU::MakeRoomForTextures();
    tex = SW::CTRGPU::LoadTexture(0, scale);
  }
  return tex;
}

static int TestChangedTextures(u32 cases, u32 seed)
{
  if (!Start(true))
    return 1;
  const char* const only = getenv("ONLY");
  u8* const ram = Core::System::GetInstance().GetMemory().m_ram;
  u32 failed = 0;
  u64 checks = 0, tiles = 0, tiles_of_all = 0;
  for (u32 id = only ? atoi(only) : 0; id < (only ? atoi(only) + 1 : cases); ++id)
  {
    g_rng.seed(seed * 1000003 + id);
    MakeTextures(true);  // for the palettes
    Texture t;
    t.address = 0x100000 + R(1000) * 32;
    t.format = FORMATS[R(std::size(FORMATS))];
    const bool power_of_two = Chance(70);
    t.width = power_of_two ? 4 << R(id % 8 == 0 ? 9 : 7) : 1 + R(200);
    t.height = power_of_two ? 4 << R(id % 8 == 0 ? 9 : 7) : 1 + R(200);
    const u32 block_width = TexDecoder_GetBlockWidthInTexels(t.format);
    const u32 block_height = TexDecoder_GetBlockHeightInTexels(t.format);
    const u32 size = TexDecoder_GetTextureSizeInBytes(
        (t.width + block_width - 1) / block_width * block_width,
        (t.height + block_height - 1) / block_height * block_height, t.format);
    // Most have no alpha at first. Then, their format has no room for it.
    const bool is_opaque = Chance(70);
    const auto fill = [&](u32 begin, u32 end, bool opaque) {
      for (u32 k = begin & ~1u; k < end; ++k)
      {
        ram[k] = g_rng();
        if (opaque && t.format == TextureFormat::RGB5A3 && k % 2 == 0)
          ram[k] |= 0x80;
        if (opaque && t.format == TextureFormat::RGBA8 && (k - t.address) % 64 < 32 && k % 2 == 0)
          ram[k] = 0xFF;
      }
    };
    fill(t.address, t.address + size, is_opaque);
    SetTextureRegisters(0, t);

    // While nothing but known writes has changed it for some time, the renderer doesn't look at all
    // of it any more.
    u32 unchanged_checks = 0;
    bool ok = true;
    for (int step = 0; step < 40 && ok; ++step)
    {
      const bool opaque = is_opaque && Chance(97);
      if (step != 0)
      {
        for (u32 areas = Chance(50) ? 0 : 1 + R(3); areas > 0; --areas)
        {
          // A copy of the EFB. It can go beyond the texture.
          const u32 stride = 32 * (1 + R(Chance(50) ? 8 : 300));
          const u32 row_size = std::min<u32>(stride, 32 * (1 + R(Chance(80) ? 10 : 300)));
          const u32 rows = 1 + R(20);
          const u32 address = (t.address - 256 + R(size + 512)) & ~31u;
          for (u32 row = 0; row < rows; ++row)
            fill(address + row * stride, address + row * stride + row_size, opaque);
          SW::CTRGPU::OnTextureMemoryWritten(address, row_size, stride, rows);
        }
        if (Chance(id % 3 == 0 ? 0 : 10) && (unchanged_checks < 8 || size <= 2048))
        {
          const u32 address = t.address + R(size);
          fill(address, std::min(address + 1 + R(Chance(50) ? 100 : 5000), t.address + size),
               opaque);
          unchanged_checks = 0;
        }
        else if (Chance(2))
        {
          fill(t.address, t.address + size, opaque);
          unchanged_checks = 0;
        }
        else
        {
          ++unchanged_checks;
        }
      }
      // Otherwise, queued draws may still use it.
      if (Chance(80))
        SW::CTRGPU::SyncGpu();
      const u32 tiles_before = FrameSkip::s_tiles_converted;
      const C3D_Tex* const tex = LoadChangedTexture();
      ok = tex && CheckTexture(t, *tex) && CheckFlushed(*tex);
      ++checks;
      if (tex)
      {
        tiles += FrameSkip::s_tiles_converted - tiles_before;
        tiles_of_all += tex->width * tex->height / 64;
      }
      if (!ok && failed < 10)
        printf("case %u, step %d: FAILED\n", id, step);
    }
    failed += !ok;
  }
  printf("changes: %u cases, %llu checks, %u failed, %u errors. Converted %.1f%% of all tiles\n",
         cases, checks, failed, pica::g_errors, 100.0 * tiles / tiles_of_all);
  return failed != 0 || pica::g_errors != 0 || !CheckAssistant();
}

// A game that copies small pictures into a larger texture, some of them next to each other, in each
// frame. New Super Mario Bros. Wii has all its moving tiles there.
static int TestAtlas(u32 cases, u32 seed)
{
  using Fifo::FifoManager;
  if (!Start(true))
    return 1;
  u8* const ram = Core::System::GetInstance().GetMemory().m_ram;
  g_ActiveConfig.bSkipEFBCopyToRam = true;
  u32 failed = 0;
  u64 copies = 0;
  for (u32 id = 0; id < cases; ++id)
  {
    g_rng.seed(seed * 1000003 + id);
    SW::CTRGPU::ReleaseCopies();
    FifoManager::s_num_ram_writes = 0;
    MakeTextures(true);
    Texture t{.address = 0x200000 + R(1000) * 32,
              .width = 256u << R(3),
              .height = 256u << R(3),
              .format = Chance(50) ? TextureFormat::RGB5A3 : TextureFormat::RGB565};
    const u32 stride = t.width / 4 * 32;
    for (u32 k = 0; k < stride * t.height / 4; ++k)
      ram[t.address + k] = g_rng();
    SetTextureRegisters(0, t);

    // The places are in units of the tiles' size.
    const u32 tile_size = 16 << R(3);
    const u32 num_tiles = 1 + R(8);
    std::set<std::pair<u32, u32>> places;
    const u32 x0 = R(t.width / tile_size), y0 = R(t.height / tile_size);
    while (places.size() < num_tiles)
      places.emplace((x0 + R(4)) % (t.width / tile_size), (y0 + R(3)) % (t.height / tile_size));

    const auto fail = [&](int frame, const char* what) {
      if (failed < 10)
        printf("case %u, frame %d: %s (%zu tiles, %ux%u)\n", id, frame, what, places.size(),
               t.width, t.height);
      return false;
    };
    bool ok = true;
    for (int frame = 0; frame < 20 && ok; ++frame)
    {
      FifoManager::s_is_game_ahead = frame >= 3;
      const u32 writes_before = FifoManager::s_num_ram_writes;
      // In one frame, the game puts something else into one of the places.
      const bool replaces = frame == 12;
      for (const auto& [x, y] : places)
      {
        const u32 row_size = tile_size / 4 * 32;
        const u32 address = t.address + y * tile_size / 4 * stride + x * row_size;
        FramebufferCopyResolvedData copy{};
        copy.source_data.dest_address = address;
        copy.source_data.dest_stride = stride;
        copy.source_data.src_rect = MathUtil::Rectangle<int>(0, 0, tile_size, tile_size);
        copy.source_data.efbcopy_format =
            t.format == TextureFormat::RGB565 ? EFBCopyFormat::RGB565 : EFBCopyFormat::RGB5A3;
        copy.memory_format = t.format;
        copy.memory_width = copy.memory_height = tile_size;
        copy.bytes_per_row = row_size;
        copy.num_blocks_y = tile_size / 4;
        copy.covered_range = stride * copy.num_blocks_y;
        const bool is_replaced = replaces && x == places.begin()->first;
        if (is_replaced)
          ram[address + R(row_size)] ^= 1;
        ++copies;
        if (SW::CTRGPU::CopyEfb(copy))
        {
          // Before the texture is used for the first time, they could be for anything.
          if (frame != 0 && !is_replaced)
            ok = fail(frame, "the copy didn't go to RAM");
          continue;
        }
        if (is_replaced)
          ok = fail(frame, "the copy has overwritten something of the game");
        for (u32 row = 0; row < copy.num_blocks_y; ++row)
        {
          for (u32 k = 0; k < row_size; ++k)
            ram[address + row * stride + k] = g_rng();
        }
        SW::CTRGPU::OnCopiedToRam(copy);
      }
      const u32 writes = FifoManager::s_num_ram_writes - writes_before;
      if (frame >= 2 && frame < 12 && writes != 0)
        ok = fail(frame, "the game has to wait because of the copies");
      const C3D_Tex* const tex = LoadChangedTexture();
      if (!tex || !CheckTexture(t, *tex) || !CheckFlushed(*tex))
        ok = fail(frame, "the texture is wrong");
      if (Chance(30))
        SW::CTRGPU::PresentEfb(MathUtil::Rectangle<int>(0, 0, 640, 480));
    }
    failed += !ok;
  }
  FifoManager::s_is_game_ahead = false;
  printf("atlas: %u cases, %llu copies, %u failed, %u errors\n", cases, copies, failed,
         pica::g_errors);
  return failed != 0 || pica::g_errors != 0;
}
