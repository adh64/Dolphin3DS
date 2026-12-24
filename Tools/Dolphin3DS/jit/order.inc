// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Made-up ARM code has to do the same after the scheduler (Arm11Scheduler.h) has put its
// instructions into another order. The JIT's own code rarely has the ones next to each other that
// mustn't change places. Included by harness.cpp.
#include "Core/PowerPC/JitArm11/Arm11Emitter.h"
#include "Core/PowerPC/JitArm11/Arm11Scheduler.h"

namespace Order
{
using namespace Arm11Gen;

constexpr u32 STATE_WORDS = 128, DATA_WORDS = 8192;
constexpr u32 MAX_CODE_WORDS = 2048;
// What the code uses its registers for.
constexpr Reg STATE = R4, CYCLES = R5;
constexpr Reg POINTERS[] = {R9, R10};
constexpr Reg WILD_POINTER = R11;  // may lead nowhere, so its accesses need an exit
constexpr Reg VALUES[] = {R0, R1, R2, R3, R6, R7, R8, R12, LR};
constexpr u32 SCRATCH_REGISTERS = 0xF;
constexpr u32 FIRST_KEPT_VALUE = 4;  // in VALUES: those that aren't scratch registers
constexpr u32 VFP_DOUBLES = 15;

struct Machine
{
  std::array<u32, 15> r;
  std::array<u64, VFP_DOUBLES> d;
  bool N, Z, C, V;
  std::array<u32, STATE_WORDS> state;
  std::array<u32, DATA_WORDS> data;
};

struct Program
{
  std::vector<u32> code;
  size_t main_count;
  size_t end;  // the last instruction before the side exits
  std::vector<Scheduler::AccessExit> access_exits;
};

class Generator : public Arm11Emitter
{
public:
  explicit Generator(Fuzz::Rng& rng) : r(rng) {}

  Program Generate(u32* memory, const u32* end_routine)
  {
    SetCodePtr(reinterpret_cast<u8*>(memory), reinterpret_cast<u8*>(memory + MAX_CODE_WORDS));
    m_begin = memory;
    m_end_routine = end_routine;
    const u32 count = r.R(4, r.P(50) ? 24 : 120);
    m_is_floating = r.U(3) * 40;
    m_has_literals = r.P(20);
    for (u32 i = 0; i < count; ++i)
    {
      SetTargets(false);
      WriteOne();
    }
    // (A branch to behind the main path would be a side exit.)
    SetTargets(true);
    WriteCalculation();
    Program program;
    program.end = GetPosition();
    BL(m_end_routine);
    program.main_count = r.P(50) ? GetPosition() : program.end;
    WriteExits();
    program.code.assign(m_begin, m_begin + GetPosition());
    program.access_exits = m_access_exits;
    return program;
  }

private:
  size_t GetPosition() const { return reinterpret_cast<const u32*>(GetCodePtr()) - m_begin; }
  Reg Value() { return r.Pick(VALUES); }
  Reg KeptValue() { return VALUES[r.R(FIRST_KEPT_VALUE, std::size(VALUES) - 1)]; }
  Reg Pointer() { return r.Pick(POINTERS); }
  Cond AnyCondition() { return static_cast<Cond>(r.U(CC_AL)); }
  Cond MaybeCondition() { return r.P(20) ? AnyCondition() : CC_AL; }
  s32 StateOffset(u32 alignment)
  {
    return (s32(r.U(STATE_WORDS - 2) * 4) - s32(STATE_WORDS * 2)) & ~s32(alignment - 1);
  }
  Operand2 AnyOperand()
  {
    const ShiftType shift = static_cast<ShiftType>(r.U(4));
    switch (r.U(6))
    {
    case 0:
    case 1:
      return Operand2::Imm(r.U(256));
    case 2:
      return Operand2::Reg(Value(), shift, r.R(1, 31));
    case 3:
      return Operand2::RegShiftReg(Value(), shift, Value());
    default:
      return Op(Value());
    }
  }

  // Branches that lead forwards, to somewhere in the main path.
  void SetTargets(bool all)
  {
    std::erase_if(m_branches, [&](const auto& branch) {
      if (!all && GetPosition() < branch.second)
        return false;
      SetJumpTarget(branch.first);
      return true;
    });
  }
  void WriteBranch()
  {
    m_branches.emplace_back(B(AnyCondition()), GetPosition() + r.R(1, r.P(70) ? 4 : 16));
  }

  void WriteCalculation()
  {
    const Reg rd = Value(), rn = Value();
    const Cond cond = MaybeCondition();
    const Operand2 op2 = AnyOperand();
    switch (r.U(24))
    {
    case 0:
      return ADD(rd, rn, op2, cond);
    case 1:
      return ADDS(rd, rn, op2, cond);
    case 2:
      return SUB(rd, rn, op2, cond);
    case 3:
      return SUBS(rd, rn, op2, cond);
    case 4:
      return RSBS(rd, rn, op2, cond);
    case 5:
      return ADC(rd, rn, op2, cond);
    case 6:
      return SBCS(rd, rn, op2, cond);
    case 7:
      return AND(rd, rn, op2, cond);
    case 8:
      return ORR(rd, rn, op2, cond);
    case 9:
      return EORS(rd, rn, op2, cond);
    case 10:
      return BIC(rd, rn, op2, cond);
    case 11:
      return MOV(rd, op2, cond);
    case 12:
      return MOVS(rd, op2, cond);
    case 13:
      return MVN(rd, op2, cond);
    case 14:
      return CMP(rn, op2, cond);
    case 15:
      return TST(rn, op2, cond);
    case 16:
      return CMN(rn, op2, cond);
    case 17:
      return MUL(rd, rn, Value(), cond);
    case 18:
    {
      const Reg high = Value();
      if (high == rd)
        return MULS(rd, rn, Value(), cond);
      return r.P(50) ? UMULL(rd, high, rn, Value(), cond) : SMULL(rd, high, rn, Value(), cond);
    }
    case 19:
      return REV(rd, rn, cond);
    case 20:
      return CLZ(rd, rn, cond);
    case 21:
      return r.P(50) ? SXTB(rd, rn, cond) : UXTH(rd, rn, cond);
    case 22:
      return PKHBT(rd, rn, Value(), r.U(32));
    default:
      return MOVI2R(rd, r.g());
    }
  }

  void WriteStateAccess()
  {
    const Reg rt = Value();
    const Cond cond = MaybeCondition();
    switch (r.U(10))
    {
    case 0:
    case 1:
    case 2:
      return LDR(rt, STATE, StateOffset(4), cond);
    case 3:
    case 4:
    case 5:
      return STR(rt, STATE, StateOffset(4), cond);
    case 6:
      return r.P(50) ? LDRB(rt, STATE, StateOffset(4) + s32(r.U(4)), cond) :
                       STRB(rt, STATE, StateOffset(4) + s32(r.U(4)), cond);
    case 7:
      return r.P(50) ? LDRH(rt, STATE, (StateOffset(4) + s32(r.U(2)) * 2) % 256, cond) :
                       STRH(rt, STATE, (StateOffset(4) + s32(r.U(2)) * 2) % 256, cond);
    default:
    {
      const Reg even = r.P(50) ? R6 : r.P(50) ? R0 : R2;
      return r.P(50) ? LDRD(even, STATE, StateOffset(8) % 256) :
                       STRD(even, STATE, StateOffset(8) % 256);
    }
    }
  }

  // An access to the game's memory, which may lead out of the code.
  void WriteAccess()
  {
    const bool is_wild = r.P(30);
    const Reg rt = Value(), pointer = is_wild ? WILD_POINTER : Pointer();
    const s32 offset = s32(r.U(64) * 4) - 128;
    const Indexing indexing = r.P(75) ? Indexing::Offset : r.P(50) ? Indexing::Pre : Indexing::Post;
    if (r.P(10))
      PLD(pointer, r.U(64) * 4);
    if (!is_wild && r.P(10))
    {
      AND(rt, rt, Operand2::Imm(0xFC));
      return r.P(50) ? LDR(Value(), pointer, rt) : STR(Value(), pointer, rt);
    }
    if (!is_wild && r.P(15))
    {
      // With its address in a scratch register, which moves along.
      const Reg address = static_cast<Reg>(r.U(4));
      ADD(address, pointer, Operand2::Imm(r.U(64) * 4));
      for (u32 count = r.R(1, 3); count > 0; --count)
      {
        if (r.P(50))
          LDR(KeptValue(), address, offset, indexing);
        else
          STR(KeptValue(), address, offset, indexing);
      }
      return;
    }
    if (is_wild)
      m_access_exits.push_back({static_cast<u32>(GetPosition()), 0});
    switch (r.U(9))
    {
    case 0:
    case 1:
      return LDR(rt, pointer, offset, indexing);
    case 2:
    case 3:
      return STR(rt, pointer, offset, indexing);
    case 4:
      return LDRB(rt, pointer, offset, indexing);
    case 5:
      return STRB(rt, pointer, offset, indexing);
    case 6:
      return LDRSH(rt, pointer, offset, indexing);
    case 7:
      return STRH(rt, pointer, offset, indexing);
    default:
      return r.P(50) ? VLDR_S(r.U(VFP_DOUBLES * 2), pointer, offset) :
                       VSTR_D(r.U(VFP_DOUBLES), pointer, offset);
    }
  }

  void WritePointer()
  {
    const bool is_wild = r.P(30);
    const Reg rd = is_wild ? WILD_POINTER : Pointer();
    const Reg rn = is_wild && r.P(90) ? WILD_POINTER : Pointer();
    const Operand2 distance = Operand2::Imm(r.U(16) * 4);
    switch (r.U(3))
    {
    case 0:
      return ADD(rd, rn, distance, MaybeCondition());
    case 1:
      return SUB(rd, rn, distance, MaybeCondition());
    default:
      return MOV(rd, Op(rn), MaybeCondition());
    }
  }

  void WriteFloatingPoint()
  {
    const u32 dd = r.U(VFP_DOUBLES), dn = r.U(VFP_DOUBLES), dm = r.U(VFP_DOUBLES);
    const u32 sd = r.U(VFP_DOUBLES * 2), sn = r.U(VFP_DOUBLES * 2), sm = r.U(VFP_DOUBLES * 2);
    const Reg rt = Value(), rt2 = Value();
    switch (r.U(26))
    {
    case 0:
      return VADD_D(dd, dn, dm);
    case 1:
      return VMUL_D(dd, dn, dm);
    case 2:
      return VMLA_D(dd, dn, dm);
    case 3:
      return VNMLS_D(dd, dn, dm);
    case 4:
      return VDIV_D(dd, dn, dm);
    case 5:
      return VADD_S(sd, sn, sm);
    case 6:
      return VSUB_S(sd, sn, sm);
    case 7:
      return VMUL_S(sd, sn, sm);
    case 8:
      return VMLA_S(sd, sn, sm);
    case 9:
      return VMLS_S(sd, sn, sm);
    case 10:
      return VDIV_S(sd, sn, sm);
    case 11:
      return VNEG_S(sd, sm);
    case 12:
      return VABS_D(dd, dm);
    case 13:
      return VMOV_S(sd, sm, MaybeCondition());
    case 14:
      return VMOV_D(dd, dm, MaybeCondition());
    case 15:
      return VCVT_S_from_D(sd, dm);
    case 16:
      return VCVT_D_from_S(dd, sm);
    case 17:
      return VCVTZ_S32_from_S(sd, sm);
    case 18:
      return VMOV_S_to_R(rt, sn);
    case 19:
      return VMOV_R_to_S(sn, rt);
    case 20:
      return rt != rt2 ? VMOV_D_to_RR(rt, rt2, dm) : VMOV_RR_to_D(dm, rt, rt2);
    case 21:
      return VLDR_S(sd, STATE, StateOffset(4));
    case 22:
      return VSTR_S(sd, STATE, StateOffset(4));
    case 23:
      return VLDR_D(dd, STATE, StateOffset(8));
    case 24:
      return VSTR_D(dd, STATE, StateOffset(8));
    default:
      if (r.P(50))
        VCMP_S(sd, sm);
      else
        VCMPZ_D(dd);
      return VMRS_APSR(r.P(80) ? CC_AL : AnyCondition());
    }
  }

  // Loads addresses from the code, which look like instructions. They're behind a branch.
  void WriteLiterals()
  {
    const u32 count = r.R(1, 3);
    for (u32 i = 0; i < count; ++i)
      Write32(0xE59F0000 | (Value() << 12) | ((count - 1) * 4));  // ldr rt, [pc, #...]
    const FixupBranch over = B();
    for (u32 i = 0; i < count; ++i)
      Write32(m_begin[r.U(static_cast<u32>(GetPosition()))] & 0xFCFFFFFF);
    SetJumpTarget(over);
  }

  void WriteOne()
  {
    if (r.P(m_is_floating))
      return WriteFloatingPoint();
    const u32 kind = r.U(100);
    if (kind < 40)
      return WriteCalculation();
    if (kind < 58)
      return WriteStateAccess();
    if (kind < 74)
      return WriteAccess();
    if (kind < 80)
      return WritePointer();
    if (kind < 88)
      return WriteBranch();
    if (kind < 94)
      return m_side_exits.push_back(B(AnyCondition()));
    if (kind < 96)
      return SUBS(CYCLES, CYCLES, Operand2::Imm(r.U(30)));
    if (kind < 97)
      return NOP();
    if (kind < 98)
      return BL(m_end_routine, AnyCondition());
    if (kind < 99 && m_has_literals)
      return WriteLiterals();
    return WriteFloatingPoint();
  }

  // Leaves something in the state that tells the exits apart, and what registers were there.
  void WriteExit(bool after_abort)
  {
    const u32 count = r.U(6);
    for (u32 i = 0; i < count; ++i)
    {
      switch (r.U(4))
      {
      case 0:
        VSTR_S(r.U(VFP_DOUBLES * 2), STATE, StateOffset(4));
        break;
      case 1:
        STR(r.P(50) ? WILD_POINTER : Pointer(), STATE, StateOffset(4));
        break;
      default:
        STR(after_abort ? KeptValue() : Value(), STATE, StateOffset(4));
        break;
      }
    }
    MOVI2R(R0, static_cast<u32>(GetPosition()));
    STR(R0, STATE, StateOffset(4));
    BL(m_end_routine);
  }
  void WriteExits()
  {
    for (const FixupBranch& exit : m_side_exits)
    {
      SetJumpTarget(exit);
      WriteExit(false);
    }
    for (Scheduler::AccessExit& access_exit : m_access_exits)
    {
      access_exit.exit = static_cast<u32>(GetPosition());
      WriteExit(true);
    }
  }

  Fuzz::Rng& r;
  u32* m_begin = nullptr;
  const u32* m_end_routine = nullptr;
  u32 m_is_floating = 0;  // percent
  bool m_has_literals = false;
  std::vector<std::pair<FixupBranch, size_t>> m_branches;
  std::vector<FixupBranch> m_side_exits;
  std::vector<Scheduler::AccessExit> m_access_exits;
};

struct Result
{
  Machine machine;
  bool is_at_end;  // not after a side exit
  bool was_aborted;
  u64 cycles;
};

class Test
{
public:
  Test()
  {
    m_simulator.Init(reinterpret_cast<u8*>(m_code.data()), sizeof(m_code));
    m_simulator.strict_icache = false;
    m_simulator.writable = {GetRange(m_state, "state"), GetRange(m_data, "data")};
    m_simulator.readable = {GetRange(m_code, "code")};
    m_simulator.find_exit_context = this;
    m_simulator.find_exit = [](void* context, const u8* abort_pc) {
      return static_cast<Test*>(context)->FindExit(abort_pc);
    };
  }

  u32* GetCode() { return m_code.data(); }
  const u32* GetEndRoutine() const { return &m_code.back(); }

  Result Run(const Program& program, const Machine& start)
  {
    m_access_exits = &program.access_exits;
    std::ranges::copy(program.code, m_code.begin());
    ArmSimulator& sim = m_simulator;
    std::ranges::copy(start.r, sim.r);
    std::ranges::copy(start.d, sim.d);
    sim.N = start.N;
    sim.Z = start.Z;
    sim.C = start.C;
    sim.V = start.V;
    sim.fN = sim.fZ = sim.fC = sim.fV = false;
    sim.E = true;
    m_state = start.state;
    m_data = start.data;
    sim.r[STATE] = GetAddress(m_state) + sizeof(m_state) / 2;
    sim.r[SP] = 0;
    sim.r[PC] = GetAddress(m_code);
    // (What an aborted access leaves in the scratch registers depends on this.)
    sim.insns = 0;
    sim.now = 0;
    std::ranges::fill(sim.ready, 0);
    std::ranges::fill(sim.sready, 0);
    const u64 aborts = sim.aborts;
    u32 last = 0;
    while (sim.r[PC] != GetAddress(m_code) + (MAX_CODE_WORDS - 1) * 4)
    {
      last = sim.r[PC];
      sim.Step();
    }

    Result result{};
    std::copy_n(sim.r, result.machine.r.size(), result.machine.r.begin());
    std::copy_n(sim.d, result.machine.d.size(), result.machine.d.begin());
    result.machine.N = sim.N;
    result.machine.Z = sim.Z;
    result.machine.C = sim.C;
    result.machine.V = sim.V;
    result.machine.state = m_state;
    result.machine.data = m_data;
    result.is_at_end = last <= GetAddress(m_code) + program.end * 4;
    result.was_aborted = sim.aborts != aborts;
    result.cycles = sim.now;
    return result;
  }

  Machine MakeUpMachine(Fuzz::Rng& r)
  {
    constexpr float FLOATS[] = {0.0f, 1.0f, -1.5f, 3.25f, 1e-20f, 1e20f, -7.0f, 0.1f};
    Machine machine;
    for (u32& value : machine.r)
      value = r.P(40) ? r.U(64) - 32 : r.g();
    const u32 middle = GetAddress(m_data) + sizeof(m_data) / 2;
    for (const Reg pointer : POINTERS)
      machine.r[pointer] = middle + r.U(64) * 8;
    machine.r[WILD_POINTER] = (r.P(80) ? middle : 0x100000) + r.U(64) * 8;
    for (u64& value : machine.d)
    {
      value = r.P(50) ? std::bit_cast<u64>(double(r.Pick(FLOATS))) :
                        (u64{std::bit_cast<u32>(r.Pick(FLOATS))} << 32) |
                            std::bit_cast<u32>(r.Pick(FLOATS));
    }
    machine.N = r.P(50);
    machine.Z = r.P(50);
    machine.C = r.P(50);
    machine.V = r.P(50);
    for (u32& word : machine.state)
      word = r.g();
    for (u32& word : machine.data)
      word = r.g();
    return machine;
  }

private:
  static u32 GetAddress(const auto& memory)
  {
    return static_cast<u32>(reinterpret_cast<uintptr_t>(memory.data()));
  }
  static ArmSimulator::Range GetRange(const auto& memory, const char* name)
  {
    return {GetAddress(memory), GetAddress(memory) + u32(sizeof(memory)), name};
  }

  const u8* FindExit(const u8* abort_pc)
  {
    const u32 access = (static_cast<u32>(reinterpret_cast<uintptr_t>(abort_pc)) -
                        ArmSimulator::ABORT_PC_OFFSET - GetAddress(m_code)) /
                       4;
    for (const Scheduler::AccessExit& access_exit : *m_access_exits)
    {
      if (access_exit.access == access)
        return reinterpret_cast<const u8*>(&m_code[access_exit.exit]);
    }
    return nullptr;
  }

  ArmSimulator m_simulator;
  const std::vector<Scheduler::AccessExit>* m_access_exits = nullptr;
  alignas(32) std::array<u32, MAX_CODE_WORDS> m_code{};
  alignas(32) std::array<u32, STATE_WORDS> m_state{};
  alignas(32) std::array<u32, DATA_WORDS> m_data{};
};

// The scheduler's two ways, and how the code was before.
enum class Way
{
  Unchanged,
  Quick,
  Thorough,
};

// What's different after the code, or nothing.
static std::string Compare(const Result& expected, const Result& result, Way way)
{
  const Machine &a = expected.machine, &b = result.machine;
  if (expected.is_at_end != result.is_at_end || expected.was_aborted != result.was_aborted)
    return "it ended somewhere else";
  if (a.state != b.state)
    return "the state";
  if (a.data != b.data)
    return "the memory";
  // The thorough way moves instructions across an exit if nothing there needs their results.
  if (way == Way::Thorough && !expected.is_at_end)
    return a.r[STATE] == b.r[STATE] && a.r[CYCLES] == b.r[CYCLES] ? "" : "R4 or R5";
  for (u32 i = 0; i < a.r.size(); ++i)
  {
    const bool is_lost = result.was_aborted && (SCRATCH_REGISTERS >> i & 1) != 0;
    if (a.r[i] != b.r[i] && !is_lost)
      return fmt::format("R{}: {:08x} instead of {:08x}", i, b.r[i], a.r[i]);
  }
  if (a.d != b.d)
    return "the VFP's registers";
  const bool has_flags = std::tie(a.N, a.Z, a.C, a.V) == std::tie(b.N, b.Z, b.C, b.V);
  return has_flags || result.was_aborted ? "" : "the flags";
}

static Program Reorder(const Program& original, Way way, u32* memory, const u32* end_routine)
{
  Program program = original;
  // (It has to be where it runs, as it's relative to the end routine.)
  std::ranges::copy(program.code, memory);
  const std::span<u32> code(memory, program.code.size());
  Scheduler scheduler(STATE, SCRATCH_REGISTERS);
  scheduler.SetWaysOut(std::array<Scheduler::WayOut, 1>{
      {{reinterpret_cast<const u8*>(end_routine), (1U << STATE) | (1U << CYCLES)}}});
  if (way == Way::Quick)
    scheduler.RunQuickly(code, program.main_count, program.access_exits);
  else
    scheduler.Run(code, program.main_count, program.access_exits);
  std::ranges::copy(code, program.code.begin());
  return program;
}
}  // namespace Order

static int OrderMain(int argc, char** argv)
{
  using namespace Order;
  constexpr u32 MACHINES = 8;  // that each program starts with
  const u32 first_seed = argc > 1 ? strtoul(argv[1], nullptr, 0) : 1;
  const u32 count = argc > 2 ? strtoul(argv[2], nullptr, 0) : 1000;
  const auto test = std::make_unique<Test>();
  u32 failures = 0;
  u64 instructions = 0;
  std::array<u64, 3> moved{}, cycles{};
  for (u32 n = 0; n < count && failures < 5; ++n)
  {
    Fuzz::Rng rng(first_seed + n);
    std::array<Program, 3> programs;
    programs[0] = Generator(rng).Generate(test->GetCode(), test->GetEndRoutine());
    instructions += programs[0].main_count;
    for (const Way way : {Way::Quick, Way::Thorough})
    {
      Program& program = programs[size_t(way)];
      program = Reorder(programs[0], way, test->GetCode(), test->GetEndRoutine());
      for (size_t i = 0; i < program.main_count; ++i)
        moved[size_t(way)] += program.code[i] != programs[0].code[i];
    }

    bool has_failed = false;
    for (u32 i = 0; i < MACHINES && !has_failed; ++i)
    {
      const Machine machine = test->MakeUpMachine(rng);
      const Result expected = test->Run(programs[0], machine);
      cycles[0] += expected.cycles;
      for (const Way way : {Way::Quick, Way::Thorough})
      {
        const Program& program = programs[size_t(way)];
        const Result result = test->Run(program, machine);
        cycles[size_t(way)] += result.cycles;
        const std::string difference = Compare(expected, result, way);
        if (difference.empty())
          continue;
        has_failed = true;
        printf("seed %u, %s way: %s\n", first_seed + n,
               way == Way::Quick ? "the quick" : "the thorough", difference.c_str());
        for (size_t j = 0; j < program.main_count && getenv("SHOW"); ++j)
          printf("  %3zu  %08x  %08x\n", j, programs[0].code[j], program.code[j]);
        break;
      }
    }
    failures += has_failed;
  }
  printf(
      "order: %u programs, %u failures; the quick way moved %.0f%% of the instructions and saved "
      "%.1f%% of the cycles, the thorough one %.0f%% and %.1f%%\n",
      count, failures, 100.0 * moved[1] / instructions,
      100.0 * (cycles[0] - s64(cycles[1])) / cycles[0], 100.0 * moved[2] / instructions,
      100.0 * (cycles[0] - s64(cycles[2])) / cycles[0]);
  return failures != 0 || moved[1] == 0 || moved[2] == 0;
}
