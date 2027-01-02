// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Random programs: compared like the compiled ones, but with the instructions compilers don't use,
// and run with several different register contents per compiled block. Included by harness.cpp.
#include <sys/wait.h>

namespace Fuzz
{
static constexpr u32 CODE = 0x80004000, WINDOW = 0x80010000, WINDOW2 = 0x90010000;
static constexpr u32 INT_MID = 0x10000, FP_MID = 0x30000, SNAP = 0x50000;
static constexpr u32 L1_SNAP = 0x4000;  // of the locked cache
static constexpr u32 NOP = 0x60000000;
// case, cases run, differences ignored, wrong programs, blocks compiled, blocks used again
static int* g_shared = nullptr;
static constexpr u32 ALIGNMENT_NOTE = 0x1C;  // not 0 after an alignment exception
static bool g_is_misaligned = false;         // had one in the interpreter
// An interrupt waits for the program to turn interrupts on: with both, it has to come right there.
static const bool g_pending_interrupt = getenv("PENDING") != nullptr;

struct Rng
{
  std::mt19937 g;
  explicit Rng(u32 seed) : g(seed) {}
  u32 U(u32 n) { return g() % n; }
  u32 R(u32 lo, u32 hi) { return lo + U(hi - lo + 1); }
  bool P(u32 percent) { return U(100) < percent; }
  template <typename T, size_t N>
  T Pick(const T (&a)[N])
  {
    return a[U(N)];
  }
};

static u32 D(u32 op, u32 rt, u32 ra, u32 imm)
{
  return op << 26 | rt << 21 | ra << 16 | (imm & 0xFFFF);
}
static u32 X(u32 op, u32 rt, u32 ra, u32 rb, u32 xo, u32 rc = 0)
{
  return op << 26 | rt << 21 | ra << 16 | rb << 11 | xo << 1 | rc;
}
static u32 A(u32 op, u32 rt, u32 ra, u32 rb, u32 rc_, u32 xo, u32 rc = 0)
{
  return op << 26 | rt << 21 | ra << 16 | rb << 11 | rc_ << 6 | xo << 1 | rc;
}
static u32 Spr(u32 xo, u32 rt, u32 spr)
{
  return X(31, rt, spr & 31, spr >> 5, xo);
}

struct Gen
{
  Rng& r;
  bool bits;      // arbitrary bit patterns: only moves of FP values
  bool specials;  // exceptions, MSR changes and so on
  bool fp_only = false, int_only = false;
  std::vector<u32> code;
  std::set<size_t> needed;                    // instructions that the program is wrong without
  std::vector<std::pair<size_t, u32>> calls;  // bl to function n
  struct Function
  {
    std::vector<u32> code;
    std::set<size_t> needed;
    std::vector<std::pair<size_t, u32>> calls;
  };
  std::vector<Function> functions;
  int loop_depth = 0;
  std::vector<std::vector<size_t>> breaks;  // branches to the end of each loop we're in
  bool in_function = false;
  u32 callees = 3;               // the functions that the code may call: those before this one
  u32 frame = 0;                 // the size of the current function's stack frame
  u32 odd_offset = 0;            // of r17
  std::array<s32, 2> globals{};  // how far r2 and r13 point behind what the program uses there
  bool abi =
      getenv("ABI") &&
      atoi(getenv("ABI")) != 0;  // like compiled code, don't use what functions leave undefined
  u32 skips =
      getenv("SKIPS") ? atoi(getenv("SKIPS")) : 0;  // percent of the items: groups of short skips
  u32 system =
      getenv("SYSTEM") ? atoi(getenv("SYSTEM")) : 0;  // the same: groups of system instructions
  u32 arrays = getenv("ARRAYS") ? atoi(getenv("ARRAYS")) : 0;  // the same: accesses to arrays
  u32 frames =
      getenv("FRAMES") ? atoi(getenv("FRAMES")) : 0;  // percent of the functions: with stack frames
  u32 reserved = 0;  // registers that only the group of instructions being made changes
  // For what was added later, so that each seed still gives the same program otherwise.
  Rng more{Rng(r).g() ^ 0x5EED};
  // Compilers put into r0 what's needed only once: half of the programs use it a lot.
  bool likes_r0 = more.P(50);

  Gen(Rng& rng) : r(rng) {}
  void E(u32 x) { code.push_back(x); }
  static constexpr u32 FREE[] = {0, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 22, 23, 24, 25, 26, 27};
  u32 Free()
  {
    u32 g;
    do
    {
      g = r.P(60) ? r.R(3, 8) : r.Pick(FREE);
    } while ((reserved >> g & 1) != 0);
    return likes_r0 && (reserved & 1) == 0 && more.P(25) ? 0 : g;
  }
  u32 Src() { return r.P(75) ? Free() : r.U(32); }
  u32 F() { return r.P(60) ? r.U(8) : r.U(32); }
  u32 IntPointer()
  {
    static constexpr u32 a[] = {1, 13, 14, 16, 16, 19, 17};
    const u32 p = r.Pick(a);
    // Functions leave the frames of others alone (see LocalVariable).
    return p == 1 && in_function && frames != 0 ? 13 : p;
  }
  u32 FpPointer()
  {
    static constexpr u32 a[] = {2, 15, 15, 18, 18, 20};
    return r.Pick(a);
  }
  bool Moves(u32 p) { return p == 14 || p == 19 || p == 15 || p == 18; }
  s32 Disp(u32 pointer, u32 align)
  {
    s32 d = r.P(85) ? (s32)r.U(256) - 128 : (s32)r.U(0x1000) - 0x800;
    d &= ~(s32)(align - 1);
    if (pointer == 17 && align > 1)
      d -= odd_offset;
    if (pointer == 2 || pointer == 13)
      d -= globals[pointer == 13];
    return d;
  }

  // After a single instruction was made: now and then, one of its registers gets a copy of another
  // one first, or what's a bit further on. The JIT may then have both in the same ARM register.
  void AddCopy(size_t start)
  {
    if (code.size() != start + 1)
      return;
    const u32 inst = code.back(), op = inst >> 26, xo = inst >> 1 & 0x3FF;
    // Those that store a register and change another one: stwu and the like.
    const bool stores_and_adds =
        op == 37 || op == 39 || op == 45 || (op == 31 && (xo == 183 || xo == 247 || xo == 439));
    if (!more.P(stores_and_adds ? 60 : 20))
      return;
    if (!((op >= 7 && op <= 15) || (op >= 20 && op <= 29) || op == 31 || (op >= 32 && op <= 45)))
      return;
    const u32 registers[] = {inst >> 21 & 31, inst >> 16 & 31, inst >> 11 & 31};
    const u32 count = op == 31 ? 3 : 2;
    const u32 to = registers[more.U(count)], from = registers[more.U(count)];
    if (to == from || std::find(std::begin(FREE), std::end(FREE), to) == std::end(FREE) ||
        (reserved >> to & 1) != 0)
    {
      return;
    }
    if (from != 0 && more.P(30))
      code.back() = D(14, to, from, (more.U(16) - 8) * 4);  // addi
    else
      code.back() = X(31, from, to, from, 444);  // mr
    E(inst);
    // Nothing needs the copy after this.
    if (more.P(40))
      E(D(14, to, 0, more.U(64)));
  }

  void Integer()
  {
    const size_t start = code.size();
    AnyInteger();
    AddCopy(start);
  }
  void IntegerMemory()
  {
    const size_t start = code.size();
    AnyIntegerMemory();
    AddCopy(start);
  }
  void Simple()
  {
    const size_t start = code.size();
    AnySimple();
    AddCopy(start);
  }

  void AnyInteger()
  {
    const u32 d = Free(), a = Src(), b = Src(), rc = r.P(20);
    const u32 imm = r.P(50) ? r.U(64) - 32 : r.g();
    switch (r.U(34))
    {
    case 0:
    case 1:
      E(D(14, d, r.P(20) ? 0 : a, imm));
      break;  // addi
    case 2:
      E(D(15, d, r.P(60) ? 0 : a, imm));
      break;  // addis
    case 3:
      E(D(12 + r.U(2), d, a, imm));
      break;  // addic, addic.
    case 4:
      E(D(8, d, a, imm));
      break;  // subfic
    case 5:
      E(D(7, d, a, imm));
      break;  // mulli
    case 6:
      E(D(24 + r.U(4), a, d, imm));
      break;  // ori, oris, xori, xoris
    case 7:
      E(D(28 + r.U(2), a, d, imm));
      break;  // andi., andis.
    case 8:
    case 9:
      E(D(10 + r.U(2), r.U(8) << 2, a, imm));
      break;  // cmpli, cmpi
    case 10:
      E(X(31, r.U(8) << 2, a, b, r.P(50) ? 0 : 32));
      break;  // cmp, cmpl
    case 11:
    case 12:
    case 13:
    {
      static constexpr u32 xos[] = {266, 40, 10, 8,   138, 136, 235, 491,
                                    459, 75, 11, 104, 202, 200, 234, 232};
      u32 xo = r.Pick(xos);
      const bool one = xo == 104 || xo == 202 || xo == 200 || xo == 234 || xo == 232;
      const bool can_oe = xo != 75 && xo != 11;
      if (can_oe && r.P(specials ? 12 : 1))
        xo |= 512;
      E(X(31, d, a, one ? 0 : b, xo, rc));
      break;
    }
    case 14:
    case 15:
    case 16:
    {
      static constexpr u32 xos[] = {28, 60, 444, 412, 316, 124, 476, 284, 24, 536, 792};
      E(X(31, a, d, r.P(15) ? a : b, r.Pick(xos), rc));
      break;
    }
    case 17:
      E(X(31, a, d, r.U(32), 824, rc));
      break;  // srawi
    case 18:
    {
      static constexpr u32 xos[] = {26, 922, 954};
      E(X(31, a, d, 0, r.Pick(xos), rc));
      break;
    }
    case 19:
    case 20:
    case 21:
      E(21u << 26 | a << 21 | d << 16 | r.U(32) << 11 | r.U(32) << 6 | r.U(32) << 1 | rc);
      break;
    case 22:
      E(20u << 26 | a << 21 | d << 16 | r.U(32) << 11 | r.U(32) << 6 | r.U(32) << 1 | rc);
      break;
    case 23:
      E(23u << 26 | a << 21 | d << 16 | b << 11 | r.U(32) << 6 | r.U(32) << 1 | rc);
      break;
    case 24:
    {
      static constexpr u32 xos[] = {257, 129, 289, 225, 33, 449, 417, 193};
      E(X(19, r.U(32), r.U(32), r.U(32), r.Pick(xos)));
      break;
    }
    case 25:
      E(X(19, r.U(8) << 2, r.U(8) << 2, 0, 0));
      break;  // mcrf
    case 26:
      E(X(31, d, 0, 0, 19));
      break;  // mfcr
    case 27:
      E(31u << 26 | a << 21 | r.U(256) << 12 | 144 << 1);
      break;  // mtcrf
    case 28:
    {
      static constexpr u32 sprs[] = {8, 9, 1, 272, 273, 274, 275, 912, 919};
      E(Spr(339, d, r.Pick(sprs)));
      break;
    }
    case 29:
    {
      static constexpr u32 sprs[] = {272, 273, 274, 275};
      const u32 spr = r.P(15) && specials ? 1 : r.Pick(sprs);
      if (spr == 1)
      {
        E(D(15, 12, 0, r.U(8) << 13));
        E(D(24, 12, 12, r.U(128)));
        E(Spr(467, 12, 1));
      }
      else
        E(Spr(467, a, spr));
      break;
    }
    case 30:
      if (!in_function && r.P(50))
        E(Spr(467, a, 8));
      else
        E(X(31, d, 12, 8, 371));
      break;  // mtlr, mftb
    case 31:
      if (loop_depth == 0)
        E(Spr(467, a, 9));
      break;  // mtctr
    case 32:
      if (specials)
        E(X(31, r.U(8) << 2, 0, 0, 512));
      break;  // mcrxr
    case 33:  // an address, moved
    {
      static constexpr u32 moving[] = {14, 19};
      static constexpr u32 moving_fp[] = {15, 18};
      const u32 p = r.P(50) ? r.Pick(moving) : r.Pick(moving_fp);
      if (r.P(70))
        E(D(14, p, p, (r.U(64) - 32) * 4));
      else
      {
        const u32 from = p == 14 ? 19 : p == 19 ? 14 : p == 15 ? 18 : 15;
        E(X(31, from, p, from, 444));
      }  // mr
      break;
    }
    }
  }

  void LocalVariable()
  {
    const s32 offset = 8 + r.U((frame - 8) / 4) * 4;
    E(r.P(50) ? D(36, Src(), 1, offset) : D(32, Free(), 1, offset));
  }

  void AnyIntegerMemory()
  {
    if (frame != 0 && r.P(20))
    {
      LocalVariable();
      return;
    }
    const u32 p = IntPointer(), d = Free(), s = Src();
    const bool move = Moves(p) && r.P(35);
    if (r.P(25))
    {
      // r21 is a small index (a multiple of 4)
      static constexpr u32 loads[] = {23, 87, 279, 343, 534, 790};
      static constexpr u32 updates[] = {55, 119, 311, 375};
      static constexpr u32 stores[] = {151, 215, 407, 662, 918};
      static constexpr u32 store_updates[] = {183, 247, 439};
      switch (r.U(4))
      {
      case 0:
        E(X(31, d, p, 21, r.Pick(loads)));
        break;
      case 1:
        E(X(31, d, p, 21, r.Pick(move ? updates : updates) & (move ? ~0u : ~0u)));
        if (!move)
          code.back() = X(31, d, p, 21, r.Pick(loads));
        break;
      case 2:
        E(X(31, s, p, 21, r.Pick(stores)));
        break;
      case 3:
        E(move ? X(31, s, p, 21, r.Pick(store_updates)) : X(31, s, p, 21, r.Pick(stores)));
        break;
      }
      return;
    }
    switch (r.U(16))
    {
    default:
    {
      static constexpr u32 loads[] = {32, 34, 40, 42};
      static constexpr u32 stores[] = {36, 38, 44};
      const bool store = r.P(50);
      const u32 op = store ? r.Pick(stores) : r.Pick(loads);
      s32 disp = Disp(p, r.P(80) ? 4 : 1);
      if (move)
        disp = (s32)(r.U(16) - 8) * 4;
      E(D(op + (move ? 1 : 0), store ? s : d, p, disp));
      break;
    }
    case 12:
      E(D(47, r.R(22, 31), p, Disp(p, 4)));
      break;  // stmw
    case 13:  // lmw into free registers only: none
      E(D(47, r.R(27, 31), p, Disp(p, 4) & 0x1FF));
      E(D(32, d, p, Disp(p, 4)));
      break;
    case 14:
    {
      static constexpr u32 xos[] = {1014, 86, 54, 278, 246, 982};
      E(X(31, 0, p, 21, r.Pick(xos)));  // dcbz, dcbf, dcbst, dcbt, dcbtst, icbi
      break;
    }
    case 15:
      if (r.P(50) && p != 17)
      {
        E(X(31, d, 0, p, 20));
        if (r.P(80))
          E(X(31, s, 0, p, 150, 1));
      }  // lwarx, stwcx.
      else
      {
        static constexpr u32 xos[] = {598, 854};
        E(r.P(30) ? X(19, 0, 0, 0, 150) : X(31, 0, 0, 0, r.Pick(xos)));
      }
      break;
    }
  }

  void FloatMemory()
  {
    const u32 p = FpPointer();
    const u32 f = F();
    const bool move = Moves(p) && r.P(35);
    const bool store = r.P(45);
    const bool dbl = r.P(30);
    const u32 index = 21;
    const u32 align = 4;
    if (r.P(20) && p != 17)
    {
      const u32 xo = store ? (r.P(10) ? 983 : dbl ? 727 : 663) : (dbl ? 599 : 535);
      E(X(31, f, p, index, xo == 983 || !move ? xo : xo + 32));
      return;
    }
    const s32 disp = move ? (s32)(r.U(16) - 8) * 4 : Disp(p, align);
    E(D((store ? 52 : 48) + (dbl ? 2 : 0) + (move ? 1 : 0), f, p, disp));
  }

  void Quantized()
  {
    const bool integer_type = r.P(50);
    const u32 gqr = r.U(4) + (integer_type ? 4 : 0);
    const u32 p = integer_type ? IntPointer() : FpPointer();
    const bool move = Moves(p) && r.P(40);
    const u32 f = F(), w = r.P(25);
    const bool store = r.P(45);
    if (r.P(20) && p != 17)
    {
      E(4u << 26 | f << 21 | p << 16 | 21 << 11 | w << 10 | gqr << 7 |
        (store ? 7 : 6) + (move ? 32 : 0) << 1);
      return;
    }
    s32 disp = move ? (s32)(r.U(16) - 8) * 4 : Disp(p, 4);
    disp = std::max(-2048, std::min(2044, disp));
    E((store ? 60u : 56u) + (move ? 1 : 0) << 26 | f << 21 | p << 16 | w << 15 | gqr << 12 |
      (disp & 0xFFF));
  }

  void Float()
  {
    const u32 d = F(), a = F(), b = F(), c = F();
    if (bits)
    {
      static constexpr u32 moves[] = {40, 72, 72, 136, 264};
      static constexpr u32 merges[] = {528, 560, 592, 624};
      switch (r.U(3))
      {
      case 0:
        E(X(63, d, 0, b, r.Pick(moves)));
        break;
      case 1:
        E(X(4, d, 0, b, r.Pick(moves)));
        break;
      case 2:
        E(X(4, d, a, b, r.Pick(merges)));
        break;
      }
      return;
    }
    static constexpr u32 ariths[] = {18, 20, 21, 25, 28, 29, 30, 31};
    switch (r.U(16))
    {
    case 0:
    case 1:
    case 2:
    {
      const u32 xo = r.Pick(ariths);
      E(A(59, d, a, xo == 25 ? 0 : b, xo == 18 || xo == 20 || xo == 21 ? 0 : c, xo));
      break;
    }
    case 3:
    case 4:
    {
      const u32 xo = r.Pick(ariths);
      E(A(63, d, a, xo == 25 ? 0 : b, xo == 18 || xo == 20 || xo == 21 ? 0 : c, xo));
      break;
    }
    case 5:
    case 6:
    case 7:
    {
      const u32 xo = r.Pick(ariths);
      E(A(4, d, a, xo == 25 ? 0 : b, xo == 18 || xo == 20 || xo == 21 ? 0 : c, xo));
      break;
    }
    case 8:
    {
      static constexpr u32 xos[] = {10, 11, 12, 13, 14, 15};
      const u32 xo = r.Pick(xos);
      E(A(4, d, a, xo == 12 || xo == 13 ? 0 : b, c, xo));
      break;
    }
    case 9:
    {
      static constexpr u32 moves[] = {40, 72, 72, 136, 264};
      E(X(r.P(50) ? 63 : 4, d, 0, b, r.Pick(moves)));
      break;
    }
    case 10:
    {
      static constexpr u32 merges[] = {528, 560, 592, 624};
      E(X(4, d, a, b, r.Pick(merges)));
      break;
    }
    case 11:
      E(X(63, r.U(8) << 2, a, b, r.P(50) ? 0 : 32));
      break;
    case 12:
    {
      static constexpr u32 xos[] = {0, 32, 64, 96};
      E(X(4, r.U(8) << 2, a, b, r.Pick(xos)));
      break;
    }
    case 13:
      E(A(r.P(50) ? 63 : 4, d, a, b, c, 23));
      break;  // fsel, ps_sel
    case 14:
      switch (r.U(6))
      {
      case 0:
      case 1:
        E(X(63, d, 0, b, 12));
        break;  // frsp
      case 2:
        E(X(63, d, 0, b, 15));
        E(X(31, d, IntPointer() == 17 ? 14 : 14, 21, 983));
        break;  // fctiwz, stfiwx
      case 3:
        E(X(63, d, 0, b, 14));
        E(X(31, d, 14, 21, 983));
        break;  // fctiw
      case 4:
        E(A(r.P(50) ? 59 : 4, d, 0, b, 0, 24));
        break;  // fres, ps_res
      case 5:
        E(A(r.P(50) ? 63 : 4, d, 0, b, 0, 26));
        break;  // frsqrte, ps_rsqrte
      }
      break;
    case 15:
      if (specials && r.P(20))
        E(X(63, d, 0, 0, 583));  // mffs
      else
        E(A(59, d, a, b, c, 29));
      break;
    }
  }

  void GatherPipe()
  {
    const u32 n = r.R(1, 12);
    const u32 base = r.P(50) ? 30 : 31;
    const s32 off = base == 30 ? -0x8000 : 0;
    for (u32 i = 0; i < n; ++i)
      switch (r.U(6))
      {
      case 0:
        E(D(36, Src(), base, off));
        break;
      case 1:
        E(D(38, Src(), base, off));
        break;
      case 2:
        E(D(44, Src(), base, off));
        break;
      case 3:
        E(D(52, F(), base, off));
        break;
      case 4:
        if (base == 31)
          E(60u << 26 | F() << 21 | base << 16 | r.U(2) << 15 | r.U(8) << 12);
        break;
      case 5:
        E(D(54, F(), base, off));
        break;
      }
  }

  void Special()
  {
    switch (r.U(9))
    {
    case 0:  // MSR changes: FP or EE off or on
    {
      static constexpr u32 values[] = {0xA032, 0x2032, 0x8032, 0xA032, 0xA032};
      E(D(24, 0, 12, 0));
      code.pop_back();
      E(D(15, 12, 0, 0));
      E(D(24, 12, 12, r.Pick(values)));
      E(X(31, 12, 0, 0, 146));
      break;
    }
    case 1:
      E(X(31, Free(), 0, 0, 83));
      break;  // mfmsr
    case 2:
      if (r.P(20))
        E(0x44000002);
      break;  // sc
    case 3:
      E(X(31, r.U(32), Src(), Src(), 4) & (r.P(50) ? ~0u : ~(31u << 21)));
      break;  // tw
    case 4:
      E(D(3, r.P(30) ? r.U(32) : 0, Src(), r.g()));
      break;  // twi
    case 5:   // self-modifying code
    {
      const u32 slot = CODE + ((u32)code.size() + (in_function ? 0 : 0) + 9) * 4;
      if (in_function)
        break;
      const u32 insn = D(14, 10, 10, r.U(256));
      E(D(15, 12, 0, insn >> 16));
      E(D(24, 12, 12, insn));
      E(loop_depth ? X(31, 12, 12, 29 - (loop_depth - 1), 266) : NOP);
      E(D(15, 11, 0, slot >> 16));
      E(D(24, 11, 11, slot));
      E(D(36, 12, 11, 0));
      E(X(31, 0, 0, 11, 54));
      E(X(31, 0, 0, 11, 982));
      E(X(19, 0, 0, 0, 150));
      E(D(14, 10, 10, 1));  // the slot
      break;
    }
    case 6:  // rfi to the next instruction
      if (g_irq_period || g_pending_interrupt || in_function)
        break;
      {
        const u32 next = CODE + ((u32)code.size() + 7) * 4;
        E(D(15, 12, 0, next >> 16));
        E(D(24, 12, 12, next));
        E(Spr(467, 12, 26));
        E(D(15, 12, 0, 0));
        E(D(24, 12, 12, 0xA032));
        E(Spr(467, 12, 27));
        E(0x4C000064);
      }
      break;
    case 7:  // a new GQR value
    {
      const u32 gqr = r.U(8);
      const u32 value = RandomGqr(r, gqr, bits);
      E(D(15, 12, 0, value >> 16));
      E(D(24, 12, 12, value));
      E(Spr(467, 12, 912 + gqr));
      break;
    }
    case 8:  // r2 or r13 somewhere else (and back)
    {
      const u32 reg = r.P(50) ? 2 : 13;
      E(D(14, reg, reg, (r.U(64) - 32) * 4));
      break;
    }
    }
  }

  static u32 RandomGqr(Rng& r, u32 index, bool bits)
  {
    static constexpr u32 types[] = {4, 5, 6, 7};
    const bool integer = index >= 4;
    const auto type = [&] { return integer ? r.Pick(types) : 0u; };
    const auto scale = [&]() -> u32 {
      return !integer && r.P(80) ? 0 : r.P(70) ? r.U(16) : r.P(50) ? 48 + r.U(16) : r.U(64);
    };
    return type() | scale() << 8 | type() << 16 | scale() << 24;
  }

  // One of the instructions that JitArm11::CanRunConditionally accepts (mostly).
  void AnySimple()
  {
    const u32 d = Free(), a = r.P(25) ? d : Src(), b = Src();
    const u32 imm = r.P(60) ? r.U(64) - 32 : r.g();
    switch (r.U(18))
    {
    case 0:
    case 1:
    case 2:
    case 3:
      E(D(14, d, 0, imm));
      break;  // li
    case 4:
      E(D(14, d, a, imm));
      break;  // addi
    case 5:
      E(D(15, d, r.P(60) ? 0 : a, imm));
      break;  // addis
    case 6:
      E(D(7, d, a, imm));
      break;  // mulli
    case 7:
    case 8:
      E(r.P(5) ? NOP : D(24 + r.U(4), a, d, imm));
      break;  // ori, oris, xori, xoris
    case 9:
      E(20u << 26 | a << 21 | d << 16 | r.U(32) << 11 | r.U(32) << 6 | r.U(32) << 1);
      break;
    case 10:
      E(21u << 26 | a << 21 | d << 16 | r.U(32) << 11 | r.U(32) << 6 | r.U(32) << 1);
      break;
    case 11:
    case 12:
    {
      static constexpr u32 xos[] = {266, 40, 235, 104};
      const u32 xo = r.Pick(xos);
      E(X(31, d, a, xo == 104 ? 0 : b, xo));
      break;
    }
    case 13:
    {
      static constexpr u32 xos[] = {28, 60, 444, 412, 316, 124, 476, 284, 24, 536};
      E(X(31, a, d, r.P(15) ? a : b, r.Pick(xos)));
      break;
    }
    case 14:
    {
      static constexpr u32 xos[] = {26, 922, 954};
      E(X(31, a, d, 0, r.Pick(xos)));
      break;
    }
    case 15:
      E(X(31, a, d, a, 444));
      break;  // mr
    case 16:
    {
      static constexpr u32 moving[] = {14, 19, 15, 18};
      const u32 p = r.Pick(moving);
      E(D(14, p, p, (r.U(64) - 32) * 4));
      break;
    }
    case 17:
    {
      static constexpr u32 moving[] = {14, 19, 15, 18};
      const u32 p = r.Pick(moving), from = p == 14 ? 19 : p == 19 ? 14 : p == 15 ? 18 : 15;
      E(X(31, from, p, from, 444));
      break;
    }
    }
  }

  // Any instruction, or none.
  void Something()
  {
    switch (r.U(5))
    {
    case 0:
      if (!fp_only)
        Integer();
      break;
    case 1:
      IntegerMemory();
      break;
    case 2:
      if (!int_only)
        FloatMemory();
      break;
    case 3:
      if (!int_only && !bits)
        Float();
      break;
    case 4:
      Simple();
      break;
    }
  }

  // One to four compares, then the branches that test them, each over a few simple instructions,
  // some with an else part; and other things in between.
  void ShortSkips()
  {
    u32 fields[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    std::shuffle(std::begin(fields), std::end(fields), r.g);
    const u32 count = r.R(1, 4);
    const auto between = [&] {
      for (u32 n = r.P(50) ? r.U(3) : 0; n > 0; --n)
        Something();
    };
    for (u32 i = 0; i < count; ++i)
    {
      const u32 field = fields[i] << 2;
      if (field == 0 && r.P(50))
      {
        static constexpr u32 xos[] = {266, 40, 235};
        E(X(31, Free(), Src(), Src(), r.Pick(xos), 1));
      }
      else if (!bits && !int_only && r.P(25))
        E(X(63, field, F(), F(), r.P(50) ? 0 : 32));
      else
        E(r.P(50) ? D(10 + r.U(2), field, Src(), r.U(64) - 32) :
                    X(31, field, Src(), Src(), r.P(50) ? 0 : 32));
      between();
    }
    if (r.P(30))
      std::shuffle(fields, fields + count, r.g);
    for (u32 i = 0; i < count; ++i)
    {
      const u32 bi = fields[i] * 4 + r.U(r.P(90) ? 3 : 4);
      const size_t at = code.size();
      E(0);
      const bool with_else = r.P(30);
      for (u32 n = with_else && r.P(10) ? 0 : r.P(60) ? 1 : r.R(1, 6); n > 0; --n)
        Simple();
      size_t skip_else = 0;
      if (with_else)
      {
        skip_else = code.size();
        E(0);
      }
      code[at] =
          16u << 26 | (r.P(50) ? 4 : 12) << 21 | bi << 16 | ((code.size() - at) * 4 & 0xFFFC);
      if (with_else)
      {
        for (u32 n = r.P(60) ? 1 : r.R(1, 6); n > 0; --n)
          Simple();
        code[skip_else] = 18u << 26 | ((code.size() - skip_else) * 4 & 0x03FFFFFC);
      }
      between();
    }
  }

  // A register for a pointer, an index or a counter, that nothing else changes for now.
  u32 Reserve()
  {
    static constexpr u32 REGISTERS[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 22, 23, 24, 25, 26};
    u32 g;
    do
    {
      g = r.Pick(REGISTERS);
    } while ((reserved >> g & 1) != 0);
    reserved |= 1u << g;
    return g;
  }
  void ShiftLeft(u32 a, u32 s, u32 shift)
  {
    E(21u << 26 | s << 21 | a << 16 | shift << 11 | (31 - shift) << 1);
  }
  bool WantsFloats() { return !int_only && r.P(fp_only ? 85 : 50); }

  // A load or store at rA + offset.
  void Access(u32 a, s32 offset, bool is_float, bool update)
  {
    const bool store = r.P(50);
    if (is_float && r.P(20))
    {
      E((store ? 60u : 56u) + (update ? 1 : 0) << 26 | F() << 21 | a << 16 | r.U(2) << 15 |
        r.U(4) << 12 | (offset & 0xFFF));  // psq_l, psq_st
    }
    else if (is_float)
    {
      E(D((store ? 52 : 48) + (r.P(10) ? 2 : 0) + (update ? 1 : 0), F(), a, offset));
    }
    else
    {
      static constexpr u32 loads[] = {32, 32, 34, 40, 42};
      static constexpr u32 stores[] = {36, 36, 38, 44};
      E(D((store ? r.Pick(stores) : r.Pick(loads)) + (update ? 1 : 0), store ? Src() : Free(), a,
          offset));
    }
  }
  // The same at rA + rB.
  void IndexedAccess(u32 a, u32 b, bool is_float, bool may_swap = true)
  {
    if (may_swap && r.P(20))
      std::swap(a, b);
    const bool store = r.P(50);
    if (is_float)
    {
      E(X(31, F(), a, b, (store ? 663 : 535) + (r.P(10) ? 64 : 0)));  // stfsx, lfsx; doubles
    }
    else
    {
      static constexpr u32 loads[] = {23, 23, 87, 279, 343, 534, 790};
      static constexpr u32 stores[] = {151, 151, 215, 407, 662, 918};
      E(X(31, store ? Src() : Free(), a, b, store ? r.Pick(stores) : r.Pick(loads)));
    }
  }

  // A shift that belongs to the next instruction.
  void ShiftedOperand()
  {
    u32 from = Src();
    if (r.P(30))
    {
      const u32 sum = Free();
      E(D(14, sum, from, r.U(64) - 32));
      from = sum;
    }
    const u32 shifted = Free(), shift = r.R(1, 31), kind = r.U(5);
    if (kind < 3)
      ShiftLeft(shifted, from, shift);
    else  // srwi, rotlwi
      E(21u << 26 | from << 21 | shifted << 16 | shift << 11 | (kind == 3 ? 32 - shift : 0) << 6 |
        31 << 1);
    if (r.P(15))
      Something();
    static constexpr u32 xos[] = {266, 266, 266, 40, 40, 10, 28, 444, 316, 124};
    const u32 xo = r.Pick(xos), d = r.P(40) ? shifted : Free(), rc = r.P(10);
    u32 a = shifted, b = r.P(10) ? shifted : Src();
    if (r.P(50))
      std::swap(a, b);
    const bool is_logic = xo == 28 || xo == 444 || xo == 316 || xo == 124;
    E(is_logic ? X(31, a, d, b, xo, rc) : X(31, d, a, b, xo, rc));
  }

  // The same with r0, which the compiler that games are made with likes to use for addresses. As
  // rB, it's a register like the others, but as rA, it's the number 0. The other register often has
  // a value that's known when the code is compiled, such as an index that starts with 0.
  void AccessesThroughR0(u32 base, u32 offset, bool is_float)
  {
    const u32 was_reserved = reserved;
    reserved |= 1;
    const u32 index = Reserve(), kind = r.U(100);
    static constexpr s32 STARTS[] = {0, 0, 0, 0, 4, 8, -4, 32};
    if (kind < 20)
    {
      E(X(31, offset, 0, offset, 444));  // mr
      for (u32 k = r.R(1, 3); k > 0; --k)
        IndexedAccess(base, 0, is_float, false);
    }
    else if (kind < 30)
    {
      E(X(31, 0, base, offset, 266));  // add
      IndexedAccess(0, 0, is_float, false);
    }
    else if (kind < 50)
    {
      // An array that's always at the same place.
      const u32 array = (r.P(50) ? WINDOW : WINDOW2) + (is_float ? FP_MID : INT_MID) + r.U(64) * 4;
      const bool is_in_r0 = r.P(30);
      const u32 reg = is_in_r0 ? 0 : index;
      E(D(15, reg, 0, array >> 16));       // lis
      E(D(24, reg, reg, array & 0xFFFF));  // ori
      E(X(31, offset, is_in_r0 ? index : 0, offset, 444));
      for (u32 k = r.R(1, 3); k > 0; --k)
        IndexedAccess(index, 0, is_float, false);
    }
    else if (kind < 80)
    {
      if (r.P(50))
        E(D(14, index, 0, r.Pick(STARTS)));  // li
      E(X(31, 0, base, offset, 266));
      E(D(14, index, 0, r.Pick(STARTS)));
      for (u32 k = r.R(1, 4); k > 0; --k)
      {
        IndexedAccess(index, 0, is_float, false);
        if (r.P(40))
          E(D(14, index, index, r.R(1, 3) * 4));
        if (r.P(20))
          Simple();
        if (r.P(20))
          E(X(31, 0, base, offset, 266));
      }
    }
    else
    {
      const s32 step = r.R(1, 4) * 4, times = r.R(1, 6);
      E(D(14, index, 0, 0));
      const size_t top = code.size();
      E(X(31, 0, base, offset, 266));
      for (u32 k = r.R(1, 3); k > 0; --k)
      {
        IndexedAccess(index, 0, is_float, false);
        if (r.P(30))
          Simple();
      }
      E(D(14, index, index, step));
      E(D(11, 0, index, step * times));                                   // cmpwi
      E(16u << 26 | 12 << 21 | (u32)((top - code.size()) * 4 & 0xFFFC));  // blt
    }
    reserved = was_reserved;
  }

  // Accesses to elements of arrays, with addresses that come from an index.
  void Elements()
  {
    const u32 was_reserved = reserved;
    const bool is_float = WantsFloats();
    const u32 index = Reserve();
    E(21u << 26 | Src() << 21 | index << 16 | r.U(32) << 11 | 27 << 6 | 31 << 1);  // 0 to 31
    for (u32 n = r.R(1, 3); n > 0; --n)
    {
      const u32 base = is_float ? FpPointer() : IntPointer();
      const u32 offset = Reserve();
      const bool has_neighbor = r.P(40);
      if (has_neighbor)
        E(D(14, offset, index, r.U(16) - 8));
      ShiftLeft(offset, has_neighbor ? offset : index, is_float ? r.R(2, 4) : r.U(5));
      if (r.P(20))
        Something();
      if (more.P(50))
      {
        std::swap(r, more);
        AccessesThroughR0(base, offset, is_float);
        std::swap(r, more);
      }
      if (r.P(55))
      {
        const u32 address = r.P(30) ? offset : Reserve();
        E(r.P(50) ? X(31, address, base, offset, 266) : X(31, address, offset, base, 266));
        for (u32 k = r.R(1, 4); k > 0; --k)
        {
          Access(address, (s32)(r.U(16) - 8) * 4, is_float, false);
          if (r.P(30))
            Something();
        }
        continue;
      }
      for (u32 k = r.R(1, 4); k > 0; --k)
      {
        IndexedAccess(base, offset, is_float);
        if (r.P(30))
          Something();
        if (r.P(30))
          E(D(14, offset, offset, r.R(1, 4) * 4));
      }
    }
    reserved = was_reserved;
  }

  // A loop over arrays, with pointers that move along.
  void PointerLoop()
  {
    struct Pointer
    {
      u32 reg;
      bool is_float;
      s32 step;
      u32 moves_at;
      bool updates;  // whether an access moves it, too
    };
    const u32 was_reserved = reserved;
    std::vector<Pointer> pointers;
    const u32 count = r.R(2, 8), times = r.R(1, 8);
    for (u32 n = r.R(1, 3); n > 0; --n)
    {
      const bool is_float = WantsFloats();
      const u32 base = is_float ? FpPointer() : IntPointer(), reg = Reserve();
      static constexpr s32 STEPS[] = {4, 4, 8, 8, 12, 16, 32, -4, -8, -32};
      E(r.P(50) ? X(31, base, reg, base, 444) : D(14, reg, base, (r.U(16) - 8) * 4));
      pointers.push_back({reg, is_float, r.Pick(STEPS), r.U(count + 1), r.P(20)});
      if (!is_float && r.P(15))
        pointers.back().step /= 4;
    }
    // Loops end with CTR, with a counter, or when a pointer comes to the end.
    const u32 last = Reserve(), kind = r.U(100);
    const bool with_ctr = loop_depth == 0 && kind < 60;
    const bool with_pointer = !with_ctr && kind < 80;
    if (with_pointer)
    {
      pointers[0].moves_at = r.U(count);
      pointers[0].updates = false;
      E(D(14, last, pointers[0].reg, pointers[0].step * (s32)times));
    }
    else
    {
      E(D(14, last, 0, times));
    }
    if (with_ctr)
      E(Spr(467, last, 9));

    ++loop_depth;
    std::vector<size_t> exits;
    const size_t top = code.size();
    for (u32 i = 0; i < count; ++i)
    {
      const Pointer& pointer = pointers[r.U((u32)pointers.size())];
      const u32 what = r.U(100);
      const s32 offset = r.P(50) ? 0 : r.P(50) ? pointer.step & ~3 : (s32)(r.U(16) - 8) * 4;
      if (what < 60)
        Access(pointer.reg, offset, pointer.is_float, false);
      else if (what < 70)
        Access(pointer.reg, pointer.step & ~3, pointer.is_float, pointer.updates);
      else if (what < 75)
        ShiftedOperand();
      else if (what < 80)
        Elements();
      else
        Something();
      if (r.P(6))  // out of the loop
      {
        E(D(10 + r.U(2), 4, Src(), r.U(64) - 32));
        exits.push_back(code.size());
        E(16u << 26 | (r.P(50) ? 12 : 4) << 21 | (4 + r.U(3)) << 16);
      }
      for (const Pointer& moving : pointers)
      {
        if (moving.moves_at == i)
          E(D(14, moving.reg, moving.reg, moving.step));
      }
    }
    --loop_depth;
    const auto way_back = [&](u32 bo, u32 bi) {
      E(16u << 26 | bo << 21 | bi << 16 | (u32)((top - code.size()) * 4 & 0xFFFC));
    };
    if (with_ctr)
    {
      way_back(16, 0);  // bdnz
    }
    else if (with_pointer)
    {
      E(X(31, 0, pointers[0].reg, last, 32));  // cmplw
      way_back(4, 2);                          // bne
    }
    else
    {
      E(D(13, last, last, 0xFFFF));  // addic.
      way_back(12, 1);               // bgt
    }
    for (const size_t at : exits)
      code[at] |= (u32)((code.size() - at) * 4) & 0xFFFC;
    reserved = was_reserved;
  }

  // The SDK's loops over the lines of the data cache. Some go over this program's own code.
  void CacheLoop()
  {
    const u32 was_reserved = reserved;
    const u32 address = Reserve(), counter = Reserve(), base = IntPointer();
    if (r.P(70))
    {
      E(X(31, base, address, base, 444));  // mr
    }
    else
    {
      E(D(15, address, 0, CODE >> 16));
      E(D(24, address, address, (CODE & 0xFFFF) + r.U(0x800)));
    }
    E(D(14, counter, 0, r.P(80) ? r.R(1, 40) : r.R(1, 1000)));
    E(Spr(467, counter, 9));
    const size_t top = code.size();
    static constexpr u32 xos[] = {86, 86, 54, 470};  // dcbf, dcbst, dcbi
    E(X(31, 0, 0, address, r.Pick(xos)));
    E(D(14, address, address, r.P(90) ? 32 : 64));
    E(16u << 26 | 16 << 21 | (u32)((top - code.size()) * 4 & 0xFFFC));  // bdnz
    reserved = was_reserved;
  }

  // What compilers make of arrays and pointers.
  void Arrays()
  {
    const u32 what = r.U(100);
    if (what < 5 && loop_depth == 0)
      CacheLoop();
    else if (what < 30)
      ShiftedOperand();
    else if (what < 65 || loop_depth >= 2)
      Elements();
    else
      PointerLoop();
  }

  // What the SDK and compilers do with system instructions: system calls, interrupts off and on,
  // the time base, the CR as a number and so on.
  void SystemGroup()
  {
    const auto rlwinm = [&](u32 a, u32 s, u32 sh, u32 mb, u32 me, u32 rc = 0) {
      E(21u << 26 | s << 21 | a << 16 | sh << 11 | mb << 6 | me << 1 | rc);
    };
    const auto constant = [&](u32 d, u32 value) {
      E(D(15, d, 0, value >> 16));
      E(D(24, d, d, value));
    };
    // Something else that leaves these registers alone.
    const auto between = [&](u32 n, std::initializer_list<u32> keep) {
      while (n-- > 0)
      {
        const size_t begin = code.size();
        switch (r.U(5))
        {
        case 0:
          Integer();
          break;
        case 1:
          IntegerMemory();
          break;
        case 2:
          if (!int_only)
            FloatMemory();
          break;
        case 3:
        case 4:
          Simple();
          break;
        }
        bool bad = false;
        for (size_t i = begin; i < code.size(); ++i)
        {
          const u32 op = code[i] >> 26, xo = (code[i] >> 1) & 0x3FF;
          if (op == 46 || (op == 31 && (xo == 597 || xo == 533)))
            bad = true;  // lmw, lswi, lswx
          for (const u32 k : keep)
            if (((code[i] >> 21) & 31) == k || ((code[i] >> 16) & 31) == k)
              bad = true;
        }
        if (bad)
          code.resize(begin);
      }
    };
    const auto distinct = [&](u32(&regs)[4]) {
      for (u32 i = 0; i < 4; ++i)
        do
          regs[i] = Free();
        while (std::find(regs, regs + i, regs[i]) != regs + i);
    };
    u32 g[4];
    distinct(g);
    const u32 some = r.P(60) ? 0 : r.R(1, 3);
    switch (r.U(21))
    {
    case 0:
    case 1:
    case 2:
    case 3:
      E(0x44000002);
      break;  // sc
    case 4:
    case 5:
    case 6:
    case 7:
    {
      // Interrupts off, something else, and as they were again; sometimes a bit differently.
      const u32 old = g[0], off = r.P(25) ? old : g[1], level = g[2], now = r.P(30) ? old : g[3];
      E(X(31, old, 0, 0, 83));
      if (r.P(10))
        constant(old, r.P(50) ? 0xA032 : 0x2032);  // not a copy any more
      between(some, {old});
      if (r.P(10))
      {
        E(X(31, old, off, old, 444));
        rlwinm(off, off, 0, 17, 15);
      }
      else
        rlwinm(off, old, 0, r.P(85) ? 17 : 18 + r.U(2), r.P(90) ? 15 : 14, r.P(10));
      if (r.P(10))
      {
        E(D(24, off, off, r.P(50) ? 0x8000 : 0x2000));
      }
      if (r.P(10))
        rlwinm(level, off, 17, 31, 31);
      between(some, {old, off});
      E(X(31, off, 0, 0, 146));
      if (off == old)
        break;  // (they stay off)
      if (r.P(20) && old != 9 && old != 10)
        E(0x44000002);  // (its handler changes those)
      between(r.U(3), {old});
      if (r.P(50))
      {
        E(X(31, old, 0, 0, 146));
        break;
      }
      rlwinm(level, old, 17, 31, 31);
      E(D(11, 0, level, 0));
      between(r.P(80) ? 0 : 1, {old, level});
      if (r.P(80))
        E(D(11, 0, level, 0));
      E(X(31, now, 0, 0, 83));
      if (r.P(10))
        constant(now, r.P(50) ? 0xA032 : 0x2032);
      const u32 to = r.P(50) ? now : off;
      E(16u << 26 | (r.P(85) ? 12 : 4) << 21 | 2 << 16 | 12);
      E(D(24, now, to, 0x8000));
      E(18u << 26 | 8);
      if (r.P(80))
        rlwinm(to, now, 0, 17, 15);
      else if (r.P(50))
        rlwinm(to, now, 0, 19, 15);  // FP off too
      else
        E(D(24, now, to, r.P(50) ? 0 : 0x8000));
      E(X(31, to, 0, 0, 146));
      if (r.P(70))
        rlwinm(level, now, 17, 31, 31);
      break;
    }
    case 8:
    case 9:  // the time
    {
      const u32 xo = r.P(80) ? 371 : 339;
      if (r.P(30))
      {
        E(X(31, g[0], 12 + r.U(2), 8, xo));
        break;
      }
      E(X(31, g[0], 13, 8, xo));
      between(some / 3, {g[0]});
      E(X(31, g[1], 12, 8, xo));
      E(X(31, g[2], 13, 8, xo));
      if (some == 0 && r.P(60))
      {
        E(X(31, 0, g[0], g[2], 0));
        E(16u << 26 | 4 << 21 | 2 << 16 | (-16 & 0xFFFC));
      }
      break;
    }
    case 10:
    case 11:
    case 12:
    case 13:  // a comparison as a number
    {
      const u32 bit = r.U(32);
      if (r.P(60))
        E(D(10 + r.U(2), (bit >> 2) << 2, Src(), r.U(64) - 32));
      E(X(31, g[0], 0, 0, 19));
      if (r.P(15))
        E(D(10 + r.U(2), (bit >> 2) << 2, Src(),
            r.U(64) - 32));  // the CR changes before the bit is taken
      if (r.P(some ? 50 : 10))
        between(some, {});
      else
        between(some, {g[0]});
      const u32 to = r.P(50) ? g[0] : g[1];
      if (r.P(90))
        rlwinm(to, g[0], (bit + 1) & 31, 31, 31, r.P(25));
      else
        rlwinm(to, g[0], r.U(32), 30, 31);
      if (r.P(20))
        rlwinm(g[2], g[0], r.U(32), 31, 31);
      break;
    }
    case 14:  // some of the CR or all of it
    {
      const u32 mask = r.P(50) ? 0x80 >> r.U(8) :
                       r.P(50) ? 0xFF :
                                 (0x80 >> r.U(8)) | (0x80 >> r.U(8)) | (0x80 >> r.U(8));
      if (r.P(50))
        E(X(31, g[0], 0, 0, 19));
      between(some, {g[0]});
      E(31u << 26 | g[0] << 21 | mask << 12 | 144 << 1);
      break;
    }
    case 15:  // HID0
    {
      E(Spr(339, g[0], 1008));
      static constexpr u32 values[] = {8, 0x10, 0x4000, 0x800, 0x8000, 0x400, 1, 0};
      const u32 value = r.Pick(values);
      E(D(24 + (r.U(2) << 1), g[0], g[1], value));
      E(Spr(467, g[1], 1008));
      if (r.P(60) || value == 0x4000)
        E(Spr(467, g[0], 1008));  // (without the data cache, dcbz is an exception)
      break;
    }
    case 16:  // XER
    {
      E(Spr(339, g[0], 1));
      if (r.P(60))
        constant(g[0], (specials && r.P(20) ? r.U(8) : r.U(2)) << 29 |
                           (r.P(50) ? r.U(128) : r.U(0x10000)));
      E(Spr(467, g[0], 1));
      if (r.P(50))
        E(Spr(339, g[1], 1));
      break;
    }
    case 17:  // rfi to the next instruction, with interrupts off, as they would change SRR0 and
              // SRR1
      if (in_function)
        break;
      {
        E(X(31, g[0], 0, 0, 83));
        rlwinm(g[0], g[0], 0, 17, 15);
        if (r.P(20))
          E(D(25, g[0], g[0], 4));  // POW
        E(X(31, g[0], 0, 0, 146));
        static constexpr u32 values[] = {0xA032, 0x2032, 0x8032, 0x32};
        // (Exceptions that wait for EE are taken at the next opportunity after an rfi, wherever
        // that is.)
        const u32 value = (r.Pick(values) & (g_pending_interrupt ? ~0x8000u : ~0u)) |
                          (r.P(50) ? r.g() & 0xFFFF0000 : 0);
        const u32 next = CODE + ((u32)code.size() + 7) * 4;
        constant(g[1], next);
        E(Spr(467, g[1], 26));
        constant(g[1], value);
        E(Spr(467, g[1], 27));
        E(0x4C000064);
      }
      break;
    case 18:  // another MSR
    {
      static constexpr u32 values[] = {0xA032, 0x2032, 0x8032, 0x32, 0x4A032, 0x42032};
      constant(g[0], r.Pick(values));
      E(X(31, g[0], 0, 0, 146));
      break;
    }
    case 19:  // another handler for system calls: r10 = r9 | 8 or something else
    {
      size_t function = 0;
      const auto call = [&] {
        const size_t at = code.size();
        E(18u << 26 | ((function - at) * 4 & 0x03FFFFFC) | 1);
        if (abi)
          DefineUndefined();
      };
      const bool with_function =
          !in_function && r.P(60);  // that has a system call, and is called before and after
      if (with_function)
      {
        const size_t at = code.size();
        E(0);
        function = code.size();
        in_function = true;
        between(1, {});
        E(0x44000002);
        between(1, {});
        in_function = false;
        E(0x4E800020);
        code[at] = 18u << 26 | ((code.size() - at) * 4 & 0x03FFFFFC);
        for (u32 n = r.R(1, 3); n > 0; --n)
          call();
      }
      constant(g[0], D(24, 9, 10, r.P(50) ? 8 : r.U(3)));
      E(D(15, g[1], 0, 0x8000));
      E(D(36, g[0], g[1], 0xC04));
      Needed(D(14, g[1], g[1], 0xC04));  // (Without it, another line of the cache is cleared.)
      E(X(31, 0, 0, g[1], 54));
      E(X(31, 0, 0, g[1], 982));
      E(X(19, 0, 0, 0, 150));
      if (r.P(50))
        E(0x44000002);
      if (with_function)
        call();
      break;
    }
    case 20:  // real addresses for a moment
    {
      const u32 old = g[0], pointer = g[1] != 0 ? g[1] : g[3], off = g[2];
      static constexpr u32 bases[] = {1, 14, 16, 16, 17, 19, 31};
      const u32 base = r.Pick(bases);
      rlwinm(pointer, base, 0, 2, 31);
      E(X(31, old, 0, 0, 83));
      rlwinm(off, old, 0, 28, 26);
      E(X(31, off, 0, 0, 146));
      E(X(19, 0, 0, 0, 150));
      for (u32 n = r.R(1, 6); n > 0; --n)
        RealAccess(base, pointer, old);
      E(X(31, old, 0, 0, 146));
      E(X(19, 0, 0, 0, 150));
      break;
    }
    }
  }

  // A load or store with data translation off. The pointer's real address is in a register, and
  // another one has the old MSR.
  void RealAccess(u32 base, u32 pointer, u32 old)
  {
    u32 dest;
    do
      dest = Free();
    while (dest == pointer || dest == old);
    if (r.P(20))  // the places that interrupt handlers use
    {
      const u32 address = 0x80 + r.U(16) * 4;
      E(r.P(50) ? D(32, dest, 0, address) : D(36, Src(), 0, address));
      return;
    }
    const bool is_pipe = base == 31;  // only for stores
    if (r.P(15) && !int_only && !is_pipe)
    {
      const u32 size = r.P(50) ? 4 : 8;
      E(D((size == 4 ? 48 : 50) + (r.P(50) ? 0 : 4), F(), pointer, Disp(base, size)));
      return;
    }
    static constexpr u32 pipe_stores[] = {36, 38, 44};
    static constexpr u32 stores[] = {36, 36, 38, 44, 37, 39, 45};
    static constexpr u32 loads[] = {32, 32, 34, 40, 42, 33, 35, 41, 43};
    static constexpr u32 indexed_stores[] = {151, 215, 407, 662, 918};
    static constexpr u32 indexed_loads[] = {23, 87, 279, 343, 534, 790};
    if (is_pipe)
    {
      E(D(r.Pick(pipe_stores), Src(), pointer, 0));
      return;
    }
    const bool is_store = r.P(50);
    if (r.P(20))
    {
      E(X(31, is_store ? Src() : dest, pointer, 21,
          is_store ? r.Pick(indexed_stores) : r.Pick(indexed_loads)));
      return;
    }
    const u32 op = is_store ? r.Pick(stores) : r.Pick(loads);
    // (Pointers move by whole words: the rest goes on working with them.)
    const bool moves = (op & 1) != 0;
    const s32 offset = moves ? (r.U(64) - 32) * 4 : Disp(base, r.P(75) ? 4 : 1);
    E(D(op, is_store ? Src() : dest, pointer, offset));
  }

  void Items(u32 count, u32 depth)
  {
    while (count-- > 0)
    {
      if (system != 0 && r.P(system))
      {
        SystemGroup();
        continue;
      }
      if (skips != 0 && r.P(skips))
      {
        ShortSkips();
        continue;
      }
      if (arrays != 0 && r.P(arrays))
      {
        Arrays();
        continue;
      }
      const u32 what = r.U(100);
      if (what < 8 && depth < 3)  // skip forward
      {
        const u32 bi = r.U(32);
        static constexpr u32 bos[] = {4, 12, 4, 12, 12, 4, 20};
        if (r.P(60))  // with a compare that belongs to it
        {
          if (!bits && (fp_only || (!int_only && r.P(40))))
            E(X(63, (bi >> 2) << 2, F(), F(), r.P(50) ? 0 : 32));
          else
            E(r.P(50) ? D(10 + r.U(2), (bi >> 2) << 2, Src(), r.U(64) - 32) :
                        X(31, (bi >> 2) << 2, Src(), Src(), r.P(50) ? 0 : 32));
          if (r.P(30))
          {
            Integer();
          }
          if (r.P(25))
            E(X(19, (bi & ~3u) + 2, (bi & ~3u) + r.U(3), (bi & ~3u) + 2, 449));  // cror into EQ
        }
        const size_t at = code.size();
        E(0);
        const bool with_else = r.P(30);
        Items(r.R(1, 5), depth + 1);
        size_t skip_else = 0;
        if (with_else)
        {
          skip_else = code.size();
          E(0);
        }
        code[at] = 16u << 26 | r.Pick(bos) << 21 | bi << 16 | ((code.size() - at) * 4 & 0xFFFC);
        if (with_else)
        {
          Items(r.R(1, 4), depth + 1);
          code[skip_else] = 18u << 26 | ((code.size() - skip_else) * 4 & 0x03FFFFFC);
        }
      }
      else if (what < 13 && depth < 3 && loop_depth < 2)
      {
        const u32 times = r.R(1, 6);
        const bool ctr = loop_depth == 0 && r.P(60);
        const u32 counter = 29 - loop_depth;
        E(D(14, counter, 0, times));
        if (ctr)
          E(Spr(467, counter, 9));
        // Keeps the body from changing CTR in the other kind of loop too: that's harmless.
        ++loop_depth;
        breaks.emplace_back();
        // Some are entered in the middle, or have their way back in the middle.
        size_t to_middle = 0;
        const bool middle = r.P(25);
        if (middle && r.P(60))
        {
          to_middle = code.size();
          E(0);
        }
        const size_t top = code.size();
        Items(r.R(1, 9), depth + 1);
        if (middle)
        {
          if (to_middle != 0)
            code[to_middle] = 18u << 26 | (u32)((code.size() - to_middle) * 4 & 0x03FFFFFC);
          Items(r.R(1, 3), depth + 1);
        }
        --loop_depth;
        if (r.P(15))
        {
          // The way back is a jump.
          E(D(13, counter, counter, 0xFFFF));    // addic.
          E(16u << 26 | 4 << 21 | 1 << 16 | 8);  // ble: over the jump back
          E(18u << 26 | (u32)((top - code.size()) * 4 & 0x03FFFFFC));
        }
        else if (ctr)
        {
          E(D(14, counter, counter, 0xFFFF));
          E(16u << 26 | 16 << 21 | (u32)((top - code.size()) * 4 & 0xFFFC));
        }
        else if (r.P(50))
        {
          E(D(13, counter, counter, 0xFFFF));                                           // addic.
          E(16u << 26 | 12 << 21 | 1 << 16 | (u32)((top - code.size()) * 4 & 0xFFFC));  // bgt
        }
        else
        {
          E(D(14, counter, counter, 0xFFFF));
          E(D(11, 0, counter, 0));
          E(16u << 26 | 4 << 21 | 2 << 16 | (u32)((top - code.size()) * 4 & 0xFFFC));  // bne
        }
        for (const size_t at : breaks.back())
          code[at] |= (u32)((code.size() - at) * 4) & (code[at] >> 26 == 18 ? 0x03FFFFFC : 0xFFFC);
        breaks.pop_back();
      }
      else if (what >= 90 && !breaks.empty() && r.P(60))  // out of the loop
      {
        const u32 bi = r.U(32);
        if (r.P(80))
          E(r.P(50) ? D(10 + r.U(2), (bi >> 2) << 2, Src(), r.U(64) - 32) :
                      X(31, (bi >> 2) << 2, Src(), Src(), r.P(50) ? 0 : 32));
        // Mostly with something to do before, that the loop skips.
        const u32 bc = 16u << 26 | (r.P(50) ? 12 : 4) << 21 | bi << 16;
        const size_t at = code.size();
        E(bc);
        if (r.P(75))
        {
          for (u32 n = r.U(3); n > 0; --n)
            Integer();
          breaks[breaks.size() - 1 - (breaks.size() > 1 && r.P(20))].push_back(code.size());
          E(18u << 26);
          code[at] |= (u32)((code.size() - at) * 4) & 0xFFFC;
        }
        else
        {
          breaks.back().push_back(at);
        }
      }
      else if (what < 16 && (!in_function || (frame != 0 && callees != 0)) && loop_depth < 2)
      {
        calls.push_back({code.size(), r.U(callees)});
        E(0);
        if (abi)
          DefineUndefined();
      }
      else if (what < 17 && !in_function && specials && r.P(30))
      {
        E(16u << 26 | (r.P(50) ? 12 : 4) << 21 | r.U(32) << 16 | 8);  // over the next one:
        E(18u << 26 | 0xFFFFFF);                                      // an early end
      }
      else if (what < 20 && !in_function)
        GatherPipe();
      else if (what < 24 && specials)
        Special();
      else
      {
        AnyKind();
      }
    }
  }

  // One or a few instructions without branches.
  void AnyKind()
  {
    const u32 kind = r.U(100);
    if (fp_only ? kind < 10 : int_only ? kind < 65 : kind < 35)
      Integer();
    else if (fp_only ? kind < 14 : int_only ? kind < 100 : kind < 52)
      IntegerMemory();
    else if (kind < 66)
      FloatMemory();
    else if (kind < 80)
      Quantized();
    else
      Float();
  }

  void Needed(u32 x)
  {
    needed.insert(code.size());
    E(x);
  }

  // After a call: new values for everything a function may have left anything in, except for CTR,
  // which the functions here leave alone. But sometimes something reads the old value: that's what
  // JitArm11::CheckCall is for. (Not too many, as it only looks at 32 instructions.)
  void DefineUndefined()
  {
    constexpr u32 MAX_READS = 4;
    static constexpr u32 KEPT[] = {3, 4, 22, 23, 24, 25, 26, 27};
    static constexpr u32 KEPT_FPRS[] = {1, 14, 15, 16, 17, 18, 19, 20};
    std::vector<std::vector<u32>> parts;
    const bool breaks_rules = r.P(20);
    u32 reads = 0;
    const auto add = [&](u32 define, u32 read) {
      parts.push_back({define});
      if (breaks_rules && r.P(10) && reads++ < MAX_READS)
        parts.back().insert(parts.back().begin(), read);
    };
    for (const u32 g : {0, 5, 6, 7, 8, 9, 10, 11, 12})
      add(D(14, g, r.Pick(KEPT), r.U(256)), X(31, 3, 4, g, 266));  // addi; add r3, r4, g
    for (const u32 cr : {0, 5, 6, 7})
      add(D(11, cr << 2, r.Pick(KEPT), r.U(64) - 32), X(31, 4, 4, 0, 202));  // cmpwi; addze r4, r4
    add(D(12, 22, r.Pick(KEPT), r.U(1) - 1), X(31, 4, 4, 0, 202));           // addic
    if (!in_function)
      add(Spr(467, r.Pick(KEPT), 8), Spr(339, 4, 8));  // mtlr; mflr r4
    for (u32 f = 0; f < 14; ++f)
      if (f != 1)
        add(X(4, f, 0, r.Pick(KEPT_FPRS), 72), X(4, 21, 0, f, 72));  // ps_mr
    std::shuffle(parts.begin(), parts.end(), r.g);
    for (const auto& part : parts)
    {
      for (const u32 x : part)
        Needed(x);
    }
  }

  // Like compiled functions: the return address goes into the caller's frame, and comes back from
  // there at the end. Compilers put other instructions in between, in any order that works.
  void FrameStart()
  {
    frame = 16 + r.U(6) * 8;
    const bool stores_first = r.P(50);
    Needed(Spr(339, 0, 8));  // mflr
    if (stores_first)
      Needed(D(36, 0, 1, 4));
    Needed(D(37, 1, 1, 0 - frame));  // stwu
    if (!stores_first)
      Needed(D(36, 0, 1, frame + 4));
  }
  void FrameEnd()
  {
    const auto others = [&] {
      for (u32 n = r.U(3); n > 0; --n)
      {
        // r16 sometimes leads out of the RAM, and then the block is left there.
        if (r.P(30))
          E(D(r.P(50) ? 32 : 36, Free(), 16, Disp(16, 4)));
        else
          AnyKind();
      }
    };
    Needed(D(32, 0, 1, frame + 4));
    reserved |= 1;  // r0
    others();
    const bool frees_first = r.P(50);
    if (frees_first)
      Needed(D(14, 1, 1, std::exchange(frame, 0)));
    others();
    Needed(Spr(467, 0, 8));  // mtlr
    reserved &= ~1;
    others();
    if (!frees_first)
      Needed(D(14, 1, 1, std::exchange(frame, 0)));
  }

  void Program(u32 size)
  {
    for (callees = 0; callees < 3; ++callees)
    {
      in_function = true;
      loop_depth = 1;  // functions are called from loops: they leave CTR alone
      const bool has_frame = frames != 0 && r.P(frames);
      if (has_frame)
        FrameStart();
      Items(r.R(1, 6), 2);
      if (has_frame)
        FrameEnd();
      if (r.P(20))
        E(19u << 26 | (r.P(50) ? 12 : 4) << 21 | r.U(32) << 16 | 16 << 1);  // bclr
      E(0x4E800020);
      functions.push_back(
          {std::exchange(code, {}), std::exchange(needed, {}), std::exchange(calls, {})});
    }
    in_function = false;
    loop_depth = 0;
    Items(size, 0);
    E(18u << 26 | 0xFFFFFF);  // the end
    std::vector<size_t> starts;
    for (const Function& f : functions)
    {
      const size_t start = code.size();
      starts.push_back(start);
      code.insert(code.end(), f.code.begin(), f.code.end());
      for (const size_t at : f.needed)
        needed.insert(start + at);
      for (const auto& [at, n] : f.calls)
        calls.push_back({start + at, n});
    }
    for (auto [at, n] : calls)
      code[at] = 18u << 26 | ((starts[n] - at) * 4 & 0x03FFFFFC) | 1;
    for (size_t i = 0; i < code.size(); ++i)
      if (code[i] == (18u << 26 | 0xFFFFFF))
        code[i] = 18u << 26 | ((END_PC - (CODE + i * 4)) & 0x03FFFFFC);
  }
};

static u64 AsBits(double x)
{
  u64 v;
  memcpy(&v, &x, 8);
  return v;
}
static bool IsNaNWord(u32 x)
{
  return (x & 0x7F800000) == 0x7F800000;
}
// (On the PC, functions that return doubles make signaling NaNs quiet.)
static u32 QuietWord(u32 x)
{
  return (x & 0x7F800000) == 0x7F800000 && (x & 0x007FFFFF) != 0 ? x | 0x00480000 : x;
}
// Anything that isn't a subnormal single: those count as 0 in the JIT, except when copied.
static u32 BitsWord(Rng& r)
{
  u32 s = r.g();
  if (r.P(10))
    s |= 0x7F800000;
  if (r.P(10))
    s &= 0x80000000;
  if ((s & 0x7F800000) == 0 && (s & 0x007FFFFF) != 0)
    s |= 0x00800000;
  return QuietWord(s);
}
static u64 FpValue(Rng& r, bool bits, bool single_only = false, bool finite = false)
{
  if (bits)
  {
    if (!single_only && r.P(40))
    {
      // (Not one that stfs would store as a subnormal single.)
      const u32 high = r.g();
      return (u64)QuietWord(((high >> 20) & 0x7FF) <= 896 ? high | 0x40000000 : high) << 32 |
             QuietWord(r.g());
    }
    return ConvertToDouble(BitsWord(r));
  }
  const double sign = r.P(50) ? 1 : -1;
  const u32 k = r.U(100);
  if (k < 45)
    return AsBits(sign * r.U(512) / (1 << r.U(4)));
  if (k < 70)
    return AsBits(
        (double)(float)(sign * std::ldexp(1.0 + r.g() / 4294967296.0, (int)r.U(20) - 10)));
  if (k < 85 && !single_only)
    return AsBits(sign *
                  std::ldexp(1.0 + r.g() / 4294967296.0 + r.g() / 4294967296.0 / 4294967296.0,
                             (int)r.U(20) - 10));
  if (k < 90)
    return AsBits(sign * 0.0);
  if (k < 96)
    return AsBits(sign * std::ldexp(1.0, (int)r.U(60) - 30));
  if (finite)
    return AsBits(sign * 3.0);
  if (k < 98)
    return AsBits(sign * INFINITY);
  if (k < 99)
    return 0x7FF8000000000000ull;
  return AsBits(1.0);
}

static void PutWord(u8* p, u32 v)
{
  v = Common::swap32(v);
  memcpy(p, &v, 4);
}
static u32 SingleOf(u64 d)
{
  double x;
  memcpy(&x, &d, 8);
  const float f = (float)x;
  u32 v;
  memcpy(&v, &f, 4);
  return v;
}

static void RandomState(Rng& r, bool bits, u32 odd_offset, const std::array<s32, 2>& globals,
                        int variant)
{
  auto& s = *g_ppc;
  for (int i = 0; i < 32; ++i)
    s.gpr[i] = r.P(30) ? r.U(256) - 128 : r.P(20) ? 0x80000000u : r.g();
  // Where the pointers go: mostly MEM1, sometimes the other places.
  const auto region = [&](u32 mid, u32 spread) -> u32 {
    const u32 where = r.U(100);
    const u32 base = where < 60 ? WINDOW :
                     where < 85 ? WINDOW2 :
                     where < 93 ? WINDOW + 0x40000000 :
                                  WINDOW2 + 0x40000000;
    return base - 0x10000 + mid + 0x10000 + (r.U(spread) - spread / 2) * 4;
  };
  s.gpr[1] = WINDOW + INT_MID + 0x4000 + r.U(16) * 8;
  s.gpr[13] = WINDOW + INT_MID - 0x4000;
  s.gpr[2] = WINDOW + FP_MID + 0x2000;
  if (variant == 2 && r.P(20))
  {
    s.gpr[13] = WINDOW2 + INT_MID;
    s.gpr[2] = WINDOW2 + FP_MID;
  }
  s.gpr[2] += globals[0];
  s.gpr[13] += globals[1];
  for (u32 p : {14, 16, 19})
    s.gpr[p] = region(INT_MID, 256);
  for (u32 p : {15, 18, 20})
    s.gpr[p] = region(FP_MID, 256);
  if (r.P(20))
    s.gpr[16] = 0xE0001000 + r.U(256) * 4;  // locked cache: r16 and r20 don't move
  if (r.P(12))
    s.gpr[20] = 0xE0003000 + r.U(256) * 4;
  s.gpr[17] = region(INT_MID, 256) + odd_offset;
  s.gpr[21] = r.U(32) * 4;
  s.gpr[30] = 0xCC010000;
  s.gpr[31] = 0xCC008000;
  for (int i = 0; i < 32; ++i)
  {
    const u64 a = FpValue(r, bits, r.P(variant == 1 ? 30 : 85));
    s.ps[i].SetBoth(a, r.P(30) ? a : FpValue(r, bits, r.P(90)));
  }
  s.cr.Set(r.g());
  s.SetXER(UReg_XER{(r.P(5) ? r.U(8) << 29 : r.U(2) << 29) | r.U(128)});
  LR(s) = r.g();
  CTR(s) = r.g();
  for (u32 spr : {272u, 273u, 274u, 275u})
    s.spr[spr] = r.g();
  for (u32 i = 0; i < 8; ++i)
    s.spr[912 + i] = Gen::RandomGqr(r, i, bits);
  s.pc = s.npc = CODE;
}

static void FillMemory(Rng& r, bool bits)
{
  for (u8* window : {g_ram + 0x10000, g_exram + 0x10000})
    for (u32 i = 0; i < 0x40000; i += 8)
    {
      const bool near_mid = (i >= INT_MID - 0x5000 && i < INT_MID + 0x5000) ||
                            (i >= FP_MID - 0x5000 && i < FP_MID + 0x5000);
      if (!near_mid)
        continue;
      if (i >= 0x20000 && bits)
      {
        PutWord(window + i, BitsWord(r));
        PutWord(window + i + 4, BitsWord(r));
      }
      else if (i < 0x20000)
      {
        PutWord(window + i, r.g());
        PutWord(window + i + 4, r.P(30) ? r.U(256) : r.g());
      }
      else if (r.P(25))
      {
        const u64 v = FpValue(r, false, false, true);
        PutWord(window + i, v >> 32);
        PutWord(window + i + 4, (u32)v);
      }
      else
      {
        PutWord(window + i, SingleOf(FpValue(r, false, true, true)));
        PutWord(window + i + 4, SingleOf(FpValue(r, false, true, true)));
      }
    }
}

// What isn't in a Shot. Hardly any program gets there.
static void ClearOtherMemory()
{
  for (const auto& [memory, size] : {std::pair{g_ram, RAM_SIZE}, std::pair{g_exram, EXRAM_SIZE}})
  {
    // (The memory is shared, as compiled code may have a second view of it.)
    if (madvise(memory + SNAP, size - SNAP, MADV_REMOVE) != 0)
    {
      perror("madvise");
      _exit(4);
    }
  }
  Memory::MemoryManager& memory = g_system->GetMemory();
  memset(memory.GetL1Cache() + L1_SNAP, 0, memory.GetL1CacheSize() - L1_SNAP);
}

struct Shot
{
  Snapshot s;
  std::vector<u8> ex, l1;
  void Take()
  {
    s.Take(SNAP);
    ex.assign(g_exram, g_exram + SNAP);
    const u8* c = g_system->GetMemory().GetL1Cache();
    l1.assign(c, c + L1_SNAP);
  }
  void Restore()
  {
    ClearOtherMemory();
    s.Restore();
    memcpy(g_exram, ex.data(), ex.size());
    memcpy(g_system->GetMemory().GetL1Cache(), l1.data(), l1.size());
  }
};

static std::string CompareWindow(const std::vector<u8>& a, const std::vector<u8>& b, u32 base,
                                 bool tolerant)
{
  std::string diff;
  int shown = 0;
  for (size_t i = 0; i < a.size() && shown < 6; i += 4)
  {
    if (memcmp(&a[i], &b[i], 4) == 0)
      continue;
    const u32 x = Common::swap32(&a[i]), y = Common::swap32(&b[i]);
    // stfd of a subnormal single stores 0.
    if (!tolerant && i + 4 < a.size() && (y & 0x7FFFFFFF) == 0 && (x & 0x7FFFFFFF) >= 0x36A00000 &&
        (x & 0x7FFFFFFF) < 0x38100000 && Common::swap32(&b[i + 4]) == 0)
    {
      i += 4;
      continue;
    }
    // On the PC, functions that return doubles make NaNs quiet.
    if ((x ^ y) == 0x00400000 && IsNaNWord(x))
      continue;
    if ((x ^ y) == 0x00080000 && (x & 0x7FF00000) == 0x7FF00000)
      continue;
    // stfd of a NaN that an instruction for singles has read
    if (i >= 4 && IsSameNaN(u64{Common::swap32(&a[i - 4])} << 32 | x,
                            u64{Common::swap32(&b[i - 4])} << 32 | y))
      continue;
    // psq_st of a subnormal single stores 0, but the JIT copies it.
    if ((x & 0x7FFFFFFF) == 0 && (y & 0x7F800000) == 0 && ((x ^ y) >> 31) == 0)
      continue;
    if (tolerant)
    {
      float f, g;
      memcpy(&f, &x, 4);
      memcpy(&g, &y, 4);
      if ((f != f && g != g) || std::fabs(f - g) <= std::fabs(f) * 1e-5f)
        continue;
      if ((x == 0x80000000 && y == 0) || (y == 0x80000000 && x == 0))
        continue;  // zero signs, NaN to integer
      u64 da = (u64)Common::swap32(&a[i & ~7]) << 32 | Common::swap32(&a[(i & ~7) + 4]);
      u64 db = (u64)Common::swap32(&b[i & ~7]) << 32 | Common::swap32(&b[(i & ~7) + 4]);
      if (Near(da, db, 1e-5))
        continue;
      if (i >= 4)
      {
        da = (u64)Common::swap32(&a[i - 4]) << 32 | x;
        db = (u64)Common::swap32(&b[i - 4]) << 32 | y;
        if (Near(da, db, 1e-5))
          continue;
        if (i + 8 <= a.size())
        {
          da = (u64)x << 32 | Common::swap32(&a[i + 4]);
          db = (u64)y << 32 | Common::swap32(&b[i + 4]);
          if (Near(da, db, 1e-5))
            continue;
        }
      }
    }
    char buf[128];
    snprintf(buf, sizeof buf, "  [%08x]: interpreter %08x jit %08x\n", (u32)(base + i), x, y);
    diff += buf;
    shown++;
  }
  return diff;
}

struct Case
{
  u32 seed;
  bool bits, specials, fp_only, int_only;
  u32 odd_offset;
  std::array<s32, 2> globals{};
  std::vector<u32> code;
  std::set<size_t> needed;
};

static Case MakeCase(u32 seed)
{
  Case c;
  c.seed = seed;
  Rng r(seed);
  c.bits = r.P(25);
  c.specials = r.P(35);
  const u32 kind = r.U(10);
  c.fp_only = kind < 4;
  c.int_only = kind >= 4 && kind < 6;
  c.odd_offset = r.P(20) ? r.R(1, 3) : 0;
  if (getenv("NOSPECIAL"))
    c.specials = false;
  // Global variables may be up to 32 KiB away from where r2 and r13 point.
  Rng q(seed * 15485863 + 1);
  if (q.P(50))
  {
    for (s32& distance : c.globals)
      distance = ((s32)q.U(0x3C00) - 0x1E00) * 4;
  }
  Gen g(r);
  g.bits = c.bits;
  g.specials = c.specials;
  g.fp_only = c.fp_only;
  g.int_only = c.int_only;
  g.odd_offset = c.odd_offset;
  g.globals = c.globals;
  g.Program(r.P(50) ? r.R(1, 8) : r.R(5, 40));
  c.code = std::move(g.code);
  c.needed = std::move(g.needed);
  return c;
}

static void PrintCase(const Case& c)
{
  printf("case %u:%s%s%s\n", c.seed, c.bits ? " bits" : "", c.specials ? " specials" : "",
         c.odd_offset ? " odd pointer" : "");
  for (size_t i = 0; i < c.code.size(); ++i)
    if (c.code[i] != NOP)
      printf("  %08x: %08x  %s\n", (u32)(CODE + i * 4), c.code[i],
             Common::GekkoDisassembler::Disassemble(c.code[i], CODE + i * 4).c_str());
}

// The JIT takes subnormal singles for 0: programs that got one (from odd bits stored as a single)
// may take another way.
static bool HasSubnormalSingle(const Snapshot& s)
{
  const auto* p = (const PowerPC::PowerPCState*)s.state.data();
  for (u32 i = 0; i < 64; ++i)
  {
    const u64 x = (i & 1) ? p->ps[i / 2].PS1AsU64() : p->ps[i / 2].PS0AsU64();
    const u32 exponent = (x >> 52) & 0x7FF;
    if (exponent < 0x381 && (x << 1) != 0)
      return true;
  }
  return false;
}

// Some things are different in the JIT on purpose, because no compiler makes programs that need
// them. Runs a program in the interpreter once more to see whether it does one of these. Returns
// nullptr if it doesn't.
static const char* FindOddUse()
{
  const auto is_single = [](const auto& number) {
    const double value = number.PS0AsDouble();
    if (std::isnan(value))
      return (number.PS0AsU64() & 0x1FFFFFFF) == 0;
    return static_cast<double>(static_cast<float>(value)) == value;
  };
  // (The CPU may take them for 0, too, so this looks at the bits.)
  const auto is_subnormal_double = [](const auto& number) {
    return (number.PS0AsU64() << 1) != 0 && (number.PS0AsU64() << 1 >> 53) == 0;
  };
  const char* odd_use = nullptr;
  RunCore(false, [&] {
    const u32 address = g_ppc->pc;
    const UGeckoInstruction inst = ReadGuest32(address);
    const GekkoOPInfo& info = *PPCTables::GetOpInfo(inst, address);
    const auto reads = [&](const auto& is_wanted) {
      return ((info.flags & FL_IN_FLOAT_A) != 0 && is_wanted(g_ppc->ps[inst.FA])) ||
             ((info.flags & FL_IN_FLOAT_B) != 0 && is_wanted(g_ppc->ps[inst.FB])) ||
             ((info.flags & FL_IN_FLOAT_C) != 0 && is_wanted(g_ppc->ps[inst.FC])) ||
             ((info.flags & FL_IN_FLOAT_S) != 0 && is_wanted(g_ppc->ps[inst.FS]));
    };
    const bool is_paired = info.type == OpType::PS || info.type == OpType::StorePS;
    const bool is_single_store =
        info.type == OpType::StoreFP &&
        (inst.OPCD == 52 || inst.OPCD == 53 ||
         (inst.OPCD == 31 && (inst.SUBOP10 == 663 || inst.SUBOP10 == 695)));
    if ((is_paired || is_single_store || info.type == OpType::SingleFP) &&
        reads([&](const auto& number) { return !is_single(number); }))
    {
      odd_use = "it uses a double as a single";
    }
    const bool is_arithmetic =
        info.type == OpType::PS || info.type == OpType::SingleFP || info.type == OpType::DoubleFP;
    if (is_arithmetic && reads(is_subnormal_double))
      odd_use = "there are subnormal doubles";
    if ((inst.OPCD == 63 && (inst.SUBOP10 == 583 || inst.SUBOP10 == 64)) ||
        (is_arithmetic && inst.Rc))
    {
      odd_use = "it reads the FPSCR";
    }
    if (inst.OPCD == 31 && inst.SUBOP10 == 146 && UReg_MSR(g_ppc->gpr[inst.RS]).POW)
      odd_use = "it waits for an interrupt";

    g_system->GetInterpreter().SingleStep();

    constexpr u64 COPIES = FL_IN_FLOAT_A_BITEXACT | FL_IN_FLOAT_B_BITEXACT | FL_IN_FLOAT_C_BITEXACT;
    // (The result of fctiw and fctiwz looks like one.)
    const bool is_conversion = inst.OPCD == 63 && (inst.SUBOP10 == 14 || inst.SUBOP10 == 15);
    const auto result = g_ppc->ps[inst.FD];
    if (is_arithmetic && !is_conversion &&
        (info.flags & (FL_OUT_FLOAT_D | COPIES)) == FL_OUT_FLOAT_D &&
        (std::isnan(result.PS0AsDouble()) ||
         (info.type != OpType::DoubleFP && std::isnan(result.PS1AsDouble()))))
    {
      odd_use = "there are NaNs";
    }
  });
  return odd_use;
}

// Except for instructions that decide about the way through the program or the state of the CPU,
// and the two that make addresses and values for those.
static bool LeaveOutInstruction(const Case& c)
{
  static const std::set<u32> s_kept_opcodes{15, 16, 18, 19, 24, 31};
  const u32 index = Rng(c.seed * 15485863).U(c.code.size());
  const u32 inst = c.code[index];
  if (s_kept_opcodes.contains(inst >> 26) || c.needed.contains(index))
    return false;
  WriteGuest32(CODE + index * 4, NOP);
  return inst != NOP;
}

// Runs the program with a few different states. Returns the differences.
static std::string RunCase(const Case& c, bool verbose)
{
  std::string diffs;
  HarnessAccess::Forget(*g_jit, c.seed, CODE, u32(CODE + c.code.size() * 4));
  g_jit->ClearCache();
  g_free_memory = c.seed / 64 % 8 == 0 ? LITTLE_FREE_MEMORY : MUCH_FREE_MEMORY;
  const int variants = getenv("VARIANTS") ? atoi(getenv("VARIANTS")) : 4;
  for (int variant = 0; variant < variants && diffs.empty(); ++variant)
  {
    Rng r(c.seed * 7919 + variant);
    const double tolerance = c.bits ? 0 : 1e-5;
    InitGuest(0x0000A032);
    memset(g_ram, 0, 0x4000);
    WriteGuest32(END_PC, 0x48000000);
    for (u32 v = 0x100; v < 0x1800; v += 0x100)
      WriteGuest32(v, 0x48000000 | ((0x2F00 - v) & 0x03FFFFFC));
    WriteGuest32(0x900, 0x4C000064);  // rfi
    {
      // FP unavailable: turned on, like an OS does it. (What's in registers that nothing reads any
      // more isn't kept there, so the program has to go on.)
      // (Not at multiples of 8: the memory from 0 on is also the page table, where that would be
      // the first word of an entry.)
      const u32 fp[] = {D(36, 0, 0, 0x24), Spr(339, 0, 27),   D(24, 0, 0, 0x2000),
                        Spr(467, 0, 27),   D(32, 0, 0, 0x24), 0x4C000064};
      for (u32 i = 0; i < 6; ++i)
        WriteGuest32(0x800 + i * 4, fp[i]);
      // Traps: to the next instruction.
      const u32 trap[] = {D(36, 3, 0, 0x2C), Spr(339, 3, 26),   D(14, 3, 3, 4),
                          Spr(467, 3, 26),   D(32, 3, 0, 0x2C), 0x4C000064};
      for (u32 i = 0; i < 6; ++i)
        WriteGuest32(0x700 + i * 4, trap[i]);
    }
    WriteGuest32(0x600, D(36, 1, 0, ALIGNMENT_NOTE));
    WriteGuest32(0x604, 0x48000000 | (0x2F00 - 0x604));
    static const bool with_handler = getenv("SYSTEM") != nullptr;
    if (with_handler)  // the SDK's for system calls, mostly
    {
      Rng q(c.seed * 104729 + variant);
      const u32 handler[] = {Spr(339, 9, 1008),  D(24, 9, 10, q.P(85) ? 8 : 0x18),
                             Spr(467, 10, 1008), 0x4C00012C,
                             0x7C0004AC,         Spr(467, 9, 1008),
                             0x4C000064};
      if (q.P(90))
        for (u32 i = 0; i < 7; ++i)
          WriteGuest32(0xC00 + i * 4, handler[i]);
    }
    memset(g_ram + 0x4000, 0, 0xC000);
    for (size_t i = 0; i < c.code.size(); ++i)
      WriteGuest32(CODE + i * 4, c.code[i]);
    // Other code for one of the runs. After that, the JIT may use its first blocks again.
    const bool is_changed = variant == 2 && c.seed % 2 == 1 && LeaveOutInstruction(c);
    FillMemory(r, c.bits);
    RandomState(r, c.bits, c.odd_offset, c.globals, variant);
    if (variant > 0 && r.P(30))
      g_ppc->ps[r.U(32)].SetPS0(FpValue(r, c.bits));
    // Values that fit into singles, but aren't: the first times often, later as told.
    static const char* const formats = getenv("FORMATS");
    g_format_seed = r.g();
    g_format_changes = 100;
    if (variant > 0)
      ChangeFormats();
    g_format_changes = formats ? atoi(formats) : variant == 2 ? 20 : 0;
    static Shot init, ref, jit;
    if (g_pending_interrupt)
    {
      const u32 handler[] = {D(36, 0, 0, 0x34), Spr(339, 0, 26), D(36, 0, 0, 0x3C),
                             D(32, 0, 0, 0x34), 0x4C000064};
      for (u32 i = 0; i < 5; ++i)
        WriteGuest32(0x500 + i * 4, handler[i]);
      g_ppc->msr.EE = 0;
      g_ppc->Exceptions |= EXCEPTION_EXTERNAL_INT;
    }
    g_gather.clear();
    ClearOtherMemory();
    init.Take();
    g_max_ticks = g_system->GetCoreTiming().GetTicks() + 200000;
    g_saw_subnormal = false;
    RunCore(false);
    const bool saw_subnormal = g_saw_subnormal;
    // (The interpreter takes such exceptions late.)
    g_is_misaligned = ReadGuest32(0x80000000 | ALIGNMENT_NOTE) != 0 ||
                      (g_ppc->Exceptions & EXCEPTION_ALIGNMENT) != 0;
    if (is_changed && (g_has_wrong_address || g_timeout || g_is_misaligned))
    {
      g_has_wrong_address = false;
      continue;
    }
    if (g_has_wrong_address)
      _exit(WRONG_PROGRAM);
    if (g_timeout)
    {
      if (verbose)
        printf("  (endless in the interpreter)\n");
      return "";
    }
    ref.Take();
    init.Restore();
    g_max_ticks = g_system->GetCoreTiming().GetTicks() + 400000;
    if (variant == 3 && c.seed % 4 == 0)
      RestartSession(c.seed % 32 == 0 ? std::optional(r.g()) : std::nullopt);
    // The code may have been changed by the last run; as if by the program that loads it.
    // (That takes the blocks out of use. They're used again if the code is still the same.)
    g_system->GetJitInterface().InvalidateICache(CODE, 0xC000, true);
    if (with_handler)
      g_system->GetJitInterface().InvalidateICache(0x80000C00, 0x20, true);
    if ((c.seed + variant) % 3 == 0)
      g_system->GetJitInterface().ClearSafe();
    static const char* const history =
        getenv("HISTORY");  // percent of the branches that it remembers something about
    if (history)
      HarnessAccess::GuessWays(*g_jit, c.seed * 31 + variant, atoi(history), CODE,
                               u32(CODE + c.code.size() * 4), ReadGuest32);
    // Short time slices for some, with or without events, so that they end in all kinds of places.
    if (getenv("SLICE"))
    {
      g_poll_period = atoi(getenv("SLICE"));
    }
    else if ((variant & 1) != 0)
    {
      const u32 length = 1 + r.U(r.P(50) ? 30 : 400);
      if (((c.seed ^ (variant >> 1)) & 1) != 0)
        CoreTiming::g_max_slice_length = length;
      else
        g_poll_period = length;
    }
    RunCore(true);
    g_poll_period = 5000;
    CoreTiming::g_max_slice_length = MAX_SLICE_LENGTH;
    const bool timeout = g_timeout;
    jit.Take();
    if (getenv("DUMPJIT") && (u32)atoi(getenv("DUMPJIT")) == (u32)variant)
      HarnessAccess::Blocks(*g_jit).RunOnBlocks(Core::CPUThreadGuard{*g_system},
                                                [&](const JitBlock& b) { DumpBlock(b, stdout); });
    g_fp_tolerance = tolerance;
    std::string diff = Compare(ref.s, jit.s, false);
    g_fp_tolerance = 0;
    // Where the exception handlers keep r0 and r3 meanwhile: values that nothing needs any more may
    // differ.
    for (const u32 slot : {0x24, 0x2C, 0x34})
      memcpy(&jit.s.ram[slot], &ref.s.ram[slot], 4);
    diff += CompareWindow(ref.s.ram, jit.s.ram, 0x80000000, !c.bits);
    diff += CompareWindow(ref.ex, jit.ex, 0x90000000, !c.bits);
    diff += CompareWindow(ref.l1, jit.l1, 0xE0000000, !c.bits);
    if (timeout)
      diff += "  only the JIT timed out\n";
    const char* odd_use = nullptr;
    if (!diff.empty())
    {
      if (saw_subnormal || (!c.bits && HasSubnormalSingle(ref.s)))
      {
        odd_use = "there are subnormal singles";
      }
      else
      {
        init.Restore();
        g_max_ticks = g_system->GetCoreTiming().GetTicks() + 200000;
        odd_use = FindOddUse();
      }
    }
    if (odd_use)
    {
      if (verbose)
        printf("case %u, variant %d:\n%s  (ignored: %s)\n", c.seed, variant, diff.c_str(), odd_use);
      if (g_shared)
        g_shared[2]++;
      continue;
    }
    if (!diff.empty())
      diffs += "variant " + std::to_string(variant) + ":\n" + diff;
    if (!diff.empty() && getenv("FPRS"))
    {
      const auto* a = (const PowerPC::PowerPCState*)ref.s.state.data();
      const auto* b = (const PowerPC::PowerPCState*)jit.s.state.data();
      for (u32 i = 0; i < 32; ++i)
        printf("f%-2u %016llx %016llx  (jit: %016llx %016llx)\n", i,
               (unsigned long long)a->ps[i].PS0AsU64(), (unsigned long long)a->ps[i].PS1AsU64(),
               (unsigned long long)b->ps[i].PS0AsU64(), (unsigned long long)b->ps[i].PS1AsU64());
    }
  }
  return diffs;
}

// In a child process: 0 the same, 1 different, 2 also with a wrong address in the JIT, 3 crashed,
// or WRONG_PROGRAM. Plus 8 for differences after an alignment exception.
static int RunIsolated(const Case& c, bool quiet)
{
  fflush(stdout);
  const pid_t pid = fork();
  if (pid == 0)
  {
    if (quiet)
    {
      freopen("/dev/null", "w", stdout);
      freopen("/dev/null", "w", stderr);
    }
    g_shared = nullptr;
    alarm(20);
    const std::string diff = RunCase(c, true);
    fputs(diff.c_str(), stdout);
    fflush(stdout);
    _exit(diff.empty() ? 0 : (g_has_wrong_address ? 2 : 1) + (g_is_misaligned ? 8 : 0));
  }
  int status = 0;
  waitpid(pid, &status, 0);
  return WIFEXITED(status) ? WEXITSTATUS(status) : 4;
}

static void Minimize(Case& c)
{
  const int kind = RunIsolated(c, true);
  if (kind == 0 || kind == WRONG_PROGRAM)
  {
    printf("(doesn't happen in a fresh process)\n");
    return;
  }
  bool progress = true;
  while (progress)
  {
    progress = false;
    for (size_t chunk = std::max<size_t>(1, c.code.size() / 4); chunk >= 1; chunk /= 2)
      for (size_t i = 0; i < c.code.size(); i += chunk)
      {
        Case t = c;
        bool any = false;
        for (size_t k = i; k < std::min(i + chunk, c.code.size()); ++k)
          if (t.code[k] != NOP && !t.needed.contains(k) &&
              t.code[k] != (18u << 26 | ((END_PC - (CODE + k * 4)) & 0x03FFFFFC)))
          {
            t.code[k] = NOP;
            any = true;
          }
        if (!any)
          continue;
        if (RunIsolated(t, true) == kind)
        {
          c = t;
          progress = true;
        }
      }
  }
}
}  // namespace Fuzz

int FuzzMain(int argc, char** argv)
{
  using namespace Fuzz;
  g_poll_period = 400;
  const u32 first = argc > 1 ? strtoul(argv[1], nullptr, 0) : 1;
  const u32 count = argc > 2 ? strtoul(argv[2], nullptr, 0) : 1000;
  const int max_failures = getenv("FAILURES") ? atoi(getenv("FAILURES")) : 1;
  ChooseMultiplyAdds(true);
  g_nan_to_zero = true;
  Common::RegisterMsgAlertHandler([](const char*, const char* text, bool, Common::MsgType) {
    fprintf(stderr, "%s\n", text);
    g_has_wrong_address = true;
    return true;
  });
  if (count == 1 && !getenv("MIN"))
  {
    Case c = MakeCase(first);
    if (getenv("REDUCED"))
    {
      const std::string name = "/tmp/reduced_" + std::to_string(first) + ".bin";
      FILE* f = fopen(name.c_str(), "rb");
      if (!f || fread(c.code.data(), 4, c.code.size(), f) != c.code.size())
      {
        printf("no %s\n", name.c_str());
        return 2;
      }
      fclose(f);
    }
    PrintCase(c);
    const int rc = RunIsolated(c, false);
    printf("result: %d\n", rc);
    return rc;
  }
  int* shared =
      (int*)mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  g_shared = shared;
  int failures = 0;
  u32 seed = first;
  while (seed < first + count && failures < max_failures)
  {
    fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0)
    {
      freopen("/dev/null", "w", stderr);
      const int compiled_before = shared[4];
      const int revived_before = shared[5];
      const int jobs_before = shared[6];
      for (u32 s = seed; s < first + count; ++s)
      {
        shared[0] = s;
        alarm(30);
        const std::string diff = RunCase(MakeCase(s), getenv("VERBOSE") != nullptr);
        shared[1]++;
        const auto [compiled, revived] = HarnessAccess::GetBlockCounts(*g_jit);
        shared[4] = compiled_before + g_old_blocks.first + compiled;
        shared[5] = revived_before + g_old_blocks.second + revived;
        shared[6] = jobs_before + g_jobs;
        if (!diff.empty())
        {
          printf("in case %u, %s", s, diff.c_str());
          fflush(stdout);
          _exit(1);
        }
      }
      _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
      break;
    seed = shared[0];
    if (WIFEXITED(status) && WEXITSTATUS(status) == WRONG_PROGRAM)
    {
      shared[3]++;
      seed++;
      continue;
    }
    failures++;
    printf("---- case %u failed (%s)\n", seed,
           WIFEXITED(status) ? WEXITSTATUS(status) == 1 ? "different" : "crash" : "killed");
    Case c = MakeCase(seed);
    Minimize(c);
    PrintCase(c);
    if (FILE* f = fopen(("/tmp/reduced_" + std::to_string(seed) + ".bin").c_str(), "wb"))
    {
      fwrite(c.code.data(), 4, c.code.size(), f);
      fclose(f);
    }
    RunIsolated(c, false);
    seed++;
  }
  printf("%d cases run, %d failures, %d differences with odd uses of numbers ignored", shared[1],
         failures, shared[2]);
  if (shared[3] != 0)
    printf(", %d programs with wrong addresses left out", shared[3]);
  printf("; %d blocks compiled, %d of them on the other core, %d used again\n", shared[4],
         shared[6], shared[5]);
  if (HarnessAccess::HasWorker(*g_jit) && count >= 50 && shared[6] == 0)
  {
    printf("The other core had nothing to do\n");
    return 1;
  }
  return failures != 0;
}
