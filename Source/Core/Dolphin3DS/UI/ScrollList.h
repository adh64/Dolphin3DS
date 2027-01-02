// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <optional>

#include "Dolphin3DS/UI/Canvas.h"

namespace Dolphin3DS::UI
{
// The buttons and the touch screen during one frame.
struct Input
{
  bool up = false;  // pressed, or held for a while
  bool down = false;
  bool is_held = false;
  bool page_up = false;
  bool page_down = false;
  bool choose = false;
  // For what a row can be changed to. A list does nothing with these.
  bool left = false;
  bool right = false;

  struct Point
  {
    int x;
    int y;
  };
  std::optional<Point> touch;
};

// A list of rows that can be longer than the screen. The buttons go from row to row, and from the
// last one to the first. A finger can move the list or tap a row: once to select it, and once more
// to choose it.
class ScrollList
{
public:
  enum class Event
  {
    None,
    Changed,  // has to be drawn again
    Chosen,   // the selected row
  };

  ScrollList(const Rect& area, int row_height) : m_area(area), m_row_height(row_height) {}

  void SetSize(size_t num_rows);
  void Select(size_t row);

  // Once per frame.
  Event Update(const Input& input);

  const Rect& GetArea() const { return m_area; }
  size_t GetSelected() const { return m_selected; }
  // The rows of which at least a part can be seen: from the first up to the second.
  size_t GetFirstVisible() const;
  size_t GetVisibleEnd() const;
  Rect GetRow(size_t row) const;
  // Where the handle of a scroll bar is, from 0 to 1, and how long it is. None if all rows fit.
  struct Handle
  {
    float position;
    float length;
  };
  std::optional<Handle> GetHandle() const;

private:
  int GetMaxScroll() const;
  void ScrollToSelected();
  Event UpdateTouch(const Input& input);

  Rect m_area;
  int m_row_height;
  size_t m_num_rows = 0;
  size_t m_selected = 0;

  float m_scroll = 0;         // in pixels
  float m_scroll_target = 0;  // The list gets there within some frames.
  float m_speed = 0;          // after a finger has let it go, in pixels per frame

  struct Touch
  {
    Input::Point start;
    Input::Point last;
    bool is_moving;  // the list, instead of tapping a row
  };
  std::optional<Touch> m_touch;
};
}  // namespace Dolphin3DS::UI
