#pragma once
// Interactive, non-destructive image cleanup for Snap2Excel-PP.
//
// Performance & UX architecture:
// - CleanupPrecompCache precomputes local paper background, gray, CIE Lab, and text/grid
//   protection mask once per image/rotation (downscaled to <=1280px for interactive preview),
//   making slider drags, eyedropper picks, and brush edits run in <10 ms (60+ FPS).
// - High-chroma seals (red/blue/purple) use most-transparent channel recovery so dark text
//   underneath translucent stamps is preserved cleanly.
// - Supports 3 normalized brush kinds: Erase (paint paper bg), Scope (restrict color/stamp
//   removal to painted region), and Protect (restore original pixels unconditionally).
// - autoDetectInterference() inspects the precomputed cache in ~5 ms to suggest/apply
//   one-click smart cleanup (red stamp / blue stamp / light gray watermark).
#include <opencv2/core.hpp>
#include <opencv2/geometry.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "dl_models.h"

namespace tr {

enum class CleanupStrokeKind {
  Erase = 0,          // cover annotations/logos/noise with local paper background
  Scope = 1,          // restrict color/stamp/watermark cleanup to painted area
  Protect = 2,        // protect region from all cleanup (restore original pixels)
  SmartErase = 3,     // smart brush: auto-classifies red stamp / colored stamp / watermark / smudge under stroke
  PickWatermark = 4,  // user watermark sampler: extracts 3D color-line signature & removes across whole image
};

enum class SmartStrokeType {
  Auto = 0,
  RedStamp = 1,
  ColorSample = 2,
  Watermark = 3,
  HardErase = 4,
};

struct ColorSample {
  float normX = 0.0f;  // sampled position in rotated image normalized [0, 1] (-1 for auto)
  float normY = 0.0f;
  uint8_t b = 200;
  uint8_t g = 200;
  uint8_t r = 200;
  float labL = 200.0f;  // OpenCV 8-bit Lab: L in [0,255], a/b in [0,255] (128 neutral)
  float labA = 128.0f;
  float labB = 128.0f;
  float chroma = 0.0f;  // hypot(labA - 128, labB - 128)
  int bestChannel = 2;  // BGR channel with highest reflectance (R=2 red, B=0 blue, G=1 green)

  bool operator==(const ColorSample& o) const {
    return std::fabs(normX - o.normX) < 1e-4f && std::fabs(normY - o.normY) < 1e-4f &&
           b == o.b && g == o.g && r == o.r;
  }
  bool operator!=(const ColorSample& o) const { return !(*this == o); }
};

// Physical 3D RGB Color-Line absorption + exact RGB signature extracted when a user clicks or drags
// across a watermark ("选水印" mode or SmartBrush -> "应用到全图").
struct WatermarkSample {
  float normX = 0.0f;
  float normY = 0.0f;
  std::vector<cv::Point2f> seedPts;  // normalized clicked/dragged points for connected-block removal
  uint8_t seedB = 0;                 // sampled pixel BGR at user click/stroke
  uint8_t seedG = 0;
  uint8_t seedR = 0;
  bool hasSeedRgb = false;
  bool connectedOnly = false;        // true = continuously remove only connected watermark block(s) at seedPts
  float uB = 0.57735f;         // unit absorption direction (bg - img) in BGR space
  float uG = 0.57735f;
  float uR = 0.57735f;
  float medProj = 18.0f;       // 50th-percentile parallel attenuation along u
  float p85Proj = 28.0f;       // 85th-percentile parallel attenuation
  float p98Proj = 42.0f;       // 98th-percentile parallel attenuation
  float orthSpread = 4.0f;     // 80th-percentile orthogonal RGB residual ||d - (d.u)u||
  float chroma = 0.0f;         // chromaticity of absorption vector (0 = neutral gray)
  float strokeWidthPx = 14.0f; // estimated watermark stroke width at sampled resolution
  float refShortDim = 1000.0f; // min(width, height) when sampled (scales strokeWidthPx to full-res)
  float cWm[3] = {0.0f, 0.0f, 0.0f};       // estimated watermark paint RGB (for dark-ink un-lifting)
  float inkFloor[3] = {0.0f, 0.0f, 0.0f};  // core dark ink floor RGB
  float maxDInk = 0.0f;
  float alphaPk = 0.0f;
  bool lightOnDark = false;    // true when watermark is brighter than background (dark-mode tables)
  bool valid = false;

  bool operator==(const WatermarkSample& o) const {
    if (valid != o.valid || lightOnDark != o.lightOnDark || connectedOnly != o.connectedOnly ||
        hasSeedRgb != o.hasSeedRgb || seedB != o.seedB || seedG != o.seedG || seedR != o.seedR ||
        seedPts.size() != o.seedPts.size() ||
        std::fabs(normX - o.normX) >= 1e-4f || std::fabs(normY - o.normY) >= 1e-4f ||
        std::fabs(uB - o.uB) >= 1e-3f || std::fabs(uG - o.uG) >= 1e-3f ||
        std::fabs(uR - o.uR) >= 1e-3f || std::fabs(medProj - o.medProj) >= 1e-2f) {
      return false;
    }
    for (size_t i = 0; i < seedPts.size(); ++i) {
      if (std::fabs(seedPts[i].x - o.seedPts[i].x) >= 1e-4f ||
          std::fabs(seedPts[i].y - o.seedPts[i].y) >= 1e-4f) {
        return false;
      }
    }
    return true;
  }
  bool operator!=(const WatermarkSample& o) const { return !(*this == o); }
};

struct CleanupStroke {
  std::vector<cv::Point2f> pts;  // normalized [0, 1] coordinates in rotated image
  float radiusNorm = 0.020f;     // radius relative to min(width, height)
  CleanupStrokeKind kind = CleanupStrokeKind::Erase;
  SmartStrokeType smartType = SmartStrokeType::Auto;
  ColorSample smartSample;
  WatermarkSample smartWmSample;

  bool operator==(const CleanupStroke& o) const {
    if (kind != o.kind || smartType != o.smartType || smartSample != o.smartSample ||
        smartWmSample != o.smartWmSample ||
        std::fabs(radiusNorm - o.radiusNorm) > 1e-5f || pts.size() != o.pts.size())
      return false;
    for (size_t i = 0; i < pts.size(); ++i) {
      if (std::fabs(pts[i].x - o.pts[i].x) > 1e-4f ||
          std::fabs(pts[i].y - o.pts[i].y) > 1e-4f)
        return false;
    }
    return true;
  }
  bool operator!=(const CleanupStroke& o) const { return !(*this == o); }
};

struct ImageCleanupConfig {
  std::vector<ColorSample> colorSamples;
  std::vector<WatermarkSample> watermarkSamples;
  std::vector<CleanupStroke> strokes;
  bool autoWatermark = false;
  bool userExplicitWatermark = false;  // true when user explicitly toggled watermark removal
  bool autoRedStamp = false;
  float tolerance = 34.0f;  // 10..80 (Lab distance / watermark unmixing strength)
  bool protectText = true;
  bool hasCrop = false;
  float cropX0 = 0.0f;
  float cropY0 = 0.0f;
  float cropX1 = 1.0f;
  float cropY1 = 1.0f;
  int rotateQuarter = 0;  // 0, 1 (90 CW), 2 (180), 3 (270 CW)
  bool applyToAllPdfPages = false;
  int targetPdfPage = -1;  // 0-based page edited in GUI (-1 = N/A or all)

  bool hasStrokesOfKind(CleanupStrokeKind k) const {
    for (const auto& s : strokes) {
      if (s.kind == k && !s.pts.empty()) return true;
    }
    return false;
  }
  bool hasScopeStrokes() const { return hasStrokesOfKind(CleanupStrokeKind::Scope); }
  bool hasEraseStrokes() const { return hasStrokesOfKind(CleanupStrokeKind::Erase); }
  bool hasProtectStrokes() const { return hasStrokesOfKind(CleanupStrokeKind::Protect); }
  bool hasSmartEraseStrokes() const { return hasStrokesOfKind(CleanupStrokeKind::SmartErase); }
  bool hasPickWatermarkStrokes() const { return hasStrokesOfKind(CleanupStrokeKind::PickWatermark); }

  bool hasValidCrop() const {
    return hasCrop && (cropX1 - cropX0) >= 0.02f && (cropY1 - cropY0) >= 0.02f &&
           !(cropX0 <= 0.002f && cropY0 <= 0.002f && cropX1 >= 0.998f && cropY1 >= 0.998f);
  }

  bool isActive() const {
    return !colorSamples.empty() || !watermarkSamples.empty() || hasEraseStrokes() ||
           hasSmartEraseStrokes() || autoWatermark || autoRedStamp || hasValidCrop() ||
           (rotateQuarter % 4) != 0;
  }

  bool operator==(const ImageCleanupConfig& o) const {
    return colorSamples == o.colorSamples && watermarkSamples == o.watermarkSamples &&
           strokes == o.strokes && autoWatermark == o.autoWatermark &&
           userExplicitWatermark == o.userExplicitWatermark && autoRedStamp == o.autoRedStamp &&
           std::fabs(tolerance - o.tolerance) < 1e-3f && protectText == o.protectText &&
           hasCrop == o.hasCrop && std::fabs(cropX0 - o.cropX0) < 1e-4f &&
           std::fabs(cropY0 - o.cropY0) < 1e-4f && std::fabs(cropX1 - o.cropX1) < 1e-4f &&
           std::fabs(cropY1 - o.cropY1) < 1e-4f && (rotateQuarter % 4) == (o.rotateQuarter % 4) &&
           applyToAllPdfPages == o.applyToAllPdfPages && targetPdfPage == o.targetPdfPage;
  }
  bool operator!=(const ImageCleanupConfig& o) const { return !(*this == o); }
};

// Precomputed per-image buffers for sub-10ms interactive preview updates.
struct CleanupPrecompCache {
  int rotateQuarter = -1;
  int maxLongEdge = 0;
  cv::Mat workBgr;
  cv::Mat bg;
  cv::Mat gray;
  mutable cv::Mat lab;
  cv::Mat guard;
  cv::Mat redBorderGuard;  // straight horizontal/vertical red lines (e.g. VAT invoice frames)
  mutable bool periodicWmTried = false;
  mutable bool periodicWmOk = false;
  mutable bool nonPeriodicWmOk = false;
  mutable cv::Mat periodicWmCleaned;
  mutable bool explicitWmTried = false;
  mutable bool explicitWmOk = false;
  mutable float explicitWmTol = -1.0f;
  mutable cv::Mat explicitWmCleaned;
  mutable bool stampDetectTried = false;
  mutable bool stampFoundRed = false;
  mutable bool stampFoundBlue = false;
  mutable ColorSample stampBlueSample;
  mutable cv::Mat autoRedStampMask;
  mutable cv::Mat autoBlueStampMask;
  mutable bool baseCleanedValid = false;
  mutable uint64_t baseCleanedKeyHash = 0;
  mutable cv::Mat baseCleanedBgr;

  const cv::Mat& ensureLab() const {
    if (lab.empty() && !workBgr.empty()) {
      cv::cvtColor(workBgr, lab, cv::COLOR_BGR2Lab);
    }
    return lab;
  }

  bool valid() const {
    return !workBgr.empty() && !bg.empty() && !gray.empty() && !guard.empty();
  }
  void clear() {
    rotateQuarter = -1;
    maxLongEdge = 0;
    workBgr.release();
    bg.release();
    gray.release();
    lab.release();
    guard.release();
    redBorderGuard.release();
    periodicWmTried = false;
    periodicWmOk = false;
    nonPeriodicWmOk = false;
    periodicWmCleaned.release();
    explicitWmTried = false;
    explicitWmOk = false;
    explicitWmTol = -1.0f;
    explicitWmCleaned.release();
    stampDetectTried = false;
    stampFoundRed = false;
    stampFoundBlue = false;
    autoRedStampMask.release();
    autoBlueStampMask.release();
    baseCleanedValid = false;
    baseCleanedKeyHash = 0;
    baseCleanedBgr.release();
  }
};

struct SmartCleanupSuggestion {
  bool foundRedStamp = false;
  bool foundBlueStamp = false;
  bool foundWatermark = false;
  ColorSample blueStampSample;
  std::wstring summaryZh;
  bool any() const { return foundRedStamp || foundBlueStamp || foundWatermark; }
};

namespace editor_detail {

inline int fastRound(double v) { return (v >= 0.0) ? (int)(v + 0.5) : (int)(v - 0.5); }
inline int fastRound(float v) { return (v >= 0.0f) ? (int)(v + 0.5f) : (int)(v - 0.5f); }

inline cv::Mat applyQuarterRotation(const cv::Mat& src, int quarter) {
  const int q = ((quarter % 4) + 4) % 4;
  if (q == 0 || src.empty()) return src;
  cv::Mat dst;
  if (q == 1)
    cv::rotate(src, dst, cv::ROTATE_90_CLOCKWISE);
  else if (q == 2)
    cv::rotate(src, dst, cv::ROTATE_180);
  else
    cv::rotate(src, dst, cv::ROTATE_90_COUNTERCLOCKWISE);
  return dst;
}

inline cv::Mat estimateLocalPaperBg(const cv::Mat& bgr) {
  const int h = bgr.rows, w = bgr.cols;
  const int64_t px = (int64_t)h * (int64_t)w;
  double scale = (px > 360000) ? std::sqrt(360000.0 / (double)px) : 1.0;
  const int minEdge = std::min(h, w);
  if (minEdge >= 320 && minEdge * scale < 320.0) {
    scale = 320.0 / (double)minEdge;
  }
  if (std::max(h, w) * scale > 2048.0) {
    scale = 2048.0 / (double)std::max(h, w);
  }
  cv::Mat scaled;
  if (scale < 1.0) {
    cv::resize(bgr, scaled,
               cv::Size(std::max(1, (int)std::lround(w * scale)),
                        std::max(1, (int)std::lround(h * scale))),
               0, 0, cv::INTER_AREA);
  } else {
    scaled = bgr;
  }
  const int k = std::clamp(((std::min(scaled.rows, scaled.cols) / 4) | 1), 15, 55);
  cv::Mat dilated, blurred, bg;
  cv::dilate(scaled, dilated,
             cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(k, k)));
  cv::GaussianBlur(dilated, blurred, cv::Size(15, 15), 0);
  if (scale < 1.0) {
    cv::resize(blurred, bg, cv::Size(w, h), 0, 0, cv::INTER_LINEAR);
  } else {
    bg = blurred;
  }
  return bg;
}

inline cv::Mat rasterizeStrokesMask(const std::vector<CleanupStroke>& strokes,
                                    CleanupStrokeKind kind, int w, int h) {
  cv::Mat mask = cv::Mat::zeros(h, w, CV_8U);
  const float minDim = (float)std::min(w, h);
  for (const auto& st : strokes) {
    if (st.kind != kind || st.pts.empty()) continue;
    const int radius = std::max(2, (int)std::lround(st.radiusNorm * minDim));
    if (st.pts.size() == 1) {
      const cv::Point p((int)std::lround(st.pts[0].x * (float)(w - 1)),
                        (int)std::lround(st.pts[0].y * (float)(h - 1)));
      cv::circle(mask, p, radius, cv::Scalar(255), cv::FILLED, cv::LINE_AA);
    } else {
      for (size_t i = 1; i < st.pts.size(); ++i) {
        const cv::Point p0((int)std::lround(st.pts[i - 1].x * (float)(w - 1)),
                           (int)std::lround(st.pts[i - 1].y * (float)(h - 1)));
        const cv::Point p1((int)std::lround(st.pts[i].x * (float)(w - 1)),
                           (int)std::lround(st.pts[i].y * (float)(h - 1)));
        cv::line(mask, p0, p1, cv::Scalar(255), radius * 2, cv::LINE_AA);
      }
    }
  }
  return mask;
}

// Builds a protection mask for dark text strokes and thin horizontal/vertical table rules.
inline cv::Mat buildTextAndGridGuard(const cv::Mat& bgr, const cv::Mat& gray) {
  const int h = bgr.rows, w = bgr.cols;
  cv::Mat guard = cv::Mat::zeros(h, w, CV_8U);

  cv::parallel_for_(cv::Range(0, h), [&](const cv::Range& range) {
    for (int y = range.start; y < range.end; ++y) {
      const uchar* p = bgr.ptr<uchar>(y);
      const uchar* gRow = gray.ptr<uchar>(y);
      uchar* dst = guard.ptr<uchar>(y);
      for (int x = 0; x < w; ++x) {
        if (gRow[x] >= 95) continue;
        const int b = p[3 * x];
        const int g = p[3 * x + 1];
        const int r = p[3 * x + 2];
        const int spread = std::max({r, g, b}) - std::min({r, g, b});
        if (spread < 48) {
          dst[x] = 255;
        }
      }
    }
  });

  // Subtract thick blobs (>= 7x7) first so large gray watermarks are never mistaken for rules.
  cv::Mat tmp, lineBin, thickBlobs, thinOnly, thinDil;
  tmp = 255 - gray;
  cv::threshold(tmp, lineBin, 18, 255, cv::THRESH_BINARY);
  tmp.release();
  cv::morphologyEx(lineBin, thickBlobs, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(7, 7)));
  cv::subtract(lineBin, thickBlobs, thinOnly);
  lineBin.release();
  thickBlobs.release();
  // Dilate 3x3 before long H/V rule opening so slightly skewed (1..2.5 deg) scanned table rules
  // are still recognized, then intersect back with thinOnly to keep exact 1-2px rule thickness.
  cv::dilate(thinOnly, thinDil, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));

  const int hk = std::clamp(w / 16, 28, 120);
  const int vk = std::clamp(h / 16, 26, 110);
  cv::morphologyEx(thinDil, tmp, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hk, 1)));
  cv::bitwise_and(tmp, thinOnly, tmp);
  cv::bitwise_or(guard, tmp, guard);
  cv::morphologyEx(thinDil, tmp, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, vk)));
  thinDil.release();
  cv::bitwise_and(tmp, thinOnly, tmp);
  thinOnly.release();
  cv::bitwise_or(guard, tmp, guard);
  // 1D local morphological contrast catches 1-2px sub-header cell dividers even inside shaded
  // header rows (e.g. gray=215 divider inside a gray=233 header cell).
  cv::Mat tmp2;
  cv::morphologyEx(gray, tmp, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 1)));
  cv::subtract(tmp, gray, tmp);
  cv::threshold(tmp, tmp, 9, 255, cv::THRESH_BINARY);
  cv::morphologyEx(tmp, tmp2, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, 16)));
  cv::bitwise_or(guard, tmp2, guard);

  cv::morphologyEx(gray, tmp, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, 5)));
  cv::subtract(tmp, gray, tmp);
  cv::threshold(tmp, tmp, 9, 255, cv::THRESH_BINARY);
  cv::morphologyEx(tmp, tmp2, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(16, 1)));
  cv::bitwise_or(guard, tmp2, guard);

  // Protect 1-px pitch dotted table borders (e.g. Excel hairline dotted rules [0,255,0,255])
  // so periodic dotted gridlines are never mistaken for periodic watermarks.
  cv::Mat dotDark;
  cv::threshold(gray, dotDark, 185, 255, cv::THRESH_BINARY_INV);
  cv::Mat hDot = cv::Mat::zeros(h, w, CV_8U);
  cv::Mat vDot = cv::Mat::zeros(h, w, CV_8U);
  for (int y = 1; y + 1 < h; ++y) {
    const uchar* dPrev = dotDark.ptr<uchar>(y - 1);
    const uchar* dCur = dotDark.ptr<uchar>(y);
    const uchar* dNext = dotDark.ptr<uchar>(y + 1);
    uchar* hp = hDot.ptr<uchar>(y);
    uchar* vp = vDot.ptr<uchar>(y);
    for (int x = 1; x + 1 < w; ++x) {
      if (!dCur[x]) continue;
      if (!dPrev[x] && !dNext[x]) hp[x] = 255;
      if (!dCur[x - 1] && !dCur[x + 1]) vp[x] = 255;
    }
  }
  cv::morphologyEx(hDot, tmp, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 1)));
  cv::morphologyEx(tmp, tmp2, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hk, 1)));
  cv::bitwise_and(tmp2, dotDark, tmp2);
  cv::bitwise_or(guard, tmp2, guard);

  cv::morphologyEx(vDot, tmp, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, 3)));
  cv::morphologyEx(tmp, tmp2, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, vk)));
  cv::bitwise_and(tmp2, dotDark, tmp2);
  cv::bitwise_or(guard, tmp2, guard);
  return guard;
}

inline cv::Mat buildRedBorderGuard(const cv::Mat& bgr) {
  const int h = bgr.rows, w = bgr.cols;
  cv::Mat redMask = cv::Mat::zeros(h, w, CV_8U);
  std::vector<int> rowCounts((size_t)h, 0);
  cv::parallel_for_(cv::Range(0, h), [&](const cv::Range& range) {
    for (int y = range.start; y < range.end; ++y) {
      const uchar* p = bgr.ptr<uchar>(y);
      uchar* dst = redMask.ptr<uchar>(y);
      int rc = 0;
      for (int x = 0; x < w; ++x) {
        const int r = p[3 * x + 2];
        if (r < 110) continue;
        const int b = p[3 * x];
        const int g = p[3 * x + 1];
        if ((r - std::max(g, b)) >= 28) {
          dst[x] = 255;
          ++rc;
        }
      }
      rowCounts[(size_t)y] = rc;
    }
  });
  int count = 0;
  for (int rc : rowCounts) count += rc;
  if (count < 100) return cv::Mat();
  const int hk = std::clamp(w / 10, 36, 160);
  const int vk = std::clamp(h / 8, 36, 160);
  cv::Mat rH, rV, borders;
  cv::morphologyEx(redMask, rH, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hk, 1)));
  cv::morphologyEx(redMask, rV, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, vk)));
  cv::bitwise_or(rH, rV, borders);
  if (cv::countNonZero(borders) == 0) return cv::Mat();
  cv::dilate(borders, borders, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
  return borders;
}

inline ColorSample makeColorSampleFromBgr(uint8_t b, uint8_t g, uint8_t r, float nx, float ny) {
  ColorSample out;
  out.normX = nx;
  out.normY = ny;
  out.b = b;
  out.g = g;
  out.r = r;
  cv::Mat patch(1, 1, CV_8UC3, cv::Scalar(b, g, r));
  cv::Mat lab;
  cv::cvtColor(patch, lab, cv::COLOR_BGR2Lab);
  const cv::Vec3b lv = lab.at<cv::Vec3b>(0, 0);
  out.labL = (float)lv[0];
  out.labA = (float)lv[1];
  out.labB = (float)lv[2];
  out.chroma = std::hypot(out.labA - 128.0f, out.labB - 128.0f);
  if (r >= g && r >= b)
    out.bestChannel = 2;
  else if (b >= g && b >= r)
    out.bestChannel = 0;
  else
    out.bestChannel = 1;
  return out;
}

inline bool isDarkBackgroundTable(const cv::Mat& gray) {
  if (gray.empty()) return false;
  const int h = gray.rows, w = gray.cols;
  const int stepY = std::max(1, h / 96);
  const int stepX = std::max(1, w / 96);
  std::vector<uchar> samples;
  samples.reserve(96 * 96);
  int bright = 0;
  for (int y = 0; y < h; y += stepY) {
    const uchar* gp = gray.ptr<uchar>(y);
    for (int x = 0; x < w; x += stepX) {
      samples.push_back(gp[x]);
      if (gp[x] > 150) ++bright;
    }
  }
  if (samples.empty()) return false;
  const size_t mid = samples.size() / 2;
  std::nth_element(samples.begin(), samples.begin() + (std::ptrdiff_t)mid, samples.end());
  const double brightFrac = (double)bright / (double)samples.size();
  return samples[mid] < 105 && brightFrac < 0.38;
}

inline double estimateBodyGlyphHeight(const cv::Mat& bgr, const cv::Mat& gray) {
  const int h = bgr.rows, w = bgr.cols;
  cv::Mat dark = cv::Mat::zeros(h, w, CV_8U);
  cv::parallel_for_(cv::Range(0, h), [&](const cv::Range& range) {
    for (int y = range.start; y < range.end; ++y) {
      const uchar* p = bgr.ptr<uchar>(y);
      const uchar* gp = gray.ptr<uchar>(y);
      uchar* dp = dark.ptr<uchar>(y);
      for (int x = 0; x < w; ++x) {
        if (gp[x] < 105) {
          const int b = p[3 * x], g = p[3 * x + 1], r = p[3 * x + 2];
          if (std::max({b, g, r}) - std::min({b, g, r}) < 52) dp[x] = 255;
        }
      }
    }
  });
  cv::Mat labels, stats, centroids;
  const int n = cv::connectedComponentsWithStats(dark, labels, stats, centroids, 8, CV_32S);
  std::vector<int> heights;
  heights.reserve(512);
  for (int i = 1; i < n; ++i) {
    const int bw = stats.at<int>(i, cv::CC_STAT_WIDTH);
    const int bh = stats.at<int>(i, cv::CC_STAT_HEIGHT);
    const int area = stats.at<int>(i, cv::CC_STAT_AREA);
    if (area >= 16 && bh >= 6 && bh < 160 && bw < 260) heights.push_back(bh);
  }
  if (heights.size() < 16) return std::clamp((double)std::min(h, w) / 48.0, 11.0, 26.0);
  const size_t mid = heights.size() / 2;
  std::nth_element(heights.begin(), heights.begin() + (std::ptrdiff_t)mid, heights.end());
  return std::clamp((double)heights[mid], 10.0, 34.0);
}

// 1D horizontal row-preserving background interpolation across masked interference & dark ink.
// Bridges arbitrarily wide seals/logos/watermarks while preventing any vertical bleed across
// zebra-striped table rows or colored header bands.
inline cv::Mat interpolateMaskedRowBg(const cv::Mat& srcBgr, const cv::Mat& gray,
                                      const cv::Mat& excludeMask, const cv::Rect& bounds,
                                      int maxBridgeSpan = 0) {
  const int w = srcBgr.cols;
  cv::Mat out(bounds.height, bounds.width, CV_8UC3);
  const int xEnd = bounds.x + bounds.width;

  cv::parallel_for_(cv::Range(0, bounds.height), [&](const cv::Range& range) {
    std::vector<uint8_t> blocked((size_t)w, 0);
    std::vector<uint8_t> blockedDil((size_t)w, 0);
    for (int ry = range.start; ry < range.end; ++ry) {
      const int y = bounds.y + ry;
      const uchar* sp = srcBgr.ptr<uchar>(y);
      const uchar* gp = gray.ptr<uchar>(y);
      const uchar* mp = excludeMask.ptr<uchar>(y);
      for (int x = 0; x < w; ++x) {
        blocked[(size_t)x] = (mp[x] != 0 || gp[x] < 135) ? 1 : 0;
      }
      for (int x = 0; x < w; ++x) {
        const uint8_t b0 = (x > 0) ? blocked[(size_t)(x - 1)] : blocked[(size_t)x];
        const uint8_t b1 = blocked[(size_t)x];
        const uint8_t b2 = (x + 1 < w) ? blocked[(size_t)(x + 1)] : blocked[(size_t)x];
        blockedDil[(size_t)x] = (b0 | b1 | b2);
      }

      uchar* dst = out.ptr<uchar>(ry);
      int x = bounds.x;
      while (x < xEnd) {
        if (!blockedDil[(size_t)x]) {
          const int rx = x - bounds.x;
          dst[3 * rx] = sp[3 * x];
          dst[3 * rx + 1] = sp[3 * x + 1];
          dst[3 * rx + 2] = sp[3 * x + 2];
          ++x;
          continue;
        }
        int spanL = x;
        while (spanL > 0 && blockedDil[(size_t)(spanL - 1)]) --spanL;
        int spanR = x;
        while (spanR + 1 < w && blockedDil[(size_t)(spanR + 1)]) ++spanR;
        if (maxBridgeSpan > 0 && (spanR - spanL + 1) > maxBridgeSpan) {
          const int skipEnd = std::min(xEnd, spanR + 1);
          for (int fx = x; fx < skipEnd; ++fx) {
            const int rx = fx - bounds.x;
            dst[3 * rx] = sp[3 * fx]; dst[3 * rx + 1] = sp[3 * fx + 1]; dst[3 * rx + 2] = sp[3 * fx + 2];
          }
          x = skipEnd;
          continue;
        }

        float colL[3] = {0.0f, 0.0f, 0.0f};
        int cntL = 0;
        for (int lx = spanL - 1; lx >= 0 && cntL < 10; --lx) {
          if (!blockedDil[(size_t)lx]) {
            colL[0] += (float)sp[3 * lx];
            colL[1] += (float)sp[3 * lx + 1];
            colL[2] += (float)sp[3 * lx + 2];
            ++cntL;
          }
        }
        float colR[3] = {0.0f, 0.0f, 0.0f};
        int cntR = 0;
        for (int rx2 = spanR + 1; rx2 < w && cntR < 10; ++rx2) {
          if (!blockedDil[(size_t)rx2]) {
            colR[0] += (float)sp[3 * rx2];
            colR[1] += (float)sp[3 * rx2 + 1];
            colR[2] += (float)sp[3 * rx2 + 2];
            ++cntR;
          }
        }

        if (cntL > 0) {
          const float invL = 1.0f / (float)cntL;
          colL[0] *= invL;
          colL[1] *= invL;
          colL[2] *= invL;
        }
        if (cntR > 0) {
          const float invR = 1.0f / (float)cntR;
          colR[0] *= invR;
          colR[1] *= invR;
          colR[2] *= invR;
        }
        if (cntL == 0 && cntR > 0) {
          colL[0] = colR[0];
          colL[1] = colR[1];
          colL[2] = colR[2];
          cntL = cntR;
        } else if (cntR == 0 && cntL > 0) {
          colR[0] = colL[0];
          colR[1] = colL[1];
          colR[2] = colL[2];
          cntR = cntL;
        } else if (cntL == 0 && cntR == 0) {
          colL[0] = colR[0] = 250.0f;
          colL[1] = colR[1] = 250.0f;
          colL[2] = colR[2] = 250.0f;
        }

        const float invDenom = 1.0f / (float)std::max(1, spanR - spanL + 2);
        const int fillEnd = std::min(xEnd, spanR + 1);
        for (int fx = x; fx < fillEnd; ++fx) {
          const float t = (float)(fx - spanL + 1) * invDenom;
          const float oneMinusT = 1.0f - t;
          const int rx = fx - bounds.x;
          for (int c = 0; c < 3; ++c) {
            const float v = colL[c] * oneMinusT + colR[c] * t;
            dst[3 * rx + c] = (uchar)std::clamp(editor_detail::fastRound(v), 0, 255);
          }
        }
        x = fillEnd;
      }
    }
  });
  return out;
}

// Isolates true interior centers of dark character strokes (eroded local contrast >= 92),
// stripping 1px antialiased fringes so Multiply-darkened AA edges never masquerade as lifted ink.
inline cv::Mat buildThinGridLineGuard(const cv::Mat& gray, const cv::Mat& rowBgBgr) {
  if (gray.empty() || rowBgBgr.empty() || gray.size() != rowBgBgr.size()) return cv::Mat();
  const int h = gray.rows, w = gray.cols;
  cv::Mat bgGray;
  cv::cvtColor(rowBgBgr, bgGray, cv::COLOR_BGR2GRAY);
  cv::Mat dip = cv::Mat::zeros(h, w, CV_8U);
  for (int y = 0; y < h; ++y) {
    const uchar* gp = gray.ptr<uchar>(y);
    const uchar* bp = bgGray.ptr<uchar>(y);
    uchar* dp = dip.ptr<uchar>(y);
    for (int x = 0; x < w; ++x) {
      if ((int)bp[x] - (int)gp[x] >= 5) dp[x] = 255;
    }
  }
  cv::Mat thick, thin, hL, vL, out;
  cv::morphologyEx(dip, thick, cv::MORPH_OPEN, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(4, 4)));
  cv::subtract(dip, thick, thin);
  cv::morphologyEx(thin, hL, cv::MORPH_OPEN, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(std::max(44, w / 18), 1)));
  cv::morphologyEx(thin, vL, cv::MORPH_OPEN, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, std::max(44, h / 16))));
  cv::bitwise_or(hL, vL, out);
  return out;
}

inline cv::Mat buildCoreInkMask(const cv::Mat& gray) {
  cv::Mat closed7, diff, mask, eroded;
  cv::morphologyEx(gray, closed7, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(7, 7)));
  cv::subtract(closed7, gray, diff);
  cv::threshold(diff, mask, 92, 255, cv::THRESH_BINARY);
  cv::erode(mask, eroded, cv::getStructuringElement(cv::MORPH_CROSS, cv::Size(3, 3)));
  return (cv::countNonZero(eroded) >= 32) ? eroded : mask;
}

// Closed-form 2-point alpha-over vs Multiply paint solver:
//   Alpha-over lifts black ink (K_in > K_out + 4.5) -> solves exact alpha_pk & C_wm.
//   Multiply darkens black ink (K_in <= K_out) -> outputs C_wm = {0,0,0}, turning
//   (orig - alpha * C_wm) / (1 - alpha) into exact Multiply inversion orig / (1 - alpha).
inline void estimateWatermarkPaint2Pt(std::vector<uchar> darkIn[3],
                                      std::vector<uchar> darkOut[3],
                                      const float peakD255[3], float outCWm[3],
                                      float outInkFloor[3], float* outMaxDInk = nullptr,
                                      float* outAlphaPk = nullptr) {
  for (int c = 0; c < 3; ++c) {
    outCWm[c] = 0.0f;
    outInkFloor[c] = 0.0f;
  }
  if (outMaxDInk) *outMaxDInk = 0.0f;
  if (outAlphaPk) *outAlphaPk = 0.0f;
  if (darkOut[1].size() < 20) return;

  float fOut[3] = {0.0f, 0.0f, 0.0f};
  for (int c = 0; c < 3; ++c) {
    const size_t oMid = darkOut[c].size() / 2;
    std::nth_element(darkOut[c].begin(), darkOut[c].begin() + (std::ptrdiff_t)oMid,
                     darkOut[c].end());
    fOut[c] = (float)darkOut[c][oMid];
    outInkFloor[c] = fOut[c] * 0.85f;
  }
  const float maxPeakD = std::max({peakD255[0], peakD255[1], peakD255[2]});
  if (darkIn[1].size() < 18 || maxPeakD < 5.0f) return;

  float fIn[3] = {0.0f, 0.0f, 0.0f};
  float maxDInk = 0.0f;
  for (int c = 0; c < 3; ++c) {
    const size_t iMid = darkIn[c].size() / 2;
    std::nth_element(darkIn[c].begin(), darkIn[c].begin() + (std::ptrdiff_t)iMid,
                     darkIn[c].end());
    fIn[c] = (float)darkIn[c][iMid];
    maxDInk = std::max(maxDInk, fIn[c] - fOut[c]);
  }
  if (maxDInk < 4.5f) return;

  float alphaPk = 0.0f;
  for (int c = 0; c < 3; ++c) {
    const float dInkC = std::max(0.0f, fIn[c] - fOut[c]);
    alphaPk = std::max(alphaPk, (peakD255[c] + dInkC) / std::max(30.0f, 255.0f - fOut[c]));
  }
  if (alphaPk < 0.04f || alphaPk > 0.82f) return;
  for (int c = 0; c < 3; ++c) {
    outCWm[c] = std::clamp(255.0f - peakD255[c] / alphaPk, 0.0f, 242.0f);
  }
  if (outMaxDInk) *outMaxDInk = maxDInk;
  if (outAlphaPk) *outAlphaPk = alphaPk;
}

// Exact two-channel physical transmittance recovery for translucent/multiply red, blue, and
// purple official seals: estimates the seal ink's dominant-to-absorbing channel ratio gamma so
// underlying cell backgrounds restore to exact untinted paper/zebra tones while overlapping dark
// table text recovers full neutral contrast without gray ghosting.
inline void cleanChromaStampChannelRecovery(cv::Mat& img, const cv::Mat& /*bg*/,
                                            const cv::Mat& mask, int bestChannel) {
  if (img.empty() || mask.empty() || cv::countNonZero(mask) == 0) return;
  const int h = img.rows, w = img.cols;
  const int dom = std::clamp(bestChannel, 0, 2);
  const int o1 = (dom + 1) % 3;
  const int o2 = (dom + 2) % 3;

  cv::Mat dil5;
  cv::dilate(mask, dil5, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(5, 5)));
  cv::Mat workMask = mask.clone();
  for (int y = 0; y < h; ++y) {
    const uchar* dp = dil5.ptr<uchar>(y);
    const uchar* p = img.ptr<uchar>(y);
    uchar* wp = workMask.ptr<uchar>(y);
    for (int x = 0; x < w; ++x) {
      if (wp[x] != 0 || dp[x] == 0) continue;
      const int minO = std::min((int)p[3 * x + o1], (int)p[3 * x + o2]);
      if ((int)p[3 * x + dom] - minO >= 5) wp[x] = 255;
    }
  }

  const cv::Rect bounds = cv::boundingRect(workMask);
  if (bounds.width <= 0 || bounds.height <= 0) return;

  cv::Mat gray;
  cv::cvtColor(img, gray, cv::COLOR_BGR2GRAY);
  const cv::Mat cleanBg = interpolateMaskedRowBg(img, gray, workMask, bounds);

  std::vector<float> gammas;
  gammas.reserve(4096);
  for (int ry = 0; ry < bounds.height; ++ry) {
    const uchar* mp = mask.ptr<uchar>(bounds.y + ry) + bounds.x;
    const uchar* gp = gray.ptr<uchar>(bounds.y + ry) + bounds.x;
    const uchar* p = img.ptr<uchar>(bounds.y + ry) + bounds.x * 3;
    const uchar* bp = cleanBg.ptr<uchar>(ry);
    for (int rx = 0; rx < bounds.width; ++rx) {
      if (mp[rx] == 0 || gp[rx] < 75) continue;
      const float rDom = (float)p[3 * rx + dom] / std::max(1.0f, (float)bp[3 * rx + dom]);
      const float rO1 = (float)p[3 * rx + o1] / std::max(1.0f, (float)bp[3 * rx + o1]);
      const float rO2 = (float)p[3 * rx + o2] / std::max(1.0f, (float)bp[3 * rx + o2]);
      const float rMin = std::min(rO1, rO2);
      if (rDom - rMin >= 0.08f && rMin <= 0.92f && (1.0f - rMin) >= 0.05f) {
        gammas.push_back(std::clamp((1.0f - rDom) / (1.0f - rMin), 0.0f, 0.72f));
      }
    }
  }
  float gamma = 0.20f;
  if (gammas.size() >= 16) {
    const size_t idx30 = (gammas.size() * 30) / 100;
    std::nth_element(gammas.begin(), gammas.begin() + (std::ptrdiff_t)idx30, gammas.end());
    gamma = std::clamp(gammas[idx30], 0.0f, 0.68f);
  }

  cv::Mat softSub;
  cv::GaussianBlur(workMask(bounds), softSub, cv::Size(3, 3), 0);
  cv::max(softSub, mask(bounds), softSub);

  const float invOneMinusG = 1.0f / std::max(0.18f, 1.0f - gamma);
  cv::parallel_for_(cv::Range(0, bounds.height), [&](const cv::Range& range) {
    for (int ry = range.start; ry < range.end; ++ry) {
      uchar* p = img.ptr<uchar>(bounds.y + ry) + bounds.x * 3;
      const uchar* bp = cleanBg.ptr<uchar>(ry);
      const uchar* mp = softSub.ptr<uchar>(ry);
      for (int rx = 0; rx < bounds.width; ++rx) {
        const int m = mp[rx];
        if (m == 0) continue;
        const float rDom = (float)p[3 * rx + dom] / std::max(1.0f, (float)bp[3 * rx + dom]);
        const float rO1 = (float)p[3 * rx + o1] / std::max(1.0f, (float)bp[3 * rx + o1]);
        const float rO2 = (float)p[3 * rx + o2] / std::max(1.0f, (float)bp[3 * rx + o2]);
        const float rMin = std::min(rO1, rO2);
        if (rDom <= rMin + 0.012f) continue;

        float s = (rDom - gamma * rMin) * invOneMinusG;
        if (s >= 0.94f && rMin >= 0.10f) {
          s = std::min(1.0f, s + (s - 0.94f) * 1.1f);
        }
        s = std::clamp(s, 0.0f, 1.0f);
        const float alpha = (float)m * (1.0f / 255.0f);
        const float oneMinusA = 1.0f - alpha;
        for (int c = 0; c < 3; ++c) {
          const float orig = (float)p[3 * rx + c];
          const float target = std::clamp(s * (float)bp[3 * rx + c], 0.0f, 255.0f);
          p[3 * rx + c] =
              (uchar)std::clamp(editor_detail::fastRound(orig * oneMinusA + target * alpha), 0, 255);
        }
      }
    }
  });
}

inline void cleanNeutralWatermarkBlend(cv::Mat& img, const cv::Mat& /*bg*/, const cv::Mat& mask,
                                       const cv::Mat& guard) {
  cv::Mat effective = mask.clone();
  if (!guard.empty()) effective.setTo(0, guard);
  if (cv::countNonZero(effective) == 0) return;

  const cv::Rect bounds = cv::boundingRect(effective);
  if (bounds.width <= 0 || bounds.height <= 0) return;
  cv::Mat gray;
  cv::cvtColor(img, gray, cv::COLOR_BGR2GRAY);
  const cv::Mat cleanBg = interpolateMaskedRowBg(img, gray, effective, bounds);

  cv::Mat softSub;
  cv::GaussianBlur(effective(bounds), softSub, cv::Size(3, 3), 0);
  cv::max(softSub, effective(bounds), softSub);
  cv::parallel_for_(cv::Range(0, bounds.height), [&](const cv::Range& range) {
    for (int ry = range.start; ry < range.end; ++ry) {
      uchar* p = img.ptr<uchar>(bounds.y + ry) + bounds.x * 3;
      const uchar* bgp = cleanBg.ptr<uchar>(ry);
      const uchar* mp = softSub.ptr<uchar>(ry);
      for (int rx = 0; rx < bounds.width; ++rx) {
        const int m = mp[rx];
        if (m == 0) continue;
        const float alpha = (float)m * (1.0f / 255.0f);
        const float oneMinusA = 1.0f - alpha;
        for (int c = 0; c < 3; ++c) {
          const float orig = (float)p[3 * rx + c];
          const float target = (float)bgp[3 * rx + c];
          p[3 * rx + c] =
              (uchar)std::clamp(editor_detail::fastRound(orig * oneMinusA + target * alpha), 0, 255);
        }
      }
    }
  });
}

// Structural multi-row official seal detector (red & blue/purple chops/stamps, including faded
// scanned pink/red seals). Rejects ClearType subpixel LCD text fringes, single-line red negative
// numbers, dark navy table headers, status pills, VAT invoice borders, and scan noise.
inline void detectChromaStamps(const cv::Mat& bgr, const cv::Mat& redBorderGuard,
                               cv::Mat* outRedMask, cv::Mat* outBlueMask,
                               ColorSample* outBlueSample, const cv::Mat& grayIn = cv::Mat()) {
  if (outRedMask) outRedMask->release();
  if (outBlueMask) outBlueMask->release();
  const int h = bgr.rows, w = bgr.cols;
  if (h < 80 || w < 80) return;

  cv::Mat gray = (!grayIn.empty() && grayIn.size() == bgr.size()) ? grayIn : cv::Mat();
  if (gray.empty()) cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
  if (isDarkBackgroundTable(gray)) return;

  const double scaleLin = std::min(1.0, (double)std::min(h, w) / 720.0);
  const double scaleArea = scaleLin * scaleLin;
  const int minRawPx = std::max(85, editor_detail::fastRound(260.0 * scaleArea));

  // Fast parallel pre-scan: on stamp-free images, skip neutralGlyph + dilate + full-image
  // connectedComponentsWithStats (estimateBodyGlyphHeight) completely.
  const bool useRbPre = (!redBorderGuard.empty() && redBorderGuard.size() == bgr.size());
  std::vector<int> rowRedPre((size_t)h, 0), rowBluePre((size_t)h, 0);
  cv::parallel_for_(cv::Range(0, h), [&](const cv::Range& range) {
    for (int y = range.start; y < range.end; ++y) {
      const uchar* p = bgr.ptr<uchar>(y);
      const uchar* rb = useRbPre ? redBorderGuard.ptr<uchar>(y) : nullptr;
      int rc = 0, bc = 0;
      for (int x = 0; x < w; ++x) {
        const int b = p[3 * x], g = p[3 * x + 1], r = p[3 * x + 2];
        if (r >= 148 && (!rb || rb[x] == 0)) {
          const int minO = std::min(b, g), maxO = std::max(b, g);
          if ((r - minO) >= 25 && (r - maxO) >= 14 && minO <= 210 && maxO <= 232) ++rc;
        }
        if (b >= 148) {
          const int minO = std::min(g, r), maxO = std::max(g, r);
          if ((b - minO) >= 48 && (b - maxO) >= 18 && minO <= 188 && maxO <= 228) ++bc;
        }
      }
      rowRedPre[(size_t)y] = rc;
      rowBluePre[(size_t)y] = bc;
    }
  });
  int redPreTot = 0, bluePreTot = 0;
  for (int y = 0; y < h; ++y) {
    redPreTot += rowRedPre[(size_t)y];
    bluePreTot += rowBluePre[(size_t)y];
  }
  if (redPreTot < minRawPx && bluePreTot < minRawPx) return;

  // Build horizontal ClearType subpixel fringe guard around neutral dark character strokes
  // AND paired opposite-chroma (R-B) subpixel fringes: thin ClearType glyphs (especially after
  // downscaling) often lack a neutral dark core, yet always exhibit paired red and blue fringes
  // within +/-3 px horizontally on opposite sides of each stroke, unlike real monochrome seals.
  cv::Mat neutralGlyph = cv::Mat::zeros(h, w, CV_8U);
  cv::Mat ctRed = cv::Mat::zeros(h, w, CV_8U);
  cv::Mat ctBlue = cv::Mat::zeros(h, w, CV_8U);
  cv::parallel_for_(cv::Range(0, h), [&](const cv::Range& range) {
    for (int y = range.start; y < range.end; ++y) {
      const uchar* p = bgr.ptr<uchar>(y);
      const uchar* gp = gray.ptr<uchar>(y);
      uchar* np = neutralGlyph.ptr<uchar>(y);
      uchar* rp = ctRed.ptr<uchar>(y);
      uchar* bp = ctBlue.ptr<uchar>(y);
      for (int x = 0; x < w; ++x) {
        const int b = p[3 * x], g = p[3 * x + 1], r = p[3 * x + 2];
        if (gp[x] < 136 && std::max({b, g, r}) - std::min({b, g, r}) < 44) np[x] = 255;
        if (r - b >= 10) rp[x] = 255;
        else if (b - r >= 10) bp[x] = 255;
      }
    }
  });
  cv::Mat glyphFringeGuard, ctRedDil, ctBlueDil, ctPaired;
  cv::dilate(neutralGlyph, glyphFringeGuard,
             cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 3)));
  const cv::Mat kCtH = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(7, 1));
  cv::dilate(ctRed, ctRedDil, kCtH);
  cv::dilate(ctBlue, ctBlueDil, kCtH);
  cv::bitwise_and(ctRedDil, ctBlueDil, ctPaired);
  cv::bitwise_or(glyphFringeGuard, ctPaired, glyphFringeGuard);

  const double medGlyph = estimateBodyGlyphHeight(bgr, gray);
  const int minExtW =
      std::max(editor_detail::fastRound(56.0 * scaleLin), editor_detail::fastRound(2.5 * medGlyph));
  const int minExtH =
      std::max(editor_detail::fastRound(52.0 * scaleLin), editor_detail::fastRound(2.5 * medGlyph));
  const int minFadedExt =
      std::max(editor_detail::fastRound(72.0 * scaleLin), editor_detail::fastRound(3.2 * medGlyph));
  const int closeK = std::clamp(editor_detail::fastRound(medGlyph * 1.55) | 1, 17, 29);

  auto detectForDom = [&](int domCh, cv::Mat* outAccMask, ColorSample* outSample) {
    if ((domCh == 2 && redPreTot < minRawPx) || (domCh == 0 && bluePreTot < minRawPx)) return;
    const int o1 = (domCh + 1) % 3;
    const int o2 = (domCh + 2) % 3;
    cv::Mat rawAll = cv::Mat::zeros(h, w, CV_8U);
    cv::Mat raw = cv::Mat::zeros(h, w, CV_8U);
    int rawTot = 0;
    const bool useRb =
        (domCh == 2 && !redBorderGuard.empty() && redBorderGuard.size() == bgr.size());
    const int minDomDiff = (domCh == 2) ? 25 : 48;
    const int minMaxODiff = (domCh == 2) ? 14 : 18;
    const int maxMinO = (domCh == 2) ? 210 : 188;
    const int maxMaxO = (domCh == 2) ? 232 : 228;
    std::vector<int> rowRawTot((size_t)h, 0);
    cv::parallel_for_(cv::Range(0, h), [&](const cv::Range& range) {
      for (int y = range.start; y < range.end; ++y) {
        const uchar* p = bgr.ptr<uchar>(y);
        const uchar* rb = useRb ? redBorderGuard.ptr<uchar>(y) : nullptr;
        const uchar* gf = glyphFringeGuard.ptr<uchar>(y);
        uchar* dstAll = rawAll.ptr<uchar>(y);
        uchar* dst = raw.ptr<uchar>(y);
        int rc = 0;
        for (int x = 0; x < w; ++x) {
          if (rb && rb[x] != 0) continue;
          const int dv = p[3 * x + domCh];
          const int v1 = p[3 * x + o1];
          const int v2 = p[3 * x + o2];
          const int minO = std::min(v1, v2);
          const int maxO = std::max(v1, v2);
          if (dv >= 148 && (dv - minO) >= minDomDiff && (dv - maxO) >= minMaxODiff &&
              minO <= maxMinO && maxO <= maxMaxO) {
            dstAll[x] = 255;
            if (gf[x] == 0) {
              dst[x] = 255;
              ++rc;
            }
          }
        }
        rowRawTot[(size_t)y] = rc;
      }
    });
    for (int rc : rowRawTot) rawTot += rc;
    if (rawTot < minRawPx) return;

    const int hk = std::max(24, w / 10);
    const int vk = std::max(24, h / 8);
    cv::Mat hLine, vLine, borders;
    cv::morphologyEx(rawAll, hLine, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hk, 1)));
    cv::morphologyEx(rawAll, vLine, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, vk)));
    cv::bitwise_or(hLine, vLine, borders);
    if (cv::countNonZero(borders) > 0) {
      cv::dilate(borders, borders, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
      raw.setTo(0, borders);
      rawAll.setTo(0, borders);
      if (cv::countNonZero(raw) < minRawPx) return;
    }

    // Include softer stamp strokes & dark-text-under-stamp intersections inside accepted seals.
    cv::Mat softCand = cv::Mat::zeros(h, w, CV_8U);
    for (int y = 0; y < h; ++y) {
      const uchar* p = bgr.ptr<uchar>(y);
      const uchar* rb = useRb ? redBorderGuard.ptr<uchar>(y) : nullptr;
      uchar* dst = softCand.ptr<uchar>(y);
      for (int x = 0; x < w; ++x) {
        if (rb && rb[x] != 0) continue;
        const int dv = p[3 * x + domCh];
        const int minO = std::min((int)p[3 * x + o1], (int)p[3 * x + o2]);
        const int maxO = std::max((int)p[3 * x + o1], (int)p[3 * x + o2]);
        if ((dv >= 118 && (dv - minO) >= 14 && (dv - maxO) >= 5 && maxO <= 244) ||
            (dv >= 24 && dv < 118 && (dv - minO) >= 9 && dv * 10 >= minO * 13)) {
          dst[x] = 255;
        }
      }
    }
    if (!borders.empty() && cv::countNonZero(borders) > 0) softCand.setTo(0, borders);

    cv::Mat closed;
    cv::morphologyEx(raw, closed, cv::MORPH_CLOSE,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(closeK, closeK)));
    cv::Mat labels, stats, centroids;
    const int n = cv::connectedComponentsWithStats(closed, labels, stats, centroids, 8, CV_32S);
    cv::Mat acc = cv::Mat::zeros(h, w, CV_8U);
    int accepted = 0;
    int64_t sumB = 0, sumG = 0, sumR = 0, sumCnt = 0;

    std::vector<int> domDiffs;
    std::vector<int> minOthers;
    std::vector<uchar> boxPaperO;
    std::vector<cv::Point> hullInput, hullPts;
    for (int i = 1; i < n; ++i) {
      const int bx = stats.at<int>(i, cv::CC_STAT_LEFT);
      const int by = stats.at<int>(i, cv::CC_STAT_TOP);
      const int bw = stats.at<int>(i, cv::CC_STAT_WIDTH);
      const int bh = stats.at<int>(i, cv::CC_STAT_HEIGHT);
      if (bw < minExtW || bh < minExtH) continue;
      if (bw > (w * 3) / 4 || bh > (h * 3) / 4) continue;
      const double aspect = (double)bw / (double)std::max(1, bh);
      if (aspect < 0.38 || aspect > 3.3) continue;

      const cv::Rect box(bx, by, bw, bh);
      cv::Mat compRegion = (labels(box) == i);
      cv::Mat compRaw = (raw(box) > 0) & compRegion;
      const int pxCnt = cv::countNonZero(compRaw);
      if (pxCnt < minRawPx) continue;

      // Reject ClearType subpixel fringe clusters: real seals stand mostly in open cell space.
      const int boxRaw = std::max(pxCnt, cv::countNonZero(raw(box)));
      const int allChromaInBox = std::max(boxRaw, cv::countNonZero(rawAll(box)));
      if ((double)boxRaw / (double)allChromaInBox < 0.45) continue;

      const double fill = (double)pxCnt / (double)(bw * bh);
      if (fill < 0.030 || fill > 0.56) continue;

      domDiffs.clear();
      minOthers.clear();
      boxPaperO.clear();
      hullInput.clear();
      domDiffs.reserve((size_t)pxCnt);
      minOthers.reserve((size_t)pxCnt);
      boxPaperO.reserve(1024);
      hullInput.reserve((size_t)pxCnt);
      for (int ry = 0; ry < bh; ++ry) {
        const uchar* cp = compRaw.ptr<uchar>(ry);
        const uchar* gp = gray.ptr<uchar>(by + ry) + bx;
        const uchar* p = bgr.ptr<uchar>(by + ry) + bx * 3;
        for (int rx = 0; rx < bw; ++rx) {
          const int mnO = std::min((int)p[3 * rx + o1], (int)p[3 * rx + o2]);
          if (cp[rx] == 0) {
            if (((rx + ry) & 3) == 0 && gp[rx] >= 165) boxPaperO.push_back((uchar)mnO);
            continue;
          }
          const int dv = p[3 * rx + domCh];
          domDiffs.push_back(dv - mnO);
          minOthers.push_back(mnO);
          if (((rx + ry) & 1) == 0) hullInput.emplace_back(rx, ry);
        }
      }
      if (domDiffs.size() < (size_t)minRawPx) continue;
      const size_t i75 = (domDiffs.size() * 75) / 100;
      const size_t i25 = domDiffs.size() / 4;
      std::nth_element(domDiffs.begin(), domDiffs.begin() + (std::ptrdiff_t)i75, domDiffs.end());
      std::nth_element(minOthers.begin(), minOthers.begin() + (std::ptrdiff_t)i25, minOthers.end());

      const bool strongChop = (domDiffs[i75] >= 56 && minOthers[i25] <= 178);
      bool fadedRedChop = false;
      if (!strongChop && domCh == 2 && bw >= minFadedExt && bh >= minFadedExt &&
          aspect >= 0.58 && aspect <= 1.78 && fill <= 0.45 && domDiffs[i75] >= 28 &&
          boxPaperO.size() >= 24) {
        const size_t p75Paper = (boxPaperO.size() * 75) / 100;
        std::nth_element(boxPaperO.begin(), boxPaperO.begin() + (std::ptrdiff_t)p75Paper,
                         boxPaperO.end());
        const int paperO = (int)boxPaperO[p75Paper];
        if (paperO - minOthers[i25] >= 16) fadedRedChop = true;
      }
      if (!strongChop && !fadedRedChop) continue;

      // Fill the convex hull of the outer seal frame so all interior seal text/dates/serials
      // (even lines spaced >20px inside an oval/circular ring) are captured in full.
      cv::Mat sealScope = compRegion.clone();
      if (hullInput.size() >= 12) {
        hullPts.clear();
        cv::convexHull(hullInput, hullPts);
        if (hullPts.size() >= 3) {
          cv::fillConvexPoly(sealScope, hullPts, cv::Scalar(255));
        }
      }
      cv::dilate(sealScope, sealScope,
                 cv::getStructuringElement(cv::MORPH_RECT, cv::Size(7, 7)));
      cv::Mat compFull = (softCand(box) > 0) & sealScope;
      acc(box).setTo(255, compFull);
      ++accepted;
      if (outSample) {
        for (int ry = 0; ry < bh; ++ry) {
          const uchar* cp = compRaw.ptr<uchar>(ry);
          const uchar* p = bgr.ptr<uchar>(by + ry) + bx * 3;
          for (int rx = 0; rx < bw; ++rx) {
            if (cp[rx] == 0) continue;
            sumB += p[3 * rx];
            sumG += p[3 * rx + 1];
            sumR += p[3 * rx + 2];
            ++sumCnt;
          }
        }
      }
    }
    if (accepted > 0 && outAccMask) {
      *outAccMask = acc;
      if (outSample && sumCnt > 0) {
        *outSample = makeColorSampleFromBgr((uint8_t)std::clamp<int64_t>(sumB / sumCnt, 0, 255),
                                            (uint8_t)std::clamp<int64_t>(sumG / sumCnt, 0, 255),
                                            (uint8_t)std::clamp<int64_t>(sumR / sumCnt, 0, 255),
                                            -1.0f, -1.0f);
      }
    }
  };

  detectForDom(2, outRedMask, nullptr);
  detectForDom(0, outBlueMask, outBlueSample);
}

inline bool detectAndCleanChromaStamps(cv::Mat& img, bool probeOnly = false) {
  cv::Mat redMask, blueMask;
  const cv::Mat rbGuard = buildRedBorderGuard(img);
  detectChromaStamps(img, rbGuard, &redMask, &blueMask, nullptr);
  const bool hasRed = !redMask.empty();
  const bool hasBlue = !blueMask.empty();
  if (!hasRed && !hasBlue) return false;
  if (probeOnly) return true;
  if (hasRed) {
    cv::dilate(redMask, redMask, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(3, 3)));
    cleanChromaStampChannelRecovery(img, cv::Mat(), redMask, 2);
  }
  if (hasBlue) {
    cv::dilate(blueMask, blueMask, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(3, 3)));
    cleanChromaStampChannelRecovery(img, cv::Mat(), blueMask, 0);
  }
  return true;
}

// Measures median 3x1 local gray range on bright non-guard cells: strictly 0 on clean digital
// renders and >= 1 on noisy scanned/photographed paper.
inline int probePaperGrainRange(const cv::Mat& gray, const cv::Mat& guardDil) {
  const int h = gray.rows, w = gray.cols;
  std::vector<int> rngs;
  rngs.reserve(4096);
  const int sy = std::max(2, h / 128);
  const int sx = std::max(2, w / 128);
  for (int y = 0; y < h; y += sy) {
    const uchar* gp = gray.ptr<uchar>(y);
    const uchar* gdp = guardDil.empty() ? nullptr : guardDil.ptr<uchar>(y);
    for (int x = 1; x + 1 < w; x += sx) {
      if ((gdp && gdp[x] != 0) || gp[x] < 158) continue;
      const int hi = std::max({(int)gp[x - 1], (int)gp[x], (int)gp[x + 1]});
      const int lo = std::min({(int)gp[x - 1], (int)gp[x], (int)gp[x + 1]});
      rngs.push_back(hi - lo);
    }
  }
  if (rngs.size() < 32) return 0;
  const size_t mid = rngs.size() / 2;
  std::nth_element(rngs.begin(), rngs.begin() + (std::ptrdiff_t)mid, rngs.end());
  return rngs[mid];
}

// Builds a row-preserving 1D horizontal cell background by bridging dark ink (gray < 140) along
// each row first, then applying 1D horizontal MORPH_CLOSE so wide dense text words never pull the
// background down AND zebra/margin step edges suffer zero vertical or horizontal bleed.
inline cv::Mat buildInkBridgedRowBg(const cv::Mat& srcBgr, const cv::Mat& gray, int closeWidth) {
  const int h = srcBgr.rows, w = srcBgr.cols;
  cv::Mat inkFree = srcBgr.clone();
  cv::parallel_for_(cv::Range(0, h), [&](const cv::Range& range) {
    for (int y = range.start; y < range.end; ++y) {
      uchar* row = inkFree.ptr<uchar>(y);
      const uchar* gp = gray.ptr<uchar>(y);
      int lastValid = -1;
      for (int x = 0; x < w; ++x) {
        if (gp[x] >= 140) {
          if (lastValid < 0) {
            for (int k = 0; k < x; ++k) {
              row[3 * k] = row[3 * x];
              row[3 * k + 1] = row[3 * x + 1];
              row[3 * k + 2] = row[3 * x + 2];
            }
          }
          lastValid = x;
        } else if (lastValid >= 0) {
          row[3 * x] = row[3 * lastValid];
          row[3 * x + 1] = row[3 * lastValid + 1];
          row[3 * x + 2] = row[3 * lastValid + 2];
        }
      }
      // Average with right-to-left propagation across dark ink spans.
      int nextValid = -1;
      for (int x = w - 1; x >= 0; --x) {
        if (gp[x] >= 140) {
          nextValid = x;
        } else if (nextValid >= 0) {
          row[3 * x] = (uchar)(((int)row[3 * x] + (int)row[3 * nextValid]) >> 1);
          row[3 * x + 1] = (uchar)(((int)row[3 * x + 1] + (int)row[3 * nextValid + 1]) >> 1);
          row[3 * x + 2] = (uchar)(((int)row[3 * x + 2] + (int)row[3 * nextValid + 2]) >> 1);
        }
      }
    }
  });
  cv::Mat closed;
  cv::morphologyEx(inkFree, closed, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(closeWidth, 1)));
  return closed;
}

// Fast 1D horizontal sliding-window 75th-percentile row background of non-dark pixels
// (halfWin ~ 240 px -> bridges up to ~360 px wide huge center watermarks/logos like 148pt "DRAFT"
// or 380px shield logos with zero vertical zebra bleed and zero outer-margin bleed).
inline cv::Mat estimateWideRowPercentileBg(const cv::Mat& srcBgr, const cv::Mat& gray) {
  const int h = srcBgr.rows, w = srcBgr.cols;
  const int stepX = 8;
  const int sw = std::max(8, (w + stepX - 1) / stepX);
  const int halfW = std::clamp(w / 6 / stepX, 12, 36);

  int sxMin = 0, sxMax = sw - 1;
  {
    std::vector<int> colAct((size_t)sw, 0);
    const int yStep = std::max(1, h / 180);
    int ySamples = 0;
    for (int y = 0; y < h; y += yStep) {
      const uchar* gp = gray.ptr<uchar>(y);
      ++ySamples;
      for (int sx = 0; sx < sw; ++sx) {
        const int x = std::min(w - 1, sx * stepX);
        if (gp[x] < 236) ++colAct[(size_t)sx];
      }
    }
    const int minAct = std::max(2, ySamples / 36);
    int first = -1, last = -1;
    for (int sx = 0; sx < sw; ++sx) {
      if (colAct[(size_t)sx] >= minAct) {
        if (first < 0) first = sx;
        last = sx;
      }
    }
    if (first >= 0 && (last - first) >= sw / 2) {
      sxMin = std::min(first + 1, last);
      sxMax = std::max(first, last - 1);
    }
  }

  cv::Mat smallBg(h, sw, CV_8UC3);
  cv::parallel_for_(cv::Range(0, h), [&](const cv::Range& range) {
    uchar bufB[100], bufG[100], bufR[100];
    for (int y = range.start; y < range.end; ++y) {
      const uchar* sp = srcBgr.ptr<uchar>(y);
      const uchar* gp = gray.ptr<uchar>(y);
      uchar* dp = smallBg.ptr<uchar>(y);
      for (int sx = 0; sx < sw; ++sx) {
        const bool inTable = (sx >= sxMin && sx <= sxMax);
        const int x0 = std::max(inTable ? sxMin : 0, sx - halfW);
        const int x1 = std::min(inTable ? sxMax : (sw - 1), sx + halfW);
        int cnt = 0;
        for (int k = x0; k <= x1 && cnt < 100; ++k) {
          const int x = std::min(w - 1, k * stepX);
          if (gp[x] < 142) continue;
          bufB[cnt] = sp[3 * x];
          bufG[cnt] = sp[3 * x + 1];
          bufR[cnt] = sp[3 * x + 2];
          ++cnt;
        }
        if (cnt == 0) {
          const int x = std::min(w - 1, sx * stepX);
          dp[3 * sx] = sp[3 * x];
          dp[3 * sx + 1] = sp[3 * x + 1];
          dp[3 * sx + 2] = sp[3 * x + 2];
        } else {
          const int q75 = (cnt * 76) / 100;
          std::nth_element(bufB, bufB + q75, bufB + cnt);
          std::nth_element(bufG, bufG + q75, bufG + cnt);
          std::nth_element(bufR, bufR + q75, bufR + cnt);
          dp[3 * sx] = bufB[q75];
          dp[3 * sx + 1] = bufG[q75];
          dp[3 * sx + 2] = bufR[q75];
        }
      }
    }
  });
  cv::Mat fullBg;
  cv::resize(smallBg, fullBg, cv::Size(w, h), 0, 0, cv::INTER_LINEAR);
  return fullBg;
}

// Detects and removes non-periodic large translucent watermarks/logos (e.g. centered "DRAFT",
// hollow outline text, corporate shield logos, "第1页") and continuous wavy guilloche security
// curves while strictly preserving zebra stripes, subtitles, status pills, faint scanned body
// text, official red/blue seals, skewed table rules, and scanned paper grain.
inline bool detectAndRemoveNonPeriodicWatermark(cv::Mat& img, const cv::Mat& grayIn,
                                                const cv::Mat& guardIn,
                                                const cv::Mat& scopeMask = cv::Mat(),
                                                bool probeOnly = false,
                                                bool wavesOnly = false,
                                                bool userExplicit = false,
                                                float strengthScale = 1.0f) {
  const int h = img.rows, w = img.cols;
  if (w < 140 || h < 140) return false;

  cv::Mat gray = grayIn;
  if (gray.empty() || gray.size() != img.size()) cv::cvtColor(img, gray, cv::COLOR_BGR2GRAY);

  if (isDarkBackgroundTable(gray)) {
    cv::Mat invImg = cv::Scalar(255, 255, 255) - img;
    cv::Mat invGray = 255 - gray;
    const cv::Mat invGuard = buildTextAndGridGuard(invImg, invGray);
    if (!detectAndRemoveNonPeriodicWatermark(invImg, invGray, invGuard, scopeMask, probeOnly,
                                             wavesOnly, userExplicit, strengthScale)) {
      return false;
    }
    if (!probeOnly) img = cv::Scalar(255, 255, 255) - invImg;
    return true;
  }

  cv::Mat guard = guardIn;
  if (guard.empty() || guard.size() != img.size()) guard = buildTextAndGridGuard(img, gray);

  cv::Mat close5Gray;
  cv::morphologyEx(gray, close5Gray, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 5)));

  // Keep candidate exclusion tight (3x3 around core dark text gp < 118) so hollow outline strokes
  // (e.g. 3-4px "SAMPLE") are never severed, while tracking a wider 5x5 dark/faded-glyph halo
  // mask `darkText5` to verify that candidate components genuinely occupy open cell background
  // rather than being merged scanner blur halos around faint gray body text (e.g. scanned call logs).
  cv::Mat textAndStampExcl = guard.clone();
  cv::Mat darkBodyStroke = guard.clone();
  cv::Mat stampCore = cv::Mat::zeros(h, w, CV_8U);
  cv::Mat stampSoft = cv::Mat::zeros(h, w, CV_8U);
  cv::parallel_for_(cv::Range(0, h), [&](const cv::Range& range) {
    for (int y = range.start; y < range.end; ++y) {
      const uchar* gp = gray.ptr<uchar>(y);
      const uchar* c5p = close5Gray.ptr<uchar>(y);
      const uchar* p = img.ptr<uchar>(y);
      uchar* tep = textAndStampExcl.ptr<uchar>(y);
      uchar* dbp = darkBodyStroke.ptr<uchar>(y);
      uchar* scp = stampCore.ptr<uchar>(y);
      uchar* ssp = stampSoft.ptr<uchar>(y);
      for (int x = 0; x < w; ++x) {
        const int b = p[3 * x], g = p[3 * x + 1], r = p[3 * x + 2];
        const int mx = std::max({b, g, r}), mn = std::min({b, g, r});
        const int spread = mx - mn;
        if (gp[x] < 118 && spread < 46) tep[x] = 255;
        if ((gp[x] < 126 && spread < 46) ||
            (gp[x] < 158 && spread < 36 && ((int)c5p[x] - (int)gp[x]) >= 52)) {
          dbp[x] = 255;
        }
        if (mx >= 135 && spread >= 44 && mn <= 195) scp[x] = 255;
        if (mx >= 135 && spread >= 12) ssp[x] = 255;
      }
    }
  });
  cv::Mat textExclDil, darkText5;
  cv::dilate(textAndStampExcl, textExclDil,
             cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
  cv::dilate(darkBodyStroke, darkText5,
             cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(7, 7)));
  if (cv::countNonZero(stampCore) >= 100) {
    cv::Mat stampReach;
    cv::dilate(stampCore, stampReach,
               cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(35, 35)));
    cv::Mat sealHalo = stampCore | (stampSoft & stampReach);
    cv::dilate(sealHalo, sealHalo,
               cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(9, 9)));
    cv::bitwise_or(textExclDil, sealHalo, textExclDil);
    cv::bitwise_or(darkText5, sealHalo, darkText5);
  }

  const int rawNoise = probePaperGrainRange(gray, textExclDil);
  cv::Mat smooth;
  if (rawNoise >= 1) {
    cv::GaussianBlur(img, smooth, cv::Size(3, 3), 0.85);
  } else {
    smooth = img;
  }

  const cv::Mat rawRowBg = estimateWideRowPercentileBg(smooth, gray);

  const int nStepY = std::max(2, h / 120);
  const int nStepX = std::max(2, w / 120);
  int noiseBias = 0;
  if (rawNoise >= 1) {
    std::vector<int> bgDiffs;
    bgDiffs.reserve(4096);
    for (int y = 0; y < h; y += nStepY) {
      const uchar* sp = smooth.ptr<uchar>(y);
      const uchar* bp = rawRowBg.ptr<uchar>(y);
      const uchar* gp = gray.ptr<uchar>(y);
      const uchar* gdp = darkText5.ptr<uchar>(y);
      for (int x = 0; x < w; x += nStepX) {
        if (gdp[x] != 0 || gp[x] < 150) continue;
        const int d = std::max({std::max(0, (int)bp[3 * x] - (int)sp[3 * x]),
                                std::max(0, (int)bp[3 * x + 1] - (int)sp[3 * x + 1]),
                                std::max(0, (int)bp[3 * x + 2] - (int)sp[3 * x + 2])});
        bgDiffs.push_back(d);
      }
    }
    if (bgDiffs.size() >= 32) {
      const size_t i50 = bgDiffs.size() / 2;
      std::nth_element(bgDiffs.begin(), bgDiffs.begin() + (std::ptrdiff_t)i50, bgDiffs.end());
      noiseBias = bgDiffs[i50];
    }
  }

  cv::Mat rowBg;
  if (noiseBias > 0) {
    cv::subtract(rawRowBg, cv::Scalar(noiseBias, noiseBias, noiseBias), rowBg);
  } else {
    rowBg = rawRowBg;
  }

  const int baseMinDiff = (rawNoise == 0) ? 5 : std::max(10, noiseBias * 3 + 6);
  const int minDiff = userExplicit ? std::max(3, baseMinDiff - 2) : baseMinDiff;
  const bool hasScope = !scopeMask.empty() && scopeMask.size() == img.size();

  cv::Mat wmCand = cv::Mat::zeros(h, w, CV_8U);
  cv::parallel_for_(cv::Range(0, h), [&](const cv::Range& range) {
    for (int y = range.start; y < range.end; ++y) {
      const uchar* sp = smooth.ptr<uchar>(y);
      const uchar* bp = rowBg.ptr<uchar>(y);
      const uchar* gdp = textExclDil.ptr<uchar>(y);
      const uchar* scp = hasScope ? scopeMask.ptr<uchar>(y) : nullptr;
      uchar* wp = wmCand.ptr<uchar>(y);
      for (int x = 0; x < w; ++x) {
        if (gdp[x] != 0 || (scp && scp[x] == 0)) continue;
        const int b = sp[3 * x], g = sp[3 * x + 1], r = sp[3 * x + 2];
        const int bb = bp[3 * x], bg = bp[3 * x + 1], br = bp[3 * x + 2];
        const int pxLum = (b + g * 2 + r) >> 2;
        const int bgLum = (bb + bg * 2 + br) >> 2;
        if (pxLum < 124 || bgLum < 178) continue;
        const int minCh = std::min({b, g, r});
        const int spread = std::max({b, g, r}) - minCh;
        if (!userExplicit && (spread >= 56 || (spread >= 44 && minCh <= 188))) continue;
        if (userExplicit && spread >= 78) continue;
        if (std::max({b - bb, g - bg, r - br}) >= 7) continue;
        const int dmax = std::max({bb - b, bg - g, br - r});
        if (dmax >= minDiff && dmax <= 140) wp[x] = 255;
      }
    }
  });

  // Strip ONLY long straight H/V rule fragments (>= 80 px) on thin strokes so gentle guilloche
  // sine-wave crests/troughs (30..55 px flat spans) and hollow outline letters stay intact.
  const int ruleOpenH = std::max(80, w / 12);
  const int ruleOpenV = std::max(80, h / 10);
  cv::Mat thickCand, thinCand, hSeg, vSeg;
  cv::morphologyEx(wmCand, thickCand, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
  cv::subtract(wmCand, thickCand, thinCand);
  cv::morphologyEx(thinCand, hSeg, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(ruleOpenH, 1)));
  cv::morphologyEx(thinCand, vSeg, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, ruleOpenV)));
  wmCand.setTo(0, hSeg);
  wmCand.setTo(0, vSeg);
  if (rawNoise >= 1) {
    cv::morphologyEx(wmCand, wmCand, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(2, 2)));
  }
  if (cv::countNonZero(wmCand) < 140) return false;

  const double scaleLin = std::min(1.0, (double)std::min(h, w) / 720.0);
  cv::Mat accCore = cv::Mat::zeros(h, w, CV_8U);
  int accepted = 0;
  bool hasLargeArchetype = false;
  std::vector<cv::Point> pts;

  {
    cv::Mat waveClosed;
    cv::morphologyEx(wmCand, waveClosed, cv::MORPH_CLOSE,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(9, 9)));
    cv::Mat wLabels, wStats, wCentroids;
    const int wn =
        cv::connectedComponentsWithStats(waveClosed, wLabels, wStats, wCentroids, 8, CV_32S);
    const int minWaveW = wavesOnly ? std::max((int)std::lround(140.0 * scaleLin), w / 6) : std::max((int)std::lround(240.0 * scaleLin), w / 3);
    for (int i = 1; i < wn; ++i) {
      const int bx = wStats.at<int>(i, cv::CC_STAT_LEFT);
      const int by = wStats.at<int>(i, cv::CC_STAT_TOP);
      const int bw = wStats.at<int>(i, cv::CC_STAT_WIDTH);
      const int bh = wStats.at<int>(i, cv::CC_STAT_HEIGHT);
      if (bw < minWaveW || bh < (int)std::lround(16.0 * scaleLin)) continue;
      const cv::Rect box(bx, by, bw, bh);
      cv::Mat compRaw = (wmCand(box) > 0) & (wLabels(box) == i);
      const int wmPx = cv::countNonZero(compRaw);
      if (wmPx < (int)std::lround(180.0 * scaleLin)) continue;
      const int freePx = cv::countNonZero(compRaw & (darkText5(box) == 0));
      if ((double)freePx / (double)wmPx < 0.42) continue;
      const double fill = (double)wmPx / (double)(bw * bh);
      if (fill > 0.30) continue;

      pts.clear();
      const int ptStep = (wmPx > 4000) ? 2 : 1;
      for (int ry = 0; ry < bh; ry += ptStep) {
        const uchar* cp = compRaw.ptr<uchar>(ry);
        for (int rx = 0; rx < bw; rx += ptStep) {
          if (cp[rx] != 0) pts.emplace_back(rx, ry);
        }
      }
      if (pts.size() < 24) continue;
      const cv::RotatedRect rr = cv::minAreaRect(pts);
      const double longS = std::max((double)rr.size.width, (double)rr.size.height);
      const double shortS = std::min((double)rr.size.width, (double)rr.size.height);
      const double rrFill = (double)wmPx / std::max(1.0, longS * shortS);
      if (longS >= (double)minWaveW && shortS >= 16.0 * scaleLin && rrFill <= 0.26) {
        accCore(box).setTo(255, compRaw);
        ++accepted;
      }
    }
  }

  if (!wavesOnly) {
    const double medGlyph = estimateBodyGlyphHeight(img, gray);
    const int closeK = std::clamp(editor_detail::fastRound(medGlyph * 1.25) | 1, 13, 23);
    cv::Mat closed;
    cv::morphologyEx(wmCand, closed, cv::MORPH_CLOSE,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(closeK, closeK)));
    cv::Mat labels, stats, centroids;
    const int n = cv::connectedComponentsWithStats(closed, labels, stats, centroids, 8, CV_32S);
    const double sizeRelax = userExplicit ? 0.80 : 1.0;
    const int minLargeH = std::max((int)std::lround(64.0 * scaleLin * sizeRelax),
                                   (int)std::lround(3.2 * medGlyph * sizeRelax));
    const int minLargeW = std::max((int)std::lround(52.0 * scaleLin * sizeRelax),
                                   (int)std::lround(2.5 * medGlyph * sizeRelax));
    const int minMajorSpan = (int)std::lround(102.0 * scaleLin * sizeRelax);
    const double minFreeRatio = userExplicit ? 0.36 : 0.45;

    for (int i = 1; i < n; ++i) {
      const int bx = stats.at<int>(i, cv::CC_STAT_LEFT);
      const int by = stats.at<int>(i, cv::CC_STAT_TOP);
      const int bw = stats.at<int>(i, cv::CC_STAT_WIDTH);
      const int bh = stats.at<int>(i, cv::CC_STAT_HEIGHT);
      if (bh < minLargeH || bw < minLargeW) continue;
      if (bw < minMajorSpan && bh < minMajorSpan) continue;
      if (bw > (w * 96) / 100 && bh > (h * 94) / 100) continue;

      const cv::Rect box(bx, by, bw, bh);
      cv::Mat compRaw = (wmCand(box) > 0) & (labels(box) == i);
      const int wmPx = cv::countNonZero(compRaw);
      if (wmPx < std::max(100, (int)std::lround(200.0 * scaleLin * scaleLin * sizeRelax))) continue;

      // Crucial anti-text-blur gate: merged JPEG/scanner blur halos around faint gray body text
      // (e.g. "主叫" in scanned call logs) hug dark strokes, leaving very few pixels outside
      // darkText5; genuine large watermarks ("DRAFT", "SAMPLE", logos) span open cell space.
      cv::Mat compFree = compRaw & (darkText5(box) == 0);
      const int freePx = cv::countNonZero(compFree);
      if (freePx < std::max(75, (int)std::lround(130.0 * scaleLin * scaleLin * sizeRelax))) continue;
      if ((double)freePx / (double)wmPx < minFreeRatio) continue;

      const double fill = (double)wmPx / (double)(bw * bh);
      if (fill > 0.56) continue;

      pts.clear();
      const int ptStep = (wmPx > 4000) ? 2 : 1;
      for (int ry = 0; ry < bh; ry += ptStep) {
        const uchar* cp = compRaw.ptr<uchar>(ry);
        for (int rx = 0; rx < bw; rx += ptStep) {
          if (cp[rx] != 0) pts.emplace_back(rx, ry);
        }
      }
      if (pts.size() < 24) continue;
      const cv::RotatedRect rr = cv::minAreaRect(pts);
      const double shortS = std::min((double)rr.size.width, (double)rr.size.height);
      if (shortS < 20.0 * scaleLin * sizeRelax) continue;

      accCore(box).setTo(255, compRaw);
      hasLargeArchetype = true;
      ++accepted;
    }
  }

  if (accepted == 0) return false;
  if (probeOnly) return true;

  // Bridge 3x3 text-exclusion cutouts inside verified watermark strokes (eliminating 5px unremoved
  // dark watermark halo rings around table characters inside "DRAFT" / logos) and expand 7x7 onto
  // matching antialiased watermark fringes right up to `guard`.
  cv::Mat bridgedReach, dil7;
  cv::morphologyEx(accCore, bridgedReach, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(9, 9)));
  cv::dilate(bridgedReach, dil7, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(7, 7)));

  // Estimate component Color-Line unit direction u from accepted core pixels first so fringe &
  // text-adjacent expansion only absorbs pixels matching the watermark's exact hue/gray axis.
  double sumDb = 0.0, sumDg = 0.0, sumDr = 0.0;
  for (int y = 0; y < h; y += 2) {
    const uchar* cp = accCore.ptr<uchar>(y);
    const uchar* p = smooth.ptr<uchar>(y);
    const uchar* bp = rowBg.ptr<uchar>(y);
    for (int x = 0; x < w; x += 2) {
      if (cp[x] == 0) continue;
      sumDb += (double)std::max(0, (int)bp[3 * x] - (int)p[3 * x]);
      sumDg += (double)std::max(0, (int)bp[3 * x + 1] - (int)p[3 * x + 1]);
      sumDr += (double)std::max(0, (int)bp[3 * x + 2] - (int)p[3 * x + 2]);
    }
  }
  const double uNorm = std::max(1e-3, std::sqrt(sumDb * sumDb + sumDg * sumDg + sumDr * sumDr));
  const float uVec[3] = {(float)(sumDb / uNorm), (float)(sumDg / uNorm), (float)(sumDr / uNorm)};

  cv::Mat accMask = accCore.clone();
  const int fringeMin = (rawNoise == 0) ? 1 : std::max(2, noiseBias * 2 + 1);
  for (int y = 0; y < h; ++y) {
    const uchar* dp = dil7.ptr<uchar>(y);
    const uchar* brp = bridgedReach.ptr<uchar>(y);
    const uchar* grdp = guard.empty() ? nullptr : guard.ptr<uchar>(y);
    const uchar* scp = hasScope ? scopeMask.ptr<uchar>(y) : nullptr;
    const uchar* p = smooth.ptr<uchar>(y);
    const uchar* bp = rowBg.ptr<uchar>(y);
    uchar* ap = accMask.ptr<uchar>(y);
    for (int x = 0; x < w; ++x) {
      if (ap[x] != 0 || dp[x] == 0 || (grdp && grdp[x] != 0) || (scp && scp[x] == 0)) continue;
      const int b = p[3 * x], g = p[3 * x + 1], r = p[3 * x + 2];
      const int pxLum = (b + g * 2 + r) >> 2;
      if (pxLum < (brp[x] != 0 ? 108 : 132)) continue;
      const float db = (float)std::max(0, (int)bp[3 * x] - b);
      const float dg = (float)std::max(0, (int)bp[3 * x + 1] - g);
      const float dr = (float)std::max(0, (int)bp[3 * x + 2] - r);
      const float dPar = db * uVec[0] + dg * uVec[1] + dr * uVec[2];
      if (dPar < (float)fringeMin || dPar > 145.0f) continue;
      const float dPerpSq = std::max(0.0f, db * db + dg * dg + dr * dr - dPar * dPar);
      const float tauPerp = std::max(5.5f, 0.36f * dPar + (float)noiseBias * 2.0f) *
                            std::clamp(strengthScale, 0.75f, 1.45f);
      if (dPerpSq <= tauPerp * tauPerp) ap[x] = 255;
    }
  }
  if (!guard.empty()) accMask.setTo(0, guard);

  const cv::Rect bounds = cv::boundingRect(accMask);
  if (bounds.width <= 0 || bounds.height <= 0) return false;
  const cv::Mat thinGridNp = buildThinGridLineGuard(gray, rowBg);
  const cv::Mat& bgRefSrc = (rawNoise >= 1) ? smooth : img;
  cv::Mat cleanBg = interpolateMaskedRowBg(rowBg, gray, accMask, bounds, 260);
  cv::max(cleanBg, rowBg(bounds), cleanBg);

  // Estimate peak watermark attenuation on open-cell core pixels & solve 2-point alpha-over vs
  // Multiply paint (cWm, aEst) BEFORE modifying img so every pixel (open paper, zebra cells,
  // dark text, AA fringes, colored numbers, and thin borders) uses exact physical decompositing.
  float peakD[3] = {0.0f, 0.0f, 0.0f};
  std::vector<int> dCh[3];
  for (int c = 0; c < 3; ++c) dCh[c].reserve(4096);
  for (int ry = 0; ry < bounds.height; ++ry) {
    const uchar* cp = accCore.ptr<uchar>(bounds.y + ry) + bounds.x;
    const uchar* p = bgRefSrc.ptr<uchar>(bounds.y + ry) + bounds.x * 3;
    const uchar* bp = cleanBg.ptr<uchar>(ry);
    for (int rx = 0; rx < bounds.width; ++rx) {
      if (cp[rx] == 0) continue;
      for (int c = 0; c < 3; ++c) {
        dCh[c].push_back(std::max(0, (int)bp[3 * rx + c] - (int)p[3 * rx + c]));
      }
    }
  }
  if (dCh[0].size() >= 32) {
    const size_t i80 = (dCh[0].size() * 80) / 100;
    for (int c = 0; c < 3; ++c) {
      std::nth_element(dCh[c].begin(), dCh[c].begin() + (std::ptrdiff_t)i80, dCh[c].end());
      peakD[c] = (float)dCh[c][i80];
    }
  }

  float cWm[3] = {0.0f, 0.0f, 0.0f}, inkFloor[3] = {0.0f, 0.0f, 0.0f};
  float maxDInk = 0.0f, aEst = 0.0f;
  if (hasLargeArchetype && std::max({peakD[0], peakD[1], peakD[2]}) >= 10.0f) {
    const cv::Mat coreInkSub = buildCoreInkMask(gray(bounds));
    std::vector<uchar> darkIn[3], darkOut[3];
    for (int c = 0; c < 3; ++c) {
      darkIn[c].reserve(2048);
      darkOut[c].reserve(4096);
    }
    for (int ry = 0; ry < bounds.height; ++ry) {
      const uchar* cip = coreInkSub.ptr<uchar>(ry);
      const uchar* gp = gray.ptr<uchar>(bounds.y + ry) + bounds.x;
      const uchar* ip = img.ptr<uchar>(bounds.y + ry) + bounds.x * 3;
      const uchar* brp = bridgedReach.ptr<uchar>(bounds.y + ry) + bounds.x;
      const uchar* dp7 = dil7.ptr<uchar>(bounds.y + ry) + bounds.x;
      for (int rx = 0; rx < bounds.width; ++rx) {
        if (cip[rx] == 0) continue;
        if (brp[rx] != 0 && gp[rx] < 135) {
          for (int c = 0; c < 3; ++c) darkIn[c].push_back(ip[3 * rx + c]);
        } else if (dp7[rx] == 0 && gp[rx] < 55 && darkOut[0].size() < 4096) {
          for (int c = 0; c < 3; ++c) darkOut[c].push_back(ip[3 * rx + c]);
        }
      }
    }
    estimateWatermarkPaint2Pt(darkIn, darkOut, peakD, cWm, inkFloor, &maxDInk, &aEst);
  }
  const bool hasPaint = (aEst >= 0.04f && (cWm[0] > 1.0f || cWm[1] > 1.0f || cWm[2] > 1.0f));

  // Protect dark/AA text strokes, colored content, and thin table gridlines from blind bg
  // estimation; instead bridge the scalar opacity map alpha(x) across them and apply exact
  // physical decompositing so text, AA edges, colored badges, and borders stay razor sharp.
  cv::Mat contentSub = cv::Mat::zeros(bounds.height, bounds.width, CV_8U);
  for (int ry = 0; ry < bounds.height; ++ry) {
    const int y = bounds.y + ry;
    const uchar* gp = gray.ptr<uchar>(y) + bounds.x;
    const uchar* ip = bgRefSrc.ptr<uchar>(y) + bounds.x * 3;
    const uchar* grdp = guard.empty() ? nullptr : (guard.ptr<uchar>(y) + bounds.x);
    const uchar* tgp = thinGridNp.empty() ? nullptr : (thinGridNp.ptr<uchar>(y) + bounds.x);
    uchar* cp = contentSub.ptr<uchar>(ry);
    for (int rx = 0; rx < bounds.width; ++rx) {
      if ((grdp && grdp[rx] != 0) || (tgp && tgp[rx] != 0) || gp[rx] < 132) {
        cp[rx] = 255;
        continue;
      }
      const int b = ip[3 * rx], g = ip[3 * rx + 1], r = ip[3 * rx + 2];
      const int spread = std::max({b, g, r}) - std::min({b, g, r});
      if (spread >= 32 && gp[rx] < 224) cp[rx] = 255;
    }
  }
  cv::Mat contentDil3;
  cv::dilate(contentSub, contentDil3, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));

  cv::Mat alphaMap = cv::Mat::zeros(bounds.height, bounds.width, CV_32F);
  const float maxAllowedAlpha =
      hasPaint ? std::clamp(aEst * 1.18f, 0.08f, 0.78f)
               : std::clamp(std::max({peakD[0], peakD[1], peakD[2]}) / 200.0f * 1.25f, 0.08f, 0.78f);

  for (int ry = 0; ry < bounds.height; ++ry) {
    const int y = bounds.y + ry;
    const uchar* mp = accMask.ptr<uchar>(y) + bounds.x;
    const uchar* cdp = contentDil3.ptr<uchar>(ry);
    const uchar* sp = bgRefSrc.ptr<uchar>(y) + bounds.x * 3;
    const uchar* bp = cleanBg.ptr<uchar>(ry);
    float* ap = alphaMap.ptr<float>(ry);
    for (int rx = 0; rx < bounds.width; ++rx) {
      if (mp[rx] == 0 || cdp[rx] != 0) continue;
      const float db = std::max(0.0f, (float)bp[3 * rx] - (float)sp[3 * rx]);
      const float dg = std::max(0.0f, (float)bp[3 * rx + 1] - (float)sp[3 * rx + 1]);
      const float dr = std::max(0.0f, (float)bp[3 * rx + 2] - (float)sp[3 * rx + 2]);
      const float dPar = db * uVec[0] + dg * uVec[1] + dr * uVec[2];
      if (dPar <= 0.5f) continue;
      float denomLoc = 0.0f;
      for (int c = 0; c < 3; ++c) {
        const float dc = hasPaint ? std::max(0.0f, (float)bp[3 * rx + c] - cWm[c])
                                  : (float)bp[3 * rx + c];
        denomLoc += dc * uVec[c];
      }
      ap[rx] = std::clamp(dPar / std::max(30.0f, denomLoc), 0.0f, maxAllowedAlpha);
    }
  }

  // Smoothly bridge alphaMap across narrow text/AA/colored-ink/border cutouts inside bridgedReach.
  cv::Mat alphaClosed;
  cv::morphologyEx(alphaMap, alphaClosed, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(9, 9)));
  for (int ry = 0; ry < bounds.height; ++ry) {
    const int y = bounds.y + ry;
    const uchar* brp = bridgedReach.ptr<uchar>(y) + bounds.x;
    const uchar* cdp = contentDil3.ptr<uchar>(ry);
    const uchar* scp = hasScope ? (scopeMask.ptr<uchar>(y) + bounds.x) : nullptr;
    float* ap = alphaMap.ptr<float>(ry);
    const float* acp = alphaClosed.ptr<float>(ry);
    for (int rx = 0; rx < bounds.width; ++rx) {
      if (scp && scp[rx] == 0) {
        ap[rx] = 0.0f;
        continue;
      }
      if (cdp[rx] != 0 && brp[rx] != 0 && acp[rx] > ap[rx]) {
        ap[rx] = acp[rx];
      }
    }
  }

  // Apply exact physical decompositing across the entire watermark footprint.
  for (int ry = 0; ry < bounds.height; ++ry) {
    const int y = bounds.y + ry;
    uchar* p = img.ptr<uchar>(y) + bounds.x * 3;
    const uchar* smp = smooth.ptr<uchar>(y) + bounds.x * 3;
    const uchar* bgp = cleanBg.ptr<uchar>(ry);
    const uchar* gp = gray.ptr<uchar>(y) + bounds.x;
    const uchar* cdp = contentDil3.ptr<uchar>(ry);
    const float* ap = alphaMap.ptr<float>(ry);
    for (int rx = 0; rx < bounds.width; ++rx) {
      const float a = ap[rx];
      if (a <= 1e-3f) continue;
      const float invOneMinusA = 1.0f / std::max(0.22f, 1.0f - a);
      const bool onOpenBg = (cdp[rx] == 0);
      for (int c = 0; c < 3; ++c) {
        const float orig = (float)p[3 * rx + c];
        const float grain = (rawNoise >= 1) ? (orig - (float)smp[3 * rx + c]) : 0.0f;
        const float bgC = (float)bgp[3 * rx + c];
        if (onOpenBg) {
          const float rawRest =
              hasPaint ? (((float)smp[3 * rx + c] - a * cWm[c]) * invOneMinusA)
                       : ((float)smp[3 * rx + c] * invOneMinusA);
          const float target = std::clamp(rawRest + grain, orig, std::max(orig, bgC + grain));
          p[3 * rx + c] = (uchar)std::clamp((int)std::lround(target), 0, 255);
        } else if (hasPaint) {
          const float rawRest = (orig - a * cWm[c]) * invOneMinusA;
          if (orig < cWm[c]) {
            const float floorC = (gp[rx] < 112) ? inkFloor[c] : 0.0f;
            const float maxDown =
                (gp[rx] < 112 && maxDInk > 0.0f) ? (1.35f * maxDInk) : 90.0f;
            const float capped = std::max({rawRest, floorC, orig - maxDown});
            p[3 * rx + c] = (uchar)std::clamp((int)std::lround(std::min(orig, capped)), 0, 255);
          } else {
            const float capHi = (orig <= bgC + 2.0f) ? std::max(orig, bgC + grain) : 255.0f;
            p[3 * rx + c] = (uchar)std::clamp((int)std::lround(std::clamp(rawRest, orig, capHi)), 0, 255);
          }
        } else {
          if (gp[rx] >= 75) {
            const float rawRest = orig * invOneMinusA;
            const float capHi = (orig <= bgC + 2.0f) ? std::max(orig, bgC + grain) : 255.0f;
            p[3 * rx + c] = (uchar)std::clamp((int)std::lround(std::clamp(rawRest, orig, capHi)), 0, 255);
          }
        }
      }
    }
  }
  return true;
}

// Hue-agnostic closed-form removal of page-wide translucent chromatic diagonal watermarks
// (e.g. pink/red, blue, teal, green, or purple tiled overlays). Strictly gated by paper-relative
// chromatic darkening, 6x6 spatial spread, oblique gradient energy (excluding solid colored
// headers/zebra rows and axis-aligned colored grid rules), and dominant chroma direction
// consistency so clean tables, warm scanned paper, and localized seals pass untouched.
inline bool detectAndRemoveChromaticWatermark(cv::Mat& img, const cv::Mat& grayIn,
                                              bool probeOnly = false) {
  const int h = img.rows, w = img.cols;
  if (img.empty() || img.type() != CV_8UC3 || w < 140 || h < 140) return false;

  cv::Mat gray = grayIn;
  if (gray.empty() || gray.size() != img.size()) cv::cvtColor(img, gray, cv::COLOR_BGR2GRAY);
  if (isDarkBackgroundTable(gray)) return false;

  // Estimate paper tint (85th percentile per channel on bright pixels) so warm scanned paper
  // contributes ~0 relative chroma.
  std::vector<int> brB, brG, brR;
  const int step = std::max(1, std::min(h, w) / 220);
  brB.reserve(4096);
  brG.reserve(4096);
  brR.reserve(4096);
  for (int y = 0; y < h; y += step) {
    const uchar* p = img.ptr<uchar>(y);
    const uchar* gp = gray.ptr<uchar>(y);
    for (int x = 0; x < w; x += step) {
      if (gp[x] >= 180) {
        brB.push_back((int)p[3 * x]);
        brG.push_back((int)p[3 * x + 1]);
        brR.push_back((int)p[3 * x + 2]);
      }
    }
  }
  if (brB.size() < 64) return false;
  auto pct85 = [](std::vector<int>& v) -> float {
    const size_t idx = (v.size() * 85) / 100;
    std::nth_element(v.begin(), v.begin() + (std::ptrdiff_t)idx, v.end());
    return (float)v[idx];
  };
  const float paper[3] = {pct85(brB), pct85(brG), pct85(brR)};

  cv::Mat dSpread(h, w, CV_32F, cv::Scalar(0.0f));
  cv::Mat cand(h, w, CV_8U, cv::Scalar(0));
  std::vector<int> rowCandCount((size_t)h, 0);
  int rawCand = 0;
  for (int y = 0; y < h; ++y) {
    const uchar* p = img.ptr<uchar>(y);
    float* dsp = dSpread.ptr<float>(y);
    uchar* cp = cand.ptr<uchar>(y);
    int rCnt = 0;
    for (int x = 0; x < w; ++x) {
      const float b = (float)p[3 * x];
      const float g = (float)p[3 * x + 1];
      const float r = (float)p[3 * x + 2];
      const float db = std::max(0.0f, paper[0] - b);
      const float dg = std::max(0.0f, paper[1] - g);
      const float dr = std::max(0.0f, paper[2] - r);
      const float dmx = std::max({db, dg, dr});
      const float dmn = std::min({db, dg, dr});
      const float sp = dmx - dmn;
      dsp[x] = sp;
      const float mn = std::min({b, g, r});
      const float mx = std::max({b, g, r});
      if (sp >= 24.0f && mn >= 110.0f && mx >= 160.0f) {
        cp[x] = 255;
        ++rCnt;
      }
    }
    rowCandCount[(size_t)y] = rCnt;
    rawCand += rCnt;
  }
  if (rawCand < 200) return false;

  // Exclude solid colored header / zebra rows (> 40% chromatic pixels).
  std::vector<uint8_t> solidRow((size_t)h, 0);
  for (int y = 0; y < h; ++y) {
    if (rowCandCount[(size_t)y] * 100 > w * 40) {
      solidRow[(size_t)y] = 1;
      cand.row(y).setTo(0);
    }
  }

  // Exclude thick solid colored fills (9x9) and pure H/V colored grid rules (1x21, 21x1).
  cv::Mat excl;
  cv::morphologyEx(cand, excl, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(9, 9)));
  cv::Mat hvH, hvV;
  cv::morphologyEx(cand, hvH, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(21, 1)));
  cv::morphologyEx(cand, hvV, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, 21)));
  cv::bitwise_or(excl, hvH, excl);
  cv::bitwise_or(excl, hvV, excl);
  cand.setTo(0, excl);

  int xBins[6] = {0, 0, 0, 0, 0, 0};
  int yBins[6] = {0, 0, 0, 0, 0, 0};
  int candCnt = 0;
  std::vector<float> dB, dG, dR;
  dB.reserve(16384);
  dG.reserve(16384);
  dR.reserve(16384);
  for (int y = 0; y < h; ++y) {
    const uchar* cp = cand.ptr<uchar>(y);
    const uchar* p = img.ptr<uchar>(y);
    const int yb = std::min(5, (y * 6) / h);
    for (int x = 0; x < w; ++x) {
      if (cp[x] == 0) continue;
      ++candCnt;
      ++xBins[std::min(5, (x * 6) / w)];
      ++yBins[yb];
      dB.push_back(std::max(0.0f, paper[0] - (float)p[3 * x]));
      dG.push_back(std::max(0.0f, paper[1] - (float)p[3 * x + 1]));
      dR.push_back(std::max(0.0f, paper[2] - (float)p[3 * x + 2]));
    }
  }
  const double frac = (double)candCnt / (double)((int64_t)h * (int64_t)w);
  if (frac < 0.012 || frac > 0.28) return false;

  int actX = 0, actY = 0;
  for (int i = 0; i < 6; ++i) {
    if (xBins[i] >= 15) ++actX;
    if (yBins[i] >= 15) ++actY;
  }
  if (actX < 3 || actY < 3) return false;

  // Oblique gradient ratio on chromatic strokes (separates diagonal watermarks from dashed H/V rules).
  cv::Mat gx, gy;
  cv::Sobel(dSpread, gx, CV_32F, 1, 0, 3);
  cv::Sobel(dSpread, gy, CV_32F, 0, 1, 3);
  int edgeCnt = 0, obliqCnt = 0;
  constexpr float kRad2Deg = 57.2957795f;
  for (int y = 0; y < h; ++y) {
    const uchar* cp = cand.ptr<uchar>(y);
    const float* gxp = gx.ptr<float>(y);
    const float* gyp = gy.ptr<float>(y);
    for (int x = 0; x < w; ++x) {
      if (cp[x] == 0) continue;
      const float ax = std::fabs(gxp[x]), ay = std::fabs(gyp[x]);
      if (ax * ax + ay * ay <= 625.0f) continue;
      ++edgeCnt;
      const float ang = std::atan2(ay, ax) * kRad2Deg;
      if (ang >= 15.0f && ang <= 75.0f) ++obliqCnt;
    }
  }
  if (edgeCnt < 100 || (double)obliqCnt / (double)edgeCnt < 0.45) return false;

  // Dominant chromatic darkening vector & directional consistency.
  auto medianVal = [](std::vector<float> v) -> float {
    const size_t mid = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + (std::ptrdiff_t)mid, v.end());
    return v[mid];
  };
  const float dMed[3] = {medianVal(dB), medianVal(dG), medianVal(dR)};
  const float medMax = std::max({dMed[0], dMed[1], dMed[2]});
  const float medMin = std::min({dMed[0], dMed[1], dMed[2]});
  if (medMax - medMin < 26.0f) return false;
  const float uNorm = std::max(1e-3f, std::sqrt(dMed[0] * dMed[0] + dMed[1] * dMed[1] + dMed[2] * dMed[2]));
  const float u[3] = {dMed[0] / uNorm, dMed[1] / uNorm, dMed[2] / uNorm};

  int consHits = 0;
  const size_t nPix = dB.size();
  for (size_t i = 0; i < nPix; ++i) {
    const float vb = dB[i], vg = dG[i], vr = dR[i];
    const float vn = std::max(1e-3f, std::sqrt(vb * vb + vg * vg + vr * vr));
    if ((vb * u[0] + vg * u[1] + vr * u[2]) / vn >= 0.92f) ++consHits;
  }
  if ((double)consHits / (double)nPix < 0.80) return false;

  if (probeOnly) return true;

  // Closed-form hue-agnostic alpha unblending:
  // For any neutral gray v in [0,255] blended with watermark color W at alpha a:
  //   O_c = (1 - a)*v + a*W_c  =>  O_cmax - O_cmin = a*(W_cmax - W_cmin)  (independent of v!).
  int cMin = 0, cMax = 0;
  for (int c = 1; c < 3; ++c) {
    if (dMed[c] > dMed[cMin]) cMin = c;  // most-darkened channel
    if (dMed[c] < dMed[cMax]) cMax = c;  // least-darkened (dominant hue) channel
  }
  if (cMin == cMax) return false;

  const float scale[3] = {255.0f / std::max(paper[0], 1.0f),
                          255.0f / std::max(paper[1], 1.0f),
                          255.0f / std::max(paper[2], 1.0f)};
  const float alpha0 = std::clamp(dMed[cMin] / std::max(paper[cMin], 1.0f), 0.05f, 0.85f);
  const float wCmax = std::max(30.0f, paper[cMax] - dMed[cMax] / alpha0);
  const float wCmaxWb = std::max(30.0f, wCmax * scale[cMax]);

  const float medWb[3] = {std::clamp((paper[0] - dMed[0]) * scale[0], 0.0f, 255.0f),
                          std::clamp((paper[1] - dMed[1]) * scale[1], 0.0f, 255.0f),
                          std::clamp((paper[2] - dMed[2]) * scale[2], 0.0f, 255.0f)};
  const float medWbMin = std::min({medWb[0], medWb[1], medWb[2]});
  const float tgtC[3] = {medWb[0] - medWbMin, medWb[1] - medWbMin, medWb[2] - medWbMin};
  const float tgtNorm = std::max(1e-3f, std::sqrt(tgtC[0] * tgtC[0] + tgtC[1] * tgtC[1] + tgtC[2] * tgtC[2]));
  const float tgtU[3] = {tgtC[0] / tgtNorm, tgtC[1] / tgtNorm, tgtC[2] / tgtNorm};

  int cleaned = 0;
  for (int y = 0; y < h; ++y) {
    if (solidRow[(size_t)y]) continue;
    uchar* p = img.ptr<uchar>(y);
    const uchar* ep = excl.ptr<uchar>(y);
    for (int x = 0; x < w; ++x) {
      if (ep[x] != 0) continue;
      const float wb[3] = {std::clamp((float)p[3 * x] * scale[0], 0.0f, 255.0f),
                           std::clamp((float)p[3 * x + 1] * scale[1], 0.0f, 255.0f),
                           std::clamp((float)p[3 * x + 2] * scale[2], 0.0f, 255.0f)};
      const float diff = wb[cMax] - wb[cMin];
      if (diff < 12.0f) continue;
      const float wbMin = std::min({wb[0], wb[1], wb[2]});
      const float cv0 = wb[0] - wbMin, cv1 = wb[1] - wbMin, cv2 = wb[2] - wbMin;
      const float cn = std::max(1e-3f, std::sqrt(cv0 * cv0 + cv1 * cv1 + cv2 * cv2));
      if ((cv0 * tgtU[0] + cv1 * tgtU[1] + cv2 * tgtU[2]) / cn < 0.88f) continue;

      const float a = std::clamp(diff / wCmaxWb, 0.0f, 0.85f);
      const float v = std::clamp((wb[cMax] - a * wCmaxWb) / std::max(1.0f - a, 0.15f), 0.0f, 255.0f);
      for (int c = 0; c < 3; ++c) {
        p[3 * x + c] = (uchar)std::clamp((int)std::lround(v / scale[c]), 0, 255);
      }
      ++cleaned;
    }
  }
  return cleaned >= 100;
}

// Exact non-destructive removal of periodic watermarks — covering 2D axis-aligned tiles,
// brick-staggered grids, arbitrary rotated <canvas> 2D Bravais lattices, colored / heavy-alpha /
// gradient / multiply / dual-polarity / multi-layer / dark-mode watermarks, AND dual-regime
// scrolling screenshots (un-sliced top viewport + scroll-stitched 1D fixed-overlay strips).
inline bool detectAndRemovePeriodicWatermark(cv::Mat& img, const cv::Mat& /*bg*/,
                                             const cv::Mat& grayIn, const cv::Mat& /*lab*/,
                                             const cv::Mat& guardIn, bool probeOnly = false,
                                             bool userExplicit = false,
                                             float strengthScale = 1.0f) {
  const int h = img.rows, w = img.cols;
  if (w < 180 || h < 180) return false;

  cv::Mat gray = grayIn;
  if (gray.empty() || gray.size() != img.size()) cv::cvtColor(img, gray, cv::COLOR_BGR2GRAY);

  if (isDarkBackgroundTable(gray)) {
    cv::Mat invImg = cv::Scalar(255, 255, 255) - img;
    cv::Mat invGray = 255 - gray;
    const cv::Mat invGuard = buildTextAndGridGuard(invImg, invGray);
    if (!detectAndRemovePeriodicWatermark(invImg, cv::Mat(), invGray, cv::Mat(), invGuard,
                                          probeOnly, userExplicit, strengthScale)) {
      return false;
    }
    if (!probeOnly) img = cv::Scalar(255, 255, 255) - invImg;
    return true;
  }

  // Adaptive neutral primary-text luminance floor: on normal tables (p0.5 <= 114),
  // inkShift = 0 (bit-for-bit identical behavior). On washed-out / WeChat-compressed
  // thin-font tables (p0.5 = 125..175), primary text sits directly in the faint-gray
  // band while real translucent watermarks remain lighter (205..240); lifting the text
  // guards by `inkShift` prevents false table-row periodicity AND protects gray digits
  // during genuine watermark removal.
  int inkShift = 0;
  {
    const int sy = std::max(1, h / 160);
    const int sx = std::max(1, w / 160);
    std::vector<uchar> neutLum;
    neutLum.reserve(160 * 160);
    for (int y = 0; y < h; y += sy) {
      const uchar* bp = img.ptr<uchar>(y);
      const uchar* gp = gray.ptr<uchar>(y);
      for (int x = 0; x < w; x += sx) {
        const int b = bp[3 * x], g = bp[3 * x + 1], r = bp[3 * x + 2];
        if (std::max({b, g, r}) - std::min({b, g, r}) < 36) {
          neutLum.push_back(gp[x]);
        }
      }
    }
    if (neutLum.size() >= 256) {
      const size_t i005 = (neutLum.size() * 5) / 1000;
      std::nth_element(neutLum.begin(), neutLum.begin() + (std::ptrdiff_t)i005, neutLum.end());
      if (neutLum[i005] > 114) {
        inkShift = std::clamp((int)neutLum[i005] - 114, 0, 62);
      }
    }
  }
  const int darkTextAcThr = (inkShift > 0) ? std::min(206, 138 + inkShift + 22) : 138;
  const int sampleInkThr = (inkShift > 0) ? std::min(202, 100 + inkShift + 56) : 100;
  const int verifyInkThr = (inkShift > 0) ? std::min(204, 120 + inkShift + 38) : 120;
  const int nearInkThr = (inkShift > 0) ? std::min(204, 122 + inkShift + 36) : 122;

  cv::Mat guard = guardIn;
  if (guard.empty() || guard.size() != img.size()) guard = buildTextAndGridGuard(img, gray);
  if (inkShift > 0) {
    // Low-contrast / washed-out primary text (gray 125..204) escapes buildTextAndGridGuard's
    // fixed <95 dark-text threshold; protect its strokes + 3px halo in `guard` while leaving
    // lighter translucent watermarks (215..245) untouched for periodic detection & removal.
    cv::Mat lcText = cv::Mat::zeros(h, w, CV_8U);
    for (int y = 0; y < h; ++y) {
      const uchar* bp = img.ptr<uchar>(y);
      const uchar* gp = gray.ptr<uchar>(y);
      uchar* dst = lcText.ptr<uchar>(y);
      for (int x = 0; x < w; ++x) {
        if (gp[x] < darkTextAcThr) {
          const int b = bp[3 * x], g = bp[3 * x + 1], r = bp[3 * x + 2];
          if (std::max({b, g, r}) - std::min({b, g, r}) < 48) dst[x] = 255;
        }
      }
    }
    cv::dilate(lcText, lcText, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(5, 5)));
    cv::Mat mergedGuard;
    cv::bitwise_or(guard, lcText, mergedGuard);
    guard = std::move(mergedGuard);
  }
  cv::Mat guardDil3, guardDil5;
  cv::dilate(guard, guardDil3, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
  cv::dilate(guard, guardDil5, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(5, 5)));

  auto prepareRowBgAndNoise = [&](const cv::Mat& curImg, const cv::Mat& curGray, cv::Mat* outSmooth,
                                  cv::Mat* outLocalBg, int* outRawNoise, int* outNoiseBias) {
    const int rawN = probePaperGrainRange(curGray, guardDil3);
    if (rawN >= 1) {
      cv::GaussianBlur(curImg, *outSmooth, cv::Size(3, 3), 0.85);
    } else {
      *outSmooth = curImg;
    }

    cv::Mat rawBg = buildInkBridgedRowBg(*outSmooth, curGray, 45);

    int nBias = 0;
    if (rawN >= 1) {
      std::vector<int> diffs;
      diffs.reserve(4096);
      const int sy = std::max(2, h / 128);
      const int sx = std::max(2, w / 128);
      for (int y = 0; y < h; y += sy) {
        const uchar* sp = outSmooth->ptr<uchar>(y);
        const uchar* bp = rawBg.ptr<uchar>(y);
        const uchar* gp = curGray.ptr<uchar>(y);
        const uchar* gdp = guardDil3.ptr<uchar>(y);
        for (int x = 0; x < w; x += sx) {
          if (gdp[x] != 0 || gp[x] < 150) continue;
          diffs.push_back(std::max({std::max(0, (int)bp[3 * x] - (int)sp[3 * x]),
                                    std::max(0, (int)bp[3 * x + 1] - (int)sp[3 * x + 1]),
                                    std::max(0, (int)bp[3 * x + 2] - (int)sp[3 * x + 2])}));
        }
      }
      if (diffs.size() >= 32) {
        const size_t i45 = (diffs.size() * 45) / 100;
        std::nth_element(diffs.begin(), diffs.begin() + (std::ptrdiff_t)i45, diffs.end());
        nBias = diffs[i45];
      }
    }
    if (nBias > 0) {
      cv::subtract(rawBg, cv::Scalar(nBias, nBias, nBias), *outLocalBg);
    } else {
      *outLocalBg = rawBg;
    }
    *outRawNoise = rawN;
    *outNoiseBias = nBias;
  };

  cv::Mat smooth, localBg;
  int rawNoise = 0, noiseBias = 0;
  prepareRowBgAndNoise(img, gray, &smooth, &localBg, &rawNoise, &noiseBias);

  struct AcPeak {
    float wScore = 0.0f;
    float rawScore = 0.0f;
    int dx = 0;
    int dy = 0;
    double fx = 0.0;
    double fy = 0.0;
  };

  const float minAcPeakScore = userExplicit ? 0.062f : 0.085f;
  auto computeAcPeaks = [&](const cv::Mat& srcDiffBgr, const cv::Mat& srcGray,
                            const cv::Mat& srcBg, int nBias, int rx0, int ry0, int rw, int rh,
                            int maxLX, int maxLY, int minLag, cv::Mat* outRawSc,
                            cv::Mat* outOvRatio, std::vector<AcPeak>* outPeaks) -> bool {
    outPeaks->clear();
    if (rw < 160 || rh < 160 || maxLX < minLag || maxLY < minLag) return false;

    cv::Mat darkText = cv::Mat::zeros(rh, rw, CV_8U);
    for (int y = 0; y < rh; ++y) {
      const uchar* gp = srcGray.ptr<uchar>(ry0 + y) + rx0;
      uchar* dp = darkText.ptr<uchar>(y);
      for (int x = 0; x < rw; ++x) {
        if (gp[x] < darkTextAcThr) dp[x] = 255;
      }
    }
    cv::dilate(darkText, darkText, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(7, 7)));

    const int minRDelta = (nBias == 0) ? 2 : (nBias * 2 + (userExplicit ? 2 : 3));
    std::vector<int> candDeltas;
    candDeltas.reserve(32768);
    for (int y = 0; y < rh; y += 2) {
      const uchar* p = srcDiffBgr.ptr<uchar>(ry0 + y) + rx0 * 3;
      const uchar* bgp = srcBg.ptr<uchar>(ry0 + y) + rx0 * 3;
      const uchar* grd =
          (ry0 + y < guardDil5.rows) ? (guardDil5.ptr<uchar>(ry0 + y) + rx0) : nullptr;
      const uchar* dtp = darkText.ptr<uchar>(y);
      for (int x = 0; x < rw; x += 2) {
        if (dtp[x] != 0 || (grd && grd[x] != 0)) continue;
        const int dmax = std::max({std::max(0, (int)bgp[3 * x] - (int)p[3 * x]),
                                   std::max(0, (int)bgp[3 * x + 1] - (int)p[3 * x + 1]),
                                   std::max(0, (int)bgp[3 * x + 2] - (int)p[3 * x + 2])});
        if (dmax >= minRDelta && dmax <= 165) candDeltas.push_back(dmax);
      }
    }
    if (candDeltas.size() < 40) return false;
    const size_t i85 = (candDeltas.size() * 85) / 100;
    std::nth_element(candDeltas.begin(), candDeltas.begin() + (std::ptrdiff_t)i85,
                     candDeltas.end());
    const float rCap = std::clamp((float)candDeltas[i85], 6.0f, 95.0f);

    cv::Mat R = cv::Mat::zeros(rh, rw, CV_32F);
    double sumR = 0.0;
    int candCount = 0;
    for (int y = 0; y < rh; ++y) {
      const uchar* p = srcDiffBgr.ptr<uchar>(ry0 + y) + rx0 * 3;
      const uchar* bgp = srcBg.ptr<uchar>(ry0 + y) + rx0 * 3;
      const uchar* grd =
          (ry0 + y < guardDil5.rows) ? (guardDil5.ptr<uchar>(ry0 + y) + rx0) : nullptr;
      const uchar* dtp = darkText.ptr<uchar>(y);
      float* rp = R.ptr<float>(y);
      for (int x = 0; x < rw; ++x) {
        if (dtp[x] != 0 || (grd && grd[x] != 0)) continue;
        const int db = std::max(0, (int)bgp[3 * x] - (int)p[3 * x]);
        const int dg = std::max(0, (int)bgp[3 * x + 1] - (int)p[3 * x + 1]);
        const int dr = std::max(0, (int)bgp[3 * x + 2] - (int)p[3 * x + 2]);
        const int dmax = std::max({db, dg, dr});
        if (dmax >= minRDelta && dmax <= 165) {
          const float rv = std::min(rCap, (float)dmax);
          rp[x] = rv;
          sumR += (double)rv;
          ++candCount;
        }
      }
    }
    if (candCount < 100) return false;
    R -= (float)(sumR / ((double)rw * (double)rh));

    const int dftW = cv::getOptimalDFTSize(rw + maxLX);
    const int dftH = cv::getOptimalDFTSize(rh + maxLY);
    cv::Mat padded = cv::Mat::zeros(dftH, dftW, CV_32F);
    R.copyTo(padded(cv::Rect(0, 0, rw, rh)));
    R.release();
    darkText.release();

    cv::Mat freq, ac;
    cv::dft(padded, freq, cv::DFT_COMPLEX_OUTPUT);
    padded.release();
    cv::mulSpectrums(freq, freq, freq, 0, true);
    cv::dft(freq, ac, cv::DFT_INVERSE | cv::DFT_REAL_OUTPUT | cv::DFT_SCALE);
    freq.release();

    const float ac0 = ac.at<float>(0, 0);
    if (ac0 <= 1e-3f) return false;
    const float totalArea = (float)((double)rw * (double)rh);
    const float normBase = ac0 / totalArea;

    const int mapW = 2 * maxLX + 1;
    const int mapH = maxLY + 1;
    cv::Mat rawSc = cv::Mat::zeros(mapH, mapW, CV_32F);
    cv::Mat wSc = cv::Mat::zeros(mapH, mapW, CV_32F);
    cv::Mat ovRat = cv::Mat::zeros(mapH, mapW, CV_32F);
    const int minLagSq = minLag * minLag;

    for (int dy = 0; dy <= maxLY; ++dy) {
      float* rawRow = rawSc.ptr<float>(dy);
      float* wRow = wSc.ptr<float>(dy);
      float* ovRow = ovRat.ptr<float>(dy);
      const float* acRow = ac.ptr<float>(dy);
      for (int dx = -maxLX; dx <= maxLX; ++dx) {
        const int ix = dx + maxLX;
        const float ov = (float)(rw - std::abs(dx)) * (float)(rh - dy);
        const float ovr = ov / totalArea;
        ovRow[ix] = ovr;
        if (ovr < 0.14f) continue;
        const int rx = (dx >= 0) ? dx : (dftW + dx);
        const float rsc = (acRow[rx] / ov) / normBase;
        rawRow[ix] = rsc;
        if (dx * dx + dy * dy < minLagSq || (dy <= 2 && dx < minLag) || rsc <= 0.0f) continue;
        wRow[ix] = rsc * std::sqrt(std::clamp(ovr / 0.50f, 0.25f, 1.0f));
      }
    }

    cv::Mat dilW;
    cv::dilate(wSc, dilW, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(17, 17)));
    std::vector<AcPeak> rawPeaks;
    rawPeaks.reserve(128);
    for (int dy = 0; dy <= maxLY; ++dy) {
      const float* wRow = wSc.ptr<float>(dy);
      const float* dRow = dilW.ptr<float>(dy);
      const float* rRow = rawSc.ptr<float>(dy);
      for (int ix = 0; ix < mapW; ++ix) {
        const float ws = wRow[ix];
        if (ws >= minAcPeakScore && ws >= dRow[ix] - 1e-7f) {
          const int dx = ix - maxLX;
          rawPeaks.push_back({ws, rRow[ix], dx, dy, (double)dx, (double)dy});
        }
      }
    }
    std::sort(rawPeaks.begin(), rawPeaks.end(),
              [](const AcPeak& a, const AcPeak& b) { return a.wScore > b.wScore; });

    for (const auto& cand : rawPeaks) {
      bool nearExisting = false;
      for (const auto& ex : *outPeaks) {
        if (std::abs(cand.dx - ex.dx) <= 8 && std::abs(cand.dy - ex.dy) <= 8) {
          nearExisting = true;
          break;
        }
      }
      if (nearExisting) continue;
      AcPeak pk = cand;
      const int ix = pk.dx + maxLX;
      const int iy = pk.dy;
      if (ix >= 1 && ix < mapW - 1) {
        const float sl = rawSc.at<float>(iy, ix - 1);
        const float sc = rawSc.at<float>(iy, ix);
        const float sr = rawSc.at<float>(iy, ix + 1);
        const float den = sl - 2.0f * sc + sr;
        if (std::fabs(den) > 1e-6f) {
          pk.fx += (double)std::clamp(0.5f * (sl - sr) / den, -0.5f, 0.5f);
        }
      }
      if (iy >= 1 && iy < mapH - 1) {
        const float su = rawSc.at<float>(iy - 1, ix);
        const float sc = rawSc.at<float>(iy, ix);
        const float sd = rawSc.at<float>(iy + 1, ix);
        const float den = su - 2.0f * sc + sd;
        if (std::fabs(den) > 1e-6f) {
          pk.fy += (double)std::clamp(0.5f * (su - sd) / den, -0.5f, 0.5f);
        }
      }
      outPeaks->push_back(pk);
      if (outPeaks->size() >= 40) break;
    }
    if (outRawSc) *outRawSc = rawSc;
    if (outOvRatio) *outOvRatio = ovRat;
    return !outPeaks->empty();
  };

  const int detW = std::min(w, 1400);
  const int detH = std::min(h, 1400);
  const int ox = (w - detW) / 2;
  const int oy = (h > detH) ? std::min((h - detH) / 3, h - detH) : 0;
  const int maxLX = std::min((detW * 3) / 4, 960);
  const int maxLY = std::min((detH * 3) / 4, 680);
  const int minLag0 = (rawNoise == 0) ? 30 : 48;

  cv::Mat rawSc1, ovRat1;
  std::vector<AcPeak> peaks1;
  const bool hasPeaks1 = computeAcPeaks(smooth, gray, localBg, noiseBias, ox, oy, detW, detH,
                                        maxLX, maxLY, minLag0, &rawSc1, &ovRat1, &peaks1);

  bool didStrip = false;
  int ySeam = h;
  int pyNom = 0;
  float cWmGlobal[3] = {0.0f, 0.0f, 0.0f};
  float inkFloorGlobal[3] = {0.0f, 0.0f, 0.0f};
  float maxDInkGlobal = 0.0f, alphaPkGlobal = 0.0f;
  cv::Mat topOrigBgr, topOrigGray, topOrigSmooth, topOrigBg;

  // ---------------------------------------------------------------------------
  // Stage A: 1D Vertical Scroll-Stitched Fixed-Overlay Watermark Strip (0, Py)
  // ---------------------------------------------------------------------------
  if (hasPeaks1 && h >= 1600 && h * 5 >= w * 9) {
    auto col0Score = [&](int dy) -> float {
      if (dy < 50 || dy > maxLY) return 0.0f;
      float best = 0.0f;
      const float* rRow = rawSc1.ptr<float>(dy);
      const float* oRow = ovRat1.ptr<float>(dy);
      for (int dx = -2; dx <= 2; ++dx) {
        const int ix = dx + maxLX;
        if (ix >= 0 && ix < rawSc1.cols && oRow[ix] >= 0.14f) {
          best = std::max(best, rRow[ix]);
        }
      }
      return best;
    };

    float bestV0 = 0.0f;
    for (int dy = 50; dy <= maxLY; ++dy) bestV0 = std::max(bestV0, col0Score(dy));

    int pyInt = 0;
    if (bestV0 >= (userExplicit ? 0.18f : 0.24f)) {
      for (int dy = 50; dy <= maxLY; ++dy) {
        if (col0Score(dy) >= bestV0 * 0.58f) {
          pyInt = dy;
          while (pyInt + 1 <= maxLY && col0Score(pyInt + 1) > col0Score(pyInt)) ++pyInt;
          break;
        }
      }
    }

    if (pyInt >= 50 && h >= pyInt * 10) {
      bool has2dH = false;
      for (const auto& pk : peaks1) {
        if (std::abs(pk.dy) <= 2 && pk.dx >= 50 && pk.rawScore >= bestV0 * 0.45f) {
          const int ix = pk.dx + maxLX;
          if (ix >= 0 && ix < rawSc1.cols && pyInt <= maxLY &&
              ovRat1.at<float>(pyInt, ix) >= 0.14f &&
              rawSc1.at<float>(pyInt, ix) >= bestV0 * 0.40f) {
            has2dH = true;
            break;
          }
        }
      }

      if (!has2dH) {
        double pyF = (double)pyInt;
        for (int k = std::max(1, maxLY / pyInt); k >= 1; --k) {
          const int yc = (int)std::lround(k * pyF);
          const int lo = std::max(50, yc - k - 2);
          const int hi = std::min(maxLY - 1, yc + k + 2);
          if (lo > hi) continue;
          int ym = lo;
          float bestH = col0Score(lo);
          for (int y = lo + 1; y <= hi; ++y) {
            const float s = col0Score(y);
            if (s > bestH) {
              bestH = s;
              ym = y;
            }
          }
          if (bestH >= bestV0 * 0.52f && ym >= 1 && ym < maxLY) {
            const float su = col0Score(ym - 1);
            const float sc = col0Score(ym);
            const float sd = col0Score(ym + 1);
            const float den = su - 2.0f * sc + sd;
            const double sub =
                (std::fabs(den) > 1e-6f)
                    ? (double)std::clamp(0.5f * (su - sd) / den, -0.5f, 0.5f)
                    : 0.0;
            pyF = ((double)ym + sub) / (double)k;
            if (std::fabs(pyF - std::round(pyF)) < 0.08) {
              pyF = std::round(pyF);
            }
            break;
          }
        }
        pyNom = std::max(50, (int)std::lround(pyF));
        const int tilesY = (int)std::floor((double)h / pyF);

        if (tilesY >= 10) {
          const int sStart = std::max(2, tilesY / 4);
          const int sEnd = tilesY - 2;
          std::vector<int> sampleTys;
          if (sEnd >= sStart) {
            const int targetN = std::min(29, sEnd - sStart + 1);
            for (int i = 0; i < targetN; ++i) {
              const int ty =
                  sStart + (targetN > 1 ? (i * (sEnd - sStart)) / (targetN - 1) : 0);
              if (sampleTys.empty() || sampleTys.back() != ty) sampleTys.push_back(ty);
            }
          }

          if (sampleTys.size() >= 6) {
            cv::Mat q25Mat = cv::Mat::zeros(pyNom, w, CV_8UC3);
            cv::Mat q50Mat = cv::Mat::zeros(pyNom, w, CV_8UC3);
            cv::Mat bgMedMat(pyNom, w, CV_8UC3, cv::Scalar(255, 255, 255));
            cv::Mat coreMask = cv::Mat::zeros(pyNom, w, CV_8U);
            const int minCoreA = std::max(4, noiseBias * 2 + 3);

            int bVals[32], gVals[32], rVals[32], mxVals[32];
            uchar bgB[32], bgG[32], bgR[32];
            for (int v = 0; v < pyNom; ++v) {
              uchar* p25 = q25Mat.ptr<uchar>(v);
              uchar* p50 = q50Mat.ptr<uchar>(v);
              uchar* pBg = bgMedMat.ptr<uchar>(v);
              uchar* pCore = coreMask.ptr<uchar>(v);
              for (int u = 0; u < w; ++u) {
                int cnt = 0;
                int grdHits = 0;
                for (int ty : sampleTys) {
                  const int y = (int)std::lround((double)ty * pyF) + v;
                  if (y < 0 || y >= h) continue;
                  if (guard.at<uchar>(y, u) != 0) ++grdHits;
                  const uchar* p = smooth.ptr<uchar>(y) + 3 * u;
                  const uchar* bp = localBg.ptr<uchar>(y) + 3 * u;
                  bVals[cnt] = std::max(0, (int)bp[0] - (int)p[0]);
                  gVals[cnt] = std::max(0, (int)bp[1] - (int)p[1]);
                  rVals[cnt] = std::max(0, (int)bp[2] - (int)p[2]);
                  mxVals[cnt] = std::max({bVals[cnt], gVals[cnt], rVals[cnt]});
                  bgB[cnt] = bp[0];
                  bgG[cnt] = bp[1];
                  bgR[cnt] = bp[2];
                  if (++cnt >= 32) break;
                }
                if (cnt < 4 || grdHits * 2 >= cnt) continue;
                std::sort(bVals, bVals + cnt);
                std::sort(gVals, gVals + cnt);
                std::sort(rVals, rVals + cnt);
                std::sort(mxVals, mxVals + cnt);
                const int q25 = cnt / 4;
                int nonInk = 0;
                while (nonInk < cnt && mxVals[nonInk] <= 155) ++nonInk;
                const int useCnt = (nonInk >= 2) ? nonInk : cnt;
                const int q50 = useCnt / 2;
                const int db = bVals[q25], dg = gVals[q25], dr = rVals[q25];
                const int dmax = std::max({db, dg, dr});
                p25[3 * u] = (uchar)std::min(255, db);
                p25[3 * u + 1] = (uchar)std::min(255, dg);
                p25[3 * u + 2] = (uchar)std::min(255, dr);
                p50[3 * u] = (uchar)std::min(255, bVals[q50]);
                p50[3 * u + 1] = (uchar)std::min(255, gVals[q50]);
                p50[3 * u + 2] = (uchar)std::min(255, rVals[q50]);

                const int mid = cnt / 2;
                std::nth_element(bgB, bgB + mid, bgB + cnt);
                std::nth_element(bgG, bgG + mid, bgG + cnt);
                std::nth_element(bgR, bgR + mid, bgR + cnt);
                pBg[3 * u] = bgB[mid];
                pBg[3 * u + 1] = bgG[mid];
                pBg[3 * u + 2] = bgR[mid];

                if (dmax >= minCoreA && dmax <= 155) {
                  pCore[u] = 255;
                }
              }
            }

            for (int v = 0; v < pyNom; ++v) {
              uchar* pCore = coreMask.ptr<uchar>(v);
              int rNz = 0;
              for (int u = 0; u < w; ++u) {
                if (pCore[u] != 0) ++rNz;
              }
              if (rNz * 100 >= w * 82) std::fill(pCore, pCore + w, (uchar)0);
            }
            for (int u = 0; u < w; ++u) {
              int cNz = 0;
              for (int v = 0; v < pyNom; ++v) {
                if (coreMask.at<uchar>(v, u) != 0) ++cNz;
              }
              if (cNz * 100 >= pyNom * 82) {
                for (int v = 0; v < pyNom; ++v) coreMask.at<uchar>(v, u) = 0;
              }
            }

            std::vector<int> coreChA[3];
            for (int c = 0; c < 3; ++c) coreChA[c].reserve(4096);
            int maxCoreD = 0;
            for (int v = 0; v < pyNom; ++v) {
              const uchar* pCore = coreMask.ptr<uchar>(v);
              const uchar* p50 = q50Mat.ptr<uchar>(v);
              const uchar* p25 = q25Mat.ptr<uchar>(v);
              for (int u = 0; u < w; ++u) {
                if (pCore[u] == 0) continue;
                coreChA[0].push_back(p50[3 * u]);
                coreChA[1].push_back(p50[3 * u + 1]);
                coreChA[2].push_back(p50[3 * u + 2]);
                maxCoreD = std::max({maxCoreD, (int)p25[3 * u], (int)p25[3 * u + 1],
                                     (int)p25[3 * u + 2]});
              }
            }

            if (coreChA[0].size() >= 120 && maxCoreD >= std::max(6, noiseBias * 3 + 4) &&
                (double)coreChA[0].size() <= 0.40 * (double)w * (double)pyNom) {
              if (probeOnly) return true;

              float peakDA[3] = {0.0f, 0.0f, 0.0f};
              const size_t p90Idx = (coreChA[0].size() * 90) / 100;
              for (int c = 0; c < 3; ++c) {
                std::nth_element(coreChA[c].begin(), coreChA[c].begin() + (std::ptrdiff_t)p90Idx,
                                 coreChA[c].end());
                peakDA[c] = (float)coreChA[c][p90Idx];
              }
              const float uNormA = std::max(
                  1e-3f, std::sqrt(peakDA[0] * peakDA[0] + peakDA[1] * peakDA[1] +
                                   peakDA[2] * peakDA[2]));
              const float uVecA[3] = {peakDA[0] / uNormA, peakDA[1] / uNormA, peakDA[2] / uNormA};

              cv::Mat coreDil3, coreDil7;
              cv::dilate(coreMask, coreDil3,
                         cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
              cv::dilate(coreMask, coreDil7,
                         cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(7, 7)));

              std::vector<uchar> darkIn[3], darkOut[3];
              for (int c = 0; c < 3; ++c) {
                darkIn[c].reserve(2048);
                darkOut[c].reserve(8192);
              }
              for (size_t si = 0; si < sampleTys.size(); ++si) {
                const int ty = sampleTys[si];
                const int y0Band = std::clamp((int)std::lround((double)ty * pyF), 0, h - 1);
                const int bandH = std::min(pyNom, h - y0Band);
                if (bandH < 8) continue;
                const cv::Mat bandCoreInk =
                    buildCoreInkMask(gray(cv::Rect(0, y0Band, w, bandH)));
                for (int v = 0; v < bandH; ++v) {
                  const int y = y0Band + v;
                  const uchar* cip = bandCoreInk.ptr<uchar>(v);
                  const uchar* gp = gray.ptr<uchar>(y);
                  const uchar* ip = img.ptr<uchar>(y);
                  const uchar* cp = coreMask.ptr<uchar>(v);
                  const uchar* dp7 = coreDil7.ptr<uchar>(v);
                  for (int u = 0; u < w; ++u) {
                    if (cip[u] == 0) continue;
                    if (cp[u] != 0 && gp[u] < 108) {
                      for (int c = 0; c < 3; ++c) darkIn[c].push_back(ip[3 * u + c]);
                    } else if (si < 10 && dp7[u] == 0 && gp[u] < 55 &&
                               darkOut[0].size() < 8192) {
                      for (int c = 0; c < 3; ++c) darkOut[c].push_back(ip[3 * u + c]);
                    }
                  }
                }
              }
              estimateWatermarkPaint2Pt(darkIn, darkOut, peakDA, cWmGlobal, inkFloorGlobal,
                                        &maxDInkGlobal, &alphaPkGlobal);

              cv::Mat tmpl255 = cv::Mat::zeros(pyNom, w, CV_8UC3);
              cv::Mat maxTmpl255 = cv::Mat::zeros(pyNom, w, CV_8U);
              for (int v = 0; v < pyNom; ++v) {
                const uchar* dp3 = coreDil3.ptr<uchar>(v);
                const uchar* p50 = q50Mat.ptr<uchar>(v);
                const uchar* pBg = bgMedMat.ptr<uchar>(v);
                uchar* dst = tmpl255.ptr<uchar>(v);
                uchar* dm = maxTmpl255.ptr<uchar>(v);
                for (int u = 0; u < w; ++u) {
                  if (dp3[u] == 0) continue;
                  int tmx = 0;
                  for (int c = 0; c < 3; ++c) {
                    const float sc =
                        (255.0f - cWmGlobal[c]) /
                        std::max(30.0f, (float)pBg[3 * u + c] - cWmGlobal[c]);
                    const int tv = std::clamp((int)std::lround((float)p50[3 * u + c] * sc), 0, 180);
                    dst[3 * u + c] = (uchar)tv;
                    tmx = std::max(tmx, tv);
                  }
                  dm[u] = (uchar)tmx;
                }
              }

              cv::Mat maxDil7A;
              cv::dilate(maxTmpl255, maxDil7A,
                         cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(7, 7)));

              auto rowToStripV = [&](int y) -> int {
                int ty = (int)std::floor((double)y / pyF);
                int v = y - (int)std::lround((double)ty * pyF);
                if (v < 0) {
                  --ty;
                  v = y - (int)std::lround((double)ty * pyF);
                }
                return std::clamp(v, 0, pyNom - 1);
              };

              const int scanLen = std::min(h, std::max(pyNom * 16, 2000));
              std::vector<float> rowOk((size_t)scanLen, 1.0f);
              std::vector<uint8_t> rowHasCore((size_t)scanLen, 0);
              for (int y = 0; y < scanLen; ++y) {
                const int v = rowToStripV(y);
                const uchar* cp = coreMask.ptr<uchar>(v);
                const uchar* p25 = q25Mat.ptr<uchar>(v);
                const uchar* p = smooth.ptr<uchar>(y);
                const uchar* bp = localBg.ptr<uchar>(y);
                const uchar* gp = gray.ptr<uchar>(y);
                int tot = 0, hits = 0;
                for (int u = 0; u < w; ++u) {
                  if (cp[u] == 0) continue;
                  ++tot;
                  if (gp[u] < 135) {
                    ++hits;
                    continue;
                  }
                  const int act = std::max({std::max(0, (int)bp[3 * u] - (int)p[3 * u]),
                                            std::max(0, (int)bp[3 * u + 1] - (int)p[3 * u + 1]),
                                            std::max(0, (int)bp[3 * u + 2] - (int)p[3 * u + 2])});
                  const int ref =
                      std::max({(int)p25[3 * u], (int)p25[3 * u + 1], (int)p25[3 * u + 2]});
                  if (act >= ref - 8 && act <= ref + 22) ++hits;
                }
                if (tot > 0) {
                  rowHasCore[(size_t)y] = 1;
                  rowOk[(size_t)y] = (float)hits / (float)tot;
                }
              }

              ySeam = 0;
              for (int y = 0; y + pyNom <= scanLen; ++y) {
                float sumOk = 0.0f;
                int actRows = 0;
                for (int k = 0; k < pyNom; ++k) {
                  if (rowHasCore[(size_t)(y + k)]) {
                    sumOk += rowOk[(size_t)(y + k)];
                    ++actRows;
                  }
                }
                if (actRows > 0 && (sumOk / (float)actRows) >= 0.70f) {
                  ySeam = y;
                  while (ySeam < y + pyNom && rowHasCore[(size_t)ySeam] &&
                         rowOk[(size_t)ySeam] < 0.55f) {
                    ++ySeam;
                  }
                  break;
                }
              }

              if (ySeam > 0) {
                const int topSnapH = std::min(h, ySeam + pyNom);
                topOrigBgr = img(cv::Rect(0, 0, w, topSnapH)).clone();
                topOrigGray = gray(cv::Rect(0, 0, w, topSnapH)).clone();
                topOrigSmooth = smooth(cv::Rect(0, 0, w, topSnapH)).clone();
                topOrigBg = localBg(cv::Rect(0, 0, w, topSnapH)).clone();
              }

              int domAbsA = 0;
              bool strongChA[3] = {false, false, false};
              float strongDenomSumA = 0.0f;
              for (int c = 0; c < 3; ++c) {
                if ((255.0f - cWmGlobal[c]) > (255.0f - cWmGlobal[domAbsA])) domAbsA = c;
                if (255.0f - cWmGlobal[c] >= 50.0f) {
                  strongChA[c] = true;
                  strongDenomSumA += (255.0f - cWmGlobal[c]);
                }
              }
              const bool hasPaintA =
                  (cWmGlobal[0] > 1.0f || cWmGlobal[1] > 1.0f || cWmGlobal[2] > 1.0f);
              const float domDenomA = std::max(30.0f, 255.0f - cWmGlobal[domAbsA]);
              const cv::Mat origStripRef = img(cv::Rect(0, ySeam, w, h - ySeam)).clone();
              const cv::Mat thinGridA = buildThinGridLineGuard(gray(cv::Rect(0, ySeam, w, h - ySeam)), localBg(cv::Rect(0, ySeam, w, h - ySeam)));

              for (int y = ySeam; y < h; ++y) {
                const int v = rowToStripV(y);
                const uchar* cpA = coreMask.ptr<uchar>(v);
                const uchar* dp7A = coreDil7.ptr<uchar>(v);
                const uchar* tp = tmpl255.ptr<uchar>(v);
                const uchar* md7 = maxDil7A.ptr<uchar>(v);
                const uchar* gpPrev = gray.ptr<uchar>(std::max(0, y - 1));
                const uchar* gpRow = gray.ptr<uchar>(y);
                const uchar* gpNext = gray.ptr<uchar>(std::min(h - 1, y + 1));
                const uchar* grdpA = (y < guard.rows) ? guard.ptr<uchar>(y) : nullptr;
                const uchar* spOrig = origStripRef.ptr<uchar>(y - ySeam);
                const uchar* smpRow = smooth.ptr<uchar>(y);
                uchar* p = img.ptr<uchar>(y);
                const uchar* bp = localBg.ptr<uchar>(y);
                for (int x = 0; x < w; ++x) {
                  if (dp7A[x] == 0) continue;
                  const int bgLum =
                      ((int)bp[3 * x] + (int)bp[3 * x + 1] * 2 + (int)bp[3 * x + 2]) >> 2;
                  const bool isDarkCellBg =
                      (bgLum < 115 &&
                       std::max({(int)bp[3 * x], (int)bp[3 * x + 1], (int)bp[3 * x + 2]}) < 135);
                  if (!isDarkCellBg && grdpA && grdpA[x] != 0 && gpRow[x] >= 95) continue;
                  const int xl = std::max(0, x - 1), xr = std::min(w - 1, x + 1);
                  bool nearContent3 =
                      (gpRow[x] < 122 || gpRow[xl] < 122 || gpRow[xr] < 122 ||
                       gpPrev[x] < 122 || gpPrev[xl] < 122 || gpPrev[xr] < 122 ||
                       gpNext[x] < 122 || gpNext[xl] < 122 || gpNext[xr] < 122);
                  if (!nearContent3 && gpRow[x] < 185) {
                    const int ob = spOrig[3 * x], og = spOrig[3 * x + 1], orr = spOrig[3 * x + 2];
                    if (std::max({ob, og, orr}) - std::min({ob, og, orr}) >= 36) {
                      const float dv0 = (float)bp[3 * x] - (float)ob;
                      const float dv1 = (float)bp[3 * x + 1] - (float)og;
                      const float dv2 = (float)bp[3 * x + 2] - (float)orr;
                      if (std::max({std::fabs(dv0), std::fabs(dv1), std::fabs(dv2)}) >= 24.0f) {
                        const float dParC = dv0 * uVecA[0] + dv1 * uVecA[1] + dv2 * uVecA[2];
                        const float dPerpSqC =
                            std::max(0.0f, dv0 * dv0 + dv1 * dv1 + dv2 * dv2 - dParC * dParC);
                        const float perpThr = std::max(14.0f, 0.38f * std::max(0.0f, dParC));
                        if (dParC <= 0.0f || dPerpSqC > perpThr * perpThr) nearContent3 = true;
                      }
                    }
                  }

                  const uchar tb = tp[3 * x], tg = tp[3 * x + 1], tr = tp[3 * x + 2];
                  if ((tb | tg | tr) != 0) {
                    const uchar tArr[3] = {tb, tg, tr};
                    float alphaScalar = std::clamp((float)tArr[domAbsA] / domDenomA, 0.0f, 0.78f);
                    if (hasPaintA && strongDenomSumA >= 50.0f) {
                      float num = 0.0f;
                      for (int c = 0; c < 3; ++c) {
                        if (strongChA[c]) num += (float)tArr[c];
                      }
                      alphaScalar = std::clamp(num / strongDenomSumA, 0.0f, 0.78f);
                    }
                    for (int c = 0; c < 3; ++c) {
                      if (!hasPaintA && tArr[c] == 0) continue;
                      const float orig = (float)spOrig[3 * x + c], bgC = (float)bp[3 * x + c];
                      const float denomC = std::max(30.0f, 255.0f - cWmGlobal[c]);
                      const float alpha =
                          (hasPaintA && (isDarkCellBg || denomC < 45.0f))
                              ? alphaScalar
                              : std::clamp((float)tArr[c] / denomC, 0.0f, 0.78f);
                      if (alpha <= 1e-4f) continue;
                      const float cWmEff =
                          isDarkCellBg ? cWmGlobal[c] : (cWmGlobal[c] * (bgC * (1.0f / 255.0f)));
                      const float rawRest =
                          (orig - alpha * cWmEff) / std::max(0.22f, 1.0f - alpha);
                      if (hasPaintA && orig < cWmEff) {
                        const float downTaper =
                            isDarkCellBg
                                ? 1.0f
                                : ((gpRow[x] <= 86)
                                       ? 1.0f
                                       : std::clamp((114.0f - (float)gpRow[x]) / 28.0f, 0.0f, 1.0f));
                        if (downTaper > 0.0f) {
                          const float floorC = isDarkCellBg ? 0.0f : inkFloorGlobal[c];
                          const float maxDown =
                              isDarkCellBg
                                  ? 140.0f
                                  : (1.25f * maxDInkGlobal * (alpha / std::max(0.05f, alphaPkGlobal)));
                          const float capped = std::max({rawRest, floorC, orig - maxDown});
                          p[3 * x + c] = (uchar)std::clamp(
                              (int)std::lround(orig - downTaper * (orig - std::min(orig, capped))),
                              0, 255);
                        }
                      } else if (rawRest > orig) {
                        const float capHi = (isDarkCellBg && orig > bgC + 25.0f)
                                                ? 255.0f
                                                : std::max(orig, bgC + (float)noiseBias);
                        p[3 * x + c] =
                            (uchar)std::clamp((int)std::lround(std::min(rawRest, capHi)), 0, 255);
                      }
                    }
                  }
                  if (!nearContent3 && !(grdpA && grdpA[x] != 0) &&
                      (thinGridA.empty() || thinGridA.ptr<uchar>(y - ySeam)[x] == 0)) {
                    float postSmp[3] = {(float)smpRow[3 * x] + ((float)p[3 * x] - (float)spOrig[3 * x]),
                                        (float)smpRow[3 * x + 1] + ((float)p[3 * x + 1] - (float)spOrig[3 * x + 1]),
                                        (float)smpRow[3 * x + 2] + ((float)p[3 * x + 2] - (float)spOrig[3 * x + 2])};
                    const float db = (float)bp[3 * x] - postSmp[0], dg = (float)bp[3 * x + 1] - postSmp[1], dr = (float)bp[3 * x + 2] - postSmp[2];
                    const float dPar = db * uVecA[0] + dg * uVecA[1] + dr * uVecA[2];
                    if (dPar > (float)noiseBias * 0.65f) {
                      const float dPerpSq = std::max(0.0f, db * db + dg * dg + dr * dr - dPar * dPar);
                      const float tau = std::max(5.0f, 0.34f * dPar + (float)noiseBias * 1.8f) * std::clamp(strengthScale, 0.75f, 1.40f);
                      if (dPerpSq <= tau * tau) {
                        const float remPar = std::min(dPar, std::min(12.0f, 0.34f * (float)md7[x] + (cpA[x] != 0 ? 3.0f : 1.5f)) * std::clamp(strengthScale, 0.70f, 1.45f));
                        for (int c = 0; c < 3; ++c) {
                          const float cur = (float)p[3 * x + c];
                          const float grain = (rawNoise >= 1) ? ((float)spOrig[3 * x + c] - (float)smpRow[3 * x + c]) : 0.0f;
                          p[3 * x + c] = (uchar)std::clamp((int)std::lround(std::clamp(postSmp[c] + remPar * uVecA[c] + grain, cur, std::max(cur, (float)bp[3 * x + c] + grain))), 0, 255);
                        }
                      }
                    }
                  }
                }
              }
              didStrip = true;
            }
          }
        }
      }
    }
  }

  // ---------------------------------------------------------------------------
  // Stage B: Multi-Pass General Sub-Pixel 2D Bravais Lattice Removal (v1, v2)
  // ---------------------------------------------------------------------------
  if (didStrip && ySeam < 24) return true;

  bool any2dCleaned = false;
  const int maxPasses = (didStrip || probeOnly) ? 1 : 3;
  for (int passIdx = 0; passIdx < maxPasses; ++passIdx) {
    if (passIdx > 0) {
      cv::cvtColor(img, gray, cv::COLOR_BGR2GRAY);
      prepareRowBgAndNoise(img, gray, &smooth, &localBg, &rawNoise, &noiseBias);
    }

    const cv::Mat s2Bgr = (didStrip && !topOrigBgr.empty()) ? topOrigBgr : img.clone();
    const cv::Mat s2Gray = (didStrip && !topOrigGray.empty()) ? topOrigGray : gray;
    const cv::Mat s2Smooth = (didStrip && !topOrigSmooth.empty()) ? topOrigSmooth : smooth;
    const cv::Mat s2Bg = (didStrip && !topOrigBg.empty()) ? topOrigBg : localBg;
    const int remH = s2Bgr.rows;
    const int applyH = didStrip ? remH : h;
    if (remH < 160 || applyH <= 0) break;

    cv::Mat rawSc2, ovRat2;
    std::vector<AcPeak> peaks2;
    int mlx2 = maxLX, mly2 = maxLY;
    bool ok2 = false;
    if (!didStrip && passIdx == 0) {
      rawSc2 = rawSc1;
      ovRat2 = ovRat1;
      peaks2 = peaks1;
      ok2 = hasPeaks1;
    } else {
      const int dw2 = std::min(w, 1600);
      const int dh2 = std::min(remH, 1400);
      const int ox2 = (w - dw2) / 2;
      const int oy2 = (remH - dh2) / 2;
      mlx2 = std::min((dw2 * 3) / 4, 1024);
      mly2 = std::min((dh2 * 3) / 4, 680);
      ok2 = computeAcPeaks(s2Smooth, s2Gray, s2Bg, noiseBias, ox2, oy2, dw2, dh2, mlx2, mly2,
                           minLag0, &rawSc2, &ovRat2, &peaks2);
    }
    if (!ok2 || peaks2.empty()) break;

    const float smax2 = peaks2.front().wScore;
    if (passIdx > 0 && smax2 < 0.165f) break;
    if (rawNoise >= 1 && smax2 < (userExplicit ? 0.095f : 0.14f)) break;
    std::vector<AcPeak> cleanPks;
    cleanPks.reserve(peaks2.size());
    for (const auto& p : peaks2) {
      bool shadowed = false;
      for (const auto& po : peaks2) {
        const int ddx = p.dx - po.dx, ddy = p.dy - po.dy;
        if (po.wScore > p.wScore * 1.35f && ddx * ddx + ddy * ddy <= 48 * 48) {
          shadowed = true;
          break;
        }
      }
      if (!shadowed) cleanPks.push_back(p);
    }

    auto evalRawNeighborhood = [&](double qx, double qy, int rad) -> float {
      const int ix0 = (int)std::lround(qx);
      const int iy0 = (int)std::lround(qy);
      float best = -1.0f;
      for (int ky = -rad; ky <= rad; ++ky) {
        for (int kx = -rad; kx <= rad; ++kx) {
          int ix = ix0 + kx;
          int iy = iy0 + ky;
          if (iy < 0) {
            ix = -ix;
            iy = -iy;
          }
          if (iy > mly2 || std::abs(ix) > mlx2 || ix * ix + iy * iy < minLag0 * minLag0) continue;
          const float* oRow = ovRat2.ptr<float>(iy);
          if (oRow[ix + mlx2] < 0.14f) continue;
          best = std::max(best, rawSc2.ptr<float>(iy)[ix + mlx2]);
        }
      }
      return best;
    };

    std::vector<AcPeak> cand2;
    for (const auto& p : cleanPks) {
      if (p.wScore >= std::max(minAcPeakScore, smax2 * 0.30f)) cand2.push_back(p);
    }

    struct BasisCand {
      double score = 0.0;
      double v1x = 0.0, v1y = 0.0;
      double v2x = 0.0, v2y = 0.0;
    };
    std::vector<BasisCand> bases;
    const float minHarmFloor = userExplicit ? 0.058f : 0.085f;
    auto tryPushBasis = [&](double x1, double y1, double x2, double y2) {
      const double det = std::fabs(x1 * y2 - y1 * x2);
      const double len1 = std::hypot(x1, y1), len2 = std::hypot(x2, y2);
      if (len1 < (double)minLag0 || len2 < (double)minLag0) return;
      const double minDetReq = (len1 < 48.0 || len2 < 48.0) ? 1024.0 : 4096.0;
      if (det < minDetReq || det > 450000.0 || det > 0.72 * (double)w * (double)remH) return;
      if (len1 > 1400.0 || len2 > 1400.0 || det < 0.20 * len1 * len2) return;

      const float s1 = std::max(0.0f, evalRawNeighborhood(x1, y1, 2));
      const float s2 = std::max(0.0f, evalRawNeighborhood(x2, y2, 2));
      if ((len1 < 48.0 || len2 < 48.0) && std::min(s1, s2) < (userExplicit ? 0.22f : 0.28f)) {
        return;
      }
      const float h1 = evalRawNeighborhood(x1 + x2, y1 + y2, 3);
      const float h2 = evalRawNeighborhood(x1 - x2, y1 - y2, 3);
      const float h3 = evalRawNeighborhood(2.0 * x1, 2.0 * y1, 3);
      const float h4 = evalRawNeighborhood(2.0 * x2, 2.0 * y2, 3);
      const float maxH = std::max({h1, h2, h3, h4});
      if (maxH < std::max(minHarmFloor, std::min(s1, s2) * (userExplicit ? 0.28f : 0.34f))) {
        return;
      }

      const double comb = ((double)s1 + (double)s2 + 0.5 * (double)maxH) /
                          (1.0 + 0.10 * std::log2(std::max(1.0, det / 8192.0)));
      for (auto& b : bases) {
        const double bdet = std::fabs(b.v1x * b.v2y - b.v1y * b.v2x);
        if (std::fabs(bdet - det) < det * 0.05 &&
            std::fabs(std::min(len1, len2) -
                      std::min(std::hypot(b.v1x, b.v1y), std::hypot(b.v2x, b.v2y))) < 6.0) {
          if (comb > b.score) b = {comb, x1, y1, x2, y2};
          return;
        }
      }
      bases.push_back({comb, x1, y1, x2, y2});
    };

    const float subPeakMin = std::max(userExplicit ? 0.11f : 0.14f, smax2 * 0.45f);
    for (size_t i = 0; i < cand2.size(); ++i) {
      for (size_t j = i + 1; j < cand2.size(); ++j) {
        double x1 = cand2[i].fx, y1 = cand2[i].fy;
        double x2 = cand2[j].fx, y2 = cand2[j].fy;
        for (int outer = 0; outer < 6; ++outer) {
          for (int it = 0; it < 12; ++it) {
            if (x2 * x2 + y2 * y2 < x1 * x1 + y1 * y1) {
              std::swap(x1, x2);
              std::swap(y1, y2);
            }
            const double l1 = x1 * x1 + y1 * y1;
            if (l1 < 1.0) break;
            const double k = std::round((x1 * x2 + y1 * y2) / l1);
            if (std::fabs(k) < 0.5) break;
            x2 -= k * x1;
            y2 -= k * y1;
          }
          tryPushBasis(x1, y1, x2, y2);

          const double subTests[6][4] = {
              {0.5 * (x1 + x2), 0.5 * (y1 + y2), x1, y1},
              {0.5 * (x1 - x2), 0.5 * (y1 - y2), x1, y1},
              {0.5 * x1, 0.5 * y1, x2, y2},
              {0.5 * x2, 0.5 * y2, x1, y1},
              {x1 / 3.0, y1 / 3.0, x2, y2},
              {x2 / 3.0, y2 / 3.0, x1, y1},
          };
          bool subdivided = false;
          for (const auto& st : subTests) {
            const double hx = st[0], hy = st[1], kx = st[2], ky = st[3];
            if (hx * hx + hy * hy < (double)(minLag0 * minLag0)) continue;
            if (std::fabs(hx * ky - hy * kx) < 1024.0) continue;
            if (evalRawNeighborhood(hx, hy, 3) < subPeakMin) continue;
            x1 = hx;
            y1 = hy;
            x2 = kx;
            y2 = ky;
            subdivided = true;
            break;
          }
          if (!subdivided) break;
        }
        tryPushBasis(x1, y1, x2, y2);
      }
    }
    std::sort(bases.begin(), bases.end(),
              [](const BasisCand& a, const BasisCand& b) { return a.score > b.score; });

    struct SelectedBasis2d {
      double energy = -1.0;
      double v1x = 0.0, v1y = 0.0, v2x = 0.0, v2y = 0.0, det = 0.0;
      double inv00 = 0.0, inv01 = 0.0, inv10 = 0.0, inv11 = 0.0;
      int minFx = 0, minFy = 0, tw = 0, th = 0;
      double xc = 0.0, yc = 0.0;
      std::vector<uint8_t> slotCnt;
      cv::Mat core2d;
    } bestB;

    const cv::Mat& sampleSrc = (rawNoise >= 1) ? s2Smooth : s2Bgr;
    const size_t maxTry = std::min<size_t>(probeOnly ? 4 : 6, bases.size());
    std::vector<SelectedBasis2d> candBases(maxTry);
    std::vector<uint8_t> candProbeHit(maxTry, 0);
    cv::parallel_for_(cv::Range(0, (int)maxTry), [&](const cv::Range& bRange) {
      for (int biInt = bRange.start; biInt < bRange.end; ++biInt) {
      const size_t bi = (size_t)biInt;
      double v1x = bases[bi].v1x, v1y = bases[bi].v1y;
      double v2x = bases[bi].v2x, v2y = bases[bi].v2y;
      double det = v1x * v2y - v1y * v2x;
      if (std::fabs(det) < 1024.0) continue;

      const double inv00_0 = v2y / det, inv01_0 = -v2x / det;
      const double inv10_0 = -v1y / det, inv11_0 = v1x / det;
      double s11 = 0.0, s12 = 0.0, s22 = 0.0;
      double bx1 = 0.0, by1 = 0.0, bx2 = 0.0, by2 = 0.0;
      int inliers = 0;
      for (const auto& pk : cleanPks) {
        for (int sgn = 1; sgn >= -1; sgn -= 2) {
          const double px = sgn * pk.fx, py = sgn * pk.fy;
          const double a = inv00_0 * px + inv01_0 * py;
          const double b = inv10_0 * px + inv11_0 * py;
          const int n1 = editor_detail::fastRound(a);
          const int n2 = editor_detail::fastRound(b);
          if ((n1 == 0 && n2 == 0) || std::abs(n1) > 4 || std::abs(n2) > 4) continue;
          const double ex = n1 * v1x + n2 * v2x;
          const double ey = n1 * v1y + n2 * v2y;
          if (std::hypot(ex - px, ey - py) <= 4.0) {
            const double wt = (double)pk.wScore * (double)pk.wScore;
            s11 += wt * n1 * n1;
            s12 += wt * n1 * n2;
            s22 += wt * n2 * n2;
            bx1 += wt * n1 * px;
            by1 += wt * n1 * py;
            bx2 += wt * n2 * px;
            by2 += wt * n2 * py;
            ++inliers;
            break;
          }
        }
      }
      const double lsDet = s11 * s22 - s12 * s12;
      if (inliers >= 3 && std::fabs(lsDet) > 1e-6) {
        v1x = (s22 * bx1 - s12 * bx2) / lsDet;
        v1y = (s22 * by1 - s12 * by2) / lsDet;
        v2x = (-s12 * bx1 + s11 * bx2) / lsDet;
        v2y = (-s12 * by1 + s11 * by2) / lsDet;
      }
      det = v1x * v2y - v1y * v2x;
      if (std::fabs(det) < 1024.0 || std::fabs(det) > 500000.0) continue;

      const double inv00 = v2y / det, inv01 = -v2x / det;
      const double inv10 = -v1y / det, inv11 = v1x / det;

      const int halfW = (int)std::ceil(0.5 * (std::fabs(v1x) + std::fabs(v2x))) + 2;
      const int halfH = (int)std::ceil(0.5 * (std::fabs(v1y) + std::fabs(v2y))) + 2;
      const int pad = 4;
      const int minFx = -halfW - pad;
      const int minFy = -halfH - pad;
      const int tw = 2 * (halfW + pad) + 1;
      const int th = 2 * (halfH + pad) + 1;
      if (tw <= 16 || th <= 16 || tw > 2200 || th > 2200 || (int64_t)tw * th > 1600000) continue;
      const int detSz = tw * th;

      const double xc = (double)w * 0.5;
      const double yc = (double)remH * 0.5;

      std::vector<uint8_t> slotCnt((size_t)detSz, 0);
      cv::Mat bufD(detSz, 16, CV_8U);

      const int sampleStepY = (remH > 2400) ? 2 : 1;
      for (int pass = 0; pass < sampleStepY; ++pass) {
        for (int y = pass; y < remH; y += sampleStepY) {
          const double dyc = (double)y - yc;
          double a = inv00 * (0.0 - xc) + inv01 * dyc;
          double b = inv10 * (0.0 - xc) + inv11 * dyc;
          const uchar* p = sampleSrc.ptr<uchar>(y);
          const uchar* bp = s2Bg.ptr<uchar>(y);
          const uchar* gp = s2Gray.ptr<uchar>(y);
          const uchar* gdp = (y < guard.rows) ? guard.ptr<uchar>(y) : nullptr;
          for (int x = 0; x < w; ++x, a += inv00, b += inv10) {
            if ((gdp && gdp[x] != 0) || gp[x] < sampleInkThr) continue;
            const int bgLum = ((int)bp[3 * x] + (int)bp[3 * x + 1] * 2 + (int)bp[3 * x + 2]) >> 2;
            if (bgLum < 155) continue;
            const double n1 = std::floor(a + 0.5);
            const double n2 = std::floor(b + 0.5);
            const int fx = editor_detail::fastRound(((double)x - xc) - n1 * v1x - n2 * v2x);
            const int fy = editor_detail::fastRound(dyc - n1 * v1y - n2 * v2y);
            const int ux = fx - minFx;
            const int uy = fy - minFy;
            if ((unsigned)ux >= (unsigned)tw || (unsigned)uy >= (unsigned)th) continue;
            const int idx = uy * tw + ux;
            const uint8_t sc = slotCnt[(size_t)idx];
            if (sc >= 16) continue;
            const int d0 = std::max(0, (int)bp[3 * x] - (int)p[3 * x]);
            const int d1 = std::max(0, (int)bp[3 * x + 1] - (int)p[3 * x + 1]);
            const int d2 = std::max(0, (int)bp[3 * x + 2] - (int)p[3 * x + 2]);
            bufD.ptr<uchar>(idx)[sc] = (uchar)std::max({d0, d1, d2});
            slotCnt[(size_t)idx] = (uint8_t)(sc + 1);
          }
        }
      }

      cv::Mat maxQ25Mat = cv::Mat::zeros(th, tw, CV_8U);
      cv::Mat core2d = cv::Mat::zeros(th, tw, CV_8U);
      uchar cMx[16];
      for (int uy = 0; uy < th; ++uy) {
        uchar* pm25 = maxQ25Mat.ptr<uchar>(uy);
        uchar* pCore = core2d.ptr<uchar>(uy);
        for (int ux = 0; ux < tw; ++ux) {
          const int idx = uy * tw + ux;
          const int cnt = (int)slotCnt[(size_t)idx];
          if (cnt < 2) continue;
          const uchar* dp = bufD.ptr<uchar>(idx);
          std::memcpy(cMx, dp, (size_t)cnt);
          std::sort(cMx, cMx + cnt);
          const int qIdx = (cnt >= 4) ? (cnt / 4) : 0;
          const int dmxQ = cMx[qIdx];
          pm25[ux] = (uchar)dmxQ;

          int minReq = 4;
          if (rawNoise == 0 && noiseBias == 0) {
            minReq = (passIdx > 0) ? 4 : ((cnt <= 2) ? 4 : 2);
          } else {
            minReq = std::max(5, noiseBias * 2 + (userExplicit ? 2 : 3));
            if (cnt == 2) minReq += 4;
          }
          if (dmxQ >= minReq && dmxQ <= 165) {
            pCore[ux] = 255;
          }
        }
      }

      for (int uy = 0; uy < th; ++uy) {
        uchar* pCore = core2d.ptr<uchar>(uy);
        int rNz = 0, rVal = 0;
        for (int ux = 0; ux < tw; ++ux) {
          if (slotCnt[(size_t)(uy * tw + ux)] >= 2) ++rVal;
          if (pCore[ux] != 0) ++rNz;
        }
        if (rVal >= 24 && rNz * 100 >= rVal * 94) std::fill(pCore, pCore + tw, (uchar)0);
      }
      for (int ux = 0; ux < tw; ++ux) {
        int cNz = 0, cVal = 0;
        for (int uy = 0; uy < th; ++uy) {
          if (slotCnt[(size_t)(uy * tw + ux)] >= 2) ++cVal;
          if (core2d.at<uchar>(uy, ux) != 0) ++cNz;
        }
        if (cVal >= 24 && cNz * 100 >= cVal * 94) {
          for (int uy = 0; uy < th; ++uy) core2d.at<uchar>(uy, ux) = 0;
        }
      }

      double sumCoreDelta = 0.0;
      size_t coreCount = 0;
      int maxCoreD2 = 0;
      for (int uy = 0; uy < th; ++uy) {
        const uchar* pCore = core2d.ptr<uchar>(uy);
        const uchar* pm25 = maxQ25Mat.ptr<uchar>(uy);
        for (int ux = 0; ux < tw; ++ux) {
          if (pCore[ux] == 0) continue;
          const int mAll = (int)pm25[ux];
          sumCoreDelta += (double)mAll;
          ++coreCount;
          maxCoreD2 = std::max(maxCoreD2, mAll);
        }
      }
      int minPeakD2 = (rawNoise == 0 && noiseBias == 0)
                          ? 4
                          : std::max(userExplicit ? 8 : 10, noiseBias * 3 + (userExplicit ? 4 : 6));
      if (passIdx > 0) minPeakD2 = std::max(minPeakD2, 8);
      const size_t minCoreCount =
          (rawNoise >= 1) ? (userExplicit ? 48 : 70) : ((std::fabs(det) < 8000.0) ? 14 : 24);
      if (coreCount < minCoreCount || maxCoreD2 < minPeakD2 ||
          (double)coreCount > 0.44 * std::fabs(det)) {
        continue;
      }

      // Guard against clean low-DPI tables whose own repeating 7-9px anti-aliased gray
      // numeric glyphs (e.g. "100%", ".984" at regular row/column pitch) form a spurious
      // 2D lattice when unattended (!userExplicit). Genuine tiled watermarks always have
      // connected pattern components taller than 9px or multi-pixel stroke interiors.
      if (!userExplicit) {
        cv::Mat er2;
        cv::erode(core2d, er2, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(2, 2)));
        const double er2Frac = (double)cv::countNonZero(er2) / (double)std::max<size_t>(1, coreCount);
        if (er2Frac < 0.35) {
          cv::Mat ccLbl, ccStats, ccCen;
          const int ncc = cv::connectedComponentsWithStats(core2d, ccLbl, ccStats, ccCen, 8, CV_32S);
          int maxCcH = 0;
          for (int ci = 1; ci < ncc; ++ci) {
            maxCcH = std::max(maxCcH, ccStats.at<int>(ci, cv::CC_STAT_HEIGHT));
          }
          if (maxCcH <= 9) continue;
        }
      }

      {
        int xSectorHits[6] = {0, 0, 0, 0, 0, 0};
        int ySectorHits[6] = {0, 0, 0, 0, 0, 0};
        int predTot = 0, predHit = 0;
        const int vStep = 2;
        const int hitThr = (rawNoise == 0 && noiseBias == 0) ? 2 : std::max(4, noiseBias * 2 + 1);
        for (int y = 0; y < remH; y += vStep) {
          const double dyc = (double)y - yc;
          double a = inv00 * (0.0 - xc) + inv01 * dyc;
          double b = inv10 * (0.0 - xc) + inv11 * dyc;
          const uchar* p = sampleSrc.ptr<uchar>(y);
          const uchar* bp = s2Bg.ptr<uchar>(y);
          const uchar* gp = s2Gray.ptr<uchar>(y);
          const uchar* gdp = (y < guardDil3.rows) ? guardDil3.ptr<uchar>(y) : nullptr;
          const int sy = std::min(5, (y * 6) / remH);
          for (int x = 0; x < w; x += vStep, a += inv00 * vStep, b += inv10 * vStep) {
            if ((gdp && gdp[x] != 0) || gp[x] < verifyInkThr) continue;
            const int bgLum = ((int)bp[3 * x] + (int)bp[3 * x + 1] * 2 + (int)bp[3 * x + 2]) >> 2;
            if (bgLum < 155) continue;
            const double n1 = std::floor(a + 0.5);
            const double n2 = std::floor(b + 0.5);
            const int ux = editor_detail::fastRound(((double)x - xc) - n1 * v1x - n2 * v2x) - minFx;
            const int uy = editor_detail::fastRound(dyc - n1 * v1y - n2 * v2y) - minFy;
            if ((unsigned)ux >= (unsigned)tw || (unsigned)uy >= (unsigned)th) continue;
            if (core2d.at<uchar>(uy, ux) == 0) continue;
            ++predTot;
            const int actD = std::max({std::max(0, (int)bp[3 * x] - (int)p[3 * x]),
                                       std::max(0, (int)bp[3 * x + 1] - (int)p[3 * x + 1]),
                                       std::max(0, (int)bp[3 * x + 2] - (int)p[3 * x + 2])});
            if (actD >= hitThr) {
              ++predHit;
              ++xSectorHits[std::min(5, (x * 6) / w)];
              ++ySectorHits[sy];
            }
          }
        }
        int activeX = 0, activeY = 0;
        for (int s = 0; s < 6; ++s) {
          if (xSectorHits[s] >= 3) ++activeX;
          if (ySectorHits[s] >= 3) ++activeY;
        }
        const double minHitRate = (userExplicit && passIdx == 0) ? 0.40 : 0.48;
        const int minActiveSec = (userExplicit && passIdx == 0) ? 2 : 3;
        if (predTot < 20 || (double)predHit / (double)predTot < minHitRate ||
            activeX < minActiveSec || activeY < minActiveSec) {
          continue;
        }
        if (probeOnly) {
          candProbeHit[bi] = 1;
          continue;
        }

        const double hitRate = (double)predHit / (double)predTot;
        const double energy =
            (sumCoreDelta / std::fabs(det)) * hitRate * std::sqrt(hitRate) /
            (1.0 + 0.08 * std::log2(std::max(1.0, std::fabs(det) / 8192.0)));
        auto& cb = candBases[bi];
        cb.energy = energy;
        cb.v1x = v1x;
        cb.v1y = v1y;
        cb.v2x = v2x;
        cb.v2y = v2y;
        cb.det = det;
        cb.inv00 = inv00;
        cb.inv01 = inv01;
        cb.inv10 = inv10;
        cb.inv11 = inv11;
        cb.minFx = minFx;
        cb.minFy = minFy;
        cb.tw = tw;
        cb.th = th;
        cb.xc = xc;
        cb.yc = yc;
        cb.slotCnt = std::move(slotCnt);
        cb.core2d = core2d;
      }
      }
    });
    if (probeOnly) {
      for (uint8_t hFlag : candProbeHit) {
        if (hFlag) return true;
      }
    }
    for (size_t bi = 0; bi < maxTry; ++bi) {
      if (candBases[bi].energy > bestB.energy) {
        bestB = std::move(candBases[bi]);
      }
    }
    if (bestB.energy <= 0.0) break;

    {
      const double v1x = bestB.v1x, v1y = bestB.v1y;
      const double v2x = bestB.v2x, v2y = bestB.v2y;
      const double inv00 = bestB.inv00, inv01 = bestB.inv01;
      const double inv10 = bestB.inv10, inv11 = bestB.inv11;
      const int minFx = bestB.minFx, minFy = bestB.minFy;
      const int tw = bestB.tw, th = bestB.th;
      const double xc = bestB.xc, yc = bestB.yc;
      const auto& initSlotCnt = bestB.slotCnt;
      cv::Mat core2d = bestB.core2d;

      // Wrap peripheral Wigner-Seitz boundary cells of core2d first so footprint dilation &
      // bilinear template sampling stay continuous right across unit-cell edges.
      for (int uy = 0; uy < th; ++uy) {
        const double fy = (double)(uy + minFy);
        uchar* pCore = core2d.ptr<uchar>(uy);
        for (int ux = 0; ux < tw; ++ux) {
          if (initSlotCnt[(size_t)(uy * tw + ux)] >= 2) continue;
          const double fx = (double)(ux + minFx);
          const double a = inv00 * fx + inv01 * fy;
          const double b = inv10 * fx + inv11 * fy;
          const double n1 = std::floor(a + 0.5);
          const double n2 = std::floor(b + 0.5);
          if (n1 == 0.0 && n2 == 0.0) continue;
          const int wx = (int)std::lround(fx - n1 * v1x - n2 * v2x) - minFx;
          const int wy = (int)std::lround(fy - n1 * v1y - n2 * v2y) - minFy;
          if ((unsigned)wx < (unsigned)tw && (unsigned)wy < (unsigned)th &&
              initSlotCnt[(size_t)(wy * tw + wx)] >= 2) {
            pCore[ux] = core2d.at<uchar>(wy, wx);
          }
        }
      }

      cv::Mat ring3, ring5, ring7;
      cv::dilate(core2d, ring3, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
      cv::dilate(core2d, ring5, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(5, 5)));
      cv::dilate(core2d, ring7, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(7, 7)));

      // Build exact row-interpolated untinted cell background across the verified periodic
      // footprint (ring3) so wide/skewed watermark glyphs (e.g. 60-110px strokes) never suffer
      // MORPH_CLOSE(45,1) center-sagging while zebra rows suffer zero vertical bleed.
      cv::Mat wmFootprint = cv::Mat::zeros(applyH, w, CV_8U);
      cv::parallel_for_(cv::Range(0, applyH), [&](const cv::Range& range) {
        for (int y = range.start; y < range.end; ++y) {
          const double dyc = (double)y - yc;
          double a = inv00 * (0.0 - xc) + inv01 * dyc;
          double b = inv10 * (0.0 - xc) + inv11 * dyc;
          const uchar* grdp = (y < guard.rows) ? guard.ptr<uchar>(y) : nullptr;
          uchar* fp = wmFootprint.ptr<uchar>(y);
          for (int x = 0; x < w; ++x, a += inv00, b += inv10) {
            if (grdp && grdp[x] != 0) continue;
            const double n1 = std::floor(a + 0.5);
            const double n2 = std::floor(b + 0.5);
            const int ux = editor_detail::fastRound(((double)x - xc) - n1 * v1x - n2 * v2x) - minFx;
            const int uy = editor_detail::fastRound(dyc - n1 * v1y - n2 * v2y) - minFy;
            if ((unsigned)ux < (unsigned)tw && (unsigned)uy < (unsigned)th &&
                ring3.at<uchar>(uy, ux) != 0) {
              fp[x] = 255;
            }
          }
        }
      });
      const cv::Mat s2BgSub = s2Bg(cv::Rect(0, 0, w, applyH));
      cv::Mat cleanRowBg = interpolateMaskedRowBg(s2BgSub, s2Gray(cv::Rect(0, 0, w, applyH)), wmFootprint, cv::Rect(0, 0, w, applyH), 165);
      cv::max(cleanRowBg, s2BgSub, cleanRowBg);

      // Re-accumulate unbiased median (q50) dark attenuation & periodic bright emboss ("19_dual")
      // against sag-free `cleanRowBg` for the winning lattice basis.
      const int detSz = tw * th;
      std::vector<uint8_t> slotCnt((size_t)detSz, 0);
      cv::Mat bufD(detSz, 16 * 3, CV_8U);
      cv::Mat bufBr(detSz, 16, CV_8U);
      cv::Mat bufBg(detSz, 16 * 3, CV_8U);
      const int sampleH2 = std::min(remH, applyH);
      const int sampleStepY2 = (sampleH2 > 2400) ? 2 : 1;
      for (int pass = 0; pass < sampleStepY2; ++pass) {
        for (int y = pass; y < sampleH2; y += sampleStepY2) {
          const double dyc = (double)y - yc;
          double a = inv00 * (0.0 - xc) + inv01 * dyc;
          double b = inv10 * (0.0 - xc) + inv11 * dyc;
          const uchar* p = sampleSrc.ptr<uchar>(y);
          const uchar* bp = cleanRowBg.ptr<uchar>(y);
          const uchar* gp = s2Gray.ptr<uchar>(y);
          const uchar* gdp = (y < guard.rows) ? guard.ptr<uchar>(y) : nullptr;
          for (int x = 0; x < w; ++x, a += inv00, b += inv10) {
            if ((gdp && gdp[x] != 0) || gp[x] < std::max(108, sampleInkThr)) continue;
            const int bgLum = ((int)bp[3 * x] + (int)bp[3 * x + 1] * 2 + (int)bp[3 * x + 2]) >> 2;
            if (bgLum < 150) continue;
            const double n1 = std::floor(a + 0.5);
            const double n2 = std::floor(b + 0.5);
            const int ux = editor_detail::fastRound(((double)x - xc) - n1 * v1x - n2 * v2x) - minFx;
            const int uy = editor_detail::fastRound(dyc - n1 * v1y - n2 * v2y) - minFy;
            if ((unsigned)ux >= (unsigned)tw || (unsigned)uy >= (unsigned)th) continue;
            const int idx = uy * tw + ux;
            const uint8_t sc = slotCnt[(size_t)idx];
            if (sc >= 16) continue;
            uchar* dp = bufD.ptr<uchar>(idx) + (int)sc * 3;
            uchar* bgp = bufBg.ptr<uchar>(idx) + (int)sc * 3;
            dp[0] = (uchar)std::max(0, (int)bp[3 * x] - (int)p[3 * x]);
            dp[1] = (uchar)std::max(0, (int)bp[3 * x + 1] - (int)p[3 * x + 1]);
            dp[2] = (uchar)std::max(0, (int)bp[3 * x + 2] - (int)p[3 * x + 2]);
            const int brEx = std::max({0, (int)p[3 * x] - (int)bp[3 * x],
                                       (int)p[3 * x + 1] - (int)bp[3 * x + 1],
                                       (int)p[3 * x + 2] - (int)bp[3 * x + 2]});
            bufBr.ptr<uchar>(idx)[sc] = (uchar)std::min(255, brEx);
            bgp[0] = bp[3 * x];
            bgp[1] = bp[3 * x + 1];
            bgp[2] = bp[3 * x + 2];
            slotCnt[(size_t)idx] = (uint8_t)(sc + 1);
          }
        }
      }

      cv::Mat q50Mat = cv::Mat::zeros(th, tw, CV_8UC3);
      cv::Mat maxQ50Mat = cv::Mat::zeros(th, tw, CV_8U);
      cv::Mat bgMedMat(th, tw, CV_8UC3, cv::Scalar(255, 255, 255));
      cv::Mat brightT255 = cv::Mat::zeros(th, tw, CV_8U);
      cv::Mat brightCore = cv::Mat::zeros(th, tw, CV_8U);
      std::vector<int> coreMaxVec, coreSingleChVec;
      std::vector<int> coreChVec[3];
      coreMaxVec.reserve(2048);
      coreSingleChVec.reserve(2048);
      for (int c = 0; c < 3; ++c) coreChVec[c].reserve(2048);

      const int minBrightReq = (rawNoise == 0 && noiseBias == 0) ? 3 : std::max(5, noiseBias * 2 + 3);
      int brightCoreCount = 0;
      std::vector<int> rowBrightCnt((size_t)th, 0);
      cv::parallel_for_(cv::Range(0, th), [&](const cv::Range& range) {
        uchar cB[16], cG[16], cR[16], cMx[16], cBr[16], mB[16], mG[16], mR[16];
        for (int uy = range.start; uy < range.end; ++uy) {
          uchar* p50 = q50Mat.ptr<uchar>(uy);
          uchar* pm50 = maxQ50Mat.ptr<uchar>(uy);
          uchar* pBg = bgMedMat.ptr<uchar>(uy);
          uchar* pBrT = brightT255.ptr<uchar>(uy);
          uchar* pBrC = brightCore.ptr<uchar>(uy);
          int rBright = 0;
          for (int ux = 0; ux < tw; ++ux) {
            const int idx = uy * tw + ux;
            const int cnt = (int)slotCnt[(size_t)idx];
            if (cnt < 2) continue;
            const uchar* dp = bufD.ptr<uchar>(idx);
            const uchar* brp = bufBr.ptr<uchar>(idx);
            const uchar* bgp = bufBg.ptr<uchar>(idx);
            for (int s = 0; s < cnt; ++s) {
              cB[s] = dp[3 * s];
              cG[s] = dp[3 * s + 1];
              cR[s] = dp[3 * s + 2];
              cMx[s] = std::max({cB[s], cG[s], cR[s]});
              cBr[s] = brp[s];
              mB[s] = bgp[3 * s];
              mG[s] = bgp[3 * s + 1];
              mR[s] = bgp[3 * s + 2];
            }
            std::sort(cB, cB + cnt);
            std::sort(cG, cG + cnt);
            std::sort(cR, cR + cnt);
            std::sort(cMx, cMx + cnt);
            std::sort(cBr, cBr + cnt);

            int nonInkCnt = 0;
            while (nonInkCnt < cnt && cMx[nonInkCnt] <= 160) ++nonInkCnt;
            const int useCnt = (nonInkCnt >= 2) ? nonInkCnt : cnt;
            const int q50 = useCnt / 2;
            p50[3 * ux] = cB[q50];
            p50[3 * ux + 1] = cG[q50];
            p50[3 * ux + 2] = cR[q50];
            pm50[ux] = cMx[q50];

            const int qBr25 = (cnt >= 4) ? (cnt / 4) : 0;
            if (cBr[qBr25] >= minBrightReq && cBr[qBr25] <= 130) {
              pBrC[ux] = 255;
              pBrT[ux] = cBr[cnt / 2];
              ++rBright;
            }

            const int mid = cnt / 2;
            std::nth_element(mB, mB + mid, mB + cnt);
            std::nth_element(mG, mG + mid, mG + cnt);
            std::nth_element(mR, mR + mid, mR + cnt);
            pBg[3 * ux] = mB[mid];
            pBg[3 * ux + 1] = mG[mid];
            pBg[3 * ux + 2] = mR[mid];
          }
          rowBrightCnt[(size_t)uy] = rBright;
        }
      });
      for (int uy = 0; uy < th; ++uy) {
        brightCoreCount += rowBrightCnt[(size_t)uy];
        const uchar* pCore = core2d.ptr<uchar>(uy);
        const uchar* p50 = q50Mat.ptr<uchar>(uy);
        const uchar* pm50 = maxQ50Mat.ptr<uchar>(uy);
        for (int ux = 0; ux < tw; ++ux) {
          if (slotCnt[(size_t)(uy * tw + ux)] >= 2 && pCore[ux] != 0) {
            coreMaxVec.push_back((int)pm50[ux]);
            coreSingleChVec.push_back(
                std::max({(int)p50[3 * ux], (int)p50[3 * ux + 1], (int)p50[3 * ux + 2]}));
            coreChVec[0].push_back((int)p50[3 * ux]);
            coreChVec[1].push_back((int)p50[3 * ux + 1]);
            coreChVec[2].push_back((int)p50[3 * ux + 2]);
          }
        }
      }
      if (coreMaxVec.empty()) break;

      const bool hasBrightEmboss =
          (brightCoreCount >= 12 && (double)brightCoreCount <= 0.25 * std::fabs(bestB.det));

      const size_t midCore = coreMaxVec.size() / 2;
      const size_t p90Core = (coreMaxVec.size() * 90) / 100;
      std::nth_element(coreMaxVec.begin(), coreMaxVec.begin() + (std::ptrdiff_t)midCore,
                       coreMaxVec.end());
      const int medMaxAll = coreMaxVec[midCore];
      std::nth_element(coreMaxVec.begin(), coreMaxVec.begin() + (std::ptrdiff_t)p90Core,
                       coreMaxVec.end());
      const float peakMaxD255 = std::max(4.0f, (float)coreMaxVec[p90Core]);

      std::nth_element(coreSingleChVec.begin(), coreSingleChVec.begin() + (std::ptrdiff_t)midCore,
                       coreSingleChVec.end());
      const int medMaxSingle = coreSingleChVec[midCore];
      const bool isGradientHue = (medMaxAll >= 8 && (float)medMaxAll > 1.28f * (float)medMaxSingle);

      float peakCh255[3] = {0.0f, 0.0f, 0.0f};
      for (int c = 0; c < 3; ++c) {
        std::nth_element(coreChVec[c].begin(), coreChVec[c].begin() + (std::ptrdiff_t)p90Core,
                         coreChVec[c].end());
        peakCh255[c] = (float)coreChVec[c][p90Core];
      }
      const float uNorm2 = std::max(
          1e-3f, std::sqrt(peakCh255[0] * peakCh255[0] + peakCh255[1] * peakCh255[1] +
                           peakCh255[2] * peakCh255[2]));
      const float uGlobal2[3] = {peakCh255[0] / uNorm2, peakCh255[1] / uNorm2,
                                 peakCh255[2] / uNorm2};

      float cWm2[3] = {cWmGlobal[0], cWmGlobal[1], cWmGlobal[2]};
      float inkFloor2[3] = {inkFloorGlobal[0], inkFloorGlobal[1], inkFloorGlobal[2]};
      float maxDInk2 = maxDInkGlobal, alphaPk2 = alphaPkGlobal;
      if (!didStrip && !isGradientHue) {
        const int probeH = std::min(remH, 1600);
        const cv::Mat probeCoreInk =
            buildCoreInkMask(s2Gray(cv::Rect(0, 0, w, probeH)));
        std::vector<uchar> darkIn2[3], darkOut2[3];
        for (int c = 0; c < 3; ++c) {
          darkIn2[c].reserve(2048);
          darkOut2[c].reserve(8192);
        }
        for (int y = 0; y < probeH; ++y) {
          const double dyc = (double)y - yc;
          double a = inv00 * (0.0 - xc) + inv01 * dyc;
          double b = inv10 * (0.0 - xc) + inv11 * dyc;
          const uchar* cip = probeCoreInk.ptr<uchar>(y);
          const uchar* gp = s2Gray.ptr<uchar>(y);
          const uchar* ip = s2Bgr.ptr<uchar>(y);
          for (int x = 0; x < w; ++x, a += inv00, b += inv10) {
            if (cip[x] == 0) continue;
            const double n1 = std::floor(a + 0.5);
            const double n2 = std::floor(b + 0.5);
            const int ux = (int)std::lround(((double)x - xc) - n1 * v1x - n2 * v2x) - minFx;
            const int uy = (int)std::lround(dyc - n1 * v1y - n2 * v2y) - minFy;
            if ((unsigned)ux >= (unsigned)tw || (unsigned)uy >= (unsigned)th) continue;
            if (core2d.at<uchar>(uy, ux) != 0 && (int)maxQ50Mat.at<uchar>(uy, ux) >= medMaxAll &&
                gp[x] < 108) {
              for (int c = 0; c < 3; ++c) darkIn2[c].push_back(ip[3 * x + c]);
            } else if (ring7.at<uchar>(uy, ux) == 0 && gp[x] < 55 && darkOut2[0].size() < 8192) {
              for (int c = 0; c < 3; ++c) darkOut2[c].push_back(ip[3 * x + c]);
            }
          }
        }
        estimateWatermarkPaint2Pt(darkIn2, darkOut2, peakCh255, cWm2, inkFloor2, &maxDInk2,
                                  &alphaPk2);
      } else if (isGradientHue) {
        cWm2[0] = cWm2[1] = cWm2[2] = 0.0f;
        maxDInk2 = 0.0f;
        alphaPk2 = 0.0f;
      }

      // Build continuous template across ring3 (core2d + 1px AA border) so sub-pixel bilinear
      // interpolation reconstructs exact fractional-shifted stroke edges without step drop-off.
      cv::Mat tmpl255 = cv::Mat::zeros(th, tw, CV_8UC3);
      cv::Mat maxTmpl255 = cv::Mat::zeros(th, tw, CV_8U);
      for (int uy = 0; uy < th; ++uy) {
        const uchar* r3 = ring3.ptr<uchar>(uy);
        const uchar* p50 = q50Mat.ptr<uchar>(uy);
        const uchar* pm50 = maxQ50Mat.ptr<uchar>(uy);
        const uchar* pBg = bgMedMat.ptr<uchar>(uy);
        uchar* dt = tmpl255.ptr<uchar>(uy);
        uchar* dmt = maxTmpl255.ptr<uchar>(uy);
        for (int ux = 0; ux < tw; ++ux) {
          if (slotCnt[(size_t)(uy * tw + ux)] < 2 || r3[ux] == 0) continue;
          const float bgMax =
              (float)std::max({(int)pBg[3 * ux], (int)pBg[3 * ux + 1], (int)pBg[3 * ux + 2]});
          const float scMax = 255.0f / std::max(30.0f, bgMax);
          dmt[ux] = (uchar)std::clamp((int)std::lround((float)pm50[ux] * scMax), 0, 180);
          for (int c = 0; c < 3; ++c) {
            const float sc =
                (255.0f - cWm2[c]) / std::max(30.0f, (float)pBg[3 * ux + c] - cWm2[c]);
            dt[3 * ux + c] =
                (uchar)std::clamp((int)std::lround((float)p50[3 * ux + c] * sc), 0, 180);
          }
        }
      }

      // Periodic wrap for unfilled peripheral cells of tmpl255, maxTmpl255, and brightT255.
      for (int uy = 0; uy < th; ++uy) {
        const double fy = (double)(uy + minFy);
        uchar* dt = tmpl255.ptr<uchar>(uy);
        uchar* dmt = maxTmpl255.ptr<uchar>(uy);
        uchar* pBrT = brightT255.ptr<uchar>(uy);
        uchar* pBrC = brightCore.ptr<uchar>(uy);
        for (int ux = 0; ux < tw; ++ux) {
          if (slotCnt[(size_t)(uy * tw + ux)] >= 2) continue;
          const double fx = (double)(ux + minFx);
          const double a = inv00 * fx + inv01 * fy;
          const double b = inv10 * fx + inv11 * fy;
          const double n1 = std::floor(a + 0.5);
          const double n2 = std::floor(b + 0.5);
          if (n1 == 0.0 && n2 == 0.0) continue;
          const int wx = (int)std::lround(fx - n1 * v1x - n2 * v2x) - minFx;
          const int wy = (int)std::lround(fy - n1 * v1y - n2 * v2y) - minFy;
          if ((unsigned)wx < (unsigned)tw && (unsigned)wy < (unsigned)th &&
              slotCnt[(size_t)(wy * tw + wx)] >= 2) {
            dmt[ux] = maxTmpl255.at<uchar>(wy, wx);
            pBrT[ux] = brightT255.at<uchar>(wy, wx);
            pBrC[ux] = brightCore.at<uchar>(wy, wx);
            const uchar* stP = tmpl255.ptr<uchar>(wy) + 3 * wx;
            dt[3 * ux] = stP[0];
            dt[3 * ux + 1] = stP[1];
            dt[3 * ux + 2] = stP[2];
          }
        }
      }

      cv::Mat dil3Tmpl255, dil5MaxT255, dil7MaxT255, brightRing5, brightDil3;
      cv::dilate(tmpl255, dil3Tmpl255, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
      const cv::Mat thinGridB = buildThinGridLineGuard(s2Gray(cv::Rect(0, 0, w, applyH)), cleanRowBg);
      cv::dilate(maxTmpl255, dil5MaxT255,
                 cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(5, 5)));
      cv::dilate(maxTmpl255, dil7MaxT255,
                 cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(7, 7)));
      if (hasBrightEmboss) {
        cv::dilate(brightCore, brightRing5,
                   cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(5, 5)));
        cv::dilate(brightT255, brightDil3,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
      }

      cv::Mat nearDarkInk3 = cv::Mat::zeros(applyH, w, CV_8U);
      for (int y = 0; y < applyH; ++y) {
        const uchar* gp = s2Gray.ptr<uchar>(y);
        uchar* dp = nearDarkInk3.ptr<uchar>(y);
        for (int x = 0; x < w; ++x) {
          if (gp[x] < nearInkThr) dp[x] = 255;
        }
      }
      cv::dilate(nearDarkInk3, nearDarkInk3,
                 cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));

      constexpr int kGridN = 12;
      cv::Mat gradRatioField;
      if (isGradientHue) {
        cv::Mat gridSum = cv::Mat::zeros(kGridN, kGridN, CV_32FC3);
        cv::Mat gridWt = cv::Mat::zeros(kGridN, kGridN, CV_32F);
        for (int y = 0; y < applyH; y += 2) {
          const double dyc = (double)y - yc;
          double a = inv00 * (0.0 - xc) + inv01 * dyc;
          double b = inv10 * (0.0 - xc) + inv11 * dyc;
          const uchar* sp = sampleSrc.ptr<uchar>(y);
          const uchar* bp = cleanRowBg.ptr<uchar>(y);
          const uchar* dgp = nearDarkInk3.ptr<uchar>(y);
          const int gy = std::min(kGridN - 1, (y * kGridN) / applyH);
          for (int x = 0; x < w; x += 2, a += inv00 * 2.0, b += inv10 * 2.0) {
            if (dgp[x] != 0) continue;
            const double n1 = std::floor(a + 0.5);
            const double n2 = std::floor(b + 0.5);
            const int ux = (int)std::lround(((double)x - xc) - n1 * v1x - n2 * v2x) - minFx;
            const int uy = (int)std::lround(dyc - n1 * v1y - n2 * v2y) - minFy;
            if ((unsigned)ux >= (unsigned)tw || (unsigned)uy >= (unsigned)th) continue;
            if (core2d.at<uchar>(uy, ux) == 0) continue;
            const float db = (float)std::max(0, (int)bp[3 * x] - (int)sp[3 * x]);
            const float dg = (float)std::max(0, (int)bp[3 * x + 1] - (int)sp[3 * x + 1]);
            const float dr = (float)std::max(0, (int)bp[3 * x + 2] - (int)sp[3 * x + 2]);
            const float dm = std::max({db, dg, dr});
            if (dm < 4.0f) continue;
            const int gx = std::min(kGridN - 1, (x * kGridN) / w);
            gridSum.at<cv::Vec3f>(gy, gx) += cv::Vec3f(db, dg, dr);
            gridWt.at<float>(gy, gx) += 1.0f;
          }
        }
        cv::Vec3f globalSum(1.0f, 1.0f, 1.0f);
        for (int gy = 0; gy < kGridN; ++gy) {
          for (int gx = 0; gx < kGridN; ++gx) {
            if (gridWt.at<float>(gy, gx) > 0.0f) globalSum += gridSum.at<cv::Vec3f>(gy, gx);
          }
        }
        for (int it = 0; it < 3; ++it) {
          cv::Mat nextSum = gridSum.clone(), nextWt = gridWt.clone();
          for (int gy = 0; gy < kGridN; ++gy) {
            for (int gx = 0; gx < kGridN; ++gx) {
              if (gridWt.at<float>(gy, gx) > 0.0f) continue;
              cv::Vec3f ns(0, 0, 0);
              float nw = 0.0f;
              for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                  const int ny = std::clamp(gy + dy, 0, kGridN - 1);
                  const int nx = std::clamp(gx + dx, 0, kGridN - 1);
                  if (gridWt.at<float>(ny, nx) > 0.0f) {
                    ns += gridSum.at<cv::Vec3f>(ny, nx);
                    nw += gridWt.at<float>(ny, nx);
                  }
                }
              }
              if (nw > 0.0f) {
                nextSum.at<cv::Vec3f>(gy, gx) = ns;
                nextWt.at<float>(gy, gx) = nw;
              }
            }
          }
          gridSum = nextSum;
          gridWt = nextWt;
        }
        cv::GaussianBlur(gridSum, gridSum, cv::Size(3, 3), 0.8);
        gradRatioField = cv::Mat(kGridN, kGridN, CV_32FC3);
        for (int gy = 0; gy < kGridN; ++gy) {
          for (int gx = 0; gx < kGridN; ++gx) {
            cv::Vec3f v =
                (gridWt.at<float>(gy, gx) > 0.0f) ? gridSum.at<cv::Vec3f>(gy, gx) : globalSum;
            const float vm = std::max({1.0f, v[0], v[1], v[2]});
            gradRatioField.at<cv::Vec3f>(gy, gx) = cv::Vec3f(v[0] / vm, v[1] / vm, v[2] / vm);
          }
        }
        cv::resize(gradRatioField, gradRatioField, cv::Size(w, applyH), 0, 0, cv::INTER_LINEAR);
      }

      cv::Mat darkCellBg, whiteTextGuard;
      bool hasDarkHeaderWm = false;
      float whiteOnDarkScale = 0.0f;
      const bool hasPaint2 = (cWm2[0] > 1.0f || cWm2[1] > 1.0f || cWm2[2] > 1.0f);
      if (!didStrip) {
        // Estimate true per-row cell background via 1D horizontal sliding-window median
        // (~96px span): on white cells with dense text or heavy watermarks, the median stays
        // bright (>200), whereas genuine dark table headers/cells stay accurately dark (<125).
        const int mStepX = 4;
        const int mSw = std::max(4, (w + mStepX - 1) / mStepX);
        const int mHalfW = std::clamp(48 / mStepX, 6, 16);
        cv::Mat smallDarkBg(applyH, mSw, CV_8UC3);
        uchar mbB[36], mbG[36], mbR[36];
        for (int y = 0; y < applyH; ++y) {
          const uchar* sp = s2Smooth.ptr<uchar>(y);
          uchar* dp = smallDarkBg.ptr<uchar>(y);
          for (int sx = 0; sx < mSw; ++sx) {
            const int x0 = std::max(0, sx - mHalfW);
            const int x1 = std::min(mSw - 1, sx + mHalfW);
            int cnt = 0;
            for (int k = x0; k <= x1 && cnt < 36; ++k) {
              const int x = std::min(w - 1, k * mStepX);
              mbB[cnt] = sp[3 * x];
              mbG[cnt] = sp[3 * x + 1];
              mbR[cnt] = sp[3 * x + 2];
              ++cnt;
            }
            const int mid = cnt / 2;
            std::nth_element(mbB, mbB + mid, mbB + cnt);
            std::nth_element(mbG, mbG + mid, mbG + cnt);
            std::nth_element(mbR, mbR + mid, mbR + cnt);
            dp[3 * sx] = mbB[mid];
            dp[3 * sx + 1] = mbG[mid];
            dp[3 * sx + 2] = mbR[mid];
          }
        }
        cv::resize(smallDarkBg, darkCellBg, cv::Size(w, applyH), 0, 0, cv::INTER_LINEAR);

        whiteTextGuard = cv::Mat::zeros(applyH, w, CV_8U);
        int darkCellPx = 0;
        for (int y = 0; y < applyH; ++y) {
          const uchar* gp = s2Gray.ptr<uchar>(y);
          const uchar* dbp = darkCellBg.ptr<uchar>(y);
          uchar* wtp = whiteTextGuard.ptr<uchar>(y);
          for (int x = 0; x < w; ++x) {
            if (gp[x] >= 205) wtp[x] = 255;
            const int dLum = ((int)dbp[3 * x] + (int)dbp[3 * x + 1] * 2 + (int)dbp[3 * x + 2]) >> 2;
            if (dLum < 125) ++darkCellPx;
          }
        }
        if (darkCellPx >= 600) {
          cv::dilate(whiteTextGuard, whiteTextGuard,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
          std::vector<float> wAlphas;
          wAlphas.reserve(1024);
          int darkCoreTot = 0;
          int darkCoreAllUp = 0;
          for (int y = 0; y < applyH; ++y) {
            const double dyc = (double)y - yc;
            double a = inv00 * (0.0 - xc) + inv01 * dyc;
            double b = inv10 * (0.0 - xc) + inv11 * dyc;
            const uchar* sp = s2Bgr.ptr<uchar>(y);
            const uchar* dbp = darkCellBg.ptr<uchar>(y);
            const uchar* wtp = whiteTextGuard.ptr<uchar>(y);
            for (int x = 0; x < w; ++x, a += inv00, b += inv10) {
              if (wtp[x] != 0) continue;
              const int dLum =
                  ((int)dbp[3 * x] + (int)dbp[3 * x + 1] * 2 + (int)dbp[3 * x + 2]) >> 2;
              if (dLum >= 125) continue;
              const double n1 = std::floor(a + 0.5);
              const double n2 = std::floor(b + 0.5);
              const int ux = (int)std::lround(((double)x - xc) - n1 * v1x - n2 * v2x) - minFx;
              const int uy = (int)std::lround(dyc - n1 * v1y - n2 * v2y) - minFy;
              if ((unsigned)ux >= (unsigned)tw || (unsigned)uy >= (unsigned)th) continue;
              const uchar mc = maxTmpl255.at<uchar>(uy, ux);
              if (mc < (uchar)(peakMaxD255 * 0.5f)) continue;
              ++darkCoreTot;
              // Adaptive white-on-dark polarity (e.g. white watermark on dark header) MUST
              // brighten ALL 3 channels above BOTH darkCellBg AND what normal cWm2 would predict.
              const float wNorm = (float)mc / peakMaxD255;
              const float aPred = hasPaint2 ? std::clamp(alphaPk2 * wNorm, 0.0f, 0.78f) : 0.0f;
              bool allUp = true;
              for (int c = 0; c < 3; ++c) {
                const float darkC = (float)dbp[3 * x + c];
                const float predC = hasPaint2 ? ((1.0f - aPred) * darkC + aPred * cWm2[c]) : darkC;
                if ((float)sp[3 * x + c] <= std::max(darkC + 4.0f, predC + 6.0f)) {
                  allUp = false;
                  break;
                }
              }
              if (allUp) {
                ++darkCoreAllUp;
                const int sLum = ((int)sp[3 * x] + (int)sp[3 * x + 1] * 2 + (int)sp[3 * x + 2]) >> 2;
                const float aObs =
                    (float)(sLum - dLum) / (std::max(30.0f, 255.0f - (float)dLum) * wNorm);
                wAlphas.push_back(std::clamp(aObs, 0.0f, 0.85f));
              }
            }
          }
          if (wAlphas.size() >= 24 && darkCoreTot >= 40 &&
              (double)darkCoreAllUp / (double)darkCoreTot >= 0.45) {
            const size_t i60 = (wAlphas.size() * 60) / 100;
            std::nth_element(wAlphas.begin(), wAlphas.begin() + (std::ptrdiff_t)i60, wAlphas.end());
            if (wAlphas[i60] >= 0.05f) {
              hasDarkHeaderWm = true;
              whiteOnDarkScale = wAlphas[i60];
            }
          }
        }
      }

      // Build a tight content-proximity guard for the post-inversion residual polish step so
      // subpixel fringe polish ONLY touches flat open paper and never bleaches dark text,
      // AA edges, colored numbers, or status badges.
      cv::Mat nearContent3 = cv::Mat::zeros(applyH, w, CV_8U);
      for (int y = 0; y < applyH; ++y) {
        const uchar* gp = s2Gray.ptr<uchar>(y);
        uchar* ncp = nearContent3.ptr<uchar>(y);
        for (int x = 0; x < w; ++x) {
          if (gp[x] < 122) ncp[x] = 255;
        }
      }
      cv::dilate(nearContent3, nearContent3,
                 cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
      if (!isGradientHue) {
        for (int y = 0; y < applyH; ++y) {
          const uchar* gp = s2Gray.ptr<uchar>(y);
          const uchar* sp = s2Bgr.ptr<uchar>(y);
          const uchar* bp = cleanRowBg.ptr<uchar>(y);
          uchar* ncp = nearContent3.ptr<uchar>(y);
          for (int x = 0; x < w; ++x) {
            if (ncp[x] != 0 || gp[x] >= 185) continue;
            const int b = sp[3 * x], g = sp[3 * x + 1], r = sp[3 * x + 2];
            if (std::max({b, g, r}) - std::min({b, g, r}) >= 72) {
              const float dv0 = (float)bp[3 * x] - (float)b;
              const float dv1 = (float)bp[3 * x + 1] - (float)g;
              const float dv2 = (float)bp[3 * x + 2] - (float)r;
              const float bgDiff = std::max({std::fabs(dv0), std::fabs(dv1), std::fabs(dv2)});
              if (bgDiff >= 24.0f) {
                const float dPar = dv0 * uGlobal2[0] + dv1 * uGlobal2[1] + dv2 * uGlobal2[2];
                const float dPerpSq =
                    std::max(0.0f, dv0 * dv0 + dv1 * dv1 + dv2 * dv2 - dPar * dPar);
                const float perpThr = std::max(14.0f, 0.38f * std::max(0.0f, dPar));
                if (dPar <= 0.0f || dPerpSq > perpThr * perpThr) ncp[x] = 255;
              }
            }
          }
        }
      }

      int domAbs2 = 0;
      for (int c = 1; c < 3; ++c) {
        if ((255.0f - cWm2[c]) > (255.0f - cWm2[domAbs2])) domAbs2 = c;
      }
      const float domDenom2 = std::max(30.0f, 255.0f - cWm2[domAbs2]);
      float strongDenomSum2 = 0.0f;
      bool strongCh2[3] = {false, false, false};
      for (int c = 0; c < 3; ++c) {
        const float d = 255.0f - cWm2[c];
        if (d >= 50.0f) {
          strongCh2[c] = true;
          strongDenomSum2 += d;
        }
      }

      auto sampleBilinearTmpl = [&](double uxf, double uyf, float outT[3], float* outM) {
        const double cx = std::clamp(uxf, 0.0, (double)(tw - 1));
        const double cy = std::clamp(uyf, 0.0, (double)(th - 1));
        const int x0 = (int)std::floor(cx);
        const int y0 = (int)std::floor(cy);
        const int x1 = std::min(tw - 1, x0 + 1);
        const int y1 = std::min(th - 1, y0 + 1);
        const float fx = (float)(cx - (double)x0);
        const float fy = (float)(cy - (double)y0);
        const float w00 = (1.0f - fx) * (1.0f - fy);
        const float w10 = fx * (1.0f - fy);
        const float w01 = (1.0f - fx) * fy;
        const float w11 = fx * fy;
        const uchar* r0 = tmpl255.ptr<uchar>(y0);
        const uchar* r1 = tmpl255.ptr<uchar>(y1);
        for (int c = 0; c < 3; ++c) {
          outT[c] = w00 * (float)r0[3 * x0 + c] + w10 * (float)r0[3 * x1 + c] +
                    w01 * (float)r1[3 * x0 + c] + w11 * (float)r1[3 * x1 + c];
        }
        if (outM) {
          const uchar* m0 = maxTmpl255.ptr<uchar>(y0);
          const uchar* m1 = maxTmpl255.ptr<uchar>(y1);
          *outM = w00 * (float)m0[x0] + w10 * (float)m0[x1] + w01 * (float)m1[x0] +
                  w11 * (float)m1[x1];
        }
      };

      // Local open-background watermark support gate: prevents applying periodic templates at
      // phantom/absent lattice sites (e.g. cropped margins, half-period sub-lattices, or drifted
      // tiles on scans/photos) while preserving full coverage over text, badges, and dark headers.
      // Dilating open-bg observed darkening by 5x5 tolerates 1-2px lattice drift on thin strokes
      // without letting dark text pixels create false support.
      cv::Mat obsOpenD = cv::Mat::zeros(applyH, w, CV_8U);
      cv::parallel_for_(cv::Range(0, applyH), [&](const cv::Range& range) {
        for (int y = range.start; y < range.end; ++y) {
          const uchar* smp = sampleSrc.ptr<uchar>(y);
          const uchar* bp = cleanRowBg.ptr<uchar>(y);
          const uchar* sgp = s2Gray.ptr<uchar>(y);
          const uchar* grdp = (y < guard.rows) ? guard.ptr<uchar>(y) : nullptr;
          uchar* op = obsOpenD.ptr<uchar>(y);
          for (int x = 0; x < w; ++x) {
            if (sgp[x] < 120 || (grdp && grdp[x] != 0)) continue;
            const int bgLum =
                ((int)bp[3 * x] + (int)bp[3 * x + 1] * 2 + (int)bp[3 * x + 2]) >> 2;
            if (bgLum < 160) continue;
            const int d = std::max({std::max(0, (int)bp[3 * x] - (int)smp[3 * x]),
                                    std::max(0, (int)bp[3 * x + 1] - (int)smp[3 * x + 1]),
                                    std::max(0, (int)bp[3 * x + 2] - (int)smp[3 * x + 2])});
            op[x] = (uchar)std::min(255, d);
          }
        }
      });
      cv::Mat obsOpenMax;
      cv::dilate(obsOpenD, obsOpenMax,
                 cv::getStructuringElement(cv::MORPH_RECT, cv::Size(7, 7)));

      cv::Mat wmSupportMap = cv::Mat::zeros(applyH, w, CV_32F);
      cv::Mat wmTestMap = cv::Mat::zeros(applyH, w, CV_32F);
      const float minTestExp = std::max(26.0f, (float)noiseBias * 1.5f + 2.0f);
      cv::parallel_for_(cv::Range(0, applyH), [&](const cv::Range& range) {
        for (int y = range.start; y < range.end; ++y) {
          const double dyc = (double)y - yc;
          double a = inv00 * (0.0 - xc) + inv01 * dyc;
          double b = inv10 * (0.0 - xc) + inv11 * dyc;
          const uchar* bp = cleanRowBg.ptr<uchar>(y);
          const uchar* sgp = s2Gray.ptr<uchar>(y);
          const uchar* grdp = (y < guard.rows) ? guard.ptr<uchar>(y) : nullptr;
          const uchar* omp = obsOpenMax.ptr<uchar>(y);
          float* supP = wmSupportMap.ptr<float>(y);
          float* tstP = wmTestMap.ptr<float>(y);
          for (int x = 0; x < w; ++x, a += inv00, b += inv10) {
            if (sgp[x] < 120 || (grdp && grdp[x] != 0)) continue;
            const int bgLum =
                ((int)bp[3 * x] + (int)bp[3 * x + 1] * 2 + (int)bp[3 * x + 2]) >> 2;
            if (bgLum < 160) continue;
            const double n1 = std::floor(a + 0.5);
            const double n2 = std::floor(b + 0.5);
            const int ux = editor_detail::fastRound(((double)x - xc) - n1 * v1x - n2 * v2x) - minFx;
            const int uy = editor_detail::fastRound(dyc - n1 * v1y - n2 * v2y) - minFy;
            if ((unsigned)ux >= (unsigned)tw || (unsigned)uy >= (unsigned)th) continue;
            if (core2d.at<uchar>(uy, ux) == 0) continue;
            const float expD = (float)maxTmpl255.at<uchar>(uy, ux) * ((float)bgLum / 255.0f);
            if (expD < minTestExp) continue;
            tstP[x] = 1.0f;
            if ((float)omp[x] >= std::max(2.0f, 0.22f * expD - (float)noiseBias)) {
              supP[x] = 1.0f;
            }
          }
        }
      });
      cv::Mat supSum, tstSum;
      cv::boxFilter(wmSupportMap, supSum, CV_32F, cv::Size(81, 81), cv::Point(-1, -1), false,
                    cv::BORDER_CONSTANT);
      cv::boxFilter(wmTestMap, tstSum, CV_32F, cv::Size(81, 81), cv::Point(-1, -1), false,
                    cv::BORDER_CONSTANT);

      cv::parallel_for_(cv::Range(0, applyH), [&](const cv::Range& range) {
        for (int y = range.start; y < range.end; ++y) {
        const double dyc = (double)y - yc;
        const bool inOverlap = didStrip && (y >= ySeam);
        double a = inv00 * (0.0 - xc) + inv01 * dyc;
        double b = inv10 * (0.0 - xc) + inv11 * dyc;
        uchar* p = img.ptr<uchar>(y);
        const uchar* sp = s2Bgr.ptr<uchar>(y);
        const uchar* smp = sampleSrc.ptr<uchar>(y);
        const uchar* sgp = s2Gray.ptr<uchar>(y);
        const uchar* bp = cleanRowBg.ptr<uchar>(y);
        const uchar* dgp = nearContent3.ptr<uchar>(y);
        const uchar* grdp = (y < guard.rows) ? guard.ptr<uchar>(y) : nullptr;
        const cv::Vec3f* grp = isGradientHue ? gradRatioField.ptr<cv::Vec3f>(y) : nullptr;
        const uchar* dbp = hasDarkHeaderWm ? darkCellBg.ptr<uchar>(y) : nullptr;
        const uchar* wtp = hasDarkHeaderWm ? whiteTextGuard.ptr<uchar>(y) : nullptr;
        const float* supSumP = supSum.ptr<float>(y);
        const float* tstSumP = tstSum.ptr<float>(y);

        for (int x = 0; x < w; ++x, a += inv00, b += inv10) {
          if (inOverlap &&
              (p[3 * x] != sp[3 * x] || p[3 * x + 1] != sp[3 * x + 1] ||
               p[3 * x + 2] != sp[3 * x + 2])) {
            continue;
          }
          const double n1 = std::floor(a + 0.5);
          const double n2 = std::floor(b + 0.5);
          const double uxF = (((double)x - xc) - n1 * v1x - n2 * v2x) - (double)minFx;
          const double uyF = (dyc - n1 * v1y - n2 * v2y) - (double)minFy;
          const int ux = editor_detail::fastRound(uxF);
          const int uy = editor_detail::fastRound(uyF);
          if ((unsigned)ux >= (unsigned)tw || (unsigned)uy >= (unsigned)th) continue;
          if (tstSumP[x] >= 48.0f && supSumP[x] < 0.03f * tstSumP[x]) continue;
          if (hasDarkHeaderWm && wtp[x] == 0) {
            const int dLum =
                ((int)dbp[3 * x] + (int)dbp[3 * x + 1] * 2 + (int)dbp[3 * x + 2]) >> 2;
            if (dLum < 125) {
              float tBilTmp[3], mBil = 0.0f;
              sampleBilinearTmpl(uxF, uyF, tBilTmp, &mBil);
              if (mBil > 0.5f) {
                const float aW =
                    std::clamp(whiteOnDarkScale * (mBil / peakMaxD255), 0.0f, 0.78f);
                if (aW > 1e-3f) {
                  for (int c = 0; c < 3; ++c) {
                    const float orig = (float)sp[3 * x + c];
                    const float darkC = (float)dbp[3 * x + c];
                    if (orig <= darkC) continue;
                    const float rest = (orig - aW * 255.0f) / std::max(0.22f, 1.0f - aW);
                    p[3 * x + c] =
                        (uchar)std::clamp(editor_detail::fastRound(std::clamp(rest, darkC, orig)), 0, 255);
                  }
                }
              }
              continue;
            }
          }

          (void)dil7MaxT255;
          const bool inRing5 = (ring5.at<uchar>(uy, ux) != 0);
          const bool inBright5 = hasBrightEmboss && (brightRing5.at<uchar>(uy, ux) != 0);
          if (!inRing5 && !inBright5) continue;

          float tBil[3] = {0.0f, 0.0f, 0.0f}, mBil = 0.0f;
          if (inRing5) {
            sampleBilinearTmpl(uxF, uyF, tBil, &mBil);
            if (isGradientHue) { tBil[0] = mBil * grp[x][0]; tBil[1] = mBil * grp[x][1]; tBil[2] = mBil * grp[x][2]; }
          }
          if (inRing5 && (tBil[0] > 0.25f || tBil[1] > 0.25f || tBil[2] > 0.25f)) {
            const float scStr = std::clamp(strengthScale, 0.55f, 1.60f);
            const int bgLum = (bp[3 * x] + 2 * bp[3 * x + 1] + bp[3 * x + 2]) >> 2;
            const bool isDarkCellBg =
                (bgLum < 115 &&
                 std::max({(int)bp[3 * x], (int)bp[3 * x + 1], (int)bp[3 * x + 2]}) < 135);
            if (!isDarkCellBg && grdp && grdp[x] != 0 && sgp[x] >= 95) continue;
            float aNum = 0.0f, aDen = 0.0f;
            for (int cc = 0; cc < 3; ++cc) {
              const float dcc = 255.0f - cWm2[cc];
              if (dcc >= 50.0f && tBil[cc] > 0.25f) {
                aNum += tBil[cc] * scStr;
                aDen += dcc;
              }
            }
            const float alphaScalar =
                (aDen >= 50.0f) ? std::clamp(aNum / aDen, 0.0f, 0.78f)
                                : std::clamp((tBil[domAbs2] * scStr) / domDenom2, 0.0f, 0.78f);
            for (int c = 0; c < 3; ++c) {
              if (!hasPaint2 && tBil[c] <= 0.25f) continue;
              const float orig = (float)sp[3 * x + c], bgC = (float)bp[3 * x + c];
              const float denomC = std::max(30.0f, 255.0f - cWm2[c]);
              const float alpha =
                  (hasPaint2 && (isDarkCellBg || denomC < 45.0f))
                      ? alphaScalar
                      : std::clamp((tBil[c] * scStr) / denomC, 0.0f, 0.78f);
              if (alpha <= 1e-4f) continue;
              const float cWmEff =
                  isDarkCellBg ? cWm2[c] : (cWm2[c] * (bgC * (1.0f / 255.0f)));
              const float rawRest =
                  (orig - alpha * cWmEff) / std::max(0.22f, 1.0f - alpha);
              if (hasPaint2 && orig < cWmEff) {
                // Dark cell/header backgrounds get full downward un-lifting; on bright/colored
                // cells, taper downward un-lifting smoothly across dark ink cores (< 114) so tiny
                // anti-aliased interior gaps of dense CJK glyphs are never thickened.
                const float downTaper =
                    isDarkCellBg
                        ? 1.0f
                        : ((sgp[x] <= 86) ? 1.0f
                                          : std::clamp((114.0f - (float)sgp[x]) / 28.0f, 0.0f, 1.0f));
                if (downTaper > 0.0f) {
                  const float floorC = isDarkCellBg ? 0.0f : inkFloor2[c];
                  const float maxDown =
                      isDarkCellBg
                          ? 140.0f
                          : (1.25f * maxDInk2 * (alpha / std::max(0.05f, alphaPk2)));
                  const float capped = std::max({rawRest, floorC, orig - maxDown});
                  p[3 * x + c] = (uchar)std::clamp(
                      editor_detail::fastRound(orig - downTaper * (orig - std::min(orig, capped))), 0, 255);
                }
              } else if (rawRest > orig) {
                const float capHi = (isDarkCellBg && orig > bgC + 25.0f)
                                        ? 255.0f
                                        : std::max(orig, bgC + (float)noiseBias);
                p[3 * x + c] =
                    (uchar)std::clamp(editor_detail::fastRound(std::min(rawRest, capHi)), 0, 255);
              }
            }
          }
          if (dgp[x] == 0 && !(grdp && grdp[x] != 0) &&
              (thinGridB.empty() || thinGridB.ptr<uchar>(y)[x] == 0)) {
            float uLoc[3] = {uGlobal2[0], uGlobal2[1], uGlobal2[2]};
            if (isGradientHue) {
              const float gn = std::max(1e-3f, std::sqrt(grp[x][0] * grp[x][0] + grp[x][1] * grp[x][1] + grp[x][2] * grp[x][2]));
              uLoc[0] = grp[x][0] / gn; uLoc[1] = grp[x][1] / gn; uLoc[2] = grp[x][2] / gn;
            } else {
              const uchar* dtp = dil3Tmpl255.ptr<uchar>(uy) + 3 * ux;
              const float ln = std::sqrt((float)(dtp[0] * dtp[0] + dtp[1] * dtp[1] + dtp[2] * dtp[2]));
              if (ln >= 2.0f) { uLoc[0] = (float)dtp[0] / ln; uLoc[1] = (float)dtp[1] / ln; uLoc[2] = (float)dtp[2] / ln; }
            }
            const float postSmp[3] = {(float)smp[3 * x] + ((float)p[3 * x] - (float)sp[3 * x]),
                                      (float)smp[3 * x + 1] + ((float)p[3 * x + 1] - (float)sp[3 * x + 1]),
                                      (float)smp[3 * x + 2] + ((float)p[3 * x + 2] - (float)sp[3 * x + 2])};
            const float dv0 = (float)bp[3 * x] - postSmp[0], dv1 = (float)bp[3 * x + 1] - postSmp[1], dv2 = (float)bp[3 * x + 2] - postSmp[2];
            const float dPar = dv0 * uLoc[0] + dv1 * uLoc[1] + dv2 * uLoc[2];
            if (inRing5 && dPar > (float)noiseBias * 0.65f) {
              const float dPerpSq = std::max(0.0f, dv0 * dv0 + dv1 * dv1 + dv2 * dv2 - dPar * dPar);
              const float tau = std::max(5.0f, 0.34f * dPar + (float)noiseBias * 1.8f) * std::clamp(strengthScale, 0.75f, 1.40f);
              if (dPerpSq <= tau * tau) {
                const float bgScale = ((float)bp[3 * x] + (float)bp[3 * x + 1] + (float)bp[3 * x + 2]) / 765.0f;
                const float maxSlack = std::min(13.0f, (0.35f * (float)dil5MaxT255.at<uchar>(uy, ux) + (core2d.at<uchar>(uy, ux) != 0 ? 3.0f : 1.5f)) * bgScale) * std::clamp(strengthScale, 0.70f, 1.45f);
                const float remPar = std::min(dPar, maxSlack);
                for (int c = 0; c < 3; ++c) {
                  const float cur = (float)p[3 * x + c];
                  const float grain = (rawNoise >= 1) ? ((float)sp[3 * x + c] - (float)smp[3 * x + c]) : 0.0f;
                  p[3 * x + c] = (uchar)std::clamp(editor_detail::fastRound(std::clamp(postSmp[c] + remPar * uLoc[c] + grain, cur, std::max(cur, (float)bp[3 * x + c] + grain))), 0, 255);
                }
              }
            } else if (inBright5 && dPar < -(float)(noiseBias + 1)) {
              const float bCap = ((float)brightDil3.at<uchar>(uy, ux) * 1.35f + 4.0f) * std::clamp(strengthScale, 0.65f, 1.50f);
              for (int c = 0; c < 3; ++c) {
                const float orig = (float)sp[3 * x + c], ex = (float)smp[3 * x + c] - (float)bp[3 * x + c];
                if (ex <= 0.5f) continue;
                const float grain = (rawNoise >= 1) ? (orig - (float)smp[3 * x + c]) : 0.0f;
                p[3 * x + c] = (uchar)std::clamp(editor_detail::fastRound(std::clamp((float)smp[3 * x + c] - std::min(ex, bCap) + grain, std::min(orig, (float)bp[3 * x + c] + grain), orig)), 0, 255);
              }
            }
          }
        }
        }
      });
      any2dCleaned = true;
    }
  }

  return didStrip || any2dCleaned;
}

// Extracts a 3D RGB Color-Line absorption signature from a user-painted stroke/click mask.
inline bool extractWatermarkSampleFromMask(const cv::Mat& workBgr, const cv::Mat& grayIn,
                                           const cv::Mat& guardIn, const cv::Mat& strokeMask,
                                           const cv::Rect& strokeBoxIn, float anchorNormX,
                                           float anchorNormY, WatermarkSample* out,
                                           bool allowInvert = true) {
  if (!out) return false;
  *out = WatermarkSample{};
  if (workBgr.empty() || strokeMask.empty() || workBgr.size() != strokeMask.size()) return false;
  const int h = workBgr.rows, w = workBgr.cols;
  cv::Rect sBox = strokeBoxIn & cv::Rect(0, 0, w, h);
  if (sBox.width <= 0 || sBox.height <= 0) return false;

  cv::Mat gray = grayIn;
  if (gray.empty() || gray.size() != workBgr.size()) {
    cv::cvtColor(workBgr, gray, cv::COLOR_BGR2GRAY);
  }
  if (allowInvert && isDarkBackgroundTable(gray)) {
    cv::Mat invBgr = cv::Scalar(255, 255, 255) - workBgr;
    cv::Mat invGray = 255 - gray;
    const cv::Mat invGuard = buildTextAndGridGuard(invBgr, invGray);
    if (!extractWatermarkSampleFromMask(invBgr, invGray, invGuard, strokeMask, sBox, anchorNormX,
                                        anchorNormY, out, /*allowInvert=*/false)) {
      return false;
    }
    if (out->hasSeedRgb) {
      out->seedB = (uint8_t)(255 - out->seedB);
      out->seedG = (uint8_t)(255 - out->seedG);
      out->seedR = (uint8_t)(255 - out->seedR);
    }
    out->lightOnDark = true;
    return true;
  }
  cv::Mat guard = guardIn;
  if (guard.empty() || guard.size() != workBgr.size()) {
    guard = buildTextAndGridGuard(workBgr, gray);
  }

  const int bandY0 = std::max(0, sBox.y - 16);
  const int bandY1 = std::min(h, sBox.y + sBox.height + 16);
  const cv::Rect bandRect(0, bandY0, w, bandY1 - bandY0);
  const cv::Mat bandBgr = workBgr(bandRect);
  const cv::Mat bandGray = gray(bandRect);
  const cv::Mat bandGuard = guard(bandRect);
  cv::Mat bandGuardDil3;
  cv::dilate(bandGuard, bandGuardDil3, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));

  const bool hasUserAnchor = (anchorNormX >= 0.0f && anchorNormY >= 0.0f);
  const int rawNoise = probePaperGrainRange(bandGray, bandGuardDil3);
  cv::Mat bandSmooth;
  if (rawNoise >= (hasUserAnchor ? 3 : 1)) {
    cv::GaussianBlur(bandBgr, bandSmooth, cv::Size(3, 3), 0.85);
  } else {
    bandSmooth = bandBgr;
  }

  const cv::Mat narrowBg = buildInkBridgedRowBg(bandSmooth, bandGray, 55);
  const cv::Mat wideBg = estimateWideRowPercentileBg(bandSmooth, bandGray);
  cv::Mat bandBg;
  cv::max(narrowBg, wideBg, bandBg);

  int noiseBias = 0;
  if (rawNoise >= 1) {
    std::vector<int> diffs;
    diffs.reserve(2048);
    const int sy = std::max(1, bandRect.height / 32);
    const int sx = std::max(2, w / 128);
    for (int ry = 0; ry < bandRect.height; ry += sy) {
      const uchar* sp = bandSmooth.ptr<uchar>(ry);
      const uchar* bp = bandBg.ptr<uchar>(ry);
      const uchar* gp = bandGray.ptr<uchar>(ry);
      const uchar* gdp = bandGuardDil3.ptr<uchar>(ry);
      for (int x = 0; x < w; x += sx) {
        if (gdp[x] != 0 || gp[x] < 150) continue;
        diffs.push_back(std::max({std::max(0, (int)bp[3 * x] - (int)sp[3 * x]),
                                  std::max(0, (int)bp[3 * x + 1] - (int)sp[3 * x + 1]),
                                  std::max(0, (int)bp[3 * x + 2] - (int)sp[3 * x + 2])}));
      }
    }
    if (diffs.size() >= 16) {
      const size_t i45 = (diffs.size() * 45) / 100;
      std::nth_element(diffs.begin(), diffs.begin() + (std::ptrdiff_t)i45, diffs.end());
      noiseBias = diffs[i45];
    }
    if (noiseBias > 0) {
      cv::subtract(bandBg, cv::Scalar(noiseBias, noiseBias, noiseBias), bandBg);
    }
  }

  struct RawDelta {
    int rx = 0, ry = 0;
    uint8_t pb = 0, pg = 0, pr = 0;
    bool guarded = false;
    float db = 0.0f, dg = 0.0f, dr = 0.0f, dmax = 0.0f;
  };
  if (hasUserAnchor && allowInvert) {
    const int axFull = std::clamp((int)std::floor(anchorNormX * (float)w), 0, w - 1);
    const int ayFull = std::clamp((int)std::floor(anchorNormY * (float)h), 0, h - 1);
    const int ayBand = std::clamp(ayFull - bandY0, 0, bandRect.height - 1);
    const cv::Vec3b px = bandSmooth.at<cv::Vec3b>(ayBand, axFull);
    const cv::Vec3b bgPx = bandBg.at<cv::Vec3b>(ayBand, axFull);
    const int pxLum = ((int)px[0] + (int)px[1] * 2 + (int)px[2]) >> 2;
    const int bgLum = ((int)bgPx[0] + (int)bgPx[1] * 2 + (int)bgPx[2]) >> 2;
    const int brightD = std::max({(int)px[0] - (int)bgPx[0], (int)px[1] - (int)bgPx[1],
                                  (int)px[2] - (int)bgPx[2]});
    const int darkD = std::max({(int)bgPx[0] - (int)px[0], (int)bgPx[1] - (int)px[1],
                                (int)bgPx[2] - (int)px[2]});
    // Also check local 21x21 ring around click so white watermarks over dark/colored table cells
    // are detected even when adjacent white cells pull the row-wise bandBg up to 255.
    std::vector<int> ringLums;
    ringLums.reserve(400);
    const int ry0 = std::max(0, ayBand - 10), ry1 = std::min(bandRect.height - 1, ayBand + 10);
    const int rx0 = std::max(0, axFull - 10), rx1 = std::min(w - 1, axFull + 10);
    for (int yy = ry0; yy <= ry1; ++yy) {
      const uchar* rp = bandSmooth.ptr<uchar>(yy);
      for (int xx = rx0; xx <= rx1; ++xx) {
        if (std::abs(xx - axFull) <= 2 && std::abs(yy - ayBand) <= 2) continue;
        const int rl = ((int)rp[3 * xx] + (int)rp[3 * xx + 1] * 2 + (int)rp[3 * xx + 2]) >> 2;
        ringLums.push_back(rl);
      }
    }
    bool localLightOnDark = false;
    if (ringLums.size() >= 32) {
      std::sort(ringLums.begin(), ringLums.end());
      const int p35Lum = ringLums[(ringLums.size() * 35) / 100];
      const int medLum = ringLums[ringLums.size() / 2];
      if (p35Lum < 225 && pxLum > p35Lum + 14 && pxLum > medLum + 6) {
        localLightOnDark = true;
      }
    }
    if ((pxLum > bgLum + 6 && bgLum < 242 && brightD > darkD + 4) || localLightOnDark) {
      cv::Mat invBgr = cv::Scalar(255, 255, 255) - workBgr;
      cv::Mat invGray = 255 - gray;
      const cv::Mat invGuard = buildTextAndGridGuard(invBgr, invGray);
      if (extractWatermarkSampleFromMask(invBgr, invGray, invGuard, strokeMask, sBox, anchorNormX,
                                         anchorNormY, out, /*allowInvert=*/false)) {
        if (out->hasSeedRgb) {
          out->seedB = (uint8_t)(255 - out->seedB);
          out->seedG = (uint8_t)(255 - out->seedG);
          out->seedR = (uint8_t)(255 - out->seedR);
        }
        out->lightOnDark = true;
        return true;
      }
    }
  }
  const int minCandD = (rawNoise == 0) ? 2 : std::max(4, noiseBias * 2 + 2);
  std::vector<RawDelta> cands, darkerCands;
  cands.reserve((size_t)(sBox.width * sBox.height));

  for (int ry = 0; ry < sBox.height; ++ry) {
    const int y = sBox.y + ry;
    const int by = y - bandY0;
    const uchar* mp = strokeMask.ptr<uchar>(y) + sBox.x;
    const uchar* grdp = guard.ptr<uchar>(y) + sBox.x;
    const uchar* gp = gray.ptr<uchar>(y) + sBox.x;
    const uchar* sp = bandSmooth.ptr<uchar>(by) + sBox.x * 3;
    const uchar* bp = bandBg.ptr<uchar>(by) + sBox.x * 3;
    for (int rx = 0; rx < sBox.width; ++rx) {
      if (mp[rx] == 0) continue;
      const int b = sp[3 * rx], g = sp[3 * rx + 1], r = sp[3 * rx + 2];
      const int spread = std::max({b, g, r}) - std::min({b, g, r});
      const bool isGuarded = (grdp[rx] != 0);
      if (isGuarded) {
        // For auto-sweep keep strict guard; for explicit user clicks allow chromatic seals/stamps
        // (spread >= 28) and medium-heavy gray watermarks (gray >= 126), while still blocking dark
        // neutral text strokes and their dark antialiased halos.
        if (!hasUserAnchor || (gp[rx] < 126 && spread < 28)) continue;
      }
      const int bgLum = ((int)bp[3 * rx] + (int)bp[3 * rx + 1] * 2 + (int)bp[3 * rx + 2]) >> 2;
      if (bgLum < (hasUserAnchor ? 40 : 150)) continue;
      const float db = (float)std::max(0, (int)bp[3 * rx] - b);
      const float dg = (float)std::max(0, (int)bp[3 * rx + 1] - g);
      const float dr = (float)std::max(0, (int)bp[3 * rx + 2] - r);
      const float dmax = std::max({db, dg, dr});
      const float maxCandD = hasUserAnchor ? 245.0f : 190.0f;
      if (dmax < (float)minCandD || dmax > maxCandD) continue;
      if (gp[rx] >= 114 || spread >= (hasUserAnchor ? 28 : 38)) {
        cands.push_back({rx, ry, (uint8_t)b, (uint8_t)g, (uint8_t)r, isGuarded, db, dg, dr, dmax});
      } else if (gp[rx] >= 72) {
        darkerCands.push_back({rx, ry, (uint8_t)b, (uint8_t)g, (uint8_t)r, isGuarded, db, dg, dr, dmax});
      }
    }
  }
  const size_t minReqCands = hasUserAnchor ? 2 : 6;
  if (cands.size() < std::max<size_t>(minReqCands, 8) && darkerCands.size() >= minReqCands) {
    if (cands.size() < minReqCands || darkerCands.size() >= 8) {
      cands = std::move(darkerCands);
    }
  }
  if (cands.size() < minReqCands) return false;

  // When the user explicitly clicked/picked a point, snap the anchor to the strongest clean
  // (unguarded or chromatic) watermark pixel within <= 3 px of their click so a 1-2 px offset onto
  // a faint AA edge doesn't dilute the RGB, while nearby dark text halos never hijack the anchor.
  bool ancIsNeutral = false;
  if (hasUserAnchor) {
    const int ax = std::clamp((int)std::floor(anchorNormX * (float)w), 0, w - 1) - sBox.x;
    const int ay = std::clamp((int)std::floor(anchorNormY * (float)h), 0, h - 1) - sBox.y;
    int bestDistSq = INT_MAX;
    size_t closestIdx = 0;
    float bestChromaD = -1.0f;
    size_t bestChromaIdx = SIZE_MAX;
    for (size_t i = 0; i < cands.size(); ++i) {
      const int dx = cands[i].rx - ax;
      const int dy = cands[i].ry - ay;
      const int dSq = dx * dx + dy * dy;
      const int spI = std::max({(int)cands[i].pb, (int)cands[i].pg, (int)cands[i].pr}) -
                      std::min({(int)cands[i].pb, (int)cands[i].pg, (int)cands[i].pr});
      if (dSq < bestDistSq) {
        bestDistSq = dSq;
        closestIdx = i;
      }
      if (dSq <= 9 && spI >= 24 && cands[i].dmax > bestChromaD) {
        bestChromaD = cands[i].dmax;
        bestChromaIdx = i;
      }
    }
    const size_t pickIdx = (bestChromaIdx != SIZE_MAX) ? bestChromaIdx : closestIdx;
    const RawDelta& anc = cands[pickIdx];
    const int ancSpread = std::max({(int)anc.pb, (int)anc.pg, (int)anc.pr}) -
                          std::min({(int)anc.pb, (int)anc.pg, (int)anc.pr});
    ancIsNeutral = (ancSpread < 20);
    const int maxL1 = ancIsNeutral ? 42 : 140;
    std::vector<RawDelta> nearAnc;
    nearAnc.reserve(cands.size());
    for (const auto& c : cands) {
      const int rgbL1 = std::abs((int)c.pb - (int)anc.pb) + std::abs((int)c.pg - (int)anc.pg) +
                        std::abs((int)c.pr - (int)anc.pr);
      if (rgbL1 <= maxL1) nearAnc.push_back(c);
    }
    if (nearAnc.size() >= minReqCands) {
      cands = std::move(nearAnc);
    }
  }

  // Keep upper 65% amplitude pixels inside the stroke so faint 1px edge grazes do not dilute
  // median color-line direction or median projection strength.
  std::vector<float> dmaxList;
  dmaxList.reserve(cands.size());
  for (const auto& c : cands) dmaxList.push_back(c.dmax);
  const size_t i35 = (dmaxList.size() * 35) / 100;
  std::nth_element(dmaxList.begin(), dmaxList.begin() + (std::ptrdiff_t)i35, dmaxList.end());
  const float coreFloor = dmaxList[i35];

  std::vector<float> vB, vG, vR;
  vB.reserve(cands.size());
  vG.reserve(cands.size());
  vR.reserve(cands.size());
  for (const auto& c : cands) {
    if (c.dmax >= coreFloor) {
      vB.push_back(c.db);
      vG.push_back(c.dg);
      vR.push_back(c.dr);
    }
  }
  if (vB.size() < (hasUserAnchor ? 1 : 4)) return false;
  auto vecMed = [](std::vector<float>& v) -> float {
    const size_t m = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + (std::ptrdiff_t)m, v.end());
    return v[m];
  };
  float u0 = vecMed(vB), u1 = vecMed(vG), u2 = vecMed(vR);
  float uLen = std::sqrt(u0 * u0 + u1 * u1 + u2 * u2);
  if (uLen < 1.5f) return false;
  u0 /= uLen;
  u1 /= uLen;
  u2 /= uLen;

  // Refine unit absorption vector over directional-cone inliers & measure stroke thickness.
  double sumB = 0.0, sumG = 0.0, sumR = 0.0;
  std::vector<float> projs, perps;
  std::vector<uint8_t> inB, inG, inR;
  projs.reserve(cands.size());
  perps.reserve(cands.size());
  inB.reserve(cands.size());
  inG.reserve(cands.size());
  inR.reserve(cands.size());
  cv::Mat inlierPatch = cv::Mat::zeros(sBox.height, sBox.width, CV_8U);
  for (const auto& c : cands) {
    const float proj = c.db * u0 + c.dg * u1 + c.dr * u2;
    if (proj < (float)minCandD) continue;
    const float perp =
        std::sqrt(std::max(0.0f, c.db * c.db + c.dg * c.dg + c.dr * c.dr - proj * proj));
    if (perp <= std::max(8.5f, 0.52f * proj)) {
      sumB += (double)c.db;
      sumG += (double)c.dg;
      sumR += (double)c.dr;
      projs.push_back(proj);
      perps.push_back(perp);
      if (!hasUserAnchor || ancIsNeutral || c.dmax >= coreFloor) {
        inB.push_back(c.pb);
        inG.push_back(c.pg);
        inR.push_back(c.pr);
      }
      inlierPatch.at<uchar>(c.ry, c.rx) = 255;
    }
  }
  if (projs.size() < minReqCands) return false;
  const double refLen = std::max(1e-3, std::sqrt(sumB * sumB + sumG * sumG + sumR * sumR));
  out->uB = (float)(sumB / refLen);
  out->uG = (float)(sumG / refLen);
  out->uR = (float)(sumR / refLen);

  auto u8Med = [](std::vector<uint8_t>& v) -> uint8_t {
    const size_t m = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + (std::ptrdiff_t)m, v.end());
    return v[m];
  };
  if (hasUserAnchor && !inB.empty()) {
    out->seedB = u8Med(inB);
    out->seedG = u8Med(inG);
    out->seedR = u8Med(inR);
    out->hasSeedRgb = true;
  }

  std::sort(projs.begin(), projs.end());
  std::sort(perps.begin(), perps.end());
  out->medProj = projs[projs.size() / 2];
  out->p85Proj = projs[(projs.size() * 85) / 100];
  out->p98Proj = projs[std::min(projs.size() - 1, (projs.size() * 96) / 100)];
  out->orthSpread = perps[(perps.size() * 80) / 100];
  const float uMax = std::max({out->uB, out->uG, out->uR});
  const float uMin = std::min({out->uB, out->uG, out->uR});
  out->chroma = (uMax - uMin) * out->p85Proj;

  cv::Mat dist;
  cv::distanceTransform(inlierPatch, dist, cv::DIST_L2, 3);
  std::vector<float> dVals;
  dVals.reserve(projs.size());
  for (int ry = 0; ry < sBox.height; ++ry) {
    const uchar* ip = inlierPatch.ptr<uchar>(ry);
    const float* dp = dist.ptr<float>(ry);
    for (int rx = 0; rx < sBox.width; ++rx) {
      if (ip[rx] != 0 && dp[rx] > 0.0f) dVals.push_back(dp[rx]);
    }
  }
  if (!dVals.empty()) {
    const size_t i80 = (dVals.size() * 80) / 100;
    std::nth_element(dVals.begin(), dVals.begin() + (std::ptrdiff_t)i80, dVals.end());
    out->strokeWidthPx = std::clamp(2.0f * dVals[i80], 3.0f, 180.0f);
  } else {
    out->strokeWidthPx = 14.0f;
  }
  out->refShortDim = (float)std::min(w, h);
  out->normX = anchorNormX;
  out->normY = anchorNormY;
  out->valid = true;
  return true;
}

// Regime 3 (User-Sampled Watermark Removal): RGB-Anchored 3D Color-Line Matched-Filter Hysteresis
// Decompositing. Uses the user's picked pixel RGB, color-absorption vector u, amplitude envelope,
// and stroke scale to cleanly remove either:
//   - `sample.connectedOnly == true`: continuously only the connected watermark-like block(s) at
//     the user's clicked/dragged point(s), bridging right across overlapping text/table gridlines
//     without touching unrelated regions elsewhere in the image; or
//   - `sample.connectedOnly == false`: all matching watermark blocks across the entire image.
// Modulated in real time by `tolerance` (10..80, default 34).
inline bool removeUserSampledWatermark(cv::Mat& img, const cv::Mat& grayIn,
                                       const cv::Mat& guardIn, const WatermarkSample& sample,
                                       float tolerance = 34.0f,
                                       const cv::Mat& scopeMask = cv::Mat()) {
  if (img.empty() || !sample.valid) return false;
  const int h = img.rows, w = img.cols;
  if (h < 32 || w < 32) return false;

  cv::Mat gray = grayIn;
  if (gray.empty() || gray.size() != img.size()) cv::cvtColor(img, gray, cv::COLOR_BGR2GRAY);

  if (sample.lightOnDark) {
    WatermarkSample invSample = sample;
    invSample.lightOnDark = false;
    if (invSample.hasSeedRgb) {
      invSample.seedB = (uint8_t)(255 - invSample.seedB);
      invSample.seedG = (uint8_t)(255 - invSample.seedG);
      invSample.seedR = (uint8_t)(255 - invSample.seedR);
    }
    cv::Mat invImg = cv::Scalar(255, 255, 255) - img;
    cv::Mat invGray = 255 - gray;
    const cv::Mat invGuard = buildTextAndGridGuard(invImg, invGray);
    if (!removeUserSampledWatermark(invImg, invGray, invGuard, invSample, tolerance, scopeMask)) {
      return false;
    }
    img = cv::Scalar(255, 255, 255) - invImg;
    return true;
  }

  cv::Mat guard = guardIn;
  if (guard.empty() || guard.size() != img.size()) guard = buildTextAndGridGuard(img, gray);
  cv::Mat guardDil3;
  cv::dilate(guard, guardDil3, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
  const int rawNoise = probePaperGrainRange(gray, guardDil3);

  cv::Mat smooth;
  if (rawNoise >= (sample.hasSeedRgb ? 3 : 1)) {
    cv::GaussianBlur(img, smooth, cv::Size(3, 3), 0.85);
  } else {
    smooth = img;
  }

  const float resScale = (float)std::min(w, h) / std::max(1.0f, sample.refShortDim);
  const float strokeW = std::clamp(sample.strokeWidthPx * resScale, 3.0f, 220.0f);
  const int bridgeW = (std::clamp((int)std::lround(strokeW * 2.2f + 19.0f), 45, 119) | 1);
  cv::Mat rowBg = buildInkBridgedRowBg(smooth, gray, bridgeW);
  if (strokeW >= 24.0f || sample.hasSeedRgb) {
    const cv::Mat wideBg = estimateWideRowPercentileBg(smooth, gray);
    cv::max(rowBg, wideBg, rowBg);
  }
  int noiseBias = 0;
  if (rawNoise >= 1) {
    std::vector<int> diffs;
    diffs.reserve(4096);
    const int sy = std::max(2, h / 128);
    const int sx = std::max(2, w / 128);
    for (int y = 0; y < h; y += sy) {
      const uchar* sp = smooth.ptr<uchar>(y);
      const uchar* bp = rowBg.ptr<uchar>(y);
      const uchar* gp = gray.ptr<uchar>(y);
      const uchar* gdp = guardDil3.ptr<uchar>(y);
      for (int x = 0; x < w; x += sx) {
        if (gdp[x] != 0 || gp[x] < 150) continue;
        diffs.push_back(std::max({std::max(0, (int)bp[3 * x] - (int)sp[3 * x]),
                                  std::max(0, (int)bp[3 * x + 1] - (int)sp[3 * x + 1]),
                                  std::max(0, (int)bp[3 * x + 2] - (int)sp[3 * x + 2])}));
      }
    }
    if (diffs.size() >= 32) {
      const size_t i45 = (diffs.size() * 45) / 100;
      std::nth_element(diffs.begin(), diffs.begin() + (std::ptrdiff_t)i45, diffs.end());
      noiseBias = diffs[i45];
    }
    if (noiseBias > 0) {
      cv::subtract(rowBg, cv::Scalar(noiseBias, noiseBias, noiseBias), rowBg);
    }
  }

  const float strength = std::clamp(tolerance, 10.0f, 80.0f) / 34.0f;  // 0.29 .. 2.35
  const int seedSpread = sample.hasSeedRgb
                             ? (std::max({(int)sample.seedB, (int)sample.seedG, (int)sample.seedR}) -
                                std::min({(int)sample.seedB, (int)sample.seedG, (int)sample.seedR}))
                             : 0;
  const bool isChromatic = (sample.chroma >= 10.5f) || (sample.hasSeedRgb && seedSpread >= 14);
  const float uVec[3] = {sample.uB, sample.uG, sample.uR};
  const float noiseFloor = (rawNoise == 0) ? 2.0f : ((float)noiseBias * 2.2f + 2.5f);
  const float minSeedProj = std::max(
      noiseFloor,
      std::min(sample.medProj * 0.44f, sample.p85Proj * 0.30f) / std::sqrt(strength));
  const float maxAllowProj = sample.hasSeedRgb
                                 ? std::min(255.0f, std::max(sample.p98Proj * (1.45f + 0.35f * strength) + 20.0f,
                                                             tolerance * 2.4f))
                                 : std::min(210.0f, sample.p98Proj * (1.28f + 0.35f * strength) + 10.0f);
  const float baseTauPerp =
      std::max(4.5f, (sample.orthSpread * 1.65f + 3.5f + (float)noiseBias * 1.6f) *
                         (0.72f + 0.34f * strength));
  const float rgbTol = std::clamp(tolerance * 1.05f + (float)noiseBias * 2.5f, 12.0f, 115.0f);
  const float rgbTolSq = rgbTol * rgbTol;
  const float rgbWideSq = (rgbTol * 1.65f) * (rgbTol * 1.65f);
  const bool hasScope = !scopeMask.empty() && scopeMask.size() == img.size();
  const int seedLum = sample.hasSeedRgb
                          ? (((int)sample.seedB + (int)sample.seedG * 2 + (int)sample.seedR) >> 2)
                          : 200;
  int minPxLum = isChromatic
                     ? (sample.hasSeedRgb ? 64 : 88)
                     : std::clamp((int)std::lround(235.0f - maxAllowProj * 1.15f), 112, 165);
  if (sample.hasSeedRgb) {
    minPxLum = std::min(minPxLum, std::max(isChromatic ? 48 : 74, seedLum - 36));
  }

  // Build sample-aware effective guard: protect genuine dark black text/gridlines, while un-guarding
  // heavy gray watermarks and colored seals/stamps whose RGB matches the user's clicked watermark.
  cv::Mat effGuard = guard;
  if (sample.hasSeedRgb && !guard.empty()) {
    effGuard = guard.clone();
    const float unguardSq = (rgbTol * 1.35f) * (rgbTol * 1.35f);
    for (int y = 0; y < h; ++y) {
      const uchar* sp = smooth.ptr<uchar>(y);
      uchar* egp = effGuard.ptr<uchar>(y);
      for (int x = 0; x < w; ++x) {
        if (egp[x] == 0) continue;
        const int b = sp[3 * x], g = sp[3 * x + 1], r = sp[3 * x + 2];
        const int pxLum = (b + g * 2 + r) >> 2;
        const int spread = std::max({b, g, r}) - std::min({b, g, r});
        // Never un-guard genuine dark neutral ink (body text & dark borders).
        if (pxLum < 72 && spread < 32) continue;
        const float rb = (float)b - (float)sample.seedB;
        const float rg = (float)g - (float)sample.seedG;
        const float rr = (float)r - (float)sample.seedR;
        const float dSq = rb * rb + rg * rg + rr * rr;
        if (isChromatic) {
          const float db = (float)rowBg.at<cv::Vec3b>(y, x)[0] - (float)b;
          const float dg = (float)rowBg.at<cv::Vec3b>(y, x)[1] - (float)g;
          const float dr = (float)rowBg.at<cv::Vec3b>(y, x)[2] - (float)r;
          const float dPar = db * uVec[0] + dg * uVec[1] + dr * uVec[2];
          const float dPerpSq = std::max(0.0f, db * db + dg * dg + dr * dr - dPar * dPar);
          const float tauC = std::max(baseTauPerp * 1.2f, 0.34f * dPar);
          if (spread >= 18 && (dSq <= unguardSq || (dPar >= minSeedProj && dPerpSq <= tauC * tauC))) {
            egp[x] = 0;
          }
        } else {
          if (pxLum >= std::max(108, seedLum - 52) && dSq <= (rgbTol * 1.45f) * (rgbTol * 1.45f)) {
            egp[x] = 0;
          }
        }
      }
    }
  }

  // Build dark/faded body-glyph proximity mask from `effGuard` so neutral gray watermark matching
  // never mistakes isolated antialiased or scanner-blurred character halos for watermark seeds,
  // while user-picked medium/heavy gray watermarks do not poison their own `darkText5` mask.
  cv::Mat close5Gray;
  cv::morphologyEx(gray, close5Gray, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 5)));
  cv::Mat darkBody = effGuard.clone();
  cv::Mat nearDark3 = cv::Mat::zeros(h, w, CV_8U);
  const int dbMaxGray =
      (sample.hasSeedRgb && !isChromatic) ? std::min(126, std::max(72, seedLum - 28)) : 126;
  const int dbFadedGray =
      (sample.hasSeedRgb && !isChromatic) ? std::min(158, std::max(92, seedLum - 20)) : 158;
  for (int y = 0; y < h; ++y) {
    const uchar* gp = gray.ptr<uchar>(y);
    const uchar* c5p = close5Gray.ptr<uchar>(y);
    const uchar* p = img.ptr<uchar>(y);
    uchar* dbp = darkBody.ptr<uchar>(y);
    uchar* ndp = nearDark3.ptr<uchar>(y);
    for (int x = 0; x < w; ++x) {
      if (gp[x] < 120) ndp[x] = 255;
      const int b = p[3 * x], g = p[3 * x + 1], r = p[3 * x + 2];
      const int spread = std::max({b, g, r}) - std::min({b, g, r});
      if ((gp[x] < dbMaxGray && spread < 46) ||
          (gp[x] < dbFadedGray && spread < 36 && ((int)c5p[x] - (int)gp[x]) >= 52)) {
        dbp[x] = 255;
      }
    }
  }
  cv::Mat textExcl3, darkText5;
  cv::dilate(nearDark3, nearDark3, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
  cv::dilate(darkBody, textExcl3, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
  cv::dilate(darkBody, darkText5, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(7, 7)));

  cv::Mat seedCand = cv::Mat::zeros(h, w, CV_8U);
  for (int y = 0; y < h; ++y) {
    const uchar* sp = smooth.ptr<uchar>(y);
    const uchar* bp = rowBg.ptr<uchar>(y);
    const uchar* grdp = effGuard.ptr<uchar>(y);
    const uchar* tep = textExcl3.ptr<uchar>(y);
    const uchar* scp = hasScope ? scopeMask.ptr<uchar>(y) : nullptr;
    uchar* dst = seedCand.ptr<uchar>(y);
    for (int x = 0; x < w; ++x) {
      if (grdp[x] != 0 || (scp && scp[x] == 0)) continue;
      if (!isChromatic && !sample.hasSeedRgb && tep[x] != 0) continue;
      const int bgLum = ((int)bp[3 * x] + (int)bp[3 * x + 1] * 2 + (int)bp[3 * x + 2]) >> 2;
      const int pxLum = ((int)sp[3 * x] + (int)sp[3 * x + 1] * 2 + (int)sp[3 * x + 2]) >> 2;
      if (bgLum < (sample.hasSeedRgb ? 40 : 155) || pxLum < minPxLum) continue;
      const float db = (float)bp[3 * x] - (float)sp[3 * x];
      const float dg = (float)bp[3 * x + 1] - (float)sp[3 * x + 1];
      const float dr = (float)bp[3 * x + 2] - (float)sp[3 * x + 2];
      if (std::max({-db, -dg, -dr}) >= 8.0f) continue;
      const float dPar = db * uVec[0] + dg * uVec[1] + dr * uVec[2];
      if (dPar > maxAllowProj) continue;
      const float dPerpSq = std::max(0.0f, db * db + dg * dg + dr * dr - dPar * dPar);
      const float tau = std::max(baseTauPerp, 0.30f * dPar);
      if (sample.hasSeedRgb) {
        const float rb = (float)sp[3 * x] - (float)sample.seedB;
        const float rg = (float)sp[3 * x + 1] - (float)sample.seedG;
        const float rr = (float)sp[3 * x + 2] - (float)sample.seedR;
        const float rgbDistSq = rb * rb + rg * rg + rr * rr;
        const bool directRgb = (rgbDistSq <= rgbTolSq);
        if (!isChromatic && tep[x] != 0 && (!directRgb || pxLum < std::max(104, seedLum - 20))) {
          continue;
        }
        const float reqMinPar = directRgb ? std::min(minSeedProj, noiseFloor + 1.5f) : minSeedProj;
        if (dPar < reqMinPar) continue;
        if (directRgb) {
          if (dPerpSq <= (tau * 1.65f) * (tau * 1.65f)) dst[x] = 255;
        } else if (isChromatic && dPerpSq <= (tau * 0.95f) * (tau * 0.95f)) {
          dst[x] = 255;
        } else if ((rgbDistSq <= rgbWideSq || std::fabs(dPar - sample.medProj) <= rgbTol * 0.85f) &&
                   dPerpSq <= (tau * 0.85f) * (tau * 0.85f)) {
          dst[x] = 255;
        }
      } else {
        if (dPar < minSeedProj) continue;
        if (dPerpSq <= tau * tau) dst[x] = 255;
      }
    }
  }

  const cv::Mat thinGridUs = !isChromatic ? buildThinGridLineGuard(gray, rowBg) : cv::Mat();
  if (!thinGridUs.empty()) seedCand.setTo(0, thinGridUs);
  // Strip long thin straight H/V rule fragments (>= 80 px) on neutral watermarks.
  if (!isChromatic) {
    cv::Mat thickC, thinC, hSeg, vSeg;
    cv::morphologyEx(seedCand, thickC, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
    cv::subtract(seedCand, thickC, thinC);
    cv::morphologyEx(thinC, hSeg, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(std::max(80, w / 12), 1)));
    cv::morphologyEx(thinC, vSeg, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, std::max(80, h / 10))));
    seedCand.setTo(0, hSeg);
    seedCand.setTo(0, vSeg);
  }
  if (rawNoise >= 1 && !sample.connectedOnly) {
    cv::morphologyEx(seedCand, seedCand, cv::MORPH_OPEN,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(2, 2)));
  }
  const int minTotalCand = sample.connectedOnly ? 4 : 12;
  if (cv::countNonZero(seedCand) < minTotalCand) return false;

  cv::Mat accCore = cv::Mat::zeros(h, w, CV_8U);
  int accepted = 0;

  if (sample.connectedOnly) {
    // Continuous connected-block selection from the user's clicked/dragged point(s):
    // bridges intra-character gaps and dark text / table gridlines that cross over the watermark
    // stroke, while stopping cleanly at open white paper so unrelated areas are never touched.
    const int closeK =
        std::clamp((int)std::lround(std::max(strokeW * 2.6f, (float)std::min(w, h) * 0.024f)) | 1,
                   15, 29);
    cv::Mat seedClosed;
    cv::morphologyEx(seedCand, seedClosed, cv::MORPH_CLOSE,
                     cv::getStructuringElement(cv::MORPH_RECT, cv::Size(closeK, closeK)));

    cv::Mat contentBridge = darkBody | guard;
    if (!thinGridUs.empty()) cv::bitwise_or(contentBridge, thinGridUs, contentBridge);
    cv::dilate(contentBridge, contentBridge,
               cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
    const int bridgeK =
        std::clamp((int)std::lround(std::max(strokeW * 2.2f, 15.0f)) | 1, 15, 29);
    cv::Mat seedReach;
    cv::dilate(seedClosed, seedReach,
               cv::getStructuringElement(cv::MORPH_RECT, cv::Size(bridgeK, bridgeK)));
    cv::Mat connMask = seedClosed | (seedReach & contentBridge);

    cv::Mat labels, stats, centroids;
    const int nComp =
        cv::connectedComponentsWithStats(connMask, labels, stats, centroids, 8, CV_32S);
    std::vector<uint8_t> selected((size_t)nComp, 0);

    auto markSeedPx = [&](int sx, int sy) {
      sx = std::clamp(sx, 0, w - 1);
      sy = std::clamp(sy, 0, h - 1);
      const int lbl0 = labels.at<int>(sy, sx);
      if (lbl0 > 0) {
        selected[(size_t)lbl0] = 1;
        return;
      }
      for (int rad = 1; rad <= 24; ++rad) {
        bool hit = false;
        const int y0 = std::max(0, sy - rad), y1 = std::min(h - 1, sy + rad);
        const int x0 = std::max(0, sx - rad), x1 = std::min(w - 1, sx + rad);
        for (int yy = y0; yy <= y1; ++yy) {
          const int* lp = labels.ptr<int>(yy);
          for (int xx = x0; xx <= x1; ++xx) {
            if (std::abs(xx - sx) != rad && std::abs(yy - sy) != rad) continue;
            if (lp[xx] > 0) {
              selected[(size_t)lp[xx]] = 1;
              hit = true;
            }
          }
        }
        if (hit) break;
      }
    };

    if (!sample.seedPts.empty()) {
      for (size_t i = 0; i < sample.seedPts.size(); ++i) {
        const int x1 = (int)std::lround(std::clamp(sample.seedPts[i].x, 0.0f, 1.0f) * (float)(w - 1));
        const int y1 = (int)std::lround(std::clamp(sample.seedPts[i].y, 0.0f, 1.0f) * (float)(h - 1));
        markSeedPx(x1, y1);
        if (i > 0) {
          const int x0 = (int)std::lround(std::clamp(sample.seedPts[i - 1].x, 0.0f, 1.0f) * (float)(w - 1));
          const int y0 = (int)std::lround(std::clamp(sample.seedPts[i - 1].y, 0.0f, 1.0f) * (float)(h - 1));
          const int steps = std::max(1, (int)std::ceil(std::hypot((double)(x1 - x0), (double)(y1 - y0)) / 4.0));
          for (int s = 1; s < steps; ++s) {
            const float t = (float)s / (float)steps;
            markSeedPx((int)std::lround((float)x0 + t * (float)(x1 - x0)),
                       (int)std::lround((float)y0 + t * (float)(y1 - y0)));
          }
        }
      }
    } else if (sample.normX >= 0.0f && sample.normY >= 0.0f) {
      markSeedPx((int)std::lround(sample.normX * (float)(w - 1)),
                 (int)std::lround(sample.normY * (float)(h - 1)));
    }

    for (int i = 1; i < nComp; ++i) {
      if (!selected[(size_t)i]) continue;
      const int bx = stats.at<int>(i, cv::CC_STAT_LEFT);
      const int by = stats.at<int>(i, cv::CC_STAT_TOP);
      const int bw = stats.at<int>(i, cv::CC_STAT_WIDTH);
      const int bh = stats.at<int>(i, cv::CC_STAT_HEIGHT);
      const cv::Rect box(bx, by, bw, bh);
      cv::Mat compRaw = (seedCand(box) > 0) & (labels(box) == i);
      if (cv::countNonZero(compRaw) < 4) continue;
      accCore(box).setTo(255, compRaw);
      ++accepted;
    }
  } else {
    // Global hysteresis component filter: connect nearby stroke pieces (5x5), keep every component
    // that has genuine open-cell watermark pixels outside `darkText5` (rejecting isolated text AA
    // halos and solid rectangular status pills).
    cv::Mat seedClosed;
    cv::morphologyEx(seedCand, seedClosed, cv::MORPH_CLOSE,
                     cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(5, 5)));
    cv::Mat labels, stats, centroids;
    const int nComp =
        cv::connectedComponentsWithStats(seedClosed, labels, stats, centroids, 8, CV_32S);
    const int anchorX = std::clamp((int)std::lround(sample.normX * (float)(w - 1)), 0, w - 1);
    const int anchorY = std::clamp((int)std::lround(sample.normY * (float)(h - 1)), 0, h - 1);
    const int minFreePx = hasScope ? 4 : (isChromatic ? 8 : 16);

    for (int i = 1; i < nComp; ++i) {
      const int bx = stats.at<int>(i, cv::CC_STAT_LEFT);
      const int by = stats.at<int>(i, cv::CC_STAT_TOP);
      const int bw = stats.at<int>(i, cv::CC_STAT_WIDTH);
      const int bh = stats.at<int>(i, cv::CC_STAT_HEIGHT);
      const cv::Rect box(bx, by, bw, bh);
      cv::Mat compRaw = (seedCand(box) > 0) & (labels(box) == i);
      const int pxCnt = cv::countNonZero(compRaw);
      if (pxCnt < (hasScope ? 4 : 10)) continue;

      const bool hitsAnchor =
          (sample.normX >= 0.0f && box.contains(cv::Point(anchorX, anchorY)));
      if (!hitsAnchor && !hasScope) {
        const int freePx = cv::countNonZero(compRaw & (darkText5(box) == 0));
        if (freePx < minFreePx) continue;
        if (!isChromatic && (double)freePx / (double)pxCnt < 0.28) continue;
        // Reject solid single-row rectangular status pills (e.g. colored "已完成" badges).
        const double fill = (double)pxCnt / (double)(bw * bh);
        if (fill > 0.72 && bw >= 36 && bw <= 160 && bh >= 14 && bh <= 44 &&
            (double)bw / (double)bh >= 1.6) {
          continue;
        }
      }
      accCore(box).setTo(255, compRaw);
      ++accepted;
    }
  }
  if (accepted == 0) return false;

  // Bridge 3x3 text-halo cutouts inside accepted strokes and expand 5x5 onto matching low-contrast
  // antialiased watermark fringes right up to `guard`.
  cv::Mat bridged, dil5;
  cv::morphologyEx(accCore, bridged, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(7, 7)));
  const int dilK = sample.hasSeedRgb ? 7 : 5;
  cv::dilate(bridged, dil5, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(dilK, dilK)));
  cv::Mat accMask = accCore.clone();
  const float fringeMin = (rawNoise == 0) ? 1.2f : std::max(2.0f, (float)noiseBias * 1.5f + 1.0f);
  for (int y = 0; y < h; ++y) {
    const uchar* dp = dil5.ptr<uchar>(y);
    const uchar* brp = bridged.ptr<uchar>(y);
    const uchar* grdp = effGuard.ptr<uchar>(y);
    const uchar* scp = hasScope ? scopeMask.ptr<uchar>(y) : nullptr;
    const uchar* sp = smooth.ptr<uchar>(y);
    const uchar* bp = rowBg.ptr<uchar>(y);
    uchar* ap = accMask.ptr<uchar>(y);
    for (int x = 0; x < w; ++x) {
      if (ap[x] != 0 || dp[x] == 0 || grdp[x] != 0 || (scp && scp[x] == 0)) continue;
      const int pxLum = ((int)sp[3 * x] + (int)sp[3 * x + 1] * 2 + (int)sp[3 * x + 2]) >> 2;
      const int minFringeLum = sample.hasSeedRgb ? minPxLum : (brp[x] != 0 ? 106 : 126);
      if (!isChromatic && pxLum < minFringeLum) continue;
      const float db = (float)bp[3 * x] - (float)sp[3 * x];
      const float dg = (float)bp[3 * x + 1] - (float)sp[3 * x + 1];
      const float dr = (float)bp[3 * x + 2] - (float)sp[3 * x + 2];
      const float dPar = db * uVec[0] + dg * uVec[1] + dr * uVec[2];
      if (dPar < fringeMin || dPar > maxAllowProj * (sample.hasSeedRgb ? 1.18f : 1.12f)) continue;
      const float dPerpSq = std::max(0.0f, db * db + dg * dg + dr * dr - dPar * dPar);
      const float tau = std::max(baseTauPerp * (sample.hasSeedRgb ? 1.55f : 1.22f),
                                 (sample.hasSeedRgb ? 0.48f : 0.36f) * dPar);
      if (dPerpSq <= tau * tau) ap[x] = 255;
    }
  }
  if (!effGuard.empty()) accMask.setTo(0, effGuard);

  const cv::Rect bounds = cv::boundingRect(accMask);
  if (bounds.width <= 0 || bounds.height <= 0) return false;
  if (!thinGridUs.empty()) accMask.setTo(0, thinGridUs);
  cv::Mat cleanBg = interpolateMaskedRowBg(rowBg, gray, accMask, bounds, 220);
  cv::max(cleanBg, rowBg(bounds), cleanBg);

  for (int ry = 0; ry < bounds.height; ++ry) {
    const int y = bounds.y + ry;
    uchar* p = img.ptr<uchar>(y) + bounds.x * 3;
    const uchar* smp = smooth.ptr<uchar>(y) + bounds.x * 3;
    const uchar* bp = cleanBg.ptr<uchar>(ry);
    const uchar* mp = accMask.ptr<uchar>(y) + bounds.x;
    const uchar* ndp = nearDark3.ptr<uchar>(y) + bounds.x;
    for (int rx = 0; rx < bounds.width; ++rx) {
      if (mp[rx] == 0) continue;
      if (sample.hasSeedRgb && ndp[rx] == 0) {
        // Open-paper user-picked watermark pixel: restore directly to clean background + paper
        // grain so JPEG ringing, antialiasing, or chromatic off-line residuals vanish completely.
        for (int c = 0; c < 3; ++c) {
          const float orig = (float)p[3 * rx + c];
          const float grain = (rawNoise >= 1) ? (orig - (float)smp[3 * rx + c]) : 0.0f;
          const float rest = std::max(orig, (float)bp[3 * rx + c] + grain);
          p[3 * rx + c] = (uchar)std::clamp((int)std::lround(rest), 0, 255);
        }
        continue;
      }
      const float db = (float)bp[3 * rx] - (float)smp[3 * rx];
      const float dg = (float)bp[3 * rx + 1] - (float)smp[3 * rx + 1];
      const float dr = (float)bp[3 * rx + 2] - (float)smp[3 * rx + 2];
      const float dPar = db * uVec[0] + dg * uVec[1] + dr * uVec[2];
      if (dPar <= 0.25f) continue;
      const float remPar = std::min(dPar, maxAllowProj * 1.15f);
      for (int c = 0; c < 3; ++c) {
        const float orig = (float)p[3 * rx + c];
        const float grain = (rawNoise >= 1) ? (orig - (float)smp[3 * rx + c]) : 0.0f;
        const float hi = std::max(orig, (float)bp[3 * rx + c] + grain);
        const float rest =
            std::clamp((float)smp[3 * rx + c] + remPar * uVec[c] + grain, orig, hi);
        p[3 * rx + c] = (uchar)std::clamp((int)std::lround(rest), 0, 255);
      }
    }
  }

  // Global 2-point dark-ink un-lifting across text characters crossed by the sampled watermark.
  if (sample.p85Proj >= 12.0f) {
    const float peakD[3] = {sample.p85Proj * uVec[0], sample.p85Proj * uVec[1],
                            sample.p85Proj * uVec[2]};
    const cv::Mat coreInkSub = buildCoreInkMask(gray(bounds));
    std::vector<uchar> darkIn[3], darkOut[3];
    for (int c = 0; c < 3; ++c) {
      darkIn[c].reserve(2048);
      darkOut[c].reserve(4096);
    }
    for (int ry = 0; ry < bounds.height; ++ry) {
      const int y = bounds.y + ry;
      const uchar* cip = coreInkSub.ptr<uchar>(ry);
      const uchar* gp = gray.ptr<uchar>(y) + bounds.x;
      const uchar* ip = img.ptr<uchar>(y) + bounds.x * 3;
      const uchar* brp = bridged.ptr<uchar>(y) + bounds.x;
      const uchar* dp5 = dil5.ptr<uchar>(y) + bounds.x;
      for (int rx = 0; rx < bounds.width; ++rx) {
        if (cip[rx] == 0) continue;
        if (brp[rx] != 0 && gp[rx] < 108) {
          for (int c = 0; c < 3; ++c) darkIn[c].push_back(ip[3 * rx + c]);
        } else if (dp5[rx] == 0 && gp[rx] < 55 && darkOut[0].size() < 4096) {
          for (int c = 0; c < 3; ++c) darkOut[c].push_back(ip[3 * rx + c]);
        }
      }
    }
    float cWm[3] = {0.0f, 0.0f, 0.0f}, inkFloor[3] = {0.0f, 0.0f, 0.0f};
    float maxDInk = 0.0f, aEst = 0.0f;
    estimateWatermarkPaint2Pt(darkIn, darkOut, peakD, cWm, inkFloor, &maxDInk, &aEst);
    if (aEst >= 0.04f && (cWm[0] > 1.0f || cWm[1] > 1.0f || cWm[2] > 1.0f)) {
      const float maxDown = 1.25f * maxDInk;
      for (int ry = 0; ry < bounds.height; ++ry) {
        const int y = bounds.y + ry;
        const uchar* brp = bridged.ptr<uchar>(y) + bounds.x;
        const uchar* gp = gray.ptr<uchar>(y) + bounds.x;
        const uchar* scp = hasScope ? (scopeMask.ptr<uchar>(y) + bounds.x) : nullptr;
        uchar* p = img.ptr<uchar>(y) + bounds.x * 3;
        for (int rx = 0; rx < bounds.width; ++rx) {
          if (brp[rx] == 0 || gp[rx] >= 112 || (scp && scp[rx] == 0)) continue;
          const float taper =
              (gp[rx] <= 86) ? 1.0f : std::clamp((112.0f - (float)gp[rx]) / 26.0f, 0.0f, 1.0f);
          for (int c = 0; c < 3; ++c) {
            const float orig = (float)p[3 * rx + c];
            if (orig >= cWm[c]) continue;
            const float rawRest = (orig - aEst * cWm[c]) / std::max(0.28f, 1.0f - aEst);
            const float capped = std::max({rawRest, inkFloor[c], orig - maxDown});
            const float rest = orig - taper * (orig - std::min(orig, capped));
            p[3 * rx + c] = (uchar)std::clamp((int)std::lround(rest), 0, 255);
          }
        }
      }
    }
  }
  return true;
}

// Regime 2 Stage C (User-Confirmed Global Dominant Color-Line Residual Unmixing):
// Activates ONLY when the user explicitly requests watermark removal (`userExplicit == true`).
// Sweeps up perspective-warped photo watermarks ("23_photo"), scattered multi-angle tiles, or
// foreshortened residuals whose 3D RGB Color-Line absorption is coherent across >= 5 spatial
// table sectors while strictly rejecting body text, ClearType fringes, and zebra/status fills.
inline bool removeDominantResidualWatermark(cv::Mat& img, const cv::Mat& grayIn,
                                            const cv::Mat& guardIn, float tolerance = 34.0f,
                                            const cv::Mat& scopeMask = cv::Mat()) {
  const int h = img.rows, w = img.cols;
  if (h < 140 || w < 140) return false;

  cv::Mat gray = grayIn;
  if (gray.empty() || gray.size() != img.size()) cv::cvtColor(img, gray, cv::COLOR_BGR2GRAY);
  if (isDarkBackgroundTable(gray)) {
    cv::Mat invImg = cv::Scalar(255, 255, 255) - img;
    cv::Mat invGray = 255 - gray;
    const cv::Mat invGuard = buildTextAndGridGuard(invImg, invGray);
    if (!removeDominantResidualWatermark(invImg, invGray, invGuard, tolerance, scopeMask)) {
      return false;
    }
    img = cv::Scalar(255, 255, 255) - invImg;
    return true;
  }

  cv::Mat guard = guardIn;
  if (guard.empty() || guard.size() != img.size()) guard = buildTextAndGridGuard(img, gray);
  cv::Mat close5Gray;
  cv::morphologyEx(gray, close5Gray, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 5)));
  cv::Mat darkBody = guard.clone();
  for (int y = 0; y < h; ++y) {
    const uchar* gp = gray.ptr<uchar>(y);
    const uchar* c5p = close5Gray.ptr<uchar>(y);
    const uchar* p = img.ptr<uchar>(y);
    uchar* dbp = darkBody.ptr<uchar>(y);
    for (int x = 0; x < w; ++x) {
      const int b = p[3 * x], g = p[3 * x + 1], r = p[3 * x + 2];
      const int spread = std::max({b, g, r}) - std::min({b, g, r});
      if ((gp[x] < 130 && spread < 46) ||
          (gp[x] < 160 && spread < 36 && ((int)c5p[x] - (int)gp[x]) >= 50) ||
          (std::max({b, g, r}) >= 135 && spread >= 48 && std::min({b, g, r}) <= 190)) {
        dbp[x] = 255;
      }
    }
  }
  cv::Mat darkText7;
  cv::dilate(darkBody, darkText7, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(9, 9)));

  const int rawNoise = probePaperGrainRange(gray, darkText7);
  cv::Mat smooth;
  if (rawNoise >= 1) {
    cv::GaussianBlur(img, smooth, cv::Size(3, 3), 0.85);
  } else {
    smooth = img;
  }
  cv::Mat rowBg = buildInkBridgedRowBg(smooth, gray, 65);
  int noiseBias = 0;
  if (rawNoise >= 1) {
    std::vector<int> diffs;
    diffs.reserve(4096);
    const int sy = std::max(2, h / 128);
    const int sx = std::max(2, w / 128);
    for (int y = 0; y < h; y += sy) {
      const uchar* sp = smooth.ptr<uchar>(y);
      const uchar* bp = rowBg.ptr<uchar>(y);
      const uchar* gp = gray.ptr<uchar>(y);
      const uchar* gdp = darkText7.ptr<uchar>(y);
      for (int x = 0; x < w; x += sx) {
        if (gdp[x] != 0 || gp[x] < 150) continue;
        diffs.push_back(std::max({std::max(0, (int)bp[3 * x] - (int)sp[3 * x]),
                                  std::max(0, (int)bp[3 * x + 1] - (int)sp[3 * x + 1]),
                                  std::max(0, (int)bp[3 * x + 2] - (int)sp[3 * x + 2])}));
      }
    }
    if (diffs.size() >= 32) {
      const size_t i50 = diffs.size() / 2;
      std::nth_element(diffs.begin(), diffs.begin() + (std::ptrdiff_t)i50, diffs.end());
      noiseBias = diffs[i50];
    }
    if (noiseBias > 0) {
      cv::subtract(rowBg, cv::Scalar(noiseBias, noiseBias, noiseBias), rowBg);
    }
  }

  const int minD = (rawNoise == 0) ? 5 : std::max(10, noiseBias * 3 + 6);
  const bool hasScope = !scopeMask.empty() && scopeMask.size() == img.size();
  cv::Mat openCand = cv::Mat::zeros(h, w, CV_8U);
  int openCellPx = 0;
  for (int y = 0; y < h; ++y) {
    const uchar* sp = smooth.ptr<uchar>(y);
    const uchar* bp = rowBg.ptr<uchar>(y);
    const uchar* dtp = darkText7.ptr<uchar>(y);
    const uchar* scp = hasScope ? scopeMask.ptr<uchar>(y) : nullptr;
    uchar* cp = openCand.ptr<uchar>(y);
    for (int x = 0; x < w; ++x) {
      if (dtp[x] != 0 || (scp && scp[x] == 0)) continue;
      const int bgLum = ((int)bp[3 * x] + (int)bp[3 * x + 1] * 2 + (int)bp[3 * x + 2]) >> 2;
      if (bgLum < 172) continue;
      ++openCellPx;
      const int b = sp[3 * x], g = sp[3 * x + 1], r = sp[3 * x + 2];
      const int pxLum = (b + g * 2 + r) >> 2;
      if (pxLum < 130) continue;
      if (std::max({b - (int)bp[3 * x], g - (int)bp[3 * x + 1], r - (int)bp[3 * x + 2]}) >= 7) {
        continue;
      }
      const int dmax =
          std::max({(int)bp[3 * x] - b, (int)bp[3 * x + 1] - g, (int)bp[3 * x + 2] - r});
      if (dmax >= minD && dmax <= 115) cp[x] = 255;
    }
  }
  if (openCellPx < 1000) return false;

  // Strip straight rules, tiny 1-2px scan grain speckles, and solid rectangular fills/pills.
  cv::Mat hSeg, vSeg;
  cv::morphologyEx(openCand, hSeg, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(std::max(70, w / 12), 1)));
  cv::morphologyEx(openCand, vSeg, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, std::max(70, h / 10))));
  openCand.setTo(0, hSeg);
  openCand.setTo(0, vSeg);
  cv::morphologyEx(openCand, openCand, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(rawNoise >= 1 ? 3 : 2,
                                                                      rawNoise >= 1 ? 3 : 2)));

  cv::Mat cLabels, cStats, cCentroids;
  const int cn =
      cv::connectedComponentsWithStats(openCand, cLabels, cStats, cCentroids, 8, CV_32S);
  cv::Mat filteredCand = cv::Mat::zeros(h, w, CV_8U);
  int sectorHits[16] = {0};
  std::vector<float> vB, vG, vR;
  vB.reserve(4096);
  vG.reserve(4096);
  vR.reserve(4096);

  for (int i = 1; i < cn; ++i) {
    const int bx = cStats.at<int>(i, cv::CC_STAT_LEFT);
    const int by = cStats.at<int>(i, cv::CC_STAT_TOP);
    const int bw = cStats.at<int>(i, cv::CC_STAT_WIDTH);
    const int bh = cStats.at<int>(i, cv::CC_STAT_HEIGHT);
    const int area = cStats.at<int>(i, cv::CC_STAT_AREA);
    if (area < 24 || (bw < 8 && bh < 8)) continue;
    const double fill = (double)area / (double)(bw * bh);
    if ((fill > 0.52 && bw >= 28) || (bw >= w / 3 && (double)bw / (double)std::max(1, bh) >= 3.0)) continue;
    const cv::Rect box(bx, by, bw, bh);
    cv::Mat m = (cLabels(box) == i);
    filteredCand(box).setTo(255, m);
    const int sec = std::min(3, ((by + bh / 2) * 4) / h) * 4 +
                    std::min(3, ((bx + bw / 2) * 4) / w);
    sectorHits[sec] += area;
    for (int ry = 0; ry < bh; ry += 2) {
      const uchar* mp = m.ptr<uchar>(ry);
      const uchar* sp = smooth.ptr<uchar>(by + ry) + bx * 3;
      const uchar* bp = rowBg.ptr<uchar>(by + ry) + bx * 3;
      for (int rx = 0; rx < bw; rx += 2) {
        if (mp[rx] == 0) continue;
        vB.push_back((float)std::max(0, (int)bp[3 * rx] - (int)sp[3 * rx]));
        vG.push_back((float)std::max(0, (int)bp[3 * rx + 1] - (int)sp[3 * rx + 1]));
        vR.push_back((float)std::max(0, (int)bp[3 * rx + 2] - (int)sp[3 * rx + 2]));
      }
    }
  }
  const int candPx = cv::countNonZero(filteredCand);
  int activeSectors = 0;
  for (int s = 0; s < 16; ++s) {
    if (sectorHits[s] >= 48) ++activeSectors;
  }
  if (candPx < 240 || activeSectors < 6 || (double)candPx > 0.28 * (double)openCellPx ||
      vB.size() < 64) {
    return false;
  }

  auto vecMed = [](std::vector<float> v) -> float {
    const size_t m = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + (std::ptrdiff_t)m, v.end());
    return v[m];
  };
  float u0 = vecMed(vB), u1 = vecMed(vG), u2 = vecMed(vR);
  const float uLen = std::sqrt(u0 * u0 + u1 * u1 + u2 * u2);
  if (uLen < (float)minD) return false;
  u0 /= uLen;
  u1 /= uLen;
  u2 /= uLen;

  int coherent = 0;
  for (size_t k = 0; k < vB.size(); ++k) {
    const float proj = vB[k] * u0 + vG[k] * u1 + vR[k] * u2;
    const float perpSq =
        std::max(0.0f, vB[k] * vB[k] + vG[k] * vG[k] + vR[k] * vR[k] - proj * proj);
    const float tau = std::max(5.5f, 0.36f * proj);
    if (proj >= (float)minD && perpSq <= tau * tau) ++coherent;
  }
  if ((double)coherent / (double)vB.size() < 0.70) return false;
  WatermarkSample autoSample;
  if (!extractWatermarkSampleFromMask(img, gray, guard, filteredCand, cv::Rect(0, 0, w, h), -1.0f,
                                      -1.0f, &autoSample)) {
    return false;
  }
  return removeUserSampledWatermark(img, gray, guard, autoSample, tolerance, scopeMask);
}

// Unified Regime-2 (User-Confirmed) watermark removal pipeline:
//   1. High-recall 3-pass periodic lattice decompositing (`userExplicit = true`)
//   2. Relaxed non-periodic archetype & guilloche wave removal (`userExplicit = true`)
//   3. Stage C global dominant Color-Line residual sweep (recovers perspective-warped photo
//      watermarks like `23_photo` or scattered non-lattice tiles missed by translational DFT).
inline bool runUserConfirmedWatermarkPipeline(cv::Mat& img, const cv::Mat& bg,
                                              const cv::Mat& grayIn, const cv::Mat& lab,
                                              const cv::Mat& guardIn, float tolerance = 34.0f,
                                              const cv::Mat& scopeMask = cv::Mat()) {
  const float strengthScale = std::clamp(tolerance, 10.0f, 80.0f) / 34.0f;
  const bool hasScope = !scopeMask.empty() && scopeMask.size() == img.size();
  cv::Mat curGray = grayIn;
  if (curGray.empty() || curGray.size() != img.size()) {
    cv::cvtColor(img, curGray, cv::COLOR_BGR2GRAY);
  }
  bool changed = false;
  if (!hasScope) {
    changed = detectAndRemovePeriodicWatermark(img, bg, curGray, lab, guardIn,
                                               /*probeOnly=*/false, /*userExplicit=*/true,
                                               strengthScale);
    if (changed) cv::cvtColor(img, curGray, cv::COLOR_BGR2GRAY);
  }
  if (!changed || (img.rows < 2400 && img.cols < 2400)) {
    if (detectAndRemoveNonPeriodicWatermark(img, curGray, guardIn, scopeMask, /*probeOnly=*/false,
                                            /*wavesOnly=*/changed, /*userExplicit=*/true,
                                            strengthScale)) {
      changed = true;
      cv::cvtColor(img, curGray, cv::COLOR_BGR2GRAY);
    }
  }
  // Stage C sweeps up perspective-foreshortened tiles (e.g. tilted phone photos) or scattered
  // non-lattice watermarks when the user explicitly requested watermark removal.
  if (!changed && img.rows < 3200 && img.cols < 3200) {
    if (removeDominantResidualWatermark(img, curGray, guardIn, tolerance, scopeMask)) {
      changed = true;
    }
  }
  return changed;
}

}  // namespace editor_detail

// Builds or refreshes the precomputed cleanup cache.
// Pass maxLongEdge = 0 for full-resolution recognition; for GUI preview, pass the GPU max
// texture edge (e.g. 16384) and a total pixel budget so super-long screenshots stay razor sharp
// instead of being crushed down to a tiny width.
inline bool buildCleanupCache(const cv::Mat& srcBgr, int rotateQuarter, int maxLongEdge,
                              CleanupPrecompCache* cache, int64_t maxPixels = 20000000) {
  if (!cache || srcBgr.empty()) return false;
  const int q = ((rotateQuarter % 4) + 4) % 4;
  if (cache->valid() && cache->rotateQuarter == q && cache->maxLongEdge == maxLongEdge) {
    return true;
  }
  cv::Mat rot = editor_detail::applyQuarterRotation(srcBgr, q);
  if (rot.empty() || rot.rows < 8 || rot.cols < 8) return false;

  double s = 1.0;
  if (maxLongEdge > 0) {
    if (std::max(rot.rows, rot.cols) > maxLongEdge) {
      s = std::min(s, (double)maxLongEdge / (double)std::max(rot.rows, rot.cols));
    }
    const int64_t totalPx = (int64_t)rot.rows * (int64_t)rot.cols;
    if (maxPixels > 0 && totalPx > maxPixels) {
      s = std::min(s, std::sqrt((double)maxPixels / (double)totalPx));
    }
  }
  if (s < 0.999) {
    cv::resize(rot, cache->workBgr,
               cv::Size(std::max(8, (int)std::lround(rot.cols * s)),
                        std::max(8, (int)std::lround(rot.rows * s))),
               0, 0, cv::INTER_AREA);
  } else {
    cache->workBgr = rot.clone();
  }
  cache->rotateQuarter = q;
  cache->maxLongEdge = maxLongEdge;
  cache->bg = editor_detail::estimateLocalPaperBg(cache->workBgr);
  cv::cvtColor(cache->workBgr, cache->gray, cv::COLOR_BGR2GRAY);
  cache->lab.release();
  cache->guard = editor_detail::buildTextAndGridGuard(cache->workBgr, cache->gray);
  cache->redBorderGuard = editor_detail::buildRedBorderGuard(cache->workBgr);
  cache->periodicWmTried = false;
  cache->periodicWmOk = false;
  cache->nonPeriodicWmOk = false;
  cache->periodicWmCleaned.release();
  cache->explicitWmTried = false;
  cache->explicitWmOk = false;
  cache->explicitWmTol = -1.0f;
  cache->explicitWmCleaned.release();
  cache->stampDetectTried = false;
  cache->stampFoundRed = false;
  cache->stampFoundBlue = false;
  cache->autoRedStampMask.release();
  cache->autoBlueStampMask.release();
  cache->baseCleanedValid = false;
  cache->baseCleanedKeyHash = 0;
  cache->baseCleanedBgr.release();
  return true;
}

// Samples a representative 5x5 median color at normalized (normX, normY).
// Sets `*isNearPaperBg = true` when the clicked pixel is almost identical to paper white.
inline bool sampleColorFromCache(const CleanupPrecompCache& cache, float normX, float normY,
                                 ColorSample* out, bool* isNearPaperBg = nullptr) {
  if (!cache.valid() || !out) return false;
  const cv::Mat& rot = cache.workBgr;
  const int h = rot.rows, w = rot.cols;
  const float nx = std::clamp(normX, 0.0f, 1.0f);
  const float ny = std::clamp(normY, 0.0f, 1.0f);
  const int cx = std::clamp((int)std::lround(nx * (float)(w - 1)), 0, w - 1);
  const int cy = std::clamp((int)std::lround(ny * (float)(h - 1)), 0, h - 1);

  std::vector<uchar> bs, gs, rs;
  bs.reserve(25);
  gs.reserve(25);
  rs.reserve(25);
  for (int dy = -2; dy <= 2; ++dy) {
    const int y = std::clamp(cy + dy, 0, h - 1);
    const uchar* p = rot.ptr<uchar>(y);
    for (int dx = -2; dx <= 2; ++dx) {
      const int x = std::clamp(cx + dx, 0, w - 1);
      bs.push_back(p[3 * x]);
      gs.push_back(p[3 * x + 1]);
      rs.push_back(p[3 * x + 2]);
    }
  }
  auto med = [](std::vector<uchar>& v) -> uchar {
    const size_t mid = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + (std::ptrdiff_t)mid, v.end());
    return v[mid];
  };
  const uchar b = med(bs), g = med(gs), r = med(rs);
  *out = editor_detail::makeColorSampleFromBgr(b, g, r, nx, ny);
  if (isNearPaperBg) {
    const cv::Vec3b bgPx = cache.bg.at<cv::Vec3b>(cy, cx);
    const int diff = std::abs((int)b - (int)bgPx[0]) + std::abs((int)g - (int)bgPx[1]) +
                     std::abs((int)r - (int)bgPx[2]);
    *isNearPaperBg = (diff < 18);
  }
  return true;
}

inline bool sampleColorAtNorm(const cv::Mat& srcBgr, int rotateQuarter, float normX, float normY,
                              ColorSample* out) {
  CleanupPrecompCache tmp;
  if (!buildCleanupCache(srcBgr, rotateQuarter, 0, &tmp)) return false;
  return sampleColorFromCache(tmp, normX, normY, out);
}

// Intelligent interference scan for red official seals, blue/purple seals, and watermarks
// (periodic 2D/scrolled lattices, colored/gradient/dark-mode watermarks, and large single stamps).
// Populates cache buffers so one-click Smart Banner execution is instantaneous (<1 ms) and
// never false-triggers on zebra stripes, status badges, red negative numbers, or scan paper noise.
inline SmartCleanupSuggestion autoDetectInterference(const CleanupPrecompCache& cache) {
  SmartCleanupSuggestion res;
  if (!cache.valid()) return res;

  if (!cache.periodicWmTried) {
    cache.periodicWmTried = true;
    cv::Mat tmp = cache.workBgr.clone();
    cache.periodicWmOk = editor_detail::detectAndRemovePeriodicWatermark(
        tmp, cache.bg, cache.gray, cache.lab, cache.guard);
    cv::Mat tmpGray;
    if (cache.periodicWmOk) {
      cv::cvtColor(tmp, tmpGray, cv::COLOR_BGR2GRAY);
    } else {
      tmpGray = cache.gray;
    }
    if (!cache.periodicWmOk || (tmp.rows < 2000 && tmp.cols < 2000)) {
      cache.nonPeriodicWmOk = editor_detail::detectAndRemoveNonPeriodicWatermark(
          tmp, tmpGray, cache.guard, cv::Mat(), /*probeOnly=*/false,
          /*wavesOnly=*/cache.periodicWmOk);
    }
    // Deep-learning watermark / logo detection (WatermarkDet_YOLO11) + Big-LaMa inpainting
    // for compact opaque logos/graphics missed by translucent unblending.
    if (hasNeuralInpaintModel()) {
      std::vector<WatermarkBox> wmBoxes;
      if (tryNeuralDetectWatermarks(tmp, wmBoxes, 0.58) && !wmBoxes.empty()) {
        cv::Mat neuralMask = cv::Mat::zeros(tmp.rows, tmp.cols, CV_8U);
        const double imgArea = static_cast<double>(tmp.cols) * static_cast<double>(tmp.rows);
        for (const auto& wb : wmBoxes) {
          const cv::Rect rc = wb.rect & cv::Rect(0, 0, tmp.cols, tmp.rows);
          const double areaFrac = imgArea > 0.0 ? (static_cast<double>(rc.area()) / imgArea) : 1.0;
          if (rc.width < 16 || rc.height < 16 || areaFrac > 0.30) continue;
          int maskedPx = 0;
          for (int y = rc.y; y < rc.y + rc.height; ++y) {
            const uchar* p = tmp.ptr<uchar>(y);
            const uchar* bp = cache.bg.ptr<uchar>(y);
            const uchar* gp = cache.guard.ptr<uchar>(y);
            uchar* mp = neuralMask.ptr<uchar>(y);
            for (int x = rc.x; x < rc.x + rc.width; ++x) {
              if (gp[x] > 0) continue;
              const int diff = std::abs((int)p[3 * x] - (int)bp[3 * x]) +
                               std::abs((int)p[3 * x + 1] - (int)bp[3 * x + 1]) +
                               std::abs((int)p[3 * x + 2] - (int)bp[3 * x + 2]);
              if (diff >= 24) {
                mp[x] = 255;
                ++maskedPx;
              }
            }
          }
          if (maskedPx < 48) neuralMask(rc).setTo(0);
        }
        if (cv::countNonZero(neuralMask) >= 64) {
          cv::Mat inpainted;
          if (tryNeuralInpaint(tmp, neuralMask, inpainted) && !inpainted.empty()) {
            tmp = std::move(inpainted);
            cache.nonPeriodicWmOk = true;
          }
        }
      }
    }
    if (cache.periodicWmOk || cache.nonPeriodicWmOk) {
      cache.periodicWmCleaned = tmp;
    }
  }

  if (!cache.stampDetectTried) {
    cache.stampDetectTried = true;
    const bool useWmCleaned = !cache.periodicWmCleaned.empty();
    const cv::Mat& stampSrc = useWmCleaned ? cache.periodicWmCleaned : cache.workBgr;
    editor_detail::detectChromaStamps(stampSrc, cache.redBorderGuard, &cache.autoRedStampMask,
                                      &cache.autoBlueStampMask, &cache.stampBlueSample,
                                      useWmCleaned ? cv::Mat() : cache.gray);
    cache.stampFoundRed = !cache.autoRedStampMask.empty();
    cache.stampFoundBlue = !cache.autoBlueStampMask.empty();
  }

  res.foundRedStamp = cache.stampFoundRed;
  res.foundBlueStamp = cache.stampFoundBlue;
  res.foundWatermark = cache.periodicWmOk || cache.nonPeriodicWmOk;
  if (res.foundBlueStamp) {
    res.blueStampSample = cache.stampBlueSample;
  }

  if (res.foundRedStamp) res.summaryZh += L"红章";
  if (res.foundBlueStamp) {
    if (!res.summaryZh.empty()) res.summaryZh += L" + ";
    res.summaryZh += L"蓝章";
  }
  if (res.foundWatermark) {
    if (!res.summaryZh.empty()) res.summaryZh += L" + ";
    res.summaryZh += L"水印";
  }
  return res;
}

// Fast O(N_pts) bounding box for a single stroke (padded by stroke radius + 2px).
inline cv::Rect strokeBoundingRect(const CleanupStroke& st, int w, int h) {
  if (st.pts.empty() || w <= 0 || h <= 0) return cv::Rect();
  const int rad = std::max(2, (int)std::lround(st.radiusNorm * (float)std::min(w, h))) + 2;
  int x0 = w, y0 = h, x1 = 0, y1 = 0;
  for (const auto& pt : st.pts) {
    const int px = (int)std::lround(std::clamp(pt.x, 0.0f, 1.0f) * (float)(w - 1));
    const int py = (int)std::lround(std::clamp(pt.y, 0.0f, 1.0f) * (float)(h - 1));
    x0 = std::min(x0, px - rad);
    y0 = std::min(y0, py - rad);
    x1 = std::max(x1, px + rad + 1);
    y1 = std::max(y1, py + rad + 1);
  }
  x0 = std::clamp(x0, 0, w);
  y0 = std::clamp(y0, 0, h);
  x1 = std::clamp(x1, x0, w);
  y1 = std::clamp(y1, y0, h);
  return cv::Rect(x0, y0, x1 - x0, y1 - y0);
}

// Extracts a physical WatermarkSample (exact RGB + 3D Color-Line signature + seed points) from a
// user click/drag stroke on the preview cache. When `connectedOnly` is true, removal continuously
// erases only watermark-like blocks connected to the user's clicked/dragged point(s).
inline bool extractWatermarkSampleFromStroke(const CleanupPrecompCache& cache,
                                             const CleanupStroke& stroke,
                                             WatermarkSample* out,
                                             bool connectedOnly = true) {
  if (!cache.valid() || !out || stroke.pts.empty()) return false;
  const int h = cache.workBgr.rows, w = cache.workBgr.cols;
  CleanupStroke tmp = stroke;
  if (tmp.pts.size() == 1) {
    const float minDim = (float)std::max(1, std::min(w, h));
    tmp.radiusNorm = std::clamp(8.0f / minDim, 0.004f, 0.012f);
  } else {
    tmp.radiusNorm = std::max(0.006f, tmp.radiusNorm);
  }
  std::vector<CleanupStroke> one{tmp};
  const cv::Mat mask = editor_detail::rasterizeStrokesMask(one, tmp.kind, w, h);
  const cv::Rect bb = strokeBoundingRect(tmp, w, h);
  if (!editor_detail::extractWatermarkSampleFromMask(
          cache.workBgr, cache.gray, cache.guard, mask, bb, stroke.pts.front().x,
          stroke.pts.front().y, out)) {
    return false;
  }
  out->seedPts = stroke.pts;
  out->connectedOnly = connectedOnly;
  return true;
}

// Analyze pixels under a single SmartErase stroke to auto-classify what the user painted over
// (red stamp, colored stamp/watermark, light gray watermark, or dark smudge/annotation).
inline SmartStrokeType analyzeSmartStroke(const CleanupPrecompCache& cache,
                                          CleanupStroke* stroke) {
  if (!cache.valid() || !stroke || stroke->pts.empty()) return SmartStrokeType::HardErase;
  const int h = cache.workBgr.rows, w = cache.workBgr.cols;
  std::vector<CleanupStroke> one{*stroke};
  cv::Mat mask = editor_detail::rasterizeStrokesMask(one, CleanupStrokeKind::SmartErase, w, h);
  cv::Rect bb = strokeBoundingRect(*stroke, w, h);
  if (bb.width <= 0 || bb.height <= 0) {
    stroke->smartType = SmartStrokeType::HardErase;
    return stroke->smartType;
  }

  int redCount = 0;
  int colorCount = 0;
  int wmCount = 0;
  int darkCount = 0;
  int64_t sumB = 0, sumG = 0, sumR = 0;
  const cv::Mat& labRef = cache.ensureLab();
  for (int y = bb.y; y < bb.y + bb.height; ++y) {
    const uchar* mp = mask.ptr<uchar>(y);
    const uchar* p = cache.workBgr.ptr<uchar>(y);
    const uchar* bgp = cache.bg.ptr<uchar>(y);
    const uchar* gp = cache.gray.ptr<uchar>(y);
    const uchar* lp = labRef.ptr<uchar>(y);
    const uchar* gdp = cache.guard.ptr<uchar>(y);
    for (int x = bb.x; x < bb.x + bb.width; ++x) {
      if (mp[x] == 0) continue;
      const int b = p[3 * x], g = p[3 * x + 1], r = p[3 * x + 2];
      const int bgDiff = std::abs(b - (int)bgp[3 * x]) + std::abs(g - (int)bgp[3 * x + 1]) +
                         std::abs(r - (int)bgp[3 * x + 2]);
      if (bgDiff < 14) continue;
      const int maxGB = std::max(g, b);
      const float ca = (float)lp[3 * x + 1] - 128.0f;
      const float cb = (float)lp[3 * x + 2] - 128.0f;
      const float chromaSq = ca * ca + cb * cb;
      if (r >= 115 && (r - maxGB) >= 34 && maxGB <= 232) {
        ++redCount;
      } else if (chromaSq >= 18.0f * 18.0f && gp[x] >= 55) {
        ++colorCount;
        sumB += b;
        sumG += g;
        sumR += r;
      } else if (gdp[x] == 0 && gp[x] >= 122 &&
                 gp[x] <= ((bgp[3 * x] + bgp[3 * x + 1] * 2 + bgp[3 * x + 2]) >> 2) - 5) {
        ++wmCount;
      } else if (gp[x] < 122) {
        ++darkCount;
      }
    }
  }

  if (redCount >= 18 && redCount * 2 >= colorCount) {
    stroke->smartType = SmartStrokeType::RedStamp;
  } else if (colorCount >= 18) {
    stroke->smartType = SmartStrokeType::ColorSample;
    stroke->smartSample = editor_detail::makeColorSampleFromBgr(
        (uint8_t)std::clamp<int64_t>(sumB / colorCount, 0, 255),
        (uint8_t)std::clamp<int64_t>(sumG / colorCount, 0, 255),
        (uint8_t)std::clamp<int64_t>(sumR / colorCount, 0, 255), stroke->pts.front().x,
        stroke->pts.front().y);
    editor_detail::extractWatermarkSampleFromMask(cache.workBgr, cache.gray, cache.guard, mask, bb,
                                                  stroke->pts.front().x, stroke->pts.front().y,
                                                  &stroke->smartWmSample);
  } else if (wmCount >= 16 && wmCount >= darkCount / 2) {
    stroke->smartType = SmartStrokeType::Watermark;
    editor_detail::extractWatermarkSampleFromMask(cache.workBgr, cache.gray, cache.guard, mask, bb,
                                                  stroke->pts.front().x, stroke->pts.front().y,
                                                  &stroke->smartWmSample);
  } else {
    stroke->smartType = SmartStrokeType::HardErase;
  }
  return stroke->smartType;
}

// Fast cleanup execution using precomputed cache (runs in ~3..10 ms on 1280px preview).
// When `allowNeuralInpaint` is true (full-resolution recognition/export or committed edit)
// and LaMa is installed, Erase & SmartErase-Erase strokes use Big-LaMa Fourier inpainting
// instead of local paper-bg blending to cleanly reconstruct table gridlines and fills.
inline cv::Mat applyImageCleanupFast(const CleanupPrecompCache& cache,
                                     const ImageCleanupConfig& cfg, bool applyCrop,
                                     bool allowNeuralInpaint = false) {
  if (!cache.valid()) return cv::Mat();
  if (!cfg.isActive()) return cache.workBgr.clone();

  const int h = cache.workBgr.rows, w = cache.workBgr.cols;
  const bool needColorPass = !cfg.colorSamples.empty() || !cfg.watermarkSamples.empty() ||
                             cfg.autoRedStamp || cfg.autoWatermark;
  const bool needSmartPass = cfg.hasSmartEraseStrokes();
  const bool needErasePass = cfg.hasEraseStrokes();
  const bool needProtectPass = cfg.hasProtectStrokes();
  const bool hasScope = cfg.hasScopeStrokes();

  const float tol = std::clamp(cfg.tolerance, 8.0f, 80.0f);

  // Compute FNV-1a key for the global color/watermark base layer so Erase/Protect/SmartErase
  // strokes reuse the cached base image instead of re-running global watermark/stamp pipelines.
  auto computeBaseLayerHash = [&]() -> uint64_t {
    uint64_t hVal = 14695981039346656037ULL;
    auto mixU64 = [&](uint64_t v) {
      hVal ^= v;
      hVal *= 1099511628211ULL;
    };
    mixU64((uint64_t)(cfg.autoWatermark ? 1 : 0) | ((uint64_t)(cfg.userExplicitWatermark ? 2 : 0)) |
           ((uint64_t)(cfg.autoRedStamp ? 4 : 0)) | ((uint64_t)(cfg.protectText ? 8 : 0)) |
           ((uint64_t)(hasScope ? 16 : 0)));
    mixU64((uint64_t)editor_detail::fastRound(tol * 100.0f));
    mixU64((uint64_t)cfg.colorSamples.size());
    for (const auto& cs : cfg.colorSamples) {
      mixU64(((uint64_t)cs.b) | ((uint64_t)cs.g << 8) | ((uint64_t)cs.r << 16) |
             ((uint64_t)(cs.bestChannel & 7) << 24) |
             ((uint64_t)(cs.normX < 0.0f ? 1 : 0) << 28));
    }
    mixU64((uint64_t)cfg.watermarkSamples.size());
    for (const auto& ws : cfg.watermarkSamples) {
      mixU64((uint64_t)(ws.valid ? 1 : 0) | ((uint64_t)(ws.connectedOnly ? 2 : 0)) |
             ((uint64_t)ws.seedB << 8) | ((uint64_t)ws.seedG << 16) | ((uint64_t)ws.seedR << 24) |
             ((uint64_t)ws.seedPts.size() << 32));
      if (!ws.seedPts.empty()) {
        mixU64((uint64_t)editor_detail::fastRound(ws.seedPts.front().x * 10000.0f));
        mixU64((uint64_t)editor_detail::fastRound(ws.seedPts.front().y * 10000.0f));
        mixU64((uint64_t)editor_detail::fastRound(ws.seedPts.back().x * 10000.0f));
        mixU64((uint64_t)editor_detail::fastRound(ws.seedPts.back().y * 10000.0f));
      }
    }
    if (hasScope) {
      for (const auto& st : cfg.strokes) {
        if (st.kind != CleanupStrokeKind::Scope) continue;
        mixU64((uint64_t)st.pts.size());
        mixU64((uint64_t)editor_detail::fastRound(st.radiusNorm * 10000.0f));
        for (const auto& pt : st.pts) {
          mixU64((uint64_t)editor_detail::fastRound(pt.x * 10000.0f));
          mixU64((uint64_t)editor_detail::fastRound(pt.y * 10000.0f));
        }
      }
    }
    return hVal;
  };

  cv::Mat img;
  if (!needColorPass) {
    img = cache.workBgr.clone();
  } else {
    const uint64_t baseHash = computeBaseLayerHash();
    if (cache.baseCleanedValid && cache.baseCleanedKeyHash == baseHash &&
        !cache.baseCleanedBgr.empty() && cache.baseCleanedBgr.size() == cache.workBgr.size()) {
      img = cache.baseCleanedBgr.clone();
    } else {
      img = cache.workBgr.clone();
      cv::Mat scopeMask;
      if (hasScope) {
        scopeMask =
            editor_detail::rasterizeStrokesMask(cfg.strokes, CleanupStrokeKind::Scope, w, h);
      }

    const cv::Mat& guard = cfg.protectText ? cache.guard : cv::Mat();
    cv::Mat curGray = cache.gray;
    cv::Mat curLab;
    bool refreshed = false;

    // 1) Intelligent periodic & non-periodic watermark removal:
    //    - Passive Auto-Detected regime (`!cfg.userExplicitWatermark`): reuses strict zero-FP cache.
    //    - User-Confirmed regime (`cfg.userExplicitWatermark`): runs 3-pass periodic + relaxed
    //      non-periodic + Stage C residual Color-Line sweep modulated by `tol` (never blocked by a
    //      prior passive `false` cache result!).
    if (cfg.autoWatermark) {
      if (!cfg.userExplicitWatermark) {
        if (!hasScope && cfg.protectText) {
          if (!cache.periodicWmTried) {
            cache.periodicWmTried = true;
            cv::Mat tmp = cache.workBgr.clone();
            cache.periodicWmOk = editor_detail::detectAndRemovePeriodicWatermark(
                tmp, cache.bg, cache.gray, cache.lab, cache.guard);
            cv::Mat tmpGray;
            if (cache.periodicWmOk) {
              cv::cvtColor(tmp, tmpGray, cv::COLOR_BGR2GRAY);
            } else {
              tmpGray = cache.gray;
            }
            if (!cache.periodicWmOk || (tmp.rows < 2000 && tmp.cols < 2000)) {
              cache.nonPeriodicWmOk = editor_detail::detectAndRemoveNonPeriodicWatermark(
                  tmp, tmpGray, cache.guard, cv::Mat(), /*probeOnly=*/false,
                  /*wavesOnly=*/cache.periodicWmOk);
            }
            if (cache.periodicWmOk || cache.nonPeriodicWmOk) {
              cache.periodicWmCleaned = tmp;
            }
          }
          if ((cache.periodicWmOk || cache.nonPeriodicWmOk) && !cache.periodicWmCleaned.empty()) {
            img = cache.periodicWmCleaned.clone();
            refreshed = true;
          }
        } else {
          bool wmChanged = false;
          if (!hasScope) {
            wmChanged = editor_detail::detectAndRemovePeriodicWatermark(img, cache.bg, curGray,
                                                                        curLab, guard);
            if (wmChanged) cv::cvtColor(img, curGray, cv::COLOR_BGR2GRAY);
          }
          if (editor_detail::detectAndRemoveNonPeriodicWatermark(
                  img, curGray, guard, scopeMask, /*probeOnly=*/false, /*wavesOnly=*/wmChanged)) {
            wmChanged = true;
          }
          if (wmChanged) refreshed = true;
        }
      } else {
        if (!hasScope && cfg.protectText) {
          if (!cache.explicitWmTried || std::fabs(cache.explicitWmTol - tol) > 0.25f) {
            cache.explicitWmTried = true;
            cache.explicitWmTol = tol;
            cv::Mat tmp = cache.workBgr.clone();
            cache.explicitWmOk = editor_detail::runUserConfirmedWatermarkPipeline(
                tmp, cache.bg, cache.gray, cache.lab, cache.guard, tol);
            if (cache.explicitWmOk) {
              cache.explicitWmCleaned = tmp;
            } else {
              cache.explicitWmCleaned.release();
            }
          }
          if (cache.explicitWmOk && !cache.explicitWmCleaned.empty()) {
            img = cache.explicitWmCleaned.clone();
            refreshed = true;
          }
        } else {
          if (editor_detail::runUserConfirmedWatermarkPipeline(img, cache.bg, curGray, curLab,
                                                               guard, tol, scopeMask)) {
            refreshed = true;
          }
        }
      }
    }

    // 1.5) Regime 3 (User-Sampled Watermarks): Global 3D Color-Line Matched-Filter Decompositing
    // for every watermark stroke/character explicitly sampled by the user ("选水印" or SmartBrush).
    for (const auto& wmSample : cfg.watermarkSamples) {
      if (!wmSample.valid) continue;
      if (refreshed) {
        cv::cvtColor(img, curGray, cv::COLOR_BGR2GRAY);
        refreshed = false;
      }
      if (editor_detail::removeUserSampledWatermark(img, curGray, guard, wmSample, tol,
                                                    scopeMask)) {
        refreshed = true;
      }
    }

    // 2) Intelligent red-stamp removal (uses structural multi-row seal mask when auto-detected so
    // legitimate red negative numbers in table cells stay untouched; exact transmittance recovery
    // preserves dark text underneath).
    if (cfg.autoRedStamp) {
      if (refreshed) {
        cv::cvtColor(img, curGray, cv::COLOR_BGR2GRAY);
      }
      cv::Mat redMask;
      if (!hasScope) {
        if (!cache.stampDetectTried) {
          cache.stampDetectTried = true;
          const bool useWmCleaned = !cache.periodicWmCleaned.empty();
          const cv::Mat& stampSrc = useWmCleaned ? cache.periodicWmCleaned : cache.workBgr;
          editor_detail::detectChromaStamps(stampSrc, cache.redBorderGuard, &cache.autoRedStampMask,
                                            &cache.autoBlueStampMask, &cache.stampBlueSample,
                                            useWmCleaned ? cv::Mat() : cache.gray);
          cache.stampFoundRed = !cache.autoRedStampMask.empty();
          cache.stampFoundBlue = !cache.autoBlueStampMask.empty();
        }
        if (cache.stampFoundRed && !cache.autoRedStampMask.empty()) {
          redMask = cache.autoRedStampMask.clone();
        }
      }
      if (redMask.empty()) {
        redMask = cv::Mat::zeros(h, w, CV_8U);
        const int minRedDiff = std::clamp((int)std::lround(46.0f - (tol - 28.0f) * 0.6f), 16, 55);
        const int minR = std::clamp((int)std::lround(125.0f - (tol - 28.0f) * 0.7f), 85, 150);
        const bool useRedBorder = !hasScope && !cache.redBorderGuard.empty();
        cv::parallel_for_(cv::Range(0, h), [&](const cv::Range& range) {
          for (int y = range.start; y < range.end; ++y) {
            const uchar* p = img.ptr<uchar>(y);
            const uchar* sp = hasScope ? scopeMask.ptr<uchar>(y) : nullptr;
            const uchar* rb = useRedBorder ? cache.redBorderGuard.ptr<uchar>(y) : nullptr;
            uchar* dst = redMask.ptr<uchar>(y);
            for (int x = 0; x < w; ++x) {
              if (sp && sp[x] == 0) continue;
              if (rb && rb[x] != 0) continue;
              const int b = p[3 * x];
              const int g = p[3 * x + 1];
              const int r = p[3 * x + 2];
              const int maxGB = std::max(g, b);
              if (r >= minR && (r - maxGB) >= minRedDiff && maxGB <= 232) {
                dst[x] = 255;
              }
            }
          }
        });
      }
      if (cv::countNonZero(redMask) > 0) {
        cv::dilate(redMask, redMask, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(3, 3)));
        if (hasScope) cv::bitwise_and(redMask, scopeMask, redMask);
        editor_detail::cleanChromaStampChannelRecovery(img, cache.bg, redMask, /*bestChannel=*/2);
        refreshed = true;
      }
    }

    // 3) User eyedropper & Smart Banner color samples (handles blue/purple seals & custom hues).
    for (const auto& sample : cfg.colorSamples) {
      const bool isChromaStamp = sample.chroma >= 16.0f;
      if (sample.normX < 0.0f && !hasScope && isChromaStamp && sample.bestChannel == 0) {
        if (!cache.stampDetectTried) {
          cache.stampDetectTried = true;
          const bool useWmCleaned = !cache.periodicWmCleaned.empty();
          const cv::Mat& stampSrc = useWmCleaned ? cache.periodicWmCleaned : cache.workBgr;
          editor_detail::detectChromaStamps(stampSrc, cache.redBorderGuard, &cache.autoRedStampMask,
                                            &cache.autoBlueStampMask, &cache.stampBlueSample,
                                            useWmCleaned ? cv::Mat() : cache.gray);
          cache.stampFoundRed = !cache.autoRedStampMask.empty();
          cache.stampFoundBlue = !cache.autoBlueStampMask.empty();
        }
        if (cache.stampFoundBlue && !cache.autoBlueStampMask.empty()) {
          cv::Mat bMask = cache.autoBlueStampMask.clone();
          cv::dilate(bMask, bMask, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(3, 3)));
          editor_detail::cleanChromaStampChannelRecovery(img, cache.bg, bMask, /*bestChannel=*/0);
          refreshed = true;
          continue;
        }
      }
      if (refreshed || curLab.empty()) {
        cv::cvtColor(img, curLab, cv::COLOR_BGR2Lab);
        refreshed = false;
      }
      cv::Mat sampleMask = cv::Mat::zeros(h, w, CV_8U);
      const float maxDist = isChromaStamp ? (tol * 1.15f) : (tol * 0.85f);
      const float maxDistSq = maxDist * maxDist;
      const float lWeight = isChromaStamp ? 0.50f : 0.90f;
      const float abWeight = isChromaStamp ? 1.35f : 1.15f;
      const float minPxChromaSq = std::pow(std::min(10.0f, sample.chroma * 0.35f), 2.0f);

      cv::parallel_for_(cv::Range(0, h), [&](const cv::Range& range) {
        for (int y = range.start; y < range.end; ++y) {
          const uchar* lp = curLab.ptr<uchar>(y);
          const uchar* bgp = cache.bg.ptr<uchar>(y);
          const uchar* p = img.ptr<uchar>(y);
          const uchar* sp = hasScope ? scopeMask.ptr<uchar>(y) : nullptr;
          uchar* dst = sampleMask.ptr<uchar>(y);
          for (int x = 0; x < w; ++x) {
            if (sp && sp[x] == 0) continue;
            const int bgDiff = std::abs((int)p[3 * x] - (int)bgp[3 * x]) +
                               std::abs((int)p[3 * x + 1] - (int)bgp[3 * x + 1]) +
                               std::abs((int)p[3 * x + 2] - (int)bgp[3 * x + 2]);
            if (bgDiff < 18) continue;

            const float dL = ((float)lp[3 * x] - sample.labL) * lWeight;
            const float dA = ((float)lp[3 * x + 1] - sample.labA) * abWeight;
            const float dB = ((float)lp[3 * x + 2] - sample.labB) * abWeight;
            if (dL * dL + dA * dA + dB * dB <= maxDistSq) {
              if (isChromaStamp) {
                const float ca = (float)lp[3 * x + 1] - 128.0f;
                const float cb = (float)lp[3 * x + 2] - 128.0f;
                if (ca * ca + cb * cb < minPxChromaSq) continue;
              }
              dst[x] = 255;
            }
          }
        }
      });

      if (cv::countNonZero(sampleMask) > 0) {
        cv::dilate(sampleMask, sampleMask,
                   cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(3, 3)));
        if (hasScope) cv::bitwise_and(sampleMask, scopeMask, sampleMask);
        if (isChromaStamp) {
          editor_detail::cleanChromaStampChannelRecovery(img, cache.bg, sampleMask,
                                                         sample.bestChannel);
        } else {
          editor_detail::cleanNeutralWatermarkBlend(img, cache.bg, sampleMask, guard);
        }
        refreshed = true;
      }
    }
    cache.baseCleanedValid = true;
    cache.baseCleanedKeyHash = baseHash;
    cache.baseCleanedBgr = img.clone();
    }
  }

  // 3.5) SmartErase brush strokes: locally clean only the detected interference under each stroke
  // while automatically preserving dark text & table borders.
  if (needSmartPass) {
    const cv::Mat& guard = cfg.protectText ? cache.guard : cv::Mat();
    cv::Mat curGray;
    for (const auto& stRaw : cfg.strokes) {
      if (stRaw.kind != CleanupStrokeKind::SmartErase || stRaw.pts.empty()) continue;
      CleanupStroke st = stRaw;
      if (st.smartType == SmartStrokeType::Auto) {
        analyzeSmartStroke(cache, &st);
      }
      std::vector<CleanupStroke> one{st};
      cv::Mat sMask = editor_detail::rasterizeStrokesMask(one, CleanupStrokeKind::SmartErase, w, h);
      cv::Rect bb = strokeBoundingRect(st, w, h);
      if (bb.width <= 0 || bb.height <= 0) continue;
      const int x0 = bb.x, y0 = bb.y, x1 = bb.x + bb.width, y1 = bb.y + bb.height;

      if (st.smartType == SmartStrokeType::RedStamp) {
        cv::Mat redMask = cv::Mat::zeros(h, w, CV_8U);
        const int minRedDiff = std::clamp((int)std::lround(42.0f - (tol - 28.0f) * 0.55f), 14, 52);
        const int minR = std::clamp((int)std::lround(120.0f - (tol - 28.0f) * 0.65f), 80, 145);
        for (int y = y0; y < y1; ++y) {
          const uchar* mp = sMask.ptr<uchar>(y);
          const uchar* p = img.ptr<uchar>(y);
          uchar* dst = redMask.ptr<uchar>(y);
          for (int x = x0; x < x1; ++x) {
            if (mp[x] == 0) continue;
            const int b = p[3 * x], g = p[3 * x + 1], r = p[3 * x + 2];
            const int maxGB = std::max(g, b);
            if (r >= minR && (r - maxGB) >= minRedDiff && maxGB <= 235) dst[x] = 255;
          }
        }
        if (cv::countNonZero(redMask) > 0) {
          cv::dilate(redMask, redMask, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(3, 3)));
          cv::bitwise_and(redMask, sMask, redMask);
          editor_detail::cleanChromaStampChannelRecovery(img, cache.bg, redMask, 2);
        }
      } else if (st.smartType == SmartStrokeType::ColorSample) {
        cv::Mat cMask = cv::Mat::zeros(h, w, CV_8U);
        cv::Mat roiLab;
        cv::cvtColor(img(bb), roiLab, cv::COLOR_BGR2Lab);
        const float maxDist = tol * 1.25f;
        const float maxDistSq = maxDist * maxDist;
        const float minPxChromaSq = std::pow(std::min(10.0f, st.smartSample.chroma * 0.35f), 2.0f);
        for (int y = y0; y < y1; ++y) {
          const uchar* mp = sMask.ptr<uchar>(y);
          const uchar* lp = roiLab.ptr<uchar>(y - y0);
          const uchar* bgp = cache.bg.ptr<uchar>(y);
          const uchar* p = img.ptr<uchar>(y);
          uchar* dst = cMask.ptr<uchar>(y);
          for (int x = x0; x < x1; ++x) {
            if (mp[x] == 0) continue;
            const int rx = x - x0;
            const int bgDiff = std::abs((int)p[3 * x] - (int)bgp[3 * x]) +
                               std::abs((int)p[3 * x + 1] - (int)bgp[3 * x + 1]) +
                               std::abs((int)p[3 * x + 2] - (int)bgp[3 * x + 2]);
            if (bgDiff < 18) continue;
            const float dL = ((float)lp[3 * rx] - st.smartSample.labL) * 0.50f;
            const float dA = ((float)lp[3 * rx + 1] - st.smartSample.labA) * 1.35f;
            const float dB = ((float)lp[3 * rx + 2] - st.smartSample.labB) * 1.35f;
            if (dL * dL + dA * dA + dB * dB <= maxDistSq) {
              const float ca = (float)lp[3 * rx + 1] - 128.0f;
              const float cb = (float)lp[3 * rx + 2] - 128.0f;
              if (ca * ca + cb * cb >= minPxChromaSq) dst[x] = 255;
            }
          }
        }
        if (cv::countNonZero(cMask) > 0) {
          cv::dilate(cMask, cMask, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(3, 3)));
          cv::bitwise_and(cMask, sMask, cMask);
          editor_detail::cleanChromaStampChannelRecovery(img, cache.bg, cMask,
                                                         st.smartSample.bestChannel);
        }
      } else if (st.smartType == SmartStrokeType::Watermark) {
        if (curGray.empty()) cv::cvtColor(img, curGray, cv::COLOR_BGR2GRAY);
        if (st.smartWmSample.valid) {
          editor_detail::removeUserSampledWatermark(img, curGray, guard, st.smartWmSample, tol,
                                                    sMask);
          curGray.release();
        } else {
          cv::Mat wmMask = cv::Mat::zeros(h, w, CV_8U);
          const int minGray =
              std::clamp((int)std::lround(170.0f - (tol - 20.0f) * 1.15f), 105, 195);
          for (int y = y0; y < y1; ++y) {
            const uchar* mp = sMask.ptr<uchar>(y);
            const uchar* gp = curGray.ptr<uchar>(y);
            const uchar* bgp = cache.bg.ptr<uchar>(y);
            uchar* dst = wmMask.ptr<uchar>(y);
            for (int x = x0; x < x1; ++x) {
              if (mp[x] == 0) continue;
              const int bgLum = (bgp[3 * x] + bgp[3 * x + 1] * 2 + bgp[3 * x + 2]) >> 2;
              if (gp[x] >= minGray && gp[x] <= bgLum - 6) dst[x] = 255;
            }
          }
          if (cv::countNonZero(wmMask) > 0) {
            cv::dilate(wmMask, wmMask,
                       cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(3, 3)));
            cv::bitwise_and(wmMask, sMask, wmMask);
            editor_detail::cleanNeutralWatermarkBlend(img, cache.bg, wmMask, guard);
            curGray.release();
          }
        }
      } else {
        bool didNeural = false;
        if (allowNeuralInpaint && hasNeuralInpaintModel()) {
          cv::Mat inpainted;
          if (tryNeuralInpaint(img, sMask, inpainted) && !inpainted.empty()) {
            img = std::move(inpainted);
            curGray.release();
            didNeural = true;
          }
        }
        if (!didNeural) {
          cv::Mat softSub;
          cv::GaussianBlur(sMask(bb), softSub, cv::Size(3, 3), 0);
          for (int y = y0; y < y1; ++y) {
            uchar* p = img.ptr<uchar>(y);
            const uchar* bgp = cache.bg.ptr<uchar>(y);
            const uchar* mp = softSub.ptr<uchar>(y - y0);
            for (int x = x0; x < x1; ++x) {
              const int m = mp[x - x0];
              if (m == 0) continue;
              const float alpha = (float)m * (1.0f / 255.0f);
              const float oneMinusA = 1.0f - alpha;
              for (int c = 0; c < 3; ++c) {
                const float orig = (float)p[3 * x + c];
                const float target = (float)bgp[3 * x + c];
                p[3 * x + c] =
                    (uchar)std::clamp(editor_detail::fastRound(orig * oneMinusA + target * alpha), 0, 255);
              }
            }
          }
        }
      }
    }
  }

  // 4) Direct erase brush strokes (cover annotations / logos / stray marks with local paper bg).
  if (needErasePass) {
    cv::Rect eraseBb;
    for (const auto& st : cfg.strokes) {
      if (st.kind != CleanupStrokeKind::Erase || st.pts.empty()) continue;
      const cv::Rect r = strokeBoundingRect(st, w, h);
      if (r.width > 0 && r.height > 0) eraseBb = eraseBb.empty() ? r : (eraseBb | r);
    }
    if (eraseBb.width > 0 && eraseBb.height > 0) {
      const int ex0 = std::max(0, eraseBb.x - 2), ey0 = std::max(0, eraseBb.y - 2);
      const int ex1 = std::min(w, eraseBb.x + eraseBb.width + 2);
      const int ey1 = std::min(h, eraseBb.y + eraseBb.height + 2);
      const cv::Rect bb(ex0, ey0, ex1 - ex0, ey1 - ey0);
      cv::Mat subMask = cv::Mat::zeros(bb.height, bb.width, CV_8U);
      const float minDim = (float)std::min(w, h);
      for (const auto& st : cfg.strokes) {
        if (st.kind != CleanupStrokeKind::Erase || st.pts.empty()) continue;
        const int radius = std::max(2, editor_detail::fastRound(st.radiusNorm * minDim));
        if (st.pts.size() == 1) {
          const cv::Point p(editor_detail::fastRound(st.pts[0].x * (float)(w - 1)) - bb.x,
                            editor_detail::fastRound(st.pts[0].y * (float)(h - 1)) - bb.y);
          cv::circle(subMask, p, radius, cv::Scalar(255), cv::FILLED, cv::LINE_AA);
        } else {
          for (size_t i = 1; i < st.pts.size(); ++i) {
            const cv::Point p0(editor_detail::fastRound(st.pts[i - 1].x * (float)(w - 1)) - bb.x,
                               editor_detail::fastRound(st.pts[i - 1].y * (float)(h - 1)) - bb.y);
            const cv::Point p1(editor_detail::fastRound(st.pts[i].x * (float)(w - 1)) - bb.x,
                               editor_detail::fastRound(st.pts[i].y * (float)(h - 1)) - bb.y);
            cv::line(subMask, p0, p1, cv::Scalar(255), radius * 2, cv::LINE_AA);
          }
        }
      }
      bool didNeuralErase = false;
      if (allowNeuralInpaint && hasNeuralInpaintModel()) {
        cv::Mat fullMask = cv::Mat::zeros(h, w, CV_8U);
        subMask.copyTo(fullMask(bb));
        cv::Mat inpainted;
        if (tryNeuralInpaint(img, fullMask, inpainted) && !inpainted.empty()) {
          img = std::move(inpainted);
          didNeuralErase = true;
        }
      }
      if (!didNeuralErase) {
        cv::Mat softSub;
        cv::GaussianBlur(subMask, softSub, cv::Size(3, 3), 0);
        for (int ry = 0; ry < bb.height; ++ry) {
          uchar* p = img.ptr<uchar>(bb.y + ry) + bb.x * 3;
          const uchar* bgp = cache.bg.ptr<uchar>(bb.y + ry) + bb.x * 3;
          const uchar* mp = softSub.ptr<uchar>(ry);
          for (int rx = 0; rx < bb.width; ++rx) {
            const int m = mp[rx];
            if (m == 0) continue;
            const float alpha = (float)m * (1.0f / 255.0f);
            const float oneMinusA = 1.0f - alpha;
            for (int c = 0; c < 3; ++c) {
              const float orig = (float)p[3 * rx + c];
              const float target = (float)bgp[3 * rx + c];
              p[3 * rx + c] =
                  (uchar)std::clamp(editor_detail::fastRound(orig * oneMinusA + target * alpha), 0, 255);
            }
          }
        }
      }
    }
  }

  // 5) Protect / restore brush strokes (unconditionally bring back original pixels).
  if (needProtectPass) {
    cv::Rect protBb;
    for (const auto& st : cfg.strokes) {
      if (st.kind != CleanupStrokeKind::Protect || st.pts.empty()) continue;
      const cv::Rect r = strokeBoundingRect(st, w, h);
      if (r.width > 0 && r.height > 0) protBb = protBb.empty() ? r : (protBb | r);
    }
    if (protBb.width > 0 && protBb.height > 0) {
      const int px0 = std::max(0, protBb.x - 2), py0 = std::max(0, protBb.y - 2);
      const int px1 = std::min(w, protBb.x + protBb.width + 2);
      const int py1 = std::min(h, protBb.y + protBb.height + 2);
      const cv::Rect bb(px0, py0, px1 - px0, py1 - py0);
      cv::Mat subMask = cv::Mat::zeros(bb.height, bb.width, CV_8U);
      const float minDim = (float)std::min(w, h);
      for (const auto& st : cfg.strokes) {
        if (st.kind != CleanupStrokeKind::Protect || st.pts.empty()) continue;
        const int radius = std::max(2, editor_detail::fastRound(st.radiusNorm * minDim));
        if (st.pts.size() == 1) {
          const cv::Point p(editor_detail::fastRound(st.pts[0].x * (float)(w - 1)) - bb.x,
                            editor_detail::fastRound(st.pts[0].y * (float)(h - 1)) - bb.y);
          cv::circle(subMask, p, radius, cv::Scalar(255), cv::FILLED, cv::LINE_AA);
        } else {
          for (size_t i = 1; i < st.pts.size(); ++i) {
            const cv::Point p0(editor_detail::fastRound(st.pts[i - 1].x * (float)(w - 1)) - bb.x,
                               editor_detail::fastRound(st.pts[i - 1].y * (float)(h - 1)) - bb.y);
            const cv::Point p1(editor_detail::fastRound(st.pts[i].x * (float)(w - 1)) - bb.x,
                               editor_detail::fastRound(st.pts[i].y * (float)(h - 1)) - bb.y);
            cv::line(subMask, p0, p1, cv::Scalar(255), radius * 2, cv::LINE_AA);
          }
        }
      }
      cv::Mat softSub;
      cv::GaussianBlur(subMask, softSub, cv::Size(3, 3), 0);
      for (int ry = 0; ry < bb.height; ++ry) {
        uchar* p = img.ptr<uchar>(bb.y + ry) + bb.x * 3;
        const uchar* origp = cache.workBgr.ptr<uchar>(bb.y + ry) + bb.x * 3;
        const uchar* mp = softSub.ptr<uchar>(ry);
        for (int rx = 0; rx < bb.width; ++rx) {
          const int m = mp[rx];
          if (m == 0) continue;
          const float alpha = (float)m * (1.0f / 255.0f);
          const float oneMinusA = 1.0f - alpha;
          for (int c = 0; c < 3; ++c) {
            const float cur = (float)p[3 * rx + c];
            const float orig = (float)origp[3 * rx + c];
            p[3 * rx + c] =
                (uchar)std::clamp(editor_detail::fastRound(cur * oneMinusA + orig * alpha), 0, 255);
          }
        }
      }
    }
  }

  // 6) Optional ROI crop (applied for recognition output).
  if (applyCrop && cfg.hasValidCrop()) {
    const int x0 = std::clamp((int)std::lround(cfg.cropX0 * (float)w), 0, w - 1);
    const int y0 = std::clamp((int)std::lround(cfg.cropY0 * (float)h), 0, h - 1);
    const int x1 = std::clamp((int)std::lround(cfg.cropX1 * (float)w), x0 + 1, w);
    const int y1 = std::clamp((int)std::lround(cfg.cropY1 * (float)h), y0 + 1, h);
    if ((x1 - x0) >= 16 && (y1 - y0) >= 16) {
      img = img(cv::Rect(x0, y0, x1 - x0, y1 - y0)).clone();
    }
  }

  return img;
}

// Full-resolution convenience entry point used by Recognizer::run().
inline cv::Mat applyImageCleanup(const cv::Mat& srcBgr, const ImageCleanupConfig& cfg,
                                 bool applyCrop) {
  if (srcBgr.empty() || !cfg.isActive()) return srcBgr;
  CleanupPrecompCache fullCache;
  if (!buildCleanupCache(srcBgr, cfg.rotateQuarter, /*maxLongEdge=*/0, &fullCache)) {
    return srcBgr;
  }
  return applyImageCleanupFast(fullCache, cfg, applyCrop, /*allowNeuralInpaint=*/true);
}

}  // namespace tr
