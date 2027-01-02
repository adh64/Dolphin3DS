// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Runs JitArm11's generated code on a 32-bit PC: ARM instructions the emitter produces, host
// pointers used directly, calls out of the code region run the real host function. Also estimates
// cycles with a simple ARM11 MPCore model (single issue, result latencies, branch and cache costs).
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

struct CacheModel
{
  // 4-way, 32-byte lines, round-robin replacement (as on the ARM11).
  std::vector<uint32_t> tags;
  std::vector<uint8_t> next;
  uint32_t sets;
  uint64_t misses = 0;
  explicit CacheModel(uint32_t size)
      : tags(size / 32, 0xFFFFFFFF), next(size / 128), sets(size / 128)
  {
  }
  // With RANDOM_WAYS=1, a new line replaces any of the four, as in the .firm.
  static inline const bool s_is_random = std::getenv("RANDOM_WAYS") != nullptr;
  static uint32_t GetRandom()
  {
    static uint32_t s_last = 1;
    s_last = s_last * 1664525 + 1013904223;
    return s_last >> 24;
  }

  bool Access(uint32_t addr)
  {
    const uint32_t line = addr >> 5, set = line % sets;
    uint32_t* t = &tags[set * 4];
    if (t[0] == line || t[1] == line || t[2] == line || t[3] == line)
      return true;
    misses++;
    t[next[set]] = line;
    next[set] = (s_is_random ? GetRandom() : next[set] + 1) & 3;
    return false;
  }
};

struct ArmSimulator
{
  static constexpr uint32_t RETURN_MAGIC = 0xDEAD0000;
  uint32_t r[16]{};
  bool N = false, Z = false, C = false, V = false;
  bool E = false;  // data accesses are big-endian
  // Multiply-adds only round the result, unlike on the real CPU.
  bool is_fused = false;
  uint64_t d[16]{};
  bool fN = false, fZ = false, fC = false, fV = false;

  // Code region: instruction fetch sees `visible` (updated by cache maintenance only) when
  // strict_icache is set, otherwise memory itself.
  uint8_t* code = nullptr;
  uint32_t code_size = 0;
  std::vector<uint8_t> visible;
  bool strict_icache = true;

  // Memory the generated code may write, and what else it may read. Everywhere else, a load or
  // store raises a data abort.
  struct Range
  {
    uint32_t begin, end;
    const char* name;
  };
  std::vector<Range> writable;
  std::vector<Range> readable;
  // Who knows where to go on after a data abort, and what that costs.
  const uint8_t* (*find_exit)(void* context, const uint8_t* abort_pc) = nullptr;
  void* find_exit_context = nullptr;
  static constexpr uint32_t ABORT_PC_OFFSET = 4, ABORT_COST = 3000;
  uint64_t aborts = 0;

  // Statistics.
  uint64_t insns = 0, calls = 0, cycles = 0, entries = 0;
  uint64_t loads = 0, stores = 0, branches = 0, taken = 0, setends = 0, vfp_mem = 0, fp_ops = 0;
  bool model = true;
  uint64_t ready[17]{};   // r0-r15, flags
  uint64_t sready[32]{};  // s0-s31
  uint64_t now = 0;
  uint32_t last_line = 0;
  std::vector<uint32_t> places;  // where the instruction cache finds each instruction, if set
  CacheModel l1i{16384}, l1d{16384}, l2{2 * 1024 * 1024};
  // The 3DS CPU only remembers where 128 branches lead, and whether they were taken the last times
  // (2 or 3: probably again). For others, it expects that they are taken if they lead back.
  struct KnownBranch
  {
    uint32_t pc;
    uint8_t state;
  };
  std::array<KnownBranch, 128> known_branches{};
  uint64_t c_stall = 0, c_branch = 0, c_icache = 0, c_dcache = 0;
  void (*profile)(ArmSimulator&, uint32_t insn) = nullptr;
  uint32_t call_cost = 0;  // cycles charged per C call (the callee itself isn't simulated)

  // The last instructions, for reports.
  static constexpr int HIST = 64;
  uint32_t hist_pc[HIST]{}, hist_insn[HIST]{};
  int hist = 0;

  [[noreturn]] void Fail(const char* what, uint32_t v = 0);
  void (*on_fail)(ArmSimulator&, const char*, uint32_t) = nullptr;

  static double AsD(uint64_t v)
  {
    double x;
    memcpy(&x, &v, 8);
    return x;
  }
  static uint64_t FromD(double x)
  {
    uint64_t v;
    memcpy(&v, &x, 8);
    return v;
  }
  static float AsF(uint32_t v)
  {
    float x;
    memcpy(&x, &v, 4);
    return x;
  }
  static uint32_t FromF(float x)
  {
    uint32_t v;
    memcpy(&v, &x, 4);
    return v;
  }
  uint32_t GetS(uint32_t i) const { return (uint32_t)(d[i >> 1] >> ((i & 1) * 32)); }
  void SetS(uint32_t i, uint32_t v)
  {
    const int sh = (i & 1) * 32;
    d[i >> 1] = (d[i >> 1] & ~(0xFFFFFFFFull << sh)) | ((uint64_t)v << sh);
  }

  void Init(uint8_t* region, uint32_t size)
  {
    code = region;
    code_size = size;
    visible.assign(size, 0);
  }
  void FlushCode(const void* begin, const void* end)
  {
    uintptr_t b = (uintptr_t)begin & ~31u, e = ((uintptr_t)end + 31) & ~31u;
    const uintptr_t base = (uintptr_t)code;
    if (b < base)
      b = base;
    if (e > base + code_size)
      e = base + code_size;
    if (e > b)
      memcpy(visible.data() + (b - base), (void*)b, e - b);
  }

  // Cost model helpers.
  void Use(uint32_t reg, uint32_t early = 0)
  {
    if (!model)
      return;
    const uint64_t t = ready[reg] + early;
    if (t > now)
    {
      c_stall += t - now;
      if (count_stalls)
        CountStall(def_insn[reg], t - now);
      now = t;
    }
  }
  // Who waited for whom (STALLS=1).
  bool count_stalls = false;
  uint32_t def_insn[17]{}, sdef_insn[32]{}, this_insn = 0;
  std::map<std::pair<std::string, std::string>, uint64_t> stall_counts;
  static std::string ClassOf(uint32_t i)
  {
    if ((i & 0x0F200E00) == 0x0D000A00)
      return i & (1u << 20) ? "VLDR" : "VSTR";
    if ((i & 0x0FFFFFFF) == 0x0EF1FA10)
      return "FMSTAT";
    if ((i & 0x0FE00FD0) == 0x0C400B10 || (i & 0x0FE00F7F) == 0x0E000A10)
      return i & (1u << 20) ? "VMOV to core" : "VMOV from core";
    if ((i & 0x0F000E10) == 0x0E000A00)
    {
      const uint32_t opc1 = (((i >> 23) & 1) << 2) | ((i >> 20) & 3);
      if (opc1 == 7)
        return ((i >> 16) & 15) == 4                                       ? "VCMP" :
               ((i >> 16) & 15) == 7                                       ? "VCVT f" :
               ((i >> 16) & 15) >= 8                                       ? "VCVT i" :
               (i & (1u << 6)) && ((i >> 16) & 15) == 1 && (i & (1u << 7)) ? "VSQRT" :
                                                                             "VMOV/NEG";
      return opc1 == 4 ? "VDIV" : i & (1u << 8) ? "V double" : "V single";
    }
    if ((i & 0x0C000000) == 0x04000000 && !((i & (1u << 25)) && (i & 0x10)))
      return std::string(i & (1u << 20) ? "LDR" : "STR") + (((i >> 16) & 15) == 4 ? " state" : "");
    if ((i & 0x0E000090) == 0x00000090 && ((i >> 5) & 3) != 0)
      return i & (1u << 20)      ? "LDRH" :
             ((i >> 5) & 3) == 2 ? "LDRD" :
             ((i >> 5) & 3) == 3 ? "STRD" :
                                   "STRH";
    if ((i & 0x0E000000) == 0x08000000)
      return i & (1u << 20) ? "LDM" : "STM";
    if ((i & 0x0FC000F0) == 0x00000090 || (i & 0x0F8000F0) == 0x00800090)
      return "MUL";
    if ((i & 0x0F800070) == 0x06800030 || (i & 0x0F800070) == 0x06800070)
      return "REV/EXT";
    if ((i & 0x0E000000) == 0x0A000000)
      return "B";
    return "ALU";
  }
  void CountStall(uint32_t producer, uint64_t cycles)
  {
    stall_counts[{ClassOf(producer), ClassOf(this_insn)}] += cycles;
  }
  void UseS(uint32_t reg)
  {
    if (!model)
      return;
    if (sready[reg] > now)
    {
      c_stall += sready[reg] - now;
      if (count_stalls)
        CountStall(sdef_insn[reg], sready[reg] - now);
      now = sready[reg];
    }
  }
  void UseD(uint32_t reg)
  {
    UseS(reg * 2);
    UseS(reg * 2 + 1);
  }
  void Def(uint32_t reg, uint32_t latency)
  {
    ready[reg] = now + latency;
    def_insn[reg] = this_insn;
  }
  void DefS(uint32_t reg, uint32_t latency)
  {
    sready[reg] = now + latency;
    sdef_insn[reg] = this_insn;
  }
  void DefD(uint32_t reg, uint32_t latency)
  {
    DefS(reg * 2, latency);
    DefS(reg * 2 + 1, latency);
  }
  // Lines on their way to the data cache since a PLD, and when they get there.
  std::unordered_map<uint32_t, uint64_t> fills;
  uint64_t prefetches = 0, useful_prefetches = 0;
  bool uses_prefetches = !getenv("NOPLD");
  bool has_word_aligned_pairs = !getenv("PAIRS8");  // for LDRD and STRD, as with SCTLR.U set
  void Prefetch(uint32_t addr)
  {
    prefetches++;
    if (!model || !CanLoad(addr, 1) || l1d.Access(addr))
      return;
    useful_prefetches++;
    if (fills.size() > 64)
      fills.clear();
    fills[addr >> 5] = now + (l2.Access(addr) ? 20 : 110);
  }
  uint32_t DAccess(uint32_t addr)
  {
    if (!model)
      return 0;
    if (l1d.Access(addr))
    {
      if (fills.empty())
        return 0;
      const auto fill = fills.find(addr >> 5);
      if (fill == fills.end())
        return 0;
      const uint64_t wait = fill->second > now ? fill->second - now : 0;
      fills.erase(fill);
      c_dcache += wait;
      now += wait;
      return wait;
    }
    const uint32_t cost = l2.Access(addr) ? 20 : 110;
    c_dcache += cost;
    now += cost;  // blocking (the ARM11 has hit-under-miss, so this is pessimistic for stores)
    return cost;
  }

  // r15 has already moved to the next instruction: pc reads as the current one + 8.
  uint32_t RegVal(uint32_t n) const { return n == 15 ? r[15] + 4 : r[n]; }

  static bool IsIn(const std::vector<Range>& ranges, uint32_t a, uint32_t size)
  {
    for (const Range& range : ranges)
      if (a >= range.begin && a + size <= range.end && a + size > a)
        return true;
    return false;
  }
  bool CanLoad(uint32_t a, uint32_t size) const
  {
    return IsIn(writable, a, size) || IsIn(readable, a, size);
  }
  bool CanStore(uint32_t a, uint32_t size) const { return IsIn(writable, a, size); }

  // Before an instruction changes anything: whether it gets to its memory. (If not, Abort is next.)
  bool Reaches(uint32_t a, uint32_t size, bool load) const
  {
    return load ? CanLoad(a, size) : CanStore(a, size);
  }
  bool Abort(uint32_t pc, uint32_t a)
  {
    if (!E)
      Fail("data abort in little-endian mode", a);
    const uint8_t* const exit =
        find_exit ?
            find_exit(find_exit_context, (const uint8_t*)(uintptr_t)(pc + ABORT_PC_OFFSET)) :
            nullptr;
    if (!exit)
      Fail("data abort without an exit", a);
    aborts++;
    // The rest is as it was.
    for (int i = 0; i < 4; i++)
      r[i] = 0xBAD10000u + i;
    N = insns & 1;
    Z = insns & 2;
    C = insns & 4;
    V = insns & 8;
    fN = N;
    fZ = Z;
    fC = C;
    fV = V;
    now += ABORT_COST;
    r[15] = (uint32_t)(uintptr_t)exit;
    return true;
  }

  template <typename T>
  T Load(uint32_t a)
  {
    loads++;
    if (!CanLoad(a, sizeof(T)))
      Fail("load outside the allowed memory", a);
    T v;
    memcpy(&v, (void*)(uintptr_t)a, sizeof(T));
    return v;
  }
  template <typename T>
  void Store(uint32_t a, T v)
  {
    stores++;
    if (!CanStore(a, sizeof(T)))
      Fail("store outside the allowed memory", a);
    memcpy((void*)(uintptr_t)a, &v, sizeof(T));
  }
  // With the E bit set, the bytes of each word or halfword come in reverse. A pair of registers
  // doesn't change places.
  uint32_t LoadW(uint32_t a)
  {
    const uint32_t v = Load<uint32_t>(a);
    return E ? __builtin_bswap32(v) : v;
  }
  uint16_t LoadH(uint32_t a)
  {
    const uint16_t v = Load<uint16_t>(a);
    return E ? __builtin_bswap16(v) : v;
  }
  void StoreW(uint32_t a, uint32_t v) { Store<uint32_t>(a, E ? __builtin_bswap32(v) : v); }
  void StoreH(uint32_t a, uint16_t v) { Store<uint16_t>(a, E ? __builtin_bswap16(v) : v); }

  bool CondPass(uint32_t cond)
  {
    switch (cond)
    {
    case 0:
      return Z;
    case 1:
      return !Z;
    case 2:
      return C;
    case 3:
      return !C;
    case 4:
      return N;
    case 5:
      return !N;
    case 6:
      return V;
    case 7:
      return !V;
    case 8:
      return C && !Z;
    case 9:
      return !C || Z;
    case 10:
      return N == V;
    case 11:
      return N != V;
    case 12:
      return !Z && N == V;
    case 13:
      return Z || N != V;
    case 14:
      return true;
    default:
      Fail("condition 15");
    }
  }

  uint32_t Shifter(uint32_t insn, bool& carry_out)
  {
    carry_out = C;
    if (insn & (1u << 25))
    {
      const uint32_t imm = insn & 0xFF, rot = ((insn >> 8) & 0xF) * 2;
      const uint32_t v = rot ? (imm >> rot) | (imm << (32 - rot)) : imm;
      if (rot)
        carry_out = v >> 31;
      return v;
    }
    const uint32_t rmn = insn & 0xF, rm = RegVal(rmn), type = (insn >> 5) & 3;
    uint32_t amount;
    if (insn & (1u << 4))
    {
      const uint32_t rs = (insn >> 8) & 0xF;
      Use(rmn, 1);
      Use(rs, 1);
      now++;  // register-controlled shifts take an extra cycle
      amount = r[rs] & 0xFF;
      if (amount == 0)
        return rm;
    }
    else
    {
      amount = (insn >> 7) & 0x1F;
      Use(rmn, (amount || type) ? 1 : 0);
      if (amount == 0)
        switch (type)
        {
        case 0:
          return rm;
        case 1:
          carry_out = rm >> 31;
          return 0;
        case 2:
          carry_out = rm >> 31;
          return (rm >> 31) ? 0xFFFFFFFF : 0;
        case 3:
        {
          const uint32_t v = ((uint32_t)C << 31) | (rm >> 1);
          carry_out = rm & 1;
          return v;
        }
        }
    }
    switch (type)
    {
    case 0:
      if (amount < 32)
      {
        carry_out = (rm >> (32 - amount)) & 1;
        return rm << amount;
      }
      carry_out = amount == 32 ? (rm & 1) : 0;
      return 0;
    case 1:
      if (amount < 32)
      {
        carry_out = (rm >> (amount - 1)) & 1;
        return rm >> amount;
      }
      carry_out = amount == 32 ? (rm >> 31) : 0;
      return 0;
    case 2:
      if (amount < 32)
      {
        carry_out = (rm >> (amount - 1)) & 1;
        return (uint32_t)((int32_t)rm >> amount);
      }
      carry_out = rm >> 31;
      return (rm >> 31) ? 0xFFFFFFFF : 0;
    default:
    {
      const uint32_t a = amount & 31;
      if (a == 0)
      {
        carry_out = rm >> 31;
        return rm;
      }
      const uint32_t v = (rm >> a) | (rm << (32 - a));
      carry_out = v >> 31;
      return v;
    }
    }
  }

  void AddFlags(uint32_t a, uint32_t b, uint32_t cin, uint32_t& res)
  {
    const uint64_t u = (uint64_t)a + b + cin;
    const int64_t s = (int64_t)(int32_t)a + (int32_t)b + cin;
    res = (uint32_t)u;
    C = (u >> 32) & 1;
    V = s != (int64_t)(int32_t)res;
  }

  // Data of VFP loads and stores: with the E bit set, each word is byte-swapped and the first word
  // of a double is its high half.
  static uint64_t SwapD(uint64_t v) { return __builtin_bswap64(v); }
  void ReadVFP(uint32_t addr, bool dbl, uint32_t reg)
  {
    if (dbl)
    {
      const uint64_t v = Load<uint64_t>(addr);
      d[reg] = E ? SwapD(v) : v;
    }
    else
    {
      const uint32_t v = Load<uint32_t>(addr);
      SetS(reg, E ? __builtin_bswap32(v) : v);
    }
  }
  void WriteVFP(uint32_t addr, bool dbl, uint32_t reg)
  {
    if (dbl)
      Store<uint64_t>(addr, E ? SwapD(d[reg]) : d[reg]);
    else
      Store<uint32_t>(addr, E ? __builtin_bswap32(GetS(reg)) : GetS(reg));
  }
  static int32_t ToInt(double x, bool truncate)
  {
    if (x != x)
      return 0;
    const double t = truncate ? __builtin_trunc(x) : __builtin_rint(x);
    if (t >= 2147483648.0)
      return 0x7FFFFFFF;
    if (t < -2147483648.0)
      return (int32_t)0x80000000;
    return (int32_t)t;
  }

  bool StepVFP(uint32_t insn, uint32_t pc)
  {
    // VLDR / VSTR
    if ((insn & 0x0F200E00) == 0x0D000A00)
    {
      const bool load = insn & (1u << 20), up = insn & (1u << 23), dbl = insn & (1u << 8);
      const uint32_t rn = (insn >> 16) & 15, imm = (insn & 0xFF) * 4;
      const uint32_t base = rn == 15 ? pc + 8 : r[rn];
      const uint32_t addr = up ? base + imm : base - imm;
      if (dbl && (insn & (1u << 22)))
        Fail("d16+");
      const uint32_t reg =
          dbl ? (insn >> 12) & 15 : (((insn >> 12) & 15) << 1) | ((insn >> 22) & 1);
      Use(rn, 1);
      if ((addr & 3) || !Reaches(addr, dbl ? 8 : 4, load))
      {
        // A load may leave anything in its register.
        if (load && dbl)
          d[reg] = 0x7FF4BAD2BAD2BAD2ull;
        else if (load)
          SetS(reg, 0x7FA4BAD2);
        return Abort(pc, addr);
      }
      vfp_mem++;
      if (load)
      {
        DAccess(addr);
        ReadVFP(addr, dbl, reg);
        if (dbl)
          DefD(reg, 4);
        else
          DefS(reg, 4);
      }
      else
      {
        if (dbl)
          UseD(reg);
        else
          UseS(reg);
        DAccess(addr);
        WriteVFP(addr, dbl, reg);
      }
      return true;
    }
    // VLDM / VSTM (increment after, no writeback or writeback)
    if ((insn & 0x0E000E00) == 0x0C000A00 && ((insn >> 23) & 3) == 1)
    {
      const bool load = insn & (1u << 20), dbl = insn & (1u << 8), wb = insn & (1u << 21);
      const uint32_t rn = (insn >> 16) & 15, words = insn & 0xFF;
      uint32_t addr = r[rn];
      if (addr & 3)
        Fail("unaligned VLDM/VSTM", addr);
      Use(rn, 1);
      if (!dbl)
      {
        const uint32_t first = (((insn >> 12) & 15) << 1) | ((insn >> 22) & 1);
        for (uint32_t i = 0; i < words; i++)
        {
          DAccess(addr);
          if (load)
          {
            ReadVFP(addr, false, first + i);
            DefS(first + i, 4 + i / 2);
          }
          else
          {
            UseS(first + i);
            WriteVFP(addr, false, first + i);
          }
          addr += 4;
        }
        now += (words + 1) / 2;
        if (wb)
          r[rn] = addr;
        return true;
      }
      if (insn & (1u << 22))
        Fail("d16+");
      for (uint32_t i = 0; i < words / 2; i++)
      {
        const uint32_t dd = ((insn >> 12) & 15) + i;
        DAccess(addr);
        if (load)
        {
          ReadVFP(addr, true, dd);
          DefD(dd, 4 + i);
        }
        else
        {
          UseD(dd);
          WriteVFP(addr, true, dd);
        }
        addr += 8;
        now++;
      }
      if (wb)
        r[rn] = addr;
      return true;
    }
    // VPUSH (VSTMDB sp!)
    if ((insn & 0x0FBF0F00) == 0x0D2D0B00)
    {
      const uint32_t words = insn & 0xFF, first = (insn >> 12) & 15;
      r[13] -= words * 4;
      for (uint32_t i = 0; i < words / 2; i++)
      {
        UseD(first + i);
        WriteVFP(r[13] + i * 8, true, first + i);
        now++;
      }
      return true;
    }
    // VMOV Rt, Rt2 <-> Dm
    if ((insn & 0x0FE00FD0) == 0x0C400B10)
    {
      const uint32_t rt = (insn >> 12) & 15, rt2 = (insn >> 16) & 15, dm = insn & 15;
      if (insn & (1u << 20))
      {
        if (rt == rt2)
          Fail("VMOV to one register twice", insn);
        UseD(dm);
        r[rt] = (uint32_t)d[dm];
        r[rt2] = (uint32_t)(d[dm] >> 32);
        now++;
        Def(rt, 3);
        Def(rt2, 3);
      }
      else
      {
        Use(rt);
        Use(rt2);
        d[dm] = r[rt] | ((uint64_t)r[rt2] << 32);
        now++;
        DefD(dm, 3);
      }
      return true;
    }
    // VMOV Rt <-> Sn
    if ((insn & 0x0FE00F7F) == 0x0E000A10)
    {
      const uint32_t sn = (((insn >> 16) & 15) << 1) | ((insn >> 7) & 1), rt = (insn >> 12) & 15;
      if (insn & (1u << 20))
      {
        UseS(sn);
        r[rt] = GetS(sn);
        Def(rt, 3);
      }
      else
      {
        Use(rt);
        SetS(sn, r[rt]);
        DefS(sn, 3);
      }
      return true;
    }
    // VMRS APSR_nzcv, FPSCR
    if ((insn & 0x0FFFFFFF) == 0x0EF1FA10)
    {
      N = fN;
      Z = fZ;
      C = fC;
      V = fV;
      Use(16);
      now++;
      Def(16, 2);
      return true;
    }
    if ((insn & 0x0F000E10) != 0x0E000A00)
      return false;

    const bool dbl = insn & (1u << 8);
    const uint32_t vd = (insn >> 12) & 15, vn = (insn >> 16) & 15, vm = insn & 15;
    const uint32_t Dbit = (insn >> 22) & 1, Mbit = (insn >> 5) & 1, Nbit = (insn >> 7) & 1;
    const uint32_t opc1 = (((insn >> 23) & 1) << 2) | ((insn >> 20) & 3);
    const bool b6 = insn & (1u << 6), b7 = insn & (1u << 7);
    const uint32_t sd = (vd << 1) | Dbit, sn = (vn << 1) | Nbit, sm = (vm << 1) | Mbit;
    auto D = [&](uint32_t i) { return AsD(d[i]); };
    auto S = [&](uint32_t i) { return AsF(GetS(i)); };
    fp_ops++;
    if (dbl && opc1 != 7 && (Dbit || Nbit || Mbit))
      Fail("d16+ in VFP arithmetic", insn);
    if (!dbl && opc1 != 7)
    {
      UseS(sn);
      UseS(sm);
      const float a = S(sn), b = S(sm);
      if (opc1 <= 1)
        UseS(sd);
      volatile float product = a * b;
      float result;
      switch (opc1)
      {
      case 0:  // VMLA / VMLS
        if (is_fused)
          result = std::fmaf(b6 ? -a : a, b, S(sd));
        else
          result = b6 ? S(sd) - product : S(sd) + product;
        break;
      case 1:  // VNMLS / VNMLA
        if (is_fused)
          result = std::fmaf(b6 ? -a : a, b, -S(sd));
        else
          result = b6 ? -S(sd) - product : -S(sd) + product;
        break;
      case 2:
        result = b6 ? -product : product;
        break;
      case 3:
        result = b6 ? a - b : a + b;
        break;
      case 4:
        if (b6)
          Fail("unknown VFP op", insn);
        result = a / b;
        break;
      default:
        Fail("single VFP op", insn);
      }
      SetS(sd, FromF(result));
      DefS(sd, opc1 == 4 ? 19 : 8);
      return true;
    }
    switch (opc1)
    {
    case 0:  // VMLA / VMLS
      UseD(vd);
      UseD(vn);
      UseD(vm);
      if (is_fused)
      {
        d[vd] = FromD(std::fma(b6 ? -D(vn) : D(vn), D(vm), D(vd)));
      }
      else
      {
        volatile double p = D(vn) * D(vm);
        d[vd] = FromD(b6 ? D(vd) - p : D(vd) + p);
      }
      now++;
      DefD(vd, 9);
      return true;
    case 1:  // VNMLS (b6=0: Fd = -Fd + Fn*Fm) / VNMLA (b6=1: Fd = -Fd - Fn*Fm)
      UseD(vd);
      UseD(vn);
      UseD(vm);
      if (is_fused)
      {
        d[vd] = FromD(std::fma(b6 ? -D(vn) : D(vn), D(vm), -D(vd)));
      }
      else
      {
        volatile double p = D(vn) * D(vm);
        d[vd] = FromD(b6 ? -D(vd) - p : -D(vd) + p);
      }
      now++;
      DefD(vd, 9);
      return true;
    case 2:
      UseD(vn);
      UseD(vm);
      d[vd] = FromD(b6 ? -(D(vn) * D(vm)) : D(vn) * D(vm));
      now++;
      DefD(vd, 9);
      return true;
    case 3:
      UseD(vn);
      UseD(vm);
      d[vd] = FromD(b6 ? D(vn) - D(vm) : D(vn) + D(vm));
      DefD(vd, 8);
      return true;
    case 4:
      if (!b6)
      {
        UseD(vn);
        UseD(vm);
        d[vd] = FromD(D(vn) / D(vm));
        DefD(vd, 33);
        return true;
      }
      break;
    case 7:
    {
      const uint32_t opc2 = vn;
      if (!b6)
        break;
      // Which operands are doubles depends on the instruction.
      const bool from_single = !dbl, integer_source = opc2 == 8, integer_result = opc2 == 13;
      const bool single_result = integer_result || (opc2 == 7 ? dbl : !dbl);
      const bool single_source = integer_source || from_single;
      if (!single_result && Dbit)
        Fail("d16+ in VFP move", insn);
      if (!single_source && Mbit)
        Fail("d16+ in VFP move", insn);
      if (opc2 != 5)
      {
        if (single_source)
          UseS(sm);
        else
          UseD(vm);
      }
      if (opc2 == 0 || opc2 == 1)
      {
        // b7: absolute value (opc2 0) or square root (opc2 1)
        if (opc2 == 1 && b7)
          break;
        if (dbl)
        {
          const uint64_t v = d[vm];
          d[vd] = opc2 == 1 ? v ^ (1ull << 63) : b7 ? v & ~(1ull << 63) : v;
          DefD(vd, 4);
        }
        else
        {
          const uint32_t v = GetS(sm);
          SetS(sd, opc2 == 1 ? v ^ 0x80000000 : b7 ? v & 0x7FFFFFFF : v);
          DefS(sd, 4);
        }
        return true;
      }
      if (opc2 == 4 || opc2 == 5)
      {
        double a, b;
        if (dbl)
        {
          UseD(vd);
          a = D(vd);
          b = opc2 == 5 ? 0.0 : D(vm);
        }
        else
        {
          UseS(sd);
          a = S(sd);
          b = opc2 == 5 ? 0.0 : (double)S(sm);
        }
        if (a != a || b != b)
        {
          fN = false;
          fZ = false;
          fC = true;
          fV = true;
        }
        else if (a == b)
        {
          fN = false;
          fZ = true;
          fC = true;
          fV = false;
        }
        else if (a < b)
        {
          fN = true;
          fZ = false;
          fC = false;
          fV = false;
        }
        else
        {
          fN = false;
          fZ = false;
          fC = true;
          fV = false;
        }
        Def(16, 4);
        return true;
      }
      if (opc2 == 7 && b7)
      {
        if (dbl)
        {
          SetS(sd, FromF((float)D(vm)));
          DefS(sd, 8);
        }
        else
        {
          d[vd] = FromD((double)S(sm));
          DefD(vd, 8);
        }
        return true;
      }
      if (opc2 == 8)  // <- s32 (b7) / u32
      {
        const uint32_t v = GetS(sm);
        if (dbl)
        {
          d[vd] = FromD(b7 ? (double)(int32_t)v : (double)v);
          DefD(vd, 8);
        }
        else
        {
          SetS(sd, FromF(b7 ? (float)(int32_t)v : (float)v));
          DefS(sd, 8);
        }
        return true;
      }
      if (opc2 == 13)  // -> s32, truncating (b7) or rounding
      {
        SetS(sd, (uint32_t)ToInt(dbl ? D(vm) : (double)S(sm), b7));
        DefS(sd, 8);
        return true;
      }
      break;
    }
    }
    Fail("unhandled VFP instruction", insn);
  }

  void Call(uint32_t target)
  {
    calls++;
    if (on_call)
      on_call(target);
    if (r[13] & 7)
      Fail("stack not 8-byte aligned at a call", r[13]);
    if (E)
      Fail("call in big-endian mode");
    const uint32_t saved[8] = {r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11]};
    using Fn = uint64_t (*)(uint32_t, uint32_t, uint32_t, uint32_t);
    const uint64_t result = ((Fn)(uintptr_t)target)(r[0], r[1], r[2], r[3]);
    (void)saved;
    r[0] = (uint32_t)result;
    r[1] = returns_64(target) ? (uint32_t)(result >> 32) : 0xBAD00001;
    r[2] = 0xBAD00002;
    r[3] = 0xBAD00003;
    r[12] = 0xBAD0000C;
    r[15] = r[14];
    r[14] = 0xBAD0000E;
    for (int i = 0; i < 8; i++)
      d[i] = 0x7FF4BAD0BAD0BAD0ull + i;
    N = insns & 1;
    Z = insns & 2;
    C = insns & 4;
    V = insns & 8;
    fN = N;
    fZ = Z;
    fC = C;
    fV = V;
    now += call_cost;
  }
  bool (*returns_64)(uint32_t target) = nullptr;
  void (*on_call)(uint32_t target) = nullptr;

  // Returns false when the code returned to its caller.
  bool Jump(uint32_t target)
  {
    if (target == RETURN_MAGIC)
    {
      r[15] = target;
      return false;
    }
    if (target - (uint32_t)(uintptr_t)code < code_size)
    {
      if (target & 3)
        Fail("jump to an unaligned address", target);
      r[15] = target;
      return true;
    }
    Call(target);
    return true;
  }

  // The CPU's return stack: three entries, for returns without a condition.
  uint32_t returns[3]{};
  int last_return = 0;
  uint64_t good_returns = 0, bad_returns = 0;
  void AddReturn(uint32_t address)
  {
    last_return = (last_return + 1) % 3;
    returns[last_return] = address;
  }
  void ReturnCost(uint32_t target)
  {
    const uint32_t predicted = returns[last_return];
    returns[last_return] = 0;
    last_return = (last_return + 2) % 3;
    branches++;
    taken++;
    (predicted == target ? good_returns : bad_returns)++;
    if (!model)
      return;
    const uint32_t cost = predicted == target ? 4 : 5;
    c_branch += cost;
    now += cost;
  }

  // The costs are those that Dolphin3DS measured on a New 3DS, but for branches that it knows.
  void BranchCost(uint32_t pc, uint32_t target, bool was_taken, bool conditional)
  {
    branches++;
    taken += was_taken;
    if (!model)
      return;
    KnownBranch& entry = known_branches[(pc >> 3) % known_branches.size()];
    const bool is_known = entry.pc == pc;
    const bool leads_back = target < pc;
    const bool predicted = is_known ? entry.state >= 2 : !conditional || leads_back;
    const uint32_t cost = predicted != was_taken ? 5 : was_taken && !is_known ? 3 : 0;
    c_branch += cost;
    now += cost;
    if (!is_known)
      entry = {pc, static_cast<uint8_t>(was_taken ? 2 : 1)};
    else if (was_taken)
      entry.state = std::min(entry.state + 1, 3);
    else
      entry.state = std::max(entry.state - 1, 0);
  }

  bool Step()
  {
    const uint32_t pc = r[15];
    const uint32_t offset = pc - (uint32_t)(uintptr_t)code;
    if (offset >= code_size)
      Fail("pc outside the code region", pc);
    uint32_t insn;
    memcpy(&insn, strict_icache ? visible.data() + offset : code + offset, 4);
    hist_pc[hist] = pc;
    hist_insn[hist] = insn;
    hist = (hist + 1) % HIST;
    insns++;
    if (profile)
      profile(*this, insn);
    this_insn = insn;
    if (model)
    {
      now++;
      const uint32_t place = places.empty() ? pc : places[offset / 4];
      if ((place >> 5) != last_line)
      {
        last_line = place >> 5;
        if (!l1i.Access(place))
        {
          const uint32_t cost = l2.Access(place) ? 18 : 110;
          c_icache += cost;
          now += cost;
        }
      }
    }
    const uint32_t cond = insn >> 28;
    r[15] = pc + 4;
    if ((insn & 0xFFFFFDFF) == 0xF1010000)  // SETEND
    {
      E = insn & (1u << 9);
      setends++;
      return true;
    }
    if ((insn & 0xFF70F000) == 0xF550F000)  // PLD
    {
      const uint32_t rn = (insn >> 16) & 0xF, imm = insn & 0xFFF;
      if (!uses_prefetches)
      {
        now--;
        return true;
      }  // as if it wasn't there
      Use(rn, 1);
      Prefetch(insn & (1u << 23) ? r[rn] + imm : r[rn] - imm);
      return true;
    }
    if (cond != 14)
      Use(16);
    const bool pass = CondPass(cond);
    const bool is_branch = (insn & 0x0E000000) == 0x0A000000;
    const uint32_t branch_target = pc + 8 + ((int32_t)(insn << 8) >> 6);
    if (!pass)
    {
      if (is_branch)
        BranchCost(pc, branch_target, false, true);
      return true;
    }
    if (is_branch)
    {
      if (insn & (1u << 24))
      {
        r[14] = pc + 4;
        AddReturn(pc + 4);
      }
      BranchCost(pc, branch_target, true, cond != 14);
      return Jump(branch_target);
    }
    if ((insn & 0x0C000000) == 0x0C000000)
    {
      if (StepVFP(insn, pc))
        return true;
      Fail("unknown coprocessor instruction", insn);
    }
    if ((insn & 0x0FFFFFF0) == 0x012FFF10 || (insn & 0x0FFFFFF0) == 0x012FFF30)
    {
      const uint32_t target = r[insn & 0xF];
      Use(insn & 0xF, 1);
      if ((insn & 0x0FFFFFF0) == 0x012FFF30)
      {
        r[14] = pc + 4;
        AddReturn(pc + 4);
      }
      else if (cond == 14 && (insn & 0xF) == 14)
      {
        ReturnCost(target);
        return Jump(target);
      }
      now += 5;
      c_branch += 5;
      branches++;
      taken++;
      return Jump(target);
    }
    if ((insn & 0x0FF000F0) == 0x01200070)
      Fail("BKPT", insn);
    if ((insn & 0x0FFF0FF0) == 0x016F0F10)
    {
      const uint32_t v = r[insn & 0xF], rd = (insn >> 12) & 0xF;
      Use(insn & 0xF);
      r[rd] = v ? __builtin_clz(v) : 32;
      Def(rd, 1);
      return true;
    }
    if ((insn & 0x0F800070) == 0x06800030 || (insn & 0x0F800070) == 0x06800070)
    {
      const uint32_t rm = insn & 0xF, v = r[rm], rd = (insn >> 12) & 0xF, m = insn & 0x0FFF0FF0;
      Use(rm, 1);
      if (rm == 15 || rd == 15)
        Fail("pc in a media instruction", insn);
      if (m == 0x06BF0F30)
      {
        r[rd] = __builtin_bswap32(v);
        Def(rd, 2);
        return true;
      }
      if (m == 0x06BF0FB0)
      {
        r[rd] = ((v & 0x00FF00FF) << 8) | ((v >> 8) & 0x00FF00FF);
        Def(rd, 2);
        return true;
      }
      if (m == 0x06FF0FB0)
      {
        r[rd] = (uint32_t)(int32_t)(int16_t)(((v & 0xFF) << 8) | ((v >> 8) & 0xFF));
        Def(rd, 2);
        return true;
      }
      const uint32_t rot = ((insn >> 10) & 3) * 8, x = rot ? (v >> rot) | (v << (32 - rot)) : v;
      const uint32_t mr = insn & 0x0FFF03F0;
      if (mr == 0x068F0070)
      {
        r[rd] = (uint16_t)(int16_t)(int8_t)x | (uint32_t)(uint16_t)(int16_t)(int8_t)(x >> 16) << 16;
        Def(rd, 1);
        return true;
      }
      if (mr == 0x06CF0070)
      {
        r[rd] = x & 0x00FF00FF;
        Def(rd, 1);
        return true;
      }
      if (mr == 0x06AF0070)
      {
        r[rd] = (uint32_t)(int32_t)(int8_t)x;
        Def(rd, 1);
        return true;
      }
      if (mr == 0x06BF0070)
      {
        r[rd] = (uint32_t)(int32_t)(int16_t)x;
        Def(rd, 1);
        return true;
      }
      if (mr == 0x06EF0070)
      {
        r[rd] = x & 0xFF;
        Def(rd, 1);
        return true;
      }
      if (mr == 0x06FF0070)
      {
        r[rd] = x & 0xFFFF;
        Def(rd, 1);
        return true;
      }
      Fail("unknown media instruction", insn);
    }
    if ((insn & 0x0FA00030) == 0x06A00010)  // SSAT / USAT
    {
      const bool is_unsigned = insn & (1u << 22);
      const uint32_t rm = insn & 0xF, rd = (insn >> 12) & 0xF, amount = (insn >> 7) & 31,
                     bits = ((insn >> 16) & 31) + (is_unsigned ? 0 : 1);
      if (rm == 15 || rd == 15)
        Fail("pc in a saturation", insn);
      Use(rm, 1);
      if (insn & 0x40 || amount)
        Fail("saturation with a shift", insn);
      const int64_t v = (int32_t)r[rm],
                    hi = is_unsigned ? (1ll << bits) - 1 : (1ll << (bits - 1)) - 1,
                    lo = is_unsigned ? 0 : -(1ll << (bits - 1));
      r[rd] = (uint32_t)(v > hi ? hi : v < lo ? lo : v);
      Def(rd, 2);
      return true;
    }
    if ((insn & 0x0FF00030) == 0x06800010)  // PKHBT / PKHTB
    {
      const uint32_t rn = (insn >> 16) & 0xF, rd = (insn >> 12) & 0xF, rm = insn & 0xF,
                     amount = (insn >> 7) & 31;
      Use(rn);
      Use(rm, 1);
      if (insn & 0x40)
      {
        const uint32_t v = (uint32_t)((int32_t)r[rm] >> (amount ? amount : 31));
        r[rd] = (r[rn] & 0xFFFF0000) | (v & 0xFFFF);
      }
      else
        r[rd] = (r[rn] & 0xFFFF) | ((r[rm] << amount) & 0xFFFF0000);
      Def(rd, 1);
      return true;
    }
    if ((insn & 0x0FC000F0) == 0x00000090)
    {
      const uint32_t rd = (insn >> 16) & 0xF, rs = (insn >> 8) & 0xF, rm = insn & 0xF,
                     rn = (insn >> 12) & 0xF;
      Use(rm, 1);
      Use(rs, 1);
      uint32_t v = r[rm] * r[rs];
      if (insn & (1u << 21))
      {
        Use(rn);
        v += r[rn];
      }
      r[rd] = v;
      now++;
      Def(rd, 3);
      if (insn & (1u << 20))
      {
        N = v >> 31;
        Z = v == 0;
        now += 3;
        Def(16, 1);
      }
      return true;
    }
    if ((insn & 0x0F8000F0) == 0x00800090)
    {
      const uint32_t hi = (insn >> 16) & 0xF, lo = (insn >> 12) & 0xF, rs = (insn >> 8) & 0xF,
                     rm = insn & 0xF;
      if (insn & (1u << 21))
        Fail("long multiply accumulate", insn);
      if (insn & (1u << 20))
        Fail("long multiply with flags", insn);
      if (hi == lo)
        Fail("long multiply with one destination", insn);
      Use(rm, 1);
      Use(rs, 1);
      const uint64_t v = (insn & (1u << 22)) ?
                             (uint64_t)((int64_t)(int32_t)r[rm] * (int32_t)r[rs]) :
                             (uint64_t)r[rm] * r[rs];
      r[lo] = (uint32_t)v;
      r[hi] = (uint32_t)(v >> 32);
      now += 2;
      Def(lo, 3);
      Def(hi, 3);
      return true;
    }
    if ((insn & 0x0E000090) == 0x00000090 && ((insn >> 5) & 3) != 0)
    {
      const bool P = insn & (1u << 24), U = insn & (1u << 23), I = insn & (1u << 22),
                 W = insn & (1u << 21), L = insn & (1u << 20);
      const uint32_t rn = (insn >> 16) & 0xF, rt = (insn >> 12) & 0xF, sh = (insn >> 5) & 3;
      const uint32_t off = I ? (((insn >> 4) & 0xF0) | (insn & 0xF)) : r[insn & 0xF];
      Use(rn, 1);
      if (!I)
        Use(insn & 0xF, 1);
      const uint32_t base = RegVal(rn), moved = U ? base + off : base - off,
                     addr = P ? moved : base;
      if (rt == 15)
        Fail("pc in a halfword transfer", insn);
      const bool is_pair = !L && sh != 1;
      if (!Reaches(addr, is_pair ? 8 : sh == 2 ? 1 : 2, L || sh == 2))
        return Abort(pc, addr);
      if (L)
      {
        DAccess(addr);
        if (sh == 1)
          r[rt] = LoadH(addr);
        else if (sh == 2)
          r[rt] = (uint32_t)(int32_t)(int8_t)Load<uint8_t>(addr);
        else
          r[rt] = (uint32_t)(int32_t)(int16_t)LoadH(addr);
        Def(rt, 3);
      }
      else
      {
        if (sh != 1)
        {
          if ((rt & 1) || rt == 14)
            Fail("LDRD/STRD with an odd register", insn);
          if (addr & (has_word_aligned_pairs ? 3 : 7))
            return Abort(pc, addr);
          if (!P || W)
            Fail("LDRD/STRD with writeback", insn);
          if (sh == 2)
          {
            DAccess(addr);
            r[rt] = LoadW(addr);
            r[rt + 1] = LoadW(addr + 4);
            Def(rt, 3);
            Def(rt + 1, 3);
          }
          else
          {
            Use(rt);
            Use(rt + 1);
            DAccess(addr);
            StoreW(addr, r[rt]);
            StoreW(addr + 4, r[rt + 1]);
          }
          return true;
        }
        Use(rt);
        DAccess(addr);
        StoreH(addr, (uint16_t)r[rt]);
      }
      if (!P || W)
      {
        if (rn == rt)
          Fail("writeback to the data register", insn);
        r[rn] = moved;
        Def(rn, 1);
      }
      return true;
    }
    if ((insn & 0x0E000000) == 0x08000000)
    {
      const bool P = insn & (1u << 24), U = insn & (1u << 23), W = insn & (1u << 21),
                 L = insn & (1u << 20);
      const uint32_t rn = (insn >> 16) & 0xF, list = insn & 0xFFFF,
                     count = __builtin_popcount(list), base = r[rn];
      uint32_t a = U ? (P ? base + 4 : base) : (P ? base - 4 * count : base - 4 * count + 4);
      if (a & 3)
        Fail("unaligned LDM/STM", a);
      Use(rn, 1);
      bool load_pc = false;
      uint32_t new_pc = 0, n = 0;
      for (int i = 0; i < 16; i++)
      {
        if (!(list & (1u << i)))
          continue;
        DAccess(a);
        if (L)
        {
          const uint32_t v = LoadW(a);
          if (i == 15)
          {
            load_pc = true;
            new_pc = v;
          }
          else
          {
            if (i == 13)
              Fail("sp in LDM");
            r[i] = v;
            Def(i, 3 + n / 2);
          }
        }
        else
        {
          Use(i);
          StoreW(a, RegVal(i));
        }
        a += 4;
        n++;
      }
      now += (count + 1) / 2 - (count ? 1 : 0);
      if (W && !(L && (list & (1u << rn))))
      {
        r[rn] = U ? base + 4 * count : base - 4 * count;
        Def(rn, 1);
      }
      if (load_pc && cond == 14 && rn == 13)
      {
        ReturnCost(new_pc);
        return Jump(new_pc);
      }
      if (load_pc)
      {
        now += 5;
        c_branch += 5;
        return Jump(new_pc);
      }
      return true;
    }
    if ((insn & 0x0C000000) == 0x04000000)
    {
      const bool I = insn & (1u << 25), P = insn & (1u << 24), U = insn & (1u << 23),
                 B = insn & (1u << 22), W = insn & (1u << 21), L = insn & (1u << 20);
      const uint32_t rn = (insn >> 16) & 0xF, rt = (insn >> 12) & 0xF;
      if (I && (insn & 0x10))
        Fail("media instruction", insn);
      uint32_t off = insn & 0xFFF;
      Use(rn, 1);
      if (I)
      {
        const uint32_t amount = (insn >> 7) & 0x1F, type = (insn >> 5) & 3, rm = insn & 0xF;
        Use(rm, 1);
        if (rm == 15)
          Fail("pc as index", insn);
        const uint32_t v = r[rm];
        if (amount == 0 && type != 0)
          Fail("index shift by 32 or RRX", insn);
        switch (type)
        {
        case 0:
          off = v << amount;
          break;
        case 1:
          off = v >> amount;
          break;
        case 2:
          off = (uint32_t)((int32_t)v >> amount);
          break;
        default:
          off = (v >> amount) | (v << (32 - amount));
          break;
        }
        if (amount && !(type == 0 && amount == 2))
          now++;  // only LSL #2 is free
      }
      const uint32_t base = RegVal(rn), moved = U ? base + off : base - off,
                     addr = P ? moved : base;
      if (!P && W)
        Fail("LDRT/STRT", insn);
      if (!Reaches(addr, B ? 1 : 4, L))
        return Abort(pc, addr);
      if (L)
      {
        DAccess(addr);
        const uint32_t v = B ? Load<uint8_t>(addr) : LoadW(addr);
        if (!P || W)
        {
          if (rn == rt)
            Fail("writeback to the data register", insn);
          r[rn] = moved;
          Def(rn, 1);
        }
        if (rt == 15)
        {
          if (B)
            Fail("ldrb pc");
          now += 8;
          c_branch += 8;
          branches++;
          taken++;
          return Jump(v);
        }
        if (rt == 13 && (B || (v & 7) != 0))
          Fail("ldr sp", v);
        r[rt] = v;
        Def(rt, 3);
      }
      else
      {
        if (rt == 15)
          Fail("str pc", insn);
        Use(rt);
        DAccess(addr);
        if (B)
          Store<uint8_t>(addr, (uint8_t)r[rt]);
        else
          StoreW(addr, r[rt]);
        if (!P || W)
        {
          if (rn == rt)
            Fail("writeback to the data register", insn);
          r[rn] = moved;
          Def(rn, 1);
        }
      }
      return true;
    }
    if ((insn & 0x0C000000) == 0)
    {
      const uint32_t opcode = (insn >> 21) & 0xF, rn = (insn >> 16) & 0xF, rd = (insn >> 12) & 0xF;
      const bool S = insn & (1u << 20);
      if (!S && opcode >= 8 && opcode <= 11)
        Fail("unknown instruction", insn);
      if ((insn & 0x02000090) == 0x00000090)
        Fail("unknown multiply/extra encoding", insn);
      const bool saveC = C, saveV = V;
      bool shc;
      const uint32_t op2 = Shifter(insn, shc);
      const bool unary = opcode == 13 || opcode == 15;
      if (!unary)
        Use(rn);
      if ((opcode >= 5 && opcode <= 7))
        Use(16);
      const uint32_t a = RegVal(rn);
      uint32_t res = 0;
      bool logical = false, write = true;
      switch (opcode)
      {
      case 0:
        res = a & op2;
        logical = true;
        break;
      case 1:
        res = a ^ op2;
        logical = true;
        break;
      case 2:
        AddFlags(a, ~op2, 1, res);
        break;
      case 3:
        AddFlags(op2, ~a, 1, res);
        break;
      case 4:
        AddFlags(a, op2, 0, res);
        break;
      case 5:
        AddFlags(a, op2, saveC, res);
        break;
      case 6:
        AddFlags(a, ~op2, saveC, res);
        break;
      case 7:
        AddFlags(op2, ~a, saveC, res);
        break;
      case 8:
        res = a & op2;
        logical = true;
        write = false;
        break;
      case 9:
        res = a ^ op2;
        logical = true;
        write = false;
        break;
      case 10:
        AddFlags(a, ~op2, 1, res);
        write = false;
        break;
      case 11:
        AddFlags(a, op2, 0, res);
        write = false;
        break;
      case 12:
        res = a | op2;
        logical = true;
        break;
      case 13:
        res = op2;
        logical = true;
        break;
      case 14:
        res = a & ~op2;
        logical = true;
        break;
      case 15:
        res = ~op2;
        logical = true;
        break;
      }
      if (S)
      {
        N = res >> 31;
        Z = res == 0;
        if (logical)
        {
          C = shc;
          V = saveV;
        }
        Def(16, 1);
      }
      else
      {
        C = saveC;
        V = saveV;
      }
      if (write)
      {
        if (rd == 15)
        {
          if (S)
            Fail("movs pc", insn);
          now += 5;
          c_branch += 5;
          branches++;
          taken++;
          return Jump(res);
        }
        r[rd] = res;
        Def(rd, 1);
      }
      return true;
    }
    Fail("unknown instruction", insn);
  }

  void Run(uint32_t entry)
  {
    entries++;
    r[15] = entry;
    r[14] = RETURN_MAGIC;
    const uint32_t sp = r[13];
    const uint32_t keep[8] = {r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11]};
    uint64_t keep_d[8];
    for (int i = 0; i < 8; i++)
      keep_d[i] = d[8 + i] = 0x4008123456780000ull + i;
    while (Step())
    {
    }
    if (E)
      Fail("left in big-endian mode");
    if (r[13] != sp)
      Fail("stack pointer not restored", r[13]);
    for (int i = 0; i < 8; i++)
    {
      if (r[4 + i] != keep[i])
        Fail("callee-saved register not restored", 4 + i);
      if (d[8 + i] != keep_d[i])
        Fail("callee-saved VFP register not restored", 8 + i);
    }
    cycles = now;
  }
};

inline void ArmSimulator::Fail(const char* what, uint32_t v)
{
  if (on_fail)
    on_fail(*this, what, v);
  fprintf(stderr, "ARM simulator: %s (%08x)\n", what, v);
  abort();
}
