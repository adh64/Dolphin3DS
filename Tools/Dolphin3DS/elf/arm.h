// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Runs functions of a compiled 3DS program (ARMv6K + VFPv2, ARM state) one instruction at a time,
// for tests of single functions on a PC. There is no 3DS here: no system, no GPU, no services.
// Calls to chosen functions (allocator, files, ...) are replaced by host code ("hooks").
#pragma once

#include <cfenv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include <sys/mman.h>

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using s8 = int8_t;
using s16 = int16_t;
using s32 = int32_t;
using s64 = int64_t;

class Arm
{
public:
  u32 r[16]{};
  bool N = false, Z = false, C = false, V = false, Q = false;
  u32 ge = 0;
  bool E = false;
  union
  {
    u32 s[32];
    u64 d[16];
  };
  u32 fpscr = 0;
  u32 tls_register = 0;
  u64 instructions = 0;
  u64 limit = 0;
  u8* const mem;
  std::unordered_map<u32, std::function<void(Arm&)>> hooks;
  std::function<void(Arm&, u32)> svc;
  std::function<void(Arm&, const std::string&)> on_fail;
  std::function<void(Arm&, u32)> trace;  // called before each instruction, if set
  bool failed = false;
  u32 trace_ring[64]{};
  u32 trace_pos = 0;

  Arm()
      : mem(static_cast<u8*>(mmap(nullptr, size_t(1) << 32, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0)))
  {
    std::memset(d, 0, sizeof(d));
    hook_page.resize(1 << 20);
  }

  // A core with the modes of the processor, for the system of the bare metal version. The memory
  // belongs to somebody else, who says for each page whether it can be read (1) and written (2).
  // Everything else goes to on_access, which returns false for a data abort.
  Arm(u8* memory, const u8* page_rights_) : mem(memory), page_rights(page_rights_)
  {
    std::memset(d, 0, sizeof(d));
    hook_page.resize(1 << 20);
  }
  const u8* const page_rights = nullptr;
  std::function<bool(Arm&, u32 address, u32 size, bool write)> on_access;
  std::function<void(Arm&, u32 address)> on_misaligned;
  std::function<void(Arm&, u32 insn)> on_system_register;
  enum Mode : u32
  {
    USER = 0x10,
    FIQ = 0x11,
    IRQ = 0x12,
    SUPERVISOR = 0x13,
    ABORT = 0x17,
    UNDEFINED = 0x1B,
    SYSTEM = 0x1F,
  };
  u32 mode = USER;
  bool interrupts_off = false;
  bool is_waiting = false;  // WFI
  bool has_aborted = false;
  u32 fpexc = 0x40000000;
  u32 vectors = 0xFFFF0000;

  u32 GetCpsr() const
  {
    return (u32(N) << 31) | (u32(Z) << 30) | (u32(C) << 29) | (u32(V) << 28) | (u32(Q) << 27) |
           (ge << 16) | (u32(E) << 9) | (u32(interrupts_off) << 7) | mode;
  }
  void SetCpsr(u32 v)
  {
    N = v >> 31;
    Z = (v >> 30) & 1;
    C = (v >> 29) & 1;
    V = (v >> 28) & 1;
    Q = (v >> 27) & 1;
    ge = (v >> 16) & 15;
    E = (v >> 9) & 1;
    SetControl(v);
  }
  void SetControl(u32 v)
  {
    interrupts_off = (v >> 7) & 1;
    SetMode(v & 31);
    if (v & 0x20)
      Fail("return to Thumb code");
  }
  void SetMode(u32 new_mode)
  {
    Bank& from = GetBank(mode);
    from.sp = r[13];
    from.lr = r[14];
    mode = new_mode;
    const Bank& to = GetBank(mode);
    r[13] = to.sp;
    r[14] = to.lr;
  }
  // What the processor does for an interrupt, a system call and so on.
  void EnterException(u32 new_mode, u32 offset, u32 return_address)
  {
    const u32 cpsr = GetCpsr();
    SetMode(new_mode);
    GetBank(mode).spsr = cpsr;
    interrupts_off = true;
    E = false;
    r[14] = return_address;
    r[15] = vectors + offset;
  }

  void Hook(u32 address, std::function<void(Arm&)> function)
  {
    hooks[address] = std::move(function);
    hook_page[address >> 12] = true;
  }

  template <typename T>
  T Read(u32 a) const
  {
    T v;
    std::memcpy(&v, mem + a, sizeof(T));
    return v;
  }
  template <typename T>
  void Write(u32 a, T v)
  {
    std::memcpy(mem + a, &v, sizeof(T));
  }
  std::string String(u32 a) const { return reinterpret_cast<const char*>(mem + a); }

  // These instructions raise a data abort for such an address, whatever the processor's settings.
  void FailToAlign(const char* what, u32 address)
  {
    if (!on_misaligned)
      return Fail(std::string("unaligned ") + what);
    on_misaligned(*this, address);
    has_aborted = true;
  }
  void Fail(const std::string& what)
  {
    if (failed)
      return;
    failed = true;
    char text[96];
    std::snprintf(text, sizeof(text), " at %08X (%08X)", current, Read<u32>(current));
    if (on_fail)
      on_fail(*this, what + text);
  }

  // What each thread has its own of.
  struct Context
  {
    u32 r[16];
    bool N, Z, C, V, Q;
    u32 ge;
    bool E;
    u64 d[16];
    u32 fpscr;
    u32 tls_register;
  };
  Context GetContext() const
  {
    Context context{.r = {},
                    .N = N,
                    .Z = Z,
                    .C = C,
                    .V = V,
                    .Q = Q,
                    .ge = ge,
                    .E = E,
                    .d = {},
                    .fpscr = fpscr,
                    .tls_register = tls_register};
    std::memcpy(context.r, r, sizeof(r));
    std::memcpy(context.d, d, sizeof(d));
    return context;
  }
  void SetContext(const Context& context)
  {
    std::memcpy(r, context.r, sizeof(r));
    N = context.N;
    Z = context.Z;
    C = context.C;
    V = context.V;
    Q = context.Q;
    ge = context.ge;
    E = context.E;
    std::memcpy(d, context.d, sizeof(d));
    fpscr = context.fpscr;
    tls_register = context.tls_register;
    exclusive = false;
  }

  // Runs until the function returns to RETURN_ADDRESS.
  static constexpr u32 RETURN_ADDRESS = 0xFFFF0000;
  bool Run(u32 pc)
  {
    const u32 saved_lr = r[14];
    const u32 saved_pc = r[15];
    r[14] = RETURN_ADDRESS;
    r[15] = pc;
    const u64 end = limit ? instructions + limit : ~u64(0);
    while (r[15] != RETURN_ADDRESS && !failed)
    {
      Step();
      if (instructions > end)
        Fail("instruction limit reached");
    }
    r[14] = saved_lr;
    r[15] = saved_pc;
    return !failed;
  }

  u32 Call(u32 pc, std::initializer_list<u32> args = {})
  {
    int i = 0;
    const u32 sp = r[13];
    std::vector<u32> stack;
    for (u32 a : args)
    {
      if (i < 4)
        r[i] = a;
      else
        stack.push_back(a);
      ++i;
    }
    if (stack.size() & 1)
      stack.push_back(0);
    r[13] -= u32(stack.size() * 4);
    for (size_t k = 0; k < stack.size(); ++k)
      Write<u32>(r[13] + u32(k * 4), stack[k]);
    Run(pc);
    r[13] = sp;
    return r[0];
  }

private:
  struct Bank
  {
    u32 sp = 0, lr = 0, spsr = 0;
  };
  Bank banks[6];
  Bank& GetBank(u32 which)
  {
    switch (which)
    {
    case USER:
    case SYSTEM:
      return banks[0];
    case SUPERVISOR:
      return banks[1];
    case IRQ:
      return banks[2];
    case ABORT:
      return banks[3];
    case UNDEFINED:
      return banks[4];
    default:
      return banks[5];
    }
  }
  bool IsSystem() const { return page_rights != nullptr; }

  std::vector<bool> hook_page;
  u32 current = 0;
  bool exclusive = false;
  u32 exclusive_address = 0;
  u32 exclusive_value = 0;

  static u32 Ror(u32 v, u32 n)
  {
    n &= 31;
    return n ? (v >> n) | (v << (32 - n)) : v;
  }
  bool Cond(u32 cond) const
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
    default:
      return true;
    }
  }
  u32 R(u32 n) const { return n == 15 ? current + 8 : r[n]; }

  u32 Shifter(u32 insn, bool& carry)
  {
    carry = C;
    if (insn & 0x02000000)
    {
      const u32 rot = (insn >> 7) & 30;
      const u32 v = Ror(insn & 0xFF, rot);
      if (rot)
        carry = v >> 31;
      return v;
    }
    const u32 type = (insn >> 5) & 3;
    u32 v = R(insn & 15);
    if (insn & 0x10)
    {
      if ((insn & 15) == 15)
        v += 4;
      const u32 n = r[(insn >> 8) & 15] & 0xFF;
      if (n == 0)
        return v;
      switch (type)
      {
      case 0:
        carry = n <= 32 && ((v >> (32 - n)) & 1);
        return n < 32 ? v << n : 0;
      case 1:
        carry = n <= 32 && ((v >> (n - 1)) & 1);
        return n < 32 ? v >> n : 0;
      case 2:
        if (n >= 32)
        {
          carry = v >> 31;
          return u32(s32(v) >> 31);
        }
        carry = (v >> (n - 1)) & 1;
        return u32(s32(v) >> n);
      default:
        v = Ror(v, n);
        carry = v >> 31;
        return v;
      }
    }
    const u32 n = (insn >> 7) & 31;
    switch (type)
    {
    case 0:
      if (n == 0)
        return v;
      carry = (v >> (32 - n)) & 1;
      return v << n;
    case 1:
      if (n == 0)
      {
        carry = v >> 31;
        return 0;
      }
      carry = (v >> (n - 1)) & 1;
      return v >> n;
    case 2:
      if (n == 0)
      {
        carry = v >> 31;
        return u32(s32(v) >> 31);
      }
      carry = (v >> (n - 1)) & 1;
      return u32(s32(v) >> n);
    default:
      if (n == 0)
      {
        const u32 result = (u32(C) << 31) | (v >> 1);
        carry = v & 1;
        return result;
      }
      v = Ror(v, n);
      carry = v >> 31;
      return v;
    }
  }

  u32 Add(u32 a, u32 b, u32 c, bool set)
  {
    const u64 wide = u64(a) + b + c;
    const u32 result = u32(wide);
    if (set)
    {
      C = wide >> 32;
      V = (~(a ^ b) & (a ^ result)) >> 31;
      N = result >> 31;
      Z = result == 0;
    }
    return result;
  }

  void SetReg(u32 rd, u32 v)
  {
    if (rd == 15)
    {
      if (v & 1)
        Fail("branch to Thumb code");
      r[15] = v & ~3u;
    }
    else
    {
      r[rd] = v;
    }
  }

public:
  // Runs one instruction, or the hook that's there.
  void Step()
  {
    current = r[15];
    trace_ring[trace_pos++ & 63] = current;
    if (trace)
      trace(*this, current);
    if (hook_page[current >> 12])
    {
      const auto it = hooks.find(current);
      if (it != hooks.end())
      {
        it->second(*this);
        if (r[15] == current)
          r[15] = r[14] & ~1u;
        return;
      }
    }
    if (current < 0x1000)
      return Fail("jump to a null pointer");
    ++instructions;
    const u32 insn = Read<u32>(current);
    r[15] = current + 4;
    const u32 cond = insn >> 28;
    if (cond == 15)
      return Unconditional(insn);
    if (cond != 14 && !Cond(cond))
      return;
    switch ((insn >> 25) & 7)
    {
    case 0:
      if ((insn & 0x90) == 0x90)
        return MultiplyOrExtraLoadStore(insn);
      if ((insn & 0x01900000) == 0x01000000)
        return Miscellaneous(insn);
      return DataProcessing(insn);
    case 1:
      if ((insn & 0x01900000) == 0x01000000)
      {
        if ((insn & 0x0FF0F000) == 0x0320F000)
        {
          if (((insn >> 16) & 15) != 0)
            Msr(insn, Ror(insn & 0xFF, (insn >> 7) & 30));
          else if ((insn & 0xFF) == 3)
            is_waiting = IsSystem();
          return;  // otherwise a hint (NOP, YIELD, WFE, SEV)
        }
        return Fail("unknown instruction");
      }
      return DataProcessing(insn);
    case 2:
      return LoadStore(insn, insn & 0xFFF);
    case 3:
    {
      if (insn & 0x10)
        return Media(insn);
      bool carry;
      const u32 offset = Shifter(insn & ~0x02000000u, carry);
      return LoadStore(insn, offset);
    }
    case 4:
      return LoadStoreMultiple(insn);
    case 5:
    {
      const u32 target = current + 8 + (s32(insn << 8) >> 6);
      if (insn & 0x01000000)
        r[14] = current + 4;
      r[15] = target;
      return;
    }
    case 6:
      return VfpLoadStore(insn);
    default:
      if (insn & 0x01000000)
      {
        if (svc)
          svc(*this, insn & 0xFFFFFF);
        else if (IsSystem())
          EnterException(SUPERVISOR, 8, current + 4);
        else
          Fail("system call");
        return;
      }
      return Coprocessor(insn);
    }
  }

private:
  void Unconditional(u32 insn)
  {
    if ((insn & 0xFD70F000) == 0xF550F000)  // PLD
      return;
    if ((insn & 0xFFFFFDFF) == 0xF1010000)
    {
      E = (insn >> 9) & 1;
      return;
    }
    if ((insn & 0xFFF10020) == 0xF1000000)  // CPS
    {
      if (!IsSystem())
        return;
      if ((insn & 0x80080) == 0x80080)
        interrupts_off = (insn >> 18) & 1;
      if (insn & 0x20000)
        SetMode(insn & 31);
      return;
    }
    if (IsSystem() && (insn & 0xFE5FFFE0) == 0xF84D0500)  // SRS
    {
      const u32 which = insn & 31;
      const bool up = (insn >> 23) & 1, pre = (insn >> 24) & 1;
      const u32 base = which == mode ? r[13] : GetBank(which).sp;
      const u32 address = up ? base + (pre ? 4 : 0) : base - 8 + (pre ? 0 : 4);
      Check(address, 8, true);
      if (failed)
        return;
      Write<u32>(address, r[14]);
      Write<u32>(address + 4, GetBank(mode).spsr);
      if (insn & 0x200000)
        (which == mode ? r[13] : GetBank(which).sp) = up ? base + 8 : base - 8;
      return;
    }
    if (IsSystem() && (insn & 0xFE50FFFF) == 0xF8100A00)  // RFE
    {
      const u32 rn = (insn >> 16) & 15;
      const bool up = (insn >> 23) & 1, pre = (insn >> 24) & 1;
      const u32 base = r[rn];
      const u32 address = up ? base + (pre ? 4 : 0) : base - 8 + (pre ? 0 : 4);
      Check(address, 8, false);
      if (failed)
        return;
      const u32 pc = Read<u32>(address);
      const u32 cpsr = Read<u32>(address + 4);
      if (insn & 0x200000)
        r[rn] = up ? base + 8 : base - 8;
      SetCpsr(cpsr);
      r[15] = pc;
      return;
    }
    if (insn == 0xF57FF01F)  // CLREX
    {
      exclusive = false;
      return;
    }
    if ((insn & 0xFE000000) == 0xFA000000)
    {
      // That's Thumb code, so it has to be a function with a hook.
      const u32 target = current + 8 + static_cast<u32>(s32(insn << 8) >> 6) + ((insn >> 23) & 2);
      if (hooks.count(target) == 0)
        return Fail("BLX to Thumb code");
      r[14] = current + 4;
      r[15] = target;
      return;
    }
    if ((insn & 0xFF000000) == 0xFE000000)
      return Coprocessor(insn);
    Fail("unknown instruction");
  }

  void DataProcessing(u32 insn)
  {
    bool carry;
    const u32 b = Shifter(insn, carry);
    const u32 rn = (insn >> 16) & 15;
    u32 a = R(rn);
    if (rn == 15 && (insn & 0x02000010) == 0x10)
      a += 4;
    const u32 rd = (insn >> 12) & 15;
    const bool set = (insn >> 20) & 1;
    const u32 op = (insn >> 21) & 15;
    u32 result;
    bool logical = false;
    switch (op)
    {
    case 0:
      result = a & b;
      logical = true;
      break;
    case 1:
      result = a ^ b;
      logical = true;
      break;
    case 2:
      result = Add(a, ~b, 1, set);
      break;
    case 3:
      result = Add(b, ~a, 1, set);
      break;
    case 4:
      result = Add(a, b, 0, set);
      break;
    case 5:
      result = Add(a, b, C, set);
      break;
    case 6:
      result = Add(a, ~b, C, set);
      break;
    case 7:
      result = Add(b, ~a, C, set);
      break;
    case 8:
      result = a & b;
      logical = true;
      break;
    case 9:
      result = a ^ b;
      logical = true;
      break;
    case 10:
      Add(a, ~b, 1, true);
      return;
    case 11:
      Add(a, b, 0, true);
      return;
    case 12:
      result = a | b;
      logical = true;
      break;
    case 13:
      result = b;
      logical = true;
      break;
    case 14:
      result = a & ~b;
      logical = true;
      break;
    default:
      result = ~b;
      logical = true;
      break;
    }
    if (logical && set)
    {
      N = result >> 31;
      Z = result == 0;
      C = carry;
    }
    if (op == 8 || op == 9)
      return;
    if (rd == 15 && set)
      return Fail("exception return");
    SetReg(rd, result);
  }

  void Msr(u32 insn, u32 v)
  {
    if (insn & 0x00400000)
    {
      if (!IsSystem())
        return Fail("MSR SPSR");
      u32 mask = 0;
      for (u32 i = 0; i < 4; ++i)
        mask |= (insn & (0x10000u << i)) ? 0xFFu << (i * 8) : 0;
      u32& spsr = GetBank(mode).spsr;
      spsr = (spsr & ~mask) | (v & mask);
      return;
    }
    if (IsSystem() && (insn & 0x00010000))
      SetControl(v);
    if (insn & 0x00080000)
    {
      N = v >> 31;
      Z = (v >> 30) & 1;
      C = (v >> 29) & 1;
      V = (v >> 28) & 1;
      Q = (v >> 27) & 1;
    }
    if (insn & 0x00040000)
      ge = (v >> 16) & 15;
    if (insn & 0x00020000)
      E = (v >> 9) & 1;
  }

  void Miscellaneous(u32 insn)
  {
    const u32 op = (insn >> 21) & 3;
    const u32 op2 = (insn >> 4) & 15;
    const u32 rm = insn & 15;
    if (insn & 0x80)
    {
      // Signed halfword multiplies.
      const u32 rd = (insn >> 16) & 15, rn = (insn >> 12) & 15, rs = (insn >> 8) & 15;
      const s32 x = (insn & 0x20) ? s32(r[rm]) >> 16 : s32(r[rm] << 16) >> 16;
      const s32 y = (insn & 0x40) ? s32(r[rs]) >> 16 : s32(r[rs] << 16) >> 16;
      if (op == 0)
      {
        const s64 v = s64(x) * y + s32(r[rn]);
        if (v != s32(v))
          Q = true;
        r[rd] = u32(v);
      }
      else if (op == 1)
      {
        const s64 product = (s64(s32(r[rm])) * y) >> 16;
        if (insn & 0x20)
        {
          r[rd] = u32(product);
        }
        else
        {
          const s64 v = product + s32(r[rn]);
          if (v != s32(v))
            Q = true;
          r[rd] = u32(v);
        }
      }
      else if (op == 2)
      {
        const u64 v = ((u64(r[rd]) << 32) | r[rn]) + u64(s64(x) * y);
        r[rn] = u32(v);
        r[rd] = u32(v >> 32);
      }
      else
      {
        r[rd] = u32(x * y);
      }
      return;
    }
    switch (op2)
    {
    case 0:
      if (op & 1)
        return Msr(insn, r[rm]);
      r[(insn >> 12) & 15] = op == 2 ? GetBank(mode).spsr : GetCpsr();
      return;
    case 1:
      if (op == 1)
        return SetReg(15, R(rm));
      if (op == 3)
      {
        r[(insn >> 12) & 15] = r[rm] ? __builtin_clz(r[rm]) : 32;
        return;
      }
      break;
    case 3:
      if (op == 1)
      {
        const u32 target = r[rm];
        r[14] = current + 4;
        return SetReg(15, target);
      }
      break;
    case 5:
    {
      const s64 a = s32(r[rm]);
      s64 b = s32(r[(insn >> 16) & 15]);
      if (op & 2)
        b = Saturate(b * 2);
      const s64 v = (op & 1) ? a - b : a + b;
      r[(insn >> 12) & 15] = u32(Saturate(v));
      return;
    }
    default:
      break;
    }
    Fail("unknown instruction");
  }
  s64 Saturate(s64 v)
  {
    if (v > 0x7FFFFFFF)
    {
      Q = true;
      return 0x7FFFFFFF;
    }
    if (v < -s64(0x80000000))
    {
      Q = true;
      return -s64(0x80000000);
    }
    return v;
  }

  void MultiplyOrExtraLoadStore(u32 insn)
  {
    const u32 op2 = (insn >> 5) & 3;
    if (op2 == 0)
    {
      if (insn & 0x01000000)
        return Synchronization(insn);
      const u32 rd = (insn >> 16) & 15, rn = (insn >> 12) & 15, rs = (insn >> 8) & 15,
                rm = insn & 15;
      const bool set = (insn >> 20) & 1;
      const u32 op = (insn >> 21) & 7;
      switch (op)
      {
      case 0:
      case 1:
      {
        const u32 v = r[rm] * r[rs] + (op == 1 ? r[rn] : 0);
        r[rd] = v;
        if (set)
        {
          N = v >> 31;
          Z = v == 0;
        }
        return;
      }
      case 2:
      {
        const u64 v = u64(r[rm]) * r[rs] + r[rn] + r[rd];
        r[rn] = u32(v);
        r[rd] = u32(v >> 32);
        return;
      }
      case 4:
      case 5:
      case 6:
      case 7:
      {
        u64 v = op < 6 ? u64(r[rm]) * r[rs] : u64(s64(s32(r[rm])) * s32(r[rs]));
        if (op & 1)
          v += (u64(r[rd]) << 32) | r[rn];
        r[rn] = u32(v);
        r[rd] = u32(v >> 32);
        if (set)
        {
          N = v >> 63;
          Z = v == 0;
        }
        return;
      }
      default:
        return Fail("unknown multiply");
      }
    }
    // Halfword, signed byte and doubleword loads and stores.
    const u32 rn = (insn >> 16) & 15, rd = (insn >> 12) & 15;
    const u32 offset = (insn & 0x00400000) ? ((insn >> 4) & 0xF0) | (insn & 15) : r[insn & 15];
    const u32 base = R(rn);
    const u32 moved = (insn & 0x00800000) ? base + offset : base - offset;
    const bool pre = (insn >> 24) & 1;
    const u32 address = pre ? moved : base;
    const bool load = (insn >> 20) & 1;
    u32 value = 0;
    if (load)
    {
      Check(address, op2 == 2 ? 1 : 2, false);
      if (failed || has_aborted)
        return;
      const u16 half = E ? __builtin_bswap16(Read<u16>(address)) : Read<u16>(address);
      value = op2 == 1 ? half : op2 == 2 ? u32(s32(Read<s8>(address))) : u32(s32(s16(half)));
    }
    else if (op2 == 1)
    {
      Check(address, 2, true);
      if (failed || has_aborted)
        return;
      Write<u16>(address, E ? __builtin_bswap16(u16(r[rd])) : u16(r[rd]));
    }
    else
    {
      if (address & 3)
        return FailToAlign("LDRD/STRD", address);
      Check(address, 8, op2 == 3);
      if (failed || has_aborted)
        return;
      if (op2 == 3)
      {
        Write<u32>(address, Order(r[rd]));
        Write<u32>(address + 4, Order(r[rd + 1]));
      }
    }
    if (!pre || (insn & 0x00200000))
      r[rn] = moved;
    if (load)
    {
      SetReg(rd, value);
    }
    else if (op2 == 2)
    {
      const u32 first = Order(Read<u32>(address)), second = Order(Read<u32>(address + 4));
      r[rd] = first;
      r[rd + 1] = second;
    }
  }

  // A word as it is in memory.
  u32 Order(u32 value) const { return E ? __builtin_bswap32(value) : value; }

  void Synchronization(u32 insn)
  {
    const u32 rn = (insn >> 16) & 15, rd = (insn >> 12) & 15, rm = insn & 15;
    const u32 address = r[rn];
    const u32 op = (insn >> 20) & 15;
    if (op == 0 || op == 4)
    {
      Check(address, op ? 1 : 4, true);
      if (failed || has_aborted)
        return;
      const u32 old = op ? Read<u8>(address) : Read<u32>(address);
      if (op)
        Write<u8>(address, u8(r[rm]));
      else
        Write<u32>(address, r[rm]);
      r[rd] = old;
      return;
    }
    const u32 size = (op >> 1) & 3;  // 0 word, 1 double, 2 byte, 3 halfword
    Check(address, size == 0 ? 4 : size == 1 ? 8 : size == 2 ? 1 : 2, !(op & 1));
    if (failed || has_aborted)
      return;
    if (op & 1)
    {
      exclusive = true;
      exclusive_address = address;
      exclusive_value = Read<u32>(address & ~3u);
      switch (size)
      {
      case 0:
        r[rd] = Read<u32>(address);
        break;
      case 1:
        r[rd] = Read<u32>(address);
        r[rd + 1] = Read<u32>(address + 4);
        break;
      case 2:
        r[rd] = Read<u8>(address);
        break;
      default:
        r[rd] = Read<u16>(address);
        break;
      }
      return;
    }
    // (Another core may have changed it.)
    if (!exclusive || exclusive_address != address ||
        (IsSystem() && exclusive_value != Read<u32>(address & ~3u)))
    {
      r[rd] = 1;
      return;
    }
    exclusive = false;
    switch (size)
    {
    case 0:
      Write<u32>(address, r[rm]);
      break;
    case 1:
      Write<u32>(address, r[rm]);
      Write<u32>(address + 4, r[rm + 1]);
      break;
    case 2:
      Write<u8>(address, u8(r[rm]));
      break;
    default:
      Write<u16>(address, u16(r[rm]));
      break;
    }
    r[rd] = 0;
  }

public:
  // Valid memory, as [first, last) ranges. Writes are allowed where `writable` is set.
  struct Range
  {
    u32 first, last;
    bool writable;
  };
  std::vector<Range> ranges;
  // Call this when `ranges` changes while the program runs.
  void ForgetLastRange() { last_range = {1, 0, false}; }

private:
  Range last_range{1, 0, false};
  void Check(u32 a, u32 size, bool write)
  {
    if (IsSystem())
    {
      const u8 need = write ? 2 : 1;
      if ((page_rights[a >> 12] & need) && (page_rights[(a + size - 1) >> 12] & need))
        return;
      if (!on_access(*this, a, size, write))
        has_aborted = true;
      return;
    }
    if (a >= last_range.first && a + size <= last_range.last && (!write || last_range.writable))
      return;
    for (const Range& range : ranges)
    {
      if (a >= range.first && a + size <= range.last && (!write || range.writable))
      {
        last_range = range;
        return;
      }
    }
    char text[64];
    std::snprintf(text, sizeof(text), "bad %s of %u bytes at %08X", write ? "write" : "read", size,
                  a);
    Fail(text);
  }

  void LoadStore(u32 insn, u32 offset)
  {
    const u32 rn = (insn >> 16) & 15, rd = (insn >> 12) & 15;
    const u32 base = R(rn);
    const u32 moved = (insn & 0x00800000) ? base + offset : base - offset;
    const bool pre = (insn >> 24) & 1;
    const u32 address = pre ? moved : base;
    const bool byte = (insn >> 22) & 1;
    Check(address, byte ? 1 : 4, !(insn & 0x00100000));
    if (failed || has_aborted)
      return;
    if (insn & 0x00100000)
    {
      u32 value = byte ? Read<u8>(address) : Read<u32>(address);
      if (!byte && E)
        value = __builtin_bswap32(value);
      if (!pre || (insn & 0x00200000))
        r[rn] = moved;
      SetReg(rd, value);
      return;
    }
    u32 value = rd == 15 ? current + 8 : r[rd];
    if (byte)
      Write<u8>(address, u8(value));
    else
      Write<u32>(address, E ? __builtin_bswap32(value) : value);
    if (!pre || (insn & 0x00200000))
      r[rn] = moved;
  }

  // LDM with the PC and the processor's state.
  void ReturnFromException(u32 insn)
  {
    const u32 rn = (insn >> 16) & 15;
    const u32 count = __builtin_popcount(insn & 0xFFFF);
    const u32 base = r[rn];
    const bool up = (insn >> 23) & 1, pre = (insn >> 24) & 1;
    u32 address = up ? base + (pre ? 4 : 0) : base - count * 4 + (pre ? 0 : 4);
    Check(address, count * 4, false);
    if (failed || has_aborted)
      return;
    if (insn & 0x00200000)
      r[rn] = up ? base + count * 4 : base - count * 4;
    for (u32 i = 0; i < 15; ++i)
    {
      if (!(insn & (1u << i)))
        continue;
      r[i] = Read<u32>(address);
      address += 4;
    }
    const u32 target = Read<u32>(address);
    SetCpsr(GetBank(mode).spsr);
    r[15] = target & ~3u;
  }

  void LoadStoreMultiple(u32 insn)
  {
    const u32 rn = (insn >> 16) & 15;
    const u32 list = insn & 0xFFFF;
    const u32 count = __builtin_popcount(list);
    const u32 base = r[rn];
    if (insn & 0x00400000)
    {
      if (!IsSystem())
        return Fail("LDM/STM of user registers");
      if ((insn & 0x00100000) && (list & 0x8000))
        return ReturnFromException(insn);
      if (insn & 0x00200000)
        return Fail("LDM/STM of user registers");
      const u32 first = (insn & 0x00800000) ? base + (((insn >> 24) & 1) ? 4 : 0) :
                                              base - count * 4 + (((insn >> 24) & 1) ? 0 : 4);
      Check(first, count * 4, !(insn & 0x00100000));
      const u32 old_mode = mode;
      SetMode(SYSTEM);
      for (u32 i = 0, address = first; i < 15; ++i)
      {
        if (!(list & (1u << i)))
          continue;
        if (insn & 0x00100000)
          r[i] = Read<u32>(address);
        else
          Write<u32>(address, r[i]);
        address += 4;
      }
      SetMode(old_mode);
      return;
    }
    const bool up = (insn >> 23) & 1, pre = (insn >> 24) & 1;
    u32 address = up ? base + (pre ? 4 : 0) : base - count * 4 + (pre ? 0 : 4);
    const u32 moved = up ? base + count * 4 : base - count * 4;
    if (address & 3)
      return FailToAlign("LDM/STM", address);
    Check(address, count * 4, !(insn & 0x00100000));
    if (failed || has_aborted)
      return;
    if (insn & 0x00100000)
    {
      if (insn & 0x00200000)
        r[rn] = moved;
      for (u32 i = 0; i < 16; ++i)
      {
        if (list & (1u << i))
        {
          SetReg(i, Order(Read<u32>(address)));
          address += 4;
        }
      }
      return;
    }
    for (u32 i = 0; i < 16; ++i)
    {
      if (list & (1u << i))
      {
        Write<u32>(address, Order(i == 15 ? current + 8 : r[i]));
        address += 4;
      }
    }
    if (insn & 0x00200000)
      r[rn] = moved;
  }

  void Media(u32 insn)
  {
    const u32 op1 = (insn >> 20) & 31, op2 = (insn >> 5) & 7;
    const u32 rn = (insn >> 16) & 15, rd = (insn >> 12) & 15, rs = (insn >> 8) & 15, rm = insn & 15;
    if (op1 < 8)
      return ParallelAdd(op1, op2, rd, r[rn], r[rm]);
    if (op1 < 16)
    {
      if (op2 == 3)
      {
        // Extend (and add).
        const u32 v = Ror(r[rm], (insn >> 7) & 24);
        const u32 add = rn == 15 ? 0 : r[rn];
        switch (op1)
        {
        case 8:
          r[rd] = Halves(add + u32(s32(s8(v))), (add >> 16) + u32(s32(s8(v >> 16))));
          return;
        case 10:
          r[rd] = add + u32(s32(s8(v)));
          return;
        case 11:
          r[rd] = add + u32(s32(s16(v)));
          return;
        case 12:
          r[rd] = Halves(add + (v & 0xFF), (add >> 16) + ((v >> 16) & 0xFF));
          return;
        case 14:
          r[rd] = add + (v & 0xFF);
          return;
        case 15:
          r[rd] = add + (v & 0xFFFF);
          return;
        default:
          return Fail("unknown extend");
        }
      }
      if (op1 == 8 && op2 == 5)
      {
        u32 v = 0;
        for (u32 i = 0; i < 4; ++i)
          v |= ((ge >> i) & 1 ? r[rn] : r[rm]) & (0xFFu << (i * 8));
        r[rd] = v;
        return;
      }
      if (op1 == 8 && (op2 & 1) == 0)
      {
        const u32 n = (insn >> 7) & 31;
        if (insn & 0x40)
          r[rd] = (r[rn] & 0xFFFF0000) | (u32(s32(r[rm]) >> (n ? n : 31)) & 0xFFFF);
        else
          r[rd] = (r[rn] & 0xFFFF) | ((r[rm] << n) & 0xFFFF0000);
        return;
      }
      if ((op2 & 1) == 0)
      {
        const u32 n = (insn >> 7) & 31;
        const s32 v = (insn & 0x40) ? s32(r[rm]) >> (n ? n : 31) : s32(r[rm] << n);
        const u32 bits = (insn >> 16) & 31;
        if ((op1 & 14) == 10)
        {
          const s64 high = (s64(1) << bits) - 1, low = -(s64(1) << bits);
          const s64 clamped = v > high ? high : v < low ? low : v;
          Q |= clamped != v;
          r[rd] = u32(clamped);
          return;
        }
        if ((op1 & 14) == 14)
        {
          const s64 high = (s64(1) << bits) - 1;
          const s64 clamped = v > high ? high : v < 0 ? 0 : v;
          Q |= clamped != v;
          r[rd] = u32(clamped);
          return;
        }
      }
      if (op2 == 1 && op1 == 10)
      {
        const s32 high = (1 << rn) - 1, low = -(1 << rn);
        const auto clamp = [&](s32 v) {
          Q |= v > high || v < low;
          return v > high ? high : v < low ? low : v;
        };
        r[rd] = Halves(u32(clamp(s16(r[rm]))), u32(clamp(s32(r[rm]) >> 16)));
        return;
      }
      if (op2 == 1 && op1 == 14)
      {
        const s32 high = (1 << rn) - 1;
        const auto clamp = [&](s32 v) {
          Q |= v > high || v < 0;
          return v > high ? high : v < 0 ? 0 : v;
        };
        r[rd] = Halves(u32(clamp(s16(r[rm]))), u32(clamp(s32(r[rm]) >> 16)));
        return;
      }
      if (op2 == 1 && op1 == 11)
      {
        r[rd] = __builtin_bswap32(r[rm]);
        return;
      }
      if (op2 == 5 && op1 == 11)
      {
        const u32 v = r[rm];
        r[rd] = ((v & 0x00FF00FF) << 8) | ((v >> 8) & 0x00FF00FF);
        return;
      }
      if (op2 == 5 && op1 == 15)
      {
        r[rd] = u32(s32(s16(__builtin_bswap16(u16(r[rm])))));
        return;
      }
      return Fail("unknown media instruction");
    }
    // Signed multiplies: rd is bits 16-19, ra bits 12-15 here.
    const u32 dest = rn, ra = rd;
    if (op1 == 24)
    {
      u32 sum = ra == 15 ? 0 : r[ra];
      for (u32 i = 0; i < 4; ++i)
        sum += u32(std::abs(s32((r[rm] >> (i * 8)) & 0xFF) - s32((r[rs] >> (i * 8)) & 0xFF)));
      r[dest] = sum;
      return;
    }
    if (op1 == 16 || op1 == 20)
    {
      const u32 y = (insn & 0x20) ? Ror(r[rs], 16) : r[rs];
      const s64 low = s64(s16(r[rm])) * s16(y), high = s64(s32(r[rm]) >> 16) * (s32(y) >> 16);
      const s64 v = (insn & 0x40) ? low - high : low + high;
      if (op1 == 20)
      {
        const u64 sum = ((u64(r[dest]) << 32) | r[ra]) + u64(v);
        r[ra] = u32(sum);
        r[dest] = u32(sum >> 32);
        return;
      }
      const s64 sum = v + (ra == 15 ? 0 : s32(r[ra]));
      Q |= sum != s32(sum);
      r[dest] = u32(sum);
      return;
    }
    if (op1 == 21)
    {
      const s64 product = s64(s32(r[rm])) * s32(r[rs]);
      const s64 round = (insn & 0x20) ? 0x80000000ll : 0;
      s64 v = product;
      if (ra != 15)
        v = (insn & 0x40) ? (s64(s32(r[ra])) << 32) - product : (s64(s32(r[ra])) << 32) + product;
      r[dest] = u32((v + round) >> 32);
      return;
    }
    Fail("unknown media instruction");
  }
  static u32 Halves(u32 low, u32 high) { return (low & 0xFFFF) | (high << 16); }

  void ParallelAdd(u32 op1, u32 op2, u32 rd, u32 a, u32 b)
  {
    const auto half = [](u32 v, u32 i) { return (v >> (i * 16)) & 0xFFFF; };
    const auto byte = [](u32 v, u32 i) { return (v >> (i * 8)) & 0xFF; };
    const bool is_signed = op1 < 4;
    const u32 kind = op1 & 3;  // 1 plain, 2 saturating, 3 halving
    if (kind == 0)
      return Fail("unknown parallel add");
    u32 result = 0, flags = 0;
    if (op2 < 4)
    {
      // ADD16, ASX, SAX, SUB16
      for (u32 i = 0; i < 2; ++i)
      {
        const u32 other = (op2 == 1 || op2 == 2) ? 1 - i : i;
        const bool subtract = op2 == 3 || (op2 == 1 && i == 0) || (op2 == 2 && i == 1);
        s32 x = is_signed ? s16(half(a, i)) : s32(half(a, i));
        s32 y = is_signed ? s16(half(b, other)) : s32(half(b, other));
        s32 v = subtract ? x - y : x + y;
        if (kind == 1)
          flags |= ((is_signed || subtract) ? v >= 0 : v > 0xFFFF) ? 3u << (i * 2) : 0;
        else if (kind == 2)
          v = is_signed ? std::max(-32768, std::min(32767, v)) : std::max(0, std::min(65535, v));
        else
          v >>= 1;
        result |= (u32(v) & 0xFFFF) << (i * 16);
      }
    }
    else if (op2 == 4 || op2 == 7)
    {
      for (u32 i = 0; i < 4; ++i)
      {
        s32 x = is_signed ? s8(byte(a, i)) : s32(byte(a, i));
        s32 y = is_signed ? s8(byte(b, i)) : s32(byte(b, i));
        s32 v = op2 == 7 ? x - y : x + y;
        if (kind == 1)
          flags |= ((is_signed || op2 == 7) ? v >= 0 : v > 0xFF) ? 1u << i : 0;
        else if (kind == 2)
          v = is_signed ? std::max(-128, std::min(127, v)) : std::max(0, std::min(255, v));
        else
          v >>= 1;
        result |= (u32(v) & 0xFF) << (i * 8);
      }
    }
    else
    {
      return Fail("unknown parallel add");
    }
    if (kind == 1)
      ge = flags;
    r[rd] = result;
  }

  // --- VFPv2 ---
  float F(u32 n) const
  {
    float v;
    std::memcpy(&v, &s[n], 4);
    return v;
  }
  double D(u32 n) const
  {
    double v;
    std::memcpy(&v, &d[n], 8);
    return v;
  }
  float Flush(float v) const
  {
    return ((fpscr >> 24) & 1) && std::fpclassify(v) == FP_SUBNORMAL ? std::copysign(0.0f, v) : v;
  }
  double Flush(double v) const
  {
    return ((fpscr >> 24) & 1) && std::fpclassify(v) == FP_SUBNORMAL ? std::copysign(0.0, v) : v;
  }
  void SetF(u32 n, float v)
  {
    v = Flush(v);
    std::memcpy(&s[n], &v, 4);
  }
  void SetD(u32 n, double v)
  {
    v = Flush(v);
    std::memcpy(&d[n], &v, 8);
  }
  struct Rounding
  {
    explicit Rounding(u32 fpscr)
    {
      static constexpr int MODES[] = {FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO};
      std::fesetround(MODES[(fpscr >> 22) & 3]);
    }
    ~Rounding() { std::fesetround(FE_TONEAREST); }
  };

  void VfpLoadStore(u32 insn)
  {
    const u32 coprocessor = (insn >> 8) & 15;
    if ((coprocessor & 14) != 10)
      return Fail("unknown coprocessor load/store");
    const bool dbl = coprocessor & 1;
    const u32 rn = (insn >> 16) & 15;
    const u32 vd = dbl ? (insn >> 12) & 15 : (((insn >> 12) & 15) << 1) | ((insn >> 22) & 1);
    const bool pre = (insn >> 24) & 1, up = (insn >> 23) & 1, write_back = (insn >> 21) & 1,
               load = (insn >> 20) & 1;
    const u32 offset = (insn & 0xFF) * 4;
    if (!pre && !up && !write_back)
    {
      // MCRR / MRRC: two core registers and a double (or two singles).
      const u32 rt = (insn >> 12) & 15, rt2 = rn;
      if (dbl)
      {
        const u32 dm = insn & 15;
        if (load)
        {
          r[rt] = u32(d[dm]);
          r[rt2] = u32(d[dm] >> 32);
        }
        else
        {
          d[dm] = (u64(r[rt2]) << 32) | r[rt];
        }
      }
      else
      {
        const u32 sm = ((insn & 15) << 1) | ((insn >> 5) & 1);
        if (load)
        {
          r[rt] = s[sm];
          r[rt2] = s[sm + 1];
        }
        else
        {
          s[sm] = r[rt];
          s[sm + 1] = r[rt2];
        }
      }
      return;
    }
    if (pre && !write_back)
    {
      const u32 address = up ? R(rn) + offset : R(rn) - offset;
      if (address & 3)
        return FailToAlign("VLDR/VSTR", address);
      Check(address, dbl ? 8 : 4, !load);
      if (failed || has_aborted)
        return;
      if (load)
      {
        if (dbl)
          d[vd] = E ? __builtin_bswap64(Read<u64>(address)) : Read<u64>(address);
        else
          s[vd] = Order(Read<u32>(address));
      }
      else
      {
        if (dbl)
          Write<u64>(address, E ? __builtin_bswap64(d[vd]) : d[vd]);
        else
          Write<u32>(address, Order(s[vd]));
      }
      return;
    }
    const u32 base = r[rn];
    u32 address = up ? base : base - offset;
    const u32 count = dbl ? (insn & 0xFF) / 2 : insn & 0xFF;
    if (address & 3)
      return FailToAlign("VLDM/VSTM", address);
    Check(address, offset, !load);
    if (failed || has_aborted)
      return;
    for (u32 i = 0; i < count; ++i)
    {
      if (dbl)
      {
        if (load)
          d[vd + i] = E ? __builtin_bswap64(Read<u64>(address)) : Read<u64>(address);
        else
          Write<u64>(address, E ? __builtin_bswap64(d[vd + i]) : d[vd + i]);
        address += 8;
      }
      else
      {
        if (load)
          s[vd + i] = Order(Read<u32>(address));
        else
          Write<u32>(address, Order(s[vd + i]));
        address += 4;
      }
    }
    if (write_back)
      r[rn] = up ? base + offset : base - offset;
  }

  template <typename T>
  void Compare(T a, T b)
  {
    a = Flush(a);
    b = Flush(b);
    u32 flags;
    if (std::isnan(a) || std::isnan(b))
      flags = 3;
    else if (a == b)
      flags = 6;
    else if (a < b)
      flags = 8;
    else
      flags = 2;
    fpscr = (fpscr & 0x0FFFFFFF) | (flags << 28);
  }
  template <typename T>
  static u32 ToS32(T v)
  {
    if (std::isnan(v))
      return 0;
    if (v >= T(2147483648.0))
      return 0x7FFFFFFF;
    if (v <= T(-2147483648.0))
      return 0x80000000;
    return u32(s32(v));
  }
  template <typename T>
  static u32 ToU32(T v)
  {
    if (std::isnan(v) || v <= T(-1))
      return 0;
    if (v >= T(4294967296.0))
      return 0xFFFFFFFF;
    return v < 0 ? 0 : u32(v);
  }

  void Coprocessor(u32 insn)
  {
    const u32 coprocessor = (insn >> 8) & 15;
    if (coprocessor == 15)
    {
      const u32 crn = (insn >> 16) & 15, crm = insn & 15, op2 = (insn >> 5) & 7;
      const u32 rt = (insn >> 12) & 15;
      if (crn == 13 && crm == 0 && op2 == 3 && !(insn & 0x00100000) && IsSystem())
      {
        tls_register = r[rt];
        return;
      }
      if (crn == 13 && crm == 0 && (insn & 0x00100000))
      {
        r[rt] = tls_register;
        return;
      }
      if (crn == 7 && !(insn & 0x00100000) && !IsSystem())
        return;  // Barriers and cache maintenance.
      if (on_system_register)
        return on_system_register(*this, insn);
      return Fail("unknown system register");
    }
    if ((coprocessor & 14) != 10)
      return Fail("unknown coprocessor");
    const bool dbl = coprocessor & 1;
    if (insn & 0x10)
    {
      const u32 rt = (insn >> 12) & 15;
      const u32 op = (insn >> 21) & 7;
      const u32 sn = (((insn >> 16) & 15) << 1) | ((insn >> 7) & 1);
      const bool load = (insn >> 20) & 1;
      if (!dbl && op == 0)
      {
        if (load)
          r[rt] = s[sn];
        else
          s[sn] = r[rt];
        return;
      }
      if (!dbl && op == 7)
      {
        const u32 reg = (insn >> 16) & 15;
        if (load)
        {
          const u32 v = reg == 1 ? fpscr : reg == 0 ? 0x410120B4 : reg == 8 ? fpexc : 0;
          if (rt == 15)
          {
            N = fpscr >> 31;
            Z = (fpscr >> 30) & 1;
            C = (fpscr >> 29) & 1;
            V = (fpscr >> 28) & 1;
          }
          else
          {
            r[rt] = v;
          }
        }
        else if (reg == 1)
        {
          fpscr = r[rt];
          if (fpscr & 0x00370000)
            Fail("VFP vector mode");
        }
        return;
      }
      if (dbl && op < 2)
      {
        const u32 dn = (insn >> 16) & 15;
        u32 words[2];
        std::memcpy(words, &d[dn], 8);
        if (load)
          r[rt] = words[op];
        else
        {
          words[op] = r[rt];
          std::memcpy(&d[dn], words, 8);
        }
        return;
      }
      return Fail("unknown VFP transfer");
    }
    const Rounding rounding(fpscr);
    const u32 op = ((insn >> 20) & 11) | ((insn >> 4) & 4);  // p, q r -> bits 23, 21, 20 and 6
    const u32 group = ((insn >> 21) & 4) | ((insn >> 20) & 3);
    const bool b6 = (insn >> 6) & 1;
    (void)op;
    const u32 sd = (((insn >> 12) & 15) << 1) | ((insn >> 22) & 1);
    const u32 sn = (((insn >> 16) & 15) << 1) | ((insn >> 7) & 1);
    const u32 sm = ((insn & 15) << 1) | ((insn >> 5) & 1);
    const u32 dd = (insn >> 12) & 15, dn = (insn >> 16) & 15, dm = insn & 15;
    if (group != 7)
    {
      if (dbl)
      {
        const double a = Flush(D(dn)), b = Flush(D(dm)), c = Flush(D(dd));
        const volatile double product = a * b;
        const double p = Flush(double(product));
        volatile double v;
        switch (group)
        {
        case 0:
          v = b6 ? c - p : c + p;
          break;
        case 1:
          v = b6 ? -c - p : -c + p;
          break;
        case 2:
          v = b6 ? -p : p;
          break;
        case 3:
          v = b6 ? a - b : a + b;
          break;
        case 4:
          if (b6)
            return Fail("unknown VFP");
          v = a / b;
          break;
        default:
          return Fail("unknown VFP");
        }
        return SetD(dd, v);
      }
      const float a = Flush(F(sn)), b = Flush(F(sm)), c = Flush(F(sd));
      const volatile float product = a * b;
      const float p = Flush(float(product));
      volatile float v;
      switch (group)
      {
      case 0:
        v = b6 ? c - p : c + p;
        break;
      case 1:
        v = b6 ? -c - p : -c + p;
        break;
      case 2:
        v = b6 ? -p : p;
        break;
      case 3:
        v = b6 ? a - b : a + b;
        break;
      case 4:
        if (b6)
          return Fail("unknown VFP");
        v = a / b;
        break;
      default:
        return Fail("unknown VFP");
      }
      return SetF(sd, v);
    }
    const u32 opc = (insn >> 16) & 15;
    const bool b7 = (insn >> 7) & 1;
    if (!b6)
      return Fail("VMOV immediate");
    switch (opc)
    {
    case 0:
      if (dbl)
        d[dd] = b7 ? d[dm] & 0x7FFFFFFFFFFFFFFFull : d[dm];
      else
        s[sd] = b7 ? s[sm] & 0x7FFFFFFF : s[sm];
      return;
    case 1:
      if (b7)
      {
        if (dbl)
        {
          const volatile double v = std::sqrt(Flush(D(dm)));
          SetD(dd, v);
        }
        else
        {
          const volatile float v = std::sqrt(Flush(F(sm)));
          SetF(sd, v);
        }
      }
      else if (dbl)
        d[dd] = d[dm] ^ 0x8000000000000000ull;
      else
        s[sd] = s[sm] ^ 0x80000000;
      return;
    case 4:
      return dbl ? Compare(D(dd), D(dm)) : Compare(F(sd), F(sm));
    case 5:
      return dbl ? Compare(D(dd), 0.0) : Compare(F(sd), 0.0f);
    case 7:
      if (dbl)
      {
        const volatile float v = float(Flush(D(dm)));
        SetF(sd, v);
      }
      else
      {
        const volatile double v = Flush(F(sm));
        SetD(dd, v);
      }
      return;
    case 8:
      if (dbl)
      {
        SetD(dd, b7 ? double(s32(s[sm])) : double(s[sm]));
      }
      else
      {
        const volatile float v = b7 ? float(s32(s[sm])) : float(s[sm]);
        SetF(sd, v);
      }
      return;
    case 12:
    case 13:
    {
      double v = dbl ? Flush(D(dm)) : double(Flush(F(sm)));
      v = b7 ? std::trunc(v) : std::nearbyint(v);
      s[sd] = opc == 13 ? ToS32(v) : ToU32(v);
      return;
    }
    default:
      return Fail("unknown VFP");
    }
  }
};
