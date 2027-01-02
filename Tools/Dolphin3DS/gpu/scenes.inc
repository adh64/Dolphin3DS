// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Scenes like those of games: the same models come up in each frame, and their display lists and
// arrays in RAM hardly ever change. The renderer keeps the vertices of such draws (CTRGPUKept.cpp).
// Whatever the game does, that has to give the same triangles as converting them each time.

// ---- Models ----

struct Model
{
  Case c;  // its format, and the vertices that its display list has some of
  std::array<u32, 12> strides;
  std::array<u32, 12> entries;
  std::array<u8*, 12> arrays;
  struct UsedArray
  {
    u32 number;
    VertexComponentFormat mode;
    u32 index_offset;
  };
  std::vector<UsedArray> used_arrays;
  // The game takes other arrays in every other frame, if this isn't 0.
  u32 other_arrays = 0;
  u8* commands = nullptr;
  DirectDraw::Draws draws;
  // What makes up the state for it, which is the same each time.
  u32 material = 0;
  bool is_animated = false;  // the game writes to its arrays all the time
  bool is_visible = true;
};

constexpr u32 MAX_MODELS = 48;
constexpr u32 MODEL_COMMANDS = 0x400000;  // address of the first model's
constexpr u32 MAX_COMMANDS_SIZE = 0x10000;
constexpr u32 MODEL_ARRAYS_SIZE = 0x10000;
// Some models have all of their arrays here instead, one right after the other.
constexpr u32 PACKED_ARRAYS = 0x800000;
constexpr u32 MAX_PACKED_SIZE = 0x40000;

static u32 s_last_draws_id = 0;

// Makes up a display list: draws of all kinds, one after the other. Many of them have the same
// vertices, as in a real model.
static void MakeCommands(Model& m)
{
  const u32 stride = GetLoader(m.c).m_vertex_size;
  const bool is_for_lines = m.c.primitive >= Primitive::GX_DRAW_LINES;
  u8* out = m.commands;
  // (Another one for other commands: that is what DirectCommands.cpp takes care of.)
  m.draws = {.begin = out, .id = ++s_last_draws_id};
  for (int left = 1 + R(12); left > 0; --left)
  {
    static constexpr Primitive PRIMITIVES[] = {
        Primitive::GX_DRAW_QUADS,          Primitive::GX_DRAW_QUADS_2,
        Primitive::GX_DRAW_TRIANGLES,      Primitive::GX_DRAW_TRIANGLE_STRIP,
        Primitive::GX_DRAW_TRIANGLE_STRIP, Primitive::GX_DRAW_TRIANGLE_FAN,
        Primitive::GX_DRAW_LINES,          Primitive::GX_DRAW_LINE_STRIP,
        Primitive::GX_DRAW_POINTS};
    const Primitive primitive = PRIMITIVES[is_for_lines ? 6 + R(3) : R(6)];
    // Those with less than three can't be converted in the fast way.
    const u32 count = std::min(Chance(1) ? R(3) : 3 + R(Chance(10) ? 100 : 10), m.c.count);
    if (out + 3 + count * stride > m.commands + MAX_COMMANDS_SIZE - 64)
      break;
    *out++ = u8(0x80 | u32(primitive) << 3);
    Put16(out, count);
    out = std::copy_n(m.c.fifo.data() + R(m.c.count - count + 1) * stride, count * stride, out + 2);
    ++m.draws.num_draws;
    m.draws.num_vertices += count;
  }
  m.draws.end = out;
}

static void MakeModel(Model& m, u32 number)
{
  g_array_offset = number * MODEL_ARRAYS_SIZE;
  g_indexed = Chance(50);
  MakeCase(m.c);
  g_array_offset = 0;
  g_indexed = false;
  for (u32 i = 0; i < 12; ++i)
  {
    const auto array = static_cast<CPArray>(i);
    m.strides[i] = g_main_cp_state.array_strides[array];
    m.entries[i] = g_array_entries[i];
    m.arrays[i] = const_cast<u8*>(VertexLoaderManager::cached_arraybases[array]);
  }
  m.used_arrays.clear();
  const auto add_array = [&m](VertexComponentFormat mode, u32 array) {
    if (IsIndexed(mode))
      m.used_arrays.push_back({array, mode, g_index_offsets[array]});
  };
  add_array(m.c.desc.low.Position, 0);
  add_array(m.c.desc.low.Normal, 1);
  for (u32 i = 0; i < 2; ++i)
    add_array(m.c.desc.low.Color[i], 2 + i);
  for (u32 i = 0; i < 8; ++i)
    add_array(m.c.desc.high.TexCoord[i], 4 + i);
  u8* const ram = Core::System::GetInstance().GetMemory().m_ram;
  m.other_arrays = 0;
  if (Chance(10))
  {
    m.other_arrays = MODEL_ARRAYS_SIZE / 2;
    for (u8* const array : m.arrays)
      std::memcpy(array + m.other_arrays, array, MODEL_ARRAYS_SIZE / 2);
  }
  else if (Chance(50))
  {
    u8* out = ram + PACKED_ARRAYS + number * MAX_PACKED_SIZE;
    const u8* const end = out + MAX_PACKED_SIZE;
    for (const auto& [i, mode, index_offset] : m.used_arrays)
    {
      // (More than what the stride says: elements can overlap.)
      const u32 size = m.entries[i] * m.strides[i] + 36;
      if (size > u32(end - out))
        break;
      std::memcpy(out, m.arrays[i], size);
      m.arrays[i] = out;
      out += size + R(40);
    }
  }
  m.commands = ram + MODEL_COMMANDS + number * MAX_COMMANDS_SIZE;
  MakeCommands(m);
  m.material = g_rng();
  m.is_animated = Chance(10);
}

// Something that the game has written, and that everybody has to be told about.
struct Change
{
  u32 address;
  u32 size;
};

static void Note(const Change& change)
{
  MemoryChanges::OnWritten(change.address, change.size);
}

// The address that the game has for this.
static u32 GetAddress(const u8* data)
{
  const u8* const ram = Core::System::GetInstance().GetMemory().m_ram;
  if (data >= ram && data < ram + Memory::MemoryManager::SIZE)
    return 0x80000000 + u32(data - ram);
  return 0x90000000 + u32(data - g_arrays);
}

// The game writes to one of the arrays.
static Change ChangeArray(const Model& m)
{
  if (m.used_arrays.empty())
    return {};
  const auto& [array, mode, index_offset] = m.used_arrays[R(m.used_arrays.size())];
  const u32 stride = m.strides[array];
  const u32 num_entries = m.entries[array];
  u8* const elements = m.arrays[array] + (Chance(50) ? m.other_arrays : 0);
  u8* begin;
  u32 size;
  if (Chance(30))
  {
    // Many of them change places, so that they still make sense.
    const u32 first = R(num_entries - 1);
    const u32 count = 2 + R(num_entries - 1 - first);
    begin = elements + first * stride;
    size = count * stride;
    std::rotate(begin, begin + (1 + R(count - 1)) * stride, begin + size);
  }
  else
  {
    // One that a vertex has, at best one that is in two of the pages that MemoryChanges has.
    const u32 vertex_size = GetLoader(m.c).m_vertex_size;
    constexpr u32 PAGE_SIZE = 1u << MemoryChanges::PAGE_SHIFT;
    for (int tries = 0; tries < 50; ++tries)
    {
      const u8* const index = m.c.fifo.data() + R(m.c.count) * vertex_size + index_offset;
      begin = elements + (mode == VertexComponentFormat::Index8 ? *index : Common::swap16(index)) %
                             num_entries * stride;
      if (GetAddress(begin) % PAGE_SIZE + 8 > PAGE_SIZE)
        break;
    }
    // Only one of its numbers, or two. It gets them from another one.
    size = 4;
    const u32 offset = R(3) * 4;
    std::memcpy(begin + offset, elements + R(num_entries) * stride + offset, size);
    begin += offset;
  }
  return {.address = GetAddress(begin), .size = size};
}

static void DrawModel(const Model& m, u32 frame, bool keep)
{
  for (u32 i = 0; i < 12; ++i)
  {
    const auto array = static_cast<CPArray>(i);
    g_main_cp_state.array_strides[array] = m.strides[i];
    VertexLoaderManager::cached_arraybases[array] =
        m.arrays[i] + (frame % 2 != 0 ? m.other_arrays : 0);
  }
  DirectDraw::s_dirty |= DirectDraw::DIRTY_FORMAT;
  DirectDraw::Draws draws = m.draws;
  if (!keep)
    draws.id = 0;
  if (draws.num_draws != 0)
    DirectDraw::s_draw(GetLoader(m.c), m.c.desc, m.c.vat, draws);
}

// Makes up all registers.
static void MakeSceneState()
{
  Case unused;
  MakeState(unused);
  if (g_plain)
  {
    MakePlainCoords(unused.desc);
    for (int i = 0; i < 2 && Chance(70); ++i)
    {
      xfmem.color[i].enablelighting = false;
      xfmem.alpha[i].hex = xfmem.color[i].hex;
    }
  }
  MakePixelState();
}

// ---- Tests ----

// The renderer starts, and its memory is as in a new game.
static bool StartScene(u32 seed, bool pictures, GpuTiming timing, RunResult* result)
{
  g_rng.seed(seed);
  pica::SetTiming(timing.timing, seed);
  SW::CTRGPU::g_min_part_size = timing.min_part_size;
  result->parts = FrameSkip::s_gpu_parts;
  pica::g_draw = true;
  pica::LimitLinearMemory(0);
  SW::CTRGPU::g_kept_limits = {};
  if (!Start(true))
    return false;
  MemoryChanges::Reset();
  s_last_draws_id = 0;
  pica::g_draw = pictures;
  pica::ResetStats();
  if (pictures)
    std::memset(pica::Vram(0), 0, 6 << 20);
  FrameSkip::s_max_skip = 0;
  FrameSkip::s_skipping = false;
  SW::CTRGPU::s_next_stamp = 0;
  for (auto* cache : {&VertexLoaderManager::normal_cache, &VertexLoaderManager::tangent_cache,
                      &VertexLoaderManager::binormal_cache})
    cache->fill(0.5f);
  DirectDraw::MarkAllDirty();
  return true;
}

static bool EndScene(bool pictures, RunResult* result)
{
  SW::CTRGPU::SyncGpu();
  pica::SetTiming(pica::Timing::Late);
  result->parts = FrameSkip::s_gpu_parts - result->parts;
  result->triangles = std::move(pica::g_triangles);
  result->states = std::move(pica::g_states);
  result->pica_draws = pica::g_draws;
  result->bending_draws = pica::g_bending_draws;
  result->lists = pica::g_lists;
  result->words = pica::g_command_words;
  if (pictures)
  {
    const u32* const color = static_cast<const u32*>(SW::CTRGPU::GetEfbTexture().data);
    const u32* const depth = static_cast<const u32*>(SW::CTRGPU::GetDepthTexture().data);
    result->color.assign(color, color + GetNumPixels());
    result->depth.assign(depth, depth + GetNumPixels());
    result->screen = pica::g_screen;
  }
  return pica::g_errors == 0;
}

static void EndFrame()
{
  SW::CTRGPU::PresentEfb(MathUtil::Rectangle<int>(0, 0, 640, 480));
  DirectDraw::s_dirty |= DirectDraw::DIRTY_TEXTURES;
  MemoryChanges::OnFrame();
}

static bool PlayScene(u32 seed, bool keep, bool pictures, RunResult* result, GpuTiming timing = {})
{
  if (!StartScene(seed, pictures, timing, result))
    return false;
  g_plain = Chance(90);
  const bool is_short_of_memory = Chance(30);
  u8* const ram = Core::System::GetInstance().GetMemory().m_ram;
  std::memset(ram + 0x100000, 0, 0x200000);
  MakeTextures(Chance(50), is_short_of_memory ? 64 : 0);
  static SavedState other;
  MakeSceneState();
  other.Save();
  MakeSceneState();
  ClearAll();
  static constexpr u32 BLOCK_SIZES[] = {0x800, 0x1000, 0x2000, 0x40000};
  const SW::CTRGPU::KeptLimits limits{.block_size = BLOCK_SIZES[R(4)],
                                      .max_blocks = Chance(30) ? (Chance(50) ? 14 : 30) : 1 + R(4),
                                      .min_left = 0};
  const u32 room = 0x8000 + R(0x60000);
  // The game changes something in one of this many frames, on average.
  const u32 calm = 1 + R(20);
  if (keep)
  {
    SW::CTRGPU::g_kept_limits = limits;
    if (is_short_of_memory)
      pica::LimitLinearMemory(room);
  }

  std::vector<Model> models(1 + R(Chance(20) ? MAX_MODELS : 12));
  for (u32 i = 0; i < models.size(); ++i)
    MakeModel(models[i], i);
  const u32 num_frames = 4 + R(80);
  for (u32 frame = 0; frame < num_frames; ++frame)
  {
    // Into another room now and then.
    const bool changes_room = Chance(4);
    const bool is_calm = R(calm) != 0;
    for (Model& m : models)
    {
      if (Chance(changes_room ? 50 : is_calm ? 0 : 2))
        m.is_visible = !m.is_visible;
      if (Chance(is_calm ? 0 : 2))
        MakeCommands(m);
      if (Chance(m.is_animated ? 80 : is_calm ? 0 : 6))
        Note(ChangeArray(m));
    }
    for (Model& m : models)
    {
      if (!m.is_visible)
        continue;
      const auto rng = g_rng;
      g_rng.seed(m.material);
      for (int changes = R(6); changes > 0; --changes)
        ChangeSomething(other);
      for (int changes = R(3); changes > 0; --changes)
        SetTextureRegisters(R(8), s_textures[R(s_textures.size())]);
      DirectDraw::OnBPWrite(BPMEM_TX_SETMODE0);
      g_rng = rng;
      if (Chance(50))
      {
        const u32 matrix = R(10) * 12;
        RandomMatrix34(&xfmem.posMatrices[matrix], 1, 100);
        DirectDraw::OnXFMemoryWrite(matrix, 12);
      }
      if (Chance(is_calm ? 0 : 5))
        ChangeSomething(other);
      for (int copies = Chance(10) ? 1 + R(4) : 1; copies > 0; --copies)
        DrawModel(m, frame, keep);
      // The next frame's data, if the game is ahead.
      if (Chance(is_calm ? 0 : 2))
        Note(ChangeArray(m));
      pica::PassTime();
    }
    EndFrame();
    // Frames that aren't drawn.
    for (int hidden = Chance(90) ? 0 : R(Chance(80) ? 4 : 300); hidden > 0; --hidden)
      MemoryChanges::OnFrame();
    if (Chance(3))
      pica::VisitHomeMenu();
  }
  g_plain = false;
  return EndScene(pictures, result);
}

static int TestScenes(u32 cases, u32 seed)
{
  const char* const only = getenv("ONLY");
  u32 failed = 0;
  u64 triangles = 0, draws = 0, kept_draws = 0, gpu_draws[2] = {}, words[2] = {};
  for (u32 id = only ? atoi(only) : 0; id < cases; ++id)
  {
    const u32 scene = seed * 1000003 + id;
    const bool pictures = id % 20 == 0;
    RunResult r[2];
    bool ok = PlayScene(scene, false, pictures, &r[0]);
    const u32 draws_before = FrameSkip::s_draws, kept_before = FrameSkip::s_kept_draws;
    ok &= PlayScene(scene, true, pictures, &r[1], GetTiming(id));
    draws += FrameSkip::s_draws - draws_before;
    kept_draws += FrameSkip::s_kept_draws - kept_before;
    triangles += r[0].triangles.size();
    for (int k = 0; k < 2; ++k)
      gpu_draws[k] += r[k].pica_draws, words[k] += r[k].words;
    const std::string what = !ok                          ? "errors" :
                             !MemoryChanges::IsReliable() ? "missed changes" :
                                                            Compare(r[0], r[1], pictures);
    if (!what.empty() && failed++ < 8)
    {
      printf("case %u: %s (%zu and %zu triangles)\n", id, what.c_str(), r[0].triangles.size(),
             r[1].triangles.size());
    }
    if (only)
      break;
  }
  printf("scenes: %u cases, %llu triangles, %u failed. %llu of %llu draws from vertices that were "
         "kept, GPU draws %llu -> %llu, command words %llu -> %llu\n",
         cases, triangles, failed, kept_draws, draws, gpu_draws[0], gpu_draws[1], words[0],
         words[1]);
  return failed != 0;
}

// Draws all models with what the renderer has kept, and then once more without it. Returns whether
// that has given the same triangles.
static bool DrawTwice(const std::vector<Model>& models)
{
  SW::CTRGPU::SyncGpu();
  pica::g_triangles.clear();
  pica::g_states.clear();
  for (const bool keep : {true, false})
  {
    for (const Model& m : models)
      DrawModel(m, 0, keep);
  }
  SW::CTRGPU::SyncGpu();
  const auto& triangles = pica::g_triangles;
  const auto middle = triangles.begin() + triangles.size() / 2;
  const bool are_same = std::equal(triangles.begin(), middle, middle, triangles.end(),
                                   [](const pica::Triangle& a, const pica::Triangle& b) {
                                     return std::memcmp(a.v, b.v, sizeof(a.v)) == 0;
                                   });
  EndFrame();
  return are_same;
}

// The game changes a model that the renderer has kept: usually it's told about it, sometimes a bit
// late, and in the end not at all. The renderer has to find that out itself, and it mustn't keep
// anything any more if it happens a few times.
static int TestKept(u32 cases, u32 seed)
{
  constexpr u32 MAX_MISSED = 3;
  // The renderer compares one in 64 draws with what is in RAM, so it should never take that long.
  constexpr u32 PATIENCE = 1000;
  u32 failed = 0, num_changes = 0, num_unnoticed = 0, longest = 0;
  u64 frames_until_found = 0;
  for (u32 id = getenv("ONLY") ? atoi(getenv("ONLY")) : 0; id < cases; ++id)
  {
    std::string what;
    const auto check = [&what](bool ok, const char* mistake) {
      if (!ok && what.empty())
        what = mistake;
    };
    RunResult result;
    check(StartScene(seed * 1000003 + id, false, {}, &result), "the renderer didn't start");
    g_plain = true;
    MakeTextures(true);
    ClearAll();
    std::vector<Model> models(1 + R(4));
    for (u32 i = 1; i < models.size(); ++i)
    {
      MakeModel(models[i], i);
      models[i].other_arrays = 0;
    }
    // The first one is a model that the renderer keeps, and something that can be seen.
    Model& m = models[0];
    const auto is_kept = [&m] {
      const u32 kept_draws = FrameSkip::s_kept_draws;
      for (int frame = 0; frame < 4 && FrameSkip::s_kept_draws == kept_draws; ++frame)
      {
        DrawModel(m, 0, true);
        EndFrame();
      }
      return FrameSkip::s_kept_draws != kept_draws;
    };
    int tries = 0;
    do
    {
      MakeSceneState();
      DirectDraw::MarkAllDirty();
      MakeModel(m, 0);
      m.other_arrays = 0;
    } while (!is_kept() && ++tries < 200);
    check(tries < 200, "nothing is kept");
    g_plain = false;

    check(DrawTwice(models), "wrong without any changes");
    for (int i = 0; i < 60; ++i)
    {
      // The renderer doesn't keep it at once after something has changed.
      for (int frames = 0; frames < 256 && !is_kept(); frames += 16)
      {
        for (int hidden = 0; hidden < 16; ++hidden)
          MemoryChanges::OnFrame();
      }
      for (int changes = 1 + R(2); changes > 0; --changes)
        Note(ChangeArray(m));
      ++num_changes;
      check(DrawTwice(models), "wrong after a change");
    }
    // A note that only comes a moment later is fine, even if the renderer has already found out.
    for (int i = 0; i < 10; ++i)
    {
      for (int frames = 0; frames < 256 && !is_kept(); frames += 16)
      {
        for (int hidden = 0; hidden < 16; ++hidden)
          MemoryChanges::OnFrame();
      }
      const Change change = ChangeArray(m);
      // One of these draws gets compared.
      for (int k = 0; k < 100; ++k)
        DrawModel(m, 0, true);
      Note(change);
      EndFrame();
      for (int frame = 0; frame < 4; ++frame)
        check(DrawTwice(models), "wrong after a late note");
    }
    check(MemoryChanges::IsReliable(), "late notes count as missing ones");

    // (Those that show. The renderer can also be lucky and notice one before that.)
    u32 unnoticed = 0;
    for (tries = 0; tries < 1000 && unnoticed < MAX_MISSED; ++tries)
    {
      ChangeArray(m);
      if (DrawTwice(models))
        continue;
      ++unnoticed;
      u32 frames = 1;
      while (!DrawTwice(models) && frames < PATIENCE)
        ++frames;
      check(frames < PATIENCE, "it never finds out");
      longest = std::max(longest, frames);
      frames_until_found += frames;
      for (int frame = 0; frame < 40; ++frame)
        check(DrawTwice(models), "wrong after it has found out");
    }
    num_unnoticed += unnoticed;
    check(unnoticed < MAX_MISSED || !MemoryChanges::IsReliable(), "it hasn't counted them");
    const u32 kept_draws = FrameSkip::s_kept_draws;
    for (int frame = 0; frame < 40 && !MemoryChanges::IsReliable(); ++frame)
    {
      ChangeArray(m);
      check(DrawTwice(models) && FrameSkip::s_kept_draws == kept_draws,
            "still relies on what it's told");
    }
    check(EndScene(false, &result), "errors");
    if (!what.empty() && failed++ < 8)
      printf("case %u: %s\n", id, what.c_str());
    if (getenv("ONLY"))
      break;
  }
  printf(
      "kept: %u cases, %u changes, %u without a note were found after %.1f frames on average and "
      "%u at most, %u failed\n",
      cases, num_changes, num_unnoticed,
      num_unnoticed != 0 ? double(frames_until_found) / num_unnoticed : 0, longest, failed);
  return failed != 0;
}
