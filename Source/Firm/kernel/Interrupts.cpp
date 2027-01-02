// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Interrupts.h"

#include "CrossCall.h"
#include "Scheduler.h"
#include "Time.h"

#include "arm11/drivers/cfg11.h"
#include "arm11/drivers/gic.h"
#include "arm11/drivers/interrupt.h"
#include "arm11/drivers/pdn.h"
#include "arm11/drivers/scu.h"

// libn3ds's own table: 32 private interrupts for each core, then the 96 shared ones.
extern "C" IrqIsr g_irqIsrTable[224];
extern "C" void SecondaryStart();

namespace Firm
{
constexpr u32 NO_INTERRUPT = 1023;
constexpr u32 PRIORITY = 14;

// What cores 2 and 3 run instead of the boot ROM. The steps are those of libn3ds's pdn.c, which has
// them switched off, and of the 3DS's own system.
__attribute__((naked, target("arm"))) static void LeaveBootRom()
{
  __asm__ volatile("cpsid aif, #0x13\n"
                   "mrc p15, 0, r0, c0, c0, 5\n"
                   "and r0, r0, #3\n"
                   "ldr r1, =0x17E00100\n"  // This core's interrupts on.
                   "mov r2, #1\n"
                   "str r2, [r1]\n"
                   "ldr r3, =0x10141310\n"  // Tell core 0 that we are here.
                   "strb r2, [r3, r0]\n"
                   "1:\n"
                   "wfi\n"
                   "ldr r2, [r1, #0xC]\n"  // Wait for the interrupt with our own number.
                   "str r2, [r1, #0x10]\n"
                   "ldr r3, =0x3FF\n"
                   "and r2, r2, r3\n"
                   "cmp r2, r0\n"
                   "bne 1b\n"
                   "ldr pc, =SecondaryStart\n"
                   ".pool\n");
}

static void SetSpeed(u32 mode)
{
  Pdn* const pdn = getPdnRegs();
  pdn->lgr_socmode = static_cast<u16>(mode);
  do
  {
    WaitForInterrupt();
  } while ((pdn->lgr_socmode & PDN_LGR_SOCMODE_ACK) == 0);
  pdn->lgr_socmode = pdn->lgr_socmode;  // Acknowledges it.
  getGicdRegs()->pending_clear[IRQ_PDN / 32] = BIT(IRQ_PDN % 32);
}

static void StartCore(u32 core)
{
  Pdn* const pdn = getPdnRegs();
  if ((pdn->lgr_cpu_cnt[core] & LGR_CPU_CNT_RST_STAT) == 0)
    pdn->lgr_cpu_cnt[core] = LGR_CPU_CNT_D_OVERL_EN | LGR_CPU_CNT_NORST;
}

static void WaitForCore(u32 core)
{
  constexpr u32 MASK = LGR_CPU_CNT_RST_STAT | LGR_CPU_CNT_D_OVERL_EN;
  while ((getPdnRegs()->lgr_cpu_cnt[core] & MASK) != LGR_CPU_CNT_RST_STAT)
  {
  }
}

u32 StartCores()
{
  Cfg11* const cfg11 = getCfg11Regs();
  if ((cfg11->socinfo & SOCINFO_LGR2) == 0)
    return 0;

  Gicd* const gicd = getGicdRegs();
  Pdn* const pdn = getPdnRegs();
  Scu* const scu = getScuRegs();
  getGiccRegs()->ctrl = 1;
  for (u32 i = 0; i < 4; ++i)
    gicd->enable_clear[i] = 0xFFFFFFFF;
  gicd->pending_clear[IRQ_PDN / 32] = BIT(IRQ_PDN % 32);
  gicd->pri[IRQ_PDN / 4] = 0;
  gicd->target[IRQ_PDN / 4] = 1;  // Core 0.
  gicd->enable_set[IRQ_PDN / 32] = BIT(IRQ_PDN % 32);
  gicd->ctrl = 1;
  // Some programs leave this set.
  pdn->lgr_socmode = pdn->lgr_socmode;

  if ((pdn->lgr_socmode & SOCMODE_MASK) != SOCMODE_LGR2_804MHZ)
  {
    pdn->lgr_cnt = PDN_LGR_CNT_L2C_EN | PDN_LGR_CNT_WRAM_EXT_EN;
    WaitCycles(403);
    SetSpeed(SOCMODE_LGR2_804MHZ);
  }
  // The program that loads the .firm may have left the extra memory off.
  if ((pdn->lgr_cnt & PDN_LGR_CNT_WRAM_EXT_EN) == 0)
    pdn->lgr_cnt = pdn->lgr_cnt | PDN_LGR_CNT_WRAM_EXT_EN;
  cfg11->gpu_n3ds_cnt = GPU_N3DS_CNT_TEX_FIX | GPU_N3DS_CNT_N3DS_MODE;
  cfg11->cdma_peripherals = CDMA_PERIPHERALS_ALL;

  u32 cores = 2;
  if ((scu->config & SCU_CPU_NUM_MASK) == SCU_CPU_NUM_4)
  {
    cores = 4;
    scu->cpu_stat = scu->cpu_stat & ~(SCU_STAT_MASK(3) | SCU_STAT_MASK(2));
    // The new cores can only leave the boot ROM at the lower speed.
    SetSpeed(SOCMODE_LGR2_268MHZ);
    cfg11->bootrom_overlay_cnt = BOOTROM_OVERLAY_CNT_EN;
    cfg11->bootrom_overlay_val = reinterpret_cast<u32>(LeaveBootRom);
    StartCore(2);
    StartCore(3);
    WaitForCore(2);
    WaitForCore(3);
    cfg11->bootrom_overlay_cnt = 0;
    SetSpeed(SOCMODE_LGR2_804MHZ);
    SendInterrupt(2, BIT(2));
    SendInterrupt(3, BIT(3));
  }
  gicd->enable_clear[IRQ_PDN / 32] = BIT(IRQ_PDN % 32);

  // Core 1 has been waiting for an address in the boot ROM since the 3DS was turned on.
  Register(CORE1_ENTRY) = reinterpret_cast<u32>(SecondaryStart);
  SendInterrupt(1, BIT(1));
  return cores;
}

void InitCoherency()
{
  Scu* const scu = getScuRegs();
  // All cores may use everything there, such as the counter of core 0.
  constexpr u32 ACCESS = SCU_CTRL_RST_VAL;
  scu->ctrl = ACCESS;
  scu->inval_all = SCU_WAY_ALL;
  scu->ctrl = ACCESS | SCU_EN;
  SyncBarrier();
}

void InitInterrupts()
{
  IRQ_init();
  g_irqIsrTable[32 * GetCore() + IRQ_TIMER] = [](u32) { HandleTimer(); };
  g_irqIsrTable[32 * GetCore() + IPI_CROSS_CALL] = [](u32) { AnswerCrossCalls(); };
  // The one for rescheduling has no handler: the end of every interrupt looks for more important
  // threads.
  Gicd* const gicd = getGicdRegs();
  for (u32 i = 0; i < 32 / 4; ++i)
    gicd->pri[i] = PRIORITY * 0x10101010u;
  gicd->enable_set[0] = BIT(IRQ_TIMER) | 0xFFFF;
  // IRQ_init only turns this on again on core 0.
  gicd->ctrl = 1;
}

void SetInterruptHandler(u32 id, u32 core, void (*handler)(u32))
{
  IRQ_registerIsr(static_cast<Interrupt>(id), PRIORITY, BIT(core), handler);
}

static volatile u32 s_last_interrupts[4];

u32 GetLastInterrupt(u32 core)
{
  return s_last_interrupts[core & 3];
}

extern "C" void HandleInterrupt()
{
  Gicc* const gicc = getGiccRegs();
  while (true)
  {
    const u32 acknowledged = gicc->intack;
    const u32 id = acknowledged & 0x3FF;
    if (id == NO_INTERRUPT)
      break;
    s_last_interrupts[GetCore()] = id;
    const IrqIsr handler = g_irqIsrTable[id < 32 ? 32 * GetCore() + id : 96 + id];
    if (handler)
      handler(id);
    SyncBarrier();
    gicc->eoi = acknowledged;
  }
  if (NeedsReschedule())
    RescheduleFromInterrupt();
}
}  // namespace Firm
