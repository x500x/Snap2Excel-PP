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

#include "dl_models.h"
#include "pipeline.h"
#include "recognizer.h"
#include "table_candidates.h"
#include "table_scorer.h"

namespace tr {

struct WiredGridConfig {
  double lineProjMinRatio = 0.30;    // a rule must cover this share of the table extent
  double mergeEdgeThreshold = 0.45;  // shared border coverage below this = merged
  int minRowGapPx = 6;               // rules closer than this are one rule
  int minColGapPx = 8;
  int edgeGradient = 22;             // grey step that still separates two fills
  int lineContrast = 0;              // center-vs-flank contrast for faint rules (0 = off)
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

// Area- and short-side-aware working scale for morphological rule extraction.
// Prevents 1D extreme-aspect scrolling captures (e.g. 844x10130 = 8.55 MP) from
// having their short side crushed to ~130 px (which obliterates 1-px borders and
// sub-columns), while normalizing huge 2D high-DPI scans (e.g. 4800x3400 = 16.3 MP)
// so fixed-pixel morphological kernels stay scale-invariant.
inline double computeGridWorkScale(int rows, int cols) {
  const int fullLong = std::max(rows, cols);
  const int fullShort = std::min(rows, cols);
  if (fullLong <= 4000 || fullShort <= 0) return 1.0;
  const double area = static_cast<double>(rows) * static_cast<double>(cols);
  // Native-DPI 1D desktop scrolling screenshots (e.g. 844x10130 or 1657x11857, short side
  // <= 1800 px and area <= 24 MP) have 1-px screen gridlines: keep 1:1 pixel coordinates
  // without downscale blur or inverse-scale rounding drift, while normalizing huge 2D
  // high-DPI scans (e.g. 300-DPI A3 pages with short side > 1800 px).
  if (rows >= cols * 3 && fullShort <= 1800 && area <= 36000000.0) return 1.0;
  constexpr double kMaxWorkArea = 13500000.0;
  if (area <= kMaxWorkArea && fullShort <= 1400) return 1.0;
  double s = (area > kMaxWorkArea)
                 ? std::sqrt(kMaxWorkArea / area)
                 : (2400.0 / static_cast<double>(fullLong));
  const double minAllowedShort = std::min(static_cast<double>(fullShort), 1100.0);
  if (static_cast<double>(fullShort) * s < minAllowedShort) {
    s = minAllowedShort / static_cast<double>(fullShort);
  }
  return std::clamp(s, 0.25, 1.0);
}

inline int percentileInt(std::vector<int>& v, double pct, int fallback) {
  if (v.empty()) return fallback;
  const size_t idx =
      (size_t)std::clamp((int)std::lround((double)(v.size() - 1) * pct), 0, (int)v.size() - 1);
  std::nth_element(v.begin(), v.begin() + (std::ptrdiff_t)idx, v.end());
  return v[idx];
}

// Per-image photometric statistics used to calibrate rule-detection sensitivity
// without flooding noisy scans or uneven-illumination photographs.
struct GridContrastProfile {
  int bgLuminance = 255;  // 85th-percentile background brightness
  int noiseFloor = 0;     // 60th-percentile 1-px neighbor intensity diff
  int illumSpan = 0;      // max-min of 4-quadrant 85th-percentile backgrounds
  bool uniformBg() const { return noiseFloor <= 1 && illumSpan <= 8; }
};

inline GridContrastProfile estimateGridContrastProfile(const cv::Mat& gray) {
  GridContrastProfile prof;
  const int h = gray.rows, w = gray.cols;
  if (h < 4 || w < 4) return prof;

  const int stepY = std::max(1, h / 128);
  const int stepX = std::max(1, w / 128);
  std::vector<int> samples;
  std::vector<int> diffs;
  samples.reserve(16384);
  diffs.reserve(32768);

  const int midY = h / 2;
  const int midX = w / 2;
  std::vector<int> quad[4];
  for (int q = 0; q < 4; ++q) quad[q].reserve(4096);

  for (int y = 0; y < h; y += stepY) {
    const uchar* row = gray.ptr<uchar>(y);
    const uchar* nextRow = (y + 1 < h) ? gray.ptr<uchar>(y + 1) : nullptr;
    for (int x = 0; x < w; x += stepX) {
      const int v = (int)row[x];
      samples.push_back(v);
      const int q = (y >= midY ? 2 : 0) + (x >= midX ? 1 : 0);
      quad[q].push_back(v);
      if (x + 1 < w) diffs.push_back(std::abs(v - (int)row[x + 1]));
      if (nextRow) diffs.push_back(std::abs(v - (int)nextRow[x]));
    }
  }

  prof.bgLuminance = percentileInt(samples, 0.85, 255);
  prof.noiseFloor = percentileInt(diffs, 0.60, 0);

  int qMin = 255, qMax = 0;
  for (int q = 0; q < 4; ++q) {
    if (quad[q].empty()) continue;
    const int qBg = percentileInt(quad[q], 0.85, prof.bgLuminance);
    qMin = std::min(qMin, qBg);
    qMax = std::max(qMax, qBg);
  }
  if (qMax >= qMin) prof.illumSpan = qMax - qMin;
  return prof;
}

enum class MaskTier {
  Standard = 0,  // original proven thresholds (Golden Test parity)
  Adaptive = 1,  // illumination-invariant directional residuals + noise-scaled thresholds
  High = 2,      // dash/dot-preserving bridging + ultra-faint rule sensitivity
};

inline WiredGridConfig makeAdaptiveConfig(const WiredGridConfig& base,
                                          const GridContrastProfile& prof, MaskTier tier) {
  if (tier == MaskTier::Standard) return base;
  WiredGridConfig cfg = base;
  if (tier == MaskTier::Adaptive) {
    cfg.lineProjMinRatio = std::min(base.lineProjMinRatio, 0.24);
    cfg.mergeEdgeThreshold = std::min(base.mergeEdgeThreshold, 0.36);
    cfg.edgeGradient = std::clamp(prof.noiseFloor * 2 + 10, 10, base.edgeGradient);
    cfg.lineContrast = std::clamp(prof.noiseFloor * 2 + 5, 5, 14);
  } else {
    cfg.lineProjMinRatio = std::min(base.lineProjMinRatio, 0.20);
    cfg.mergeEdgeThreshold = std::min(base.mergeEdgeThreshold, 0.30);
    cfg.edgeGradient = std::clamp(prof.noiseFloor * 2 + 7, 7, base.edgeGradient);
    cfg.lineContrast = std::clamp(prof.noiseFloor * 2 + 4, 4, 12);
  }
  return cfg;
}

// Builds the horizontal and vertical rule masks at the requested sensitivity tier.
// - Standard preserves the exact original neutral + adaptiveThreshold pipeline.
// - Adaptive adds 1D along-axis noise suppression (keeping 1-px perpendicular line
//   contrast intact), 1D directional BlackHat/TopHat residuals, illumination-safe
//   neutral gating, and directional Lab chroma gradients.
// - High suppresses thick/tall text strokes before applying directional dash-bridging
//   closing so dashed and dotted table borders connect without merging text lines.
// Preserve sharp horizontal luminance step boundaries (e.g. dark/colored header bands
// meeting white rows) while rejecting dense micro-font text lines whose 1-3px word gaps
// get bridged by MORPH_CLOSE(5,1): a genuine fill-band step edge is already continuous
// before closing (rawFrac >= 0.78) and smooth along x on both sides (max(dxUp, dxDn) < 22).
inline void appendSmoothHorizontalStepEdges(const cv::Mat& gray, int stepLen, int stepThresh,
                                            cv::Mat* hm) {
  if (!hm || hm->empty() || gray.empty() || gray.rows < 3 || gray.cols < 40) return;
  const int h = gray.rows, w = gray.cols;
  cv::Mat hPos = cv::Mat::zeros(h, w, CV_8UC1);
  cv::Mat hNeg = cv::Mat::zeros(h, w, CV_8UC1);
  for (int y = 1; y + 1 < h; ++y) {
    const uchar* up = gray.ptr<uchar>(y - 1);
    const uchar* dn = gray.ptr<uchar>(y + 1);
    uchar* pDst = hPos.ptr<uchar>(y);
    uchar* nDst = hNeg.ptr<uchar>(y);
    for (int x = 0; x < w; ++x) {
      const int diff = (int)dn[x] - (int)up[x];
      if (diff >= stepThresh) pDst[x] = 255;
      else if (diff <= -stepThresh) nDst[x] = 255;
    }
  }
  cv::Mat kClose = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 1));
  cv::Mat kH = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(stepLen, 1));
  cv::Mat pClosed, nClosed, pOpen, nOpen;
  cv::morphologyEx(hPos, pClosed, cv::MORPH_CLOSE, kClose);
  cv::morphologyEx(hNeg, nClosed, cv::MORPH_CLOSE, kClose);
  cv::morphologyEx(pClosed, pOpen, cv::MORPH_OPEN, kH);
  cv::morphologyEx(nClosed, nOpen, cv::MORPH_OPEN, kH);

  auto rowMaskedDx = [&](int yy, const uchar* op) -> double {
    if (yy < 0 || yy >= h) return 999.0;
    const uchar* rp = gray.ptr<uchar>(yy);
    long long sumDx = 0;
    int dxCnt = 0;
    for (int x = 0; x + 1 < w; ++x) {
      if (!op[x]) continue;
      sumDx += std::abs((int)rp[x + 1] - (int)rp[x]);
      ++dxCnt;
    }
    return dxCnt > 0 ? ((double)sumDx / (double)dxCnt) : 999.0;
  };

  auto filterAndOr = [&](const cv::Mat& raw, const cv::Mat& opened) {
    for (int y = 1; y + 1 < h; ++y) {
      const uchar* op = opened.ptr<uchar>(y);
      const uchar* rp = raw.ptr<uchar>(y);
      int cnt = 0, rawHits = 0;
      for (int x = 0; x < w; ++x) {
        if (!op[x]) continue;
        ++cnt;
        if (rp[x]) ++rawHits;
      }
      if (cnt == 0) continue;
      const double rawFrac = (double)rawHits / (double)cnt;
      const double dxUp = rowMaskedDx(y - 1, op);
      const double dxDn = rowMaskedDx(y + 1, op);
      const bool isSmoothStep = (rawFrac >= 0.78 && std::max(dxUp, dxDn) < 22.0);
      // Thin 1-2px dotted/dashed horizontal borders have periodic steps (rawFrac >= 0.25)
      // sandwiched between smooth background rows on both sides (whereas >=4px text lines
      // stay high-oscillation across y+2/y+3 or y-2/y-3).
      const bool isThinDotted =
          (rawFrac >= 0.25 &&
           ((dxUp < 12.0 && std::min(rowMaskedDx(y + 2, op), rowMaskedDx(y + 3, op)) < 12.0) ||
            (dxDn < 12.0 && std::min(rowMaskedDx(y - 2, op), rowMaskedDx(y - 3, op)) < 12.0)));
      if (isSmoothStep || isThinDotted) {
        uchar* dst = hm->ptr<uchar>(y);
        for (int x = 0; x < w; ++x) {
          if (op[x]) dst[x] = 255;
        }
      }
    }
  };
  filterAndOr(hPos, pOpen);
  filterAndOr(hNeg, nOpen);
}

inline void extractGridLineMasksAdaptive(const cv::Mat& bgr, cv::Mat* hMask, cv::Mat* vMask,
                                         bool colorRules, MaskTier tier,
                                         GridContrastProfile* profileOut = nullptr,
                                         bool suppressDarkHalo = false) {
  // Deep-learning-first grid-line segmentation: when WiredLineUNet has predicted
  // clean semantic H/V masks for this exact image, consume them directly (plus sharp
  // horizontal step edges for borderless dark/colored headers) instead of CV morphology.
  if (const ActiveNeuralGridMasks* nm = currentNeuralGridMasks()) {
    if (nm->rows == bgr.rows && nm->cols == bgr.cols && nm->hMask && nm->vMask &&
        !nm->hMask->empty() && !nm->vMask->empty()) {
      *hMask = nm->hMask->clone();
      *vMask = nm->vMask->clone();
      if (profileOut) {
        cv::Mat grayP;
        cv::cvtColor(bgr, grayP, cv::COLOR_BGR2GRAY);
        *profileOut = estimateGridContrastProfile(grayP);
      }
      if (bgr.rows >= 3 && bgr.cols >= 40) {
        cv::Mat grayS;
        cv::cvtColor(bgr, grayS, cv::COLOR_BGR2GRAY);
        const int hLenS = std::clamp(bgr.cols / 40, 15, 45);
        const int stepLenS = std::max(hLenS * 3, bgr.cols / 5);
        appendSmoothHorizontalStepEdges(grayS, stepLenS, 42, hMask);
      }
      return;
    }
  }

  const double maskWorkScale = computeGridWorkScale(bgr.rows, bgr.cols);
  if (maskWorkScale < 0.999) {
    cv::Mat smallBgr;
    cv::resize(bgr, smallBgr,
               cv::Size(std::max(1, (int)std::lround(bgr.cols * maskWorkScale)),
                        std::max(1, (int)std::lround(bgr.rows * maskWorkScale))),
               0, 0, cv::INTER_AREA);
    cv::Mat smallH, smallV;
    extractGridLineMasksAdaptive(smallBgr, &smallH, &smallV, colorRules, tier, profileOut,
                                 suppressDarkHalo);
    cv::resize(smallH, *hMask, bgr.size(), 0, 0, cv::INTER_NEAREST);
    cv::resize(smallV, *vMask, bgr.size(), 0, 0, cv::INTER_NEAREST);
    return;
  }

  const int h = bgr.rows, w = bgr.cols;
  cv::Mat gray;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
  const int hLen = std::clamp(w / 40, 15, 45);
  // Keep vertical opening kernel taller than a single character stroke when the image is
  // tall enough, so vertically aligned CJK strokes never fabricate spurious column rules.
  const int vLen = (h >= 240) ? std::clamp(h / 22, 24, 48) : std::clamp(h / 40, 15, 45);

  auto addStepEdges = [&](cv::Mat* hm) {
    const int stepLen = std::max(hLen * 3, w / 5);
    appendSmoothHorizontalStepEdges(gray, stepLen, 38, hm);
  };

  if (tier == MaskTier::Standard) {
    if (profileOut) *profileOut = GridContrastProfile{};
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

    cv::Mat adaptDark, adaptLight, blurred, dark;
    cv::adaptiveThreshold(gray, adaptDark, 255, cv::ADAPTIVE_THRESH_MEAN_C,
                          cv::THRESH_BINARY_INV, 15, 6);
    cv::adaptiveThreshold(gray, adaptLight, 255, cv::ADAPTIVE_THRESH_MEAN_C,
                          cv::THRESH_BINARY, 15, -6);
    cv::blur(gray, blurred, cv::Size(15, 15));
    cv::threshold(blurred, dark, 139, 255, cv::THRESH_BINARY_INV);
    cv::bitwise_and(adaptLight, dark, adaptLight);
    if (suppressDarkHalo) {
      cv::Mat lightBg;
      cv::bitwise_not(dark, lightBg);
      cv::bitwise_and(adaptDark, lightBg, adaptDark);
    }

    cv::Mat cand;
    cv::bitwise_or(neutral, adaptDark, cand);
    cv::bitwise_or(cand, adaptLight, cand);

    // Colored / low-contrast rules (e.g. light blue or green financial grids) miss the
    // neutral channel; capture them via local Lab color-gradient ridges. Opt-in on the
    // Standard tier so coloured cell fills never perturb ordinary tables by default.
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
    addStepEdges(hMask);
    cv::dilate(*hMask, thick, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 1)));
    cv::erode(thick, *hMask, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 1)));
    cv::dilate(*vMask, thick, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, 5)));
    cv::erode(thick, *vMask, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, 5)));
    return;
  }

  const GridContrastProfile prof = estimateGridContrastProfile(gray);
  if (profileOut) *profileOut = prof;
  const bool isHigh = (tier == MaskTier::High);

  // On clean uniform backgrounds, raising neutralMax near bgLuminance recovers very
  // faint borders (#EFEFEF / #F5F5F5). On uneven or noisy scans, skip global neutral
  // thresholding so illumination gradients never flood the mask.
  cv::Mat neutral = cv::Mat::zeros(h, w, CV_8UC1);
  if (prof.uniformBg()) {
    const int neutralMax = std::clamp(prof.bgLuminance - (isHigh ? 3 : 4), 215, 251);
    const int chromaMax = isHigh ? 40 : 34;
    for (int y = 0; y < h; ++y) {
      const uchar* row = bgr.ptr<uchar>(y);
      uchar* out = neutral.ptr<uchar>(y);
      for (int x = 0; x < w; ++x) {
        const int b = row[3 * x], g = row[3 * x + 1], r = row[3 * x + 2];
        const int hi = std::max({b, g, r});
        const int lo = std::min({b, g, r});
        out[x] = (uchar)((hi - lo <= chromaMax && hi <= neutralMax && hi >= 35) ? 255 : 0);
      }
    }
  }

  // 1D along-axis smoothing attenuates Gaussian/JPEG noise without blurring away 1-px
  // perpendicular rule contrast.
  cv::Mat smoothH = gray, smoothV = gray;
  if (prof.noiseFloor >= 2) {
    cv::blur(gray, smoothH, cv::Size(5, 1));
    cv::blur(gray, smoothV, cv::Size(1, 5));
  }

  const int adaptWin = 21;
  const int adaptC = std::clamp(prof.noiseFloor * 2 + (isHigh ? 2 : 3), 2, 8);
  cv::Mat adaptDarkH, adaptDarkV, adaptLightH, adaptLightV, blurred, dark;
  cv::adaptiveThreshold(smoothH, adaptDarkH, 255, cv::ADAPTIVE_THRESH_MEAN_C,
                        cv::THRESH_BINARY_INV, adaptWin, adaptC);
  cv::adaptiveThreshold(smoothV, adaptDarkV, 255, cv::ADAPTIVE_THRESH_MEAN_C,
                        cv::THRESH_BINARY_INV, adaptWin, adaptC);
  cv::adaptiveThreshold(smoothH, adaptLightH, 255, cv::ADAPTIVE_THRESH_MEAN_C,
                        cv::THRESH_BINARY, adaptWin, -adaptC);
  cv::adaptiveThreshold(smoothV, adaptLightV, 255, cv::ADAPTIVE_THRESH_MEAN_C,
                        cv::THRESH_BINARY, adaptWin, -adaptC);
  cv::blur(gray, blurred, cv::Size(15, 15));
  cv::threshold(blurred, dark, 139, 255, cv::THRESH_BINARY_INV);
  cv::bitwise_and(adaptLightH, dark, adaptLightH);
  cv::bitwise_and(adaptLightV, dark, adaptLightV);
  if (suppressDarkHalo) {
    cv::Mat lightBg;
    cv::bitwise_not(dark, lightBg);
    cv::bitwise_and(adaptDarkH, lightBg, adaptDarkH);
    cv::bitwise_and(adaptDarkV, lightBg, adaptDarkV);
  }

  // 1D directional BlackHat / TopHat perpendicular to the rule direction isolates thin
  // dark/light rules even under strong illumination gradients.
  const int resThresh = std::clamp(prof.noiseFloor * 2 + (isHigh ? 4 : 6), 4, 16);
  cv::Mat bhH, thH, bhV, thV, bhHM, thHM, bhVM, thVM;
  cv::morphologyEx(smoothH, bhH, cv::MORPH_BLACKHAT,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, 7)));
  cv::morphologyEx(smoothH, thH, cv::MORPH_TOPHAT,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, 7)));
  cv::threshold(bhH, bhHM, resThresh, 255, cv::THRESH_BINARY);
  cv::threshold(thH, thHM, resThresh, 255, cv::THRESH_BINARY);
  cv::bitwise_and(thHM, dark, thHM);

  cv::morphologyEx(smoothV, bhV, cv::MORPH_BLACKHAT,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(7, 1)));
  cv::morphologyEx(smoothV, thV, cv::MORPH_TOPHAT,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(7, 1)));
  cv::threshold(bhV, bhVM, resThresh, 255, cv::THRESH_BINARY);
  cv::threshold(thV, thVM, resThresh, 255, cv::THRESH_BINARY);
  cv::bitwise_and(thVM, dark, thVM);

  cv::Mat candH, candV;
  cv::bitwise_or(neutral, adaptDarkH, candH);
  cv::bitwise_or(candH, adaptLightH, candH);
  cv::bitwise_or(candH, bhHM, candH);
  cv::bitwise_or(candH, thHM, candH);

  cv::bitwise_or(neutral, adaptDarkV, candV);
  cv::bitwise_or(candV, adaptLightV, candV);
  cv::bitwise_or(candV, bhVM, candV);
  cv::bitwise_or(candV, thVM, candV);

  // Directional Lab chroma gradients capture faint colored borders along each axis
  // without leaking perpendicular fill boundaries into the opposite orientation.
  const int labThresh = std::clamp(prof.noiseFloor * 3 + (isHigh ? 10 : 14), 10, 28);
  cv::Mat lab;
  cv::cvtColor(bgr, lab, cv::COLOR_BGR2Lab);
  std::vector<cv::Mat> labCh;
  cv::split(lab, labCh);
  for (int c = 1; c < 3; ++c) {
    cv::Mat gx, gy, ax, ay, thChH, thChV;
    cv::Sobel(labCh[(size_t)c], gy, CV_16S, 0, 1, 3);
    cv::Sobel(labCh[(size_t)c], gx, CV_16S, 1, 0, 3);
    cv::convertScaleAbs(gy, ay);
    cv::convertScaleAbs(gx, ax);
    cv::threshold(ay, thChH, labThresh, 255, cv::THRESH_BINARY);
    cv::threshold(ax, thChV, labThresh, 255, cv::THRESH_BINARY);
    cv::bitwise_or(candH, thChH, candH);
    cv::bitwise_or(candV, thChV, candV);
  }

  cv::Mat tmp;
  if (isHigh) {
    // Remove text-like strokes (>= 6 px perpendicular, dilated by 5x5 to strip letter
    // caps/serifs) before dash-bridging so dashed/dotted rules connect cleanly while
    // adjacent glyphs do not fuse into phantom rules.
    cv::Mat tallH, invTallH, thinH, bridgedH;
    cv::morphologyEx(candH, tallH, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, 6)));
    cv::dilate(tallH, tallH, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 5)));
    cv::bitwise_not(tallH, invTallH);
    cv::bitwise_and(candH, invTallH, thinH);
    const int dashH = std::clamp(w / 90, 7, 13);
    cv::morphologyEx(thinH, bridgedH, cv::MORPH_CLOSE,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(dashH, 1)));
    cv::morphologyEx(bridgedH, *hMask, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hLen, 1)));

    cv::Mat wideV, invWideV, thinV, bridgedV;
    cv::morphologyEx(candV, wideV, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(6, 1)));
    cv::dilate(wideV, wideV, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 5)));
    cv::bitwise_not(wideV, invWideV);
    cv::bitwise_and(candV, invWideV, thinV);
    const int dashV = std::clamp(h / 90, 7, 13);
    cv::morphologyEx(thinV, bridgedV, cv::MORPH_CLOSE,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, dashV)));
    cv::morphologyEx(bridgedV, *vMask, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, vLen)));
  } else {
    cv::morphologyEx(candH, *hMask, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hLen, 1)));
    cv::morphologyEx(candV, *vMask, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, vLen)));

    cv::Mat thick, inv;
    cv::morphologyEx(candH, thick, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hLen, 7)));
    cv::bitwise_not(thick, inv);
    cv::bitwise_and(*hMask, inv, *hMask);
    cv::morphologyEx(candV, thick, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(7, vLen)));
    cv::bitwise_not(thick, inv);
    cv::bitwise_and(*vMask, inv, *vMask);
  }

  addStepEdges(hMask);
  cv::dilate(*hMask, tmp, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 1)));
  cv::erode(tmp, *hMask, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 1)));
  cv::dilate(*vMask, tmp, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, 5)));
  cv::erode(tmp, *vMask, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, 5)));
}

inline void extractGridLineMasks(const cv::Mat& bgr, cv::Mat* hMask, cv::Mat* vMask,
                                 bool colorRules) {
  extractGridLineMasksAdaptive(bgr, hMask, vMask, colorRules, MaskTier::Standard, nullptr);
}

// Reject phantom horizontal rules fabricated from dense micro-font text lines (e.g.
// 6-8 px multi-line paragraphs where hLen=15px or WiredLineUNet merges anti-aliased
// horizontal glyph strokes into spurious lines across OCR text boxes).
// Physics invariant: a genuine horizontal table border has smooth along-x grayscale
// luminance (low mean |gray(y,x+1)-gray(y,x)|, typically 0..18), whereas a row of
// dense text oscillates sharply every 2-3 px between vertical glyph stems and white
// gaps (mean |dx| = 65..110) while overlapping OCR text boxes.
inline void sanitizeHorizontalMaskAgainstOcrText(const cv::Mat& bgr, const cv::Mat& gray,
                                                 cv::Mat* hMask, const cv::Mat& vMask,
                                                 const std::vector<OcrBox>& ocrBoxes) {
  if (!hMask || hMask->empty() || gray.empty() || gray.size() != hMask->size() ||
      bgr.empty() || bgr.size() != hMask->size() || ocrBoxes.size() < 8) {
    return;
  }
  const int h = hMask->rows, w = hMask->cols;
  int xFirst = -1, xLast = -1;
  if (!vMask.empty() && vMask.size() == hMask->size()) {
    for (int x = 0; x < w; ++x) {
      if (cv::countNonZero(vMask.col(x)) >= h / 4) {
        if (xFirst < 0) xFirst = x;
        xLast = x;
      }
    }
  }
  if (xFirst < 0 || xLast - xFirst + 1 < 40) {
    xFirst = 0;
    xLast = w - 1;
  }
  const int effW = xLast - xFirst + 1;
  const int minRowPx = std::max(6, (int)(effW * 0.05));

  struct TextRect { int x1, x2, y1, y2; };
  std::vector<TextRect> tRects;
  tRects.reserve(ocrBoxes.size());
  for (const auto& b : ocrBoxes) {
    if (b.text.empty()) continue;
    const double bh = b.rect.y2 - b.rect.y1;
    const double bw = b.rect.x2 - b.rect.x1;
    if (bh < 4.0 || bw < 6.0) continue;
    const int yr1 = std::clamp((int)std::floor(b.rect.y1), 0, h - 1);
    const int yr2 = std::clamp((int)std::ceil(b.rect.y2), 0, h - 1);
    const int xr1 = std::clamp((int)std::floor(b.rect.x1), 0, w - 1);
    const int xr2 = std::clamp((int)std::ceil(b.rect.x2), 0, w - 1);
    if (xr2 > xr1 && yr2 >= yr1) tRects.push_back({xr1, xr2, yr1, yr2});
  }
  if (tRects.size() < 6) return;

  const int bgLuma = estimateGridContrastProfile(gray).bgLuminance;
  const double darkRuleMaxMean = (double)std::max(150, bgLuma - 14);
  std::vector<char> clearRow((size_t)h, static_cast<char>(0));
  std::vector<char> xText((size_t)w, static_cast<char>(0));
  auto measureRowStats = [&](int yy, const uchar* mRow, double* outVal, double* outDx,
                             double* outChroma, double* outNonBgFrac) -> bool {
    const uchar* gRow = gray.ptr<uchar>(yy);
    const uchar* bRow = bgr.ptr<uchar>(yy);
    long long sumDx = 0, sumVal = 0, sumChroma = 0;
    int cntDx = 0, cntVal = 0, cntNonBg = 0;
    const int nonBgCut = std::max(160, bgLuma - 12);
    for (int x = xFirst; x <= xLast; ++x) {
      if (!mRow[x]) continue;
      sumVal += gRow[x];
      const int pb = bRow[3 * x], pg = bRow[3 * x + 1], pr = bRow[3 * x + 2];
      const int ch = std::max({pb, pg, pr}) - std::min({pb, pg, pr});
      sumChroma += ch;
      if ((int)gRow[x] <= nonBgCut || ch >= 12) ++cntNonBg;
      ++cntVal;
      if (x < xLast) {
        sumDx += std::abs((int)gRow[x + 1] - (int)gRow[x]);
        ++cntDx;
      }
    }
    if (cntVal == 0 || cntDx == 0) return false;
    *outVal = (double)sumVal / (double)cntVal;
    *outDx = (double)sumDx / (double)cntDx;
    *outChroma = (double)sumChroma / (double)cntVal;
    *outNonBgFrac = (double)cntNonBg / (double)cntVal;
    return true;
  };
  for (int y = 0; y < h; ++y) {
    const uchar* mRow = hMask->ptr<uchar>(y);
    int rulePx = 0;
    for (int x = xFirst; x <= xLast; ++x) {
      if (mRow[x]) ++rulePx;
    }
    if (rulePx < minRowPx) continue;

    // Check whether ANY row in [y-1..y+1] is a genuine horizontal rule:
    // (a) smooth dark/gray border (continuous along x: high nonBgFrac & low oscillation
    //     relative to darkness drop — invariant to partial-width text columns),
    // (b) smooth chromatic border (colored Excel gridline),
    // (c) thin 1px dotted/dashed border sandwiched between smooth background rows on
    //     both sides (dx(yy-1) < 12 && dx(yy+1) < 12, unlike >=4px text lines), or
    // (d) smooth fill step-edge / white border inside a dark or shaded band.
    bool hasRealRule = false;
    const int yLo = std::max(0, y - 1);
    const int yHi = std::min(h - 1, y + 1);
    for (int yy = yLo; yy <= yHi; ++yy) {
      double mv = 255.0, mdx = 255.0, mch = 0.0, nbg = 0.0;
      if (measureRowStats(yy, mRow, &mv, &mdx, &mch, &nbg)) {
        const double drop = std::max(1.0, (double)bgLuma - mv);
        const double oscRatio = mdx / drop;
        const bool isSmoothRule =
            (mv <= darkRuleMaxMean || mch >= 14.0) && nbg >= 0.58 && mdx < 32.0 &&
            oscRatio < 0.48;
        bool isThinDottedRule = false;
        if (!isSmoothRule && mv <= darkRuleMaxMean && nbg >= 0.25 && yy >= 1 && yy + 1 < h) {
          double mvU = 255.0, mdxU = 999.0, mchU = 0.0, nbgU = 0.0;
          double mvD = 255.0, mdxD = 999.0, mchD = 0.0, nbgD = 0.0;
          if (measureRowStats(yy - 1, mRow, &mvU, &mdxU, &mchU, &nbgU) &&
              measureRowStats(yy + 1, mRow, &mvD, &mdxD, &mchD, &nbgD) &&
              mdxU < 12.0 && mdxD < 12.0) {
            isThinDottedRule = true;
          }
        }
        if (isSmoothRule || isThinDottedRule) {
          hasRealRule = true;
          break;
        }
      }
    }
    if (!hasRealRule && y >= 2 && y + 2 < h) {
      double mvA = 255.0, mdxA = 255.0, mchA = 0.0, nbgA = 0.0;
      double mvB = 255.0, mdxB = 255.0, mchB = 0.0, nbgB = 0.0;
      if (measureRowStats(y - 2, mRow, &mvA, &mdxA, &mchA, &nbgA) &&
          measureRowStats(y + 2, mRow, &mvB, &mdxB, &mchB, &nbgB)) {
        const bool smoothA = (mdxA < 22.0) && (mdxA / std::max(1.0, (double)bgLuma - mvA) < 0.45 ||
                                               mvA > darkRuleMaxMean);
        const bool smoothB = (mdxB < 22.0) && (mdxB / std::max(1.0, (double)bgLuma - mvB) < 0.45 ||
                                               mvB > darkRuleMaxMean);
        if (smoothA && smoothB &&
            ((std::fabs(mvA - mvB) >= 10.0 && std::max(nbgA, nbgB) >= 0.55) ||
             (std::min(mvA, mvB) <= (double)(bgLuma - 24) && std::max(nbgA, nbgB) >= 0.60) ||
             (std::max(mchA, mchB) >= 14.0 && std::max(nbgA, nbgB) >= 0.55))) {
          hasRealRule = true;
        }
      }
    }
    if (hasRealRule) continue;

    // Gate strictly on rows that actually overlap or touch (within 2px) OCR text boxes,
    // so genuine dotted/dashed borders sitting in open inter-row padding (e.g. 1px black/
    // white alternating borders whose flanks are bright paper) are never disturbed.
    std::fill(xText.begin() + xFirst, xText.begin() + xLast + 1, static_cast<char>(0));
    bool anyText = false;
    for (const auto& tr : tRects) {
      if (y < tr.y1 - 2 || y > tr.y2 + 2) continue;
      anyText = true;
      const int a = std::max(xFirst, tr.x1 - 2);
      const int b = std::min(xLast, tr.x2 + 2);
      for (int x = a; x <= b; ++x) xText[(size_t)x] = 1;
    }
    if (!anyText) continue;

    const uchar* gRowY = gray.ptr<uchar>(y);
    const int nonBgCutY = std::max(160, bgLuma - 12);
    int textHitPx = 0, darkTotPx = 0, darkInTextPx = 0;
    for (int x = xFirst; x <= xLast; ++x) {
      if (!mRow[x]) continue;
      const bool inT = (xText[(size_t)x] != 0);
      if (inT) ++textHitPx;
      if ((int)gRowY[x] <= nonBgCutY) {
        ++darkTotPx;
        if (inT) ++darkInTextPx;
      }
    }
    const double textOverlapFrac = (double)textHitPx / (double)rulePx;
    const double darkInTextFrac =
        darkTotPx > 0 ? ((double)darkInTextPx / (double)darkTotPx) : 0.0;
    double selfVal = 255.0, selfDx = 0.0, selfChroma = 0.0, selfNbg = 0.0;
    const bool pureBlankGhost =
        textOverlapFrac >= 0.25 &&
        measureRowStats(y, mRow, &selfVal, &selfDx, &selfChroma, &selfNbg) &&
        selfVal > darkRuleMaxMean && selfChroma < 14.0;
    if (pureBlankGhost || textOverlapFrac >= 0.30 ||
        (darkTotPx >= 4 && darkInTextFrac >= 0.65)) {
      clearRow[(size_t)y] = 1;
    }
  }
  for (int y = 0; y < h; ++y) {
    if (clearRow[(size_t)y]) hMask->row(y).setTo(0);
  }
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

  // Measure OCR text height early so peak clustering adapts to high-DPI scans
  // (where double/thick borders span more pixels) without merging tight rows on
  // ordinary screenshots.
  std::vector<double> heights;
  double ocrMinY = 1e18, ocrMaxY = -1e18;
  for (const auto& b : ocrBoxes) {
    if (b.text.empty()) continue;
    heights.push_back(b.rect.y2 - b.rect.y1);
    ocrMinY = std::min(ocrMinY, b.rect.y1);
    ocrMaxY = std::max(ocrMaxY, b.rect.y2);
  }
  const double medH = medianOr(heights, 10.0);
  const int effMinRowGap =
      std::max(cfg.minRowGapPx, std::clamp((int)std::lround(medH * 0.45), 6, 18));

  std::vector<char> rowKeep((size_t)h, 0), colKeep((size_t)w, 0);
  for (int y = yFirst; y <= yLast; ++y) rowKeep[(size_t)y] = rowProj[(size_t)y] >= rowThresh;
  for (int x = xFirst; x <= xLast; ++x) colKeep[(size_t)x] = colProj[(size_t)x] >= colThresh;

  *ys = clusterProjectionPeaks(rowProj, rowKeep, effMinRowGap);

  // Preserve single-row partial vertical rules (e.g. a form where only 1-2 rows split
  // into sub-columns while the other rows span full width) so DSU keeps them where drawn
  // and merges elsewhere. Require the row band to be clearly taller than a single line of
  // text and the vertical rule to span >= 90% of that row band.
  std::vector<int> colProjForCluster = colProj;
  std::vector<char> colKeepAll = colKeep;
  std::vector<char> partialVCols((size_t)w, 0);
  if (ys->size() >= 3) {
    const int minPartialBandH = std::max(24, (int)std::lround(medH * 1.4));
    std::vector<int> colBandCount((size_t)w, 0);
    for (size_t ri = 0; ri + 1 < ys->size(); ++ri) {
      const int y0 = (*ys)[ri], y1 = (*ys)[ri + 1];
      const int bandH = y1 - y0;
      if (bandH < minPartialBandH) continue;
      const int need = (int)(bandH * 0.90);
      std::fill(colBandCount.begin() + xFirst, colBandCount.begin() + xLast + 1, 0);
      for (int y = y0; y < y1; ++y) {
        const uchar* vp = vMask.ptr<uchar>(y);
        for (int x = xFirst; x <= xLast; ++x) colBandCount[(size_t)x] += vp[x] ? 1 : 0;
      }
      for (int x = xFirst; x <= xLast; ++x) {
        const int best = std::max({colBandCount[(size_t)x],
                                   x > xFirst ? colBandCount[(size_t)x - 1] : 0,
                                   x < xLast ? colBandCount[(size_t)x + 1] : 0});
        if (best >= need) {
          colKeepAll[(size_t)x] = 1;
          partialVCols[(size_t)x] = 1;
          if (colProjForCluster[(size_t)x] < 1) colProjForCluster[(size_t)x] = 1;
        }
      }
    }
  }
  *xs = clusterProjectionPeaks(colProjForCluster, colKeepAll, cfg.minColGapPx);

  // Reject phantom vertical rules caused by vertically aligned character strokes across
  // rows with repeated prefixes (e.g. CJK radicals or aligned punctuation). A genuine
  // vertical table rule spans continuously across inter-row whitespace rather than only
  // appearing as disconnected glyph-height strokes inside OCR text boxes.
  if (xs->size() >= 2 && effH > 0) {
    const int minContigV =
        std::min((int)(effH * 0.55), std::max((int)std::lround(medH * 2.0), (int)(effH * 0.22)));
    std::vector<int> filteredXs;
    filteredXs.reserve(xs->size());
    for (size_t idx = 0; idx < xs->size(); ++idx) {
      const int x = (*xs)[idx];
      const int lx0 = std::max(0, x - 2), lx1 = std::min(w, x + 3);
      bool isConfirmedPartialV = false;
      for (int xx = lx0; xx < lx1; ++xx) {
        if (partialVCols[(size_t)xx]) {
          isConfirmedPartialV = true;
          break;
        }
      }
      int bestRun = 0, curRun = 0, gap = 0;
      for (int y = yFirst; y <= yLast; ++y) {
        bool hit = false;
        const uchar* vp = vMask.ptr<uchar>(y);
        for (int xx = lx0; xx < lx1; ++xx) {
          if (vp[xx]) {
            hit = true;
            break;
          }
        }
        if (hit) {
          curRun += 1 + gap;
          gap = 0;
          if (curRun > bestRun) bestRun = curRun;
        } else {
          ++gap;
          if (gap > 4) {
            curRun = 0;
            gap = 0;
          }
        }
      }
      if (!isConfirmedPartialV && bestRun < minContigV) continue;

      // For interior vertical rules, if the line cuts strictly through the interior of
      // >= 2 OCR text boxes while having almost no support in the whitespace outside
      // those boxes, it is aligned text strokes rather than a column rule.
      if (!ocrBoxes.empty() && idx > 0 && idx + 1 < xs->size()) {
        const double pad = std::max(4.0, medH * 0.45);
        int bisectedBoxes = 0;
        std::vector<char> inText((size_t)(yLast - yFirst + 1), 0);
        for (const auto& b : ocrBoxes) {
          if (b.text.empty()) continue;
          if ((double)x > b.rect.x1 + pad && (double)x < b.rect.x2 - pad) {
            ++bisectedBoxes;
            const int by0 = std::clamp((int)std::floor(b.rect.y1) - 1, yFirst, yLast);
            const int by1 = std::clamp((int)std::ceil(b.rect.y2) + 1, yFirst, yLast);
            for (int y = by0; y <= by1; ++y) inText[(size_t)(y - yFirst)] = 1;
          }
        }
        if (bisectedBoxes >= 2) {
          int outRows = 0, outHits = 0;
          for (int y = yFirst; y <= yLast; ++y) {
            if (inText[(size_t)(y - yFirst)]) continue;
            ++outRows;
            const uchar* vp = vMask.ptr<uchar>(y);
            for (int xx = lx0; xx < lx1; ++xx) {
              if (vp[xx]) {
                ++outHits;
                break;
              }
            }
          }
          if (outRows >= 12 && (double)outHits / (double)outRows < 0.18) continue;
        }
      }
      filteredXs.push_back(x);
    }
    *xs = std::move(filteredXs);
  }

  if (ys->size() < 2 || xs->size() < 2) return false;  // < 2 vertical rules: cannot form a wired grid
  const double margin = std::max(10.0, medH * 0.5);
  if (!ocrBoxes.empty()) {
    const int tableY0 = ys->front();
    const int tableY1 = ys->back();
    double inTableMinX = 1e18, inTableMaxX = -1e18;
    for (const auto& b : ocrBoxes) {
      if (b.text.empty()) continue;
      const double cy = 0.5 * (b.rect.y1 + b.rect.y2);
      if (cy >= tableY0 && cy <= tableY1) {
        inTableMinX = std::min(inTableMinX, b.rect.x1);
        inTableMaxX = std::max(inTableMaxX, b.rect.x2);
      }
    }
    if (ys->front() > (int)(medH * 0.5) && ocrMinY < ys->front() - margin)
      ys->insert(ys->begin(), 0);
    if (ys->back() < h - 1 && ocrMaxY > ys->back() + margin) ys->push_back(h - 1);
    if (xs->front() > 2 && inTableMinX < xs->front() - 10) xs->insert(xs->begin(), 0);
    if (xs->back() < w - 1 && inTableMaxX > xs->back() + 10) xs->push_back(w - 1);
  }

  // A grid with far fewer columns than the structure model cannot be trusted
  // (a three-line table has no internal vertical rules at all, so C <= 1). Two-column
  // wired forms have 3 vertical rules (left border, divider, right border -> C == 2).
  // Lift the upper `outerCols * 2 + 6` ceiling when physical rules form a verified
  // periodic closed-cell matrix (e.g. a 31-day monthly Habit Tracker where SLANet 488px
  // collapsed dozens of blank day columns).
  const int C = (int)xs->size() - 1;
  if (C < 2) return false;
  if (C == 2 && outerCols > 3) return false;
  const bool isPeriodic = table_candidates::analyzeGridPeriodicity(*xs, *ys).isPeriodicGrid();
  if (outerCols > 0 && (C < outerCols / 2 || (!isPeriodic && C > outerCols * 2 + 6))) {
    return false;
  }
  return true;
}

// True when the shared border between two atoms is drawn. The rule mask is the
// primary signal; a grey step across the border also counts, because a rule tinted
// by a coloured fill disappears from the neutral mask while the fills still differ.
inline double borderCoverage(const cv::Mat& mask, const cv::Mat& gray, bool vertical,
                             int x, int y, int span, int gradient, int lineContrast = 0,
                             const cv::Mat* bgr = nullptr) {
  if (span <= 0) return 0.0;
  const int h = mask.rows, w = mask.cols;
  const bool useBgr =
      (bgr != nullptr && bgr->type() == CV_8UC3 && bgr->rows == h && bgr->cols == w);
  int drawn = 0, total = 0;

  auto computeFillStep = [&](const std::vector<int>& flankA, const std::vector<int>& flankB,
                             int* stepSignOut) -> bool {
    *stepSignOut = 0;
    if (flankA.empty() || flankB.empty()) return false;
    std::vector<int> a = flankA, b = flankB;
    const int p75A = percentileInt(a, 0.75, 255);
    const int p75B = percentileInt(b, 0.75, 255);
    const int p25A = percentileInt(a, 0.25, 0);
    const int p25B = percentileInt(b, 0.25, 0);
    int diff = 0;
    if (p75A >= 128 && p75B >= 128) {
      diff = p75A - p75B;
    } else if (p25A < 128 && p25B < 128) {
      diff = p25A - p25B;
    } else {
      diff = p75A - p75B;
    }
    if (std::abs(diff) <= gradient) return false;
    *stepSignOut = (diff > 0) ? 1 : -1;
    return true;
  };

  auto isSaturated = [](const cv::Vec3b& px) -> bool {
    const int mn = std::min({(int)px[0], (int)px[1], (int)px[2]});
    const int mx = std::max({(int)px[0], (int)px[1], (int)px[2]});
    return (mx - mn) >= 24;
  };

  if (vertical) {
    const int x0 = std::max(0, x - 2), x1 = std::min(w, x + 3);
    const int gl = std::max(0, x - 4), gr = std::min(w - 1, x + 4);
    const int cx0 = std::max(0, x - 1), cx1 = std::min(w - 1, x + 1);
    std::vector<int> flankL, flankR;
    flankL.reserve((size_t)span);
    flankR.reserve((size_t)span);
    std::vector<int> bgrL[3], bgrR[3];
    if (useBgr) {
      for (int ch = 0; ch < 3; ++ch) {
        bgrL[ch].reserve((size_t)span);
        bgrR[ch].reserve((size_t)span);
      }
    }
    for (int yy = y; yy < y + span; ++yy) {
      flankL.push_back((int)gray.at<uchar>(yy, gl));
      flankR.push_back((int)gray.at<uchar>(yy, gr));
      if (useBgr) {
        const cv::Vec3b& pl = bgr->at<cv::Vec3b>(yy, gl);
        const cv::Vec3b& pr = bgr->at<cv::Vec3b>(yy, gr);
        for (int ch = 0; ch < 3; ++ch) {
          bgrL[ch].push_back((int)pl[ch]);
          bgrR[ch].push_back((int)pr[ch]);
        }
      }
    }
    int stepSign = 0;
    const bool hasFillStep = computeFillStep(flankL, flankR, &stepSign);
    int chSign[3] = {0, 0, 0};
    bool hasChStep[3] = {false, false, false};
    if (useBgr) {
      for (int ch = 0; ch < 3; ++ch) hasChStep[ch] = computeFillStep(bgrL[ch], bgrR[ch], &chSign[ch]);
    }
    for (int i = 0; i < span; ++i) {
      const int yy = y + i;
      bool hit = cv::countNonZero(mask.row(yy).colRange(x0, x1)) > 0;
      if (!hit) {
        const int vl = flankL[(size_t)i];
        const int vr = flankR[(size_t)i];
        if (hasFillStep && (vl - vr) * stepSign > gradient) {
          hit = true;
        } else if (useBgr) {
          for (int ch = 0; ch < 3; ++ch) {
            if (hasChStep[ch] && (bgrL[ch][(size_t)i] - bgrR[ch][(size_t)i]) * chSign[ch] > gradient) {
              hit = true;
              break;
            }
          }
        }
        if (!hit && lineContrast > 0) {
          // A thin rule between two identical fills has vl == vr; detect its local
          // luminance dip or ridge relative to the two flanks.
          const int flank = (vl + vr) / 2;
          const uchar* grow = gray.ptr<uchar>(yy);
          int bestDev = 0;
          for (int cx = cx0; cx <= cx1; ++cx)
            bestDev = std::max(bestDev, std::abs((int)grow[cx] - flank));
          if (bestDev > lineContrast) hit = true;
        } else if (!hit && std::abs(vl - vr) <= gradient && (vl + vr) < 320) {
          // Thin light-on-dark rule between matching dark fills (e.g. light vertical
          // dividers inside a dark-blue header row, which dark-polarity vMask drops):
          // require the center pixel to be brighter than BOTH flanks so one-sided
          // text ink next to a column boundary does not false-trigger.
          const int ridgeThresh = std::max(20, gradient);
          const uchar* grow = gray.ptr<uchar>(yy);
          for (int cx = cx0; cx <= cx1; ++cx) {
            const int dl = (int)grow[cx] - vl;
            const int dr = (int)grow[cx] - vr;
            if (dl > ridgeThresh && dr > ridgeThresh) {
              hit = true;
              break;
            }
          }
        }
        // Chromatic ridge on saturated highlight fills (e.g. gray rule on bright yellow
        // #FFFF00 or pink #FFCACA, where grayscale contrast is ~6-8 while B/R channel
        // contrast is 25-100+).
        if (!hit && useBgr) {
          const cv::Vec3b& pl = bgr->at<cv::Vec3b>(yy, gl);
          const cv::Vec3b& pr = bgr->at<cv::Vec3b>(yy, gr);
          if (isSaturated(pl) && isSaturated(pr) &&
              std::abs((int)pl[0] - (int)pr[0]) <= gradient &&
              std::abs((int)pl[1] - (int)pr[1]) <= gradient &&
              std::abs((int)pl[2] - (int)pr[2]) <= gradient) {
            const int chThresh = std::max(14, gradient);
            const cv::Vec3b* brow = bgr->ptr<cv::Vec3b>(yy);
            for (int cx = cx0; cx <= cx1 && !hit; ++cx) {
              const cv::Vec3b& pc = brow[cx];
              for (int ch = 0; ch < 3; ++ch) {
                const int dl = (int)pc[ch] - (int)pl[ch];
                const int dr = (int)pc[ch] - (int)pr[ch];
                if (dl > chThresh && dr > chThresh) {
                  hit = true;
                  break;
                }
              }
            }
          }
        }
      }
      drawn += hit ? 1 : 0;
      ++total;
    }
  } else {
    const int y0 = std::max(0, y - 2), y1 = std::min(h, y + 3);
    const int gt = std::max(0, y - 4), gb = std::min(h - 1, y + 4);
    const int cy0 = std::max(0, y - 1), cy1 = std::min(h - 1, y + 1);
    std::vector<int> flankT, flankB;
    flankT.reserve((size_t)span);
    flankB.reserve((size_t)span);
    std::vector<int> bgrT[3], bgrB[3];
    if (useBgr) {
      for (int ch = 0; ch < 3; ++ch) {
        bgrT[ch].reserve((size_t)span);
        bgrB[ch].reserve((size_t)span);
      }
    }
    for (int xx = x; xx < x + span; ++xx) {
      flankT.push_back((int)gray.at<uchar>(gt, xx));
      flankB.push_back((int)gray.at<uchar>(gb, xx));
      if (useBgr) {
        const cv::Vec3b& pt = bgr->at<cv::Vec3b>(gt, xx);
        const cv::Vec3b& pb = bgr->at<cv::Vec3b>(gb, xx);
        for (int ch = 0; ch < 3; ++ch) {
          bgrT[ch].push_back((int)pt[ch]);
          bgrB[ch].push_back((int)pb[ch]);
        }
      }
    }
    int stepSign = 0;
    const bool hasFillStep = computeFillStep(flankT, flankB, &stepSign);
    int chSign[3] = {0, 0, 0};
    bool hasChStep[3] = {false, false, false};
    if (useBgr) {
      for (int ch = 0; ch < 3; ++ch) hasChStep[ch] = computeFillStep(bgrT[ch], bgrB[ch], &chSign[ch]);
    }
    for (int i = 0; i < span; ++i) {
      const int xx = x + i;
      bool hit = cv::countNonZero(mask.col(xx).rowRange(y0, y1)) > 0;
      if (!hit) {
        const int vt = flankT[(size_t)i];
        const int vb = flankB[(size_t)i];
        if (hasFillStep && (vt - vb) * stepSign > gradient) {
          hit = true;
        } else if (useBgr) {
          for (int ch = 0; ch < 3; ++ch) {
            if (hasChStep[ch] && (bgrT[ch][(size_t)i] - bgrB[ch][(size_t)i]) * chSign[ch] > gradient) {
              hit = true;
              break;
            }
          }
        }
        if (!hit && lineContrast > 0) {
          const int flank = (vt + vb) / 2;
          int bestDev = 0;
          for (int cy = cy0; cy <= cy1; ++cy)
            bestDev = std::max(bestDev, std::abs((int)gray.at<uchar>(cy, xx) - flank));
          if (bestDev > lineContrast) hit = true;
        } else if (!hit && std::abs(vt - vb) <= gradient && (vt + vb) < 320) {
          const int ridgeThresh = std::max(20, gradient);
          for (int cy = cy0; cy <= cy1; ++cy) {
            const int dt = (int)gray.at<uchar>(cy, xx) - vt;
            const int db = (int)gray.at<uchar>(cy, xx) - vb;
            if (dt > ridgeThresh && db > ridgeThresh) {
              hit = true;
              break;
            }
          }
        }
        if (!hit && useBgr) {
          const cv::Vec3b& pt = bgr->at<cv::Vec3b>(gt, xx);
          const cv::Vec3b& pb = bgr->at<cv::Vec3b>(gb, xx);
          if (isSaturated(pt) && isSaturated(pb) &&
              std::abs((int)pt[0] - (int)pb[0]) <= gradient &&
              std::abs((int)pt[1] - (int)pb[1]) <= gradient &&
              std::abs((int)pt[2] - (int)pb[2]) <= gradient) {
            const int chThresh = std::max(14, gradient);
            for (int cy = cy0; cy <= cy1 && !hit; ++cy) {
              const cv::Vec3b& pc = bgr->at<cv::Vec3b>(cy, xx);
              for (int ch = 0; ch < 3; ++ch) {
                const int dt = (int)pc[ch] - (int)pt[ch];
                const int db = (int)pc[ch] - (int)pb[ch];
                if (dt > chThresh && db > chThresh) {
                  hit = true;
                  break;
                }
              }
            }
          }
        }
      }
      drawn += hit ? 1 : 0;
      ++total;
    }
  }
  return total > 0 ? (double)drawn / (double)total : 0.0;
}

inline bool borderDrawn(const cv::Mat& mask, const cv::Mat& gray, bool vertical,
                        int x, int y, int span, int gradient, double minCoverage,
                        int lineContrast = 0) {
  return borderCoverage(mask, gray, vertical, x, y, span, gradient, lineContrast) >= minCoverage;
}

// Text detection runs on a downscaled image, where glyphs of two adjacent cells can
// bridge the pixel gap across a drawn column rule and return as one polygon. Split
// such a polygon at the rule so each cell is recognised (and matched) on its own.
// A rule only splits when it is actually drawn across the box's own rows: a merged
// cell has no rule there and stays one box. The split must leave text ink on both
// sides, which rejects the sliver that unclip adds across a rule to a one-cell box.
inline std::vector<std::vector<cv::Point>> splitPolygonsAtGridRules(
    const cv::Mat& bgr, const std::vector<std::vector<cv::Point>>& polys,
    bool colorRules = false, GridSensitivity sensitivity = GridSensitivity::Auto) {
  if (bgr.empty() || bgr.type() != CV_8UC3 || polys.empty()) return polys;
  // High-res pages (>1600 px) always reach the DBNet downscale regime where text bridges
  // rules. Medium-res pages (961..1600 px) only need splitting when the table actually has
  // dense narrow columns; ordinary screenshots keep the unmodified DB polygons.
  const int longSide = std::max(bgr.rows, bgr.cols);
  if (longSide <= 960) return polys;

  const int h = bgr.rows, w = bgr.cols;
  const int thresh = std::max(3, h / 10);
  auto findRules = [&](MaskTier tier, cv::Mat* vMaskOut, WiredGridConfig* cfgOut) {
    cv::Mat hMask;
    GridContrastProfile prof;
    extractGridLineMasksAdaptive(bgr, &hMask, vMaskOut, colorRules, tier, &prof);
    *cfgOut = makeAdaptiveConfig(WiredGridConfig{}, prof, tier);
    std::vector<int> colProj((size_t)w, 0);
    for (int x = 0; x < w; ++x) colProj[(size_t)x] = cv::countNonZero(vMaskOut->col(x));
    std::vector<char> keep((size_t)w, 0);
    for (int x = 0; x < w; ++x) keep[(size_t)x] = colProj[(size_t)x] >= thresh;
    const double maskScale = computeGridWorkScale(h, w);
    const int peakGap = (maskScale < 0.999)
        ? std::max(8, (int)std::lround(8.0 / maskScale))
        : 8;
    return clusterProjectionPeaks(colProj, keep, peakGap);
  };

  cv::Mat vMask;
  WiredGridConfig cfg;
  std::vector<int> rules;
  const MaskTier firstTier = (sensitivity == GridSensitivity::High)       ? MaskTier::High
                             : (sensitivity == GridSensitivity::Adaptive) ? MaskTier::Adaptive
                                                                          : MaskTier::Standard;
  rules = findRules(firstTier, &vMask, &cfg);
  if (rules.empty() && sensitivity == GridSensitivity::Auto) {
    rules = findRules(MaskTier::Adaptive, &vMask, &cfg);
  }
  if (rules.empty()) return polys;
  if (longSide <= 1600) {
    if (rules.size() < 14) return polys;
    const double avgColW =
        static_cast<double>(rules.back() - rules.front()) / static_cast<double>(rules.size() - 1);
    if (avgColW > 60.0) return polys;
  }

  cv::Mat gray;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);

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
      if (borderDrawn(vMask, gray, true, x, y1, y2 - y1, cfg.edgeGradient, 0.8,
                      cfg.lineContrast))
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
      // Inset the ink check by 2px away from drawn vertical rules so the rule itself
      // never fools the ink check on blank slivers, while keeping the emitted box
      // flush to [a, b] so punctuation (e.g. '。') right next to a rule is not clipped.
      const int xa = (i > 0) ? std::min(b - 1, a + 2) : a;
      const int xb = (i + 1 < bounds.size() - 1) ? std::max(xa + 1, b - 2) : b;
      if (xb - xa < 4) continue;
      const cv::Rect r(xa, y1, xb - xa, std::max(1, y2 - y1));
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
                                      std::vector<CellRegion>* regions,
                                      const cv::Mat* bgr = nullptr) {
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
                                        cfg.edgeGradient, cfg.lineContrast, bgr);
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
      const double cov = borderCoverage(hMask, gray, false, x0, y, x1 - x0, cfg.edgeGradient,
                                        cfg.lineContrast, bgr);
      hCov[(size_t)r][(size_t)c] = cov;
      hOpen[(size_t)r][(size_t)c] = cov < cfg.mergeEdgeThreshold ? 1 : 0;
    }
  }
  // When both synthetic outer margin rows (y=0 / y=h-1) and synthetic outer margin
  // columns (x=0 / x=w-1) are present, their unbordered corners would otherwise unite
  // into a non-rectangular L/C/O-shaped frame wrapping the table. Keep outer title/footer
  // bands separated horizontally from side margin columns at those corners.
  const bool hasTopMargin = (R >= 2 && ys.front() == 0);
  const bool hasBotMargin = (R >= 2 && ys.back() == gray.rows - 1);
  const bool hasLeftMargin = (C >= 2 && xs.front() == 0);
  const bool hasRightMargin = (C >= 2 && xs.back() == gray.cols - 1);
  if (hasTopMargin && hasLeftMargin) hOpen[0][0] = 0;
  if (hasTopMargin && hasRightMargin) hOpen[0][(size_t)(C - 1)] = 0;
  if (hasBotMargin && hasLeftMargin) hOpen[(size_t)(R - 2)][0] = 0;
  if (hasBotMargin && hasRightMargin) hOpen[(size_t)(R - 2)][(size_t)(C - 1)] = 0;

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
  const int maxRepairPasses = std::clamp((R + C) / 4, 3, 12);
  for (int pass = 0; pass < maxRepairPasses; ++pass) {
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
inline void populateAndBuildHtml(
    const std::vector<CellRegion>& regions, const std::vector<OcrBox>& ocrBoxes,
    const std::vector<int>& xs, const std::vector<int>& ys, TableResult* out, int* matchedCount,
    const cv::Mat* bgr = nullptr,
    const std::function<std::vector<std::string>(const std::vector<cv::Mat>&)>& recBatch =
        nullptr) {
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

  // Re-recognize cells spanned by a merged horizontal OCR box (e.g. a dense or dark header
  // where whole-image DB merged adjacent columns into one polygon) at native resolution.
  std::vector<std::string> cropText(regions.size());
  int reRecMatchedBoxes = 0;
  if (bgr && !bgr->empty() && recBatch) {
    struct StraddleCand {
      size_t boxIdx = 0;
      std::vector<size_t> hitRegions;
    };
    std::vector<StraddleCand> cands;
    std::vector<char> needCrop(regions.size(), 0);
    for (size_t b = 0; b < ocrBoxes.size(); ++b) {
      if (claimed[b] || ocrBoxes[b].text.empty()) continue;
      const double bx1 = ocrBoxes[b].rect.x1, by1 = ocrBoxes[b].rect.y1;
      const double bx2 = ocrBoxes[b].rect.x2, by2 = ocrBoxes[b].rect.y2;
      const double bw = bx2 - bx1, bh = by2 - by1;
      if (bw < 16.0 || bh < 4.0) continue;
      std::vector<size_t> hits;
      int minC = C, maxC = -1;
      for (size_t i = 0; i < rects.size(); ++i) {
        const double rw = rects[i].x2 - rects[i].x1;
        const double rh = rects[i].y2 - rects[i].y1;
        const double iv = std::min(by2, rects[i].y2) - std::max(by1, rects[i].y1);
        if (iv < 0.45 * std::min(bh, rh)) continue;
        const double ih = std::min(bx2, rects[i].x2) - std::max(bx1, rects[i].x1);
        const double minIh = std::max(6.0, std::min(0.25 * rw, 0.25 * bw));
        if (ih < minIh) continue;
        hits.push_back(i);
        minC = std::min(minC, regions[i].c0);
        maxC = std::max(maxC, regions[i].c0);
      }
      if (hits.size() >= 2 && maxC - minC >= 1) {
        for (size_t i : hits) {
          if (members[i].empty()) needCrop[i] = 1;
        }
        cands.push_back({b, std::move(hits)});
      }
    }
    std::vector<cv::Mat> crops;
    std::vector<size_t> cropOwners;
    for (size_t i = 0; i < regions.size(); ++i) {
      if (!needCrop[i]) continue;
      const CellRegion& reg = regions[i];
      const int padX = std::min(2, std::max(0, (xs[(size_t)reg.c1 + 1] - xs[(size_t)reg.c0]) / 10));
      const int padY = std::min(2, std::max(0, (ys[(size_t)reg.r1 + 1] - ys[(size_t)reg.r0]) / 10));
      const int x1 = std::clamp(xs[(size_t)reg.c0] + padX, 0, bgr->cols);
      const int x2 = std::clamp(xs[(size_t)reg.c1 + 1] - padX, 0, bgr->cols);
      const int y1 = std::clamp(ys[(size_t)reg.r0] + padY, 0, bgr->rows);
      const int y2 = std::clamp(ys[(size_t)reg.r1 + 1] - padY, 0, bgr->rows);
      if (x2 - x1 < 4 || y2 - y1 < 4) continue;
      crops.push_back((*bgr)(cv::Rect(x1, y1, x2 - x1, y2 - y1)).clone());
      cropOwners.push_back(i);
    }
    if (!crops.empty()) {
      const std::vector<std::string> texts = recBatch(crops);
      if (texts.size() == crops.size()) {
        for (size_t k = 0; k < crops.size(); ++k) {
          if (!texts[k].empty()) cropText[cropOwners[k]] = texts[k];
        }
      }
    }
    auto countNonSpace = [](const std::string& s) -> int {
      int n = 0;
      for (char ch : s)
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') ++n;
      return n;
    };
    for (const auto& cand : cands) {
      int recoveredCells = 0;
      int recoveredChars = 0;
      int croppedCells = 0;
      int croppedChars = 0;
      for (size_t i : cand.hitRegions) {
        if (!members[i].empty()) {
          ++recoveredCells;
          for (int b : members[i]) recoveredChars += countNonSpace(ocrBoxes[(size_t)b].text);
        } else if (!cropText[i].empty()) {
          ++recoveredCells;
          ++croppedCells;
          const int cc = countNonSpace(cropText[i]);
          recoveredChars += cc;
          croppedChars += cc;
        }
      }
      const int origChars = countNonSpace(ocrBoxes[cand.boxIdx].text);
      const bool ok2 = (cand.hitRegions.size() == 2)
                           ? (croppedCells >= 2 && croppedChars * 4 >= origChars * 3)
                           : (croppedCells >= 1 && recoveredCells >= 3 &&
                              recoveredChars * 4 >= origChars * 3);
      if (ok2) {
        claimed[cand.boxIdx] = 1;
        ++reRecMatchedBoxes;
      } else {
        // Did not cleanly split without losing text: clear tentative cropText on
        // exclusively-owned hits so Pass 2 falls back to the original OCR box text.
        for (size_t i : cand.hitRegions) {
          if (members[i].empty()) cropText[i].clear();
        }
      }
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

  int matched = reRecMatchedBoxes;
  for (size_t i = 0; i < regions.size(); ++i) {
    const CellRegion& reg = regions[i];
    if (members[i].empty()) {
      if (!cropText[i].empty()) out->grid[(size_t)reg.r0][(size_t)reg.c0] = cropText[i];
      continue;
    }
    std::vector<double> heights;
    heights.reserve(members[i].size());
    for (int b : members[i]) heights.push_back(ocrBoxes[(size_t)b].rect.y2 - ocrBoxes[(size_t)b].rect.y1);
    const double lineTol = std::max(3.0, medianOr(heights, 8.0) * 0.55);
    // Group boxes into visual lines by vertical center proximity rather than fixed
    // floor(y1 / lineTol) buckets, so two fragments 1 px apart never straddle a bucket
    // boundary and scramble left-to-right reading order.
    std::stable_sort(members[i].begin(), members[i].end(), [&](int a, int b) {
      const double cya = (ocrBoxes[(size_t)a].rect.y1 + ocrBoxes[(size_t)a].rect.y2) * 0.5;
      const double cyb = (ocrBoxes[(size_t)b].rect.y1 + ocrBoxes[(size_t)b].rect.y2) * 0.5;
      if (cya != cyb) return cya < cyb;
      return ocrBoxes[(size_t)a].rect.x1 < ocrBoxes[(size_t)b].rect.x1;
    });
    for (size_t lineStart = 0; lineStart < members[i].size();) {
      const int anchor = members[i][lineStart];
      const double anchorCy =
          (ocrBoxes[(size_t)anchor].rect.y1 + ocrBoxes[(size_t)anchor].rect.y2) * 0.5;
      size_t lineEnd = lineStart + 1;
      while (lineEnd < members[i].size()) {
        const int cand = members[i][lineEnd];
        const double candCy =
            (ocrBoxes[(size_t)cand].rect.y1 + ocrBoxes[(size_t)cand].rect.y2) * 0.5;
        if (candCy - anchorCy > lineTol) break;
        ++lineEnd;
      }
      if (lineEnd - lineStart > 1) {
        std::stable_sort(members[i].begin() + (std::ptrdiff_t)lineStart,
                         members[i].begin() + (std::ptrdiff_t)lineEnd, [&](int a, int b) {
                           return ocrBoxes[(size_t)a].rect.x1 < ocrBoxes[(size_t)b].rect.x1;
                         });
      }
      lineStart = lineEnd;
    }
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

// Reconstructs compound / staggered-row wired forms (e.g. customs declarations,
// contracts, medical reports, air waybills) where every row band has crisp full-width
// horizontal rules but different rows split vertically at non-aligned X coordinates
// (e.g. 3 cols, 4 cols, 5 cols, 2 cols, 7 cols). Full-height vertical projections drop
// single-row vertical dividers; scanning per-band dark vertical walls builds the exact
// minimal atomic X-grid and pixel-exact colspans without affecting standard tables.
inline bool tryCompoundStaggeredWiredGrid(
    const cv::Mat& workBgr, const cv::Mat& workGray, const cv::Mat& hMask, const cv::Mat& vMask,
    const std::vector<OcrBox>& workOcrBoxes, const cv::Mat& fullBgr,
    const std::vector<OcrBox>& fullOcrBoxes, double workScale, const TableResult& neuralRes,
    const table_scorer::TableEvidenceReport& neuralEv, const WiredGridConfig& cfg,
    const std::function<std::vector<std::string>(const std::vector<cv::Mat>&)>& recBatch,
    TableResult* out, table_scorer::TableEvidenceReport* cvEvOut) {
  const int h = workGray.rows, w = workGray.cols;
  if (h < 120 || w < 200 || neuralRes.grid.empty() || neuralRes.grid[0].empty()) return false;
  const int outerCols = static_cast<int>(neuralRes.grid[0].size());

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
  if (yFirst < 0 || xFirst < 0) return false;
  const int effW = xLast - xFirst + 1;
  const int effH = yLast - yFirst + 1;
  if (effW < 200 || effH < 120) return false;

  std::vector<double> heights;
  double ocrMinY = 1e18, ocrMaxY = -1e18;
  for (const auto& b : workOcrBoxes) {
    if (b.text.empty()) continue;
    heights.push_back(b.rect.y2 - b.rect.y1);
    ocrMinY = std::min(ocrMinY, b.rect.y1);
    ocrMaxY = std::max(ocrMaxY, b.rect.y2);
  }
  const double medH = medianOr(heights, 10.0);
  const int effMinRowGap =
      std::max(cfg.minRowGapPx, std::clamp((int)std::lround(medH * 0.45), 6, 18));
  const int rowThresh = std::max(3, (int)(effW * cfg.lineProjMinRatio));

  std::vector<char> rowKeep((size_t)h, 0);
  for (int y = yFirst; y <= yLast; ++y) rowKeep[(size_t)y] = rowProj[(size_t)y] >= rowThresh;
  std::vector<int> workYs = clusterProjectionPeaks(rowProj, rowKeep, effMinRowGap);
  if (workYs.size() < 5) return false;

  const GridContrastProfile prof = estimateGridContrastProfile(workGray);
  const int darkWallThr = std::clamp(prof.bgLuminance - 40, 120, 195);
  const int minBandH = std::max(14, (int)std::lround(medH * 1.15));

  cv::Mat combinedVMask = vMask.clone();
  std::vector<int> allBandXs;
  std::vector<std::vector<int>> distinctSchemas;

  for (size_t ri = 0; ri + 1 < workYs.size(); ++ri) {
    const int yTop = workYs[ri];
    const int yBot = workYs[ri + 1];
    const int y0 = yTop + 2;
    const int y1 = yBot - 2;
    const int bandH = y1 - y0;
    if (bandH < minBandH) continue;

    std::vector<const OcrBox*> bandOcr;
    for (const auto& b : workOcrBoxes) {
      if (b.text.empty()) continue;
      if (b.rect.y2 > (double)y0 + 2.0 && b.rect.y1 < (double)y1 - 2.0) {
        bandOcr.push_back(&b);
      }
    }

    std::vector<int> rawHits;
    for (int x = xFirst; x <= xLast; ++x) {
      const bool isInterior = (x > xFirst + 4 && x < xLast - 4);
      const int xL = std::max(0, x - 4);
      const int xR = std::min(w - 1, x + 4);
      int hits = 0;
      for (int y = y0; y < y1; ++y) {
        if (vMask.at<uchar>(y, x) != 0) {
          ++hits;
        } else {
          const int gv = (int)workGray.at<uchar>(y, x);
          if (gv < darkWallThr) {
            if (!isInterior ||
                ((int)workGray.at<uchar>(y, xL) >= gv + 20 &&
                 (int)workGray.at<uchar>(y, xR) >= gv + 20)) {
              ++hits;
            }
          }
        }
      }
      if (hits * 100 < bandH * 72) continue;
      if (isInterior) {
        bool cutsText = false;
        for (const OcrBox* ob : bandOcr) {
          if ((double)x > ob->rect.x1 + 3.0 && (double)x < ob->rect.x2 - 3.0) {
            cutsText = true;
            break;
          }
        }
        if (cutsText) continue;
      }
      rawHits.push_back(x);
    }
    if (rawHits.size() < 2) continue;

    std::vector<int> bandXs;
    int bSum = rawHits[0], bCnt = 1;
    for (size_t k = 1; k < rawHits.size(); ++k) {
      if (rawHits[k] - rawHits[k - 1] <= 6) {
        bSum += rawHits[k];
        ++bCnt;
      } else {
        bandXs.push_back((bSum + bCnt / 2) / bCnt);
        bSum = rawHits[k];
        bCnt = 1;
      }
    }
    bandXs.push_back((bSum + bCnt / 2) / bCnt);
    if (bandXs.size() < 2) continue;

    for (int bx : bandXs) {
      allBandXs.push_back(bx);
      const int px0 = std::max(0, bx - 1);
      const int px1 = std::min(w, bx + 2);
      combinedVMask(cv::Rect(px0, yTop, px1 - px0, std::max(1, yBot - yTop + 1))).setTo(255);
    }

    bool seenSchema = false;
    for (const auto& s : distinctSchemas) {
      if (s.size() == bandXs.size()) {
        bool same = true;
        for (size_t k = 0; k < s.size(); ++k) {
          if (std::abs(s[k] - bandXs[k]) > 10) {
            same = false;
            break;
          }
        }
        if (same) {
          seenSchema = true;
          break;
        }
      }
    }
    if (!seenSchema) distinctSchemas.push_back(std::move(bandXs));
  }

  // Strict compound-form signature: >= 3 genuinely distinct per-row column layouts AND
  // >= 3 distinct per-row column counts (e.g. 2-col, 3-col, 4-col, 5-col, 7-col rows),
  // guaranteeing standard rectangular or colored-header/zebra tables never trigger.
  std::vector<int> colCountSet;
  for (const auto& s : distinctSchemas) {
    const int cc = (int)s.size() - 1;
    if (std::find(colCountSet.begin(), colCountSet.end(), cc) == colCountSet.end()) {
      colCountSet.push_back(cc);
    }
  }
  if (distinctSchemas.size() < 3 || colCountSet.size() < 3 || allBandXs.size() < 6) return false;

  std::sort(allBandXs.begin(), allBandXs.end());
  std::vector<int> workXs;
  int clSum = allBandXs[0], clCnt = 1, clLast = allBandXs[0];
  for (size_t k = 1; k < allBandXs.size(); ++k) {
    if (allBandXs[k] - clLast <= 8) {
      clSum += allBandXs[k];
      ++clCnt;
      clLast = allBandXs[k];
    } else {
      workXs.push_back((clSum + clCnt / 2) / clCnt);
      clSum = allBandXs[k];
      clCnt = 1;
      clLast = allBandXs[k];
    }
  }
  workXs.push_back((clSum + clCnt / 2) / clCnt);

  const int C = (int)workXs.size() - 1;
  if (C < 5 || C > 28) return false;

  // Include outer title / footer OCR bands outside yFirst..yLast (matching detectGridCoordinates).
  const double margin = std::max(10.0, medH * 0.5);
  if (!workOcrBoxes.empty()) {
    if (workYs.front() > (int)(medH * 0.5) && ocrMinY < workYs.front() - margin) {
      workYs.insert(workYs.begin(), 0);
    }
    if (workYs.back() < h - 1 && ocrMaxY > workYs.back() + margin) {
      workYs.push_back(h - 1);
    }
  }

  // Require either strictly finer atomic columns or repair of trailing phantom empty cells.
  int neuralTrailingEmpty = 0;
  for (size_t r = 0; r < neuralRes.grid.size(); ++r) {
    for (int c = outerCols - 1; c >= 0; --c) {
      const bool covered = (r < neuralRes.spans.size() && (size_t)c < neuralRes.spans[r].size() &&
                            (neuralRes.spans[r][(size_t)c].anchorRow >= 0 ||
                             neuralRes.spans[r][(size_t)c].anchorCol >= 0));
      if (covered) continue;
      if (neuralRes.grid[r][(size_t)c].empty()) ++neuralTrailingEmpty;
      else break;
    }
  }
  if (C <= outerCols && neuralTrailingEmpty < 2) return false;

  std::vector<CellRegion> regions;
  if (!buildMergedCellsFromMasks(hMask, combinedVMask, workGray, workXs, workYs, cfg, &regions,
                                 &workBgr)) {
    return false;
  }

  std::vector<int> xs = workXs, ys = workYs;
  if (workScale < 1.0) {
    for (int& x : xs) {
      if (x == workBgr.cols - 1) x = fullBgr.cols - 1;
      else x = std::clamp((int)std::lround(x / workScale), 0, fullBgr.cols - 1);
    }
    for (int& y : ys) {
      if (y == workBgr.rows - 1) y = fullBgr.rows - 1;
      else y = std::clamp((int)std::lround(y / workScale), 0, fullBgr.rows - 1);
    }
  }

  TableResult res;
  int matched = 0;
  populateAndBuildHtml(regions, fullOcrBoxes, xs, ys, &res, &matched, &fullBgr, recBatch);
  if (res.grid.empty() || res.grid[0].empty()) return false;

  const table_scorer::TableEvidenceReport cvEv = table_scorer::evaluateTableEvidence(
      res, workOcrBoxes, hMask, combinedVMask, workBgr.cols, workBgr.rows,
      /*allowSplitMultiColBox=*/true);

  if (cvEv.rows < neuralEv.rows) return false;
  if (cvEv.crossRuleCellMerges > 0 || cvEv.spatialOrderViolations > 0 ||
      cvEv.unmatchedOcrBoxes > 0 || cvEv.interiorBlankRows > 0) {
    return false;
  }
  if (cvEv.energy() > neuralEv.energy() + 1e-6) return false;
  if (cvEv.totalChars < static_cast<int>(neuralEv.totalChars * 0.98)) return false;
  if (cvEv.nonEmptyCells < neuralEv.nonEmptyCells) return false;

  if (cvEvOut) *cvEvOut = cvEv;
  *out = std::move(res);
  return true;
}

}  // namespace wired_detail

// Rebuilds a wired table from its own rules and compares the CV candidate against the
// neural candidate using unified physical-evidence scoring (cross-rule merges, spatial
// order violations, OCR fidelity, and interior blank rows).
inline bool reconstructWiredTableFromGridLines(
    const cv::Mat& bgr, const std::vector<OcrBox>& ocrBoxes, const TableResult& neuralRes,
    int ocrRows, TableResult* out, bool colorRules = false, const WiredGridConfig& cfg = {},
    GridSensitivity sensitivity = GridSensitivity::Auto, bool allowRowReduction = false,
    int outerDenseRows = 0,
    const std::function<std::vector<std::string>(const std::vector<cv::Mat>&)>& recBatch =
        nullptr,
    table_scorer::TableEvidenceReport* neuralEvOut = nullptr,
    table_scorer::TableEvidenceReport* cvEvOut = nullptr) {
  if (bgr.empty() || bgr.type() != CV_8UC3 || neuralRes.grid.empty() || neuralRes.grid[0].empty())
    return false;

  const int outerCols = static_cast<int>(neuralRes.grid[0].size());

  // Normalize very high-resolution inputs (e.g. 150/300/600 DPI A3 PDFs) to a working
  // max side of 2000 px for morphological rule extraction and coordinate clustering so
  // fixed-pixel kernels (thick-rule cap, adaptive window, flank offsets) remain scale-
  // invariant. Images <= 2000 px run 1:1 untouched for exact Golden parity; OCR box
  // mapping and blank-cell re-OCR always run at full resolution.
  const double workScale = wired_detail::computeGridWorkScale(bgr.rows, bgr.cols);
  cv::Mat workBgr = bgr;
  std::vector<OcrBox> workOcrBoxes;
  const std::vector<OcrBox>* ocrForWork = &ocrBoxes;
  if (workScale < 1.0) {
    cv::resize(bgr, workBgr,
               cv::Size(std::max(1, (int)std::lround(bgr.cols * workScale)),
                        std::max(1, (int)std::lround(bgr.rows * workScale))),
               0, 0, cv::INTER_AREA);
    workOcrBoxes.reserve(ocrBoxes.size());
    for (const auto& b : ocrBoxes) {
      OcrBox sb = b;
      sb.rect.x1 *= workScale;
      sb.rect.y1 *= workScale;
      sb.rect.x2 *= workScale;
      sb.rect.y2 *= workScale;
      workOcrBoxes.push_back(std::move(sb));
    }
    ocrForWork = &workOcrBoxes;
  }

  cv::Mat workGray;
  cv::cvtColor(workBgr, workGray, cv::COLOR_BGR2GRAY);

  bool neuralHealthyAtStandard = false;
  auto tryTier = [&](wired_detail::MaskTier tier) -> bool {
    cv::Mat hMask, vMask;
    wired_detail::GridContrastProfile prof;
    wired_detail::extractGridLineMasksAdaptive(workBgr, &hMask, &vMask, colorRules, tier, &prof,
                                               /*suppressDarkHalo=*/true);
    wired_detail::sanitizeHorizontalMaskAgainstOcrText(workBgr, workGray, &hMask, vMask,
                                                       *ocrForWork);
    const WiredGridConfig tierCfg = wired_detail::makeAdaptiveConfig(cfg, prof, tier);

    const table_scorer::TableEvidenceReport neuralEv = table_scorer::evaluateTableEvidence(
        neuralRes, *ocrForWork, hMask, vMask, workBgr.cols, workBgr.rows);
    if (neuralEvOut) *neuralEvOut = neuralEv;

    if (tier == wired_detail::MaskTier::Standard &&
        wired_detail::tryCompoundStaggeredWiredGrid(
            workBgr, workGray, hMask, vMask, *ocrForWork, bgr, ocrBoxes, workScale, neuralRes,
            neuralEv, tierCfg, recBatch, out, cvEvOut)) {
      return true;
    }

    std::vector<int> workXs, workYs;
    const bool hasCoords = wired_detail::detectGridCoordinates(
        hMask, vMask, *ocrForWork, outerCols, &workXs, &workYs, tierCfg);
    const bool periodicExpansion =
        hasCoords &&
        (static_cast<int>(workXs.size()) - 1 >= outerCols + 6 ||
         static_cast<int>(workYs.size()) - 1 >= neuralEv.rows + 6) &&
        table_candidates::analyzeGridPeriodicity(workXs, workYs).isPeriodicGrid();

    // Model-first fast exit: when the neural grid has zero physical defects (no cross-rule
    // merges, no spatial inversions, no dropped OCR boxes, no interior blank rows) and
    // matches the OCR row count (and is not a collapsed periodic blank grid), preserve it.
    const bool rowsCollapsed = static_cast<double>(neuralEv.rows) < static_cast<double>(ocrRows) * 0.85;
    if (!neuralEv.hasPhysicalDefect() && !allowRowReduction && !rowsCollapsed &&
        !periodicExpansion) {
      if (tier == wired_detail::MaskTier::Standard) neuralHealthyAtStandard = true;
      return false;
    }
    if (!hasCoords) return false;

    std::vector<wired_detail::CellRegion> regions;
    if (!wired_detail::buildMergedCellsFromMasks(hMask, vMask, workGray, workXs, workYs, tierCfg,
                                                 &regions, &workBgr))
      return false;

    std::vector<int> xs = workXs, ys = workYs;
    if (workScale < 1.0) {
      for (int& x : xs) {
        if (x == workBgr.cols - 1) x = bgr.cols - 1;
        else x = std::clamp((int)std::lround(x / workScale), 0, bgr.cols - 1);
      }
      for (int& y : ys) {
        if (y == workBgr.rows - 1) y = bgr.rows - 1;
        else y = std::clamp((int)std::lround(y / workScale), 0, bgr.rows - 1);
      }
    }

    TableResult res;
    int matched = 0;
    wired_detail::populateAndBuildHtml(regions, ocrBoxes, xs, ys, &res, &matched, &bgr, recBatch);
    if (res.grid.empty()) return false;

    const table_scorer::TableEvidenceReport cvEv = table_scorer::evaluateTableEvidence(
        res, *ocrForWork, hMask, vMask, workBgr.cols, workBgr.rows, /*allowSplitMultiColBox=*/true);
    if (cvEvOut) *cvEvOut = cvEv;

    const bool isPeriodic = table_candidates::analyzeGridPeriodicity(xs, ys).isPeriodicGrid();
    const auto baseSummary = table_scorer::toCandidateSummary(neuralEv, false);
    const auto cvSummary = table_scorer::toCandidateSummary(cvEv, isPeriodic);

    if (!table_scorer::shouldPreferCvCandidate(neuralEv, cvEv, ocrRows, allowRowReduction,
                                               outerDenseRows) &&
        !(isPeriodic &&
          table_candidates::shouldSelectOverCurrentBest(
              baseSummary, baseSummary, /*currentIsNeural=*/true, cvSummary, ocrRows,
              allowRowReduction, outerDenseRows))) {
      return false;
    }

    *out = std::move(res);
    return true;
  };

  // Progressive sensitivity escalation: Standard runs first for zero-overhead Golden
  // Test parity; Adaptive and High only run when neural evidence shows a defect and
  // earlier tiers could not produce a strictly better rectangular grid.
  if (sensitivity == GridSensitivity::Standard) {
    return tryTier(wired_detail::MaskTier::Standard);
  }
  if (sensitivity == GridSensitivity::Adaptive) {
    return tryTier(wired_detail::MaskTier::Adaptive) || tryTier(wired_detail::MaskTier::High);
  }
  if (sensitivity == GridSensitivity::High) {
    return tryTier(wired_detail::MaskTier::High);
  }
  if (tryTier(wired_detail::MaskTier::Standard)) return true;
  if (neuralHealthyAtStandard) return false;
  return tryTier(wired_detail::MaskTier::Adaptive) || tryTier(wired_detail::MaskTier::High);
}

// Merges adjacent neural rows in a wired table that were falsely split across a
// single physical cell (e.g. a multi-line label inside a tall form row where no
// horizontal rule separates the two visual lines). Purely geometric: only fires
// when the neural grid has more rows than the table's physical horizontal-rule
// bands, both adjacent rows share identical non-rowspanning column topology, all
// of their OCR boxes lie inside the exact same physical band, and no partial
// horizontal rule separates them in the image.
inline bool mergePhantomSplitWiredRows(const cv::Mat& bgr, const std::vector<OcrBox>& ocrBoxes,
                                       TableResult* res, bool colorRules = false) {
  if (!res || bgr.empty() || bgr.type() != CV_8UC3 || ocrBoxes.empty()) return false;
  if (res->tableCls != "wired_table") return false;
  int R = (int)res->grid.size();
  if (R < 2 || res->grid[0].empty()) return false;
  const int C = (int)res->grid[0].size();
  if ((int)res->spans.size() != R) return false;

  const int h = bgr.rows, w = bgr.cols;
  cv::Mat hMask, vMask;
  wired_detail::extractGridLineMasksAdaptive(bgr, &hMask, &vMask, colorRules,
                                             wired_detail::MaskTier::Standard, nullptr,
                                             /*suppressDarkHalo=*/true);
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
  if (yFirst < 0 || xFirst < 0) return false;

  const int effW = xLast - xFirst + 1;
  const int rowThresh = std::max(3, (int)(effW * 0.30));
  std::vector<char> rowKeep((size_t)h, 0);
  for (int y = yFirst; y <= yLast; ++y) rowKeep[(size_t)y] = rowProj[(size_t)y] >= rowThresh;

  std::vector<double> heights;
  double ocrMinY = 1e18, ocrMaxY = -1e18;
  for (const auto& b : ocrBoxes) {
    if (b.text.empty()) continue;
    heights.push_back(b.rect.y2 - b.rect.y1);
    ocrMinY = std::min(ocrMinY, b.rect.y1);
    ocrMaxY = std::max(ocrMaxY, b.rect.y2);
  }
  const double medH = wired_detail::medianOr(heights, 10.0);
  const int effMinRowGap = std::max(6, std::clamp((int)std::lround(medH * 0.45), 6, 18));
  std::vector<int> ys = wired_detail::clusterProjectionPeaks(rowProj, rowKeep, effMinRowGap);
  if (ys.size() < 2) return false;

  const double margin = std::max(10.0, medH * 0.5);
  if (ys.front() > (int)(medH * 0.5) && ocrMinY < ys.front() - margin) ys.insert(ys.begin(), 0);
  if (ys.back() < h - 1 && ocrMaxY > ys.back() + margin) ys.push_back(h - 1);
  const int physRows = (int)ys.size() - 1;
  if (physRows < 2 || R <= physRows) return false;
  // Only merge phantom-split rows in genuinely row-ruled tables (where most rows have
  // horizontal borders). Section-ruled / three-line tables (e.g. top/header/bottom rules
  // only, physRows << R) legitimately have multiple unruled data rows inside one band.
  if (physRows * 100 < R * 65) return false;

  auto stripSpaces = [](const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char ch : s) {
      if (ch > ' ') out.push_back((char)ch);
    }
    return out;
  };

  // Approximate vertical centre of each neural row to disambiguate repeated cell text.
  std::vector<double> expectedCy((size_t)R, 0.0);
  double totalPx = 0.0;
  if ((int)res->rowPx.size() == R) {
    for (double v : res->rowPx) totalPx += std::max(1.0, v);
  }
  const double spanY = std::max(1.0, (double)(ys.back() - ys.front()));
  if (totalPx > 0.0) {
    double acc = 0.0;
    for (int r = 0; r < R; ++r) {
      const double rh = std::max(1.0, res->rowPx[(size_t)r]);
      expectedCy[(size_t)r] = ys.front() + ((acc + 0.5 * rh) / totalPx) * spanY;
      acc += rh;
    }
  } else {
    for (int r = 0; r < R; ++r) {
      expectedCy[(size_t)r] = ys.front() + ((r + 0.5) / (double)R) * spanY;
    }
  }

  std::vector<std::string> rowCompact((size_t)R);
  for (int r = 0; r < R; ++r) {
    for (int c = 0; c < C; ++c) rowCompact[(size_t)r] += stripSpaces(res->grid[(size_t)r][(size_t)c]);
  }

  std::vector<int> minBand((size_t)R, physRows), maxBand((size_t)R, -1);
  std::vector<double> rowMinY((size_t)R, 1e18), rowMaxY((size_t)R, -1e18);
  for (const auto& b : ocrBoxes) {
    const std::string tok = stripSpaces(b.text);
    if (tok.empty()) continue;
    const double cy = 0.5 * (b.rect.y1 + b.rect.y2);
    const int band = (int)(std::upper_bound(ys.begin(), ys.end(), (int)std::lround(cy)) - ys.begin()) - 1;
    if (band < 0 || band >= physRows) continue;

    int bestR = -1;
    double bestDist = 1e18;
    for (int r = 0; r < R; ++r) {
      if (rowCompact[(size_t)r].empty()) continue;
      if (rowCompact[(size_t)r].find(tok) == std::string::npos) continue;
      const double d = std::fabs(cy - expectedCy[(size_t)r]);
      if (d < bestDist) {
        bestDist = d;
        bestR = r;
      }
    }
    if (bestR >= 0) {
      minBand[(size_t)bestR] = std::min(minBand[(size_t)bestR], band);
      maxBand[(size_t)bestR] = std::max(maxBand[(size_t)bestR], band);
      rowMinY[(size_t)bestR] = std::min(rowMinY[(size_t)bestR], b.rect.y1);
      rowMaxY[(size_t)bestR] = std::max(rowMaxY[(size_t)bestR], b.rect.y2);
    }
  }

  auto joinCellText = [](const std::string& a, const std::string& b) -> std::string {
    if (a.empty()) return b;
    if (b.empty()) return a;
    const bool aNonAscii = (unsigned char)a.back() >= 0x80;
    const bool bNonAscii = (unsigned char)b.front() >= 0x80;
    return (aNonAscii && bNonAscii) ? (a + b) : (a + " " + b);
  };

  bool mergedAny = false;
  // Walk bottom-to-top so erasing row r+1 keeps earlier indices valid.
  for (int r = R - 2; r >= 0 && R > physRows; --r) {
    if (maxBand[(size_t)r] < 0 || maxBand[(size_t)(r + 1)] < 0) continue;
    if (minBand[(size_t)r] != maxBand[(size_t)r]) continue;
    if (minBand[(size_t)(r + 1)] != maxBand[(size_t)(r + 1)]) continue;
    if (minBand[(size_t)r] != minBand[(size_t)(r + 1)]) continue;

    // Require compatible single-row span topology (no cross-row rowspan), OR allow
    // collapsing two phantom-split rows whose OCR boxes lie on the exact same single
    // visual horizontal line with strictly complementary (disjoint) populated columns
    // and spans completely internal to {r, r+1}.
    bool spanOk = true;
    bool internalSpansOnly = true;
    for (int c = 0; c < C; ++c) {
      const CellSpan& s0 = res->spans[(size_t)r][(size_t)c];
      const CellSpan& s1 = res->spans[(size_t)(r + 1)][(size_t)c];
      if (s0.rowspan > 1 || (s0.anchorRow >= 0 && s0.anchorRow != r) ||
          s1.rowspan > 1 || (s1.anchorRow >= 0 && s1.anchorRow != r + 1) ||
          s0.colspan != s1.colspan || s0.anchorCol != s1.anchorCol) {
        spanOk = false;
      }
      if ((s0.anchorRow >= 0 && s0.anchorRow < r) ||
          (s1.anchorRow >= 0 && s1.anchorRow < r) ||
          s0.rowspan > 2 || s1.rowspan > 1) {
        internalSpansOnly = false;
      }
    }
    int ne0 = 0, ne1 = 0, bothNe = 0;
    for (int c = 0; c < C; ++c) {
      const bool a = !res->grid[(size_t)r][(size_t)c].empty();
      const bool b = !res->grid[(size_t)(r + 1)][(size_t)c].empty();
      if (a) ++ne0;
      if (b) ++ne1;
      if (a && b) ++bothNe;
    }
    const double yOverlap =
        std::min(rowMaxY[(size_t)r], rowMaxY[(size_t)(r + 1)]) -
        std::max(rowMinY[(size_t)r], rowMinY[(size_t)(r + 1)]);
    const bool sameBaselineComplementary =
        !spanOk && internalSpansOnly && bothNe == 0 && ne0 >= 1 && ne1 >= 1 &&
        yOverlap >= medH * 0.45;
    if (!spanOk && !sameBaselineComplementary) continue;

    // Require no partial horizontal rule between row r and row r+1.
    const int yLo = std::clamp((int)std::floor(rowMaxY[(size_t)r]) - 1, 0, h - 1);
    const int yHi = std::clamp((int)std::ceil(rowMinY[(size_t)(r + 1)]) + 1, 0, h - 1);
    bool hasPartialRule = false;
    const int partialThresh = std::max(8, (int)(effW * 0.25));
    for (int y = yLo; y <= yHi; ++y) {
      if (rowProj[(size_t)y] >= partialThresh) {
        hasPartialRule = true;
        break;
      }
    }
    if (hasPartialRule) continue;

    // Do not merge two dense independent data rows (both populated across >=50% of columns
    // with >=2 overlapping non-empty columns); a genuine wrapped continuation row is sparse.
    if (ne0 * 2 >= C && ne1 * 2 >= C && bothNe >= std::min(2, C)) continue;

    // Merge row r+1 into row r.
    if (sameBaselineComplementary) {
      for (int c = 0; c < C; ++c) {
        if (res->grid[(size_t)r][(size_t)c].empty() &&
            !res->grid[(size_t)(r + 1)][(size_t)c].empty()) {
          res->grid[(size_t)r][(size_t)c] = res->grid[(size_t)(r + 1)][(size_t)c];
        }
        res->spans[(size_t)r][(size_t)c] = CellSpan{};
      }
    } else {
      for (int c = 0; c < C; ++c) {
        if (res->spans[(size_t)r][(size_t)c].anchorRow >= 0 ||
            res->spans[(size_t)r][(size_t)c].anchorCol >= 0) {
          continue;
        }
        res->grid[(size_t)r][(size_t)c] =
            joinCellText(res->grid[(size_t)r][(size_t)c], res->grid[(size_t)(r + 1)][(size_t)c]);
      }
    }
    res->grid.erase(res->grid.begin() + (r + 1));
    res->spans.erase(res->spans.begin() + (r + 1));
    if ((int)res->rowPx.size() == R) {
      res->rowPx[(size_t)r] += res->rowPx[(size_t)(r + 1)];
      res->rowPx.erase(res->rowPx.begin() + (r + 1));
    }
    for (int rr = r + 1; rr < R - 1; ++rr) {
      for (int c = 0; c < C; ++c) {
        if (res->spans[(size_t)rr][(size_t)c].anchorRow > r) {
          res->spans[(size_t)rr][(size_t)c].anchorRow -= 1;
        }
      }
    }
    rowMaxY[(size_t)r] = std::max(rowMaxY[(size_t)r], rowMaxY[(size_t)(r + 1)]);
    --R;
    mergedAny = true;
  }

  if (mergedAny) {
    res->html = "<html><body><table>";
    for (int r = 0; r < R; ++r) {
      res->html += "<tr>";
      for (int c = 0; c < C; ++c) {
        const CellSpan& sp = res->spans[(size_t)r][(size_t)c];
        if (sp.anchorRow >= 0 || sp.anchorCol >= 0) continue;
        std::string attrs;
        if (sp.colspan > 1) attrs += " colspan=\"" + std::to_string(sp.colspan) + "\"";
        if (sp.rowspan > 1) attrs += " rowspan=\"" + std::to_string(sp.rowspan) + "\"";
        res->html += "<td" + attrs + ">" + wired_detail::escapeHtml(res->grid[(size_t)r][(size_t)c]) + "</td>";
      }
      res->html += "</tr>";
    }
    res->html += "</table></body></html>";
  }
  return mergedAny;
}


// Rebuilds a wireless or three-line table (academic/financial reports without vertical
// rules) from OCR box whitespace gutters and horizontal rules when SLANet_plus severely
// under-counts rows or loses text. Pure geometry/CV; zero extra model inference.
inline bool reconstructWirelessTableFromOcr(
    const cv::Mat& bgr, const std::vector<OcrBox>& ocrBoxes, int outerRows,
    int outerMatchedOcrCount, int outerChars, TableResult* out, int outerCols = 0,
    int outerNonEmptyCells = 0, bool allowSingleRowDrop = false, bool colsCrushedMode = false,
    const std::function<std::vector<std::string>(const std::vector<cv::Mat>&)>& recBatch =
        nullptr) {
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
  int R = (int)rows.size();
  if (R < 3) return false;

  // 2. Discover columns from 1D X-occupancy of multi-cell rows (skipping full-width
  // title rows that would bridge every gutter).
  const int W = bgr.cols;
  std::vector<int> xOcc((size_t)W, 0);
  int multiRows = 0;
  for (const auto& row : rows) {
    if (row.size() < 2) continue;
    int narrowBoxes = 0;
    for (int idx : row) {
      const double bw = ocrBoxes[(size_t)idx].rect.x2 - ocrBoxes[(size_t)idx].rect.x1;
      if (bw <= (double)W * 0.45) ++narrowBoxes;
    }
    if (narrowBoxes < 2) continue;
    ++multiRows;
    for (int idx : row) {
      const double bw = ocrBoxes[(size_t)idx].rect.x2 - ocrBoxes[(size_t)idx].rect.x1;
      if (bw > (double)W * 0.45) continue;  // skip wide title/account boxes that bridge gutters
      const int x0 = std::clamp((int)std::floor(ocrBoxes[(size_t)idx].rect.x1), 0, W - 1);
      const int x1 = std::clamp((int)std::ceil(ocrBoxes[(size_t)idx].rect.x2), 0, W - 1);
      for (int x = x0; x <= x1; ++x) ++xOcc[(size_t)x];
    }
  }
  if (multiRows < 2) return false;

  // A column band is a contiguous run of occupied X coordinates separated by whitespace
  // gutters (zero occupancy, or <= 5% of multiRows for rare wide outliers).
  // When a document has enough rows (>= 8), 1-2 outlier rows (e.g. metadata headers or
  // a stacked sub-table with different column alignment) can bridge real whitespace
  // gutters at thresh=1; if a stronger occupancy threshold reveals more distinct columns,
  // prefer those cleaner column boundaries.
  const int minBandGap =
      colsCrushedMode ? std::max(8, (int)std::lround(medH * 0.65))
                      : std::max(6, (int)std::lround(medH * 0.45));
  auto buildBands = [&](int thresh, int gap) {
    std::vector<std::pair<int, int>> raw;
    int start = -1;
    for (int x = 0; x < W; ++x) {
      if (xOcc[(size_t)x] >= thresh) {
        if (start < 0) start = x;
      } else if (start >= 0) {
        if (x - start >= 4) raw.push_back({start, x - 1});
        start = -1;
      }
    }
    if (start >= 0 && W - start >= 4) raw.push_back({start, W - 1});
    std::vector<std::pair<int, int>> merged;
    for (const auto& b : raw) {
      if (!merged.empty() && b.first - merged.back().second < gap)
        merged.back().second = b.second;
      else
        merged.push_back(b);
    }
    return merged;
  };
  const int baseThresh = std::max(1, multiRows / 20);
  std::vector<std::pair<int, int>> mergedBands = buildBands(baseThresh, minBandGap);
  if (multiRows >= 8) {
    const int robustThresh = std::max(2, multiRows / 8);
    if (robustThresh > baseThresh) {
      // DBNet unclip pads every OCR box horizontally by ~3-5 px on each side, which can
      // make tight adjacent columns touch in raw X-projection. Inset each box slightly
      // (capped at 12% of box width so single-character columns stay intact) and require
      // robustThresh rows to cleanly reveal true inter-column whitespace channels.
      std::vector<int> insetOcc((size_t)W, 0);
      for (const auto& row : rows) {
        if (row.size() < 2) continue;
        int narrowBoxes = 0;
        for (int idx : row) {
          if (ocrBoxes[(size_t)idx].rect.x2 - ocrBoxes[(size_t)idx].rect.x1 <= (double)W * 0.45)
            ++narrowBoxes;
        }
        if (narrowBoxes < 2) continue;
        for (int idx : row) {
          const double bx1 = ocrBoxes[(size_t)idx].rect.x1;
          const double bx2 = ocrBoxes[(size_t)idx].rect.x2;
          const double bw = bx2 - bx1;
          if (bw > (double)W * 0.45) continue;
          const int inset = std::min(4, (int)std::floor(bw * 0.12));
          const int x0 = std::clamp((int)std::floor(bx1) + inset, 0, W - 1);
          const int x1 = std::clamp((int)std::ceil(bx2) - inset, x0, W - 1);
          for (int x = x0; x <= x1; ++x) ++insetOcc[(size_t)x];
        }
      }
      std::vector<std::pair<int, int>> raw;
      int start = -1;
      for (int x = 0; x < W; ++x) {
        if (insetOcc[(size_t)x] >= robustThresh) {
          if (start < 0) start = x;
        } else if (start >= 0) {
          if (x - start >= 4) raw.push_back({start, x - 1});
          start = -1;
        }
      }
      if (start >= 0 && W - start >= 4) raw.push_back({start, W - 1});
      std::vector<std::pair<int, int>> robustBands;
      for (const auto& b : raw) {
        if (!robustBands.empty() && b.first - robustBands.back().second < 2)
          robustBands.back().second = b.second;
        else
          robustBands.push_back(b);
      }
      if (robustBands.size() > mergedBands.size() && robustBands.size() <= 30) {
        mergedBands = std::move(robustBands);
      }
    }
  }
  int C = (int)mergedBands.size();
  if (C < 2 || C > 30) return false;

  // Convert column bands into C+1 split coordinates at gutter midpoints.
  std::vector<int> xs((size_t)C + 1, 0);
  xs[0] = std::max(0, mergedBands.front().first - 4);
  for (int c = 0; c + 1 < C; ++c)
    xs[(size_t)c + 1] = (mergedBands[(size_t)c].second + mergedBands[(size_t)c + 1].first) / 2;
  xs[(size_t)C] = std::min(W, mergedBands.back().second + 4);

  // Must meaningfully improve on the existing structure result.
  const bool recoversRows = (R >= outerRows + 2);
  const bool recoversSingleDroppedRow =
      allowSingleRowDrop && (R >= outerRows + 1) &&
      ((int)valid.size() >= outerMatchedOcrCount + 4);
  const bool recoversText = ((int)valid.size() >= (int)(outerMatchedOcrCount * 1.20) + 2);
  const bool recoversCrushedCols =
      colsCrushedMode && outerCols > 0 && R <= outerRows + 2 &&
      (C > outerCols || (outerNonEmptyCells > 0 && C >= std::max(2, outerCols - 1)));
  if (!recoversRows && !recoversSingleDroppedRow && !recoversText && !recoversCrushedCols)
    return false;
  // Never collapse a multi-column neural grid into fewer columns unless the neural grid
  // severely dropped text or crushed many cells together.
  if (outerCols >= 3 && C < outerCols && !recoversText && !recoversCrushedCols) return false;

  // Sub-column splitting for tightly spaced wireless columns: when DBNet merges two
  // closely-spaced columns on data rows (e.g. a narrow index column next to an ID/phone
  // column) while keeping them as separate OCR boxes on at least one header/metadata row,
  // detect the aligned interior ink whitespace gutter per row and re-recognize each half.
  std::vector<OcrBox> workBoxes;
  const std::vector<OcrBox>* boxPtr = &ocrBoxes;
  if (recBatch && bgr.type() == CV_8UC3) {
    struct RowSplitCand {
      int row = 0;
      int boxIdx = 0;
      int gapMid = 0;
    };
    const double tblW = (double)(xs[(size_t)C] - xs[0]);
    const int minInkGap = std::max(5, (int)std::lround(medH * 0.30));
    const int alignTol = std::max(8, (int)std::lround(medH));
    cv::Mat gray;
    std::vector<int> newSplits;
    std::vector<RowSplitCand> acceptedSplits;

    for (int c = 0; c < C; ++c) {
      std::vector<std::pair<double, double>> multiPairs;
      std::vector<std::pair<int, int>> singleRows;
      for (int r = 0; r < R; ++r) {
        if (rows[(size_t)r].size() == 1) {
          const OcrBox& ob = ocrBoxes[(size_t)rows[(size_t)r][0]];
          if ((ob.rect.x2 - ob.rect.x1) > tblW * 0.45) continue;
        }
        std::vector<int> inCol;
        for (int idx : rows[(size_t)r]) {
          const OcrBox& ob = ocrBoxes[(size_t)idx];
          const double cx = (ob.rect.x1 + ob.rect.x2) * 0.5;
          const int col = std::clamp(
              (int)(std::upper_bound(xs.begin(), xs.end(), (int)cx) - xs.begin()) - 1, 0, C - 1);
          if (col == c) inCol.push_back(idx);
        }
        if (inCol.size() >= 2) {
          std::stable_sort(inCol.begin(), inCol.end(), [&](int a, int b) {
            return ocrBoxes[(size_t)a].rect.x1 < ocrBoxes[(size_t)b].rect.x1;
          });
          for (size_t k = 0; k + 1 < inCol.size(); ++k) {
            const OcrBox& lb = ocrBoxes[(size_t)inCol[k]];
            const OcrBox& rb = ocrBoxes[(size_t)inCol[k + 1]];
            if (lb.rect.x2 <= rb.rect.x1 + 2.0) {
              multiPairs.push_back(
                  {(lb.rect.x1 + lb.rect.x2) * 0.5, (rb.rect.x1 + rb.rect.x2) * 0.5});
            }
          }
        } else if (inCol.size() == 1) {
          singleRows.push_back({r, inCol[0]});
        }
      }
      if (multiPairs.empty() || singleRows.size() < 3) continue;
      if (gray.empty()) cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);

      std::vector<RowSplitCand> rowSplits;
      for (const auto& sr : singleRows) {
        const OcrBox& ob = ocrBoxes[(size_t)sr.second];
        if (ob.rect.x2 - ob.rect.x1 < medH * 2.0) continue;
        const int bx1 = std::clamp((int)std::floor(ob.rect.x1), 0, W - 1);
        const int bx2 = std::clamp((int)std::ceil(ob.rect.x2), bx1 + 1, W);
        const int by1 = std::clamp((int)std::floor(ob.rect.y1) + 1, 0, bgr.rows - 1);
        const int by2 = std::clamp((int)std::ceil(ob.rect.y2) - 1, by1 + 1, bgr.rows);
        const int roiW = bx2 - bx1;
        if (roiW < minInkGap + 6) continue;

        std::vector<int> colInk((size_t)roiW, 0);
        for (int y = by1; y < by2; ++y) {
          const uchar* gp = gray.ptr<uchar>(y) + bx1;
          for (int x = 0; x < roiW; ++x) {
            if (gp[x] < 200) ++colInk[(size_t)x];
          }
        }
        std::vector<int> prefInk((size_t)roiW + 1, 0);
        for (int x = 0; x < roiW; ++x)
          prefInk[(size_t)x + 1] = prefInk[(size_t)x] + (colInk[(size_t)x] >= 2 ? 1 : 0);
        const int totalInkCols = prefInk[(size_t)roiW];
        if (totalInkCols < 6) continue;

        int bestGapW = 0;
        int bestGapMid = -1;
        int gapStart = -1;
        for (int x = 0; x < roiW; ++x) {
          if (colInk[(size_t)x] < 2) {
            if (gapStart < 0) gapStart = x;
          } else {
            if (gapStart >= 0) {
              const int leftInk = prefInk[(size_t)gapStart];
              const int rightInk = totalInkCols - prefInk[(size_t)x];
              const int gapW = x - gapStart;
              if (leftInk >= 2 && rightInk >= 4 && gapW >= minInkGap && gapW > bestGapW) {
                bestGapW = gapW;
                bestGapMid = bx1 + (gapStart + x) / 2;
              }
              gapStart = -1;
            }
          }
        }
        if (bestGapMid >= 0) rowSplits.push_back({sr.first, sr.second, bestGapMid});
      }
      if (rowSplits.size() < 3) continue;

      std::vector<double> mids;
      mids.reserve(rowSplits.size());
      for (const auto& s : rowSplits) mids.push_back((double)s.gapMid);
      const int medSplitX = (int)std::lround(wired_detail::medianOr(mids, 0.0));
      if (medSplitX <= xs[(size_t)c] + 6 || medSplitX >= xs[(size_t)c + 1] - 6) continue;

      int aligned = 0;
      for (const auto& s : rowSplits) {
        if (std::abs(s.gapMid - medSplitX) <= alignTol) ++aligned;
      }
      if (aligned * 4 < (int)rowSplits.size() * 3) continue;

      bool multiConsistent = false;
      for (const auto& mp : multiPairs) {
        if (mp.first < (double)medSplitX && (double)medSplitX < mp.second) {
          multiConsistent = true;
          break;
        }
      }
      if (!multiConsistent) continue;

      newSplits.push_back(medSplitX);
      for (const auto& s : rowSplits) {
        if (std::abs(s.gapMid - medSplitX) <= alignTol) acceptedSplits.push_back(s);
      }
    }

    if (!newSplits.empty() && !acceptedSplits.empty()) {
      for (int sx : newSplits) xs.push_back(sx);
      std::sort(xs.begin(), xs.end());
      C = (int)xs.size() - 1;

      std::vector<cv::Mat> crops;
      crops.reserve(acceptedSplits.size() * 2);
      for (const auto& s : acceptedSplits) {
        const OcrBox& ob = ocrBoxes[(size_t)s.boxIdx];
        const int y1 = std::clamp((int)std::floor(ob.rect.y1) - 2, 0, bgr.rows - 1);
        const int y2 = std::clamp((int)std::ceil(ob.rect.y2) + 2, y1 + 1, bgr.rows);
        const int lx1 = std::clamp((int)std::floor(ob.rect.x1) - 2, 0, bgr.cols - 1);
        const int lx2 = std::clamp(s.gapMid + 1, lx1 + 1, bgr.cols);
        const int rx1 = std::clamp(s.gapMid - 1, 0, bgr.cols - 1);
        const int rx2 = std::clamp((int)std::ceil(ob.rect.x2) + 2, rx1 + 1, bgr.cols);
        crops.push_back(bgr(cv::Rect(lx1, y1, lx2 - lx1, y2 - y1)).clone());
        crops.push_back(bgr(cv::Rect(rx1, y1, rx2 - rx1, y2 - y1)).clone());
      }
      const std::vector<std::string> texts = recBatch(crops);
      if (texts.size() == crops.size()) {
        workBoxes = ocrBoxes;
        for (size_t k = 0; k < acceptedSplits.size(); ++k) {
          const std::string& ltxt = texts[2 * k];
          const std::string& rtxt = texts[2 * k + 1];
          if (ltxt.empty() || rtxt.empty()) continue;
          const auto& s = acceptedSplits[k];
          OcrBox rightBox = workBoxes[(size_t)s.boxIdx];
          workBoxes[(size_t)s.boxIdx].rect.x2 = (double)(s.gapMid - 1);
          workBoxes[(size_t)s.boxIdx].text = ltxt;
          rightBox.rect.x1 = (double)(s.gapMid + 1);
          rightBox.text = rtxt;
          const int newIdx = (int)workBoxes.size();
          workBoxes.push_back(std::move(rightBox));
          rows[(size_t)s.row].push_back(newIdx);
        }
        boxPtr = &workBoxes;
      }
    }
  }

  TableResult res;
  res.tableCls = "wireless_table";
  res.grid.assign((size_t)R, std::vector<std::string>((size_t)C));
  res.spans.assign((size_t)R, std::vector<CellSpan>((size_t)C));
  res.colPx.reserve((size_t)C);
  for (int c = 0; c < C; ++c)
    res.colPx.push_back(std::max(8.0, (double)(xs[(size_t)c + 1] - xs[(size_t)c])));
  res.rowPx.reserve((size_t)R);

  std::vector<double> rowMinY((size_t)R, 0.0), rowMaxY((size_t)R, 0.0);
  for (int r = 0; r < R; ++r) {
    double minY = 1e18, maxY = -1e18;
    std::stable_sort(rows[(size_t)r].begin(), rows[(size_t)r].end(), [&](int a, int b) {
      return (*boxPtr)[(size_t)a].rect.x1 < (*boxPtr)[(size_t)b].rect.x1;
    });
    for (int idx : rows[(size_t)r]) {
      minY = std::min(minY, (*boxPtr)[(size_t)idx].rect.y1);
      maxY = std::max(maxY, (*boxPtr)[(size_t)idx].rect.y2);
    }
    rowMinY[(size_t)r] = minY;
    rowMaxY[(size_t)r] = maxY;
    res.rowPx.push_back(std::max(12.0, maxY - minY + 6.0));

    // Single wide title row spanning across multiple columns -> colspan=C.
    if (rows[(size_t)r].size() == 1) {
      const OcrBox& ob = (*boxPtr)[(size_t)rows[(size_t)r][0]];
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
      const OcrBox& ob = (*boxPtr)[(size_t)idx];
      const double cx = (ob.rect.x1 + ob.rect.x2) * 0.5;
      int col = (int)(std::upper_bound(xs.begin(), xs.end(), (int)cx) - xs.begin()) - 1;
      col = std::clamp(col, 0, C - 1);
      if (!res.grid[(size_t)r][(size_t)col].empty()) res.grid[(size_t)r][(size_t)col] += " ";
      res.grid[(size_t)r][(size_t)col] += ob.text;
    }
  }

  // Merge wrapped continuation rows (empty col 0 with tighter vertical gap than normal
  // row-to-row spacing) back into their parent row so multi-line wireless cells don't
  // inflate row count.
  if (R >= 5 && C >= 3) {
    int col0Filled = 0;
    std::vector<double> intraGaps, interGaps;
    for (int r = 0; r < R; ++r) {
      if (!res.grid[(size_t)r][0].empty() && res.spans[(size_t)r][0].colspan == 1) ++col0Filled;
      if (r == 0) continue;
      if (res.spans[(size_t)r][0].colspan != 1 || res.spans[(size_t)r][0].anchorRow >= 0 ||
          res.spans[(size_t)r - 1][0].colspan != 1)
        continue;
      const double gap = rowMinY[(size_t)r] - rowMaxY[(size_t)r - 1];
      if (res.grid[(size_t)r][0].empty())
        intraGaps.push_back(gap);
      else
        interGaps.push_back(gap);
    }
    if (col0Filled * 10 >= R * 3 && !intraGaps.empty() && !interGaps.empty()) {
      std::sort(intraGaps.begin(), intraGaps.end());
      std::sort(interGaps.begin(), interGaps.end());
      const double medIntra = intraGaps[intraGaps.size() / 2];
      const double medInter = interGaps[interGaps.size() / 2];
      if (medIntra <= medInter * 0.82 || medIntra <= medH * 0.45) {
        const double maxContGap = std::min(medInter * 0.92, std::max(medIntra * 1.35, medH * 0.50));
        std::vector<std::vector<std::string>> newGrid;
        std::vector<std::vector<CellSpan>> newSpans;
        std::vector<double> newRowPx, newMinY, newMaxY;
        newGrid.reserve((size_t)R);
        newSpans.reserve((size_t)R);
        newRowPx.reserve((size_t)R);
        newMinY.reserve((size_t)R);
        newMaxY.reserve((size_t)R);
        for (int r = 0; r < R; ++r) {
          const bool isContCand =
              !newGrid.empty() && res.spans[(size_t)r][0].colspan == 1 &&
              res.spans[(size_t)r][0].anchorRow < 0 && res.grid[(size_t)r][0].empty() &&
              newSpans.back()[0].colspan == 1 && !newGrid.back()[0].empty() &&
              (rowMinY[(size_t)r] - newMaxY.back()) <= maxContGap;
          if (isContCand) {
            for (int c = 1; c < C; ++c) {
              if (res.grid[(size_t)r][(size_t)c].empty()) continue;
              if (!newGrid.back()[(size_t)c].empty()) newGrid.back()[(size_t)c] += " ";
              newGrid.back()[(size_t)c] += res.grid[(size_t)r][(size_t)c];
            }
            newMaxY.back() = std::max(newMaxY.back(), rowMaxY[(size_t)r]);
            newRowPx.back() = std::max(12.0, newMaxY.back() - newMinY.back() + 6.0);
          } else {
            const int dstIdx = (int)newGrid.size();
            newGrid.push_back(std::move(res.grid[(size_t)r]));
            newSpans.push_back(std::move(res.spans[(size_t)r]));
            for (int c = 0; c < C; ++c) {
              if (newSpans.back()[(size_t)c].anchorRow >= 0)
                newSpans.back()[(size_t)c].anchorRow = dstIdx;
            }
            newRowPx.push_back(res.rowPx[(size_t)r]);
            newMinY.push_back(rowMinY[(size_t)r]);
            newMaxY.push_back(rowMaxY[(size_t)r]);
          }
        }
        res.grid = std::move(newGrid);
        res.spans = std::move(newSpans);
        res.rowPx = std::move(newRowPx);
        R = (int)res.grid.size();
      }
    }
  }

  const bool postRecoversRows = (R >= outerRows + 2);
  const int newChars = wired_detail::textCharCount(res.grid);
  if (newChars < (int)(outerChars * 0.98)) return false;
  int newNonEmpty = 0;
  for (const auto& row : res.grid) {
    for (const auto& cell : row) {
      if (!cell.empty()) ++newNonEmpty;
    }
  }
  if (!postRecoversRows && !recoversText) {
    const bool okSingleDrop = recoversSingleDroppedRow && (newChars >= outerChars + 4) &&
                              (outerNonEmptyCells <= 0 || newNonEmpty >= outerNonEmptyCells + 3);
    const int minUncrushGain = (C > outerCols) ? 4 : std::max(8, outerNonEmptyCells / 8);
    const bool okCrushedCols = recoversCrushedCols &&
                               (outerNonEmptyCells <= 0 || newNonEmpty >= outerNonEmptyCells + minUncrushGain);
    if (!okSingleDrop && !okCrushedCols) return false;
  }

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

// Recovers missed horizontal cell merges (colspan) in wired tables when SLANet_plus
// emits a wide merged cell's text in column c followed by empty sibling cells c+1..c+k.
// Requires DUAL physical proof before merging each boundary xs[nextC]:
//   1. No vertical border rule exists at xs[nextC] within the row band [y0, y1] (cov < 0.25).
//   2. The anchor cell's actual OCR text physically crosses past xs[nextC] + 6 px.
// Strictly preserves cell text and shape, never merges ordinary empty neighbor cells.
inline bool recoverWiredMissingColspans(const cv::Mat& bgr, const std::vector<OcrBox>& ocrBoxes,
                                        TableResult* res, bool colorRules = false) {
  if (!res || bgr.empty() || bgr.type() != CV_8UC3 || ocrBoxes.empty()) return false;
  if (res->tableCls != "wired_table") return false;
  const int R = (int)res->grid.size();
  if (R < 2 || res->grid[0].empty()) return false;
  const int C = (int)res->grid[0].size();
  if (C < 3) return false;
  if ((int)res->spans.size() != R || (int)res->spans[0].size() != C) return false;

  cv::Mat hMask, vMask;
  wired_detail::GridContrastProfile prof;
  wired_detail::extractGridLineMasksAdaptive(bgr, &hMask, &vMask, colorRules,
                                             wired_detail::MaskTier::Standard, &prof,
                                             /*suppressDarkHalo=*/true);
  const WiredGridConfig cfg =
      wired_detail::makeAdaptiveConfig(WiredGridConfig{}, prof, wired_detail::MaskTier::Standard);

  std::vector<int> xs, ys;
  if (!wired_detail::detectGridCoordinates(hMask, vMask, ocrBoxes, C, &xs, &ys, cfg)) {
    return false;
  }
  if ((int)xs.size() != C + 1 || (int)ys.size() != R + 1) return false;

  cv::Mat gray;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);

  // Precompute per-(row, colBoundary) vertical border coverage so we can tell
  // whether a missing vertical wall at xs[k] is a genuine merged cell inside a
  // fully-wired grid (walls present on >= max(2, (R-1)/2) other rows) vs a
  // horizontal-only / semi-wired table where vertical lines are absent everywhere.
  std::vector<std::vector<double>> vCov((size_t)R, std::vector<double>((size_t)C + 1, 1.0));
  std::vector<int> colWallRows((size_t)C + 1, 0);
  for (int r = 0; r < R; ++r) {
    const int yTop = ys[(size_t)r];
    const int yBot = ys[(size_t)r + 1];
    const int rowH = yBot - yTop;
    if (rowH < 8) continue;
    const int padY = std::min(3, rowH / 5);
    const int y0 = std::min(yTop + padY, yBot - 1);
    const int y1 = std::max(y0 + 1, yBot - padY);
    for (int k = 1; k < C; ++k) {
      const double cov = wired_detail::borderCoverage(
          vMask, gray, true, xs[(size_t)k], y0, y1 - y0, cfg.edgeGradient, cfg.lineContrast, &bgr);
      vCov[(size_t)r][(size_t)k] = cov;
      if (cov >= 0.60) ++colWallRows[(size_t)k];
    }
  }
  const int minOtherWallRows = std::max(2, (R - 1) / 2);

  bool changed = false;
  for (int r = 0; r < R; ++r) {
    const int yTop = ys[(size_t)r];
    const int yBot = ys[(size_t)r + 1];
    const int rowH = yBot - yTop;
    if (rowH < 8) continue;

    for (int c = 0; c + 1 < C; ++c) {
      CellSpan& sp = res->spans[(size_t)r][(size_t)c];
      if (sp.anchorRow >= 0 || sp.rowspan != 1) continue;
      if (res->grid[(size_t)r][(size_t)c].empty()) continue;

      const int curEnd = c + std::max(1, sp.colspan);
      if (curEnd >= C) continue;

      // Measure the physical right edge of OCR boxes belonging to this cell in row band r.
      const double cellLeft = (double)xs[(size_t)c] - 4.0;
      double maxOcrX2 = -1.0;
      for (const auto& ob : ocrBoxes) {
        if (ob.text.empty()) continue;
        const double cy = 0.5 * (ob.rect.y1 + ob.rect.y2);
        if (cy < (double)yTop - 2.0 || cy > (double)yBot + 2.0) continue;
        if (ob.rect.x1 < cellLeft) continue;
        if (ob.rect.x1 <= (double)xs[(size_t)curEnd] + 4.0) {
          maxOcrX2 = std::max(maxOcrX2, ob.rect.x2);
        }
      }
      const bool ocrCrossesFirst = (maxOcrX2 >= (double)xs[(size_t)curEnd] + 6.0);

      int newEnd = curEnd;
      while (newEnd < C) {
        const CellSpan& nxt = res->spans[(size_t)r][(size_t)newEnd];
        if (nxt.anchorRow >= 0 || nxt.rowspan != 1 || nxt.colspan != 1) break;
        if (!res->grid[(size_t)r][(size_t)newEnd].empty()) break;

        const double cov = vCov[(size_t)r][(size_t)newEnd];
        if (cov >= 0.25) break;

        // Proof 1 (OCR-crossing): text physically crosses xs[curEnd] and no border exists.
        // Proof 2 (Full-wired grid wall absence): xs[newEnd] has crisp vertical walls
        //         (cov >= 0.60) on >= max(2, (R-1)/2) other rows, yet virtually none
        //         (cov < 0.12) in this row.
        const int otherWalls = colWallRows[(size_t)newEnd] - (cov >= 0.60 ? 1 : 0);
        const bool strongWiredAbsence = (otherWalls >= minOtherWallRows && cov < 0.12);
        if (!ocrCrossesFirst && !strongWiredAbsence) break;
        ++newEnd;
      }

      if (newEnd > curEnd) {
        sp.colspan = newEnd - c;
        for (int k = curEnd; k < newEnd; ++k) {
          res->spans[(size_t)r][(size_t)k] = {1, 1, r, c};
        }
        changed = true;
      }
    }
  }

  if (changed) {
    res->html = "<html><body><table>";
    for (int r = 0; r < R; ++r) {
      res->html += "<tr>";
      for (int c = 0; c < C; ++c) {
        const CellSpan& sp = res->spans[(size_t)r][(size_t)c];
        if (sp.anchorRow >= 0) continue;
        std::string attrs;
        if (sp.colspan > 1) attrs += " colspan=\"" + std::to_string(sp.colspan) + "\"";
        if (sp.rowspan > 1) attrs += " rowspan=\"" + std::to_string(sp.rowspan) + "\"";
        res->html += "<td" + attrs + ">" + wired_detail::escapeHtml(res->grid[(size_t)r][(size_t)c]) + "</td>";
      }
      res->html += "</tr>";
    }
    res->html += "</table></body></html>";
  }
  return changed;
}

}  // namespace tr
