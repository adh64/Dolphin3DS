// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Runs PICA200 vertex shaders on the PC, for the tests of Dolphin3DS' GPU renderer. Numbers are
// rounded to what the 3DS keeps (16 bits of mantissa) after each instruction.
#pragma once
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace pica
{
struct Shader
{
  const uint32_t* code = nullptr;     // at most 512 instructions
  const uint32_t* opdescs = nullptr;  // at most 128
  float (*uniforms)[4] = nullptr;     // 96
  uint32_t ints[4] = {};              // x | y << 8 | z << 16
  uint32_t bools = 0;
  uint32_t entry = 0;
  uint64_t executed = 0;
  bool exact = false;  // keep all bits of the PC's floats
  void (*error)(const char* text) = nullptr;

  void Error(const char* text) const
  {
    if (error)
      error(text);
    else
      printf("shader: %s\n", text);
  }

  float Round(float v) const
  {
    if (exact)
      return v;
    uint32_t bits;
    memcpy(&bits, &v, 4);
    const int exponent = int((bits >> 23) & 0xFF) - 127;
    if (exponent == 128)
      return v;  // infinity or NaN
    if (exponent >= 64)
      bits = (bits & 0x80000000) | 0x7F800000;
    else if (exponent <= -63)
      bits &= 0x80000000;
    else
      bits = (bits + 0x40) & ~0x7Fu;  // 16 of the 23 bits
    memcpy(&v, &bits, 4);
    return v;
  }
  // Anything times 0 is 0.
  float Mul(float a, float b) const { return a == 0 || b == 0 ? 0.0f : Round(a * b); }

  void Run(const float (*in)[4], float (*out)[4])
  {
    float temp[16][4];
    for (auto& t : temp)
      for (float& v : t)
        v = NAN;  // whoever reads what hasn't been written gets caught
    struct Block
    {
      uint32_t end, next, loops, start;
      bool loop;
    } stack[16];
    int depth = 0;
    int address[4] = {0, 0, 0, 0};  // [3]: aL
    int loop_step = 0;
    bool cmp[2] = {};
    uint32_t pc = entry;
    for (int steps = 0; steps < 4096; ++steps)
    {
      // Ends of blocks. (The last one can be the end of the one around it, too: picasso adds a
      // NOP.)
      if (depth && pc == stack[depth - 1].end)
      {
        Block& b = stack[depth - 1];
        if (b.loop && b.loops != 0)
        {
          --b.loops;
          address[3] += loop_step;
          pc = b.start;
        }
        else
        {
          pc = b.next;
          --depth;
          if (depth && pc == stack[depth - 1].end)
            Error("two blocks end at the same place");
        }
      }
      if (pc >= 512)
      {
        Error("the shader runs out of its code");
        return;
      }
      const uint32_t op = code[pc++];
      const uint32_t opcode = op >> 26;
      ++executed;
      const uint32_t dest = (op >> 10) & 0xFFF, num = op & 0xFF;
      if (opcode == 0x22)
      {
        if (depth)
          Error("end inside of a block");
        return;
      }
      if (opcode == 0x21)
        continue;
      if (opcode == 0x27 || opcode == 0x28)  // IFU, IFC
      {
        bool condition;
        if (opcode == 0x27)
        {
          condition = bools >> ((op >> 22) & 0xF) & 1;
        }
        else
        {
          const bool x = cmp[0] == ((op >> 25) & 1), y = cmp[1] == ((op >> 24) & 1);
          const int mode = (op >> 22) & 3;
          condition = mode == 0 ? x || y : mode == 1 ? x && y : mode == 2 ? x : y;
        }
        if (condition)
        {
          stack[depth++] = {dest, dest + num, 0, 0, false};
        }
        else
        {
          pc = dest;
          if (num)
            stack[depth++] = {dest + num, dest + num, 0, 0, false};
          else if (depth && pc == stack[depth - 1].end)
            Error("two blocks end at the same place");
        }
        if (depth > 8)
          Error("too many blocks");
        continue;
      }
      if (opcode == 0x29)  // LOOP
      {
        const uint32_t i = ints[(op >> 22) & 0xF];
        address[3] = (i >> 8) & 0xFF;
        loop_step = (i >> 16) & 0xFF;
        stack[depth++] = {dest + 1, dest + 1, i & 0xFF, pc, true};
        if (depth > 4)
          Error("too many blocks");
        continue;
      }

      const bool mad = opcode >= 0x30;
      const bool inverted = mad ? opcode < 0x38 : opcode >= 0x18 && opcode <= 0x1B;
      const bool compare = opcode == 0x2E || opcode == 0x2F;
      const uint32_t desc = opdescs[mad ? op & 0x1F : op & 0x7F];
      uint32_t regs[3] = {}, index, dst;
      int wide;
      if (mad)
      {
        dst = (op >> 24) & 0x1F;
        index = (op >> 22) & 3;
        regs[0] = (op >> 17) & 0x1F;
        regs[1] = inverted ? (op >> 12) & 0x1F : (op >> 10) & 0x7F;
        regs[2] = inverted ? (op >> 5) & 0x7F : (op >> 5) & 0x1F;
        wide = inverted ? 2 : 1;
      }
      else
      {
        dst = (op >> 21) & 0x1F;
        index = (op >> 19) & 3;
        regs[0] = inverted ? (op >> 14) & 0x1F : (op >> 12) & 0x7F;
        regs[1] = inverted ? (op >> 7) & 0x7F : (op >> 7) & 0x1F;
        wide = inverted ? 1 : 0;
      }
      float s[3][4];
      static constexpr int SWIZZLE[3] = {5, 14, 23};
      static constexpr int NEGATE[3] = {4, 13, 22};
      // Instructions with one source leave the other bits as they are.
      const bool one = opcode == 0x05 || opcode == 0x06 || opcode == 0x0B || opcode == 0x0E ||
                       opcode == 0x0F || opcode == 0x12 || opcode == 0x13;
      for (int k = 0; k < (mad ? 3 : one ? 1 : 2); ++k)
      {
        uint32_t reg = regs[k];
        if (k == wide && index && reg >= 0x20)
          reg = 0x20 + ((reg - 0x20 + address[index]) & 0x7F);
        const float* const from = reg < 0x10 ? in[reg] :
                                  reg < 0x20 ? temp[reg - 0x10] :
                                               uniforms[reg - 0x20];
        if (reg >= 0x80)
          Error("uniform out of range");
        for (int i = 0; i < 4; ++i)
        {
          s[k][i] = from[(desc >> (SWIZZLE[k] + (3 - i) * 2)) & 3];
          if (desc >> NEGATE[k] & 1)
            s[k][i] = -s[k][i];
        }
      }
      float r[4];
      const auto each = [&](auto&& f) {
        for (int i = 0; i < 4; ++i)
          r[i] = f(s[0][i], s[1][i]);
      };
      const auto all = [&](float v) { r[0] = r[1] = r[2] = r[3] = v; };
      if (mad)
      {
        for (int i = 0; i < 4; ++i)
          r[i] = Round(Mul(s[0][i], s[1][i]) + s[2][i]);
      }
      else if (compare)
      {
        for (int i = 0; i < 2; ++i)
        {
          const int mode = i ? (op >> 21) & 7 : (op >> 24) & 7;
          const float a = s[0][i], b = s[1][i];
          cmp[i] = mode == 0 ? a == b :
                   mode == 1 ? a != b :
                   mode == 2 ? a < b :
                   mode == 3 ? a <= b :
                   mode == 4 ? a > b :
                   mode == 5 ? a >= b :
                               true;
        }
        continue;
      }
      else
      {
        switch (opcode)
        {
        case 0x00:
          each([&](float a, float b) { return Round(a + b); });
          break;
        case 0x01:
        case 0x02:
        case 0x03:
        case 0x18:
        {
          float sum = 0;
          for (int i = 0; i < (opcode == 0x01 ? 3 : 4); ++i)
          {
            const float a = i == 3 && opcode != 0x02 ? 1.0f : s[0][i];
            sum = Round(sum + Mul(a, s[1][i]));
          }
          all(sum);
          break;
        }
        case 0x08:
          each([&](float a, float b) { return Mul(a, b); });
          break;
        case 0x09:
        case 0x1A:
          each([](float a, float b) { return a >= b ? 1.0f : 0.0f; });
          break;
        case 0x0A:
        case 0x1B:
          each([](float a, float b) { return a < b ? 1.0f : 0.0f; });
          break;
        case 0x0B:
          each([&](float a, float) { return std::floor(a); });
          break;
        case 0x0C:
          each([](float a, float b) { return a > b ? a : b; });
          break;
        case 0x0D:
          each([](float a, float b) { return a < b ? a : b; });
          break;
        case 0x0E:
          all(Round(1.0f / s[0][0]));
          break;
        case 0x0F:
          all(Round(1.0f / std::sqrt(s[0][0])));
          break;
        case 0x13:
          memcpy(r, s[0], sizeof(r));
          break;
        case 0x12:
          for (int i = 0; i < 2; ++i)
          {
            if (desc & (8 >> i))
              address[1 + i] = int(s[0][i]);
          }
          continue;
        default:
        {
          char text[64];
          snprintf(text, sizeof(text), "shader opcode %02x", opcode);
          Error(text);
          return;
        }
        }
      }
      float* const d = dst < 0x10 ? out[dst] : temp[dst - 0x10];
      for (int i = 0; i < 4; ++i)
      {
        if (desc & (8 >> i))
          d[i] = r[i];
      }
    }
    Error("the shader doesn't end");
  }
};

// A program out of a .shbin.
struct Program
{
  uint32_t code[512] = {}, opdescs[128] = {};
  uint32_t entry = 0, num_instructions = 0;
  struct Uniform
  {
    char name[32];
    int first,
        last;  // 0x10 on: float uniforms, 0x70: ints, 0x78: bools (as in the file, less 0x10)
  } uniforms[32];
  int num_uniforms = 0;
  float constants[96][4] = {};
  bool constant_set[96] = {};

  static uint32_t Word(const uint8_t* p)
  {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
  }
  static float FromF24(uint32_t v)
  {
    const uint32_t sign = (v >> 23) & 1, exponent = (v >> 16) & 0x7F, mantissa = v & 0xFFFF;
    if (!exponent && !mantissa)
      return 0;
    const uint32_t bits = sign << 31 | (exponent + 127 - 63) << 23 | mantissa << 7;
    float f;
    memcpy(&f, &bits, 4);
    return f;
  }

  bool Load(const uint8_t* file, size_t size, uint32_t index)
  {
    if (size < 8 || memcmp(file, "DVLB", 4))
      return false;
    const uint32_t count = Word(file + 4);
    if (index >= count)
      return false;
    const uint8_t* const dvlp = file + 8 + 4 * count;
    const uint32_t code_offset = Word(dvlp + 8), code_size = Word(dvlp + 12);
    const uint32_t desc_offset = Word(dvlp + 16), desc_size = Word(dvlp + 20);
    if (memcmp(dvlp, "DVLP", 4) || code_size > 512 || desc_size > 128)
      return false;
    num_instructions = code_size;
    memcpy(code, dvlp + code_offset, code_size * 4);
    for (uint32_t i = 0; i < desc_size; ++i)
      opdescs[i] = Word(dvlp + desc_offset + i * 8);
    const uint8_t* const dvle = file + Word(file + 8 + 4 * index);
    if (memcmp(dvle, "DVLE", 4))
      return false;
    entry = Word(dvle + 8);
    const uint32_t const_offset = Word(dvle + 0x18), const_count = Word(dvle + 0x1C);
    const uint32_t uniform_offset = Word(dvle + 0x30), uniform_count = Word(dvle + 0x34);
    const uint32_t symbol_offset = Word(dvle + 0x38);
    for (uint32_t i = 0; i < const_count; ++i)
    {
      const uint8_t* const p = dvle + const_offset + i * 20;
      const uint32_t type = p[0], id = p[2];
      if (type != 2 || id >= 96)
        continue;
      for (int k = 0; k < 4; ++k)
        constants[id][k] = FromF24(Word(p + 4 + k * 4));
      constant_set[id] = true;
    }
    for (uint32_t i = 0; i < uniform_count && i < 32; ++i)
    {
      const uint8_t* const p = dvle + uniform_offset + i * 8;
      Uniform& u = uniforms[num_uniforms++];
      snprintf(u.name, sizeof(u.name), "%s",
               reinterpret_cast<const char*>(dvle + symbol_offset + Word(p)));
      u.first = (p[4] | p[5] << 8) - 0x10;
      u.last = (p[6] | p[7] << 8) - 0x10;
    }
    return true;
  }
  int Find(const char* name) const
  {
    for (int i = 0; i < num_uniforms; ++i)
    {
      if (!strcmp(uniforms[i].name, name))
        return uniforms[i].first;
    }
    return -1;
  }
};
}  // namespace pica
