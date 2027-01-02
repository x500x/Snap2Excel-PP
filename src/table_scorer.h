#pragma once
// Unified physical-evidence table scorer for candidate reranking.
//
// Evaluates any TableResult candidate (neural SLANet+RT-DETR, full-resolution CV wired grid,
// etc.) against verifiable image & OCR axioms instead of brittle row/column-count heuristics:
//   1. Cross-rule cell merges: two OCR boxes placed in the same cell despite a continuous
//      drawn horizontal or vertical grid rule separating them in the image.
//   2. Spatial-topological order violations: same-row cells vertically separated into
//      distinct physical rows, inverted row order, or inverted column order within a row.
//   3. OCR box & character fidelity: matched OCR boxes and non-whitespace character count.
//   4. Interior blank rows: empty rows sandwiched between populated rows.
#include <opencv2/core.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "pipeline.h"
#include "recognizer.h"
#include "table_candidates.h"

namespace tr {
namespace table_scorer {

struct TableEvidenceReport {
  int rows = 0;
  int cols = 0;
  int nonEmptyRows = 0;
  int nonEmptyCells = 0;
  int totalChars = 0;
  int ocrTotalChars = 0;
  int totalNonEmptyOcr = 0;
  int matchedOcrBoxes = 0;
  int unmatchedOcrBoxes = 0;
  int crossRuleCellMerges = 0;
  int spatialOrderViolations = 0;
  int interiorBlankRows = 0;
  int sparseRows = 0;
  // Extended structural-anomaly diagnostics for VLM escalation routing.
  int totalBlankRows = 0;
  int crammedMultiLineRows = 0;
  int mergeCount = 0;

  // Lower energy means higher physical consistency with the image and OCR boxes.
  double energy() const {
    return crossRuleCellMerges * 10.0 + spatialOrderViolations * 8.0 +
           unmatchedOcrBoxes * 6.0 + interiorBlankRows * 4.0;
  }

  bool hasPhysicalDefect() const {
    return crossRuleCellMerges > 0 || spatialOrderViolations > 0 ||
           unmatchedOcrBoxes > 0 || interiorBlankRows > 0;
  }

  double ocrMatchRatio() const {
    return totalNonEmptyOcr > 0
               ? static_cast<double>(matchedOcrBoxes) / static_cast<double>(totalNonEmptyOcr)
               : 1.0;
  }

  double blankRowRatio() const {
    return rows > 0 ? static_cast<double>(totalBlankRows) / static_cast<double>(rows) : 0.0;
  }

  double crammedRowRatio() const {
    return nonEmptyRows > 0
               ? static_cast<double>(crammedMultiLineRows) / static_cast<double>(nonEmptyRows)
               : 0.0;
  }
};

struct VlmRouteDecision {
  bool shouldEscalate = false;
  bool banded = false;
  const char* tier = "none";
  std::string reason;
};

inline table_candidates::CandidateScoreSummary toCandidateSummary(
    const TableEvidenceReport& ev, bool isPeriodicGrid = false) {
  table_candidates::CandidateScoreSummary s;
  s.rows = ev.rows;
  s.cols = ev.cols;
  s.nonEmptyRows = ev.nonEmptyRows;
  s.nonEmptyCells = ev.nonEmptyCells;
  s.totalChars = ev.totalChars;
  s.ocrTotalChars = ev.ocrTotalChars;
  s.totalNonEmptyOcr = ev.totalNonEmptyOcr;
  s.matchedOcrBoxes = ev.matchedOcrBoxes;
  s.unmatchedOcrBoxes = ev.unmatchedOcrBoxes;
  s.crossRuleCellMerges = ev.crossRuleCellMerges;
  s.spatialOrderViolations = ev.spatialOrderViolations;
  s.interiorBlankRows = ev.interiorBlankRows;
  s.isPeriodicGrid = isPeriodicGrid;
  return s;
}

namespace detail {

inline std::string stripWs(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char ch : s) {
    if (ch > ' ') out.push_back(static_cast<char>(ch));
  }
  return out;
}

inline double medianOr(std::vector<double> vals, double fallback) {
  if (vals.empty()) return fallback;
  std::sort(vals.begin(), vals.end());
  return vals[vals.size() / 2];
}

// Aligns non-empty OCR boxes to anchor cells (r, c) in a TableResult.
// Uses normalized substring matching disambiguated by expected cell geometry when
// identical text appears in multiple cells.
inline std::vector<std::pair<int, int>> alignOcrBoxesToGrid(
    const TableResult& res, const std::vector<OcrBox>& ocrBoxes, int imgW, int imgH,
    bool allowSplitMultiColBox = false) {
  std::vector<std::pair<int, int>> assign(ocrBoxes.size(), {-1, -1});
  const int R = static_cast<int>(res.grid.size());
  if (R <= 0 || res.grid[0].empty()) return assign;
  const int C = static_cast<int>(res.grid[0].size());
  const bool hasSpans = static_cast<int>(res.spans.size()) == R &&
                        static_cast<int>(res.spans[0].size()) == C;

  // Compute approximate cell center coordinates in image pixels for duplicate-text tie-breaking.
  std::vector<double> colEdges(static_cast<size_t>(C + 1), 0.0);
  std::vector<double> rowEdges(static_cast<size_t>(R + 1), 0.0);
  {
    double sumW = 0.0;
    if (static_cast<int>(res.colPx.size()) == C) {
      for (double v : res.colPx) sumW += std::max(1.0, v);
    }
    if (sumW > 0.0) {
      double acc = 0.0;
      for (int c = 0; c < C; ++c) {
        colEdges[static_cast<size_t>(c)] = (acc / sumW) * imgW;
        acc += std::max(1.0, res.colPx[static_cast<size_t>(c)]);
      }
      colEdges[static_cast<size_t>(C)] = static_cast<double>(imgW);
    } else {
      for (int c = 0; c <= C; ++c)
        colEdges[static_cast<size_t>(c)] = (static_cast<double>(c) / C) * imgW;
    }

    double sumH = 0.0;
    if (static_cast<int>(res.rowPx.size()) == R) {
      for (double v : res.rowPx) sumH += std::max(1.0, v);
    }
    if (sumH > 0.0) {
      double acc = 0.0;
      for (int r = 0; r < R; ++r) {
        rowEdges[static_cast<size_t>(r)] = (acc / sumH) * imgH;
        acc += std::max(1.0, res.rowPx[static_cast<size_t>(r)]);
      }
      rowEdges[static_cast<size_t>(R)] = static_cast<double>(imgH);
    } else {
      for (int r = 0; r <= R; ++r)
        rowEdges[static_cast<size_t>(r)] = (static_cast<double>(r) / R) * imgH;
    }
  }

  struct AnchorCell {
    int r = 0;
    int c = 0;
    double cx = 0.0;
    double cy = 0.0;
    std::string norm;
    std::string remaining;
  };
  std::vector<AnchorCell> anchors;
  anchors.reserve(static_cast<size_t>(R * C));
  for (int r = 0; r < R; ++r) {
    for (int c = 0; c < C; ++c) {
      if (hasSpans && res.spans[static_cast<size_t>(r)][static_cast<size_t>(c)].anchorRow >= 0)
        continue;
      const std::string norm = stripWs(res.grid[static_cast<size_t>(r)][static_cast<size_t>(c)]);
      if (norm.empty()) continue;
      const int rs = hasSpans ? std::max(1, res.spans[static_cast<size_t>(r)][static_cast<size_t>(c)].rowspan) : 1;
      const int cs = hasSpans ? std::max(1, res.spans[static_cast<size_t>(r)][static_cast<size_t>(c)].colspan) : 1;
      const int rEnd = std::min(R, r + rs);
      const int cEnd = std::min(C, c + cs);
      AnchorCell ac;
      ac.r = r;
      ac.c = c;
      ac.cx = 0.5 * (colEdges[static_cast<size_t>(c)] + colEdges[static_cast<size_t>(cEnd)]);
      ac.cy = 0.5 * (rowEdges[static_cast<size_t>(r)] + rowEdges[static_cast<size_t>(rEnd)]);
      ac.norm = norm;
      ac.remaining = norm;
      anchors.push_back(std::move(ac));
    }
  }
  if (anchors.empty()) return assign;

  // Match longer OCR texts first so short tokens (e.g. "1") do not steal from longer cells.
  std::vector<size_t> order;
  order.reserve(ocrBoxes.size());
  for (size_t b = 0; b < ocrBoxes.size(); ++b) {
    if (!stripWs(ocrBoxes[b].text).empty()) order.push_back(b);
  }
  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
    return ocrBoxes[a].text.size() > ocrBoxes[b].text.size();
  });

  for (size_t b : order) {
    const std::string t = stripWs(ocrBoxes[b].text);
    const double bx = 0.5 * (ocrBoxes[b].rect.x1 + ocrBoxes[b].rect.x2);
    const double by = 0.5 * (ocrBoxes[b].rect.y1 + ocrBoxes[b].rect.y2);

    int bestIdx = -1;
    double bestDist2 = std::numeric_limits<double>::infinity();
    bool bestFromRemaining = false;

    for (size_t i = 0; i < anchors.size(); ++i) {
      const bool inRem = anchors[i].remaining.find(t) != std::string::npos;
      const bool inFull = inRem || (anchors[i].norm.find(t) != std::string::npos);
      if (!inFull) continue;
      if (bestFromRemaining && !inRem) continue;
      const double dx = anchors[i].cx - bx;
      const double dy = anchors[i].cy - by;
      const double d2 = dx * dx + dy * dy;
      if ((!bestFromRemaining && inRem) || d2 < bestDist2) {
        bestIdx = static_cast<int>(i);
        bestDist2 = d2;
        bestFromRemaining = inRem;
      }
    }

    if (bestIdx >= 0) {
      auto& ac = anchors[static_cast<size_t>(bestIdx)];
      assign[b] = {ac.r, ac.c};
      const size_t pos = ac.remaining.find(t);
      if (pos != std::string::npos) ac.remaining.erase(pos, t.size());
    }
  }

  // Second pass: recognize fused multi-column OCR boxes (e.g. "5 6 7" or CJK/code "0101水田")
  // that were cleanly split across consecutive cells in the same row. Without this,
  // splitting a fused OCR box across physical column rules is falsely penalized as
  // unmatched even though 100% of its characters are preserved in reading order.
  if (allowSplitMultiColBox)
  for (size_t b : order) {
    if (assign[b].first >= 0) continue;
    const std::string t = stripWs(ocrBoxes[b].text);
    if (t.size() < 2) continue;
    const double bx = 0.5 * (ocrBoxes[b].rect.x1 + ocrBoxes[b].rect.x2);
    const double by = 0.5 * (ocrBoxes[b].rect.y1 + ocrBoxes[b].rect.y2);

    int bestR = -1, bestC = -1;
    double bestDist2 = std::numeric_limits<double>::infinity();
    for (int r = 0; r < R; ++r) {
      std::string rowNorm;
      std::vector<std::pair<size_t, int>> segStartCol;
      for (int c = 0; c < C; ++c) {
        if (hasSpans && res.spans[static_cast<size_t>(r)][static_cast<size_t>(c)].anchorRow >= 0)
          continue;
        const std::string cn = stripWs(res.grid[static_cast<size_t>(r)][static_cast<size_t>(c)]);
        if (cn.empty()) continue;
        segStartCol.push_back({rowNorm.size(), c});
        rowNorm += cn;
      }
      if (segStartCol.size() < 2) continue;
      const size_t pos = rowNorm.find(t);
      if (pos == std::string::npos) continue;
      bool startsAtCell = false;
      int matchCol = segStartCol.front().second;
      for (const auto& sc : segStartCol) {
        if (sc.first == pos) {
          startsAtCell = true;
          matchCol = sc.second;
          break;
        }
      }
      if (!startsAtCell) continue;
      const double rcy = 0.5 * (rowEdges[static_cast<size_t>(r)] + rowEdges[static_cast<size_t>(r + 1)]);
      const double ccx = 0.5 * (colEdges[static_cast<size_t>(matchCol)] + colEdges[static_cast<size_t>(matchCol + 1)]);
      const double dx = ccx - bx;
      const double dy = rcy - by;
      const double d2 = dx * dx + dy * dy;
      if (d2 < bestDist2) {
        bestDist2 = d2;
        bestR = r;
        bestC = matchCol;
      }
    }
    if (bestR >= 0) {
      assign[b] = {bestR, bestC};
    }
  }
  return assign;
}

}  // namespace detail

inline TableEvidenceReport evaluateTableEvidence(
    const TableResult& res, const std::vector<OcrBox>& ocrBoxes,
    const cv::Mat& hMask, const cv::Mat& vMask, int imgW, int imgH,
    bool allowSplitMultiColBox = false) {
  TableEvidenceReport ev;
  ev.rows = static_cast<int>(res.grid.size());
  ev.cols = (ev.rows > 0) ? static_cast<int>(res.grid[0].size()) : 0;
  if (ev.rows <= 0 || ev.cols <= 0) return ev;

  const int R = ev.rows;
  const int C = ev.cols;
  const bool hasSpans = static_cast<int>(res.spans.size()) == R &&
                        static_cast<int>(res.spans[0].size()) == C;

  // Basic cell / row / char counts.
  int firstPopRow = -1, lastPopRow = -1;
  const int sparseCap = std::max(1, C / 3);
  for (int r = 0; r < R; ++r) {
    int rowCells = 0;
    for (int c = 0; c < C; ++c) {
      const std::string& cellText = res.grid[static_cast<size_t>(r)][static_cast<size_t>(c)];
      if (!cellText.empty()) {
        ++ev.nonEmptyCells;
        ++rowCells;
        for (unsigned char ch : cellText) {
          if (ch > ' ') ++ev.totalChars;
        }
      }
    }
    if (rowCells > 0) {
      ++ev.nonEmptyRows;
      if (firstPopRow < 0) firstPopRow = r;
      lastPopRow = r;
      if (rowCells <= sparseCap) ++ev.sparseRows;
    } else {
      ++ev.totalBlankRows;
    }
  }
  if (firstPopRow >= 0) {
    ev.interiorBlankRows = (lastPopRow - firstPopRow + 1) - ev.nonEmptyRows;
  }
  if (hasSpans) {
    for (int r = 0; r < R; ++r) {
      for (int c = 0; c < C; ++c) {
        const auto& sp = res.spans[static_cast<size_t>(r)][static_cast<size_t>(c)];
        if (sp.anchorRow < 0 && (sp.rowspan > 1 || sp.colspan > 1)) {
          ++ev.mergeCount;
        }
      }
    }
  }

  // Median OCR box height for scale-invariant geometric tolerances.
  std::vector<double> heights;
  heights.reserve(ocrBoxes.size());
  for (const auto& b : ocrBoxes) {
    const std::string stripped = detail::stripWs(b.text);
    if (stripped.empty()) continue;
    ++ev.totalNonEmptyOcr;
    ev.ocrTotalChars += static_cast<int>(stripped.size());
    heights.push_back(std::max(1.0, b.rect.y2 - b.rect.y1));
  }
  const double medH = detail::medianOr(heights, 12.0);

  // Align OCR boxes to anchor cells.
  const auto assign = detail::alignOcrBoxesToGrid(res, ocrBoxes, imgW, imgH, allowSplitMultiColBox);
  std::vector<std::vector<std::vector<int>>> cellMembers(
      static_cast<size_t>(R), std::vector<std::vector<int>>(static_cast<size_t>(C)));
  for (size_t b = 0; b < ocrBoxes.size(); ++b) {
    if (detail::stripWs(ocrBoxes[b].text).empty()) continue;
    const auto [r, c] = assign[b];
    if (r >= 0 && r < R && c >= 0 && c < C) {
      ++ev.matchedOcrBoxes;
      cellMembers[static_cast<size_t>(r)][static_cast<size_t>(c)].push_back(static_cast<int>(b));
    } else {
      ++ev.unmatchedOcrBoxes;
    }
  }

  // 1. Cross-rule cell merges (only when valid horizontal/vertical rule masks are present).
  if (!hMask.empty() && !vMask.empty() && hMask.rows == imgH && hMask.cols == imgW &&
      vMask.rows == imgH && vMask.cols == imgW) {
    std::vector<int> rowProj(static_cast<size_t>(imgH), 0);
    std::vector<int> colProj(static_cast<size_t>(imgW), 0);
    for (int y = 0; y < imgH; ++y) rowProj[static_cast<size_t>(y)] = cv::countNonZero(hMask.row(y));
    for (int x = 0; x < imgW; ++x) colProj[static_cast<size_t>(x)] = cv::countNonZero(vMask.col(x));

    int yFirst = -1, yLast = -1, xFirst = -1, xLast = -1;
    for (int y = 0; y < imgH; ++y) {
      if (rowProj[static_cast<size_t>(y)] >= imgW / 4) {
        if (yFirst < 0) yFirst = y;
        yLast = y;
      }
    }
    for (int x = 0; x < imgW; ++x) {
      if (colProj[static_cast<size_t>(x)] >= imgH / 4) {
        if (xFirst < 0) xFirst = x;
        xLast = x;
      }
    }
    const int effW = (xFirst >= 0) ? (xLast - xFirst + 1) : 0;
    const int effH = (yFirst >= 0) ? (yLast - yFirst + 1) : 0;

    if (effW >= 40 && effH >= 20) {
      const int minGlobalH = std::max(24, static_cast<int>(effW * 0.25));
      const int minGlobalV = std::max(24, static_cast<int>(std::lround(medH * 1.4)));

      auto hasRealHorizontalRuleBetween = [&](const OcrBox& topBox, const OcrBox& botBox) -> bool {
        const int yStart = std::clamp(static_cast<int>(std::floor(topBox.rect.y2)) - 2, 0, imgH - 1);
        const int yEnd = std::clamp(static_cast<int>(std::ceil(botBox.rect.y1)) + 2, 0, imgH - 1);
        if (yEnd < yStart) return false;
        int x0 = static_cast<int>(std::floor(std::min(topBox.rect.x1, botBox.rect.x1)));
        int x1 = static_cast<int>(std::ceil(std::max(topBox.rect.x2, botBox.rect.x2)));
        if (x1 - x0 < 24) {
          const int pad = (24 - (x1 - x0) + 1) / 2;
          x0 -= pad;
          x1 += pad;
        }
        x0 = std::clamp(x0, 0, imgW - 1);
        x1 = std::clamp(x1, x0 + 1, imgW);
        const int spanX = x1 - x0;
        if (spanX < 12) return false;

        for (int y = yStart; y <= yEnd; ++y) {
          int globalBest = rowProj[static_cast<size_t>(y)];
          if (y > 0) globalBest = std::max(globalBest, rowProj[static_cast<size_t>(y - 1)]);
          if (y + 1 < imgH) globalBest = std::max(globalBest, rowProj[static_cast<size_t>(y + 1)]);
          if (globalBest < minGlobalH) continue;

          int hits = 0;
          const int ry0 = std::max(0, y - 1);
          const int ry1 = std::min(imgH - 1, y + 1);
          for (int x = x0; x < x1; ++x) {
            bool on = false;
            for (int ry = ry0; ry <= ry1; ++ry) {
              if (hMask.at<uchar>(ry, x)) {
                on = true;
                break;
              }
            }
            if (on) ++hits;
          }
          if (static_cast<double>(hits) / static_cast<double>(spanX) >= 0.75) return true;
        }
        return false;
      };

      auto hasRealVerticalRuleBetween = [&](const OcrBox& leftBox, const OcrBox& rightBox) -> bool {
        const int xStart = std::clamp(static_cast<int>(std::floor(leftBox.rect.x2)) - 2, 0, imgW - 1);
        const int xEnd = std::clamp(static_cast<int>(std::ceil(rightBox.rect.x1)) + 2, 0, imgW - 1);
        if (xEnd < xStart) return false;
        const int y0 = std::clamp(static_cast<int>(std::floor(std::min(leftBox.rect.y1, rightBox.rect.y1))),
                                  0, imgH - 1);
        const int y1 = std::clamp(static_cast<int>(std::ceil(std::max(leftBox.rect.y2, rightBox.rect.y2))),
                                  y0 + 1, imgH);
        const int spanY = y1 - y0;
        if (spanY < 8) return false;

        for (int x = xStart; x <= xEnd; ++x) {
          int globalBest = colProj[static_cast<size_t>(x)];
          if (x > 0) globalBest = std::max(globalBest, colProj[static_cast<size_t>(x - 1)]);
          if (x + 1 < imgW) globalBest = std::max(globalBest, colProj[static_cast<size_t>(x + 1)]);
          if (globalBest < minGlobalV) continue;

          int hits = 0;
          const int rx0 = std::max(0, x - 1);
          const int rx1 = std::min(imgW - 1, x + 1);
          for (int y = y0; y < y1; ++y) {
            const uchar* vp = vMask.ptr<uchar>(y);
            bool on = false;
            for (int rx = rx0; rx <= rx1; ++rx) {
              if (vp[rx]) {
                on = true;
                break;
              }
            }
            if (on) ++hits;
          }
          if (static_cast<double>(hits) / static_cast<double>(spanY) >= 0.80) return true;
        }
        return false;
      };

      for (int r = 0; r < R; ++r) {
        for (int c = 0; c < C; ++c) {
          auto& mem = cellMembers[static_cast<size_t>(r)][static_cast<size_t>(c)];
          if (mem.size() < 2) continue;

          // Sort by vertical center to test consecutive vertical layers inside this cell.
          std::vector<int> byY = mem;
          std::sort(byY.begin(), byY.end(), [&](int a, int b) {
            const double cya = 0.5 * (ocrBoxes[static_cast<size_t>(a)].rect.y1 +
                                      ocrBoxes[static_cast<size_t>(a)].rect.y2);
            const double cyb = 0.5 * (ocrBoxes[static_cast<size_t>(b)].rect.y1 +
                                      ocrBoxes[static_cast<size_t>(b)].rect.y2);
            return cya < cyb;
          });
          for (size_t i = 0; i + 1 < byY.size(); ++i) {
            const OcrBox& topB = ocrBoxes[static_cast<size_t>(byY[i])];
            const OcrBox& botB = ocrBoxes[static_cast<size_t>(byY[i + 1])];
            const double cya = 0.5 * (topB.rect.y1 + topB.rect.y2);
            const double cyb = 0.5 * (botB.rect.y1 + botB.rect.y2);
            if (cyb - cya < medH * 0.65) continue;
            if (hasRealHorizontalRuleBetween(topB, botB)) ++ev.crossRuleCellMerges;
          }

          // Sort by horizontal center to test same-line pairs separated by a vertical rule.
          std::vector<int> byX = mem;
          std::sort(byX.begin(), byX.end(), [&](int a, int b) {
            const double cxa = 0.5 * (ocrBoxes[static_cast<size_t>(a)].rect.x1 +
                                      ocrBoxes[static_cast<size_t>(a)].rect.x2);
            const double cxb = 0.5 * (ocrBoxes[static_cast<size_t>(b)].rect.x1 +
                                      ocrBoxes[static_cast<size_t>(b)].rect.x2);
            return cxa < cxb;
          });
          for (size_t i = 0; i + 1 < byX.size(); ++i) {
            const OcrBox& leftB = ocrBoxes[static_cast<size_t>(byX[i])];
            const OcrBox& rightB = ocrBoxes[static_cast<size_t>(byX[i + 1])];
            const double yOv = std::min(leftB.rect.y2, rightB.rect.y2) -
                               std::max(leftB.rect.y1, rightB.rect.y1);
            const double minH = std::min(leftB.rect.y2 - leftB.rect.y1,
                                         rightB.rect.y2 - rightB.rect.y1);
            if (minH <= 0.0 || yOv < 0.45 * minH) continue;
            if (leftB.rect.x2 > rightB.rect.x1 + 4.0) continue;
            if (hasRealVerticalRuleBetween(leftB, rightB)) ++ev.crossRuleCellMerges;
          }
        }
      }
    }
  }

  // 2. Spatial-topological order violations (row/column misalignment).
  std::vector<double> rowMedY(static_cast<size_t>(R), -1.0);
  const double rowSepTol = std::max(8.0, medH * 0.85);
  const double colInvTol = std::max(8.0, medH * 0.60);

  for (int r = 0; r < R; ++r) {
    struct ColGeom {
      int c = 0;
      double minY = 1e18;
      double maxY = -1e18;
      double meanCx = 0.0;
    };
    std::vector<ColGeom> rowCols;
    std::vector<double> rowYs;

    for (int c = 0; c < C; ++c) {
      if (hasSpans) {
        const auto& sp = res.spans[static_cast<size_t>(r)][static_cast<size_t>(c)];
        if (sp.anchorRow >= 0 || sp.rowspan > 1) continue;
      }
      const auto& mem = cellMembers[static_cast<size_t>(r)][static_cast<size_t>(c)];
      if (mem.empty()) continue;
      ColGeom cg;
      cg.c = c;
      for (int bi : mem) {
        const auto& rect = ocrBoxes[static_cast<size_t>(bi)].rect;
        cg.minY = std::min(cg.minY, rect.y1);
        cg.maxY = std::max(cg.maxY, rect.y2);
        cg.meanCx += 0.5 * (rect.x1 + rect.x2);
        rowYs.push_back(0.5 * (rect.y1 + rect.y2));
      }
      cg.meanCx /= static_cast<double>(mem.size());
      rowCols.push_back(cg);
    }

    if (!rowYs.empty()) rowMedY[static_cast<size_t>(r)] = detail::medianOr(rowYs, -1.0);

    // Detect collapsed/crammed multi-line rows: >=2 non-rowspanning columns in the same
    // logical row each hold >=3 vertically stacked OCR lines spanning > 2.5 * medH.
    // Normal wrapped single-column paragraph tables have at most 1 tall column per row,
    // whereas row-collapsed tables (e.g. semi-wired academic tables) stack multiple rows
    // across several columns simultaneously.
    int tallMultiLineCols = 0;
    for (int c = 0; c < C; ++c) {
      if (hasSpans) {
        const auto& sp = res.spans[static_cast<size_t>(r)][static_cast<size_t>(c)];
        if (sp.anchorRow >= 0 || sp.rowspan > 1) continue;
      }
      const auto& mem = cellMembers[static_cast<size_t>(r)][static_cast<size_t>(c)];
      if (mem.size() < 3) continue;
      std::vector<double> cys;
      cys.reserve(mem.size());
      for (int bi : mem) {
        const auto& rect = ocrBoxes[static_cast<size_t>(bi)].rect;
        cys.push_back(0.5 * (rect.y1 + rect.y2));
      }
      std::sort(cys.begin(), cys.end());
      if (cys.back() - cys.front() <= medH * 2.5) continue;
      int distinctLines = 1;
      double lastY = cys.front();
      for (size_t i = 1; i < cys.size(); ++i) {
        if (cys[i] - lastY > medH * 0.70) {
          ++distinctLines;
          lastY = cys[i];
        }
      }
      if (distinctLines >= 3) ++tallMultiLineCols;
    }
    if (tallMultiLineCols >= 2) ++ev.crammedMultiLineRows;

    // Same logical row, two different columns vertically disjoint by > rowSepTol.
    bool rowHasVerticalSplit = false;
    for (size_t i = 0; i < rowCols.size(); ++i) {
      for (size_t j = i + 1; j < rowCols.size(); ++j) {
        if (!rowHasVerticalSplit) {
          const double gap = std::max(rowCols[j].minY - rowCols[i].maxY,
                                      rowCols[i].minY - rowCols[j].maxY);
          if (gap > rowSepTol) {
            ++ev.spatialOrderViolations;
            rowHasVerticalSplit = true;
          }
        }
        // Column order inversion within the same row (c_i < c_j but cx_i > cx_j).
        if (rowCols[i].meanCx > rowCols[j].meanCx + colInvTol) {
          ++ev.spatialOrderViolations;
        }
      }
    }
  }

  // Row order inversion across consecutive populated non-rowspanning rows.
  int prevR = -1;
  for (int r = 0; r < R; ++r) {
    if (rowMedY[static_cast<size_t>(r)] < 0.0) continue;
    if (prevR >= 0 &&
        rowMedY[static_cast<size_t>(prevR)] > rowMedY[static_cast<size_t>(r)] + rowSepTol) {
      ++ev.spatialOrderViolations;
    }
    prevR = r;
  }

  return ev;
}

// Decides whether a full-resolution CV wired grid candidate strictly improves over the
// neural candidate based on physical evidence, preserving Model-First parity when the
// neural result has zero physical defects.
inline bool shouldPreferCvCandidate(const TableEvidenceReport& neuralEv,
                                    const TableEvidenceReport& cvEv, int ocrRows,
                                    bool allowRowReduction, int outerDenseRows) {
  if (cvEv.rows < 2 || cvEv.cols < 2) return false;

  const int gainedRows = cvEv.rows - neuralEv.rows;
  const int gainedCols = cvEv.cols - neuralEv.cols;
  // Cap baseline character count at actual OCR total so duplicated text inside
  // overlapping/collapsed neural cells cannot make a clean non-duplicating CV grid fail.
  const int refChars = (neuralEv.ocrTotalChars > 0)
                           ? std::min(neuralEv.totalChars, neuralEv.ocrTotalChars)
                           : neuralEv.totalChars;
  const bool isRowReduction = allowRowReduction && gainedRows <= -2;
  const bool fixesCrossRuleOverSplit =
      neuralEv.crossRuleCellMerges >= 2 && cvEv.crossRuleCellMerges == 0 &&
      cvEv.cols == neuralEv.cols && cvEv.rows >= 2 && cvEv.rows < neuralEv.rows &&
      cvEv.crammedMultiLineRows <= neuralEv.crammedMultiLineRows &&
      cvEv.energy() <= neuralEv.energy() * 0.60 &&
      cvEv.totalChars >= static_cast<int>(refChars * 0.98) &&
      (neuralEv.matchedOcrBoxes == 0 ||
       cvEv.matchedOcrBoxes >= static_cast<int>(neuralEv.matchedOcrBoxes * 0.95));

  const double eNeural = neuralEv.energy();
  const double eCv = cvEv.energy();

  // Fillable/sparse wired grids (e.g. habit trackers, schedules, blank-entry forms):
  // genuine blank rows inside the physical grid are expected, whereas neural structure
  // models collapse columns and scramble spatial order. Allow CV blank rows when neural
  // has severe structural collapse and CV cuts energy >= 40% while unlocking significantly
  // more populated cells — but never when CV drops columns and explodes rows (> 1.5x OCR
  // rows, e.g. horizontal paper-grain texture stripes falsely slicing every row in half).
  const double eCvStruct = eCv - 3.0 * static_cast<double>(cvEv.interiorBlankRows);
  const bool severeSparseWiredRecovery =
      (neuralEv.spatialOrderViolations >= 4 || neuralEv.crossRuleCellMerges >= 4) &&
      eCv < eNeural - 1e-6 &&
      eCvStruct <= eNeural * 0.65 &&
      cvEv.spatialOrderViolations < neuralEv.spatialOrderViolations &&
      cvEv.cols >= neuralEv.cols &&
      (cvEv.rows <= std::max(neuralEv.rows + 4, static_cast<int>(ocrRows * 1.5 + 2)) ||
       cvEv.cols >= neuralEv.cols + 3) &&
      cvEv.nonEmptyCells >= neuralEv.nonEmptyCells + 4;

  // Hard fidelity guardrails: never drop significant OCR text or invent interior blank rows.
  if (neuralEv.matchedOcrBoxes > 0 &&
      cvEv.matchedOcrBoxes < static_cast<int>(neuralEv.matchedOcrBoxes * 0.95)) {
    return false;
  }
  const double charKeepRatio = isRowReduction ? 0.98 : 0.95;
  if (refChars > 0 &&
      cvEv.totalChars < static_cast<int>(refChars * charKeepRatio)) {
    return false;
  }
  if (!severeSparseWiredRecovery && cvEv.interiorBlankRows > neuralEv.interiorBlankRows) {
    return false;
  }
  if (!isRowReduction && !fixesCrossRuleOverSplit && neuralEv.nonEmptyCells > 0 &&
      cvEv.nonEmptyCells < static_cast<int>(neuralEv.nonEmptyCells * 0.85)) {
    return false;
  }

  // Guard against over-splitting wrapped multi-line paragraphs into sparse continuation rows.
  if (!isRowReduction && !severeSparseWiredRecovery && gainedRows >= 2) {
    if (cvEv.interiorBlankRows > 0) return false;
    if (cvEv.rows < static_cast<int>(ocrRows * 0.85) ||
        cvEv.rows > static_cast<int>(ocrRows * 1.5 + 4)) {
      return false;
    }
    if (gainedCols <= 0 && neuralEv.nonEmptyCells > 0 &&
        cvEv.nonEmptyCells < neuralEv.nonEmptyCells + gainedRows * std::max(2, cvEv.cols / 3)) {
      return false;
    }
  }

  if (isRowReduction) {
    if (gainedCols < 0) return false;
    if (outerDenseRows > 0 && cvEv.rows < outerDenseRows) return false;
    return eCv <= eNeural + 1e-6;
  }

  // Primary rule: strictly lower physical-violation energy.
  if (eCv < eNeural - 1e-6) {
    // When neural has hard structural violations (cross-rule merges or spatial order errors),
    // accept CV as long as it reduces energy and keeps all text (never crushing cells).
    if (fixesCrossRuleOverSplit || severeSparseWiredRecovery) return true;
    if (neuralEv.crossRuleCellMerges > 0 || neuralEv.spatialOrderViolations > 0) {
      const bool severeNeuralCollapse =
          (neuralEv.crossRuleCellMerges >= 2 || neuralEv.spatialOrderViolations >= 2) &&
          eCv <= eNeural * 0.50 &&
          cvEv.crossRuleCellMerges <= neuralEv.crossRuleCellMerges;
      const bool boxesOk = severeNeuralCollapse || cvEv.matchedOcrBoxes >= neuralEv.matchedOcrBoxes;
      return boxesOk && cvEv.totalChars >= static_cast<int>(refChars * 0.95);
    }
    // Otherwise (only unmatched boxes or interior blank rows), require equal or finer cells.
    return cvEv.matchedOcrBoxes >= neuralEv.matchedOcrBoxes &&
           cvEv.nonEmptyCells >= neuralEv.nonEmptyCells;
  }

  // Secondary rule: large row/column recovery on dense tables without increasing violations.
  if ((gainedRows >= 2 || gainedCols >= 2) && eCv <= eNeural + 1e-6) {
    if (gainedCols >= 2 && gainedRows < 0 && cvEv.rows < neuralEv.rows - 1) return false;
    // When neural is already defect-free, adding rows or columns without recovering
    // materially more populated cells (> 1 per gained row/col) indicates wrapped-line
    // or phantom-rule over-splitting rather than genuine structure recovery.
    if (eNeural <= 1e-6) {
      if (gainedCols <= 0 && gainedRows >= 2 &&
          cvEv.nonEmptyCells <= neuralEv.nonEmptyCells + gainedRows) {
        return false;
      }
      if (gainedRows <= 0 && gainedCols >= 2 &&
          cvEv.nonEmptyCells <= neuralEv.nonEmptyCells + gainedCols) {
        return false;
      }
    }
    return true;
  }

  return false;
}

// Dual-gate low-false-positive router deciding whether a `self` table result should
// escalate to the local MinerU2.5-Pro 1.2B VLM fallback.
// Guardrail: refuses huge/ultra-dense sheets where a 1.2B VLM context window tends to
// truncate or repeat rows. Clean digital office tables stay at 0% escalation overhead.
inline VlmRouteDecision decideVlmEscalation(const TableEvidenceReport& ev, int ocrRows,
                                            int nonEmptyRec, int lowConfRec, double meanRecScore,
                                            bool isStrongWired, int imgW, int imgH) {
  VlmRouteDecision d;
  if (ev.rows <= 0 || ev.cols <= 0) return d;

  // Context-budget guardrail: single-shot 1.2B VLM handles up to 45 rows / 260 boxes / 2600 px;
  // larger anomalous tables up to 180 rows / 24 cols / 9000 px route through horizontal row-band VLM.
  const bool exceedsSingleShot =
      (nonEmptyRec > 260 || ev.rows > 45 || std::max(imgW, imgH) > 2600);
  if (exceedsSingleShot) {
    const bool canBandVlm =
        (ev.rows <= 180 && ev.cols <= 24 && imgW <= 2800 && imgH <= 9000 &&
         nonEmptyRec <= 1200);
    if (!canBandVlm) return d;
    d.banded = true;
  }

  // Tier A: Severe OCR recognition degradation (heavy blur, shadow, handwriting).
  const double lowConfRatio =
      nonEmptyRec > 0 ? static_cast<double>(lowConfRec) / static_cast<double>(nonEmptyRec) : 0.0;
  if (nonEmptyRec >= 8 &&
      (meanRecScore < 0.84 || (lowConfRec >= 6 && lowConfRatio >= 0.35))) {
    d.shouldEscalate = true;
    d.tier = "tier_a_ocr";
    d.reason = "low_ocr_confidence";
    return d;
  }

  // Tier B: Hard physical-evidence violations (cross-rule merges, spatial inversions,
  // or >28% OCR boxes dropped from the final table grid).
  if (ev.crossRuleCellMerges >= 2 || ev.spatialOrderViolations >= 2 ||
      (ev.totalNonEmptyOcr >= 12 && ev.ocrMatchRatio() < 0.72)) {
    d.shouldEscalate = true;
    d.tier = "tier_b_physical";
    d.reason = "physical_evidence_violation";
    return d;
  }

  // Tier C: Extreme topological anomalies on wireless / semi-wired / unknown tables
  // (severe blank-row flooding, multi-column row collapse, or catastrophic row explosion).
  const bool rowExplode = (ocrRows >= 2 && ev.rows > std::max(15, static_cast<int>(ocrRows * 2.2)));
  const bool rowCollapse = (ocrRows >= 8 && ev.rows < static_cast<int>(ocrRows * 0.45));
  const bool blankFlood = (ev.rows >= 6 && ev.blankRowRatio() >= 0.30);
  const bool multiColCrammed = (ocrRows >= 8 && ev.crammedRowRatio() >= 0.50);
  if (!isStrongWired && (blankFlood || multiColCrammed || rowExplode || rowCollapse)) {
    d.shouldEscalate = true;
    d.tier = "tier_c_topology";
    d.reason = blankFlood ? "blank_row_flood"
                          : (multiColCrammed ? "crammed_row_collapse"
                                             : (rowExplode ? "row_explode" : "row_collapse"));
    return d;
  }

  d.banded = false;
  return d;
}

// Bidirectional physical-evidence arbiter between the `self` result and a VLM fallback
// candidate: rejects truncated, hallucinated, or structurally worse VLM outputs.
inline bool shouldAcceptVlmCandidate(const TableEvidenceReport& selfEv,
                                     const TableEvidenceReport& vlmEv, const char* tier) {
  if (vlmEv.rows <= 0 || vlmEv.cols <= 0 || vlmEv.totalChars <= 0) return false;

  const bool isTierA = (tier && std::string(tier) == "tier_a_ocr");
  const double minCharRatio = isTierA ? 0.75 : 0.85;
  const bool gridFootprintConsistent =
      std::abs(vlmEv.rows - selfEv.rows) <= std::max(2, selfEv.rows / 3) &&
      std::abs(vlmEv.cols - selfEv.cols) <= std::max(2, selfEv.cols / 3);
  if (selfEv.totalChars > 0) {
    if (vlmEv.totalChars < static_cast<int>(selfEv.totalChars * minCharRatio)) return false;
    // On Tier-A severe OCR degradation (blur/low-res where PP-OCR drops >50% of glyphs),
    // VLM legitimately recovers 1.5x-2.8x as many characters as PP-OCR while matching the
    // table's row/col footprint. Still cap at 2.8x to reject runaway hallucination loops.
    const double maxCharMult = (isTierA && gridFootprintConsistent) ? 2.80 : 1.45;
    const int maxAllowedChars =
        std::max(selfEv.totalChars + (isTierA ? 120 : 24),
                 static_cast<int>(selfEv.totalChars * maxCharMult));
    if (vlmEv.totalChars > maxAllowedChars) return false;
  }

  if (isTierA) {
    if (vlmEv.blankRowRatio() > std::max(0.25, selfEv.blankRowRatio() + 0.10)) return false;
    // In Tier-A OCR degradation, PP-OCR itself produced low-confidence garbled tokens
    // ("EUE", "225", "1") that falsely substring-match wrong VLM cells and inflate
    // vlmEv.spatialOrderViolations. Accept VLM when it keeps spatial order, or matches
    // the exact table (rows, cols) with clean cell density & >=95% of self's char count,
    // or recovers >=1.25x characters with consistent footprint and near-zero blank rows.
    if (vlmEv.spatialOrderViolations <= selfEv.spatialOrderViolations) return true;
    const bool exactGridClean =
        vlmEv.rows == selfEv.rows && vlmEv.cols == selfEv.cols &&
        vlmEv.blankRowRatio() <= std::max(0.10, selfEv.blankRowRatio()) &&
        vlmEv.nonEmptyCells >= static_cast<int>(selfEv.nonEmptyCells * 0.85) &&
        vlmEv.totalChars >= static_cast<int>(selfEv.totalChars * 0.95);
    return exactGridClean ||
           (gridFootprintConsistent &&
            vlmEv.blankRowRatio() <= 0.15 &&
            vlmEv.totalChars >= static_cast<int>(selfEv.totalChars * 1.25));
  }

  // Structural escalation (Tier B / Tier C): VLM must demonstrably reduce defects.
  if (vlmEv.energy() < selfEv.energy() * 0.75 - 1e-6) return true;
  if (vlmEv.blankRowRatio() + 0.15 < selfEv.blankRowRatio() &&
      vlmEv.energy() <= selfEv.energy() + 1e-6) {
    return true;
  }
  if (vlmEv.ocrMatchRatio() > selfEv.ocrMatchRatio() + 0.10 &&
      vlmEv.energy() <= selfEv.energy() + 1e-6) {
    return true;
  }
  if (vlmEv.crammedMultiLineRows < selfEv.crammedMultiLineRows &&
      vlmEv.rows > selfEv.rows && vlmEv.energy() <= selfEv.energy() + 1e-6) {
    return true;
  }
  return false;
}

}  // namespace table_scorer
}  // namespace tr
