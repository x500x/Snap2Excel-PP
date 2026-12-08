#pragma once
// Dense wired-table reconstruction from the grid lines of the original image.
//
// SLANet_plus resizes its input so the longest side is 488 px, so a tall dense
// screenshot reaches the structure model at ~8 px per row and adjacent rows merge.
// A wired table already carries its structure in the pixels: the rules themselves.
// This module finds the horizontal/vertical rules at full resolution, enumerates
// the resulting atomic cells, and joins atoms whose shared border is absent, which
// is exactly a merged cell. Text comes from the OCR boxes the pipeline already
// produced, so no model is re-run.
//
// Everything here is pure CV and OCR-box post-processing. The caller replaces its
// result only when this module reports success, and success requires the grid to
// recover substantially more rows than the structure model found while keeping
// essentially all the recognised text.
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

#include "pipeline.h"
#include "recognizer.h"

namespace tr {

struct WiredGridConfig {
  double lineProjMinRatio = 0.30;    // a rule must cover this share of the table extent
  double mergeEdgeThreshold = 0.45;  // shared border coverage below this = merged
  int minRowGapPx = 6;               // rules closer than this are one rule
  int minColGapPx = 8;
  int edgeGradient = 22;             // grey step that still separates two fills
};

namespace wired_detail {

// Disjoint-set union over the atomic grid. Merged cells are connected components.
struct Dsu {
  std::vector<int> parent;
  explicit Dsu(int n) : parent((size_t)n) {
    for (int i = 0; i < n; ++i) parent[(size_t)i] = i;
  }
  int find(int x) {
    while (parent[(size_t)x] != x) {
      parent[(size_t)x] = parent[(size_t)parent[(size_t)x]];
      x = parent[(size_t)x];
    }
    return x;
  }
  void unite(int a, int b) {
    a = find(a);
    b = find(b);
    if (a != b) parent[(size_t)b] = a;
  }
};

// One connected component: the rectangle it covers and how many atoms it contains.
struct CellRegion {
  int r0 = 0, c0 = 0, r1 = 0, c1 = 0;
  int count = 0;
};

// Weighted-centroid clustering of projection peaks, merging runs closer than minGap.
inline std::vector<int> clusterProjectionPeaks(const std::vector<int>& proj,
                                               const std::vector<char>& keep, int minGap) {
  std::vector<int> peaks;
  int runStart = -1;
  int runWeight = 0;
  long long runSum = 0;
  auto flush = [&]() {
    if (runStart < 0) return;
    const int center = (int)std::lround((double)runSum / (double)runWeight);
    if (!peaks.empty() && center - peaks.back() < minGap) {
      peaks.back() = (peaks.back() + center) / 2;
    } else {
      peaks.push_back(center);
    }
    runStart = -1;
    runWeight = 0;
    runSum = 0;
  };
  for (int i = 0; i < (int)proj.size(); ++i) {
    if (keep[(size_t)i]) {
      if (runStart < 0) runStart = i;
      runWeight += proj[(size_t)i];
      runSum += (long long)i * proj[(size_t)i];
    } else {
      flush();
    }
  }
  flush();
  return peaks;
}

inline double medianOr(std::vector<double> values, double fallback) {
  if (values.empty()) return fallback;
  std::sort(values.begin(), values.end());
  return values[values.size() / 2];
}

// Builds the horizontal and vertical rule masks. The neutral channel catches grey
// rules on white; the light-adaptive channel is gated to dark neighbourhoods so a
// white rule inside a dark header is found without the channel flooding a normal
// white page. Filled bands are removed by requiring the candidate to be thin.
inline void extractGridLineMasks(const cv::Mat& bgr, cv::Mat* hMask, cv::Mat* vMask,
                                 bool colorRules) {
  const int h = bgr.rows, w = bgr.cols;
  cv::Mat neutral(h, w, CV_8UC1);
  for (int y = 0; y < h; ++y) {
    const uchar* row = bgr.ptr<uchar>(y);
    uchar* out = neutral.ptr<uchar>(y);
    for (int x = 0; x < w; ++x) {
      const int b = row[3 * x], g = row[3 * x + 1], r = row[3 * x + 2];
      const int hi = std::max({b, g, r});
      const int lo = std::min({b, g, r});
      out[x] = (uchar)((hi - lo <= 28 && hi <= 228 && hi >= 35) ? 255 : 0);
    }
  }

  cv::Mat gray;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
  cv::Mat adaptDark, adaptLight, blurred, dark;
  cv::adaptiveThreshold(gray, adaptDark, 255, cv::ADAPTIVE_THRESH_MEAN_C,
                        cv::THRESH_BINARY_INV, 15, 6);
  cv::adaptiveThreshold(gray, adaptLight, 255, cv::ADAPTIVE_THRESH_MEAN_C,
                        cv::THRESH_BINARY, 15, -6);
  cv::blur(gray, blurred, cv::Size(15, 15));
  cv::threshold(blurred, dark, 139, 255, cv::THRESH_BINARY_INV);
  cv::bitwise_and(adaptLight, dark, adaptLight);

  cv::Mat cand;
  cv::bitwise_or(neutral, adaptDark, cand);
  cv::bitwise_or(cand, adaptLight, cand);

  // Colored / low-contrast rules (e.g. light blue or green financial grids) miss the
  // neutral channel; capture them via local Lab color-gradient ridges. Opt-in: a
  // coloured cell fill also has chroma ridges at its edges, which show up as extra
  // column boundaries on ordinary tables, so this must not run by default.
  if (colorRules) {
    cv::Mat lab;
    cv::cvtColor(bgr, lab, cv::COLOR_BGR2Lab);
    std::vector<cv::Mat> labCh;
    cv::split(lab, labCh);
    cv::Mat colorEdge = cv::Mat::zeros(h, w, CV_8UC1);
    for (int c = 1; c < 3; ++c) {  // a and b chroma channels
      cv::Mat gx, gy, mag;
      cv::Sobel(labCh[(size_t)c], gx, CV_16S, 1, 0, 3);
      cv::Sobel(labCh[(size_t)c], gy, CV_16S, 0, 1, 3);
      cv::Mat ax, ay;
      cv::convertScaleAbs(gx, ax);
      cv::convertScaleAbs(gy, ay);
      cv::max(ax, ay, mag);
      cv::Mat th;
      cv::threshold(mag, th, 28, 255, cv::THRESH_BINARY);
      cv::bitwise_or(colorEdge, th, colorEdge);
    }
    cv::bitwise_or(cand, colorEdge, cand);
  }

  const int hLen = std::clamp(w / 40, 15, 45);
  const int vLen = std::clamp(h / 40, 15, 45);
  cv::morphologyEx(cand, *hMask, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hLen, 1)));
  cv::morphologyEx(cand, *vMask, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, vLen)));

  // A rule is at most a few pixels thick; a wider blob means a fill, not a line.
  cv::Mat thick;
  cv::morphologyEx(cand, thick, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hLen, 7)));
  cv::Mat inv;
  cv::bitwise_not(thick, inv);
  cv::bitwise_and(*hMask, inv, *hMask);
  cv::morphologyEx(cand, thick, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(7, vLen)));
  cv::bitwise_not(thick, inv);
  cv::bitwise_and(*vMask, inv, *vMask);

  // Bridge one- or two-pixel rendering gaps and text crossings.
  cv::dilate(*hMask, thick, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 1)));
  cv::erode(thick, *hMask, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 1)));
  cv::dilate(*vMask, thick, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, 5)));
  cv::erode(thick, *vMask, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, 5)));
}

// Rule coordinates of the table. The effective table box is where the projections
// first/last reach a quarter of the image extent, which rejects white margins,
// shadows and desktop background. Coordinates can be extended to the image edge
// when OCR text lies outside the outermost rule (an unclosed table cut by the crop).
inline bool detectGridCoordinates(const cv::Mat& hMask, const cv::Mat& vMask,
                                  const std::vector<OcrBox>& ocrBoxes, int outerCols,
                                  std::vector<int>* xs, std::vector<int>* ys,
                                  const WiredGridConfig& cfg) {
  const int h = hMask.rows, w = hMask.cols;
  std::vector<int> rowProj((size_t)h, 0), colProj((size_t)w, 0);
  for (int y = 0; y < h; ++y) rowProj[(size_t)y] = cv::countNonZero(hMask.row(y));
  for (int x = 0; x < w; ++x) colProj[(size_t)x] = cv::countNonZero(vMask.col(x));

  int yFirst = -1, yLast = -1, xFirst = -1, xLast = -1;
  for (int y = 0; y < h; ++y)
    if (rowProj[(size_t)y] >= w / 4) {
      if (yFirst < 0) yFirst = y;
      yLast = y;
    }
  for (int x = 0; x < w; ++x)
    if (colProj[(size_t)x] >= h / 4) {
      if (xFirst < 0) xFirst = x;
      xLast = x;
    }
  if (yFirst < 0 || xFirst < 0) return false;

  const int effW = xLast - xFirst + 1;
  const int effH = yLast - yFirst + 1;
  const int rowThresh = std::max(3, (int)(effW * cfg.lineProjMinRatio));
  const int colThresh = std::max(3, (int)(effH * cfg.lineProjMinRatio));

  std::vector<char> rowKeep((size_t)h, 0), colKeep((size_t)w, 0);
  for (int y = yFirst; y <= yLast; ++y) rowKeep[(size_t)y] = rowProj[(size_t)y] >= rowThresh;
  for (int x = xFirst; x <= xLast; ++x) colKeep[(size_t)x] = colProj[(size_t)x] >= colThresh;

  *ys = clusterProjectionPeaks(rowProj, rowKeep, cfg.minRowGapPx);
  *xs = clusterProjectionPeaks(colProj, colKeep, cfg.minColGapPx);
  if (ys->size() < 2 || xs->size() < 4) return false;  // < 3 columns: a three-line table

  // Text outside the outermost rule means the table border was cropped away.
  std::vector<double> heights;
  double ocrMinY = 1e18, ocrMaxY = -1e18, ocrMinX = 1e18, ocrMaxX = -1e18;
  for (const auto& b : ocrBoxes) {
    if (b.text.empty()) continue;
    heights.push_back(b.rect.y2 - b.rect.y1);
    ocrMinY = std::min(ocrMinY, b.rect.y1);
    ocrMaxY = std::max(ocrMaxY, b.rect.y2);
    ocrMinX = std::min(ocrMinX, b.rect.x1);
    ocrMaxX = std::max(ocrMaxX, b.rect.x2);
  }
  const double medH = medianOr(heights, 10.0);
  const double margin = std::max(10.0, medH * 0.5);
  if (!ocrBoxes.empty()) {
    if (ys->front() > (int)(medH * 0.5) && ocrMinY < ys->front() - margin)
      ys->insert(ys->begin(), 0);
    if (ys->back() < h - 1 && ocrMaxY > ys->back() + margin) ys->push_back(h - 1);
    if (xs->front() > 2 && ocrMinX < xs->front() - 10) xs->insert(xs->begin(), 0);
    if (xs->back() < w - 1 && ocrMaxX > xs->back() + 10) xs->push_back(w - 1);
  }

  // A grid with far fewer columns than the structure model cannot be trusted
  // (a three-line table has no internal vertical rules at all). More columns are
  // the column merge this path recovers, but a wildly larger count is noise.
  const int C = (int)xs->size() - 1;
  if (C < 3 || C < outerCols / 2 || C > outerCols * 2 + 6) return false;
  return true;
}

// True when the shared border between two atoms is drawn. The rule mask is the
// primary signal; a grey step across the border also counts, because a rule tinted
// by a coloured fill disappears from the neutral mask while the fills still differ.
inline double borderCoverage(const cv::Mat& mask, const cv::Mat& gray, bool vertical,
                             int x, int y, int span, int gradient) {
  const int h = mask.rows, w = mask.cols;
  int drawn = 0, total = 0;
  if (vertical) {
    const int x0 = std::max(0, x - 2), x1 = std::min(w, x + 3);
    const int gl = std::max(0, x - 4), gr = std::min(w - 1, x + 4);
    for (int yy = y; yy < y + span; ++yy) {
      bool hit = cv::countNonZero(mask.row(yy).colRange(x0, x1)) > 0;
      if (!hit && std::abs((int)gray.at<uchar>(yy, gl) - (int)gray.at<uchar>(yy, gr)) > gradient)
        hit = true;
      drawn += hit ? 1 : 0;
      ++total;
    }
  } else {
    const int y0 = std::max(0, y - 2), y1 = std::min(h, y + 3);
    const int gt = std::max(0, y - 4), gb = std::min(h - 1, y + 4);
    for (int xx = x; xx < x + span; ++xx) {
      bool hit = cv::countNonZero(mask.col(xx).rowRange(y0, y1)) > 0;
      if (!hit && std::abs((int)gray.at<uchar>(gt, xx) - (int)gray.at<uchar>(gb, xx)) > gradient)
        hit = true;
      drawn += hit ? 1 : 0;
      ++total;
    }
  }
  return total > 0 ? (double)drawn / (double)total : 0.0;
}

inline bool borderDrawn(const cv::Mat& mask, const cv::Mat& gray, bool vertical,
                        int x, int y, int span, int gradient, double minCoverage) {
  return borderCoverage(mask, gray, vertical, x, y, span, gradient) >= minCoverage;
}

// Text detection runs on a downscaled image, where glyphs of two adjacent cells can
// bridge the pixel gap across a drawn column rule and return as one polygon. Split
// such a polygon at the rule so each cell is recognised (and matched) on its own.
// A rule only splits when it is actually drawn across the box's own rows: a merged
// cell has no rule there and stays one box. The split must leave text ink on both
// sides, which rejects the sliver that unclip adds across a rule to a one-cell box.
inline std::vector<std::vector<cv::Point>> splitPolygonsAtGridRules(
    const cv::Mat& bgr, const std::vector<std::vector<cv::Point>>& polys,
    bool colorRules = false) {
  if (bgr.empty() || bgr.type() != CV_8UC3 || polys.empty()) return polys;
  // Only high-resolution pages reach the detection scale where a line of text
  // bridges a rule; ordinary screenshots keep the unmodified DB polygons.
  if (std::max(bgr.rows, bgr.cols) <= 1600) return polys;

  const int h = bgr.rows, w = bgr.cols;
  cv::Mat hMask, vMask;
  extractGridLineMasks(bgr, &hMask, &vMask, colorRules);
  std::vector<int> colProj((size_t)w, 0);
  for (int x = 0; x < w; ++x) colProj[(size_t)x] = cv::countNonZero(vMask.col(x));
  std::vector<char> keep((size_t)w, 0);
  const int thresh = std::max(3, h / 10);
  for (int x = 0; x < w; ++x) keep[(size_t)x] = colProj[(size_t)x] >= thresh;
  const std::vector<int> rules = clusterProjectionPeaks(colProj, keep, 8);
  if (rules.empty()) return polys;

  cv::Mat gray;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
  const WiredGridConfig cfg;

  std::vector<std::vector<cv::Point>> out;
  out.reserve(polys.size());
  for (const auto& poly : polys) {
    if (poly.size() < 4) {
      out.push_back(poly);
      continue;
    }
    int x1 = poly[0].x, x2 = poly[0].x, y1 = poly[0].y, y2 = poly[0].y;
    for (const auto& p : poly) {
      x1 = std::min(x1, p.x);
      x2 = std::max(x2, p.x);
      y1 = std::min(y1, p.y);
      y2 = std::max(y2, p.y);
    }
    y1 = std::clamp(y1, 0, h - 1);
    y2 = std::clamp(y2, 0, h - 1);
    const int minPart = std::max(8, (y2 - y1) * 2 / 5);
    std::vector<int> cuts;
    for (int x : rules) {
      if (x <= x1 + minPart || x >= x2 - minPart) continue;
      // A split needs the rule to separate the whole box, not just the bottom of a
      // merged header cell where the sub-columns below start. Merging tolerates a
      // partly drawn edge; cutting text does not.
      if (borderDrawn(vMask, gray, true, x, y1, y2 - y1, cfg.edgeGradient, 0.8))
        cuts.push_back(x);
    }
    if (cuts.empty()) {
      out.push_back(poly);
      continue;
    }
    std::vector<int> bounds;
    bounds.push_back(x1);
    for (int x : cuts) bounds.push_back(x);
    bounds.push_back(x2);
    for (size_t i = 0; i + 1 < bounds.size(); ++i) {
      const int a = bounds[i], b = bounds[i + 1];
      if (b - a < minPart) continue;
      const cv::Rect r(a, y1, b - a, std::max(1, y2 - y1));
      cv::Mat patch = gray(r);
      double minV = 0.0, maxV = 0.0;
      cv::minMaxLoc(patch, &minV, &maxV);
      // Reject blank slivers and faint low-contrast watermarks (e.g. "第1页") that
      // straddle a column rule.
      if (maxV - minV < 38.0) continue;
      const double midV = (minV + maxV) * 0.5;
      cv::Mat inkMask;
      // Support both dark ink on light fill and light ink on dark header fills.
      const cv::Scalar meanV = cv::mean(patch);
      if (meanV[0] >= midV)
        cv::compare(patch, midV - 8.0, inkMask, cv::CMP_LT);
      else
        cv::compare(patch, midV + 8.0, inkMask, cv::CMP_GT);
      if (cv::countNonZero(inkMask) < 3) continue;  // blank side, no real text ink
      out.push_back({cv::Point(a, y1), cv::Point(b, y1), cv::Point(b, y2), cv::Point(a, y2)});
    }
  }
  return out;
}

// Connected components of atoms whose shared border is absent. A component must be
// an exact rectangle; an L-shaped component means a noisy edge and the whole grid
// is rejected rather than exporting a malformed rowspan/colspan.
inline bool buildMergedCellsFromMasks(const cv::Mat& hMask, const cv::Mat& vMask,
                                      const cv::Mat& gray, const std::vector<int>& xs,
                                      const std::vector<int>& ys, const WiredGridConfig& cfg,
                                      std::vector<CellRegion>* regions) {
  const int R = (int)ys.size() - 1, C = (int)xs.size() - 1;
  // Store per-edge coverage so minor L-shaped glitches caused by a single faint/broken
  // edge can be repaired locally rather than discarding the entire grid.
  std::vector<std::vector<double>> vCov((size_t)R, std::vector<double>((size_t)std::max(0, C - 1), 1.0));
  std::vector<std::vector<double>> hCov((size_t)std::max(0, R - 1), std::vector<double>((size_t)C, 1.0));
  std::vector<std::vector<char>> vOpen((size_t)R, std::vector<char>((size_t)std::max(0, C - 1), 0));
  std::vector<std::vector<char>> hOpen((size_t)std::max(0, R - 1), std::vector<char>((size_t)C, 0));

  for (int r = 0; r < R; ++r) {
    const int padY = std::min(3, (ys[(size_t)r + 1] - ys[(size_t)r]) / 5);
    int y0 = ys[(size_t)r] + padY;
    int y1 = ys[(size_t)r + 1] - padY;
    if (y1 <= y0) {
      y0 = ys[(size_t)r] + 1;
      y1 = ys[(size_t)r + 1] - 1;
    }
    for (int c = 0; c + 1 < C; ++c) {
      const double cov = borderCoverage(vMask, gray, true, xs[(size_t)c + 1], y0, y1 - y0,
                                        cfg.edgeGradient);
      vCov[(size_t)r][(size_t)c] = cov;
      vOpen[(size_t)r][(size_t)c] = cov < cfg.mergeEdgeThreshold ? 1 : 0;
    }
  }
  for (int r = 0; r + 1 < R; ++r) {
    const int y = ys[(size_t)r + 1];
    for (int c = 0; c < C; ++c) {
      const int padX = std::min(3, (xs[(size_t)c + 1] - xs[(size_t)c]) / 5);
      int x0 = xs[(size_t)c] + padX;
      int x1 = xs[(size_t)c + 1] - padX;
      if (x1 <= x0) {
        x0 = xs[(size_t)c] + 1;
        x1 = xs[(size_t)c + 1] - 1;
      }
      const double cov = borderCoverage(hMask, gray, false, x0, y, x1 - x0, cfg.edgeGradient);
      hCov[(size_t)r][(size_t)c] = cov;
      hOpen[(size_t)r][(size_t)c] = cov < cfg.mergeEdgeThreshold ? 1 : 0;
    }
  }

  auto computeRegions = [&](std::vector<int>* atomRegion) {
    Dsu dsu(R * C);
    for (int r = 0; r < R; ++r)
      for (int c = 0; c + 1 < C; ++c)
        if (vOpen[(size_t)r][(size_t)c]) dsu.unite(r * C + c, r * C + c + 1);
    for (int r = 0; r + 1 < R; ++r)
      for (int c = 0; c < C; ++c)
        if (hOpen[(size_t)r][(size_t)c]) dsu.unite(r * C + c, (r + 1) * C + c);

    std::vector<int> rootRegion((size_t)(R * C), -1);
    regions->clear();
    atomRegion->assign((size_t)(R * C), -1);
    for (int r = 0; r < R; ++r) {
      for (int c = 0; c < C; ++c) {
        const int root = dsu.find(r * C + c);
        if (rootRegion[(size_t)root] < 0) {
          rootRegion[(size_t)root] = (int)regions->size();
          CellRegion reg;
          reg.r0 = reg.r1 = r;
          reg.c0 = reg.c1 = c;
          regions->push_back(reg);
        }
        const int rid = rootRegion[(size_t)root];
        (*atomRegion)[(size_t)(r * C + c)] = rid;
        CellRegion& reg = (*regions)[(size_t)rid];
        reg.r0 = std::min(reg.r0, r);
        reg.c0 = std::min(reg.c0, c);
        reg.r1 = std::max(reg.r1, r);
        reg.c1 = std::max(reg.c1, c);
        reg.count += 1;
      }
    }
  };

  std::vector<int> atomRegion;
  for (int pass = 0; pass < 3; ++pass) {
    computeRegions(&atomRegion);
    int badCount = 0;
    bool repaired = false;
    for (int rid = 0; rid < (int)regions->size(); ++rid) {
      const CellRegion& reg = (*regions)[(size_t)rid];
      const int area = (reg.r1 - reg.r0 + 1) * (reg.c1 - reg.c0 + 1);
      if (reg.count == area) continue;
      ++badCount;
      // Find the strongest open internal edge inside this non-rectangular component
      // and close it (minimum-perturbation L-shape repair).
      double bestCov = -1.0;
      bool bestIsV = true;
      int bestR = -1, bestC = -1;
      for (int r = reg.r0; r <= reg.r1; ++r) {
        for (int c = reg.c0; c < reg.c1; ++c) {
          if (vOpen[(size_t)r][(size_t)c] &&
              atomRegion[(size_t)(r * C + c)] == rid &&
              atomRegion[(size_t)(r * C + c + 1)] == rid &&
              vCov[(size_t)r][(size_t)c] > bestCov) {
            bestCov = vCov[(size_t)r][(size_t)c];
            bestIsV = true;
            bestR = r;
            bestC = c;
          }
        }
      }
      for (int r = reg.r0; r < reg.r1; ++r) {
        for (int c = reg.c0; c <= reg.c1; ++c) {
          if (hOpen[(size_t)r][(size_t)c] &&
              atomRegion[(size_t)(r * C + c)] == rid &&
              atomRegion[(size_t)((r + 1) * C + c)] == rid &&
              hCov[(size_t)r][(size_t)c] > bestCov) {
            bestCov = hCov[(size_t)r][(size_t)c];
            bestIsV = false;
            bestR = r;
            bestC = c;
          }
        }
      }
      if (bestR >= 0 && bestCov >= 0.15) {
        if (bestIsV) vOpen[(size_t)bestR][(size_t)bestC] = 0;
        else hOpen[(size_t)bestR][(size_t)bestC] = 0;
        repaired = true;
      }
    }
    if (badCount == 0) return true;
    if (!repaired) return false;
  }
  return false;
}

inline std::string escapeHtml(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char ch : s) {
    switch (ch) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&#39;"; break;
      default: out += ch;
    }
  }
  return out;
}

inline int textCharCount(const std::vector<std::vector<std::string>>& grid) {
  int n = 0;
  for (const auto& row : grid)
    for (const auto& cell : row)
      for (char ch : cell)
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') ++n;
  return n;
}

// Assigns every OCR box to one region and assembles the TableResult. A box almost
// entirely inside a cell (> 0.7 of its own area, the project-wide rule) goes there.
// Boxes straddling a rule are recovered by their centre point, which keeps a single
// character that is slightly wider than its cell from being dropped. Multiple boxes
// in one cell are ordered top-to-bottom, left-to-right and joined with a space.
inline void populateAndBuildHtml(const std::vector<CellRegion>& regions,
                                 const std::vector<OcrBox>& ocrBoxes,
                                 const std::vector<int>& xs, const std::vector<int>& ys,
                                 TableResult* out, int* matchedCount) {
  const int R = (int)ys.size() - 1, C = (int)xs.size() - 1;
  std::vector<std::vector<int>> members(regions.size());
  std::vector<char> claimed(ocrBoxes.size(), 0);

  std::vector<CellBox> rects(regions.size());
  for (size_t i = 0; i < regions.size(); ++i) {
    const CellRegion& reg = regions[i];
    rects[i] = {static_cast<double>(xs[(size_t)reg.c0]),
                static_cast<double>(ys[(size_t)reg.r0]),
                static_cast<double>(xs[(size_t)reg.c1 + 1]),
                static_cast<double>(ys[(size_t)reg.r1 + 1])};
  }
  for (size_t b = 0; b < ocrBoxes.size(); ++b) {
    const CellBox box{ocrBoxes[b].rect.x1, ocrBoxes[b].rect.y1, ocrBoxes[b].rect.x2,
                      ocrBoxes[b].rect.y2};
    int best = -1;
    double bestCov = 0.0;
    for (size_t i = 0; i < rects.size(); ++i) {
      const double cov = computeInter(rects[i], box);
      if (cov > bestCov) {
        bestCov = cov;
        best = (int)i;
      }
    }
    if (best >= 0 && bestCov > 0.7) {
      members[(size_t)best].push_back((int)b);
      claimed[b] = 1;
    }
  }
  for (size_t b = 0; b < ocrBoxes.size(); ++b) {
    if (claimed[b]) continue;
    const double cx = (ocrBoxes[b].rect.x1 + ocrBoxes[b].rect.x2) * 0.5;
    const double cy = (ocrBoxes[b].rect.y1 + ocrBoxes[b].rect.y2) * 0.5;
    if (cx < xs.front() || cx > xs.back() || cy < ys.front() || cy > ys.back()) continue;
    const int c = (int)(std::upper_bound(xs.begin(), xs.end(), (int)cx) - xs.begin()) - 1;
    const int r = (int)(std::upper_bound(ys.begin(), ys.end(), (int)cy) - ys.begin()) - 1;
    if (r < 0 || r >= R || c < 0 || c >= C) continue;
    // The atom -> region map is rebuilt here: regions are few and the caller only
    // needs the anchor rectangle, which is enough to find the owning component.
    int best = -1;
    for (size_t i = 0; i < regions.size(); ++i) {
      const CellRegion& reg = regions[i];
      if (r >= reg.r0 && r <= reg.r1 && c >= reg.c0 && c <= reg.c1) {
        best = (int)i;
        break;
      }
    }
    if (best >= 0) {
      members[(size_t)best].push_back((int)b);
      claimed[b] = 1;
    }
  }

  out->tableCls = "wired_table";
  out->grid.assign((size_t)R, std::vector<std::string>((size_t)C));
  out->spans.assign((size_t)R, std::vector<CellSpan>((size_t)C));
  for (size_t i = 0; i < regions.size(); ++i) {
    const CellRegion& reg = regions[i];
    CellSpan& anchor = out->spans[(size_t)reg.r0][(size_t)reg.c0];
    anchor.rowspan = reg.r1 - reg.r0 + 1;
    anchor.colspan = reg.c1 - reg.c0 + 1;
    for (int r = reg.r0; r <= reg.r1; ++r)
      for (int c = reg.c0; c <= reg.c1; ++c) {
        if (r == reg.r0 && c == reg.c0) continue;
        out->spans[(size_t)r][(size_t)c].anchorRow = reg.r0;
        out->spans[(size_t)r][(size_t)c].anchorCol = reg.c0;
      }
  }

  int matched = 0;
  for (size_t i = 0; i < regions.size(); ++i) {
    if (members[i].empty()) continue;
    const CellRegion& reg = regions[i];
    std::vector<double> heights;
    for (int b : members[i]) heights.push_back(ocrBoxes[(size_t)b].rect.y2 - ocrBoxes[(size_t)b].rect.y1);
    const double lineTol = std::max(2.0, medianOr(heights, 8.0) * 0.5);
    std::stable_sort(members[i].begin(), members[i].end(), [&](int a, int b) {
      const long long ba =
          (long long)std::floor(ocrBoxes[(size_t)a].rect.y1 / lineTol);
      const long long bb =
          (long long)std::floor(ocrBoxes[(size_t)b].rect.y1 / lineTol);
      if (ba != bb) return ba < bb;
      return ocrBoxes[(size_t)a].rect.x1 < ocrBoxes[(size_t)b].rect.x1;
    });
    std::string text;
    for (int b : members[i]) {
      const std::string& piece = ocrBoxes[(size_t)b].text;
      if (piece.empty()) continue;
      if (!text.empty()) text += " ";
      text += piece;
      ++matched;
    }
    out->grid[(size_t)reg.r0][(size_t)reg.c0] = text;
  }

  out->colPx.clear();
  out->rowPx.clear();
  for (int c = 0; c < C; ++c)
    out->colPx.push_back(std::max(8.0, (double)(xs[(size_t)c + 1] - xs[(size_t)c])));
  for (int r = 0; r < R; ++r)
    out->rowPx.push_back(std::max(8.0, (double)(ys[(size_t)r + 1] - ys[(size_t)r])));

  out->html = "<html><body><table>";
  for (int r = 0; r < R; ++r) {
    out->html += "<tr>";
    for (int c = 0; c < C; ++c) {
      const CellSpan& span = out->spans[(size_t)r][(size_t)c];
      if (span.anchorRow >= 0) continue;
      std::string attrs;
      if (span.colspan > 1) attrs += " colspan=\"" + std::to_string(span.colspan) + "\"";
      if (span.rowspan > 1) attrs += " rowspan=\"" + std::to_string(span.rowspan) + "\"";
      out->html += "<td" + attrs + ">" + escapeHtml(out->grid[(size_t)r][(size_t)c]) + "</td>";
    }
    out->html += "</tr>";
  }
  out->html += "</table></body></html>";
  *matchedCount = matched;
}

}  // namespace wired_detail

// Rebuilds a wired table from its own rules, reusing the pipeline's OCR boxes.
// Returns false unless the grid is a strict rectangle that recovers rows or columns
// the structure model merged away and keeps essentially all recognised text; the
// caller then keeps its previous result.
inline bool reconstructWiredTableFromGridLines(const cv::Mat& bgr,
                                               const std::vector<OcrBox>& ocrBoxes,
                                               int outerRows, int outerCols, int ocrRows,
                                               int outerMatchedOcrCount, int outerChars,
                                               TableResult* out, bool colorRules = false,
                                               const WiredGridConfig& cfg = {}) {
  if (bgr.empty() || bgr.type() != CV_8UC3) return false;

  cv::Mat hMask, vMask;
  wired_detail::extractGridLineMasks(bgr, &hMask, &vMask, colorRules);
  std::vector<int> xs, ys;
  if (!wired_detail::detectGridCoordinates(hMask, vMask, ocrBoxes, outerCols, &xs, &ys, cfg))
    return false;

  const int R = (int)ys.size() - 1;
  const int C = (int)xs.size() - 1;
  const int gainedRows = R - outerRows;
  const int gainedCols = C - outerCols;
  // The structure model can merge rows (the dense-sheet case this path was built for)
  // or columns (a tall page shrunk to SLANet's 488-px budget). Either recovery makes
  // the grid worth keeping; a grid that recovers neither keeps the previous result.
  if (gainedRows < 2 && gainedCols < 2) return false;
  if (gainedRows >= 2) {
    // Row-recovery keeps the original sanity bound; it compares against OCR text rows.
    if (R < (int)(ocrRows * 0.85) || R > (int)(ocrRows * 1.5 + 4)) return false;
  } else if (R < outerRows - 1) {
    // Column-recovery may merge one header split, but must not lose the body.
    return false;
  }

  cv::Mat gray;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
  std::vector<wired_detail::CellRegion> regions;
  if (!wired_detail::buildMergedCellsFromMasks(hMask, vMask, gray, xs, ys, cfg, &regions))
    return false;

  TableResult res;
  int matched = 0;
  wired_detail::populateAndBuildHtml(regions, ocrBoxes, xs, ys, &res, &matched);
  if (!(res.grid.size() > 0)) return false;

  const int newChars = wired_detail::textCharCount(res.grid);
  if (matched < outerMatchedOcrCount * 0.95) return false;
  if (newChars < outerChars * 0.95) return false;

  *out = std::move(res);
  return true;
}


// Rebuilds a wireless or three-line table (academic/financial reports without vertical
// rules) from OCR box whitespace gutters and horizontal rules when SLANet_plus severely
// under-counts rows or loses text. Pure geometry/CV; zero extra model inference.
inline bool reconstructWirelessTableFromOcr(const cv::Mat& bgr,
                                            const std::vector<OcrBox>& ocrBoxes,
                                            int outerRows, int outerMatchedOcrCount,
                                            int outerChars, TableResult* out) {
  if (bgr.empty() || ocrBoxes.size() < 6) return false;

  // Filter valid non-empty boxes.
  std::vector<int> valid;
  std::vector<double> heights;
  valid.reserve(ocrBoxes.size());
  heights.reserve(ocrBoxes.size());
  for (int i = 0; i < (int)ocrBoxes.size(); ++i) {
    if (ocrBoxes[(size_t)i].text.empty()) continue;
    const double bh = ocrBoxes[(size_t)i].rect.y2 - ocrBoxes[(size_t)i].rect.y1;
    const double bw = ocrBoxes[(size_t)i].rect.x2 - ocrBoxes[(size_t)i].rect.x1;
    if (bh <= 1.0 || bw <= 1.0) continue;
    valid.push_back(i);
    heights.push_back(bh);
  }
  if (valid.size() < 6) return false;
  const double medH = wired_detail::medianOr(heights, 14.0);

  // 1. Group OCR boxes into rows by vertical center proximity.
  std::vector<int> byY = valid;
  std::stable_sort(byY.begin(), byY.end(), [&](int a, int b) {
    const double ca = (ocrBoxes[(size_t)a].rect.y1 + ocrBoxes[(size_t)a].rect.y2) * 0.5;
    const double cb = (ocrBoxes[(size_t)b].rect.y1 + ocrBoxes[(size_t)b].rect.y2) * 0.5;
    return ca < cb;
  });
  const double rowTol = std::max(4.0, medH * 0.65);
  std::vector<std::vector<int>> rows;
  double curY = 0.0;
  for (int idx : byY) {
    const double cy = (ocrBoxes[(size_t)idx].rect.y1 + ocrBoxes[(size_t)idx].rect.y2) * 0.5;
    if (rows.empty() || std::fabs(cy - curY) > rowTol) {
      rows.push_back({idx});
      curY = cy;
    } else {
      rows.back().push_back(idx);
      // Running mean keeps slight baseline drift from splitting a row.
      double sum = 0.0;
      for (int id : rows.back())
        sum += (ocrBoxes[(size_t)id].rect.y1 + ocrBoxes[(size_t)id].rect.y2) * 0.5;
      curY = sum / (double)rows.back().size();
    }
  }
  const int R = (int)rows.size();
  if (R < 3) return false;

  // 2. Discover columns from 1D X-occupancy of multi-cell rows (skipping full-width
  // title rows that would bridge every gutter).
  const int W = bgr.cols;
  std::vector<int> xOcc((size_t)W, 0);
  int multiRows = 0;
  for (const auto& row : rows) {
    if (row.size() < 2) continue;
    ++multiRows;
    for (int idx : row) {
      const int x0 = std::clamp((int)std::floor(ocrBoxes[(size_t)idx].rect.x1), 0, W - 1);
      const int x1 = std::clamp((int)std::ceil(ocrBoxes[(size_t)idx].rect.x2), 0, W - 1);
      for (int x = x0; x <= x1; ++x) ++xOcc[(size_t)x];
    }
  }
  if (multiRows < 2) return false;

  // A column band is a contiguous run of occupied X coordinates separated by whitespace
  // gutters (zero occupancy, or <= 5% of multiRows for rare wide outliers).
  const int occThresh = std::max(1, multiRows / 20);
  std::vector<std::pair<int, int>> colBands;
  int start = -1;
  for (int x = 0; x < W; ++x) {
    if (xOcc[(size_t)x] >= occThresh) {
      if (start < 0) start = x;
    } else if (start >= 0) {
      if (x - start >= 4) colBands.push_back({start, x - 1});
      start = -1;
    }
  }
  if (start >= 0 && W - start >= 4) colBands.push_back({start, W - 1});

  // Merge bands separated by tiny gaps (< 4 px) that belong to the same column.
  std::vector<std::pair<int, int>> mergedBands;
  for (const auto& b : colBands) {
    if (!mergedBands.empty() && b.first - mergedBands.back().second < 4)
      mergedBands.back().second = b.second;
    else
      mergedBands.push_back(b);
  }
  const int C = (int)mergedBands.size();
  if (C < 2 || C > 30) return false;

  // Convert column bands into C+1 split coordinates at gutter midpoints.
  std::vector<int> xs((size_t)C + 1, 0);
  xs[0] = std::max(0, mergedBands.front().first - 4);
  for (int c = 0; c + 1 < C; ++c)
    xs[(size_t)c + 1] = (mergedBands[(size_t)c].second + mergedBands[(size_t)c + 1].first) / 2;
  xs[(size_t)C] = std::min(W, mergedBands.back().second + 4);

  // Must meaningfully improve on the existing structure result.
  const bool recoversRows = (R >= outerRows + 2);
  const bool recoversText = ((int)valid.size() >= (int)(outerMatchedOcrCount * 1.20) + 2);
  if (!recoversRows && !recoversText) return false;

  TableResult res;
  res.tableCls = "wireless_table";
  res.grid.assign((size_t)R, std::vector<std::string>((size_t)C));
  res.spans.assign((size_t)R, std::vector<CellSpan>((size_t)C));
  res.colPx.reserve((size_t)C);
  for (int c = 0; c < C; ++c)
    res.colPx.push_back(std::max(8.0, (double)(xs[(size_t)c + 1] - xs[(size_t)c])));
  res.rowPx.reserve((size_t)R);

  for (int r = 0; r < R; ++r) {
    double minY = 1e18, maxY = -1e18;
    std::stable_sort(rows[(size_t)r].begin(), rows[(size_t)r].end(), [&](int a, int b) {
      return ocrBoxes[(size_t)a].rect.x1 < ocrBoxes[(size_t)b].rect.x1;
    });
    for (int idx : rows[(size_t)r]) {
      minY = std::min(minY, ocrBoxes[(size_t)idx].rect.y1);
      maxY = std::max(maxY, ocrBoxes[(size_t)idx].rect.y2);
    }
    res.rowPx.push_back(std::max(12.0, maxY - minY + 6.0));

    // Single wide title row spanning across multiple columns -> colspan=C.
    if (rows[(size_t)r].size() == 1) {
      const OcrBox& ob = ocrBoxes[(size_t)rows[(size_t)r][0]];
      const double boxW = ob.rect.x2 - ob.rect.x1;
      const double tblW = (double)(xs[(size_t)C] - xs[0]);
      if (boxW > tblW * 0.45 && C >= 2) {
        res.grid[(size_t)r][0] = ob.text;
        res.spans[(size_t)r][0].colspan = C;
        for (int c = 1; c < C; ++c) {
          res.spans[(size_t)r][(size_t)c].anchorRow = r;
          res.spans[(size_t)r][(size_t)c].anchorCol = 0;
        }
        continue;
      }
    }

    for (int idx : rows[(size_t)r]) {
      const OcrBox& ob = ocrBoxes[(size_t)idx];
      const double cx = (ob.rect.x1 + ob.rect.x2) * 0.5;
      int col = (int)(std::upper_bound(xs.begin(), xs.end(), (int)cx) - xs.begin()) - 1;
      col = std::clamp(col, 0, C - 1);
      if (!res.grid[(size_t)r][(size_t)col].empty()) res.grid[(size_t)r][(size_t)col] += " ";
      res.grid[(size_t)r][(size_t)col] += ob.text;
    }
  }

  const int newChars = wired_detail::textCharCount(res.grid);
  if (newChars < (int)(outerChars * 0.98)) return false;

  res.html = "<html><body><table>";
  for (int r = 0; r < R; ++r) {
    res.html += "<tr>";
    for (int c = 0; c < C; ++c) {
      const CellSpan& sp = res.spans[(size_t)r][(size_t)c];
      if (sp.anchorRow >= 0) continue;
      std::string attrs;
      if (sp.colspan > 1) attrs += " colspan=\"" + std::to_string(sp.colspan) + "\"";
      if (sp.rowspan > 1) attrs += " rowspan=\"" + std::to_string(sp.rowspan) + "\"";
      res.html += "<td" + attrs + ">" + wired_detail::escapeHtml(res.grid[(size_t)r][(size_t)c]) + "</td>";
    }
    res.html += "</tr>";
  }
  res.html += "</table></body></html>";

  *out = std::move(res);
  return true;
}

}  // namespace tr
