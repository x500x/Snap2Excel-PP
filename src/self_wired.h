#pragma once

// SelfDeveloped wired-table recovery for extreme-aspect / complex merged wired tables.
// Strictly decoupled from MinerU (`mineru_table.h/.cpp` remains unmodified upstream logic).
// Reuses only read-only data types & pure HTML/logic utilities from `mineru_table.h` and
// grid-mask primitives from `wired_grid.h`.

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <regex>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "mineru_table.h"
#include "wired_grid.h"

namespace tr {
namespace self_wired {

namespace detail {

inline std::string trimSpaces(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

inline uint32_t decodeUtf8At(const std::string& s, size_t pos, size_t* nextPos) {
  const unsigned char b0 = static_cast<unsigned char>(s[pos]);
  if (b0 < 0x80) {
    *nextPos = pos + 1;
    return b0;
  }
  if ((b0 & 0xE0) == 0xC0 && pos + 1 < s.size()) {
    *nextPos = pos + 2;
    return ((b0 & 0x1F) << 6) | (static_cast<unsigned char>(s[pos + 1]) & 0x3F);
  }
  if ((b0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
    *nextPos = pos + 3;
    return ((b0 & 0x0F) << 12) |
           ((static_cast<unsigned char>(s[pos + 1]) & 0x3F) << 6) |
           (static_cast<unsigned char>(s[pos + 2]) & 0x3F);
  }
  if ((b0 & 0xF8) == 0xF0 && pos + 3 < s.size()) {
    *nextPos = pos + 4;
    return ((b0 & 0x07) << 18) |
           ((static_cast<unsigned char>(s[pos + 1]) & 0x3F) << 12) |
           ((static_cast<unsigned char>(s[pos + 2]) & 0x3F) << 6) |
           (static_cast<unsigned char>(s[pos + 3]) & 0x3F);
  }
  *nextPos = pos + 1;
  return b0;
}

inline std::vector<uint32_t> toCodepoints(const std::string& s) {
  std::vector<uint32_t> out;
  size_t pos = 0;
  while (pos < s.size()) {
    size_t np = pos;
    out.push_back(decodeUtf8At(s, pos, &np));
    pos = np;
  }
  return out;
}

inline std::string fromCodepoints(const std::vector<uint32_t>& cps, size_t start, size_t end) {
  std::string out;
  for (size_t i = start; i < end && i < cps.size(); ++i) {
    const uint32_t cp = cps[i];
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }
  return out;
}

inline double charVisualWeight(uint32_t cp) {
  if (cp == ' ' || cp == '\t') return 0.35;
  if (cp >= 0x4E00 && cp <= 0x9FFF) return 1.0;
  if (cp >= 0x3000 && cp <= 0x303F) return 1.0;
  if (cp >= 0xFF00 && cp <= 0xFFEF) return 1.0;
  return 0.55;
}

inline mineru::Rect4 quadToRect02(const mineru::Poly4x2& q) {
  return {q[0][0], q[0][1], q[2][0], q[2][1]};
}

inline mineru::Poly4x2 rectToQuad(const mineru::Rect4& r) {
  return {{{r[0], r[1]}, {r[2], r[1]}, {r[2], r[3]}, {r[0], r[3]}}};
}

inline mineru::Rect4 intersectBox(const mineru::Rect4& box1, const mineru::Rect4& box2) {
  double x0 = std::max(box1[0], box2[0]);
  double y0 = std::max(box1[1], box2[1]);
  double x1 = std::min(box1[2], box2[2]);
  double y1 = std::min(box1[3], box2[3]);
  if (x1 <= x0) {
    x0 = box2[0];
    x1 = box2[2];
  }
  if (y1 <= y0) {
    y0 = box1[1];
    y1 = box1[3];
  }
  return {x0, y0, x1, y1};
}

inline mineru::OcrItem makeSplitOcrItem(const mineru::OcrItem& orig, const mineru::Rect4& bbox,
                                        const std::string& text) {
  mineru::OcrItem item = orig;
  item.quad = rectToQuad(bbox);
  item.rect = bbox;
  item.text = text;
  return item;
}

inline std::vector<std::string> extractCellTokens(const std::string& text, size_t cellCount) {
  const std::string stripped = trimSpaces(text);
  if (stripped.empty()) return {};
  std::vector<std::string> tokens;
  size_t pos = 0;
  static const std::regex kTokenRe(
      R"(^\d{4}[-/]\d{1,2}[-/]\d{1,2}|^[-+]?\d{1,3}(?:,\d{3})+(?:\.\d{2})?%?|^[-+]?\d+(?:\.\d+)?%?|[A-Za-z]+)");
  while (pos < stripped.size()) {
    if (std::isspace(static_cast<unsigned char>(stripped[pos]))) {
      ++pos;
      continue;
    }
    size_t nextPos = pos;
    uint32_t cp = decodeUtf8At(stripped, pos, &nextPos);
    if (cp >= 0x4E00 && cp <= 0x9FFF) {
      size_t start = pos;
      pos = nextPos;
      while (pos < stripped.size()) {
        size_t np = pos;
        uint32_t c2 = decodeUtf8At(stripped, pos, &np);
        if (c2 < 0x4E00 || c2 > 0x9FFF) break;
        pos = np;
      }
      tokens.push_back(stripped.substr(start, pos - start));
      continue;
    }
    std::smatch m;
    if (std::regex_search(stripped.begin() + static_cast<std::ptrdiff_t>(pos), stripped.end(), m,
                          kTokenRe, std::regex_constants::match_continuous)) {
      tokens.push_back(m.str(0));
      pos += static_cast<size_t>(m.length(0));
      continue;
    }
    return {};
  }
  if (tokens.size() != cellCount) return {};
  return tokens;
}

inline std::vector<std::string> splitTextByCellBoundaries(
    const std::string& text, const mineru::Rect4& ocrBox,
    const std::vector<mineru::Rect4>& candidateBoxes) {
  const std::string stripped = trimSpaces(text);
  const auto cps = toCodepoints(stripped);
  if (cps.size() < candidateBoxes.size()) return {};
  const double ocrWidth = ocrBox[2] - ocrBox[0];
  if (ocrWidth <= 0.0) return {};

  std::vector<double> weights;
  weights.reserve(cps.size());
  double totalWeight = 0.0;
  for (uint32_t cp : cps) {
    double w = charVisualWeight(cp);
    weights.push_back(w);
    totalWeight += w;
  }
  if (totalWeight <= 0.0) return {};

  std::vector<double> cumWeights(cps.size(), 0.0);
  double acc = 0.0;
  for (size_t i = 0; i < cps.size(); ++i) {
    acc += weights[i];
    cumWeights[i] = acc;
  }

  std::vector<size_t> splitIndices;
  std::vector<double> splitBoundaries;
  size_t previousIdx = 0;
  for (size_t k = 0; k + 1 < candidateBoxes.size(); ++k) {
    const double boundaryX = (candidateBoxes[k][2] + candidateBoxes[k + 1][0]) * 0.5;
    const double ratio = std::clamp((boundaryX - ocrBox[0]) / ocrWidth, 0.0, 1.0);
    const double targetWeight = totalWeight * ratio;
    const size_t lb = static_cast<size_t>(
        std::lower_bound(cumWeights.begin(), cumWeights.end(), targetWeight) - cumWeights.begin());
    size_t splitIdx = lb + 1;
    if (lb >= cumWeights.size()) {
      splitIdx = cumWeights.size();
    } else if (lb > 0) {
      const double distPrev = std::fabs(targetWeight - cumWeights[lb - 1]);
      const double distCurr = std::fabs(cumWeights[lb] - targetWeight);
      if (distPrev < distCurr) splitIdx = lb;
    }

    const size_t remainingBoundaries = candidateBoxes.size() - splitIndices.size() - 1;
    const size_t minIdx = previousIdx + 1;
    const size_t maxIdx = cps.size() - remainingBoundaries;
    splitIdx = std::clamp(splitIdx, minIdx, maxIdx);
    if (splitIdx <= previousIdx) return {};
    splitIndices.push_back(splitIdx);
    splitBoundaries.push_back(std::clamp(boundaryX, ocrBox[0], ocrBox[2]));
    previousIdx = splitIdx;
  }

  std::vector<std::string> segments;
  size_t start = 0;
  splitIndices.push_back(cps.size());
  for (size_t splitIdx : splitIndices) {
    std::string seg = trimSpaces(fromCodepoints(cps, start, splitIdx));
    if (seg.empty()) return {};
    segments.push_back(std::move(seg));
    start = splitIdx;
  }

  std::vector<double> splitPositions;
  splitPositions.push_back(ocrBox[0]);
  splitPositions.insert(splitPositions.end(), splitBoundaries.begin(), splitBoundaries.end());
  splitPositions.push_back(ocrBox[2]);

  for (size_t k = 0; k < segments.size(); ++k) {
    const auto segCps = toCodepoints(segments[k]);
    double segWeight = 0.0;
    for (uint32_t cp : segCps) segWeight += charVisualWeight(cp);
    const double expectedWidth = ocrWidth * segWeight / totalWeight;
    if (splitPositions[k + 1] - splitPositions[k] < expectedWidth * 0.6) return {};
  }
  return segments;
}

inline double minProjectionSegmentWidth(const std::string& text, const mineru::Rect4& ocrBox) {
  const std::string stripped = trimSpaces(text);
  const double ocrWidth = ocrBox[2] - ocrBox[0];
  if (stripped.empty() || ocrWidth <= 0.0) return std::numeric_limits<double>::infinity();
  const auto cps = toCodepoints(stripped);
  if (cps.empty()) return std::numeric_limits<double>::infinity();
  double totalWeight = 0.0;
  double minW = std::numeric_limits<double>::infinity();
  for (uint32_t cp : cps) {
    double w = charVisualWeight(cp);
    totalWeight += w;
    minW = std::min(minW, w);
  }
  if (totalWeight <= 0.0) return std::numeric_limits<double>::infinity();
  return std::max(ocrWidth * minW / totalWeight * 0.7, ocrWidth * 0.04);
}

inline bool sameRowAdjacentCells(const std::vector<mineru::Rect4>& candidateBoxes) {
  if (candidateBoxes.size() < 2) return false;
  for (size_t k = 0; k + 1 < candidateBoxes.size(); ++k) {
    const mineru::Rect4& L = candidateBoxes[k];
    const mineru::Rect4& R = candidateBoxes[k + 1];
    const double yOverlap = std::min(L[3], R[3]) - std::max(L[1], R[1]);
    const double minH = std::min(L[3] - L[1], R[3] - R[1]);
    if (minH <= 0.0 || yOverlap / minH < 0.6) return false;
    const double gap = R[0] - L[2];
    const double minW = std::min(L[2] - L[0], R[2] - R[0]);
    if (std::abs(gap) > std::max(2.0, minW * 0.3)) return false;
  }
  return true;
}

inline std::vector<std::pair<int, mineru::OcrItem>> splitCrossCellOcrResult(
    const mineru::OcrItem& gtBox, const mineru::Rect4& ocrBox,
    const std::vector<mineru::Rect4>& predBoxes, const std::vector<int>& candidateIndices) {
  if (candidateIndices.size() < 2) return {};
  std::vector<int> sortedIndices = candidateIndices;
  std::sort(sortedIndices.begin(), sortedIndices.end(),
            [&](int a, int b) { return predBoxes[(size_t)a][0] < predBoxes[(size_t)b][0]; });
  std::vector<mineru::Rect4> candidateBoxes;
  candidateBoxes.reserve(sortedIndices.size());
  for (int idx : sortedIndices) candidateBoxes.push_back(predBoxes[(size_t)idx]);
  if (!sameRowAdjacentCells(candidateBoxes)) return {};

  std::vector<std::string> segments = extractCellTokens(gtBox.text, sortedIndices.size());
  if (segments.empty()) {
    segments = splitTextByCellBoundaries(gtBox.text, ocrBox, candidateBoxes);
  }
  if (segments.size() != sortedIndices.size()) return {};

  std::vector<std::pair<int, mineru::OcrItem>> out;
  out.reserve(sortedIndices.size());
  for (size_t k = 0; k < sortedIndices.size(); ++k) {
    mineru::Rect4 bbox = intersectBox(ocrBox, candidateBoxes[k]);
    out.emplace_back(sortedIndices[k], makeSplitOcrItem(gtBox, bbox, segments[k]));
  }
  return out;
}

inline int selectClearBestCell(const std::vector<int>& candidateIndices,
                               const std::vector<double>& coverageScores,
                               const std::vector<double>& iouScores,
                               const mineru::Rect4& ocrBox,
                               const std::vector<mineru::Rect4>& predBoxes) {
  if (candidateIndices.empty()) return -1;
  if (candidateIndices.size() == 1) return candidateIndices[0];
  std::vector<int> ranked = candidateIndices;
  std::sort(ranked.begin(), ranked.end(), [&](int a, int b) {
    if (coverageScores[(size_t)a] != coverageScores[(size_t)b])
      return coverageScores[(size_t)a] > coverageScores[(size_t)b];
    return iouScores[(size_t)a] > iouScores[(size_t)b];
  });
  const int bestIdx = ranked[0];
  const int secondIdx = ranked[1];
  const double bestCov = coverageScores[(size_t)bestIdx];
  const double secondCov = coverageScores[(size_t)secondIdx];

  const double cx = (ocrBox[0] + ocrBox[2]) * 0.5;
  const double cy = (ocrBox[1] + ocrBox[3]) * 0.5;
  std::vector<int> centerHits;
  for (int idx : candidateIndices) {
    const mineru::Rect4& b = predBoxes[(size_t)idx];
    if (b[0] <= cx && cx < b[2] && b[1] <= cy && cy <= b[3]) centerHits.push_back(idx);
  }
  if (centerHits.size() == 1 && centerHits[0] == bestIdx) {
    if (bestCov >= 0.55 && bestCov - secondCov >= 0.15) return bestIdx;
  }
  if (bestCov >= 0.65 && bestCov - secondCov >= 0.20) return bestIdx;
  return -1;
}

inline double calculateContrastBgr(const cv::Mat& crop) {
  if (crop.empty() || crop.rows < 1 || crop.cols < 1) return 0.0;
  cv::Mat gray;
  if (crop.channels() == 3)
    cv::cvtColor(crop, gray, cv::COLOR_BGR2GRAY);
  else if (crop.channels() == 4)
    cv::cvtColor(crop, gray, cv::COLOR_BGRA2GRAY);
  else
    gray = crop;
  double minV = 0.0, maxV = 0.0;
  cv::minMaxLoc(gray, &minV, &maxV);
  return (maxV - minV) / 255.0;
}

inline bool shouldDropBlankCellRecResult(const std::string& text, double score) {
  if (score < 0.6) return true;
  const std::string norm = trimSpaces(text);
  if (norm.empty()) return true;
  static const std::unordered_set<std::string> kDropTexts = {
      "1",        "\xE4\xB8\x80", "\xE2\x80\x94", "\xE5\x8F\xA3", "\xE2\x96\xA0",
      "\xEF\xBC\x88" "204\xE5\x8F\xB7", "\xEF\xBC\x88" "20", "\xEF\xBC\x88" "2",
      "\xEF\xBC\x88" "2\xE5\x8F\xB7", "\xEF\xBC\x88" "20\xE5\x8F\xB7", "\xE5\x8F\xB7",
      "\xEF\xBC\x88" "204"};
  return kDropTexts.count(norm) > 0;
}

inline bool isCjkIdeograph(uint32_t cp) {
  return (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF);
}

// Harmonizes asymmetric half/full-width parenthesis pairs (e.g. "(消费者权益保护部）" or
// "（二级)") and CJK-enclosed parentheticals (e.g. "主要事迹(300字左右)") across assembled
// cell lines while leaving ASCII/code tokens (e.g. "foo(1)", "(a)") untouched.
inline void normalizeCjkCellParentheses(std::vector<std::string>& lines) {
  if (lines.empty()) return;
  std::vector<std::vector<uint32_t>> lineCps(lines.size());
  for (size_t i = 0; i < lines.size(); ++i) lineCps[i] = toCodepoints(lines[i]);

  bool hasOpen = false;
  size_t openLi = 0, openCi = 0;
  uint32_t openCp = 0;
  bool precededByCjk = false;
  bool hasCjkInside = false;
  bool prevWasCjk = false;
  std::vector<uint8_t> dirty(lines.size(), 0);

  for (size_t li = 0; li < lineCps.size(); ++li) {
    auto& cps = lineCps[li];
    for (size_t ci = 0; ci < cps.size(); ++ci) {
      const uint32_t cp = cps[ci];
      if (cp == '(' || cp == 0xFF08) {
        hasOpen = true;
        openLi = li;
        openCi = ci;
        openCp = cp;
        precededByCjk = prevWasCjk;
        hasCjkInside = false;
      } else if ((cp == ')' || cp == 0xFF09) && hasOpen) {
        bool nextIsCjk = false;
        if (ci + 1 < cps.size()) {
          nextIsCjk = isCjkIdeograph(cps[ci + 1]);
        } else if (li + 1 < lineCps.size() && !lineCps[li + 1].empty()) {
          nextIsCjk = isCjkIdeograph(lineCps[li + 1][0]);
        }
        const bool mismatchedWidth =
            (openCp == '(' && cp == 0xFF09) || (openCp == 0xFF08 && cp == ')');
        const bool cjkParenthetical =
            hasCjkInside && (precededByCjk || nextIsCjk || mismatchedWidth);
        if ((mismatchedWidth && (hasCjkInside || precededByCjk || nextIsCjk)) ||
            cjkParenthetical) {
          if (lineCps[openLi][openCi] != 0xFF08) {
            lineCps[openLi][openCi] = 0xFF08;
            dirty[openLi] = 1;
          }
          if (cps[ci] != 0xFF09) {
            cps[ci] = 0xFF09;
            dirty[li] = 1;
          }
        }
        hasOpen = false;
      } else if (hasOpen && isCjkIdeograph(cp)) {
        hasCjkInside = true;
      }
      if (cp != ' ' && cp != '\t') prevWasCjk = isCjkIdeograph(cp);
    }
  }

  for (size_t i = 0; i < lines.size(); ++i) {
    if (dirty[i]) lines[i] = fromCodepoints(lineCps[i], 0, lineCps[i].size());
  }
}

inline bool isShortWatermarkGhostToken(const std::string& raw) {
  const std::string s = trimSpaces(raw);
  if (s.empty()) return false;
  const auto cps = toCodepoints(s);
  if (cps.empty() || cps.size() > 3) return false;
  for (uint32_t cp : cps) {
    const bool ok = (cp >= '0' && cp <= '9') || cp == 'I' || cp == 'l' || cp == '|' ||
                    cp == '-' || cp == '.' || cp == 0x4E00 || cp == 0x2014;
    if (!ok) return false;
  }
  return true;
}

// Extracts wired cell polygons in CCW order [TL, BL, BR, TR] with:
// - single-column partial horizontal rules preserved for stacked merged sub-rows
// - real-rule-segment horizontal merge check (resistant to text/watermark crossings)
// - bottom-edge extension when the bottom rule sits on the image edge
struct ExtractedWiredGrid {
  std::vector<mineru::Poly4x2> polygons;  // CCW [TL, BL, BR, TR]
  std::vector<wired_detail::CellRegion> regions;
  std::vector<double> xs;                 // size C + 1 in bgrIn coordinates
  std::vector<double> ys;                 // size R + 1 in bgrIn coordinates
};

inline ExtractedWiredGrid extractCellGridDetailed(const cv::Mat& bgrIn, bool colorRules,
                                                  GridSensitivity sensitivity,
                                                  bool allowBottomEdgeExtend = true) {
  if (bgrIn.empty() || bgrIn.rows < 20 || bgrIn.cols < 20) return {};
  const double workScale = wired_detail::computeGridWorkScale(bgrIn.rows, bgrIn.cols);
  cv::Mat bgr = bgrIn;
  if (workScale < 0.999) {
    cv::resize(bgrIn, bgr,
               cv::Size(std::max(1, (int)std::lround(bgrIn.cols * workScale)),
                        std::max(1, (int)std::lround(bgrIn.rows * workScale))),
               0, 0, cv::INTER_AREA);
  }
  const int h = bgr.rows, w = bgr.cols;

  auto tryTier = [&](wired_detail::MaskTier tier) -> ExtractedWiredGrid {
    cv::Mat hMask, vMask;
    wired_detail::GridContrastProfile prof;
    wired_detail::extractGridLineMasksAdaptive(bgr, &hMask, &vMask, colorRules, tier, &prof);
    std::vector<int> rowProj((size_t)h, 0), colProj((size_t)w, 0);
    for (int y = 0; y < h; ++y) rowProj[(size_t)y] = cv::countNonZero(hMask.row(y));
    for (int x = 0; x < w; ++x) colProj[(size_t)x] = cv::countNonZero(vMask.col(x));

    int yFirst = -1, yLast = -1, xFirst = -1, xLast = -1;
    for (int y = 0; y < h; ++y) {
      if (rowProj[(size_t)y] >= w / 4) {
        if (yFirst < 0) yFirst = y;
        yLast = y;
      }
    }
    for (int x = 0; x < w; ++x) {
      if (colProj[(size_t)x] >= h / 4) {
        if (xFirst < 0) xFirst = x;
        xLast = x;
      }
    }
    if (yFirst < 0 || xFirst < 0) return {};

    const int effW = xLast - xFirst + 1;
    const int effH = yLast - yFirst + 1;
    const int rowThresh = std::max(3, static_cast<int>(effW * 0.30));
    const int colThresh = std::max(3, static_cast<int>(effH * 0.30));
    std::vector<char> rowKeep((size_t)h, 0), colKeep((size_t)w, 0);
    for (int y = yFirst; y <= yLast; ++y) rowKeep[(size_t)y] = rowProj[(size_t)y] >= rowThresh;
    for (int x = xFirst; x <= xLast; ++x) colKeep[(size_t)x] = colProj[(size_t)x] >= colThresh;

    std::vector<int> xs = wired_detail::clusterProjectionPeaks(colProj, colKeep, 8);
    if (xs.size() < 3) return {};

    // Preserve single-column partial horizontal rules (e.g. stacked sub-rows under a
    // row-spanning parent cell) so DSU keeps them where drawn and merges elsewhere.
    std::vector<int> rowProjForCluster = rowProj;
    std::vector<char> rowKeepAll = rowKeep;
    std::vector<int> bandCount((size_t)h, 0);
    for (size_t ci = 0; ci + 1 < xs.size(); ++ci) {
      const int x0 = xs[ci], x1 = xs[ci + 1];
      const int bandW = x1 - x0;
      if (bandW < 20) continue;
      const int need = static_cast<int>(bandW * 0.86);
      for (int y = yFirst; y <= yLast; ++y) {
        const uchar* p = hMask.ptr<uchar>(y);
        int count = 0;
        for (int x = x0; x < x1; ++x) count += p[x] ? 1 : 0;
        bandCount[(size_t)y] = count;
      }
      for (int y = yFirst; y <= yLast; ++y) {
        const int best = std::max({bandCount[(size_t)y],
                                   y > yFirst ? bandCount[(size_t)y - 1] : 0,
                                   y < yLast ? bandCount[(size_t)y + 1] : 0});
        if (best >= need) {
          rowKeepAll[(size_t)y] = 1;
          if (rowProjForCluster[(size_t)y] < 1) rowProjForCluster[(size_t)y] = 1;
        }
      }
    }
    std::vector<int> ys = wired_detail::clusterProjectionPeaks(rowProjForCluster, rowKeepAll, 6);
    if (ys.size() < 3) return {};
    if (allowBottomEdgeExtend) {
      std::vector<int> gaps;
      for (size_t i = 1; i < ys.size(); ++i) gaps.push_back(ys[i] - ys[i - 1]);
      std::sort(gaps.begin(), gaps.end());
      const int medGap = gaps.empty() ? 0 : gaps[gaps.size() / 2];
      if (ys.back() < h - 1 && h - 1 - ys.back() <= std::max(8, medGap)) ys.push_back(h - 1);
    }

    // Symmetric: preserve single-row partial vertical rules (e.g. nested sub-columns
    // inside a wide column) so DSU keeps them where drawn and merges elsewhere.
    std::vector<int> colProjForCluster = colProj;
    std::vector<char> colKeepAll = colKeep;
    std::vector<int> colBandCount((size_t)w, 0);
    for (size_t ri = 0; ri + 1 < ys.size(); ++ri) {
      const int y0 = ys[ri], y1 = ys[ri + 1];
      const int bandH = y1 - y0;
      if (bandH < 18) continue;
      const int need = static_cast<int>(bandH * 0.85);
      std::fill(colBandCount.begin() + xFirst, colBandCount.begin() + xLast + 1, 0);
      for (int y = y0; y < y1; ++y) {
        const uchar* p = vMask.ptr<uchar>(y);
        for (int x = xFirst; x <= xLast; ++x) colBandCount[(size_t)x] += p[x] ? 1 : 0;
      }
      for (int x = xFirst; x <= xLast; ++x) {
        const int best = std::max({colBandCount[(size_t)x],
                                   x > xFirst ? colBandCount[(size_t)x - 1] : 0,
                                   x < xLast ? colBandCount[(size_t)x + 1] : 0});
        if (best >= need) {
          colKeepAll[(size_t)x] = 1;
          if (colProjForCluster[(size_t)x] < 1) colProjForCluster[(size_t)x] = 1;
        }
      }
    }
    xs = wired_detail::clusterProjectionPeaks(colProjForCluster, colKeepAll, 8);
    if (xs.size() < 3) return {};

    cv::Mat gray;
    cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
    std::vector<wired_detail::CellRegion> valid;
    const WiredGridConfig tierCfg = wired_detail::makeAdaptiveConfig(WiredGridConfig{}, prof, tier);
    if (!wired_detail::buildMergedCellsFromMasks(hMask, vMask, gray, xs, ys, tierCfg, &valid, &bgr))
      return {};
    std::sort(valid.begin(), valid.end(), [](const wired_detail::CellRegion& a,
                                             const wired_detail::CellRegion& b) {
      if (a.r0 != b.r0) return a.r0 < b.r0;
      return a.c0 < b.c0;
    });

    ExtractedWiredGrid gridOut;
    gridOut.polygons.reserve(valid.size());
    const double invScale = workScale < 0.999 ? (1.0 / workScale) : 1.0;
    gridOut.xs.reserve(xs.size());
    gridOut.ys.reserve(ys.size());
    for (int x : xs) {
      gridOut.xs.push_back(std::clamp(static_cast<double>(x) * invScale, 0.0,
                                      static_cast<double>(bgrIn.cols - 1)));
    }
    for (int y : ys) {
      gridOut.ys.push_back(std::clamp(static_cast<double>(y) * invScale, 0.0,
                                      static_cast<double>(bgrIn.rows - 1)));
    }
    for (const auto& rg : valid) {
      const double x0 = gridOut.xs[(size_t)rg.c0];
      const double y0 = gridOut.ys[(size_t)rg.r0];
      const double x1 = gridOut.xs[(size_t)rg.c1 + 1];
      const double y1 = gridOut.ys[(size_t)rg.r1 + 1];
      gridOut.polygons.push_back({{{x0, y0}, {x0, y1}, {x1, y1}, {x1, y0}}});
    }
    gridOut.regions = std::move(valid);
    return gridOut;
  };

  if (sensitivity == GridSensitivity::Standard) return tryTier(wired_detail::MaskTier::Standard);
  if (sensitivity == GridSensitivity::Adaptive) return tryTier(wired_detail::MaskTier::Adaptive);
  if (sensitivity == GridSensitivity::High) return tryTier(wired_detail::MaskTier::High);

  auto p = tryTier(wired_detail::MaskTier::Standard);
  if (p.polygons.size() >= 4) return p;
  p = tryTier(wired_detail::MaskTier::Adaptive);
  if (p.polygons.size() >= 4) return p;
  return tryTier(wired_detail::MaskTier::High);
}

inline std::vector<mineru::Poly4x2> extractCellPolygons(const cv::Mat& bgrIn, bool colorRules,
                                                        GridSensitivity sensitivity) {
  auto detailed =
      extractCellGridDetailed(bgrIn, colorRules, sensitivity, /*allowBottomEdgeExtend=*/true);
  if (detailed.polygons.size() >= 4) return detailed.polygons;

  // Fallback for large sparse high-cell-count scans (e.g. A3 31-day checkbox trackers) where
  // full-mask detailed merge validation returns empty due to minor scan-border discontinuities.
  if (bgrIn.empty() || bgrIn.rows < 20 || bgrIn.cols < 20) return {};
  constexpr int kGridWorkTrigger = 4000;
  constexpr int kGridWorkMaxSide = 1600;
  const int fullLong = std::max(bgrIn.rows, bgrIn.cols);
  const double workScale =
      fullLong > kGridWorkTrigger ? static_cast<double>(kGridWorkMaxSide) / static_cast<double>(fullLong) : 1.0;
  cv::Mat bgr = bgrIn;
  if (workScale < 1.0) {
    cv::resize(bgrIn, bgr,
               cv::Size(std::max(1, static_cast<int>(std::lround(bgrIn.cols * workScale))),
                        std::max(1, static_cast<int>(std::lround(bgrIn.rows * workScale)))),
               0, 0, cv::INTER_AREA);
  }
  const int h = bgr.rows, w = bgr.cols;

  auto tryLegacyTier = [&](wired_detail::MaskTier tier) -> std::vector<mineru::Poly4x2> {
    cv::Mat hMask, vMask;
    wired_detail::extractGridLineMasksAdaptive(bgr, &hMask, &vMask, colorRules, tier, nullptr);
    std::vector<int> rowProj(static_cast<size_t>(h), 0), colProj(static_cast<size_t>(w), 0);
    for (int y = 0; y < h; ++y) rowProj[static_cast<size_t>(y)] = cv::countNonZero(hMask.row(y));
    for (int x = 0; x < w; ++x) colProj[static_cast<size_t>(x)] = cv::countNonZero(vMask.col(x));

    int yFirst = -1, yLast = -1, xFirst = -1, xLast = -1;
    for (int y = 0; y < h; ++y) {
      if (rowProj[static_cast<size_t>(y)] >= w / 4) {
        if (yFirst < 0) yFirst = y;
        yLast = y;
      }
    }
    for (int x = 0; x < w; ++x) {
      if (colProj[static_cast<size_t>(x)] >= h / 4) {
        if (xFirst < 0) xFirst = x;
        xLast = x;
      }
    }
    if (yFirst < 0 || xFirst < 0) return {};

    const int effW = xLast - xFirst + 1;
    const int effH = yLast - yFirst + 1;
    const int rowThresh = std::max(3, static_cast<int>(effW * 0.30));
    const int colThresh = std::max(3, static_cast<int>(effH * 0.30));
    std::vector<char> rowKeep(static_cast<size_t>(h), 0), colKeep(static_cast<size_t>(w), 0);
    for (int y = yFirst; y <= yLast; ++y)
      rowKeep[static_cast<size_t>(y)] = rowProj[static_cast<size_t>(y)] >= rowThresh;
    for (int x = xFirst; x <= xLast; ++x)
      colKeep[static_cast<size_t>(x)] = colProj[static_cast<size_t>(x)] >= colThresh;

    std::vector<int> xs = wired_detail::clusterProjectionPeaks(colProj, colKeep, 8);
    if (xs.size() < 3) return {};

    std::vector<int> rowProjForCluster = rowProj;
    std::vector<char> rowKeepAll = rowKeep;
    std::vector<int> bandCount(static_cast<size_t>(h), 0);
    for (size_t ci = 0; ci + 1 < xs.size(); ++ci) {
      const int x0 = xs[ci], x1 = xs[ci + 1];
      const int bandW = x1 - x0;
      if (bandW < 24) continue;
      const int need = static_cast<int>(bandW * 0.9);
      for (int y = yFirst; y <= yLast; ++y) {
        const uchar* p = hMask.ptr<uchar>(y);
        int count = 0;
        for (int x = x0; x < x1; ++x) count += p[x] ? 1 : 0;
        bandCount[static_cast<size_t>(y)] = count;
      }
      for (int y = yFirst; y <= yLast; ++y) {
        const int best = std::max({bandCount[static_cast<size_t>(y)],
                                   y > yFirst ? bandCount[static_cast<size_t>(y - 1)] : 0,
                                   y < yLast ? bandCount[static_cast<size_t>(y + 1)] : 0});
        if (best >= need) {
          rowKeepAll[static_cast<size_t>(y)] = 1;
          if (rowProjForCluster[static_cast<size_t>(y)] < 1)
            rowProjForCluster[static_cast<size_t>(y)] = 1;
        }
      }
    }
    std::vector<int> ys = wired_detail::clusterProjectionPeaks(rowProjForCluster, rowKeepAll, 6);
    if (ys.size() < 3) return {};
    {
      std::vector<int> gaps;
      for (size_t i = 1; i < ys.size(); ++i) gaps.push_back(ys[i] - ys[i - 1]);
      std::sort(gaps.begin(), gaps.end());
      const int medGap = gaps.empty() ? 0 : gaps[gaps.size() / 2];
      if (ys.back() < h - 1 && h - 1 - ys.back() <= std::max(8, medGap)) ys.push_back(h - 1);
    }

    std::vector<int> colProjForCluster = colProj;
    std::vector<char> colKeepAll = colKeep;
    std::vector<int> colBandCount(static_cast<size_t>(w), 0);
    for (size_t ri = 0; ri + 1 < ys.size(); ++ri) {
      const int y0 = ys[ri], y1 = ys[ri + 1];
      const int bandH = y1 - y0;
      if (bandH < 24) continue;
      const int need = static_cast<int>(bandH * 0.9);
      std::fill(colBandCount.begin() + xFirst, colBandCount.begin() + xLast + 1, 0);
      for (int y = y0; y < y1; ++y) {
        const uchar* p = vMask.ptr<uchar>(y);
        for (int x = xFirst; x <= xLast; ++x) colBandCount[static_cast<size_t>(x)] += p[x] ? 1 : 0;
      }
      for (int x = xFirst; x <= xLast; ++x) {
        const int best = std::max({colBandCount[static_cast<size_t>(x)],
                                   x > xFirst ? colBandCount[static_cast<size_t>(x - 1)] : 0,
                                   x < xLast ? colBandCount[static_cast<size_t>(x + 1)] : 0});
        if (best >= need) {
          colKeepAll[static_cast<size_t>(x)] = 1;
          if (colProjForCluster[static_cast<size_t>(x)] < 1)
            colProjForCluster[static_cast<size_t>(x)] = 1;
        }
      }
    }
    xs = wired_detail::clusterProjectionPeaks(colProjForCluster, colKeepAll, 8);
    if (xs.size() < 3) return {};

    const int R = static_cast<int>(ys.size()) - 1;
    const int C = static_cast<int>(xs.size()) - 1;
    cv::Mat gray;
    if (bgr.channels() == 3)
      cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
    else if (bgr.channels() == 4)
      cv::cvtColor(bgr, gray, cv::COLOR_BGRA2GRAY);
    else
      gray = bgr;
    wired_detail::Dsu dsu(R * C);
    constexpr double kMergeEdgeThresh = 0.45;
    constexpr int kEdgeGrad = 22;
    for (int r = 0; r < R; ++r) {
      for (int c = 0; c < C; ++c) {
        if (c + 1 < C) {
          const double cov = wired_detail::borderCoverage(
              vMask, gray, true, xs[static_cast<size_t>(c) + 1], ys[static_cast<size_t>(r)],
              ys[static_cast<size_t>(r) + 1] - ys[static_cast<size_t>(r)], kEdgeGrad);
          if (cov < kMergeEdgeThresh) dsu.unite(r * C + c, r * C + (c + 1));
        }
        if (r + 1 < R) {
          const int y = ys[static_cast<size_t>(r) + 1];
          const int x0 = xs[static_cast<size_t>(c)], x1 = xs[static_cast<size_t>(c) + 1];
          const int need = std::max(3, static_cast<int>((x1 - x0) * 0.6));
          bool line = false;
          for (int yy = std::max(0, y - 1); yy <= std::min(h - 1, y + 1) && !line; ++yy) {
            const uchar* p = hMask.ptr<uchar>(yy);
            int count = 0;
            for (int x = x0; x < x1; ++x) count += p[x] ? 1 : 0;
            line = count >= need;
          }
          if (!line) dsu.unite(r * C + c, (r + 1) * C + c);
        }
      }
    }

    std::vector<wired_detail::CellRegion> regs(static_cast<size_t>(R * C));
    std::vector<char> hasReg(static_cast<size_t>(R * C), 0);
    for (int r = 0; r < R; ++r) {
      for (int c = 0; c < C; ++c) {
        const int root = dsu.find(r * C + c);
        auto& rg = regs[static_cast<size_t>(root)];
        if (!hasReg[static_cast<size_t>(root)]) {
          rg = {r, c, r, c, 1};
          hasReg[static_cast<size_t>(root)] = 1;
        } else {
          rg.r0 = std::min(rg.r0, r);
          rg.c0 = std::min(rg.c0, c);
          rg.r1 = std::max(rg.r1, r);
          rg.c1 = std::max(rg.c1, c);
          ++rg.count;
        }
      }
    }

    std::vector<wired_detail::CellRegion> valid;
    for (int i = 0; i < R * C; ++i) {
      if (!hasReg[static_cast<size_t>(i)]) continue;
      const auto& rg = regs[static_cast<size_t>(i)];
      if (rg.count != (rg.r1 - rg.r0 + 1) * (rg.c1 - rg.c0 + 1)) return {};
      valid.push_back(rg);
    }
    std::sort(valid.begin(), valid.end(),
              [](const wired_detail::CellRegion& a, const wired_detail::CellRegion& b) {
                if (a.r0 != b.r0) return a.r0 < b.r0;
                return a.c0 < b.c0;
              });

    std::vector<mineru::Poly4x2> polys;
    polys.reserve(valid.size());
    const double invScale = workScale < 1.0 ? (1.0 / workScale) : 1.0;
    for (const auto& rg : valid) {
      const double x0 = std::clamp(static_cast<double>(xs[static_cast<size_t>(rg.c0)]) * invScale,
                                   0.0, static_cast<double>(bgrIn.cols - 1));
      const double y0 = std::clamp(static_cast<double>(ys[static_cast<size_t>(rg.r0)]) * invScale,
                                   0.0, static_cast<double>(bgrIn.rows - 1));
      const double x1 =
          std::clamp(static_cast<double>(xs[static_cast<size_t>(rg.c1) + 1]) * invScale, 0.0,
                     static_cast<double>(bgrIn.cols - 1));
      const double y1 =
          std::clamp(static_cast<double>(ys[static_cast<size_t>(rg.r1) + 1]) * invScale, 0.0,
                     static_cast<double>(bgrIn.rows - 1));
      polys.push_back({{{x0, y0}, {x0, y1}, {x1, y1}, {x1, y0}}});
    }
    return polys;
  };

  if (sensitivity == GridSensitivity::Standard)
    return tryLegacyTier(wired_detail::MaskTier::Standard);
  if (sensitivity == GridSensitivity::Adaptive)
    return tryLegacyTier(wired_detail::MaskTier::Adaptive);
  if (sensitivity == GridSensitivity::High) return tryLegacyTier(wired_detail::MaskTier::High);

  auto p = tryLegacyTier(wired_detail::MaskTier::Standard);
  if (p.size() >= 4) return p;
  p = tryLegacyTier(wired_detail::MaskTier::Adaptive);
  if (p.size() >= 4) return p;
  return tryLegacyTier(wired_detail::MaskTier::High);
}

// Detects 2+ vertically separated closed wired sub-tables in tall scrolling captures
// (e.g. multi-table government/financial pages where distinct bordered tables with
// different nested sub-column subdivisions are separated by inter-table whitespace gaps
// where even the outer left/right vertical borders break cleanly).
inline bool extractStackedSubtableCells(const cv::Mat& bgrIn, bool colorRules,
                                        GridSensitivity sensitivity,
                                        std::vector<mineru::Poly4x2>* outPolys,
                                        std::vector<mineru::LogicPoint>* outLogic) {
  if (!outPolys || !outLogic || bgrIn.empty() || bgrIn.rows < 480 || bgrIn.cols < 80) {
    return false;
  }
  const int H = bgrIn.rows, W = bgrIn.cols;
  // Fast O(H*W) grayscale pre-screen before allocating full-image morphological masks:
  // locate outer left/right table borders and verify at least one >= 16-row interior
  // horizontal whitespace break exists where both outer borders are genuinely absent.
  cv::Mat grayIn;
  if (bgrIn.channels() == 3)
    cv::cvtColor(bgrIn, grayIn, cv::COLOR_BGR2GRAY);
  else if (bgrIn.channels() == 4)
    cv::cvtColor(bgrIn, grayIn, cv::COLOR_BGRA2GRAY);
  else
    grayIn = bgrIn;
  int xOuterL = -1, xOuterR = -1;
  const int minBorderRows = H / 4;
  for (int x = 0; x < W; ++x) {
    int cnt = 0;
    for (int y = 0; y < H; ++y) {
      if (grayIn.ptr<uchar>(y)[x] < 220) ++cnt;
    }
    if (cnt >= minBorderRows) {
      if (xOuterL < 0) xOuterL = x;
      xOuterR = x;
    }
  }
  if (xOuterL < 0 || xOuterR - xOuterL < 40) return false;
  {
    int firstBorderY = -1, lastBorderY = -1;
    std::vector<uint8_t> rowHasOuter((size_t)H, 0);
    for (int y = 0; y < H; ++y) {
      const uchar* gp = grayIn.ptr<uchar>(y);
      bool hb = false;
      for (int dx = -2; dx <= 2 && !hb; ++dx) {
        const int xl = std::clamp(xOuterL + dx, 0, W - 1);
        const int xr = std::clamp(xOuterR + dx, 0, W - 1);
        if (gp[xl] < 220 || gp[xr] < 220) hb = true;
      }
      if (hb) {
        rowHasOuter[(size_t)y] = 1;
        if (firstBorderY < 0) firstBorderY = y;
        lastBorderY = y;
      }
    }
    if (firstBorderY < 0 || lastBorderY - firstBorderY < 96) return false;
    int curGap = 0, maxInteriorGap = 0;
    for (int y = firstBorderY + 1; y < lastBorderY; ++y) {
      if (!rowHasOuter[(size_t)y]) {
        ++curGap;
        maxInteriorGap = std::max(maxInteriorGap, curGap);
      } else {
        curGap = 0;
      }
    }
    if (maxInteriorGap < 16) return false;
  }

  cv::Mat hMask, vMask;
  const wired_detail::MaskTier probeTier =
      (sensitivity == GridSensitivity::High) ? wired_detail::MaskTier::High
      : (sensitivity == GridSensitivity::Adaptive) ? wired_detail::MaskTier::Adaptive
                                                   : wired_detail::MaskTier::Standard;
  wired_detail::extractGridLineMasksAdaptive(bgrIn, &hMask, &vMask, colorRules, probeTier, nullptr);
  std::vector<int> vRowCnt((size_t)H, 0), hRowCnt((size_t)H, 0);
  for (int y = 0; y < H; ++y) {
    vRowCnt[(size_t)y] = cv::countNonZero(vMask.row(y));
    hRowCnt[(size_t)y] = cv::countNonZero(hMask.row(y));
  }
  // Bridge <= 20 px watermark/rendering breaks along vertical borders, while keeping genuine
  // >= 24 px inter-table whitespace gaps (where vRowCnt == 0 across the whole width) open.
  std::vector<char> active((size_t)H, 0);
  for (int y = 0; y < H; ++y) active[(size_t)y] = (vRowCnt[(size_t)y] >= 2) ? 1 : 0;
  for (int y = 0; y < H;) {
    if (active[(size_t)y]) { ++y; continue; }
    int end = y;
    while (end < H && !active[(size_t)end]) ++end;
    if (y > 0 && end < H && (end - y) <= 20) {
      for (int k = y; k < end; ++k) active[(size_t)k] = 1;
    }
    y = end;
  }

  auto hasHorizontalBorderNear = [&](int yCenter) -> bool {
    const int y0 = std::max(0, yCenter - 6);
    const int y1 = std::min(H - 1, yCenter + 6);
    for (int y = y0; y <= y1; ++y) {
      if (hRowCnt[(size_t)y] >= W * 2 / 5) return true;
    }
    return false;
  };

  std::vector<std::pair<int, int>> bands;
  for (int y = 0; y < H;) {
    if (!active[(size_t)y]) { ++y; continue; }
    int end = y;
    while (end < H && active[(size_t)end]) ++end;
    if (end - y >= 48) {
      int hRules = 0;
      for (int k = std::max(0, y - 4); k <= std::min(H - 1, end + 3); ++k) {
        if (hRowCnt[(size_t)k] >= W / 4) ++hRules;
      }
      if (hRules >= 2 && hasHorizontalBorderNear(y) && hasHorizontalBorderNear(end - 1)) {
        bands.push_back({y, end});
      }
    }
    y = end;
  }
  if (bands.size() < 2) return false;

  // Verify each inter-band gap is a genuine inter-table whitespace break rather than a
  // watermark/morphology break inside a single continuous table: in raw grayscale, both
  // outer left and right vertical borders must be genuinely absent for >= 16 consecutive rows.
  for (size_t bi = 0; bi + 1 < bands.size(); ++bi) {
    const int gStart = std::max(0, bands[bi].second - 6);
    const int gEnd = std::min(H, bands[bi + 1].first + 6);
    int curEmpty = 0, maxEmpty = 0;
    for (int y = gStart; y < gEnd; ++y) {
      const uchar* gp = grayIn.ptr<uchar>(y);
      bool hasBorder = false;
      for (int dx = -2; dx <= 2 && !hasBorder; ++dx) {
        const int xl = std::clamp(xOuterL + dx, 0, W - 1);
        const int xr = std::clamp(xOuterR + dx, 0, W - 1);
        if (gp[xl] < 220 || gp[xr] < 220) hasBorder = true;
      }
      if (!hasBorder) { ++curEmpty; maxEmpty = std::max(maxEmpty, curEmpty); }
      else { curEmpty = 0; }
    }
    if (maxEmpty < 16) return false;
  }

  std::vector<ExtractedWiredGrid> subGrids;
  std::vector<int> cropOffsets;
  subGrids.reserve(bands.size());
  cropOffsets.reserve(bands.size());
  for (size_t bi = 0; bi < bands.size(); ++bi) {
    const int prevEnd = (bi > 0) ? bands[bi - 1].second : 0;
    const int nextStart = (bi + 1 < bands.size()) ? bands[bi + 1].first : H;
    const int padTop = std::min(4, (bands[bi].first - prevEnd) / 2);
    const int padBot = std::min(4, (nextStart - bands[bi].second) / 2);
    const int cy0 = std::max(0, bands[bi].first - padTop);
    const int cy1 = std::min(H, bands[bi].second + padBot);
    if (cy1 - cy0 < 40) continue;
    ExtractedWiredGrid eg = extractCellGridDetailed(
        bgrIn(cv::Rect(0, cy0, W, cy1 - cy0)), colorRules, sensitivity,
        /*allowBottomEdgeExtend=*/false);
    if (eg.polygons.empty() || eg.regions.empty() || eg.xs.size() < 3 || eg.ys.size() < 3) {
      return false;
    }
    for (auto& poly : eg.polygons) {
      // Convert CCW [TL, BL, BR, TR] directly to [TL, TR, BR, BL] and translate y by cy0.
      std::swap(poly[1], poly[3]);
      for (int k = 0; k < 4; ++k) poly[k][1] += static_cast<double>(cy0);
    }
    for (double& yv : eg.ys) yv += static_cast<double>(cy0);
    subGrids.push_back(std::move(eg));
    cropOffsets.push_back(cy0);
  }
  if (subGrids.size() < 2) return false;

  // Verify stacked sub-tables align horizontally (shared left/right outer borders within 28 px).
  const double refLeft = subGrids[0].xs.front();
  const double refRight = subGrids[0].xs.back();
  for (size_t k = 1; k < subGrids.size(); ++k) {
    if (std::fabs(subGrids[k].xs.front() - refLeft) > 28.0 ||
        std::fabs(subGrids[k].xs.back() - refRight) > 28.0) {
      return false;
    }
  }

  // Discover shared vertical anchor x-coordinates present across ALL sub-tables (within 12 px).
  const size_t K = subGrids.size();
  std::vector<std::vector<int>> anchorIdx(K);
  for (size_t c0 = 0; c0 < subGrids[0].xs.size(); ++c0) {
    const double xRef = subGrids[0].xs[c0];
    std::vector<int> matched(K, -1);
    matched[0] = static_cast<int>(c0);
    bool allHave = true;
    for (size_t k = 1; k < K; ++k) {
      int bestJ = -1;
      double bestD = 12.5;
      const int minJ = anchorIdx[k].empty() ? 0 : (anchorIdx[k].back() + 1);
      for (int j = minJ; j < static_cast<int>(subGrids[k].xs.size()); ++j) {
        const double d = std::fabs(subGrids[k].xs[(size_t)j] - xRef);
        if (d < bestD) { bestD = d; bestJ = j; }
      }
      if (bestJ < 0) { allHave = false; break; }
      matched[k] = bestJ;
    }
    if (allHave) {
      for (size_t k = 0; k < K; ++k) anchorIdx[k].push_back(matched[k]);
    }
  }
  // Ensure outer left (0) and outer right (xs.size()-1) are always anchored.
  if (anchorIdx[0].empty() || anchorIdx[0].front() != 0) {
    for (size_t k = 0; k < K; ++k) anchorIdx[k].insert(anchorIdx[k].begin(), 0);
  }
  if (anchorIdx[0].back() != static_cast<int>(subGrids[0].xs.size()) - 1) {
    for (size_t k = 0; k < K; ++k) {
      const int lastIdx = static_cast<int>(subGrids[k].xs.size()) - 1;
      if (anchorIdx[k].back() < lastIdx) anchorIdx[k].push_back(lastIdx);
      else anchorIdx[k].back() = lastIdx;
    }
  }

  const size_t nSegs = anchorIdx[0].size() - 1;
  std::vector<int> segUnifiedSpan(nSegs, 1);
  int unifiedCols = 0;
  for (size_t s = 0; s < nSegs; ++s) {
    int maxSub = 1;
    for (size_t k = 0; k < K; ++k) {
      maxSub = std::max(maxSub, anchorIdx[k][s + 1] - anchorIdx[k][s]);
    }
    segUnifiedSpan[s] = maxSub;
    unifiedCols += maxSub;
  }

  // Build per-subtable boundary index mapping colMap[k][0..C_k] -> [0..unifiedCols].
  std::vector<std::vector<int>> colMap(K);
  for (size_t k = 0; k < K; ++k) {
    colMap[k].assign(subGrids[k].xs.size(), 0);
    int uBase = 0;
    for (size_t s = 0; s < nSegs; ++s) {
      const int cL = anchorIdx[k][s];
      const int cR = anchorIdx[k][s + 1];
      const int m = cR - cL;
      const int M = segUnifiedSpan[s];
      colMap[k][(size_t)cL] = uBase;
      colMap[k][(size_t)cR] = uBase + M;
      if (m == M) {
        for (int j = 1; j < m; ++j) colMap[k][(size_t)(cL + j)] = uBase + j;
      } else if (m > 1 && m < M) {
        double minW = 1e18, maxW = 0.0;
        for (int j = 0; j < m; ++j) {
          const double wj = subGrids[k].xs[(size_t)(cL + j + 1)] - subGrids[k].xs[(size_t)(cL + j)];
          minW = std::min(minW, wj);
          maxW = std::max(maxW, wj);
        }
        const double spanPx = std::max(1.0, subGrids[k].xs[(size_t)cR] - subGrids[k].xs[(size_t)cL]);
        const double avgW = spanPx / static_cast<double>(m);
        if (maxW - minW <= std::max(10.0, avgW * 0.12)) {
          // Equal-width auto-laid-out sub-columns (e.g. hierarchical code | name | description
          // inside a wider M-column parent table): leading sub-columns take 1 logical column
          // each and the trailing description sub-column spans the remaining columns.
          for (int j = 1; j < m; ++j) colMap[k][(size_t)(cL + j)] = uBase + j;
        } else {
          const double xL = subGrids[k].xs[(size_t)cL];
          for (int j = 1; j < m; ++j) {
            const double frac = (subGrids[k].xs[(size_t)(cL + j)] - xL) / spanPx;
            int u = uBase + static_cast<int>(std::lround(frac * static_cast<double>(M)));
            const int lo = colMap[k][(size_t)(cL + j - 1)] + 1;
            const int hi = uBase + M - (m - j);
            colMap[k][(size_t)(cL + j)] = std::clamp(u, lo, hi);
          }
        }
      }
      uBase += M;
    }
  }

  outPolys->clear();
  outLogic->clear();
  int rowOffset = 0;
  for (size_t k = 0; k < K; ++k) {
    const auto& eg = subGrids[k];
    const int nRows = static_cast<int>(eg.ys.size()) - 1;
    for (size_t i = 0; i < eg.regions.size(); ++i) {
      const auto& rg = eg.regions[i];
      mineru::LogicPoint lp;
      lp.rowStart = rowOffset + rg.r0;
      lp.rowEnd = rowOffset + rg.r1;
      lp.colStart = colMap[k][(size_t)rg.c0];
      lp.colEnd = std::max(lp.colStart, colMap[k][(size_t)(rg.c1 + 1)] - 1);
      outPolys->push_back(eg.polygons[i]);
      outLogic->push_back(lp);
    }
    rowOffset += nRows;
  }
  return !outPolys->empty() && outPolys->size() == outLogic->size();
}

// Ink-verified OCR-to-cell matching: prevents DBNet unclip overhangs from chopping edge
// glyphs across cell borders and filters tiny low-confidence no-ink boxes.
inline std::map<int, std::vector<mineru::OcrItem>> matchOcrCellWithInk(
    const std::vector<mineru::OcrItem>& dtRecBoxes,
    const std::vector<mineru::Poly4x2>& cwPolygons, const cv::Mat& bgr) {
  std::map<int, std::vector<mineru::OcrItem>> matched;
  if (dtRecBoxes.empty() || cwPolygons.empty()) return matched;

  cv::Mat gray;
  if (!bgr.empty()) {
    if (bgr.channels() == 3)
      cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
    else if (bgr.channels() == 4)
      cv::cvtColor(bgr, gray, cv::COLOR_BGRA2GRAY);
    else
      gray = bgr;
  }
  bool highContrastDarkInkPage = false;
  if (!gray.empty()) {
    int validSamples = 0, darkInkSamples = 0;
    for (const auto& item : dtRecBoxes) {
      if (item.score < 0.88 || item.text.size() < 6) continue;
      const mineru::Rect4 r = quadToRect02(item.quad);
      const int x1 = std::clamp(static_cast<int>(std::ceil(r[0])) + 2, 0, gray.cols);
      const int x2 = std::clamp(static_cast<int>(std::floor(r[2])) - 2, 0, gray.cols);
      const int y1 = std::clamp(static_cast<int>(std::ceil(r[1])) + 1, 0, gray.rows);
      const int y2 = std::clamp(static_cast<int>(std::floor(r[3])) - 1, 0, gray.rows);
      if (x2 - x1 < 6 || y2 - y1 < 4) continue;
      const cv::Mat patch = gray(cv::Rect(x1, y1, x2 - x1, y2 - y1));
      double minV = 0.0, maxV = 0.0;
      cv::minMaxLoc(patch, &minV, &maxV);
      const double meanV = cv::mean(patch)[0];
      if (meanV >= 185.0) {
        ++validSamples;
        if (meanV >= 195.0 && minV <= 85.0) ++darkInkSamples;
        if (validSamples >= 64) break;
      }
    }
    highContrastDarkInkPage = (validSamples >= 12 && darkInkSamples * 10 >= validSamples * 6);
  }
  auto isFaintWatermarkGhostInCell = [&](const mineru::OcrItem& item,
                                         const mineru::Rect4& ocrBox,
                                         const mineru::Rect4& cellBox) -> bool {
    if (!highContrastDarkInkPage || gray.empty() || item.score >= 0.96 ||
        !isShortWatermarkGhostToken(item.text)) {
      return false;
    }
    const int x1 = std::clamp(
        static_cast<int>(std::ceil(std::max(ocrBox[0], cellBox[0] + 2.0))), 0, gray.cols);
    const int x2 = std::clamp(
        static_cast<int>(std::floor(std::min(ocrBox[2], cellBox[2] - 2.0))), 0, gray.cols);
    const int y1 = std::clamp(
        static_cast<int>(std::ceil(std::max(ocrBox[1], cellBox[1] + 2.0))), 0, gray.rows);
    const int y2 = std::clamp(
        static_cast<int>(std::floor(std::min(ocrBox[3], cellBox[3] - 2.0))), 0, gray.rows);
    if (x2 - x1 < 2 || y2 - y1 < 2) return true;
    const cv::Mat patch = gray(cv::Rect(x1, y1, x2 - x1, y2 - y1));
    double minV = 0.0, maxV = 0.0;
    cv::minMaxLoc(patch, &minV, &maxV);
    const double meanV = cv::mean(patch)[0];
    return meanV >= 195.0 && minV >= 118.0;
  };
  auto segmentHasTextInk = [&](const mineru::Rect4& ocrBox,
                               const mineru::Rect4& cellBox) -> bool {
    if (gray.empty()) return true;
    const int x1 = std::clamp(
        static_cast<int>(std::ceil(std::max(ocrBox[0], cellBox[0] + 2.0))), 0, gray.cols);
    const int x2 = std::clamp(
        static_cast<int>(std::floor(std::min(ocrBox[2], cellBox[2] - 2.0))), 0, gray.cols);
    const int y1 = std::clamp(
        static_cast<int>(std::ceil(std::max(ocrBox[1], cellBox[1] + 1.0))), 0, gray.rows);
    const int y2 = std::clamp(
        static_cast<int>(std::floor(std::min(ocrBox[3], cellBox[3] - 1.0))), 0, gray.rows);
    if (x2 - x1 < 3 || y2 - y1 < 3) return false;
    const cv::Mat patch = gray(cv::Rect(x1, y1, x2 - x1, y2 - y1));
    double minV = 0.0, maxV = 0.0;
    cv::minMaxLoc(patch, &minV, &maxV);
    if (maxV - minV < 38.0) return false;
    const double midV = (minV + maxV) * 0.5;
    const double meanV = cv::mean(patch)[0];
    cv::Mat inkMask;
    if (meanV >= midV)
      cv::compare(patch, midV - 8.0, inkMask, cv::CMP_LT);
    else
      cv::compare(patch, midV + 8.0, inkMask, cv::CMP_GT);
    return cv::countNonZero(inkMask) >= 4;
  };

  std::vector<mineru::Rect4> predBoxes;
  predBoxes.reserve(cwPolygons.size());
  for (const auto& p : cwPolygons) predBoxes.push_back(quadToRect02(p));

  const size_t nCells = predBoxes.size();
  for (const auto& gtBox : dtRecBoxes) {
    const mineru::Rect4 ocrBox = quadToRect02(gtBox.quad);
    const double ocrW = ocrBox[2] - ocrBox[0];
    const double ocrH = ocrBox[3] - ocrBox[1];
    const double ocrArea = ocrW * ocrH;

    std::vector<double> coverage(nCells, 0.0);
    std::vector<double> iou(nCells, 0.0);
    std::vector<double> interW(nCells, 0.0);
    std::vector<int> projectionIndices;
    std::vector<int> matchedIndices;
    int bestAnyIdx = -1;
    double bestAnyCov = 0.0;

    for (size_t ci = 0; ci < nCells; ++ci) {
      const mineru::Rect4& pb = predBoxes[ci];
      if (ocrBox[2] < pb[0] || ocrBox[0] > pb[2] || ocrBox[3] < pb[1] || ocrBox[1] > pb[3])
        continue;
      const double ix1 = std::max(ocrBox[0], pb[0]);
      const double iy1 = std::max(ocrBox[1], pb[1]);
      const double ix2 = std::min(ocrBox[2], pb[2]);
      const double iy2 = std::min(ocrBox[3], pb[3]);
      const double iw = std::max(0.0, ix2 - ix1);
      const double ih = std::max(0.0, iy2 - iy1);
      const double iArea = iw * ih;
      const double predArea = (pb[2] - pb[0]) * (pb[3] - pb[1]);
      const double uArea = ocrArea + predArea - iArea;

      interW[ci] = iw;
      const double outsideRatio = ocrArea > 0.0 ? (ocrArea - iArea) / ocrArea : 0.0;
      iou[ci] = (uArea != 0.0) ? (iArea / uArea) : 1.0;
      coverage[ci] = ocrArea > 0.0 ? (iArea / ocrArea) : 0.0;
      if (coverage[ci] > bestAnyCov) {
        bestAnyCov = coverage[ci];
        bestAnyIdx = static_cast<int>(ci);
      }
      if (outsideRatio < 0.6 || iou[ci] > 0.8) matchedIndices.push_back(static_cast<int>(ci));

      const double projYRatio = ocrH > 0.0 ? (ih / ocrH) : 0.0;
      if (projYRatio >= 0.6 && iw > 0.0) projectionIndices.push_back(static_cast<int>(ci));
    }

    const int bestIdx = matchedIndices.empty()
                            ? -1
                            : selectClearBestCell(matchedIndices, coverage, iou, ocrBox, predBoxes);

    // Guard single-cell OCR boxes with minor DBNet unclip overhang (< 16 px or < 25% of
    // the neighbor cell's width) from being falsely split across an adjacent column that
    // happens to have its own edge glyph ink near the shared border.
    bool allowProjSplit = (projectionIndices.size() > 1);
    if (allowProjSplit && bestIdx >= 0 && coverage[(size_t)bestIdx] >= 0.80) {
      bool hasSubstantialSecondary = false;
      for (int idx : projectionIndices) {
        if (idx == bestIdx) continue;
        const double cellW = std::max(1.0, predBoxes[(size_t)idx][2] - predBoxes[(size_t)idx][0]);
        const double minSecondaryW = std::max(16.0, std::min(28.0, cellW * 0.25));
        if (interW[(size_t)idx] >= minSecondaryW) {
          hasSubstantialSecondary = true;
          break;
        }
      }
      if (!hasSubstantialSecondary) allowProjSplit = false;
    }

    if (allowProjSplit) {
      const double minSegW = minProjectionSegmentWidth(gtBox.text, ocrBox);
      std::vector<int> filteredProj;
      for (int idx : projectionIndices) {
        if (interW[(size_t)idx] >= minSegW && segmentHasTextInk(ocrBox, predBoxes[(size_t)idx]))
          filteredProj.push_back(idx);
      }
      auto splitRes = splitCrossCellOcrResult(gtBox, ocrBox, predBoxes, filteredProj);
      if (!splitRes.empty()) {
        for (auto& kv : splitRes) matched[kv.first].push_back(std::move(kv.second));
        continue;
      }
    }

    if (bestIdx >= 0) {
      if (gtBox.score < 0.65 && ocrW <= 12.0 && ocrH <= 12.0 &&
          !segmentHasTextInk(ocrBox, predBoxes[(size_t)bestIdx])) {
        continue;
      }
      if (isFaintWatermarkGhostInCell(gtBox, ocrBox, predBoxes[(size_t)bestIdx])) {
        continue;
      }
      matched[bestIdx].push_back(gtBox);
      continue;
    }

    if (!matchedIndices.empty()) {
      std::vector<int> inkMatched;
      for (int idx : matchedIndices) {
        if (segmentHasTextInk(ocrBox, predBoxes[(size_t)idx])) inkMatched.push_back(idx);
      }
      auto splitRes = splitCrossCellOcrResult(gtBox, ocrBox, predBoxes, inkMatched);
      if (!splitRes.empty()) {
        for (auto& kv : splitRes) matched[kv.first].push_back(std::move(kv.second));
        continue;
      }
    }

    // Never drop unsplit OCR lines (e.g. text lines straddling a horizontal row boundary
    // 52%/48% where horizontal column-splitting does not apply): assign by box center
    // first, falling back to maximum overlap coverage.
    int fallbackIdx = -1;
    const double cx = (ocrBox[0] + ocrBox[2]) * 0.5;
    const double cy = (ocrBox[1] + ocrBox[3]) * 0.5;
    double bestCenterCov = 0.0;
    for (size_t ci = 0; ci < nCells; ++ci) {
      if (coverage[ci] < 0.15) continue;
      const mineru::Rect4& pb = predBoxes[ci];
      if (pb[0] <= cx && cx <= pb[2] && pb[1] <= cy && cy <= pb[3] &&
          coverage[ci] > bestCenterCov) {
        bestCenterCov = coverage[ci];
        fallbackIdx = static_cast<int>(ci);
      }
    }
    if (fallbackIdx < 0 && bestAnyIdx >= 0 && bestAnyCov >= 0.20) {
      fallbackIdx = bestAnyIdx;
    }
    if (fallbackIdx >= 0) {
      if (gtBox.score < 0.65 && ocrW <= 12.0 && ocrH <= 12.0 &&
          !segmentHasTextInk(ocrBox, predBoxes[(size_t)fallbackIdx])) {
        continue;
      }
      if (isFaintWatermarkGhostInCell(gtBox, ocrBox, predBoxes[(size_t)fallbackIdx])) {
        continue;
      }
      matched[fallbackIdx].push_back(gtBox);
    }
  }
  return matched;
}

// Re-recognizes empty (or empty-text) cells with tight-cropping around compact interior ink
// so tiny single-char glyphs (such as lone "/" or "-") are not shrunk away before CTC rec,
// while protecting against faint watermark strokes and splitting multi-line missed cells into
// individual text lines so single-line RecModel recovers the full cell text cleanly.
inline void fillBlankRecTight(const cv::Mat& bgr,
                              const std::vector<mineru::Poly4x2>& cwPolygons,
                              std::map<int, std::vector<mineru::OcrItem>>& cellBoxMap,
                              const mineru::BlankCellRecFn& recFn) {
  if (!recFn || bgr.empty()) return;
  std::vector<cv::Mat> crops;
  std::vector<int> cropCellIndices;

  for (size_t i = 0; i < cwPolygons.size(); ++i) {
    auto it = cellBoxMap.find(static_cast<int>(i));
    if (it != cellBoxMap.end()) {
      bool hasText = false;
      for (const auto& existing : it->second) {
        if (!trimSpaces(existing.text).empty()) {
          hasText = true;
          break;
        }
      }
      if (hasText) continue;
    }
    const auto& box = cwPolygons[i];
    const int x1 = static_cast<int>(box[0][0]) + 1;
    const int y1 = static_cast<int>(box[0][1]) + 1;
    const int x2 = static_cast<int>(box[2][0]) - 1;
    const int y2 = static_cast<int>(box[2][1]) - 1;
    if (x1 >= x2 || y1 >= y2 || x1 < 0 || y1 < 0 || x2 > bgr.cols || y2 > bgr.rows) continue;
    const double w = static_cast<double>(x2 - x1);
    const double h = static_cast<double>(y2 - y1);
    if (w / h > 20.0 || h / w > 20.0) continue;
    cv::Mat crop = bgr(cv::Rect(x1, y1, x2 - x1, y2 - y1));
    if (calculateContrastBgr(crop) <= 0.17) {
      mineru::OcrItem emptyItem;
      emptyItem.quad = box;
      emptyItem.rect = quadToRect02(box);
      emptyItem.score = 0.1;
      cellBoxMap[static_cast<int>(i)].push_back(std::move(emptyItem));
      continue;
    }
    std::vector<cv::Mat> cellSubCrops;
    if (crop.rows > 26 && crop.cols > 12) {
      cv::Mat gray;
      if (crop.channels() == 3)
        cv::cvtColor(crop, gray, cv::COLOR_BGR2GRAY);
      else if (crop.channels() == 4)
        cv::cvtColor(crop, gray, cv::COLOR_BGRA2GRAY);
      else
        gray = crop;
      const int marginX = std::min(3, crop.cols / 6);
      const int marginY = std::min(3, crop.rows / 6);
      int hist[256] = {};
      int bgTotal = 0;
      int minInteriorVal = 255;
      for (int r = marginY; r < crop.rows - marginY; ++r) {
        const uchar* gp = gray.ptr<uchar>(r);
        for (int c = marginX; c < crop.cols - marginX; ++c) {
          ++hist[gp[c]];
          ++bgTotal;
          if (gp[c] < minInteriorVal) minInteriorVal = gp[c];
        }
      }
      int bgVal = 255;
      if (bgTotal > 0) {
        int acc = 0;
        const int target = (bgTotal * 3) / 4;
        for (int v = 0; v < 256; ++v) {
          acc += hist[v];
          if (acc >= target) {
            bgVal = v;
            break;
          }
        }
      }
      // On crisp high-contrast cells (dark text on bright background, contrast >= 110),
      // raise the ink threshold above faint diagonal/logo watermarks (~30-55 diff) so
      // single-char cells ("/") crop only the live glyph instead of adjacent watermark strokes.
      const int maxContrast = bgVal - minInteriorVal;
      const int inkDiffThresh =
          (maxContrast >= 110) ? std::max(58, (maxContrast * 45) / 100) : 42;
      int ix0 = crop.cols, iy0 = crop.rows, ix1 = -1, iy1 = -1, inkCnt = 0;
      std::vector<int> rowInk((size_t)crop.rows, 0);
      for (int r = marginY; r < crop.rows - marginY; ++r) {
        const uchar* gp = gray.ptr<uchar>(r);
        for (int c = marginX; c < crop.cols - marginX; ++c) {
          if (bgVal - static_cast<int>(gp[c]) >= inkDiffThresh) {
            ix0 = std::min(ix0, c);
            iy0 = std::min(iy0, r);
            ix1 = std::max(ix1, c);
            iy1 = std::max(iy1, r);
            ++inkCnt;
            ++rowInk[(size_t)r];
          }
        }
      }
      if (inkCnt >= 4 && ix1 >= ix0 && iy1 >= iy0) {
        const int inkW = ix1 - ix0 + 1;
        const int inkH = iy1 - iy0 + 1;
        // Multi-line missed cell recovery: split stacked text lines along horizontal zero-ink
        // valleys so single-line RecModel recognizes every line cleanly instead of squashing
        // 2-6 lines together into garbled tokens.
        if (inkH >= 36 && inkW >= 12) {
          std::vector<std::pair<int, int>> lineSpans;
          int curStart = -1;
          int gapLen = 0;
          for (int r = iy0; r <= iy1; ++r) {
            if (rowInk[(size_t)r] > 0) {
              if (curStart < 0) curStart = r;
              gapLen = 0;
            } else if (curStart >= 0) {
              ++gapLen;
              if (gapLen >= 2) {
                const int endR = r - gapLen;
                if (endR - curStart + 1 >= 8) {
                  lineSpans.push_back({curStart, endR});
                }
                curStart = -1;
                gapLen = 0;
              }
            }
          }
          if (curStart >= 0 && iy1 - curStart + 1 >= 8) {
            lineSpans.push_back({curStart, iy1});
          }
          if (lineSpans.size() >= 2 && lineSpans.size() <= 8) {
            for (const auto& sp : lineSpans) {
              int lx0 = crop.cols, lx1 = -1;
              for (int r = sp.first; r <= sp.second; ++r) {
                const uchar* gp = gray.ptr<uchar>(r);
                for (int c = marginX; c < crop.cols - marginX; ++c) {
                  if (bgVal - static_cast<int>(gp[c]) >= inkDiffThresh) {
                    lx0 = std::min(lx0, c);
                    lx1 = std::max(lx1, c);
                  }
                }
              }
              if (lx1 < lx0) continue;
              const int lh = sp.second - sp.first + 1;
              const int padY = std::clamp(lh / 4, 2, 6);
              const int padX = std::clamp(std::max(lh / 2, 5), 5, 14);
              const int cx0 = std::max(0, lx0 - padX);
              const int cy0 = std::max(0, sp.first - padY);
              const int cx1 = std::min(crop.cols, lx1 + 1 + padX);
              const int cy1 = std::min(crop.rows, sp.second + 1 + padY);
              if (cx1 > cx0 && cy1 > cy0) {
                cellSubCrops.push_back(crop(cv::Rect(cx0, cy0, cx1 - cx0, cy1 - cy0)).clone());
              }
            }
          }
        }
        if (cellSubCrops.empty() && inkH >= 4 && inkW >= 2 && (inkH * 10 < crop.rows * 7)) {
          const int padY = std::clamp(inkH / 3, 4, 10);
          const int padX = std::clamp(std::max(inkH / 2, 6), 6, 16);
          const int cx0 = std::max(0, ix0 - padX);
          const int cy0 = std::max(0, iy0 - padY);
          const int cx1 = std::min(crop.cols, ix1 + 1 + padX);
          const int cy1 = std::min(crop.rows, iy1 + 1 + padY);
          if (cx1 > cx0 && cy1 > cy0) {
            cellSubCrops.push_back(crop(cv::Rect(cx0, cy0, cx1 - cx0, cy1 - cy0)).clone());
          }
        }
      }
    }
    if (cellSubCrops.empty()) {
      cellSubCrops.push_back(crop.clone());
    }
    for (auto& sc : cellSubCrops) {
      crops.push_back(std::move(sc));
      cropCellIndices.push_back(static_cast<int>(i));
    }
  }

  if (crops.empty()) return;
  const auto recResults = recFn(crops);
  if (recResults.size() != crops.size()) return;
  std::map<int, std::pair<std::string, double>> joinedByCell;
  for (size_t j = 0; j < cropCellIndices.size(); ++j) {
    const int ci = cropCellIndices[j];
    if (shouldDropBlankCellRecResult(recResults[j].first, recResults[j].second)) continue;
    const std::string piece = trimSpaces(mineru::escapeHtml(recResults[j].first));
    if (piece.empty()) continue;
    auto& acc = joinedByCell[ci];
    if (!acc.first.empty()) acc.first += "\n";
    acc.first += piece;
    acc.second = (acc.second <= 0.0) ? recResults[j].second : std::min(acc.second, recResults[j].second);
  }
  std::unordered_set<int> visitedCells(cropCellIndices.begin(), cropCellIndices.end());
  for (int ci : visitedCells) {
    const auto& box = cwPolygons[(size_t)ci];
    mineru::OcrItem item;
    item.quad = box;
    item.rect = quadToRect02(box);
    auto it = joinedByCell.find(ci);
    if (it != joinedByCell.end() && !it->second.first.empty()) {
      item.text = it->second.first;
      item.score = it->second.second;
      cellBoxMap[ci].clear();
      cellBoxMap[ci].push_back(std::move(item));
    } else if (cellBoxMap[ci].empty()) {
      item.score = 0.1;
      cellBoxMap[ci].push_back(std::move(item));
    }
  }
}

}  // namespace detail

// Full SelfDeveloped wired-table recovery (isolated from MinerU).
inline mineru::WiredTableOutput runWiredTableRecovery(
    const cv::Mat& bgr, const std::vector<mineru::OcrItem>& ocrItems, bool colorRules,
    GridSensitivity sensitivity, const mineru::BlankCellRecFn& recFn = nullptr) {
  mineru::WiredTableOutput out;
  std::vector<mineru::Poly4x2> polygons;
  if (!detail::extractStackedSubtableCells(bgr, colorRules, sensitivity, &polygons,
                                           &out.logicPoints)) {
    polygons = detail::extractCellPolygons(bgr, colorRules, sensitivity);
    if (polygons.empty()) return out;
    out.logicPoints = mineru::recoverTableLogicPoints(polygons, 10.0, 15.0);
    for (auto& poly : polygons) std::swap(poly[1], poly[3]);
  }

  auto cellBoxMap = detail::matchOcrCellWithInk(ocrItems, polygons, bgr);
  detail::fillBlankRecTight(bgr, polygons, cellBoxMap, recFn);

  std::map<int, std::vector<std::string>> cellTextMap;
  for (size_t i = 0; i < polygons.size(); ++i) {
    auto it = cellBoxMap.find(static_cast<int>(i));
    if (it == cellBoxMap.end() || it->second.empty()) continue;
    std::vector<mineru::Rect4> rects;
    std::vector<mineru::OcrFragment> frags;
    for (const auto& item : it->second) {
      if (item.text.empty()) continue;
      mineru::Rect4 r = detail::quadToRect02(item.quad);
      rects.push_back(r);
      frags.push_back({r, item.text});
    }
    if (frags.empty()) continue;
    const auto sortedIdx = mineru::sortedOcrBoxes(rects, 0.3);
    std::vector<mineru::OcrFragment> ordered;
    ordered.reserve(sortedIdx.size());
    for (int k : sortedIdx) ordered.push_back(std::move(frags[(size_t)k]));
    const auto rows = mineru::gatherOcrListByRow(std::move(ordered), 0.3, false);
    std::vector<std::string> lines;
    lines.reserve(rows.size());
    for (const auto& row : rows) lines.push_back(row.text);
    detail::normalizeCjkCellParentheses(lines);
    cellTextMap[static_cast<int>(i)] = std::move(lines);
  }

  // Preserve full-width title line(s) sitting cleanly above the top horizontal rule.
  if (!polygons.empty() && !out.logicPoints.empty()) {
    double tableX0 = 1e18, tableY0 = 1e18, tableX1 = -1e18, tableY1 = -1e18;
    int maxCol = 0;
    for (size_t i = 0; i < polygons.size(); ++i) {
      for (int k = 0; k < 4; ++k) {
        tableX0 = std::min(tableX0, polygons[i][k][0]);
        tableY0 = std::min(tableY0, polygons[i][k][1]);
        tableX1 = std::max(tableX1, polygons[i][k][0]);
        tableY1 = std::max(tableY1, polygons[i][k][1]);
      }
      maxCol = std::max(maxCol, out.logicPoints[i].colEnd);
    }
    const double maxAboveGap = std::max(80.0, (tableY1 - tableY0) * 0.25);
    std::vector<mineru::Rect4> titleRects;
    std::vector<mineru::OcrFragment> titleFrags;
    for (const auto& item : ocrItems) {
      if (item.text.empty()) continue;
      const mineru::Rect4 r = detail::quadToRect02(item.quad);
      const double cx = 0.5 * (r[0] + r[2]);
      const double cy = 0.5 * (r[1] + r[3]);
      if (cy < tableY0 - 2.0 && r[3] <= tableY0 + 6.0 && (tableY0 - cy) <= maxAboveGap &&
          cx >= tableX0 - 20.0 && cx <= tableX1 + 20.0) {
        titleRects.push_back(r);
        titleFrags.push_back({r, item.text});
      }
    }
    if (!titleFrags.empty()) {
      const auto sortedIdx = mineru::sortedOcrBoxes(titleRects, 0.3);
      std::vector<mineru::OcrFragment> ordered;
      ordered.reserve(sortedIdx.size());
      for (int k : sortedIdx) ordered.push_back(std::move(titleFrags[(size_t)k]));
      const auto titleRows = mineru::gatherOcrListByRow(std::move(ordered), 0.3, false);
      const int nTitle = static_cast<int>(titleRows.size());
      if (nTitle > 0) {
        std::vector<mineru::Poly4x2> newPolys;
        std::vector<mineru::LogicPoint> newLogic;
        std::map<int, std::vector<std::string>> newTextMap;
        newPolys.reserve(polygons.size() + (size_t)nTitle);
        newLogic.reserve(out.logicPoints.size() + (size_t)nTitle);
        for (int r = 0; r < nTitle; ++r) {
          const mineru::Rect4& tr = titleRows[(size_t)r].box;
          mineru::Poly4x2 tp;
          tp[0] = {tableX0, tr[1]};
          tp[1] = {tableX1, tr[1]};
          tp[2] = {tableX1, tr[3]};
          tp[3] = {tableX0, tr[3]};
          newPolys.push_back(tp);
          newLogic.push_back({r, r, 0, maxCol});
          std::vector<std::string> tLines{titleRows[(size_t)r].text};
          detail::normalizeCjkCellParentheses(tLines);
          newTextMap[r] = std::move(tLines);
        }
        for (size_t i = 0; i < polygons.size(); ++i) {
          newPolys.push_back(polygons[i]);
          mineru::LogicPoint lp = out.logicPoints[i];
          lp.rowStart += nTitle;
          lp.rowEnd += nTitle;
          newLogic.push_back(lp);
          auto it = cellTextMap.find(static_cast<int>(i));
          if (it != cellTextMap.end()) {
            newTextMap[static_cast<int>(i) + nTitle] = std::move(it->second);
          }
        }
        polygons = std::move(newPolys);
        out.logicPoints = std::move(newLogic);
        cellTextMap = std::move(newTextMap);
      }
    }
  }

  out.predHtml = mineru::plotHtmlTable(out.logicPoints, cellTextMap, polygons);
  out.cellPolygons = std::move(polygons);
  return out;
}

}  // namespace self_wired
}  // namespace tr
