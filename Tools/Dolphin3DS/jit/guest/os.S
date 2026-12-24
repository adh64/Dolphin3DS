// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The parts of a small operating system for the test that only exist in assembly: written like the
// ones games link with (exception vectors, contexts, lazily switched floating-point registers).
#include "os_layout.h"
#define r0 0
#define SRR0 26
#define SRR1 27
#define SPRG0 272
#define HID0 1008
#define GQR0 912

    .section .vectors,"ax"
.macro vector offset, number
    .org \offset
    mtspr SPRG0,4
    lwz 4,PHYSICAL_CONTEXT(0)
    stw 3,CTX_GPR+12(4)
    mfspr 3,SPRG0
    stw 3,CTX_GPR+16(4)
    stw 5,CTX_GPR+20(4)
    lhz 3,CTX_STATE(4)
    ori 3,3,STATE_EXC
    sth 3,CTX_STATE(4)
    mfcr 3
    stw 3,CTX_CR(4)
    mflr 3
    stw 3,CTX_LR(4)
    mfctr 3
    stw 3,CTX_CTR(4)
    mfxer 3
    stw 3,CTX_XER(4)
    mfspr 3,SRR0
    stw 3,CTX_SRR0(4)
    mfspr 3,SRR1
    stw 3,CTX_SRR1(4)
    mr 5,3
    nop
    mfmsr 3
    ori 3,3,0x30
    mtspr SRR1,3
    li 3,\number
    lwz 4,VIRTUAL_CONTEXT(0)
    rlwinm. 5,5,0,30,30
    bne 1f
    lis 5,FatalException@ha
    addi 5,5,FatalException@l
    mtspr SRR0,5
    rfi
1:  rlwinm 5,3,2,22,29
    lwz 5,EXCEPTION_TABLE(5)
    mtspr SRR0,5
    rfi
.endm
    vector 0x100,0
    vector 0x200,1
    vector 0x300,2
    vector 0x400,3
    vector 0x500,4
    vector 0x600,5
    vector 0x700,6
    vector 0x800,7
    vector 0x900,8
    .org 0xC00
    mfspr 9,HID0
    ori 10,9,8
    mtspr HID0,10
    isync
    sync
    mtspr HID0,9
    rfi

    .section .init,"ax"
    .globl _start
_start:
    lis 1,0x8170
    lis 13,_SDA_BASE_@h
    ori 13,13,_SDA_BASE_@l
    lis 2,_SDA2_BASE_@h
    ori 2,2,_SDA2_BASE_@l
    li 0,0
    stwu 1,-16(1)
    stw 0,4(1)
    bl main
finish:
    li 3,0
    lis 4,0x8000
    ori 4,4,0x2F00
    mtlr 4
    blr

    .text
    .globl FatalException
FatalException:
    lis 5,0x8000
    stw 3,0x1780(5)
    stw 4,0x1784(5)
    lis 1,0x8170
    bl OnFatalException
    b finish

    .globl OSDisableInterrupts
    .globl RasBegin
    .globl RasEnd
OSDisableInterrupts:
RasBegin:
    mfmsr 3
    rlwinm 4,3,0,17,15
    mtmsr 4
    rlwinm 3,3,17,31,31
RasEnd:
    blr

    .globl OSEnableInterrupts
OSEnableInterrupts:
    mfmsr 3
    ori 4,3,0x8000
    mtmsr 4
    rlwinm 3,3,17,31,31
    blr

    .globl OSRestoreInterrupts
OSRestoreInterrupts:
    cmpwi 3,0
    mfmsr 4
    beq 1f
    ori 5,4,0x8000
    b 2f
1:  rlwinm 5,4,0,17,15
2:  mtmsr 5
    rlwinm 3,4,17,31,31
    blr

    // Calls the function r3 with the stack that ends at r4, like games do for long interrupts.
    .globl CallOnStack
CallOnStack:
    mflr 0
    stw 0,4(1)
    stwu 1,-8(4)
    mr 1,4
    mtlr 3
    blrl
    lwz 5,0(1)
    lwz 0,4(5)
    mr 1,5
    mtlr 0
    blr

    .globl OSSaveContext
OSSaveContext:
    stmw 13,CTX_GPR+52(3)
    mfspr 0,GQR0+1
    stw 0,CTX_GQR+4(3)
    mfspr 0,GQR0+2
    stw 0,CTX_GQR+8(3)
    mfspr 0,GQR0+3
    stw 0,CTX_GQR+12(3)
    mfspr 0,GQR0+4
    stw 0,CTX_GQR+16(3)
    mfspr 0,GQR0+5
    stw 0,CTX_GQR+20(3)
    mfspr 0,GQR0+6
    stw 0,CTX_GQR+24(3)
    mfspr 0,GQR0+7
    stw 0,CTX_GQR+28(3)
    mfcr 0
    stw 0,CTX_CR(3)
    mflr 0
    stw 0,CTX_LR(3)
    stw 0,CTX_SRR0(3)
    mfmsr 0
    stw 0,CTX_SRR1(3)
    mfctr 0
    stw 0,CTX_CTR(3)
    mfxer 0
    stw 0,CTX_XER(3)
    stw 1,CTX_GPR+4(3)
    stw 2,CTX_GPR+8(3)
    li 0,1
    stw 0,CTX_GPR+12(3)
    li 3,0
    blr

    .globl OSLoadContext
OSLoadContext:
    lis 4,RasBegin@ha
    lwz 6,CTX_SRR0(3)
    addi 5,4,RasBegin@l
    cmplw 6,5
    ble 1f
    lis 4,RasEnd@ha
    addi 0,4,RasEnd@l
    cmplw 6,0
    bge 1f
    stw 5,CTX_SRR0(3)
1:  lwz 0,CTX_GPR(3)
    lwz 1,CTX_GPR+4(3)
    lwz 2,CTX_GPR+8(3)
    lhz 4,CTX_STATE(3)
    rlwinm. 5,4,0,30,30
    beq 2f
    rlwinm 4,4,0,31,29
    sth 4,CTX_STATE(3)
    lmw 5,CTX_GPR+20(3)
    b 3f
2:  lmw 13,CTX_GPR+52(3)
3:  lwz 4,CTX_GQR+4(3)
    mtspr GQR0+1,4
    lwz 4,CTX_GQR+8(3)
    mtspr GQR0+2,4
    lwz 4,CTX_GQR+12(3)
    mtspr GQR0+3,4
    lwz 4,CTX_GQR+16(3)
    mtspr GQR0+4,4
    lwz 4,CTX_GQR+20(3)
    mtspr GQR0+5,4
    lwz 4,CTX_GQR+24(3)
    mtspr GQR0+6,4
    lwz 4,CTX_GQR+28(3)
    mtspr GQR0+7,4
    lwz 4,CTX_CR(3)
    mtcr 4
    lwz 4,CTX_LR(3)
    mtlr 4
    lwz 4,CTX_CTR(3)
    mtctr 4
    lwz 4,CTX_XER(3)
    mtxer 4
    mfmsr 4
    rlwinm 4,4,0,17,15
    rlwinm 4,4,0,31,29
    mtmsr 4
    lwz 4,CTX_SRR0(3)
    mtspr SRR0,4
    lwz 4,CTX_SRR1(3)
    mtspr SRR1,4
    lwz 4,CTX_GPR+16(3)
    lwz 3,CTX_GPR+12(3)
    rfi

// (exception, context): what happens on a decrementer interrupt before any C.
    .globl DecrementerEntry
DecrementerEntry:
    stw 0,CTX_GPR(4)
    stw 1,CTX_GPR+4(4)
    stw 2,CTX_GPR+8(4)
    stmw 6,CTX_GPR+24(4)
    mfspr 0,GQR0+1
    stw 0,CTX_GQR+4(4)
    mfspr 0,GQR0+2
    stw 0,CTX_GQR+8(4)
    mfspr 0,GQR0+3
    stw 0,CTX_GQR+12(4)
    mfspr 0,GQR0+4
    stw 0,CTX_GQR+16(4)
    mfspr 0,GQR0+5
    stw 0,CTX_GQR+20(4)
    mfspr 0,GQR0+6
    stw 0,CTX_GQR+24(4)
    mfspr 0,GQR0+7
    stw 0,CTX_GQR+28(4)
    stwu 1,-8(1)
    b DecrementerCallback

// The first floating-point instruction of a thread that hasn't got the registers.
    .globl SwitchFPUContext
SwitchFPUContext:
    mfmsr 5
    ori 5,5,0x2000
    mtmsr 5
    isync
    lwz 5,CTX_SRR1(4)
    ori 5,5,0x2000
    mtspr SRR1,5
    lis 3,0x8000
    lwz 5,FPU_CONTEXT(3)
    stw 4,FPU_CONTEXT(3)
    cmpw 5,4
    beq 2f
    cmpwi 5,0
    beq 1f
    bl SaveFPUContext
1:  bl LoadFPUContext
2:  lwz 3,CTX_CR(4)
    mtcrf 0xff,3
    lwz 3,CTX_LR(4)
    mtlr 3
    lwz 3,CTX_SRR0(4)
    mtspr SRR0,3
    lwz 3,CTX_CTR(4)
    mtctr 3
    lwz 3,CTX_XER(4)
    mtxer 3
    lhz 3,CTX_STATE(4)
    rlwinm 3,3,0,31,29
    sth 3,CTX_STATE(4)
    lwz 5,CTX_GPR+20(4)
    lwz 3,CTX_GPR+12(4)
    lwz 4,CTX_GPR+16(4)
    rfi

    .globl SaveFPUContext
SaveFPUContext:  // r5
    lhz 3,CTX_STATE(5)
    ori 3,3,1
    sth 3,CTX_STATE(5)
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    stfd \n,CTX_FPR+8*\n(5)
    .endr
    mffs 0
    stfd 0,CTX_FPSCR(5)
    lfd 0,CTX_FPR(5)
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    psq_st \n,CTX_PSF+8*\n(5),0,0
    .endr
    blr

    .globl LoadFPUContext
LoadFPUContext:  // r4
    lhz 5,CTX_STATE(4)
    clrlwi. 5,5,31
    beq 1f
    lfd 0,CTX_FPSCR(4)
    mtfsf 0xff,0
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    psq_l \n,CTX_PSF+8*\n(4),0,0
    .endr
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    lfd \n,CTX_FPR+8*\n(4)
    .endr
1:  blr

    .globl DCZeroRange
DCZeroRange:
    cmplwi 4,0
    blelr
    clrlwi 5,3,27
    add 4,4,5
    addi 4,4,31
    srwi 4,4,5
    mtctr 4
1:  dcbz 0,3
    addi 3,3,32
    bdnz 1b
    blr

    .globl DCFlushRange
DCFlushRange:
    cmplwi 4,0
    blelr
    clrlwi 5,3,27
    add 4,4,5
    addi 4,4,31
    srwi 4,4,5
    mtctr 4
1:  dcbf 0,3
    addi 3,3,32
    bdnz 1b
    sc
    blr

// Calls a pointer to a member function: r12 = the pointer {this offset, vtable offset or -1,
// function or the vtable pointer's place}.
    .globl CallMember
CallMember:
    lwz 0,0(12)
    lwz 11,4(12)
    lwz 12,8(12)
    add 3,3,0
    cmpwi 11,0
    blt 1f
    lwzx 12,3,12
    lwzx 12,12,11
1:  mtctr 12
    bctr

// u32 InvokeMember(object, argument, pointer to member)
    .globl InvokeMember
InvokeMember:
    stwu 1,-16(1)
    mflr 0
    stw 0,20(1)
    mr 12,5
    bl CallMember
    lwz 0,20(1)
    mtlr 0
    addi 1,1,16
    blr

// Compilers for size keep the registers in shared code: r11 = the end of where they go.
    .globl savegpr_26
    .globl restgpr_26
savegpr_26: stw 26,-24(11)
savegpr_27: stw 27,-20(11)
savegpr_28: stw 28,-16(11)
savegpr_29: stw 29,-12(11)
    stw 30,-8(11)
    stw 31,-4(11)
    blr
restgpr_26: lwz 26,-24(11)
restgpr_27: lwz 27,-20(11)
restgpr_28: lwz 28,-16(11)
restgpr_29: lwz 29,-12(11)
    lwz 30,-8(11)
    lwz 31,-4(11)
    blr

// void* SolidHeapAllocate(heap, size, alignment): with a mutex at +24, the free size at +108 and
// the head at +112. (Our own code for the usual way to do this.)
    .globl SolidHeapAllocate
SolidHeapAllocate:
    stwu 1,-32(1)
    mflr 0
    stw 0,36(1)
    addi 11,1,32
    bl savegpr_29
    mr 29,3
    mr 30,4
    mr 31,5
    addi 3,3,24
    bl OSLockMutex
    cmplwi 30,4
    bge 1f
    li 30,4
1:  cmpwi 31,0
    blt 4f
    cmpwi 31,4
    mr 3,29
    mr 4,30
    li 5,4
    blt 2f
    mr 5,31
2:  bl AllocateFromHead
    mr 31,3
    b 5f
4:  neg 0,31
    mr 3,29
    cmpwi 0,4
    mr 4,30
    li 5,4
    blt 3f
    mr 5,0
3:  bl AllocateFromHead
    mr 31,3
5:  addi 3,29,24
    bl OSUnlockMutex
    addi 11,1,32
    mr 3,31
    bl restgpr_29
    lwz 0,36(1)
    mtlr 0
    addi 1,1,32
    blr

AllocateFromHead:
    stwu 1,-32(1)
    mflr 0
    stw 0,36(1)
    addi 11,1,32
    bl savegpr_28
    lwz 8,112(3)
    addi 7,4,3
    addi 6,5,-1
    lwz 0,108(3)
    add 4,5,8
    clrrwi 29,7,2
    not 6,6
    mr 28,3
    addi 4,4,-1
    mr 30,5
    and 6,6,4
    li 31,0
    subf 4,8,6
    add 4,29,4
    cmplw 4,0
    bgt 1f
    add 5,8,4
    subf 0,4,0
    stw 5,112(3)
    mr 31,6
    stw 0,108(3)
    b 2f
1:  mr 3,29
    mr 4,30
    crclr 6
    .weak OnHeapFull            # (not in programs without heaps)
    bl OnHeapFull
2:  addi 11,1,32
    mr 3,31
    bl restgpr_28
    lwz 0,36(1)
    mtlr 0
    addi 1,1,32
    blr

// void ConstructArray(void* block, void (*constructor)(void*, int), u32 size, u32 count)
    .globl ConstructArray
ConstructArray:
    stwu 1,-48(1)
    mflr 0
    stw 0,52(1)
    addi 11,1,48
    bl savegpr_27
    mr 27,3
    mr 28,4
    mr 29,5
    mr 30,6
    li 31,0
    stw 31,8(1)
    b 2f
1:  mr 3,27
    mr 12,28
    li 4,1
    mtctr 12
    bctrl
    lwz 3,8(1)
    add 27,27,29
    addi 31,3,1
    stw 31,8(1)
2:  lwz 0,8(1)
    cmplw 0,30
    blt 1b
    addi 11,1,48
    bl restgpr_27
    lwz 0,52(1)
    mtlr 0
    addi 1,1,48
    blr

// void CopyQuantized(const void* from, void* to, u32 pair_size): two pairs, with GQR5
    .globl CopyQuantized
CopyQuantized:
    psq_l 5,0(3),0,5
    psq_lx 6,3,5,0,5
    ps_merge10 7,5,5
    ps_merge10 7,7,7
    psq_st 7,0(4),0,5
    psq_stx 6,4,5,0,5
    blr
