#include "recognizer.h"

#include <opencv2/imgcodecs.hpp>

#include <algorithm>
#include <regex>
#include <cmath>
#include <cstdio>
#include <future>
#include <cstdlib>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>

#include "cloud_ocr.h"
#include "dl_models.h"
#include "image_decode.h"
#include "logger.h"
#include "mineru_table.h"
#include "mineru_vlm.h"
#include "vlm_policy.h"
#include "orientation.h"
#include "pdf_merge.h"
#include "pdf_render.h"
#include "pdf_text.h"
#include "pipeline.h"
#include "preprocess.h"
#include "profile.h"
#include "runtime_check.h"
#include "self_wired.h"
#include "table_candidates.h"
#include "table_scorer.h"
#include "tencent_ocr.h"
#include "win_path.h"
#include "wired_grid.h"

namespace tr {

namespace {

// Pure-CV check for an unambiguous, complete wired table grid (at least 3 full-width
// horizontal rules and 3 full-height vertical rules forming a closed rectangular frame).
// Used to override false `wireless_table` classifications when embedded barcodes, QR
// codes, formulas, or handwritten signatures distract the table classifier.
bool hasStrongWiredGrid(const cv::Mat& bgr) {
  const int h = bgr.rows, w = bgr.cols;
  if (h < 80 || w < 80) return false;

  cv::Mat hMask, vMask;
  const ActiveNeuralGridMasks* nm = currentNeuralGridMasks();
  if (nm && nm->rows == h && nm->cols == w && nm->hMask && nm->vMask &&
      !nm->hMask->empty() && !nm->vMask->empty()) {
    hMask = nm->hMask->clone();
    vMask = nm->vMask->clone();
  } else {
    cv::Mat gray;
    cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
    cv::Mat dark;
    cv::threshold(gray, dark, 175, 255, cv::THRESH_BINARY_INV);

    const int hk = std::max(40, w / 5);
    const int vk = std::max(40, h / 5);
    cv::morphologyEx(dark, hMask, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hk, 1)));
    cv::morphologyEx(dark, vMask, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, vk)));

    // Also detect 1-px pitch dotted borders (e.g. Excel hairline dotted gridlines [0,255,0,255]):
    // isolate 1-px-thin dots perpendicular to the rule axis before 3-px 1D closing so text strokes
    // are never bridged into fake lines.
    cv::Mat hDot = cv::Mat::zeros(h, w, CV_8U);
    cv::Mat vDot = cv::Mat::zeros(h, w, CV_8U);
    for (int y = 1; y + 1 < h; ++y) {
      const uchar* dPrev = dark.ptr<uchar>(y - 1);
      const uchar* dCur = dark.ptr<uchar>(y);
      const uchar* dNext = dark.ptr<uchar>(y + 1);
      uchar* hp = hDot.ptr<uchar>(y);
      uchar* vp = vDot.ptr<uchar>(y);
      for (int x = 1; x + 1 < w; ++x) {
        if (!dCur[x]) continue;
        if (!dPrev[x] && !dNext[x]) hp[x] = 255;
        if (!dCur[x - 1] && !dCur[x + 1]) vp[x] = 255;
      }
    }
    cv::Mat hDotClosed, hDotLine, vDotClosed, vDotLine;
    cv::morphologyEx(hDot, hDotClosed, cv::MORPH_CLOSE,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 1)));
    cv::morphologyEx(hDotClosed, hDotLine, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hk, 1)));
    cv::bitwise_or(hMask, hDotLine, hMask);
    cv::morphologyEx(vDot, vDotClosed, cv::MORPH_CLOSE,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, 3)));
    cv::morphologyEx(vDotClosed, vDotLine, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, vk)));
    cv::bitwise_or(vMask, vDotLine, vMask);
  }

  // Collect horizontal line y-clusters spanning >= 60% of image width (or >= 75% of table span).
  auto extractSpans = [](const cv::Mat& mask, bool horizontal, int minSpanPx) {
    struct LineSpan { int pos; int a; int b; };
    std::vector<LineSpan> raw;
    const int outer = horizontal ? mask.rows : mask.cols;
    const int inner = horizontal ? mask.cols : mask.rows;
    for (int i = 0; i < outer; ++i) {
      int lo = -1, hi = -1, cnt = 0;
      for (int j = 0; j < inner; ++j) {
        const uchar v = horizontal ? mask.at<uchar>(i, j) : mask.at<uchar>(j, i);
        if (v) {
          if (lo < 0) lo = j;
          hi = j;
          ++cnt;
        }
      }
      if (lo >= 0 && (hi - lo + 1) >= minSpanPx && cnt >= (int)((hi - lo + 1) * 0.65)) {
        raw.push_back({i, lo, hi});
      }
    }
    std::vector<LineSpan> merged;
    for (const auto& s : raw) {
      if (!merged.empty() && s.pos - merged.back().pos <= 6) {
        merged.back().a = std::min(merged.back().a, s.a);
        merged.back().b = std::max(merged.back().b, s.b);
      } else {
        merged.push_back(s);
      }
    }
    return merged;
  };

  const auto hLines = extractSpans(hMask, true, std::max(60, w / 2));
  const auto vLines = extractSpans(vMask, false, std::max(60, h / 2));
  if (hLines.size() < 3 || vLines.size() < 3) return false;

  // Verify the lines form a coherent closed rectangular table frame.
  const int tableW = hLines.front().b - hLines.front().a;
  const int tableH = vLines.front().b - vLines.front().a;
  if (tableW < w / 2 || tableH < h / 2) return false;

  int hSpanning = 0;
  for (const auto& hl : hLines) {
    if (hl.b - hl.a >= (int)(tableW * 0.80)) ++hSpanning;
  }
  int vSpanning = 0;
  for (const auto& vl : vLines) {
    if (vl.b - vl.a >= (int)(tableH * 0.80)) ++vSpanning;
  }
  return hSpanning >= 3 && vSpanning >= 3;
}

// Symmetric pure-CV guard for the opposite classification error: academic/financial
// "booktabs" / three-line tables that have crisp horizontal rules but ZERO vertical
// borders (not even faint gray ones). PP-LCNet frequently misclassifies these as
// `wired_table`, which routes them to wired cell detectors that expect vertical walls.
bool hasHorizontalOnlyRules(const cv::Mat& bgr) {
  const int h = bgr.rows, w = bgr.cols;
  if (h < 36 || w < 80) return false;

  cv::Mat gray;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
  cv::Mat dark;
  cv::threshold(gray, dark, 190, 255, cv::THRESH_BINARY_INV);

  const int hk = std::max(30, w / 5);
  cv::Mat hMask;
  cv::morphologyEx(dark, hMask, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hk, 1)));

  struct HSpan { int y; int x0; int x1; };
  std::vector<HSpan> hLines;
  const int minHSpan = std::max(40, w / 2);
  for (int y = 0; y < h; ++y) {
    const uchar* row = hMask.ptr<uchar>(y);
    int lo = -1, hi = -1, cnt = 0;
    for (int x = 0; x < w; ++x) {
      if (row[x]) {
        if (lo < 0) lo = x;
        hi = x;
        ++cnt;
      }
    }
    if (lo >= 0 && (hi - lo + 1) >= minHSpan && cnt >= (int)((hi - lo + 1) * 0.65)) {
      if (!hLines.empty() && y - hLines.back().y <= 5) {
        hLines.back().x0 = std::min(hLines.back().x0, lo);
        hLines.back().x1 = std::max(hLines.back().x1, hi);
      } else {
        hLines.push_back({y, lo, hi});
      }
    }
  }
  if (hLines.empty()) {
    // Pure borderless table check: confirm zero horizontal AND zero vertical rules even
    // under sensitive gray + adaptive thresholding so faint-bordered wired tables stay wired.
    cv::Mat sDark, sAdp, sSrc;
    cv::threshold(gray, sDark, 228, 255, cv::THRESH_BINARY_INV);
    cv::adaptiveThreshold(gray, sAdp, 255, cv::ADAPTIVE_THRESH_MEAN_C,
                          cv::THRESH_BINARY_INV, 15, 6);
    cv::bitwise_or(sDark, sAdp, sSrc);

    const int shk = std::max(40, w / 4);
    const int svk = std::max(30, h / 5);
    cv::Mat shMask, svMask;
    cv::morphologyEx(sSrc, shMask, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(shk, 1)));
    cv::morphologyEx(sSrc, svMask, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, svk)));
    for (int y = 0; y < h; ++y) {
      const uchar* p = shMask.ptr<uchar>(y);
      int cnt = 0;
      for (int x = 0; x < w; ++x) cnt += p[x] ? 1 : 0;
      if (cnt >= shk) return false;
    }
    for (int x = 0; x < w; ++x) {
      int cnt = 0;
      for (int y = 0; y < h; ++y) cnt += svMask.at<uchar>(y, x) ? 1 : 0;
      if (cnt >= svk) return false;
    }
    return true;
  }
  if (hLines.size() < 2) return false;

  const int yTop = std::max(0, hLines.front().y - 2);
  const int yBot = std::min(h, hLines.back().y + 3);
  const int tableH = yBot - yTop;
  if (tableH < 24) return false;

  // Sensitive vertical-border probe inside the table's vertical span so even faint
  // gray (#E0E0E0) or colored vertical borders prevent overriding `wired_table`.
  cv::Mat roiGray = gray(cv::Rect(0, yTop, w, tableH));
  cv::Mat vDark, vAdp, vSrc;
  cv::threshold(roiGray, vDark, 228, 255, cv::THRESH_BINARY_INV);
  cv::adaptiveThreshold(roiGray, vAdp, 255, cv::ADAPTIVE_THRESH_MEAN_C,
                        cv::THRESH_BINARY_INV, 15, 6);
  cv::bitwise_or(vDark, vAdp, vSrc);

  const int vk = std::max(18, (int)(tableH * 0.40));
  if (vk >= tableH) return false;
  cv::Mat vMask;
  cv::morphologyEx(vSrc, vMask, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, vk)));

  // If ANY column has a continuous vertical border segment of length >= vk, it is not
  // a horizontal-only table.
  for (int x = 0; x < w; ++x) {
    int colCnt = 0;
    for (int y = 0; y < tableH; ++y) {
      if (vMask.at<uchar>(y, x)) ++colCnt;
    }
    if (colCnt >= vk) return false;
  }
  return true;
}

// Visually recovers leading checkbox glyphs (■ solid square / □ hollow square) that
// OCR detectors or recognizers frequently drop before list items inside table cells.
// Purely geometric: checks dark non-grid connected components immediately to the left
// of (or isolated at the left edge of) each OCR text box and verifies strict squareness,
// corner/border completeness, and interior fill ratio before prepending ■ or □.
void recoverVisualCheckboxes(const cv::Mat& bgr, std::vector<OcrBox>& ocrBoxes) {
  if (bgr.empty() || ocrBoxes.empty()) return;
  const int h = bgr.rows, w = bgr.cols;
  if (h < 60 || w < 60) return;

  cv::Mat gray;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
  cv::Mat dark;
  cv::threshold(gray, dark, 175, 255, cv::THRESH_BINARY_INV);

  const int hk = std::max(30, w / 10);
  const int vk = std::max(30, h / 8);
  cv::Mat hLines, vLines, grid, gridDil, ink;
  cv::morphologyEx(dark, hLines, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hk, 1)));
  cv::morphologyEx(dark, vLines, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, vk)));
  cv::bitwise_or(hLines, vLines, grid);
  cv::dilate(grid, gridDil, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
  cv::bitwise_and(dark, ~gridDil, ink);

  cv::Mat labels, stats, centroids;
  const int nComp = cv::connectedComponentsWithStats(ink, labels, stats, centroids, 8, CV_32S);

  struct CheckboxCand {
    int x = 0, y = 0, bw = 0, bh = 0;
    int kind = 0;  // 0 = □, 1 = ■, 2 = ☑
    int label = 0;
  };
  std::vector<CheckboxCand> cands;
  for (int i = 1; i < nComp; ++i) {
    const int x = stats.at<int>(i, cv::CC_STAT_LEFT);
    const int y = stats.at<int>(i, cv::CC_STAT_TOP);
    const int bw = stats.at<int>(i, cv::CC_STAT_WIDTH);
    const int bh = stats.at<int>(i, cv::CC_STAT_HEIGHT);
    const int area = stats.at<int>(i, cv::CC_STAT_AREA);
    if (bw < 7 || bh < 7 || bw > 30 || bh > 30) continue;
    const double ar = (double)bw / (double)bh;
    if (ar < 0.78 || ar > 1.28) continue;

    const double fill = (double)area / (double)(bw * bh);
    auto meanPatch = [&](int px0, int py0, int px1, int py1) {
      px0 = std::clamp(px0, 0, bw);
      px1 = std::clamp(px1, 0, bw);
      py0 = std::clamp(py0, 0, bh);
      py1 = std::clamp(py1, 0, bh);
      if (px1 <= px0 || py1 <= py0) return 0.0;
      int cnt = 0;
      for (int ry = py0; ry < py1; ++ry) {
        const int* lp = labels.ptr<int>(y + ry) + x;
        for (int rx = px0; rx < px1; ++rx) {
          if (lp[rx] == i) ++cnt;
        }
      }
      return (double)cnt / (double)((px1 - px0) * (py1 - py0));
    };

    // Checkboxes are neutral black/gray ink. A colored app/file icon or logo can also
    // threshold into a compact square, so reject components with noticeable chroma.
    double chromaSum = 0.0;
    int chromaCnt = 0;
    for (int ry = 0; ry < bh; ++ry) {
      const int* lp = labels.ptr<int>(y + ry) + x;
      const uchar* bp = bgr.ptr<uchar>(y + ry) + 3 * x;
      for (int rx = 0; rx < bw; ++rx) {
        if (lp[rx] != i) continue;
        const int b = bp[3 * rx], g = bp[3 * rx + 1], r = bp[3 * rx + 2];
        chromaSum += std::max({b, g, r}) - std::min({b, g, r});
        ++chromaCnt;
      }
    }
    if (chromaCnt == 0 || chromaSum / chromaCnt > 60.0) continue;

    // Reject inner radicals enclosed/overlapped by a larger ink component (e.g. '口' inside
    // '可'/'同'/'司'/'向'/'回'/'国'/'园'). Real standalone □/■/☑ have no larger ink CC
    // overlapping their bounding box (☑'s inner tick is strictly smaller than the frame).
    bool enclosedByLargerCc = false;
    const int nbY0 = std::max(0, y - 5), nbY1 = std::min(h, y + bh + 5);
    const int nbX0 = std::max(0, x - 5), nbX1 = std::min(w, x + bw + 5);
    for (int ry = nbY0; ry < nbY1 && !enclosedByLargerCc; ++ry) {
      const int* lp = labels.ptr<int>(ry);
      for (int rx = nbX0; rx < nbX1; ++rx) {
        const int j = lp[rx];
        if (j == 0 || j == i) continue;
        const int jx = stats.at<int>(j, cv::CC_STAT_LEFT);
        const int jy = stats.at<int>(j, cv::CC_STAT_TOP);
        const int jw = stats.at<int>(j, cv::CC_STAT_WIDTH);
        const int jh = stats.at<int>(j, cv::CC_STAT_HEIGHT);
        if ((jw > bw || jh > bh) && jx < x + bw && jx + jw > x && jy < y + bh && jy + jh > y) {
          enclosedByLargerCc = true;
          break;
        }
      }
    }
    if (enclosedByLargerCc) continue;

    if (fill >= 0.80) {
      const int q = std::max(2, std::min(bw, bh) / 4);
      if (bw <= 2 * q || bh <= 2 * q) continue;
      const double core = meanPatch(q, q, bw - q, bh - q);
      const double c1 = meanPatch(0, 0, q, q);
      const double c2 = meanPatch(bw - q, 0, bw, q);
      const double c3 = meanPatch(0, bh - q, q, bh);
      const double c4 = meanPatch(bw - q, bh - q, bw, bh);
      if (core >= 0.90 && std::min({c1, c2, c3, c4}) >= 0.75) {
        cands.push_back({x, y, bw, bh, 1, i});
      }
    } else if (fill >= 0.15 && fill <= 0.62) {
      const int t = std::max(2, std::min(bw, bh) / 4);
      if (bw <= 2 * t || bh <= 2 * t) continue;
      const double inner = meanPatch(t, t, bw - t, bh - t);
      if (inner > 0.08) continue;
      const double top = std::max(meanPatch(0, 0, bw, 1), meanPatch(0, 1, bw, 2));
      const double bot = std::max(meanPatch(0, bh - 1, bw, bh), meanPatch(0, bh - 2, bw, bh - 1));
      const double lft = std::max(meanPatch(0, 0, 1, bh), meanPatch(1, 0, 2, bh));
      const double rgt = std::max(meanPatch(bw - 1, 0, bw, bh), meanPatch(bw - 2, 0, bw - 1, bh));
      if (std::min({top, bot, lft, rgt}) >= 0.75) {
        // Distinguish hollow □ from checked ☑ whose interior tick is disconnected from the frame.
        int darkIn = 0;
        const int totIn = (bw - 2 * t) * (bh - 2 * t);
        for (int ry = t; ry < bh - t; ++ry) {
          const uchar* dp = dark.ptr<uchar>(y + ry) + x;
          for (int rx = t; rx < bw - t; ++rx) {
            if (dp[rx]) ++darkIn;
          }
        }
        const double innerDark = totIn > 0 ? (double)darkIn / (double)totIn : 0.0;
        if (innerDark <= 0.05) {
          cands.push_back({x, y, bw, bh, 0, i});
        } else if (innerDark >= 0.08 && innerDark <= 0.72) {
          cands.push_back({x, y, bw, bh, 2, i});
        }
      }
    }
  }
  if (cands.empty()) return;

  auto startsWithCheckbox = [](const std::string& s) {
    size_t p = 0;
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
    const std::string rest = s.substr(p);
    static const char* const kPrefixes[] = {
        "\xE2\x96\xA0",  // ■
        "\xE2\x96\xA1",  // □
        "\xE2\x98\x91",  // ☑
        "\xE2\x98\x90",  // ☐
        "\xE2\x9C\x93",  // ✓
        "\xE2\x9C\x94",  // ✔
        "\xE2\x88\x9A",  // √
        "\xE2\x98\x92",  // ☒
        "\xE5\x8F\xA3",  // 口 (avoid double-prefixing when rec read □ as 口)
    };
    for (const char* pre : kPrefixes) {
      const size_t len = std::strlen(pre);
      if (rest.size() >= len && rest.compare(0, len, pre) == 0) return true;
    }
    return false;
  };

  auto crossesVLineBetween = [&](int xA, int xB, int y0, int y1) {
    const int lo = std::clamp(std::min(xA, xB), 0, w - 1);
    const int hi = std::clamp(std::max(xA, xB), 0, w - 1);
    const int ry0 = std::clamp(y0, 0, h - 1);
    const int ry1 = std::clamp(y1, 0, h);
    for (int y = ry0; y < ry1; ++y) {
      const uchar* vp = vLines.ptr<uchar>(y);
      for (int x = lo; x <= hi; ++x) {
        if (vp[x]) return true;
      }
    }
    return false;
  };

  for (size_t bi = 0; bi < ocrBoxes.size(); ++bi) {
    auto& ob = ocrBoxes[bi];
    if (ob.text.empty() || startsWithCheckbox(ob.text)) continue;

    const int bx0 = (int)std::lround(ob.rect.x1);
    const int by0 = (int)std::lround(ob.rect.y1);
    const int bx1 = (int)std::lround(ob.rect.x2);
    const int by1 = (int)std::lround(ob.rect.y2);
    const int boxH = by1 - by0;
    const int boxW = bx1 - bx0;
    if (boxH < 10 || boxW < 10) continue;
    const double boxCy = 0.5 * (by0 + by1);

    int bestIdx = -1;
    int bestDist = 1000000;
    for (size_t ci = 0; ci < cands.size(); ++ci) {
      const auto& c = cands[ci];
      // Size relative to this text line.
      if (c.bh < (int)(boxH * 0.30) || c.bh > (int)(boxH * 1.20)) continue;
      const double cCy = c.y + 0.5 * c.bh;
      if (std::fabs(cCy - boxCy) > std::max(8.0, boxH * 0.42)) continue;

      // Reject top/bottom CJK '口' radicals (e.g. '只'/'名'/'台'/'合'/'古'/'员') that have
      // other ink strokes directly above or below them within the same text line's height.
      int aboveBelowInk = 0;
      const int vx0 = std::max(0, c.x), vx1 = std::min(w, c.x + c.bw);
      for (int ry = std::max(0, by0); ry < std::min(h, c.y) && aboveBelowInk < 3; ++ry) {
        const int* lp = labels.ptr<int>(ry);
        for (int rx = vx0; rx < vx1; ++rx) {
          if (lp[rx] != 0 && lp[rx] != c.label) ++aboveBelowInk;
        }
      }
      for (int ry = std::max(0, c.y + c.bh); ry < std::min(h, by1) && aboveBelowInk < 3; ++ry) {
        const int* lp = labels.ptr<int>(ry);
        for (int rx = vx0; rx < vx1; ++rx) {
          if (lp[rx] != 0 && lp[rx] != c.label) ++aboveBelowInk;
        }
      }
      if (aboveBelowInk >= 3) continue;
      const int cRight = c.x + c.bw;
      const int gap = bx0 - cRight;
      // Allow either immediately to the left of bx0, or sitting at the leftmost glyph
      // position inside bx0 (DB unclip often expands bx0 left past the checkbox while rec
      // drops ■/□). When inside bx0, verify no other dark ink precedes the candidate.
      const bool outsideLeft = (gap >= -3 && gap <= std::max(24, (int)(boxH * 1.6)));
      bool insideLeftEdge = false;
      if (!outsideLeft && c.x >= bx0 - 6 && c.x <= bx0 + std::max(24, (int)(boxH * 0.95))) {
        const int chkX0 = std::max(0, bx0);
        const int chkX1 = std::max(chkX0, c.x - 2);
        int preInk = 0;
        for (int ry = std::max(0, by0); ry < std::min(h, by1); ++ry) {
          const uchar* ip = ink.ptr<uchar>(ry);
          for (int rx = chkX0; rx < chkX1; ++rx) {
            if (ip[rx]) ++preInk;
          }
        }
        if (preInk < 6) {
          // Guard against mistaking the first already-recognized CJK glyph inside the
          // OCR box (e.g. square-framed '回'/'国'/'口'/'田'/'目') for a dropped checkbox:
          // (1) Reject known square-framed leading CJK characters when insideLeftEdge.
          // (2) Width-accounting check: if the remaining ink to the right of `c` is too
          //     narrow to hold all recognized glyphs in `ob.text`, then `c` itself is the
          //     first recognized glyph, not an extra dropped checkbox.
          bool isFirstChar = false;
          size_t lead = 0;
          while (lead < ob.text.size() && (unsigned char)ob.text[lead] <= ' ') ++lead;
          if (lead + 3 <= ob.text.size() && ((unsigned char)ob.text[lead] & 0xF0) == 0xE0) {
            static const char* kBoxCjk[] = {
                "\xE5\x9B\x9E", "\xE5\x9B\xBD", "\xE5\x9C\x8B", "\xE5\x8F\xA3",
                "\xE6\x97\xA5", "\xE7\x9B\xAE", "\xE7\x94\xB0", "\xE5\x9B\x9B",
                "\xE5\x9B\xA0", "\xE5\x9B\xAD", "\xE5\x9C\x92", "\xE5\x9B\xBE",
                "\xE5\x9C\x96", "\xE5\x9B\xBA", "\xE5\x9B\xA2", "\xE5\x9C\x98",
                "\xE5\x9C\x86", "\xE5\x9C\x93", "\xE5\x9B\xB4", "\xE5\x9C\x8D",
                "\xE5\x9B\xB0", "\xE5\x9B\x9A", "\xE5\x9C\x88", "\xE5\x9C\x83",
                "\xE7\x94\xB1", "\xE7\x94\xB2", "\xE7\x94\xB3", "\xE7\x94\xB5",
                "\xE7\x99\xBD", "\xE7\x99\xBE", "\xE8\x87\xAA", "\xE4\xB8\x94",
                "\xE5\x93\x81", "\xE6\x99\xB6"
            };
            const std::string firstUtf8 = ob.text.substr(lead, 3);
            for (const char* ch : kBoxCjk) {
              if (firstUtf8 == ch) {
                isFirstChar = true;
                break;
              }
            }
            if (!isFirstChar) {
              int nCjk = 0, nAscii = 0;
              for (size_t k = lead; k < ob.text.size();) {
                const unsigned char b0 = (unsigned char)ob.text[k];
                if (b0 >= 0xE0 && k + 2 < ob.text.size()) {
                  ++nCjk;
                  k += 3;
                } else if (b0 >= 0xC0 && k + 1 < ob.text.size()) {
                  ++nAscii;
                  k += 2;
                } else {
                  if (b0 > ' ') ++nAscii;
                  ++k;
                }
              }
              int inkRight = cRight;
              const int rxEnd = std::min(w, bx1);
              for (int ry = std::max(0, by0); ry < std::min(h, by1); ++ry) {
                const uchar* ip = ink.ptr<uchar>(ry);
                for (int rx = rxEnd - 1; rx > inkRight; --rx) {
                  if (ip[rx]) {
                    inkRight = rx;
                    break;
                  }
                }
              }
              const double remW = (double)(inkRight - cRight);
              const double estTextW = nCjk * (0.78 * c.bh) + nAscii * (0.38 * c.bh);
              if (estTextW > 0.0 && remW < estTextW) {
                isFirstChar = true;
              }
            }
          }
          if (!isFirstChar) insideLeftEdge = true;
        }
      }
      if (!outsideLeft && !insideLeftEdge) continue;

      // Ensure no vertical grid line separates the checkbox from the text box.
      // When insideLeftEdge, bx0 may have unclipped across the cell's own left border,
      // so check between cRight and the text to its right rather than back to bx0.
      const int vCheckX1 = outsideLeft ? bx0 : std::min(bx1, cRight + std::max(16, c.bw));
      if (crossesVLineBetween(cRight, vCheckX1, std::min(by0, c.y), std::max(by1, c.y + c.bh)))
        continue;

      // Ensure no OTHER OCR box covers this checkbox candidate.
      // Ignore an adjacent-column OCR box whose DB unclip slightly bled across a
      // vertical grid line separating its center from this checkbox.
      bool coveredByOther = false;
      const double cCx = c.x + 0.5 * c.bw;
      for (size_t oi = 0; oi < ocrBoxes.size(); ++oi) {
        if (oi == bi) continue;
        const auto& other = ocrBoxes[oi];
        if (cCx >= other.rect.x1 && cCx <= other.rect.x2 &&
            cCy >= other.rect.y1 && cCy <= other.rect.y2) {
          const double otherCx = 0.5 * (other.rect.x1 + other.rect.x2);
          const int oy0 = std::min(c.y, (int)std::lround(other.rect.y1));
          const int oy1 = std::max(c.y + c.bh, (int)std::lround(other.rect.y2));
          if (crossesVLineBetween((int)std::lround(otherCx), (int)std::lround(cCx), oy0, oy1)) {
            continue;
          }
          coveredByOther = true;
          break;
        }
      }
      if (coveredByOther) continue;

      // For hollow □ / checked ☑, also require clean whitespace to its left (not part of a word).
      if (c.kind != 1) {
        const int lx0 = std::max(0, c.x - std::max(8, c.bw));
        const int lx1 = std::max(0, c.x - 2);
        int leftPx = 0;
        for (int ry = std::max(0, c.y - 2); ry < std::min(h, c.y + c.bh + 2); ++ry) {
          const uchar* ip = ink.ptr<uchar>(ry);
          for (int rx = lx0; rx < lx1; ++rx) {
            if (ip[rx]) ++leftPx;
          }
        }
        if (leftPx >= 6) continue;
      }

      const int dist = std::abs(gap);
      if (dist < bestDist) {
        bestDist = dist;
        bestIdx = (int)ci;
      }
    }

    if (bestIdx >= 0) {
      const auto& c = cands[(size_t)bestIdx];
      const char* glyph = (c.kind == 1) ? "\xE2\x96\xA0 "
                        : (c.kind == 2) ? "\xE2\x98\x91 "
                                        : "\xE2\x96\xA1 ";
      ob.text = std::string(glyph) + ob.text;
      if (c.x < ob.rect.x1) {
        ob.rect.x1 = (double)c.x;
        if (ob.poly.size() == 4) {
          ob.poly[0].x = std::min(ob.poly[0].x, c.x);
          ob.poly[3].x = std::min(ob.poly[3].x, c.x);
        }
      }
    }
  }
}
// General-purpose post-processing for the SelfDeveloped pipeline:
//    isolated OCR 'S' -> '$' when paired with formatted numbers) into their adjacent
//    numeric column.
// 2. Prunes 100%-empty spacer columns on borderless/wireless tables (and interior
//    spacer columns on over-segmented wired tables, while preserving intentional
//    trailing empty columns on wired forms).
void normalizeTableColumns(TableResult& res) {
  const int R = (int)res.grid.size();
  if (R < 2) return;
  const int C = (int)res.grid[0].size();
  if (C < 2) return;
  for (int r = 1; r < R; ++r) {
    if ((int)res.grid[(size_t)r].size() != C) return;
  }

  auto trimWs = [](const std::string& s) -> std::string {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') ++a;
    while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
    return s.substr(a, b - a);
  };

  auto isStrictCurrency = [](const std::string& s) -> bool {
    static const char* kSyms[] = {
        "$", "\xE2\x82\xAC", "\xC2\xA3", "\xC2\xA5", "\xEF\xBF\xA5",
        "\xE2\x82\xB9", "\xE2\x82\xA9", "\xC2\xA2",
        "US$", "HK$", "NT$", "CA$", "AU$", "S$", "C$", "A$"
    };
    for (const char* sym : kSyms) {
      if (s == sym) return true;
    }
    return false;
  };

  auto hasDigit = [](const std::string& s) -> bool {
    for (unsigned char ch : s) {
      if (ch >= '0' && ch <= '9') return true;
    }
    return false;
  };

  auto isNumericOrDash = [&](const std::string& s) -> bool {
    if (s.empty()) return false;
    if (s == "-" || s == "--" || s == "\xE2\x80\x94" || s == "\xE2\x80\x93" ||
        s == "N/A" || s == "n/a") {
      return true;
    }
    int digits = 0, letters = 0;
    for (unsigned char ch : s) {
      if (ch >= '0' && ch <= '9') ++digits;
      else if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) ++letters;
    }
    return digits >= 1 && letters <= 1;
  };

  auto isFormattedFinancialNum = [&](const std::string& s) -> bool {
    int digits = 0, letters = 0;
    bool hasPunct = false;
    for (unsigned char ch : s) {
      if (ch >= '0' && ch <= '9') ++digits;
      else if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) ++letters;
      else if (ch == ',' || ch == '.' || ch == '(' || ch == ')' || ch == '-') hasPunct = true;
    }
    return digits >= 1 && letters == 0 && (hasPunct || digits >= 2);
  };

  const bool hasSpans = ((int)res.spans.size() == R);
  auto getSpan = [&](int r, int c) -> CellSpan {
    if (hasSpans && c < (int)res.spans[(size_t)r].size()) {
      return res.spans[(size_t)r][(size_t)c];
    }
    return CellSpan{};
  };

  bool tableHasDollar = false;
  for (int r = 0; r < R && !tableHasDollar; ++r) {
    for (int c = 0; c < C; ++c) {
      if (res.grid[(size_t)r][(size_t)c].find('$') != std::string::npos) {
        tableHasDollar = true;
        break;
      }
    }
  }

  bool changed = false;
  std::vector<bool> emptiedByMerge((size_t)C, false);

  // Pass 0 (wireless_table only): Merge a sparse, disjoint header/sub-header column
  // (1-3 non-empty non-currency cells, at least 1 in top 3 rows, <= 1/3 of neighbor's
  // density) into its immediately adjacent right numeric data column (zero row overlap,
  // >= 3 cells with >= 70% numeric/dash). Fixes centered headers (including repeated
  // sub-headers in multi-panel financial tables) split from right-aligned numbers.
  if (res.tableCls == "wireless_table" && R >= 4 && C >= 3) {
    auto colUnspanned = [&](int col) -> bool {
      for (int r = 0; r < R; ++r) {
        const CellSpan sp = getSpan(r, col);
        if (sp.anchorRow >= 0 || sp.colspan > 1) return false;
      }
      return true;
    };
    for (int c = 0; c + 1 < C; ++c) {
      if (!colUnspanned(c) || !colUnspanned(c + 1)) continue;
      int totalC = 0, hdrCount = 0;
      bool hasCurrency = false;
      for (int r = 0; r < R; ++r) {
        const std::string lc = trimWs(res.grid[(size_t)r][(size_t)c]);
        if (lc.empty()) continue;
        ++totalC;
        if (r < 3) ++hdrCount;
        if (isStrictCurrency(lc) || lc == "S") hasCurrency = true;
      }
      if (hasCurrency || hdrCount < 1 || totalC < 1 || totalC > 3) continue;

      bool overlap = false;
      int rBody = 0, rNum = 0;
      for (int r = 0; r < R; ++r) {
        const std::string lc = trimWs(res.grid[(size_t)r][(size_t)c]);
        const std::string rc = trimWs(res.grid[(size_t)r][(size_t)(c + 1)]);
        if (!lc.empty() && !rc.empty()) {
          overlap = true;
          break;
        }
        if (!rc.empty()) {
          ++rBody;
          if (isNumericOrDash(rc)) ++rNum;
        }
      }
      if (overlap || rBody < 3 || totalC * 3 > rBody || rNum * 10 < rBody * 7) continue;

      for (int r = 0; r < R; ++r) {
        if (!trimWs(res.grid[(size_t)r][(size_t)c]).empty()) {
          res.grid[(size_t)r][(size_t)(c + 1)] = std::move(res.grid[(size_t)r][(size_t)c]);
          res.grid[(size_t)r][(size_t)c].clear();
        }
      }
      emptiedByMerge[(size_t)c] = true;
      changed = true;
    }
  }
  // Pass 0b: Collapse complementary zero-overlap split columns (e.g. SLANet+ splitting one
  // column into a header/partial column + an adjacent headerless partial column on faint or
  // dotted grids). Strict guardrails protect Debit/Credit tables: requires ZERO overlap on
  // ALL non-banner rows (including the header row), one column missing its header on the
  // first non-banner row, union density >= 85%, and >= 2 other dense columns in the table.
  if (R >= 5 && C >= 4) {
    auto spanCoversAdj = [&](int r, int c0, int c1) -> bool {
      if (!hasSpans) return false;
      const CellSpan sp0 = getSpan(r, c0);
      const CellSpan sp1 = getSpan(r, c1);
      if (sp0.anchorRow < 0 && sp0.colspan > 1) return (c0 + sp0.colspan > c1);
      if (sp0.anchorRow >= 0) return (sp1.anchorRow == sp0.anchorRow && sp1.anchorCol == sp0.anchorCol);
      return false;
    };
    auto tryMergeComplementary = [&](int leftC, int rightC) -> bool {
      int nonBannerRows = 0, firstUnspannedRow = -1;
      int cntL = 0, cntR = 0;
      for (int r = 0; r < R; ++r) {
        const CellSpan lSp = getSpan(r, leftC);
        const CellSpan rSp = getSpan(r, rightC);
        const bool lSpan = (lSp.anchorRow >= 0 || lSp.colspan > 1 || lSp.rowspan > 1);
        const bool rSpan = (rSp.anchorRow >= 0 || rSp.colspan > 1 || rSp.rowspan > 1);
        if (lSpan || rSpan) {
          if (spanCoversAdj(r, leftC, rightC) && lSp.rowspan <= 1 && rSp.rowspan <= 1) continue;
          return false;
        }
        ++nonBannerRows;
        if (firstUnspannedRow < 0) firstUnspannedRow = r;
        const std::string lt = trimWs(res.grid[(size_t)r][(size_t)leftC]);
        const std::string rt = trimWs(res.grid[(size_t)r][(size_t)rightC]);
        if (!lt.empty() && !rt.empty()) return false;  // must be 100% disjoint on every row
        if (!lt.empty()) {
          if (isStrictCurrency(lt) || lt == "S") return false;
          ++cntL;
        }
        if (!rt.empty()) {
          if (isStrictCurrency(rt) || rt == "S") return false;
          ++cntR;
        }
      }
      if (nonBannerRows < 4 || firstUnspannedRow < 0 || cntL < 1 || cntR < 1) return false;
      // Union must fill >= 85% of non-banner rows (e.g. 1+12=13/13 or 8+5=13/13).
      if ((cntL + cntR) * 100 < nonBannerRows * 85) return false;
      // Header row must have text in exactly one of the two columns (one is headerless).
      const bool hdrL = !trimWs(res.grid[(size_t)firstUnspannedRow][(size_t)leftC]).empty();
      const bool hdrR = !trimWs(res.grid[(size_t)firstUnspannedRow][(size_t)rightC]).empty();
      if (hdrL == hdrR) return false;
      // Table itself must have >= 2 other dense columns (>= 85% non-banner rows).
      int denseOthers = 0;
      for (int k = 0; k < C; ++k) {
        if (k == leftC || k == rightC) continue;
        int filled = 0;
        for (int r = firstUnspannedRow; r < R; ++r) {
          if (!trimWs(res.grid[(size_t)r][(size_t)k]).empty()) ++filled;
        }
        if (filled * 100 >= nonBannerRows * 85) ++denseOthers;
      }
      if (denseOthers < 2) return false;

      // Merge the sparser (or headerless) column into the denser column.
      const int dstCol = (cntR > cntL) ? rightC : leftC;
      const int srcCol = (dstCol == rightC) ? leftC : rightC;
      for (int r = 0; r < R; ++r) {
        const CellSpan sSp = getSpan(r, srcCol);
        if (sSp.anchorRow >= 0 || sSp.colspan > 1 || sSp.rowspan > 1) continue;
        if (!trimWs(res.grid[(size_t)r][(size_t)srcCol]).empty()) {
          res.grid[(size_t)r][(size_t)dstCol] = std::move(res.grid[(size_t)r][(size_t)srcCol]);
          res.grid[(size_t)r][(size_t)srcCol].clear();
        }
      }
      emptiedByMerge[(size_t)srcCol] = true;
      changed = true;
      return true;
    };
    for (int c = 0; c + 1 < C; ++c) {
      if (emptiedByMerge[(size_t)c] || emptiedByMerge[(size_t)(c + 1)]) continue;
      tryMergeComplementary(c, c + 1);
    }
  }
  // Pass A: Merge standalone accounting currency columns into adjacent numeric column.
  if (C >= 3) {
    for (int c = 0; c + 1 < C; ++c) {
      // Skip at most 1 completely empty unspanned spacer column between symbol and number.
      int rCol = c + 1;
      if (c + 2 < C) {
        bool nextEmpty = true;
        for (int r = 0; r < R; ++r) {
          const CellSpan sp = getSpan(r, c + 1);
          if (sp.anchorRow >= 0 || sp.colspan > 1 ||
              !trimWs(res.grid[(size_t)r][(size_t)(c + 1)]).empty()) {
            nextEmpty = false;
            break;
          }
        }
        if (nextEmpty) rCol = c + 2;
      }

      // A merged header row that spans BOTH column c and rCol (either anchored at (r, c)
      // with colspan reaching rCol, or covered by a wider super-header anchored to the left)
      // is expected above split (currency, number) pairs and should not block merging.
      auto spanCoversBoth = [&](int r) -> bool {
        if (!hasSpans) return false;
        const CellSpan sp = getSpan(r, c);
        const CellSpan rsp = getSpan(r, rCol);
        if (sp.anchorRow < 0 && sp.colspan > 1) {
          return (c + sp.colspan > rCol);
        }
        if (sp.anchorRow >= 0) {
          return (rsp.anchorRow == sp.anchorRow && rsp.anchorCol == sp.anchorCol);
        }
        return false;
      };

      bool spanBlocked = false;
      int nonEmpty = 0, strictCur = 0, sCount = 0;
      auto isMisreadDollar = [](const std::string& tok) -> bool {
        return tok == "S" || tok == "s" || tok == "\xC2\xA7";
      };
      for (int r = 0; r < R; ++r) {
        const CellSpan sp = getSpan(r, c);
        if (sp.anchorRow >= 0 || sp.colspan > 1) {
          if (spanCoversBoth(r)) continue;
          spanBlocked = true;
          break;
        }
        const std::string t = trimWs(res.grid[(size_t)r][(size_t)c]);
        if (t.empty()) continue;
        ++nonEmpty;
        if (isStrictCurrency(t)) ++strictCur;
        else if (isMisreadDollar(t)) ++sCount;
        else {
          spanBlocked = true;
          break;
        }
      }
      if (spanBlocked || nonEmpty == 0) continue;

      bool targetOk = true;
      int digitHits = 0;
      int formattedHits = 0;
      for (int r = 0; r < R; ++r) {
        const CellSpan sp = getSpan(r, c);
        if (sp.anchorRow >= 0 || sp.colspan > 1) continue;
        const std::string t = trimWs(res.grid[(size_t)r][(size_t)c]);
        if (t.empty()) continue;
        const CellSpan rsp = getSpan(r, rCol);
        if (rsp.anchorRow >= 0 || rsp.colspan > 1) {
          targetOk = false;
          break;
        }
        const std::string rt = trimWs(res.grid[(size_t)r][(size_t)rCol]);
        if (isMisreadDollar(t)) {
          if (isFormattedFinancialNum(rt)) {
            ++formattedHits;
          } else if (!(tableHasDollar && isNumericOrDash(rt))) {
            targetOk = false;
            break;
          }
        } else if (!isNumericOrDash(rt)) {
          targetOk = false;
          break;
        }
        if (hasDigit(rt)) ++digitHits;
      }
      if (!targetOk || digitHits == 0) continue;
      if (sCount > 0 && strictCur == 0 && sCount < 2 && !tableHasDollar && formattedHits == 0) {
        continue;
      }

      // Shift any spanning header anchor at (r, c) one column right to (r, c + 1) so
      // column c becomes completely free to drop in Pass B.
      if (hasSpans) {
        for (int r = 0; r < R; ++r) {
          const CellSpan sp = getSpan(r, c);
          if (sp.anchorRow < 0 && sp.colspan > 1 && c + sp.colspan > rCol) {
            const int newCs = sp.colspan - 1;
            const int rs = std::min(R - r, std::max(1, sp.rowspan));
            res.grid[(size_t)r][(size_t)(c + 1)] = std::move(res.grid[(size_t)r][(size_t)c]);
            res.grid[(size_t)r][(size_t)c].clear();
            res.spans[(size_t)r][(size_t)(c + 1)] = {rs, newCs, -1, -1};
            for (int dr = 0; dr < rs; ++dr) {
              res.spans[(size_t)(r + dr)][(size_t)c] = {1, 1, -1, -1};
              for (int dc = 0; dc < newCs; ++dc) {
                if (dr == 0 && dc == 0) continue;
                res.spans[(size_t)(r + dr)][(size_t)(c + 1 + dc)] = {1, 1, r, c + 1};
              }
            }
          }
        }
      }

      for (int r = 0; r < R; ++r) {
        const CellSpan sp = getSpan(r, c);
        if (sp.anchorRow >= 0 || sp.colspan > 1) continue;
        const std::string t = trimWs(res.grid[(size_t)r][(size_t)c]);
        if (t.empty()) continue;
        const std::string sym = isMisreadDollar(t) ? "$" : t;
        const std::string rt = trimWs(res.grid[(size_t)r][(size_t)rCol]);
        if (rt.rfind(sym, 0) != 0) {
          res.grid[(size_t)r][(size_t)rCol] = sym + rt;
        }
        res.grid[(size_t)r][(size_t)c].clear();
      }
      emptiedByMerge[(size_t)c] = true;
      changed = true;
    }
  }

  // Pre-Pass B2 (wireless financial tables): Collapse 100%-empty accounting currency-slot
  // columns that sit immediately left of a numeric data column and are only occupied by
  // spanning top-header anchors covering both columns (e.g. when a tiny "$" was missed by
  // OCR on low-res SEC financial tables, leaving a phantom empty slot under colspan=2).
  if (res.tableCls == "wireless_table" && hasSpans && R >= 4 && C >= 4) {
    for (int c = 1; c + 1 < C; ++c) {
      if (emptiedByMerge[(size_t)c] || emptiedByMerge[(size_t)(c + 1)]) continue;
      bool validSpacer = true;
      int headerAnchorCount = 0;
      int emptyBodyRows = 0;
      int rightBody = 0, rightNum = 0;
      for (int r = 0; r < R; ++r) {
        const CellSpan sp = getSpan(r, c);
        const CellSpan rsp = getSpan(r, c + 1);
        if (sp.anchorRow < 0 && sp.colspan > 1) {
          if (r < 3 && sp.rowspan == 1 && c + sp.colspan > c + 1) {
            ++headerAnchorCount;
            continue;
          }
          validSpacer = false;
          break;
        }
        if (sp.anchorRow >= 0) {
          if (rsp.anchorRow == sp.anchorRow && rsp.anchorCol == sp.anchorCol) continue;
          validSpacer = false;
          break;
        }
        if (sp.rowspan > 1) {
          validSpacer = false;
          break;
        }
        if (!trimWs(res.grid[(size_t)r][(size_t)c]).empty()) {
          validSpacer = false;
          break;
        }
        ++emptyBodyRows;
        if (rsp.anchorRow < 0 && rsp.colspan == 1) {
          const std::string rt = trimWs(res.grid[(size_t)r][(size_t)(c + 1)]);
          if (!rt.empty()) {
            ++rightBody;
            if (isNumericOrDash(rt)) ++rightNum;
          }
        }
      }
      const bool rightNumOk =
          (rightBody >= 3 && rightNum * 10 >= rightBody * 7) ||
          (rightBody >= 1 && rightNum == rightBody && headerAnchorCount == 1);
      if (!validSpacer || headerAnchorCount < 1 || emptyBodyRows < 3 || !rightNumOk) {
        continue;
      }
      for (int r = 0; r < R; ++r) {
        const CellSpan sp = getSpan(r, c);
        if (sp.anchorRow < 0 && sp.colspan > 1 && c + sp.colspan > c + 1) {
          const int newCs = sp.colspan - 1;
          res.grid[(size_t)r][(size_t)(c + 1)] = std::move(res.grid[(size_t)r][(size_t)c]);
          res.grid[(size_t)r][(size_t)c].clear();
          res.spans[(size_t)r][(size_t)c] = {1, 1, -1, -1};
          res.spans[(size_t)r][(size_t)(c + 1)] = {1, newCs, -1, -1};
          for (int dc = 1; dc < newCs; ++dc) {
            res.spans[(size_t)r][(size_t)(c + 1 + dc)] = {1, 1, r, c + 1};
          }
        }
      }
      emptiedByMerge[(size_t)c] = true;
      changed = true;
    }
  }

  // Pre-Pass B: If outer left column 0 has zero non-empty unspanned cells (>= 3 unspanned
  // rows) and is only occupied by full/wide single-row banner merges (colspan >= C - 1),
  // shift those banner anchors to column 1 so Pass B can prune the phantom left margin column.
  if (hasSpans && R >= 4 && C >= 3) {
    int unspannedRows = 0, bannerRows = 0;
    bool leftPhantom = true;
    for (int r = 0; r < R; ++r) {
      const CellSpan sp = getSpan(r, 0);
      if (sp.anchorRow < 0 && sp.colspan >= C - 1 && sp.rowspan == 1) {
        ++bannerRows;
      } else if (sp.anchorRow < 0 && sp.colspan == 1) {
        if (!trimWs(res.grid[(size_t)r][0]).empty()) {
          leftPhantom = false;
          break;
        }
        ++unspannedRows;
      } else {
        leftPhantom = false;
        break;
      }
    }
    if (leftPhantom && bannerRows >= 1 && bannerRows <= 2 && unspannedRows >= 3) {
      for (int r = 0; r < R; ++r) {
        const CellSpan sp = getSpan(r, 0);
        if (sp.anchorRow < 0 && sp.colspan >= C - 1 && sp.rowspan == 1) {
          const int newCs = sp.colspan - 1;
          res.grid[(size_t)r][1] = std::move(res.grid[(size_t)r][0]);
          res.grid[(size_t)r][0].clear();
          res.spans[(size_t)r][0] = {1, 1, -1, -1};
          res.spans[(size_t)r][1] = {1, newCs, -1, -1};
          for (int dc = 1; dc < newCs; ++dc) {
            res.spans[(size_t)r][(size_t)(1 + dc)] = {1, 1, r, 1};
          }
        }
      }
      emptiedByMerge[0] = true;
      changed = true;
    }
  }

  // Pass B: Prune 100%-empty spacer columns and 100%-covered phantom grid columns.
  std::vector<bool> colEmpty((size_t)C, true);
  std::vector<bool> colAnchorWide((size_t)C, false);
  std::vector<bool> colAllCoveredLeft((size_t)C, hasSpans);
  std::vector<int> colCoveredLeftCount((size_t)C, 0);
  for (int c = 0; c < C; ++c) {
    for (int r = 0; r < R; ++r) {
      if (!trimWs(res.grid[(size_t)r][(size_t)c]).empty()) {
        colEmpty[(size_t)c] = false;
      }
      const CellSpan sp = getSpan(r, c);
      if (sp.anchorRow < 0 && sp.colspan > 1) {
        colAnchorWide[(size_t)c] = true;
      }
      if (hasSpans && sp.anchorRow >= 0 && sp.anchorCol < c) {
        ++colCoveredLeftCount[(size_t)c];
      } else {
        colAllCoveredLeft[(size_t)c] = false;
      }
    }
  }

  int emptyInterior = 0;
  for (int c = 1; c + 1 < C; ++c) {
    if (colEmpty[(size_t)c] && !colAnchorWide[(size_t)c]) ++emptyInterior;
  }

  std::vector<bool> dropCol((size_t)C, false);
  int keptCount = 0;
  const bool isWireless = (res.tableCls == "wireless_table");
  for (int c = 0; c < C; ++c) {
    bool canDrop = colEmpty[(size_t)c] && !colAnchorWide[(size_t)c];
    if (canDrop) {
      if (isWireless || emptiedByMerge[(size_t)c] || colAllCoveredLeft[(size_t)c]) {
        dropCol[(size_t)c] = true;
      } else if (c > 0 && c + 1 < C && C >= 6 && emptyInterior >= 2 &&
                 emptyInterior * 2 < C) {
        dropCol[(size_t)c] = true;
      } else if (c == C - 1 && C >= 4 && R >= 4 && colCoveredLeftCount[(size_t)c] >= 2) {
        dropCol[(size_t)c] = true;
      }
    }
    if (!dropCol[(size_t)c]) ++keptCount;
  }

  if (keptCount >= 1 && keptCount < C) {
    std::vector<int> oldToNew((size_t)C, -1);
    int nc = 0;
    for (int c = 0; c < C; ++c) {
      if (!dropCol[(size_t)c]) oldToNew[(size_t)c] = nc++;
    }

    std::vector<std::vector<std::string>> newGrid((size_t)R, std::vector<std::string>((size_t)nc));
    for (int r = 0; r < R; ++r) {
      for (int c = 0; c < C; ++c) {
        if (oldToNew[(size_t)c] >= 0) {
          newGrid[(size_t)r][(size_t)oldToNew[(size_t)c]] = std::move(res.grid[(size_t)r][(size_t)c]);
        }
      }
    }
    res.grid = std::move(newGrid);

    if (hasSpans) {
      std::vector<std::vector<CellSpan>> newSpans((size_t)R, std::vector<CellSpan>((size_t)nc));
      for (int r = 0; r < R; ++r) {
        for (int c = 0; c < C; ++c) {
          const int tc = oldToNew[(size_t)c];
          if (tc < 0) continue;
          const CellSpan sp = getSpan(r, c);
          if (sp.anchorRow >= 0) continue;
          int newCs = 0;
          const int cEnd = std::min(C, c + std::max(1, sp.colspan));
          for (int k = c; k < cEnd; ++k) {
            if (!dropCol[(size_t)k]) ++newCs;
          }
          newCs = std::max(1, newCs);
          const int newRs = std::min(R - r, std::max(1, sp.rowspan));
          newSpans[(size_t)r][(size_t)tc] = {newRs, newCs, -1, -1};
          for (int dr = 0; dr < newRs; ++dr) {
            for (int dc = 0; dc < newCs; ++dc) {
              if (dr == 0 && dc == 0) continue;
              newSpans[(size_t)(r + dr)][(size_t)(tc + dc)] = {1, 1, r, tc};
            }
          }
        }
      }
      res.spans = std::move(newSpans);
    }

    if ((int)res.colPx.size() == C) {
      std::vector<double> newColPx;
      newColPx.reserve((size_t)nc);
      for (int c = 0; c < C; ++c) {
        if (!dropCol[(size_t)c]) newColPx.push_back(res.colPx[(size_t)c]);
      }
      res.colPx = std::move(newColPx);
    }
    changed = true;
  }

  // Pass C: Trim 100%-empty self-contained leading/trailing boundary rows
  // (e.g. SLANet_plus phantom colspan=C empty banner rows from top/bottom padding).
  {
    const int curR = (int)res.grid.size();
    const int curC = curR > 0 ? (int)res.grid[0].size() : 0;
    const bool curHasSpans = ((int)res.spans.size() == curR);
    auto isBoundaryRowEmptyAndSelfContained = [&](int r) -> bool {
      if (r < 0 || r >= curR || curC <= 0) return false;
      for (int c = 0; c < curC; ++c) {
        if (!trimWs(res.grid[(size_t)r][(size_t)c]).empty()) return false;
        if (curHasSpans && c < (int)res.spans[(size_t)r].size()) {
          const CellSpan& sp = res.spans[(size_t)r][(size_t)c];
          if (sp.rowspan > 1) return false;
          if (sp.anchorRow >= 0 && sp.anchorRow != r) return false;
        }
      }
      return true;
    };
    int topTrim = 0;
    while (curR - topTrim > 1 && isBoundaryRowEmptyAndSelfContained(topTrim)) ++topTrim;
    // Preserve intentional decorative/header empty top rows above a full-width
    // single-cell title banner (e.g. colored top bar above an A2:F2 merged title).
    if (topTrim > 0 && topTrim < curR) {
      int nextNonEmpty = 0;
      for (int c = 0; c < curC; ++c) {
        if (!trimWs(res.grid[(size_t)topTrim][(size_t)c]).empty()) ++nextNonEmpty;
      }
      const bool nextIsFullBanner =
          (curC >= 2 && curHasSpans && !res.spans[(size_t)topTrim].empty() &&
           res.spans[(size_t)topTrim][0].colspan >= curC);
      if (nextIsFullBanner || (curC >= 2 && nextNonEmpty <= 1)) {
        topTrim = 0;
      }
    }
    int botTrim = 0;
    while (curR - topTrim - botTrim > 1 &&
           isBoundaryRowEmptyAndSelfContained(curR - 1 - botTrim)) {
      ++botTrim;
    }
    if (topTrim > 0 || botTrim > 0) {
      const int keepR = curR - topTrim - botTrim;
      res.grid.erase(res.grid.begin() + (topTrim + keepR), res.grid.end());
      res.grid.erase(res.grid.begin(), res.grid.begin() + topTrim);
      if (curHasSpans) {
        res.spans.erase(res.spans.begin() + (topTrim + keepR), res.spans.end());
        res.spans.erase(res.spans.begin(), res.spans.begin() + topTrim);
        if (topTrim > 0) {
          for (auto& srow : res.spans) {
            for (auto& sp : srow) {
              if (sp.anchorRow >= 0) sp.anchorRow = std::max(0, sp.anchorRow - topTrim);
            }
          }
        }
      }
      if ((int)res.rowPx.size() == curR) {
        res.rowPx.erase(res.rowPx.begin() + (topTrim + keepR), res.rowPx.end());
        res.rowPx.erase(res.rowPx.begin(), res.rowPx.begin() + topTrim);
      }
      changed = true;
    }
  }

  if (changed) {
    const int newR = (int)res.grid.size();
    const int newC = newR > 0 ? (int)res.grid[0].size() : 0;
    res.html = "<html><body><table>";
    for (int r = 0; r < newR; ++r) {
      res.html += "<tr>";
      for (int c = 0; c < newC; ++c) {
        const CellSpan sp =
            (r < (int)res.spans.size() && c < (int)res.spans[(size_t)r].size())
                ? res.spans[(size_t)r][(size_t)c]
                : CellSpan{};
        if (sp.anchorRow >= 0) continue;
        std::string attrs;
        if (sp.colspan > 1) attrs += " colspan=\"" + std::to_string(sp.colspan) + "\"";
        if (sp.rowspan > 1) attrs += " rowspan=\"" + std::to_string(sp.rowspan) + "\"";
        res.html += "<td" + attrs + ">" + wired_detail::escapeHtml(res.grid[(size_t)r][(size_t)c]) + "</td>";
      }
      res.html += "</tr>";
    }
    res.html += "</table></body></html>";
  }
}

}  // namespace

struct Recognizer::Impl {
  ModelDirs dirs;
  ProvisionFn provision;
  bool reuseModels = false;
  HardwareProfile hwProfile;
  ModelEngineOptions engineOpts;
  // Populated only when reuseModels is set; run() is const, so these are mutable.
  // At most one cell detector is kept: a batch that mixes wired and wireless tables
  // reloads it when the table type changes rather than holding both 123 MB models.
  mutable std::unique_ptr<OcrPipeline> ocr;
  mutable std::unique_ptr<ClsModel> cls;
  mutable std::unique_ptr<ClsModel> docOri;
  mutable std::unique_ptr<LayoutDetModel> layoutDet;
  mutable std::unique_ptr<WiredLineSegModel> wiredLineSeg;
  mutable std::unique_ptr<StructModel> structure;
  mutable std::string structureDir_;
  mutable std::unique_ptr<CellDetModel> cell;
  mutable std::string cellDir_;
  mutable std::unique_ptr<mineru::VlmEngine> vlmEngine;
  mutable std::set<std::string> failedOptionalProvisions;

  static bool isOptionalModelReadyOnDisk(const std::string& dir, bool requireYml = true) {
    if (dir.empty()) return false;
    auto hasFile = [&](const char* name) {
      const DWORD attr = GetFileAttributesW(widenUtf8(dir + "/" + name).c_str());
      return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
    };
    const bool hasModel = hasFile("model.onnx") || hasFile("inference.onnx") ||
                          hasFile("inference.json") || hasFile("inference.pdmodel");
    return hasModel && (!requireYml || hasFile("inference.yml"));
  }

  void syncNeuralService() const {
    if (!dirs.preferDeepLearning) {
      setNeuralServicePaths({});
      return;
    }
    auto pickDir = [&](const std::string& explicitDir, const char* defSub) -> std::string {
      if (explicitDir == "__off__") return {};
      if (!explicitDir.empty()) return explicitDir;
      if (dirs.modelsRoot.empty()) return {};
      std::string cand = dirs.modelsRoot;
      if (!cand.empty() && cand.back() != '/' && cand.back() != '\\') cand.push_back('/');
      cand += defSub;
      return isOptionalModelReadyOnDisk(cand, false) ? cand : std::string{};
    };
    NeuralModelPaths np;
    np.uvdoc = pickDir(dirs.uvdoc, "UVDoc");
    np.superRes = pickDir(dirs.superRes, "RealESRGAN_x4v3");
    np.watermarkDet = pickDir(dirs.watermarkDet, "WatermarkDet_YOLO11");
    np.lama = pickDir(dirs.lama, "LaMa");
    setNeuralServicePaths(np);
  }

  std::string resolveEffectiveDir(const std::string& explicitDir, const char* defSub,
                                  bool requireYml = true) const {
    if (explicitDir == "__off__") return {};
    if (!explicitDir.empty()) return explicitDir;
    if (!dirs.preferDeepLearning || dirs.modelsRoot.empty()) return {};
    std::string cand = dirs.modelsRoot;
    if (!cand.empty() && cand.back() != '/' && cand.back() != '\\') cand.push_back('/');
    cand += defSub;
    return isOptionalModelReadyOnDisk(cand, requireYml) ? cand : std::string{};
  }

  bool ensureOptionalModel(const std::string& dir, const char* tag,
                           const std::atomic<bool>* cancel, bool requireYml = true) const {
    if (dir.empty()) return false;
    if (isOptionalModelReadyOnDisk(dir, requireYml)) return true;
    if (!provision || failedOptionalProvisions.count(dir)) return false;
    std::string err;
    if (!provision(dir, err)) {
      if (cancel && cancel->load()) throw Cancelled();
      failedOptionalProvisions.insert(dir);
      TR_LOG_WARN(tag, "optional model provision skipped (%s): %s", dir.c_str(), err.c_str());
      return false;
    }
    if (cancel && cancel->load()) throw Cancelled();
    if (!isOptionalModelReadyOnDisk(dir, requireYml)) {
      failedOptionalProvisions.insert(dir);
      return false;
    }
    return true;
  }

  const std::string& resolvePrimaryStructureDir(const std::string&) const {
    return dirs.structure;
  }

  void releaseCachedModelsForVlm() const {
    ocr.reset();
    cls.reset();
    docOri.reset();
    layoutDet.reset();
    wiredLineSeg.reset();
    structure.reset();
    structureDir_.clear();
    cell.reset();
    cellDir_.clear();
    releaseNeuralServiceModels();
  }

  // One image end to end. `isPdfPage` enables PDF-tuned OCR detection resolution,
  // zero-blur axis-aligned cropping, parallel low-confidence refinement, and dense
  // A4 portrait row-band slicing without affecting ordinary image Golden Tests.
  std::vector<TableResult> runImage(
      const cv::Mat& bgr, const ProgressFn& progress, const std::atomic<bool>* cancel,
      bool isPdfPage = false,
      const std::function<std::vector<cv::Mat>(const std::vector<cv::Rect>&)>& pdfRoiSupersampleFn =
          {}) const;

  // MinerU basic PP-OCR table pipeline (SLANet_plus TableMatch + wired TableRecover fallback).
  std::vector<TableResult> runImageMinerU(const cv::Mat& bgr, const ProgressFn& progress,
                                          const std::atomic<bool>* cancel,
                                          bool isPdfPage = false) const;

  // MinerU standard / advanced VLM table pipeline (MinerU2.5-Pro-1.2B via llama.cpp, CPU+GPU).
  std::vector<TableResult> runImageMinerUVlm(const cv::Mat& bgr, const ProgressFn& progress,
                                             const std::atomic<bool>* cancel,
                                             bool isPdfPage = false) const;

  // Structure and cell detection of one column strip of a dense wired table, using
  // the table's already-recognised OCR boxes shifted into strip coordinates. Only
  // used when rebuilding from the original image's grid lines fails.
  bool runStructureOnStrip(const cv::Mat& stripBgr, const std::vector<OcrBox>& fullOcr,
                           int xLeft, int xRight, const std::atomic<bool>* cancel,
                           TableResult* out) const;

  // Structure and cell detection of one horizontal row band of a tall dense table,
  // reusing already-recognised OCR boxes shifted into band coordinates.
  bool runStructureOnRowStrip(const cv::Mat& stripBgr, const std::vector<OcrBox>& fullOcr,
                              int yTop, int yBottom, const std::string& tableCls,
                              const std::atomic<bool>* cancel, TableResult* out) const;

  // Shared post-processing: detected cell boxes + structure tokens + OCR boxes ->
  // one table. `matchedOcrCount`, when given, receives the number of distinct OCR
  // boxes that landed in a cell (the dense-table reconstruction compares against it
  // so it cannot silently drop recognised text).
  TableResult assembleTableResult(const cv::Mat& bgr, const StructResult& structRes,
                                  const std::vector<Box>& rawCells,
                                  const std::vector<OcrBox>& ocrBoxes,
                                  const std::string& tableCls,
                                  const std::atomic<bool>* cancel,
                                  int* matchedOcrCount) const;
};

namespace {
// oneDNN is enabled for det and cell only. On Paddle 3.2.2 both are several times faster
// with bit-identical output (det 10.5 s -> 3.1 s, cell 4.1 s -> 1.9 s on the dense golden
// sheet). It stays off for rec (the clone-based parallel path is faster: oneDNN does not
// parallelize tiny 48-px crops well) and for struct (slower once the branches run
// concurrently). SNAP2EXCEL_ONEDNN="none" / "all" / a comma list overrides the defaults
// for measurement.
ModelEngineOptions defaultEngineOptions() {
  ModelEngineOptions o;
  o.det.enableOnednn = true;
  // RT-DETR-L cell_det loads 2.4x faster and uses ~330 MB less RAM on ORT CPU MLAS than
  // OpenVINO CPU while matching FP32 box coordinates; keep OpenVINO CPU for DBNet det.
  o.cell.enableOnednn = false;
  const char* env = std::getenv("SNAP2EXCEL_ONEDNN");
  if (!env || !*env) return o;
  const std::string list = env;
  auto has = [&](const char* name) {
    if (list == "all") return true;
    const std::string needle = std::string(",") + name + ",";
    return ("," + list + ",").find(needle) != std::string::npos;
  };
  if (list == "none") return o;
  o.det.enableOnednn = has("det");
  o.rec.enableOnednn = has("rec");
  o.cls.enableOnednn = has("cls");
  o.structure.enableOnednn = has("struct");
  o.cell.enableOnednn = has("cell");
  return o;
}

PaddleDevice resolvePaddleDevice(OcrDevice requested, int& gpuId) {
  OcrDevice eff = requested;
  if (eff == OcrDevice::Auto) {
    if (const char* env = std::getenv("SNAP2EXCEL_OCR_DEVICE"); env && *env) {
      std::string v = env;
      for (char& c : v) c = (char)std::tolower((unsigned char)c);
      if (v == "gpu" || v == "cuda" || v == "dml" || v == "directml") eff = OcrDevice::Gpu;
      else if (v == "cpu") eff = OcrDevice::Cpu;
      else if (v == "auto") eff = OcrDevice::Auto;
    }
  }
  if (gpuId == 0) {
    if (const char* envId = std::getenv("SNAP2EXCEL_OCR_GPU_ID"); envId && *envId) {
      const int parsed = std::atoi(envId);
      if (parsed >= 0) gpuId = parsed;
    }
  }
  switch (eff) {
    case OcrDevice::Gpu: return PaddleDevice::Gpu;
    case OcrDevice::Cpu: return PaddleDevice::Cpu;
    case OcrDevice::Auto:
    default: return PaddleDevice::Auto;
  }
}
}  // namespace

Recognizer::Recognizer(const ModelDirs& dirs, ProvisionFn provision, bool reuseModels)
    : impl_(std::make_shared<Impl>()) {
  impl_->dirs = dirs;
  impl_->provision = std::move(provision);
  impl_->reuseModels = reuseModels;
  impl_->syncNeuralService();
  impl_->hwProfile = detectHardwareProfile();
  impl_->engineOpts = defaultEngineOptions();
  const int cacheCap = impl_->hwProfile.onednnCacheCapacity;
  impl_->engineOpts.det.onednnCacheCapacity = cacheCap;
  impl_->engineOpts.cell.onednnCacheCapacity = cacheCap;
  // Adapt intra-op threads from P-cores and available RAM: low-memory machines stay
  // serial to avoid swap thrashing; multi-core machines size det/cls/struct/cell to
  // P-core budgets so E-cores do not stall OpenMP barriers.
  const int tBudget = impl_->hwProfile.tableBranchThreads;
  if (impl_->engineOpts.det.threads == 0) impl_->engineOpts.det.threads = tBudget;
  if (impl_->engineOpts.cls.threads == 0) impl_->engineOpts.cls.threads = tBudget;
  if (impl_->engineOpts.structure.threads == 0) impl_->engineOpts.structure.threads = tBudget;
  if (impl_->engineOpts.cell.threads == 0) impl_->engineOpts.cell.threads = tBudget;

  int gpuId = std::max(0, dirs.ocrGpuId);
  const PaddleDevice paddleDev = resolvePaddleDevice(dirs.ocrDevice, gpuId);
  auto applyDevice = [&](EngineOptions& eo) {
    eo.device = paddleDev;
    eo.gpuId = gpuId;
  };
  applyDevice(impl_->engineOpts.det);
  applyDevice(impl_->engineOpts.rec);
  applyDevice(impl_->engineOpts.cls);
  applyDevice(impl_->engineOpts.structure);
  applyDevice(impl_->engineOpts.cell);

  // On CUDA GPU, avoid spawning up to 12 Predictor::Clone() workers or running OCR and
  // table branches simultaneously (both multiply VRAM usage and cause stream contention).
  // CPU mode keeps the full multi-core HardwareProfile concurrency untouched.
  // Skip Paddle GPU probing for backends that never touch paddle_inference.dll so VLM and
  // Tencent Cloud runs do not trigger delay-loading Paddle or initializing nvcuda.dll.
  const bool needsPaddle = !dirs.useTencentOcr && !isMinerUVlmAlgorithm(dirs.tableAlgorithm);
  const bool useCuda =
      needsPaddle && (paddleDev != PaddleDevice::Cpu) && ortCudaEpAvailable(gpuId);
  const bool useOvGpu =
      needsPaddle && (paddleDev == PaddleDevice::Gpu) && !useCuda && openVinoGpuAvailable();
  const bool useDmlOnly =
      needsPaddle && (paddleDev == PaddleDevice::Gpu) && !useCuda && !useOvGpu &&
      ortDmlHardwareGpuAvailable(gpuId);
  if (useCuda) {
    impl_->hwProfile.allowParallelBranches = false;
    impl_->hwProfile.recWorkers = 1;
  } else if (const char* envW = std::getenv("SNAP2EXCEL_REC_WORKERS"); envW && *envW) {
    const int parsed = std::atoi(envW);
    if (parsed >= 1) impl_->hwProfile.recWorkers = parsed;
  }
  const char* gpuBackend = "cpu";
  std::string gpuName;
  if (useCuda) {
    gpuBackend = "cuda";
  } else if (useOvGpu) {
    gpuBackend = "openvino-gpu";
  } else if (useDmlOnly) {
    gpuBackend = "dml";
    gpuName = probeDxgiGpu(gpuId).description;
  } else if (needsPaddle && paddleDev == PaddleDevice::Auto) {
    gpuBackend = "auto";
    if (ortDmlEpAvailable()) {
      const DxgiGpuInfo dxgi = probeDxgiGpu(gpuId);
      if (dxgi.hasHardwareGpu) gpuName = dxgi.description;
    }
  }
  TR_LOG_INFO("recognizer",
              "init algo=%d reuse=%d cores=%d/%d mem_low=%d mem_high=%d parallel=%d rec_workers=%d paddle_gpu=%d backend=%s adapter=%s",
              (int)dirs.tableAlgorithm, reuseModels ? 1 : 0,
              impl_->hwProfile.perfCores, impl_->hwProfile.physicalCores,
              impl_->hwProfile.lowMemory ? 1 : 0, impl_->hwProfile.highMemory ? 1 : 0,
              impl_->hwProfile.allowParallelBranches ? 1 : 0, impl_->hwProfile.recWorkers,
              (useCuda || useDmlOnly) ? 1 : 0, gpuBackend,
              gpuName.empty() ? "-" : gpuName.c_str());
}

void Recognizer::releaseModels() const {
  impl_->ocr.reset();
  impl_->cls.reset();
  impl_->docOri.reset();
  impl_->layoutDet.reset();
  impl_->wiredLineSeg.reset();
  impl_->structure.reset();
  impl_->structureDir_.clear();
  impl_->cell.reset();
  impl_->cellDir_.clear();
  if (impl_->vlmEngine) impl_->vlmEngine->release();
  impl_->vlmEngine.reset();
  releaseNeuralServiceModels();
}

void Recognizer::setReuseModels(bool reuse) {
  impl_->reuseModels = reuse;
  if (impl_->ocr) impl_->ocr->setReuseModels(reuse);
  if (!reuse) releaseModels();
}

const ModelDirs& Recognizer::dirs() const { return impl_->dirs; }


void Recognizer::setProvision(ProvisionFn provision) {
  impl_->provision = std::move(provision);
  impl_->failedOptionalProvisions.clear();
}

void Recognizer::setEnhance(const EnhanceOptions& enhance) {
  impl_->dirs.enhance = enhance;
  if (impl_->ocr) impl_->ocr->setRefine(enhance.refineLowConf);
}

void Recognizer::setPdfOptions(const PdfOptions& pdf) {
  impl_->dirs.pdf = pdf;
}

void Recognizer::setImageCleanup(const ImageCleanupConfig& cleanup) {
  impl_->dirs.cleanup = cleanup;
}

void Recognizer::setWatermarkTextFilter(const std::string& filter) {
  impl_->dirs.watermarkTextFilter = filter;
}

void Recognizer::setTableAlgorithm(TableAlgorithm algorithm) {
  impl_->dirs.tableAlgorithm = algorithm;
}

void Recognizer::setVlmOptions(const VlmOptions& vlm) {
  if (impl_->dirs.vlm != vlm) {
    impl_->dirs.vlm = vlm;
    if (impl_->vlmEngine) impl_->vlmEngine->release();
    impl_->vlmEngine.reset();
  }
}

namespace {
void checkCancel(const std::atomic<bool>* cancel) {
  if (cancel && cancel->load()) throw Cancelled();
}

inline bool buildGeometryGrid(const std::vector<CellBox>& cells, const std::vector<OcrBox>& ocr,
                              int rows, int cols, std::vector<std::vector<std::string>>* grid,
                              std::vector<std::vector<CellSpan>>* spans);
inline bool structureIsRectangular(const std::vector<std::string>& structure);
inline std::vector<int> structureRowWidths(const std::vector<std::string>& structure);
inline bool detectorMergedCells(const std::vector<CellBox>& detected,
                                const std::vector<CellBox>& structure, int rows, int cols);

// Axis-aligned bounds of a structure model cell quad.
inline CellBox quadBounds(const std::array<int, 8>& q) {
  return {(double)std::min({q[0], q[2], q[4], q[6]}),
          (double)std::min({q[1], q[3], q[5], q[7]}),
          (double)std::max({q[0], q[2], q[4], q[6]}),
          (double)std::max({q[1], q[3], q[5], q[7]})};
}

// Measures column widths / row heights in pixels from the structure model's cell boxes.
// Walks the token stream directly rather than pred_html: every `<td` token consumes
// exactly one bbox entry, whereas pred_html drops cells that matched no OCR text and
// would shift the alignment. A colspan=5 header is one wide box, so its edges still pin
// down both boundaries it spans; every observed edge is averaged per grid boundary,
// which keeps the sheet's proportions close to the source image without letting one
// noisy box shift everything to its right.
void deriveGeometry(const std::vector<std::string>& structure,
                    const std::vector<std::array<int, 8>>& bbox,
                    std::vector<double>* colPx, std::vector<double>* rowPx) {
  struct Placed { int row, col, rowspan, colspan; const std::array<int, 8>* q; };
  std::vector<Placed> cells;
  std::vector<std::vector<bool>> occupied;
  int row = 0, col = 0, rows = 0, cols = 0;
  size_t bi = 0;
  int rowspan = 1, colspan = 1;
  bool inAttrs = false;

  auto place = [&]() {
    if (bi >= bbox.size()) return;
    while (occupied.size() > (size_t)row && col < (int)occupied[row].size() &&
           occupied[row][col])
      ++col;
    cells.push_back({row, col, rowspan, colspan, &bbox[bi++]});
    while ((int)occupied.size() < row + rowspan) occupied.emplace_back();
    for (auto& r : occupied)
      if ((int)r.size() < col + colspan) r.resize(col + colspan, false);
    for (int r = row; r < row + rowspan; ++r)
      for (int c = col; c < col + colspan; ++c) occupied[r][c] = true;
    cols = std::max(cols, col + colspan);
    col += colspan;
    rowspan = colspan = 1;
  };

  for (const auto& t : structure) {
    if (t == "<tr>") {
      col = 0;
      inAttrs = false;
    } else if (t == "</tr>") {
      rows = ++row;
    } else if (t == "<td>" || t == "<td></td>") {
      rowspan = colspan = 1;
      place();
    } else if (t == "<td") {
      rowspan = colspan = 1;
      inAttrs = true;
    } else if (inAttrs) {
      size_t cs = t.find("colspan=\"");
      size_t rs = t.find("rowspan=\"");
      if (cs != std::string::npos) colspan = std::atoi(t.c_str() + cs + 9);
      if (rs != std::string::npos) rowspan = std::atoi(t.c_str() + rs + 9);
      if (t == ">") {
        inAttrs = false;
        place();
      }
    }
  }
  if (cells.empty() || rows <= 0 || cols <= 0) return;

  std::vector<double> xSum(cols + 1, 0.0), xCnt(cols + 1, 0.0);
  std::vector<double> ySum(rows + 1, 0.0), yCnt(rows + 1, 0.0);
  for (const auto& c : cells) {
    const auto& q = *c.q;
    double x1 = std::min({q[0], q[2], q[4], q[6]});
    double x2 = std::max({q[0], q[2], q[4], q[6]});
    double y1 = std::min({q[1], q[3], q[5], q[7]});
    double y2 = std::max({q[1], q[3], q[5], q[7]});
    int c2 = std::min(c.col + c.colspan, cols);
    int r2 = std::min(c.row + c.rowspan, rows);
    if (c.col < cols) { xSum[c.col] += x1; xCnt[c.col] += 1; }
    if (c2 > 0) { xSum[c2] += x2; xCnt[c2] += 1; }
    if (c.row < rows) { ySum[c.row] += y1; yCnt[c.row] += 1; }
    if (r2 > 0) { ySum[r2] += y2; yCnt[r2] += 1; }
  }
  auto resolve = [](int count, const std::vector<double>& sum, const std::vector<double>& cnt) {
    std::vector<double> b(count + 1, 0.0);
    for (int i = 0; i <= count; ++i) b[i] = cnt[i] > 0 ? sum[i] / cnt[i] : 0.0;
    // Boundaries no cell touched interpolate between their neighbours.
    for (int i = 0; i <= count; ++i) {
      if (cnt[i] > 0) continue;
      int lo = i - 1, hi = i + 1;
      while (lo >= 0 && cnt[lo] == 0) --lo;
      while (hi <= count && cnt[hi] == 0) ++hi;
      if (lo >= 0 && hi <= count) b[i] = b[lo] + (b[hi] - b[lo]) * (i - lo) / (hi - lo);
      else if (lo >= 0) b[i] = b[lo];
      else if (hi <= count) b[i] = b[hi];
    }
    for (int i = 1; i <= count; ++i) b[i] = std::max(b[i], b[i - 1]);
    return b;
  };
  std::vector<double> bx = resolve(cols, xSum, xCnt);
  std::vector<double> by = resolve(rows, ySum, yCnt);
  colPx->clear();
  rowPx->clear();
  for (int c = 0; c < cols; ++c) colPx->push_back(std::max(8.0, bx[c + 1] - bx[c]));
  for (int r = 0; r < rows; ++r) rowPx->push_back(std::max(8.0, by[r + 1] - by[r]));
}

// ---------------------------------------------------------------------------
// Wide dense tables
// ---------------------------------------------------------------------------
// SLANet resizes its input so the longest side is 488 px. A 1200x850 sheet with
// ~43 rows therefore reaches the structure model at ~8 px per row, and it merges
// adjacent rows. Cutting the sheet into narrow column strips makes the strip height
// the longest side; the same table is then recognised at ~11 px per row and the
// rows come out correctly. Strips are re-read and stitched below, only when the
// full-image structure clearly under-counted rows.

// Vertical rule lines spanning most of the image height. Only neutral (grey/black)
// pixels count, so coloured header fills, white background and coloured text do not
// look like a full-height border.
inline std::vector<int> detectVerticalGridLines(
    const cv::Mat& bgr, bool colorRules = false,
    GridSensitivity sensitivity = GridSensitivity::Auto) {
  const int h = bgr.rows, w = bgr.cols;
  std::vector<int> lines;
  if (sensitivity == GridSensitivity::Auto || sensitivity == GridSensitivity::Standard) {
    std::vector<int> count((size_t)w, 0);
    for (int y = 0; y < h; ++y) {
      const uchar* row = bgr.ptr<uchar>(y);
      for (int x = 0; x < w; ++x) {
        const int b = row[3 * x], g = row[3 * x + 1], r = row[3 * x + 2];
        const int hi = std::max({b, g, r}), lo = std::min({b, g, r});
        if (hi - lo <= 24 && hi <= 210 && hi >= 60) ++count[(size_t)x];
      }
    }
    int runStart = -1, runEnd = -1;
    auto flush = [&]() {
      if (runStart < 0) return;
      const int center = (runStart + runEnd) / 2;
      if (lines.empty() || center - lines.back() >= 8) lines.push_back(center);
      runStart = runEnd = -1;
    };
    for (int x = 0; x < w; ++x) {
      if (count[(size_t)x] >= h * 55 / 100) {
        if (runStart < 0) runStart = x;
        runEnd = x;
      } else {
        flush();
      }
    }
    flush();
    if (lines.size() >= 10 || sensitivity == GridSensitivity::Standard) return lines;
  }

  // Adaptive fallback for faint, colored, uneven-lighting, or dashed vertical rules.
  auto extractFromTier = [&](wired_detail::MaskTier tier) {
    cv::Mat hMask, vMask;
    wired_detail::extractGridLineMasksAdaptive(bgr, &hMask, &vMask, colorRules, tier, nullptr);
    std::vector<int> colProj((size_t)w, 0);
    for (int x = 0; x < w; ++x) colProj[(size_t)x] = cv::countNonZero(vMask.col(x));
    const int minSpan = std::max(3, h * 35 / 100);
    std::vector<char> keep((size_t)w, 0);
    for (int x = 0; x < w; ++x) keep[(size_t)x] = colProj[(size_t)x] >= minSpan;
    return wired_detail::clusterProjectionPeaks(colProj, keep, 8);
  };

  if (sensitivity == GridSensitivity::High) {
    auto highLines = extractFromTier(wired_detail::MaskTier::High);
    return highLines.size() > lines.size() ? highLines : lines;
  }
  auto adaptLines = extractFromTier(wired_detail::MaskTier::Adaptive);
  if (adaptLines.size() >= 10) return adaptLines;
  auto highLines = extractFromTier(wired_detail::MaskTier::High);
  if (highLines.size() > adaptLines.size() && highLines.size() > lines.size()) return highLines;
  return adaptLines.size() > lines.size() ? adaptLines : lines;
}

// Distinct text rows from the OCR boxes' vertical centres. A merged header whose text
// is one line counts once, so this is a lower bound on the true row count.
inline int estimateOcrRows(const std::vector<OcrBox>& boxes) {
  if (boxes.empty()) return 0;
  std::vector<double> heights, centers;
  heights.reserve(boxes.size());
  centers.reserve(boxes.size());
  for (const auto& b : boxes) {
    heights.push_back(b.rect.y2 - b.rect.y1);
    centers.push_back((b.rect.y1 + b.rect.y2) * 0.5);
  }
  std::sort(heights.begin(), heights.end());
  const double tol = std::max(4.0, heights[heights.size() / 2] * 0.75);
  std::sort(centers.begin(), centers.end());
  int rows = 1;
  for (size_t i = 1; i < centers.size(); ++i)
    if (centers[i] - centers[i - 1] > tol) ++rows;
  return rows;
}

// Detects an over-segmented grid: a logical row whose multi-line cell was emitted by the
// structure model as one <tr> per visual line leaves many continuation rows with only a
// fraction of the columns filled. When >=35% of rows are far emptier than a full row, the
// wired CV rebuild is allowed to MERGE rows (a net row reduction) instead of only adding
// rows. `denseRows` receives the count of genuinely populated rows, a floor the rebuild
// must never go below.
inline bool isOverSegmented(const std::vector<std::vector<std::string>>& grid, int* denseRows) {
  *denseRows = 0;
  if (grid.size() < 4 || grid[0].empty()) return false;
  std::vector<int> nnz;
  nnz.reserve(grid.size());
  for (const auto& row : grid) {
    int k = 0;
    for (const auto& c : row)
      if (!c.empty()) ++k;
    nnz.push_back(k);
  }
  std::vector<int> sorted = nnz;
  std::sort(sorted.begin(), sorted.end());
  const int full = sorted[(size_t)(sorted.size() * 9 / 10)];  // ~90th percentile fill
  if (full < 3) return false;
  int sparse = 0, dense = 0;
  for (int k : nnz) {
    if (k * 2 <= full)
      ++sparse;
    else
      ++dense;
  }
  *denseRows = dense;
  return (double)sparse / (double)nnz.size() >= 0.35;
}

// Ultra-wide wired tables: the structure model collapses many narrow columns and the
// whole-image OCR detector downscales so much that adjacent cells' text is merged into a
// single box. Rebuild the grid from the table's OWN rules at full resolution (columns and
// rows from the line masks, merged cells from absent borders) and RE-RECOGNIZE each cell
// crop at native resolution. Gated to wide tables; returns false unless the recovered
// grid matches the current row count and recovers many more columns.
inline bool recoverWideTableByRules(const cv::Mat& bgr, const std::vector<OcrBox>& ocrBoxes,
                                    int outerRows, int outerCols, int ocrRows, bool colorRules,
                                    GridSensitivity sensitivity,
                                    const std::function<std::vector<std::string>(
                                        const std::vector<cv::Mat>&)>& recBatch,
                                    TableResult* out) {
  cv::Mat gray;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
  const bool implausible = outerRows < 2;  // SLANet gave a garbage ~single-row grid

  auto tryTier = [&](wired_detail::MaskTier tier) -> bool {
    cv::Mat hMask, vMask;
    wired_detail::GridContrastProfile prof;
    wired_detail::extractGridLineMasksAdaptive(bgr, &hMask, &vMask, colorRules, tier, &prof);
    const WiredGridConfig cfg = wired_detail::makeAdaptiveConfig(WiredGridConfig{}, prof, tier);

    std::vector<int> xs, ys;
    if (!wired_detail::detectGridCoordinates(hMask, vMask, ocrBoxes,
                                             implausible ? 0 : outerCols, &xs, &ys, cfg))
      return false;
    const int C = (int)xs.size() - 1;
    const int R = (int)ys.size() - 1;
    if (implausible) {
      // Trust the rule grid when it forms a real table: many columns and rows consistent
      // with the OCR text-line count. The outer grid is unusable here.
      if (C < 9 || R < 2) return false;
      if (R < (int)(ocrRows * 0.6) || R > ocrRows + std::max(4, ocrRows / 2)) return false;
    } else {
      if (C < outerCols + 3 || C < 9) return false;             // must recover many columns
      if (R < outerRows - 3 || R > outerRows + std::max(2, outerRows / 3)) return false;
    }

    std::vector<wired_detail::CellRegion> regions;
    if (!wired_detail::buildMergedCellsFromMasks(hMask, vMask, gray, xs, ys, cfg, &regions, &bgr) ||
        regions.empty()) {
      // Non-rectangular DSU components: fall back to single-cell regions so the data is
      // still re-recognized (merged titles may be split, but the data grid is recovered).
      regions.clear();
      for (int r = 0; r < R; ++r)
        for (int c = 0; c < C; ++c) regions.push_back(wired_detail::CellRegion{r, c, r, c, 1});
    }

    TableResult res;
    res.tableCls = "wired_table";
    res.grid.assign((size_t)R, std::vector<std::string>((size_t)C));
    res.spans.assign((size_t)R, std::vector<CellSpan>((size_t)C));
    res.colPx.resize((size_t)C);
    for (int c = 0; c < C; ++c) res.colPx[(size_t)c] = (double)(xs[(size_t)c + 1] - xs[(size_t)c]);
    res.rowPx.resize((size_t)R);
    for (int r = 0; r < R; ++r) res.rowPx[(size_t)r] = (double)(ys[(size_t)r + 1] - ys[(size_t)r]);

    // Crop each (merged) cell region and batch-recognize at native resolution.
    std::vector<cv::Mat> crops;
    std::vector<size_t> owner;  // index into regions for each crop
    for (size_t k = 0; k < regions.size(); ++k) {
      const auto& reg = regions[k];
      int x1 = xs[(size_t)reg.c0], x2 = xs[(size_t)reg.c1 + 1];
      int y1 = ys[(size_t)reg.r0], y2 = ys[(size_t)reg.r1 + 1];
      const int pad = 2;
      x1 = std::clamp(x1 + pad, 0, bgr.cols);
      y1 = std::clamp(y1 + pad, 0, bgr.rows);
      x2 = std::clamp(x2 - pad, 0, bgr.cols);
      y2 = std::clamp(y2 - pad, 0, bgr.rows);
      if (x2 - x1 < 4 || y2 - y1 < 4) continue;
      crops.push_back(bgr(cv::Rect(x1, y1, x2 - x1, y2 - y1)).clone());
      owner.push_back(k);
    }
    if (crops.empty()) return false;
    const std::vector<std::string> texts = recBatch(crops);
    if (texts.size() != crops.size()) return false;
    int nonEmpty = 0;
    for (const auto& t : texts)
      if (!t.empty()) ++nonEmpty;
    if (nonEmpty < (int)(crops.size() * 0.3)) return false;

    for (size_t q = 0; q < crops.size(); ++q) {
      const auto& reg = regions[owner[q]];
      const int r0 = reg.r0, c0 = reg.c0;
      res.grid[(size_t)r0][(size_t)c0] = texts[q];
      res.spans[(size_t)r0][(size_t)c0].rowspan = reg.r1 - reg.r0 + 1;
      res.spans[(size_t)r0][(size_t)c0].colspan = reg.c1 - reg.c0 + 1;
      for (int rr = reg.r0; rr <= reg.r1; ++rr)
        for (int cc = reg.c0; cc <= reg.c1; ++cc)
          if (!(rr == reg.r0 && cc == reg.c0)) {
            res.spans[(size_t)rr][(size_t)cc].anchorRow = reg.r0;
            res.spans[(size_t)rr][(size_t)cc].anchorCol = reg.c0;
          }
    }
    *out = std::move(res);
    return true;
  };

  if (sensitivity == GridSensitivity::Standard) return tryTier(wired_detail::MaskTier::Standard);
  if (sensitivity == GridSensitivity::Adaptive)
    return tryTier(wired_detail::MaskTier::Adaptive) || tryTier(wired_detail::MaskTier::High);
  return tryTier(wired_detail::MaskTier::Standard) || tryTier(wired_detail::MaskTier::Adaptive) ||
         tryTier(wired_detail::MaskTier::High);
}

// Wireless tables have no gridlines to count columns, so the structure model sometimes
// crams two adjacent columns into one (each row's cells merged). Re-derive columns from
// the horizontal positions of the OCR boxes themselves: 1-D cluster the box centres (from
// narrow boxes only, so a full-width title does not bridge gutters), cluster rows from the
// vertical centres, then re-bin every box into the resulting grid. Only commits when it
// yields MORE columns than the current grid (a genuine column recovery) and keeps the text.
inline std::vector<double> cluster1DCenters(std::vector<double> v, double gapThresh) {
  std::vector<double> centers;
  if (v.empty()) return centers;
  std::sort(v.begin(), v.end());
  double sum = v[0], last = v[0];
  int cnt = 1;
  for (size_t i = 1; i < v.size(); ++i) {
    if (v[i] - last <= gapThresh) {
      sum += v[i];
      ++cnt;
    } else {
      centers.push_back(sum / cnt);
      sum = v[i];
      cnt = 1;
    }
    last = v[i];
  }
  centers.push_back(sum / cnt);
  return centers;
}


// Recovers adjacent narrow-gap columns glued into a single OCR detection box in the self path:
//   Pass A: When an unspanned OCR box physically straddles an already-established column
//           boundary into an empty unspanned neighbor cell, split at the pixel-projection
//           whitespace valley (ignoring thin vertical gridlines) and re-recognize both halves.
//   Pass B: On wireless/borderless tables, when an entire unspanned column contains a clean
//           zero-ink vertical river (>= 4px wide) with text ink on both sides across >= 80%
//           (and >= 4) of rows, split the column into two columns and re-recognize both halves.
template <typename RecBatchFn>
inline void splitGluedAdjacentColumns(const cv::Mat& bgr,
                                      const std::vector<OcrBox>& ocrBoxes,
                                      TableResult* res,
                                      const RecBatchFn& recBatch) {
  if (!res || bgr.empty() || ocrBoxes.empty()) return;
  const int R = (int)res->grid.size();
  const int C = R > 0 ? (int)res->grid[0].size() : 0;
  if (R < 4 || C < 3) return;

  auto normText = [](const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char ch : s) {
      if (ch > ' ') out.push_back((char)ch);
    }
    return out;
  };
  auto isUnspanned = [&](int r, int c) -> bool {
    if (res->spans.empty()) return true;
    if (r >= (int)res->spans.size() || c >= (int)res->spans[(size_t)r].size()) return true;
    const CellSpan& sp = res->spans[(size_t)r][(size_t)c];
    return sp.anchorRow < 0 && sp.rowspan <= 1 && sp.colspan <= 1;
  };

  // Build binary text-ink mask (handles both light-mode and dark-mode tables).
  cv::Mat gray;
  if (bgr.channels() == 3) cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
  else if (bgr.channels() == 4) cv::cvtColor(bgr, gray, cv::COLOR_BGRA2GRAY);
  else gray = bgr;
  const double meanLum = cv::mean(gray)[0];
  const bool darkMode = meanLum < 110.0;
  cv::Mat ink;
  {
    cv::Mat src = darkMode ? (255 - gray) : gray;
    // Local background estimate via morphological closing removes zebra/header fills cleanly.
    cv::Mat bgEst;
    cv::Mat k = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(21, 21));
    cv::morphologyEx(src, bgEst, cv::MORPH_CLOSE, k);
    cv::Mat diff;
    cv::subtract(bgEst, src, diff);
    cv::threshold(diff, ink, 28, 255, cv::THRESH_BINARY);
  }

  // Computes per-x text-ink column counts inside [x0, x1) x [y0, y1), ignoring thin vertical
  // border rules that extend continuously above/below the text box.
  auto boxInkProfile = [&](int x0, int y0, int x1, int y1, std::vector<int>* prof,
                           std::vector<uint8_t>* isRuleCol = nullptr) {
    const int bx0 = std::clamp(x0, 0, ink.cols);
    const int bx1 = std::clamp(x1, bx0, ink.cols);
    const int by0 = std::clamp(y0, 0, ink.rows);
    const int by1 = std::clamp(y1, by0, ink.rows);
    const int w = bx1 - bx0;
    const int h = by1 - by0;
    prof->assign((size_t)std::max(0, w), 0);
    if (isRuleCol) isRuleCol->assign((size_t)std::max(0, w), 0);
    if (w <= 0 || h <= 0) return;

    const int py0 = std::max(0, by0 - 4);
    const int py1 = std::min(ink.rows, by1 + 4);
    const int ph = std::max(1, py1 - py0);
    for (int dx = 0; dx < w; ++dx) {
      const int x = bx0 + dx;
      int cnt = 0;
      for (int y = by0; y < by1; ++y) {
        if (ink.at<uint8_t>(y, x)) ++cnt;
      }
      int extCnt = cnt;
      for (int y = py0; y < by0; ++y) {
        if (ink.at<uint8_t>(y, x)) ++extCnt;
      }
      for (int y = by1; y < py1; ++y) {
        if (ink.at<uint8_t>(y, x)) ++extCnt;
      }
      // A continuous vertical border spans >= 88% of the padded vertical strip.
      if (extCnt * 100 >= ph * 88 && (py1 - by1 >= 2 || by0 - py0 >= 2)) {
        (*prof)[(size_t)dx] = 0;
        if (isRuleCol) (*isRuleCol)[(size_t)dx] = 1;
      } else {
        (*prof)[(size_t)dx] = cnt;
      }
    }
  };

  // Match each non-empty unspanned cell (r, c) to a unique OCR box by exact normalized text
  // with monotonic row/column ordering tie-breaking.
  std::vector<std::string> boxNorm(ocrBoxes.size());
  for (size_t i = 0; i < ocrBoxes.size(); ++i) boxNorm[i] = normText(ocrBoxes[i].text);
  struct CellRect {
    bool valid = false;
    Box rect{};
  };
  std::vector<std::vector<CellRect>> cellRect((size_t)R, std::vector<CellRect>((size_t)C));
  std::vector<uint8_t> boxUsed(ocrBoxes.size(), 0);
  double medianBoxH = 18.0;
  {
    std::vector<double> hs;
    hs.reserve(ocrBoxes.size());
    for (const auto& b : ocrBoxes) {
      if (b.rect.y2 > b.rect.y1) hs.push_back(b.rect.y2 - b.rect.y1);
    }
    if (!hs.empty()) {
      std::sort(hs.begin(), hs.end());
      medianBoxH = std::max(8.0, hs[hs.size() / 2]);
    }
  }
  for (int r = 0; r < R; ++r) {
    // Collect row y-anchors from unique text matches first to disambiguate repeated values.
    std::vector<double> rowYs;
    for (int c = 0; c < C; ++c) {
      if (c >= (int)res->grid[(size_t)r].size() || !isUnspanned(r, c)) continue;
      const std::string nt = normText(res->grid[(size_t)r][(size_t)c]);
      if (nt.empty()) continue;
      int matchIdx = -1, matchCnt = 0;
      for (size_t bi = 0; bi < ocrBoxes.size(); ++bi) {
        if (!boxUsed[bi] && boxNorm[bi] == nt) {
          matchIdx = (int)bi;
          ++matchCnt;
        }
      }
      if (matchCnt == 1 && matchIdx >= 0) {
        cellRect[(size_t)r][(size_t)c] = {true, ocrBoxes[(size_t)matchIdx].rect};
        boxUsed[(size_t)matchIdx] = 1;
        rowYs.push_back(0.5 * (ocrBoxes[(size_t)matchIdx].rect.y1 +
                               ocrBoxes[(size_t)matchIdx].rect.y2));
      }
    }
    double rowY = -1.0;
    if (!rowYs.empty()) {
      std::sort(rowYs.begin(), rowYs.end());
      rowY = rowYs[rowYs.size() / 2];
    }
    for (int c = 0; c < C; ++c) {
      if (cellRect[(size_t)r][(size_t)c].valid) continue;
      if (c >= (int)res->grid[(size_t)r].size() || !isUnspanned(r, c)) continue;
      const std::string nt = normText(res->grid[(size_t)r][(size_t)c]);
      if (nt.empty()) continue;
      int bestBi = -1;
      double bestScore = 1e18;
      for (size_t bi = 0; bi < ocrBoxes.size(); ++bi) {
        if (boxUsed[bi] || boxNorm[bi] != nt) continue;
        const double cy = 0.5 * (ocrBoxes[bi].rect.y1 + ocrBoxes[bi].rect.y2);
        const double cx = 0.5 * (ocrBoxes[bi].rect.x1 + ocrBoxes[bi].rect.x2);
        const double sc = (rowY >= 0.0) ? (std::abs(cy - rowY) * 10.0 + cx * 0.01) : (cy * 10.0 + cx);
        if (sc < bestScore) {
          bestScore = sc;
          bestBi = (int)bi;
        }
      }
      if (bestBi >= 0) {
        cellRect[(size_t)r][(size_t)c] = {true, ocrBoxes[(size_t)bestBi].rect};
        boxUsed[(size_t)bestBi] = 1;
        if (rowY < 0.0) {
          rowY = 0.5 * (ocrBoxes[(size_t)bestBi].rect.y1 + ocrBoxes[(size_t)bestBi].rect.y2);
        }
      }
    }
    // Multi-box cell recovery: when SLANet placed 2+ same-row OCR boxes into a single cell,
    // match the left-to-right concatenation of unused boxes on this row and union their rects.
    if (rowY >= 0.0) {
      std::vector<size_t> rowCands;
      const double yTol = std::max(14.0, medianBoxH * 0.9);
      for (size_t bi = 0; bi < ocrBoxes.size(); ++bi) {
        if (boxUsed[bi] || boxNorm[bi].empty()) continue;
        const double cy = 0.5 * (ocrBoxes[bi].rect.y1 + ocrBoxes[bi].rect.y2);
        if (std::abs(cy - rowY) <= yTol) rowCands.push_back(bi);
      }
      std::sort(rowCands.begin(), rowCands.end(), [&](size_t a, size_t b) {
        return ocrBoxes[a].rect.x1 < ocrBoxes[b].rect.x1;
      });
      for (int c = 0; c < C; ++c) {
        if (cellRect[(size_t)r][(size_t)c].valid) continue;
        if (c >= (int)res->grid[(size_t)r].size() || !isUnspanned(r, c)) continue;
        const std::string nt = normText(res->grid[(size_t)r][(size_t)c]);
        if (nt.empty()) continue;
        for (size_t i = 0; i < rowCands.size(); ++i) {
          if (boxUsed[rowCands[i]]) continue;
          std::string acc = boxNorm[rowCands[i]];
          if (nt.rfind(acc, 0) != 0) continue;
          Box u = ocrBoxes[rowCands[i]].rect;
          std::vector<size_t> picked = {rowCands[i]};
          for (size_t j = i + 1; j < rowCands.size() && acc.size() < nt.size(); ++j) {
            if (boxUsed[rowCands[j]]) continue;
            const std::string nextAcc = acc + boxNorm[rowCands[j]];
            if (nt.rfind(nextAcc, 0) == 0) {
              acc = nextAcc;
              const auto& rj = ocrBoxes[rowCands[j]].rect;
              u.x1 = std::min(u.x1, rj.x1);
              u.y1 = std::min(u.y1, rj.y1);
              u.x2 = std::max(u.x2, rj.x2);
              u.y2 = std::max(u.y2, rj.y2);
              picked.push_back(rowCands[j]);
            }
          }
          if (acc == nt && picked.size() >= 2) {
            cellRect[(size_t)r][(size_t)c] = {true, u};
            for (size_t bi : picked) boxUsed[bi] = 1;
            break;
          }
        }
      }
    }
  }

  auto makeCrop = [&](int x0, int y0, int x1, int y1) -> cv::Mat {
    const int cx0 = std::clamp(x0 - 2, 0, bgr.cols - 1);
    const int cy0 = std::clamp(y0 - 2, 0, bgr.rows - 1);
    const int cx1 = std::clamp(x1 + 2, cx0 + 1, bgr.cols);
    const int cy1 = std::clamp(y1 + 2, cy0 + 1, bgr.rows);
    return bgr(cv::Rect(cx0, cy0, cx1 - cx0, cy1 - cy0)).clone();
  };

  // --- Pass A: Split glued cells straddling an established column boundary into an empty neighbor ---
  struct PairSplitJob {
    int r = 0;
    int colL = 0;
    int colR = 0;
    int cropIdxL = 0;
    int cropIdxR = 0;
    Box rectL{};
    Box rectR{};
  };
  std::vector<cv::Mat> pairCrops;
  std::vector<PairSplitJob> pairJobs;
  std::vector<std::vector<uint8_t>> claimed((size_t)R, std::vector<uint8_t>((size_t)C, 0));

  for (int c = 0; c + 1 < C; ++c) {
    std::vector<double> cleanLX1, cleanRX0;
    for (int r = 0; r < R; ++r) {
      const auto& crL = cellRect[(size_t)r][(size_t)c];
      const auto& crR = cellRect[(size_t)r][(size_t)c + 1];
      if (crL.valid && crR.valid) {
        const auto& bL = crL.rect;
        const auto& bR = crR.rect;
        if (bL.x2 <= bR.x1 + 4.0) {
          cleanLX1.push_back(bL.x2);
          cleanRX0.push_back(bR.x1);
        }
      }
    }
    if (cleanLX1.empty()) continue;
    std::sort(cleanLX1.begin(), cleanLX1.end());
    std::sort(cleanRX0.begin(), cleanRX0.end());
    const double leftEdgeMax = cleanLX1[(size_t)(cleanLX1.size() * 8 / 10)];
    const double rightEdgeMin = cleanRX0[(size_t)(cleanRX0.size() * 2 / 10)];
    if (leftEdgeMax > rightEdgeMin + 4.0) continue;

    for (int r = 0; r < R; ++r) {
      if (claimed[(size_t)r][(size_t)c] || claimed[(size_t)r][(size_t)c + 1]) continue;
      if (!isUnspanned(r, c) || !isUnspanned(r, c + 1)) continue;
      const bool emptyL = res->grid[(size_t)r][(size_t)c].empty();
      const bool emptyR = res->grid[(size_t)r][(size_t)c + 1].empty();
      if (emptyL == emptyR) continue;
      const int srcCol = emptyL ? (c + 1) : c;
      const auto& cr = cellRect[(size_t)r][(size_t)srcCol];
      if (!cr.valid) continue;
      const auto& br = cr.rect;
      const int bx0 = (int)std::floor(br.x1);
      const int by0 = (int)std::floor(br.y1);
      const int bx1 = (int)std::ceil(br.x2);
      const int by1 = (int)std::ceil(br.y2);
      if (bx1 - bx0 < 16 || by1 - by0 < 8) continue;

      // Must physically extend substantially into BOTH column c and column c+1.
      if (!(br.x1 < leftEdgeMax - 3.0 && br.x2 > rightEdgeMin + 6.0)) continue;

      std::vector<int> prof;
      std::vector<uint8_t> ruleCol;
      boxInkProfile(bx0, by0, bx1, by1, &prof, &ruleCol);
      const int w = (int)prof.size();
      const int searchLo = std::clamp((int)std::floor(leftEdgeMax - 6.0) - bx0, 4, w - 5);
      const int searchHi = std::clamp((int)std::ceil(rightEdgeMin + 8.0) - bx0, searchLo, w - 5);

      int bestRunMid = -1;
      int bestRunLen = 0;
      bool bestHasRule = false;
      int curStart = -1;
      bool curHasRule = false;
      for (int dx = searchLo; dx <= searchHi; ++dx) {
        if (prof[(size_t)dx] == 0) {
          if (curStart < 0) {
            curStart = dx;
            curHasRule = false;
          }
          if (ruleCol[(size_t)dx]) curHasRule = true;
        } else if (curStart >= 0) {
          const int len = dx - curStart;
          if (len > bestRunLen) {
            bestRunLen = len;
            bestRunMid = curStart + len / 2;
            bestHasRule = curHasRule;
          }
          curStart = -1;
        }
      }
      if (curStart >= 0) {
        const int len = searchHi - curStart + 1;
        if (len > bestRunLen) {
          bestRunLen = len;
          bestRunMid = curStart + len / 2;
          bestHasRule = curHasRule;
        }
      }
      const int minGap = bestHasRule ? 2 : std::max(4, (int)std::lround((by1 - by0) * 0.22));
      if (bestRunMid < 0 || bestRunLen < minGap) continue;

      // Verify genuine text ink exists on both left and right sides of the valley.
      int leftInkCols = 0, rightInkCols = 0;
      for (int dx = 0; dx < bestRunMid; ++dx) {
        if (prof[(size_t)dx] > 0) ++leftInkCols;
      }
      for (int dx = bestRunMid + 1; dx < w; ++dx) {
        if (prof[(size_t)dx] > 0) ++rightInkCols;
      }
      if (leftInkCols < 4 || rightInkCols < 4) continue;

      const int splitX = bx0 + bestRunMid;
      PairSplitJob job;
      job.r = r;
      job.colL = c;
      job.colR = c + 1;
      job.rectL = Box{(double)bx0, (double)by0, (double)splitX, (double)by1};
      job.rectR = Box{(double)splitX, (double)by0, (double)bx1, (double)by1};
      job.cropIdxL = (int)pairCrops.size();
      pairCrops.push_back(makeCrop(bx0, by0, splitX, by1));
      job.cropIdxR = (int)pairCrops.size();
      pairCrops.push_back(makeCrop(splitX, by0, bx1, by1));
      pairJobs.push_back(job);
      claimed[(size_t)r][(size_t)c] = 1;
      claimed[(size_t)r][(size_t)c + 1] = 1;
    }
  }

  if (!pairJobs.empty()) {
    const std::vector<std::string> recs = recBatch(pairCrops);
    if (recs.size() == pairCrops.size()) {
      for (const auto& j : pairJobs) {
        const std::string& tL = recs[(size_t)j.cropIdxL];
        const std::string& tR = recs[(size_t)j.cropIdxR];
        if (!tL.empty() && !tR.empty()) {
          res->grid[(size_t)j.r][(size_t)j.colL] = tL;
          res->grid[(size_t)j.r][(size_t)j.colR] = tR;
          cellRect[(size_t)j.r][(size_t)j.colL] = {true, j.rectL};
          cellRect[(size_t)j.r][(size_t)j.colR] = {true, j.rectR};
        }
      }
    }
  }

  // --- Pass B: Split a fully-glued wireless column with a consistent zero-ink vertical river ---
  if (res->tableCls != "wireless_table" || R < 5) return;

  for (int c = 0; c < (int)res->grid[0].size(); ++c) {
    const int curC = (int)res->grid[0].size();
    auto isFullRowBanner = [&](int r) -> bool {
      if (res->spans.empty() || r >= (int)res->spans.size() || res->spans[(size_t)r].empty()) return false;
      const CellSpan& sp0 = res->spans[(size_t)r][0];
      return sp0.anchorRow < 0 && sp0.rowspan == 1 && sp0.colspan == curC;
    };
    bool allUnspanned = true;
    int minX = bgr.cols, maxX = 0;
    std::vector<int> matchedRows;
    for (int r = 0; r < R; ++r) {
      if (isFullRowBanner(r)) continue;
      if (!isUnspanned(r, c)) {
        allUnspanned = false;
        break;
      }
      const bool ok = (c < (int)cellRect[(size_t)r].size()) && cellRect[(size_t)r][(size_t)c].valid;
      if (ok) {
        matchedRows.push_back(r);
        minX = std::min(minX, (int)std::floor(cellRect[(size_t)r][(size_t)c].rect.x1));
        maxX = std::max(maxX, (int)std::ceil(cellRect[(size_t)r][(size_t)c].rect.x2));
      }
    }
    if (!allUnspanned || (int)matchedRows.size() < 4 || maxX - minX < 24) continue;

    const int spanW = maxX - minX;
    // Identify leading non-numeric spanning header rows (e.g. "Projected benefit / obligation
    // exceeds / plan assets" sitting above two glued year columns "2016 2015") so they become
    // colspan=2 spanning headers instead of blocking the data-row zero-ink river split!
    auto rowLooksNumericOrShortPair = [&](int r) -> bool {
      const std::string& txt = res->grid[(size_t)r][(size_t)c];
      int digits = 0;
      for (unsigned char ch : txt) {
        if (ch >= '0' && ch <= '9') ++digits;
      }
      if (digits >= 2) return true;
      if (txt.find("N/A") != std::string::npos || txt.find("—") != std::string::npos) return true;
      return false;
    };
    std::vector<int> dataRows;
    std::vector<int> topHeaderRows;
    bool seenData = false;
    for (int r : matchedRows) {
      if (!seenData && r < 5 && !rowLooksNumericOrShortPair(r)) {
        topHeaderRows.push_back(r);
      } else {
        seenData = true;
        dataRows.push_back(r);
      }
    }
    const bool useHeaderSplitMode = (!topHeaderRows.empty() && dataRows.size() >= 4);
    const std::vector<int>& probeRows = useHeaderSplitMode ? dataRows : matchedRows;

    std::vector<int> inkRows((size_t)spanW, 0);
    std::vector<int> bothSidesRows((size_t)spanW, 0);
    std::vector<int> boxHeights;
    boxHeights.reserve(probeRows.size());
    for (int r : probeRows) {
      const auto& br = cellRect[(size_t)r][(size_t)c].rect;
      const int bx0 = (int)std::floor(br.x1);
      const int by0 = (int)std::floor(br.y1);
      const int bx1 = (int)std::ceil(br.x2);
      const int by1 = (int)std::ceil(br.y2);
      if (by1 > by0) boxHeights.push_back(by1 - by0);
      std::vector<int> prof;
      boxInkProfile(bx0, by0, bx1, by1, &prof);
      const int w = (int)prof.size();
      if (w <= 0) continue;
      std::vector<int> pref((size_t)w + 1, 0);
      for (int dx = 0; dx < w; ++dx) pref[(size_t)dx + 1] = pref[(size_t)dx] + (prof[(size_t)dx] > 0 ? 1 : 0);
      const int totalInkCols = pref[(size_t)w];
      for (int dx = 0; dx < w; ++dx) {
        const int gx = (bx0 - minX) + dx;
        if (gx < 0 || gx >= spanW) continue;
        if (prof[(size_t)dx] > 0) ++inkRows[(size_t)gx];
        const int leftCols = pref[(size_t)dx];
        const int rightCols = totalInkCols - pref[(size_t)dx + 1];
        if (leftCols >= 3 && rightCols >= 3) ++bothSidesRows[(size_t)gx];
      }
    }

    int colMedianBoxH = 18;
    if (!boxHeights.empty()) {
      std::nth_element(boxHeights.begin(), boxHeights.begin() + (ptrdiff_t)(boxHeights.size() / 2),
                       boxHeights.end());
      colMedianBoxH = boxHeights[boxHeights.size() / 2];
    }

    const int needBoth = std::max(4, (int)std::ceil((double)probeRows.size() * 0.80));
    int bestMid = -1, bestLen = 0;
    int curStart = -1;
    for (int gx = 4; gx < spanW - 4; ++gx) {
      if (inkRows[(size_t)gx] == 0 && bothSidesRows[(size_t)gx] >= needBoth) {
        if (curStart < 0) curStart = gx;
      } else if (curStart >= 0) {
        const int len = gx - curStart;
        if (len > bestLen) {
          bestLen = len;
          bestMid = curStart + len / 2;
        }
        curStart = -1;
      }
    }
    if (curStart >= 0) {
      const int len = (spanW - 4) - curStart;
      if (len > bestLen) {
        bestLen = len;
        bestMid = curStart + len / 2;
      }
    }
    // When skipping spanning header rows (useHeaderSplitMode), require a genuine wide
    // inter-column gutter rather than a narrow intra-number kerning gap (e.g. after '.').
    const int minRiverLen =
        useHeaderSplitMode ? std::max(10, (int)std::round((double)colMedianBoxH * 0.45)) : 4;
    if (bestMid < 0 || bestLen < minRiverLen) continue;

    const int splitX = minX + bestMid;
    std::vector<cv::Mat> colCrops;
    colCrops.reserve(probeRows.size() * 2);
    for (int r : probeRows) {
      const auto& br = cellRect[(size_t)r][(size_t)c].rect;
      const int bx0 = (int)std::floor(br.x1);
      const int by0 = (int)std::floor(br.y1);
      const int bx1 = (int)std::ceil(br.x2);
      const int by1 = (int)std::ceil(br.y2);
      colCrops.push_back(makeCrop(bx0, by0, std::min(bx1, splitX), by1));
      colCrops.push_back(makeCrop(std::max(bx0, splitX), by0, bx1, by1));
    }
    const std::vector<std::string> recs = recBatch(colCrops);
    if (recs.size() != colCrops.size()) continue;

    auto endsWithDanglingPunct = [](const std::string& s) -> bool {
      if (s.empty()) return false;
      const char ch = s.back();
      if (ch == '.' || ch == ',' || ch == '-' || ch == '+' || ch == '(' || ch == '/') return true;
      if (s.size() >= 2 && (unsigned char)s[s.size() - 2] == 0xC2 &&
          (unsigned char)s[s.size() - 1] == 0xB1) {
        return true;  // UTF-8 "±"
      }
      return false;
    };
    auto startsWithContPunct = [](const std::string& s) -> bool {
      if (s.empty()) return false;
      const char ch = s.front();
      if (ch == '.' || ch == ',' || ch == ')' || ch == '%' || ch == '/') return true;
      if (s.size() >= 2 && (unsigned char)s[0] == 0xC2 && (unsigned char)s[1] == 0xB1) {
        return true;  // UTF-8 "±"
      }
      return false;
    };
    auto isSingleDecimalOrErrorBarToken = [](const std::string& raw) -> bool {
      size_t a = 0, b = raw.size();
      while (a < b && (unsigned char)raw[a] <= ' ') ++a;
      while (b > a && (unsigned char)raw[b - 1] <= ' ') --b;
      if (a >= b) return false;
      int dots = 0, digs = 0, pmCount = 0;
      for (size_t i = a; i < b; ++i) {
        const unsigned char u = (unsigned char)raw[i];
        if (u <= ' ') return false;  // internal space => could be two columns
        if (u >= '0' && u <= '9') {
          ++digs;
        } else if (u == '.') {
          ++dots;
        } else if (u == ',' || u == '-' || u == '+' || u == '(' || u == ')' || u == '%' ||
                   u == '$') {
          continue;
        } else if (u == 0xC2 && i + 1 < b && (unsigned char)raw[i + 1] == 0xB1) {
          ++pmCount;
          ++i;
        } else {
          return false;
        }
      }
      if (digs < 2) return false;
      if (pmCount == 1 && dots <= 2) return true;  // e.g. "89.42±0.31"
      return (pmCount == 0 && dots == 1);          // e.g. "22.18", "-38.20"
    };

    int bothOk = 0;
    int preservesOrig = 0;
    int brokenTokenSplits = 0;
    std::vector<std::string> uniqL, uniqR;
    uniqL.reserve(probeRows.size());
    uniqR.reserve(probeRows.size());
    for (size_t i = 0; i < probeRows.size(); ++i) {
      const std::string nL = normText(recs[i * 2]);
      const std::string nR = normText(recs[i * 2 + 1]);
      if (!nL.empty() && !nR.empty()) {
        const std::string& origRaw = res->grid[(size_t)probeRows[i]][(size_t)c];
        if (endsWithDanglingPunct(nL) || startsWithContPunct(nR) ||
            isSingleDecimalOrErrorBarToken(origRaw)) {
          ++brokenTokenSplits;
          continue;
        }
        ++bothOk;
        uniqL.push_back(nL);
        uniqR.push_back(nR);
        const std::string origN = normText(origRaw);
        // Reject phantom icon/chrome splits where one half already equals the full original text
        // (e.g. a file icon next to "winhttp.dll" where rec(left)="图", rec(right)="winhttp.dll").
        if (nL != origN && nR != origN &&
            (nL + nR == origN ||
             (origN.rfind(nL, 0) == 0 && origN.size() + 2 >= nL.size() + nR.size()))) {
          ++preservesOrig;
        }
      }
    }
    std::sort(uniqL.begin(), uniqL.end());
    uniqL.erase(std::unique(uniqL.begin(), uniqL.end()), uniqL.end());
    std::sort(uniqR.begin(), uniqR.end());
    uniqR.erase(std::unique(uniqR.begin(), uniqR.end()), uniqR.end());
    // Reject constant prefix/suffix unit splits (e.g. "258 KB" / "5 KB" where every right half is "KB")
    // and decimal/number-slicing splits (e.g. "22.18" -> "22." | "18" on decimal-aligned tables).
    if (brokenTokenSplits >= 2 || bothOk < needBoth || preservesOrig < needBoth ||
        uniqL.size() < 2 || uniqR.size() < 2) {
      continue;
    }
    // Insert new column at c + 1 across grid, spans, and colPx.
    std::vector<char> isTopHdrRow((size_t)R, 0);
    if (useHeaderSplitMode) {
      for (int hr : topHeaderRows) {
        if (hr >= 0 && hr < R) isTopHdrRow[(size_t)hr] = 1;
      }
    }
    if (res->spans.empty() && useHeaderSplitMode) {
      res->spans.assign((size_t)R, std::vector<CellSpan>((size_t)curC));
    }
    for (int r = 0; r < R; ++r) {
      const bool banner = isFullRowBanner(r);
      res->grid[(size_t)r].insert(res->grid[(size_t)r].begin() + c + 1, "");
      if (r < (int)res->spans.size() && c < (int)res->spans[(size_t)r].size()) {
        if (banner) {
          ++res->spans[(size_t)r][0].colspan;
          res->spans[(size_t)r].insert(res->spans[(size_t)r].begin() + c + 1,
                                       CellSpan{1, 1, r, 0});
        } else if (isTopHdrRow[(size_t)r]) {
          res->spans[(size_t)r][(size_t)c].colspan =
              std::max(1, res->spans[(size_t)r][(size_t)c].colspan) + 1;
          res->spans[(size_t)r].insert(res->spans[(size_t)r].begin() + c + 1,
                                       CellSpan{1, 1, r, c});
          for (size_t k = (size_t)c + 2; k < res->spans[(size_t)r].size(); ++k) {
            if (res->spans[(size_t)r][k].anchorCol > c) ++res->spans[(size_t)r][k].anchorCol;
          }
        } else {
          res->spans[(size_t)r].insert(res->spans[(size_t)r].begin() + c + 1, CellSpan{});
          for (size_t k = (size_t)c + 2; k < res->spans[(size_t)r].size(); ++k) {
            if (res->spans[(size_t)r][k].anchorCol > c) ++res->spans[(size_t)r][k].anchorCol;
          }
        }
      }
      if (r < (int)cellRect.size() && c < (int)cellRect[(size_t)r].size()) {
        cellRect[(size_t)r].insert(cellRect[(size_t)r].begin() + c + 1, CellRect{});
      }
    }
    if (c < (int)res->colPx.size()) {
      const double origW = res->colPx[(size_t)c];
      const double fracL = std::clamp((double)(splitX - minX) / (double)std::max(1, spanW), 0.15, 0.85);
      res->colPx[(size_t)c] = origW * fracL;
      res->colPx.insert(res->colPx.begin() + c + 1, origW * (1.0 - fracL));
    }
    for (size_t i = 0; i < probeRows.size(); ++i) {
      const int r = probeRows[i];
      if (!recs[i * 2].empty() || !recs[i * 2 + 1].empty()) {
        res->grid[(size_t)r][(size_t)c] = recs[i * 2];
        res->grid[(size_t)r][(size_t)c + 1] = recs[i * 2 + 1];
      }
    }
    ++c;  // skip newly inserted column
  }
}

// TAB-02: Remove phantom 100%-empty spacer columns and fold detached currency-symbol
// gutter columns ("$" / "€" / "£" / "¥" / OCR "S" immediately left of a number) on
// borderless financial tables (`wireless_table` ONLY — never modifies wired tables!).
inline void pruneWirelessEmptyAndCurrencySpacerCols(TableResult* res) {
  if (!res || res->tableCls != "wireless_table") return;
  const int R = (int)res->grid.size();
  if (R < 3 || res->grid[0].empty()) return;
  int C = (int)res->grid[0].size();
  if (C <= 2) return;

  auto trimS = [](const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') ++a;
    while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
    return s.substr(a, b - a);
  };
  auto isCurrencyMarker = [&](const std::string& raw) -> std::string {
    const std::string t = trimS(raw);
    if (t == "$" || t == "S") return "$";
    if (t == "\xC2\xA5" || t == "\xEF\xBF\xA5" || t == "\xE2\x82\xAC" || t == "\xC2\xA3") return t;
    return {};
  };
  auto looksLikeBareNumber = [&](const std::string& raw) -> bool {
    const std::string t = trimS(raw);
    if (t.empty()) return false;
    int digs = 0;
    for (char ch : t) {
      if (ch >= '0' && ch <= '9') ++digs;
      else if (ch == ',' || ch == '.' || ch == '-' || ch == '+' || ch == '(' || ch == ')' || ch == ' ') continue;
      else return false;
    }
    return digs >= 1;
  };

  auto eraseCol = [&](int colIdx) {
    const bool hasSpans = ((int)res->spans.size() == R);
    for (int r = 0; r < R; ++r) {
      if (hasSpans && colIdx < (int)res->spans[(size_t)r].size()) {
        const CellSpan& sp = res->spans[(size_t)r][(size_t)colIdx];
        if (sp.anchorRow >= 0 && sp.anchorCol >= 0 && sp.anchorCol < colIdx &&
            sp.anchorRow < R && sp.anchorCol < (int)res->spans[(size_t)sp.anchorRow].size()) {
          // Decrement enclosing anchor's colspan cleanly.
          if (sp.anchorRow == r) {
            auto& anc = res->spans[(size_t)r][(size_t)sp.anchorCol];
            if (anc.colspan > 1) --anc.colspan;
          }
        } else if (sp.anchorRow < 0 && sp.colspan > 1 && colIdx + 1 < C) {
          // Promote right neighbor to hold remaining span & text if anchor column was dropped.
          res->grid[(size_t)r][(size_t)colIdx + 1] = res->grid[(size_t)r][(size_t)colIdx];
          res->spans[(size_t)r][(size_t)colIdx + 1].rowspan = sp.rowspan;
          res->spans[(size_t)r][(size_t)colIdx + 1].colspan = sp.colspan - 1;
          res->spans[(size_t)r][(size_t)colIdx + 1].anchorRow = -1;
          res->spans[(size_t)r][(size_t)colIdx + 1].anchorCol = -1;
          for (int k = colIdx + 2; k < std::min(C, colIdx + sp.colspan); ++k) {
            res->spans[(size_t)r][(size_t)k].anchorCol = colIdx + 1;
          }
        }
        res->spans[(size_t)r].erase(res->spans[(size_t)r].begin() + colIdx);
        for (size_t k = (size_t)colIdx; k < res->spans[(size_t)r].size(); ++k) {
          if (res->spans[(size_t)r][k].anchorCol > colIdx) --res->spans[(size_t)r][k].anchorCol;
        }
      }
      if (colIdx < (int)res->grid[(size_t)r].size()) {
        res->grid[(size_t)r].erase(res->grid[(size_t)r].begin() + colIdx);
      }
    }
    if (colIdx < (int)res->colPx.size()) {
      res->colPx.erase(res->colPx.begin() + colIdx);
    }
    --C;
  };

  // Pass 1: Fold detached standalone currency-symbol spacer columns into col c+1.
  for (int c = 1; c + 1 < C && C > 2; ) {
    int nonEmpty = 0, currNextToNum = 0;
    bool okToFold = true;
    for (int r = 0; r < R; ++r) {
      const std::string t = trimS(res->grid[(size_t)r][(size_t)c]);
      if (t.empty()) continue;
      ++nonEmpty;
      if (r == 0) { okToFold = false; break; }  // never fold a header column
      const std::string sym = isCurrencyMarker(t);
      if (sym.empty() || !looksLikeBareNumber(res->grid[(size_t)r][(size_t)c + 1])) {
        okToFold = false;
        break;
      }
      ++currNextToNum;
    }
    if (okToFold && nonEmpty >= 1 && nonEmpty == currNextToNum && nonEmpty * 4 <= R) {
      for (int r = 0; r < R; ++r) {
        const std::string sym = isCurrencyMarker(res->grid[(size_t)r][(size_t)c]);
        if (!sym.empty()) {
          res->grid[(size_t)r][(size_t)c + 1] = sym + trimS(res->grid[(size_t)r][(size_t)c + 1]);
          res->grid[(size_t)r][(size_t)c].clear();
        }
      }
      eraseCol(c);
    } else {
      ++c;
    }
  }

  // Pass 2: Drop 100%-empty phantom spacer columns in wireless tables.
  for (int c = C - 1; c >= 0 && C > 2; --c) {
    bool anyText = false;
    bool ownsMultiSpan = false;
    for (int r = 0; r < R; ++r) {
      if (!trimS(res->grid[(size_t)r][(size_t)c]).empty()) {
        anyText = true;
        break;
      }
      if ((int)res->spans.size() == R && c < (int)res->spans[(size_t)r].size()) {
        const auto& sp = res->spans[(size_t)r][(size_t)c];
        if (sp.anchorRow < 0 && sp.rowspan > 1) ownsMultiSpan = true;
      }
    }
    if (!anyText && !ownsMultiSpan) {
      eraseCol(c);
    }
  }
}

inline bool refineWirelessColumnsByOcr(const cv::Mat& bgr, const std::vector<OcrBox>& ocrBoxes,
                                       const TableResult& outer, TableResult* out) {
  if (bgr.empty() || ocrBoxes.size() < 6) return false;
  const int outerRows = (int)outer.grid.size();
  const int outerCols = outer.grid.empty() ? 0 : (int)outer.grid[0].size();
  if (outerCols < 2) return false;
  const double imgW = (double)bgr.cols, imgH = (double)bgr.rows;

  std::vector<double> hs;
  for (const auto& b : ocrBoxes)
    if (!b.text.empty()) hs.push_back(b.rect.y2 - b.rect.y1);
  double medH = 10.0;
  if (!hs.empty()) {
    std::sort(hs.begin(), hs.end());
    medH = hs[hs.size() / 2];
  }

  std::vector<double> yc;
  for (const auto& b : ocrBoxes) {
    if (b.text.empty()) continue;
    const double h = b.rect.y2 - b.rect.y1;
    if (h < 0.5 * imgH) yc.push_back((b.rect.y1 + b.rect.y2) * 0.5);
  }
  const std::vector<double> rowC = cluster1DCenters(yc, std::max(6.0, 0.6 * medH));
  // Discover columns via vertical whitespace gutters between horizontal OCR spans
  // (ignoring wide title boxes spanning > 45% of image width). Unlike 1-D x-center
  // clustering, span projection preserves left- and right-aligned columns where short
  // headers and wide values share an edge but have very different centers.
  std::vector<std::pair<int, int>> colSpans;
  if (imgW >= 120.0) {
    const int W = bgr.cols;
    std::vector<int> cover((size_t)W, 0);
    for (const auto& b : ocrBoxes) {
      if (b.text.empty()) continue;
      const double bw = b.rect.x2 - b.rect.x1;
      if (bw > 0.45 * imgW) continue;
      const int x0 = std::clamp((int)std::floor(b.rect.x1), 0, W - 1);
      const int x1 = std::clamp((int)std::ceil(b.rect.x2), x0 + 1, W);
      for (int x = x0; x < x1; ++x) ++cover[(size_t)x];
    }
    const int minGutter = std::max(6, (int)std::lround(medH * 0.55));
    int x = 0;
    while (x < W) {
      while (x < W && cover[(size_t)x] == 0) ++x;
      if (x >= W) break;
      const int segStart = x;
      int segEnd = x;
      while (x < W) {
        if (cover[(size_t)x] > 0) {
          segEnd = x + 1;
          ++x;
        } else {
          int gapStart = x;
          while (x < W && cover[(size_t)x] == 0) ++x;
          if (x - gapStart >= minGutter) break;
        }
      }
      if (segEnd > segStart) colSpans.push_back({segStart, segEnd});
    }
  }
  const int K = (int)colSpans.size(), R = (int)rowC.size();
  if (K <= outerCols || K < 3) return false;   // must recover at least one column
  if (K > outerCols * 2 + 4) return false;     // guard against overshoot
  // Only refine COLUMNS: the row segmentation must already be correct. This prevents the
  // refine from "fixing" an already-good table by resplitting its rows.
  if (R != outerRows || R < 2) return false;

  auto nearest = [](const std::vector<double>& c, double v) {
    int bi = 0;
    double bd = 1e18;
    for (size_t i = 0; i < c.size(); ++i) {
      const double d = std::fabs(c[i] - v);
      if (d < bd) {
        bd = d;
        bi = (int)i;
      }
    }
    return bi;
  };

  auto bestCol = [&](double x1, double x2) {
    int bestIdx = 0;
    double bestOv = -1.0;
    const double cx = 0.5 * (x1 + x2);
    double bestDist = 1e18;
    for (int i = 0; i < K; ++i) {
      const double ov = std::min(x2, (double)colSpans[(size_t)i].second) -
                        std::max(x1, (double)colSpans[(size_t)i].first);
      if (ov > bestOv) {
        bestOv = ov;
        bestIdx = i;
      }
      const double d = std::fabs(0.5 * (colSpans[(size_t)i].first + colSpans[(size_t)i].second) - cx);
      if (bestOv <= 0.0 && d < bestDist) {
        bestDist = d;
        bestIdx = i;
      }
    }
    return bestIdx;
  };

  struct Cell {
    std::vector<std::pair<double, double>> pos;
    std::vector<std::string> txt;
  };
  std::vector<Cell> cells((size_t)R * (size_t)K);
  for (const auto& b : ocrBoxes) {
    if (b.text.empty()) continue;
    const int c = bestCol(b.rect.x1, b.rect.x2);
    const int r = nearest(rowC, (b.rect.y1 + b.rect.y2) * 0.5);
    Cell& cell = cells[(size_t)r * (size_t)K + (size_t)c];
    cell.pos.push_back({b.rect.y1, b.rect.x1});
    cell.txt.push_back(b.text);
  }

  TableResult res;
  res.tableCls = outer.tableCls;
  res.grid.assign((size_t)R, std::vector<std::string>((size_t)K));
  res.spans.assign((size_t)R, std::vector<CellSpan>((size_t)K));
  res.colPx.assign((size_t)K, imgW / K);
  res.rowPx.assign((size_t)R, imgH / R);
  for (int r = 0; r < R; ++r) {
    for (int c = 0; c < K; ++c) {
      Cell& cell = cells[(size_t)r * (size_t)K + (size_t)c];
      if (cell.txt.empty()) continue;
      std::vector<size_t> order(cell.txt.size());
      for (size_t q = 0; q < order.size(); ++q) order[q] = q;
      std::stable_sort(order.begin(), order.end(), [&](size_t p, size_t q) {
        if (cell.pos[p].first != cell.pos[q].first)
          return cell.pos[p].first < cell.pos[q].first;
        return cell.pos[p].second < cell.pos[q].second;
      });
      std::string text;
      for (size_t q : order) {
        if (!text.empty() && !cell.txt[q].empty()) text += " ";
        text += cell.txt[q];
      }
      res.grid[(size_t)r][(size_t)c] = text;
    }
  }
  const int before = wired_detail::textCharCount(outer.grid);
  const int after = wired_detail::textCharCount(res.grid);
  if (after < (int)(before * 0.95)) return false;
  // Require a genuine column recovery: splitting crammed columns must actually increase
  // non-empty cell count across multiple rows, and must not produce interleaved/disjoint
  // adjacent columns (where one column holds headers and the neighbor holds data).
  int beforeNonEmpty = 0, afterNonEmpty = 0, rowsWithMoreCells = 0;
  for (int r = 0; r < R; ++r) {
    int bRow = 0, aRow = 0;
    for (const auto& s : outer.grid[(size_t)r]) if (!s.empty()) ++bRow;
    for (const auto& s : res.grid[(size_t)r]) if (!s.empty()) ++aRow;
    beforeNonEmpty += bRow;
    afterNonEmpty += aRow;
    if (aRow > bRow) ++rowsWithMoreCells;
  }
  if (afterNonEmpty <= beforeNonEmpty || rowsWithMoreCells < 2) return false;
  for (int c = 0; c + 1 < K; ++c) {
    int cntL = 0, cntR = 0, cntBoth = 0;
    for (int r = 0; r < R; ++r) {
      const bool l = !res.grid[(size_t)r][(size_t)c].empty();
      const bool ri = !res.grid[(size_t)r][(size_t)c + 1].empty();
      if (l) ++cntL;
      if (ri) ++cntR;
      if (l && ri) ++cntBoth;
    }
    if (cntL > 0 && cntR > 0 && cntBoth == 0) return false;
  }
  // Reject phantom narrow symbol-only columns (e.g. standalone "$" currency columns in
  // financial tables split away from adjacent numbers by whitespace gutter projection).
  auto isPureShortSymbol = [](const std::string& raw) -> bool {
    std::string s;
    for (unsigned char ch : raw) {
      if (ch > ' ') s.push_back((char)ch);
    }
    if (s.empty() || s.size() > 3) return false;
    return s == "$" || s == "%" || s == "-" || s == "(" || s == ")" || s == "*" ||
           s == "+" || s == "\xE2\x80\x94" || s == "\xE2\x80\x93" ||
           s == "\xC2\xA5" || s == "\xE2\x82\xAC" || s == "\xEF\xBF\xA5";
  };
  for (int c = 0; c < K; ++c) {
    int nonEmpty = 0, symOnly = 0;
    for (int r = 0; r < R; ++r) {
      if (res.grid[(size_t)r][(size_t)c].empty()) continue;
      ++nonEmpty;
      if (isPureShortSymbol(res.grid[(size_t)r][(size_t)c])) ++symOnly;
    }
    if (nonEmpty >= 2 && symOnly * 10 >= nonEmpty * 7) return false;
  }
  *out = std::move(res);
  return true;
}

// Y coordinate separating the first text row from the second (0 when there is only
// one). The structure model's row-0 bbox can be much shorter than the real cell when
// that cell is empty, so the OCR rows are the reliable bound for the header.
inline double firstOcrRowBottom(const std::vector<OcrBox>& boxes) {
  if (boxes.empty()) return 0.0;
  std::vector<double> heights, centers;
  heights.reserve(boxes.size());
  centers.reserve(boxes.size());
  for (const auto& b : boxes) {
    heights.push_back(b.rect.y2 - b.rect.y1);
    centers.push_back((b.rect.y1 + b.rect.y2) * 0.5);
  }
  std::sort(heights.begin(), heights.end());
  const double tol = std::max(4.0, heights[heights.size() / 2] * 0.75);
  std::sort(centers.begin(), centers.end());
  for (size_t i = 1; i < centers.size(); ++i)
    if (centers[i] - centers[i - 1] > tol)
      return (centers[i - 1] + centers[i]) * 0.5;
  return 0.0;
}

// Concatenates column strips back into one table. The first row may have been cut by
// the strip boundaries (an empty merged cell, then a fragment such as "西地区", then
// another empty cell); those leading cells are merged back into one and re-read from
// the whole-image OCR boxes.
inline bool stitchColumnChunks(const std::vector<TableResult>& chunks,
                               const std::vector<int>& x0, const std::vector<int>& x1,
                               const std::vector<OcrBox>& fullOcr, int outerRows,
                               TableResult* out) {
  if (chunks.empty()) return false;
  const int rows = (int)chunks[0].grid.size();
  if (rows <= outerRows + 1) return false;  // the split must actually recover rows
  int totalCols = 0;
  for (const auto& c : chunks) {
    if ((int)c.grid.size() != rows || c.grid[0].empty()) return false;
    const int w = (int)c.grid[0].size();
    for (const auto& row : c.grid)
      if ((int)row.size() != w) return false;
    if ((int)c.spans.size() != rows || (int)c.spans[0].size() != w) return false;
    totalCols += w;
  }

  TableResult st;
  st.tableCls = chunks[0].tableCls;
  st.grid.assign((size_t)rows, std::vector<std::string>((size_t)totalCols));
  st.spans.assign((size_t)rows, std::vector<CellSpan>((size_t)totalCols));

  // Left edge of every stitched column, in image pixels, for trimming the header text.
  std::vector<double> left((size_t)totalCols + 1, 0.0);
  int off = 0;
  for (size_t ci = 0; ci < chunks.size(); ++ci) {
    const TableResult& c = chunks[ci];
    const int w = (int)c.grid[0].size();
    std::vector<double> local((size_t)w + 1, 0.0);
    if ((int)c.colPx.size() == w) {
      for (int k = 0; k < w; ++k) local[(size_t)k + 1] = local[(size_t)k] + c.colPx[(size_t)k];
    } else {
      for (int k = 0; k < w; ++k)
        local[(size_t)k + 1] = (double)(x1[ci] - x0[ci]) * (k + 1) / w;
    }
    for (int k = 0; k <= w; ++k)
      left[(size_t)(off + k)] = k == w ? (double)x1[ci] : x0[ci] + local[(size_t)k];
    for (int col = 0; col < w; ++col) {
      const int g = off + col;
      for (int r = 0; r < rows; ++r) {
        st.grid[(size_t)r][(size_t)g] = c.grid[(size_t)r][(size_t)col];
        const CellSpan& s = c.spans[(size_t)r][(size_t)col];
        CellSpan& d = st.spans[(size_t)r][(size_t)g];
        d.rowspan = s.rowspan;
        d.colspan = s.colspan;
        if (s.anchorRow >= 0) {
          d.anchorRow = s.anchorRow;
          d.anchorCol = off + s.anchorCol;
        }
      }
    }
    off += w;
  }

  bool allCols = true;
  st.colPx.clear();
  for (const auto& c : chunks) {
    if ((int)c.colPx.size() != (int)c.grid[0].size()) allCols = false;
  }
  if (allCols)
    for (const auto& c : chunks) st.colPx.insert(st.colPx.end(), c.colPx.begin(), c.colPx.end());
  if ((int)chunks[0].rowPx.size() == rows) st.rowPx = chunks[0].rowPx;

  // Rebuild a cut top header: merge the leading row-0 cells (empty / fragment / empty)
  // into one and read the real text from the full-image OCR pass.
  if (rows >= 1 && totalCols > 1) {
    struct Anchor { int col; int span; std::string text; };
    std::vector<Anchor> anchors;
    for (int col = 0; col < totalCols;) {
      const CellSpan& s = st.spans[0][(size_t)col];
      if (s.anchorRow >= 0) {
        ++col;
        continue;
      }
      const int span = std::min(std::max(1, s.colspan), totalCols - col);
      anchors.push_back({col, span, st.grid[0][(size_t)col]});
      col += span;
    }
    auto blank = [](const std::string& s) {
      return s.find_first_not_of(" \t\r\n") == std::string::npos;
    };
    int k = -1;
    for (int i = 0; i < (int)anchors.size(); ++i)
      if (!blank(anchors[(size_t)i].text)) {
        k = i;
        break;
      }
    if (k > 0 && anchors[0].col == 0) {
      int end = anchors[(size_t)k].col + anchors[(size_t)k].span;
      int j = k + 1;
      while (j < (int)anchors.size() && anchors[(size_t)j].col == end &&
             blank(anchors[(size_t)j].text)) {
        end += anchors[(size_t)j].span;
        ++j;
      }
      if (end > anchors[0].span) {
        double y2 = firstOcrRowBottom(fullOcr);
        if (y2 <= 0.0)
          y2 = (st.rowPx.size() == (size_t)rows ? st.rowPx[0] : 40.0) + 2.0;
        const double x2 = left[(size_t)std::min(end, totalCols)];
        std::vector<std::pair<double, double>> hits;
        std::vector<std::string> texts;
        for (const auto& ob : fullOcr) {
          const CellBox rect{ob.rect.x1, ob.rect.y1, ob.rect.x2, ob.rect.y2};
          const double cov = computeInter(CellBox{0.0, 0.0, x2, y2}, rect);
          if (cov > 0.7) {
            hits.push_back({ob.rect.y1, ob.rect.x1});
            texts.push_back(ob.text);
          }
        }
        std::vector<int> order(hits.size());
        for (size_t q = 0; q < order.size(); ++q) order[q] = (int)q;
        std::stable_sort(order.begin(), order.end(),
                         [&](int a, int b) { return hits[(size_t)a] < hits[(size_t)b]; });
        std::string text;
        for (int q : order) {
          if (!text.empty() && !texts[(size_t)q].empty()) text += " ";
          text += texts[(size_t)q];
        }
        if (text.empty()) text = anchors[(size_t)k].text;
        for (int col = 0; col < end; ++col) {
          st.grid[0][(size_t)col].clear();
          st.spans[0][(size_t)col] = CellSpan{};
        }
        st.grid[0][0] = text;
        st.spans[0][0].colspan = end;
        for (int col = 1; col < end; ++col) {
          st.spans[0][(size_t)col].anchorRow = 0;
          st.spans[0][(size_t)col].anchorCol = 0;
        }
      }
    }
  }

  *out = std::move(st);
  return true;
}

// Concatenates horizontal row bands of a tall table, dropping the first row of each
// subsequent band when it duplicates the previous band's last row (from the overlap).
inline bool stitchRowChunks(const std::vector<TableResult>& chunks, int outerRows,
                            TableResult* out) {
  if (chunks.empty()) return false;
  int targetCols = 0;
  for (const auto& c : chunks) {
    if (c.grid.empty() || c.grid[0].empty()) return false;
    targetCols = std::max(targetCols, (int)c.grid[0].size());
  }
  if (targetCols <= 0) return false;

  auto rowSignature = [](const std::vector<std::string>& row) {
    std::string sig;
    for (const auto& cell : row) {
      for (char ch : cell)
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') sig.push_back(ch);
      sig.push_back('|');
    }
    return sig;
  };

  TableResult st;
  st.tableCls = chunks[0].tableCls;
  for (size_t ci = 0; ci < chunks.size(); ++ci) {
    const TableResult& ch = chunks[ci];
    const int chRows = (int)ch.grid.size();
    const int chCols = (int)ch.grid[0].size();
    int startRow = 0;
    if (ci > 0 && !st.grid.empty()) {
      const std::string lastSig = rowSignature(st.grid.back());
      for (int probe = 0; probe < std::min(3, chRows); ++probe) {
        if (!lastSig.empty() && rowSignature(ch.grid[(size_t)probe]) == lastSig) {
          startRow = probe + 1;
          break;
        }
      }
    }
    const int baseRow = (int)st.grid.size();
    for (int r = startRow; r < chRows; ++r) {
      std::vector<std::string> row((size_t)targetCols);
      std::vector<CellSpan> spRow((size_t)targetCols);
      for (int c = 0; c < std::min(chCols, targetCols); ++c) {
        row[(size_t)c] = ch.grid[(size_t)r][(size_t)c];
        CellSpan sp = ch.spans[(size_t)r][(size_t)c];
        if (sp.anchorRow >= 0) {
          if (sp.anchorRow < startRow) {
            sp = CellSpan{};
          } else {
            sp.anchorRow = baseRow + (sp.anchorRow - startRow);
          }
        } else if (r + sp.rowspan > chRows) {
          sp.rowspan = chRows - r;
        }
        spRow[(size_t)c] = sp;
      }
      st.grid.push_back(std::move(row));
      st.spans.push_back(std::move(spRow));
      if (r < (int)ch.rowPx.size()) st.rowPx.push_back(ch.rowPx[(size_t)r]);
    }
  }
  if ((int)st.grid.size() <= outerRows + 1) return false;
  if ((int)chunks[0].colPx.size() == targetCols) st.colPx = chunks[0].colPx;
  *out = std::move(st);
  return true;
}

}  // namespace

namespace {
void applyWatermarkTextFilter(std::vector<TableResult>& tables, const std::string& filterSpec) {
  if (filterSpec.empty() || tables.empty()) return;
  struct Rule {
    bool isRegex = false;
    std::string literal;
    std::string literalLower;
    std::regex re;
  };
  auto trimAscii = [](std::string s) {
    size_t b = 0;
    while (b < s.size() && std::isspace((unsigned char)s[b])) ++b;
    size_t e = s.size();
    while (e > b && std::isspace((unsigned char)s[e - 1])) --e;
    return s.substr(b, e - b);
  };
  auto asciiLower = [](const std::string& s) {
    std::string out = s;
    for (char& c : out) {
      if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    return out;
  };
  std::string norm;
  norm.reserve(filterSpec.size());
  for (size_t i = 0; i < filterSpec.size();) {
    if (i + 2 < filterSpec.size() && (unsigned char)filterSpec[i] == 0xEF &&
        (unsigned char)filterSpec[i + 1] == 0xBC &&
        ((unsigned char)filterSpec[i + 2] == 0x8C || (unsigned char)filterSpec[i + 2] == 0x9B)) {
      norm.push_back(',');
      i += 3;
    } else {
      norm.push_back(filterSpec[i++]);
    }
  }
  std::vector<Rule> rules;
  std::string curTok;
  bool inRegex = false;
  auto flushTok = [&]() {
    std::string tok = trimAscii(curTok);
    curTok.clear();
    inRegex = false;
    if (tok.empty()) return;
    Rule r;
    if (tok.size() >= 3 && tok.front() == '/' && tok.back() == '/') {
      try {
        r.re = std::regex(tok.substr(1, tok.size() - 2),
                          std::regex_constants::ECMAScript | std::regex_constants::icase);
        r.isRegex = true;
      } catch (const std::regex_error&) {
        r.literal = tok;
        r.literalLower = asciiLower(tok);
      }
    } else {
      r.literal = tok;
      r.literalLower = asciiLower(tok);
    }
    rules.push_back(std::move(r));
  };
  for (size_t i = 0; i < norm.size(); ++i) {
    char c = norm[i];
    if (!inRegex && (c == ',' || c == ';' || c == '\r' || c == '\n')) {
      flushTok();
      continue;
    }
    if (c == '/' && trimAscii(curTok).empty()) {
      inRegex = true;
    } else if (inRegex && c == '/' && (curTok.empty() || curTok.back() != '\\')) {
      inRegex = false;
    }
    curTok.push_back(c);
  }
  flushTok();
  if (rules.empty()) return;
  for (auto& tbl : tables) {
    for (auto& row : tbl.grid) {
      for (auto& cell : row) {
        if (cell.empty()) continue;
        std::string cur = cell;
        bool changed = false;
        for (const auto& r : rules) {
          if (r.isRegex) {
            std::string next = std::regex_replace(cur, r.re, "");
            if (next != cur) {
              cur = std::move(next);
              changed = true;
            }
          } else if (!r.literalLower.empty()) {
            std::string low = asciiLower(cur);
            size_t found = low.find(r.literalLower);
            if (found != std::string::npos) {
              std::string out;
              out.reserve(cur.size());
              size_t start = 0;
              while (found != std::string::npos) {
                out.append(cur, start, found - start);
                start = found + r.literalLower.size();
                found = low.find(r.literalLower, start);
              }
              out.append(cur, start, std::string::npos);
              cur = std::move(out);
              changed = true;
            }
          }
        }
        if (changed) {
          std::string cleaned;
          cleaned.reserve(cur.size());
          bool prevSpace = false;
          for (char c : cur) {
            if (c == ' ' || c == '\t') {
              if (!prevSpace && !cleaned.empty() && cleaned.back() != '\n') {
                cleaned.push_back(' ');
              }
              prevSpace = true;
            } else {
              if (c == '\n') {
                while (!cleaned.empty() && cleaned.back() == ' ') cleaned.pop_back();
              }
              cleaned.push_back(c);
              prevSpace = false;
            }
          }
          cell = trimAscii(std::move(cleaned));
        }
      }
    }
  }
}
}  // namespace

std::vector<TableResult> Recognizer::runMat(const cv::Mat& bgr, const ProgressFn& progress,
                                            const std::atomic<bool>* cancel,
                                            bool isPdfPage) const {
  if (bgr.empty()) return {};
  if (!impl_->dirs.useTencentOcr && !isMinerUVlmAlgorithm(impl_->dirs.tableAlgorithm)) {
    const std::wstring runtimeError = checkLocalRuntime();
    if (!runtimeError.empty()) throw std::runtime_error(narrowUtf8(runtimeError));
  }
  std::vector<TableResult> out = impl_->runImage(bgr, progress, cancel, isPdfPage);
  applyWatermarkTextFilter(out, impl_->dirs.watermarkTextFilter);
  return out;
}

std::vector<TableResult> Recognizer::run(const std::string& imagePath,
                                         const ProgressFn& progress,
                                         const std::atomic<bool>* cancel) const {
  TR_LOG_INFO("recognizer", "run path=%s algo=%d tencent=%d cloud=%d",
              imagePath.c_str(), (int)impl_->dirs.tableAlgorithm,
              impl_->dirs.useTencentOcr ? 1 : 0, impl_->dirs.useCloudOcr ? 1 : 0);
  auto report = [&](int pct, const wchar_t* stage) {
    if (progress) progress(pct, stage);
  };

  // The DLL is delay-loaded, so this is the first point where a broken local runtime can
  // be reported as an ordinary exception instead of killing the process in the loader.
  // Tencent's cloud backend and MinerU VLM (Standard / Advanced via llama.cpp) do not use
  // Paddle Inference and must not require paddle_inference.dll.
  if (!impl_->dirs.useTencentOcr && !isMinerUVlmAlgorithm(impl_->dirs.tableAlgorithm)) {
    const std::wstring runtimeError = checkLocalRuntime();
    if (!runtimeError.empty()) throw std::runtime_error(narrowUtf8(runtimeError));
  }

  if (isPdfPath(imagePath)) {
    report(1, L"正在打开 PDF 文档…");
    PdfOpenStatus openStatus = PdfOpenStatus::Error;
    std::wstring pdfWhy;
    PdfDoc doc = PdfDoc::open(imagePath, impl_->dirs.pdf.password, &openStatus, &pdfWhy, cancel);
    checkCancel(cancel);
    if (openStatus == PdfOpenStatus::PasswordRequired) {
      TR_LOG_WARN("pdf", "password required or wrong path=%s", imagePath.c_str());
      throw std::runtime_error(impl_->dirs.pdf.password.empty()
                                   ? "PDF 已加密，请提供打开密码（命令行使用 --pdf-password）"
                                   : "PDF 密码错误，请检查后重试");
    }
    if (!doc.isOpen()) {
      TR_LOG_ERROR("pdf", "open failed path=%s", imagePath.c_str());
      throw std::runtime_error("无法读取 PDF：" +
                               narrowUtf8(pdfWhy.empty() ? L"未知原因" : pdfWhy));
    }

    // Electronic bank statements carry a real text layer. Reconstruct the table
    // straight from it (exact text / spacing / wrapping) instead of rasterising
    // and OCR-ing, which cannot reproduce full-width punctuation or cell line
    // breaks. Scanned PDFs have no text layer and fall through to OCR below.
    // MinerU Standard prefers native PDF text-layer tables for electronic PDFs and falls
    // back to VLM for scanned/complex PDFs; MinerU Basic and MinerU Advanced always route
    // PDFs through PDFium rasterization + their respective MinerU backends.
    const bool allowPdfTextLayer =
        impl_->dirs.pdf.textLayer &&
        !impl_->dirs.cleanup.isActive() &&
        impl_->dirs.tableAlgorithm != TableAlgorithm::MinerU &&
        impl_->dirs.tableAlgorithm != TableAlgorithm::MinerUAdvanced;
    if (allowPdfTextLayer) {
      std::vector<PdfTextTable> textTables;
      std::wstring textWhy;
      if (extractPdfTextTables(imagePath, impl_->dirs.pdf.password, impl_->dirs.pdf.pageRange,
                               &textTables, &textWhy, impl_->dirs.pdf.mergePages,
                               impl_->dirs.pdf.stripPageNoise) &&
          !textTables.empty()) {
        const bool allBankStmt =
            textTables.size() == 1 && textTables[0].isBankStatement;
        std::vector<TableResult> out;
        if (allBankStmt) {
          TableResult r;
          r.grid = std::move(textTables[0].grid);
          r.spans = std::move(textTables[0].spans);
          r.colPx = std::move(textTables[0].colPx);
          r.rowPx = std::move(textTables[0].rowPx);
          r.sheetName = "Sheet1";
          r.pageStart = textTables[0].pageStart;
          r.pageEnd = textTables[0].pageEnd;
          out.push_back(std::move(r));
        } else {
          std::vector<PdfPageTable> collectedText;
          collectedText.reserve(textTables.size());
          for (auto& tt : textTables) {
            PdfPageTable pt;
            pt.grid = std::move(tt.grid);
            pt.spans = std::move(tt.spans);
            pt.colPx = std::move(tt.colPx);
            pt.rowPx = std::move(tt.rowPx);
            pt.pageStart = tt.pageStart;
            pt.pageEnd = tt.pageEnd;
            collectedText.push_back(std::move(pt));
          }
          std::vector<PdfPageTable> finalText;
          if (impl_->dirs.pdf.mergePages && collectedText.size() > 1) {
            finalText = mergePdfPageTables(std::move(collectedText), impl_->dirs.pdf.stripPageNoise);
          } else {
            finalText = std::move(collectedText);
            if (finalText.size() == 1) {
              finalText[0].sheetName = "Sheet1";
            } else {
              std::map<int, int> perPageTotals, perPageSeen;
              for (const auto& t : finalText) {
                if (t.pageStart > 0 && t.pageStart == t.pageEnd) ++perPageTotals[t.pageStart];
              }
              for (size_t i = 0; i < finalText.size(); ++i) {
                const int p = finalText[i].pageStart;
                if (p > 0 && finalText[i].pageEnd > p) {
                  finalText[i].sheetName =
                      "第" + std::to_string(p) + "-" + std::to_string(finalText[i].pageEnd) + "页";
                } else if (p > 0) {
                  const int idx = ++perPageSeen[p];
                  finalText[i].sheetName = (perPageTotals[p] > 1)
                                               ? ("第" + std::to_string(p) + "页-表" + std::to_string(idx))
                                               : ("第" + std::to_string(p) + "页");
                } else {
                  finalText[i].sheetName = "Sheet" + std::to_string(i + 1);
                }
              }
            }
          }
          out.reserve(finalText.size());
          for (auto& pt : finalText) {
            TableResult r;
            r.grid = std::move(pt.grid);
            r.spans = std::move(pt.spans);
            r.colPx = std::move(pt.colPx);
            r.rowPx = std::move(pt.rowPx);
            r.sheetName = std::move(pt.sheetName);
            r.pageStart = pt.pageStart;
            r.pageEnd = pt.pageEnd;
            out.push_back(std::move(r));
          }
        }
        applyWatermarkTextFilter(out, impl_->dirs.watermarkTextFilter);
        for (auto& t : out) {
            t.engineUsed = (impl_->dirs.tableAlgorithm == TableAlgorithm::Auto)
                               ? "自动 → PDF 文本层"
                               : "PDF 文本层";
            t.routeReason = "pdf_text_layer";
          }
          TR_LOG_INFO("pdf", "text-layer extracted tables=%zu path=%s", out.size(), imagePath.c_str());
        checkCancel(cancel);
        report(100, L"完成");
        return out;
      }
    }

    std::vector<int> pages;
    std::string rangeErr;
    if (!parsePdfPageRange(impl_->dirs.pdf.pageRange, doc.pageCount(), &pages, &rangeErr)) {
      TR_LOG_WARN("pdf", "invalid page range=%s error=%s", impl_->dirs.pdf.pageRange.c_str(), rangeErr.c_str());
      throw std::runtime_error("PDF 页码范围无效：" + rangeErr);
    }

    // Keep Paddle models resident across pages of a multi-page PDF so a 15-page bank
    // statement pays model-load overhead once instead of per page, then release them
    // afterwards when the recognizer was constructed in single-shot (low-memory) mode.
    const bool prevReuse = impl_->reuseModels;
    struct ReuseScope {
      Recognizer::Impl* impl;
      bool prev;
      ~ReuseScope() {
        impl->reuseModels = prev;
        if (!prev) {
          impl->ocr.reset();
          impl->cls.reset();
          impl->docOri.reset();
          impl->layoutDet.reset();
          impl->structure.reset();
          impl->structureDir_.clear();
          impl->cell.reset();
          impl->cellDir_.clear();
          if (impl->vlmEngine) impl->vlmEngine->release();
          impl->vlmEngine.reset();
        }
      }
    } reuseGuard{impl_.get(), prevReuse};
    if (pages.size() > 1) impl_->reuseModels = true;

    struct PreparedPdfPage {
      cv::Mat rawBgr;
      cv::Mat bgr;
      PreprocessInfo ppInfo{};
      std::wstring error;
      bool ok = false;
      bool cancelled = false;
    };
    std::atomic<bool> prefetchAbort{false};
    auto preparePage = [&](int pageIdx) -> PreparedPdfPage {
      PreparedPdfPage pp;
      auto isAborted = [&]() {
        return prefetchAbort.load() || (cancel && cancel->load());
      };
      if (isAborted()) {
        pp.cancelled = true;
        return pp;
      }
      cv::Mat raw;
      {
        StageTimer rt("render_pdf_page");
        if (!doc.renderPageBgr(pageIdx, impl_->dirs.pdf.dpi, impl_->dirs.pdf.maxLongEdgePx,
                               &raw, &pp.error, cancel)) {
          pp.cancelled = isAborted();
          return pp;
        }
      }
      if (isAborted()) {
        pp.cancelled = true;
        return pp;
      }
      if (impl_->dirs.cleanup.isActive() &&
          (impl_->dirs.cleanup.applyToAllPdfPages || impl_->dirs.cleanup.targetPdfPage < 0 ||
           impl_->dirs.cleanup.targetPdfPage == pageIdx)) {
        StageTimer ct("cleanup_pdf_page");
        raw = applyImageCleanup(raw, impl_->dirs.cleanup, /*applyCrop=*/true);
      }
      pp.rawBgr = raw;
      {
        StageTimer pt("preprocess_pdf_page");
        pp.bgr = preprocessPdfPageImage(raw, &pp.ppInfo);
      }
      pp.ok = !pp.bgr.empty();
      if (!pp.ok && pp.error.empty()) pp.error = L"PDF 页面预处理结果为空";
      return pp;
    };

    // Declaration order guarantees `prefetchGuard` sets `prefetchAbort` BEFORE `nextPageFut`
    // waits on exit, and both finish BEFORE `doc` is destroyed.
    std::future<PreparedPdfPage> nextPageFut;
    struct PrefetchGuard {
      std::atomic<bool>* abortFlag;
      std::future<PreparedPdfPage>* fut;
      ~PrefetchGuard() {
        if (abortFlag) abortFlag->store(true);
        if (fut && fut->valid()) fut->wait();
      }
    } prefetchGuard{&prefetchAbort, &nextPageFut};

    // Inspect electronic-PDF page layouts once so prose-only Word pages are skipped and
    // mixed prose+table pages crop out each table region before running table recognition.
    const std::vector<PdfPageLayoutInfo> pageLayouts =
        impl_->dirs.cleanup.isActive()
            ? std::vector<PdfPageLayoutInfo>(pages.size())
            : inspectPdfPagesLayout(imagePath, impl_->dirs.pdf.password, pages);

    std::vector<PdfPageTable> collected;
    std::string firstPreprocessMode;
    std::string firstPreprocessDetail;
    std::string firstEngineUsed;
    const size_t totalPages = pages.size();
    for (size_t pi = 0; pi < totalPages; ++pi) {
      checkCancel(cancel);
      const int pageIdx = pages[pi];
      const int pageNum = pageIdx + 1;
      const int pctLo = 2 + (int)((96 * pi) / totalPages);
      const int pctHi = 2 + (int)((96 * (pi + 1)) / totalPages);
      const std::wstring prefix =
          totalPages > 1
              ? (L"第 " + std::to_wstring(pi + 1) + L"/" + std::to_wstring(totalPages) + L" 页 · ")
              : L"";

      PreparedPdfPage prepared;
      if (pi == 0) {
        if (progress) progress(pctLo, prefix + L"正在渲染 PDF 页面…");
        prepared = preparePage(pageIdx);
      } else {
        prepared = nextPageFut.get();
      }
      if (prepared.cancelled) checkCancel(cancel);
      if (!prepared.ok) {
        checkCancel(cancel);
        throw std::runtime_error("渲染 PDF 第 " + std::to_string(pageNum) + " 页失败：" +
                                 narrowUtf8(prepared.error.empty() ? L"未知原因" : prepared.error));
      }
      checkCancel(cancel);

      // Overlap rendering & preprocessing of page pi+1 with OCR + table inference on page pi.
      if (pi + 1 < totalPages) {
        const int nextIdx = pages[pi + 1];
        nextPageFut = std::async(std::launch::async, preparePage, nextIdx);
      }

      ProgressFn pageProgress;
      if (progress) {
        pageProgress = [&, pctLo, pctHi, prefix](int subPct, const std::wstring& stage) {
          const int mapped =
              pctLo + (std::clamp(subPct, 0, 100) * std::max(1, pctHi - pctLo)) / 100;
          progress(std::clamp(mapped, pctLo, pctHi), prefix + stage);
        };
      }

      const PdfPageLayoutInfo& pageLayout = pageLayouts[pi];
      if (pageLayout.hasTextLayer && pageLayout.tableBoxes.empty() &&
          pageLayout.nonTableTextLines >= 2) {
        TR_LOG_INFO("pdf", "skip prose-only page=%d non_table_lines=%d", pageNum,
                    pageLayout.nonTableTextLines);
        continue;
      }

      auto makeRoiSupersampleFn =
          [&](int rawW, int rawH, int offX, int offY,
              bool deskewed) -> std::function<std::vector<cv::Mat>(const std::vector<cv::Rect>&)> {
        if (!impl_->dirs.pdf.roiSupersample || deskewed || impl_->dirs.cleanup.isActive() ||
            rawW <= 0 || rawH <= 0) {
          return {};
        }
        double pw = 0.0, ph = 0.0;
        if (doc.getPageSizePt(pageIdx, &pw, &ph) && pw > 0.0 && ph > 0.0) {
          const double curLongDpi =
              static_cast<double>(std::max(rawW, rawH)) * 72.0 / std::max(pw, ph);
          if (curLongDpi >= 540.0) return {};
        }
        return [&doc, pageIdx, rawW, rawH, offX, offY,
                cancel](const std::vector<cv::Rect>& rects) -> std::vector<cv::Mat> {
          std::vector<PdfNormRegion> regs;
          regs.reserve(rects.size());
          for (const auto& r : rects) {
            PdfNormRegion nr;
            nr.x0 = static_cast<double>(r.x + offX) / static_cast<double>(rawW);
            nr.y0 = static_cast<double>(r.y + offY) / static_cast<double>(rawH);
            nr.x1 = static_cast<double>(r.x + r.width + offX) / static_cast<double>(rawW);
            nr.y1 = static_cast<double>(r.y + r.height + offY) / static_cast<double>(rawH);
            regs.push_back(nr);
          }
          std::vector<cv::Mat> crops;
          if (!doc.renderPageRegionsBgr(pageIdx, regs, kPdfDpiMax, 1600, &crops, cancel)) {
            return {};
          }
          return crops;
        };
      };

      std::vector<TableResult> pageResults;
      double electronicTblHeightFrac = 0.0;
      for (const auto& tb : pageLayout.tableBoxes) {
        electronicTblHeightFrac += std::max(0.0, tb.y1 - tb.y0);
      }
      const bool needElectronicCrop =
          pageLayout.hasTextLayer && !pageLayout.tableBoxes.empty() &&
          (pageLayout.tableBoxes.size() > 1 ||
           (pageLayout.nonTableTextLines >= 4 && electronicTblHeightFrac < 0.65));
      if (needElectronicCrop) {
        const cv::Mat& srcPage = prepared.rawBgr.empty() ? prepared.bgr : prepared.rawBgr;
        const int imgW = srcPage.cols;
        const int imgH = srcPage.rows;
        const int pad = 14;
        TR_LOG_INFO("pdf", "crop page=%d tables=%zu non_table_lines=%d", pageNum,
                    pageLayout.tableBoxes.size(), pageLayout.nonTableTextLines);
        for (const auto& tb : pageLayout.tableBoxes) {
          checkCancel(cancel);
          const int x0 = std::clamp((int)std::floor(tb.x0 * imgW) - pad, 0, std::max(0, imgW - 1));
          const int y0 = std::clamp((int)std::floor(tb.y0 * imgH) - pad, 0, std::max(0, imgH - 1));
          const int x1 = std::clamp((int)std::ceil(tb.x1 * imgW) + pad, x0 + 1, imgW);
          const int y1 = std::clamp((int)std::ceil(tb.y1 * imgH) + pad, y0 + 1, imgH);
          if (x1 - x0 < 32 || y1 - y0 < 24) continue;
          PreprocessInfo subInfo{};
          cv::Mat tblCrop = preprocessPdfPageImage(
              srcPage(cv::Rect(x0, y0, x1 - x0, y1 - y0)).clone(), &subInfo);
          auto ssFn = !prepared.rawBgr.empty()
                          ? makeRoiSupersampleFn(imgW, imgH, x0 + subInfo.cropX, y0 + subInfo.cropY,
                                                 subInfo.deskewed)
                          : std::function<std::vector<cv::Mat>(const std::vector<cv::Rect>&)>{};
          std::vector<TableResult> sub =
              impl_->runImage(tblCrop, pageProgress, cancel, /*isPdfPage=*/true, ssFn);
          for (auto& sr : sub) pageResults.push_back(std::move(sr));
        }
      } else {
        // Non-electronic-cropped PDF page (scanned PDF or --pdf-force-ocr):
        // Prefer PP-DocLayout_plus-L to isolate each table and strip page headers/footers/
        // seals/prose cleanly (including borderless tables), falling back to morphology
        // when the layout model is unavailable or detects no table.
        std::vector<cv::Rect> scannedBoxes;
        if (!impl_->dirs.cleanup.isActive() && !prepared.rawBgr.empty()) {
          const cv::Mat& srcPage = prepared.rawBgr;
          const int imgW = srcPage.cols;
          const int imgH = srcPage.rows;
          const double pageArea = (double)imgW * (double)imgH;
          bool usedLayoutDet = false;
          if (!impl_->dirs.useCloudOcr &&
              impl_->ensureOptionalModel(impl_->dirs.layoutDet, "layout", cancel)) {
            if (!impl_->layoutDet) {
              StageTimer lt("load_layout");
              impl_->layoutDet = std::make_unique<LayoutDetModel>(
                  impl_->dirs.layoutDet, impl_->engineOpts.cell);
            }
            std::vector<LayoutRegion> allRegions;
            std::vector<LayoutRegion> rawTables;
            {
              StageTimer rt("run_layout");
              allRegions = impl_->layoutDet->detect(srcPage, 0.50);
              rawTables = LayoutDetModel::filterTables(allRegions);
            }
            if (!impl_->reuseModels) impl_->layoutDet.reset();
            checkCancel(cancel);

            std::vector<LayoutRegion> validTables;
            for (const auto& t : rawTables) {
              const double bw = t.box.x2 - t.box.x1;
              const double bh = t.box.y2 - t.box.y1;
              const double frac = pageArea > 0.0 ? (bw * bh) / pageArea : 0.0;
              if (bw >= 40.0 && bh >= 40.0 && frac >= 0.03) validTables.push_back(t);
            }
            if (validTables.size() >= 2) {
              usedLayoutDet = true;
              for (const auto& t : validTables) {
                const int rx = std::clamp((int)std::floor(t.box.x1), 0, std::max(0, imgW - 1));
                const int ry = std::clamp((int)std::floor(t.box.y1), 0, std::max(0, imgH - 1));
                const int rx2 = std::clamp((int)std::ceil(t.box.x2), rx + 1, imgW);
                const int ry2 = std::clamp((int)std::ceil(t.box.y2), ry + 1, imgH);
                scannedBoxes.emplace_back(rx, ry, rx2 - rx, ry2 - ry);
              }
            } else if (validTables.size() == 1) {
              const Box& b = validTables[0].box;
              const double frac =
                  pageArea > 0.0 ? ((b.x2 - b.x1) * (b.y2 - b.y1)) / pageArea : 1.0;
              if (validTables[0].score >= 0.85) {
                // Layout model already confirmed a single table on the page. Crop when it
                // occupies < 88% of the page; when it fills the page (>= 88%), keep the
                // full page untouched and do NOT fall back to morphology splitting (which
                // can shatter high-DPI A3/dense tables into dozens of fragments).
                usedLayoutDet = true;
                if (frac < 0.88) {
                  const int rx = std::clamp((int)std::floor(b.x1), 0, std::max(0, imgW - 1));
                  const int ry = std::clamp((int)std::floor(b.y1), 0, std::max(0, imgH - 1));
                  const int rx2 = std::clamp((int)std::ceil(b.x2), rx + 1, imgW);
                  const int ry2 = std::clamp((int)std::ceil(b.y2), ry + 1, imgH);
                  scannedBoxes.emplace_back(rx, ry, rx2 - rx, ry2 - ry);
                }
              }
            }
          }
          if (!usedLayoutDet && !pageLayout.hasTextLayer && imgW >= 400 && imgH >= 400) {
            // Normalize high-DPI pages (e.g. 300/600 DPI A3) to <= 1600 px before fixed-kernel
            // adaptiveThreshold/dilation so thick borders never fragment into dozens of pieces.
            constexpr int kScanProbeMaxSide = 1600;
            const int longSide = std::max(imgW, imgH);
            const double probeScale =
                longSide > kScanProbeMaxSide ? (double)kScanProbeMaxSide / (double)longSide : 1.0;
            cv::Mat probeBgr = srcPage;
            if (probeScale < 1.0) {
              cv::resize(srcPage, probeBgr,
                         cv::Size(std::max(1, (int)std::lround(imgW * probeScale)),
                                  std::max(1, (int)std::lround(imgH * probeScale))),
                         0, 0, cv::INTER_AREA);
            }
            const int pW = probeBgr.cols;
            const int pH = probeBgr.rows;
            cv::Mat gray, bin;
            cv::cvtColor(probeBgr, gray, cv::COLOR_BGR2GRAY);
            cv::adaptiveThreshold(gray, bin, 255, cv::ADAPTIVE_THRESH_MEAN_C,
                                  cv::THRESH_BINARY_INV, 15, 10);
            cv::Mat hMask, vMask, gridMask;
            const int hk = std::max(28, pW / 28);
            const int vk = std::max(24, pH / 36);
            cv::morphologyEx(bin, hMask, cv::MORPH_OPEN,
                             cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hk, 1)));
            cv::morphologyEx(bin, vMask, cv::MORPH_OPEN,
                             cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, vk)));
            cv::bitwise_or(hMask, vMask, gridMask);
            cv::dilate(gridMask, gridMask,
                       cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 5)));
            cv::Mat labels, stats, centroids;
            const int nComp = cv::connectedComponentsWithStats(gridMask, labels, stats, centroids);
            double unionArea = 0.0;
            cv::Mat coveredMask = cv::Mat::zeros(pH, pW, CV_8UC1);
            std::vector<cv::Rect> probeBoxes;
            for (int ci = 1; ci < nComp; ++ci) {
              const int x = stats.at<int>(ci, cv::CC_STAT_LEFT);
              const int y = stats.at<int>(ci, cv::CC_STAT_TOP);
              const int w = stats.at<int>(ci, cv::CC_STAT_WIDTH);
              const int h = stats.at<int>(ci, cv::CC_STAT_HEIGHT);
              if (w < pW * 0.20 || h < 48) continue;
              cv::Rect r(x, y, w, h);
              const int hPx = cv::countNonZero(hMask(r));
              const int vPx = cv::countNonZero(vMask(r));
              if (hPx < w * 1.4 || vPx < h * 1.4) continue;
              probeBoxes.push_back(r);
              unionArea += (double)w * (double)h;
              cv::rectangle(coveredMask, r, cv::Scalar(255), cv::FILLED);
            }
            if (!probeBoxes.empty()) {
              std::sort(probeBoxes.begin(), probeBoxes.end(),
                        [](const cv::Rect& a, const cv::Rect& b) {
                          if (std::abs(a.y - b.y) > 20) return a.y < b.y;
                          return a.x < b.x;
                        });
              cv::Mat outsideBin;
              cv::bitwise_and(bin, ~coveredMask, outsideBin);
              const int outsideInk = cv::countNonZero(outsideBin);
              const bool hasProseOutside =
                  (probeBoxes.size() > 1) ||
                  (outsideInk > (int)(unionArea * 0.04) && unionArea < (double)pW * (double)pH * 0.45);
              if (hasProseOutside) {
                for (const auto& pr : probeBoxes) {
                  const int rx = std::clamp((int)std::floor(pr.x / probeScale), 0, imgW - 1);
                  const int ry = std::clamp((int)std::floor(pr.y / probeScale), 0, imgH - 1);
                  const int rx2 =
                      std::clamp((int)std::ceil((pr.x + pr.width) / probeScale), rx + 1, imgW);
                  const int ry2 =
                      std::clamp((int)std::ceil((pr.y + pr.height) / probeScale), ry + 1, imgH);
                  scannedBoxes.emplace_back(rx, ry, rx2 - rx, ry2 - ry);
                }
              }
            }
          }
        }
        if (!scannedBoxes.empty()) {
          const cv::Mat& srcPage = prepared.rawBgr;
          const int pad = 16;
          TR_LOG_INFO("pdf", "scanned-crop page=%d tables=%zu", pageNum, scannedBoxes.size());
          for (const auto& r : scannedBoxes) {
            checkCancel(cancel);
            const int x0 = std::max(0, r.x - pad);
            const int y0 = std::max(0, r.y - pad);
            const int x1 = std::min(srcPage.cols, r.x + r.width + pad);
            const int y1 = std::min(srcPage.rows, r.y + r.height + pad);
            PreprocessInfo subInfo{};
            cv::Mat tblCrop = preprocessPdfPageImage(
                srcPage(cv::Rect(x0, y0, x1 - x0, y1 - y0)).clone(), &subInfo);
            auto ssFn = makeRoiSupersampleFn(srcPage.cols, srcPage.rows, x0 + subInfo.cropX,
                                             y0 + subInfo.cropY, subInfo.deskewed);
            std::vector<TableResult> sub =
                impl_->runImage(tblCrop, pageProgress, cancel, /*isPdfPage=*/true, ssFn);
            for (auto& sr : sub) pageResults.push_back(std::move(sr));
          }
        } else {
          auto ssFn = makeRoiSupersampleFn(prepared.rawBgr.cols, prepared.rawBgr.rows,
                                           prepared.ppInfo.cropX, prepared.ppInfo.cropY,
                                           prepared.ppInfo.deskewed);
          pageResults =
              impl_->runImage(prepared.bgr, pageProgress, cancel, /*isPdfPage=*/true, ssFn);
        }
      }
      for (auto& trRes : pageResults) {
        if (firstPreprocessMode.empty() && !trRes.preprocessMode.empty()) {
          firstPreprocessMode = trRes.preprocessMode;
          firstPreprocessDetail = trRes.preprocessDetail;
        }
        if (firstEngineUsed.empty() && !trRes.engineUsed.empty()) {
          firstEngineUsed = trRes.engineUsed;
        }
        if (trRes.grid.empty()) continue;
        PdfPageTable pt;
        pt.grid = std::move(trRes.grid);
        pt.spans = std::move(trRes.spans);
        pt.colPx = std::move(trRes.colPx);
        pt.rowPx = std::move(trRes.rowPx);
        pt.html = std::move(trRes.html);
        pt.tableCls = std::move(trRes.tableCls);
        pt.pageStart = pageNum;
        pt.pageEnd = pageNum;
        cleanOcrPageTable(&pt);  // strip title/account/footer rows, split merged header
        if (pt.grid.empty()) continue;
        collected.push_back(std::move(pt));
      }
    }

    if (collected.empty()) throw std::runtime_error("未在 PDF 中识别出表格内容");

    std::vector<PdfPageTable> finalPages;
    if (impl_->dirs.pdf.mergePages && collected.size() > 1) {
      report(99, L"正在合并跨页表格…");
      finalPages = mergePdfPageTables(std::move(collected), impl_->dirs.pdf.stripPageNoise);
    } else {
      finalPages = std::move(collected);
      if (finalPages.size() == 1) {
        finalPages[0].sheetName = "Sheet1";
      } else {
        std::map<int, int> perPageTotals, perPageSeen;
        for (const auto& t : finalPages) {
          if (t.pageStart > 0 && t.pageStart == t.pageEnd) ++perPageTotals[t.pageStart];
        }
        for (size_t i = 0; i < finalPages.size(); ++i) {
          const int p = finalPages[i].pageStart;
          if (p > 0) {
            const int idx = ++perPageSeen[p];
            finalPages[i].sheetName = (perPageTotals[p] > 1)
                                         ? ("第" + std::to_string(p) + "页-表" + std::to_string(idx))
                                         : ("第" + std::to_string(p) + "页");
          } else {
            finalPages[i].sheetName = "Sheet" + std::to_string(i + 1);
          }
        }
      }
    }

    std::vector<TableResult> out;
    out.reserve(finalPages.size());
    for (auto& pt : finalPages) {
      TableResult r;
      r.grid = std::move(pt.grid);
      r.spans = std::move(pt.spans);
      r.colPx = std::move(pt.colPx);
      r.rowPx = std::move(pt.rowPx);
      r.html = std::move(pt.html);
      r.tableCls = std::move(pt.tableCls);
      r.sheetName = std::move(pt.sheetName);
      r.pageStart = pt.pageStart;
      r.pageEnd = pt.pageEnd;
      r.preprocessMode = firstPreprocessMode;
      r.preprocessDetail = firstPreprocessDetail;
      if (r.engineUsed.empty()) r.engineUsed = firstEngineUsed;
      out.push_back(std::move(r));
    }
    applyWatermarkTextFilter(out, impl_->dirs.watermarkTextFilter);
    report(100, L"识别完成");
    return out;
  }

  report(2, L"正在读取图片…");
  // Read through the wide API (cv::imread takes a narrow path and would decode it with the
  // process code page, failing on non-ASCII names such as "E:\表\图.png"), then decode with
  // a WIC fallback for the formats this OpenCV build has no codec for.
  std::wstring why;
  cv::Mat bgr;
  {
    StageTimer dt("decode_image");
    bgr = decodeImageFile(imagePath, &why);
  }
  if (bgr.empty()) {
    TR_LOG_ERROR("recognizer", "decode image failed path=%s", imagePath.c_str());
    throw std::runtime_error("无法读取图片：" + narrowUtf8(why.empty() ? L"未知原因" : why));
  }
  TR_LOG_DEBUG("recognizer", "decoded image %dx%d", bgr.cols, bgr.rows);
  if (impl_->dirs.cleanup.isActive()) {
    report(3, L"正在应用图像清理…");
    StageTimer ct("interactive_cleanup");
    bgr = applyImageCleanup(bgr, impl_->dirs.cleanup, /*applyCrop=*/true);
    TR_LOG_INFO("recognizer", "applied interactive image cleanup -> %dx%d", bgr.cols, bgr.rows);
  }
  checkCancel(cancel);
  std::vector<TableResult> results = impl_->runImage(bgr, progress, cancel);
  applyWatermarkTextFilter(results, impl_->dirs.watermarkTextFilter);
  return results;
}


namespace {

struct AppliedPreprocess {
  cv::Mat image;
  PreprocessInfo info;
  PreprocessMode resolvedMode = PreprocessMode::Manual;
  bool refineLowConf = false;
  bool colorRules = false;
  GridSensitivity gridSensitivity = GridSensitivity::Auto;
  std::string modeLabel;
  std::string modeDetail;
};

AppliedPreprocess applyConfiguredPreprocessing(const cv::Mat& bgrIn, const EnhanceOptions& enhance,
                                               bool isPdfPage, const ProgressFn& progress,
                                               bool allowAutoSense = false) {
  AppliedPreprocess out;
  out.image = bgrIn;
  out.resolvedMode = enhance.mode;
  out.refineLowConf = enhance.refineLowConf;
  out.colorRules = enhance.colorRules;

  auto report = [&](int pct, const std::wstring& stage) {
    if (progress) progress(pct, stage);
  };

  if (enhance.mode == PreprocessMode::Auto) {
    report(2, L"正在评估图像质量…");
    const PreprocessDetectionResult det = detectPreprocessMode(bgrIn, isPdfPage);
    out.resolvedMode = det.detectedMode;
    out.refineLowConf = det.enableRefineLowConf;
    out.colorRules = det.enableColorRules;
    out.gridSensitivity = GridSensitivity::Auto;
    out.modeLabel = det.modeNameZh;
    out.modeDetail = det.reasonZh;

    std::wstring msg = widenUtf8(det.modeNameZh);
    if (!det.reasonZh.empty()) msg += L"（" + widenUtf8(det.reasonZh) + L"）";
    report(4, msg);
    TR_LOG_INFO("preprocess",
                "mode=auto detected=%s reason=%s p85=%d p02=%d uneven=%d skew=%.2f sharp=%.2f "
                "wm=%d stamp=%d color=%d speckle=%d faded=%d blur=%d chrome=%d",
                det.modeKey.c_str(), det.reasonZh.c_str(), det.bgLuminanceP85, det.inkFloorP02,
                det.bgUnevenness, det.skewAngleDeg, det.sharpnessRatio, det.hasWatermark ? 1 : 0,
                det.hasRedStamp ? 1 : 0, det.hasColorRules ? 1 : 0, det.hasSpeckleNoise ? 1 : 0,
                det.hasFadedInk ? 1 : 0, det.hasBlur ? 1 : 0, det.hasWindowChrome ? 1 : 0);

    if (det.preprocessOpt.any()) {
      StageTimer pt("preprocess_auto");
      out.image = preprocessTableImage(bgrIn, det.preprocessOpt, &out.info);
    }
    return out;
  }

  if (enhance.mode != PreprocessMode::Manual) {
    const PreprocessDetectionResult preset = resolvePresetPreprocess(enhance.mode, isPdfPage);
    out.resolvedMode = preset.detectedMode;
    out.refineLowConf = preset.enableRefineLowConf;
    out.colorRules = preset.enableColorRules;
    out.gridSensitivity = preset.gridSensitivity;
    out.modeLabel = preset.modeNameZh + "（预设）";
    out.modeDetail = preset.reasonZh;

    std::wstring msg = L"预处理模式：" + widenUtf8(preset.modeNameZh) + L"（预设），正在预处理…";
    report(4, msg);
    TR_LOG_INFO("preprocess", "mode=preset(%s) pdf=%d", preset.modeKey.c_str(), isPdfPage ? 1 : 0);

    if (preset.preprocessOpt.any()) {
      StageTimer pt("preprocess_preset");
      out.image = preprocessTableImage(bgrIn, preset.preprocessOpt, &out.info);
    }
    return out;
  }

  // Manual mode: honor each individual user flag 1:1 (all off by default for Golden Test parity).
  PreprocessOptions ppOpt{};
  ppOpt.cropMargins = !isPdfPage && enhance.cropMargins;
  ppOpt.stripWindowChrome = !isPdfPage && enhance.stripWindowChrome;
  ppOpt.cropTableRoi = !isPdfPage && enhance.cropTableRoi;
  ppOpt.dewarpPerspective = !isPdfPage && enhance.dewarpPerspective;
  ppOpt.deskew = !isPdfPage && enhance.deskew;
  ppOpt.invertDarkMode = enhance.invertDarkMode;
  ppOpt.removeWatermark = !isPdfPage && enhance.removeWatermark;
  ppOpt.userExplicitWatermark = ppOpt.removeWatermark;
  ppOpt.removeRedStamp = !isPdfPage && enhance.removeRedStamp;
  ppOpt.normalizeScan = !isPdfPage && enhance.normalizeScan;
  ppOpt.denoiseSpeckle = enhance.denoiseSpeckle;
  ppOpt.boostFadedInk = enhance.boostFadedInk;
  ppOpt.sharpenBlurry = enhance.sharpenBlurry;
  if (allowAutoSense && !isPdfPage && !ppOpt.any() && !bgrIn.empty() && bgrIn.type() == CV_8UC3) {
    // Fast (<0.5 ms) auto-sensing in TableAlgorithm::Auto when no manual flags are set:
    // invert unambiguous dark-theme screenshots and enable chromatic rules on saturated tables.
    const int maxSide = std::max(bgrIn.rows, bgrIn.cols);
    cv::Mat probe = bgrIn;
    if (maxSide > 256) {
      const double s = 256.0 / static_cast<double>(maxSide);
      cv::resize(bgrIn, probe,
                 cv::Size(std::max(1, static_cast<int>(std::lround(bgrIn.cols * s))),
                          std::max(1, static_cast<int>(std::lround(bgrIn.rows * s)))),
                 0, 0, cv::INTER_AREA);
    }
    std::vector<int> grays;
    grays.reserve(static_cast<size_t>(probe.rows * probe.cols));
    int satPixels = 0;
    for (int y = 0; y < probe.rows; ++y) {
      const cv::Vec3b* row = probe.ptr<cv::Vec3b>(y);
      for (int x = 0; x < probe.cols; ++x) {
        const int b = row[x][0], g = row[x][1], r = row[x][2];
        grays.push_back((b * 29 + g * 150 + r * 77) >> 8);
        const int mx = std::max({b, g, r});
        const int mn = std::min({b, g, r});
        if (mx - mn >= 36) ++satPixels;
      }
    }
    if (!grays.empty()) {
      const size_t i50 = grays.size() / 2;
      std::nth_element(grays.begin(), grays.begin() + static_cast<std::ptrdiff_t>(i50),
                       grays.end());
      const int p50 = grays[i50];
      const size_t i85 = (grays.size() * 85) / 100;
      std::nth_element(grays.begin(), grays.begin() + static_cast<std::ptrdiff_t>(i85),
                       grays.end());
      const int p85 = grays[i85];
      // Measure crisp highlight percentile on a strided sample of the UNBLURRED original image
      // (INTER_AREA downscaling blurs 1px bright text into dark background and hides crisp UI text!).
      std::vector<int> rawGrays;
      const int rStepY = std::max(1, bgrIn.rows / 128);
      const int rStepX = std::max(1, bgrIn.cols / 128);
      rawGrays.reserve(128 * 128);
      for (int y = 0; y < bgrIn.rows; y += rStepY) {
        const cv::Vec3b* row = bgrIn.ptr<cv::Vec3b>(y);
        for (int x = 0; x < bgrIn.cols; x += rStepX) {
          rawGrays.push_back((row[x][0] * 29 + row[x][1] * 150 + row[x][2] * 77) >> 8);
        }
      }
      int rawP99 = 0;
      if (!rawGrays.empty()) {
        const size_t ri99 = (rawGrays.size() * 99) / 100;
        std::nth_element(rawGrays.begin(), rawGrays.begin() + static_cast<std::ptrdiff_t>(ri99),
                         rawGrays.end());
        rawP99 = rawGrays[ri99];
      }
      // TAB-01: Crisp high-contrast dark UI screenshots (rawP99 >= 180) are already recognized
      // natively at ~98-100% by PP-OCRv6 + SLANet; inverting them washes out slate row bands
      // and collapses rows (caused -39.55% regression on ext12 25_暗黑模式_01). Only auto-invert
      // genuinely dim/low-contrast dark images (rawP99 < 175).
      if (p50 < 65 && p85 < 95 && rawP99 < 175) {
        ppOpt.invertDarkMode = true;
        TR_LOG_INFO("preprocess", "auto_sense: dark_mode inverted (p50=%d p85=%d rawP99=%d)", p50,
                    p85, rawP99);
      }
      const double satFrac =
          static_cast<double>(satPixels) / static_cast<double>(grays.size());
      if (satFrac >= 0.035 && !out.colorRules) {
        out.colorRules = true;
        TR_LOG_INFO("preprocess", "auto_sense: chromatic_rules enabled (sat=%.3f)", satFrac);
      }
    }
  }
  if (ppOpt.any()) {
    out.modeLabel = "自定义";
    report(4, L"预处理模式：自定义，正在预处理…");
    StageTimer pt("preprocess_manual");
    out.image = preprocessTableImage(bgrIn, ppOpt, &out.info);
  }
  return out;
}

}  // namespace

std::vector<TableResult> Recognizer::Impl::runImageMinerU(const cv::Mat& bgrIn,
                                                          const ProgressFn& progress,
                                                          const std::atomic<bool>* cancel,
                                                          bool isPdfPage) const {
  auto report = [&](int pct, const wchar_t* stage) {
    if (progress) progress(pct, stage);
  };

  const AppliedPreprocess applied =
      applyConfiguredPreprocessing(bgrIn, dirs.enhance, isPdfPage, progress);
  const bool effRefine = applied.refineLowConf;
  const bool effColorRules = applied.colorRules;
  const GridSensitivity effGridSens =
      (dirs.gridSensitivity == GridSensitivity::Auto) ? applied.gridSensitivity : dirs.gridSensitivity;
  const cv::Mat bgr =
      (dirs.enhance.mode == PreprocessMode::RawModel)
          ? applied.image
          : suppressTableInterference(applied.image, nullptr, applied.info.watermarkRemoved);
  if (vlmEngine) {
    vlmEngine->release();
    vlmEngine.reset();
  }

  const bool parallelBranches =
      hwProfile.allowParallelBranches && !dirs.useCloudOcr && !dirs.useTencentOcr;

  std::vector<OcrBox> ocrBoxes;
  StructResult structRes;
  std::string tableCls;
  double clsScore = 1.0;

  std::atomic<bool> branchAbort{false};
  auto checkBranch = [&] {
    checkCancel(cancel);
    if (branchAbort.load()) throw Cancelled();
  };

  // OCR branch: PP-OCR det+rec (or cloud OCR). MinerU handles cross-cell splitting
  // inside matchOcrCell(), so raw OCR polygons are passed without grid pre-splitting.
  auto runOcrBranch = [&](const std::function<void(int, const std::wstring&)>& ocrReport) {
    if (dirs.useCloudOcr) {
      ocrReport(8, L"准备云端识别…");
      CloudOcr cloudOcr(dirs.cloudToken, dirs.cloudModel);
      ocrBoxes = cloudOcr.run(bgr, ocrReport, cancel);
    } else {
      ocrReport(8, L"正在检测文本区域（MinerU v4.4.1）…");
      if (!ocr)
        ocr = std::make_unique<OcrPipeline>(dirs.det, dirs.rec, reuseModels, engineOpts.det,
                                            engineOpts.rec, hwProfile.recWorkers,
                                            hwProfile.detHighResLimit, effRefine);
      else
        ocr->setRefine(effRefine);
      int lastReportedPct = -1;
      auto onRecProgress = [&](int done, int total) {
        const int pct = total > 0 ? (22 + (32 * done) / total) : 54;
        if (done == 0 || done == total || pct != lastReportedPct) {
          lastReportedPct = pct;
          if (total > 0) {
            ocrReport(pct, L"正在识别文本 (" + std::to_wstring(done) + L"/" +
                               std::to_wstring(total) + L")");
          } else {
            ocrReport(pct, L"文本识别完成");
          }
        }
      };
      OcrPipeline::RunOptions ocrOpt;
      if (isPdfPage) {
        ocrOpt.isPdfPage = true;
        ocrOpt.pdfDetLimit =
            hwProfile.lowMemory ? 1280 : (hwProfile.highMemory ? 1920 : 1600);
      }
      ocrBoxes = ocr->run(bgr, onRecProgress, cancel, nullptr, ocrOpt);
      if (!reuseModels) ocr.reset();
    }
  };

  // Table branch: PP-LCNet table classifier + SLANet_plus structure recognition.
  // Unlike the self-developed pipeline, MinerU does not require RT-DETR cell detectors.
  auto runTableBranch = [&](const std::function<void(int, const std::wstring&)>& tblReport) {
    tblReport(56, L"正在判断表格类型（MinerU v4.4.1）…");
    if (!cls) {
      StageTimer lt("load_cls");
      cls = std::make_unique<ClsModel>(dirs.tableCls, engineOpts.cls);
    }
    {
      StageTimer rt("run_cls");
      auto clsPair = cls->classifyWithScore(bgr);
      tableCls = std::move(clsPair.first);
      clsScore = clsPair.second;
    }
    if (!reuseModels) cls.reset();
    checkBranch();

    tblReport(72, L"正在解析表格结构（MinerU v4.4.1 SLANet）…");
    if (!structure) {
      StageTimer lt("load_struct");
      structure = std::make_unique<StructModel>(dirs.structure, engineOpts.structure);
    }
    {
      StageTimer rt("run_struct");
      structRes = structure->run(bgr);
    }
    if (!reuseModels) structure.reset();
    checkBranch();
  };

  if (parallelBranches) {
    // Preload RecModel before spawning tblThread so load_rec (~150 ms) does not stall
    // for 3-6 s on Engine's createMutex behind load_cell.
    if (!ocr)
      ocr = std::make_unique<OcrPipeline>(dirs.det, dirs.rec, reuseModels, engineOpts.det,
                                          engineOpts.rec, hwProfile.recWorkers,
                                          hwProfile.detHighResLimit, effRefine);
    ocr->preloadRec();
    std::atomic<int> ocrLocal{0}, tblLocal{0};
    std::mutex progressMutex;
    int lastPct = -1;
    auto branchReport = [&](std::atomic<int>& local, int pct, const std::wstring& stage) {
      local.store(std::clamp(pct, 0, 100));
      const int combined = 2 + (ocrLocal.load() * 58 + tblLocal.load() * 28) / 100;
      std::lock_guard<std::mutex> lock(progressMutex);
      if (combined <= lastPct) return;
      lastPct = combined;
      if (progress) progress(combined, stage);
    };
    auto ocrReport = [&](int pct, const std::wstring& stage) {
      const int local = pct <= 8 ? 0 : (pct <= 22 ? 12 : 12 + (pct - 22) * 88 / 32);
      branchReport(ocrLocal, local, stage);
    };
    auto tblReport = [&](int pct, const std::wstring& stage) {
      branchReport(tblLocal, (pct - 56) * 100 / 30, stage);
    };

    std::exception_ptr ocrErr, tblErr;
    std::thread tblThread([&] {
      try {
        runTableBranch(tblReport);
      } catch (...) {
        branchAbort = true;
        tblErr = std::current_exception();
      }
    });
    try {
      runOcrBranch(ocrReport);
    } catch (...) {
      branchAbort = true;
      ocrErr = std::current_exception();
    }
    tblThread.join();
    if (ocrErr) std::rethrow_exception(ocrErr);
    if (tblErr) std::rethrow_exception(tblErr);
    checkCancel(cancel);
  } else {
    auto serialReport = [&](int pct, const std::wstring& stage) {
      if (progress) progress(pct, stage);
    };
    runOcrBranch(serialReport);
    checkCancel(cancel);
    runTableBranch(serialReport);
    checkCancel(cancel);
  }

  report(88, L"正在执行 MinerU v4.4.1 表格匹配…");
  std::vector<mineru::OcrItem> ocrItems = mineru::buildOcrItems(ocrBoxes, bgr.rows, bgr.cols);

  // Stage 1: MinerU PaddleTable (SLANet_plus TableMatch) — base wireless result.
  mineru::PaddleTableOutput wirelessOut;
  {
    StageTimer mt("mineru_slanet_match");
    wirelessOut = mineru::runPaddleTableMatch(structRes.structure, structRes.bboxFloat, ocrItems,
                                              /*filterOcrResult=*/true);
  }
  checkCancel(cancel);

  std::string finalHtml = wirelessOut.predHtml;
  std::vector<mineru::LogicPoint> finalLogic = wirelessOut.logicPoints;
  std::vector<mineru::Rect4> finalRects = wirelessOut.cellBboxes;

  // Stage 2: MinerU wired-table recovery when classified as wired_table or low-confidence
  // wireless_table (< 0.9), mirroring MinerU UnetTableModel.predict routing.
  const bool tryWired = (tableCls == "wired_table") ||
                        (tableCls == "wireless_table" && clsScore < 0.9);
  if (tryWired) {
    report(93, L"正在执行 MinerU v4.4.1 有线表重建…");
    mineru::BlankCellRecFn blankRecFn;
    if (!dirs.useCloudOcr && !dirs.rec.empty()) {
      blankRecFn = [&](const std::vector<cv::Mat>& crops) {
        if (!ocr)
          ocr = std::make_unique<OcrPipeline>(dirs.det, dirs.rec, reuseModels, engineOpts.det,
                                              engineOpts.rec, hwProfile.recWorkers,
                                              hwProfile.detHighResLimit,
                                              effRefine);
        else
          ocr->setRefine(effRefine);
        auto res = ocr->recognizeCrops(crops, cancel);
        if (!reuseModels) ocr.reset();
        return res;
      };
    }

    mineru::WiredTableOutput wiredOut;
    {
      StageTimer wt("mineru_wired_recover");
      wiredOut = mineru::runWiredTableRecognition(bgr, ocrItems, effColorRules,
                                                  effGridSens, blankRecFn);
    }
    checkCancel(cancel);

    if (!wiredOut.predHtml.empty() &&
        !mineru::shouldFallbackToWireless(wiredOut.predHtml, wirelessOut.predHtml, ocrItems)) {
      finalHtml = std::move(wiredOut.predHtml);
      finalLogic = std::move(wiredOut.logicPoints);
      finalRects.clear();
      finalRects.reserve(wiredOut.cellPolygons.size());
      for (const auto& poly : wiredOut.cellPolygons) {
        double x0 = std::min({poly[0][0], poly[1][0], poly[2][0], poly[3][0]});
        double y0 = std::min({poly[0][1], poly[1][1], poly[2][1], poly[3][1]});
        double x1 = std::max({poly[0][0], poly[1][0], poly[2][0], poly[3][0]});
        double y1 = std::max({poly[0][1], poly[1][1], poly[2][1], poly[3][1]});
        finalRects.push_back({x0, y0, x1, y1});
      }
    }
  }

  report(97, L"正在生成表格…");
  TableResult result = mineru::buildTableResultFromHtml(finalHtml, finalLogic, finalRects, tableCls);
  result.preprocessMode = applied.modeLabel;
  result.preprocessDetail = applied.modeDetail;
  result.engineUsed = "MinerU 基础版";
  TR_LOG_INFO("mineru", "done table_cls=%s rows=%zu cols=%zu ocr_boxes=%zu",
              tableCls.c_str(), result.grid.size(),
              result.grid.empty() ? 0 : result.grid[0].size(), ocrBoxes.size());
  report(100, L"识别完成");
  return {std::move(result)};
}

std::vector<TableResult> Recognizer::Impl::runImageMinerUVlm(const cv::Mat& bgrIn,
                                                             const ProgressFn& progress,
                                                             const std::atomic<bool>* cancel,
                                                             bool isPdfPage) const {
  const AppliedPreprocess applied =
      applyConfiguredPreprocessing(bgrIn, dirs.enhance, isPdfPage, progress);
  const cv::Mat bgr = applied.image;

  const std::string tag = (dirs.tableAlgorithm == TableAlgorithm::MinerUAdvanced)
                              ? "mineru_vlm_advanced"
                              : "mineru_vlm_standard";
  // Provision MinerU2.5-Pro VLM weights lazily on first actual VLM use, so electronic PDFs
  // handled via the native text layer in MinerU Standard never trigger a 1.2 GB download.
  if (provision && dirs.vlm.serverUrl.empty()) {
    const char* envUrl = std::getenv("SNAP2EXCEL_VLM_URL");
    if (!envUrl || !*envUrl) {
      std::string err;
      if (!provision("MinerU2.5-Pro-1.2B", err)) {
        if (cancel && cancel->load()) throw Cancelled();
        throw std::runtime_error(err.empty() ? "MinerU VLM 模型不可用" : err);
      }
      if (progress) progress(5, L"正在加载 MinerU2.5-Pro VLM 模型…");
    }
  }

  // The VLM (llama.cpp) is a compute-bound matrix-multiply workload that scales with
  // core count, unlike the memory-bandwidth-bound det/cls/struct/cell branches. It runs
  // standalone (no CV branch contending), so give it every physical (P-)core by default
  // instead of the low tableBranchThreads budget; --vlm-threads still overrides.
  // Free cached ONNX / DirectML / OpenVINO sessions before initializing VLM so their
  // working set and shared iGPU aperture do not starve llama.cpp / mtmd.
  releaseCachedModelsForVlm();

  const int cpuThreads = std::max(1, hwProfile.perfCores);

  std::vector<TableResult> tables;
  if (reuseModels) {
    if (!vlmEngine) {
      vlmEngine = std::make_unique<mineru::VlmEngine>(dirs.vlm, dirs.modelsRoot, cpuThreads);
    }
    tables = vlmEngine->recognizeTables(bgr, isPdfPage, tag, progress, cancel);
  } else {
    mineru::VlmEngine engine(dirs.vlm, dirs.modelsRoot, cpuThreads);
    tables = engine.recognizeTables(bgr, isPdfPage, tag, progress, cancel);
  }
  for (auto& t : tables) {
    t.preprocessMode = applied.modeLabel;
    t.preprocessDetail = applied.modeDetail;
    t.engineUsed = (dirs.tableAlgorithm == TableAlgorithm::MinerUAdvanced) ? "MinerU2.5-Pro 增强版" : "MinerU2.5-Pro 标准版";
  }
  return tables;
}

std::vector<TableResult> Recognizer::Impl::runImage(
    const cv::Mat& bgrIn, const ProgressFn& pageProgress, const std::atomic<bool>* cancel,
    bool isPdfPage,
    const std::function<std::vector<cv::Mat>(const std::vector<cv::Rect>&)>& pdfRoiSupersampleFn)
    const {
  auto pageReport = [&](int pct, const wchar_t* stage) {
    if (pageProgress) pageProgress(pct, stage);
  };

  // Tencent's table API returns the whole table, so it bypasses structure/classification/
  // cell detection entirely and can return several tables for one image.
  if (dirs.useTencentOcr) {
    TencentOcr tencent(TencentConfig{dirs.tencentVersion, dirs.tencentSecretId,
                                     dirs.tencentSecretKey, dirs.tencentRegion});
    auto tTables = tencent.run(bgrIn, pageProgress, cancel);
    for (auto& t : tTables) t.engineUsed = "腾讯云端";
    return tTables;
  }

  if (dirs.tableAlgorithm == TableAlgorithm::MinerU) {
    return runImageMinerU(bgrIn, pageProgress, cancel, isPdfPage);
  }
  if (isMinerUVlmAlgorithm(dirs.tableAlgorithm)) {
    return runImageMinerUVlm(bgrIn, pageProgress, cancel, isPdfPage);
  }

  // Stage 0: Whole-page orientation correction (SelfDeveloped pipeline only).
  // Prefer PP-LCNet_x1_0_doc_ori (~5 ms) when installed; fall back to the OCR-det probe
  // when docOri is absent. Upright pages pass through untouched so golden parity holds.
  syncNeuralService();
  const bool autoSensePreprocess = (dirs.tableAlgorithm == TableAlgorithm::Auto);
  cv::Mat orientedIn = bgrIn;
  AppliedPreprocess applied =
      applyConfiguredPreprocessing(orientedIn, dirs.enhance, isPdfPage, pageProgress,
                                   autoSensePreprocess);
  PreprocessInfo supInfo{};
  cv::Mat pageBgr =
      suppressTableInterference(applied.image, &supInfo, applied.info.watermarkRemoved);
  if (supInfo.watermarkRemoved || supInfo.redStampRemoved) {
    TR_LOG_INFO("preprocess", "suppress_interference wm=%d stamp=%d %dx%d",
                supInfo.watermarkRemoved ? 1 : 0, supInfo.redStampRemoved ? 1 : 0, pageBgr.cols,
                pageBgr.rows);
  }

  std::vector<std::vector<cv::Point>> pageOrientPolys;
  bool pageHasOrientPolys = false;
  int orientDegrees = 0;
  if (dirs.enhance.autoOrient && !dirs.useCloudOcr) {
    if (ensureOptionalModel(dirs.docOri, "orient", cancel)) {
      pageReport(3, L"正在检测页面方向…");
      if (!docOri) {
        StageTimer lt("load_doc_ori");
        docOri = std::make_unique<ClsModel>(dirs.docOri, engineOpts.cls);
      }
      std::pair<std::string, double> oriPred;
      {
        StageTimer rt("run_doc_ori");
        oriPred = docOri->classifyWithScore(bgrIn);
      }
      if (!reuseModels) docOri.reset();
      const int predAngle = std::atoi(oriPred.first.c_str());
      int cwFix =
          (predAngle == 90 || predAngle == 180 || predAngle == 270) ? ((360 - predAngle) % 360) : 0;
      if (cwFix == 180 && oriPred.second >= 0.70 && oriPred.second < 0.96) {
        // PP-LCNet_x1_0_doc_ori resizes to 224x224 and can falsely predict 180 deg on
        // high-resolution sparse grids (e.g. A3 checklists/trackers) where glyphs shrink
        // to sub-pixel noise. Verify 0 vs 180 with actual OCR recognition confidence.
        if (!ocr)
          ocr = std::make_unique<OcrPipeline>(dirs.det, dirs.rec, reuseModels, engineOpts.det,
                                              engineOpts.rec, hwProfile.recWorkers,
                                              hwProfile.detHighResLimit, applied.refineLowConf);
        auto detFn = [&](const cv::Mat& img, std::vector<double>* sc) {
          return ocr->detectOnly(img, sc, cancel, /*keepDetLoaded=*/true);
        };
        auto recFn = [&](const std::vector<cv::Mat>& crops) {
          return ocr->recognizeCrops(crops, cancel);
        };
        const cv::Mat probe = orientation::downscaleToLongSide(pageBgr, 1600);
        orientation::Config verifyCfg{};
        const double c0 = orientation::recConfidence(probe, 0, detFn, recFn, verifyCfg, cancel);
        const double c180 = orientation::recConfidence(probe, 180, detFn, recFn, verifyCfg, cancel);
        if (!reuseModels) ocr->releaseDet();
        if (c0 >= 0.0 && c180 < c0 + 0.05) {
          TR_LOG_INFO("orient",
                      "doc_ori pred=180 score=%.3f rejected by ocr_verify (c0=%.3f c180=%.3f)",
                      oriPred.second, c0, c180);
          cwFix = 0;
        }
      }
      if (cwFix != 0 && oriPred.second >= 0.70) {
        orientDegrees = cwFix;
        TR_LOG_INFO("orient", "doc_ori pred=%d score=%.3f rotateCW=%d", predAngle, oriPred.second,
                    cwFix);
        orientedIn = orientation::rotateMat(bgrIn, cwFix);
        std::wstring msg = L"正在校正页面方向(" + std::to_wstring(cwFix) + L"°)…";
        pageReport(6, msg.c_str());
        applied = applyConfiguredPreprocessing(orientedIn, dirs.enhance, isPdfPage, pageProgress,
                                               autoSensePreprocess);
        pageBgr = suppressTableInterference(applied.image, nullptr, applied.info.watermarkRemoved);
      }
    } else {
      if (!ocr)
        ocr = std::make_unique<OcrPipeline>(dirs.det, dirs.rec, reuseModels, engineOpts.det,
                                            engineOpts.rec, hwProfile.recWorkers,
                                            hwProfile.detHighResLimit, applied.refineLowConf);
      auto detFn = [&](const cv::Mat& img, std::vector<double>* sc) {
        return ocr->detectOnly(img, sc, cancel, /*keepDetLoaded=*/true);
      };
      auto recFn = [&](const std::vector<cv::Mat>& crops) {
        return ocr->recognizeCrops(crops, cancel);
      };
      orientation::Config orientCfg{};
      orientCfg.probeMaxSide = OcrPipeline::isExtremeTall(pageBgr.rows, pageBgr.cols) ? 1600 : 0;
      pageReport(3, L"正在检测页面方向…");
      orientation::OrientationDecision dec =
          orientation::decideOrientation(pageBgr, detFn, recFn, orientCfg, cancel);
      if (dec.degrees != 0) {
        orientDegrees = dec.degrees;
        TR_LOG_INFO("orient", "rotated degrees=%d reason=%s", dec.degrees, dec.reason);
        orientedIn = orientation::rotateMat(bgrIn, dec.degrees);
        std::wstring msg = L"正在校正页面方向(" + std::to_wstring(dec.degrees) + L"°)…";
        pageReport(6, msg.c_str());
        applied = applyConfiguredPreprocessing(orientedIn, dirs.enhance, isPdfPage, pageProgress,
                                               autoSensePreprocess);
        pageBgr = suppressTableInterference(applied.image, nullptr, applied.info.watermarkRemoved);
      } else if (!dec.fullPolys.empty()) {
        pageOrientPolys = std::move(dec.fullPolys);
        pageHasOrientPolys = true;
        if (!reuseModels || (std::max(pageBgr.rows, pageBgr.cols) > 1600 && !hwProfile.highMemory)) {
          ocr->releaseDet();
        }
      } else if (!reuseModels) {
        ocr->releaseDet();
      }
      if (const char* dbg = std::getenv("SNAP2EXCEL_ORIENT_DEBUG")) {
        if (*dbg)
          std::fprintf(stderr,
                       "[orient] deg=%d reason=%s n=%d hFrac=%.2f vFrac=%.2f db=%.2f "
                       "orig=%.2f cand=%.2f\n",
                       dec.degrees, dec.reason, dec.stats.n, dec.stats.hFrac, dec.stats.vFrac,
                       dec.stats.meanDb, dec.origScore, dec.candScore);
      }
    }
  }
  const bool pageGeomPreserved =
      (orientDegrees == 0 && !applied.info.cropped && !applied.info.deskewed &&
       !applied.info.perspectiveDewarped && !applied.info.windowChromeStripped &&
       !applied.info.tableRoiCropped && pageBgr.rows == bgrIn.rows && pageBgr.cols == bgrIn.cols);

  // Stage 1: Model-driven layout detection (PP-DocLayoutV4 / PP-DocLayout_plus-L).
  // Splits multi-table pages in neural reading order and trims heavy surrounding
  // margins/photos/prose. Tightly cropped single tables pass through untouched.
  // Skip on extreme-aspect scrolling captures (e.g. 1657x11857, 1768x10078, 844x10130):
  // PP-DocLayoutV4 resizes to 800x800 where 10k-px tables collapse to ~4px/row and
  // produce tiny partial-slice boxes that would crop away 80%+ of the table; stacked
  // multi-table scrolling captures are handled at 1:1 resolution by self_wired.
  std::vector<cv::Mat> layoutCrops;
  std::vector<cv::Rect> layoutCropRects;
  const int layoutMaxSide = std::max(pageBgr.rows, pageBgr.cols);
  const int layoutMinSide = std::max(1, std::min(pageBgr.rows, pageBgr.cols));
  const bool extremeAspectForLayout =
      OcrPipeline::isExtremeTall(pageBgr.rows, pageBgr.cols) ||
      (layoutMaxSide >= 3000 && layoutMaxSide >= layoutMinSide * 3);
  const std::string effLayoutDir = !dirs.layoutDet.empty()
                                       ? dirs.layoutDet
                                       : resolveEffectiveDir("", "PP-DocLayoutV4", true);
  if (!dirs.useCloudOcr && !isPdfPage && !extremeAspectForLayout &&
      ensureOptionalModel(effLayoutDir, "layout", cancel)) {
    pageReport(7, L"正在分析页面版面…");
    if (!layoutDet) {
      StageTimer lt("load_layout");
      layoutDet = std::make_unique<LayoutDetModel>(effLayoutDir, engineOpts.cell);
    }
    std::vector<LayoutRegion> allRegions;
    std::vector<LayoutRegion> rawTables;
    {
      StageTimer rt("run_layout");
      allRegions = layoutDet->detect(pageBgr, 0.50);
      rawTables = LayoutDetModel::filterTables(allRegions);
    }
    if (!reuseModels) layoutDet.reset();
    checkCancel(cancel);

    const double pageArea = (double)pageBgr.cols * (double)pageBgr.rows;
    std::vector<LayoutRegion> validTables;
    for (const auto& t : rawTables) {
      const double bw = t.box.x2 - t.box.x1;
      const double bh = t.box.y2 - t.box.y1;
      const double frac = pageArea > 0.0 ? (bw * bh) / pageArea : 0.0;
      if (bw >= 40.0 && bh >= 40.0 && frac >= 0.03) validTables.push_back(t);
    }
    auto cropWithPad = [&](const Box& b, int pad, cv::Rect* rectOut) -> cv::Mat {
      const int x1 = std::max(0, (int)std::floor(b.x1) - pad);
      const int y1 = std::max(0, (int)std::floor(b.y1) - pad);
      const int x2 = std::min(pageBgr.cols, (int)std::ceil(b.x2) + pad);
      const int y2 = std::min(pageBgr.rows, (int)std::ceil(b.y2) + pad);
      if (x2 - x1 < 16 || y2 - y1 < 16) return {};
      const cv::Rect rc(x1, y1, x2 - x1, y2 - y1);
      if (rectOut) *rectOut = rc;
      return pageBgr(rc).clone();
    };
    if (validTables.size() >= 2) {
      // Guard against partial-fragment false splits on a single full-frame table:
      // if detected table boxes cover < 55% of the page while non-table regions explain
      // < 5% of the remaining area, keep the full image intact rather than discarding rows.
      double totalTableFrac = 0.0;
      for (const auto& t : validTables) {
        totalTableFrac +=
            pageArea > 0.0 ? ((t.box.x2 - t.box.x1) * (t.box.y2 - t.box.y1)) / pageArea : 0.0;
      }
      double nonTableFrac = 0.0;
      for (const auto& r : allRegions) {
        if (r.label == "table" || r.label == "figure_title" || r.label == "table_title") continue;
        const double ra = std::max(0.0, r.box.x2 - r.box.x1) * std::max(0.0, r.box.y2 - r.box.y1);
        if (ra <= 0.0 || pageArea <= 0.0) continue;
        bool insideTable = false;
        for (const auto& t : validTables) {
          const double ix = std::max(0.0, std::min(t.box.x2, r.box.x2) - std::max(t.box.x1, r.box.x1));
          const double iy = std::max(0.0, std::min(t.box.y2, r.box.y2) - std::max(t.box.y1, r.box.y1));
          if ((ix * iy) / ra >= 0.25) {
            insideTable = true;
            break;
          }
        }
        if (!insideTable) nonTableFrac += ra / pageArea;
      }
      const bool suspiciousPartialSplit = (totalTableFrac < 0.55 && nonTableFrac < 0.05);
      if (suspiciousPartialSplit) {
        TR_LOG_INFO("layout",
                    "rejected suspicious partial %zu-table split (tableArea=%.3f nonTable=%.3f) -> keep full image",
                    validTables.size(), totalTableFrac, nonTableFrac);
      } else {
        TR_LOG_INFO("layout", "detected %zu tables (tableArea=%.3f) -> multi-table split",
                    validTables.size(), totalTableFrac);
        for (const auto& t : validTables) {
          cv::Rect rc;
          cv::Mat c = cropWithPad(t.box, 8, &rc);
          if (!c.empty()) {
            layoutCrops.push_back(std::move(c));
            layoutCropRects.push_back(rc);
          }
        }
      }
    } else if (validTables.size() == 1) {
      const Box& b = validTables[0].box;
      const double frac = pageArea > 0.0 ? ((b.x2 - b.x1) * (b.y2 - b.y1)) / pageArea : 1.0;
      double distractorFrac = 0.0;
      int outsideTextCount = 0;
      for (const auto& r : allRegions) {
        if (r.label == "table" || r.label == "figure_title" || r.label == "table_title") continue;
        const double ra = std::max(0.0, r.box.x2 - r.box.x1) * std::max(0.0, r.box.y2 - r.box.y1);
        if (ra <= 0.0 || pageArea <= 0.0) continue;
        const double ix = std::max(0.0, std::min(b.x2, r.box.x2) - std::max(b.x1, r.box.x1));
        const double iy = std::max(0.0, std::min(b.y2, r.box.y2) - std::max(b.y1, r.box.y1));
        if ((ix * iy) / ra < 0.25) {
          distractorFrac += ra / pageArea;
          if (r.label == "text" || r.label == "paragraph_title" || r.label == "doc_title") {
            ++outsideTextCount;
          }
        }
      }
      const bool hasPageDistractor =
          (distractorFrac >= 0.02) || (outsideTextCount >= 2 && distractorFrac >= 0.01);
      bool outsideHasMissedWiredTable = false;
      if (!hasPageDistractor && frac < 0.55) {
        // Guard against PP-DocLayoutV4 detecting only one sub-table (e.g. the bottom
        // continuation page of a 2-page statement) while missing a larger wired table
        // above or below it: probe for >= 4 distinct thin horizontal gridlines strictly
        // on one side (above `b` or below `b`). Requiring bright cell flanks at y-4 and
        // y+4 rejects solid dark PDF/browser window bars and desk shadows, while requiring
        // >= 4 rules on one side rejects 1-2 card-frame borders above/below an embedded table.
        cv::Mat pGray;
        cv::cvtColor(pageBgr, pGray, cv::COLOR_BGR2GRAY);
        const int by0 = std::clamp((int)std::floor(b.y1) - 8, 0, pageBgr.rows);
        const int by1 = std::clamp((int)std::ceil(b.y2) + 8, 0, pageBgr.rows);
        const int minRowPx = std::max(80, (int)(pageBgr.cols * 0.45));
        int aboveCount = 0, belowCount = 0;
        int lastAboveY = -100, lastBelowY = -100;
        for (int y = 4; y + 4 < pageBgr.rows; ++y) {
          if (y >= by0 && y <= by1) continue;
          const bool isAbove = (y < by0);
          if (isAbove && y - lastAboveY < 12) continue;
          if (!isAbove && y - lastBelowY < 12) continue;
          const uchar* gp = pGray.ptr<uchar>(y);
          const uchar* gpUp = pGray.ptr<uchar>(y - 4);
          const uchar* gpDn = pGray.ptr<uchar>(y + 4);
          int linePx = 0;
          for (int x = 0; x < pageBgr.cols; ++x) {
            const int v = (int)gp[x];
            const int up = (int)gpUp[x];
            const int dn = (int)gpDn[x];
            if (v < 232 && up >= 215 && dn >= 215 && up >= v + 12 && dn >= v + 12) {
              ++linePx;
            }
          }
          if (linePx >= minRowPx) {
            if (isAbove) {
              ++aboveCount;
              lastAboveY = y;
            } else {
              ++belowCount;
              lastBelowY = y;
            }
            if (aboveCount >= 4 || belowCount >= 4) {
              outsideHasMissedWiredTable = true;
              break;
            }
          }
        }
      }
      const bool highConfCompactTable =
          (validTables[0].score >= 0.90 && frac < 0.55 && !outsideHasMissedWiredTable);
      if ((frac < 0.65 && hasPageDistractor) || highConfCompactTable) {
        Box cropBox = b;
        // Include an immediately-adjacent table_title (or centered light-background
        // doc_title) sitting right above `b` without widening horizontal crop bounds,
        // so cropping preserves real table titles while rejecting left-aligned dark
        // window titlebars and preventing phantom side columns.
        const double bw = std::max(1.0, b.x2 - b.x1);
        const double bh = std::max(1.0, b.y2 - b.y1);
        const double maxTableTitleGap = std::max(90.0, bh * 0.22);
        const double maxDocTitleGap = std::max(60.0, bh * 0.16);
        for (const auto& r : allRegions) {
          const bool isTableTitle = (r.label == "table_title");
          const bool isDocTitle = (r.label == "doc_title");
          if (!isTableTitle && !isDocTitle) continue;
          const double rw = r.box.x2 - r.box.x1;
          if (rw <= 0.0) continue;
          const double gapY = b.y1 - r.box.y2;
          const double maxGap = isTableTitle ? maxTableTitleGap : maxDocTitleGap;
          if (gapY < -12.0 || gapY > maxGap) continue;
          const double ovX = std::max(0.0, std::min(b.x2, r.box.x2) - std::max(b.x1, r.box.x1));
          if (ovX < rw * 0.40) continue;
          if (isDocTitle) {
            if (r.box.x1 < b.x1 - bw * 0.06 || r.box.x2 > b.x2 + bw * 0.06) continue;
            const int rx0 = std::clamp((int)std::floor(r.box.x1), 0, pageBgr.cols - 1);
            const int ry0 = std::clamp((int)std::floor(r.box.y1), 0, pageBgr.rows - 1);
            const int rx1 = std::clamp((int)std::ceil(r.box.x2), rx0 + 1, pageBgr.cols);
            const int ry1 = std::clamp((int)std::ceil(r.box.y2), ry0 + 1, pageBgr.rows);
            const cv::Scalar mBgr = cv::mean(pageBgr(cv::Rect(rx0, ry0, rx1 - rx0, ry1 - ry0)));
            const double meanLum = 0.114 * mBgr[0] + 0.587 * mBgr[1] + 0.299 * mBgr[2];
            if (meanLum < 120.0) continue;  // reject dark PDF/browser window titlebars
          }
          bool blockedByBodyText = false;
          for (const auto& mid : allRegions) {
            if (mid.label != "text") continue;
            const double midH = mid.box.y2 - mid.box.y1;
            if (mid.box.y1 >= r.box.y2 - 4.0 && mid.box.y2 <= b.y1 + 4.0 && midH > 45.0) {
              blockedByBodyText = true;
              break;
            }
          }
          if (!blockedByBodyText) {
            cropBox.y1 = std::min(cropBox.y1, r.box.y1);
          }
        }
        TR_LOG_INFO("layout",
                    "detected 1 table area=%.3f score=%.3f (distractor=%d compact=%d titleExt=%d) -> cropping",
                    frac, validTables[0].score, (int)hasPageDistractor, (int)highConfCompactTable,
                    cropBox.y1 < b.y1 - 1.0 ? 1 : 0);
        cv::Rect rc;
        cv::Mat c = cropWithPad(cropBox, 8, &rc);
        if (!c.empty()) {
          layoutCrops.push_back(std::move(c));
          layoutCropRects.push_back(rc);
        }
      } else if (outsideHasMissedWiredTable) {
        TR_LOG_INFO("layout",
                    "rejected compact single-table crop (area=%.3f) due to missed wired rules outside -> keep full image",
                    frac);
      }
    }
  }

  auto runSingleTable = [&](const cv::Mat& bgr, bool geomPreserved,
                            std::vector<std::vector<cv::Point>> precomputedOrientPolys,
                            bool hasPrecomputedOrientPolys,
                            const ProgressFn& progress) -> TableResult {
    auto report = [&](int pct, const wchar_t* stage) {
      if (progress) progress(pct, stage);
    };
  const bool effRefine = applied.refineLowConf;
  const bool effColorRules = applied.colorRules;
  const GridSensitivity effGridSens =
      (dirs.gridSensitivity == GridSensitivity::Auto) ? applied.gridSensitivity : dirs.gridSensitivity;

  TableResult result;

  // Stage 1b: Deep neural wired table grid-line segmentation (WiredLineUNet).
  // Produces watermark-, shadow-, and color-immune semantic H/V grid-line masks that
  // wired_grid.h, hasStrongWiredGrid(), and table_scorer.h consume directly (with CV
  // morphology kept only as fallback when WiredLineUNet is unavailable).
  // Skip on extreme-tall or ultra-high-res images (>4000px or >2800px with aspect >=2:1):
  // WiredLineUNet resizes globally to 1024x1024 (up to 11.6x vertical squash on 11857px
  // scrolling screenshots), which blurs/shifts 1px partial horizontal sub-row rules and
  // destroys merges; full-resolution 1:1 CV rules are pixel-exact on these captures.
  cv::Mat neuralHMask, neuralVMask;
  const int wlMaxSide = std::max(bgr.rows, bgr.cols);
  const int wlMinSide = std::max(1, std::min(bgr.rows, bgr.cols));
  const bool skipGlobalWiredUnet =
      OcrPipeline::isExtremeTall(bgr.rows, bgr.cols) ||
      wlMaxSide > 4000 ||
      (wlMaxSide > 2800 && wlMaxSide >= wlMinSide * 2);
  const std::string effWiredLineDir = resolveEffectiveDir(dirs.wiredLineSeg, "WiredLineUNet", false);
  if (dirs.preferDeepLearning && !dirs.useCloudOcr && !dirs.useTencentOcr &&
      dirs.enhance.mode != PreprocessMode::RawModel && !skipGlobalWiredUnet &&
      ensureOptionalModel(effWiredLineDir, "wired_line_seg", cancel, /*requireYml=*/false)) {
    try {
      if (!wiredLineSeg) {
        StageTimer lt("load_wired_line_seg");
        EngineOptions segOpt = engineOpts.det;
        segOpt.staticInputShape.clear();
        wiredLineSeg = std::make_unique<WiredLineSegModel>(effWiredLineDir, segOpt);
      }
      StageTimer rt("run_wired_line_seg");
      wiredLineSeg->segmentLines(bgr, &neuralHMask, &neuralVMask, 1024);
      if (!reuseModels) wiredLineSeg.reset();
    } catch (const std::exception& e) {
      TR_LOG_WARN("wired_line_seg", "WiredLineUNet failed, falling back to CV: %s", e.what());
      neuralHMask.release();
      neuralVMask.release();
      wiredLineSeg.reset();
    } catch (...) {
      neuralHMask.release();
      neuralVMask.release();
      wiredLineSeg.reset();
    }
  }
  ScopedNeuralGridMasks neuralMaskGuard(bgr, neuralHMask, neuralVMask);

  // Run OCR recognition and the table branch concurrently only when RecModel offloads
  // >=96 crops to OpenVINO Intel GPU while Cls/Struct/Cell run on ORT CPU (true heterogeneous
  // CPU+GPU execution after DetModel has already freed its memory). Pure-CPU runs execute
  // stage-by-stage across all physical cores with strictly non-overlapping model memory.
  const bool parallelBranches =
      hwProfile.allowParallelBranches && !dirs.useCloudOcr && !dirs.useTencentOcr &&
      hasPrecomputedOrientPolys && precomputedOrientPolys.size() >= 96 &&
      (engineOpts.rec.device == PaddleDevice::Auto || engineOpts.rec.device == PaddleDevice::Gpu) &&
      !ortCudaEpAvailable(engineOpts.rec.gpuId) && openVinoGpuAvailable();

  std::vector<OcrBox> ocrBoxes;
  StructResult structRes;
  std::vector<Box> rawCells;
  std::string tableCls;

  // Set when the other concurrent branch has already failed, so this one stops at its
  // next checkpoint instead of running a multi-second stage to completion.
  std::atomic<bool> branchAbort{false};
  auto checkBranch = [&] {
    checkCancel(cancel);
    if (branchAbort.load()) throw Cancelled();
  };

  // OCR branch: det + rec (or the cloud API).
  auto runOcrBranch = [&](const std::function<void(int, const std::wstring&)>& ocrReport) {
    if (dirs.useCloudOcr) {
      ocrReport(8, L"准备云端识别…");
      CloudOcr cloudOcr(dirs.cloudToken, dirs.cloudModel);
      ocrBoxes = cloudOcr.run(bgr, ocrReport, cancel);
    } else {
      ocrReport(8, L"正在检测文本区域…");
      if (!ocr)
        ocr = std::make_unique<OcrPipeline>(dirs.det, dirs.rec, reuseModels, engineOpts.det,
                                            engineOpts.rec, hwProfile.recWorkers,
                                            hwProfile.detHighResLimit, effRefine);
      else
        ocr->setRefine(effRefine);
      std::string effHiRec = dirs.highAccRec;
      if (effHiRec.empty() && dirs.tableAlgorithm == TableAlgorithm::Auto &&
          dirs.enhance.mode != PreprocessMode::RawModel) {
        const std::string autoHiRec = resolveEffectiveDir("", "PP-OCRv6_medium_rec", true);
        if (!autoHiRec.empty() && autoHiRec != dirs.rec) {
          effHiRec = autoHiRec;
        }
      }
      ocr->setHighAccRecDir(effHiRec);
      const std::string effTextlineOriDir =
          resolveEffectiveDir(dirs.textlineOri, "PP-LCNet_x1_0_textline_ori", true);
      if (dirs.preferDeepLearning &&
          ensureOptionalModel(effTextlineOriDir, "textline_ori", cancel, /*requireYml=*/true)) {
        ocr->setTextlineOriDir(effTextlineOriDir);
      } else {
        ocr->setTextlineOriDir("");
      }
      int lastReportedPct = -1;
      auto onRecProgress = [&](int done, int total) {
        const int pct = total > 0 ? (22 + (32 * done) / total) : 54;
        if (done == 0 || done == total || pct != lastReportedPct) {
          lastReportedPct = pct;
          if (total > 0) {
            ocrReport(pct, L"正在识别文本 (" + std::to_wstring(done) + L"/" +
                               std::to_wstring(total) + L")");
          } else {
            ocrReport(pct, L"文本识别完成");
          }
        }
      };
      const bool colorRules = effColorRules;
      const GridSensitivity gridSens = effGridSens;
      OcrPipeline::RunOptions ocrOpt;
      ocrOpt.deferRecRelease = true;
      ocrOpt.enable2dTiling = (dirs.pdf.detTiling != DetTilingMode::Off);
      ocrOpt.force2dTiling = (dirs.pdf.detTiling == DetTilingMode::Always);
      if (isPdfPage) {
        ocrOpt.isPdfPage = true;
        ocrOpt.pdfDetLimit =
            hwProfile.lowMemory ? 1280 : (hwProfile.highMemory ? 1920 : 1600);
        if (dirs.pdf.roiSupersample && pdfRoiSupersampleFn && geomPreserved) {
          ocrOpt.pdfRoiSupersampleFn = pdfRoiSupersampleFn;
        }
      }
      if (hasPrecomputedOrientPolys) {
        ocrOpt.precomputedPolys = &precomputedOrientPolys;
      }
      // Grid-rule splitting repairs text lines that detection merged across a drawn
      // column rule (including tiled bands of extreme-aspect tables where adjacent
      // cell text sits within a few pixels of the vertical rule).
      OcrPipeline::PolyRefiner splitAtRules =
          [colorRules, gridSens](const cv::Mat& img,
                                 const std::vector<std::vector<cv::Point>>& polys) {
            return wired_detail::splitPolygonsAtGridRules(img, polys, colorRules, gridSens);
          };
      ocrBoxes = ocr->run(bgr, onRecProgress, cancel, splitAtRules, ocrOpt);
    }
  };

  // Lazy CV wired-grid check: only computed if tableCls == "wireless_table" or if
  // Layer 3 needs it after tblThread.join(), keeping full-res morphology off the
  // pre-branch critical path and skipping it altogether on wired tables.
  int strongWiredCache = -1;
  auto isStrongWired = [&]() -> bool {
    if (strongWiredCache < 0) strongWiredCache = hasStrongWiredGrid(bgr) ? 1 : 0;
    return strongWiredCache != 0;
  };

  // Table branch: classification, then structure + cell detection for that type.
  auto runTableBranch = [&](const std::function<void(int, const std::wstring&)>& tblReport) {
    tblReport(56, L"正在判断表格类型…");
    if (!cls) {
      StageTimer lt("load_cls");
      cls = std::make_unique<ClsModel>(dirs.tableCls, engineOpts.cls);
    }
    {
      StageTimer rt("run_cls");
      tableCls = cls->classify(bgr);
      if (tableCls == "wireless_table" && isStrongWired()) {
        tableCls = "wired_table";
      } else if (tableCls == "wired_table" && hasHorizontalOnlyRules(bgr)) {
        tableCls = "wireless_table";
      }
    }
    if (!reuseModels) cls.reset();
    checkBranch();

    tblReport(66, L"正在解析表格结构…");
    const std::string& structDir = resolvePrimaryStructureDir(tableCls);
    if (!structure || structureDir_ != structDir) {
      StageTimer lt("load_struct");
      structure.reset();
      structure = std::make_unique<StructModel>(structDir, engineOpts.structure);
      structureDir_ = structDir;
    }
    {
      StageTimer rt("run_struct");
      structRes = structure->run(bgr);
    }
    if (!reuseModels) {
      structure.reset();
      structureDir_.clear();
    }
    checkBranch();

    tblReport(80, L"正在检测单元格…");
    // Only the cell detector for this table type is needed. Provision (download) it now
    // that classification has told us which one it is, then load just that model.
    const std::string& cellDir =
        (tableCls == "wireless_table") ? dirs.wirelessCell : dirs.wiredCell;
    if (provision) {
      std::string error;
      if (!provision(cellDir, error))
        throw std::runtime_error(error.empty() ? "单元格检测模型不可用" : error);
      // Restore the recognition stage after an on-demand model download finishes.
      tblReport(82, L"正在检测单元格…");
    }
    if (!cell || cellDir_ != cellDir) {
      StageTimer lt("load_cell");
      cell = std::make_unique<CellDetModel>(cellDir, engineOpts.cell);
      cellDir_ = cellDir;
    }
    {
      StageTimer rt("run_cell");
      rawCells = cell->detect(bgr, 0.3);
    }
    if (!reuseModels) {
      cell.reset();
      cellDir_.clear();
    }
  };

  if (parallelBranches) {
    // Preload RecModel before spawning tblThread so load_rec (~150 ms) does not stall
    // on Engine's createMutex behind load_cls / load_struct / load_cell.
    if (!ocr)
      ocr = std::make_unique<OcrPipeline>(dirs.det, dirs.rec, reuseModels, engineOpts.det,
                                          engineOpts.rec, hwProfile.recWorkers,
                                          hwProfile.detHighResLimit, effRefine);
    ocr->preloadRec();
    // Each branch reports its own 0..100 completion; the shared bar advances by the
    // weighted sum (OCR 58%, table 32%, read+assemble the rest) and never goes back.
    std::atomic<int> ocrLocal{0}, tblLocal{0};
    std::mutex progressMutex;
    int lastPct = -1;
    auto branchReport = [&](std::atomic<int>& local, int pct, const std::wstring& stage) {
      local.store(std::clamp(pct, 0, 100));
      const int combined = 2 + (ocrLocal.load() * 58 + tblLocal.load() * 32) / 100;
      std::lock_guard<std::mutex> lock(progressMutex);
      if (combined <= lastPct) return;
      lastPct = combined;
      if (progress) progress(combined, stage);
    };
    // Map each branch's own stage percentages onto its 0..100 local scale.
    auto ocrReport = [&](int pct, const std::wstring& stage) {
      const int local = pct <= 8 ? 0 : (pct <= 22 ? 12 : 12 + (pct - 22) * 88 / 32);
      branchReport(ocrLocal, local, stage);
    };
    auto tblReport = [&](int pct, const std::wstring& stage) {
      branchReport(tblLocal, (pct - 56) * 100 / 36, stage);
    };

    std::exception_ptr ocrErr, tblErr;
    std::thread tblThread([&] {
      try {
        runTableBranch(tblReport);
      } catch (...) {
        branchAbort = true;  // stop the OCR branch at its next checkpoint
        tblErr = std::current_exception();
      }
    });
    try {
      runOcrBranch(ocrReport);
    } catch (...) {
      branchAbort = true;
      ocrErr = std::current_exception();
    }
    tblThread.join();
    if (ocrErr) std::rethrow_exception(ocrErr);
    if (tblErr) std::rethrow_exception(tblErr);
    // A cancel set during a stage that cannot poll (e.g. cell detection) still stops
    // the run before the post-processing work.
    checkCancel(cancel);
  } else {
    // Run table branch first (freeing cls, structure, and cell sequentially when !reuseModels),
    // then OCR recognition (keeping rec_ alive across postprocess re-OCR without overlap).
    auto tblSerialReport = [&](int pct, const std::wstring& stage) {
      if (!progress) return;
      const int mapped = 8 + std::clamp(pct - 56, 0, 30) * 32 / 30;
      progress(mapped, stage);
    };
    auto ocrSerialReport = [&](int pct, const std::wstring& stage) {
      if (!progress) return;
      const int mapped = 42 + std::clamp(pct - 8, 0, 46) * 48 / 46;
      progress(mapped, stage);
    };
    runTableBranch(tblSerialReport);
    checkCancel(cancel);
    runOcrBranch(ocrSerialReport);
    checkCancel(cancel);
  }
  // Low-res / micro-font 2x upsample + ink-contrast OCR rescue:
  // On compact low-DPI table captures (e.g. PubTabNet/FinTabNet crops, WeChat thumbnails,
  // 72-96 DPI web/PDF screenshots with 6-11px anti-aliased light-gray glyphs), DBNet and
  // small_rec drop or garble tiny numbers/symbols. When the initial OCR pass reports
  // micro-font heights with depressed confidence (or near-empty output on tiny crops),
  // retry OCR on a 2x bicubic upsample (with gentle gamma ink darkening on bright paper)
  // and keep it only when score-weighted text fidelity strictly improves.
  if (!dirs.useCloudOcr && !dirs.useTencentOcr && ocr) {
    const int minSide = std::min(bgr.rows, bgr.cols);
    const int maxSide = std::max(bgr.rows, bgr.cols);
    int nonEmptyBase = 0, charsBase = 0, lowConfBase = 0;
    double scoreSumBase = 0.0, weightedCharsBase = 0.0;
    std::vector<double> boxHeights;
    boxHeights.reserve(ocrBoxes.size());
    for (const auto& b : ocrBoxes) {
      const double bh = b.rect.y2 - b.rect.y1;
      if (bh > 1.0) boxHeights.push_back(bh);
      if (!b.text.empty()) {
        ++nonEmptyBase;
        charsBase += (int)b.text.size();
        scoreSumBase += b.score;
        weightedCharsBase += (double)b.text.size() * std::clamp(b.score, 0.1, 1.0);
        if (b.score < 0.88) ++lowConfBase;
      }
    }
    double medianBoxH = 0.0;
    if (!boxHeights.empty()) {
      std::sort(boxHeights.begin(), boxHeights.end());
      medianBoxH = boxHeights[boxHeights.size() / 2];
    }
    const double meanScoreBase = nonEmptyBase > 0 ? (scoreSumBase / (double)nonEmptyBase) : 0.0;
    const double lowConfRatio = nonEmptyBase > 0 ? ((double)lowConfBase / (double)nonEmptyBase) : 1.0;

    const bool origTiny = (minSide < 180 && maxSide >= 60 && nonEmptyBase < 6);
    const bool microLowRes =
        (minSide <= 680 && maxSide <= 1050 && maxSide >= 80 && medianBoxH > 0.0 &&
         ((medianBoxH <= 14.5 && (meanScoreBase < 0.93 || lowConfRatio >= 0.12 || nonEmptyBase < 6)) ||
          (medianBoxH <= 16.5 && (meanScoreBase < 0.88 || lowConfRatio >= 0.22))));
    if (origTiny || microLowRes) {
      cv::Mat up;
      if (origTiny && dirs.preferDeepLearning && tryNeuralSuperRes(bgr, 2.0, up) && !up.empty()) {
        // RealESRGAN 2x succeeded for tiny crop.
      } else {
        cv::resize(bgr, up, cv::Size(bgr.cols * 2, bgr.rows * 2), 0.0, 0.0, cv::INTER_CUBIC);
        // On light-background low-DPI tables, thin anti-aliased strokes wash out to light
        // gray (~130-185). Apply gentle gamma ink darkening while preserving white paper.
        cv::Mat grayProbe;
        cv::cvtColor(bgr, grayProbe, cv::COLOR_BGR2GRAY);
        const int bgLuma = wired_detail::estimateGridContrastProfile(grayProbe).bgLuminance;
        const cv::Scalar bgrMean = cv::mean(bgr);
        if (bgLuma >= 200) {
          static const std::array<uchar, 256> kInkLut = []() {
            std::array<uchar, 256> lut{};
            for (int v = 0; v < 256; ++v) {
              const double t = (double)v / 255.0;
              lut[(size_t)v] = (uchar)std::clamp((int)std::lround(std::pow(t, 2.2) * 255.0), 0, 255);
            }
            return lut;
          }();
          const int rowBytes = up.cols * up.channels();
          for (int y = 0; y < up.rows; ++y) {
            uchar* rowPtr = up.ptr<uchar>(y);
            for (int i = 0; i < rowBytes; ++i) rowPtr[i] = kInkLut[rowPtr[i]];
          }
        }
        const cv::Scalar upMean = cv::mean(up);
        TR_LOG_DEBUG("recognizer",
                     "lowres_up_mat %dx%d bgLuma=%d bgrMean=%.1f upMean=%.1f",
                     up.cols, up.rows, bgLuma, bgrMean[0], upMean[0]);
      }
      OcrPipeline::RunOptions upOpt;
      upOpt.deferRecRelease = true;
      const bool colorRulesUp = effColorRules;
      const GridSensitivity gridSensUp = effGridSens;
      OcrPipeline::PolyRefiner splitAtRulesUp =
          [colorRulesUp, gridSensUp](const cv::Mat& img,
                                     const std::vector<std::vector<cv::Point>>& polys) {
            return wired_detail::splitPolygonsAtGridRules(img, polys, colorRulesUp, gridSensUp);
          };
      // Avoid textline_ori flipping symmetric tiny numeric tokens during upright 2x rescue.
      const std::string savedTlo =
          resolveEffectiveDir(dirs.textlineOri, "PP-LCNet_x1_0_textline_ori", true);
      if (microLowRes && !savedTlo.empty()) ocr->setTextlineOriDir("");
      auto upBoxes = ocr->run(up, nullptr, cancel, origTiny ? nullptr : splitAtRulesUp, upOpt);
      if (microLowRes && !savedTlo.empty() && dirs.preferDeepLearning &&
          ensureOptionalModel(savedTlo, "textline_ori", cancel, /*requireYml=*/true)) {
        ocr->setTextlineOriDir(savedTlo);
      }
      int nonEmptyUp = 0, charsUp = 0;
      double scoreSumUp = 0.0, weightedCharsUp = 0.0;
      for (const auto& b : upBoxes) {
        if (!b.text.empty()) {
          ++nonEmptyUp;
          charsUp += (int)b.text.size();
          scoreSumUp += b.score;
          weightedCharsUp += (double)b.text.size() * std::clamp(b.score, 0.1, 1.0);
        }
      }
      const double meanScoreUp = nonEmptyUp > 0 ? (scoreSumUp / (double)nonEmptyUp) : 0.0;
      const bool acceptTiny =
          origTiny && charsUp >= std::max(charsBase + 4, (int)(charsBase * 1.40));
      // Avoid Simpson's paradox when base OCR dropped hard tiny cells (inflating base
      // mean score): prefer score-weighted total characters once meanScoreUp is healthy.
      const bool acceptMicro =
          microLowRes && nonEmptyUp >= std::max(4, (int)(nonEmptyBase * 0.85)) &&
          meanScoreUp >= 0.78 &&
          ((weightedCharsUp >= weightedCharsBase * 1.10) ||
           (weightedCharsUp >= weightedCharsBase * 1.04 && meanScoreUp >= meanScoreBase - 0.02) ||
           (meanScoreUp >= meanScoreBase + 0.035 && charsUp >= (int)(charsBase * 0.92)));
      TR_LOG_DEBUG("recognizer",
                   "lowres_upsample_probe accept=%d %dx%d medH=%.1f boxes %d->%d chars %d->%d "
                   "wchars %.1f->%.1f score %.3f->%.3f",
                   (acceptTiny || acceptMicro) ? 1 : 0, bgr.cols, bgr.rows, medianBoxH,
                   nonEmptyBase, nonEmptyUp, charsBase, charsUp, weightedCharsBase,
                   weightedCharsUp, meanScoreBase, meanScoreUp);
      if (acceptTiny || acceptMicro) {
        for (auto& b : upBoxes) {
          b.rect.x1 *= 0.5;
          b.rect.y1 *= 0.5;
          b.rect.x2 *= 0.5;
          b.rect.y2 *= 0.5;
          for (auto& pt : b.poly) {
            pt.x = (int)std::lround(pt.x * 0.5);
            pt.y = (int)std::lround(pt.y * 0.5);
          }
        }
        TR_LOG_INFO("recognizer",
                    "lowres_upsample_ocr: %dx%d medH=%.1f boxes %d->%d chars %d->%d score %.3f->%.3f",
                    bgr.cols, bgr.rows, medianBoxH, nonEmptyBase, nonEmptyUp, charsBase, charsUp,
                    meanScoreBase, meanScoreUp);
        ocrBoxes = std::move(upBoxes);
      }
    }
  }
  recoverVisualCheckboxes(bgr, ocrBoxes);
  result.tableCls = std::move(tableCls);

  report(92, L"正在生成表格…");
  int matchedOcr = 0;
  {
    StageTimer pp("postprocess");
    result = assembleTableResult(bgr, structRes, rawCells, ocrBoxes, result.tableCls, cancel,
                                 &matchedOcr);
  }

  // Model-first escalation: SLANet_plus (~9.5 MB, tight cell bboxes) runs first.
  // - Wired tables: escalate to SLANeXt_wired on any structural defect (guarded against
  //   column explosion on semi-wired tables).
  // - Wireless tables: escalate to SLANeXt_wireless ONLY on catastrophic structural
  //   collapse (E >= 24.0) and accept only when it cuts defect score by at least half.
  const bool isWiredEsc =
      result.tableCls == "wired_table" && !dirs.wiredStructure.empty() &&
      dirs.wiredStructure != dirs.structure &&
      !OcrPipeline::isExtremeTall(bgr.rows, bgr.cols);
  const bool isWirelessEsc =
      result.tableCls == "wireless_table" && !dirs.wirelessStructure.empty() &&
      dirs.wirelessStructure != dirs.structure;
  if ((isWiredEsc || isWirelessEsc) && !result.grid.empty() &&
      !result.grid[0].empty() && !ocrBoxes.empty()) {
    auto countBlankCols = [](const std::vector<std::vector<std::string>>& g) -> int {
      if (g.empty() || g[0].empty()) return 0;
      const int R = (int)g.size(), C = (int)g[0].size();
      int bc = 0;
      for (int c = 0; c < C; ++c) {
        bool any = false;
        for (int r = 0; r < R; ++r) {
          if (!g[r][c].empty()) { any = true; break; }
        }
        if (!any) ++bc;
      }
      return bc;
    };
    const int baseRows = (int)result.grid.size();
    const int baseOcrRows = estimateOcrRows(ocrBoxes);
    const int baseBlankCols = countBlankCols(result.grid);
    const table_scorer::TableEvidenceReport evPlus =
        table_scorer::evaluateTableEvidence(result, ocrBoxes, cv::Mat(), cv::Mat(),
                                            bgr.cols, bgr.rows);
    const int totalOcr = (int)ocrBoxes.size();
    const bool needsEscalation = isWiredEsc
        ? (evPlus.hasPhysicalDefect() || baseBlankCols > 0 ||
           matchedOcr < totalOcr ||
           (baseOcrRows >= 4 && baseRows < (int)(baseOcrRows * 0.90)))
        : (dirs.preferDeepLearning
               ? (evPlus.hasPhysicalDefect() || baseBlankCols > 0 ||
                  matchedOcr < totalOcr || evPlus.energy() >= 10.0)
               : (evPlus.energy() >= 24.0));
    if (needsEscalation) {
      const std::string& escDir = isWiredEsc ? dirs.wiredStructure : dirs.wirelessStructure;
      if (ensureOptionalModel(escDir, "slanext", cancel)) {
      checkCancel(cancel);
      report(93, L"正在用高精度结构模型复核…");
      StructResult nextStruct;
      {
        if (!structure || structureDir_ != escDir) {
          StageTimer lt("load_slanext");
          structure.reset();
          structure = std::make_unique<StructModel>(escDir, engineOpts.structure);
          structureDir_ = escDir;
        }
        StageTimer rt("run_slanext");
        nextStruct = structure->run(bgr);
      }
      if (!reuseModels) {
        structure.reset();
        structureDir_.clear();
      }
      checkCancel(cancel);
      int nextMatchedOcr = 0;
      TableResult nextRes = assembleTableResult(bgr, nextStruct, rawCells, ocrBoxes,
                                                result.tableCls, cancel, &nextMatchedOcr);
      if (!nextRes.grid.empty() && !nextRes.grid[0].empty()) {
        const int nextBlankCols = countBlankCols(nextRes.grid);
        const table_scorer::TableEvidenceReport evNext =
            table_scorer::evaluateTableEvidence(nextRes, ocrBoxes, cv::Mat(), cv::Mat(),
                                                bgr.cols, bgr.rows);
        const double scorePlus =
            evPlus.energy() + baseBlankCols * 6.0 + std::max(0, totalOcr - matchedOcr) * 4.0;
        const double scoreNext =
            evNext.energy() + nextBlankCols * 6.0 + std::max(0, totalOcr - nextMatchedOcr) * 4.0;
        const bool colExplosion =
            evPlus.cols >= 4 && evNext.cols > evPlus.cols + std::max(2, evPlus.cols / 4) &&
            evNext.rows <= evPlus.rows + 2;
        bool pickNext = false;
        if (isWiredEsc) {
          const bool keepsText = evNext.totalChars >= (int)(evPlus.totalChars * 0.95);
          const bool betterScore = scoreNext < scorePlus - 0.5;
          const bool betterRows =
              std::abs(scoreNext - scorePlus) <= 0.5 &&
              (int)nextRes.grid.size() > baseRows && baseRows < baseOcrRows &&
              (int)nextRes.grid.size() <= baseOcrRows + 1;
          pickNext = keepsText && !colExplosion && (betterScore || betterRows);
        } else {
          const bool keepsText = evNext.totalChars >= (int)(evPlus.totalChars * 0.90);
          pickNext = keepsText && !colExplosion && scoreNext <= scorePlus * 0.70;
        }
        TR_LOG_INFO("slanext_escalate",
                    "cls=%s plus(R=%d,C=%d,E=%.1f,bC=%d,m=%d/%d,S=%.1f) vs "
                    "next(R=%d,C=%d,E=%.1f,bC=%d,m=%d/%d,S=%.1f) colExp=%d -> pick=%s",
                    result.tableCls.c_str(), evPlus.rows, evPlus.cols, evPlus.energy(),
                    baseBlankCols, matchedOcr, totalOcr, scorePlus, evNext.rows, evNext.cols,
                    evNext.energy(), nextBlankCols, nextMatchedOcr, totalOcr, scoreNext,
                    colExplosion ? 1 : 0, pickNext ? "slanext" : "slanet_plus");
        if (pickNext) {
          result = std::move(nextRes);
          matchedOcr = nextMatchedOcr;
        }
      }
      }
    }
  }

  // Dense sheets exceed SLANet's 488-px input budget: at ~8 px per row it merges
  // adjacent rows. Two fallbacks replace the result only when they provably recover
  // rows while keeping the recognised text, so ordinary tables are untouched.
  //
  // Layer 1 rebuilds the grid from the wired table's own rules at full resolution.
  // It costs a few milliseconds of CV and no model inference, restores merges at any
  // row/column (not just the header), and reuses the OCR boxes already produced.
  // Layer 2 is the fallback for weak or dashed borders that CV cannot follow: each
  // column strip runs through the still-resident structure/cell models with the same
  // OCR boxes shifted into strip coordinates (no OCR, no classification), and the
  // strips are stitched back together.
  const int outerRows = (int)result.grid.size();
  const int outerCols = result.grid.empty() ? 0 : (int)result.grid[0].size();
  const int ocrRows = estimateOcrRows(ocrBoxes);
  bool selfWiredAccepted = false;
  // The rebuild is attempted even when the classifier says wireless: a scan whose
  // rules are visible is judged by the rules themselves. It is a few ms of CV and
  // reuses the OCR boxes, so the strict checks inside (strictly rectangular merges,
  // rows or columns recovered, >=95% of the text kept) are what decide.
  if (!result.grid.empty() && !result.grid[0].empty() && ocrRows >= 2) {
    const int outerChars = wired_detail::textCharCount(result.grid);
    const TableResult baseNeuralRes = result;
    bool improved = false;
    bool wirelessRefined = false;
    bool currentIsNeural = true;
    TableResult rebuilt;
    // Wireless tables: recover columns crammed together by the structure model, using the
    // OCR boxes' own horizontal clustering (no gridlines exist to count them).
    if (result.tableCls == "wireless_table" && ocrRows >= 5) {
      TableResult wr;
      if (refineWirelessColumnsByOcr(bgr, ocrBoxes, result, &wr)) {
        result = std::move(wr);
        improved = true;
        wirelessRefined = true;
        currentIsNeural = false;
      }
    }
    int outerDenseRows = 0;
    const bool allowRowReduction = isOverSegmented(result.grid, &outerDenseRows);
    const bool allowCvGridEval = (dirs.enhance.mode != PreprocessMode::RawModel);

    // Lazy physical-evidence tournament evaluator: allows self_wired, full-res CV grid
    // reconstruction, and multi-strip recoveries to compete on unified violation energy
    // instead of greedy first-hit short-circuiting.
    bool evalPrepared = false;
    cv::Mat evalBgr;
    cv::Mat evalHMask, evalVMask;
    std::vector<OcrBox> evalOcrStorage;
    const std::vector<OcrBox>* evalOcrPtr = &ocrBoxes;
    auto detectResultPeriodicity = [&](const TableResult& tr) -> bool {
      const int R = static_cast<int>(tr.grid.size());
      const int C = R > 0 ? static_cast<int>(tr.grid[0].size()) : 0;
      if (R < 4 || C < 4) return false;
      std::vector<int> xs, ys;
      xs.reserve(static_cast<size_t>(C + 1));
      ys.reserve(static_cast<size_t>(R + 1));
      xs.push_back(0);
      if (static_cast<int>(tr.colPx.size()) == C) {
        double acc = 0.0;
        for (double wv : tr.colPx) {
          acc += std::max(1.0, wv);
          xs.push_back(static_cast<int>(std::lround(acc)));
        }
      } else {
        for (int c = 1; c <= C; ++c) xs.push_back((c * bgr.cols) / C);
      }
      ys.push_back(0);
      if (static_cast<int>(tr.rowPx.size()) == R) {
        double acc = 0.0;
        for (double hv : tr.rowPx) {
          acc += std::max(1.0, hv);
          ys.push_back(static_cast<int>(std::lround(acc)));
        }
      } else {
        for (int r = 1; r <= R; ++r) ys.push_back((r * bgr.rows) / R);
      }
      return table_candidates::analyzeGridPeriodicity(xs, ys).isPeriodicGrid();
    };
    auto evalCandidate = [&](const TableResult& cand,
                             bool allowSplitMultiCol) -> table_candidates::CandidateScoreSummary {
      if (!evalPrepared) {
        const double ws = wired_detail::computeGridWorkScale(bgr.rows, bgr.cols);
        evalBgr = bgr;
        if (ws < 1.0) {
          cv::resize(bgr, evalBgr,
                     cv::Size(std::max(1, static_cast<int>(std::lround(bgr.cols * ws))),
                              std::max(1, static_cast<int>(std::lround(bgr.rows * ws)))),
                     0, 0, cv::INTER_AREA);
          evalOcrStorage.reserve(ocrBoxes.size());
          for (const auto& b : ocrBoxes) {
            OcrBox sb = b;
            sb.rect.x1 *= ws;
            sb.rect.y1 *= ws;
            sb.rect.x2 *= ws;
            sb.rect.y2 *= ws;
            evalOcrStorage.push_back(std::move(sb));
          }
          evalOcrPtr = &evalOcrStorage;
        }
        if (allowCvGridEval && (baseNeuralRes.tableCls == "wired_table" ||
                                cand.tableCls == "wired_table")) {
          wired_detail::extractGridLineMasksAdaptive(evalBgr, &evalHMask, &evalVMask,
                                                     effColorRules,
                                                     wired_detail::MaskTier::Standard, nullptr,
                                                     /*suppressDarkHalo=*/true);
          cv::Mat evalGray;
          cv::cvtColor(evalBgr, evalGray, cv::COLOR_BGR2GRAY);
          wired_detail::sanitizeHorizontalMaskAgainstOcrText(evalBgr, evalGray, &evalHMask,
                                                             evalVMask, *evalOcrPtr);
        }
        evalPrepared = true;
      }
      const auto ev = table_scorer::evaluateTableEvidence(
          cand, *evalOcrPtr, evalHMask, evalVMask, evalBgr.cols, evalBgr.rows, allowSplitMultiCol);
      return table_scorer::toCandidateSummary(ev, detectResultPeriodicity(cand));
    };
    table_candidates::CandidateScoreSummary baseSummary;
    table_candidates::CandidateScoreSummary bestSummary;
    bool summariesInitialized = false;
    auto ensureSummaries = [&]() {
      if (!summariesInitialized) {
        baseSummary = evalCandidate(baseNeuralRes, false);
        bestSummary = currentIsNeural ? baseSummary : evalCandidate(result, true);
        summariesInitialized = true;
      }
    };
    auto considerCandidate = [&](TableResult&& cand, const char* tag,
                                 bool allowSplitMultiCol = true) -> bool {
      if (cand.grid.empty() || cand.grid[0].empty()) return false;
      ensureSummaries();
      const auto candSummary = evalCandidate(cand, allowSplitMultiCol);
      const bool pick = table_candidates::shouldSelectOverCurrentBest(
          baseSummary, bestSummary, currentIsNeural, candSummary, ocrRows, allowRowReduction,
          outerDenseRows);
      TR_LOG_INFO("tournament",
                  "cand=%s pick=%d best(R=%d,C=%d,ne=%d,ch=%d,m=%d,E=%.1f,per=%d) vs "
                  "cand(R=%d,C=%d,ne=%d,ch=%d,m=%d,E=%.1f,per=%d)",
                  tag, pick ? 1 : 0, bestSummary.rows, bestSummary.cols,
                  bestSummary.nonEmptyCells, bestSummary.totalChars, bestSummary.matchedOcrBoxes,
                  bestSummary.effectiveEnergy(), bestSummary.isPeriodicGrid ? 1 : 0,
                  candSummary.rows, candSummary.cols, candSummary.nonEmptyCells,
                  candSummary.totalChars, candSummary.matchedOcrBoxes,
                  candSummary.effectiveEnergy(), candSummary.isPeriodicGrid ? 1 : 0);
      if (pick) {
        result = std::move(cand);
        bestSummary = candSummary;
        currentIsNeural = false;
        improved = true;
        return true;
      }
      return false;
    };

    auto lazyRecBatch = [&](const std::vector<cv::Mat>& crops) -> std::vector<std::string> {
      if (crops.empty()) return {};
      if (!ocr)
        ocr = std::make_unique<OcrPipeline>(dirs.det, dirs.rec, reuseModels, engineOpts.det,
                                            engineOpts.rec, hwProfile.recWorkers,
                                            hwProfile.detHighResLimit, effRefine);
      else
        ocr->setRefine(effRefine);
      const auto recRes = ocr->recognizeCrops(crops, cancel, /*deferRelease=*/true);
      std::vector<std::string> texts;
      texts.reserve(recRes.size());
      for (const auto& r : recRes) texts.push_back(r.first);
      return texts;
    };
    // Extreme-aspect scrolling wired screenshots (e.g. 1:12 multi-table or watermarked
    // captures) and large-format wired PDFs (e.g. A3): SLANet (488px) and RT-DETR (640px)
    // lose fine partial-rule sub-rows or shift columns on dense high-res grids, whereas
    // self_wired preserves exact stacked sub-tables, partial-rule merges, and cell geometry.
    const bool largeFormatWiredPdf =
        isPdfPage && dirs.enhance.mode != PreprocessMode::RawModel &&
        result.tableCls == "wired_table" && std::max(bgr.rows, bgr.cols) >= 3400;
    if (!wirelessRefined && allowCvGridEval &&
        (OcrPipeline::isExtremeTall(bgr.rows, bgr.cols) || largeFormatWiredPdf)) {
      const std::vector<mineru::OcrItem> ocrItems =
          mineru::buildOcrItems(ocrBoxes, bgr.rows, bgr.cols);
      mineru::BlankCellRecFn blankRecFn;
      if (!dirs.useCloudOcr && !dirs.rec.empty()) {
        blankRecFn = [&](const std::vector<cv::Mat>& crops) {
          if (!ocr)
            ocr = std::make_unique<OcrPipeline>(dirs.det, dirs.rec, reuseModels,
                                                engineOpts.det, engineOpts.rec,
                                                hwProfile.recWorkers,
                                                hwProfile.detHighResLimit,
                                                effRefine);
          else
            ocr->setRefine(effRefine);
          return ocr->recognizeCrops(crops, cancel, /*deferRelease=*/true);
        };
      }
      const mineru::WiredTableOutput wiredOut =
          self_wired::runWiredTableRecovery(bgr, ocrItems, effColorRules,
                                            effGridSens, blankRecFn);
      checkCancel(cancel);
      if (!wiredOut.predHtml.empty()) {
        std::vector<mineru::Rect4> rects;
        rects.reserve(wiredOut.cellPolygons.size());
        for (const auto& poly : wiredOut.cellPolygons) {
          double x0 = std::min({poly[0][0], poly[1][0], poly[2][0], poly[3][0]});
          double y0 = std::min({poly[0][1], poly[1][1], poly[2][1], poly[3][1]});
          double x1 = std::max({poly[0][0], poly[1][0], poly[2][0], poly[3][0]});
          double y1 = std::max({poly[0][1], poly[1][1], poly[2][1], poly[3][1]});
          rects.push_back({x0, y0, x1, y1});
        }
        TableResult recovered = mineru::buildTableResultFromHtml(
            wiredOut.predHtml, wiredOut.logicPoints, rects, "wired_table");
        const int recoveredRows = static_cast<int>(recovered.grid.size());
        const int recoveredCols =
            recovered.grid.empty() ? 0 : static_cast<int>(recovered.grid[0].size());
        int ocrChars = 0;
        for (const auto& b : ocrBoxes) {
          for (char ch : b.text) {
            if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') ++ocrChars;
          }
        }
        const int baselineChars =
            std::min(wired_detail::textCharCount(result.grid), ocrChars);
        const bool keepsText =
            wired_detail::textCharCount(recovered.grid) >=
            static_cast<int>(baselineChars * 0.90);
        const bool acceptLargeWired =
            largeFormatWiredPdf && recoveredRows >= 2 && recoveredCols >= 2 &&
            recoveredRows >= static_cast<int>(ocrRows * 0.80);
        if (considerCandidate(TableResult(recovered), "self_wired",
                              /*allowSplitMultiCol=*/true)) {
          selfWiredAccepted = true;
        } else if (acceptLargeWired && keepsText) {
          result = std::move(recovered);
          currentIsNeural = false;
          improved = true;
          summariesInitialized = false;
          selfWiredAccepted = true;
        }
      }
    }
    table_scorer::TableEvidenceReport neuralEv, cvEv;
    if (!wirelessRefined && allowCvGridEval && !selfWiredAccepted &&
        reconstructWiredTableFromGridLines(bgr, ocrBoxes, baseNeuralRes, ocrRows, &rebuilt,
                                           effColorRules, {}, effGridSens,
                                           allowRowReduction, outerDenseRows, lazyRecBatch,
                                           &neuralEv, &cvEv)) {
      if (currentIsNeural) {
        const bool extremeTallPartialRowLoss =
            OcrPipeline::isExtremeTall(bgr.rows, bgr.cols) &&
            cvEv.rows < neuralEv.rows &&
            cvEv.nonEmptyCells < neuralEv.nonEmptyCells;
        if (!extremeTallPartialRowLoss) {
          TR_LOG_INFO("scorer",
                      "neural(R=%d,C=%d,cross=%d,order=%d,unmatched=%d,blank=%d,E=%.1f) vs "
                      "cv(R=%d,C=%d,cross=%d,order=%d,unmatched=%d,blank=%d,E=%.1f) -> pick=cv",
                      neuralEv.rows, neuralEv.cols, neuralEv.crossRuleCellMerges,
                      neuralEv.spatialOrderViolations, neuralEv.unmatchedOcrBoxes,
                      neuralEv.interiorBlankRows, neuralEv.energy(),
                      cvEv.rows, cvEv.cols, cvEv.crossRuleCellMerges,
                      cvEv.spatialOrderViolations, cvEv.unmatchedOcrBoxes,
                      cvEv.interiorBlankRows, cvEv.energy());
          result = std::move(rebuilt);
          currentIsNeural = false;
          improved = true;
          summariesInitialized = false;
        }
      } else {
        considerCandidate(std::move(rebuilt), "cv_grid", /*allowSplitMultiCol=*/true);
      }
    } else if (!improved && allowCvGridEval && neuralEv.rows > 0) {
      TR_LOG_INFO("scorer",
                  "neural(R=%d,C=%d,cross=%d,order=%d,unmatched=%d,blank=%d,m=%d,ch=%d,ne=%d,E=%.1f) vs "
                  "cv(R=%d,C=%d,cross=%d,order=%d,unmatched=%d,blank=%d,m=%d,ch=%d,ne=%d,E=%.1f) -> pick=neural",
                  neuralEv.rows, neuralEv.cols, neuralEv.crossRuleCellMerges,
                  neuralEv.spatialOrderViolations, neuralEv.unmatchedOcrBoxes,
                  neuralEv.interiorBlankRows, neuralEv.matchedOcrBoxes, neuralEv.totalChars,
                  neuralEv.nonEmptyCells, neuralEv.energy(),
                  cvEv.rows, cvEv.cols, cvEv.crossRuleCellMerges,
                  cvEv.spatialOrderViolations, cvEv.unmatchedOcrBoxes,
                  cvEv.interiorBlankRows, cvEv.matchedOcrBoxes, cvEv.totalChars,
                  cvEv.nonEmptyCells, cvEv.energy());
    }
    auto shouldTryStripRecovery = [&]() -> bool {
      if (!improved) return true;
      if (wirelessRefined) return false;
      ensureSummaries();
      return !bestSummary.isPeriodicGrid &&
             bestSummary.rows < static_cast<int>(ocrRows * 0.45) &&
             bestSummary.effectiveEnergy() >= 30.0;
    };
    if (shouldTryStripRecovery() && result.tableCls == "wired_table" &&
               outerRows < (int)(ocrRows * 0.85) && outerCols >= 9) {
      report(94, L"正在重建密集表格网格…");
      const std::vector<int> lines =
          detectVerticalGridLines(bgr, effColorRules, effGridSens);
      const int ncols = (int)lines.size() - 1;
      if (ncols >= 9) {
        std::vector<std::pair<int, int>> ranges;  // [start line, end line)
        for (int start = 0; start < ncols;) {
          int end = std::min(ncols, start + 5);
          if (ncols - end == 1) end = ncols;  // do not leave a 1-column sliver
          ranges.push_back({start, end});
          start = end;
        }
        std::vector<TableResult> chunks;
        std::vector<int> x0, x1;
        for (size_t i = 0; i < ranges.size(); ++i) {
          const int a = ranges[i].first, b = ranges[i].second;
          const int left = a == 0 ? 0 : lines[(size_t)a];
          const int right = b == ncols ? bgr.cols : lines[(size_t)b];
          if (right - left < 40) {
            chunks.clear();
            break;
          }
          x0.push_back(left);
          x1.push_back(right);
          if (progress) {
            progress(94, L"表格较宽，正在分栏识别 (" + std::to_wstring(i + 1) + L"/" +
                             std::to_wstring(ranges.size()) + L")…");
          }
          TableResult chunk;
          if (!runStructureOnStrip(bgr(cv::Rect(left, 0, right - left, bgr.rows)), ocrBoxes,
                                   left, right, cancel, &chunk) || chunk.grid.empty()) {
            chunks.clear();
            break;
          }
          chunks.push_back(std::move(chunk));
          checkCancel(cancel);
        }
        TableResult stitched;
        if (!chunks.empty() && stitchColumnChunks(chunks, x0, x1, ocrBoxes, outerRows, &stitched)) {
          if (!improved) {
            result = std::move(stitched);
            currentIsNeural = false;
            improved = true;
            summariesInitialized = false;
          } else {
            considerCandidate(std::move(stitched), "col_strips", /*allowSplitMultiCol=*/false);
          }
        }
      }
    }

    // Dense/wide wired tables: rebuild from full-resolution rules and re-recognize each cell
    // crop at native resolution when whole-image OCR merges adjacent narrow cells into one box.
    // Trigger either on wide images (> 1600 px) or on compact multi-column dense grids
    // (>= 10 detected vertical rules with >= 3 collapsed columns) via 2x upsampling.
    if (shouldTryStripRecovery() && result.tableCls == "wired_table" && outerCols >= 4) {
      const bool rowsPlausible =
          outerRows < 2 || ocrRows <= outerRows + std::max(2, outerRows / 4);
      const bool neuralHealthy =
          neuralEv.rows > 0 && !neuralEv.hasPhysicalDefect() &&
          outerRows >= (int)(ocrRows * 0.85);
      bool triggerWide = (!neuralHealthy && outerCols >= 5 && bgr.cols > 1600);
      bool use2xUpsample = false;
      if (!triggerWide && !neuralHealthy && rowsPlausible && bgr.cols >= 320 && bgr.cols <= 1600) {
        const auto denseVLines = detectVerticalGridLines(bgr, effColorRules, effGridSens);
        const int estCols = (int)denseVLines.size() - 1;
        if (estCols >= 10 && estCols >= outerCols + 3 && (bgr.cols / estCols) < 64) {
          triggerWide = true;
          use2xUpsample = true;
        }
      }
      if (triggerWide && rowsPlausible) {
        if (!ocr)
          ocr = std::make_unique<OcrPipeline>(dirs.det, dirs.rec, reuseModels, engineOpts.det,
                                              engineOpts.rec, hwProfile.recWorkers,
                                              hwProfile.detHighResLimit, effRefine);
        else
          ocr->setRefine(effRefine);
        auto recBatch = [&](const std::vector<cv::Mat>& crops) -> std::vector<std::string> {
          const auto recRes = ocr->recognizeCrops(crops, cancel);
          std::vector<std::string> texts;
          texts.reserve(recRes.size());
          for (const auto& r : recRes) texts.push_back(r.first);
          return texts;
        };
        TableResult wide;
        auto acceptWideCandidate = [&](TableResult&& cand, const char* tag) {
          ensureSummaries();
          const auto wideSummary = evalCandidate(cand, /*allowSplitMultiCol=*/true);
          // Reject wide re-OCR candidates that drop outer header text or hallucinate hundreds of
          // characters inside empty checkbox grids.
          if (baseSummary.matchedOcrBoxes >= 8 &&
              wideSummary.matchedOcrBoxes < static_cast<int>(baseSummary.matchedOcrBoxes * 0.80)) {
            return;
          }
          if (baseSummary.ocrTotalChars > 0 &&
              wideSummary.totalChars > baseSummary.ocrTotalChars * 2 + 32) {
            return;
          }
          considerCandidate(std::move(cand), tag, /*allowSplitMultiCol=*/true);
        };
        if (use2xUpsample) {
          cv::Mat upBgr;
          cv::resize(bgr, upBgr, cv::Size(bgr.cols * 2, bgr.rows * 2), 0.0, 0.0, cv::INTER_CUBIC);
          std::vector<OcrBox> upOcr = ocrBoxes;
          for (auto& b : upOcr) {
            b.rect.x1 *= 2.0;
            b.rect.y1 *= 2.0;
            b.rect.x2 *= 2.0;
            b.rect.y2 *= 2.0;
            for (auto& pt : b.poly) {
              pt.x *= 2;
              pt.y *= 2;
            }
          }
          if (recoverWideTableByRules(upBgr, upOcr, outerRows, outerCols, ocrRows,
                                      effColorRules, effGridSens, recBatch, &wide)) {
            for (double& v : wide.colPx) v *= 0.5;
            for (double& v : wide.rowPx) v *= 0.5;
            acceptWideCandidate(std::move(wide), "wide_2x");
          }
        } else if (recoverWideTableByRules(bgr, ocrBoxes, outerRows, outerCols, ocrRows,
                                           effColorRules, effGridSens, recBatch, &wide)) {
          acceptWideCandidate(std::move(wide), "wide_rules");
        }
      }
    }
    // Layer 2b: Tall dense tables exceed SLANet's 488-px vertical budget.
    // Standard A4 portrait PDF pages have aspect ratio ~1.41, so PDF pages use a 1.15
    // aspect threshold and 20-row trigger; ordinary images keep the 1.8 / 25 defaults.
    const double minAspect = isPdfPage ? 1.15 : 1.8;
    const int minBandTriggerRows = isPdfPage ? 20 : 25;
    if (shouldTryStripRecovery() && bgr.rows > (int)(bgr.cols * minAspect) &&
        ocrRows >= minBandTriggerRows &&
        outerRows < (int)(ocrRows * 0.85)) {
      std::vector<double> heights, centers;
      for (const auto& b : ocrBoxes) {
        if (b.text.empty()) continue;
        heights.push_back(b.rect.y2 - b.rect.y1);
        centers.push_back((b.rect.y1 + b.rect.y2) * 0.5);
      }
      if (!heights.empty()) {
        std::sort(heights.begin(), heights.end());
        std::sort(centers.begin(), centers.end());
        const double tol = std::max(4.0, heights[heights.size() / 2] * 0.75);
        std::vector<double> rowY{centers[0]};
        for (size_t i = 1; i < centers.size(); ++i)
          if (centers[i] - rowY.back() > tol) rowY.push_back(centers[i]);
        const int nRows = (int)rowY.size();
        const int bandRows = 20;
        if (nRows >= minBandTriggerRows) {
          std::vector<std::pair<int, int>> yBands;
          for (int r0 = 0; r0 < nRows;) {
            int r1 = std::min(nRows - 1, r0 + bandRows - 1);
            if (nRows - 1 - r1 < 5) r1 = nRows - 1;
            const int yTop = r0 == 0 ? 0 : std::max(0, (int)((rowY[(size_t)r0 - 1] + rowY[(size_t)r0]) * 0.5));
            const int yBot = r1 == nRows - 1
                                 ? bgr.rows
                                 : std::min(bgr.rows, (int)((rowY[(size_t)r1] + rowY[(size_t)r1 + 1]) * 0.5));
            if (yBot - yTop >= 40) yBands.push_back({yTop, yBot});
            if (r1 == nRows - 1) break;
            r0 = std::max(r0 + 1, r1 - 1);  // 2-row overlap for stitching
          }
          std::vector<TableResult> chunks;
          for (size_t i = 0; i < yBands.size(); ++i) {
            if (progress) {
              progress(95, L"表格较长，正在分段识别 (" + std::to_wstring(i + 1) + L"/" +
                               std::to_wstring(yBands.size()) + L")…");
            }
            const int yt = yBands[i].first, yb = yBands[i].second;
            TableResult chunk;
            if (!runStructureOnRowStrip(bgr(cv::Rect(0, yt, bgr.cols, yb - yt)), ocrBoxes, yt, yb,
                                        result.tableCls, cancel, &chunk) ||
                chunk.grid.empty()) {
              chunks.clear();
              break;
            }
            chunks.push_back(std::move(chunk));
            checkCancel(cancel);
          }
          TableResult stitched;
          if (!chunks.empty() && stitchRowChunks(chunks, outerRows, &stitched)) {
            if (!improved) {
              result = std::move(stitched);
              currentIsNeural = false;
              improved = true;
              summariesInitialized = false;
            } else {
              considerCandidate(std::move(stitched), "row_bands", /*allowSplitMultiCol=*/false);
            }
          }
        }
      }
    }

    // Layer 3: Wireless / three-line table geometric fallback when SLANet_plus severely
    // under-counted rows or dropped > 20% of recognised OCR boxes.
    // Do NOT run the wireless row-splitting fallback on a table with a strong closed
    // wired grid when >= 80% of OCR boxes are already matched: in that case outerRows <
    // ocrRows simply reflects multi-line wrapped paragraphs/lists inside tall wired cells,
    // and wireless reconstruction would shatter each cell into one row per text line.
    int nonEmptyOcrCount = 0;
    for (const auto& b : ocrBoxes) {
      if (!b.text.empty()) ++nonEmptyOcrCount;
    }
    int outerNonEmptyCells = 0;
    for (const auto& row : result.grid) {
      for (const auto& cellText : row) {
        if (!cellText.empty()) ++outerNonEmptyCells;
      }
    }
    const bool ocrWellMatched =
        ocrBoxes.empty() || matchedOcr >= (int)(ocrBoxes.size() * 0.80);
    const bool severeDrop =
        outerRows < (int)(ocrRows * 0.85) ||
        (ocrBoxes.size() >= 8 && matchedOcr < (int)(ocrBoxes.size() * 0.80));
    const bool droppedFullRow =
        outerRows >= 3 && outerRows < ocrRows && (nonEmptyOcrCount - matchedOcr) >= 4;
    const bool colsCrushed =
        nonEmptyOcrCount >= 12 && outerRows >= 3 &&
        (nonEmptyOcrCount - outerNonEmptyCells) >= std::max(5, outerRows / 2) &&
        !isStrongWired();
    const bool semiWiredRowCollapse =
        (outerRows <= 4 && ocrRows >= outerRows * 2 + 2 && neuralEv.crammedMultiLineRows >= 1);
    const bool wiredMultilineProtected =
        (severeDrop || droppedFullRow || colsCrushed) && outerRows >= 3 && ocrWellMatched &&
        isStrongWired() && !semiWiredRowCollapse;
    if (!improved && (severeDrop || droppedFullRow || colsCrushed) && !wiredMultilineProtected) {
      const bool useCrushedGutter = colsCrushed && !severeDrop && !droppedFullRow;
      int outerNonEmptyCols = 0;
      for (int c = 0; c < outerCols; ++c) {
        for (int r = 0; r < outerRows; ++r) {
          if (!result.grid[(size_t)r][(size_t)c].empty()) { ++outerNonEmptyCols; break; }
        }
      }
      const int effOuterCols = useCrushedGutter ? std::max(1, outerNonEmptyCols) : outerCols;
      TableResult wirelessRebuilt;
      if (reconstructWirelessTableFromOcr(bgr, ocrBoxes, outerRows, matchedOcr, outerChars,
                                          &wirelessRebuilt, effOuterCols, outerNonEmptyCells,
                                          droppedFullRow, useCrushedGutter, lazyRecBatch)) {

        // Guard against the wireless rebuild splitting a multi-line cell into one row per
        // visual text line: `ocrRows` (distinct OCR text lines) over-counts real rows when
        // cells wrap, so "severeDrop" can fire on an already-good grid. If the rebuild
        // EXPLODES the row count (>3x the current grid) and is itself over-segmented, it has
        // manufactured continuation rows — keep the denser grid. Also guard 2-column
        // wrapped tables (where col 0 stays empty on continuation rows).
        int wDenseRows = 0;
        const bool wOver = isOverSegmented(wirelessRebuilt.grid, &wDenseRows);
        const int wRows = (int)wirelessRebuilt.grid.size();
        const int wChars = wired_detail::textCharCount(wirelessRebuilt.grid);
        const bool catastrophic = wRows > outerRows * 3;
        int emptyCol0Cont = 0;
        if (wRows >= 4 && !wirelessRebuilt.grid[0].empty() &&
            wirelessRebuilt.grid[0].size() >= 2) {
          for (int r = 1; r < wRows; ++r) {
            if (wirelessRebuilt.grid[(size_t)r][0].empty() &&
                !wirelessRebuilt.grid[(size_t)r - 1][0].empty()) {
              ++emptyCol0Cont;
            }
          }
        }
        const bool twoColWrapExplode =
            ocrWellMatched && outerRows >= 2 && outerCols == 2 &&
            wRows > outerRows * 2 && wChars < (int)(outerChars * 1.08) &&
            emptyCol0Cont >= 2;
        const bool shattersMultiline =
            (ocrWellMatched && outerRows >= 3 && wRows > (int)(outerRows * 1.20) &&
             wChars < (int)(outerChars * 1.06) && (wOver || emptyCol0Cont >= 2)) ||
            twoColWrapExplode;
        if (!(wOver && catastrophic) && !shattersMultiline) {
          result = std::move(wirelessRebuilt);
        }
      }
    }
    if (dirs.enhance.mode != PreprocessMode::RawModel) {
      splitGluedAdjacentColumns(bgr, ocrBoxes, &result, lazyRecBatch);
      pruneWirelessEmptyAndCurrencySpacerCols(&result);
    }

  }
  if (dirs.enhance.mode != PreprocessMode::RawModel) {
    mergePhantomSplitWiredRows(bgr, ocrBoxes, &result, effColorRules);
    recoverWiredMissingColspans(bgr, ocrBoxes, &result, effColorRules);
  }
  // Automatic multi-engine routing (TableAlgorithm::Auto only; explicit SelfDeveloped
  // stays purely on the self-developed pipeline for deterministic behavior and speed):
  //   1. Evaluate physical/topological evidence on the SelfDeveloped result.
  //   2. If anomalies remain (energy >= 18, low OCR match, blank-row flood, or crammed
  //      rows), try MinerU Basic (reusing loaded Paddle models) with strict scorer
  //      arbitration first.
  //   3. If decideVlmEscalation still triggers and local MinerU2.5-Pro VLM weights are
  //      already installed, run VLM with bidirectional scorer arbitration.
  if (dirs.tableAlgorithm == TableAlgorithm::Auto && !dirs.useCloudOcr &&
      dirs.enhance.mode != PreprocessMode::RawModel &&
      !ocrBoxes.empty() && !result.grid.empty() && !result.grid[0].empty()) {
    int nonEmptyRec = 0, lowConfRec = 0;
    int substRec = 0, substLowConfRec = 0;
    int fmtNoiseRec = 0;
    double scoreSum = 0.0, substScoreSum = 0.0;
    for (const auto& b : ocrBoxes) {
      if (b.text.empty()) continue;
      ++nonEmptyRec;
      scoreSum += b.score;
      if (b.score < 0.85) ++lowConfRec;
      if (vlm_policy::isSubstantiveOcrToken(b.text)) {
        ++substRec;
        substScoreSum += b.score;
        if (b.score < 0.85) ++substLowConfRec;
      } else if (vlm_policy::isFormattingMarkNoiseToken(b.text)) {
        ++fmtNoiseRec;
      }
    }
    const double meanRecScore = nonEmptyRec > 0 ? (scoreSum / (double)nonEmptyRec) : 1.0;
    const double substMeanRecScore =
        substRec > 0 ? (substScoreSum / (double)substRec) : meanRecScore;

    const bool filterFmtNoise = vlm_policy::shouldFilterFormattingMarkNoiseForAuto(
        isStrongWired(), substRec, substMeanRecScore, fmtNoiseRec);
    std::vector<OcrBox> filteredOcrBoxes;
    if (filterFmtNoise) {
      filteredOcrBoxes.reserve(ocrBoxes.size());
      for (const auto& b : ocrBoxes) {
        if (!b.text.empty() && vlm_policy::isFormattingMarkNoiseToken(b.text)) continue;
        filteredOcrBoxes.push_back(b);
      }
    }
    const std::vector<OcrBox>& routeOcrBoxes = filterFmtNoise ? filteredOcrBoxes : ocrBoxes;

    cv::Mat vlmHMask, vlmVMask;
    if (result.tableCls == "wired_table") {
      wired_detail::extractGridLineMasksAdaptive(bgr, &vlmHMask, &vlmVMask, effColorRules,
                                                 wired_detail::MaskTier::Standard, nullptr,
                                                 /*suppressDarkHalo=*/true);
    }
    table_scorer::TableEvidenceReport finalEv = table_scorer::evaluateTableEvidence(
        result, routeOcrBoxes, vlmHMask, vlmVMask, bgr.cols, bgr.rows);

    // Stage 1: Fast MinerU Basic fallback when SelfDeveloped shows residual anomalies.
    // On extreme-tall scrolling wired tables already solved at 1:1 resolution by self_wired
    // with high OCR match (>=94%) and clean physical alignment, skip MinerU Basic (which
    // re-runs full OCR + 488px SLANet_plus for minutes only to be rejected; note legitimate
    // multi-line paragraph cells in tall tables can increment crammedMultiLineRows).
    const bool extremeTallSelfWiredHealthy =
        OcrPipeline::isExtremeTall(bgr.rows, bgr.cols) && selfWiredAccepted &&
        result.tableCls == "wired_table" && finalEv.rows >= 15 && finalEv.cols >= 4 &&
        finalEv.ocrMatchRatio() >= 0.94 && finalEv.blankRowRatio() < 0.25 &&
        finalEv.crossRuleCellMerges * 20 <= std::max(20, finalEv.matchedOcrBoxes);
    const bool needsMineruFallback =
        !extremeTallSelfWiredHealthy &&
        (finalEv.energy() >= 18.0 || finalEv.ocrMatchRatio() < 0.92 ||
         finalEv.blankRowRatio() >= 0.30 || finalEv.crammedMultiLineRows >= 1);
    if (needsMineruFallback) {
      try {
        std::vector<TableResult> mineruTables = runImageMinerU(bgr, nullptr, cancel, isPdfPage);
        if (mineruTables.size() == 1 && !mineruTables[0].grid.empty() &&
            !mineruTables[0].grid[0].empty()) {
          const table_scorer::TableEvidenceReport mineruEv = table_scorer::evaluateTableEvidence(
              mineruTables[0], routeOcrBoxes, vlmHMask, vlmVMask, bgr.cols, bgr.rows);
          const bool textPreserved =
              mineruEv.totalChars >= (int)std::round((double)finalEv.totalChars * 0.90);
          const bool energyMuchBetter = (mineruEv.energy() + 10.0 < finalEv.energy()) &&
                                        (mineruEv.crammedMultiLineRows <= finalEv.crammedMultiLineRows) &&
                                        (mineruEv.rows >= finalEv.rows || finalEv.blankRowRatio() >= 0.30);
          const bool uncrammed =
              (finalEv.crammedMultiLineRows >= 1 && mineruEv.crammedMultiLineRows == 0 &&
               mineruEv.energy() <= finalEv.energy() + 6.0);
          const bool acceptMineru = textPreserved && (energyMuchBetter || uncrammed);
          TR_LOG_INFO("auto_route",
                      "mineru_fallback accept=%d self(R=%d,C=%d,ch=%d,E=%.1f,cram=%d) vs "
                      "mineru(R=%d,C=%d,ch=%d,E=%.1f,cram=%d)",
                      acceptMineru ? 1 : 0, finalEv.rows, finalEv.cols, finalEv.totalChars,
                      finalEv.energy(), finalEv.crammedMultiLineRows, mineruEv.rows, mineruEv.cols,
                      mineruEv.totalChars, mineruEv.energy(), mineruEv.crammedMultiLineRows);
          if (acceptMineru) {
            result = std::move(mineruTables[0]);
            result.engineUsed = "自动 → MinerU 基础版";
            result.routeReason = uncrammed ? "mineru_fallback_uncrammed" : "mineru_fallback_lower_energy";
            result.fallbackUsed = true;
            finalEv = mineruEv;
          } else {
            result.routeReason = "self_kept_mineru_rejected";
          }
        }
      } catch (const Cancelled&) {
        throw;
      } catch (const std::exception& e) {
        TR_LOG_WARN("auto_route", "mineru_fallback failed, keeping self result: %s", e.what());
      }
    }

    // Stage 2: Dual-gate low-false-positive local VLM escalation.
    // On defect-free strong-wired forms filled with short formatting marks (e.g. Word '↵'
    // symbols in empty cells), evaluate Tier-A confidence on substantive text boxes so
    // non-lexical empty-cell marks do not trigger an unnecessary 1.72 GB VLM reload.
    const bool useSubstConf = vlm_policy::shouldUseSubstantiveConfidenceForTierA(
        isStrongWired(), finalEv.energy(), finalEv.ocrMatchRatio(), nonEmptyRec, substRec);
    const int effRecCount = useSubstConf ? substRec : nonEmptyRec;
    const int effLowConf = useSubstConf ? substLowConfRec : lowConfRec;
    const double effMeanScore = useSubstConf ? substMeanRecScore : meanRecScore;

    const table_scorer::VlmRouteDecision route = table_scorer::decideVlmEscalation(
        finalEv, ocrRows, effRecCount, effLowConf, effMeanScore, isStrongWired(),
        bgr.cols, bgr.rows);

    if (route.shouldEscalate) {
      VlmOptions vlmOpts = dirs.vlm;
      std::string vlmErr;
      if (mineru::resolveVlmModelFiles(dirs.modelsRoot, vlmOpts, vlmErr) &&
          mineru::checkVlmRuntime(dirs.modelsRoot, vlmOpts, vlmErr)) {
        const char* envVlmUrl = std::getenv("SNAP2EXCEL_VLM_URL");
        const bool isRemoteVlm = !vlmOpts.serverUrl.empty() || (envVlmUrl && *envVlmUrl);
        bool canRunAutoVlm = dirs.allowAutoVlmEscalation;
        if (canRunAutoVlm && !isRemoteVlm && !vlmEngine) {
          // Reclaim cached ONNX / DirectML memory before probing available physical RAM.
          releaseCachedModelsForVlm();
#ifdef _WIN32
          const uint64_t availBytes = vlm_policy::queryAvailablePhysicalRamBytes();
          if (availBytes > 0 && !vlm_policy::hasEnoughRamForOpportunisticVlm(availBytes)) {
            const unsigned long long availMB =
                static_cast<unsigned long long>(availBytes / (1024ULL * 1024ULL));
            TR_LOG_WARN("vlm_route",
                        "skip auto vlm escalation: available physical RAM %llu MB < %llu MB "
                        "(prevents 1.7 GB mmproj swap thrashing), keeping self result",
                        availMB,
                        static_cast<unsigned long long>(vlm_policy::kMinAvailPhysRamForAutoVlmMB));
            canRunAutoVlm = false;
          }
#endif
        }
        if (canRunAutoVlm) {
          TR_LOG_INFO("vlm_route",
                      "escalate tier=%s banded=%d reason=%s mean_rec=%.3f low_conf=%d/%d "
                      "self(R=%d,C=%d,E=%.1f,match=%.2f,blank=%.2f,cram=%d)",
                      route.tier, route.banded ? 1 : 0, route.reason.c_str(), effMeanScore,
                      effLowConf, effRecCount,
                      finalEv.rows, finalEv.cols, finalEv.energy(), finalEv.ocrMatchRatio(),
                      finalEv.blankRowRatio(), finalEv.crammedMultiLineRows);
          report(96, L"检测到复杂/异常表格，启用 VLM 模型复核…");
          const int cpuThreads = std::max(1, hwProfile.perfCores);
          try {
            std::vector<TableResult> vlmTables;
            const cv::Mat& vlmInput = (bgr.cols == orientedIn.cols && bgr.rows == orientedIn.rows)
                                          ? orientedIn
                                          : bgr;
            std::unique_ptr<mineru::VlmEngine> tempVlm;
            mineru::VlmEngine* activeVlm = nullptr;
            if (reuseModels) {
              if (!vlmEngine) {
                vlmEngine = std::make_unique<mineru::VlmEngine>(vlmOpts, dirs.modelsRoot, cpuThreads);
              }
              activeVlm = vlmEngine.get();
            } else {
              tempVlm = std::make_unique<mineru::VlmEngine>(vlmOpts, dirs.modelsRoot, cpuThreads);
              activeVlm = tempVlm.get();
            }
            if (!route.banded) {
              vlmTables = activeVlm->recognizeTables(vlmInput, false, result.tableCls, nullptr, cancel);
            } else {
              // Horizontal row-band VLM recovery for medium-large tables (46..180 rows):
              // split at OCR row midpoints into <=28-row overlapping bands and stitch.
              std::vector<double> heights, centers;
              for (const auto& b : routeOcrBoxes) {
                if (b.text.empty()) continue;
                heights.push_back(b.rect.y2 - b.rect.y1);
                centers.push_back((b.rect.y1 + b.rect.y2) * 0.5);
              }
              if (!heights.empty()) {
                std::sort(heights.begin(), heights.end());
                std::sort(centers.begin(), centers.end());
                const double tol = std::max(4.0, heights[heights.size() / 2] * 0.75);
                std::vector<double> rowY{centers[0]};
                for (size_t i = 1; i < centers.size(); ++i) {
                  if (centers[i] - rowY.back() > tol) rowY.push_back(centers[i]);
                }
                const int nRows = static_cast<int>(rowY.size());
                constexpr int kVlmBandRows = 28;
                std::vector<std::pair<int, int>> yBands;
                for (int r0 = 0; r0 < nRows && yBands.size() < 7;) {
                  int r1 = std::min(nRows - 1, r0 + kVlmBandRows - 1);
                  if (nRows - 1 - r1 < 6) r1 = nRows - 1;
                  const int yTop = r0 == 0
                                       ? 0
                                       : std::max(0, static_cast<int>(
                                                         (rowY[(size_t)r0 - 1] + rowY[(size_t)r0]) * 0.5));
                  const int yBot = r1 == nRows - 1
                                       ? vlmInput.rows
                                       : std::min(vlmInput.rows,
                                                  static_cast<int>(
                                                      (rowY[(size_t)r1] + rowY[(size_t)r1 + 1]) * 0.5));
                  if (yBot - yTop >= 48) yBands.push_back({yTop, yBot});
                  if (r1 == nRows - 1) break;
                  r0 = std::max(r0 + 1, r1 - 1);  // 2-row overlap for stitching
                }
                std::vector<TableResult> bandChunks;
                for (size_t bi = 0; bi < yBands.size(); ++bi) {
                  checkCancel(cancel);
                  const int yt = yBands[bi].first;
                  const int yb = yBands[bi].second;
                  auto bandRes = activeVlm->recognizeTables(
                      vlmInput(cv::Rect(0, yt, vlmInput.cols, yb - yt)), false, result.tableCls,
                      nullptr, cancel);
                  if (bandRes.empty() || bandRes[0].grid.empty()) {
                    bandChunks.clear();
                    break;
                  }
                  bandChunks.push_back(std::move(bandRes[0]));
                }
                TableResult stitchedVlm;
                if (!bandChunks.empty() &&
                    stitchRowChunks(bandChunks, static_cast<int>(result.grid.size()),
                                    &stitchedVlm)) {
                  vlmTables.push_back(std::move(stitchedVlm));
                }
              }
            }
            if (!vlmTables.empty() && !vlmTables[0].grid.empty()) {
              const table_scorer::TableEvidenceReport vlmEv = table_scorer::evaluateTableEvidence(
                  vlmTables[0], ocrBoxes, vlmHMask, vlmVMask, bgr.cols, bgr.rows);
              const bool acceptVlm =
                  table_scorer::shouldAcceptVlmCandidate(finalEv, vlmEv, route.tier);
              TR_LOG_INFO("vlm_route",
                          "arbiter tier=%s banded=%d accept=%d self(R=%d,C=%d,ch=%d,E=%.1f) vs "
                          "vlm(R=%d,C=%d,ch=%d,E=%.1f)",
                          route.tier, route.banded ? 1 : 0, acceptVlm ? 1 : 0, finalEv.rows,
                          finalEv.cols,
                          finalEv.totalChars, finalEv.energy(), vlmEv.rows, vlmEv.cols,
                          vlmEv.totalChars, vlmEv.energy());
              if (acceptVlm) {
                result = std::move(vlmTables[0]);
                result.engineUsed = route.banded ? "自动 → MinerU2.5-Pro VLM (分段)"
                                                 : "自动 → MinerU2.5-Pro VLM";
                result.routeReason = std::string("vlm_escalated_") + route.tier;
                result.fallbackUsed = true;
              } else if (result.routeReason.empty()) {
                result.routeReason = std::string("self_kept_vlm_rejected_") + route.tier;
              }
            }
          } catch (const Cancelled&) {
            throw;
          } catch (const std::exception& e) {
            TR_LOG_WARN("vlm_route", "vlm_escalation failed, keeping self result: %s", e.what());
          }
        }
      }
    }
  }
  // Post-processing cleanup for spreadsheet UI screenshots and web-table sort icons.
  if (result.grid.size() >= 3 && result.grid[0].size() >= 3) {
    auto trimStr = [](const std::string& s) {
      size_t a = 0, b = s.size();
      while (a < b && (unsigned char)s[a] <= ' ') ++a;
      while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
      return s.substr(a, b - a);
    };
    auto excelColIndex = [](const std::string& s) -> int {
      if (s.empty() || s.size() > 3) return -1;
      int val = 0;
      for (char ch : s) {
        if (ch < 'A' || ch > 'Z') return -1;
        val = val * 26 + (ch - 'A' + 1);
      }
      return val;
    };
    auto posIntVal = [](const std::string& s) -> int {
      if (s.empty() || s.size() > 6) return -1;
      int val = 0;
      for (char ch : s) {
        if (ch < '0' || ch > '9') return -1;
        val = val * 10 + (ch - '0');
      }
      return val > 0 ? val : -1;
    };
    auto rebuildHtmlFromGrid = [](TableResult& tr) {
      const int R = (int)tr.grid.size();
      const int C = R > 0 ? (int)tr.grid[0].size() : 0;
      tr.html = "<html><body><table>";
      for (int r = 0; r < R; ++r) {
        tr.html += "<tr>";
        for (int c = 0; c < C; ++c) {
          const CellSpan& sp = (r < (int)tr.spans.size() && c < (int)tr.spans[(size_t)r].size())
                                   ? tr.spans[(size_t)r][(size_t)c]
                                   : CellSpan{};
          if (sp.anchorRow >= 0) continue;
          std::string attrs;
          if (sp.colspan > 1) attrs += " colspan=\"" + std::to_string(sp.colspan) + "\"";
          if (sp.rowspan > 1) attrs += " rowspan=\"" + std::to_string(sp.rowspan) + "\"";
          tr.html += "<td" + attrs + ">" + wired_detail::escapeHtml(tr.grid[(size_t)r][(size_t)c]) + "</td>";
        }
        tr.html += "</tr>";
      }
      tr.html += "</table></body></html>";
    };

    // 1) Strip spreadsheet coordinate chrome: top row ["", "A", "B", "C"...] AND
    //    left col ["", "1", "2", "3"...]. Requiring BOTH simultaneously guarantees zero
    //    false positives on real data tables.
    const int R = (int)result.grid.size();
    const int C = (int)result.grid[0].size();
    const std::string corner = trimStr(result.grid[0][0]);
    const bool cornerOk = corner.empty() || corner == "\xE2\x97\xA2" || corner == "\xE2\x96\xB2";
    bool topIsExcelCols = cornerOk;
    int colStart = -1, colMatched = 0;
    if (topIsExcelCols) {
      for (int c = 1; c < C; ++c) {
        const int idx = excelColIndex(trimStr(result.grid[0][(size_t)c]));
        if (idx < 0) {
          topIsExcelCols = false;
          break;
        }
        if (colStart < 0) colStart = idx - c;
        else if (idx != colStart + c) {
          topIsExcelCols = false;
          break;
        }
        ++colMatched;
      }
    }
    bool leftIsExcelRows = topIsExcelCols && colMatched >= 2;
    int rowStart = -1, rowMatched = 0;
    if (leftIsExcelRows) {
      for (int r = 1; r < R; ++r) {
        const std::string t = trimStr(result.grid[(size_t)r][0]);
        if (t.empty()) continue;
        const int num = posIntVal(t);
        if (num < 0) {
          leftIsExcelRows = false;
          break;
        }
        if (rowStart < 0) rowStart = num - r;
        else if (num != rowStart + r) {
          leftIsExcelRows = false;
          break;
        }
        ++rowMatched;
      }
    }
    if (topIsExcelCols && leftIsExcelRows && rowMatched >= 2 && rowMatched >= R - 2) {
      std::vector<std::vector<std::string>> ng((size_t)(R - 1),
                                               std::vector<std::string>((size_t)(C - 1)));
      std::vector<std::vector<CellSpan>> ns((size_t)(R - 1),
                                            std::vector<CellSpan>((size_t)(C - 1)));
      for (int r = 1; r < R; ++r) {
        for (int c = 1; c < C; ++c) {
          ng[(size_t)(r - 1)][(size_t)(c - 1)] = std::move(result.grid[(size_t)r][(size_t)c]);
          if (r < (int)result.spans.size() && c < (int)result.spans[(size_t)r].size()) {
            CellSpan sp = result.spans[(size_t)r][(size_t)c];
            if (sp.anchorRow > 0) sp.anchorRow -= 1;
            else if (sp.anchorRow == 0) sp.anchorRow = -1;
            if (sp.anchorCol > 0) sp.anchorCol -= 1;
            else if (sp.anchorCol == 0) sp.anchorCol = -1;
            ns[(size_t)(r - 1)][(size_t)(c - 1)] = sp;
          }
        }
      }
      result.grid = std::move(ng);
      result.spans = std::move(ns);
      if ((int)result.rowPx.size() == R) result.rowPx.erase(result.rowPx.begin());
      if ((int)result.colPx.size() == C) result.colPx.erase(result.colPx.begin());
      rebuildHtmlFromGrid(result);
    }

    // 2) Strip repeated UI sort/filter arrows from header row (Row 0) when >= 2 cells
    //    in the header end with explicit sort/filter arrow glyphs.
    if (!result.grid.empty() && result.grid[0].size() >= 3) {
      static const char* const kSortSuffixes[] = {
          "\xE2\x86\x91\xE2\x86\x93",  // ↑↓
          "\xE2\x96\xB2\xE2\x96\xBC",  // ▲▼
          "\xE2\x96\xBC",              // ▼
          "\xE2\x96\xBE",              // ▾
          "\xE2\x86\x95",              // ↕
          "\xE2\x87\x85",              // ⇅
      };
      auto stripSortSuffix = [&](const std::string& raw, std::string* cleaned) -> bool {
        std::string s = trimStr(raw);
        for (const char* suf : kSortSuffixes) {
          const size_t slen = std::strlen(suf);
          if (s.size() > slen && s.compare(s.size() - slen, slen, suf) == 0) {
            std::string head = trimStr(s.substr(0, s.size() - slen));
            if (!head.empty()) {
              *cleaned = std::move(head);
              return true;
            }
          }
        }
        return false;
      };
      int arrowHits = 0;
      std::vector<std::string> cleanedRow = result.grid[0];
      for (size_t c = 0; c < result.grid[0].size(); ++c) {
        std::string cl;
        if (stripSortSuffix(result.grid[0][c], &cl)) {
          cleanedRow[c] = std::move(cl);
          ++arrowHits;
        }
      }
      if (arrowHits >= 2) {
        result.grid[0] = std::move(cleanedRow);
        rebuildHtmlFromGrid(result);
      }
    }

    // Normalize trailing/leading empty rows & columns before checking outer wrapper bars
    // so an empty trailing row cannot hide a bottom pagination footer bar.
    normalizeTableColumns(result);

    // 3) Strip unambiguous browser/web-app window chrome wrapper rows (URL address bar,
    //    immediately-following breadcrumb/action toolbar, and bottom pagination footer).
    //    Strictly gated on single/dual-cell full-width bar topology + unambiguous markers
    //    so genuine data rows are never affected.
    if (result.grid.size() >= 4 && result.grid[0].size() >= 3) {
      auto toLowerAscii = [](const std::string& s) {
        std::string out = s;
        for (char& ch : out) {
          if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
        }
        return out;
      };
      auto isChromeBarRow = [&](int r, std::string* joinedOut) -> bool {
        const int curR = (int)result.grid.size();
        const int curC = (int)result.grid[0].size();
        if (r < 0 || r >= curR) return false;
        const bool hasSpans = (int)result.spans.size() == curR;
        int ne = 0;
        std::string joined;
        for (int c = 0; c < curC; ++c) {
          if (hasSpans && c < (int)result.spans[(size_t)r].size()) {
            const CellSpan& sp = result.spans[(size_t)r][(size_t)c];
            if (sp.rowspan > 1 || (sp.anchorRow >= 0 && sp.anchorRow != r)) return false;
          }
          const std::string t = trimStr(result.grid[(size_t)r][(size_t)c]);
          if (!t.empty()) {
            ++ne;
            if (!joined.empty()) joined += " ";
            joined += t;
          }
        }
        if (ne == 0 || ne > 2 || ne * 2 > curC) return false;
        if (joinedOut) *joinedOut = std::move(joined);
        return true;
      };
      auto eraseRowAt = [&](int idx) {
        const int curR = (int)result.grid.size();
        if (idx < 0 || idx >= curR) return;
        result.grid.erase(result.grid.begin() + idx);
        if ((int)result.spans.size() == curR) {
          result.spans.erase(result.spans.begin() + idx);
          for (int rr = idx; rr < curR - 1; ++rr) {
            for (auto& sp : result.spans[(size_t)rr]) {
              if (sp.anchorRow > idx) sp.anchorRow -= 1;
              else if (sp.anchorRow == idx) sp.anchorRow = -1;
            }
          }
        }
        if ((int)result.rowPx.size() == curR) {
          result.rowPx.erase(result.rowPx.begin() + idx);
        }
      };

      bool strippedChrome = false;
      std::string topText;
      if (result.grid.size() >= 4 && isChromeBarRow(0, &topText)) {
        const std::string low = toLowerAscii(topText);
        if (low.find("http://") != std::string::npos ||
            low.find("https://") != std::string::npos) {
          eraseRowAt(0);
          strippedChrome = true;
          std::string subText;
          if (result.grid.size() >= 3 && isChromeBarRow(0, &subText)) {
            int slashes = 0;
            for (char ch : subText) {
              if (ch == '/') ++slashes;
            }
            const bool hasBreadcrumb = (subText.find(" / ") != std::string::npos) || slashes >= 2;
            const bool hasActionBtn =
                subText.find("[\xE5\xAF\xBC\xE5\x87\xBA]") != std::string::npos ||  // [导出]
                subText.find("[\xE7\xAD\x9B\xE9\x80\x89]") != std::string::npos ||  // [筛选]
                subText.find("[\xE6\x9F\xA5\xE8\xAF\xA2]") != std::string::npos ||  // [查询]
                subText.find("[\xE6\x90\x9C\xE7\xB4\xA2]") != std::string::npos ||  // [搜索]
                subText.find("[\xE6\x96\xB0\xE5\xA2\x9E]") != std::string::npos;    // [新增]
            if (hasBreadcrumb || hasActionBtn) {
              eraseRowAt(0);
            }
          }
        }
      }
      std::string botText;
      if (result.grid.size() >= 3 && isChromeBarRow((int)result.grid.size() - 1, &botText)) {
        const std::string low = toLowerAscii(botText);
        const bool hasTotalZh =
            botText.find("\xE5\x85\xB1") != std::string::npos &&  // 共
            botText.find("\xE6\x9D\xA1") != std::string::npos;    // 条
        const bool hasPager =
            low.find("< 1") != std::string::npos || low.find("<1") != std::string::npos ||
            low.find("1 2") != std::string::npos ||
            botText.find("\xE4\xB8\x8A\xE4\xB8\x80\xE9\xA1\xB5") != std::string::npos ||  // 上一页
            botText.find("\xE4\xB8\x8B\xE4\xB8\x80\xE9\xA1\xB5") != std::string::npos;    // 下一页
        const bool hasTotalEn =
            low.find("page ") != std::string::npos && low.find(" of ") != std::string::npos &&
            (low.find('<') != std::string::npos || low.find('>') != std::string::npos);
        if ((hasTotalZh && hasPager) || hasTotalEn) {
          eraseRowAt((int)result.grid.size() - 1);
          strippedChrome = true;
        }
      }
      if (strippedChrome) {
        rebuildHtmlFromGrid(result);
      }
    }
  }
  normalizeTableColumns(result);

  // Extract commercial-grade per-cell visual styles (fill/font color, bold, per-edge
  // borders, diagonal slash header), auto horizontal alignment, minimum OCR confidence,
  // and normalized source-image cell coordinates for rich Excel export & GUI review.
  if (!bgr.empty() && bgr.type() == CV_8UC3 && !result.grid.empty() && !result.grid[0].empty()) {
    const int R = static_cast<int>(result.grid.size());
    const int C = static_cast<int>(result.grid[0].size());
    const int imgW = bgr.cols, imgH = bgr.rows;
    const bool hasSpans = static_cast<int>(result.spans.size()) == R &&
                          static_cast<int>(result.spans[0].size()) == C;

    std::vector<double> colEdges(static_cast<size_t>(C + 1), 0.0);
    std::vector<double> rowEdges(static_cast<size_t>(R + 1), 0.0);
    {
      double sumW = 0.0;
      if (static_cast<int>(result.colPx.size()) == C) {
        for (double v : result.colPx) sumW += std::max(1.0, v);
      }
      if (sumW > 0.0) {
        double acc = 0.0;
        for (int c = 0; c < C; ++c) {
          colEdges[static_cast<size_t>(c)] = (acc / sumW) * imgW;
          acc += std::max(1.0, result.colPx[static_cast<size_t>(c)]);
        }
        colEdges[static_cast<size_t>(C)] = static_cast<double>(imgW);
      } else {
        for (int c = 0; c <= C; ++c)
          colEdges[static_cast<size_t>(c)] = (static_cast<double>(c) / C) * imgW;
      }

      double sumH = 0.0;
      if (static_cast<int>(result.rowPx.size()) == R) {
        for (double v : result.rowPx) sumH += std::max(1.0, v);
      }
      if (sumH > 0.0) {
        double acc = 0.0;
        for (int r = 0; r < R; ++r) {
          rowEdges[static_cast<size_t>(r)] = (acc / sumH) * imgH;
          acc += std::max(1.0, result.rowPx[static_cast<size_t>(r)]);
        }
        rowEdges[static_cast<size_t>(R)] = static_cast<double>(imgH);
      } else {
        for (int r = 0; r <= R; ++r)
          rowEdges[static_cast<size_t>(r)] = (static_cast<double>(r) / R) * imgH;
      }
    }

    result.cellStyles.assign(static_cast<size_t>(R),
                             std::vector<CellVisualStyle>(static_cast<size_t>(C)));
    result.cellConf.assign(static_cast<size_t>(R), std::vector<float>(static_cast<size_t>(C), -1.0f));
    result.cellBoxes.assign(static_cast<size_t>(R),
                            std::vector<CellNormRect>(static_cast<size_t>(C)));
    const bool fillAutoAligns = result.aligns.empty();
    if (fillAutoAligns) {
      result.aligns.assign(static_cast<size_t>(R),
                           std::vector<CellAlign>(static_cast<size_t>(C), CellAlign::Default));
    }

    // Align OCR boxes to cells for per-cell confidence, text bbox, and horizontal alignment.
    const auto boxAssign = table_scorer::detail::alignOcrBoxesToGrid(
        result, ocrBoxes, imgW, imgH, /*allowSplitMultiColBox=*/true);
    std::vector<std::vector<std::vector<int>>> cellOcrIdx(
        static_cast<size_t>(R), std::vector<std::vector<int>>(static_cast<size_t>(C)));
    for (size_t bi = 0; bi < boxAssign.size() && bi < ocrBoxes.size(); ++bi) {
      const int ar = boxAssign[bi].first;
      const int ac = boxAssign[bi].second;
      if (ar >= 0 && ar < R && ac >= 0 && ac < C) {
        cellOcrIdx[static_cast<size_t>(ar)][static_cast<size_t>(ac)].push_back(
            static_cast<int>(bi));
      }
    }

    cv::Mat grayVis;
    cv::cvtColor(bgr, grayVis, cv::COLOR_BGR2GRAY);
    const int pageBgLuma = wired_detail::estimateGridContrastProfile(grayVis).bgLuminance;
    const bool isThreeLineOrWireless = (result.tableCls == "wireless_table");

    // Helper: quantize RGB channels to multiples of 8 so subtle JPEG/anti-alias noise
    // snaps to clean deduplicated Excel fill/font palette entries.
    auto quantRgb = [](int r, int g, int b) -> uint32_t {
      auto q = [](int v) -> uint32_t {
        return static_cast<uint32_t>(std::clamp(((v + 4) / 8) * 8, 0, 255));
      };
      return (q(r) << 16) | (q(g) << 8) | q(b);
    };

    auto edgeHasRule = [&](int x0, int y0, int x1, int y1, bool horiz) -> bool {
      if (horiz) {
        const int len = x1 - x0;
        if (len < 6) return false;
        const int yLo = std::clamp(y0 - 2, 0, imgH - 1);
        const int yHi = std::clamp(y0 + 2, 0, imgH - 1);
        int bestDark = 0;
        for (int yy = yLo; yy <= yHi; ++yy) {
          const uchar* gp = grayVis.ptr<uchar>(yy);
          int dark = 0;
          for (int x = x0; x < x1; ++x) {
            if (gp[x] < std::min(220, pageBgLuma - 24)) ++dark;
          }
          if (dark > bestDark) bestDark = dark;
        }
        return bestDark * 100 >= len * 55;
      } else {
        const int len = y1 - y0;
        if (len < 6) return false;
        const int xLo = std::clamp(x0 - 2, 0, imgW - 1);
        const int xHi = std::clamp(x0 + 2, 0, imgW - 1);
        int bestDark = 0;
        for (int xx = xLo; xx <= xHi; ++xx) {
          int dark = 0;
          for (int y = y0; y < y1; ++y) {
            if (grayVis.at<uchar>(y, xx) < std::min(220, pageBgLuma - 24)) ++dark;
          }
          if (dark > bestDark) bestDark = dark;
        }
        return bestDark * 100 >= len * 55;
      }
    };

    std::vector<double> inkDensitySamples;
    std::vector<std::tuple<int, int, double>> cellInkDensity;

    for (int r = 0; r < R; ++r) {
      for (int c = 0; c < C; ++c) {
        const CellSpan sp = hasSpans ? result.spans[static_cast<size_t>(r)][static_cast<size_t>(c)]
                                     : CellSpan{};
        if (sp.anchorRow >= 0) continue;
        const int rs = std::max(1, sp.rowspan);
        const int cs = std::max(1, sp.colspan);
        const int rEnd = std::min(R, r + rs);
        const int cEnd = std::min(C, c + cs);
        const int cx0 = std::clamp(static_cast<int>(std::lround(colEdges[static_cast<size_t>(c)])),
                                   0, imgW - 1);
        const int cx1 = std::clamp(
            static_cast<int>(std::lround(colEdges[static_cast<size_t>(cEnd)])), cx0 + 1, imgW);
        const int cy0 = std::clamp(static_cast<int>(std::lround(rowEdges[static_cast<size_t>(r)])),
                                   0, imgH - 1);
        const int cy1 = std::clamp(
            static_cast<int>(std::lround(rowEdges[static_cast<size_t>(rEnd)])), cy0 + 1, imgH);

        CellNormRect nr;
        nr.x0 = static_cast<float>(cx0) / static_cast<float>(imgW);
        nr.y0 = static_cast<float>(cy0) / static_cast<float>(imgH);
        nr.x1 = static_cast<float>(cx1) / static_cast<float>(imgW);
        nr.y1 = static_cast<float>(cy1) / static_cast<float>(imgH);
        result.cellBoxes[static_cast<size_t>(r)][static_cast<size_t>(c)] = nr;

        // 1) Per-cell OCR confidence & auto horizontal alignment.
        const auto& bIdxs = cellOcrIdx[static_cast<size_t>(r)][static_cast<size_t>(c)];
        double txtMinX = 1e9, txtMaxX = -1e9, txtMinY = 1e9, txtMaxY = -1e9;
        if (!bIdxs.empty()) {
          float minConf = 1.0f;
          for (int bi : bIdxs) {
            const auto& ob = ocrBoxes[static_cast<size_t>(bi)];
            minConf = std::min(minConf, static_cast<float>(ob.score));
            txtMinX = std::min(txtMinX, ob.rect.x1);
            txtMaxX = std::max(txtMaxX, ob.rect.x2);
            txtMinY = std::min(txtMinY, ob.rect.y1);
            txtMaxY = std::max(txtMaxY, ob.rect.y2);
          }
          result.cellConf[static_cast<size_t>(r)][static_cast<size_t>(c)] = minConf;

          if (fillAutoAligns && txtMaxX > txtMinX) {
            const double cellW = static_cast<double>(cx1 - cx0);
            const double txtW = txtMaxX - txtMinX;
            if (cellW >= 24.0 && txtW < cellW * 0.78) {
              const double dl = std::max(0.0, txtMinX - static_cast<double>(cx0));
              const double dr = std::max(0.0, static_cast<double>(cx1) - txtMaxX);
              if (std::abs(dl - dr) <= cellW * 0.14 && dl >= cellW * 0.10) {
                result.aligns[static_cast<size_t>(r)][static_cast<size_t>(c)] = CellAlign::Center;
              } else if (dr <= cellW * 0.18 && dl > dr * 1.85 && dl >= cellW * 0.18) {
                result.aligns[static_cast<size_t>(r)][static_cast<size_t>(c)] = CellAlign::Right;
              } else if (dl <= cellW * 0.18 && dr > dl * 1.85 && dr >= cellW * 0.18) {
                result.aligns[static_cast<size_t>(r)][static_cast<size_t>(c)] = CellAlign::Left;
              }
            }
          }
        }

        // 2) Background fill RGB (median of border-inset non-text pixels).
        CellVisualStyle st;
        const int cw = cx1 - cx0, ch = cy1 - cy0;
        const int padX = std::clamp(cw / 10, 2, 8);
        const int padY = std::clamp(ch / 10, 2, 6);
        const int ix0 = cx0 + padX, ix1 = cx1 - padX;
        const int iy0 = cy0 + padY, iy1 = cy1 - padY;
        int bgR = 255, bgG = 255, bgB = 255;
        if (ix1 > ix0 + 2 && iy1 > iy0 + 2) {
          std::vector<int> rsV, gsV, bsV;
          const int stepY = std::max(1, (iy1 - iy0) / 10);
          const int stepX = std::max(1, (ix1 - ix0) / 14);
          for (int y = iy0; y < iy1; y += stepY) {
            const uchar* rowPtr = bgr.ptr<uchar>(y);
            for (int x = ix0; x < ix1; x += stepX) {
              // Skip interior of matched OCR text boxes when enough margin exists.
              if (txtMaxX > txtMinX && x >= txtMinX && x <= txtMaxX &&
                  y >= txtMinY && y <= txtMaxY) {
                continue;
              }
              bsV.push_back(rowPtr[3 * x]);
              gsV.push_back(rowPtr[3 * x + 1]);
              rsV.push_back(rowPtr[3 * x + 2]);
            }
          }
          if (rsV.size() < 8) {
            // Fallback: sample border ring around the cell interior.
            for (int x = ix0; x < ix1; x += stepX) {
              const uchar* topP = bgr.ptr<uchar>(iy0);
              const uchar* botP = bgr.ptr<uchar>(iy1 - 1);
              bsV.push_back(topP[3 * x]); gsV.push_back(topP[3 * x + 1]); rsV.push_back(topP[3 * x + 2]);
              bsV.push_back(botP[3 * x]); gsV.push_back(botP[3 * x + 1]); rsV.push_back(botP[3 * x + 2]);
            }
          }
          if (rsV.size() >= 6) {
            std::sort(rsV.begin(), rsV.end());
            std::sort(gsV.begin(), gsV.end());
            std::sort(bsV.begin(), bsV.end());
            bgR = rsV[rsV.size() / 2];
            bgG = gsV[gsV.size() / 2];
            bgB = bsV[bsV.size() / 2];
            const int minC = std::min({bgR, bgG, bgB});
            const int maxC = std::max({bgR, bgG, bgB});
            const int sat = maxC - minC;
            const int distFromWhite = (255 - bgR) + (255 - bgG) + (255 - bgB);
            if ((distFromWhite >= 36 && minC <= 238) || (sat >= 16 && minC <= 242)) {
              st.hasFill = true;
              st.fillRgb = quantRgb(bgR, bgG, bgB);
            }
          }
        }

        // 3) Foreground ink color & stroke density (for colored text & bold inference).
        if (!result.grid[static_cast<size_t>(r)][static_cast<size_t>(c)].empty() &&
            txtMaxX > txtMinX && txtMaxY > txtMinY) {
          const int tx0 = std::clamp(static_cast<int>(std::floor(txtMinX)), cx0, cx1 - 1);
          const int tx1 = std::clamp(static_cast<int>(std::ceil(txtMaxX)), tx0 + 1, cx1);
          const int ty0 = std::clamp(static_cast<int>(std::floor(txtMinY)), cy0, cy1 - 1);
          const int ty1 = std::clamp(static_cast<int>(std::ceil(txtMaxY)), ty0 + 1, cy1);
          const int bgLuma = (bgR * 299 + bgG * 587 + bgB * 114) / 1000;
          long long inkR = 0, inkG = 0, inkB = 0;
          int inkCnt = 0, totCnt = 0;
          const int stepY = std::max(1, (ty1 - ty0) / 12);
          const int stepX = std::max(1, (tx1 - tx0) / 24);
          for (int y = ty0; y < ty1; y += stepY) {
            const uchar* rowPtr = bgr.ptr<uchar>(y);
            for (int x = tx0; x < tx1; x += stepX) {
              ++totCnt;
              const int pb = rowPtr[3 * x], pg = rowPtr[3 * x + 1], pr = rowPtr[3 * x + 2];
              const int dist = std::abs(pr - bgR) + std::abs(pg - bgG) + std::abs(pb - bgB);
              if (dist >= 110) {
                inkR += pr;
                inkG += pg;
                inkB += pb;
                ++inkCnt;
              }
            }
          }
          if (inkCnt >= 6 && totCnt > 0) {
            const int mR = static_cast<int>(inkR / inkCnt);
            const int mG = static_cast<int>(inkG / inkCnt);
            const int mB = static_cast<int>(inkB / inkCnt);
            const int inkLuma = (mR * 299 + mG * 587 + mB * 114) / 1000;
            const bool lightOnDark = (bgLuma < 125 && inkLuma > 180);
            const bool redInk = (mR - std::max(mG, mB) >= 48 && mR >= 120);
            const bool blueInk = (mB - std::max(mR, mG) >= 48 && mB >= 110);
            const bool greenInk = (mG - std::max(mR, mB) >= 42 && mG >= 95);
            if (lightOnDark) {
              st.hasFontColor = true;
              st.fontRgb = 0xFFFFFFu;
            } else if (redInk || blueInk || greenInk) {
              st.hasFontColor = true;
              st.fontRgb = quantRgb(mR, mG, mB);
            }
            const double density = static_cast<double>(inkCnt) / static_cast<double>(totCnt);
            if (r > 0) inkDensitySamples.push_back(density);
            cellInkDensity.push_back({r, c, density});
          }
        }

        // 4) Per-edge border fidelity (preserves three-line academic / horizontal-only
        //    tables cleanly) + diagonal slash header probe on cell (0,0).
        if (isThreeLineOrWireless) {
          uint8_t bm = 0;
          if (edgeHasRule(cx0, cy0, cx1, cy0, true)) bm |= 0x01u;  // top
          if (edgeHasRule(cx0, cy1 - 1, cx1, cy1 - 1, true)) bm |= 0x04u;  // bottom
          if (edgeHasRule(cx0, cy0, cx0, cy1, false)) bm |= 0x08u;  // left
          if (edgeHasRule(cx1 - 1, cy0, cx1 - 1, cy1, false)) bm |= 0x02u;  // right
          st.hasExplicitBorders = true;
          st.borderMask = bm;
        } else {
          st.hasExplicitBorders = true;
          st.borderMask = 0x0Fu;
        }

        // Diagonal slash header detection on top-left header cell (0, 0).
        if (r == 0 && c == 0 && cw >= 32 && ch >= 22) {
          const int steps = std::min(cw, ch);
          int diagHits = 0;
          const int thresh = std::min(190, pageBgLuma - 35);
          for (int k = 3; k < steps - 3; ++k) {
            const double t = static_cast<double>(k) / static_cast<double>(steps);
            const int x = cx0 + static_cast<int>(std::lround(t * (cw - 1)));
            const int y = cy0 + static_cast<int>(std::lround(t * (ch - 1)));
            bool dark = false;
            for (int dy = -1; dy <= 1 && !dark; ++dy) {
              for (int dx = -1; dx <= 1 && !dark; ++dx) {
                const int yy = std::clamp(y + dy, 0, imgH - 1);
                const int xx = std::clamp(x + dx, 0, imgW - 1);
                if (grayVis.at<uchar>(yy, xx) < thresh) dark = true;
              }
            }
            if (dark) ++diagHits;
          }
          if (steps > 8 && diagHits * 100 >= (steps - 6) * 72) {
            st.borderMask |= 0x10u;  // diagonalDown
          }
        }

        result.cellStyles[static_cast<size_t>(r)][static_cast<size_t>(c)] = st;
      }
    }

    // Mark bold cells whose ink density significantly exceeds the body median.
    if (inkDensitySamples.size() >= 6) {
      std::sort(inkDensitySamples.begin(), inkDensitySamples.end());
      const double medDens = inkDensitySamples[inkDensitySamples.size() / 2];
      for (const auto& [rr, cc, dens] : cellInkDensity) {
        if (rr == 0 || (medDens > 0.05 && dens >= medDens * 1.42 && dens >= 0.24)) {
          result.cellStyles[static_cast<size_t>(rr)][static_cast<size_t>(cc)].bold = true;
        }
      }
    }
  }

    result.preprocessMode = applied.modeLabel;
    result.preprocessDetail = applied.modeDetail;
    if (result.engineUsed.empty()) {
      if (dirs.useCloudOcr) {
        result.engineUsed = "百度云端";
        if (result.routeReason.empty()) result.routeReason = "baidu_cloud_ocr";
      } else if (dirs.tableAlgorithm == TableAlgorithm::Auto) {
        result.engineUsed = "自动 → 内置引擎";
        if (result.routeReason.empty()) result.routeReason = "auto_self_clean";
      } else {
        result.engineUsed = "内置引擎";
        if (result.routeReason.empty()) result.routeReason = "self_direct";
      }
    }
    return result;
  };

  auto remapCellBoxesToPage = [&](TableResult& tr, const cv::Rect& cropRc) {
    if (pageBgr.cols <= 0 || pageBgr.rows <= 0 || cropRc.width <= 0 || cropRc.height <= 0) return;
    const float sx = static_cast<float>(cropRc.width) / static_cast<float>(pageBgr.cols);
    const float sy = static_cast<float>(cropRc.height) / static_cast<float>(pageBgr.rows);
    const float ox = static_cast<float>(cropRc.x) / static_cast<float>(pageBgr.cols);
    const float oy = static_cast<float>(cropRc.y) / static_cast<float>(pageBgr.rows);
    for (auto& row : tr.cellBoxes) {
      for (auto& nb : row) {
        if (!nb.valid()) continue;
        nb.x0 = std::clamp(ox + nb.x0 * sx, 0.0f, 1.0f);
        nb.y0 = std::clamp(oy + nb.y0 * sy, 0.0f, 1.0f);
        nb.x1 = std::clamp(ox + nb.x1 * sx, 0.0f, 1.0f);
        nb.y1 = std::clamp(oy + nb.y1 * sy, 0.0f, 1.0f);
      }
    }
  };

  std::vector<TableResult> out;
  if (layoutCrops.size() >= 2) {
    const int nTbl = (int)layoutCrops.size();
    for (int ti = 0; ti < nTbl; ++ti) {
      checkCancel(cancel);
      auto subProg = [&](int pct, const std::wstring& stage) {
        if (!pageProgress) return;
        const int base = 10 + (88 * ti) / nTbl;
        const int span = std::max(1, 88 / nTbl);
        const int mapped = std::clamp(base + (pct * span) / 100, 10, 99);
        pageProgress(mapped, L"表 " + std::to_wstring(ti + 1) + L"/" + std::to_wstring(nTbl) +
                                 L"：" + stage);
      };
      TableResult tr = runSingleTable(layoutCrops[(size_t)ti], false, {}, false, subProg);
      if (!tr.grid.empty()) {
        if ((size_t)ti < layoutCropRects.size()) remapCellBoxesToPage(tr, layoutCropRects[(size_t)ti]);
        tr.sheetName = "Table " + std::to_string((int)out.size() + 1);
        out.push_back(std::move(tr));
      }
    }
    if (out.empty()) {
      out.push_back(runSingleTable(pageBgr, pageGeomPreserved, std::move(pageOrientPolys),
                                   pageHasOrientPolys, pageProgress));
    }
  } else if (layoutCrops.size() == 1) {
    TableResult tr = runSingleTable(layoutCrops[0], false, {}, false, pageProgress);
    if (!layoutCropRects.empty()) remapCellBoxesToPage(tr, layoutCropRects[0]);
    out.push_back(std::move(tr));
  } else {
    out.push_back(runSingleTable(pageBgr, pageGeomPreserved, std::move(pageOrientPolys),
                                 pageHasOrientPolys, pageProgress));
  }

  if (!reuseModels) {
    ocr.reset();
    cls.reset();
    docOri.reset();
    layoutDet.reset();
    wiredLineSeg.reset();
    structure.reset();
    structureDir_.clear();
    cell.reset();
    cellDir_.clear();
  }
  pageReport(100, L"完成");
  return out;
}

TableResult Recognizer::Impl::assembleTableResult(const cv::Mat& bgr,
                                                  const StructResult& structRes,
                                                  const std::vector<Box>& rawCells,
                                                  const std::vector<OcrBox>& ocrBoxes,
                                                  const std::string& tableCls,
                                                  const std::atomic<bool>* cancel,
                                                  int* matchedOcrCount) const {
  TableResult result;
  result.tableCls = tableCls;
  const int imgW = bgr.cols, imgH = bgr.rows;

  // cells_det_results_nms (IoU 0.3). RT-DETR output is already score-ordered.
  std::vector<Box> cells = rawCells;
  {
    int n = (int)cells.size();
    std::vector<char> removed(n, 0);
    std::vector<Box> kept;
    for (int i = 0; i < n; ++i) {
      if (removed[i]) continue;
      kept.push_back(cells[i]);
      double ax1 = cells[i].x1, ay1 = cells[i].y1, ax2 = cells[i].x2, ay2 = cells[i].y2;
      double areaI = (ax2 - ax1) * (ay2 - ay1);
      for (int j = i + 1; j < n; ++j) {
        if (removed[j]) continue;
        double xx1 = std::max(ax1, cells[j].x1);
        double yy1 = std::max(ay1, cells[j].y1);
        double xx2 = std::min(ax2, cells[j].x2);
        double yy2 = std::min(ay2, cells[j].y2);
        double w = std::max(0.0, xx2 - xx1);
        double h = std::max(0.0, yy2 - yy1);
        double inter = w * h;
        double areaJ = (cells[j].x2 - cells[j].x1) * (cells[j].y2 - cells[j].y1);
        double ovr = inter / (areaI + areaJ - inter);
        if (ovr > 0.3) removed[j] = 1;
      }
    }
    cells = kept;
  }

  // Suppress spurious multi-cell container boxes (e.g. a full-row or section box emitted
  // alongside the individual cells inside it). Standard IoU-NMS (IoU > 0.3) misses these
  // because IoU(inner, container) <= 1/k <= 0.3; a valid table partitions 2D space into
  // disjoint cells, so a box that encloses >= 2 mutually disjoint smaller boxes is redundant.
  if (cells.size() >= 4) {
    const int n = (int)cells.size();
    std::vector<double> areas((size_t)n);
    for (int i = 0; i < n; ++i)
      areas[(size_t)i] = std::max(0.0, (cells[i].x2 - cells[i].x1) * (cells[i].y2 - cells[i].y1));
    std::vector<char> isContainer((size_t)n, 0);
    for (int i = 0; i < n; ++i) {
      if (areas[(size_t)i] <= 0.0) continue;
      std::vector<int> inside;
      for (int j = 0; j < n; ++j) {
        if (i == j || areas[(size_t)j] <= 0.0) continue;
        if (areas[(size_t)j] >= areas[(size_t)i] * 0.65) continue;
        const double ix1 = std::max(cells[i].x1, cells[j].x1);
        const double iy1 = std::max(cells[i].y1, cells[j].y1);
        const double ix2 = std::min(cells[i].x2, cells[j].x2);
        const double iy2 = std::min(cells[i].y2, cells[j].y2);
        const double inter = std::max(0.0, ix2 - ix1) * std::max(0.0, iy2 - iy1);
        if (inter / areas[(size_t)j] >= 0.75) inside.push_back(j);
      }
      if (inside.size() < 2) continue;
      // Count mutually disjoint inner cells and their combined area.
      std::vector<int> disjoint;
      double innerArea = 0.0;
      for (int j : inside) {
        bool overlaps = false;
        for (int k : disjoint) {
          const double ix1 = std::max(cells[j].x1, cells[k].x1);
          const double iy1 = std::max(cells[j].y1, cells[k].y1);
          const double ix2 = std::min(cells[j].x2, cells[k].x2);
          const double iy2 = std::min(cells[j].y2, cells[k].y2);
          const double inter = std::max(0.0, ix2 - ix1) * std::max(0.0, iy2 - iy1);
          const double uni = areas[(size_t)j] + areas[(size_t)k] - inter;
          if (uni > 0.0 && inter / uni > 0.25) {
            overlaps = true;
            break;
          }
        }
        if (!overlaps) {
          disjoint.push_back(j);
          innerArea += areas[(size_t)j];
        }
      }
      if (disjoint.size() >= 2 && innerArea >= areas[(size_t)i] * 0.35) {
        isContainer[(size_t)i] = 1;
      }
    }
    std::vector<Box> filtered;
    filtered.reserve(cells.size());
    for (int i = 0; i < n; ++i)
      if (!isContainer[(size_t)i]) filtered.push_back(cells[i]);
    if (filtered.size() >= 2) cells = std::move(filtered);
  }

  // get_region_ocr_det_boxes: OCR boxes fully inside the table box, relative to it.
  std::vector<CellBox> ocrRel;
  {
    double xminT = 0.0, yminT = 0.0;
    double xmaxT = (double)imgW - 1, ymaxT = (double)imgH - 1;
    for (const auto& ob : ocrBoxes) {
      if (ob.rect.x1 >= xminT && ob.rect.y1 >= yminT && ob.rect.x2 <= xmaxT &&
          ob.rect.y2 <= ymaxT)
        ocrRel.push_back({ob.rect.x1 - xminT, ob.rect.y1 - yminT, ob.rect.x2 - xminT,
                          ob.rect.y2 - yminT});
    }
  }

  std::vector<CellBox> cellBoxes;
  for (const auto& c : cells) cellBoxes.push_back({c.x1, c.y1, c.x2, c.y2});
  std::vector<CellBox> finalCells =
      cellsDetResultsReprocessing(cellBoxes, ocrRel, (int)structRes.bbox.size());
  checkCancel(cancel);

  std::vector<CellBox> sortedCells;
  std::vector<int> detRowFlag;
  sortTableCellsBoxes(finalCells, &sortedCells, &detRowFlag);
  std::vector<int> rowStartIndex = findRowStartIndex(structRes.structure);
  std::vector<int> tableCellsFlag = mapAndGetMax(detRowFlag, rowStartIndex);
  tableCellsFlag.push_back((int)sortedCells.size());
  rowStartIndex.push_back((int)sortedCells.size());

  // The cell detector sometimes returns a spurious extra row outside the table (the
  // border band below the last row, or a fragment above the title). Row grouping then
  // has one more row than the structure tokens, so mapAndGetMax pushes a whole extra
  // row's cells into the last token row and that row's text is lost — on this sales
  // table it dropped "5 / 蓝牙耳机 / 199.00 / 30 / 5970.00" and glued its "5" into the
  // row above. When the token grid is rectangular and the detected rows reduce to
  // exactly one per token row after dropping those whose centre lies outside the
  // table's y extent, pair them 1:1 instead of letting mapAndGetMax realign them.
  std::vector<int> rowWidths = structureRowWidths(structRes.structure);
  int structRows = (int)rowWidths.size();
  int structCols = rowWidths.empty() ? 0 : rowWidths.front();
  bool rectangular = structureIsRectangular(structRes.structure);
  std::vector<CellBox> structCells;
  if (!structRes.bbox.empty())
    for (const auto& q : structRes.bbox) structCells.push_back(quadBounds(q));
  bool merged = rectangular && structRows > 1 &&
                (int)structCells.size() == structRows * structCols &&
                detectorMergedCells(finalCells, structCells, structRows, structCols);
  if (rectangular && !merged && structRows > 1 &&
      structRows == (int)rowStartIndex.size() - 1 &&
      (int)detRowFlag.size() - 1 != structRows) {
    double yMin = 1e18, yMax = -1e18;
    for (const auto& b : structCells) {
      yMin = std::min(yMin, b.y1);
      yMax = std::max(yMax, b.y2);
    }
    std::vector<CellBox> kept;
    std::vector<int> strictFlag{0};
    for (int r = 0; r + 1 < (int)detRowFlag.size(); ++r) {
      int b = detRowFlag[r], e = detRowFlag[r + 1];
      if (b >= e) continue;
      double cy = 0.0;
      for (int i = b; i < e; ++i) cy += (sortedCells[i].y1 + sortedCells[i].y2) * 0.5;
      cy /= (e - b);
      if (cy < yMin || cy > yMax) continue;  // detected row outside the table
      kept.insert(kept.end(), sortedCells.begin() + b, sortedCells.begin() + e);
      strictFlag.push_back((int)kept.size());
    }
    if ((int)strictFlag.size() - 1 == structRows) {
      sortedCells = std::move(kept);
      tableCellsFlag = std::move(strictFlag);
      rowStartIndex.back() = (int)sortedCells.size();
    }
  }

  std::vector<CellBox> ocrBoxesForMatch;
  std::vector<std::string> ocrTexts;
  for (const auto& ob : ocrBoxes) {
    ocrBoxesForMatch.push_back({ob.rect.x1, ob.rect.y1, ob.rect.x2, ob.rect.y2});
    ocrTexts.push_back(ob.text);
  }
  auto matched = matchTableAndOcr(sortedCells, ocrBoxesForMatch, tableCellsFlag, tableCellsFlag);
  std::string predHtml = getHtmlResult(matched, ocrTexts, structRes.structure, rowStartIndex);

  if (matchedOcrCount) {
    std::vector<char> seen(ocrBoxes.size(), 0);
    int count = 0;
    for (const auto& rowMatched : matched)
      for (const auto& entry : rowMatched)
        for (int idx : entry.second)
          if (idx >= 0 && idx < (int)seen.size() && !seen[(size_t)idx] &&
              !ocrBoxes[(size_t)idx].text.empty()) {
            seen[(size_t)idx] = 1;
            ++count;
          }
    *matchedOcrCount = count;
  }

  result.html = predHtml;

  // Measure the geometry from the structure model's own token stream, before the
  // empty-row cleanup below renumbers rows.
  deriveGeometry(structRes.structure, structRes.bbox, &result.colPx, &result.rowPx);

  // Drop the leading/trailing empty rows SLANet_plus predicts. Each is a whole <tr>, so
  // every later row shifts up; the same indices trim the measured row heights. The
  // pattern is matched literally (colspan=7, the SLANet_plus layout) to stay aligned
  // with PaddleX, which also leaves a shorter all-empty row in place.
  const std::string emptyRow = "<tr><td colspan=\"7\"></td></tr>";
  std::vector<int> droppedRows;
  for (size_t p = predHtml.find(emptyRow); p != std::string::npos;) {
    int row = 0;
    for (size_t q = predHtml.find("<tr"); q != std::string::npos && q < p;
         q = predHtml.find("<tr", q + 1))
      ++row;
    droppedRows.push_back(row);
    predHtml.erase(p, emptyRow.size());
    p = predHtml.find(emptyRow, p);
  }

  result.grid = htmlToGrid(predHtml, &result.spans);
  for (auto it = droppedRows.rbegin(); it != droppedRows.rend(); ++it)
    if (*it >= 0 && *it < (int)result.rowPx.size())
      result.rowPx.erase(result.rowPx.begin() + *it);

  // SLANet sometimes under-predicts a rowspan, which makes one row narrower than the
  // rest and shifts its cells left. The detected boxes do not have that defect, so
  // rebuild the grid from them when the token structure does not add up.
  if (!structureIsRectangular(structRes.structure)) {
    std::vector<std::vector<std::string>> geoGrid;
    std::vector<std::vector<CellSpan>> geoSpans;
    int rows = (int)result.rowPx.size(), cols = (int)result.colPx.size();
    if (buildGeometryGrid(finalCells, ocrBoxes, rows, cols, &geoGrid, &geoSpans)) {
      result.grid = std::move(geoGrid);
      result.spans = std::move(geoSpans);
    }
  } else if (droppedRows.empty() && merged) {
    // The opposite failure: the cell detector merges two stacked cells into one tall
    // box (seen on a 6x4 file list, where the detector's last-column box spanned rows 1
    // and 2). Both rows' text then matches that one box and lands in a single cell.
    // When the token stream is rectangular and every token is one 1x1 cell, the
    // structure model's per-token boxes are a clean rows x cols grid to fall back on.
    std::vector<std::vector<std::string>> geoGrid;
    std::vector<std::vector<CellSpan>> geoSpans;
    if (buildGeometryGrid(structCells, ocrBoxes, structRows, structCols, &geoGrid, &geoSpans)) {
      result.grid = std::move(geoGrid);
      result.spans = std::move(geoSpans);
    }
  }

  // Pre-truncation RT-DETR geometry recovery: when SLANet under-predicts rows or columns,
  // cellsDetResultsReprocessing truncates/merges cellBoxes down to htmlBoxes, dropping a
  // real row's text or concatenating adjacent columns. When the raw detector boxes cleanly
  // tile more rows or columns and recover strictly more separated cells/text, adopt them.
  {
    const int curRows = (int)result.grid.size();
    const int curCols = result.grid.empty() ? 0 : (int)result.grid[0].size();
    if (cellBoxes.size() >= 6 && curRows >= 2 && curCols >= 2) {
      std::vector<CellBox> rawSorted;
      std::vector<int> rawFlag;
      sortTableCellsBoxes(cellBoxes, &rawSorted, &rawFlag);
      int detPopRows = 0;
      std::vector<int> multiRowWidths;
      for (int r = 0; r + 1 < (int)rawFlag.size(); ++r) {
        const int b = rawFlag[r], e = rawFlag[r + 1];
        if (b >= e) continue;
        bool hasOcr = false;
        for (int i = b; i < e && !hasOcr; ++i) {
          for (const auto& ob : ocrBoxes) {
            if (ob.text.empty()) continue;
            if (computeInter(rawSorted[(size_t)i],
                             {ob.rect.x1, ob.rect.y1, ob.rect.x2, ob.rect.y2}) > 0.5) {
              hasOcr = true;
              break;
            }
          }
        }
        if (hasOcr) {
          ++detPopRows;
          if (e - b >= 2) multiRowWidths.push_back(e - b);
        }
      }
      int detCols = curCols;
      if (!multiRowWidths.empty()) {
        std::sort(multiRowWidths.begin(), multiRowWidths.end());
        detCols = multiRowWidths[(multiRowWidths.size() * 3) / 4];
      }
      // Only recover a modest under-prediction (up to two extra rows/columns). A large
      // jump means the structure model and detector disagree about the table's layout;
      // adopting the detector grid there reflows correctly separated columns and shifts
      // cell text, which is far worse than the mild truncation this path repairs.
      const bool moreRows = detPopRows > curRows && detPopRows <= curRows + 2;
      const bool moreCols = detCols > curCols && detCols >= 3 && detCols <= curCols + 2;
      // Embedded-table case: SLANet counts surrounding prose lines as extra rows while
      // RT-DETR isolates the embedded table with strictly more columns (detPopRows < curRows
      // && moreCols). Verify that OCR lines outside cellBoxes' vertical span are prose-like
      // (<= 2 boxes per row) rather than missed multi-column table rows.
      bool embeddedTableOnly = false;
      int inBoxChars = 0;
      if (!moreRows && moreCols && detPopRows >= 3 && detPopRows < curRows) {
        double detX0 = 1e18, detY0 = 1e18, detX1 = -1e18, detY1 = -1e18;
        for (const auto& cb : cellBoxes) {
          detX0 = std::min(detX0, cb.x1);
          detY0 = std::min(detY0, cb.y1);
          detX1 = std::max(detX1, cb.x2);
          detY1 = std::max(detY1, cb.y2);
        }
        std::vector<double> outY;
        std::vector<double> outH;
        for (const auto& ob : ocrBoxes) {
          if (ob.text.empty()) continue;
          const double cx = 0.5 * (ob.rect.x1 + ob.rect.x2);
          const double cy = 0.5 * (ob.rect.y1 + ob.rect.y2);
          if (cx >= detX0 - 6.0 && cx <= detX1 + 6.0 &&
              cy >= detY0 - 6.0 && cy <= detY1 + 6.0) {
            inBoxChars += (int)ob.text.size();
          } else if (cy < detY0 - 6.0 || cy > detY1 + 6.0) {
            outY.push_back(cy);
            outH.push_back(std::max(1.0, ob.rect.y2 - ob.rect.y1));
          }
        }
        if (!outY.empty() && inBoxChars >= 20) {
          std::sort(outY.begin(), outY.end());
          std::sort(outH.begin(), outH.end());
          const double tol = std::max(6.0, outH[outH.size() / 2] * 0.7);
          int maxBoxesInOutRow = 1, curRun = 1;
          for (size_t i = 1; i < outY.size(); ++i) {
            if (outY[i] - outY[i - 1] <= tol) {
              ++curRun;
              maxBoxesInOutRow = std::max(maxBoxesInOutRow, curRun);
            } else {
              curRun = 1;
            }
          }
          if (maxBoxesInOutRow <= 2) {
            embeddedTableOnly = true;
          }
        }
      }
      if (moreRows || moreCols) {
        int curNonEmpty = 0, curChars = 0;
        for (const auto& row : result.grid) {
          for (const auto& c : row) {
            if (!c.empty()) {
              ++curNonEmpty;
              curChars += (int)c.size();
            }
          }
        }
        const int tryRows = (moreRows || embeddedTableOnly) ? detPopRows : curRows;
        const int tryCols = moreCols ? detCols : curCols;
        std::vector<std::vector<std::string>> geoGrid;
        std::vector<std::vector<CellSpan>> geoSpans;
        if (buildGeometryGrid(cellBoxes, ocrBoxes, tryRows, tryCols, &geoGrid, &geoSpans)) {
          int geoNonEmpty = 0, geoChars = 0, geoRowsWiderThanCur = 0;
          for (const auto& row : geoGrid) {
            int rowNonEmpty = 0;
            for (const auto& c : row) {
              if (!c.empty()) {
                ++geoNonEmpty;
                ++rowNonEmpty;
                geoChars += (int)c.size();
              }
            }
            if (rowNonEmpty > curCols) ++geoRowsWiderThanCur;
          }
          bool accept = false;
          if (embeddedTableOnly) {
            accept = (geoChars >= (int)(inBoxChars * 0.98)) && (geoRowsWiderThanCur >= 2);
          } else {
            const bool preservesText = geoChars >= (int)(curChars * 0.98);
            const bool recoversChars = geoChars >= curChars + 6 && geoNonEmpty >= curNonEmpty;
            bool recoversCells = geoNonEmpty >= curNonEmpty + 2;
            // When adding rows without recovering new text, reject if the extra rows are
            // sparse continuation rows (splitting wrapped multi-line headers/cells).
            if (recoversCells && !recoversChars && moreRows && !moreCols) {
              auto countSparse = [](const std::vector<std::vector<std::string>>& g, int cols) {
                const int sparseMax = std::max(1, cols / 3);
                int cnt = 0;
                for (const auto& row : g) {
                  int ne = 0;
                  for (const auto& c : row) if (!c.empty()) ++ne;
                  if (ne > 0 && ne <= sparseMax) ++cnt;
                }
                return cnt;
              };
              if (countSparse(geoGrid, tryCols) > countSparse(result.grid, curCols)) {
                recoversCells = false;
              }
            }
            accept = preservesText && (recoversCells || recoversChars);
          }
          if (accept) {
            result.grid = std::move(geoGrid);
            result.spans = std::move(geoSpans);
            if (matchedOcrCount) {
              *matchedOcrCount = std::max(*matchedOcrCount, geoNonEmpty);
            }
          }
        }
      }
    }
  }

  // SLANet direct-box recovery: when RT-DETR cell detection misses empty columns or
  // merges stacked rows, mapAndGetMax shifts rows and leaves blank rows or dropped text.
  // Compare against direct SLANet_plus token-box matching (<1 ms, zero extra inference):
  // - On any table with all-empty rows (including wired tables where RT-DETR missed a
  //   header/body row), allow strictly recovering more non-empty rows.
  // - On borderless or horizontal-rule tables (lacking a closed wired grid), also allow
  //   recovering strictly more cells or dropped text.
  if (!structRes.structure.empty() && !structRes.bboxFloat.empty() && !ocrBoxes.empty()) {
    auto measureGrid = [](const std::vector<std::vector<std::string>>& g,
                          int* nonEmptyRows, int* nonEmptyCells, int* chars) {
      int nr = 0, nc = 0, ch = 0;
      for (const auto& row : g) {
        bool rowHas = false;
        for (const auto& cell : row) {
          if (!cell.empty()) {
            ++nc;
            ch += (int)cell.size();
            rowHas = true;
          }
        }
        if (rowHas) ++nr;
      }
      *nonEmptyRows = nr;
      *nonEmptyCells = nc;
      *chars = ch;
    };
    int curNR = 0, curNC = 0, curCh = 0;
    measureGrid(result.grid, &curNR, &curNC, &curCh);
    const bool hasBlankRow = curNR < (int)result.grid.size();
    const bool nonClosedWired = (tableCls == "wireless_table") || !hasStrongWiredGrid(bgr);
    if (hasBlankRow || nonClosedWired) {
      const std::vector<mineru::OcrItem> ocrItems =
          mineru::buildOcrItems(ocrBoxes, imgH, imgW);
      const mineru::PaddleTableOutput slaOut = mineru::runPaddleTableMatch(
          structRes.structure, structRes.bboxFloat, ocrItems, /*filterOcrResult=*/true);
      if (!slaOut.predHtml.empty()) {
        TableResult slaDirect = mineru::buildTableResultFromHtml(
            slaOut.predHtml, slaOut.logicPoints, slaOut.cellBboxes, tableCls);
        int slaNR = 0, slaNC = 0, slaCh = 0;
        measureGrid(slaDirect.grid, &slaNR, &slaNC, &slaCh);
        const bool keepsText = slaCh >= (int)(curCh * 0.98);
        const bool keepsTextForRowRecovery = slaCh >= (int)(curCh * 0.95);
        const bool moreRows =
            slaNR > curNR && slaNC >= curNC && keepsTextForRowRecovery;
        const bool moreText = (tableCls == "wireless_table") && slaCh >= curCh + 4 && slaNR >= curNR;
        const bool moreCells = nonClosedWired && keepsText && slaNR >= curNR && slaNC >= curNC + 2;
        if (!slaDirect.grid.empty() && (moreRows || moreText || moreCells)) {
          result = std::move(slaDirect);
          if (matchedOcrCount) {
            int totalOcrChars = 0, nonEmptyOcr = 0;
            for (const auto& ob : ocrBoxes) {
              if (!ob.text.empty()) {
                ++nonEmptyOcr;
                totalOcrChars += (int)ob.text.size();
              }
            }
            const int estMatched =
                totalOcrChars > 0
                    ? (int)std::lround((double)nonEmptyOcr *
                                       std::min(1.0, (double)slaCh / (double)totalOcrChars))
                    : slaNC;
            *matchedOcrCount = std::max(*matchedOcrCount, estMatched);
          }
        }
      }
    }
  }

  // pred_html drops a <td> whose cell matched no OCR text, so in rare cases the grid is
  // narrower than the token stream. The measured widths would then be off by one column;
  // fall back to text-derived sizing rather than misalign the sheet.
  int gridCols = result.grid.empty() ? 0 : (int)result.grid[0].size();
  if ((int)result.colPx.size() != gridCols ||
      (int)result.rowPx.size() != (int)result.grid.size()) {
    result.colPx.clear();
    result.rowPx.clear();
  }
  return result;
}

bool Recognizer::Impl::runStructureOnStrip(const cv::Mat& stripBgr,
                                           const std::vector<OcrBox>& fullOcr, int xLeft,
                                           int xRight, const std::atomic<bool>* cancel,
                                           TableResult* out) const {
  const std::string& wantStructDir = dirs.structure;
  if (!structure || structureDir_ != wantStructDir) {
    StageTimer lt("load_struct");
    structure.reset();
    structure = std::make_unique<StructModel>(wantStructDir, engineOpts.structure);
    structureDir_ = wantStructDir;
  }
  if (!cell || cellDir_ != dirs.wiredCell) {
    if (provision) {
      std::string error;
      if (!provision(dirs.wiredCell, error)) return false;
    }
    StageTimer lt("load_cell");
    cell = std::make_unique<CellDetModel>(dirs.wiredCell, engineOpts.cell);
    cellDir_ = dirs.wiredCell;
  }
  const int stripW = stripBgr.cols, stripH = stripBgr.rows;
  // Reuse the whole-image OCR boxes whose centre falls inside this strip, shifted into
  // strip coordinates. No detection or recognition runs here.
  std::vector<OcrBox> stripOcr;
  stripOcr.reserve(fullOcr.size());
  for (const auto& b : fullOcr) {
    const double cx = (b.rect.x1 + b.rect.x2) * 0.5;
    if (cx < (double)xLeft || cx >= (double)xRight) continue;
    OcrBox nb = b;
    nb.rect.x1 = std::clamp(b.rect.x1 - xLeft, 0.0, (double)stripW);
    nb.rect.x2 = std::clamp(b.rect.x2 - xLeft, 0.0, (double)stripW);
    nb.rect.y1 = std::clamp(b.rect.y1, 0.0, (double)stripH);
    nb.rect.y2 = std::clamp(b.rect.y2, 0.0, (double)stripH);
    for (auto& p : nb.poly) p.x -= xLeft;
    stripOcr.push_back(std::move(nb));
  }

  StructResult structRes = structure->run(stripBgr);
  checkCancel(cancel);
  std::vector<Box> rawCells = cell->detect(stripBgr, 0.3);
  checkCancel(cancel);
  *out = assembleTableResult(stripBgr, structRes, rawCells, stripOcr, "wired_table", cancel,
                             nullptr);
  return !out->grid.empty() && !out->grid[0].empty();
}

bool Recognizer::Impl::runStructureOnRowStrip(const cv::Mat& stripBgr,
                                              const std::vector<OcrBox>& fullOcr, int yTop,
                                              int yBottom, const std::string& tableCls,
                                              const std::atomic<bool>* cancel,
                                              TableResult* out) const {
  const std::string& wantStructDir = resolvePrimaryStructureDir(tableCls);
  if (!structure || structureDir_ != wantStructDir) {
    StageTimer lt("load_struct");
    structure.reset();
    structure = std::make_unique<StructModel>(wantStructDir, engineOpts.structure);
    structureDir_ = wantStructDir;
  }
  const std::string& wantCellDir =
      (tableCls == "wireless_table") ? dirs.wirelessCell : dirs.wiredCell;
  if (!cell || cellDir_ != wantCellDir) {
    if (provision) {
      std::string error;
      if (!provision(wantCellDir, error)) return false;
    }
    StageTimer lt("load_cell");
    cell = std::make_unique<CellDetModel>(wantCellDir, engineOpts.cell);
    cellDir_ = wantCellDir;
  }
  const int stripW = stripBgr.cols, stripH = stripBgr.rows;
  std::vector<OcrBox> stripOcr;
  stripOcr.reserve(fullOcr.size());
  for (const auto& b : fullOcr) {
    const double cy = (b.rect.y1 + b.rect.y2) * 0.5;
    if (cy < (double)yTop || cy >= (double)yBottom) continue;
    OcrBox nb = b;
    nb.rect.x1 = std::clamp(b.rect.x1, 0.0, (double)stripW);
    nb.rect.x2 = std::clamp(b.rect.x2, 0.0, (double)stripW);
    nb.rect.y1 = std::clamp(b.rect.y1 - yTop, 0.0, (double)stripH);
    nb.rect.y2 = std::clamp(b.rect.y2 - yTop, 0.0, (double)stripH);
    for (auto& p : nb.poly) p.y -= yTop;
    stripOcr.push_back(std::move(nb));
  }

  StructResult structRes = structure->run(stripBgr);
  checkCancel(cancel);
  std::vector<Box> rawCells = cell->detect(stripBgr, 0.3);
  checkCancel(cancel);
  *out = assembleTableResult(stripBgr, structRes, rawCells, stripOcr, tableCls, cancel, nullptr);
  return !out->grid.empty() && !out->grid[0].empty();
}

// ---------------------------------------------------------------------------
// Structure from cell geometry
// ---------------------------------------------------------------------------
// SLANet occasionally under-predicts rowspan/colspan (a merged cell is emitted as a
// plain <td>), which shifts every following cell in that row to the left. The cell
// detector's boxes do not have that problem: a merged cell is simply one big box.
//
// buildGeometryGrid rebuilds the grid from those boxes. The row/column counts still come
// from the structure tokens (they are reliable), and the detected edges are snapped to
// exactly that many lines so a noisy edge cannot add or drop a row.
namespace {

// Clusters nearby edge values, then merges/splits the closest gaps until exactly
// `target` lines remain.
inline std::vector<double> fitGridLines(std::vector<double> vals, int target) {
  std::sort(vals.begin(), vals.end());
  std::vector<double> lines;
  for (double v : vals) {
    if (lines.empty() || v - lines.back() > 5.0) lines.push_back(v);
    else lines.back() = (lines.back() + v) * 0.5;
  }
  while ((int)lines.size() > target && lines.size() > 1) {
    size_t i = 0;
    for (size_t k = 1; k + 1 < lines.size(); ++k)
      if (lines[k + 1] - lines[k] < lines[i + 1] - lines[i]) i = k;
    lines[i] = (lines[i] + lines[i + 1]) * 0.5;
    lines.erase(lines.begin() + i + 1);
  }
  while ((int)lines.size() < target) {
    size_t i = 0;
    for (size_t k = 1; k + 1 < lines.size(); ++k)
      if (lines[k + 1] - lines[k] > lines[i + 1] - lines[i]) i = k;
    lines.insert(lines.begin() + i + 1, (lines[i] + lines[i + 1]) * 0.5);
  }
  return lines;
}

inline int nearestLine(const std::vector<double>& lines, double v) {
  int best = 0;
  for (int i = 1; i < (int)lines.size(); ++i)
    if (std::abs(lines[i] - v) < std::abs(lines[best] - v)) best = i;
  return best;
}

// Fills `grid` / `spans` from the detected cell boxes. Returns false when the boxes do
// not tile the grid cleanly enough to trust.
inline bool buildGeometryGrid(const std::vector<CellBox>& cells, const std::vector<OcrBox>& ocr,
                              int rows, int cols, std::vector<std::vector<std::string>>* grid,
                              std::vector<std::vector<CellSpan>>* spans) {
  if (rows <= 0 || cols <= 0 || cells.empty()) return false;
  std::vector<double> xs, ys;
  for (const auto& c : cells) {
    xs.push_back(c.x1);
    xs.push_back(c.x2);
    ys.push_back(c.y1);
    ys.push_back(c.y2);
  }
  std::vector<double> xl = fitGridLines(xs, cols + 1);
  std::vector<double> yl = fitGridLines(ys, rows + 1);
  if (xl.size() != (size_t)cols + 1 || yl.size() != (size_t)rows + 1) return false;

  // Assign every box to the grid range it covers. The detector is score-ordered, so the
  // first box to claim a cell wins and duplicates are ignored.
  std::vector<std::vector<int>> owner(rows, std::vector<int>(cols, -1));
  std::vector<std::vector<int>> ranges;
  for (int i = 0; i < (int)cells.size(); ++i) {
    int c1 = nearestLine(xl, cells[i].x1), c2 = nearestLine(xl, cells[i].x2);
    int r1 = nearestLine(yl, cells[i].y1), r2 = nearestLine(yl, cells[i].y2);
    if (c2 <= c1 || r2 <= r1 || c1 >= cols || r1 >= rows) continue;
    ranges.push_back({r1, c1, r2, c2});
    for (int r = r1; r < r2; ++r)
      for (int c = c1; c < c2; ++c)
        if (owner[r][c] < 0) owner[r][c] = (int)ranges.size() - 1;
  }

  int covered = 0;
  for (int r = 0; r < rows; ++r)
    for (int c = 0; c < cols; ++c) covered += owner[r][c] >= 0;
  if (covered < rows * cols * 9 / 10) return false;  // leave holes to the caller

  grid->assign(rows, std::vector<std::string>(cols));
  spans->assign(rows, std::vector<CellSpan>(cols));
  std::vector<std::vector<int>> anchorHits((size_t)rows * (size_t)cols);
  std::vector<char> ocrClaimed(ocr.size(), 0);
  struct AnchorInfo { int r, c; CellBox rect; };
  std::vector<AnchorInfo> anchors;
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < cols; ++c) {
      int id = owner[r][c];
      if (id < 0) continue;
      const auto& rg = ranges[id];
      if (rg[0] != r || rg[1] != c) continue;  // covered by an anchor drawn elsewhere
      CellSpan& s = (*spans)[r][c];
      s.rowspan = rg[2] - rg[0];
      s.colspan = rg[3] - rg[1];
      for (int rr = r; rr < rg[2]; ++rr)
        for (int cc = c; cc < rg[3]; ++cc) {
          if (rr == r && cc == c) continue;
          (*spans)[rr][cc].anchorRow = r;
          (*spans)[rr][cc].anchorCol = c;
        }
      CellBox cellRect{xl[rg[1]], yl[rg[0]], xl[rg[3]], yl[rg[2]]};
      anchors.push_back({r, c, cellRect});
      for (int k = 0; k < (int)ocr.size(); ++k) {
        if (computeInter(cellRect, {ocr[k].rect.x1, ocr[k].rect.y1, ocr[k].rect.x2,
                                    ocr[k].rect.y2}) <= 0.7)
          continue;
        anchorHits[(size_t)r * (size_t)cols + (size_t)c].push_back(k);
        ocrClaimed[(size_t)k] = 1;
      }
    }
  }
  // Center-point fallback for OCR boxes slightly straddling a snapped grid line,
  // mirroring matchTableAndOcr so narrow digits/words inside the table are not dropped.
  for (int k = 0; k < (int)ocr.size(); ++k) {
    if (ocrClaimed[(size_t)k] || ocr[k].text.empty()) continue;
    const double cx = (ocr[k].rect.x1 + ocr[k].rect.x2) * 0.5;
    const double cy = (ocr[k].rect.y1 + ocr[k].rect.y2) * 0.5;
    int bestA = -1;
    double bestScore = 0.0;
    for (size_t ai = 0; ai < anchors.size(); ++ai) {
      const CellBox& tb = anchors[ai].rect;
      const bool centerIn = (cx >= tb.x1 && cx <= tb.x2 && cy >= tb.y1 && cy <= tb.y2);
      const double cov = computeInter(tb, {ocr[k].rect.x1, ocr[k].rect.y1, ocr[k].rect.x2,
                                           ocr[k].rect.y2});
      // A tiny sliver that merely has its centre inside the cell is detector noise, not a
      // character straddling a line: require at least about half the box to be covered.
      if (centerIn ? cov <= 0.45 : cov <= 0.35) continue;
      const double score = (centerIn ? 1.0 : 0.0) + cov;
      if (score > bestScore) {
        bestScore = score;
        bestA = (int)ai;
      }
    }
    if (bestA >= 0) {
      const auto& a = anchors[(size_t)bestA];
      anchorHits[(size_t)a.r * (size_t)cols + (size_t)a.c].push_back(k);
      ocrClaimed[(size_t)k] = 1;
    }
  }
  for (const auto& a : anchors) {
    auto& hitIdx = anchorHits[(size_t)a.r * (size_t)cols + (size_t)a.c];
    if (hitIdx.empty()) continue;
    std::stable_sort(hitIdx.begin(), hitIdx.end(), [&](int p, int q) {
      if (ocr[p].rect.y1 != ocr[q].rect.y1) return ocr[p].rect.y1 < ocr[q].rect.y1;
      return ocr[p].rect.x1 < ocr[q].rect.x1;
    });
    std::string text;
    for (int k : hitIdx) {
      if (!text.empty() && !ocr[k].text.empty()) text += " ";
      text += ocr[k].text;
    }
    (*grid)[a.r][a.c] = text;
  }
  return true;
}

// Number of grid columns each <tr> occupies. A rowspan that was missed makes its row
// one column short, which is exactly the misalignment buildGeometryGrid repairs.
inline std::vector<int> structureRowWidths(const std::vector<std::string>& structure) {
  std::vector<int> rowWidth;
  int col = 0, row = 0;
  std::vector<std::vector<bool>> occupied;
  int rowspan = 1, colspan = 1;
  bool inAttrs = false;
  auto place = [&]() {
    while ((int)occupied.size() <= row) occupied.emplace_back();
    while ((int)occupied[row].size() <= col) occupied[row].push_back(false);
    while (col < (int)occupied[row].size() && occupied[row][col]) ++col;
    while ((int)occupied.size() <= row + rowspan) occupied.emplace_back();
    for (int r = row; r < row + rowspan; ++r) {
      while ((int)occupied[r].size() < col + colspan) occupied[r].push_back(false);
      for (int c = col; c < col + colspan; ++c) occupied[r][c] = true;
    }
    col += colspan;
    rowspan = colspan = 1;
  };
  for (const auto& t : structure) {
    if (t == "<tr>") {
      col = 0;
      inAttrs = false;
    } else if (t == "</tr>") {
      if ((int)rowWidth.size() <= row) rowWidth.resize(row + 1, 0);
      rowWidth[row] = std::max(rowWidth[row], col);
      ++row;
    } else if (t == "<td>" || t == "<td></td>") {
      rowspan = colspan = 1;
      place();
    } else if (t == "<td") {
      rowspan = colspan = 1;
      inAttrs = true;
    } else if (inAttrs) {
      size_t cs = t.find("colspan=\"");
      size_t rs = t.find("rowspan=\"");
      if (cs != std::string::npos) colspan = std::atoi(t.c_str() + cs + 9);
      if (rs != std::string::npos) rowspan = std::atoi(t.c_str() + rs + 9);
      if (t == ">") {
        inAttrs = false;
        place();
      }
    }
  }
  while (!rowWidth.empty() && rowWidth.back() == 0) rowWidth.pop_back();
  return rowWidth;
}

// True when every row of the token stream occupies the same number of grid columns.
inline bool structureIsRectangular(const std::vector<std::string>& structure) {
  std::vector<int> rowWidth = structureRowWidths(structure);
  if (rowWidth.size() < 2) return true;
  return std::all_of(rowWidth.begin(), rowWidth.end(),
                     [&](int w) { return w == rowWidth.front(); });
}

// True when a detected box covers two or more cells of the rectangular token grid.
// When every <td> is a plain 1x1 cell the detector should return one box per grid
// cell; a box that substantially overlaps a second cell in either direction has
// merged them (the file-list case: the last column's box spanned rows 1 and 2).
// Overlap is measured against the smaller extent so a box that is larger than a cell
// still counts as covering it, while a few pixels of jitter do not.
inline bool detectorMergedCells(const std::vector<CellBox>& detected,
                                const std::vector<CellBox>& structure, int rows, int cols) {
  if ((int)structure.size() != rows * cols) return false;
  for (const auto& d : detected) {
    int covered = 0;
    for (const auto& cell : structure) {
      double xOverlap = std::min(d.x2, cell.x2) - std::max(d.x1, cell.x1);
      double yOverlap = std::min(d.y2, cell.y2) - std::max(d.y1, cell.y1);
      double xBase = std::min(d.x2 - d.x1, cell.x2 - cell.x1);
      double yBase = std::min(d.y2 - d.y1, cell.y2 - cell.y1);
      if (xBase <= 0 || yBase <= 0) continue;
      if (xOverlap > xBase * 0.5 && yOverlap > yBase * 0.5) ++covered;
    }
    if (covered > 1) return true;
  }
  return false;
}

}  // namespace

// ---------------------------------------------------------------------------
// HTML -> grid
// ---------------------------------------------------------------------------
std::vector<std::vector<std::string>> htmlToGrid(const std::string& html,
                                                 std::vector<std::vector<CellSpan>>* spans) {
  struct Cell {
    std::string text;
    int colspan = 1;
    int rowspan = 1;
  };
  std::vector<std::vector<Cell>> rows;
  size_t pos = 0;
  while (true) {
    size_t trStart = html.find("<tr", pos);
    if (trStart == std::string::npos) break;
    size_t trOpenEnd = html.find('>', trStart);
    if (trOpenEnd == std::string::npos) break;
    size_t trClose = html.find("</tr>", trOpenEnd);
    if (trClose == std::string::npos) break;
    std::vector<Cell> row;
    size_t p = trOpenEnd + 1;
    while (true) {
      size_t tdStart = html.find("<td", p);
      if (tdStart == std::string::npos || tdStart >= trClose) break;
      size_t tdOpenEnd = html.find('>', tdStart);
      if (tdOpenEnd == std::string::npos || tdOpenEnd >= trClose) break;
      std::string attrs = html.substr(tdStart + 3, tdOpenEnd - tdStart - 3);
      size_t tdEnd = html.find("</td>", tdOpenEnd);
      if (tdEnd == std::string::npos) break;
      Cell c;
      c.text = html.substr(tdOpenEnd + 1, tdEnd - tdOpenEnd - 1);
      auto parseSpanAttr = [&](const char* name) -> int {
        size_t pAttr = attrs.find(name);
        if (pAttr == std::string::npos) return 1;
        size_t q = pAttr + std::strlen(name);
        while (q < attrs.size() && (attrs[q] == ' ' || attrs[q] == '	')) ++q;
        if (q >= attrs.size() || attrs[q] != '=') return 1;
        ++q;
        while (q < attrs.size() && (attrs[q] == ' ' || attrs[q] == '	' || attrs[q] == '"' ||
                                    attrs[q] == '\'')) {
          ++q;
        }
        int v = std::atoi(attrs.c_str() + q);
        return v > 0 ? v : 1;
      };
      c.colspan = parseSpanAttr("colspan");
      c.rowspan = parseSpanAttr("rowspan");
      row.push_back(c);
      p = tdEnd + 5;
    }
    rows.push_back(row);
    pos = trClose + 5;
  }

  int maxWidth = 0;
  for (const auto& r : rows) {
    int w = 0;
    for (const auto& c : r) w += c.colspan;
    maxWidth = std::max(maxWidth, w);
  }
  std::vector<std::vector<std::string>> grid(rows.size(), std::vector<std::string>(maxWidth, ""));
  std::vector<std::vector<bool>> occupied(rows.size(), std::vector<bool>(maxWidth, false));
  if (spans) spans->assign(rows.size(), std::vector<CellSpan>(maxWidth));

  for (size_t r = 0; r < rows.size(); ++r) {
    int col = 0;
    for (const auto& c : rows[r]) {
      while (col < maxWidth && occupied[r][col]) ++col;
      if (col >= maxWidth) break;
      int rowEnd = std::min<int>((int)r + c.rowspan, (int)rows.size());
      int colEnd = std::min(col + c.colspan, maxWidth);
      for (int rr = (int)r; rr < rowEnd; ++rr)
        for (int cc = col; cc < colEnd; ++cc) occupied[rr][cc] = true;
      grid[r][col] = c.text;
      if (spans) {
        CellSpan& anchor = (*spans)[r][col];
        anchor.rowspan = rowEnd - (int)r;
        anchor.colspan = colEnd - col;
        for (int rr = (int)r; rr < rowEnd; ++rr) {
          for (int cc = col; cc < colEnd; ++cc) {
            if (rr == (int)r && cc == col) continue;
            (*spans)[rr][cc].anchorRow = (int)r;
            (*spans)[rr][cc].anchorCol = col;
          }
        }
      }
      col += c.colspan;
    }
  }
  return grid;
}

}  // namespace tr
