#pragma once
// Lightweight pure-CV preprocessing for diverse table captures (photos, dark-mode
// screenshots, and captures with wide solid margins).
//
// Every step is gated so ordinary, tight, axis-aligned light-mode screenshots pass
// through untouched (zero Golden Test drift and near-zero latency).
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace tr {

struct PreprocessOptions {
  bool cropMargins = true;
  bool invertDarkMode = true;
  bool deskew = true;
  bool any() const { return cropMargins || invertDarkMode || deskew; }
};

struct PreprocessInfo {
  bool cropped = false;
  bool invertedDarkMode = false;
  bool deskewed = false;
  double deskewAngleDeg = 0.0;
  int cropX = 0;
  int cropY = 0;
};

namespace preprocess_detail {

inline int medianByte(std::vector<uchar>& v) {
  if (v.empty()) return 255;
  const size_t mid = v.size() / 2;
  std::nth_element(v.begin(), v.begin() + (std::ptrdiff_t)mid, v.end());
  return (int)v[mid];
}

// Crops uniform solid margins around a screenshot (e.g. desktop wallpaper or wide page
// whitespace) so SLANet_plus (488 px) and RT-DETR (640 px) keep maximum table resolution.
// Only triggers when margins account for at least 8% of width or height.
inline cv::Mat autoCropSolidMargins(const cv::Mat& bgr, PreprocessInfo* info) {
  const int h = bgr.rows, w = bgr.cols;
  if (h < 120 || w < 120) return bgr;

  cv::Mat gray;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);

  // Estimate border background intensity from the 4 outer edges.
  std::vector<uchar> borderSamples;
  borderSamples.reserve((size_t)(2 * w + 2 * h));
  const uchar* topRow = gray.ptr<uchar>(0);
  const uchar* botRow = gray.ptr<uchar>(h - 1);
  for (int x = 0; x < w; x += 2) {
    borderSamples.push_back(topRow[x]);
    borderSamples.push_back(botRow[x]);
  }
  for (int y = 0; y < h; y += 2) {
    borderSamples.push_back(gray.at<uchar>(y, 0));
    borderSamples.push_back(gray.at<uchar>(y, w - 1));
  }
  const int bg = medianByte(borderSamples);
  const int diffTol = 10;

  auto rowIsUniform = [&](int y) {
    const uchar* p = gray.ptr<uchar>(y);
    int nonBg = 0;
    const int maxAllow = std::max(2, w / 200);
    for (int x = 0; x < w; ++x) {
      if (std::abs((int)p[x] - bg) > diffTol) {
        if (++nonBg > maxAllow) return false;
      }
    }
    return true;
  };
  auto colIsUniform = [&](int x, int y0, int y1) {
    int nonBg = 0;
    const int maxAllow = std::max(2, (y1 - y0) / 200);
    for (int y = y0; y < y1; ++y) {
      if (std::abs((int)gray.at<uchar>(y, x) - bg) > diffTol) {
        if (++nonBg > maxAllow) return false;
      }
    }
    return true;
  };

  int top = 0;
  while (top < h - 1 && rowIsUniform(top)) ++top;
  int bottom = h - 1;
  while (bottom > top && rowIsUniform(bottom)) --bottom;
  int left = 0;
  while (left < w - 1 && colIsUniform(left, top, bottom + 1)) ++left;
  int right = w - 1;
  while (right > left && colIsUniform(right, top, bottom + 1)) --right;

  const int pad = 12;
  const int x0 = std::max(0, left - pad);
  const int y0 = std::max(0, top - pad);
  const int x1 = std::min(w, right + 1 + pad);
  const int y1 = std::min(h, bottom + 1 + pad);
  const int newW = x1 - x0;
  const int newH = y1 - y0;
  if (newW < 64 || newH < 64) return bgr;

  const double savedW = 1.0 - (double)newW / (double)w;
  const double savedH = 1.0 - (double)newH / (double)h;
  if (savedW < 0.08 && savedH < 0.08) return bgr;

  if (info) {
    info->cropped = true;
    info->cropX = x0;
    info->cropY = y0;
  }
  return bgr(cv::Rect(x0, y0, newW, newH)).clone();
}

// Detects dark-mode tables (dark background + light text/rules, e.g. dark IDE/browser)
// and inverts them so PP-OCRv6, SLANet_plus, and wired_grid operate in their native
// light-background domain.
inline cv::Mat maybeInvertDarkMode(const cv::Mat& bgr, PreprocessInfo* info) {
  const int h = bgr.rows, w = bgr.cols;
  if (h < 32 || w < 32) return bgr;

  cv::Mat gray;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);

  // Strided sample for speed (< 1 ms even on 4K images).
  const int stepY = std::max(1, h / 128);
  const int stepX = std::max(1, w / 128);
  std::vector<uchar> samples;
  samples.reserve(128 * 128);
  int brightCount = 0;
  int totalCount = 0;
  for (int y = 0; y < h; y += stepY) {
    const uchar* p = gray.ptr<uchar>(y);
    for (int x = 0; x < w; x += stepX) {
      const uchar v = p[x];
      samples.push_back(v);
      if (v > 150) ++brightCount;
      ++totalCount;
    }
  }
  const int med = medianByte(samples);
  const double brightRatio = totalCount > 0 ? (double)brightCount / (double)totalCount : 1.0;

  // Require both a clearly dark background median and a minority of bright pixels.
  if (med >= 105 || brightRatio >= 0.35) return bgr;

  cv::Mat inv;
  cv::bitwise_not(bgr, inv);
  if (info) info->invertedDarkMode = true;
  return inv;
}

// Estimates small rotation angles (-15..+15 deg) from long straight segments using
// probabilistic Hough transform on a downscaled copy. Rotates only when >= 4 segments
// strongly agree on an angle >= 0.6 degrees.
inline cv::Mat maybeDeskew(const cv::Mat& bgr, PreprocessInfo* info) {
  const int h = bgr.rows, w = bgr.cols;
  if (h < 80 || w < 80) return bgr;

  const int maxDim = std::max(h, w);
  const double scale = maxDim > 960 ? (960.0 / (double)maxDim) : 1.0;
  // `small` is a macro in the Windows RPC headers (`#define small char`), so the
  // downscaled copy needs a different name.
  cv::Mat scaled;
  if (scale < 1.0)
    cv::resize(bgr, scaled, cv::Size(std::max(1, (int)std::lround(w * scale)),
                                     std::max(1, (int)std::lround(h * scale))));
  else
    scaled = bgr;

  cv::Mat gray, edges;
  cv::cvtColor(scaled, gray, cv::COLOR_BGR2GRAY);
  cv::Canny(gray, edges, 50, 150, 3);

  const double minLineLen = std::max(40.0, (double)std::min(scaled.rows, scaled.cols) * 0.15);
  std::vector<cv::Vec4i> lines;
  cv::HoughLinesP(edges, lines, 1.0, CV_PI / 360.0, 50, minLineLen, 8.0);
  if (lines.size() < 4) return bgr;

  struct AngleSample {
    double deg;
    double weight;
  };
  std::vector<AngleSample> samples;
  samples.reserve(lines.size());
  for (const auto& l : lines) {
    const double dx = (double)(l[2] - l[0]);
    const double dy = (double)(l[3] - l[1]);
    const double len = std::hypot(dx, dy);
    if (len < minLineLen) continue;
    double deg = std::atan2(dy, dx) * (180.0 / CV_PI);
    // Normalize both near-horizontal (0 deg) and near-vertical (+-90 deg) segments
    // into [-45, 45].
    while (deg > 45.0) deg -= 90.0;
    while (deg < -45.0) deg += 90.0;
    if (std::fabs(deg) <= 15.0) samples.push_back({deg, len});
  }
  if (samples.size() < 4) return bgr;

  std::sort(samples.begin(), samples.end(),
            [](const AngleSample& a, const AngleSample& b) { return a.deg < b.deg; });
  double totalW = 0.0;
  for (const auto& s : samples) totalW += s.weight;
  double acc = 0.0;
  double medDeg = 0.0;
  for (const auto& s : samples) {
    acc += s.weight;
    if (acc >= totalW * 0.5) {
      medDeg = s.deg;
      break;
    }
  }
  if (std::fabs(medDeg) < 0.6) return bgr;

  // Verify strong consensus around the weighted median angle.
  double inlierW = 0.0;
  int inlierCount = 0;
  double sumDegW = 0.0;
  for (const auto& s : samples) {
    if (std::fabs(s.deg - medDeg) <= 1.0) {
      inlierW += s.weight;
      sumDegW += s.deg * s.weight;
      ++inlierCount;
    }
  }
  if (inlierCount < 4 || inlierW < totalW * 0.60) return bgr;

  const double angleDeg = sumDegW / inlierW;
  if (std::fabs(angleDeg) < 0.6 || std::fabs(angleDeg) > 15.0) return bgr;

  const cv::Point2f center((float)w * 0.5f, (float)h * 0.5f);
  cv::Mat M = cv::getRotationMatrix2D(center, angleDeg, 1.0);
  const double cosA = std::fabs(M.at<double>(0, 0));
  const double sinA = std::fabs(M.at<double>(0, 1));
  const int newW = (int)std::ceil((double)w * cosA + (double)h * sinA);
  const int newH = (int)std::ceil((double)h * cosA + (double)w * sinA);
  M.at<double>(0, 2) += (double)(newW - w) * 0.5;
  M.at<double>(1, 2) += (double)(newH - h) * 0.5;

  cv::Mat rotated;
  cv::warpAffine(bgr, rotated, M, cv::Size(newW, newH), cv::INTER_CUBIC, cv::BORDER_REPLICATE);
  if (info) {
    info->deskewed = true;
    info->deskewAngleDeg = angleDeg;
  }
  return rotated;
}

}  // namespace preprocess_detail

inline cv::Mat preprocessTableImage(const cv::Mat& bgr, const PreprocessOptions& opt,
                                    PreprocessInfo* info = nullptr) {
  if (info) *info = PreprocessInfo{};
  if (bgr.empty() || bgr.type() != CV_8UC3 || !opt.any()) return bgr;
  cv::Mat cur = bgr;
  if (opt.cropMargins) cur = preprocess_detail::autoCropSolidMargins(cur, info);
  if (opt.invertDarkMode) cur = preprocess_detail::maybeInvertDarkMode(cur, info);
  if (opt.deskew) cur = preprocess_detail::maybeDeskew(cur, info);
  return cur;
}

inline cv::Mat preprocessTableImage(const cv::Mat& bgr, PreprocessInfo* info = nullptr) {
  return preprocessTableImage(bgr, PreprocessOptions{}, info);
}

}  // namespace tr
