// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What the 3DS build's vertex converter costs for draws like those of Super Mario Galaxy 2's file
// select. Runs single functions of the program, instruction by instruction.
//
//   env $(./vertex-offsets.sh) vertex-cost [ELF] [ROWS]
//   env COPY=1 $(./vertex-offsets.sh) vertex-cost [ELF]     the same for many draws in one call
#define private public
#include "elf/arm.h"
#undef private
#include <map>
#include <random>
#include "VideoBackends/Software/CTRVertex.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/CPMemory.h"
#include "VideoCommon/XFMemory.h"
#include "elf/guest.h"
#include "timing.h"

using namespace SW::CTRGPU;
struct TestLight
{
  int index;
  u32 color;
  float cosatt[3], distatt[3], pos[3], dir[3];
};
struct Case
{
  const char* name;
  u32 low, high, g0, g1, g2;
  u32 color0, alpha0;
  std::vector<u32> texgens;
  u32 amb, mat;
  std::vector<TestLight> lights;
  int draws, vertices;
};
static const std::vector<Case> CASES = {
    {"#1-3 lit alpha",
     0x7e00,
     3,
     0x58f76c97,
     0xc8241209,
     0x4824120,
     0x701,
     0x713,
     {0x5280},
     0x646464c3,
     0xcbcbcbff,
     {{2, 0x00000080, {1, 0, 0}, {1, 0, 0}, {0, 0, 0}, {0, 0, -9.7e4f}}},
     1256,
     7354},
    {"#5-7 Mario",
     0x7e00,
     3,
     0x5cf76c87,
     0xc8241209,
     0x4824120,
     0x70f,
     0x692,
     {0x5280},
     0x3c3c3c8c,
     0xffffffff,
     {{0, 0xb4a0a000, {1, 0, 0}, {1, 0, 0}, {6.51e4f, 1e5f, 7.64e4f}, {.777f, -.628f, 0}},
      {1, 0x28323c00, {1, 0, 0}, {1, 0, 0}, {-1e5f, -1e5f, 4.67e4f}, {.777f, -.628f, 0}},
      {2, 0x0000008c, {1, 0, 0}, {1, 0, 0}, {0, 0, 0}, {-1e5f, 4.67e4f, 0}}},
     427,
     2852},
    {"#8 two textures",
     0x7e00,
     0xf,
     0x54f76c09,
     0xc82412a7,
     0x4824120,
     0x701,
     0x701,
     {0x5006, 0x5280},
     0x646464c3,
     0xccccccff,
     {},
     230,
     1400},
    {"#9 two textures",
     0x7e00,
     3,
     0x54f76c09,
     0xc82412a7,
     0x4824120,
     0x701,
     0x701,
     {0x5280, 0x5006},
     0x646464c3,
     0xccccccff,
     {},
     161,
     1062},
};

int main(int argc, char** argv)
{
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  auto* guest = new Guest;
  Guest& g = *guest;
  g.MakeSdCard("vertex-cost");
  g.Load(argc > 1 ? argv[1] : DEFAULT_ELF);
  const size_t rows = argc > 2 ? std::atoi(argv[2]) : 25;
  g.SetUpMainThread();
  Arm& cpu = g.cpu;
  cpu.limit = 2'000'000'000;
  cpu.Hook(g.Find("Common::Log::LogManager::LogWithFullPath("), [&](Arm&) {});
  const bool copy = std::getenv("COPY") && std::atoi(std::getenv("COPY"));
  if (copy)
  {
    cpu.Hook(g.Find("Common::CTR::MakeExecutable("), [&](Arm& a) { a.r[0] = 1; });
    cpu.Hook(g.Find("Common::CTR::FlushCode("), [&](Arm&) {});
  }
  const auto call = [&](u32 f, std::initializer_list<u32> args = {}) {
    const u32 r = cpu.Call(f, args);
    if (cpu.failed)
    {
      std::printf("FAILED\n");
      std::exit(1);
    }
    return r;
  };
  call(g.Symbol("__libc_init_array"));

  const std::string C = "SW::CTRGPU::VertexConverter::";
  const u32 f_ctor = g.Find(C + "VertexConverter()"), f_format = g.Find(C + "SetFormat("),
            f_update = g.Find(C + "Update("), f_convert = g.Find(C + "Convert("),
            f_copy = copy ? g.Find(C + "CopyDraws(") : 0;
  const u32 a_xf = g.Symbol("xfmem"), a_bp = g.Symbol("bpmem"), a_cp = g.Symbol("g_main_cp_state"),
            a_bases = g.Symbol("_ZN19VertexLoaderManager17cached_arraybasesE");
  std::vector<std::pair<u32, std::string>> names;
  for (const auto& [a, n] : g.table)
    names.emplace_back(a, n);
  std::sort(names.begin(), names.end());
  std::mt19937 rng(5);
  const auto R = [&](int n) { return int(rng() % n); };
  const auto F = [&](float a, float b) {
    return a + (b - a) * float(rng() & 0xFFFFFF) / 16777215.0f;
  };
  const auto put16 = [&](u32 a, u16 v) { cpu.Write<u16>(a, u16(v << 8 | v >> 8)); };

  double all_cycles = 0, all_insns = 0;
  for (const Case& c : CASES)
  {
    // vertex-offsets.sh prints these.
    const char* const size = std::getenv("SIZE");
    const u32 object_size = size ? std::atoi(size) + 64 : 0x4800;
    const u32 object = g.Allocate(object_size, 32);
    std::memset(cpu.mem + object, 0, object_size);
    call(f_ctor, {object});
    if (const char* const shade = std::getenv("SHADE"))
      cpu.mem[object + std::atoi(shade)] = 1;
    if (copy)
      cpu.Write<u32>(object + std::atoi(std::getenv("MEMEND")), 0x3FFFFFF0);
    // Transform state
    static XFMemory xf;
    std::memset(&xf, 0, sizeof xf);
    for (int m = 0; m < 21; ++m)
    {
      float* p = &xf.posMatrices[m * 12];
      for (int r = 0; r < 3; ++r)
      {
        for (int k = 0; k < 3; ++k)
          p[r * 4 + k] = (r == k ? 0.8f : 0.0f) + F(-.4f, .4f);
        p[r * 4 + 3] = r == 2 ? F(-900, -500) : F(-200, 200);
      }
      if (m < 10)
        for (int r = 0; r < 3; ++r)
          for (int k = 0; k < 3; ++k)
            xf.normalMatrices[m * 9 + r * 3 + k] = p[r * 4 + k];
    }
    xf.MatrixIndexA.Hex = 0;
    xf.MatrixIndexA.Tex0MtxIdx = 30;
    xf.MatrixIndexA.Tex1MtxIdx = 33;
    xf.numChan.numColorChans = 1;
    xf.ambColor[0] = c.amb;
    xf.matColor[0] = c.mat;
    xf.color[0].hex = c.color0;
    xf.alpha[0].hex = c.alpha0;
    for (const TestLight& l : c.lights)
    {
      Light& out = xf.lights[l.index];
      const u32 v = l.color;
      out.color[0] = v;
      out.color[1] = v >> 8;
      out.color[2] = v >> 16;
      out.color[3] = v >> 24;
      std::memcpy(out.cosatt, l.cosatt, 12);
      std::memcpy(out.distatt, l.distatt, 12);
      std::memcpy(out.dpos, l.pos, 12);
      std::memcpy(out.ddir, l.dir, 12);
    }
    xf.viewport.wd = 320;
    xf.viewport.ht = -228;
    xf.viewport.zRange = 16777215;
    xf.viewport.xOrig = 342 + 320;
    xf.viewport.yOrig = 342 + 228;
    xf.viewport.farZ = 16777215;
    xf.projection.type = ProjectionType::Perspective;
    xf.projection.rawProjection = {1.6f, 0, 2.2f, 0, -0.01f, -10.0f};
    xf.numTexGen.numTexGens = c.texgens.size();
    for (size_t i = 0; i < c.texgens.size(); ++i)
    {
      xf.texMtxInfo[i].hex = c.texgens[i];
      xf.postMtxInfo[i].hex = 61;
    }
    xf.dualTexTrans.enabled = true;
    for (int r = 0; r < 3; ++r)
      xf.postMatrices[61 * 4 + r * 4 + r] = 1.0f;
    std::memcpy(cpu.mem + a_xf, &xf, sizeof xf);
    // Vertex format and arrays
    static CPState cp;
    std::memset(&cp, 0, sizeof cp);
    TVtxDesc desc;
    desc.low.Hex = c.low;
    desc.high.Hex = c.high;
    VAT vat;
    vat.g0.Hex = c.g0;
    vat.g1.Hex = c.g1;
    vat.g2.Hex = c.g2;
    const u32 a_desc = g.Allocate(sizeof desc), a_vat = g.Allocate(sizeof vat);
    std::memcpy(cpu.mem + a_desc, &desc, sizeof desc);
    std::memcpy(cpu.mem + a_vat, &vat, sizeof vat);
    constexpr int ELEMENTS = 6000;
    const int strides[12] = {6, 6, 4, 4, 4, 4};
    for (int a = 0; a < 6; ++a)
    {
      const u32 data = g.Allocate(ELEMENTS * strides[a] + 64, 32);
      for (int i = 0; i < ELEMENTS * strides[a]; i += 2)
        put16(data + i, u16(a == 0 ? R(20000) - 10000 : a == 1 ? R(16384) - 8192 : rng()));
      cpu.Write<u32>(a_bases + a * 4, data);
      cp.array_strides[static_cast<CPArray>(a)] = strides[a];
    }
    std::memcpy(cpu.mem + a_cp, &cp, sizeof cp);
    call(f_format, {object, a_desc, a_vat});
    VertexNeeds needs;
    needs.num_units = int(c.texgens.size());
    for (int u = 0; u < needs.num_units; ++u)
    {
      needs.coord[u] = u;
      needs.scale[u][0] = needs.scale[u][1] = 1.0f / 128;
      needs.repeats[u][0] = needs.repeats[u][1] = true;
    }
    VertexTarget target{342, 342, 2.0f / 512};
    const u32 a_needs = g.Allocate(sizeof needs), a_target = g.Allocate(sizeof target);
    std::memcpy(cpu.mem + a_needs, &needs, sizeof needs);
    std::memcpy(cpu.mem + a_target, &target, sizeof target);
    call(f_update,
         {object, ~0u, a_needs, a_target, u32(OpcodeDecoder::Primitive::GX_DRAW_TRIANGLE_STRIP)});

    // The FIFO's strips
    constexpr int DRAWS = 400;
    const int per_vertex = 6 + 2 * __builtin_popcount(c.high & 0x5555);
    const u32 fifo = g.Allocate(DRAWS * 12 * 17 + 64, 32), out = g.Allocate(DRAWS * 12 * 40, 32),
              indices = g.Allocate(DRAWS * 12 * 3 * 2, 32), counts = g.Allocate(16);
    Timing timing;
    std::map<std::string, std::pair<double, double>> by_function;
    std::map<u32, double> by_line;
    size_t current = 0;
    u32 lo = 1, hi = 0;
    u64 total_vertices = 0;
    cpu.trace = [&](Arm& a, u32 pc) {
      if (pc < lo || pc >= hi)
      {
        const auto it =
            std::upper_bound(names.begin(), names.end(), std::make_pair(pc, std::string("\xff")));
        current = it == names.begin() ? 0 : (it - names.begin()) - 1;
        lo = names[current].first;
        hi = it == names.end() ? ~0u : it->first;
      }
      const u32 insn = a.Read<u32>(pc);
      const u64 before = timing.now;
      timing.Before(pc, insn, (insn >> 28) == 15 || a.Cond(insn >> 28), [&]() -> u32 {
        const int rn = (insn >> 16) & 15;
        const u32 base = rn == 15 ? pc + 8 : a.r[rn];
        const u32 k = (insn >> 25) & 7;
        if (k == 4)
          return (insn & (1 << 23)) ? base : base - 4 * __builtin_popcount(insn & 0xFFFF);
        if (k == 6)
        {
          const u32 imm = (insn & 0xFF) * 4;
          if ((insn & (1 << 24)) && !(insn & (1 << 21)))
            return (insn & (1 << 23)) ? base + imm : base - imm;
          return (insn & (1 << 23)) ? base : base - imm;
        }
        u32 off;
        if (k == 0)
          off = (insn & (1 << 22)) ? ((insn >> 4) & 0xF0) | (insn & 15) : a.r[insn & 15];
        else
          off = k == 2 ? insn & 0xFFF : a.r[insn & 15] << ((insn >> 7) & 31);
        return !(insn & (1 << 24)) ? base : (insn & (1 << 23)) ? base + off : base - off;
      });
      auto& f = by_function[names[current].second];
      f.first += 1;
      f.second += double(timing.now - before);
      by_line[pc] += double(timing.now - before);
    };
    u32 src = fifo, dst = out, idx = indices, first = 0;
    std::vector<std::pair<u32, u32>> strips;
    int at = R(3000);
    for (int d = 0; d < DRAWS; ++d)
    {
      const double mean = double(c.vertices) / c.draws;
      const int n = std::max(3, int(mean) - 2 + R(5));
      if (copy)
      {
        cpu.mem[src] = 0x98;
        put16(src + 1, u16(n));
        src += 3;
      }
      strips.push_back({src, u32(n)});
      if (R(8) == 0)
        at = R(ELEMENTS - 100);
      for (int v = 0; v < n; ++v)
      {
        for (int a = 0; a < per_vertex / 2; ++a)
        {
          put16(src, u16(std::clamp(at + R(16), 0, ELEMENTS - 1)));
          src += 2;
        }
        at = std::min(at + R(3), ELEMENTS - 20);
      }
    }
    u64 insns_warm = 0, now_warm = 0;
    int warm_vertices = 0;
    Timing* t = &timing;
    u64 stall0 = 0, d0 = 0, i0 = 0, b0 = 0;
    const u32 output = g.Allocate(32);
    // Returns false if this format can't be copied by generated code.
    const auto copy_draws = [&](u32 from, u32 to) {
      cpu.Write<u32>(output, dst);
      cpu.Write<u32>(output + 4, idx);
      cpu.Write<u32>(output + 8, 0);
      cpu.Write<u32>(output + 12, 0x10000);
      cpu.Write<u32>(output + 16, idx + 0x100000);
      if (call(f_copy, {object, from, to, output}) != to)
        return false;
      dst = cpu.Read<u32>(output);
      idx = cpu.Read<u32>(output + 4);
      total_vertices += cpu.Read<u32>(output + 8);
      return true;
    };
    if (copy)
    {
      if (!copy_draws(strips[0].first - 3, strips[20].first - 3))
      {
        cpu.trace = nullptr;
        std::printf("%s: the usual code does this\n", c.name);
        continue;
      }
      insns_warm = t->insns;
      now_warm = t->now;
      stall0 = t->stall;
      d0 = t->dcache;
      i0 = t->icache;
      b0 = t->branches;
      by_function.clear();
      by_line.clear();
      for (int d = 20; d < DRAWS; ++d)
        warm_vertices += strips[d].second;
      copy_draws(strips[20].first - 3, src);
    }
    for (int d = 0; d < DRAWS && !copy; ++d)
    {
      if (d == 20)
      {
        insns_warm = t->insns;
        now_warm = t->now;
        stall0 = t->stall;
        d0 = t->dcache;
        i0 = t->icache;
        b0 = t->branches;
        by_function.clear();
        by_line.clear();
      }
      if (d >= 20)
        warm_vertices += strips[d].second;
      call(f_convert, {counts, object, u32(OpcodeDecoder::Primitive::GX_DRAW_TRIANGLE_STRIP),
                       strips[d].second, strips[d].first, dst, idx, first});
      const u32 v = cpu.Read<u32>(counts), i = cpu.Read<u32>(counts + 4);
      first += v;
      idx += i * 2;
      dst += v * 24;
      total_vertices += v;
    }
    cpu.trace = nullptr;
    const double draws = DRAWS - 20, insns = double(t->insns - insns_warm) / draws,
                 cycles = double(t->now - now_warm) / draws;
    std::printf("%-16s %4.1f vertices per draw: %6.0f instructions, %6.0f cycles per draw (stall "
                "%.0f, branches %.0f, dcache %.0f, icache %.0f); %.0f / %.0f per vertex\n",
                c.name, warm_vertices / draws, insns, cycles, (t->stall - stall0) / draws,
                (t->branches - b0) / draws, (t->dcache - d0) / draws, (t->icache - i0) / draws,
                insns * draws / warm_vertices, cycles * draws / warm_vertices);
    std::vector<std::pair<double, std::string>> list;
    for (const auto& [n, f] : by_function)
      list.push_back(
          {f.second / draws, n + " (" + std::to_string(int(f.first / draws)) + " instructions)"});
    std::sort(list.rbegin(), list.rend());
    for (size_t k = 0; k < std::min(rows, list.size()); ++k)
      std::printf("  %7.0f cycles  %s\n", list[k].first, list[k].second.c_str());
    if (std::getenv("LINES"))
    {
      std::vector<std::pair<double, u32>> l;
      for (const auto& [pc, n] : by_line)
        l.push_back({n / draws, pc});
      std::sort(l.rbegin(), l.rend());
      for (size_t k = 0; k < std::min<size_t>(l.size(), std::atoi(std::getenv("LINES"))); ++k)
        std::printf("    %08x %.1f\n", l[k].second, l[k].first);
    }
    all_cycles += cycles * c.draws;
    all_insns += insns * c.draws;
  }
  std::printf("a frame: %.2f M instructions, %.2f M cycles = %.1f ms\n", all_insns / 1e6,
              all_cycles / 1e6, all_cycles / 804e3);
}
