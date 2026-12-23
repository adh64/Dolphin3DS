/* Copyright 2026 Dolphin Emulator Project
   SPDX-License-Identifier: GPL-2.0-or-later */

OUTPUT_ARCH(powerpc:common)
ENTRY(_start)
PHDRS { vec PT_LOAD; text PT_LOAD; data PT_LOAD; }
SECTIONS {
  . = 0x80000000;
  .vectors : { *(.vectors) } :vec
  . = 0x80010000;
  .init : { *(.init) } :text
  .text : { *(.text .text.* .glink) } :text
  .rodata : { *(.rodata .rodata.* .sdata2 .sdata2.* .eh_frame .got2 .fixup) } :text
  . = ALIGN(4096);
  .data : { *(.data .data.* .got .got.* .plt) } :data
  .sdata : { _SDA_BASE_ = . + 0x8000; *(.sdata .sdata.*) } :data
  _SDA2_BASE_ = _SDA_BASE_;
  .sbss (NOLOAD) : { *(.sbss .sbss.* .scommon) } :data
  .bss (NOLOAD) : { *(.bss .bss.* COMMON) } :data
  _end = .;
  /DISCARD/ : { *(.comment .gnu.attributes .note* .interp .dynamic .dynsym .dynstr .hash .gnu.hash) }
}
