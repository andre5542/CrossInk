#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <vector>

#include "WordRef.h"

namespace ClipSelectionPaging {

constexpr int TOUCH_DRAG_MOVEMENT_PX = 4;
constexpr uint32_t TOUCH_PAGE_ADVANCE_HOLD_MS = 1000;
constexpr int TOUCH_PAGE_END_DWELL_SLOP_PX = 8;

inline bool hasDraggedFrom(const int startX, const int startY, const int x, const int y) {
  const int deltaX = x - startX;
  const int deltaY = y - startY;
  return deltaX >= TOUCH_DRAG_MOVEMENT_PX || deltaX <= -TOUCH_DRAG_MOVEMENT_PX || deltaY >= TOUCH_DRAG_MOVEMENT_PX ||
         deltaY <= -TOUCH_DRAG_MOVEMENT_PX;
}

inline bool hasHeldPageEndLongEnough(const uint32_t now, const uint32_t heldSince) {
  return static_cast<uint32_t>(now - heldSince) >= TOUCH_PAGE_ADVANCE_HOLD_MS;
}

inline bool isWithinPageEndDwellSlop(const WordRef& word, const int x, const int y) {
  return x >= word.x - TOUCH_PAGE_END_DWELL_SLOP_PX && x < word.x + word.w + TOUCH_PAGE_END_DWELL_SLOP_PX &&
         y >= word.y - TOUCH_PAGE_END_DWELL_SLOP_PX && y < word.y + word.h + TOUCH_PAGE_END_DWELL_SLOP_PX;
}

// Returns the first selectable word on the next loaded page only when the
// cursor is already on the final word of its current page.
inline int nextPageStartIndex(const std::vector<WordRef>& words, const uint16_t* readingOrder,
                              const size_t readingOrderSize, const int cursorIdx) {
  if (!readingOrder || cursorIdx < 0 || cursorIdx >= static_cast<int>(readingOrderSize)) return -1;

  const uint16_t currentWordIndex = readingOrder[cursorIdx];
  if (currentWordIndex >= words.size()) return -1;

  const int currentPage = words[currentWordIndex].pageIdx;
  for (size_t orderIdx = static_cast<size_t>(cursorIdx) + 1; orderIdx < readingOrderSize; ++orderIdx) {
    const uint16_t wordIndex = readingOrder[orderIdx];
    if (wordIndex >= words.size()) return -1;

    const int pageIdx = words[wordIndex].pageIdx;
    if (pageIdx == currentPage) return -1;
    return pageIdx > currentPage ? static_cast<int>(orderIdx) : -1;
  }
  return -1;
}

// A moved touch contact may advance as soon as it reaches the final word; do
// not require a second held sample at that word before changing pages.
inline int nextPageStartIndexForTouchDrag(const bool hasDragged, const int startMarkIdx,
                                          const std::vector<WordRef>& words, const uint16_t* readingOrder,
                                          const size_t readingOrderSize, const int cursorIdx) {
  if (!hasDragged || cursorIdx < startMarkIdx) return -1;
  return nextPageStartIndex(words, readingOrder, readingOrderSize, cursorIdx);
}

// Holding a direction button moves the selection cursor by one of these steps.
enum class HoldStep : uint8_t { Word = 0, Line = 1, Paragraph = 2, Page = 3 };

inline HoldStep holdStepFromSetting(const uint8_t value) {
  return value <= static_cast<uint8_t>(HoldStep::Page) ? static_cast<HoldStep>(value) : HoldStep::Line;
}

inline bool sameLine(const WordRef& a, const WordRef& b) { return a.pageIdx == b.pageIdx && a.y == b.y; }

// The right edge of the text column: where justified lines end. 0 when no
// left-to-right justified text is loaded.
inline int justifiedColumnRight(const std::vector<WordRef>& words) {
  return std::accumulate(words.begin(), words.end(), 0, [](const int right, const WordRef& word) {
    return word.lineJustified && !word.lineIsRtl ? std::max(right, word.x + word.w) : right;
  });
}

// True when lastWord ends the last line of a justified paragraph. Justified
// lines run to the column's right edge, except a paragraph's last line, which
// stops short. Used where a page break hides the paragraph spacing.
inline bool endsJustifiedParagraph(const WordRef& lastWord, const int columnRight, const int slack) {
  return columnRight > 0 && lastWord.lineJustified && !lastWord.lineIsRtl &&
         lastWord.x + lastWord.w < columnRight - slack;
}

// True when orderIdx is the first word, in reading order, of a unit of the
// given step. Words outside the loaded range never start a unit.
inline bool startsUnit(const std::vector<WordRef>& words, const uint16_t* readingOrder, const size_t readingOrderSize,
                       const int orderIdx, const HoldStep step) {
  if (orderIdx <= 0) return orderIdx == 0;
  if (orderIdx >= static_cast<int>(readingOrderSize)) return false;
  const WordRef& word = words[readingOrder[orderIdx]];
  const WordRef& previous = words[readingOrder[orderIdx - 1]];
  switch (step) {
    case HoldStep::Word:
      return true;
    case HoldStep::Line:
      return !sameLine(word, previous);
    case HoldStep::Page:
      return word.pageIdx != previous.pageIdx;
    case HoldStep::Paragraph: {
      if (sameLine(word, previous)) return false;
      // Indents and em spaces mark the line's first stored word. RTL lines are
      // reversed in reading order, so look at every word on the new line.
      for (size_t i = static_cast<size_t>(orderIdx); i < readingOrderSize; ++i) {
        const WordRef& lineWord = words[readingOrder[i]];
        if (!sameLine(lineWord, word)) break;
        if (lineWord.paragraphStart) return true;
      }
      // Paragraph spacing leaves a gap taller than a line. A page break alone
      // does not start a paragraph.
      return word.pageIdx == previous.pageIdx && word.y > previous.y + previous.h;
    }
  }
  return false;
}

// Where holding Up or Down moves the cursor. Before the start is marked the
// cursor lands on the first word of a unit, so the clipping can start there.
// Once the start is marked it lands on the last word of a unit, so the
// clipping ends cleanly on a paragraph or page. Returns cursorIdx when there
// is nowhere further to go.
inline int holdStepTarget(const std::vector<WordRef>& words, const uint16_t* readingOrder,
                          const size_t readingOrderSize, const int cursorIdx, const HoldStep step, const bool forward,
                          const bool selectingEnd) {
  const int total = static_cast<int>(readingOrderSize);
  if (!readingOrder || cursorIdx < 0 || cursorIdx >= total) return cursorIdx;
  auto starts = [&](const int idx) { return startsUnit(words, readingOrder, readingOrderSize, idx, step); };
  auto nextStartAfter = [&](const int idx) {
    for (int i = idx + 1; i < total; ++i) {
      if (starts(i)) return i;
    }
    return total;
  };
  auto unitStart = [&](const int idx) {
    int i = idx;
    while (i > 0 && !starts(i)) --i;
    return i;
  };

  if (forward) {
    if (!selectingEnd) {
      const int next = nextStartAfter(cursorIdx);
      if (next < total) return next;
      // The next paragraph or page is past the loaded text: keep moving a
      // line at a time to the last loaded line rather than stopping dead.
      for (int i = cursorIdx + 1; i < total; ++i) {
        if (startsUnit(words, readingOrder, readingOrderSize, i, HoldStep::Line)) return i;
      }
      return cursorIdx;
    }
    int end = nextStartAfter(cursorIdx) - 1;
    if (end == cursorIdx && end + 1 < total) end = nextStartAfter(end + 1) - 1;
    return end;
  }

  const int start = unitStart(cursorIdx);
  if (selectingEnd) return start > 0 ? start - 1 : cursorIdx;
  if (start < cursorIdx) return start;
  return cursorIdx > 0 ? unitStart(cursorIdx - 1) : cursorIdx;
}

}  // namespace ClipSelectionPaging
