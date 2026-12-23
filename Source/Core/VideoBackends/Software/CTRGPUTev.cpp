// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoBackends/Software/CTRGPUTev.h"

#include <algorithm>
#include <array>
#include <functional>
#include <utility>

namespace SW::CTRGPU
{
namespace
{
// 3DS GPU enum values (GPU_TEVSRC, GPU_COMBINEFUNC, GPU_TEVOP_*), spelled out so this file
// builds without libctru.
constexpr u8 SRC_PRIMARY = 0x00;
constexpr u8 SRC_TEXTURE0 = 0x03;
constexpr u8 SRC_PREVIOUS_BUFFER = 0x0D;
constexpr u8 SRC_CONSTANT = 0x0E;
constexpr u8 SRC_PREVIOUS = 0x0F;

constexpr u8 F_REPLACE = 0;       // a
constexpr u8 F_MODULATE = 1;      // a * b
constexpr u8 F_ADD = 2;           // a + b
constexpr u8 F_ADD_SIGNED = 3;    // a + b - 1/2
constexpr u8 F_INTERPOLATE = 4;   // a * c + b * (1 - c)
constexpr u8 F_SUBTRACT = 5;      // a - b
constexpr u8 F_MULTIPLY_ADD = 8;  // a * b + c

constexpr int MAX_STAGES = 6;
constexpr int BUFFER_STAGES = 4;  // only the first ones can write to the buffer

// GameCube argument encodings (TevColorArg / TevAlphaArg / TevBias / TevScale / TevCompareMode).
enum : u8
{
  CA_PREV = 0, CA_APREV, CA_C0, CA_A0, CA_C1, CA_A1, CA_C2, CA_A2,
  CA_TEXC, CA_TEXA, CA_RASC, CA_RASA, CA_ONE, CA_HALF, CA_KONST, CA_ZERO
};
enum : u8
{
  AA_PREV = 0, AA_A0, AA_A1, AA_A2, AA_TEXA, AA_RASA, AA_KONST, AA_ZERO
};
enum : u8
{
  BIAS_ZERO = 0, BIAS_ADDHALF, BIAS_SUBHALF, BIAS_COMPARE
};
enum : u8
{
  SCALE_1 = 0, SCALE_2, SCALE_4, SCALE_HALF
};
enum : u8
{
  COMPARE_R8 = 0, COMPARE_GR16, COMPARE_BGR24, COMPARE_EACH
};

// Numbers are as the GameCube has them: 255 is 1. The colour combiner works with three channels, the
// alpha combiner only uses the first of these.
constexpr int ONE = 255;
constexpr int HALF = 128;
using Triple = std::array<int, 3>;

constexpr u8 ALPHA = 3;  // a channel
constexpr u8 RGB = 4;    // all three

enum class Kind : u8
{
  Constant,
  Register,  // a GameCube register whose value the 3DS GPU computes
  Texture,
  Raster,  // the vertex colour
  Result,  // of an earlier op of the same combiner
};

// What goes into a 3DS stage. All but constants are between 0 and 1.
struct Operand
{
  Kind kind = Kind::Constant;
  bool invert = false;  // 1 - x
  u8 channel = RGB;     // or one component (0..3) for all channels
  u8 index = 0;         // register, texture unit or op
  Triple value{};       // of a constant

  bool operator==(const Operand&) const = default;
  bool IsConstant() const { return kind == Kind::Constant; }
};

Operand Constant(const Triple& value)
{
  Operand x;
  x.value = value;
  return x;
}

Operand Constant(int value)
{
  return Constant(Triple{value, value, value});
}

Operand Inverted(Operand x)
{
  if (x.IsConstant())
  {
    for (int& v : x.value)
      v = ONE - v;
  }
  else
  {
    x.invert = !x.invert;
  }
  return x;
}

struct Op
{
  u8 function = F_REPLACE;
  u8 scale = SCALE_1;
  std::array<Operand, 3> operands;
};

int NumOperands(u8 function)
{
  switch (function)
  {
  case F_REPLACE:
    return 1;
  case F_INTERPOLATE:
  case F_MULTIPLY_ADD:
    return 3;
  default:
    return 2;
  }
}

int Scaled(int value, u8 scale)
{
  return scale == SCALE_HALF ? value >> 1 : value * (1 << scale);
}

// ---- One GameCube combiner ----

// How much work to put into effects that take many 3DS stages.
enum class Effort : u8
{
  Low,
  Medium,
  High,
};

// The 3DS stages that do the work of one GameCube stage, for either the colour or the alpha.
class Combiner
{
public:
  Combiner() = default;
  Combiner(int num_channels, Effort effort) : m_num_channels(num_channels), m_effort(effort) {}

  // d + lerp(a, b, c) + bias, or d - lerp(a, b, c) + bias, and all of that times the scale. If it
  // `wraps`, only the low 8 bits of the result count.
  void Calculate(const Operand& a, const Operand& b, const Operand& c, const Operand& d,
                 bool subtract, int bias, u8 scale, bool wraps)
  {
    // The parts that never change go into one number.
    const Term term = Simplify(a, b, c);
    Triple offset;
    m_can_leave_range = false;
    for (int i = 0; i < 3; ++i)
    {
      offset[i] = (subtract ? -term.offset[i] : term.offset[i]) + bias +
                  (d.IsConstant() ? d.value[i] : 0);
      const auto [least, most] = term.GetRange(i);
      const int above = (subtract ? -least : most) + (d.IsConstant() ? 0 : ONE);
      const int below = subtract ? -most : least;
      if (wraps && Scaled(offset[i] + below, scale) >> 8 == Scaled(offset[i] + above, scale) >> 8)
      {
        const int excess = Scaled(offset[i] + below, scale) & ~0xFF;
        offset[i] -= scale == SCALE_HALF ? excess * 2 : excess >> scale;
      }
      m_can_leave_range |= i < m_num_channels && (Scaled(offset[i] + above, scale) > ONE ||
                                                  Scaled(offset[i] + below, scale) < 0);
    }
    if (d.IsConstant())
      AddTerm(term, offset, subtract, scale);
    else
      AddTermAndOperand(term, offset, d, subtract, scale);
  }

  // d + (a > b ? c : 0), or d + (a == b ? c : 0)
  void Compare(const Operand& a, const Operand& b, const Operand& c, const Operand& d, bool equal,
               bool wraps)
  {
    const Operand condition = Is(c, 0) ? Constant(0) : GetCondition(a, b, equal);
    Calculate(Constant(0), c, condition, d, false, 0, SCALE_1, wraps);
  }

  // For the end of a stage. Without a clamp, the GameCube's registers keep numbers from -1024 to
  // 1023, and the 3DS can't do that for the ones that it computes.
  void Finish(bool clamp)
  {
    if (m_is_constant)
    {
      m_num_ops = 0;
      for (int& v : m_constant)
        v = clamp ? std::clamp(v, 0, ONE) : std::clamp(v, -1024, 1023);
    }
    else if (!clamp && m_can_leave_range)
    {
      m_exact = false;
    }
  }

  void SetInexact() { m_exact = false; }

  bool IsConstant() const { return m_is_constant; }
  const Triple& GetConstant() const { return m_constant; }
  // The result is that of the last op.
  int NumOps() const { return m_num_ops; }
  const Op& GetOp(int i) const { return m_ops[i]; }
  bool IsExact() const { return m_exact; }

private:
  static constexpr int MAX_OPS = 10;

  // A lerp(a, b, c) made as simple as possible, plus a constant offset.
  struct Term
  {
    enum class Form : u8
    {
      Zero,
      Single,   // x
      Product,  // x * y
      Lerp,     // x * z + y * (1 - z)
      Ramp,     // the same with constants for x and y, and a z that isn't constant
    };
    Form form = Form::Zero;
    Operand x, y, z;
    Triple offset{};

    // The least and the most that it can be in a channel, without the offset.
    std::pair<int, int> GetRange(int i) const
    {
      switch (form)
      {
      case Form::Zero:
        return {0, 0};
      case Form::Product:
        return {0, x.IsConstant() ? x.value[i] : y.IsConstant() ? y.value[i] : ONE};
      case Form::Ramp:
        return std::minmax({x.value[i], y.value[i]});
      default:
        return {0, ONE};
      }
    }
  };

  template <typename Predicate>
  bool AllOf(const Triple& value, Predicate predicate) const
  {
    return std::all_of(value.begin(), value.begin() + m_num_channels, predicate);
  }
  bool AllAre(const Triple& value, int x) const
  {
    return AllOf(value, [x](int v) { return v == x; });
  }
  bool AllAtLeast(const Triple& value, int x) const
  {
    return AllOf(value, [x](int v) { return v >= x; });
  }
  bool AllAtMost(const Triple& value, int x) const
  {
    return AllOf(value, [x](int v) { return v <= x; });
  }
  bool Is(const Operand& x, int value) const { return x.IsConstant() && AllAre(x.value, value); }

  template <typename Function>
  static Triple Map(const Triple& a, Function function)
  {
    return {function(a[0]), function(a[1]), function(a[2])};
  }
  template <typename Function>
  static Triple Map(const Triple& a, const Triple& b, Function function)
  {
    return {function(a[0], b[0]), function(a[1], b[1]), function(a[2], b[2])};
  }

  static Triple Multiply(const Triple& a, const Triple& b)
  {
    return Map(a, b, [](int x, int y) { return (x * y + HALF - 1) / ONE; });
  }

  void Push(u8 function, u8 scale, const Operand& a, const Operand& b = {}, const Operand& c = {})
  {
    if (m_num_ops == MAX_OPS)
    {
      m_exact = false;
      return;
    }
    m_ops[m_num_ops++] = {.function = function, .scale = scale, .operands = {a, b, c}};
  }

  // What the last op has made.
  Operand Result() const
  {
    Operand x;
    x.kind = Kind::Result;
    x.channel = m_num_channels == 3 ? RGB : ALPHA;
    x.index = u8(m_num_ops - 1);
    return x;
  }

  void SetConstant(const Triple& value)
  {
    m_is_constant = true;
    m_constant = value;
  }

  Term Simplify(const Operand& a, const Operand& b, const Operand& c) const
  {
    using Form = Term::Form;
    Term t;
    const auto set = [&t](Form form, const Operand& x, const Operand& y = {}, const Operand& z = {}) {
      t.form = form;
      t.x = x;
      t.y = y;
      t.z = z;
    };
    if (a == b || Is(c, 0))
    {
      set(Form::Single, a);
    }
    else if (Is(c, ONE))
    {
      set(Form::Single, b);
    }
    else if (c.IsConstant() && a.IsConstant() && b.IsConstant())
    {
      for (int i = 0; i < 3; ++i)
      {
        const int weight = c.value[i] + (c.value[i] >> 7);
        t.offset[i] = (a.value[i] * (256 - weight) + b.value[i] * weight + 128) >> 8;
      }
    }
    else if (c.IsConstant() && a.IsConstant())
    {
      t.offset = Multiply(a.value, Inverted(c).value);
      set(Form::Product, b, c);
    }
    else if (c.IsConstant() && b.IsConstant())
    {
      t.offset = Multiply(b.value, c.value);
      set(Form::Product, a, Inverted(c));
    }
    else if (Is(a, 0) || Is(b, 0))
    {
      if (Is(a, 0) && Is(b, 0))
        return t;
      if (Is(a, 0))
        set(Form::Product, b, c);
      else
        set(Form::Product, a, Inverted(c));
    }
    else
    {
      set(a.IsConstant() && b.IsConstant() ? Form::Ramp : Form::Lerp, b, a, c);
    }

    if (t.form == Form::Product && (Is(t.x, ONE) || Is(t.y, ONE)))
      set(Form::Single, Is(t.x, ONE) ? t.y : t.x);
    if (t.form == Form::Single && t.x.IsConstant())
    {
      t.offset = Map(t.offset, t.x.value, std::plus<int>());
      t.form = Form::Zero;
    }
    return t;
  }

  // x * scale, where x can be the last op's result.
  void Scale(const Operand& x, u8 scale)
  {
    if (scale == SCALE_HALF)
    {
      Push(F_MODULATE, SCALE_1, x, Constant(HALF));
      return;
    }
    if (m_num_ops > 0 && x == Result())
    {
      Op& last = m_ops[m_num_ops - 1];
      if (last.scale + scale <= SCALE_4)
      {
        last.scale += scale;
        return;
      }
    }
    Push(F_REPLACE, scale, x);
  }

  // (x + offset) * scale
  void AddOffset(const Operand& x, Triple offset, u8 scale)
  {
    if (scale == SCALE_HALF)
    {
      // Halves first, so that no sum gets cut off.
      Scale(x, SCALE_HALF);
      AddOffset(Result(), Map(offset, [](int v) { return v >> 1; }), SCALE_1);
      return;
    }
    // Beyond that, it makes no difference.
    offset = Map(offset, [](int v) { return std::clamp(v, -ONE, ONE); });
    const auto positive = Constant(Map(offset, [](int v) { return std::max(v, 0); }));
    const auto negative = Constant(Map(offset, [](int v) { return std::max(-v, 0); }));
    if (AllAre(offset, 0))
    {
      Scale(x, scale);
    }
    else if (AllAtLeast(offset, 0))
    {
      Push(F_ADD, scale, x, positive);
    }
    else if (AllAtMost(offset, 0))
    {
      Push(F_SUBTRACT, scale, x, negative);
    }
    else if ((AllAtLeast(offset, -HALF) && AllAtMost(offset, ONE - HALF)) || m_effort == Effort::Low)
    {
      m_exact &= AllAtLeast(offset, -HALF) && AllAtMost(offset, ONE - HALF);
      Push(F_ADD_SIGNED, scale, x,
           Constant(Map(offset, [](int v) { return std::clamp(v + HALF, 0, ONE); })));
    }
    else
    {
      Push(F_ADD, SCALE_1, x, positive);
      Push(F_SUBTRACT, scale, Result(), negative);
    }
  }

  // Goes from `at_0`, where x is 0, to `at_1`, where x is 1. These can be far beyond 0 to 1, and only
  // the result has to be in between.
  void MakeRamp(const Operand& x, Triple at_0, Triple at_1)
  {
    for (int i = 0; i < 3; ++i)
    {
      if ((at_0[i] >= ONE && at_1[i] >= ONE) || (at_0[i] <= 0 && at_1[i] <= 0))
        at_0[i] = at_1[i] = std::clamp(at_0[i], 0, ONE);
    }
    const Triple slope = Map(at_1, at_0, std::minus<int>());
    const bool goes_up = AllAtLeast(slope, 0), goes_down = AllAtMost(slope, 0);
    if (goes_up && goes_down)
    {
      SetConstant(at_0);
      return;
    }
    const auto in_range = [this](const Triple& value) {
      return AllAtLeast(value, 0) && AllAtMost(value, ONE);
    };
    if (goes_up && !(in_range(at_0) && in_range(at_1)))
    {
      MakeSteepRamp(x, at_0, slope);
      return;
    }
    if (goes_down && !(in_range(at_0) && in_range(at_1)))
    {
      MakeSteepRamp(Inverted(x), at_1, Map(slope, std::negate<int>()));
      return;
    }

    m_exact &= in_range(at_0) && in_range(at_1);
    const auto clamp = [](int v) { return std::clamp(v, 0, ONE); };
    at_0 = Map(at_0, clamp);
    at_1 = Map(at_1, clamp);
    if (AllAre(at_0, 0))
    {
      Push(F_MODULATE, SCALE_1, x, Constant(at_1));
    }
    else if (AllAre(at_1, 0))
    {
      Push(F_MODULATE, SCALE_1, Inverted(x), Constant(at_0));
    }
    else if (goes_up)
    {
      Push(F_MODULATE, SCALE_1, x, Constant(slope));
      Push(F_ADD, SCALE_1, Result(), Constant(at_0));
    }
    else if (goes_down)
    {
      Push(F_MODULATE, SCALE_1, Inverted(x), Constant(Map(slope, std::negate<int>())));
      Push(F_ADD, SCALE_1, Result(), Constant(at_1));
    }
    else
    {
      Push(F_MODULATE, SCALE_1, x, Constant(at_1));
      Push(F_MULTIPLY_ADD, SCALE_1, Inverted(x), Constant(at_0), Result());
    }
  }

  // start + slope * x, with a slope that isn't negative in any channel.
  void MakeSteepRamp(const Operand& x, const Triple& start, const Triple& slope)
  {
    Operand rising = x;
    Triple factor = slope;
    if (!AllAtLeast(start, 0))
    {
      // (x - zero) * slope. As much as possible of that is done by the scale of the first op, which
      // may only cut off what would be cut off anyway.
      Triple zero{};
      int lowest = 4 * ONE;
      for (int i = 0; i < m_num_channels; ++i)
      {
        if (slope[i] == 0)
          continue;
        zero[i] = std::max(-start[i], 0) * ONE / slope[i];
        lowest = std::min(lowest, slope[i]);
      }
      const u8 scale = lowest >= 4 * ONE ? SCALE_4 : lowest >= 2 * ONE ? SCALE_2 : SCALE_1;
      Push(F_SUBTRACT, scale, x, Constant(zero));
      rising = Result();
      factor = Map(slope, [scale](int v) { return v >> scale; });
    }
    if (!AllAre(factor, ONE))
    {
      u8 scale = SCALE_1;
      while (scale < SCALE_4 && !AllAtMost(factor, ONE << scale))
        ++scale;
      Push(F_MODULATE, scale, rising,
           Constant(Map(factor, [scale](int v) { return std::min(v >> scale, ONE); })));
      rising = Result();
    }
    const Triple above = Map(start, [](int v) { return std::clamp(v, 0, ONE); });
    if (!AllAre(above, 0) || rising == x)
      AddOffset(rising, above, SCALE_1);
  }

  // Computes the term if it isn't a simple operand already.
  Operand Compute(const Term& term)
  {
    switch (term.form)
    {
    case Term::Form::Product:
      Push(F_MODULATE, SCALE_1, term.x, term.y);
      return Result();
    case Term::Form::Lerp:
      Push(F_INTERPOLATE, SCALE_1, term.x, term.y, term.z);
      return Result();
    case Term::Form::Ramp:
      MakeRamp(term.z, term.y.value, term.x.value);
      return Result();
    default:
      return term.x;
    }
  }

  // (term + offset) * scale, or (-term + offset) * scale
  void AddTerm(const Term& term, const Triple& offset, bool subtract, u8 scale)
  {
    if (term.form == Term::Form::Zero)
    {
      SetConstant(Map(offset, [scale](int v) { return Scaled(v, scale); }));
      return;
    }
    if (term.form == Term::Form::Ramp)
    {
      const auto end = [&](const Operand& x) {
        return Map(x.value, offset,
                   [&](int v, int o) { return Scaled((subtract ? -v : v) + o, scale); });
      };
      MakeRamp(term.z, end(term.y), end(term.x));
      return;
    }
    if (term.form == Term::Form::Product && !subtract && scale != SCALE_HALF &&
        !term.x.IsConstant() && !term.y.IsConstant() && !AllAre(offset, 0) &&
        AllAtLeast(offset, 0))
    {
      Push(F_MULTIPLY_ADD, scale, term.x, term.y,
           Constant(Map(offset, [](int v) { return std::min(v, ONE); })));
      return;
    }
    const Operand x = Compute(term);
    if (subtract)
      AddOffset(Inverted(x), Map(offset, [](int v) { return v - ONE; }), scale);
    else
      AddOffset(x, offset, scale);
  }

  // The same with one more operand to add.
  void AddTermAndOperand(const Term& term, const Triple& offset, const Operand& d, bool subtract,
                         u8 scale)
  {
    if (term.form == Term::Form::Zero)
    {
      AddOffset(d, offset, scale);
      return;
    }
    if (term.form == Term::Form::Product && !subtract && scale != SCALE_HALF &&
        AllAtLeast(offset, 0))
    {
      Push(F_MULTIPLY_ADD, SCALE_1, term.x, term.y, d);
      AddOffset(Result(), offset, scale);
      return;
    }
    const Operand x = Compute(term);
    if (scale == SCALE_HALF && !subtract)
    {
      Push(F_INTERPOLATE, SCALE_1, d, x, Constant(HALF));
      AddOffset(Result(), Map(offset, [](int v) { return v >> 1; }), SCALE_1);
      return;
    }
    if (AllAre(offset, subtract ? HALF : -HALF))
    {
      Push(F_ADD_SIGNED, SCALE_1, d, subtract ? Inverted(x) : x);
      Scale(Result(), scale);
      return;
    }
    // With an offset the other way, the sum can get cut off in between.
    m_exact &= subtract ? AllAtMost(offset, 0) : AllAtLeast(offset, 0);
    Push(subtract ? F_SUBTRACT : F_ADD, SCALE_1, d, x);
    AddOffset(Result(), offset, scale);
  }

  // 1 where the comparison is true and 0 elsewhere. The 3DS can't compare, but a small difference
  // that is made large enough does the same.
  Operand GetCondition(const Operand& a, const Operand& b, bool equal)
  {
    if (a == b)
      return Constant(equal ? ONE : 0);
    if (a.IsConstant() && b.IsConstant())
    {
      return Constant(Map(a.value, b.value, [equal](int x, int y) {
        return (equal ? x == y : x > y) ? ONE : 0;
      }));
    }
    if (!equal)
    {
      if (Is(a, 0) || Is(b, ONE))
        return Constant(0);
      Push(F_SUBTRACT, SCALE_4, a, b);
      Amplify(m_effort == Effort::High ? 2 : m_effort == Effort::Medium ? 1 : 0);
      return Result();
    }
    if (Is(a, 0) || Is(b, 0) || Is(a, ONE) || Is(b, ONE))
    {
      const Operand& constant = a.IsConstant() ? a : b;
      const Operand& other = a.IsConstant() ? b : a;
      const Operand x = Is(constant, 0) ? other : Inverted(other);
      Push(F_ADD, SCALE_4, x, x);
      Amplify(m_effort == Effort::High ? 2 : 1);
      return Inverted(Result());
    }
    Push(F_SUBTRACT, SCALE_4, a, b);
    const Operand above = Result();
    Push(F_SUBTRACT, SCALE_4, b, a);
    Push(F_ADD, SCALE_4, above, Result());
    Amplify(1);
    m_exact = false;  // a difference of 1 only counts half
    return Inverted(Result());
  }

  // Multiplies the last result by 8, as often as wanted.
  void Amplify(int times)
  {
    m_exact &= m_effort == Effort::High;
    for (int i = 0; i < times; ++i)
      Push(F_ADD, SCALE_4, Result(), Result());
  }

  int m_num_channels = 3;
  Effort m_effort = Effort::High;
  bool m_exact = true;
  bool m_can_leave_range = false;  // 0 to 1, if there's no clamp
  bool m_is_constant = false;
  Triple m_constant{};
  std::array<Op, MAX_OPS> m_ops;
  int m_num_ops = 0;
};

// ---- All of them ----

// One of the GameCube's registers.
struct Value
{
  bool is_constant = true;
  Triple constant{};
  int stage = -1;  // 3DS stage whose output holds it
};

class Compiler
{
public:
  Compiler(const GCTevConfig& in, PicaTevConfig* out, Effort effort)
      : m_in(in), m_out(out), m_effort(effort)
  {
  }

  // False if it takes more stages than the 3DS has.
  bool Run()
  {
    *m_out = PicaTevConfig();
    for (int r = 0; r < 4; ++r)
    {
      m_rgb[r].constant = {m_in.regs[r][0], m_in.regs[r][1], m_in.regs[r][2]};
      m_alpha[r].constant.fill(m_in.regs[r][3]);
    }

    // Without room for all of them, the result of the ones before has to do.
    const int num = std::clamp(m_in.num_stages, 1, 16);
    for (int i = 0; i < num; ++i)
    {
      if (!AddStage(m_in.stages[i]))
        return false;
    }

    // The GameCube outputs what the last stage writes to.
    const GCTevStage& last = m_in.stages[num - 1];
    const Value& rgb = m_rgb[last.color_dest & 3];
    const Value& alpha = m_alpha[last.alpha_dest & 3];
    const bool rgb_is_there = !rgb.is_constant && rgb.stage == m_rgb_chain.previous;
    const bool alpha_is_there =
        !m_in.needs_alpha || (!alpha.is_constant && alpha.stage == m_alpha_chain.previous);
    if (rgb_is_there && alpha_is_there)
      return true;
    if (m_out->num_stages == MAX_STAGES)
    {
      m_out->exact = false;
      return false;
    }
    Op rgb_op, alpha_op;
    rgb_op.operands[0] = ReadRegister(last.color_dest & 3, RGB);
    alpha_op.operands[0] = m_in.needs_alpha ? ReadRegister(last.alpha_dest & 3, ALPHA) : Constant(ONE);
    rgb_op.operands[0] = LowBits(rgb_op.operands[0]);
    alpha_op.operands[0] = LowBits(alpha_op.operands[0]);
    AddOps(&rgb_op, &alpha_op, 0, 0);
    return true;
  }

private:
  // The 3DS stages' colours or alphas. A stage can read the one before it ("previous", which stages
  // with nothing to do pass on) and a buffer, which some stage two or more before it has filled.
  struct Chain
  {
    struct Read
    {
      int writer, reader;
    };
    int previous = -1;
    std::array<Read, 2 * MAX_STAGES> reads;  // of the buffer
    int num_reads = 0;
  };

  bool AddStage(const GCTevStage& stage)
  {
    m_stage = &stage;
    if (stage.tex_unit >= 0)
    {
      m_tex_unit = stage.tex_unit;
      m_tex_swap = stage.tex_swap;
    }

    Combiner color(3, m_effort), alpha(1, m_effort);
    if (stage.color_used)
      SetUpColor(&color);
    if (stage.alpha_used)
      SetUpAlpha(&alpha);

    // Both end with the same 3DS stage, so that the ones before it can still read the old registers.
    const int num_ops = std::max(color.NumOps(), alpha.NumOps());
    if (m_out->num_stages + num_ops > MAX_STAGES)
    {
      m_out->exact = false;
      return false;
    }
    m_out->exact &= color.IsExact() && alpha.IsExact();
    const int first = m_out->num_stages;
    const int first_color = first + num_ops - color.NumOps();
    const int first_alpha = first + num_ops - alpha.NumOps();
    for (int j = first; j < first + num_ops; ++j)
    {
      AddOps(j >= first_color ? &color.GetOp(j - first_color) : nullptr,
             j >= first_alpha ? &alpha.GetOp(j - first_alpha) : nullptr, first_color, first_alpha);
    }

    const auto store = [&](const Combiner& combiner, Value* value) {
      value->is_constant = combiner.IsConstant();
      value->constant = combiner.GetConstant();
      value->stage = first + num_ops - 1;
    };
    if (stage.color_used)
      store(color, &m_rgb[stage.color_dest & 3]);
    if (stage.alpha_used)
      store(alpha, &m_alpha[stage.alpha_dest & 3]);
    return true;
  }

  static int GetBias(u8 bias)
  {
    return bias == BIAS_ADDHALF ? HALF : bias == BIAS_SUBHALF ? -HALF : 0;
  }

  void SetUpColor(Combiner* combiner)
  {
    const GCTevStage& s = *m_stage;
    const u8* const args = s.color_args;
    const Operand c = ColorInput(args[2]), d = ColorArgument(args[3]);
    if (s.color_bias == BIAS_COMPARE)
    {
      const u8 channel = GetComparedChannel(s.color_scale, combiner);
      combiner->Compare(OneChannel(ColorInput(args[0]), channel),
                        OneChannel(ColorInput(args[1]), channel), c, d, s.color_op != 0,
                        s.color_wraps);
    }
    else
    {
      combiner->Calculate(ColorInput(args[0]), ColorInput(args[1]), c, d, s.color_op != 0,
                          GetBias(s.color_bias), s.color_scale, s.color_wraps);
    }
    combiner->Finish(s.color_clamp);
  }

  void SetUpAlpha(Combiner* combiner)
  {
    const GCTevStage& s = *m_stage;
    const u8* const args = s.alpha_args;
    const Operand c = AlphaInput(args[2]), d = AlphaArgument(args[3]);
    if (ComparesColorsForAlpha(s))
    {
      const u8 channel = GetComparedChannel(s.alpha_scale, combiner);
      combiner->Compare(OneChannel(ColorInput(s.color_args[0]), channel),
                        OneChannel(ColorInput(s.color_args[1]), channel), c, d, s.alpha_op != 0,
                        s.alpha_wraps);
    }
    else if (s.alpha_bias == BIAS_COMPARE)
    {
      combiner->Compare(AlphaInput(args[0]), AlphaInput(args[1]), c, d, s.alpha_op != 0,
                        s.alpha_wraps);
    }
    else
    {
      combiner->Calculate(AlphaInput(args[0]), AlphaInput(args[1]), c, d, s.alpha_op != 0,
                          GetBias(s.alpha_bias), s.alpha_scale, s.alpha_wraps);
    }
    combiner->Finish(s.alpha_clamp);
  }

  // Some modes compare numbers of 16 or 24 bits, made of two or three channels: the highest one has to
  // do for them.
  static u8 GetComparedChannel(u8 mode, Combiner* combiner)
  {
    if (mode == COMPARE_GR16 || mode == COMPARE_BGR24)
      combiner->SetInexact();
    return mode == COMPARE_EACH ? RGB : mode;
  }

  static Operand OneChannel(Operand x, u8 channel)
  {
    if (channel == RGB)
      return x;
    if (x.IsConstant())
      x.value.fill(x.value[channel]);
    else if (x.channel == RGB)
      x.channel = channel;
    return x;
  }

  Operand ReadRegister(int index, u8 channel) const
  {
    const Value& value = channel == ALPHA ? m_alpha[index] : m_rgb[index];
    if (value.is_constant)
      return Constant(value.constant);
    Operand x;
    x.kind = Kind::Register;
    x.index = u8(index);
    x.channel = channel;
    return x;
  }

  Operand ReadTexture(u8 channel) const
  {
    if (m_tex_unit < 0)
      return Constant(ONE);  // nothing sampled yet: white
    Operand x;
    x.kind = Kind::Texture;
    x.index = u8(m_tex_unit);
    x.channel = channel;
    return x;
  }

  Operand ReadRaster(u8 channel) const
  {
    // The swap table can put the alpha into the other components, and the other way round.
    const u8* const swap = m_stage->ras_swap;
    const bool alpha = channel == RGB ? swap[0] == 3 && swap[1] == 3 && swap[2] == 3 :
                                        swap[channel] == 3;
    const RasValue value = alpha ? m_stage->ras_alpha : m_stage->ras_rgb;
    if (value != RasValue::Vertex)
      return Constant(value == RasValue::One ? ONE : 0);
    Operand x;
    x.kind = Kind::Raster;
    x.channel = channel;
    return x;
  }

  // The argument d. Constants in registers can be negative or larger than 1.
  Operand ColorArgument(u8 arg) const
  {
    switch (arg)
    {
    case CA_TEXC:
      return ReadTexture(RGB);
    case CA_TEXA:
      return ReadTexture(ALPHA);
    case CA_RASC:
      return ReadRaster(RGB);
    case CA_RASA:
      return ReadRaster(ALPHA);
    case CA_ONE:
      return Constant(ONE);
    case CA_HALF:
      return Constant(HALF);
    case CA_KONST:
      return Constant({m_stage->konst_color[0], m_stage->konst_color[1], m_stage->konst_color[2]});
    case CA_ZERO:
      return Constant(0);
    default:
      return ReadRegister(arg >> 1, arg & 1 ? ALPHA : RGB);
    }
  }

  Operand AlphaArgument(u8 arg) const
  {
    switch (arg)
    {
    case AA_TEXA:
      return ReadTexture(ALPHA);
    case AA_RASA:
      return ReadRaster(ALPHA);
    case AA_KONST:
      return Constant(m_stage->konst_alpha);
    case AA_ZERO:
      return Constant(0);
    default:
      return ReadRegister(arg, ALPHA);
    }
  }

  // The arguments a, b and c only get the low 8 bits.
  static Operand LowBits(Operand x)
  {
    for (int& v : x.value)
      v &= 0xFF;
    return x;
  }
  Operand ColorInput(u8 arg) const { return LowBits(ColorArgument(arg)); }
  Operand AlphaInput(u8 arg) const { return LowBits(AlphaArgument(arg)); }

  // ---- 3DS stages ----

  // Adds a stage. Without an op, it passes on what it gets. `first_rgb` and `first_alpha` are the
  // stages of the combiners' first ops.
  void AddOps(const Op* rgb, const Op* alpha, int first_rgb, int first_alpha)
  {
    const int j = m_out->num_stages++;
    PicaTevStage& stage = m_out->stages[j];
    stage = PicaTevStage();
    Triple rgb_constant{}, alpha_constant{};
    AddOp(rgb, j, first_rgb, false, stage.src_rgb, stage.op_rgb, &stage.func_rgb, &stage.scale_rgb,
          &rgb_constant);
    AddOp(alpha, j, first_alpha, true, stage.src_alpha, stage.op_alpha, &stage.func_alpha,
          &stage.scale_alpha, &alpha_constant);
    stage.color = u32(rgb_constant[0]) | u32(rgb_constant[1]) << 8 | u32(rgb_constant[2]) << 16 |
                  u32(alpha_constant[0]) << 24;
    if (rgb)
      m_rgb_chain.previous = j;
    if (alpha)
      m_alpha_chain.previous = j;
  }

  void AddOp(const Op* op, int j, int first, bool alpha, u8* sources, u8* modifiers, u8* function,
             u8* scale, Triple* constant)
  {
    std::fill_n(sources, 3, SRC_PREVIOUS);
    std::fill_n(modifiers, 3, u8(0));
    *function = F_REPLACE;
    *scale = SCALE_1;
    if (!op)
      return;
    *function = op->function;
    *scale = op->scale;
    for (int i = 0; i < NumOperands(op->function); ++i)
    {
      const Operand& x = op->operands[i];
      const u8* swap = nullptr;
      switch (x.kind)
      {
      case Kind::Constant:
        // (No op has two different ones.)
        sources[i] = SRC_CONSTANT;
        for (int c = 0; c < 3; ++c)
          (*constant)[c] = std::clamp(x.value[c], 0, ONE);
        continue;
      case Kind::Register:
      {
        const bool reads_alpha = x.channel == ALPHA;
        sources[i] =
            FindValue((reads_alpha ? m_alpha : m_rgb)[x.index].stage, j, reads_alpha);
        break;
      }
      case Kind::Result:
        sources[i] = FindValue(first + x.index, j, alpha);
        break;
      case Kind::Texture:
        sources[i] = u8(SRC_TEXTURE0 + x.index);
        swap = m_tex_swap;
        break;
      case Kind::Raster:
        sources[i] = SRC_PRIMARY;
        swap = m_stage->ras_swap;
        break;
      }
      modifiers[i] = u8(GetModifier(x.channel, swap, alpha) | (x.invert ? 1 : 0));
    }
  }

  // The operand modifier (GPU_TEVOP_RGB or GPU_TEVOP_A) that selects a channel of a source, after a
  // swap table.
  u8 GetModifier(u8 channel, const u8* swap, bool alpha)
  {
    if (channel == RGB)
    {
      if (!swap || (swap[0] == 0 && swap[1] == 1 && swap[2] == 2))
        return 0;
      // The 3DS can't change the order of colours: keep them.
      if (swap[0] != swap[1] || swap[1] != swap[2])
      {
        m_out->exact = false;
        return 0;
      }
      channel = swap[0];
    }
    else if (swap)
    {
      channel = swap[channel];
    }
    if (alpha)
      return channel == ALPHA ? 0 : u8(2 + 2 * channel);
    return channel == ALPHA ? 2 : u8(4 + 4 * channel);
  }

  // Where the stage `reader` can read what the stage `writer` has made.
  u8 FindValue(int writer, int reader, bool alpha)
  {
    Chain& chain = alpha ? m_alpha_chain : m_rgb_chain;
    u8& updates = alpha ? m_out->buffer_update_alpha : m_out->buffer_update_rgb;
    if (writer == chain.previous)
      return SRC_PREVIOUS;
    bool possible = writer >= 0 && writer < BUFFER_STAGES && reader >= writer + 2 &&
                    chain.num_reads < int(chain.reads.size());
    // No other value may take its place before that,
    for (int k = writer + 1; k <= reader - 2 && possible; ++k)
      possible = !(updates & (1 << k));
    // and it mustn't take the place of another one that is still needed.
    for (int i = 0; i < chain.num_reads && possible; ++i)
    {
      const Chain::Read& read = chain.reads[i];
      possible = !(writer > read.writer && writer <= read.reader - 2);
    }
    if (!possible)
    {
      m_out->exact = false;
      return SRC_PREVIOUS;
    }
    updates |= u8(1 << writer);
    chain.reads[chain.num_reads++] = {writer, reader};
    return SRC_PREVIOUS_BUFFER;
  }

  const GCTevConfig& m_in;
  PicaTevConfig* const m_out;
  const Effort m_effort;

  std::array<Value, 4> m_rgb, m_alpha;
  Chain m_rgb_chain, m_alpha_chain;
  const GCTevStage* m_stage = nullptr;
  s8 m_tex_unit = -1;
  const u8* m_tex_swap = nullptr;
};
}  // namespace

bool ComparesColorsForAlpha(const GCTevStage& stage)
{
  return stage.alpha_bias == BIAS_COMPARE && stage.alpha_scale != COMPARE_EACH;
}

void FindUsedResults(GCTevConfig* config)
{
  // Goes backwards. One bit for each register that a later stage reads, and another one if it reads
  // more than the low 8 bits, as the argument d does.
  struct Reads
  {
    u32 any = 0, all_bits = 0;
    void Add(u32 reg, bool all) { any |= 1u << reg, all_bits |= u32(all) << reg; }
    void Remove(u32 reg) { any &= ~(1u << reg), all_bits &= ~(1u << reg); }
  };
  Reads colors, alphas;
  const GCTevStage& last = config->stages[config->num_stages - 1];
  colors.Add(last.color_dest & 3, false);
  if (config->needs_alpha)
    alphas.Add(last.alpha_dest & 3, false);
  for (int i = config->num_stages - 1; i >= 0; --i)
  {
    GCTevStage& stage = config->stages[i];
    const u32 color_dest = stage.color_dest & 3, alpha_dest = stage.alpha_dest & 3;
    stage.color_used = (colors.any >> color_dest) & 1;
    stage.alpha_used = (alphas.any >> alpha_dest) & 1;
    stage.color_wraps = !stage.color_clamp && !((colors.all_bits >> color_dest) & 1);
    stage.alpha_wraps = !stage.alpha_clamp && !((alphas.all_bits >> alpha_dest) & 1);
    colors.Remove(color_dest);
    alphas.Remove(alpha_dest);
    const auto read_color = [&](int k) {
      if (const u8 arg = stage.color_args[k]; arg <= CA_A2)
        (arg & 1 ? alphas : colors).Add(arg >> 1, k == 3);
    };
    for (int k = 0; k < 4; ++k)
    {
      if (stage.color_used || (k < 2 && stage.alpha_used && ComparesColorsForAlpha(stage)))
        read_color(k);
      if (stage.alpha_used && stage.alpha_args[k] <= AA_A2)
        alphas.Add(stage.alpha_args[k], k == 3);
    }
  }
}

void CompileTev(const GCTevConfig& in, PicaTevConfig* out)
{
  for (const Effort effort : {Effort::High, Effort::Medium, Effort::Low})
  {
    if (Compiler(in, out, effort).Run())
      return;
  }
}
}  // namespace SW::CTRGPU
