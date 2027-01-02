#pragma once
// REV-02, SAVE-01 & ARCH-01 Step 1/2:
// Unified table state, lossless edit snapshots (content + merges + aligns + dimensions +
// proofread metadata + provenance), structural edit mapping, bounded history ring,
// and document/task generation isolation.
//
// Zero Win32 / D2D dependencies so every edit command can be exhaustively round-trip
// tested in C++17 unit_tests (do -> undo -> redo across multi-sheet workbooks).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "ooxml_common.h"
#include "proofread_engine.h"
#include "table_editor.h"

namespace tr {
namespace workspace {

using proofread::CellProofreadMeta;
using proofread::CellSourceOrigin;

// Complete atomic table state snapshot (REV-02): captures content, merges, aligns,
// dimensions, AND per-cell proofread/provenance metadata so Undo/Redo never drifts.
struct TableState {
  std::string sheetName;
  std::vector<std::vector<std::string>> grid;
  std::vector<std::vector<CellSpan>> spans;
  std::vector<std::vector<CellAlign>> aligns;
  std::vector<std::vector<CellProofreadMeta>> meta;
  std::vector<float> rawColPx;
  std::vector<float> rawRowPx;
  int selRow = -1;
  int selCol = -1;
  int selEndRow = -1;
  int selEndCol = -1;
  uint64_t revision = 0;

  int rows() const { return static_cast<int>(grid.size()); }
  int cols() const { return table_edit::gridCols(grid); }

  void ensureConsistentShape() {
    table_edit::ensureRectangular(grid, spans);
    const int R = rows();
    const int C = cols();
    if (!meta.empty()) {
      meta.resize((size_t)R);
      for (auto& mrow : meta) {
        if ((int)mrow.size() < C) mrow.resize((size_t)C);
      }
    }
    if (!aligns.empty()) {
      aligns.resize((size_t)R);
      for (auto& arow : aligns) {
        if ((int)arow.size() < C) arow.resize((size_t)C, CellAlign::Default);
      }
    }
  }

  void ensureMetaAllocated() {
    ensureConsistentShape();
    const int R = rows();
    const int C = cols();
    meta.resize((size_t)R);
    for (auto& mrow : meta) {
      if ((int)mrow.size() < C) mrow.resize((size_t)C);
    }
  }

  // Initializes metadata from recognition output (confidences + source boxes + page index).
  void initMetaFromRecognition(const std::vector<std::vector<float>>& cellConf,
                               const std::vector<std::vector<CellNormRect>>& cellBoxes,
                               int sourcePage = 0, int sourceTableIdx = 0) {
    ensureMetaAllocated();
    const int R = rows();
    const int C = cols();
    for (int r = 0; r < R; ++r) {
      for (int c = 0; c < C; ++c) {
        CellProofreadMeta& m = meta[(size_t)r][(size_t)c];
        m = CellProofreadMeta{};
        if (r < (int)cellConf.size() && c < (int)cellConf[(size_t)r].size()) {
          m.modelConf = cellConf[(size_t)r][(size_t)c];
        } else {
          m.modelConf = -1.0f;
        }
        m.origin.sourcePage = sourcePage;
        m.origin.sourceTableIdx = sourceTableIdx;
        if (r < (int)cellBoxes.size() && c < (int)cellBoxes[(size_t)r].size() &&
            cellBoxes[(size_t)r][(size_t)c].valid()) {
          m.origin.normBox = cellBoxes[(size_t)r][(size_t)c];
          m.origin.hasExactBox = true;
          m.origin.transformNote = "direct";
        } else {
          m.origin.hasExactBox = false;
          m.origin.transformNote = "page_only";
        }
      }
    }
  }

  // Extracts raw float confidences for legacy consumers (returns -1 for unknown; NEVER fakes 1.0).
  std::vector<std::vector<float>> extractModelConfGrid() const {
    const int R = rows();
    const int C = cols();
    std::vector<std::vector<float>> out((size_t)R, std::vector<float>((size_t)C, -1.0f));
    for (int r = 0; r < R && r < (int)meta.size(); ++r) {
      for (int c = 0; c < C && c < (int)meta[(size_t)r].size(); ++c) {
        out[(size_t)r][(size_t)c] = meta[(size_t)r][(size_t)c].modelConf;
      }
    }
    return out;
  }

  std::vector<std::vector<CellNormRect>> extractBoxGrid() const {
    const int R = rows();
    const int C = cols();
    std::vector<std::vector<CellNormRect>> out((size_t)R, std::vector<CellNormRect>((size_t)C));
    for (int r = 0; r < R && r < (int)meta.size(); ++r) {
      for (int c = 0; c < C && c < (int)meta[(size_t)r].size(); ++c) {
        if (meta[(size_t)r][(size_t)c].origin.hasExactBox) {
          out[(size_t)r][(size_t)c] = meta[(size_t)r][(size_t)c].origin.normBox;
        }
      }
    }
    return out;
  }

  size_t approxBytes() const {
    size_t sz = sizeof(*this);
    for (const auto& r : grid) {
      sz += r.capacity() * sizeof(std::string);
      for (const auto& s : r) sz += s.capacity();
    }
    for (const auto& r : spans) sz += r.capacity() * sizeof(CellSpan);
    for (const auto& r : aligns) sz += r.capacity() * sizeof(CellAlign);
    for (const auto& r : meta) sz += r.capacity() * sizeof(CellProofreadMeta);
    sz += (rawColPx.capacity() + rawRowPx.capacity()) * sizeof(float);
    return sz;
  }

  bool contentEquals(const TableState& o) const {
    if (grid != o.grid || aligns != o.aligns || meta != o.meta) return false;
    if (spans.size() != o.spans.size()) return false;
    for (size_t r = 0; r < spans.size(); ++r) {
      if (spans[r].size() != o.spans[r].size()) return false;
      for (size_t c = 0; c < spans[r].size(); ++c) {
        const auto& a = spans[r][c];
        const auto& b = o.spans[r][c];
        if (a.rowspan != b.rowspan || a.colspan != b.colspan ||
            a.anchorRow != b.anchorRow || a.anchorCol != b.anchorCol) {
          return false;
        }
      }
    }
    if (rawColPx.size() != o.rawColPx.size() || rawRowPx.size() != o.rawRowPx.size()) return false;
    for (size_t i = 0; i < rawColPx.size(); ++i) {
      if (std::fabs(rawColPx[i] - o.rawColPx[i]) > 0.5f) return false;
    }
    for (size_t i = 0; i < rawRowPx.size(); ++i) {
      if (std::fabs(rawRowPx[i] - o.rawRowPx[i]) > 0.5f) return false;
    }
    return true;
  }
};

// Synchronized structural metadata transformations (REV-02: never inherit adjacent confidence!).
inline void syncMetaInsertRows(std::vector<std::vector<CellProofreadMeta>>& meta,
                               int rows, int cols, int atRow, int count) {
  if (meta.empty() || count <= 0) return;
  meta.resize((size_t)rows);
  for (auto& r : meta) r.resize((size_t)cols);
  atRow = std::clamp(atRow, 0, rows);
  meta.insert(meta.begin() + atRow, (size_t)count, std::vector<CellProofreadMeta>((size_t)cols));
}

inline void syncMetaDeleteRows(std::vector<std::vector<CellProofreadMeta>>& meta,
                               const std::vector<std::vector<CellSpan>>& spansBefore,
                               int r1, int r2) {
  if (meta.empty()) return;
  const int rows = static_cast<int>(meta.size());
  if (r1 > r2) std::swap(r1, r2);
  r1 = std::clamp(r1, 0, rows - 1);
  r2 = std::clamp(r2, 0, rows - 1);
  // Mirror anchor relocation done by table_edit::deleteRows
  if (!spansBefore.empty()) {
    for (int r = r1; r <= r2 && r < (int)spansBefore.size(); ++r) {
      for (int c = 0; c < (int)spansBefore[(size_t)r].size() && c < (int)meta[(size_t)r].size(); ++c) {
        const CellSpan& s = spansBefore[(size_t)r][(size_t)c];
        if (s.anchorRow >= 0 || s.rowspan <= 1) continue;
        const int mEnd = r + s.rowspan - 1;
        if (mEnd > r2 && r2 + 1 < rows && c < (int)meta[(size_t)(r2 + 1)].size()) {
          meta[(size_t)(r2 + 1)][(size_t)c] = meta[(size_t)r][(size_t)c];
        }
      }
    }
  }
  meta.erase(meta.begin() + r1, meta.begin() + r2 + 1);
}

inline void syncMetaInsertCols(std::vector<std::vector<CellProofreadMeta>>& meta,
                               int rows, int cols, int atCol, int count) {
  if (meta.empty() || count <= 0) return;
  meta.resize((size_t)rows);
  atCol = std::clamp(atCol, 0, cols);
  for (auto& r : meta) {
    r.resize((size_t)cols);
    r.insert(r.begin() + atCol, (size_t)count, CellProofreadMeta{});
  }
}

inline void syncMetaDeleteCols(std::vector<std::vector<CellProofreadMeta>>& meta,
                               const std::vector<std::vector<CellSpan>>& spansBefore,
                               int c1, int c2) {
  if (meta.empty()) return;
  if (c1 > c2) std::swap(c1, c2);
  for (int r = 0; r < (int)meta.size(); ++r) {
    auto& row = meta[(size_t)r];
    if (row.empty()) continue;
    const int cols = static_cast<int>(row.size());
    const int a = std::clamp(c1, 0, cols - 1);
    const int b = std::clamp(c2, 0, cols - 1);
    if (r < (int)spansBefore.size()) {
      for (int c = a; c <= b && c < (int)spansBefore[(size_t)r].size(); ++c) {
        const CellSpan& s = spansBefore[(size_t)r][(size_t)c];
        if (s.anchorRow >= 0 || s.colspan <= 1) continue;
        const int mEnd = c + s.colspan - 1;
        if (mEnd > b && b + 1 < cols) {
          row[(size_t)(b + 1)] = row[(size_t)c];
        }
      }
    }
    row.erase(row.begin() + a, row.begin() + b + 1);
  }
}

// Per-sheet isolated edit history with read-only original recognition snapshot & bounded memory.
struct SheetController {
  TableState original;  // read-only initial recognition snapshot
  bool hasOriginal = false;
  TableState current;
  std::vector<TableState> undoStack;
  std::vector<TableState> redoStack;
  size_t maxUndoSteps = 80;
  size_t maxHistoryBytes = 64ULL * 1024ULL * 1024ULL;  // 64 MB cap per sheet

  void resetFromRecognition(TableState initial) {
    initial.ensureMetaAllocated();
    initial.revision = 1;
    original = initial;
    hasOriginal = true;
    current = std::move(initial);
    undoStack.clear();
    redoStack.clear();
  }

  void enforceMemoryCap() {
    while (undoStack.size() > maxUndoSteps) {
      undoStack.erase(undoStack.begin());
    }
    auto totalBytes = [&]() {
      size_t b = 0;
      for (const auto& s : undoStack) b += s.approxBytes();
      for (const auto& s : redoStack) b += s.approxBytes();
      return b;
    };
    while (undoStack.size() > 1 && totalBytes() > maxHistoryBytes) {
      undoStack.erase(undoStack.begin());
    }
  }

  void pushUndo() {
    undoStack.push_back(current);
    redoStack.clear();
    enforceMemoryCap();
  }

  bool canUndo() const { return !undoStack.empty(); }
  bool canRedo() const { return !redoStack.empty(); }
  bool isModifiedFromOriginal() const { return hasOriginal && !current.contentEquals(original); }

  bool undo() {
    if (undoStack.empty()) return false;
    redoStack.push_back(current);
    current = std::move(undoStack.back());
    undoStack.pop_back();
    return true;
  }

  bool redo() {
    if (redoStack.empty()) return false;
    undoStack.push_back(current);
    current = std::move(redoStack.back());
    redoStack.pop_back();
    return true;
  }

  bool revertAllToOriginal() {
    if (!hasOriginal || current.contentEquals(original)) return false;
    pushUndo();
    const uint64_t nextRev = current.revision + 1;
    current = original;
    current.revision = nextRev;
    return true;
  }

  // Edit cell text without corrupting modelConf; invalidates prior verification on old value.
  bool editCell(int r, int c, const std::string& newText, bool recordUndo = true) {
    current.ensureMetaAllocated();
    if (r < 0 || r >= current.rows() || c < 0 || c >= current.cols()) return false;
    table_edit::resolveAnchor(current.spans, r, c);
    if (current.grid[(size_t)r][(size_t)c] == newText) return false;
    if (recordUndo) pushUndo();
    current.grid[(size_t)r][(size_t)c] = newText;
    current.meta[(size_t)r][(size_t)c].onTextModified(newText);
    ++current.revision;
    return true;
  }

  // Explicitly mark a cell as human-verified WITHOUT altering text or faking modelConf=1.0.
  bool verifyCell(int r, int c, bool recordUndo = true) {
    current.ensureMetaAllocated();
    if (r < 0 || r >= current.rows() || c < 0 || c >= current.cols()) return false;
    table_edit::resolveAnchor(current.spans, r, c);
    const std::string& txt = current.grid[(size_t)r][(size_t)c];
    if (current.meta[(size_t)r][(size_t)c].isVerificationValidFor(txt)) return false;
    if (recordUndo) pushUndo();
    ++current.revision;
    current.meta[(size_t)r][(size_t)c].markVerified(txt, current.revision);
    return true;
  }

  bool setForceText(int r, int c, bool forceText, bool recordUndo = true) {
    current.ensureMetaAllocated();
    if (r < 0 || r >= current.rows() || c < 0 || c >= current.cols()) return false;
    table_edit::resolveAnchor(current.spans, r, c);
    if (current.meta[(size_t)r][(size_t)c].userForceText == forceText) return false;
    if (recordUndo) pushUndo();
    current.meta[(size_t)r][(size_t)c].userForceText = forceText;
    ++current.revision;
    return true;
  }

  bool setManualFlag(int r, int c, bool flag, bool recordUndo = true) {
    current.ensureMetaAllocated();
    if (r < 0 || r >= current.rows() || c < 0 || c >= current.cols()) return false;
    table_edit::resolveAnchor(current.spans, r, c);
    if (current.meta[(size_t)r][(size_t)c].flaggedManual == flag) return false;
    if (recordUndo) pushUndo();
    current.meta[(size_t)r][(size_t)c].flaggedManual = flag;
    ++current.revision;
    return true;
  }

  // Revert a single cell to its original recognition value & metadata (if coordinates still valid).
  bool revertCellToOriginal(int r, int c, bool recordUndo = true) {
    if (!hasOriginal) return false;
    current.ensureMetaAllocated();
    if (r < 0 || r >= current.rows() || c < 0 || c >= current.cols()) return false;
    if (r >= original.rows() || c >= original.cols()) return false;
    if (current.grid[(size_t)r][(size_t)c] == original.grid[(size_t)r][(size_t)c] &&
        current.meta[(size_t)r][(size_t)c] == original.meta[(size_t)r][(size_t)c]) {
      return false;
    }
    if (recordUndo) pushUndo();
    current.grid[(size_t)r][(size_t)c] = original.grid[(size_t)r][(size_t)c];
    current.meta[(size_t)r][(size_t)c] = original.meta[(size_t)r][(size_t)c];
    ++current.revision;
    return true;
  }

  bool insertRows(int atRow, int count = 1, bool recordUndo = true) {
    current.ensureMetaAllocated();
    const int oldRows = current.rows();
    const int oldCols = current.cols();
    if (oldRows <= 0 || count <= 0) return false;
    if (recordUndo) pushUndo();
    if (!table_edit::insertRows(current.grid, current.spans, current.rawRowPx, atRow, count)) {
      if (recordUndo) undoStack.pop_back();
      return false;
    }
    table_edit::syncAlignsInsertRows(current.aligns, oldRows, oldCols, atRow, count);
    syncMetaInsertRows(current.meta, oldRows, oldCols, atRow, count);
    ++current.revision;
    return true;
  }

  bool deleteRows(int r1, int r2, bool recordUndo = true) {
    current.ensureMetaAllocated();
    const auto spansBefore = current.spans;
    if (recordUndo) pushUndo();
    if (!table_edit::deleteRows(current.grid, current.spans, current.rawRowPx, r1, r2)) {
      if (recordUndo) undoStack.pop_back();
      return false;
    }
    table_edit::syncAlignsDeleteRows(current.aligns, r1, r2);
    syncMetaDeleteRows(current.meta, spansBefore, r1, r2);
    ++current.revision;
    return true;
  }

  bool insertCols(int atCol, int count = 1, bool recordUndo = true) {
    current.ensureMetaAllocated();
    const int oldRows = current.rows();
    const int oldCols = current.cols();
    if (oldRows <= 0 || oldCols <= 0 || count <= 0) return false;
    if (recordUndo) pushUndo();
    if (!table_edit::insertCols(current.grid, current.spans, current.rawColPx, atCol, count)) {
      if (recordUndo) undoStack.pop_back();
      return false;
    }
    table_edit::syncAlignsInsertCols(current.aligns, oldRows, oldCols, atCol, count);
    syncMetaInsertCols(current.meta, oldRows, oldCols, atCol, count);
    ++current.revision;
    return true;
  }

  bool deleteCols(int c1, int c2, bool recordUndo = true) {
    current.ensureMetaAllocated();
    const auto spansBefore = current.spans;
    if (recordUndo) pushUndo();
    if (!table_edit::deleteCols(current.grid, current.spans, current.rawColPx, c1, c2)) {
      if (recordUndo) undoStack.pop_back();
      return false;
    }
    table_edit::syncAlignsDeleteCols(current.aligns, c1, c2);
    syncMetaDeleteCols(current.meta, spansBefore, c1, c2);
    ++current.revision;
    return true;
  }

  bool mergeRange(int r1, int c1, int r2, int c2, bool recordUndo = true) {
    current.ensureMetaAllocated();
    table_edit::expandSelectionForMerges(current.grid, current.spans, r1, c1, r2, c2);
    if (!table_edit::canMergeRange(current.grid, current.spans, r1, c1, r2, c2)) return false;
    if (recordUndo) pushUndo();
    // Compute conservative combined confidence (min known conf across merged cells; unknown if none)
    float minConf = 2.0f;
    bool anyKnown = false;
    for (int r = r1; r <= r2; ++r) {
      for (int c = c1; c <= c2; ++c) {
        const float cf = current.meta[(size_t)r][(size_t)c].modelConf;
        if (cf >= 0.0f) {
          minConf = std::min(minConf, cf);
          anyKnown = true;
        }
      }
    }
    if (!table_edit::mergeRange(current.grid, current.spans, r1, c1, r2, c2)) {
      if (recordUndo) undoStack.pop_back();
      return false;
    }
    CellProofreadMeta mergedMeta = current.meta[(size_t)r1][(size_t)c1];
    mergedMeta.modelConf = anyKnown ? minConf : -1.0f;
    mergedMeta.onTextModified(current.grid[(size_t)r1][(size_t)c1]);
    mergedMeta.origin.hasExactBox = false;  // merged bbox no longer maps to a single raw cell box
    mergedMeta.origin.transformNote = "merged_region";
    for (int r = r1; r <= r2; ++r) {
      for (int c = c1; c <= c2; ++c) {
        current.meta[(size_t)r][(size_t)c] = (r == r1 && c == c1) ? mergedMeta : CellProofreadMeta{};
      }
    }
    ++current.revision;
    return true;
  }

  bool unmergeRange(int r1, int c1, int r2, int c2, bool recordUndo = true) {
    current.ensureMetaAllocated();
    table_edit::expandSelectionForMerges(current.grid, current.spans, r1, c1, r2, c2);
    if (!table_edit::hasMergeInRange(current.spans, r1, c1, r2, c2)) return false;
    if (recordUndo) pushUndo();
    if (!table_edit::unmergeRange(current.grid, current.spans, r1, c1, r2, c2)) {
      if (recordUndo) undoStack.pop_back();
      return false;
    }
    // Unmerged newly exposed empty cells stay unknown (-1.0), anchor retains its metadata
    ++current.revision;
    return true;
  }
};

// Document-level session & task generation guard (SAVE-01 / ARCH-01 Step 2).
struct DocumentSession {
  uint64_t documentId = 0;
  uint64_t activeTaskGen = 0;
  uint64_t savedCompositeRev = 0;
  std::string sourcePath;
  std::string sourceFingerprint;  // SHA-256 or size+mtime fingerprint of source file
  std::string pageRange;
  bool isSensitive = false;       // encrypted PDF / cloud task / explicit no-disk mode
  bool isClipboardSource = false;
  int activeSheet = 0;
  std::vector<SheetController> sheets;

  uint64_t compositeRevision() const {
    uint64_t h = 14695981039346656037ULL;
    for (const auto& sc : sheets) {
      h ^= sc.current.revision;
      h *= 1099511628211ULL;
    }
    return h;
  }

  bool hasUnsavedWork() const {
    if (sheets.empty()) return false;
    if (savedCompositeRev != 0 && compositeRevision() == savedCompositeRev) return false;
    for (const auto& sc : sheets) {
      if (sc.isModifiedFromOriginal()) return true;
    }
    return false;
  }

  void markSaved() {
    savedCompositeRev = compositeRevision();
  }

  uint64_t beginNewDocument(const std::string& path, const std::string& fingerprint,
                            bool sensitive = false, bool clipboard = false) {
    ++documentId;
    ++activeTaskGen;
    sourcePath = path;
    sourceFingerprint = fingerprint;
    isSensitive = sensitive;
    isClipboardSource = clipboard;
    activeSheet = 0;
    sheets.clear();
    savedCompositeRev = 0;
    return activeTaskGen;
  }

  uint64_t nextTaskGeneration() { return ++activeTaskGen; }

  bool isTaskCurrent(uint64_t taskDocId, uint64_t taskGen) const {
    return taskDocId == documentId && taskGen == activeTaskGen;
  }

  proofread::WorkbookProofreadReport analyzeAllSheets(bool enableFinancialRules = true) const {
    std::vector<proofread::SheetProofreadInput> ins;
    ins.reserve(sheets.size());
    for (size_t i = 0; i < sheets.size(); ++i) {
      proofread::SheetProofreadInput si;
      si.sheetIdx = static_cast<int>(i);
      si.sheetName = sheets[i].current.sheetName;
      si.grid = &sheets[i].current.grid;
      si.spans = &sheets[i].current.spans;
      si.meta = &sheets[i].current.meta;
      si.enableFinancialRules = enableFinancialRules;
      ins.push_back(si);
    }
    return proofread::analyzeWorkbook(ins);
  }
};

}  // namespace workspace
}  // namespace tr
