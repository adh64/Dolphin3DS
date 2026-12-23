// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// How PowerPCState has the registers that JitArm11's code works with, on the Nintendo 3DS.
//
// That code runs in the ARM11's big-endian mode. The game's data is big-endian, so its loads and
// stores need no extra instructions there, but whatever else the code reads and writes has to be
// big-endian in memory, too. These types convert it for everyone else, who can go on using it like
// a plain u32, u64 or pointer.

#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <type_traits>

#include <fmt/format.h>

#include "Common/CommonTypes.h"
#include "Common/Swap.h"

namespace PowerPC
{
template <typename T>
class BigEndian
{
  using Raw = std::conditional_t<sizeof(T) == sizeof(u32), u32, u64>;
  static_assert(sizeof(T) == sizeof(Raw));

public:
  BigEndian() = default;
  explicit BigEndian(T value) { *this = value; }

  BigEndian& operator=(T value)
  {
    m_raw = Swap(std::bit_cast<Raw>(value));
    return *this;
  }
  operator T() const { return std::bit_cast<T>(Swap(m_raw)); }

  BigEndian& operator+=(auto value) { return *this = static_cast<T>(*this) + value; }
  BigEndian& operator-=(auto value) { return *this = static_cast<T>(*this) - value; }
  BigEndian& operator&=(auto value) { return *this = static_cast<T>(*this) & value; }
  BigEndian& operator|=(auto value) { return *this = static_cast<T>(*this) | value; }
  T operator--(int)
  {
    const T value = *this;
    *this = value - 1;
    return value;
  }

private:
  static Raw Swap(Raw value)
  {
    if constexpr (sizeof(Raw) == sizeof(u32))
      return Common::swap32(value);
    else
      return Common::swap64(value);
  }

  Raw m_raw;
};

// A field of the condition register: 64 bits, whose low word comes first. (LDRD and STRD reverse
// the bytes of each word, but don't exchange the words.)
class alignas(8) BigEndianCRField
{
public:
  BigEndianCRField() = default;
  explicit BigEndianCRField(u64 value) { *this = value; }

  BigEndianCRField& operator=(u64 value)
  {
    m_low = static_cast<u32>(value);
    m_high = static_cast<u32>(value >> 32);
    return *this;
  }
  operator u64() const { return (u64{m_high} << 32) | m_low; }

private:
  BigEndian<u32> m_low;
  BigEndian<u32> m_high;
};

// The floating point registers.
//
// Nothing in PowerPC code says whether one of them has a single or a double. But nearly all values
// in games are singles. The ARM11 computes with those much faster, and two of them fit into one of
// its registers. So there's room for ps0 as a double and as a single, and a bit for each register
// says which one counts. ps1 is always a single: on the console, it has no more precision either.
//
// JitArm11's code uses that directly. For everyone else, all values are the doubles they stand for,
// and this looks like an array of PairedSingle.
class PairedSingles
{
public:
  static constexpr u32 COUNT = 32;

  struct Slot
  {
    BigEndian<u64> ps0_double;
    BigEndian<u32> ps0_single;
    BigEndian<u32> ps1;
  };

  class ConstRegister
  {
  public:
    ConstRegister(const PairedSingles& registers, u32 index)
        : m_registers(registers), m_index(index)
    {
    }

    u64 PS0AsU64() const { return m_registers.GetPS0(m_index); }
    u64 PS1AsU64() const { return m_registers.GetPS1(m_index); }

    u32 PS0AsU32() const { return static_cast<u32>(PS0AsU64()); }
    u32 PS1AsU32() const { return static_cast<u32>(PS1AsU64()); }

    double PS0AsDouble() const { return std::bit_cast<double>(PS0AsU64()); }
    double PS1AsDouble() const { return std::bit_cast<double>(PS1AsU64()); }

  private:
    const PairedSingles& m_registers;
    const u32 m_index;
  };

  class Register : public ConstRegister
  {
  public:
    Register(PairedSingles& registers, u32 index)
        : ConstRegister(registers, index), m_registers(registers), m_index(index)
    {
    }
    Register(const Register&) = default;
    // Copies the value, as if this were the register itself.
    const Register& operator=(const Register& other) const
    {
      SetBoth(other.PS0AsU64(), other.PS1AsU64());
      return *this;
    }

    void SetPS0(u64 value) const { m_registers.SetPS0(m_index, value); }
    void SetPS0(double value) const { SetPS0(std::bit_cast<u64>(value)); }

    void SetPS1(u64 value) const { m_registers.SetPS1(m_index, value); }
    void SetPS1(double value) const { SetPS1(std::bit_cast<u64>(value)); }

    void SetBoth(u64 lhs, u64 rhs) const
    {
      SetPS0(lhs);
      SetPS1(rhs);
    }
    void SetBoth(double lhs, double rhs) const
    {
      SetPS0(lhs);
      SetPS1(rhs);
    }

    void Fill(u64 value) const { SetBoth(value, value); }
    void Fill(double value) const { SetBoth(value, value); }

  private:
    PairedSingles& m_registers;
    const u32 m_index;
  };

  Register operator[](std::size_t index) { return {*this, static_cast<u32>(index)}; }
  ConstRegister operator[](std::size_t index) const { return {*this, static_cast<u32>(index)}; }
  static constexpr std::size_t size() { return COUNT; }

  // Changes how ps0 is stored, but not its value: to a double, which is always possible, or to a
  // single, which fails if it isn't one's value.
  void MakePS0Double(u32 index);
  bool MakePS0Single(u32 index);
  // The same for an instruction that computes with singles. That's also possible with what the
  // interpreter has loaded as a single and stored as a double, because of IsSingle: with numbers
  // that are too small, and with NaNs, of which only the bits may change that nothing looks at.
  bool MakePS0SingleOperand(u32 index);
  // Whether a double (its bits) has the value of a single.
  static bool IsSingle(u64 value);

  std::array<Slot, COUNT> slots{};
  BigEndian<u32> doubles{};  // bit n: ps0 of register n is the double

private:
  u64 GetPS0(u32 index) const;
  u64 GetPS1(u32 index) const;
  void SetPS0(u32 index, u64 value);
  void SetPS1(u32 index, u64 value);
};
static_assert(std::is_standard_layout_v<PairedSingles>, "JitArm11 needs the offsets");
}  // namespace PowerPC

template <typename T>
struct fmt::formatter<PowerPC::BigEndian<T>> : fmt::formatter<T>
{
  auto format(const PowerPC::BigEndian<T>& value, fmt::format_context& ctx) const
  {
    return fmt::formatter<T>::format(static_cast<T>(value), ctx);
  }
};

template <>
struct fmt::formatter<PowerPC::BigEndianCRField> : fmt::formatter<u64>
{
  auto format(const PowerPC::BigEndianCRField& value, fmt::format_context& ctx) const
  {
    return fmt::formatter<u64>::format(static_cast<u64>(value), ctx);
  }
};
