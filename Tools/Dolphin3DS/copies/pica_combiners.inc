// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

struct V4
{
  float c[4];
};

struct Inputs
{
  V4 tex[3];
  V4 prim;
};

static float clamp01(float x)
{
  return std::clamp(x, 0.0f, 1.0f);
}

// ---- 3DS model (Citra's combiner semantics) ----
static void PicaRun(const PicaTevConfig& p, const Inputs& in, float out[4])
{
  float prev[4] = {0, 0, 0, 0};
  float buf[4] = {0, 0, 0, 0};
  float next_buf[4] = {0, 0, 0, 0};  // buffer colour register = 0
  for (int s = 0; s < p.num_stages; ++s)
  {
    const PicaTevStage& st = p.stages[s];
    float k[4] = {float(st.color & 0xFF) / 255, float((st.color >> 8) & 0xFF) / 255,
                  float((st.color >> 16) & 0xFF) / 255, float(st.color >> 24) / 255};
    auto source = [&](int src, float v[4]) {
      const float* p4;
      switch (src)
      {
      case 0x00:
        p4 = in.prim.c;
        break;
      case 0x03:
        p4 = in.tex[0].c;
        break;
      case 0x04:
        p4 = in.tex[1].c;
        break;
      case 0x05:
        p4 = in.tex[2].c;
        break;
      case 0x0D:
        p4 = buf;
        break;
      case 0x0E:
        p4 = k;
        break;
      default:
        p4 = prev;
        break;
      }
      std::copy(p4, p4 + 4, v);
    };
    float rgb_in[3][3], a_in[3];
    for (int i = 0; i < 3; ++i)
    {
      float v[4];
      source(st.src_rgb[i], v);
      const int op = st.op_rgb[i];
      const int sel = op >> 1;  // 0 color, 1 alpha, 2 r, 4 g, 6 b
      float x[3];
      for (int c = 0; c < 3; ++c)
      {
        switch (op & ~1)
        {
        case 0:
          x[c] = v[c];
          break;
        case 2:
          x[c] = v[3];
          break;
        case 4:
          x[c] = v[0];
          break;
        case 8:
          x[c] = v[1];
          break;
        case 12:
          x[c] = v[2];
          break;
        default:
          x[c] = 0;
          std::printf("bad rgb op %d\n", op);
          break;
        }
        if (op & 1)
          x[c] = 1 - x[c];
        rgb_in[i][c] = x[c];
      }
      (void)sel;
      source(st.src_alpha[i], v);
      const int aop = st.op_alpha[i];
      float y;
      switch (aop & ~1)
      {
      case 0:
        y = v[3];
        break;
      case 2:
        y = v[0];
        break;
      case 4:
        y = v[1];
        break;
      case 6:
        y = v[2];
        break;
      default:
        y = 0;
        break;
      }
      if (aop & 1)
        y = 1 - y;
      a_in[i] = y;
    }
    auto combine = [](int f, float a, float b, float c) -> float {
      switch (f)
      {
      case 0:
        return a;
      case 1:
        return a * b;
      case 2:
        return a + b;
      case 3:
        return a + b - 0.5f;
      case 4:
        return a * c + b * (1 - c);
      case 5:
        return a - b;
      case 8:
        return a * b + c;
      default:
        std::printf("bad func %d\n", f);
        return 0;
      }
    };
    static const float sc[3] = {1, 2, 4};
    float res[4];
    for (int c = 0; c < 3; ++c)
      res[c] = clamp01(combine(st.func_rgb, rgb_in[0][c], rgb_in[1][c], rgb_in[2][c]) *
                       sc[st.scale_rgb]);
    res[3] = clamp01(combine(st.func_alpha, a_in[0], a_in[1], a_in[2]) * sc[st.scale_alpha]);
    std::copy(res, res + 4, prev);
    std::copy(next_buf, next_buf + 4, buf);
    if (s < 4 && (p.buffer_update_rgb & (1 << s)))
      std::copy(res, res + 3, next_buf);
    if (s < 4 && (p.buffer_update_alpha & (1 << s)))
      next_buf[3] = res[3];
  }
  std::copy(prev, prev + 4, out);
}
