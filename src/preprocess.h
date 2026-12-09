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
  bool removeWatermark = true;
  bool any() const { return cropMargins || invertDarkMode || deskew || removeWatermark; }
};

struct PreprocessInfo {
  bool cropped = false;
  bool invertedDarkMode = false;
  bool deskewed = false;
  bool watermarkRemoved = false;
  bool redStampRemoved = false;
  bool scanNormalized = false;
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

// Removes large translucent watermarks (e.g. a page number stamped over a scanned
// form) so the OCR stage does not read the stamp as cell text. Candidates are clusters
// of mid-gray, low-saturation pixels that are much larger than the body text glyphs,
// carry no dark ink, and are not solid fills (which would be shaded table cells).
// Accepted clusters are painted out with the local background estimated by dilation.
inline cv::Mat maybeRemoveWatermark(const cv::Mat& bgr, PreprocessInfo* info) {
  const int h = bgr.rows, w = bgr.cols;
  if (h < 160 || w < 160) return bgr;

  cv::Mat gray, hsv, sat;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
  cv::cvtColor(bgr, hsv, cv::COLOR_BGR2HSV);
  cv::extractChannel(hsv, sat, 1);

  // Body-text glyph height, measured from the dark (ink) components. It is the scale
  // reference that separates a stamp from ordinary text.
  cv::Mat dark;
  cv::threshold(gray, dark, 100, 255, cv::THRESH_BINARY_INV);
  cv::Mat labels, stats, centroids;
  const int darkCount =
      cv::connectedComponentsWithStats(dark, labels, stats, centroids, 8, CV_32S);
  std::vector<int> glyphHeights;
  glyphHeights.reserve(512);
  for (int i = 1; i < darkCount; ++i) {
    const int bw = stats.at<int>(i, cv::CC_STAT_WIDTH);
    const int bh = stats.at<int>(i, cv::CC_STAT_HEIGHT);
    const int area = stats.at<int>(i, cv::CC_STAT_AREA);
    if (area >= 20 && bh >= 6 && bh < 200 && bw < 300) glyphHeights.push_back(bh);
  }
  if (glyphHeights.size() < 30) return bgr;
  std::nth_element(glyphHeights.begin(), glyphHeights.begin() + (std::ptrdiff_t)(glyphHeights.size() / 2),
                   glyphHeights.end());
  const double medGlyph = (double)glyphHeights[glyphHeights.size() / 2];

  // Mid-gray, unsaturated pixels: the watermark body and its antialiased fringe.
  cv::Mat band;
  cv::inRange(bgr, cv::Scalar(110, 110, 110), cv::Scalar(245, 245, 245), band);
  cv::Mat satMask;
  cv::threshold(sat, satMask, 45, 255, cv::THRESH_BINARY_INV);
  cv::bitwise_and(band, satMask, band);

  // Cluster the band into stamp-sized blobs; a body-text line is far shorter than this.
  const int closeK = std::max(5, (int)std::lround(medGlyph * 0.9) | 1);
  cv::Mat closed;
  cv::morphologyEx(band, closed, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(closeK, closeK)));
  cv::Mat clLabels, clStats, clCentroids;
  const int clCount = cv::connectedComponentsWithStats(closed, clLabels, clStats, clCentroids, 8, CV_32S);

  cv::Mat mask = cv::Mat::zeros(h, w, CV_8U);
  int accepted = 0;
  for (int i = 1; i < clCount; ++i) {
    const int bx = clStats.at<int>(i, cv::CC_STAT_LEFT);
    const int by = clStats.at<int>(i, cv::CC_STAT_TOP);
    const int bw = clStats.at<int>(i, cv::CC_STAT_WIDTH);
    const int bh = clStats.at<int>(i, cv::CC_STAT_HEIGHT);
    const int area = clStats.at<int>(i, cv::CC_STAT_AREA);
    if (area < 400 || bw > w * 9 / 10 || bh > h * 3 / 5) continue;
    if (bh < 2.5 * medGlyph || bw < 0.4 * bh) continue;

    const cv::Rect box(bx, by, bw, bh);
    const cv::Mat clRegion = clLabels(box) == i;
    const cv::Mat bandRegion = band(box) > 0;
    const int bandPx = cv::countNonZero(bandRegion & clRegion);
    if (bandPx < 100) continue;
    // Real text or rules inside the box mean this is content, not a stamp.
    if ((double)cv::countNonZero(dark(box)) / (double)(bw * bh) > 0.06) continue;
    // Solid fills are shaded cells, not translucent stamps.
    if ((double)bandPx / (double)(bw * bh) > 0.55) continue;

    mask(box) |= band(box);
    ++accepted;
  }
  if (accepted == 0) return bgr;

  // Never paint over ink or grid rules.
  cv::Mat guard;
  cv::dilate(dark, guard, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
  mask.setTo(0, guard);
  if (cv::countNonZero(mask) == 0) return bgr;

  // Fill from the surrounding background: dilation takes the brightest nearby pixel,
  // which is the page white for a translucent stamp over a cell.
  cv::Rect bounds = cv::boundingRect(mask);
  const int pad = closeK + 2;
  bounds.x = std::max(0, bounds.x - pad);
  bounds.y = std::max(0, bounds.y - pad);
  bounds.width = std::min(w - bounds.x, bounds.width + 2 * pad);
  bounds.height = std::min(h - bounds.y, bounds.height + 2 * pad);
  cv::Mat bg;
  cv::dilate(bgr(bounds), bg, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(closeK, closeK)));
  cv::Mat out = bgr.clone();
  bg.copyTo(out(bounds), mask(bounds));
  if (info) info->watermarkRemoved = true;
  return out;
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


// Tighter, strided margin crop tailored for rasterized PDF pages (which routinely carry
// 10-25% uniform white page margins). Removing those margins gives DetModel, SLANet_plus
// (488 px), and RT-DETR (640 px) substantially more effective resolution on the table.
inline cv::Mat cropPdfMargins(const cv::Mat& bgr, PreprocessInfo* info) {
  const int h = bgr.rows, w = bgr.cols;
  if (h < 120 || w < 120) return bgr;

  cv::Mat gray;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);

  std::vector<uchar> borderSamples;
  borderSamples.reserve((size_t)(w + h));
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
  const int diffTol = 12;
  const int stepX = w > 1200 ? 2 : 1;
  const int stepY = h > 1200 ? 2 : 1;

  auto rowIsUniform = [&](int y) {
    const uchar* p = gray.ptr<uchar>(y);
    int nonBg = 0;
    const int sampledW = (w + stepX - 1) / stepX;
    const int maxAllow = std::max(2, sampledW / 200);
    for (int x = 0; x < w; x += stepX) {
      if (std::abs((int)p[x] - bg) > diffTol) {
        if (++nonBg > maxAllow) return false;
      }
    }
    return true;
  };
  auto colIsUniform = [&](int x, int y0, int y1) {
    int nonBg = 0;
    const int sampledH = (y1 - y0 + stepY - 1) / stepY;
    const int maxAllow = std::max(2, sampledH / 200);
    for (int y = y0; y < y1; y += stepY) {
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

  const int pad = 16;
  const int x0 = std::max(0, left - pad);
  const int y0 = std::max(0, top - pad);
  const int x1 = std::min(w, right + 1 + pad);
  const int y1 = std::min(h, bottom + 1 + pad);
  const int newW = x1 - x0;
  const int newH = y1 - y0;
  if (newW < 64 || newH < 64) return bgr;

  const double savedW = 1.0 - (double)newW / (double)w;
  const double savedH = 1.0 - (double)newH / (double)h;
  if (savedW < 0.04 && savedH < 0.04) return bgr;

  if (info) {
    info->cropped = true;
    info->cropX = x0;
    info->cropY = y0;
  }
  return bgr(cv::Rect(x0, y0, newW, newH)).clone();
}

// Suppresses large red/pink official seals and bank stamps overlaid on PDF tables while
// preserving both dark text underneath the seal and small glyph-sized red numbers (such as
// negative amounts) or solid red header banners.
inline cv::Mat maybeRemoveRedStamp(const cv::Mat& bgr, PreprocessInfo* info) {
  const int h = bgr.rows, w = bgr.cols;
  if (h < 160 || w < 160) return bgr;

  cv::Mat redMask = cv::Mat::zeros(h, w, CV_8U);
  int redTotal = 0;
  for (int y = 0; y < h; ++y) {
    const uchar* p = bgr.ptr<uchar>(y);
    uchar* dst = redMask.ptr<uchar>(y);
    for (int x = 0; x < w; ++x) {
      const int b = p[3 * x];
      const int g = p[3 * x + 1];
      const int r = p[3 * x + 2];
      const int maxGB = std::max(g, b);
      // High-redness stamp pixel; exclude very dark ink where text strokes cross the seal.
      if (r >= 135 && (r - maxGB) >= 42 && maxGB <= 220) {
        dst[x] = 255;
        ++redTotal;
      }
    }
  }
  if (redTotal < 400) return bgr;

  cv::Mat gray, dark;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
  cv::threshold(gray, dark, 100, 255, cv::THRESH_BINARY_INV);

  cv::Mat labels, stats, centroids;
  const int darkCount =
      cv::connectedComponentsWithStats(dark, labels, stats, centroids, 8, CV_32S);
  std::vector<int> glyphHeights;
  glyphHeights.reserve(512);
  for (int i = 1; i < darkCount; ++i) {
    const int bw = stats.at<int>(i, cv::CC_STAT_WIDTH);
    const int bh = stats.at<int>(i, cv::CC_STAT_HEIGHT);
    const int area = stats.at<int>(i, cv::CC_STAT_AREA);
    if (area >= 20 && bh >= 6 && bh < 200 && bw < 300) glyphHeights.push_back(bh);
  }
  double medGlyph = 18.0;
  if (glyphHeights.size() >= 20) {
    const size_t mid = glyphHeights.size() / 2;
    std::nth_element(glyphHeights.begin(), glyphHeights.begin() + (std::ptrdiff_t)mid,
                     glyphHeights.end());
    medGlyph = (double)glyphHeights[mid];
  }

  const int closeK = std::max(5, (int)std::lround(medGlyph * 0.85) | 1);
  cv::Mat closed;
  cv::morphologyEx(redMask, closed, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(closeK, closeK)));

  cv::Mat clLabels, clStats, clCentroids;
  const int clCount =
      cv::connectedComponentsWithStats(closed, clLabels, clStats, clCentroids, 8, CV_32S);

  cv::Mat eraseMask = cv::Mat::zeros(h, w, CV_8U);
  int accepted = 0;
  for (int i = 1; i < clCount; ++i) {
    const int bx = clStats.at<int>(i, cv::CC_STAT_LEFT);
    const int by = clStats.at<int>(i, cv::CC_STAT_TOP);
    const int bw = clStats.at<int>(i, cv::CC_STAT_WIDTH);
    const int bh = clStats.at<int>(i, cv::CC_STAT_HEIGHT);
    const int area = clStats.at<int>(i, cv::CC_STAT_AREA);
    // Require stamp-sized 2D extent so small red numbers/text are never touched.
    if (area < 500 || bw > w * 2 / 3 || bh > h * 3 / 5) continue;
    if ((double)bh < 2.2 * medGlyph || (double)bw < 2.2 * medGlyph) continue;

    const cv::Rect box(bx, by, bw, bh);
    const cv::Mat clRegion = clLabels(box) == i;
    const cv::Mat redRegion = redMask(box) > 0;
    const int redPx = cv::countNonZero(redRegion & clRegion);
    if (redPx < 250) continue;
    // Skip solid red banners/cells.
    if ((double)redPx / (double)(bw * bh) > 0.58) continue;

    eraseMask(box) |= (redMask(box) & clRegion);
    ++accepted;
  }
  if (accepted == 0) return bgr;

  // Dilate slightly to catch anti-aliased pink fringes, then protect dark ink.
  cv::dilate(eraseMask, eraseMask, cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(3, 3)));
  cv::Mat inkGuard;
  cv::threshold(gray, inkGuard, 95, 255, cv::THRESH_BINARY_INV);
  cv::dilate(inkGuard, inkGuard, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3)));
  eraseMask.setTo(0, inkGuard);
  if (cv::countNonZero(eraseMask) == 0) return bgr;

  cv::Rect bounds = cv::boundingRect(eraseMask);
  const int pad = closeK + 2;
  bounds.x = std::max(0, bounds.x - pad);
  bounds.y = std::max(0, bounds.y - pad);
  bounds.width = std::min(w - bounds.x, bounds.width + 2 * pad);
  bounds.height = std::min(h - bounds.y, bounds.height + 2 * pad);

  cv::Mat bg;
  cv::dilate(bgr(bounds), bg,
             cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(closeK, closeK)));
  cv::Mat out = bgr.clone();
  bg.copyTo(out(bounds), eraseMask(bounds));
  if (info) info->redStampRemoved = true;
  return out;
}

// Normalizes uneven paper background and grayish tint on scanned PDF pages while acting
// as a < 1 ms no-op on clean white digital PDF renders (background p85 >= 248).
inline cv::Mat maybeNormalizeScannedPage(const cv::Mat& bgr, PreprocessInfo* info) {
  const int h = bgr.rows, w = bgr.cols;
  if (h < 120 || w < 120) return bgr;

  cv::Mat gray;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);

  const int stepY = std::max(1, h / 128);
  const int stepX = std::max(1, w / 128);
  std::vector<uchar> samples;
  samples.reserve(128 * 128);
  for (int y = 0; y < h; y += stepY) {
    const uchar* p = gray.ptr<uchar>(y);
    for (int x = 0; x < w; x += stepX) samples.push_back(p[x]);
  }
  if (samples.size() < 64) return bgr;

  const size_t i85 = (samples.size() * 85) / 100;
  const size_t i15 = (samples.size() * 15) / 100;
  std::nth_element(samples.begin(), samples.begin() + (std::ptrdiff_t)i85, samples.end());
  const int p85 = (int)samples[i85];
  if (p85 >= 248 || p85 < 165) return bgr;  // clean digital white page or dark page

  std::nth_element(samples.begin(), samples.begin() + (std::ptrdiff_t)i15,
                   samples.begin() + (std::ptrdiff_t)i85);
  const int p15 = (int)samples[i15];
  if (p85 - p15 < 25) return bgr;

  // Estimate smooth local illumination at 1/8 resolution and divide out shadows/tint.
  const int sw = std::max(16, w / 8);
  const int sh = std::max(16, h / 8);
  cv::Mat smallBgr, bgSmall, bgFull;
  cv::resize(bgr, smallBgr, cv::Size(sw, sh), 0, 0, cv::INTER_AREA);
  const int dilK = std::max(7, (std::min(sw, sh) / 24) | 1);
  cv::dilate(smallBgr, bgSmall, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(dilK, dilK)));
  cv::GaussianBlur(bgSmall, bgSmall, cv::Size(0, 0), 3.0);
  cv::resize(bgSmall, bgFull, cv::Size(w, h), 0, 0, cv::INTER_LINEAR);

  cv::Mat out(h, w, CV_8UC3);
  for (int y = 0; y < h; ++y) {
    const uchar* s = bgr.ptr<uchar>(y);
    const uchar* b = bgFull.ptr<uchar>(y);
    uchar* d = out.ptr<uchar>(y);
    for (int x = 0; x < w * 3; ++x) {
      const int denom = std::max(64, (int)b[x]);
      const int val = ((int)s[x] * 255 + (denom / 2)) / denom;
      d[x] = (uchar)std::min(255, val);
    }
  }
  if (info) info->scanNormalized = true;
  return out;
}

}  // namespace preprocess_detail

inline cv::Mat preprocessTableImage(const cv::Mat& bgr, const PreprocessOptions& opt,
                                    PreprocessInfo* info = nullptr) {
  if (info) *info = PreprocessInfo{};
  if (bgr.empty() || bgr.type() != CV_8UC3 || !opt.any()) return bgr;
  cv::Mat cur = bgr;
  if (opt.cropMargins) cur = preprocess_detail::autoCropSolidMargins(cur, info);
  if (opt.invertDarkMode) cur = preprocess_detail::maybeInvertDarkMode(cur, info);
  if (opt.removeWatermark) cur = preprocess_detail::maybeRemoveWatermark(cur, info);
  if (opt.deskew) cur = preprocess_detail::maybeDeskew(cur, info);
  return cur;
}

inline cv::Mat preprocessTableImage(const cv::Mat& bgr, PreprocessInfo* info = nullptr) {
  return preprocessTableImage(bgr, PreprocessOptions{}, info);
}

// Dedicated pure-CV preprocessing pipeline for rasterized PDF pages.
// Automatically crops wide page margins, straightens tilted scanned pages, removes
// translucent gray watermarks and red circular bank seals, and normalizes uneven
// scanned paper illumination (all no-op when not present on clean digital pages).
inline cv::Mat preprocessPdfPageImage(const cv::Mat& bgr, PreprocessInfo* info = nullptr) {
  if (info) *info = PreprocessInfo{};
  if (bgr.empty() || bgr.type() != CV_8UC3) return bgr;
  cv::Mat cur = bgr;
  cur = preprocess_detail::cropPdfMargins(cur, info);
  cur = preprocess_detail::maybeDeskew(cur, info);
  cur = preprocess_detail::maybeRemoveWatermark(cur, info);
  cur = preprocess_detail::maybeRemoveRedStamp(cur, info);
  cur = preprocess_detail::maybeNormalizeScannedPage(cur, info);
  return cur;
}

}  // namespace tr
