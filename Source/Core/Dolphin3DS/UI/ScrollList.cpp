// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/UI/ScrollList.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace Dolphin3DS::UI
{
void ScrollList::SetSize(size_t num_rows)
{
  m_num_rows = num_rows;
  Select(std::min(m_selected, num_rows == 0 ? 0 : num_rows - 1));
  m_scroll = m_scroll_target;
}

void ScrollList::Select(size_t row)
{
  m_selected = row;
  ScrollToSelected();
}

int ScrollList::GetMaxScroll() const
{
  return std::max(static_cast<int>(m_num_rows) * m_row_height - m_area.height, 0);
}

void ScrollList::ScrollToSelected()
{
  // Not to the very edge if there are more rows, so that they can be seen coming.
  const float margin = m_row_height / 2.0f;
  const float top = static_cast<float>(m_selected) * m_row_height;
  m_scroll_target = std::min(m_scroll_target, top - margin);
  m_scroll_target = std::max(m_scroll_target, top + m_row_height + margin - m_area.height);
  m_scroll_target = std::clamp<float>(m_scroll_target, 0, GetMaxScroll());
  m_speed = 0;
}

ScrollList::Event ScrollList::Update(const Input& input)
{
  if (m_num_rows == 0)
    return Event::None;
  if (input.touch || m_touch)
    return UpdateTouch(input);
  if (input.choose)
    return Event::Chosen;

  const size_t last = m_num_rows - 1;
  const size_t rows_per_page = std::max(m_area.height / m_row_height, 1);
  size_t selected = m_selected;
  // Holding a button stops at the end of the list, pressing it again goes on at the other end.
  if (input.down)
    selected = selected != last ? selected + 1 : input.is_held ? last : 0;
  if (input.up)
    selected = selected != 0 ? selected - 1 : input.is_held ? 0 : last;
  if (input.page_down)
    selected = std::min(selected + rows_per_page, last);
  if (input.page_up)
    selected -= std::min(selected, rows_per_page);

  Event event = Event::None;
  if (selected != m_selected)
  {
    Select(selected);
    event = Event::Changed;
  }

  if (m_speed != 0)
  {
    m_scroll = std::clamp<float>(m_scroll + m_speed, 0, GetMaxScroll());
    m_scroll_target = m_scroll;
    m_speed *= 0.95f;
    if (std::abs(m_speed) < 0.3f)
      m_speed = 0;
    event = Event::Changed;
  }
  else if (m_scroll != m_scroll_target)
  {
    m_scroll += (m_scroll_target - m_scroll) * 0.35f;
    if (std::abs(m_scroll_target - m_scroll) < 0.5f)
      m_scroll = m_scroll_target;
    event = Event::Changed;
  }
  return event;
}

ScrollList::Event ScrollList::UpdateTouch(const Input& input)
{
  // Fingers and pens don't hold still while they tap.
  constexpr int TAP_DISTANCE = 6;

  if (input.touch && !m_touch)
  {
    if (!m_area.Contains(input.touch->x, input.touch->y))
      return Event::None;
    m_touch = {.start = *input.touch, .last = *input.touch, .is_moving = false};
    m_speed = 0;
    m_scroll_target = m_scroll;
    return Event::None;
  }

  if (input.touch)
  {
    const int distance = m_touch->last.y - input.touch->y;
    if (std::abs(m_touch->start.y - input.touch->y) > TAP_DISTANCE)
      m_touch->is_moving = true;
    if (!m_touch->is_moving)
      return Event::None;
    m_touch->last = *input.touch;
    m_scroll = std::clamp<float>(m_scroll + distance, 0, GetMaxScroll());
    m_scroll_target = m_scroll;
    m_speed = m_speed * 0.5f + distance * 0.5f;
    return Event::Changed;
  }

  const Touch touch = *m_touch;
  m_touch.reset();
  if (touch.is_moving)
    return Event::Changed;
  for (size_t row = GetFirstVisible(); row < GetVisibleEnd(); ++row)
  {
    if (!GetRow(row).Contains(touch.start.x, touch.start.y))
      continue;
    if (row == m_selected)
      return Event::Chosen;
    Select(row);
    return Event::Changed;
  }
  return Event::None;
}

size_t ScrollList::GetFirstVisible() const
{
  return static_cast<size_t>(m_scroll) / m_row_height;
}

size_t ScrollList::GetVisibleEnd() const
{
  const size_t end = (static_cast<size_t>(m_scroll) + m_area.height - 1) / m_row_height + 1;
  return std::min(end, m_num_rows);
}

Rect ScrollList::GetRow(size_t row) const
{
  const int scroll = static_cast<int>(std::lround(m_scroll));
  return {m_area.x, m_area.y + static_cast<int>(row) * m_row_height - scroll, m_area.width,
          m_row_height};
}

std::optional<ScrollList::Handle> ScrollList::GetHandle() const
{
  if (GetMaxScroll() == 0)
    return std::nullopt;
  const float length = static_cast<float>(m_num_rows) * m_row_height;
  return Handle{m_scroll / length, m_area.height / length};
}
}  // namespace Dolphin3DS::UI
