// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What the 3DS build's vertex converter costs for the draws of a real game. Runs single functions
// of the program, instruction by instruction.
//
//   env $(./vertex-offsets.sh) vertex-cost ELF [LOG] [ROWS]
//
// Hold SELECT in a game until it stops, and the log has its materials. The last picture in it is
// taken. Without a log, there are a few of Super Mario Galaxy 2's. ROWS is how many functions are
// listed for each material. CONVERT=1 does all draws one by one, with the slower code for vertices
// that can't just be copied. LINES=n lists the n slowest instructions, ONLY=n does one material.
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

namespace
{
struct MaterialLight
{
  int index;
  u32 color;
  float cosatt[3], distatt[3], position[3], direction[3];
};

struct Material
{
  std::string name;
  u32 draws, vertices;
  u32 desc_low, desc_high;
  u32 vat[3];
  u32 num_channels;
  u32 color[2], alpha[2];
  std::vector<u32> texgens;
  u32 ambient[2], material[2];
  std::vector<MaterialLight> lights;
  std::vector<u8> coords;  // of each texture unit
  ColorSource rgb = ColorSource::Channel0, alpha_source = ColorSource::Channel0;
};

const std::vector<Material> USUAL_MATERIALS = {
    {"#1-3 lit alpha",
     1256,
     7354,
     0x7e00,
     3,
     {0x58f76c97, 0xc8241209, 0x4824120},
     1,
     {0x701, 0x400},
     {0x713, 0x400},
     {0x5280},
     {0x646464c3},
     {0xcbcbcbff},
     {{2, 0x00000080, {1, 0, 0}, {1, 0, 0}, {0, 0, 0}, {0, 0, -9.7e4f}}},
     {0}},
    {"#5-7 Mario",
     427,
     2852,
     0x7e00,
     3,
     {0x5cf76c87, 0xc8241209, 0x4824120},
     1,
     {0x70f, 0x400},
     {0x692, 0x400},
     {0x5280},
     {0x3c3c3c8c},
     {0xffffffff},
     {{0, 0xb4a0a000, {1, 0, 0}, {1, 0, 0}, {6.51e4f, 1e5f, 7.64e4f}, {.777f, -.628f, 0}},
      {1, 0x28323c00, {1, 0, 0}, {1, 0, 0}, {-1e5f, -1e5f, 4.67e4f}, {.777f, -.628f, 0}},
      {2, 0x0000008c, {1, 0, 0}, {1, 0, 0}, {0, 0, 0}, {-1e5f, 4.67e4f, 0}}},
     {0}},
    {"#8 two textures",
     230,
     1400,
     0x7e00,
     0xf,
     {0x54f76c09, 0xc82412a7, 0x4824120},
     1,
     {0x701, 0x400},
     {0x701, 0x400},
     {0x5006, 0x5280},
     {0x646464c3},
     {0xccccccff},
     {},
     {0, 1}},
    {"#9 two textures",
     161,
     1062,
     0x7e00,
     3,
     {0x54f76c09, 0xc82412a7, 0x4824120},
     1,
     {0x701, 0x400},
     {0x701, 0x400},
     {0x5280, 0x5006},
     {0x646464c3},
     {0xccccccff},
     {},
     {0, 1}},
};

// Reads what comes after a name in a line of the log. The last value stays if there's nothing.
class LineReader
{
public:
  explicit LineReader(const std::string& line) : m_line(line) {}

  // False if the name isn't there (from where it is now).
  bool GoTo(const char* name)
  {
    const size_t position = m_line.find(name, m_position);
    if (position == std::string::npos)
      return false;
    m_position = position + std::strlen(name);
    return true;
  }
  void GoToStart() { m_position = 0; }

  bool IsNumber() const { return std::isxdigit(static_cast<u8>(m_line[m_position])) != 0; }
  // Skips the character after the number, too.
  u32 Read(int base = 16)
  {
    char* end;
    const char* const text = m_line.c_str() + m_position;
    const u32 value = std::strtoul(text, &end, base);
    m_position += std::min<size_t>(end - text + 1, m_line.size() - m_position);
    return value;
  }
  void ReadVector(float (&vector)[3])
  {
    char* end = m_line.data() + m_position;
    end += std::strspn(end, " (");
    for (float& value : vector)
      value = std::strtof(end, &end);
    m_position = end + 1 - m_line.data();
  }

private:
  std::string m_line;
  size_t m_position = 0;
};

// The materials of the last picture in a log. See CTRGPUReport.cpp for the lines.
std::vector<Material> ReadMaterials(const char* path)
{
  std::vector<Material> materials;
  std::ifstream file(path);
  std::string line;
  while (std::getline(file, line))
  {
    LineReader reader(line);
    if (!reader.GoTo("Picture: "))
      continue;
    if (line.find("out of sight") != std::string::npos)
      materials.clear();
    if (!reader.GoTo("#"))
      continue;
    Material m{};
    m.name = "#" + std::to_string(reader.Read(10));
    m.draws = reader.Read(10);
    if (!reader.GoTo("draws, "))
      continue;
    m.vertices = reader.Read(10);
    if (!reader.GoTo("vtx "))
      continue;
    m.desc_low = reader.Read();
    m.desc_high = reader.Read();
    for (u32& group : m.vat)
      group = reader.Read();
    reader.GoTo("chan ");
    m.num_channels = reader.Read();
    for (int i = 0; i < 2; ++i)
    {
      m.color[i] = reader.Read();
      m.alpha[i] = reader.Read();
    }
    if (reader.GoTo("texgen "))
    {
      while (reader.IsNumber())
        m.texgens.push_back(reader.Read());
    }
    if (reader.GoTo("colours "))
    {
      m.rgb = static_cast<ColorSource>(reader.Read());
      m.alpha_source = static_cast<ColorSource>(reader.Read());
    }
    reader.GoTo("amb ");
    m.ambient[0] = reader.Read();
    m.ambient[1] = reader.Read();
    reader.GoTo("mat ");
    m.material[0] = reader.Read();
    m.material[1] = reader.Read();
    while (reader.GoTo("; light "))
    {
      MaterialLight& light = m.lights.emplace_back();
      light.index = reader.Read(10);
      light.color = reader.Read();
      reader.ReadVector(light.cosatt);
      reader.ReadVector(light.distatt);
      reader.ReadVector(light.position);
      reader.ReadVector(light.direction);
    }
    while (reader.GoTo("; tex "))
    {
      reader.GoTo("coord ");
      m.coords.push_back(static_cast<u8>(reader.Read(10)));
    }
    materials.push_back(m);
  }
  return materials;
}

u32 GetSize(ComponentFormat format)
{
  return format <= ComponentFormat::Byte ? 1 : format <= ComponentFormat::Short ? 2 : 4;
}
u32 GetSize(ColorFormat format)
{
  constexpr u32 SIZES[] = {2, 3, 4, 2, 3, 4, 4, 4};
  return SIZES[static_cast<u32>(format)];
}

// An attribute of a vertex, as the game has it.
struct Attribute
{
  VertexComponentFormat mode;
  u32 size;  // of all components
  bool is_float;
  float range;  // of floats
  s32 short_range;
  CPArray array;
};

std::vector<Attribute> GetAttributes(const TVtxDesc& desc, const VAT& vat)
{
  std::vector<Attribute> attributes;
  const auto add = [&](VertexComponentFormat mode, u32 size, ComponentFormat format, float range,
                       s32 short_range, CPArray array) {
    if (mode != VertexComponentFormat::NotPresent)
    {
      attributes.push_back(
          {mode, size, format >= ComponentFormat::Float, range, short_range, array});
    }
  };
  const ComponentFormat position = vat.g0.PosFormat;
  add(desc.low.Position, (2 + u32(vat.g0.PosElements.Value())) * GetSize(position), position,
      300.0f, 10000, CPArray::Position);
  const ComponentFormat normal = vat.g0.NormalFormat;
  const bool has_tangents = vat.g0.NormalElements != NormalComponentCount::N;
  add(desc.low.Normal, (has_tangents ? 9 : 3) * GetSize(normal), normal, 0.6f, 8192,
      CPArray::Normal);
  for (u32 i = 0; i < 2; ++i)
  {
    add(desc.low.Color[i], GetSize(vat.GetColorFormat(i)), ComponentFormat::UByte, 0, 0x7FFF,
        static_cast<CPArray>(u32(CPArray::Color0) + i));
  }
  for (u32 i = 0; i < 8; ++i)
  {
    const ComponentFormat format = vat.GetTexFormat(i);
    add(desc.high.TexCoord[i], (1 + u32(vat.GetTexElements(i))) * GetSize(format), format, 2.0f,
        1000, static_cast<CPArray>(u32(CPArray::TexCoord0) + i));
  }
  return attributes;
}

int GetSetting(const char* name, int usual)
{
  const char* const text = std::getenv(name);
  return text ? std::atoi(text) : usual;
}
}  // namespace

int main(int argc, char** argv)
{
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  auto* guest = new Guest;
  Guest& g = *guest;
  g.MakeSdCard("vertex-cost");
  g.Load(argc > 1 ? argv[1] : DEFAULT_ELF);
  const std::vector<Material> materials =
      argc > 2 && std::strlen(argv[2]) != 0 ? ReadMaterials(argv[2]) : USUAL_MATERIALS;
  const size_t rows = argc > 3 ? std::atoi(argv[3]) : 0;
  const bool only_convert = GetSetting("CONVERT", 0) != 0;
  const int only = GetSetting("ONLY", -1);
  g.SetUpMainThread();
  Arm& cpu = g.cpu;
  cpu.limit = 20'000'000'000;
  cpu.Hook(g.Find("Common::Log::LogManager::LogWithFullPath("), [&](Arm&) {});
  cpu.Hook(g.Find("Common::CTR::MakeExecutable("), [&](Arm& a) { a.r[0] = 1; });
  cpu.Hook(g.Find("Common::CTR::FlushCode("), [&](Arm&) {});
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
            f_copy = g.Find(C + "CopyDraws(");
  const u32 a_xf = g.Symbol("xfmem"), a_cp = g.Symbol("g_main_cp_state"),
            a_bases = g.Symbol("_ZN19VertexLoaderManager17cached_arraybasesE");
  // vertex-offsets.sh prints these.
  const u32 object_size = GetSetting("SIZE", 0), shade = GetSetting("SHADE", 0),
            memory_end = GetSetting("MEMEND", 0);
  if (object_size == 0)
  {
    std::printf("Run it like this: env $(./vertex-offsets.sh) vertex-cost\n");
    return 1;
  }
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
  const auto put_element = [&](u32 address, const Attribute& attribute) {
    if (attribute.is_float)
    {
      for (u32 i = 0; i < attribute.size; i += 4)
      {
        const u32 bits = std::bit_cast<u32>(F(-attribute.range, attribute.range));
        cpu.Write<u32>(address + i, __builtin_bswap32(bits));
      }
      return;
    }
    if (attribute.size % 2 != 0)
    {
      for (u32 i = 0; i < attribute.size; ++i)
        cpu.mem[address + i] = u8(R(128));
      return;
    }
    for (u32 i = 0; i < attribute.size; i += 2)
      put16(address + i, u16(R(2 * attribute.short_range) - attribute.short_range));
  };

  double all_cycles = 0, all_insns = 0, slow_cycles = 0;
  u32 all_draws = 0, all_vertices = 0;
  for (const Material& c : materials)
  {
    if (only >= 0 && c.name != "#" + std::to_string(only))
      continue;
    const u32 object = g.Allocate(object_size + 64, 32);
    std::memset(cpu.mem + object, 0, object_size + 64);
    call(f_ctor, {object});
    // The shaders for lights and for models that bend.
    cpu.mem[object + shade] = 1;
    cpu.mem[object + shade + 1] = 1;
    cpu.Write<u32>(object + memory_end, 0x3FFFFFF0);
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
    xf.MatrixIndexA.Tex2MtxIdx = 36;
    xf.MatrixIndexA.Tex3MtxIdx = 39;
    xf.MatrixIndexB.Tex4MtxIdx = 42;
    xf.MatrixIndexB.Tex5MtxIdx = 45;
    xf.MatrixIndexB.Tex6MtxIdx = 48;
    xf.MatrixIndexB.Tex7MtxIdx = 51;
    xf.numChan.numColorChans = c.num_channels;
    for (int i = 0; i < 2; ++i)
    {
      xf.ambColor[i] = c.ambient[i];
      xf.matColor[i] = c.material[i];
      xf.color[i].hex = c.color[i];
      xf.alpha[i].hex = c.alpha[i];
    }
    for (const MaterialLight& l : c.lights)
    {
      Light& out = xf.lights[l.index];
      const u32 v = l.color;
      out.color[0] = v;
      out.color[1] = v >> 8;
      out.color[2] = v >> 16;
      out.color[3] = v >> 24;
      std::memcpy(out.cosatt, l.cosatt, 12);
      std::memcpy(out.distatt, l.distatt, 12);
      std::memcpy(out.dpos, l.position, 12);
      std::memcpy(out.ddir, l.direction, 12);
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
    desc.low.Hex = c.desc_low;
    desc.high.Hex = c.desc_high;
    VAT vat;
    vat.g0.Hex = c.vat[0];
    vat.g1.Hex = c.vat[1];
    vat.g2.Hex = c.vat[2];
    const u32 a_desc = g.Allocate(sizeof desc), a_vat = g.Allocate(sizeof vat);
    std::memcpy(cpu.mem + a_desc, &desc, sizeof desc);
    std::memcpy(cpu.mem + a_vat, &vat, sizeof vat);
    const std::vector<Attribute> attributes = GetAttributes(desc, vat);
    const int num_matrix_indices = std::popcount(c.desc_low & 0x1FF);
    u32 src_stride = num_matrix_indices;
    int elements = 6000;
    for (const Attribute& attribute : attributes)
    {
      if (attribute.mode == VertexComponentFormat::Index8)
        elements = 255;
      src_stride += attribute.mode == VertexComponentFormat::Direct ? attribute.size :
                    attribute.mode == VertexComponentFormat::Index8 ? 1 :
                                                                      2;
    }
    for (const Attribute& attribute : attributes)
    {
      if (attribute.mode == VertexComponentFormat::Direct)
        continue;
      const u32 data = g.Allocate(elements * attribute.size + 64, 32);
      for (int i = 0; i < elements; ++i)
        put_element(data + i * attribute.size, attribute);
      cpu.Write<u32>(a_bases + u32(attribute.array) * 4, data);
      cp.array_strides[attribute.array] = attribute.size;
    }
    std::memcpy(cpu.mem + a_cp, &cp, sizeof cp);
    call(f_format, {object, a_desc, a_vat});
    VertexNeeds needs;
    needs.num_units = std::min<int>(NUM_UNITS, c.coords.size());
    for (int u = 0; u < needs.num_units; ++u)
    {
      needs.coord[u] = c.coords[u];
      needs.scale[u][0] = needs.scale[u][1] = 1.0f / 128;
      needs.repeats[u][0] = needs.repeats[u][1] = true;
    }
    needs.rgb = c.rgb;
    needs.alpha = c.alpha_source;
    VertexTarget target{342, 342, 2.0f / 512};
    const u32 a_needs = g.Allocate(sizeof needs), a_target = g.Allocate(sizeof target);
    std::memcpy(cpu.mem + a_needs, &needs, sizeof needs);
    std::memcpy(cpu.mem + a_target, &target, sizeof target);
    // Everything is dirty, and all rows of the matrices are.
    call(f_update, {object, ~0u, ~0u, ~0u, a_needs, a_target,
                    u32(OpcodeDecoder::Primitive::GX_DRAW_TRIANGLE_STRIP)});

    // The game's strips. The first of them only warm up the caches.
    constexpr int FIRST_DRAWS = 20;
    const double mean = double(c.vertices) / c.draws;
    const int num_draws = FIRST_DRAWS + std::clamp(int(3000 / mean), 4, 380);
    const u32 max_vertices = num_draws * (u32(mean) + 5);
    const u32 fifo = g.Allocate(max_vertices * src_stride + num_draws * 3 + 64, 32),
              out = g.Allocate(max_vertices * MAX_VERTEX_STRIDE + 64, 32),
              indices = g.Allocate(max_vertices * 3 * 2 + 64, 32), counts = g.Allocate(16);
    Timing timing;
    std::map<std::string, std::pair<double, double>> by_function;
    std::map<u32, double> by_line;
    size_t current = 0;
    u32 lo = 1, hi = 0;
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
      if (rows == 0 && !std::getenv("LINES"))
        return;
      auto& f = by_function[names[current].second];
      f.first += 1;
      f.second += double(timing.now - before);
      by_line[pc] += double(timing.now - before);
    };
    u32 src = fifo, dst = out, idx = indices, first = 0;
    std::vector<std::pair<u32, u32>> strips;
    int at = R(elements / 2);
    for (int d = 0; d < num_draws; ++d)
    {
      const u32 n = std::max(3, int(mean) - 2 + R(5));
      cpu.mem[src] = 0x98;
      put16(src + 1, u16(n));
      src += 3;
      strips.push_back({src, n});
      if (R(8) == 0)
        at = R(elements - 100);
      for (u32 v = 0; v < n; ++v)
      {
        for (int i = 0; i < num_matrix_indices; ++i)
          cpu.mem[src++] = u8(R(10) * 3);
        for (const Attribute& attribute : attributes)
        {
          const int index = std::clamp(at + R(16), 0, elements - 1);
          if (attribute.mode == VertexComponentFormat::Direct)
          {
            put_element(src, attribute);
            src += attribute.size;
          }
          else if (attribute.mode == VertexComponentFormat::Index8)
          {
            cpu.mem[src++] = u8(index);
          }
          else
          {
            put16(src, u16(index));
            src += 2;
          }
        }
        at = std::min(at + R(3), elements - 20);
      }
    }
    const u32 output = g.Allocate(32);
    // Returns false if this format can't be copied by generated code.
    const auto copy_draws = [&](u32 from, u32 to) {
      cpu.Write<u32>(output, dst);
      cpu.Write<u32>(output + 4, idx);
      cpu.Write<u32>(output + 8, first);
      cpu.Write<u32>(output + 12, 0x10000);
      cpu.Write<u32>(output + 16, idx + 0x100000);
      if (call(f_copy, {object, from, to, output}) != to)
        return false;
      dst = cpu.Read<u32>(output);
      idx = cpu.Read<u32>(output + 4);
      first = cpu.Read<u32>(output + 8);
      return true;
    };
    const auto convert_draws = [&](int from, int to) {
      for (int d = from; d < to; ++d)
      {
        call(f_convert, {counts, object, u32(OpcodeDecoder::Primitive::GX_DRAW_TRIANGLE_STRIP),
                         strips[d].second, strips[d].first, dst, idx, first});
        const u32 v = cpu.Read<u32>(counts), i = cpu.Read<u32>(counts + 4);
        first += v;
        idx += i * 2;
        dst += v * MAX_VERTEX_STRIDE;
      }
    };
    const u32 first_command = strips[FIRST_DRAWS].first - 3;
    const bool copy = !only_convert && copy_draws(fifo, first_command);
    if (!copy)
      convert_draws(0, FIRST_DRAWS);
    const Timing warm = timing;
    by_function.clear();
    by_line.clear();
    const u32 first_vertex = first;
    if (copy)
      copy_draws(first_command, src);
    else
      convert_draws(FIRST_DRAWS, num_draws);
    cpu.trace = nullptr;

    const double draws = num_draws - FIRST_DRAWS, vertices = first - first_vertex;
    const double insns = double(timing.insns - warm.insns) / draws,
                 cycles = double(timing.now - warm.now) / draws;
    const double million_cycles = cycles * c.draws / 1e6;
    std::printf("%-16s %5u draws, %5.1f vertices each, %s: %6.0f instructions, %6.0f cycles per "
                "draw (stalls %.0f, branches %.0f, dcache %.0f, icache %.0f), %4.0f / %4.0f per "
                "vertex, %5.2f ms\n",
                c.name.c_str(), c.draws, vertices / draws, copy ? "copied   " : "converted", insns,
                cycles, (timing.stall - warm.stall) / draws,
                (timing.branches - warm.branches) / draws, (timing.dcache - warm.dcache) / draws,
                (timing.icache - warm.icache) / draws, insns * draws / vertices,
                cycles * draws / vertices, million_cycles / 0.804);
    std::vector<std::pair<double, std::string>> list;
    for (const auto& [n, f] : by_function)
      list.push_back(
          {f.second / draws, n + " (" + std::to_string(int(f.first / draws)) + " instructions)"});
    std::sort(list.rbegin(), list.rend());
    for (size_t k = 0; k < std::min(rows, list.size()); ++k)
      std::printf("  %7.0f cycles  %s\n", list[k].first, list[k].second.c_str());
    if (const int lines = GetSetting("LINES", 0))
    {
      std::vector<std::pair<double, u32>> l;
      for (const auto& [pc, n] : by_line)
        l.push_back({n / draws, pc});
      std::sort(l.rbegin(), l.rend());
      for (size_t k = 0; k < std::min<size_t>(l.size(), lines); ++k)
        std::printf("    %08x %.1f\n", l[k].second, l[k].first);
    }
    all_cycles += million_cycles;
    all_insns += insns * c.draws / 1e6;
    if (!copy)
      slow_cycles += million_cycles;
    all_draws += c.draws;
    all_vertices += c.vertices;
  }
  std::printf("a picture: %u draws, %u vertices, %.2f M instructions, %.2f M cycles = %.1f ms, "
              "%.1f of them for draws that can't be copied\n",
              all_draws, all_vertices, all_insns, all_cycles, all_cycles / 0.804,
              slow_cycles / 0.804);
}
