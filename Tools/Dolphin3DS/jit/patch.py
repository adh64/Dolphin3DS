#!/usr/bin/env python3

# Copyright 2026 Dolphin Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

"""Writes the changed copy of one of Dolphin's files that a test program is built with.

Usage: patch.py FILE OUTPUT      (the name of FILE says which changes are made)

The JIT itself stays as it is. Only the call of generated code goes to the simulator, and the
interpreter gets a few switches for things that the JIT does differently on purpose.
"""

import re
import sys
from pathlib import Path


class Source:
    def __init__(self, text):
        self.text = text

    def replace(self, old, new):
        """Every change has to find its place exactly once, so that none gets lost unnoticed."""
        count = self.text.count(old)
        if count != 1:
            sys.exit(f"patch.py: found this {count} times instead of once:\n{old}")
        self.text = self.text.replace(old, new)

    def insert_before(self, marker, new):
        self.replace(marker, new + marker)


def patch_jit_header(source):
    """The simulator runs the generated code, and the test program may look inside."""
    source.replace(
        "reinterpret_cast<EnterCodeFunction>(const_cast<u8*>(m_enter_code))"
        "(&m_ppc_state.cr, entry);",
        "ArmSimEnterCode(m_enter_code, &m_ppc_state.cr, entry);",
    )
    source.replace(
        "  friend class JitArm11BlockCache;\n",
        "  friend class JitArm11BlockCache;\n  friend struct ::HarnessAccess;\n",
    )
    # Without TIERS=1, all blocks count as hot.
    source.replace(
        "return m_hot_blocks.contains(address);",
        "return g_all_hot || m_hot_blocks.contains(address);",
    )
    source.replace(
        "\nclass JitArm11;\n",
        "\nextern bool g_all_hot;\n"
        "void ArmSimEnterCode(const u8* code, void* context, const u8* entry);\n"
        "struct HarnessAccess;\n"
        "class JitArm11;\n",
    )


def patch_timers(source):
    """How many ticks a step of the time base takes is a variable: usually it stands still, as the
    JIT doesn't count the cycles of each instruction one by one."""
    source.text, count = re.subn(
        r"enum\s*\{\s*TIMER_RATIO = 12\s*\};", "inline u32 TIMER_RATIO = 12;", source.text
    )
    if count != 1:
        sys.exit("patch.py: didn't find TIMER_RATIO")
    source.replace("cpu_ticks(tb_ticks * TIMER_RATIO)", "cpu_ticks(tb_ticks * 12)")


def patch_worker(source):
    """The test program says when the other core is done."""
    source.replace("bool IsDone() const {", "bool m_is_waiting = false;\n  bool IsDone();\n  bool HasFinished() const {")


def patch_core_timing(source):
    """How long a time slice can be if there's no event is a variable, so that slices end anywhere."""
    source.replace(
        "static constexpr int MAX_SLICE_LENGTH = 50000;",
        "int g_max_slice_length = 50000;\n#define MAX_SLICE_LENGTH g_max_slice_length",
    )


def patch_sample_clock(source):
    """Samples can come so often that most time slices are divided for them."""
    source.text, count = re.subn(
        r"static constexpr s64 ([A-Z_]+) = ", r"static inline s64 \1 = ", source.text
    )
    if count != 3:
        sys.exit("patch.py: didn't find the distances of the samples")
    source.replace("\nprivate:\n", "\npublic:\n")


def patch_fp_utils(source):
    """Multiply-adds can round the product, as the JIT does it by default, and subnormal singles are
    noted, which the JIT takes for 0."""
    source.replace(
        """  if (!single)
  {
    result.value = std::fma(a, c, sub ? -b : b);
  }
""",
        """  if (g_ref_nonfused)
  {
    const auto is_single = [](double v) { return static_cast<double>(static_cast<float>(v)) == v; };
    if (single && is_single(a) && is_single(b) && is_single(c))
    {
      volatile float product = static_cast<float>(a * c);
      result.value = static_cast<double>(product) + (sub ? -b : b);
    }
    else
    {
      volatile double product = a * (single ? Force25Bit(c) : c);
      result.value = product + (sub ? -b : b);
    }
  }
  else if (!single)
  {
    result.value = std::fma(a, c, sub ? -b : b);
  }
""",
    )
    subnormal = """  else if (exp == 0 && frac != 0)  // Subnormal number
  {
"""
    source.replace(subnormal, subnormal + "    g_saw_subnormal = true;\n")
    source.insert_before(
        """  float x = static_cast<float>(value);
  if (!cpu_info.bFlushToZero && fpscr.NI)
""",
        """  if (value != 0 && std::fabs(value) < 0x1.0p-126)
    g_saw_subnormal = true;
""",
    )
    source.insert_before(
        "inline float ForceSingle(const UReg_FPSCR& fpscr, double value)",
        "extern bool g_saw_subnormal;\n",
    )
    source.insert_before("inline double Force25Bit(double d)", "extern bool g_ref_nonfused;\n")


def patch_floating_point(source):
    """fctiw of a NaN can give 0, like in the JIT."""
    source.replace(
        """  if (std::isnan(b))
  {
    if (Common::IsSNAN(b))
      SetFPException(ppc_state, FPSCR_VXSNAN);

    value = 0x80000000;
""",
        """  if (std::isnan(b))
  {
    if (Common::IsSNAN(b))
      SetFPException(ppc_state, FPSCR_VXSNAN);

    value = g_nan_to_zero ? 0 : 0x80000000;
""",
    )
    source.text = "extern bool g_nan_to_zero;\n" + source.text


def patch_memmap(source):
    """There are no hardware registers in the test."""
    source.text, count = re.subn(
        r"(?m)^ +system\.Get[A-Za-z]+\(\)\.RegisterMMIO.*$", "", source.text
    )
    if count == 0:
        sys.exit("patch.py: didn't find the hardware registers")


def patch_mmu(source):
    """Addresses behind the end of MEM1 count as wrong ones. The interpreter finds mirrors of it
    there, but neither the JIT nor a real console does."""
    note = (
        "    if (em_address >= m_memory.GetRamSizeReal())\n"
        "      NoteWrongAddress();\n"
        "    em_address &= m_memory.GetRamMask();\n"
    )
    mask = "    em_address &= m_memory.GetRamMask();\n"
    source.replace("    T value;\n" + mask, "    T value;\n" + note)
    comment = "    // mirrors of memory).\n"
    source.replace(comment + mask, comment + note)
    source.insert_before("\nnamespace PowerPC\n{\n", "\nvoid NoteWrongAddress();\n")


PATCHES = {
    "JitArm11.h": patch_jit_header,
    "SystemTimers.h": patch_timers,
    "CoreTiming.cpp": patch_core_timing,
    "SampleClock.h": patch_sample_clock,
    "Interpreter_FPUtils.h": patch_fp_utils,
    "Interpreter_FloatingPoint.cpp": patch_floating_point,
    "Memmap.cpp": patch_memmap,
    "MMU.cpp": patch_mmu,
    "Worker.h": patch_worker,
}


def main():
    if len(sys.argv) != 3 or Path(sys.argv[1]).name not in PATCHES:
        sys.exit(__doc__)
    path = Path(sys.argv[1])
    source = Source(path.read_text(encoding="utf-8"))
    PATCHES[path.name](source)
    Path(sys.argv[2]).write_text(source.text, encoding="utf-8")


if __name__ == "__main__":
    main()
