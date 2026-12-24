// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Checks DirectCommands.cpp (and FifoManager::RunFifoInPlace) against OpcodeDecoder with random
// command streams: every draw, copy and interrupt must come at the same point, with the same state.
//
//   commands check CASES [SEED]
//   commands lists CASES [SEED]             the same with display lists that stay for many frames
//   commands unnoticed                      what if it isn't noticed that the game changes them?
//   commands pages CASES [SEED]             are changed pages found among others?
//   commands bench old|new|place FRAMES     the cost of a made-up frame, e.g. under callgrind
//
// AHEAD=1 in the environment: as if the game had gone on with its next frame already.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <unordered_map>
#include <vector>

#include <mutex>
#include "Common/Swap.h"
#include "test.h"
#define private public
#include "VideoCommon/Fifo.h"
#include "VideoCommon/PixelEngine.h"
#undef private
#include "Core/HW/MemoryChanges.h"
#include "Core/System.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/BPStructs.h"
#include "VideoCommon/CPMemory.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/DataReader.h"
#include "VideoCommon/DirectDraw.h"
#include "VideoCommon/FrameSkip.h"
#include "VideoCommon/GeometryShaderManager.h"
#include "VideoCommon/OpcodeDecoding.h"
#include "VideoCommon/PixelShaderManager.h"
#include "VideoCommon/TextureDecoder.h"
#include "VideoCommon/VertexLoaderBase.h"
#include "VideoCommon/VertexLoaderManager.h"
#include "VideoCommon/VideoEvents.h"
#include "VideoCommon/XFMemory.h"
#include "VideoCommon/XFStateManager.h"

static Core::System s_system;
Core::System& Core::System::GetInstance()
{
  return s_system;
}

static std::mt19937 g_rng;
static u32 R(u32 n)
{
  return n ? g_rng() % n : 0;
}
static bool Chance(u32 percent)
{
  return R(100) < percent;
}

// ---- Recording ----

static std::vector<u32> g_events;
static u32 g_num_events, g_num_draws;

static u32 HashWords(u32 hash, const void* data, size_t bytes)
{
  const u32* const words = static_cast<const u32*>(data);
  for (size_t i = 0; i < bytes / 4; ++i)
    hash = (hash ^ words[i]) * 0x01000193 + (hash >> 15);
  return hash;
}

static u32 HashState()
{
  u32 hash = 1;
  // The mask register is as good as any other here, and the XF's own copy of the matrix indices in
  // the CP's registers is only for VertexShaderManager.
  hash = HashWords(hash, &bpmem, sizeof(bpmem));
  hash = HashWords(hash, &xfmem, sizeof(xfmem));
  const CPState& cp = g_main_cp_state;
  hash = HashWords(hash, &cp.array_bases, sizeof(cp.array_bases));
  hash = HashWords(hash, &cp.array_strides, sizeof(cp.array_strides));
  hash = HashWords(hash, &cp.vtx_desc, sizeof(cp.vtx_desc));
  hash = HashWords(hash, &cp.vtx_attr, sizeof(cp.vtx_attr));
  const auto& constants = s_system.GetPixelShaderManager().constants;
  hash = HashWords(hash, &constants.colors, sizeof(constants.colors));
  hash = HashWords(hash, &constants.kcolors, sizeof(constants.kcolors));
  return hash;
}

void Record(std::initializer_list<u32> values)
{
  g_events.insert(g_events.end(), values);
  g_events.push_back(HashState());
  ++g_num_events;
}

static u32 g_cycles_before = 0;
u32 EventTime(int cycles)
{
  return g_cycles_before + u32(cycles);
}

static bool g_record_draws = true;
static u32 g_sink;

static void OnDraw(const VertexLoaderBase& loader, const TVtxDesc& desc, const VAT& vat,
                   OpcodeDecoder::Primitive primitive, u32 count, const u8* src);
static void CheckId(const DirectDraw::Draws& draws, u32 vertex_size);
// Commands that come in one go have to be the same ones as those that come one by one.
static u64 g_num_runs = 0, g_run_draws = 0;
static void OnDraws(const VertexLoaderBase& loader, const TVtxDesc& desc, const VAT& vat,
                    const DirectDraw::Draws& draws)
{
  if (!g_record_draws)
  {
    g_sink += draws.num_vertices + draws.begin[0] + DirectDraw::s_dirty;
    DirectDraw::s_dirty = 0;
    return;
  }
  ++g_num_runs;
  g_run_draws += draws.num_draws;
  CheckId(draws, loader.m_vertex_size);
  u32 num_draws = 0, num_vertices = 0;
  const u8* command = draws.begin;
  while (command < draws.end)
  {
    const u32 count = DirectDraw::GetVertexCount(command);
    if (count != 0)
      OnDraw(loader, desc, vat, DirectDraw::GetPrimitive(command), count, command + 3);
    if (((*command ^ *draws.begin) & 0xC7) != 0 ||
        DirectDraw::IsForLines(command) != DirectDraw::IsForLines(draws.begin))
      Record({EVENT_UNKNOWN, 0xBAD1});
    ++num_draws;
    num_vertices += count;
    command += 3 + count * loader.m_vertex_size;
  }
  if (command != draws.end || num_draws != draws.num_draws || num_vertices != draws.num_vertices)
    Record({EVENT_UNKNOWN, 0xBAD2});
}

static void OnDraw(const VertexLoaderBase& loader, const TVtxDesc& desc, const VAT& vat,
                   OpcodeDecoder::Primitive primitive, u32 count, const u8* src)
{
  if (!g_record_draws)
  {
    g_sink += count + src[0] + DirectDraw::s_dirty;
    DirectDraw::s_dirty = 0;
    return;
  }
  ++g_num_draws;
  std::vector<u8> data(src, src + count * loader.m_vertex_size);
  data.resize((data.size() + 3) & ~3);
  u32 bases = 0;
  for (const auto array : {CPArray::Position, CPArray::Normal, CPArray::Color0, CPArray::Color1,
                           CPArray::TexCoord0, CPArray::TexCoord7})
  {
    bases =
        bases * 31 + u32(VertexLoaderManager::cached_arraybases[array] - s_system.m_memory.m_ram);
  }
  Record({EVENT_DRAW, u32(loader.m_vertex_size), desc.low.Hex, desc.high.Hex, vat.g0.Hex,
          vat.g1.Hex, vat.g2.Hex, u32(primitive), count, HashWords(7, data.data(), data.size()),
          DirectDraw::s_dirty, bases});
  DirectDraw::s_dirty = 0;
}

static void Reset()
{
  g_events.clear();
  g_num_events = g_num_draws = 0;
  g_cycles_before = 0;
  std::memset(static_cast<void*>(&bpmem), 0, sizeof(bpmem));
  bpmem.bpMask = 0xFFFFFF;
  std::memset(static_cast<void*>(&xfmem), 0, sizeof(xfmem));
  std::memset(static_cast<void*>(&g_main_cp_state), 0, sizeof(g_main_cp_state));
  auto& constants = s_system.GetPixelShaderManager().constants;
  std::memset(static_cast<void*>(&constants), 0, sizeof(constants));
  VertexLoaderManager::MarkAllDirty();
  for (auto& base : VertexLoaderManager::cached_arraybases)
    base = s_system.m_memory.m_ram;
  DirectDraw::MarkAllDirty();
  DirectDraw::s_draw = OnDraws;
  FrameSkip::s_skipping = false;
  FrameSkip::s_auto_skip = {};
  FrameSkip::s_commands = 0;
  s_system.GetFifo().ResetVideoBuffer();
}

// ---- Streams ----

using Stream = std::vector<u8>;
static void Put8(Stream& s, u32 v)
{
  s.push_back(u8(v));
}
static void Put16(Stream& s, u32 v)
{
  Put8(s, v >> 8);
  Put8(s, v);
}
static void Put32(Stream& s, u32 v)
{
  Put16(s, v >> 16);
  Put16(s, v);
}

static void PutBP(Stream& s, u32 address, u32 value)
{
  Put8(s, 0x61);
  Put32(s, (address << 24) | (value & 0xFFFFFF));
}
static void PutCP(Stream& s, u32 address, u32 value)
{
  Put8(s, 0x08);
  Put8(s, address);
  Put32(s, value);
}

// The vertex formats that the generator uses, as VCD and VAT.
struct Format
{
  u32 vcd_lo, vcd_hi, vat_a, vat_b, vat_c;
};
static Format MakeFormat()
{
  TVtxDesc desc{};
  desc.low.PosMatIdx = Chance(20);
  desc.low.Tex0MatIdx = Chance(10);
  const auto component = [](u32 absent) {
    return static_cast<VertexComponentFormat>(Chance(absent) ? 0 : 1 + R(3));
  };
  desc.low.Position = static_cast<VertexComponentFormat>(1 + R(3));
  desc.low.Normal = component(50);
  desc.low.Color0 = component(40);
  desc.low.Color1 = component(80);
  desc.high.Tex0Coord = component(30);
  desc.high.Tex1Coord = component(70);
  desc.high.Tex7Coord = component(60);
  VAT vat{};
  vat.g0.PosElements = static_cast<CoordComponentCount>(R(2));
  vat.g0.PosFormat = static_cast<ComponentFormat>(R(5));
  vat.g0.PosFrac = R(32);
  vat.g0.NormalElements = static_cast<NormalComponentCount>(R(2));
  vat.g0.NormalFormat = static_cast<ComponentFormat>(R(3) == 0 ? 1 : R(2) ? 3 : 4);
  vat.g0.Color0Elements = static_cast<ColorComponentCount>(R(2));
  vat.g0.Color0Comp = static_cast<ColorFormat>(R(6));
  vat.g0.Color1Elements = static_cast<ColorComponentCount>(R(2));
  vat.g0.Color1Comp = static_cast<ColorFormat>(R(6));
  vat.g0.Tex0CoordElements = static_cast<TexComponentCount>(R(2));
  vat.g0.Tex0CoordFormat = static_cast<ComponentFormat>(R(5));
  vat.g0.ByteDequant = true;
  vat.g1.Tex1CoordElements = static_cast<TexComponentCount>(R(2));
  vat.g1.Tex1CoordFormat = static_cast<ComponentFormat>(R(5));
  vat.g2.Tex7CoordElements = static_cast<TexComponentCount>(R(2));
  vat.g2.Tex7CoordFormat = static_cast<ComponentFormat>(R(5));
  return {desc.low.Hex, desc.high.Hex, vat.g0.Hex, vat.g1.Hex, vat.g2.Hex};
}

constexpr u32 RAM_SIZE = Memory::MemoryManager::SIZE;
// Where display lists and arrays are.
constexpr u32 LISTS = 0x100000, NUM_LISTS = 32, LIST_SIZE = 0x1000;

struct Generator
{
  std::vector<Format> formats;
  // What the stream has set up, to know how long vertices are.
  CPState state;
  u32 bp[256] = {};
  bool lists = true;

  u32 VertexSize(u32 vat) const
  {
    return VertexLoaderBase::GetVertexSize(state.vtx_desc, state.vtx_attr[vat]);
  }
  void CP(Stream& s, u32 address, u32 value)
  {
    PutCP(s, address, value);
    state.LoadCPReg(address, value);
  }
  void BP(Stream& s)
  {
    static const u8 COMMON[] = {0x00, 0x20, 0x21, 0x22, 0x28, 0x29, 0x30, 0x31, 0x40, 0x41,
                                0x42, 0x43, 0x45, 0x47, 0x48, 0x55, 0x56, 0x59, 0x65, 0x66,
                                0x80, 0x84, 0x88, 0x8C, 0x90, 0x94, 0x98, 0xC0, 0xC1, 0xC2,
                                0xC3, 0xE0, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xF3,
                                0xF6, 0xF7, 0xFE, 0x57, 0x64, 0x63, 0x44, 0x23};
    const u32 address = Chance(70) ? COMMON[R(std::size(COMMON))] : R(256);
    u32 value = Chance(30) ? bp[address] : Chance(50) ? R(8) : g_rng() & 0xFFFFFF;
    // Copying more than there is in RAM isn't of interest here, nor is reading TMEM contents.
    if (address == 0x66 || address == 0x63 || address == 0x60)
      value = 0;
    if (address == 0x64)
      value &= 0x3FF;
    if (address == 0x65)
      value &= 0x3FF;
    if (address == 0x4B)
      value &= 0x7FFF;
    if (address == 0x4D)
      value &= 0xF;
    if (address == 0x4A || address == 0x49)
      value &= 0x3FF;
    PutBP(s, address, value);
    bp[address] = value;
  }
  void XF(Stream& s)
  {
    const u32 count = Chance(60) ? 12 : 1 + R(16);
    const u32 address = Chance(40) ? R(0x100) & ~3u :
                        Chance(30) ? 0x400 + R(0x70) :
                        Chance(30) ? 0x500 + R(0x190) :
                        Chance(60) ? 0x1000 + R(0x70) :
                        Chance(50) ? 0xFF0 + R(0x20) :
                                     R(0x10000);
    Put8(s, 0x10);
    Put32(s, ((count - 1) << 16) | address);
    const u32 kind = R(3);
    for (u32 i = 0; i < count; ++i)
      Put32(s, kind == 0 ? 0 : kind == 1 ? R(3) : g_rng());
  }
  void Draw(Stream& s, bool in_list)
  {
    const u32 vat = R(8);
    const u32 count = Chance(5) ? 0 : Chance(95) ? 1 + R(12) : R(in_list ? 40 : 600);
    Put8(s, 0x80 | (R(8) << 3) | vat);
    Put16(s, count);
    for (u32 i = 0; i < count * VertexSize(vat); ++i)
      Put8(s, Chance(50) ? 0 : R(256));
  }
  void Command(Stream& s, bool in_list)
  {
    const u32 kind = R(100);
    if (kind < 45)
      BP(s);
    else if (kind < 60)
      XF(s);
    else if (kind < 72)
      Draw(s, in_list);
    else if (kind < 76)
    {
      const Format& f = formats[R(formats.size())];
      CP(s, 0x50, f.vcd_lo);
      CP(s, 0x60, f.vcd_hi);
    }
    else if (kind < 80)
    {
      const Format& f = formats[R(formats.size())];
      const u32 vat = R(8);
      // Often only one of them, so that nothing else makes up for a change that went unnoticed.
      const u32 parts = Chance(50) ? 7 : 1 << R(3);
      if (parts & 1)
        CP(s, 0x70 + vat, f.vat_a);
      if (parts & 2)
        CP(s, 0x80 + vat, f.vat_b);
      if (parts & 4)
        CP(s, 0x90 + vat, f.vat_c);
    }
    else if (kind < 84)
    {
      // Array bases (some of them aren't in RAM), strides, matrix indices, and what isn't a
      // register.
      const u32 which = R(5);
      if (which == 0)
      {
        // The old reader doesn't check where the arrays for the XF are.
        const u32 array = R(16);
        CP(s, 0xA0 + array, Chance(90) || array >= 12 ? 0x200000 + R(0x500000) : g_rng());
      }
      else if (which == 1)
        CP(s, 0xB0 + R(16), R(64));
      else if (which == 2)
        CP(s, 0x30, g_rng());
      else if (which == 3)
        CP(s, 0x40, g_rng());
      else
        CP(s, Chance(50) ? 0x20 : 0xC0 + R(64), R(2));
    }
    else if (kind < 88)
    {
      Put8(s, 0x20 + R(4) * 8);
      const u32 size = R(16), address = Chance(70) ? R(0x700) : R(0xFF0);
      Put32(s, (R(100) << 16) | (size << 12) | address);
    }
    else if (kind < 92)
    {
      const u32 n = 1 + R(40);
      for (u32 i = 0; i < n; ++i)
        Put8(s, 0);
    }
    else if (kind < 95)
      Put8(s, Chance(40) ? 0x44 : Chance(50) ? 0x48 : 0xC0 + R(64));
    else if (lists)
    {
      Put8(s, 0x40);
      Put32(s, LISTS + R(NUM_LISTS) * LIST_SIZE + R(32));
      Put32(s, list_size + R(32));
    }
  }
  u32 list_size = 0;
};

// Display lists only draw, as the generator must know the vertex size at every draw: they set the
// format first.
static void MakeLists(Generator& g)
{
  u8* const ram = s_system.m_memory.m_ram;
  for (u32 i = 0; i < NUM_LISTS; ++i)
  {
    Stream s;
    while (s.size() < LIST_SIZE / 2)
    {
      const u32 kind = R(10);
      if (kind < 6)
        g.BP(s);
      else if (kind < 9)
        g.XF(s);
      else if (kind == 9 && Chance(20))
      {
        // A list in a list isn't run.
        Put8(s, 0x40);
        Put32(s, LISTS);
        Put32(s, 64);
      }
    }
    s.resize(LIST_SIZE);
    std::memcpy(ram + LISTS + i * LIST_SIZE, s.data(), LIST_SIZE);
  }
  g.list_size = LIST_SIZE;
}

struct Result
{
  std::vector<u32> events;
  u32 num_events, num_draws, hash, cycles, commands;
  bool operator==(const Result&) const = default;
};
static Result Finish(u32 cycles)
{
  return {g_events, g_num_events, g_num_draws, HashState(), cycles, FrameSkip::s_commands.load()};
}

static Result RunOld(const Stream& s)
{
  Reset();
  OpcodeDecoder::g_record_fifo_data = true;
  u32 cycles = 0;
  u8* const data = const_cast<u8*>(s.data());
  const u8* const end = OpcodeDecoder::RunFifo(DataReader(data, data + s.size()), &cycles);
  OpcodeDecoder::g_record_fifo_data = false;
  if (end != s.data() + s.size())
    printf("the old reader left %d bytes\n", int(s.data() + s.size() - end));
  return Finish(cycles);
}

static Result RunNew(const Stream& s)
{
  Reset();
  u32 cycles = 0;
  const u32 used = DirectDraw::RunCommands(s.data(), s.size(), &cycles);
  if (used != s.size())
    printf("the new reader left %d bytes\n", int(s.size() - used));
  return Finish(cycles);
}

// In parts of any size, that are anywhere in RAM.
static Result RunInPlace(const Stream& s, u32 max_part)
{
  Reset();
  auto& fifo = s_system.GetFifo();
  u8* const ram = s_system.m_memory.m_ram;
  constexpr u32 AREA = 0x800000, AREA_SIZE = 0x400000;
  u32 cycles = 0;
  for (size_t pos = 0; pos < s.size();)
  {
    const u32 size = u32(std::min<size_t>(s.size() - pos, 32 * (1 + R(max_part / 32))));
    const u32 address = AREA + (R(AREA_SIZE - size) & ~31u);
    std::memcpy(ram + address, s.data() + pos, size);
    cycles += fifo.RunFifoInPlace(address, size);
    g_cycles_before = cycles;
    // It must not come back to this.
    std::memset(ram + address, 0x61, size);
    pos += size;
  }
  if (fifo.m_video_buffer_write_ptr != fifo.m_video_buffer_read_ptr)
    printf("the buffer still has %d bytes\n",
           int(fifo.m_video_buffer_write_ptr - fifo.m_video_buffer_read_ptr));
  return Finish(cycles);
}

static bool Compare(const char* name, u32 seed, const Result& a, const Result& b)
{
  if (a == b)
    return true;
  size_t i = 0;
  while (i < a.events.size() && i < b.events.size() && a.events[i] == b.events[i])
    ++i;
  printf("seed %u, %s: events %u/%u draws %u/%u hash %08x/%08x cycles %u/%u commands %u/%u, first "
         "difference at word %zu: %08x/%08x\n",
         seed, name, a.num_events, b.num_events, a.num_draws, b.num_draws, a.hash, b.hash, a.cycles,
         b.cycles, a.commands, b.commands, i, i < a.events.size() ? a.events[i] : 0,
         i < b.events.size() ? b.events[i] : 0);
  return false;
}

static int Check(u32 cases, u32 seed)
{
  u32 failed = 0;
  u64 events = 0, draws = 0, commands = 0, bytes = 0;
  for (u32 i = 0; i < cases; ++i)
  {
    g_rng.seed(seed + i);
    s_system.m_is_wii = Chance(50);
    u8* const ram = s_system.m_memory.m_ram;
    // Arrays: small numbers, so that some matrices come out the same.
    for (u32 k = 0; k < 0x40000; k += 4)
    {
      const u32 value = R(4) ? 0 : g_rng();
      std::memcpy(ram + R(RAM_SIZE / 4) * 4, &value, 4);
    }
    Generator g;
    for (int k = 0; k < 6; ++k)
      g.formats.push_back(MakeFormat());
    MakeLists(g);
    Stream s;
    // A valid format in every group before the first draw.
    g.CP(s, 0x50, g.formats[0].vcd_lo);
    g.CP(s, 0x60, g.formats[0].vcd_hi);
    for (u32 vat = 0; vat < 8; ++vat)
    {
      const Format& f = g.formats[vat % g.formats.size()];
      g.CP(s, 0x70 + vat, f.vat_a);
      g.CP(s, 0x80 + vat, f.vat_b);
      g.CP(s, 0x90 + vat, f.vat_c);
    }
    const u32 length = 200 + R(3000);
    for (u32 k = 0; k < length; ++k)
      g.Command(s, false);
    // The FIFO comes in whole bursts.
    s.resize((s.size() + 31) & ~31u);

    const Result old = RunOld(s);
    bool ok = Compare("in one piece", seed + i, old, RunNew(s));
    for (const u32 part : {32u, 256u, 4096u, 65536u})
    {
      const Result in_place = RunInPlace(s, part);
      // Runs of zeros are cut where the parts end, so only the number of commands may differ.
      Result expected = old;
      expected.commands = in_place.commands;
      ok &= Compare("in place", seed + i, expected, in_place);
    }
    failed += !ok;
    events += old.num_events;
    draws += old.num_draws;
    commands += old.commands;
    bytes += s.size();
  }
  printf("%u of %u streams differ (%llu commands, %llu events with %llu draws, %llu KB)\n", failed,
         cases, commands, events, draws, bytes / 1024);
  return failed != 0;
}

// ---- Display lists that stay ----

// Where the models of CheckLists() are, and how many bytes each of them has.
constexpr u32 MODELS = 0x400000, MODEL_SIZE = 0x1400;

// A display list that draws something. The game calls it again and again.
struct Model
{
  u32 address;
  u32 size;  // of the list, in whole cache lines
  u32 vat;
  Format format;
  bool sets_format;
  // All of its vertices are zeros, so that it also makes sense with smaller ones.
  bool is_empty;
};

// What the game writes to its RAM.
struct Change
{
  u32 address;
  Stream data;
  // How the change is noted: not at all, now, or as if the video thread had gone on to its next
  // frame since then.
  enum class Note
  {
    None,
    Now,
    Late
  } note;
};

struct Step
{
  std::vector<Change> changes;
  Stream commands;
  bool is_hidden;
  // After the commands.
  u32 num_frames;
};

static void ChangeFormat(Generator& g, Stream& s, const Format& format, u32 vat)
{
  g.CP(s, 0x50, format.vcd_lo);
  g.CP(s, 0x60, format.vcd_hi);
  g.CP(s, 0x70 + vat, format.vat_a);
  g.CP(s, 0x80 + vat, format.vat_b);
  g.CP(s, 0x90 + vat, format.vat_c);
}

// Another format whose vertices have the same size.
static Format MakeSimilarFormat(Format format)
{
  VAT vat{};
  vat.g0.Hex = format.vat_a;
  vat.g0.PosFrac = R(32);
  if (vat.g0.Tex0CoordFormat == ComponentFormat::Short)
    vat.g0.Tex0CoordFormat = ComponentFormat::UShort;
  format.vat_a = vat.g0.Hex;
  return format;
}

static u32 GetVertexSize(const Format& format)
{
  TVtxDesc desc{};
  desc.low.Hex = format.vcd_lo;
  desc.high.Hex = format.vcd_hi;
  VAT vat{};
  vat.g0.Hex = format.vat_a;
  vat.g1.Hex = format.vat_b;
  vat.g2.Hex = format.vat_c;
  return VertexLoaderBase::GetVertexSize(desc, vat);
}

// Fills in all but the address.
static Stream MakeModel(const std::vector<Format>& formats, Model& model)
{
  model.format = formats[R(formats.size())];
  model.vat = R(8);
  model.sets_format = Chance(20);
  model.is_empty = Chance(15);
  const u32 vertex_size = GetVertexSize(model.format);

  Generator g;
  Stream s;
  if (model.sets_format)
    ChangeFormat(g, s, model.format, model.vat);
  const u32 max_size = Chance(50) ? MODEL_SIZE : 64 + R(MODEL_SIZE - 64);
  while (true)
  {
    Stream part;
    const u32 kind = R(100);
    if (kind < 8)
      g.BP(part);
    else if (kind < 10)
      g.XF(part);
    else if (kind < 12)
      part.resize(1 + R(40));
    else
    {
      const bool is_for_lines = Chance(10);
      const u32 num_draws = 1 + R(12);
      for (u32 i = 0; i < num_draws; ++i)
      {
        const u32 count = Chance(5) ? 0 : Chance(95) ? 1 + R(9) : R(60);
        Put8(part, 0x80 | ((is_for_lines ? 5 + R(3) : R(5)) << 3) | model.vat);
        Put16(part, count);
        for (u32 k = 0; k < count * vertex_size; ++k)
          Put8(part, model.is_empty || Chance(50) ? 0 : R(256));
      }
    }
    if (s.size() + part.size() > max_size)
      break;
    s.insert(s.end(), part.begin(), part.end());
  }
  s.resize((s.size() + 31) & ~31u);
  // Some lists end in the middle of a command. (The new reader may forget the formats of such a
  // list on purpose, when the game is ahead.)
  const bool is_cut = !model.sets_format && Chance(10);
  model.size = std::max(32u, u32(s.size()) - (is_cut ? 32 * R(4) : 0));
  s.resize(MODEL_SIZE);
  return s;
}

static void Apply(const Change& change)
{
  std::memcpy(s_system.m_memory.m_ram + change.address, change.data.data(), change.data.size());
  if (change.note == Change::Note::None)
    return;
  const u32 now = MemoryChanges::GetTime();
  if (change.note == Change::Note::Late)
    MemoryChanges::s_state.time = now - 1;
  MemoryChanges::OnWritten((Chance(50) ? 0x80000000 : 0) | change.address, change.data.size());
  MemoryChanges::s_state.time = now;
}

// What each number for some draws has stood for.
struct DrawsWithId
{
  const u8* begin;
  u32 vertex_size;
  u32 hash;
  bool operator==(const DrawsWithId&) const = default;
};
static std::unordered_map<u32, DrawsWithId> g_draws_by_id;
static u32 g_num_ids, g_num_repeated_ids, g_num_wrong_ids;

static void CheckId(const DirectDraw::Draws& draws, u32 vertex_size)
{
  if (draws.id == 0)
    return;
  std::vector<u8> data(draws.begin, draws.end);
  data.resize((data.size() + 3) & ~3);
  const DrawsWithId value{draws.begin, vertex_size, HashWords(7, data.data(), data.size())};
  const auto [it, is_new] = g_draws_by_id.try_emplace(draws.id, value);
  ++(is_new ? g_num_ids : g_num_repeated_ids);
  g_num_wrong_ids += it->second != value;
}

static Result RunSteps(const std::vector<Step>& steps, bool with_old_reader)
{
  Reset();
  MemoryChanges::Reset();
  u32 cycles = 0;
  for (const Step& step : steps)
  {
    for (const Change& change : step.changes)
      Apply(change);
    FrameSkip::s_skipping = step.is_hidden;
    g_cycles_before = cycles;
    u32 used = 0;
    u32 step_cycles = 0;
    u8* const data = const_cast<u8*>(step.commands.data());
    const u32 size = step.commands.size();
    if (with_old_reader)
    {
      OpcodeDecoder::g_record_fifo_data = true;
      used = OpcodeDecoder::RunFifo(DataReader(data, data + size), &step_cycles) - data;
      OpcodeDecoder::g_record_fifo_data = false;
    }
    else
    {
      used = DirectDraw::RunCommands(data, size, &step_cycles);
    }
    if (used != size)
      printf("%u bytes are left\n", size - used);
    cycles += step_cycles;
    for (u32 i = 0; i < step.num_frames; ++i)
      MemoryChanges::OnFrame();
  }
  return Finish(cycles);
}

// The new reader only walks over the draws of a model once. Whatever the game does with its models,
// the result has to be the same as if it had walked over them each time.
static int CheckLists(u32 cases, u32 seed)
{
  u32 failed = 0;
  u32 num_draws = 0;
  g_num_ids = g_num_repeated_ids = 0;
  for (u32 i = 0; i < cases; ++i)
  {
    g_rng.seed(seed + i);
    s_system.m_is_wii = Chance(50);
    u8* const ram = s_system.m_memory.m_ram;

    Generator g;
    g.lists = false;
    for (int k = 0; k < 6; ++k)
      g.formats.push_back(MakeFormat());

    // They follow each other closely, so that most have a page in common with others.
    std::vector<Model> models(1 + R(24));
    std::vector<Stream> contents;
    for (Model& model : models)
    {
      model.address = MODELS + u32(&model - models.data()) * MODEL_SIZE;
      contents.push_back(MakeModel(g.formats, model));
      std::memcpy(ram + model.address, contents.back().data(), MODEL_SIZE);
    }
    const std::vector<u8> old_ram(ram + MODELS, ram + MODELS + models.size() * MODEL_SIZE);

    std::vector<Step> steps(1 + R(60));
    ChangeFormat(g, steps[0].commands, g.formats[0], 0);
    for (Step& step : steps)
    {
      const u32 num_changes = &step == &steps[0] || Chance(40) ? 0 : R(4);
      for (u32 k = 0; k < num_changes; ++k)
      {
        const u32 index = R(models.size());
        Model& model = models[index];
        Stream& data = contents[index];
        const auto note = Chance(70) ? Change::Note::Now : Change::Note::Late;
        if (Chance(60))
        {
          // Another model.
          data = MakeModel(g.formats, model);
          step.changes.push_back({model.address, data, note});
        }
        else if (Chance(20))
        {
          // Nothing really changes.
          step.changes.push_back({model.address, data, note});
        }
        else
        {
          // Some draws at the end get other vertices, but not more or less of them.
          const u32 vertex_size = GetVertexSize(model.format);
          u32 last = 0;
          for (u32 pos = model.sets_format ? 30 : 0; pos + 3 <= model.size;)
          {
            if (data[pos] < 0x80 || data[pos] >= 0xC0)
              break;
            const u32 size = 3 + (data[pos + 1] << 8 | data[pos + 2]) * vertex_size;
            if (pos + size > MODEL_SIZE)
              break;
            last = pos;
            pos += size;
          }
          const u32 count = data[last] < 0x80 ? 0 : data[last + 1] << 8 | data[last + 2];
          for (u32 byte = 0; byte < count * vertex_size; ++byte)
            data[last + 3 + byte] ^= model.is_empty ? 0 : R(256);
          // Mostly, only the cache lines with that are written back.
          const bool writes_all = Chance(25);
          const u32 begin = writes_all ? 0 : last & ~31u;
          const u32 end = writes_all ?
                              MODEL_SIZE :
                              std::min((last + 3 + count * vertex_size + 31) & ~31u, MODEL_SIZE);
          step.changes.push_back(
              {model.address + begin, Stream(data.begin() + begin, data.begin() + end), note});
        }
      }

      const u32 num_calls = R(2 * models.size() + 1);
      for (u32 k = 0; k < num_calls; ++k)
      {
        if (Chance(10))
          g.Command(step.commands, false);
        const Model& model = models[R(models.size())];
        Format format = model.format;
        if (Chance(20))
          format = MakeSimilarFormat(format);
        // (The list may set the format itself.)
        Stream unused;
        ChangeFormat(g, model.sets_format && Chance(50) ? unused : step.commands, format,
                     model.vat);
        if (model.is_empty && !model.sets_format && Chance(50))
        {
          const Format& other = g.formats[R(g.formats.size())];
          if (GetVertexSize(other) < GetVertexSize(model.format))
            ChangeFormat(g, step.commands, other, model.vat);
        }
        Put8(step.commands, 0x40);
        Put32(step.commands, model.address);
        Put32(step.commands,
              model.sets_format || Chance(95) ? model.size : 32 * (1 + R(model.size / 32)));
        if (model.sets_format)
          ChangeFormat(g, unused, model.format, model.vat);
      }
      step.is_hidden = Chance(40);
      step.num_frames = Chance(20) ? 0 : Chance(90) ? 1 : R(600);
    }

    const auto run = [&](bool with_old_reader) {
      std::memcpy(ram + MODELS, old_ram.data(), old_ram.size());
      g_rng.seed(seed + i);
      return RunSteps(steps, with_old_reader);
    };
    const Result expected = run(true);
    g_num_wrong_ids = 0;
    bool ok = Compare("lists", seed + i, expected, run(false));
    // And another game after that, whose models are the same as this one's were in the beginning.
    ok &= Compare("lists again", seed + i, expected, run(false));
    if (g_num_wrong_ids != 0)
    {
      printf("seed %u: %u draws had a number that stands for others\n", seed + i, g_num_wrong_ids);
      ok = false;
    }
    if (!MemoryChanges::IsReliable())
    {
      printf("seed %u: noted changes look like others\n", seed + i);
      ok = false;
    }
    failed += !ok;
    num_draws += expected.num_draws;
  }
  printf("%u of %u games differ (%u draws, %u runs of them were known, %u times)\n", failed, cases,
         num_draws, g_num_ids, g_num_repeated_ids);
  return failed != 0;
}

// HaveChanged() looks at several pages at once. This does it one by one.
static int CheckPages(u32 cases, u32 seed)
{
  constexpr u32 NUM_USED = 24;
  g_rng.seed(seed);
  u32 failed = 0, num_changed = 0;
  for (u32 i = 0; i < cases; ++i)
  {
    const u32 now = 1000 + R(1000);
    MemoryChanges::s_state.time = now;
    const u32 first_used = R(MemoryChanges::NUM_PAGES - NUM_USED + 1);
    // Often, only a few of them are new.
    const u32 percent = std::array{0, 3, 20, 100}[R(4)];
    std::array<u32, NUM_USED> ages;
    for (u32 k = 0; k < NUM_USED; ++k)
    {
      ages[k] = Chance(percent) ? R(8) : 8 + R(248);
      MemoryChanges::s_state.pages[first_used + k] = u8(now - ages[k]);
    }
    const u32 first = R(NUM_USED), count = R(NUM_USED - first + 1);
    const u32 age = Chance(80) ? R(8) : R(MemoryChanges::MAX_AGE + 3);
    bool expected = age > MemoryChanges::MAX_AGE;
    for (u32 k = first; k < first + count; ++k)
      expected |= ages[k] <= age + 1;
    num_changed += expected;
    if (MemoryChanges::HaveChanged({.first = first_used + first, .count = count}, now - age) ==
        expected)
    {
      continue;
    }
    if (failed++ < 5)
      printf("seed %u, case %u: %u pages from %u on, %u frames\n", seed, i, count, first, age);
  }
  printf("%u of %u answers wrong (%u times, something had changed)\n", failed, cases, num_changed);
  return failed != 0;
}

// If the game changes the draws in a way that isn't noticed, that has to be found out soon, and
// after a few times nothing may be relied on any more.
static int CheckUnnoticedChanges()
{
  g_rng.seed(1);
  u8* const ram = s_system.m_memory.m_ram;
  Generator g;
  const Format format = MakeFormat();
  const u32 vertex_size = GetVertexSize(format);
  Stream commands;
  ChangeFormat(g, commands, format, 0);
  Put8(commands, 0x40);
  Put32(commands, MODELS);
  Put32(commands, MODEL_SIZE);

  // The model is one strip of triangles after the other, as many as there are in `counts`.
  const auto write_model = [&](std::initializer_list<u32> counts) {
    Stream s;
    for (const u32 count : counts)
    {
      Put8(s, 0x98);
      Put16(s, count);
      s.resize(s.size() + count * vertex_size);
    }
    s.resize(MODEL_SIZE);
    std::memcpy(ram + MODELS, s.data(), MODEL_SIZE);
  };
  const auto draw_frame = [&] {
    const Step step{.commands = commands};
    Result results[2];
    for (const bool with_old_reader : {true, false})
    {
      Reset();
      u32 cycles = 0;
      u8* const data = commands.data();
      if (with_old_reader)
        OpcodeDecoder::RunFifo(DataReader(data, data + commands.size()), &cycles);
      else
        DirectDraw::RunCommands(data, commands.size(), &cycles);
      results[with_old_reader] = Finish(cycles);
    }
    MemoryChanges::OnFrame();
    return results[0] == results[1];
  };

  MemoryChanges::Reset();
  OpcodeDecoder::g_record_fifo_data = true;
  u32 failed = 0;
  std::initializer_list<u32> models[] = {{8, 9, 10}, {8, 7, 10}, {8, 9, 10},
                                         {8, 9, 4},  {30},       {3, 30}};
  u32 num_changes = 0;
  for (const auto& model : models)
  {
    write_model(model);
    const bool should_be_noticed = num_changes == 0 || num_changes > 3;
    u32 wrong = 0;
    while (!draw_frame() && wrong < 100)
      ++wrong;
    // One of 64 is checked on average, and one of 96 at the least (MemoryChanges::SpotCheck).
    failed += should_be_noticed ? wrong != 0 : wrong == 0 || wrong > 96;
    for (int i = 0; i < 5; ++i)
      failed += !draw_frame();
    failed += MemoryChanges::IsReliable() != (num_changes < 3);
    printf("change %u: right after %u frames, %s, %u checks failed\n", num_changes, wrong,
           MemoryChanges::IsReliable() ? "still relied on" : "no longer relied on", failed);
    ++num_changes;
  }
  OpcodeDecoder::g_record_fifo_data = false;
  printf("%u checks failed\n", failed);
  return failed != 0;
}

// ---- Cost ----

// About what a frame of Sonic Adventure 2 Battle has: 1,773 draws of 7.6 vertices, with new state
// for every eleventh.
static Stream MakeFrame()
{
  Stream s;
  const auto set_format = [&s](bool lit) {
    TVtxDesc desc{};
    desc.low.Position = VertexComponentFormat::Direct;
    desc.low.Normal = lit ? VertexComponentFormat::Direct : VertexComponentFormat::NotPresent;
    desc.low.Color0 = lit ? VertexComponentFormat::NotPresent : VertexComponentFormat::Direct;
    desc.high.Tex0Coord = VertexComponentFormat::Direct;
    PutCP(s, 0x50, desc.low.Hex);
    PutCP(s, 0x60, desc.high.Hex);
  };
  VAT vat{};
  vat.g0.PosElements = CoordComponentCount::XYZ;
  vat.g0.PosFormat = ComponentFormat::Float;
  vat.g0.NormalFormat = ComponentFormat::Float;
  vat.g0.Color0Elements = ColorComponentCount::RGBA;
  vat.g0.Color0Comp = ColorFormat::RGBA8888;
  vat.g0.Tex0CoordElements = TexComponentCount::ST;
  vat.g0.Tex0CoordFormat = ComponentFormat::Short;
  vat.g0.Tex0Frac = 8;
  vat.g0.ByteDequant = true;
  PutCP(s, 0x70, vat.g0.Hex);
  PutCP(s, 0x80, vat.g1.Hex);
  PutCP(s, 0x90, vat.g2.Hex);
  bool lit = false;
  set_format(lit);
  for (int i = 0; i < 1773; ++i)
  {
    if (i % 11 == 0)
    {
      static const u8 REGISTERS[] = {0x00, 0x28, 0x29, 0x2A, 0x2B, 0x30, 0x31, 0x40,
                                     0x41, 0x43, 0x80, 0x84, 0x88, 0x8C, 0x90, 0x94,
                                     0xC0, 0xC1, 0xC2, 0xC3, 0xF6, 0xF7, 0xF8, 0xF9,
                                     0xE0, 0xE1, 0xE2, 0xE3, 0xF3, 0x25, 0x26};
      for (const u8 address : REGISTERS)
        PutBP(s, address, Chance(75) ? address * 0x111 : R(0x1000));
      Put8(s, 0x10);
      Put32(s, 0xB0000);
      for (int k = 0; k < 12; ++k)
        Put32(s, g_rng());
      if (Chance(40))
      {
        lit = !lit;
        set_format(lit);
      }
      for (const u32 address :
           {0x1009u, 0x100Au, 0x100Cu, 0x100Eu, 0x1010u, 0x103Fu, 0x1040u, 0x1050u})
      {
        Put8(s, 0x10);
        Put32(s, address);
        Put32(s, Chance(80) ? address : R(16));
      }
    }
    const u32 count = 4 + R(8);
    Put8(s, 0x98);
    Put16(s, count);
    for (u32 k = 0; k < count * (lit ? 28 : 20); ++k)
      Put8(s, g_rng());
  }
  s.resize((s.size() + 31) & ~31u);
  return s;
}

static int Bench(const std::string& which, u32 frames)
{
  g_rng.seed(5);
  Stream s = MakeFrame();
  // The FIFO is a ring in RAM.
  constexpr u32 FIFO = 0x800000, FIFO_BYTES = 0x80000, PIECE = 4096;
  u8* const ram = s_system.m_memory.m_ram;
  Reset();
  g_record_draws = false;
  auto& fifo = s_system.GetFifo();
  u32 cycles = 0, position = 0;
  const auto start = std::chrono::steady_clock::now();
  for (u32 frame = 0; frame < frames; ++frame)
  {
    // The first frame in every four is drawn, as with frameskip 3.
    FrameSkip::s_skipping = frame % 3 != 0;
    for (size_t pos = 0; pos < s.size(); pos += PIECE)
    {
      const u32 size = u32(std::min<size_t>(PIECE, s.size() - pos));
      if (position + PIECE > FIFO_BYTES)
        position = 0;
      std::memcpy(ram + FIFO + position, s.data() + pos, size);
      if (which == "place")
      {
        cycles += fifo.RunFifoInPlace(FIFO + position, size);
      }
      else
      {
        fifo.ReadDataFromFifo(FIFO + position, size);
        OpcodeDecoder::g_record_fifo_data = which == "old";
        u32 c = 0;
        fifo.m_video_buffer_read_ptr = OpcodeDecoder::RunFifo(
            DataReader(fifo.m_video_buffer_read_ptr, fifo.m_video_buffer_write_ptr), &c);
        cycles += c;
      }
      position += size;
    }
  }
  const double time =
      std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
  printf("%s: %zu KB, %u commands a frame, %.1f us a frame, cycles %u (%u)\n", which.c_str(),
         s.size() / 1024, FrameSkip::s_commands.load() / frames, time / frames, cycles, g_sink);
  return 0;
}

int main(int argc, char** argv)
{
  static std::vector<u8> ram(RAM_SIZE + 64);
  s_system.m_memory.m_ram = ram.data();
  static PixelShaderManager pixel_shader_manager;
  static GeometryShaderManager geometry_shader_manager;
  static XFStateManager xf_state_manager;
  static VideoEvents video_events;
  static Fifo::FifoManager fifo(s_system);
  static std::vector<u8> video_buffer(Fifo::FifoManager::FIFO_SIZE + 64);
  fifo.m_video_buffer = video_buffer.data();
  s_system.m_PixelShaderManager = &pixel_shader_manager;
  s_system.m_GeometryShaderManager = &geometry_shader_manager;
  s_system.m_XFStateManager = &xf_state_manager;
  s_system.m_VideoEvents = &video_events;
  s_system.m_Fifo = &fifo;
  using PixelEngine::PixelEngineManager;
  alignas(PixelEngineManager) static u8 pixel_engine[sizeof(PixelEngineManager)];
  s_system.m_PixelEngine = reinterpret_cast<PixelEngineManager*>(pixel_engine);
  using CommandProcessor::CommandProcessorManager;
  alignas(CommandProcessorManager) static u8 command_processor[sizeof(CommandProcessorManager)];
  s_system.m_CommandProcessor = reinterpret_cast<CommandProcessorManager*>(command_processor);
  // AHEAD=1: as if the game had gone on with its next frame. Nothing it does may change a picture.
  s_system.m_PixelEngine->m_early_finish =
      getenv("AHEAD") ? 0x1234 : PixelEngineManager::NO_ADDRESS;
  const std::string mode = argc > 1 ? argv[1] : "";
  if (mode == "check")
    return Check(argc > 2 ? atoi(argv[2]) : 100, argc > 3 ? atoi(argv[3]) : 1);
  if (mode == "lists")
    return CheckLists(argc > 2 ? atoi(argv[2]) : 100, argc > 3 ? atoi(argv[3]) : 1);
  if (mode == "unnoticed")
    return CheckUnnoticedChanges();
  if (mode == "pages")
    return CheckPages(argc > 2 ? atoi(argv[2]) : 100000, argc > 3 ? atoi(argv[3]) : 1);
  if (mode == "bench" && argc > 3)
    return Bench(argv[2], atoi(argv[3]));
  printf("usage: commands check|lists|pages CASES [SEED] | unnoticed | "
         "bench old|new|place FRAMES\n");
  return 2;
}
