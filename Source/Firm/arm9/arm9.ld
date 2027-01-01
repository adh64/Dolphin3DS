/* Copyright 2027 Dolphin Emulator Project
   SPDX-License-Identifier: GPL-3.0-or-later */

/* The ARM9's program is in its own memory, right behind the exception vectors. */

OUTPUT_ARCH(arm)
ENTRY(_start)

SECTIONS
{
  . = 0x08000040;
  .text :
  {
    KEEP(*(.crt0))
    KEEP(*(.init))
    *(.text .text.* .glue_7 .glue_7t)
    KEEP(*(.fini))
    . = ALIGN(4);
  }
  .rodata : { *(.rodata .rodata.*) . = ALIGN(4); }
  .ARM.extab : { *(.ARM.extab*) }
  __exidx_start = .;
  .ARM.exidx : { *(.ARM.exidx*) }
  __exidx_end = .;
  .data : { *(.data .data.*) . = ALIGN(4); }
  __tdata_lma = .;
  .tdata : { *(.tdata .tdata.*) . = ALIGN(4); }
  __tdata_lma_end = .;
  .tbss : { *(.tbss .tbss.*) . = ALIGN(4); }
  .init_array :
  {
    __preinit_array_start = .;
    KEEP(*(.preinit_array))
    __preinit_array_end = .;
    __init_array_start = .;
    KEEP(*(SORT(.init_array.*)))
    KEEP(*(.init_array))
    __init_array_end = .;
    __fini_array_start = .;
    KEEP(*(.fini_array))
    KEEP(*(SORT(.fini_array.*)))
    __fini_array_end = .;
  }
  __bss_start__ = .;
  .bss (NOLOAD) :
  {
    *(.bss .bss.* COMMON)
    . = ALIGN(4);
    __tls_start = .;
    . += SIZEOF(.tdata) + SIZEOF(.tbss);
    __tls_end = .;
  }
  __bss_end__ = .;
  __end__ = .;
  /DISCARD/ : { *(.comment .note* .ARM.attributes.none) }
}

ASSERT(__end__ < 0x080C0000, "There's too little room left for the heap")
