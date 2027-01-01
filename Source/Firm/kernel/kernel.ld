/* Copyright 2027 Dolphin Emulator Project
   SPDX-License-Identifier: GPL-3.0-or-later */

/* The kernel is in the AXI WRAM, whose first 32 KiB it uses for other things (see Layout.h). */

OUTPUT_ARCH(arm)
ENTRY(_start)

SECTIONS
{
  . = 0x1FF88000;
  __text_start = .;
  .text :
  {
    KEEP(*(.start))
    *(.text .text.*)
    . = ALIGN(0x1000);
    KEEP(*(.vectors))
    . = ALIGN(0x1000);
  }
  __text_end = .;
  .rodata : { *(.rodata .rodata.*) . = ALIGN(8); }
  .data : { *(.data .data.*) . = ALIGN(8); }
  .init_array :
  {
    __init_array_start = .;
    KEEP(*(SORT(.init_array.*)))
    KEEP(*(.init_array))
    __init_array_end = .;
  }
  .bss (NOLOAD) :
  {
    __bss_start = .;
    *(.bss .bss.* COMMON)
    . = ALIGN(8);
    __bss_end = .;
  }
  . = ALIGN(0x1000);
  .tables (NOLOAD) : { *(.tables) . = ALIGN(0x1000); }
  __tables_end = .;
  /* FAR_RAM_START in Layout.h. */
  .far 0x2FFC0000 (NOLOAD) : { *(.far) }
  __far_end = .;
  /DISCARD/ : { *(.comment .note* .ARM.exidx* .ARM.extab*) }
}

/* The last page has the boot ROM's vectors. */
ASSERT(__far_end <= 0x30000000, "The kernel has too much in the FCRAM")
ASSERT(__tables_end <= 0x1FFFF000, "The kernel doesn't fit into the AXI WRAM")
