// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Compiled four times: the old and the new code, for the GameCube and the Wii.
#include "voice.h"
#include "Core/HW/DSPHLE/UCodes/AXVoice.h"
using namespace DSP::HLE;
static DSP::DSPManager s_dsp;
static HLEAccelerator s_accelerator(s_dsp);
#ifdef AX_GC
void FUNCTION(void* pb_data, s32 (*mix)[160], u32 control, const s16* coeffs, bool whole_frame)
{
  AXPB& pb = *static_cast<AXPB*>(pb_data);
  AXBuffers buffers;
  for (int i = 0; i < 9; ++i)
    buffers.ptrs[i] = mix[i];
#ifdef NEW_CODE
  if (whole_frame && IsFarFromEnd(pb, 160))
  {
    g_whole_frames++;
    ProcessVoice(&s_accelerator, pb, buffers, 160, (AXMixControl)control, coeffs, false);
    return;
  }
#endif
  for (int ms = 0; ms < 5; ++ms)
  {
    ProcessVoice(&s_accelerator, pb, buffers, 32, (AXMixControl)control, coeffs, false);
    for (auto& ptr : buffers.ptrs)
      ptr += 32;
  }
}
#else
void FUNCTION(void* pb_data, s32 (*mix)[160], u32 control, const s16* coeffs, bool new_filter)
{
  AXPBWii& pb = *static_cast<AXPBWii*>(pb_data);
  AXBuffers buffers;
  for (int i = 0; i < 12; ++i)
    buffers.regular_ptrs[i] = mix[i];
  for (int i = 0; i < 8; ++i)
    buffers.wiimote_ptrs[i] = mix[12 + i];
  ProcessVoice(&s_accelerator, pb, buffers, 96, (AXMixControl)control, coeffs, new_filter);
}
#endif
