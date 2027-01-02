// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A rough model of the ARM11 MPCore's timing (single issue, in order, result latencies, 16 KB L1
// caches, L2) for programs that run in elf/arm.h: give it each instruction before it's
// executed.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <unordered_map>
#include <vector>

struct Cache
{
  std::vector<uint32_t> tags;
  std::vector<uint8_t> next;
  uint32_t sets;
  uint64_t misses = 0;
  explicit Cache(uint32_t size) : tags(size / 32, 0xFFFFFFFF), next(size / 128), sets(size / 128) {}
  // With RANDOM_WAYS=1, a new line replaces any of the four, as in the .firm.
  static inline const bool s_is_random = std::getenv("RANDOM_WAYS") != nullptr;
  static uint32_t GetRandom()
  {
    static uint32_t s_last = 1;
    s_last = s_last * 1664525 + 1013904223;
    return s_last >> 24;
  }

  bool Access(uint32_t a)
  {
    const uint32_t line = a >> 5, set = line % sets;
    uint32_t* t = &tags[set * 4];
    for (int i = 0; i < 4; ++i)
      if (t[i] == line)
        return true;
    ++misses;
    t[next[set]] = line;
    next[set] = (s_is_random ? GetRandom() : next[set] + 1) & 3;
    return false;
  }
};

struct Timing
{
  // r0-r15 = 0-15, flags = 16, s0-s31 = 17-48, FPSCR flags = 49
  struct Op
  {
    uint8_t src[40];
    uint8_t nsrc = 0;
    uint8_t dst[34];
    uint8_t ndst = 0;
    uint8_t lat = 1, issue = 1, base_wb = 255;
    bool load = false, store = false, branch = false;
    uint8_t words = 0;
  };
  std::unordered_map<uint32_t, Op> ops;
  uint64_t ready[50]{};
  uint64_t now = 0, stall = 0, branches = 0, dcache = 0, icache = 0, insns = 0;
  Cache l1i{16384}, l1d{16384}, l2{2 << 20};
  uint32_t last_line = ~0u, expected = 0;

  static void S(Op& o, int r)
  {
    if (r != 15)
      o.src[o.nsrc++] = uint8_t(r);
  }
  static void D(Op& o, int r) { o.dst[o.ndst++] = uint8_t(r); }
  static void SS(Op& o, int s) { o.src[o.nsrc++] = uint8_t(17 + s); }
  static void DS(Op& o, int s) { o.dst[o.ndst++] = uint8_t(17 + s); }
  static void SV(Op& o, int v, bool dbl)
  {
    SS(o, dbl ? v * 2 : v);
    if (dbl)
      SS(o, v * 2 + 1);
  }
  static void DV(Op& o, int v, bool dbl)
  {
    DS(o, dbl ? v * 2 : v);
    if (dbl)
      DS(o, v * 2 + 1);
  }

  static Op Decode(uint32_t i)
  {
    Op o;
    const uint32_t cond = i >> 28;
    const int rn = (i >> 16) & 15, rd = (i >> 12) & 15, rs = (i >> 8) & 15, rm = i & 15;
    if (cond < 14)
      S(o, 16);
    if (cond == 15)
      return o;
    switch ((i >> 25) & 7)
    {
    case 0:
      if ((i & 0x90) == 0x90)
      {
        if ((i & 0x60) == 0)
        {
          if ((i & 0x0FC00000) == 0)
          {
            S(o, rm);
            S(o, rs);
            if (i & (1 << 21))
              S(o, rd);
            D(o, rn);
            o.issue = 2;
            o.lat = 4;
          }
          else if ((i & 0x0F800000) == 0x00800000)
          {
            S(o, rm);
            S(o, rs);
            if (i & (1 << 21))
            {
              S(o, rd);
              S(o, rn);
            }
            D(o, rd);
            D(o, rn);
            o.issue = 3;
            o.lat = 5;
          }
          else
          {
            S(o, rn);
            S(o, rm);
            D(o, rd);
            o.lat = 3;
            o.load = true;
          }
          break;
        }
        // halfword, signed, doubleword
        const bool load_bit = i & (1 << 20), dbl = !load_bit && ((i >> 5) & 3) >= 2;
        const bool load = load_bit || (dbl && ((i >> 5) & 3) == 2);
        S(o, rn);
        if (!(i & (1 << 22)))
          S(o, rm);
        o.load = load;
        o.store = !load;
        o.words = dbl ? 2 : 1;
        if (load)
        {
          D(o, rd);
          if (dbl)
            D(o, rd + 1);
          o.lat = 3;
        }
        else
        {
          S(o, rd);
          if (dbl)
            S(o, rd + 1);
        }
        if ((i & (1 << 21)) || !(i & (1 << 24)))
          o.base_wb = rn;
        break;
      }
      if ((i & 0x0FF000F0) == 0x01200030 || (i & 0x0FF000F0) == 0x01200010)
      {
        S(o, rm);
        o.branch = true;
        if ((i & 0xF0) == 0x30)
          D(o, 14);
        break;
      }
      if ((i & 0x0F900000) == 0x01000000 && (i & 0x80))
      {
        S(o, rm);
        S(o, rs);
        D(o, rn);
        o.lat = 3;
        if (((i >> 21) & 3) != 3)
          S(o, rd);
        break;
      }  // smlaxy
      if ((i & 0x0FF000F0) == 0x01600010)
      {
        S(o, rm);
        D(o, rd);
        break;
      }
      [[fallthrough]];
    case 1:
    {
      const uint32_t op = (i >> 21) & 15;
      const bool imm = i & (1 << 25);
      if (imm && (op & 12) == 8 && !(i & (1 << 20)))
        break;
      if (op != 13 && op != 15)
        S(o, rn);
      if (!imm)
      {
        S(o, rm);
        if (i & 0x10)
        {
          S(o, rs);
          o.issue = 2;
        }
      }
      if (op == 5 || op == 6 || op == 7)
        S(o, 16);
      if (op < 8 || op > 11)
      {
        if (rd == 15)
          o.branch = true;
        else
          D(o, rd);
      }
      if (i & (1 << 20))
        D(o, 16);
      break;
    }
    case 3:
      if (i & 0x10)
      {
        S(o, rm);
        if (rn != 15)
          S(o, rn);
        if ((i & 0x0FF00000) == 0x07500000 || (i & 0x0F900000) == 0x07000000)
        {
          S(o, rs);
          S(o, rd);
          D(o, rn);
          o.lat = 3;
          o.issue = 2;
          break;
        }
        D(o, rd);
        o.lat = ((i >> 20) & 0xFF) == 0x6E || ((i >> 20) & 0xFF) == 0x6A ? 2 : 1;
        break;
      }
      [[fallthrough]];
    case 2:
    {
      const bool load = i & (1 << 20);
      S(o, rn);
      if (i & (1 << 25))
        S(o, rm);
      o.load = load;
      o.store = !load;
      o.words = 1;
      if (load)
      {
        if (rd == 15)
          o.branch = true;
        else
          D(o, rd);
        o.lat = 3;
      }
      else
        S(o, rd);
      if ((i & (1 << 21)) || !(i & (1 << 24)))
        o.base_wb = rn;
      break;
    }
    case 4:
    {
      const bool load = i & (1 << 20);
      int n = 0;
      S(o, rn);
      o.load = load;
      o.store = !load;
      for (int r = 0; r < 16; ++r)
        if (i & (1u << r))
        {
          ++n;
          if (load)
          {
            if (r == 15)
              o.branch = true;
            else
              D(o, r);
          }
          else
            S(o, r);
        }
      o.words = n;
      o.issue = std::max(1, (n + 1) / 2);
      o.lat = 3;
      if (i & (1 << 21))
        o.base_wb = rn;
      break;
    }
    case 5:
      o.branch = true;
      if (i & (1 << 24))
        D(o, 14);
      break;
    case 6:
    {
      if ((i & 0x0FE00000) == 0x0C400000)  // two core registers
      {
        const bool dbl = i & (1 << 8), to_core = i & (1 << 20);
        const int m = dbl ? rm : rm * 2 + ((i >> 5) & 1);
        if (to_core)
        {
          SV(o, m, dbl);
          if (!dbl)
            SS(o, m + 1);
          D(o, rd);
          D(o, rn);
          o.lat = 4;
        }
        else
        {
          S(o, rd);
          S(o, rn);
          DV(o, m, dbl);
          if (!dbl)
            DS(o, m + 1);
          o.lat = 4;
        }
        o.issue = 2;
        break;
      }
      const bool load = i & (1 << 20), dbl = i & (1 << 8);
      const int v = dbl ? rd : rd * 2 + ((i >> 22) & 1);
      S(o, rn);
      o.load = load;
      o.store = !load;
      if ((i & (1 << 24)) && !(i & (1 << 21)))
      {
        o.words = dbl ? 2 : 1;
        if (load)
          DV(o, v, dbl);
        else
          SV(o, v, dbl);
        o.lat = 4;
        break;
      }
      const int n = (i & 0xFF) >> (dbl ? 1 : 0);
      for (int k = 0; k < n; ++k)
      {
        if (load)
          DV(o, v + k, dbl);
        else
          SV(o, v + k, dbl);
      }
      o.words = i & 0xFF;
      o.issue = std::max(1, (int(i & 0xFF) + 1) / 2);
      o.lat = 4;
      if (i & (1 << 21))
        o.base_wb = rn;
      break;
    }
    case 7:
    {
      if (i & (1 << 24))
        break;  // svc
      if ((i & 0xE00) != 0xA00)
        break;
      const bool dbl = i & (1 << 8);
      if (i & 0x10)
      {
        const bool to_core = i & (1 << 20);
        if ((i & 0x00E00000) == 0x00E00000)
        {
          if (to_core)
          {
            o.src[o.nsrc++] = 49;
            if (rd == 15)
              D(o, 16);
            else
              D(o, rd);
            o.lat = 2;
          }
          else
            S(o, rd);
          break;
        }
        const int n = dbl ? rn * 2 + ((i >> 21) & 1) : rn * 2 + ((i >> 7) & 1);
        if (to_core)
        {
          SS(o, n);
          D(o, rd);
          o.lat = 3;
        }
        else
        {
          S(o, rd);
          DS(o, n);
          o.lat = 3;
        }
        break;
      }
      const int d = dbl ? rd : rd * 2 + ((i >> 22) & 1), n = dbl ? rn : rn * 2 + ((i >> 7) & 1),
                m = dbl ? rm : rm * 2 + ((i >> 5) & 1);
      const uint32_t p = ((i >> 21) & 4) | ((i >> 20) & 3), q = (i >> 6) & 1;
      if (p == 7)
      {
        const int ext = rn;
        const bool e7 = i & 0x80;
        if (ext <= 1)
        {
          SV(o, m, dbl);
          DV(o, d, dbl);
          o.lat = ext == 1 && e7 ? (dbl ? 33 : 19) : 4;
          if (ext == 1 && e7)
            o.issue = 1;
          break;
        }
        if (ext == 4 || ext == 5)
        {
          SV(o, d, dbl);
          if (ext == 4)
            SV(o, m, dbl);
          o.dst[o.ndst++] = 49;
          o.lat = 4;
          break;
        }
        if (ext == 7)
        {
          if (dbl)
          {
            SV(o, m, true);
            DS(o, rd * 2 + ((i >> 22) & 1));
          }
          else
          {
            SV(o, m, false);
            DV(o, rd, true);
          }
          o.lat = 8;
          break;
        }
        if (ext == 8)
        {
          SS(o, rm * 2 + ((i >> 5) & 1));
          DV(o, d, dbl);
          o.lat = 8;
          break;
        }
        SV(o, m, dbl);
        DS(o, rd * 2 + ((i >> 22) & 1));
        o.lat = 8;
        break;
      }
      SV(o, n, dbl);
      SV(o, m, dbl);
      if (p <= 1)
        SV(o, d, dbl);
      DV(o, d, dbl);
      o.lat = p == 4 ? (dbl ? 33 : 19) : dbl && p <= 2 ? 9 : 8;
      o.issue = dbl && p <= 2 ? 2 : 1;
      (void)q;
      break;
    }
    }
    return o;
  }

  // address: of the first byte that a load or store gets to
  template <typename AddressOf>
  void Before(uint32_t pc, uint32_t insn, bool passes, AddressOf&& address_of)
  {
    ++insns;
    if (pc != expected && expected)
    {
      now += 3;
      branches += 3;
    }  // taken branch: some are folded, some aren't predicted
    expected = pc + 4;
    if ((pc >> 5) != last_line)
    {
      last_line = pc >> 5;
      if (!l1i.Access(pc))
      {
        const int c = l2.Access(pc) ? 20 : 110;
        now += c;
        icache += c;
      }
    }
    auto it = ops.find(pc);
    if (it == ops.end())
      it = ops.emplace(pc, Decode(insn)).first;
    const Op& o = it->second;
    uint64_t start = now;
    for (int k = 0; k < o.nsrc; ++k)
      start = std::max(start, ready[o.src[k]]);
    stall += start - now;
    now = start;
    if (!passes)
    {
      ++now;
      return;
    }
    if (o.load || o.store)
    {
      const uint32_t a = address_of();
      for (uint32_t w = 0; w < std::max<uint32_t>(o.words, 1); w += 8)
        if (!l1d.Access(a + w * 4))
        {
          const int c = l2.Access(a + w * 4) ? 20 : 110;
          if (o.load)
          {
            now += c;
            dcache += c;
          }
        }
      if (o.words > 1 && !l1d.Access(a + o.words * 4 - 4))
      {
        const int c = l2.Access(a + o.words * 4 - 4) ? 20 : 110;
        if (o.load)
        {
          now += c;
          dcache += c;
        }
      }
    }
    for (int k = 0; k < o.ndst; ++k)
      ready[o.dst[k]] = now + o.lat;
    if (o.base_wb != 255)
      ready[o.base_wb] = now + 1;
    now += o.issue;
  }
};
