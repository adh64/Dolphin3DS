// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Made-up memory seldom has what a game's function expects: the function soon takes a number for an
// address, calls what isn't a function, or goes through a list that has no end. So the
// interpreter's run finds out where all values come from. Then the one to blame gets a better
// value, and the function starts again. Included by game.inc.

// One of the registers at the start, or a word in the memory (or what only has a part of one).
struct Origin
{
  enum class Kind
  {
    Unknown,
    Register,
    Word,
    PartOfWord,
  };
  Kind kind = Kind::Unknown;
  u32 where = 0;
};

struct Repair
{
  Origin origin;
  u32 value;       // what the wrong value should be
  u32 difference;  // or how much should be added
  bool keeps_difference;
};

class Tracker
{
public:
  explicit Tracker(const Program& program)
      : m_program(program), m_functions(program.functions.begin(), program.functions.end())
  {
    m_functions.insert(m_functions.end(), program.stubs.begin(), program.stubs.end());
  }

  void Start()
  {
    for (u32 i = 0; i < 32; ++i)
      m_origins[i] = {Origin::Kind::Register, i};
    m_ctr = m_lr = m_target = {};
    m_overwrites_program = false;
    m_words.clear();
    m_conditions.clear();
  }

  // Each instruction, before it's run. Returns false if it overwrites the program.
  bool Note(u32 pc, u32 inst);
  // After a run that has failed with that instruction.
  std::optional<Repair> FindRepair(Result result, Rng& r) const;

private:
  struct Condition
  {
    Origin origin;
    u32 value, other;
  };

  static bool IsUsualAddress(u32 address)
  {
    return (address >= 0x80003000 && address < 0x80000000 + RAM_SIZE) ||
           (address >= 0xE0000000 && address < 0xE0004000);
  }
  static bool IsKnown(const Origin& origin) { return origin.kind != Origin::Kind::Unknown; }

  Origin Load(u32 address, bool is_part) const;
  void Store(u32 address, const Origin& origin);
  // Of a result that depends on two registers.
  Origin Choose(u32 a, u32 b) const;
  void NoteCondition(u32 reg, u32 other);
  void NoteIndexed(u32 inst);
  std::optional<Repair> MakeRepair(const Origin& origin, u32 value, u32 old_value, Rng& r) const;

  const Program& m_program;
  std::vector<u32> m_functions;
  u32 m_pc = 0, m_inst = 0;
  std::array<u32, 32> m_gprs{};  // before the last instruction
  std::array<Origin, 32> m_origins{};
  Origin m_ctr, m_lr, m_target;             // the last jump's target
  std::unordered_map<u32, Origin> m_words;  // that the function has written
  bool m_overwrites_program = false;
  std::deque<Condition> m_conditions;  // the last ones
};

Origin Tracker::Load(u32 address, bool is_part) const
{
  const u32 word = address & ~3u;
  Origin origin;
  if (const auto it = m_words.find(word); it != m_words.end())
    origin = it->second;
  else if (IsUsualAddress(word) && word < 0xE0000000 && !m_program.known.contains(word))
    origin = {Origin::Kind::Word, word};
  if (is_part && origin.kind != Origin::Kind::Word)
    return {};
  if (is_part)
    origin.kind = Origin::Kind::PartOfWord;
  return origin;
}

void Tracker::Store(u32 address, const Origin& origin)
{
  const u32 word = address & ~3u;
  m_words[word] = origin;
  m_overwrites_program |= m_program.known.contains(word) || m_program.stubs.contains(word);
}

Origin Tracker::Choose(u32 a, u32 b) const
{
  for (const u32 reg : {a, b})
    if (IsKnown(m_origins[reg]) && IsUsualAddress(m_gprs[reg]))
      return m_origins[reg];
  return m_origins[IsKnown(m_origins[a]) ? a : b];
}

void Tracker::NoteCondition(u32 reg, u32 other)
{
  if (!IsKnown(m_origins[reg]))
    return;
  m_conditions.push_back({m_origins[reg], m_gprs[reg], other});
  if (m_conditions.size() > 32)
    m_conditions.pop_front();
}

bool Tracker::Note(u32 pc, u32 inst)
{
  m_pc = pc;
  m_inst = inst;
  std::copy_n(std::begin(g_ppc->gpr), 32, m_gprs.begin());
  const u32 op = inst >> 26, rd = inst >> 21 & 31, ra = inst >> 16 & 31;
  const u32 imm = u32(s32(s16(inst)));
  const u32 address = (ra != 0 ? m_gprs[ra] : 0) + imm;
  switch (op)
  {
  case 10:  // cmpli
  case 11:  // cmpi
    NoteCondition(ra, op == 10 ? imm & 0xFFFF : imm);
    break;
  case 13:  // addic.
    NoteCondition(ra, 0);
    [[fallthrough]];
  case 7:   // mulli
  case 8:   // subfic
  case 12:  // addic
    m_origins[rd] = m_origins[ra];
    break;
  case 14:  // addi
  case 15:  // addis
    m_origins[rd] = ra != 0 ? m_origins[ra] : Origin{};
    break;
  case 16:  // bc
  case 18:  // b
    if ((inst & 1) != 0)
      m_lr = {};
    break;
  case 19:
    m_target = (inst >> 1 & 0x3FF) == 16 ? m_lr : m_ctr;
    if ((inst & 1) != 0)
      m_lr = {};
    break;
  case 20:  // rlwimi
  case 21:  // rlwinm
  case 23:  // rlwnm
    if ((inst & 1) != 0)
      NoteCondition(rd, 0);
    if (op != 20)
      m_origins[ra] = m_origins[rd];
    break;
  case 28:  // andi.
  case 29:  // andis.
    NoteCondition(rd, 0);
    [[fallthrough]];
  case 24:  // ori, oris, xori, xoris
  case 25:
  case 26:
  case 27:
    m_origins[ra] = m_origins[rd];
    break;
  case 31:
    NoteIndexed(inst);
    break;
  case 32:  // lwz
  case 33:
    m_origins[rd] = Load(address, false);
    break;
  case 34:  // lbz, lhz, lha
  case 35:
  case 40:
  case 41:
  case 42:
  case 43:
    m_origins[rd] = Load(address, true);
    break;
  case 36:  // stw
  case 37:
    Store(address, m_origins[rd]);
    break;
  case 38:  // stb, sth, stfs
  case 39:
  case 44:
  case 45:
  case 52:
  case 53:
    Store(address, {});
    break;
  case 46:  // lmw
    for (u32 i = rd; i < 32; ++i)
      m_origins[i] = Load(address + (i - rd) * 4, false);
    break;
  case 47:  // stmw
    for (u32 i = rd; i < 32; ++i)
      Store(address + (i - rd) * 4, m_origins[i]);
    break;
  case 54:  // stfd
  case 55:
    Store(address, {});
    Store(address + 4, {});
    break;
  case 60:  // psq_st
  case 61:
    Store((ra != 0 ? m_gprs[ra] : 0) + u32(s32(inst << 20) >> 20), {});
    break;
  }
  return !m_overwrites_program;
}

void Tracker::NoteIndexed(u32 inst)
{
  const u32 rd = inst >> 21 & 31, ra = inst >> 16 & 31, rb = inst >> 11 & 31;
  const u32 address = (ra != 0 ? m_gprs[ra] : 0) + m_gprs[rb];
  const u32 spr = ra | rb << 5;
  const bool is_compared = (inst & 1) != 0;
  switch (inst >> 1 & 0x3FF)
  {
  case 0:   // cmp
  case 32:  // cmpl
    NoteCondition(ra, m_gprs[rb]);
    NoteCondition(rb, m_gprs[ra]);
    break;
  case 20:  // lwarx, lwzx, lwzux
  case 23:
  case 55:
    m_origins[rd] = Load(address, false);
    break;
  case 87:  // lbzx, lhzx, lhax, lwbrx, lhbrx
  case 119:
  case 279:
  case 311:
  case 343:
  case 375:
  case 534:
  case 790:
    m_origins[rd] = Load(address, true);
    break;
  case 150:  // stwcx., stwx, stwux
  case 151:
  case 183:
    Store(address, m_origins[rd]);
    break;
  case 215:  // stbx, sthx, stwbrx, sthbrx, stfsx, stfiwx
  case 247:
  case 407:
  case 439:
  case 662:
  case 663:
  case 695:
  case 918:
  case 983:
    Store(address, {});
    break;
  case 727:  // stfdx
  case 759:
    Store(address, {});
    Store(address + 4, {});
    break;
  case 339:  // mfspr
    m_origins[rd] = spr == SPR_LR ? m_lr : spr == SPR_CTR ? m_ctr : Origin{};
    break;
  case 467:  // mtspr
    if (spr == SPR_LR)
      m_lr = m_origins[rd];
    if (spr != SPR_CTR)
      break;
    m_ctr = m_origins[rd];
    NoteCondition(rd, 1);
    break;
  case 28:  // and, andc, or, orc, xor, nor, nand, eqv
  case 60:
  case 124:
  case 284:
  case 316:
  case 412:
  case 444:
  case 476:
    if (is_compared)
      NoteCondition(rd, 0);
    m_origins[ra] = Choose(rd, rb);
    break;
  case 24:  // slw, srw, sraw, srawi, cntlzw, extsh, extsb
  case 26:
  case 536:
  case 792:
  case 824:
  case 922:
  case 954:
    if (is_compared)
      NoteCondition(rd, 0);
    m_origins[ra] = m_origins[rd];
    break;
  case 8:  // subfc, addc, mulhwu, subf, mulhw, subfe, adde, mullw, add, divwu, divw
  case 10:
  case 11:
  case 40:
  case 75:
  case 136:
  case 138:
  case 235:
  case 266:
  case 459:
  case 491:
    if (is_compared)
      NoteCondition(Choose(ra, rb).where == m_origins[ra].where ? ra : rb, 0);
    m_origins[rd] = Choose(ra, rb);
    break;
  case 104:  // neg, subfze, addze, subfme, addme
  case 200:
  case 202:
  case 232:
  case 234:
    if (is_compared)
      NoteCondition(ra, 0);
    m_origins[rd] = m_origins[ra];
    break;
  case 19:  // mfcr, mfmsr, mftb, mfsr, mfsrin
  case 83:
  case 371:
  case 595:
  case 659:
    m_origins[rd] = {};
    break;
  }
}

std::optional<Repair> Tracker::MakeRepair(const Origin& origin, u32 value, u32 old_value,
                                          Rng& r) const
{
  if (!IsKnown(origin))
    return std::nullopt;
  if (origin.kind == Origin::Kind::PartOfWord)
    return Repair{origin, r.P(50) ? 0 : r.U(16) * 0x01010101, 0, false};
  return Repair{origin, value, value - old_value, r.P(75)};
}

std::optional<Repair> Tracker::FindRepair(Result result, Rng& r) const
{
  const u32 op = m_inst >> 26, ra = m_inst >> 16 & 31, rb = m_inst >> 11 & 31;
  if (result == Result::WrongAddress)
  {
    const bool has_index = op == 31 || op == 4;
    if (ra == 0 && !has_index)
      return std::nullopt;
    const bool is_base_wrong = ra != 0 && !IsUsualAddress(m_gprs[ra]);
    const u32 reg = has_index && !is_base_wrong ? rb : ra;
    const bool is_index = has_index && ra != 0 && IsUsualAddress(m_gprs[reg == ra ? rb : ra]);
    return MakeRepair(m_origins[reg], is_index ? r.U(64) * 4 : Pointer(r), m_gprs[reg], r);
  }
  if (result == Result::LeftCode)
  {
    if (op != 19 || !IsKnown(m_target))
      return std::nullopt;
    std::vector<u32> places;
    if ((m_inst >> 1 & 0x3FF) == 16)
    {
      places = {END_PC};
    }
    else if ((m_inst & 1) == 0)
    {
      // A switch, most likely: its cases follow, and nothing else gets to where they start.
      bool is_start = true;
      for (u32 pc = m_pc + 4; pc < m_pc + 0x400 && m_program.known.contains(pc); pc += 4)
      {
        if (is_start)
          places.push_back(pc);
        const u32 inst = ReadGuest32(pc);
        is_start = (inst & 0xFC000001) == 0x48000000 || inst == RETURN_WORD;
      }
    }
    if (places.empty())
      places = m_functions;
    if (places.empty())
      return std::nullopt;
    return Repair{m_target, places[r.U(places.size())], 0, false};
  }
  // It goes round in circles, and most likely one of its last conditions is what it waits for.
  if (result != Result::Endless || m_conditions.empty())
    return std::nullopt;
  const Condition& condition = m_conditions[r.U(m_conditions.size())];
  const u32 value = r.P(40) ? 0 : r.P(50) ? condition.other : r.U(16);
  return MakeRepair(condition.origin, value, condition.value, r);
}
