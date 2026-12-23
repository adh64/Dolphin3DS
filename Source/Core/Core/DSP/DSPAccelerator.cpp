// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/DSP/DSPAccelerator.h"

#include <algorithm>
#include <array>

#include "Common/ChunkFile.h"
#include "Common/CommonTypes.h"
#include "Common/HalfWordMath.h"
#include "Common/Logging/Log.h"
#include "Common/Swap.h"

namespace DSP
{
using Common::ClampS16;
using Common::HalfWordPair;

u16 Accelerator::GetCurrentSample()
{
  u16 val = 0;
  // The lower two bits of the sample format indicate the access size
  switch (m_sample_format.size)
  {
  case FormatSize::Size4Bit:
    val = ReadMemory(m_current_address >> 1);
    if (m_current_address & 1)
      val &= 0xf;
    else
      val >>= 4;
    break;
  case FormatSize::Size8Bit:
    val = ReadMemory(m_current_address);
    break;
  case FormatSize::Size16Bit:
    val = (ReadMemory(m_current_address * 2) << 8) | ReadMemory(m_current_address * 2 + 1);
    break;
  default:  // produces garbage, but affects the current address
    ERROR_LOG_FMT(DSPLLE, "GetCurrentSample() - bad format {:#x}", m_sample_format.hex);
    break;
  }
  return val;
}

u16 Accelerator::ReadRaw()
{
  u16 val = GetCurrentSample();
  if (m_sample_format.size != FormatSize::SizeInvalid)
  {
    m_current_address++;
  }
  else
  {
    m_current_address = (m_current_address & ~3) | ((m_current_address + 1) & 3);
  }

  // There are edge cases that are currently not handled here in u4 and u8 mode
  // In u8 mode, if ea & 1 == 0 and ca == ea + 1, the accelerator can be read twice. Upon the second
  // read, the data returned appears to be the other half of the u16 from the first read, and the
  // DSP resets the current address and throws exception 3

  // During these reads, ca is not incremented normally.

  // Instead, incrementing ca works like this: ca = (ca & ~ 3) | ((ca + 1) & 3)
  // u4 mode extends this further.

  // When ea & 3 == 0, and ca in [ea + 1, ea + 3], the accelerator can be read (4 - (ca - ea - 1))
  // times. On the last read, the data returned appears to be the remaining nibble of the u16 from
  // the first read, and the DSP resets the current address and throws exception 3

  // When ea & 3 == 1, and ca in [ea + 1, ea + 2], the accelerator can be read (4 - (ca - ea - 1))
  // times. On the last read, the data returned appears to be the remaining nibble of the u16 from
  // the first read, and the DSP resets the current address and throws exception 3

  // When ea & 3 == 2, and ca == ea + 1, the accelerator can be read 4 times. On the last read, the
  // data returned appears to be the remaining nibble of the u16 from the first read, and the DSP
  // resets the current address and throws exception 3

  // There are extra extra edge cases if ca, ea, and potentially other registers are adjusted during
  // this pre-reset phase

  // The cleanest way to emulate the normal non-edge behavior is to only reset things if we just
  // read the end address. If the current address is larger than the end address (and not in the
  // edge range), it ignores the end address
  if (m_current_address - 1 == m_end_address)
  {
    // Set address back to start address (confirmed on hardware)
    m_current_address = m_start_address;
    OnRawReadEndException();
  }

  SetCurrentAddress(m_current_address);
  return val;
}

void Accelerator::WriteRaw(u16 value)
{
  // Zelda ucode writes a bunch of zeros to ARAM through d3 during
  // initialization.  Don't know if it ever does it later, too.
  // Pikmin 2 Wii writes non-stop to 0x10008000-0x1000801f (non-zero values too)
  // Zelda TP Wii writes non-stop to 0x10000000-0x1000001f (non-zero values too)

  // Writes only seem to be accepted when the upper most bit of the address is set
  if (m_current_address & 0x80000000)
  {
    // The format doesn't matter for raw writes; all writes are u16 and the address is treated as if
    // we are in a 16-bit format
    WriteMemory(m_current_address * 2, value >> 8);
    WriteMemory(m_current_address * 2 + 1, value & 0xFF);
    m_current_address++;
    OnRawWriteEndException();
  }
  else
  {
    ERROR_LOG_FMT(DSPLLE, "WriteRaw() - tried to write to address {:#x} without high bit set",
                  m_current_address);
  }
}

u16 Accelerator::ReadSample(const s16* coefs)
{
  if (m_reads_stopped)
    return 0x0000;

  if (m_sample_format.unk != 0)
  {
    WARN_LOG_FMT(DSPLLE, "ReadSample() format {:#x} has unknown upper bits set",
                 m_sample_format.hex);
  }

  u16 val = 0;
  u8 step_size = 0;
  s16 raw_sample;
  if (m_sample_format.decode == FormatDecode::MMIOPCMNoInc ||
      m_sample_format.decode == FormatDecode::MMIOPCMInc)
  {
    // The addresses can be complete nonsense in either of these modes
    raw_sample = m_input;
  }
  else
  {
    raw_sample = GetCurrentSample();
  }

  int coef_idx = (m_pred_scale >> 4) & 0x7;

  s32 coef1 = coefs[coef_idx * 2 + 0];
  s32 coef2 = coefs[coef_idx * 2 + 1];

  switch (m_sample_format.decode)
  {
  case FormatDecode::ADPCM:  // ADPCM audio
  {
    // ADPCM really only supports 4-bit decoding, but for larger values on hardware, it just ignores
    // the upper 12 bits
    raw_sample &= 0xF;
    int scale = 1 << (m_pred_scale & 0xF);

    if (raw_sample >= 8)
      raw_sample -= 16;

    s32 val32 = (scale * raw_sample) + ((0x400 + coef1 * m_yn1 + coef2 * m_yn2) >> 11);
    val = MathUtil::SaturatingCast<s16>(val32);
    step_size = 2;

    m_yn2 = m_yn1;
    m_yn1 = val;
    m_current_address += 1;

    // These two cases are handled in a special way, separate from normal overflow handling:
    // the ACCOV exception does not fire at all, the predscale register is not updated,
    // and if the end address is 16-byte aligned, the DSP loops to start_address + 1
    // instead of start_address.
    // TODO: This probably needs to be adjusted when using 8 or 16-bit accesses.
    if ((m_end_address & 0xf) == 0x0 && m_current_address == m_end_address)
    {
      m_current_address = m_start_address + 1;
    }
    else if ((m_end_address & 0xf) == 0x1 && m_current_address == m_end_address - 1)
    {
      m_current_address = m_start_address;
    }
    // If any of these special cases were hit, the DSP does not update the predscale register.
    else if ((m_current_address & 15) == 0)
    {
      m_pred_scale = ReadMemory((m_current_address & ~15) >> 1);
      m_current_address += 2;
      step_size += 2;
    }
    break;
  }
  case FormatDecode::MMIOPCMNoInc:
  case FormatDecode::PCM:  // 16-bit PCM audio
  case FormatDecode::MMIOPCMInc:
  {
    // Gain seems to only apply for PCM decoding
    u8 gain_shift = 0;
    switch (m_sample_format.gain_scale)
    {
    case FormatGainScale::GainScale2048:
      gain_shift = 11;  // x / 2048 = x >> 11
      break;
    case FormatGainScale::GainScale1:
      gain_shift = 0;  // x / 1 = x >> 0
      break;
    case FormatGainScale::GainScale65536:
      gain_shift = 16;  // x / 65536 = x >> 16
      break;
    default:
      ERROR_LOG_FMT(DSPLLE, "ReadSample() invalid gain mode in format {:#x}", m_sample_format.hex);
      break;
    }
    s32 val32 = ((static_cast<s32>(m_gain) * raw_sample) >> gain_shift) +
                (((coef1 * m_yn1) >> gain_shift) + ((coef2 * m_yn2) >> gain_shift));
    val = static_cast<s16>(val32);
    m_yn2 = m_yn1;
    m_yn1 = val;
    step_size = 2;
    if (m_sample_format.decode != FormatDecode::MMIOPCMNoInc)
    {
      m_current_address += 1;
    }
    break;
  }
  }

  // Check for loop.
  // YN1 and YN2 need to be initialized with their "loop" values,
  // which is usually done upon this exception.
  if (m_current_address == (m_end_address + step_size - 1))
  {
    // Set address back to start address.
    m_current_address = m_start_address;
    m_reads_stopped = true;
    OnSampleReadEndException();
  }

  SetCurrentAddress(m_current_address);
  return val;
}

void Accelerator::ReadSamples(const s16* coefs, s16* samples, u32 count)
{
  while (count != 0)
  {
    const u32 read = ReadPlainSamples(coefs, samples, count);
    samples += read;
    count -= read;
    if (count == 0)
      break;

    *samples = ReadSample(coefs);
    ++samples;
    --count;
  }
}

// Reads samples for as long as nothing happens that needs ReadSample(), and returns how many those
// were.
u32 Accelerator::ReadPlainSamples(const s16* coefs, s16* samples, u32 count)
{
  if (m_reads_stopped)
  {
    std::fill_n(samples, count, s16{0});
    return count;
  }
  if (m_sample_format.unk != 0)
    return 0;
  if (m_sample_format.decode == FormatDecode::ADPCM && m_sample_format.size == FormatSize::Size4Bit)
    return ReadPlainADPCM(coefs, samples, count);
  if (m_sample_format.decode == FormatDecode::PCM &&
      (m_sample_format.size == FormatSize::Size8Bit ||
       m_sample_format.size == FormatSize::Size16Bit))
  {
    return ReadPlainPCM(coefs, samples, count);
  }
  return 0;
}

// Larger addresses don't exist, and might wrap around.
constexpr u32 MAX_PLAIN_ADDRESS = 0x3fff0000;

// Whether the current address can go up to <address> without coming across the end address, or
// anything else that ReadSample() does at an address close to that.
static bool IsClearOfEnd(u32 current_address, u32 address, u32 end_address)
{
  return address + 1 < end_address || current_address > end_address + 3;
}

u32 Accelerator::ReadPlainADPCM(const s16* coefs, s16* samples, u32 count)
{
  // A frame is 16 nibbles: 2 for the predictor and scale, then 14 samples.
  constexpr u32 FRAME_NIBBLES = 16;
  constexpr u32 HEADER_NIBBLES = 2;

  if (m_current_address >= MAX_PLAIN_ADDRESS)
    return 0;
  const u32 max_nibbles = (count / (FRAME_NIBBLES - HEADER_NIBBLES) + 2) * FRAME_NIBBLES;
  const u32 first_byte = m_current_address / 2;
  const u8* const memory = GetMemoryRange(first_byte, max_nibbles / 2 + 1);
  if (!memory)
    return 0;

  u32 address = m_current_address;
  HalfWordPair history(m_yn1, m_yn2);
  u32 read = 0;
  while (read != count)
  {
    // Up to the end of the frame, where the next one's header follows.
    const u32 left_in_frame = FRAME_NIBBLES - address % FRAME_NIBBLES;
    const bool whole_frame = left_in_frame <= count - read;
    const u32 run = whole_frame ? left_in_frame : count - read;
    const u32 next_address = address + run + (whole_frame ? HEADER_NIBBLES : 0);
    if (!IsClearOfEnd(address, next_address, m_end_address))
      break;

    const HalfWordPair frame_coefs = HalfWordPair::Load(&coefs[((m_pred_scale >> 4) & 0x7) * 2]);
    // Leaves a nibble at the top of a word multiplied by the scale.
    const u32 shift = 28 - (m_pred_scale & 0xF);
    const auto decode = [&](u32 nibble_at_top) {
      const s32 predicted = history.AddProducts(0x400, frame_coefs) >> 11;
      const s16 sample = ClampS16((static_cast<s32>(nibble_at_top) >> shift) + predicted);
      history = HalfWordPair(sample, history.First());
      *samples++ = sample;
    };

    const u8* next_byte = memory + (address / 2 - first_byte);
    u32 left = run;
    if (address % 2 != 0)
    {
      decode(static_cast<u32>(*next_byte++) << 28);
      --left;
    }
    for (; left >= 2; left -= 2)
    {
      const u32 byte = *next_byte++;
      decode((byte >> 4) << 28);
      decode(byte << 28);
    }
    if (left != 0)
      decode((static_cast<u32>(*next_byte) >> 4) << 28);

    read += run;
    address = next_address;
    if (whole_frame)
      m_pred_scale = memory[(address - HEADER_NIBBLES) / 2 - first_byte];
  }
  m_yn1 = history.First();
  m_yn2 = history.Second();
  m_current_address = address;
  return read;
}

u32 Accelerator::ReadPlainPCM(const s16* coefs, s16* samples, u32 count)
{
  // Samples are just multiplied by the gain, unless the game has set up a filter with the previous
  // samples here too.
  const u32 coef_idx = (m_pred_scale >> 4) & 0x7;
  if (coefs[coef_idx * 2 + 0] != 0 || coefs[coef_idx * 2 + 1] != 0)
    return 0;
  if (m_sample_format.gain_scale == FormatGainScale::GainScaleInvalid)
    return 0;
  if (m_current_address >= MAX_PLAIN_ADDRESS)
    return 0;
  if (m_current_address + 2 < m_end_address)
    count = std::min(count, m_end_address - 2 - m_current_address);
  else if (!IsClearOfEnd(m_current_address, m_current_address + count, m_end_address))
    return 0;

  const bool is_16_bit = m_sample_format.size == FormatSize::Size16Bit;
  const u32 sample_size = is_16_bit ? sizeof(u16) : sizeof(u8);
  const u8* const memory = GetMemoryRange(m_current_address * sample_size, count * sample_size);
  if (!memory)
    return 0;

  if (is_16_bit)
  {
    for (u32 i = 0; i < count; ++i)
      samples[i] = Common::swap16(memory + i * sizeof(u16));
  }
  else
  {
    std::copy_n(memory, count, samples);
  }

  static constexpr std::array<u32, 3> GAIN_SHIFTS = {11, 0, 16};
  const u32 gain_shift = GAIN_SHIFTS[static_cast<size_t>(m_sample_format.gain_scale.Value())];
  if (m_gain != 1 << gain_shift)
  {
    for (u32 i = 0; i < count; ++i)
      samples[i] = static_cast<s16>((static_cast<s32>(m_gain) * samples[i]) >> gain_shift);
  }

  m_yn2 = count == 1 ? m_yn1 : samples[count - 2];
  m_yn1 = samples[count - 1];
  m_current_address += count;
  return count;
}

void Accelerator::DoState(PointerWrap& p)
{
  p.Do(m_start_address);
  p.Do(m_end_address);
  p.Do(m_current_address);
  p.Do(m_sample_format);
  p.Do(m_yn1);
  p.Do(m_yn2);
  p.Do(m_pred_scale);
  p.Do(m_reads_stopped);
}

constexpr u32 START_END_ADDRESS_MASK = 0x3fffffff;
constexpr u32 CURRENT_ADDRESS_MASK = 0xbfffffff;

void Accelerator::SetStartAddress(u32 address)
{
  m_start_address = address & START_END_ADDRESS_MASK;
}

void Accelerator::SetEndAddress(u32 address)
{
  m_end_address = address & START_END_ADDRESS_MASK;
}

void Accelerator::SetCurrentAddress(u32 address)
{
  m_current_address = address & CURRENT_ADDRESS_MASK;
}

void Accelerator::SetSampleFormat(u16 format)
{
  m_sample_format.hex = format;
}

void Accelerator::SetGain(s16 gain)
{
  m_gain = gain;
}

void Accelerator::SetYn1(s16 yn1)
{
  m_yn1 = yn1;
}

void Accelerator::SetYn2(s16 yn2)
{
  m_yn2 = yn2;
  m_reads_stopped = false;
}

void Accelerator::SetPredScale(u16 pred_scale)
{
  m_pred_scale = pred_scale & 0x7f;
}

void Accelerator::SetInput(u16 input)
{
  m_input = input;
}

}  // namespace DSP
