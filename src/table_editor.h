#pragma once

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "proofread_engine.h"
#include "xlsx.h"

namespace tr {
namespace table_edit {

struct TableSnapshot {
  std::vector<std::vector<std::string>> grid;
  std::vector<std::vector<CellSpan>> spans;
  std::vector<std::vector<CellAlign>> aligns;
  std::vector<std::vector<proofread::CellProofreadMeta>> meta;  // REV-02: full proofread & provenance state
  std::vector<float> rawColPx;
  std::vector<float> rawRowPx;
  int selRow = -1;
  int selCol = -1;
  int selEndRow = -1;
  int selEndCol = -1;
};

inline CellAlign alignAt(const std::vector<std::vector<CellAlign>>& aligns, int r, int c) {
  if (r >= 0 && r < (int)aligns.size() && c >= 0 && c < (int)aligns[(size_t)r].size()) {
    return aligns[(size_t)r][(size_t)c];
  }
  return CellAlign::Default;
}

inline void compactAligns(std::vector<std::vector<CellAlign>>& aligns) {
  for (const auto& row : aligns) {
    for (CellAlign a : row) {
      if (a != CellAlign::Default) return;
    }
  }
  aligns.clear();
}

inline void ensureAlignsAllocated(const std::vector<std::vector<std::string>>& grid,
                                  std::vector<std::vector<CellAlign>>& aligns) {
  const int rows = (int)grid.size();
  int cols = 0;
  for (const auto& row : grid) cols = std::max(cols, (int)row.size());
  aligns.resize((size_t)rows);
  for (auto& arow : aligns) {
    if ((int)arow.size() < cols) arow.resize((size_t)cols, CellAlign::Default);
  }
}

inline bool setAlignRange(const std::vector<std::vector<std::string>>& grid,
                          const std::vector<std::vector<CellSpan>>& spans,
                          std::vector<std::vector<CellAlign>>& aligns,
                          int r1, int c1, int r2, int c2, CellAlign align) {
  if (grid.empty()) return false;
  int rows = (int)grid.size();
  int cols = 0;
  for (const auto& row : grid) cols = std::max(cols, (int)row.size());
  if (cols <= 0) return false;
  if (r1 > r2) std::swap(r1, r2);
  if (c1 > c2) std::swap(c1, c2);
  r1 = std::clamp(r1, 0, rows - 1);
  r2 = std::clamp(r2, 0, rows - 1);
  c1 = std::clamp(c1, 0, cols - 1);
  c2 = std::clamp(c2, 0, cols - 1);
  ensureAlignsAllocated(grid, aligns);
  bool changed = false;
  for (int r = r1; r <= r2; ++r) {
    for (int c = c1; c <= c2; ++c) {
      int ar = r, ac = c;
      if (r < (int)spans.size() && c < (int)spans[(size_t)r].size() &&
          spans[(size_t)r][(size_t)c].anchorRow >= 0) {
        ar = spans[(size_t)r][(size_t)c].anchorRow;
        ac = spans[(size_t)r][(size_t)c].anchorCol;
      }
      if (ar >= 0 && ar < rows && ac >= 0 && ac < cols && aligns[(size_t)ar][(size_t)ac] != align) {
        aligns[(size_t)ar][(size_t)ac] = align;
        changed = true;
      }
    }
  }
  compactAligns(aligns);
  return changed;
}

inline void syncAlignsInsertRows(std::vector<std::vector<CellAlign>>& aligns, int rows, int cols,
                                 int atRow, int count) {
  if (aligns.empty() || count <= 0) return;
  aligns.resize((size_t)rows);
  for (auto& row : aligns) row.resize((size_t)cols, CellAlign::Default);
  atRow = std::clamp(atRow, 0, rows);
  aligns.insert(aligns.begin() + atRow, (size_t)count,
                std::vector<CellAlign>((size_t)cols, CellAlign::Default));
}

inline void syncAlignsDeleteRows(std::vector<std::vector<CellAlign>>& aligns, int r1, int r2) {
  if (aligns.empty()) return;
  if (r1 > r2) std::swap(r1, r2);
  r1 = std::clamp(r1, 0, (int)aligns.size() - 1);
  r2 = std::clamp(r2, 0, (int)aligns.size() - 1);
  aligns.erase(aligns.begin() + r1, aligns.begin() + r2 + 1);
  compactAligns(aligns);
}

inline void syncAlignsInsertCols(std::vector<std::vector<CellAlign>>& aligns, int rows, int cols,
                                 int atCol, int count) {
  if (aligns.empty() || count <= 0) return;
  aligns.resize((size_t)rows);
  atCol = std::clamp(atCol, 0, cols);
  for (auto& row : aligns) {
    row.resize((size_t)cols, CellAlign::Default);
    row.insert(row.begin() + atCol, (size_t)count, CellAlign::Default);
  }
}

inline void syncAlignsDeleteCols(std::vector<std::vector<CellAlign>>& aligns, int c1, int c2) {
  if (aligns.empty()) return;
  if (c1 > c2) std::swap(c1, c2);
  for (auto& row : aligns) {
    if (row.empty()) continue;
    int a = std::clamp(c1, 0, (int)row.size() - 1);
    int b = std::clamp(c2, 0, (int)row.size() - 1);
    row.erase(row.begin() + a, row.begin() + b + 1);
  }
  compactAligns(aligns);
}

inline CellSpan spanAt(const std::vector<std::vector<CellSpan>>& spans, int r, int c) {
  if (r >= 0 && r < (int)spans.size() && c >= 0 && c < (int)spans[(size_t)r].size()) {
    return spans[(size_t)r][(size_t)c];
  }
  return CellSpan{};
}

inline int gridCols(const std::vector<std::vector<std::string>>& grid) {
  size_t m = 0;
  for (const auto& row : grid) m = std::max(m, row.size());
  return (int)m;
}

inline void ensureRectangular(std::vector<std::vector<std::string>>& grid,
                              std::vector<std::vector<CellSpan>>& spans) {
  const int rows = (int)grid.size();
  const int cols = gridCols(grid);
  for (auto& row : grid) {
    if ((int)row.size() < cols) row.resize((size_t)cols);
  }
  if (!spans.empty()) {
    spans.resize((size_t)rows);
    for (auto& srow : spans) {
      if ((int)srow.size() < cols) srow.resize((size_t)cols);
    }
  }
}

inline void ensureSpansAllocated(const std::vector<std::vector<std::string>>& grid,
                                 std::vector<std::vector<CellSpan>>& spans) {
  const int rows = (int)grid.size();
  const int cols = gridCols(grid);
  spans.resize((size_t)rows);
  for (auto& srow : spans) {
    if ((int)srow.size() < cols) srow.resize((size_t)cols);
  }
}

inline void compactSpans(std::vector<std::vector<CellSpan>>& spans) {
  for (const auto& row : spans) {
    for (const auto& s : row) {
      if (s.rowspan > 1 || s.colspan > 1 || s.anchorRow >= 0 || s.anchorCol >= 0) {
        return;
      }
    }
  }
  spans.clear();
}

inline void resolveAnchor(const std::vector<std::vector<CellSpan>>& spans, int& r, int& c) {
  CellSpan s = spanAt(spans, r, c);
  if (s.anchorRow >= 0 && s.anchorCol >= 0) {
    r = s.anchorRow;
    c = s.anchorCol;
  }
}

// Expands [r1..r2] x [c1..c2] so any partially overlapped merged cell is fully covered.
inline void expandSelectionForMerges(const std::vector<std::vector<std::string>>& grid,
                                     const std::vector<std::vector<CellSpan>>& spans,
                                     int& r1, int& c1, int& r2, int& c2) {
  const int rows = (int)grid.size();
  const int cols = gridCols(grid);
  if (rows <= 0 || cols <= 0) return;
  if (r1 > r2) std::swap(r1, r2);
  if (c1 > c2) std::swap(c1, c2);
  r1 = std::clamp(r1, 0, rows - 1);
  r2 = std::clamp(r2, 0, rows - 1);
  c1 = std::clamp(c1, 0, cols - 1);
  c2 = std::clamp(c2, 0, cols - 1);
  if (spans.empty()) return;

  bool changed = true;
  while (changed) {
    changed = false;
    for (int r = r1; r <= r2; ++r) {
      for (int c = c1; c <= c2; ++c) {
        CellSpan sp = spanAt(spans, r, c);
        int ar = (sp.anchorRow >= 0) ? sp.anchorRow : r;
        int ac = (sp.anchorCol >= 0) ? sp.anchorCol : c;
        CellSpan asp = spanAt(spans, ar, ac);
        int er = std::min(rows - 1, ar + std::max(1, asp.rowspan) - 1);
        int ec = std::min(cols - 1, ac + std::max(1, asp.colspan) - 1);
        if (ar < r1) { r1 = ar; changed = true; }
        if (ac < c1) { c1 = ac; changed = true; }
        if (er > r2) { r2 = er; changed = true; }
        if (ec > c2) { c2 = ec; changed = true; }
      }
    }
  }
}

inline bool hasMergeInRange(const std::vector<std::vector<CellSpan>>& spans,
                            int r1, int c1, int r2, int c2) {
  if (spans.empty()) return false;
  if (r1 > r2) std::swap(r1, r2);
  if (c1 > c2) std::swap(c1, c2);
  for (int r = r1; r <= r2; ++r) {
    for (int c = c1; c <= c2; ++c) {
      CellSpan sp = spanAt(spans, r, c);
      if (sp.rowspan > 1 || sp.colspan > 1 || sp.anchorRow >= 0 || sp.anchorCol >= 0) {
        return true;
      }
    }
  }
  return false;
}

inline bool canMergeRange(const std::vector<std::vector<std::string>>& grid,
                          const std::vector<std::vector<CellSpan>>& spans,
                          int r1, int c1, int r2, int c2) {
  expandSelectionForMerges(grid, spans, r1, c1, r2, c2);
  if (r1 == r2 && c1 == c2) return false;
  CellSpan topLeft = spanAt(spans, r1, c1);
  if (topLeft.anchorRow < 0 &&
      r1 + std::max(1, topLeft.rowspan) - 1 == r2 &&
      c1 + std::max(1, topLeft.colspan) - 1 == c2) {
    return false;  // already a single merged cell
  }
  return true;
}

inline bool mergeRange(std::vector<std::vector<std::string>>& grid,
                       std::vector<std::vector<CellSpan>>& spans,
                       int r1, int c1, int r2, int c2) {
  if (grid.empty()) return false;
  ensureRectangular(grid, spans);
  expandSelectionForMerges(grid, spans, r1, c1, r2, c2);
  if (!canMergeRange(grid, spans, r1, c1, r2, c2)) return false;

  ensureSpansAllocated(grid, spans);

  std::string combined;
  for (int r = r1; r <= r2; ++r) {
    for (int c = c1; c <= c2; ++c) {
      CellSpan sp = spanAt(spans, r, c);
      if (sp.anchorRow >= 0) continue;
      if (!grid[(size_t)r][(size_t)c].empty()) {
        if (!combined.empty()) combined += " ";
        combined += grid[(size_t)r][(size_t)c];
      }
      grid[(size_t)r][(size_t)c].clear();
    }
  }
  grid[(size_t)r1][(size_t)c1] = combined;

  for (int r = r1; r <= r2; ++r) {
    for (int c = c1; c <= c2; ++c) {
      CellSpan& cell = spans[(size_t)r][(size_t)c];
      if (r == r1 && c == c1) {
        cell.rowspan = r2 - r1 + 1;
        cell.colspan = c2 - c1 + 1;
        cell.anchorRow = -1;
        cell.anchorCol = -1;
      } else {
        cell.rowspan = 1;
        cell.colspan = 1;
        cell.anchorRow = r1;
        cell.anchorCol = c1;
      }
    }
  }
  return true;
}

inline bool unmergeRange(std::vector<std::vector<std::string>>& grid,
                         std::vector<std::vector<CellSpan>>& spans,
                         int r1, int c1, int r2, int c2) {
  if (grid.empty() || spans.empty()) return false;
  ensureRectangular(grid, spans);
  expandSelectionForMerges(grid, spans, r1, c1, r2, c2);
  if (!hasMergeInRange(spans, r1, c1, r2, c2)) return false;

  for (int r = r1; r <= r2; ++r) {
    for (int c = c1; c <= c2; ++c) {
      spans[(size_t)r][(size_t)c] = CellSpan{};
    }
  }
  compactSpans(spans);
  return true;
}

// Rebuilds covered-cell anchor links from anchor cells' rowspan/colspan so span tables
// never drift out of sync after row/column structural edits.
inline void rebuildSpanCovers(int rows, int cols, std::vector<std::vector<CellSpan>>& spans) {
  if (spans.empty()) return;
  std::vector<std::vector<CellSpan>> clean((size_t)rows, std::vector<CellSpan>((size_t)cols));
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < cols; ++c) {
      CellSpan s = spanAt(spans, r, c);
      if (s.anchorRow >= 0) continue;
      int rs = std::clamp(s.rowspan, 1, rows - r);
      int cs = std::clamp(s.colspan, 1, cols - c);
      if (rs == 1 && cs == 1) continue;
      clean[(size_t)r][(size_t)c] = CellSpan{rs, cs, -1, -1};
      for (int rr = r; rr < r + rs; ++rr) {
        for (int cc = c; cc < c + cs; ++cc) {
          if (rr == r && cc == c) continue;
          clean[(size_t)rr][(size_t)cc] = CellSpan{1, 1, r, c};
        }
      }
    }
  }
  spans = std::move(clean);
  compactSpans(spans);
}

inline bool insertRows(std::vector<std::vector<std::string>>& grid,
                       std::vector<std::vector<CellSpan>>& spans,
                       std::vector<float>& rawRowPx,
                       int atRow, int count = 1) {
  if (grid.empty() || count <= 0) return false;
  ensureRectangular(grid, spans);
  const int rows = (int)grid.size();
  const int cols = gridCols(grid);
  atRow = std::clamp(atRow, 0, rows);

  // Expand any merge straddling `atRow` (anchor above, extends to/past atRow).
  if (!spans.empty()) {
    for (int r = 0; r < atRow; ++r) {
      for (int c = 0; c < cols; ++c) {
        CellSpan& s = spans[(size_t)r][(size_t)c];
        if (s.anchorRow < 0 && s.rowspan > 1 && r + s.rowspan > atRow) {
          s.rowspan += count;
        }
      }
    }
    std::vector<CellSpan> emptySpanRow((size_t)cols);
    spans.insert(spans.begin() + atRow, (size_t)count, emptySpanRow);
  }

  std::vector<std::string> emptyRow((size_t)cols);
  grid.insert(grid.begin() + atRow, (size_t)count, emptyRow);

  if ((int)rawRowPx.size() == rows) {
    float refH = (atRow > 0) ? rawRowPx[(size_t)(atRow - 1)]
                             : (rows > 0 ? rawRowPx[0] : 30.0f);
    rawRowPx.insert(rawRowPx.begin() + atRow, (size_t)count, std::clamp(refH, 24.0f, 120.0f));
  }

  rebuildSpanCovers((int)grid.size(), cols, spans);
  return true;
}

inline bool deleteRows(std::vector<std::vector<std::string>>& grid,
                       std::vector<std::vector<CellSpan>>& spans,
                       std::vector<float>& rawRowPx,
                       int r1, int r2) {
  if (grid.empty()) return false;
  ensureRectangular(grid, spans);
  const int rows = (int)grid.size();
  const int cols = gridCols(grid);
  if (r1 > r2) std::swap(r1, r2);
  r1 = std::clamp(r1, 0, rows - 1);
  r2 = std::clamp(r2, 0, rows - 1);
  const int delCount = r2 - r1 + 1;
  if (delCount >= rows) return false;  // keep at least 1 row

  if (!spans.empty()) {
    for (int r = 0; r < rows; ++r) {
      for (int c = 0; c < cols; ++c) {
        CellSpan& s = spans[(size_t)r][(size_t)c];
        if (s.anchorRow >= 0 || (s.rowspan <= 1 && s.colspan <= 1)) continue;
        int mEnd = r + s.rowspan - 1;
        if (mEnd < r1 || r > r2) continue;  // no overlap
        int overlapStart = std::max(r, r1);
        int overlapEnd = std::min(mEnd, r2);
        int removed = overlapEnd - overlapStart + 1;
        int newRowspan = s.rowspan - removed;
        if (r >= r1 && r <= r2) {
          // Anchor itself is being deleted: relocate anchor to r2 + 1 if merge survives.
          if (newRowspan > 0 && r2 + 1 < rows) {
            grid[(size_t)(r2 + 1)][(size_t)c] = grid[(size_t)r][(size_t)c];
            spans[(size_t)(r2 + 1)][(size_t)c] = CellSpan{newRowspan, s.colspan, -1, -1};
          }
          s = CellSpan{};
        } else {
          s.rowspan = std::max(1, newRowspan);
        }
      }
    }
    spans.erase(spans.begin() + r1, spans.begin() + r2 + 1);
  }

  grid.erase(grid.begin() + r1, grid.begin() + r2 + 1);
  if ((int)rawRowPx.size() == rows) {
    rawRowPx.erase(rawRowPx.begin() + r1, rawRowPx.begin() + r2 + 1);
  }

  rebuildSpanCovers((int)grid.size(), cols, spans);
  return true;
}

inline bool insertCols(std::vector<std::vector<std::string>>& grid,
                       std::vector<std::vector<CellSpan>>& spans,
                       std::vector<float>& rawColPx,
                       int atCol, int count = 1) {
  if (grid.empty() || count <= 0) return false;
  ensureRectangular(grid, spans);
  const int rows = (int)grid.size();
  const int cols = gridCols(grid);
  atCol = std::clamp(atCol, 0, cols);

  if (!spans.empty()) {
    for (int r = 0; r < rows; ++r) {
      for (int c = 0; c < atCol; ++c) {
        CellSpan& s = spans[(size_t)r][(size_t)c];
        if (s.anchorRow < 0 && s.colspan > 1 && c + s.colspan > atCol) {
          s.colspan += count;
        }
      }
      spans[(size_t)r].insert(spans[(size_t)r].begin() + atCol, (size_t)count, CellSpan{});
    }
  }

  for (auto& row : grid) {
    row.insert(row.begin() + atCol, (size_t)count, std::string{});
  }

  if ((int)rawColPx.size() == cols) {
    float refW = (atCol > 0) ? rawColPx[(size_t)(atCol - 1)]
                             : (cols > 0 ? rawColPx[0] : 96.0f);
    rawColPx.insert(rawColPx.begin() + atCol, (size_t)count, std::clamp(refW, 60.0f, 220.0f));
  }

  rebuildSpanCovers(rows, cols + count, spans);
  return true;
}

inline bool deleteCols(std::vector<std::vector<std::string>>& grid,
                       std::vector<std::vector<CellSpan>>& spans,
                       std::vector<float>& rawColPx,
                       int c1, int c2) {
  if (grid.empty()) return false;
  ensureRectangular(grid, spans);
  const int rows = (int)grid.size();
  const int cols = gridCols(grid);
  if (c1 > c2) std::swap(c1, c2);
  c1 = std::clamp(c1, 0, cols - 1);
  c2 = std::clamp(c2, 0, cols - 1);
  const int delCount = c2 - c1 + 1;
  if (delCount >= cols) return false;  // keep at least 1 column

  if (!spans.empty()) {
    for (int r = 0; r < rows; ++r) {
      for (int c = 0; c < cols; ++c) {
        CellSpan& s = spans[(size_t)r][(size_t)c];
        if (s.anchorRow >= 0 || (s.rowspan <= 1 && s.colspan <= 1)) continue;
        int mEnd = c + s.colspan - 1;
        if (mEnd < c1 || c > c2) continue;
        int overlapStart = std::max(c, c1);
        int overlapEnd = std::min(mEnd, c2);
        int removed = overlapEnd - overlapStart + 1;
        int newColspan = s.colspan - removed;
        if (c >= c1 && c <= c2) {
          if (newColspan > 0 && c2 + 1 < cols) {
            grid[(size_t)r][(size_t)(c2 + 1)] = grid[(size_t)r][(size_t)c];
            spans[(size_t)r][(size_t)(c2 + 1)] = CellSpan{s.rowspan, newColspan, -1, -1};
          }
          s = CellSpan{};
        } else {
          s.colspan = std::max(1, newColspan);
        }
      }
      spans[(size_t)r].erase(spans[(size_t)r].begin() + c1, spans[(size_t)r].begin() + c2 + 1);
    }
  }

  for (auto& row : grid) {
    row.erase(row.begin() + c1, row.begin() + c2 + 1);
  }
  if ((int)rawColPx.size() == cols) {
    rawColPx.erase(rawColPx.begin() + c1, rawColPx.begin() + c2 + 1);
  }

  rebuildSpanCovers(rows, cols - delCount, spans);
  return true;
}

// Parses Excel-compatible TSV clipboard text (handles quoted cells with embedded newlines/tabs).
inline std::vector<std::vector<std::wstring>> parseTsvClipboard(const std::wstring& clip) {
  std::vector<std::vector<std::wstring>> rows;
  if (clip.empty()) return rows;

  size_t len = clip.size();
  // Excel appends a trailing \r\n (or \n) when copying cells; strip one trailing line break.
  if (len >= 2 && clip[len - 2] == L'\r' && clip[len - 1] == L'\n') {
    len -= 2;
  } else if (len >= 1 && (clip[len - 1] == L'\n' || clip[len - 1] == L'\r')) {
    len -= 1;
  }

  std::vector<std::wstring> curRow;
  std::wstring curCell;
  bool inQuotes = false;
  size_t i = 0;
  while (i < len) {
    wchar_t ch = clip[i];
    if (inQuotes) {
      if (ch == L'"') {
        if (i + 1 < len && clip[i + 1] == L'"') {
          curCell.push_back(L'"');
          i += 2;
        } else {
          inQuotes = false;
          ++i;
        }
      } else if (ch == L'\r') {
        if (i + 1 < len && clip[i + 1] == L'\n') ++i;
        curCell.push_back(L'\n');
        ++i;
      } else {
        curCell.push_back(ch);
        ++i;
      }
    } else {
      if (ch == L'"' && curCell.empty()) {
        inQuotes = true;
        ++i;
      } else if (ch == L'\t') {
        curRow.push_back(std::move(curCell));
        curCell.clear();
        ++i;
      } else if (ch == L'\r' || ch == L'\n') {
        if (ch == L'\r' && i + 1 < len && clip[i + 1] == L'\n') ++i;
        curRow.push_back(std::move(curCell));
        curCell.clear();
        rows.push_back(std::move(curRow));
        curRow.clear();
        ++i;
      } else {
        curCell.push_back(ch);
        ++i;
      }
    }
  }
  curRow.push_back(std::move(curCell));
  rows.push_back(std::move(curRow));
  return rows;
}

inline bool tryParseNumber(const std::string& s, double& outVal, int& outDecimals) {
  if (s.empty()) return false;
  size_t a = 0;
  while (a < s.size() && (s[a] == ' ' || s[a] == '\t')) ++a;
  size_t b = s.size();
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) --b;
  if (a >= b) return false;
  std::string trimmed = s.substr(a, b - a);
  char* endPtr = nullptr;
  double v = std::strtod(trimmed.c_str(), &endPtr);
  if (!endPtr || endPtr != trimmed.c_str() + trimmed.size() || !std::isfinite(v)) return false;
  size_t dot = trimmed.find('.');
  outDecimals = (dot == std::string::npos) ? 0 : (int)(trimmed.size() - dot - 1);
  outVal = v;
  return true;
}

inline std::string formatFilledNumber(double v, int decimals) {
  if (decimals <= 0 && std::fabs(v - std::round(v)) < 1e-9) {
    return std::to_string((long long)std::llround(v));
  }
  char buf[64]{};
  int d = std::clamp(decimals, 0, 8);
  std::snprintf(buf, sizeof(buf), "%.*f", d, v);
  return std::string(buf);
}

// Excel-style drag fill from source box [srcR1..srcR2] x [srcC1..srcC2] into
// target box [dstR1..dstR2] x [dstC1..dstC2].
inline bool fillRangeFromSource(std::vector<std::vector<std::string>>& grid,
                                const std::vector<std::vector<CellSpan>>& spans,
                                int srcR1, int srcC1, int srcR2, int srcC2,
                                int dstR1, int dstC1, int dstR2, int dstC2) {
  if (grid.empty()) return false;
  const int rows = (int)grid.size();
  const int cols = gridCols(grid);
  srcR1 = std::clamp(srcR1, 0, rows - 1);
  srcR2 = std::clamp(srcR2, 0, rows - 1);
  srcC1 = std::clamp(srcC1, 0, cols - 1);
  srcC2 = std::clamp(srcC2, 0, cols - 1);
  dstR1 = std::clamp(dstR1, 0, rows - 1);
  dstR2 = std::clamp(dstR2, 0, rows - 1);
  dstC1 = std::clamp(dstC1, 0, cols - 1);
  dstC2 = std::clamp(dstC2, 0, cols - 1);
  if (srcR1 == dstR1 && srcR2 == dstR2 && srcC1 == dstC1 && srcC2 == dstC2) return false;

  const int srcH = srcR2 - srcR1 + 1;
  const int srcW = srcC2 - srcC1 + 1;
  bool changed = false;

  auto setCellIfAnchor = [&](int r, int c, const std::string& val) {
    CellSpan sp = spanAt(spans, r, c);
    if (sp.anchorRow >= 0) return;
    if (grid[(size_t)r][(size_t)c] != val) {
      grid[(size_t)r][(size_t)c] = val;
      changed = true;
    }
  };

  // Vertical fill (down or up)
  if (dstC1 == srcC1 && dstC2 == srcC2 && (dstR2 > srcR2 || dstR1 < srcR1)) {
    for (int c = srcC1; c <= srcC2; ++c) {
      bool isSeries = (srcH >= 2);
      double firstVal = 0.0, step = 0.0;
      int maxDec = 0;
      if (isSeries) {
        double prev = 0.0;
        for (int k = 0; k < srcH; ++k) {
          double v = 0.0;
          int dec = 0;
          if (!tryParseNumber(grid[(size_t)(srcR1 + k)][(size_t)c], v, dec)) {
            isSeries = false;
            break;
          }
          maxDec = std::max(maxDec, dec);
          if (k == 0) {
            firstVal = v;
          } else if (k == 1) {
            step = v - prev;
          } else if (std::fabs((v - prev) - step) > 1e-6) {
            isSeries = false;
            break;
          }
          prev = v;
        }
      }
      if (dstR2 > srcR2) {
        for (int r = srcR2 + 1; r <= dstR2; ++r) {
          int offset = r - srcR1;
          std::string val = isSeries
                                ? formatFilledNumber(firstVal + step * (double)offset, maxDec)
                                : grid[(size_t)(srcR1 + (offset % srcH))][(size_t)c];
          setCellIfAnchor(r, c, val);
        }
      }
      if (dstR1 < srcR1) {
        for (int r = srcR1 - 1; r >= dstR1; --r) {
          int offset = r - srcR1;  // negative
          int idx = ((offset % srcH) + srcH) % srcH;
          std::string val = isSeries
                                ? formatFilledNumber(firstVal + step * (double)offset, maxDec)
                                : grid[(size_t)(srcR1 + idx)][(size_t)c];
          setCellIfAnchor(r, c, val);
        }
      }
    }
    return changed;
  }

  // Horizontal fill (right or left)
  if (dstR1 == srcR1 && dstR2 == srcR2 && (dstC2 > srcC2 || dstC1 < srcC1)) {
    for (int r = srcR1; r <= srcR2; ++r) {
      bool isSeries = (srcW >= 2);
      double firstVal = 0.0, step = 0.0;
      int maxDec = 0;
      if (isSeries) {
        double prev = 0.0;
        for (int k = 0; k < srcW; ++k) {
          double v = 0.0;
          int dec = 0;
          if (!tryParseNumber(grid[(size_t)r][(size_t)(srcC1 + k)], v, dec)) {
            isSeries = false;
            break;
          }
          maxDec = std::max(maxDec, dec);
          if (k == 0) {
            firstVal = v;
          } else if (k == 1) {
            step = v - prev;
          } else if (std::fabs((v - prev) - step) > 1e-6) {
            isSeries = false;
            break;
          }
          prev = v;
        }
      }
      if (dstC2 > srcC2) {
        for (int c = srcC2 + 1; c <= dstC2; ++c) {
          int offset = c - srcC1;
          std::string val = isSeries
                                ? formatFilledNumber(firstVal + step * (double)offset, maxDec)
                                : grid[(size_t)r][(size_t)(srcC1 + (offset % srcW))];
          setCellIfAnchor(r, c, val);
        }
      }
      if (dstC1 < srcC1) {
        for (int c = srcC1 - 1; c >= dstC1; --c) {
          int offset = c - srcC1;  // negative
          int idx = ((offset % srcW) + srcW) % srcW;
          std::string val = isSeries
                                ? formatFilledNumber(firstVal + step * (double)offset, maxDec)
                                : grid[(size_t)r][(size_t)(srcC1 + idx)];
          setCellIfAnchor(r, c, val);
        }
      }
    }
    return changed;
  }

  return false;
}

}  // namespace table_edit
}  // namespace tr
