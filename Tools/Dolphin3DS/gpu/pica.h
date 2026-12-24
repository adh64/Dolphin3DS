// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A model of the 3DS GPU for checking the renderer's command lists on a PC: registers, vertex
// loading, the vertex shader, triangles and pixels. Only what the renderer uses.
#pragma once
#include <array>
#include <cstdint>
#include <vector>

namespace pica
{
using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;

struct Vertex
{
  float pos[4];
  float color[4];
  float tex[3][2];
};
struct Triangle
{
  Vertex v[3];
  u32 state;  // index into g_states
  u32 draw;
};
// The registers that say what happens to pixels.
using PixelState = std::array<u32, 0x120>;

extern bool g_exact;     // shader arithmetic in single precision instead of the GPU's 24 bits
extern bool g_record;    // collect triangles
extern bool g_draw;      // draw pixels
extern bool g_run_late;  // run command lists when they are waited for, not when they are sent
extern std::vector<Triangle> g_triangles;
extern std::vector<PixelState> g_states;
extern u32 g_draws, g_lists, g_command_words, g_errors;
// Draws whose vertices have a seventh attribute, the indices of their matrices.
extern u32 g_bending_draws;
extern u32 g_list_id;  // like g_lists, but never set back
// Changes the state that is recorded for a draw.
extern void (*g_filter_state)(PixelState& state);
extern std::vector<u32> g_screen;  // 240x400, as the display transfer got it

// The GPU gets stuck at this draw of a command list (the first one is 1; 0: never), until it's
// reset.
extern u32 g_hang_at_draw;
extern bool g_broken;          // a reset doesn't help
extern bool g_lose_interrupt;  // the end of the next list doesn't get noticed
extern u32 g_resets, g_restarts;
extern bool g_has_supervisor, g_is_active;

void Init();
void ResetStats();
// Leaves only `room` bytes of linear memory for what gets allocated from now on (0: all there is).
void LimitLinearMemory(u32 room);
u32* Vram(u32 offset);
// Reports an error if the CPU hasn't flushed what is there.
void ReadByGpu(const void* data, u32 size);
}  // namespace pica
