// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The materials of a real game: takes the "Picture:" lines of a dolphin.log (stopping a game writes them),
// and compares the colours of flat quads as the pixel test does, with random texels and vertex
// colours. It shows which of the game's materials look different from Dolphin, and by how much.
//
//   gpu materials SAMPLES [SEED] [SHOW] < dolphin.log

struct LoggedMaterial
{
  u32 id = 0;
  std::string line;
  std::string draws;
  std::array<u8, 4> low, high;  // of the vertex colours
  std::array<int, 8> formats;   // of the textures, -1 if there is none
  std::vector<std::array<u32, 4>> stages;
};

static std::vector<std::string> Split(const std::string& text, char separator)
{
  std::vector<std::string> parts;
  size_t start = 0;
  while (start <= text.size())
  {
    const size_t end = std::min(text.find(separator, start), text.size());
    if (end > start)
      parts.push_back(text.substr(start, end - start));
    start = end + 1;
  }
  return parts;
}

// Sets the registers that decide about colours. False if the line isn't complete.
static bool SetMaterial(const std::string& line, LoggedMaterial* m)
{
  const auto after = [&line](const char* name) -> const char* {
    const size_t position = line.find(name);
    return position == std::string::npos ? nullptr : line.c_str() + position + std::strlen(name);
  };
  m->line = line;
  unsigned id, draws, vertices, low, high;
  const char* const start = after("Picture: #");
  if (!start ||
      sscanf(start, "%u: %u draws, %u vertices %8x-%8x", &id, &draws, &vertices, &low, &high) != 5)
    return false;
  m->id = id;
  m->draws = std::to_string(draws) + " draws";
  for (int k = 0; k < 4; ++k)
  {
    m->low[k] = u8(low >> (24 - 8 * k));
    m->high[k] = u8(high >> (24 - 8 * k));
  }
  unsigned gen, z, pe, blend, dst, alpha;
  const char* const settings = after("; gen ");
  if (!settings || sscanf(settings, "%x z %x pe %x blend %x dst %x alpha %x", &gen, &z, &pe, &blend,
                          &dst, &alpha) != 6)
    return false;
  bpmem.genMode.hex = gen;
  bpmem.zmode.hex = 0;
  bpmem.zcontrol.hex = pe;
  bpmem.blendmode.hex = blend;
  bpmem.dstalpha.hex = dst;
  bpmem.alpha_test.hex = alpha;
  const char* const channels = after(" chan ");
  const char* const tev = after(" tev ");
  const char* const ksel = after(" ksel ");
  const char* const reg = after(" reg ");
  const char* const konst = after(" konst ");
  if (!channels || !tev || !ksel || !reg || !konst)
    return false;
  xfmem.numChan.numColorChans = atoi(channels);
  const auto stages = Split(std::string(tev, ksel - 6), ' ');
  for (size_t i = 0; i < stages.size() && i < 16; ++i)
  {
    unsigned color, a, order, indirect = 0;
    if (sscanf(stages[i].c_str(), "%x.%x.%x.%x", &color, &a, &order, &indirect) < 3)
      return false;
    bpmem.combiners[i].colorC.hex = color;
    bpmem.combiners[i].alphaC.hex = a;
    u32& orders = Bp()[0x28 + i / 2];
    const int shift = i % 2 * 12;
    orders = (orders & ~(0xFFFu << shift)) | (order & 0xFFF) << shift;
    bpmem.tevind[i].hex = indirect;
    m->stages.push_back({color, a, order, indirect});
  }
  const auto ksels = Split(std::string(ksel, std::strcspn(ksel, ";z")), ' ');
  for (size_t i = 0; i < ksels.size() && i < 8; ++i)
    bpmem.tevksel.ksel[i].hex = strtoul(ksels[i].c_str(), nullptr, 16);
  auto& constants = s_pixel_shader_manager->constants;
  const auto colors = [](const char* text, auto& out) {
    const auto parts = Split(std::string(text, std::min(std::strlen(text), size_t(200))), ' ');
    if (parts.size() < 4)
      return false;
    for (int i = 0; i < 4; ++i)
    {
      const auto numbers = Split(parts[i], '.');
      if (numbers.size() != 4)
        return false;
      for (int k = 0; k < 4; ++k)
        out[i][k] = strtol(numbers[k].c_str(), nullptr, 16);
    }
    return true;
  };
  if (!colors(reg, constants.colors) || !colors(konst, constants.kcolors))
    return false;
  m->formats.fill(-1);
  for (int i = 0; i < 8; ++i)
  {
    const std::string name = "tex " + std::to_string(i) + " coord ";
    if (const char* const t = after(name.c_str()))
    {
      unsigned coord, address, width, height, format;
      if (sscanf(t, "%u: %x %ux%u format %x", &coord, &address, &width, &height, &format) == 5)
        m->formats[i] = format;
    }
  }
  return true;
}

static int TestMaterials(u32 samples, u32 seed, u32 show)
{
  pica::g_record = false;
  pica::g_draw = true;
  if (!Start(true))
    return 1;
  std::vector<std::string> lines;
  char buffer[8192];
  while (fgets(buffer, sizeof(buffer), stdin))
  {
    if (std::strstr(buffer, "Picture: #"))
      lines.emplace_back(buffer, std::strcspn(buffer, "\n"));
  }
  const char* const only = getenv("ONLY");
  u32 different = 0;
  for (const std::string& line : lines)
  {
    LoggedMaterial m;
    double sum = 0;
    int worst = 0;
    u32 wrong = 0, shown = 0, texel_sources = 0;
    bool known = true, exact = true;
    g_rng.seed(seed);
    for (u32 id = 0; id < samples && known; ++id)
    {
      std::memset(static_cast<void*>(&xfmem), 0, sizeof(xfmem));
      std::memset(static_cast<void*>(&bpmem), 0, sizeof(bpmem));
      m = {};
      Case c;
      known = SetMaterial(line, &m);
      if (!known || (only && m.id != u32(atoi(only))))
        break;
      MakeFlatQuad(c, 0.5f);
      bpmem.genMode.numtexgens = 3;
      bpmem.genMode.cull_mode = CullMode::None;
      for (int i = 0; i < 2; ++i)
      {
        for (int k = 0; k < 4; ++k)
        {
          const u32 v = m.low[k] + R(m.high[k] - m.low[k] + 1);
          xfmem.matColor[i] |= v << (24 - 8 * k);
        }
      }
      u8 texels[8][4];
      for (int i = 0; i < 8; ++i)
      {
        for (u8& v : texels[i])
          v = Chance(25) ? 255 : Chance(25) ? 0 : R(256);
        switch (m.formats[i])
        {
        case 0:
        case 1:  // I4, I8
          texels[i][1] = texels[i][2] = texels[i][3] = texels[i][0];
          break;
        case 2:
        case 3:  // IA4, IA8
          texels[i][1] = texels[i][2] = texels[i][0];
          break;
        case 4:  // RGB565
          texels[i][3] = 255;
          break;
        case 14:  // CMPR
          texels[i][3] = Chance(80) ? 255 : 0;
          break;
        }
        MakeFlatTexture(i, texels[i]);
      }
      u8 before[4];  // A B G R
      const bool has_alpha = bpmem.zcontrol.pixel_format == PixelFormat::RGBA6_Z24;
      for (u8& v : before)
        v = has_alpha ? Six(R(256)) : R(256);
      if (!has_alpha)
        before[0] = 255;
      const int limit = 12;
      int mine[4], theirs[4];
      DrawFlatQuad(c, before, mine);
      DrawFlatQuadWithDolphin(before, theirs);
      exact = SW::CTRGPU::GetPixelProgram().exact;
      int difference = 0;
      for (int k = has_alpha ? 0 : 1; k < 4; ++k)
        difference = std::max(difference, std::abs(mine[k] - theirs[k]));
      sum += difference;
      worst = std::max(worst, difference);
      wrong += difference > limit;
      if (difference > limit && shown++ < show)
      {
        printf("  #%u: mine %d %d %d %d, Dolphin's %d %d %d %d, before %d %d %d %d; vertex %08x; "
               "textures",
               m.id, mine[3], mine[2], mine[1], mine[0], theirs[3], theirs[2], theirs[1], theirs[0],
               before[3], before[2], before[1], before[0], xfmem.matColor[0]);
        for (int i = 0; i < 8; ++i)
        {
          if (m.formats[i] >= 0)
            printf(" %d:%02x%02x%02x%02x", i, texels[i][0], texels[i][1], texels[i][2],
                   texels[i][3]);
        }
        printf("\n");
        if (shown == 1)
          DescribePixels();
      }
    }
    if (!known)
    {
      printf("can't read: %s\n", line.substr(0, 200).c_str());
      continue;
    }
    if (only && m.id != u32(atoi(only)))
      continue;
    different += wrong != 0;
    printf("%s #%-3u %-12s %s%s: %5.1f%% differ, average %5.1f, worst %3d | gen %06x blend %04x "
           "alpha %06x tev",
           wrong ? "DIFF" : "ok  ", m.id, m.draws.c_str(), exact ? "exact" : "approx",
           bpmem.genMode.numindstages != 0 ? "+ind" : "    ", 100.0 * wrong / samples,
           sum / samples, worst, bpmem.genMode.hex, bpmem.blendmode.hex, bpmem.alpha_test.hex);
    for (const auto& s : m.stages)
      printf(" %06x.%06x%s", s[0], s[1], s[3] ? ".ind" : "");
    printf("\n");
  }
  printf("materials: %zu, %u of them differ, %u errors\n", lines.size(), different, pica::g_errors);
  return different != 0 || pica::g_errors != 0;
}
