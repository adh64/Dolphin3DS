// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The depth of flat quads whose last texture changes it ("Z textures"): the 3DS GPU renderer on the
// model of the GPU, against Dolphin's own code. Part of test_gpu.cpp.
//
//   gpu depth CASES [SEED] [SHOW]

static u32 ReadRawDepth()
{
  // SetRawDepth() writes 24 bits, low byte first.
  const u8* const p = EfbInterface::GetPixelPointer(PX, PY, true);
  return p[0] | p[1] << 8 | p[2] << 16;
}

// A small texture with formats as Z textures have them.
static void MakeDepthTexture(int i, ZTexFormat type, bool flat)
{
  u8* const ram = Core::System::GetInstance().GetMemory().m_ram;
  const u32 address = 0x100000 + i * 0x200;
  static const TextureFormat FORMATS_OF_TYPES[] = {TextureFormat::I8, TextureFormat::IA8,
                                                   TextureFormat::RGBA8};
  const TextureFormat format =
      Chance(85) ? FORMATS_OF_TYPES[int(type)] : FORMATS[R(std::size(FORMATS))];
  static const u32 SIZES[] = {1, 2, 4, 4, 4, 8};
  const u32 width = SIZES[R(6)], height = SIZES[R(6)];
  if (!flat)
  {
    for (u32 k = 0; k < 0x200; ++k)
      ram[address + k] = g_rng();
  }
  else
  {
    // As in SDK functions that clear with a texture: 0xFF, 0xFFFF or 0x00FFFFFF everywhere.
    const u32 v = Chance(40) ? 0xFFFFFFFF : g_rng();
    for (u32 k = 0; k < 0x200; ++k)
    {
      ram[address + k] = format == TextureFormat::RGBA8 ?
                             u8(v >> ((k & 1) * 8 + (k & 32 ? 16 : 0))) :
                         format == TextureFormat::I8 || format == TextureFormat::I4 ||
                                 format == TextureFormat::IA4 || format == TextureFormat::C8 ||
                                 format == TextureFormat::C4 ?
                             u8(v) :
                         format == TextureFormat::CMPR ? (k % 8 < 4 ? u8(v >> ((k & 1) * 8)) : 0) :
                                                         u8(v >> ((k & 1) * 8));
    }
    if (format == TextureFormat::I4 || format == TextureFormat::C4)
    {
      for (u32 k = 0; k < 0x200; ++k)
        ram[address + k] = (ram[address + k] & 15) * 17;
    }
  }
  SetTextureRegisters(i, {address, width, height, format});
}

static int TestDepth(u32 cases, u32 seed, u32 show)
{
  pica::g_record = false;
  pica::g_draw = true;
  if (!Start(true))
    return 1;
  const char* const only = getenv("ONLY");
  u32 failed = 0, shown = 0, kinds[4] = {}, wrong[4] = {}, varies_wrong = 0, close = 0, wrapped = 0;
  double worst = 0;
  for (u32 id = only ? atoi(only) : 0; id < cases; ++id)
  {
    if (only && id > u32(atoi(only)))
      break;
    g_rng.seed(seed * 1000003 + id);
    std::memset(static_cast<void*>(&xfmem), 0, sizeof(xfmem));
    std::memset(static_cast<void*>(&bpmem), 0, sizeof(bpmem));
    const float depth = Chance(20) ? 0.0f : Chance(20) ? 1.0f : R(1 << 20) / float(1 << 20);
    Case c;
    MakeFlatQuad(c, depth);
    xfmem.numChan.numColorChans = 1;
    xfmem.matColor[0] = g_rng();
    bpmem.genMode.numcolchans = 1;
    const u32 stages = 1 + R(3);
    bpmem.genMode.numtevstages = stages - 1;
    for (int i = 0; i < 8; ++i)
    {
      TwoTevStageOrders order{};
      order.texmap_even = R(3);
      order.texmap_odd = R(3);
      order.enable_tex_even = i == 0 || Chance(70);
      order.enable_tex_odd = Chance(70);
      bpmem.tevorders[i].hex = order.hex;
      bpmem.tevksel.ksel[i].hex = 0x4;
    }
    bpmem.tevksel.ksel[1].hex = 0xE;
    for (u32 i = 0; i < 16; ++i)
    {
      TevStageCombiner::ColorCombiner cc{};
      TevStageCombiner::AlphaCombiner ac{};
      cc.a = cc.b = cc.c = TevColorArg::Zero;
      cc.d = i == 0 ? TevColorArg::RasColor : TevColorArg::PrevColor;
      ac.a = ac.b = ac.c = TevAlphaArg::Zero;
      ac.d = i == 0 ? TevAlphaArg::RasAlpha : TevAlphaArg::PrevAlpha;
      cc.clamp = true;
      ac.clamp = true;
      bpmem.combiners[i].colorC.hex = cc.hex;
      bpmem.combiners[i].alphaC.hex = ac.hex;
    }
    bpmem.ztex2.type = static_cast<ZTexFormat>(R(3));
    bpmem.ztex2.op = static_cast<ZTexOp>(R(3));
    bpmem.ztex1.bias = Chance(60) ? 0 : Chance(50) ? R(1 << 12) : g_rng() & 0xFFFFFF;
    const bool flat = Chance(85);
    for (int i = 0; i < 3; ++i)
      MakeDepthTexture(i, bpmem.ztex2.type, flat);
    bpmem.zmode.test_enable = Chance(90);
    bpmem.zmode.func = Chance(40) ? CompareMode::Always : static_cast<CompareMode>(R(8));
    bpmem.zmode.update_enable = Chance(80);
    bpmem.zcontrol.early_ztest = Chance(25);
    bpmem.zcontrol.pixel_format = PixelFormat::RGB8_Z24;
    bpmem.blendmode.color_update = true;
    bpmem.alpha_test.comp0 = CompareMode::Always;
    bpmem.alpha_test.comp1 = CompareMode::Always;

    const u32 before_color = g_rng() | 0xFF000000;
    const u32 before_depth = Chance(30) ? 0xFFFFFF : g_rng() & 0xFFFFFF;
    const MathUtil::Rectangle<int> around(PX & ~15, PY & ~15, (PX | 15) + 1, (PY | 15) + 1);
    SW::CTRGPU::ClearEfb(around, true, true, true, before_color, before_depth);
    SW::CTRGPU::OnTexturesMayHaveChanged();

    // The draw before has other settings, for changes that the renderer has to notice. It leaves no
    // trace.
    std::array<u32, 256> wanted;
    std::memcpy(wanted.data(), static_cast<const void*>(&bpmem), sizeof(wanted));
    if (Chance(50))
    {
      bpmem.ztex2.hex = R(9);
      bpmem.ztex1.bias = g_rng() & 0xFFFFFF;
      bpmem.zcontrol.early_ztest = Chance(50);
      bpmem.zmode.update_enable = false;
      bpmem.blendmode.color_update = false;
      DirectDraw::MarkAllDirty();
      DrawWithGpu(c);
      for (u32 reg = 0; reg < 256; ++reg)
      {
        if (Bp()[reg] == wanted[reg])
          continue;
        SW::CTRGPU::FlushPendingDraws();
        Bp()[reg] = wanted[reg];
        DirectDraw::OnBPWrite(u8(reg));
      }
    }
    else
    {
      DirectDraw::MarkAllDirty();
    }
    DrawWithGpu(c);
    const auto effect = SW::CTRGPU::GetDepthEffect();
    SW::CTRGPU::SyncGpu();
    const u32 pixel =
        static_cast<const u32*>(SW::CTRGPU::GetEfbTexture().data)[SW::CTRGPU::TiledIndex(
            PX / 2 * SW::CTRGPU::g_columns_per_position, PY / 2, SW::CTRGPU::GetTargetWidth())];
    SW::CTRGPU::ReadbackEfb(around, true);
    const u32 my_depth = ReadRawDepth();
    const bool my_color = (pixel >> 8) != (before_color & 0xFFFFFF);

    // Dolphin's.
    u8 before[4];  // A B G R
    for (int k = 0; k < 4; ++k)
      before[k] = k == 0 ? 255 : u8(before_color >> (8 * (k - 1)));
    EfbInterface::SetRawColor(PX, PY, before);
    EfbInterface::SetRawDepth(PX, PY, before_depth);
    static Tev tev;
    tev.Position[0] = PX;
    tev.Position[1] = PY;
    tev.Position[2] = std::min(s32(double(depth) * 16777215.0), 0xFFFFFF);
    for (int k = 0; k < 4; ++k)
      tev.Color[0][k] = tev.Color[1][k] = u8(xfmem.matColor[0] >> (24 - 8 * k));
    tev.SetKonstColors();
    // As in Rasterizer.cpp: an early test comes before the pixel's colour.
    bool passes = true;
    if (bpmem.GetEmulatedZ() == EmulatedZ::Early)
      passes = EfbInterface::ZCompare(PX, PY, tev.Position[2]);
    if (passes)
      tev.Draw();
    const u32 their_depth = ReadRawDepth();
    const u8* const p = EfbInterface::GetPixelPointer(PX, PY, false);
    const u32 raw = p[0] | p[1] << 8 | p[2] << 16;
    const bool their_color = raw != (before_color & 0xFFFFFF);

    // Mine leaves room at both ends.
    const auto depth_of = [](u32 raw_depth) {
      constexpr double MARGIN = SW::CTRGPU::DEPTH_MARGIN;
      return (double(raw_depth) / 16777215.0 - MARGIN) / (1 - 2 * MARGIN);
    };
    constexpr double TOLERANCE = 3e-5;  // the 3DS GPU has 16 bits of precision
    const double mine = depth_of(my_depth), theirs = double(their_depth) / 16777215.0;
    const u32 kind = u32(effect.kind);
    ++kinds[kind];
    const double difference = std::abs(mine - theirs);
    bool ok = difference < TOLERANCE;
    ok &= my_color == their_color;
    if (!ok)
    {
      // Is it so close to what was there that the test could go either way?
      const s32 other = effect.kind == SW::CTRGPU::DepthEffect::Kind::None ?
                            s32(double(depth) * 16777215.0) :
                            tev.Position[2];
      ok = std::abs(double(other) - double(before_depth)) / 16777215.0 < TOLERANCE &&
           difference < 2 * TOLERANCE;
      close += ok;
    }
    // Games add small values. A sum beyond 24 bits begins at the other end again, and mine doesn't.
    const double sum = double(depth) + effect.value;
    if (!ok && effect.kind == SW::CTRGPU::DepthEffect::Kind::Add &&
        (sum < TOLERANCE || sum > 1 - TOLERANCE))
    {
      ++wrapped;
      continue;
    }
    // The colour of a draw that varies must be there, and its depth mustn't be touched.
    if (effect.kind == SW::CTRGPU::DepthEffect::Kind::Varies)
    {
      varies_wrong += !ok;
      ok = my_color && std::abs(mine - double(before_depth) / 16777215.0) < TOLERANCE;
    }
    else
    {
      worst = std::max(worst, ok ? difference : 0);
    }
    if (ok)
      continue;
    ++failed;
    ++wrong[kind];
    if (shown++ >= show)
      continue;
    printf("case %u: depth mine %06x, Dolphin's %06x, before %06x, colour written %d %d; quad "
           "%06x; effect %u %f\n",
           id, my_depth, their_depth, before_depth, my_color, their_color, tev.Position[2], kind,
           effect.value);
    printf("  op %d type %d bias %06x; test %d func %d update %d early %d; %u stages, order %06x "
           "%06x\n",
           int(bpmem.ztex2.op.Value()), int(bpmem.ztex2.type.Value()), u32(bpmem.ztex1.bias),
           int(bpmem.zmode.test_enable), int(bpmem.zmode.func.Value()),
           int(bpmem.zmode.update_enable), int(bpmem.zcontrol.early_ztest), stages,
           u32(bpmem.tevorders[0].hex), u32(bpmem.tevorders[1].hex));
  }
  printf("depth: %u cases (no effect %u, replaced %u, added %u, varying %u), %u wrong (%u %u %u "
         "%u), largest accepted "
         "difference %.2g, %u errors; varying ones that differ from Dolphin: %u; %u where the test "
         "could go either way; %u sums out of range\n",
         cases, kinds[0], kinds[1], kinds[2], kinds[3], failed, wrong[0], wrong[1], wrong[2],
         wrong[3], worst, pica::g_errors, varies_wrong, close, wrapped);
  return failed != 0 || pica::g_errors != 0;
}
