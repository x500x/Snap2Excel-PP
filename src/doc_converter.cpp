#include "doc_converter.h"

#include <opencv2/core.hpp>
#include <opencv2/geometry.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <numeric>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#pragma warning(push, 0)
#include <fpdf_edit.h>
#include <fpdf_text.h>
#include <fpdfview.h>
#pragma warning(pop)

#include "dl_models.h"
#include "image_decode.h"
#include "image_editor.h"
#include "mineru_vlm.h"
#include "models.h"
#include "orientation.h"
#include "pdf_merge.h"
#include "pdf_render.h"
#include "pdf_text.h"
#include "pipeline.h"
#include "preprocess.h"
#include "profile.h"
#include "vlm_policy.h"
#include "win_path.h"

namespace tr {
namespace {

struct RectD {
  double x0 = 0.0;
  double y0 = 0.0;
  double x1 = 0.0;
  double y1 = 0.0;

  double w() const { return std::max(0.0, x1 - x0); }
  double h() const { return std::max(0.0, y1 - y0); }
  double cx() const { return 0.5 * (x0 + x1); }
  double cy() const { return 0.5 * (y0 + y1); }
  double area() const { return w() * h(); }
};

struct Affine2D {
  double a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
  Affine2D compose(const Affine2D& inner) const {
    return {
        a * inner.a + c * inner.b,
        b * inner.a + d * inner.b,
        a * inner.c + c * inner.d,
        b * inner.c + d * inner.d,
        a * inner.e + c * inner.f + e,
        b * inner.e + d * inner.f + f,
    };
  }
  void apply(double x, double y, double* ox, double* oy) const {
    *ox = a * x + c * y + e;
    *oy = b * x + d * y + f;
  }
  RectD applyRect(double l, double bt, double r, double tp) const {
    double xs[4], ys[4];
    apply(l, bt, &xs[0], &ys[0]);
    apply(r, bt, &xs[1], &ys[1]);
    apply(l, tp, &xs[2], &ys[2]);
    apply(r, tp, &xs[3], &ys[3]);
    return {std::min({xs[0], xs[1], xs[2], xs[3]}),
            std::min({ys[0], ys[1], ys[2], ys[3]}),
            std::max({xs[0], xs[1], xs[2], xs[3]}),
            std::max({ys[0], ys[1], ys[2], ys[3]})};
  }
};

Affine2D buildPageToDisplay(FPDF_PAGE page, double pageW, double pageH) {
  const double scale = 16.0;
  const int devW = std::max(16, static_cast<int>(std::lround(pageW * scale)));
  const int devH = std::max(16, static_cast<int>(std::lround(pageH * scale)));
  int x0 = 0, y0 = 0, x1 = 0, y1 = 0, x2 = 0, y2 = 0;
  if (FPDF_PageToDevice(page, 0, 0, devW, devH, 0, 0.0, 0.0, &x0, &y0) &&
      FPDF_PageToDevice(page, 0, 0, devW, devH, 0, 100.0, 0.0, &x1, &y1) &&
      FPDF_PageToDevice(page, 0, 0, devW, devH, 0, 0.0, 100.0, &x2, &y2)) {
    const double invS = 1.0 / scale;
    return {(x1 - x0) * invS / 100.0, (y1 - y0) * invS / 100.0,
            (x2 - x0) * invS / 100.0, (y2 - y0) * invS / 100.0,
            x0 * invS, y0 * invS};
  }
  return {1.0, 0.0, 0.0, -1.0, 0.0, pageH};
}

bool rectsOverlap(const RectD& a, const RectD& b, double pad = 0.0) {
  return !(a.x1 + pad < b.x0 || b.x1 + pad < a.x0 || a.y1 + pad < b.y0 || b.y1 + pad < a.y0);
}

double rectOverlapRatio(const RectD& inner, const RectD& outer) {
  const double ix0 = std::max(inner.x0, outer.x0);
  const double iy0 = std::max(inner.y0, outer.y0);
  const double ix1 = std::min(inner.x1, outer.x1);
  const double iy1 = std::min(inner.y1, outer.y1);
  if (ix1 <= ix0 || iy1 <= iy0) return 0.0;
  const double ia = (ix1 - ix0) * (iy1 - iy0);
  const double a = inner.area();
  return a > 1e-6 ? (ia / a) : 0.0;
}

RectD rectUnion(const RectD& a, const RectD& b) {
  return {std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1), std::max(a.y1, b.y1)};
}

std::string trimUtf8(const std::string& s) {
  size_t b = 0;
  size_t e = s.size();
  while (b < e && static_cast<unsigned char>(s[b]) <= ' ') ++b;
  while (e > b && static_cast<unsigned char>(s[e - 1]) <= ' ') --e;
  return s.substr(b, e - b);
}

size_t countCodepoints(const std::string& s) {
  size_t n = 0;
  for (unsigned char c : s) {
    if ((c & 0xC0) != 0x80 && c > ' ') ++n;
  }
  return n;
}

std::string cpToUtf8Doc(unsigned int cp) {
  std::string o;
  if (cp < 0x80) {
    o.push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    o.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    o.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    o.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    o.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    o.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    o.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
  return o;
}

std::string rgbToHex(unsigned int r, unsigned int g, unsigned int b) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%02X%02X%02X", r & 0xFFu, g & 0xFFu, b & 0xFFu);
  return std::string(buf);
}

bool parseNumericLabel(const std::string& raw, double& outVal, bool* isPercent = nullptr) {
  std::string s = trimUtf8(raw);
  if (s.empty()) return false;
  bool pct = false;
  if (!s.empty() && s.back() == '%') {
    pct = true;
    s.pop_back();
    s = trimUtf8(s);
  }
  if (s.size() >= 2 && static_cast<unsigned char>(s[0]) == 0xC2 &&
      static_cast<unsigned char>(s[1]) == 0xA5) {
    s = s.substr(2);
  } else if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF &&
             static_cast<unsigned char>(s[1]) == 0xBF &&
             static_cast<unsigned char>(s[2]) == 0xA5) {
    s = s.substr(3);
  } else if (!s.empty() && (s[0] == '$' || s[0] == '+')) {
    s = s.substr(1);
  }
  std::string clean;
  clean.reserve(s.size());
  bool hasDigit = false;
  for (char c : s) {
    if (c == ',' || c == ' ') continue;
    if ((c >= '0' && c <= '9') || c == '.' || c == '-') {
      if (c >= '0' && c <= '9') hasDigit = true;
      clean.push_back(c);
    } else {
      return false;
    }
  }
  if (!hasDigit) return false;
  char* endPtr = nullptr;
  const double v = std::strtod(clean.c_str(), &endPtr);
  if (!endPtr || *endPtr != '\0' || !std::isfinite(v)) return false;
  outVal = v;
  if (isPercent) *isPercent = pct;
  return true;
}

bool extractPercentFromText(const std::string& raw, double& outPct, std::string& outLabel) {
  const size_t p = raw.find('%');
  if (p == std::string::npos || p == 0) return false;
  size_t start = p;
  while (start > 0 &&
         ((raw[start - 1] >= '0' && raw[start - 1] <= '9') || raw[start - 1] == '.')) {
    --start;
  }
  if (start == p) return false;
  const std::string numStr = raw.substr(start, p - start);
  char* endPtr = nullptr;
  const double v = std::strtod(numStr.c_str(), &endPtr);
  if (!endPtr || *endPtr != '\0' || !std::isfinite(v) || v <= 0.0 || v > 100.0) return false;
  outPct = v;
  std::string left = trimUtf8(raw.substr(0, start));
  std::string right = trimUtf8(raw.substr(p + 1));
  auto stripPunct = [](std::string t) {
    while (!t.empty() && (t.back() == '(' || t.back() == ':' || t.back() == '-' || t.back() == ' '))
      t.pop_back();
    while (!t.empty() &&
           (t.front() == ')' || t.front() == ':' || t.front() == '-' || t.front() == ' '))
      t.erase(t.begin());
    return trimUtf8(t);
  };
  left = stripPunct(left);
  right = stripPunct(right);
  outLabel = !left.empty() ? left : right;
  return true;
}

struct TextLine {
  RectD box;
  double fontSize = 10.5;
  bool bold = false;
  std::string text;
  std::vector<DocRun> runs;
  // Optional visual & semantic metadata populated by the scanned-page pipeline:
  std::string semanticLabel;  // PP-DocLayoutV4 class hint ("doc_title", "paragraph_title", etc.)
  std::string hexColor;       // dominant foreground ink color (6-char RGB hex, empty = black)
  double relStroke = 0.0;     // relative stroke thickness (strokePx / inkH) for bold calibration
  double inkFill = 0.0;       // ink density inside tight ink bbox
  double ocrScore = 1.0;      // OCR CTC recognition confidence
  bool serifStyle = false;    // true when stroke asymmetry signals Songti/Times serif typeface
  bool lightOnDark = false;   // true when light/white text sits on a dark banner background
  int readingOrder = -1;
};

struct PageDividerRule {
  double y = 0.0;
  double x0 = 0.0;
  double x1 = 0.0;
  double thicknessPx = 1.5;
  std::string hexColor;
};

struct VectorBar {
  RectD box;
  unsigned int r = 68;
  unsigned int g = 114;
  unsigned int b = 196;
};

struct PageBlockItem {
  double sortY = 0.0;
  double sortX = 0.0;
  RectD box;
  DocBlock block;
  int readingOrder = -1;
};

bool encodeMatToPng(const cv::Mat& bgr, std::vector<uint8_t>& out) {
  if (bgr.empty()) return false;
  return cv::imencode(".png", bgr, out);
}

// Detects whether a raster chart crop contains genuine Cartesian X and Y axis lines.
bool detectRasterChartAxes(const cv::Mat& cropBgr) {
  if (cropBgr.empty() || cropBgr.cols < 80 || cropBgr.rows < 60) return false;
  cv::Mat gray, dark;
  cv::cvtColor(cropBgr, gray, cv::COLOR_BGR2GRAY);
  cv::threshold(gray, dark, 185, 255, cv::THRESH_BINARY_INV);
  const int w = cropBgr.cols;
  const int h = cropBgr.rows;
  const int hk = std::max(32, w / 3);
  const int vk = std::max(28, h / 3);
  cv::Mat hMask, vMask;
  cv::morphologyEx(dark, hMask, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hk, 1)));
  cv::morphologyEx(dark, vMask, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, vk)));
  return cv::countNonZero(hMask) >= hk && cv::countNonZero(vMask) >= vk;
}

// ---------------------------------------------------------------------------
// Chart Data Extraction (Vector + CV + Text Labels -> Editable Word Chart)
// ---------------------------------------------------------------------------

DocChart tryExtractEditableChart(const RectD& region, const std::vector<TextLine>& labels,
                                 const std::vector<VectorBar>& vecBars, const cv::Mat& cropBgr,
                                 double widthIn, double heightIn, bool hasCartesianAxisLines) {
  DocChart chart;
  chart.widthIn = widthIn;
  chart.heightIn = heightIn;
  encodeMatToPng(cropBgr, chart.fallbackPng);

  if (region.w() < 40.0 || region.h() < 40.0) return chart;

  // 1) Collect candidate bars & legend swatches: prefer exact PDF vector bars; otherwise detect via CV
  std::vector<VectorBar> rawBars = vecBars;
  if (rawBars.size() < 2 && !cropBgr.empty() && cropBgr.cols >= 80 && cropBgr.rows >= 60) {
    cv::Mat hsv;
    cv::cvtColor(cropBgr, hsv, cv::COLOR_BGR2HSV);
    cv::Mat satMask;
    cv::inRange(hsv, cv::Scalar(0, 42, 35), cv::Scalar(180, 255, 245), satMask);
    cv::Mat kOpen = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3));
    cv::Mat solidMask;
    cv::morphologyEx(satMask, solidMask, cv::MORPH_OPEN, kOpen);

    std::vector<std::vector<cv::Point>> contours;
    cv::findContours(solidMask, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);
    const double sx = region.w() / static_cast<double>(cropBgr.cols);
    const double sy = region.h() / static_cast<double>(cropBgr.rows);
    for (const auto& cnt : contours) {
      const cv::Rect rc = cv::boundingRect(cnt);
      if (rc.width < 6 || rc.height < 6) continue;
      if (rc.width > cropBgr.cols * 0.65 && rc.height > cropBgr.rows * 0.65) continue;
      const double area = cv::contourArea(cnt);
      const double fillRatio =
          area / std::max(1.0, static_cast<double>(rc.width) * static_cast<double>(rc.height));
      if (fillRatio < 0.68) continue;
      const cv::Scalar meanBgr = cv::mean(cropBgr(rc), solidMask(rc));
      // Check if a tall saturated bar is actually vertically stacked solid-colored segments
      // touching with zero white gap (e.g., raster/scanned stacked bar charts). Split along
      // sharp horizontal RGB transitions separating smooth segments >= 8 px tall.
      bool splitStacked = false;
      if (rc.height >= 26 && rc.width >= 8 && rc.height <= cropBgr.rows * 0.85) {
        const int xL = rc.x + rc.width / 4;
        const int xR = std::max(xL + 1, rc.x + (rc.width * 3) / 4);
        std::vector<cv::Vec3d> rowRgb(static_cast<size_t>(rc.height), cv::Vec3d(0, 0, 0));
        for (int dy = 0; dy < rc.height; ++dy) {
          const uchar* rp = cropBgr.ptr<uchar>(rc.y + dy);
          double sb = 0.0, sg = 0.0, sr = 0.0;
          int pxCnt = 0;
          for (int x = xL; x < xR; ++x) {
            sb += rp[3 * x];
            sg += rp[3 * x + 1];
            sr += rp[3 * x + 2];
            ++pxCnt;
          }
          if (pxCnt > 0) {
            rowRgb[static_cast<size_t>(dy)] = cv::Vec3d(sb / pxCnt, sg / pxCnt, sr / pxCnt);
          }
        }
        std::vector<int> cuts;
        cuts.push_back(0);
        int segStart = 0;
        for (int dy = 6; dy + 6 < rc.height; ++dy) {
          if (dy - segStart < 8) continue;
          // Compare 3-row average above vs 3-row average below (ignoring 1-2px AA boundary)
          cv::Vec3d above = (rowRgb[static_cast<size_t>(dy - 3)] +
                             rowRgb[static_cast<size_t>(dy - 2)] +
                             rowRgb[static_cast<size_t>(dy - 1)]) / 3.0;
          cv::Vec3d below = (rowRgb[static_cast<size_t>(dy + 1)] +
                             rowRgb[static_cast<size_t>(dy + 2)] +
                             rowRgb[static_cast<size_t>(dy + 3)]) / 3.0;
          const double jump = std::fabs(above[0] - below[0]) + std::fabs(above[1] - below[1]) +
                              std::fabs(above[2] - below[2]);
          if (jump >= 60.0) {
            // Confirm local uniformity on both sides so gradients aren't falsely split
            const double inA = std::fabs(rowRgb[static_cast<size_t>(dy - 3)][0] - rowRgb[static_cast<size_t>(dy - 1)][0]) +
                               std::fabs(rowRgb[static_cast<size_t>(dy - 3)][1] - rowRgb[static_cast<size_t>(dy - 1)][1]) +
                               std::fabs(rowRgb[static_cast<size_t>(dy - 3)][2] - rowRgb[static_cast<size_t>(dy - 1)][2]);
            const double inB = std::fabs(rowRgb[static_cast<size_t>(dy + 1)][0] - rowRgb[static_cast<size_t>(dy + 3)][0]) +
                               std::fabs(rowRgb[static_cast<size_t>(dy + 1)][1] - rowRgb[static_cast<size_t>(dy + 3)][1]) +
                               std::fabs(rowRgb[static_cast<size_t>(dy + 1)][2] - rowRgb[static_cast<size_t>(dy + 3)][2]);
            if (inA < 26.0 && inB < 26.0) {
              cuts.push_back(dy);
              segStart = dy;
              dy += 4;
            }
          }
        }
        cuts.push_back(rc.height);
        if (cuts.size() >= 3) {
          for (size_t ci = 0; ci + 1 < cuts.size(); ++ci) {
            const int yA = cuts[ci];
            const int yB = cuts[ci + 1];
            if (yB - yA < 6) continue;
            const int mY0 = std::min(yB - 1, yA + std::min(2, (yB - yA) / 4));
            const int mY1 = std::max(mY0 + 1, yB - std::min(2, (yB - yA) / 4));
            const cv::Rect subRc(rc.x, rc.y + mY0, rc.width, mY1 - mY0);
            const cv::Scalar segBgr = cv::mean(cropBgr(subRc));
            VectorBar vb;
            vb.box = {region.x0 + rc.x * sx, region.y0 + (rc.y + yA) * sy,
                      region.x0 + (rc.x + rc.width) * sx, region.y0 + (rc.y + yB) * sy};
            vb.b = static_cast<unsigned int>(std::clamp(std::round(segBgr[0]), 0.0, 255.0));
            vb.g = static_cast<unsigned int>(std::clamp(std::round(segBgr[1]), 0.0, 255.0));
            vb.r = static_cast<unsigned int>(std::clamp(std::round(segBgr[2]), 0.0, 255.0));
            rawBars.push_back(vb);
          }
          splitStacked = true;
        }
      }
      if (!splitStacked) {
        VectorBar vb;
        vb.box = {region.x0 + rc.x * sx, region.y0 + rc.y * sy,
                  region.x0 + (rc.x + rc.width) * sx, region.y0 + (rc.y + rc.height) * sy};
        vb.b = static_cast<unsigned int>(std::clamp(std::round(meanBgr[0]), 0.0, 255.0));
        vb.g = static_cast<unsigned int>(std::clamp(std::round(meanBgr[1]), 0.0, 255.0));
        vb.r = static_cast<unsigned int>(std::clamp(std::round(meanBgr[2]), 0.0, 255.0));
        rawBars.push_back(vb);
      }
    }

    // Also extract thin colored horizontal line-chart legend swatches (e.g. "— 2025") that
    // 3x3 MORPH_OPEN erodes away on 2-4pt strokes in raster/scanned charts.
    std::vector<std::vector<cv::Point>> rawContours;
    cv::findContours(satMask, rawContours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);
    for (const auto& cnt : rawContours) {
      const cv::Rect rc = cv::boundingRect(cnt);
      const double ptW = rc.width * sx;
      const double ptH = rc.height * sy;
      if (ptW < 7.0 || ptW > 30.0 || ptH < 0.8 || ptH > 5.0) continue;
      if (ptW < ptH * 2.0) continue;
      const double area = cv::contourArea(cnt);
      const double fillRatio =
          area / std::max(1.0, static_cast<double>(rc.width) * static_cast<double>(rc.height));
      if (fillRatio < 0.45) continue;
      const cv::Scalar meanBgr = cv::mean(cropBgr(rc), satMask(rc));
      VectorBar vb;
      vb.box = {region.x0 + rc.x * sx, region.y0 + rc.y * sy,
                region.x0 + (rc.x + rc.width) * sx, region.y0 + (rc.y + rc.height) * sy};
      vb.b = static_cast<unsigned int>(std::clamp(std::round(meanBgr[0]), 0.0, 255.0));
      vb.g = static_cast<unsigned int>(std::clamp(std::round(meanBgr[1]), 0.0, 255.0));
      vb.r = static_cast<unsigned int>(std::clamp(std::round(meanBgr[2]), 0.0, 255.0));
      rawBars.push_back(vb);
    }
  }

  // Separate small square legend swatches from actual data bars, and capture legend series names.
  struct LegendSwatch {
    unsigned int r = 0, g = 0, b = 0;
    std::string name;
    RectD box;
  };
  std::vector<LegendSwatch> legendEntries;
  std::vector<VectorBar> bars;
  const double maxSwatchW = std::max(16.0, region.w() * 0.052);
  const double maxSwatchH = std::max(16.0, region.h() * 0.068);

  for (const auto& vb : rawBars) {
    const double bw = vb.box.w();
    const double bh = vb.box.h();
    const double aspect = (bh > 1e-6) ? (bw / bh) : 99.0;
    const bool smallSquare =
        (bw <= maxSwatchW && bh <= maxSwatchH && aspect >= 0.45 && aspect <= 2.4);
    const bool lineSwatch = (bw >= 7.0 && bw <= 28.0 && bh <= 4.5);
    if (smallSquare || lineSwatch) {
      std::string legName;
      double bestDx = 1e9;
      for (const auto& tl : labels) {
        if (tl.text.find('%') != std::string::npos) continue;
        const double dx = tl.box.x0 - vb.box.x1;
        const double dy = std::fabs(tl.box.cy() - vb.box.cy());
        if (dx >= -4.0 && dx <= std::max(28.0, region.w() * 0.08) &&
            dy <= std::max(8.0, bh * 1.1) && dx < bestDx) {
          bestDx = dx;
          legName = tl.text;
        }
      }
      if (!legName.empty()) {
        bool dupLeg = false;
        for (const auto& ex : legendEntries) {
          if (ex.name == legName) {
            dupLeg = true;
            break;
          }
        }
        if (!dupLeg) legendEntries.push_back({vb.r, vb.g, vb.b, legName, vb.box});
      }
      // Small square swatches are never data bars.
      continue;
    }
    bars.push_back(vb);
  }

  auto resolveSeriesName = [&](unsigned int cr, unsigned int cg, unsigned int cb, size_t fallbackIdx) {
    int bestDist2 = 52 * 52;
    std::string matched;
    for (const auto& le : legendEntries) {
      const int dr = static_cast<int>(cr) - static_cast<int>(le.r);
      const int dg = static_cast<int>(cg) - static_cast<int>(le.g);
      const int db = static_cast<int>(cb) - static_cast<int>(le.b);
      const int d2 = dr * dr + dg * dg + db * db;
      if (d2 < bestDist2) {
        bestDist2 = d2;
        matched = le.name;
      }
    }
    return matched.empty() ? ("系列" + std::to_string(fallbackIdx + 1)) : matched;
  };

  auto isLegendLabel = [&](const TextLine& tl) {
    for (const auto& le : legendEntries) {
      if (tl.text == le.name && std::fabs(tl.box.cy() - le.box.cy()) <= std::max(10.0, le.box.h() * 1.2) &&
          tl.box.x0 >= le.box.x0 - 4.0 && tl.box.x0 <= le.box.x1 + std::max(32.0, region.w() * 0.10)) {
        return true;
      }
    }
    return false;
  };

  // Find chart title: wide/centered non-numeric text near the top of the region
  std::string detectedTitle;
  double titleBottomY = region.y0;
  for (const auto& tl : labels) {
    if (tl.box.y0 > region.y0 + region.h() * 0.22) continue;
    if (isLegendLabel(tl)) continue;
    double dummy = 0.0;
    if (parseNumericLabel(tl.text, dummy)) continue;
    if (std::fabs(tl.box.cx() - region.cx()) < region.w() * 0.30 && tl.text.size() >= 2) {
      if (detectedTitle.empty() || tl.fontSize > 11.0) {
        detectedTitle = tl.text;
        titleBottomY = std::max(titleBottomY, tl.box.y1);
      }
    }
  }

  // Check if the region clearly carries a Cartesian Y-axis numeric scale on the left
  // (prevents percentage line/bar charts from being misclassified as Pie charts).
  bool hasLeftMonotonicYAxis = false;
  {
    struct ProbeTick {
      double y = 0.0;
      double v = 0.0;
    };
    std::vector<ProbeTick> leftTicks;
    for (const auto& tl : labels) {
      if (tl.box.x1 <= region.x0 + region.w() * 0.24 && tl.box.cy() > titleBottomY) {
        double v = 0.0;
        if (parseNumericLabel(tl.text, v)) leftTicks.push_back({tl.box.cy(), v});
      }
    }
    std::sort(leftTicks.begin(), leftTicks.end(),
              [](const ProbeTick& a, const ProbeTick& b) { return a.y < b.y; });
    if (leftTicks.size() >= 2 &&
        (leftTicks.back().y - leftTicks.front().y) > region.h() * 0.22 &&
        leftTicks.front().v > leftTicks.back().v) {
      hasLeftMonotonicYAxis = true;
    }
  }

  // 2) Try VERTICAL COLUMN CHART (bars sharing a common bottom baseline y1)
  if (bars.size() >= 2) {
    double bestBaseY = 0.0;
    std::vector<VectorBar> bestBars;
    const double baseTol = std::max(3.0, region.h() * 0.035);
    for (const auto& ref : bars) {
      if (ref.box.w() > region.w() * 0.45) continue;
      if (ref.box.h() < region.h() * 0.05) continue;
      std::vector<VectorBar> group;
      double maxH = 0.0;
      for (const auto& b : bars) {
        if (b.box.w() > region.w() * 0.45) continue;
        if (std::fabs(b.box.y1 - ref.box.y1) <= baseTol && b.box.h() >= region.h() * 0.03) {
          group.push_back(b);
          maxH = std::max(maxH, b.box.h());
        }
      }
      if (maxH >= region.h() * 0.08 && group.size() > bestBars.size()) {
        bestBars = std::move(group);
        bestBaseY = ref.box.y1;
      }
    }

    if (bestBars.size() >= 2) {
      std::sort(bestBars.begin(), bestBars.end(),
                [](const VectorBar& a, const VectorBar& b) { return a.box.cx() < b.box.cx(); });

      const double plotX0 = bestBars.front().box.x0;
      const double plotX1 = bestBars.back().box.x1;

      struct AxisTick {
        double pos = 0.0;
        double val = 0.0;
      };
      std::vector<AxisTick> yTicks;
      for (const auto& tl : labels) {
        if (tl.box.x1 <= plotX0 + region.w() * 0.04 && tl.box.cy() >= titleBottomY - 2.0 &&
            tl.box.cy() <= bestBaseY + region.h() * 0.06) {
          double v = 0.0;
          if (parseNumericLabel(tl.text, v)) yTicks.push_back({tl.box.cy(), v});
        }
      }
      std::sort(yTicks.begin(), yTicks.end(),
                [](const AxisTick& a, const AxisTick& b) { return a.pos < b.pos; });

      bool hasYScale = false;
      double scaleSlope = 0.0;
      double scaleBaseVal = 0.0;
      if (yTicks.size() >= 2 && std::fabs(yTicks.back().pos - yTicks.front().pos) > 10.0) {
        const double dy = yTicks.back().pos - yTicks.front().pos;
        const double dv = yTicks.front().val - yTicks.back().val;
        if (dv > 0.0) {
          scaleSlope = dv / dy;
          scaleBaseVal = yTicks.back().val + (yTicks.back().pos - bestBaseY) * scaleSlope;
          hasYScale = true;
        }
      }

      struct ColorCluster {
        unsigned int r = 0, g = 0, b = 0;
        std::vector<VectorBar> items;
      };
      std::vector<ColorCluster> colorClusters;
      for (const auto& vb : bestBars) {
        bool matched = false;
        for (auto& cc : colorClusters) {
          const int dr = static_cast<int>(vb.r) - static_cast<int>(cc.r);
          const int dg = static_cast<int>(vb.g) - static_cast<int>(cc.g);
          const int db = static_cast<int>(vb.b) - static_cast<int>(cc.b);
          if (dr * dr + dg * dg + db * db < 38 * 38) {
            cc.items.push_back(vb);
            matched = true;
            break;
          }
        }
        if (!matched && colorClusters.size() < 6) {
          colorClusters.push_back({vb.r, vb.g, vb.b, {vb}});
        }
      }

      // Check for vertical STACKED bar segments directly atop base bars (same cx & width,
      // stacked y1 ≈ lower bar y0, distinct color) when all base bars share 1 series color.
      bool isStackedBars = false;
      if (colorClusters.size() == 1 && hasYScale && bestBars.size() >= 2) {
        std::vector<double> stackTopY(bestBars.size(), 0.0);
        for (size_t i = 0; i < bestBars.size(); ++i) stackTopY[i] = bestBars[i].box.y0;
        std::vector<char> barUsed(bars.size(), 0);
        for (size_t bi = 0; bi < bars.size(); ++bi) {
          if (std::fabs(bars[bi].box.y1 - bestBaseY) <= baseTol) barUsed[bi] = 1;
        }
        bool addedLayer = true;
        while (addedLayer && colorClusters.size() < 6) {
          addedLayer = false;
          std::vector<VectorBar> layerBars;
          for (size_t ci = 0; ci < bestBars.size(); ++ci) {
            const auto& baseB = bestBars[ci];
            int bestBi = -1;
            double bestDy = baseTol * 1.4;
            for (size_t bi = 0; bi < bars.size(); ++bi) {
              if (barUsed[bi]) continue;
              const auto& cand = bars[bi];
              if (cand.box.h() < region.h() * 0.025 || cand.box.w() > region.w() * 0.45) continue;
              if (std::fabs(cand.box.cx() - baseB.box.cx()) > std::max(4.0, baseB.box.w() * 0.40)) {
                continue;
              }
              if (cand.box.w() < baseB.box.w() * 0.65 || cand.box.w() > baseB.box.w() * 1.35) {
                continue;
              }
              const double dy = std::fabs(cand.box.y1 - stackTopY[ci]);
              if (dy <= bestDy) {
                bestDy = dy;
                bestBi = static_cast<int>(bi);
              }
            }
            if (bestBi >= 0) {
              barUsed[static_cast<size_t>(bestBi)] = 1;
              stackTopY[ci] = bars[static_cast<size_t>(bestBi)].box.y0;
              layerBars.push_back(bars[static_cast<size_t>(bestBi)]);
            }
          }
          if (layerBars.size() * 2 >= bestBars.size() && layerBars.size() >= 2) {
            ColorCluster lc{layerBars[0].r, layerBars[0].g, layerBars[0].b, std::move(layerBars)};
            colorClusters.push_back(std::move(lc));
            isStackedBars = true;
            addedLayer = true;
          }
        }
      }

      std::vector<TextLine> xLabels;
      for (const auto& tl : labels) {
        if (isLegendLabel(tl)) continue;
        if (tl.box.y0 >= bestBaseY - 2.0 && tl.box.y0 <= bestBaseY + region.h() * 0.22 &&
            tl.box.cx() >= plotX0 - region.w() * 0.12 && tl.box.cx() <= plotX1 + region.w() * 0.12) {
          xLabels.push_back(tl);
        }
      }
      std::sort(xLabels.begin(), xLabels.end(),
                [](const TextLine& a, const TextLine& b) { return a.box.cx() < b.box.cx(); });
      // If multiple rows of text sit below bestBaseY (e.g. X ticks + X-axis title), keep the top row closest to bestBaseY
      if (xLabels.size() > 2) {
        double minY0 = 1e18;
        for (const auto& xl : xLabels) minY0 = std::min(minY0, xl.box.y0);
        std::vector<TextLine> topRow;
        for (const auto& xl : xLabels) {
          if (xl.box.y0 <= minY0 + std::max(8.0, xl.fontSize * 0.9)) topRow.push_back(xl);
        }
        if (topRow.size() >= 2) xLabels = std::move(topRow);
      }

      auto findDirectBarValue = [&](const VectorBar& vb, double& outVal) -> bool {
        double bestD = 1e9;
        bool found = false;
        for (const auto& tl : labels) {
          if (isLegendLabel(tl)) continue;
          if (tl.box.cy() > vb.box.y0 + vb.box.h() * 0.35) continue;
          if (tl.box.y1 < vb.box.y0 - region.h() * 0.14) continue;
          if (std::fabs(tl.box.cx() - vb.box.cx()) > std::max(vb.box.w() * 1.15, 14.0)) continue;
          double v = 0.0;
          if (parseNumericLabel(tl.text, v)) {
            const double d = std::fabs(tl.box.cx() - vb.box.cx()) + std::fabs(vb.box.y0 - tl.box.y1);
            if (d < bestD) {
              bestD = d;
              outVal = v;
              found = true;
            }
          }
        }
        return found;
      };

      size_t nCats = 0;
      for (const auto& cc : colorClusters) nCats = std::max(nCats, cc.items.size());
      if (nCats >= 2 && (hasYScale || !labels.empty())) {
        int resolvedCount = 0;
        int totalBars = 0;
        chart.type = isStackedBars ? ChartType::BarStacked : ChartType::Bar;
        chart.title = detectedTitle;
        chart.categories.clear();
        chart.series.clear();

        std::vector<double> catX;
        if (xLabels.size() == nCats) {
          for (const auto& xl : xLabels) {
            chart.categories.push_back(xl.text);
            catX.push_back(xl.box.cx());
          }
        } else {
          const auto& primary = *std::max_element(
              colorClusters.begin(), colorClusters.end(),
              [](const ColorCluster& a, const ColorCluster& b) { return a.items.size() < b.items.size(); });
          for (size_t i = 0; i < primary.items.size(); ++i) {
            const double cx = primary.items[i].box.cx();
            catX.push_back(cx);
            std::string lbl;
            double bestD = 1e9;
            for (const auto& xl : xLabels) {
              const double d = std::fabs(xl.box.cx() - cx);
              if (d < bestD &&
                  d < std::max(28.0, (plotX1 - plotX0) / std::max(1.0, static_cast<double>(nCats)) * 0.75)) {
                bestD = d;
                lbl = xl.text;
              }
            }
            chart.categories.push_back(lbl.empty() ? ("项目" + std::to_string(i + 1)) : lbl);
          }
        }

        for (size_t s = 0; s < colorClusters.size(); ++s) {
          const auto& cc = colorClusters[s];
          if (cc.items.empty()) continue;
          ChartSeries ser;
          ser.name = resolveSeriesName(cc.r, cc.g, cc.b, s);
          ser.hexColor = rgbToHex(cc.r, cc.g, cc.b);
          ser.values.assign(catX.size(), 0.0);

          for (const auto& vb : cc.items) {
            size_t bestIdx = 0;
            double bestD = 1e9;
            for (size_t i = 0; i < catX.size(); ++i) {
              const double d = std::fabs(vb.box.cx() - catX[i]);
              if (d < bestD) {
                bestD = d;
                bestIdx = i;
              }
            }
            ++totalBars;
            double val = 0.0;
            if (!isStackedBars && findDirectBarValue(vb, val)) {
              ser.values[bestIdx] = val;
              ++resolvedCount;
            } else if (hasYScale) {
              val = isStackedBars ? (vb.box.h() * scaleSlope)
                                  : (scaleBaseVal + (bestBaseY - vb.box.y0) * scaleSlope);
              ser.values[bestIdx] = std::round(val * 100.0) / 100.0;
              ++resolvedCount;
            }
          }
          chart.series.push_back(std::move(ser));
        }

        if (totalBars > 0 && resolvedCount == totalBars) {
          chart.confidence = hasYScale ? 0.85 : 0.78;
          return chart;
        }
        chart.categories.clear();
        chart.series.clear();
      }
    }
  }

  // 3) Try HORIZONTAL BAR CHART (ChartType::BarHoriz: bars sharing a common left baseline x0)
  if (bars.size() >= 2) {
    double bestBaseX = 0.0;
    std::vector<VectorBar> bestHBars;
    const double baseTolX = std::max(3.0, region.w() * 0.035);
    for (const auto& ref : bars) {
      if (ref.box.h() > region.h() * 0.38) continue;
      if (ref.box.w() < region.w() * 0.05) continue;
      std::vector<VectorBar> group;
      double maxW = 0.0;
      for (const auto& b : bars) {
        if (b.box.h() > region.h() * 0.38) continue;
        if (std::fabs(b.box.x0 - ref.box.x0) <= baseTolX && b.box.w() >= region.w() * 0.03) {
          group.push_back(b);
          maxW = std::max(maxW, b.box.w());
        }
      }
      if (maxW >= region.w() * 0.08 && group.size() > bestHBars.size()) {
        bestHBars = std::move(group);
        bestBaseX = ref.box.x0;
      }
    }

    if (bestHBars.size() >= 2) {
      std::sort(bestHBars.begin(), bestHBars.end(),
                [](const VectorBar& a, const VectorBar& b) { return a.box.cy() < b.box.cy(); });
      const double plotY0 = bestHBars.front().box.y0;
      const double plotY1 = bestHBars.back().box.y1;

      struct AxisTickX {
        double pos = 0.0;
        double val = 0.0;
      };
      std::vector<AxisTickX> xTicks;
      for (const auto& tl : labels) {
        if (tl.box.y0 >= plotY1 - 4.0 && tl.box.cx() >= bestBaseX - region.w() * 0.05) {
          double v = 0.0;
          if (parseNumericLabel(tl.text, v)) xTicks.push_back({tl.box.cx(), v});
        }
      }
      std::sort(xTicks.begin(), xTicks.end(),
                [](const AxisTickX& a, const AxisTickX& b) { return a.pos < b.pos; });

      bool hasXScale = false;
      double scaleSlopeX = 0.0;
      double scaleBaseValX = 0.0;
      if (xTicks.size() >= 2 && (xTicks.back().pos - xTicks.front().pos) > 12.0) {
        const double dx = xTicks.back().pos - xTicks.front().pos;
        const double dv = xTicks.back().val - xTicks.front().val;
        if (dv > 0.0) {
          scaleSlopeX = dv / dx;
          scaleBaseValX = xTicks.front().val + (bestBaseX - xTicks.front().pos) * scaleSlopeX;
          hasXScale = true;
        }
      }

      struct ColorClusterH {
        unsigned int r = 0, g = 0, b = 0;
        std::vector<VectorBar> items;
      };
      std::vector<ColorClusterH> colorClusters;
      for (const auto& vb : bestHBars) {
        bool matched = false;
        for (auto& cc : colorClusters) {
          const int dr = static_cast<int>(vb.r) - static_cast<int>(cc.r);
          const int dg = static_cast<int>(vb.g) - static_cast<int>(cc.g);
          const int db = static_cast<int>(vb.b) - static_cast<int>(cc.b);
          if (dr * dr + dg * dg + db * db < 38 * 38) {
            cc.items.push_back(vb);
            matched = true;
            break;
          }
        }
        if (!matched && colorClusters.size() < 6) {
          colorClusters.push_back({vb.r, vb.g, vb.b, {vb}});
        }
      }

      std::vector<TextLine> yCatLabels;
      for (const auto& tl : labels) {
        if (isLegendLabel(tl)) continue;
        if (tl.box.x1 <= bestBaseX + 4.0 &&
            tl.box.cy() >= plotY0 - region.h() * 0.08 &&
            tl.box.cy() <= plotY1 + region.h() * 0.08) {
          yCatLabels.push_back(tl);
        }
      }
      std::sort(yCatLabels.begin(), yCatLabels.end(),
                [](const TextLine& a, const TextLine& b) { return a.box.cy() < b.box.cy(); });

      auto findDirectHBarValue = [&](const VectorBar& vb, double& outVal) -> bool {
        double bestD = 1e9;
        bool found = false;
        for (const auto& tl : labels) {
          if (isLegendLabel(tl)) continue;
          if (tl.box.cx() < vb.box.x1 - vb.box.w() * 0.25) continue;
          if (tl.box.x0 > vb.box.x1 + region.w() * 0.16) continue;
          if (std::fabs(tl.box.cy() - vb.box.cy()) > std::max(vb.box.h() * 1.1, 12.0)) continue;
          double v = 0.0;
          if (parseNumericLabel(tl.text, v)) {
            const double d = std::fabs(tl.box.cy() - vb.box.cy()) + std::fabs(tl.box.x0 - vb.box.x1);
            if (d < bestD) {
              bestD = d;
              outVal = v;
              found = true;
            }
          }
        }
        return found;
      };

      size_t nCats = 0;
      for (const auto& cc : colorClusters) nCats = std::max(nCats, cc.items.size());
      if (nCats >= 2 && (hasXScale || !labels.empty())) {
        int resolvedCount = 0;
        int totalBars = 0;
        chart.type = ChartType::BarHoriz;
        chart.title = detectedTitle;
        chart.categories.clear();
        chart.series.clear();

        std::vector<double> catY;
        if (yCatLabels.size() == nCats) {
          for (const auto& yl : yCatLabels) {
            chart.categories.push_back(yl.text);
            catY.push_back(yl.box.cy());
          }
        } else {
          const auto& primary = *std::max_element(
              colorClusters.begin(), colorClusters.end(),
              [](const ColorClusterH& a, const ColorClusterH& b) { return a.items.size() < b.items.size(); });
          for (size_t i = 0; i < primary.items.size(); ++i) {
            const double cy = primary.items[i].box.cy();
            catY.push_back(cy);
            std::string lbl;
            double bestD = 1e9;
            for (const auto& yl : yCatLabels) {
              const double d = std::fabs(yl.box.cy() - cy);
              if (d < bestD && d < std::max(24.0, (plotY1 - plotY0) / std::max(1.0, static_cast<double>(nCats)) * 0.75)) {
                bestD = d;
                lbl = yl.text;
              }
            }
            chart.categories.push_back(lbl.empty() ? ("项目" + std::to_string(i + 1)) : lbl);
          }
        }

        for (size_t s = 0; s < colorClusters.size(); ++s) {
          const auto& cc = colorClusters[s];
          if (cc.items.empty()) continue;
          ChartSeries ser;
          ser.name = resolveSeriesName(cc.r, cc.g, cc.b, s);
          ser.hexColor = rgbToHex(cc.r, cc.g, cc.b);
          ser.values.assign(catY.size(), 0.0);

          for (const auto& vb : cc.items) {
            size_t bestIdx = 0;
            double bestD = 1e9;
            for (size_t i = 0; i < catY.size(); ++i) {
              const double d = std::fabs(vb.box.cy() - catY[i]);
              if (d < bestD) {
                bestD = d;
                bestIdx = i;
              }
            }
            ++totalBars;
            double val = 0.0;
            if (findDirectHBarValue(vb, val)) {
              ser.values[bestIdx] = val;
              ++resolvedCount;
            } else if (hasXScale) {
              val = scaleBaseValX + (vb.box.x1 - bestBaseX) * scaleSlopeX;
              ser.values[bestIdx] = std::round(val * 100.0) / 100.0;
              ++resolvedCount;
            }
          }
          chart.series.push_back(std::move(ser));
        }

        if (totalBars > 0 && resolvedCount == totalBars) {
          chart.confidence = hasXScale ? 0.84 : 0.76;
          return chart;
        }
        chart.categories.clear();
        chart.series.clear();
      }
    }
  }

  // 4) Try LINE CHART (when Y-axis numeric scale OR Cartesian axes + direct marker labels exist)
  if (!cropBgr.empty() && cropBgr.cols >= 100 && cropBgr.rows >= 80 && labels.size() >= 5) {
    struct Tick {
      double pos = 0.0;
      double val = 0.0;
    };
    std::vector<Tick> yTicks;
    for (const auto& tl : labels) {
      if (tl.box.x1 <= region.x0 + region.w() * 0.24 && tl.box.cy() > titleBottomY) {
        double v = 0.0;
        if (parseNumericLabel(tl.text, v)) yTicks.push_back({tl.box.cy(), v});
      }
    }
    std::sort(yTicks.begin(), yTicks.end(),
              [](const Tick& a, const Tick& b) { return a.pos < b.pos; });

    const bool hasYScale =
        (yTicks.size() >= 2 && (yTicks.back().pos - yTicks.front().pos) > region.h() * 0.22 &&
         yTicks.front().val > yTicks.back().val);

    double yTop = hasYScale ? yTicks.front().pos : (titleBottomY + 4.0);
    double yBot = hasYScale ? yTicks.back().pos : (region.y0 + region.h() * 0.82);
    const double vTop = hasYScale ? yTicks.front().val : 100.0;
    const double vBot = hasYScale ? yTicks.back().val : 0.0;

    std::vector<TextLine> xLabels;
    if (hasYScale) {
      double maxTickX1 = region.x0;
      for (const auto& tl : labels) {
        if (tl.box.x1 <= region.x0 + region.w() * 0.24 && tl.box.cy() > titleBottomY) {
          double v = 0.0;
          if (parseNumericLabel(tl.text, v)) maxTickX1 = std::max(maxTickX1, tl.box.x1);
        }
      }
      for (const auto& tl : labels) {
        if (isLegendLabel(tl)) continue;
        double dv = 0.0;
        const bool isNumTick =
            (tl.box.x1 <= region.x0 + region.w() * 0.22 && parseNumericLabel(tl.text, dv));
        if (isNumTick) continue;
        if (tl.box.y0 >= yBot - 4.0 &&
            (tl.box.cx() >= maxTickX1 - 2.0 || tl.box.x0 >= region.x0 + region.w() * 0.10)) {
          xLabels.push_back(tl);
        }
      }
    } else if (hasCartesianAxisLines) {
      double maxTextCy = -1e9;
      for (const auto& tl : labels) {
        if (isLegendLabel(tl) || tl.text == detectedTitle) continue;
        double dv = 0.0;
        if (parseNumericLabel(tl.text, dv)) continue;
        if (tl.box.cy() > region.y0 + region.h() * 0.55) {
          maxTextCy = std::max(maxTextCy, tl.box.cy());
        }
      }
      if (maxTextCy > -1e8) {
        double minCatTop = region.y1;
        for (const auto& tl : labels) {
          if (isLegendLabel(tl) || tl.text == detectedTitle) continue;
          double dv = 0.0;
          if (parseNumericLabel(tl.text, dv)) continue;
          if (std::fabs(tl.box.cy() - maxTextCy) <= 10.0) {
            xLabels.push_back(tl);
            minCatTop = std::min(minCatTop, tl.box.y0);
          }
        }
        yBot = std::max(yTop + 20.0, minCatTop - 4.0);
      }
    }
    std::sort(xLabels.begin(), xLabels.end(),
              [](const TextLine& a, const TextLine& b) { return a.box.cx() < b.box.cx(); });

    if (hasYScale || (hasCartesianAxisLines && xLabels.size() >= 3)) {

      if (xLabels.size() >= 3 && xLabels.size() <= 24) {
        cv::Mat hsv;
        cv::cvtColor(cropBgr, hsv, cv::COLOR_BGR2HSV);
        cv::Mat mask;
        cv::inRange(hsv, cv::Scalar(0, 70, 40), cv::Scalar(180, 255, 240), mask);

        const double pxPerUnitX = static_cast<double>(cropBgr.cols) / region.w();
        const double pxPerUnitY = static_cast<double>(cropBgr.rows) / region.h();
        const int pyTop =
            std::clamp(static_cast<int>(std::round((yTop - region.y0) * pxPerUnitY)), 0, cropBgr.rows - 1);
        const int pyBot =
            std::clamp(static_cast<int>(std::round((yBot - region.y0) * pxPerUnitY)), pyTop + 1, cropBgr.rows - 1);

        // Multi-series line chart extraction using legend swatch colors
        if (legendEntries.size() >= 2 && hasYScale) {
          std::vector<ChartSeries> multiSeries;
          bool allSeriesOk = true;
          const int maxDxM = std::max(4, static_cast<int>(std::round(7.0 * pxPerUnitX)));
          for (const auto& le : legendEntries) {
            ChartSeries ms;
            ms.name = le.name;
            ms.hexColor = rgbToHex(le.r, le.g, le.b);
            int mHits = 0;
            for (const auto& xl : xLabels) {
              const int px = std::clamp(
                  static_cast<int>(std::round((xl.box.cx() - region.x0) * pxPerUnitX)), 0,
                  cropBgr.cols - 1);
              std::vector<int> ys;
              for (int absDx = 0; absDx <= maxDxM && ys.empty(); ++absDx) {
                for (int sign = -1; sign <= 1 && ys.empty(); sign += (absDx == 0 ? 3 : 2)) {
                  const int cx = px + sign * absDx;
                  if (cx < 0 || cx >= cropBgr.cols) continue;
                  for (int y = pyTop; y <= pyBot; ++y) {
                    if (mask.at<uint8_t>(y, cx) == 0) continue;
                    const cv::Vec3b bgr = cropBgr.at<cv::Vec3b>(y, cx);
                    const int dr = static_cast<int>(bgr[2]) - static_cast<int>(le.r);
                    const int dg = static_cast<int>(bgr[1]) - static_cast<int>(le.g);
                    const int db = static_cast<int>(bgr[0]) - static_cast<int>(le.b);
                    if (dr * dr + dg * dg + db * db <= 65 * 65) ys.push_back(y);
                  }
                }
              }
              if (!ys.empty()) {
                const int medY = ys[ys.size() / 2];
                const double docY = region.y0 + medY / pxPerUnitY;
                const double ratio = (yBot - docY) / std::max(1.0, yBot - yTop);
                const double val = vBot + ratio * (vTop - vBot);
                ms.values.push_back(std::round(val * 100.0) / 100.0);
                ++mHits;
              }
            }
            if (mHits == static_cast<int>(xLabels.size()) && mHits >= 3) {
              multiSeries.push_back(std::move(ms));
            } else {
              allSeriesOk = false;
              break;
            }
          }
          if (allSeriesOk && multiSeries.size() >= 2) {
            chart.type = ChartType::Line;
            chart.title = detectedTitle;
            for (const auto& xl : xLabels) chart.categories.push_back(xl.text);
            chart.series = std::move(multiSeries);
            chart.confidence = 0.78;
            return chart;
          }
        }

        ChartSeries ser;
        ser.name = legendEntries.size() == 1 ? legendEntries[0].name : "趋势";
        int hits = 0;
        bool multiSeriesAmbiguity = (legendEntries.size() > 1);
        double sumR = 0, sumG = 0, sumB = 0;

        const int maxDx = std::max(4, static_cast<int>(std::round(7.0 * pxPerUnitX)));
        for (const auto& xl : xLabels) {
          const int px =
              std::clamp(static_cast<int>(std::round((xl.box.cx() - region.x0) * pxPerUnitX)), 0, cropBgr.cols - 1);
          std::vector<int> ys;
          for (int absDx = 0; absDx <= maxDx && ys.empty(); ++absDx) {
            for (int sign = -1; sign <= 1 && ys.empty(); sign += (absDx == 0 ? 3 : 2)) {
              const int cx = px + sign * absDx;
              if (cx < 0 || cx >= cropBgr.cols) continue;
              for (int y = pyTop; y <= pyBot; ++y) {
                if (mask.at<uint8_t>(y, cx) > 0) {
                  ys.push_back(y);
                  const cv::Vec3b bgr = cropBgr.at<cv::Vec3b>(y, cx);
                  sumB += bgr[0];
                  sumG += bgr[1];
                  sumR += bgr[2];
                }
              }
            }
          }
          if (!ys.empty()) {
            // If two widely separated colored strokes exist at the same X, do not average them
            // into a fabricated midpoint series; fall back to high-DPI PNG instead.
            if (ys.back() - ys.front() > std::max(14, static_cast<int>((pyBot - pyTop) * 0.18))) {
              multiSeriesAmbiguity = true;
              break;
            }
            const int medY = ys[ys.size() / 2];
            const double docY = region.y0 + medY / pxPerUnitY;

            // Prefer an explicit numeric data label printed near the marker (docX, docY)
            double directVal = 0.0;
            bool haveDirect = false;
            double bestLabelDist = 1e9;
            for (const auto& tl : labels) {
              if (isLegendLabel(tl)) continue;
              if (tl.box.y0 >= yBot - 4.0 || (hasYScale && tl.box.x1 <= region.x0 + region.w() * 0.22)) continue;
              double lv = 0.0;
              if (!parseNumericLabel(tl.text, lv)) continue;
              const double d = std::hypot(tl.box.cx() - xl.box.cx(), tl.box.cy() - docY);
              if (d < bestLabelDist && d <= std::max(24.0, region.h() * 0.14)) {
                bestLabelDist = d;
                directVal = lv;
                haveDirect = true;
              }
            }

            if (haveDirect) {
              ser.values.push_back(directVal);
              ++hits;
            } else if (hasYScale) {
              const double ratio = (yBot - docY) / std::max(1.0, yBot - yTop);
              const double val = vBot + ratio * (vTop - vBot);
              ser.values.push_back(std::round(val * 100.0) / 100.0);
              ++hits;
            }
          }
        }

        // Require EVERY X category to resolve cleanly (never fabricate 0.0 for missing points).
        if (!multiSeriesAmbiguity && hits == static_cast<int>(xLabels.size()) && hits >= 3) {
          chart.type = ChartType::Line;
          chart.title = detectedTitle;
          for (const auto& xl : xLabels) chart.categories.push_back(xl.text);
          const double denom = std::max(1.0, static_cast<double>(hits));
          ser.hexColor = rgbToHex(static_cast<unsigned int>(sumR / denom),
                                  static_cast<unsigned int>(sumG / denom),
                                  static_cast<unsigned int>(sumB / denom));
          chart.series.push_back(std::move(ser));
          chart.confidence = 0.72;
          return chart;
        }
      }
    }
  }

  // 5) Try PIE CHART when there is NO Cartesian X/Y axis scale (bar/line checks already ran above)
  if (!hasLeftMonotonicYAxis && !hasCartesianAxisLines) {
    struct PieSlice {
      std::string label;
      double pct = 0.0;
      RectD box;
    };
    std::vector<PieSlice> slices;
    for (const auto& tl : labels) {
      double pct = 0.0;
      std::string lbl;
      if (extractPercentFromText(tl.text, pct, lbl)) {
        if (lbl.empty()) {
          double bestDist = 1e9;
          for (const auto& other : labels) {
            if (&other == &tl) continue;
            double dval = 0.0;
            if (parseNumericLabel(other.text, dval)) continue;
            if (other.text == detectedTitle) continue;
            const double dist = std::hypot(other.box.cx() - tl.box.cx(), other.box.cy() - tl.box.cy());
            if (dist < bestDist && dist < std::max(region.w(), region.h()) * 0.25) {
              bestDist = dist;
              lbl = other.text;
            }
          }
        }
        slices.push_back(
            {lbl.empty() ? ("类别" + std::to_string(slices.size() + 1)) : lbl, pct, tl.box});
      }
    }
    if (slices.size() >= 2 && slices.size() <= 16) {
      double pctSum = 0.0;
      for (const auto& s : slices) pctSum += s.pct;
      if (pctSum >= 78.0 && pctSum <= 122.0) {
        chart.type = ChartType::Pie;
        chart.title = detectedTitle;
        ChartSeries ser;
        ser.name = "占比";
        for (const auto& s : slices) {
          chart.categories.push_back(s.label);
          ser.values.push_back(s.pct);
        }
        chart.series.push_back(std::move(ser));
        chart.confidence = (pctSum >= 92.0 && pctSum <= 108.0) ? 0.85 : 0.65;
        return chart;
      }
    }
  }

  return chart;
}

// ---------------------------------------------------------------------------
// Electronic PDF Page Analyzer (PDFium text + vector objects + images)
// ---------------------------------------------------------------------------

bool hasExplicitBoldFontToken(const std::string& lowerFontName) {
  static const char* kBoldTokens[] = {
      "bold", "-bd", "_bd", ",bd", "black", "heavy", "semibold", "demibold", "extrabold", "ultrabold",
  };
  for (const char* tok : kBoldTokens) {
    if (lowerFontName.find(tok) != std::string::npos) return true;
  }
  return false;
}

bool hasExplicitItalicFontToken(const std::string& lowerFontName) {
  static const char* kItalicTokens[] = {
      "italic", "oblique", "slanted", "-it", "_it", ",it", "boldit", "regularit",
  };
  for (const char* tok : kItalicTokens) {
    if (lowerFontName.find(tok) != std::string::npos) return true;
  }
  return false;
}

std::string extractMeaningfulTextColorHex(FPDF_TEXTPAGE tp, int charIdx) {
  unsigned int r = 0, g = 0, b = 0, a = 0;
  if (!FPDFText_GetFillColor(tp, charIdx, &r, &g, &b, &a)) return {};
  if (a < 40) return {};
  const unsigned int maxC = std::max({r, g, b});
  const unsigned int minC = std::min({r, g, b});
  // Ignore default black / near-black text and invisible near-white text.
  if (maxC < 48) return {};
  if (minC > 235) return {};
  // Keep colored text (chroma >= 28) or intentional mid-gray text (e.g. #595959 subtitles).
  if ((maxC - minC) < 28 && (minC < 72 || maxC > 185)) return {};
  return rgbToHex(r, g, b);
}

void extractPdfPageTextLines(FPDF_PAGE page, const Affine2D& ptd, std::vector<TextLine>& outLines) {
  outLines.clear();
  FPDF_TEXTPAGE tp = FPDFText_LoadPage(page);
  if (!tp) return;

  struct RawGlyph {
    RectD ink;
    RectD loose;
    double fs = 10.5;
    bool bold = false;
    bool italic = false;
    std::string hexColor;
    std::string s;
  };
  std::vector<RawGlyph> glyphs;
  const int nChars = FPDFText_CountChars(tp);
  glyphs.reserve(static_cast<size_t>(std::max(0, nChars)));
  const int rot = FPDFPage_GetRotation(page) & 3;
  constexpr double kHalfPi = 1.5707963267948966;

  for (int i = 0; i < nChars; ++i) {
    const unsigned int cp = FPDFText_GetUnicode(tp, i);
    if (cp == 0 || cp == 0xFFFE || cp == 0xFFFF || cp == '\r' || cp == '\n' ||
        cp == 0x0B || cp == 0x0C) {
      continue;
    }
    const float ang = FPDFText_GetCharAngle(tp, i);
    if (ang > -0.5f) {
      const double normAng = std::fmod(std::fabs(static_cast<double>(ang)), kHalfPi);
      const double distOrtho = std::min(normAng, kHalfPi - normAng);
      if (rot == 0 && std::fabs(static_cast<double>(ang)) > 0.12) continue;
      if (rot != 0 && distOrtho > 0.14) continue;
    }

    double l = 0, r = 0, bt = 0, top = 0;
    if (!FPDFText_GetCharBox(tp, i, &l, &r, &bt, &top)) continue;
    RectD inkBox = ptd.applyRect(l, bt, r, top);
    RectD looseBox = inkBox;

    FS_RECTF lr{};
    if (FPDFText_GetLooseCharBox(tp, i, &lr) &&
        (lr.right > lr.left || cp == ' ') && lr.top > lr.bottom) {
      RectD lb = ptd.applyRect(lr.left, lr.bottom, lr.right, lr.top);
      if (lb.w() >= 0.0 && lb.h() > 0.0) looseBox = lb;
    }
    if (inkBox.w() <= 1e-3 && looseBox.w() <= 1e-3) continue;

    double fs = FPDFText_GetFontSize(tp, i);
    if (fs <= 0.0) fs = std::max(6.0, looseBox.h());

    char fontName[128] = {};
    int fontFlags = 0;
    FPDFText_GetFontInfo(tp, i, fontName, sizeof(fontName), &fontFlags);
    std::string fn(fontName);
    for (char& c : fn) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    const int weight = FPDFText_GetFontWeight(tp, i);
    const bool forceBoldFlag = (fontFlags & 0x40000) != 0;  // PDF FontDescriptor ForceBold (bit 19)
    const bool italicFlag = (fontFlags & 0x40) != 0;        // PDF FontDescriptor Italic (bit 7)
    bool isBold = false;
    if (weight > 0) {
      isBold = (weight >= 600) || forceBoldFlag;
    } else {
      isBold = forceBoldFlag || hasExplicitBoldFontToken(fn);
    }
    const bool isItalic = italicFlag || hasExplicitItalicFontToken(fn);
    std::string hexColor = (cp == ' ' || cp == '\t') ? std::string() : extractMeaningfulTextColorHex(tp, i);

    glyphs.push_back({inkBox, looseBox, fs, isBold, isItalic, std::move(hexColor), cpToUtf8Doc(cp)});
  }
  FPDFText_ClosePage(tp);

  if (glyphs.empty()) return;

  // Group glyphs into horizontal lines by typographic vertical center (searching all lines
  // so multi-column PDF streams emitted column-by-column still group cleanly).
  struct RawLine {
    double meanCy = 0.0;
    double meanFs = 10.5;
    std::vector<RawGlyph> items;
  };
  std::vector<RawLine> rawLines;
  for (const auto& g : glyphs) {
    const double gcy = g.loose.cy();
    int bestIdx = -1;
    double bestDy = 1e9;
    for (int idx = static_cast<int>(rawLines.size()) - 1; idx >= 0; --idx) {
      const double tol = std::max(3.0, 0.44 * std::min(g.fs, rawLines[static_cast<size_t>(idx)].meanFs));
      const double dy = std::fabs(gcy - rawLines[static_cast<size_t>(idx)].meanCy);
      if (dy <= tol && dy < bestDy) {
        bestDy = dy;
        bestIdx = idx;
        if (dy <= 1.0) break;
      }
    }
    if (bestIdx >= 0) {
      auto& rl = rawLines[static_cast<size_t>(bestIdx)];
      const double n = static_cast<double>(rl.items.size());
      rl.meanCy = (rl.meanCy * n + gcy) / (n + 1.0);
      rl.meanFs = (rl.meanFs * n + g.fs) / (n + 1.0);
      rl.items.push_back(g);
    } else {
      rawLines.push_back({gcy, g.fs, {g}});
    }
  }

  // Split lines at wide horizontal column/axis gaps, and synthesize spaces only on true token jumps.
  for (auto& rlObj : rawLines) {
    auto& rl = rlObj.items;
    std::sort(rl.begin(), rl.end(),
              [](const RawGlyph& a, const RawGlyph& b) { return a.loose.cx() < b.loose.cx(); });
    size_t segStart = 0;
    while (segStart < rl.size()) {
      size_t segEnd = segStart + 1;
      while (segEnd < rl.size()) {
        const double looseGap = rl[segEnd].loose.x0 - rl[segEnd - 1].loose.x1;
        const double inkGap = rl[segEnd].ink.x0 - rl[segEnd - 1].ink.x1;
        const double fs = std::max(6.0, rl[segEnd - 1].fs);
        if (looseGap > std::max(fs * 2.5, 22.0) && inkGap > std::max(fs * 2.7, 24.0)) break;
        ++segEnd;
      }
      TextLine tl;
      bool haveBox = false;
      double fsSum = 0.0;
      int boldCnt = 0;
      int nonSpace = 0;
      auto appendToRuns = [&](const std::string& ch, double fsVal, bool bVal, bool iVal,
                              const std::string& colVal, bool isWhitespace) {
        if (ch.empty()) return;
        if (isWhitespace) {
          if (!tl.runs.empty()) {
            tl.runs.back().text += ch;
          }
          return;
        }
        const double clampedFs = std::clamp(fsVal, 7.0, 28.0);
        if (!tl.runs.empty()) {
          DocRun& back = tl.runs.back();
          if (back.bold == bVal && back.italic == iVal && back.hexColor == colVal &&
              std::fabs(back.fontSizePt - clampedFs) <= 0.8) {
            back.text += ch;
            return;
          }
        }
        DocRun nr;
        nr.text = ch;
        nr.fontSizePt = clampedFs;
        nr.bold = bVal;
        nr.italic = iVal;
        nr.hexColor = colVal;
        tl.runs.push_back(std::move(nr));
      };

      for (size_t k = segStart; k < segEnd; ++k) {
        const auto& g = rl[k];
        if (k > segStart && !tl.text.empty() && tl.text.back() != ' ' && g.s != " ") {
          const double looseGap = g.loose.x0 - rl[k - 1].loose.x1;
          const double inkGap = g.ink.x0 - rl[k - 1].ink.x1;
          const double fs = std::max(6.0, g.fs);
          if (looseGap > std::max(2.2, fs * 0.24) && inkGap > std::max(3.4, fs * 0.44)) {
            tl.text.push_back(' ');
            appendToRuns(" ", g.fs, g.bold, g.italic, g.hexColor, /*isWhitespace=*/true);
          }
        }
        tl.text += g.s;
        const bool isWs = (g.s == " " || g.s == "\t");
        appendToRuns(g.s, g.fs, g.bold, g.italic, g.hexColor, isWs);
        const RectD ubox = (g.loose.w() > 0.0 && g.loose.h() > 0.0) ? g.loose : g.ink;
        if (!haveBox) {
          tl.box = ubox;
          haveBox = true;
        } else {
          tl.box = rectUnion(tl.box, ubox);
        }
        if (!isWs) {
          fsSum += g.fs;
          if (g.bold) ++boldCnt;
          ++nonSpace;
        }
      }
      // Trim trailing whitespace on the last run so runs match trimUtf8(tl.text).
      while (!tl.runs.empty()) {
        std::string& rt = tl.runs.back().text;
        while (!rt.empty() && static_cast<unsigned char>(rt.back()) <= ' ') rt.pop_back();
        if (rt.empty()) {
          tl.runs.pop_back();
        } else {
          break;
        }
      }
      tl.text = trimUtf8(tl.text);
      if (!tl.text.empty() && nonSpace > 0) {
        tl.fontSize = fsSum / static_cast<double>(nonSpace);
        tl.bold = (boldCnt * 2 >= nonSpace);
        outLines.push_back(std::move(tl));
      }
      segStart = segEnd;
    }
  }
}

struct AxisRuleSeg {
  RectD box;
  bool horiz = false;
};

void inspectPdfObjectRecursive(FPDF_PAGEOBJECT obj, const Affine2D& parentCtm, const Affine2D& ptd,
                               double pageW, double pageH, std::vector<RectD>& imageRects,
                               std::vector<RectD>& vectorGraphicRects,
                               std::vector<VectorBar>& vectorBars,
                               std::vector<AxisRuleSeg>& axisLines, int depth,
                               bool* hasFullPageImage = nullptr) {
  if (!obj || depth > 8) return;
  const int otype = FPDFPageObj_GetType(obj);

  FS_MATRIX fm{1, 0, 0, 1, 0, 0};
  Affine2D local;
  if (FPDFPageObj_GetMatrix(obj, &fm)) {
    local = {fm.a, fm.b, fm.c, fm.d, fm.e, fm.f};
  }
  const Affine2D ctm = parentCtm.compose(local);

  if (otype == FPDF_PAGEOBJ_FORM) {
    const int cnt = FPDFFormObj_CountObjects(obj);
    for (int i = 0; i < cnt; ++i) {
      inspectPdfObjectRecursive(FPDFFormObj_GetObject(obj, static_cast<unsigned long>(i)), ctm, ptd,
                                pageW, pageH, imageRects, vectorGraphicRects, vectorBars, axisLines,
                                depth + 1, hasFullPageImage);
    }
    return;
  }

  // FPDFPageObj_GetBounds returns bounds in parent space (already including `local`).
  float l = 0, bt = 0, r = 0, top = 0;
  if (!FPDFPageObj_GetBounds(obj, &l, &bt, &r, &top)) return;
  const Affine2D parentToDisp = ptd.compose(parentCtm);
  RectD rc = parentToDisp.applyRect(l, bt, r, top);
  if (rc.w() < 0.5 && rc.h() < 0.5) return;

  if (otype == FPDF_PAGEOBJ_IMAGE) {
    if (rc.w() >= pageW * 0.72 && rc.h() >= pageH * 0.72 && hasFullPageImage) {
      *hasFullPageImage = true;
    }
    if (rc.w() >= 48.0 && rc.h() >= 36.0 && !(rc.w() > pageW * 0.95 && rc.h() > pageH * 0.95)) {
      imageRects.push_back(rc);
    }
    return;
  }

  if (otype == FPDF_PAGEOBJ_PATH) {
    // Recompute exact transformed path bounds from path segments so rotated paths are exact.
    const int nSeg = FPDFPath_CountSegments(obj);
    const Affine2D pathToDisp = ptd.compose(ctm);
    if (nSeg >= 2) {
      double minX = 1e18, minY = 1e18, maxX = -1e18, maxY = -1e18;
      bool anyPt = false;
      for (int si = 0; si < nSeg; ++si) {
        FPDF_PATHSEGMENT seg = FPDFPath_GetPathSegment(obj, si);
        if (!seg) continue;
        float fx = 0, fy = 0;
        if (!FPDFPathSegment_GetPoint(seg, &fx, &fy)) continue;
        double dx = 0, dy = 0;
        pathToDisp.apply(fx, fy, &dx, &dy);
        minX = std::min(minX, dx);
        maxX = std::max(maxX, dx);
        minY = std::min(minY, dy);
        maxY = std::max(maxY, dy);
        anyPt = true;
      }
      if (anyPt) rc = {minX, minY, maxX, maxY};
    }

    if (rc.w() > pageW * 0.92 && rc.h() > pageH * 0.88) return;

    if ((rc.h() <= 2.5 && rc.w() >= 24.0) || (rc.w() <= 2.5 && rc.h() >= 18.0)) {
      axisLines.push_back({rc, rc.w() >= rc.h()});
      return;
    }

    // Short saturated colored horizontal stroke (e.g., line-chart legend swatch "— 2025")
    if (rc.h() <= 4.5 && rc.w() >= 8.0 && rc.w() <= 26.0) {
      unsigned int sr = 0, sg = 0, sb = 0, sa = 0;
      if (FPDFPageObj_GetStrokeColor(obj, &sr, &sg, &sb, &sa) && sa > 40) {
        const unsigned int satDiff = std::max({sr, sg, sb}) - std::min({sr, sg, sb});
        if (satDiff >= 35) {
          vectorBars.push_back({rc, sr, sg, sb});
          vectorGraphicRects.push_back(rc);
          return;
        }
      }
    }

    int fillMode = FPDF_FILLMODE_NONE;
    FPDF_BOOL stroke = FALSE;
    FPDFPath_GetDrawMode(obj, &fillMode, &stroke);
    unsigned int fr = 0, fg = 0, fb = 0, fa = 0;
    bool hasColorFill = false;
    if (fillMode != FPDF_FILLMODE_NONE && FPDFPageObj_GetFillColor(obj, &fr, &fg, &fb, &fa) &&
        fa > 40) {
      const bool isNearWhite = (fr > 238 && fg > 238 && fb > 238);
      const bool isLightGray =
          (std::max({fr, fg, fb}) - std::min({fr, fg, fb}) < 16 && fr > 215);
      if (!isNearWhite && !isLightGray) {
        hasColorFill = true;
        if (rc.w() >= 4.0 && rc.h() >= 4.0 && rc.w() < pageW * 0.82 && rc.h() < pageH * 0.65) {
          vectorBars.push_back({rc, fr, fg, fb});
        }
      }
    }

    if (hasColorFill || (stroke && rc.w() >= 10.0 && rc.h() >= 10.0)) {
      vectorGraphicRects.push_back(rc);
    }
  }
}

void clusterGraphicRects(std::vector<RectD>& rects, double mergePad) {
  bool merged = true;
  while (merged) {
    merged = false;
    for (size_t i = 0; i < rects.size() && !merged; ++i) {
      for (size_t j = i + 1; j < rects.size(); ++j) {
        if (rectsOverlap(rects[i], rects[j], mergePad)) {
          rects[i] = rectUnion(rects[i], rects[j]);
          rects.erase(rects.begin() + static_cast<ptrdiff_t>(j));
          merged = true;
          break;
        }
      }
    }
  }
}

void clusterGraphicRectsAvoidTables(std::vector<RectD>& rects, double mergePad,
                                    const std::vector<RectD>& tableRects) {
  auto hitsTable = [&](const RectD& u) -> bool {
    for (const auto& trc : tableRects) {
      if (rectOverlapRatio(trc, u) > 0.15 || rectOverlapRatio(u, trc) > 0.25) return true;
    }
    return false;
  };
  bool merged = true;
  while (merged) {
    merged = false;
    for (size_t i = 0; i < rects.size() && !merged; ++i) {
      for (size_t j = i + 1; j < rects.size(); ++j) {
        if (rectsOverlap(rects[i], rects[j], mergePad)) {
          const RectD u = rectUnion(rects[i], rects[j]);
          if (hitsTable(u)) continue;
          rects[i] = u;
          rects.erase(rects.begin() + static_cast<ptrdiff_t>(j));
          merged = true;
          break;
        }
      }
    }
  }
}

bool startsWithSectionPrefix(const std::string& raw) {
  const std::string s = trimUtf8(raw);
  if (s.empty()) return false;
  static const char* kCjkPrefixes[] = {
      "一、", "二、", "三、", "四、", "五、", "六、", "七、", "八、", "九、", "十、",
      "（一）", "（二）", "（三）", "（四）", "（五）", "(一)", "(二)", "(三)", "第",
  };
  for (const char* p : kCjkPrefixes) {
    const size_t n = std::strlen(p);
    if (s.size() >= n && s.compare(0, n, p) == 0) {
      if (std::strcmp(p, "第") == 0) {
        return s.find("章") != std::string::npos || s.find("节") != std::string::npos ||
               s.find("部分") != std::string::npos;
      }
      return true;
    }
  }
  if (s[0] >= '1' && s[0] <= '9') {
    size_t k = 0;
    while (k < s.size() && ((s[k] >= '0' && s[k] <= '9') || s[k] == '.')) ++k;
    if (k >= 2 && k < s.size() && (s[k - 1] == '.' || s[k] == ' ' || s[k] == ')')) return true;
  }
  return false;
}

bool startsWithListMarker(const std::string& raw) {
  const std::string s = trimUtf8(raw);
  if (s.empty()) return false;
  if (startsWithSectionPrefix(s)) return true;
  static const char* kBullets[] = {
      "•", "·", "▪", "■", "●", "○", "※", "- ", "* ", "— ",
      "\xE2\x98\x91", "\xE2\x98\x90",  // ☑, ☐
  };
  for (const char* b : kBullets) {
    const size_t n = std::strlen(b);
    if (s.size() >= n && s.compare(0, n, b) == 0) return true;
  }
  if (s[0] == '[' || s[0] == '(') {
    size_t k = 1;
    while (k < s.size() && s[k] >= '0' && s[k] <= '9') ++k;
    if (k > 1 && k < s.size() && (s[k] == ']' || s[k] == ')')) return true;
  }
  if (s.size() >= 6 && s.compare(0, 3, "（") == 0 && s[3] >= '0' && s[3] <= '9') return true;
  return false;
}

bool isCaptionLine(const std::string& raw) {
  const std::string s = trimUtf8(raw);
  if (s.compare(0, 6, "Figure") == 0 || s.compare(0, 4, "Fig.") == 0 ||
      s.compare(0, 5, "Table") == 0) {
    return true;
  }
  if (s.size() >= 4 && (s.compare(0, 3, "图") == 0 || s.compare(0, 3, "表") == 0)) {
    size_t k = 3;
    while (k < s.size() && (s[k] == ' ' || s[k] == '\t' ||
           (k + 1 < s.size() && static_cast<unsigned char>(s[k]) == 0xC2 &&
            static_cast<unsigned char>(s[k + 1]) == 0xA0))) {
      k += (static_cast<unsigned char>(s[k]) == 0xC2) ? 2 : 1;
    }
    if (k < s.size() && s[k] >= '0' && s[k] <= '9') return true;
  }
  return false;
}

// Recursive band-wise N-column XY-cut reading-order sort: keeps full-width & standalone
// centered header/author elements in top-to-bottom order while emitting side-by-side 2-, 3-,
// or 4-column bands strictly column-by-column (left to right), preventing PP-DocLayoutV4
// D^2RO from zig-zagging across clean column gutters.
void sortPageItemsReadingOrder(std::vector<PageBlockItem>& items, double pageW) {
  if (items.size() <= 1) return;
  auto cmpYX = [](const PageBlockItem& a, const PageBlockItem& b) {
    if (std::fabs(a.sortY - b.sortY) > 6.0) return a.sortY < b.sortY;
    return a.sortX < b.sortX;
  };
  auto cmpWithinCol = [&](const PageBlockItem& a, const PageBlockItem& b) {
    if (std::fabs(a.sortY - b.sortY) > 8.0) return a.sortY < b.sortY;
    if (a.readingOrder >= 0 && b.readingOrder >= 0 && a.readingOrder != b.readingOrder) {
      return a.readingOrder < b.readingOrder;
    }
    return a.sortX < b.sortX;
  };
  std::sort(items.begin(), items.end(), cmpYX);
  if (pageW <= 1.0) return;

  // Detect 3+ column layouts (e.g. U.S. Federal Register newspapers) so narrow middle-column
  // paragraphs crossing 0.50*pageW are NEVER misclassified as full-page horizontal barriers!
  bool isThreeColPage = false;
  {
    int leftN = 0, midN = 0, rightN = 0;
    for (const auto& it : items) {
      const double w = it.box.w();
      if (w <= 0.0 || w > pageW * 0.42) continue;
      if (it.box.x1 < pageW * 0.44) ++leftN;
      else if (it.box.x0 > pageW * 0.56) ++rightN;
      else if (it.box.x0 < pageW * 0.48 && it.box.x1 > pageW * 0.52) ++midN;
    }
    isThreeColPage = (leftN >= 2 && midN >= 2 && rightN >= 2);
  }

  // An item is a horizontal band barrier if it spans >52% across the center OR if it is a
  // standalone centered line (e.g. IEEE author line / short title) crossing the center with
  // zero side-by-side horizontal peers on its vertical row (except middle-column items on
  // 3+ column pages).
  std::vector<char> isBarrier(items.size(), 0);
  for (size_t i = 0; i < items.size(); ++i) {
    const auto& it = items[i];
    const double w = it.box.w();
    if (w <= 0.0 || (w >= pageW * 0.52 && it.box.x0 < pageW * 0.44 && it.box.x1 > pageW * 0.56)) {
      isBarrier[i] = 1;
      continue;
    }
    if (!isThreeColPage && it.box.x0 < pageW * 0.45 && it.box.x1 > pageW * 0.55) {
      bool hasPeer = false;
      for (size_t j = 0; j < items.size(); ++j) {
        if (j == i) continue;
        const auto& ot = items[j];
        const double ovY = std::min(it.box.y1, ot.box.y1) - std::max(it.box.y0, ot.box.y0);
        const double minH = std::max(8.0, std::min(it.box.h(), ot.box.h()));
        if (ovY > minH * 0.25 &&
            (ot.box.x1 <= it.box.x0 + 4.0 || ot.box.x0 >= it.box.x1 - 4.0)) {
          hasPeer = true;
          break;
        }
      }
      if (!hasPeer) isBarrier[i] = 1;
    }
  }

  std::vector<PageBlockItem> result;
  result.reserve(items.size());

  std::function<void(std::vector<PageBlockItem>&, double, double, int)> sortSlice =
      [&](std::vector<PageBlockItem>& slice, double sX0, double sX1, int depth) {
        if (slice.size() <= 1) {
          for (auto& b : slice) result.push_back(std::move(b));
          slice.clear();
          return;
        }
        const double sW = std::max(1.0, sX1 - sX0);
        double bestSplit = -1.0;
        double bestGutter = 0.0;
        if (depth < 4 && slice.size() >= 3 && sW >= pageW * 0.30) {
          std::vector<double> edges;
          edges.reserve(slice.size() * 2);
          for (const auto& it : slice) {
            edges.push_back(it.box.x0);
            edges.push_back(it.box.x1);
          }
          std::sort(edges.begin(), edges.end());
          const double minMid = sX0 + sW * 0.16;
          const double maxMid = sX1 - sW * 0.16;
          for (size_t i = 0; i + 1 < edges.size(); ++i) {
            const double mid = 0.5 * (edges[i] + edges[i + 1]);
            if (mid < minMid || mid > maxMid) continue;
            bool crosses = false;
            int leftCnt = 0, rightCnt = 0;
            double maxLeftX = -1e18, minRightX = 1e18;
            for (const auto& it : slice) {
              if (it.box.x0 < mid - 2.0 && it.box.x1 > mid + 2.0) {
                crosses = true;
                break;
              }
              if (it.box.cx() < mid) {
                ++leftCnt;
                maxLeftX = std::max(maxLeftX, it.box.x1);
              } else {
                ++rightCnt;
                minRightX = std::min(minRightX, it.box.x0);
              }
            }
            if (!crosses && leftCnt >= 1 && rightCnt >= 1 && (leftCnt + rightCnt) >= 3) {
              const double gutter = minRightX - maxLeftX;
              const double minG = (leftCnt >= 4 && rightCnt >= 4)
                                      ? std::max(3.0, pageW * 0.002)
                                      : std::max(10.0, pageW * 0.010);
              if (gutter >= minG && gutter > bestGutter) {
                bestGutter = gutter;
                bestSplit = mid;
              }
            }
          }
        }

        if (bestSplit > 0.0) {
          std::vector<PageBlockItem> leftCol, rightCol;
          for (auto& it : slice) {
            if (it.box.cx() < bestSplit) leftCol.push_back(std::move(it));
            else rightCol.push_back(std::move(it));
          }
          slice.clear();
          sortSlice(leftCol, sX0, bestSplit, depth + 1);
          sortSlice(rightCol, bestSplit, sX1, depth + 1);
          return;
        }

        if (depth > 0) {
          std::sort(slice.begin(), slice.end(), cmpWithinCol);
        } else {
          size_t orderedCnt = 0;
          for (const auto& it : slice) {
            if (it.readingOrder >= 0) ++orderedCnt;
          }
          if (orderedCnt >= slice.size() * 2 / 3 && orderedCnt >= 2) {
            std::stable_sort(slice.begin(), slice.end(),
                             [&](const PageBlockItem& a, const PageBlockItem& b) {
                               if (a.readingOrder >= 0 && b.readingOrder >= 0 &&
                                   a.readingOrder != b.readingOrder) {
                                 return a.readingOrder < b.readingOrder;
                               }
                               return cmpYX(a, b);
                             });
          } else {
            std::sort(slice.begin(), slice.end(), cmpYX);
          }
        }
        for (auto& it : slice) result.push_back(std::move(it));
        slice.clear();
      };

  std::vector<PageBlockItem> curBand;
  for (size_t i = 0; i < items.size(); ++i) {
    if (isBarrier[i]) {
      sortSlice(curBand, 0.0, pageW, 0);
      result.push_back(std::move(items[i]));
    } else {
      curBand.push_back(std::move(items[i]));
    }
  }
  sortSlice(curBand, 0.0, pageW, 0);
  items = std::move(result);
}

// Emits a page's sorted items into `outBlocks`, inserting genuine continuous 2-column Word
// sections (<w:cols w:num="2"/> + column break) ONLY when a clean balanced 2-column prose
// band is present (e.g. academic journals / newsletters). 3+ column bands stay cleanly sorted
// in exact column-major reading order without mis-forcing a 2-column Word section.
void emitPageItemsWithColumns(std::vector<PageBlockItem>& items, double pageW, double pageH,
                              bool enableTrueTwoCol, std::vector<DocBlock>& outBlocks) {
  sortPageItemsReadingOrder(items, pageW);
  if (!enableTrueTwoCol || items.size() < 4 || pageW <= 1.0 || pageH <= 1.0) {
    for (auto& it : items) outBlocks.push_back(std::move(it.block));
    return;
  }

  bool isThreeColPage = false;
  {
    int leftN = 0, midN = 0, rightN = 0;
    for (const auto& it : items) {
      const double w = it.box.w();
      if (w <= 0.0 || w > pageW * 0.42) continue;
      if (it.box.x1 < pageW * 0.44) ++leftN;
      else if (it.box.x0 > pageW * 0.56) ++rightN;
      else if (it.box.x0 < pageW * 0.48 && it.box.x1 > pageW * 0.52) ++midN;
    }
    isThreeColPage = (leftN >= 2 && midN >= 2 && rightN >= 2);
  }
  std::vector<char> isBarrier(items.size(), 0);
  for (size_t i = 0; i < items.size(); ++i) {
    const auto& it = items[i];
    const double w = it.box.w();
    if (w <= 0.0 || (w >= pageW * 0.52 && it.box.x0 < pageW * 0.44 && it.box.x1 > pageW * 0.56)) {
      isBarrier[i] = 1;
      continue;
    }
    if (!isThreeColPage && it.box.x0 < pageW * 0.45 && it.box.x1 > pageW * 0.55) {
      bool hasPeer = false;
      for (size_t j = 0; j < items.size(); ++j) {
        if (j == i) continue;
        const auto& ot = items[j];
        const double ovY = std::min(it.box.y1, ot.box.y1) - std::max(it.box.y0, ot.box.y0);
        const double minH = std::max(8.0, std::min(it.box.h(), ot.box.h()));
        if (ovY > minH * 0.25 &&
            (ot.box.x1 <= it.box.x0 + 4.0 || ot.box.x0 >= it.box.x1 - 4.0)) {
          hasPeer = true;
          break;
        }
      }
      if (!hasPeer) isBarrier[i] = 1;
    }
  }
  auto cmpWithinCol = [](const PageBlockItem& a, const PageBlockItem& b) {
    if (std::fabs(a.sortY - b.sortY) > 8.0) return a.sortY < b.sortY;
    return a.sortX < b.sortX;
  };
  auto blockTextChars = [](const PageBlockItem& it) -> size_t {
    if (it.block.kind != DocBlock::Kind::Paragraph) return 0;
    return countCodepoints(it.block.para.text);
  };

  int activeCols = 1;
  auto switchCols = [&](int targetCols, int gapTwips) {
    if (targetCols == activeCols) return;
    DocBlock sb;
    sb.kind = DocBlock::Kind::SectionColumns;
    sb.nextColumnCount = targetCols;
    sb.colSpaceTwips = gapTwips;
    outBlocks.push_back(std::move(sb));
    activeCols = targetCols;
  };

  auto flushBand = [&](std::vector<PageBlockItem>& band) {
    if (band.empty()) return;
    if (band.size() < 4) {
      switchCols(1, 425);
      for (auto& b : band) outBlocks.push_back(std::move(b.block));
      band.clear();
      return;
    }
    std::vector<double> edges;
    for (const auto& it : band) {
      edges.push_back(it.box.x0);
      edges.push_back(it.box.x1);
    }
    std::sort(edges.begin(), edges.end());
    double bestSplit = -1.0;
    double bestGutter = 0.0;
    for (size_t i = 0; i + 1 < edges.size(); ++i) {
      const double mid = 0.5 * (edges[i] + edges[i + 1]);
      if (mid < pageW * 0.40 || mid > pageW * 0.60) continue;
      bool crosses = false;
      int leftCnt = 0, rightCnt = 0;
      double maxLeftX = -1e18, minRightX = 1e18;
      for (const auto& it : band) {
        if (it.box.x0 < mid - 2.0 && it.box.x1 > mid + 2.0) {
          crosses = true;
          break;
        }
        if (it.box.cx() < mid) {
          ++leftCnt;
          maxLeftX = std::max(maxLeftX, it.box.x1);
        } else {
          ++rightCnt;
          minRightX = std::min(minRightX, it.box.x0);
        }
      }
      if (!crosses && leftCnt >= 2 && rightCnt >= 2) {
        const double gutter = minRightX - maxLeftX;
        if (gutter >= std::max(10.0, pageW * 0.015) && gutter > bestGutter) {
          bestGutter = gutter;
          bestSplit = mid;
        }
      }
    }

    bool useTwoCol = false;
    std::vector<PageBlockItem> leftCol, rightCol;
    if (bestSplit > 0.0) {
      double minY = 1e18, maxY = -1e18;
      size_t leftChars = 0, rightChars = 0;
      bool hasWideTable = false;
      for (const auto& it : band) {
        minY = std::min(minY, it.box.y0);
        maxY = std::max(maxY, it.box.y1);
        if (it.block.kind == DocBlock::Kind::Table && it.box.w() > pageW * 0.50) {
          hasWideTable = true;
        }
        if (it.box.cx() < bestSplit) leftChars += blockTextChars(it);
        else rightChars += blockTextChars(it);
      }
      const double bandH = maxY - minY;
      if (!hasWideTable && bandH >= pageH * 0.22 && leftChars >= 40 && rightChars >= 40) {
        useTwoCol = true;
      }
    }

    if (useTwoCol) {
      for (auto& it : band) {
        if (it.box.cx() < bestSplit) leftCol.push_back(std::move(it));
        else rightCol.push_back(std::move(it));
      }
      std::sort(leftCol.begin(), leftCol.end(), cmpWithinCol);
      std::sort(rightCol.begin(), rightCol.end(), cmpWithinCol);
      // Scale gutter twips proportionally from detected column gap (clamped to 240..640 twips).
      const int gapTwips = std::clamp(
          static_cast<int>(std::llround((bestGutter / pageW) * 11906.0)), 240, 640);
      switchCols(2, gapTwips);
      for (auto& it : leftCol) {
        if (it.block.kind == DocBlock::Kind::Table) it.block.table.widthRatio = 1.0;
        if (it.block.kind == DocBlock::Kind::Image) {
          it.block.image.widthIn = std::min(it.block.image.widthIn, 2.9);
        }
        outBlocks.push_back(std::move(it.block));
      }
      DocBlock cb;
      cb.kind = DocBlock::Kind::ColumnBreak;
      outBlocks.push_back(std::move(cb));
      for (auto& it : rightCol) {
        if (it.block.kind == DocBlock::Kind::Table) it.block.table.widthRatio = 1.0;
        if (it.block.kind == DocBlock::Kind::Image) {
          it.block.image.widthIn = std::min(it.block.image.widthIn, 2.9);
        }
        outBlocks.push_back(std::move(it.block));
      }
    } else {
      switchCols(1, 425);
      for (auto& it : band) outBlocks.push_back(std::move(it.block));
    }
    band.clear();
  };

  std::vector<PageBlockItem> curBand;
  for (size_t i = 0; i < items.size(); ++i) {
    if (isBarrier[i]) {
      flushBand(curBand);
      switchCols(1, 425);
      outBlocks.push_back(std::move(items[i].block));
    } else {
      curBand.push_back(std::move(items[i]));
    }
  }
  flushBand(curBand);
}

// Normalizes a candidate running header/footer string by lowercasing ASCII, collapsing
// whitespace, and replacing digit runs with '#' so "Page 1 of 10" and "Page 2 of 10" match.
std::string normalizeRunningMarginText(const std::string& raw) {
  std::string s = trimUtf8(raw);
  if (s.empty() || countCodepoints(s) > 64) return {};
  std::string out;
  out.reserve(s.size());
  bool inDigits = false;
  bool prevSpace = false;
  for (size_t i = 0; i < s.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c >= '0' && c <= '9') {
      if (!inDigits) {
        out.push_back('#');
        inDigits = true;
      }
      prevSpace = false;
    } else if (c <= ' ') {
      inDigits = false;
      if (!prevSpace && !out.empty()) {
        out.push_back(' ');
        prevSpace = true;
      }
    } else {
      inDigits = false;
      prevSpace = false;
      out.push_back(static_cast<char>(c < 0x80 ? std::tolower(c) : c));
    }
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

bool isStandalonePageNumberLine(const TextLine& tl, double pageW, double pageH) {
  if (pageH <= 0.0 || pageW <= 0.0) return false;
  const double cy = tl.box.cy();
  const bool inMargin = (cy < pageH * 0.11) || (cy > pageH * 0.89);
  if (!inMargin) return false;
  if (tl.box.w() > pageW * 0.45) return false;

  std::string s = trimUtf8(tl.text);
  if (s.empty() || countCodepoints(s) > 24) return false;

  // Strip common decorative wrappers around page numbers: "- 3 -", "— 3 —", "[3]", "(3)", "· 3 ·"
  auto stripWrap = [](std::string& t) {
    bool changed = true;
    while (changed && !t.empty()) {
      changed = false;
      t = trimUtf8(t);
      if (t.size() >= 2 &&
          ((t.front() == '-' && t.back() == '-') || (t.front() == '[' && t.back() == ']') ||
           (t.front() == '(' && t.back() == ')') || (t.front() == '|' && t.back() == '|'))) {
        t = t.substr(1, t.size() - 2);
        changed = true;
      } else if (t.size() >= 6 &&
                 ((t.substr(0, 3) == "\xE2\x80\x94" && t.substr(t.size() - 3) == "\xE2\x80\x94") ||
                  (t.substr(0, 3) == "\xE2\x80\x93" && t.substr(t.size() - 3) == "\xE2\x80\x93"))) {
        t = t.substr(3, t.size() - 6);
        changed = true;
      } else if (t.size() >= 4 &&
                 t.substr(0, 2) == "\xC2\xB7" && t.substr(t.size() - 2) == "\xC2\xB7") {
        t = t.substr(2, t.size() - 4);
        changed = true;
      }
    }
    t = trimUtf8(t);
  };
  stripWrap(s);
  if (s.empty()) return false;

  auto isDigits1To4 = [](const std::string& t) {
    if (t.empty() || t.size() > 4) return false;
    for (unsigned char c : t) {
      if (c < '0' || c > '9') return false;
    }
    return true;
  };
  if (isDigits1To4(s)) return true;

  // "3 / 10" or "3/10"
  const size_t slash = s.find('/');
  if (slash != std::string::npos) {
    const std::string left = trimUtf8(s.substr(0, slash));
    const std::string right = trimUtf8(s.substr(slash + 1));
    if (isDigits1To4(left) && isDigits1To4(right)) return true;
  }

  // English: "Page 3", "Page 3 of 10", "P. 3", "p.3"
  std::string lower;
  lower.reserve(s.size());
  for (unsigned char c : s) {
    lower.push_back(static_cast<char>(c < 0x80 ? std::tolower(c) : c));
  }
  auto checkPagePrefix = [&](const std::string& pref) {
    if (lower.size() <= pref.size() || lower.compare(0, pref.size(), pref) != 0) return false;
    std::string rest = trimUtf8(lower.substr(pref.size()));
    if (isDigits1To4(rest)) return true;
    const size_t ofPos = rest.find(" of ");
    if (ofPos != std::string::npos) {
      return isDigits1To4(trimUtf8(rest.substr(0, ofPos))) &&
             isDigits1To4(trimUtf8(rest.substr(ofPos + 4)));
    }
    const size_t slPos = rest.find('/');
    if (slPos != std::string::npos) {
      return isDigits1To4(trimUtf8(rest.substr(0, slPos))) &&
             isDigits1To4(trimUtf8(rest.substr(slPos + 1)));
    }
    return false;
  };
  if (checkPagePrefix("page ") || checkPagePrefix("p. ") || checkPagePrefix("p.")) return true;

  // Chinese: "第 3 页", "第3页 共10页", "第3页/共10页"
  const std::string kDi = "\xE7\xAC\xAC";     // 第
  const std::string kYe = "\xE9\xA1\xB5";     // 页
  if (s.size() > kDi.size() + kYe.size() && s.compare(0, kDi.size(), kDi) == 0) {
    const size_t yePos = s.find(kYe, kDi.size());
    if (yePos != std::string::npos) {
      const std::string numPart = trimUtf8(s.substr(kDi.size(), yePos - kDi.size()));
      if (isDigits1To4(numPart)) {
        const std::string tail = trimUtf8(s.substr(yePos + kYe.size()));
        if (tail.empty() || countCodepoints(tail) <= 10) return true;
      }
    }
  }
  return false;
}

void appendRunsCoalesced(std::vector<DocRun>& dst, const std::vector<DocRun>& src, bool addSpace) {
  if (src.empty()) return;
  bool pendingSpace = (addSpace && !dst.empty());
  if (pendingSpace) {
    DocRun& back = dst.back();
    if (!back.isFormula && !back.superscript && !back.subscript && back.footnoteId == 0) {
      back.text.push_back(' ');
      pendingSpace = false;
    }
  }
  for (const auto& r : src) {
    if (r.text.empty() && r.footnoteId == 0) continue;
    if (pendingSpace) {
      DocRun sp;
      sp.text = " ";
      sp.fontSizePt = r.fontSizePt;
      dst.push_back(std::move(sp));
      pendingSpace = false;
    }
    if (!dst.empty()) {
      DocRun& back = dst.back();
      if (!back.isFormula && !r.isFormula && back.footnoteId == 0 && r.footnoteId == 0 &&
          back.bold == r.bold && back.italic == r.italic && back.underline == r.underline &&
          back.superscript == r.superscript && back.subscript == r.subscript &&
          back.strikethrough == r.strikethrough && back.hexColor == r.hexColor &&
          back.highlightHex == r.highlightHex && back.fontFamilyCjk == r.fontFamilyCjk &&
          back.fontFamilyLatin == r.fontFamilyLatin &&
          std::fabs(back.fontSizePt - r.fontSizePt) <= 0.8) {
        back.text += r.text;
        continue;
      }
    }
    dst.push_back(r);
  }
}

bool endsWithSentencePunct(const std::string& raw) {
  const std::string s = trimUtf8(raw);
  if (s.empty()) return false;
  const char last = s.back();
  if (last == '.' || last == '!' || last == '?' || last == ';' || last == ':') return true;
  if (s.size() >= 3) {
    const std::string tail = s.substr(s.size() - 3);
    if (tail == "\xE3\x80\x82" ||  // 。
        tail == "\xEF\xBC\x81" ||  // ！
        tail == "\xEF\xBC\x9F" ||  // ？
        tail == "\xEF\xBC\x9B" ||  // ；
        tail == "\xEF\xBC\x9A" ||  // ：
        tail == "\xE2\x80\x9D" ||  // ”
        tail == "\xE3\x80\x8B") {  // 》
      return true;
    }
  }
  return false;
}

// Emits clustered headings & body paragraphs, inferring the page's real text column bounds
// (bodyLeft/bodyRight) so full-width body lines are never misclassified as centered, while
// genuine centered titles, right-aligned signatures/dates, first-line indents, and natural
// paragraph breaks are faithfully reconstructed.
void buildParagraphBlocks(const std::vector<TextLine>& linesIn, double pageW,
                          std::vector<PageBlockItem>& outItems) {
  if (linesIn.empty()) return;

  // 0) Stitch same-Y scattered centered title fragments (e.g. spaced Chinese headers "通  知").
  std::vector<TextLine> lines = linesIn;
  std::sort(lines.begin(), lines.end(), [](const TextLine& a, const TextLine& b) {
    if (std::fabs(a.box.cy() - b.box.cy()) > 3.5) return a.box.cy() < b.box.cy();
    return a.box.x0 < b.box.x0;
  });
  {
    std::vector<TextLine> stitched;
    stitched.reserve(lines.size());
    size_t idx = 0;
    while (idx < lines.size()) {
      size_t j = idx + 1;
      const double refCy = lines[idx].box.cy();
      const double refFs = lines[idx].fontSize;
      while (j < lines.size() &&
             std::fabs(lines[j].box.cy() - refCy) <= std::max(3.0, refFs * 0.35) &&
             std::fabs(lines[j].fontSize - refFs) <= std::max(1.5, refFs * 0.14)) {
        ++j;
      }
      const size_t cnt = j - idx;
      if (cnt >= 2 && cnt <= 8) {
        bool allShort = true;
        double spanX0 = lines[idx].box.x0;
        double spanX1 = lines[j - 1].box.x1;
        for (size_t k = idx; k < j; ++k) {
          if (countCodepoints(lines[k].text) > 4) {
            allShort = false;
            break;
          }
        }
        const double spanCx = 0.5 * (spanX0 + spanX1);
        const bool centeredSpan =
            (pageW > 1.0 && std::fabs(spanCx - pageW * 0.5) < pageW * 0.08 &&
             (spanX1 - spanX0) < pageW * 0.65);
        if (allShort && centeredSpan) {
          TextLine merged = lines[idx];
          for (size_t k = idx + 1; k < j; ++k) {
            merged.text += " ";
            merged.text += lines[k].text;
            appendRunsCoalesced(merged.runs, lines[k].runs, /*addSpace=*/true);
            merged.box = rectUnion(merged.box, lines[k].box);
          }
          stitched.push_back(std::move(merged));
          idx = j;
          continue;
        }
      }
      for (size_t k = idx; k < j; ++k) stitched.push_back(std::move(lines[k]));
      idx = j;
    }
    lines = std::move(stitched);
  }

  // 1) Compute character-weighted median body font size so footnotes/headers don't skew bodyFs.
  std::vector<double> weightedSizes;
  weightedSizes.reserve(lines.size() * 4);
  int boldLines = 0;
  for (const auto& l : lines) {
    const size_t weight = std::clamp<size_t>(countCodepoints(l.text), 1, 24);
    for (size_t w = 0; w < weight; ++w) weightedSizes.push_back(l.fontSize);
    if (l.bold) ++boldLines;
  }
  std::sort(weightedSizes.begin(), weightedSizes.end());
  const double bodyFs = weightedSizes[weightedSizes.size() / 2];
  const bool mostlyBoldDoc = (boldLines * 4 >= static_cast<int>(lines.size()) * 3);

  std::vector<TextLine> sorted = std::move(lines);
  std::sort(sorted.begin(), sorted.end(), [](const TextLine& a, const TextLine& b) {
    if (std::fabs(a.box.y0 - b.box.y0) > 3.0) return a.box.y0 < b.box.y0;
    return a.box.x0 < b.box.x0;
  });

  // 2) Infer the page's real body text box (bodyLeft, bodyRight) and median line gap.
  std::vector<double> longLefts;
  std::vector<double> longRights;
  for (const auto& l : sorted) {
    if (pageW > 1.0 && l.box.w() >= pageW * 0.42 &&
        std::fabs(l.fontSize - bodyFs) <= std::max(2.5, bodyFs * 0.25)) {
      longLefts.push_back(l.box.x0);
      longRights.push_back(l.box.x1);
    }
  }
  double bodyLeft = pageW * 0.12;
  double bodyRight = pageW * 0.88;
  if (longLefts.size() >= 2) {
    std::sort(longLefts.begin(), longLefts.end());
    std::sort(longRights.begin(), longRights.end());
    // 15th percentile left edge skips first-line-indented lines; 85th percentile right edge skips short tails.
    bodyLeft = longLefts[longLefts.size() * 15 / 100];
    bodyRight = longRights[std::min(longRights.size() - 1, longRights.size() * 85 / 100)];
  } else if (longLefts.size() == 1) {
    bodyLeft = longLefts[0];
    bodyRight = longRights[0];
  } else if (sorted.size() >= 2 && pageW > 1.0) {
    double minX = 1e18, maxX = -1e18;
    for (const auto& l : sorted) {
      minX = std::min(minX, l.box.x0);
      maxX = std::max(maxX, l.box.x1);
    }
    if (maxX - minX >= pageW * 0.35) {
      bodyLeft = minX;
      bodyRight = maxX;
    }
  }
  const double bodyWidth = std::max(pageW * 0.45, bodyRight - bodyLeft);
  const double bodyCenter = 0.5 * (bodyLeft + bodyRight);

  std::vector<double> lineGaps;
  for (size_t k = 1; k < sorted.size(); ++k) {
    const double g = sorted[k].box.y0 - sorted[k - 1].box.y1;
    if (g >= -bodyFs * 0.15 && g <= bodyFs * 2.2) {
      // Only sample gaps between horizontally overlapping lines (same column)
      if (sorted[k].box.x0 < sorted[k - 1].box.x1 && sorted[k].box.x1 > sorted[k - 1].box.x0) {
        lineGaps.push_back(std::max(0.0, g));
      }
    }
  }
  double medianLineGap = bodyFs * 0.55;
  if (!lineGaps.empty()) {
    std::sort(lineGaps.begin(), lineGaps.end());
    medianLineGap = std::clamp(lineGaps[lineGaps.size() / 2], bodyFs * 0.15, bodyFs * 1.45);
  }

  auto classifyLineAlign = [&](const TextLine& tl) -> CellAlign {
    if (pageW <= 1.0) return CellAlign::Left;
    const double lu = std::max(tl.box.h(), tl.fontSize);
    const double w = tl.box.w();
    const double marginPad = std::max(lu * 1.4, bodyWidth * 0.07);

    // Truly centered ONLY when noticeably narrower than the body column, indented from BOTH
    // bodyLeft and bodyRight, and balanced around bodyCenter or page center.
    const bool narrowerThanBody = (w < bodyWidth * 0.78);
    const bool insetBothSides =
        (tl.box.x0 > bodyLeft + marginPad && tl.box.x1 < bodyRight - marginPad);
    const bool nearCenter =
        (std::fabs(tl.box.cx() - bodyCenter) < std::max(lu * 1.2, bodyWidth * 0.06)) ||
        (std::fabs(tl.box.cx() - pageW * 0.5) < std::max(lu * 1.2, pageW * 0.04));
    const bool looksLikeLongProseSentence =
        (countCodepoints(tl.text) > 18 && endsWithSentencePunct(tl.text) &&
         tl.fontSize <= bodyFs * 1.05);
    if (narrowerThanBody && insetBothSides && nearCenter && !looksLikeLongProseSentence) {
      return CellAlign::Center;
    }

    // Right-aligned (e.g. official document issuing agency / date signature block)
    if (w < bodyWidth * 0.58 &&
        tl.box.x0 > bodyLeft + bodyWidth * 0.34 &&
        tl.box.x1 >= bodyRight - std::max(lu * 3.0, bodyWidth * 0.14)) {
      return CellAlign::Right;
    }

    return CellAlign::Left;
  };

  auto detectHeadingLevel = [&](const TextLine& tl, CellAlign align) -> int {
    const size_t cp = countCodepoints(tl.text);
    if (tl.fontSize >= bodyFs * 1.36 && cp <= 60) return 1;
    if (tl.fontSize >= bodyFs * 1.15 && cp <= 60) return 2;
    if (tl.bold && !mostlyBoldDoc && cp <= 36 && tl.box.w() < bodyWidth * 0.92 &&
        (tl.fontSize >= bodyFs * 1.02 || startsWithSectionPrefix(tl.text)) &&
        !endsWithSentencePunct(tl.text)) {
      return 3;
    }
    if (!tl.bold && cp <= 20 && tl.fontSize >= bodyFs * 1.08 &&
        tl.box.w() < bodyWidth * 0.55 && !isCaptionLine(tl.text) &&
        !endsWithSentencePunct(tl.text) && align != CellAlign::Right) {
      return 3;
    }
    return 0;
  };

  std::vector<char> used(sorted.size(), 0);
  for (size_t i = 0; i < sorted.size(); ++i) {
    if (used[i]) continue;
    used[i] = 1;
    const TextLine& first = sorted[i];
    const double lineUnit = std::max(first.box.h(), first.fontSize);

    const CellAlign firstAlign = classifyLineAlign(first);
    const bool isCentered = (firstAlign == CellAlign::Center);
    const bool isRightAligned = (firstAlign == CellAlign::Right);
    const int heading = detectHeadingLevel(first, firstAlign);
    const bool firstIsCaption = isCaptionLine(first.text) && countCodepoints(first.text) <= 45;

    DocBlock blk;
    blk.kind = DocBlock::Kind::Paragraph;
    blk.para.headingLevel = heading;
    blk.para.fontSizePt = std::clamp(first.fontSize, 8.0, 26.0);
    blk.para.bold = first.bold || (heading > 0);
    blk.para.align = firstAlign;
    blk.para.text = first.text;
    if (!first.runs.empty()) {
      blk.para.runs = first.runs;
    }

    bool firstIndented = false;
    const double firstIndentPts = first.box.x0 - bodyLeft;
    if (heading == 0 && !isCentered && !isRightAligned) {
      if (startsWithListMarker(first.text)) {
        if (firstIndentPts > lineUnit * 0.8 && firstIndentPts < lineUnit * 4.5) {
          blk.para.leftIndentChars =
              std::clamp(std::round((firstIndentPts / std::max(8.0, first.fontSize)) * 2.0) / 2.0,
                         1.5, 4.0);
          blk.para.firstLineChars = -2.0;
        } else {
          blk.para.leftIndentChars = 2.0;
          blk.para.firstLineChars = -2.0;
        }
      } else if (firstIndentPts >= lineUnit * 1.1 && firstIndentPts <= lineUnit * 3.6) {
        firstIndented = true;
        const double chars =
            std::round((firstIndentPts / std::max(8.0, first.fontSize)) * 2.0) / 2.0;
        blk.para.firstLineChars = std::clamp(chars, 1.5, 3.0);
      }
    }

    RectD paraBox = first.box;
    double curBottom = first.box.y1;
    double lastLineRight = first.box.x1;
    double colLeft = first.box.x0;
    double colRight = first.box.x1;
    int mergedLineCount = 1;
    int fullWidthLines = (first.box.x1 >= bodyRight - std::max(lineUnit * 2.2, bodyWidth * 0.10)) ? 1 : 0;
    bool allSubsequentIndented = true;

    const double maxMergeGap = std::max(lineUnit * 1.35, medianLineGap * 1.55);

    if (heading == 0 && !isCentered && !isRightAligned && !firstIsCaption) {
      for (size_t j = i + 1; j < sorted.size(); ++j) {
        if (used[j]) continue;
        const TextLine& nxt = sorted[j];
        const double gapY = nxt.box.y0 - curBottom;
        if (gapY > maxMergeGap) break;
        if (gapY < -lineUnit * 0.45) continue;

        // Skip lines belonging to a different side-by-side column (they will form their own paragraph).
        if (nxt.box.x0 > colRight + lineUnit * 1.8 ||
            nxt.box.x1 < colLeft - lineUnit * 1.8) {
          continue;
        }

        // Stop if the previous line ended noticeably short of the right margin (end of paragraph).
        const bool prevEndedShort =
            (lastLineRight < bodyRight - std::max(lineUnit * 2.2, bodyWidth * 0.12));
        if (prevEndedShort &&
            (endsWithSentencePunct(blk.para.text) ||
             lastLineRight < bodyRight - std::max(lineUnit * 4.0, bodyWidth * 0.22))) {
          break;
        }

        // Stop if next line starts a new first-line-indented paragraph (when current paragraph
        // is already anchored near bodyLeft).
        const double nxtIndentPts = nxt.box.x0 - bodyLeft;
        const bool nxtLooksFirstIndented =
            (nxtIndentPts >= lineUnit * 1.1 && nxtIndentPts <= lineUnit * 3.6);
        if (nxtLooksFirstIndented &&
            (mergedLineCount >= 2 || !firstIndented ||
             std::fabs(nxt.box.x0 - first.box.x0) > lineUnit * 0.8)) {
          // If line 1 was indented and line 2 is ALSO indented at the same x0, it's either a
          // new 1-line indented paragraph (if line 1 ended short/punct) or an indented block quote.
          if (mergedLineCount >= 2 || !firstIndented || endsWithSentencePunct(blk.para.text)) {
            break;
          }
        }

        const CellAlign nxtAlign = classifyLineAlign(nxt);
        if (nxtAlign == CellAlign::Center || nxtAlign == CellAlign::Right) break;
        if (detectHeadingLevel(nxt, nxtAlign) > 0) break;

        // Allow returning from first-line indent back to bodyLeft, but reject unrelated X shifts.
        const double refLeft = std::min(colLeft, bodyLeft);
        if (std::fabs(nxt.box.x0 - refLeft) > lineUnit * 3.6 &&
            std::fabs(nxt.box.x0 - colLeft) > lineUnit * 2.5) {
          break;
        }

        if (std::fabs(nxt.fontSize - first.fontSize) > std::max(1.8, first.fontSize * 0.16)) break;
        const bool curTailBold = !blk.para.runs.empty() ? blk.para.runs.back().bold : first.bold;
        const bool nxtHeadBold = !nxt.runs.empty() ? nxt.runs.front().bold : nxt.bold;
        if (nxt.bold != first.bold && nxtHeadBold != curTailBold) break;
        if (startsWithListMarker(nxt.text)) break;
        if (isCaptionLine(nxt.text) && countCodepoints(nxt.text) <= 45) break;

        bool needSpace = false;
        if (!blk.para.text.empty() && !nxt.text.empty()) {
          const unsigned char lastCh = static_cast<unsigned char>(blk.para.text.back());
          const unsigned char firstCh = static_cast<unsigned char>(nxt.text.front());
          if (lastCh < 0x80 && firstCh < 0x80 && lastCh != '-') needSpace = true;
        }
        if (needSpace) blk.para.text.push_back(' ');
        blk.para.text += nxt.text;
        if (!blk.para.runs.empty()) {
          if (!nxt.runs.empty()) {
            appendRunsCoalesced(blk.para.runs, nxt.runs, needSpace);
          } else {
            DocRun fallbackRun;
            fallbackRun.text = nxt.text;
            fallbackRun.fontSizePt = std::clamp(nxt.fontSize, 8.0, 26.0);
            fallbackRun.bold = nxt.bold;
            appendRunsCoalesced(blk.para.runs, {fallbackRun}, needSpace);
          }
        }
        paraBox = rectUnion(paraBox, nxt.box);
        curBottom = std::max(curBottom, nxt.box.y1);
        lastLineRight = nxt.box.x1;
        colLeft = std::min(colLeft, nxt.box.x0);
        colRight = std::max(colRight, nxt.box.x1);
        ++mergedLineCount;
        if (nxt.box.x1 >= bodyRight - std::max(lineUnit * 2.2, bodyWidth * 0.10)) {
          ++fullWidthLines;
        }
        if (nxtIndentPts < lineUnit * 1.1) allSubsequentIndented = false;
        used[j] = 1;
      }
    }

    // If every line of a multi-line indented paragraph shares the same left indent, it is a
    // block-indented paragraph rather than a first-line-indented paragraph.
    if (firstIndented && mergedLineCount >= 2 && allSubsequentIndented) {
      blk.para.leftIndentChars = blk.para.firstLineChars;
      blk.para.firstLineChars = 0.0;
    }

    // Enable clean Word justification for multi-line full-width body paragraphs.
    if (heading == 0 && !isCentered && !isRightAligned && mergedLineCount >= 2 &&
        fullWidthLines >= 1) {
      blk.para.justify = true;
    }

    outItems.push_back({paraBox.y0, paraBox.x0, paraBox, std::move(blk)});
  }
}
// ---------------------------------------------------------------------------
// Scanned PDF / Standalone Image Page Analyzer (Full DL + Dual-Stream Preprocess +
// OcrPipeline + Pixel Typography + Layout Fusion + Inline OMML + Raster Charts)
// ---------------------------------------------------------------------------

// Replaces narrow (< 3.5%) pitch-dark flatbed scanner-lid outer borders with paper color
// so deskew, margin estimation, and grid detection are not distracted by black scan edges.
void neutralizeDarkScanBorders(cv::Mat& bgr) {
  if (bgr.empty() || bgr.type() != CV_8UC3 || bgr.rows < 200 || bgr.cols < 200) return;
  const int H = bgr.rows;
  const int W = bgr.cols;
  cv::Mat gray;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);

  // Sample interior luminance to confirm this is a bright-paper document (not dark-mode).
  std::vector<uchar> samples;
  samples.reserve(4096);
  const int sy = std::max(1, H / 64);
  const int sx = std::max(1, W / 64);
  for (int y = H / 8; y < (H * 7) / 8; y += sy) {
    const uchar* p = gray.ptr<uchar>(y);
    for (int x = W / 8; x < (W * 7) / 8; x += sx) samples.push_back(p[x]);
  }
  if (samples.size() < 64) return;
  const size_t i85 = (samples.size() * 85) / 100;
  std::nth_element(samples.begin(), samples.begin() + static_cast<ptrdiff_t>(i85), samples.end());
  const uchar paperLum = samples[i85];
  if (paperLum < 175) return;  // dark-mode page: never touch borders
  const cv::Scalar fillCol(paperLum, paperLum, paperLum);

  const int maxStripY = std::max(4, static_cast<int>(H * 0.035));
  const int maxStripX = std::max(4, static_cast<int>(W * 0.035));
  auto rowDarkFrac = [&](int y) {
    const uchar* p = gray.ptr<uchar>(y);
    int dark = 0;
    for (int x = 0; x < W; x += 2) {
      if (p[x] < 55) ++dark;
    }
    return static_cast<double>(dark) / std::max(1.0, static_cast<double>((W + 1) / 2));
  };
  auto colDarkFrac = [&](int x) {
    int dark = 0;
    for (int y = 0; y < H; y += 2) {
      if (gray.at<uchar>(y, x) < 55) ++dark;
    }
    return static_cast<double>(dark) / std::max(1.0, static_cast<double>((H + 1) / 2));
  };

  int top = 0;
  while (top < maxStripY && rowDarkFrac(top) >= 0.68) ++top;
  if (top > 0) bgr(cv::Rect(0, 0, W, std::min(H, top + 2))).setTo(fillCol);

  int bot = 0;
  while (bot < maxStripY && rowDarkFrac(H - 1 - bot) >= 0.68) ++bot;
  if (bot > 0) {
    const int y0 = std::max(0, H - bot - 2);
    bgr(cv::Rect(0, y0, W, H - y0)).setTo(fillCol);
  }

  int lft = 0;
  while (lft < maxStripX && colDarkFrac(lft) >= 0.68) ++lft;
  if (lft > 0) bgr(cv::Rect(0, 0, std::min(W, lft + 2), H)).setTo(fillCol);

  int rgt = 0;
  while (rgt < maxStripX && colDarkFrac(W - 1 - rgt) >= 0.68) ++rgt;
  if (rgt > 0) {
    const int x0 = std::max(0, W - rgt - 2);
    bgr(cv::Rect(x0, 0, W - x0, H)).setTo(fillCol);
  }
}

// Inspects a raster table crop to classify border style (FullGrid vs ThreeLine booktabs vs
// Borderless) and extract optional pastel header shading hex color.
void detectRasterTableStyle(const cv::Mat& visualCrop, const std::string& tableCls,
                            const std::vector<double>& rowPx, TableBorderStyle* outStyle,
                            std::string* outHeaderFillHex) {
  if (outStyle) *outStyle = TableBorderStyle::FullGrid;
  if (outHeaderFillHex) outHeaderFillHex->clear();
  if (visualCrop.empty() || visualCrop.rows < 32 || visualCrop.cols < 64) return;

  const int h = visualCrop.rows;
  const int w = visualCrop.cols;
  cv::Mat gray;
  cv::cvtColor(visualCrop, gray, cv::COLOR_BGR2GRAY);
  cv::Mat dark, adp, rulesSrc;
  cv::threshold(gray, dark, 210, 255, cv::THRESH_BINARY_INV);
  cv::adaptiveThreshold(gray, adp, 255, cv::ADAPTIVE_THRESH_MEAN_C, cv::THRESH_BINARY_INV, 15, 7);
  cv::bitwise_or(dark, adp, rulesSrc);

  const int hk = std::max(36, w / 3);
  const int vk = std::max(28, h / 3);
  cv::Mat hMask, vMask;
  cv::morphologyEx(rulesSrc, hMask, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hk, 1)));
  cv::morphologyEx(rulesSrc, vMask, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, vk)));

  int hRuleBands = 0;
  bool inBand = false;
  for (int y = 0; y < h; ++y) {
    const int nz = cv::countNonZero(hMask.row(y));
    if (nz >= static_cast<int>(w * 0.50)) {
      if (!inBand) {
        ++hRuleBands;
        inBand = true;
      }
    } else {
      inBand = false;
    }
  }
  int vRuleBands = 0;
  inBand = false;
  for (int x = 0; x < w; ++x) {
    const int nz = cv::countNonZero(vMask.col(x));
    if (nz >= static_cast<int>(h * 0.42)) {
      if (!inBand) {
        ++vRuleBands;
        inBand = true;
      }
    } else {
      inBand = false;
    }
  }

  if (outStyle) {
    if (hRuleBands >= 2 && vRuleBands == 0) {
      *outStyle = TableBorderStyle::ThreeLine;
    } else if (hRuleBands == 0 && vRuleBands == 0 && tableCls == "wireless_table") {
      *outStyle = TableBorderStyle::Borderless;
    } else {
      *outStyle = TableBorderStyle::FullGrid;
    }
  }

  // Sample header row background fill color (light tint such as #E6F0FA or #F2F4F8).
  if (outHeaderFillHex) {
    int hdrH = std::clamp(h / 5, 16, 96);
    if (!rowPx.empty() && rowPx[0] >= 12.0 && rowPx[0] < h * 0.45) {
      hdrH = std::clamp(static_cast<int>(std::lround(rowPx[0])), 14, h / 2);
    }
    const int y0 = std::min(h - 1, std::max(2, hdrH / 6));
    const int y1 = std::min(h, std::max(y0 + 4, hdrH - hdrH / 6));
    const int x0 = std::min(w - 1, std::max(4, w / 25));
    const int x1 = std::min(w, std::max(x0 + 8, w - w / 25));
    std::vector<uchar> rs, gs, bs;
    int bgTotal = 0;
    int tinted = 0;
    for (int y = y0; y < y1; y += 2) {
      const uchar* p = visualCrop.ptr<uchar>(y);
      const uchar* gp = gray.ptr<uchar>(y);
      for (int x = x0; x < x1; x += 2) {
        if (gp[x] < 165) continue;  // skip text & border ink
        ++bgTotal;
        const int b = p[3 * x], g = p[3 * x + 1], r = p[3 * x + 2];
        const int mn = std::min({b, g, r});
        const int mx = std::max({b, g, r});
        if (mn < 245 && (mx - mn >= 8 || mx < 238)) {
          ++tinted;
          bs.push_back(static_cast<uchar>(b));
          gs.push_back(static_cast<uchar>(g));
          rs.push_back(static_cast<uchar>(r));
        }
      }
    }
    if (bgTotal >= 40 && tinted * 100 >= bgTotal * 45 && !rs.empty()) {
      std::nth_element(rs.begin(), rs.begin() + static_cast<ptrdiff_t>(rs.size() / 2), rs.end());
      std::nth_element(gs.begin(), gs.begin() + static_cast<ptrdiff_t>(gs.size() / 2), gs.end());
      std::nth_element(bs.begin(), bs.begin() + static_cast<ptrdiff_t>(bs.size() / 2), bs.end());
      *outHeaderFillHex = rgbToHex(rs[rs.size() / 2], gs[gs.size() / 2], bs[bs.size() / 2]);
    }
  }
}

// Detects standalone horizontal divider rules (e.g. crimson official header rule or blue
// section separator under a page title) outside tables/charts/images.
std::vector<PageDividerRule> detectPageHorizontalRules(const cv::Mat& visualBgr,
                                                       const std::vector<RectD>& blockedRects) {
  std::vector<PageDividerRule> rules;
  if (visualBgr.empty() || visualBgr.rows < 200 || visualBgr.cols < 200) return rules;
  const int H = visualBgr.rows;
  const int W = visualBgr.cols;
  cv::Mat gray;
  cv::cvtColor(visualBgr, gray, cv::COLOR_BGR2GRAY);

  // Estimate paper luminance (p90).
  std::vector<uchar> bgSamples;
  bgSamples.reserve(2048);
  const int sy = std::max(1, H / 48);
  const int sx = std::max(1, W / 48);
  for (int y = 0; y < H; y += sy) {
    const uchar* p = gray.ptr<uchar>(y);
    for (int x = 0; x < W; x += sx) bgSamples.push_back(p[x]);
  }
  if (bgSamples.empty()) return rules;
  const size_t i90 = (bgSamples.size() * 90) / 100;
  std::nth_element(bgSamples.begin(), bgSamples.begin() + static_cast<ptrdiff_t>(i90),
                   bgSamples.end());
  const int paperLum = static_cast<int>(bgSamples[i90]);
  if (paperLum < 185) return rules;

  const int minRuleW = std::max(120, static_cast<int>(W * 0.38));
  int y = 8;
  while (y < H - 8) {
    // Find longest contiguous non-paper run on row y.
    const uchar* gp = gray.ptr<uchar>(y);
    const uchar* bp = visualBgr.ptr<uchar>(y);
    int bestX0 = -1, bestX1 = -1;
    int curX0 = -1;
    int gapTol = 0;
    for (int x = 0; x < W; ++x) {
      const int b = bp[3 * x], g = bp[3 * x + 1], r = bp[3 * x + 2];
      const int chroma = std::max({b, g, r}) - std::min({b, g, r});
      const bool nonPaper = (paperLum - static_cast<int>(gp[x]) >= 36) || (chroma >= 45);
      if (nonPaper) {
        if (curX0 < 0) curX0 = x;
        gapTol = 0;
      } else if (curX0 >= 0) {
        if (++gapTol > 2) {
          const int xEnd = x - gapTol;
          if (xEnd - curX0 > bestX1 - bestX0) {
            bestX0 = curX0;
            bestX1 = xEnd;
          }
          curX0 = -1;
          gapTol = 0;
        }
      }
    }
    if (curX0 >= 0 && W - curX0 > bestX1 - bestX0) {
      bestX0 = curX0;
      bestX1 = W - 1;
    }
    if (bestX1 - bestX0 + 1 < minRuleW) {
      ++y;
      continue;
    }

    // Measure vertical thickness of this contiguous horizontal rule.
    int yEnd = y;
    const int spanW = bestX1 - bestX0 + 1;
    while (yEnd + 1 < H - 4 && (yEnd - y) < 16) {
      const uchar* ngp = gray.ptr<uchar>(yEnd + 1);
      const uchar* nbp = visualBgr.ptr<uchar>(yEnd + 1);
      int hits = 0;
      for (int x = bestX0; x <= bestX1; x += 2) {
        const int b = nbp[3 * x], g = nbp[3 * x + 1], r = nbp[3 * x + 2];
        const int chroma = std::max({b, g, r}) - std::min({b, g, r});
        if ((paperLum - static_cast<int>(ngp[x]) >= 32) || (chroma >= 40)) ++hits;
      }
      if (hits * 2 < static_cast<int>(spanW * 0.72)) break;
      ++yEnd;
    }
    const int thick = yEnd - y + 1;
    if (thick >= 1 && thick <= 14) {
      // Confirm clean whitespace immediately above and below the rule (reject banner edges).
      auto bandIsClean = [&](int ry0, int ry1) {
        int nonP = 0, tot = 0;
        for (int ry = std::max(0, ry0); ry < std::min(H, ry1); ++ry) {
          const uchar* rgp = gray.ptr<uchar>(ry);
          for (int x = bestX0; x <= bestX1; x += 4) {
            ++tot;
            if (paperLum - static_cast<int>(rgp[x]) >= 35) ++nonP;
          }
        }
        return tot > 0 && nonP * 100 <= tot * 8;
      };
      if (bandIsClean(y - 5, y - 1) && bandIsClean(yEnd + 2, yEnd + 6)) {
        const RectD rBox = {static_cast<double>(bestX0), static_cast<double>(y),
                            static_cast<double>(bestX1), static_cast<double>(yEnd + 1)};
        bool blocked = false;
        for (const auto& br : blockedRects) {
          if (rectsOverlap(rBox, br, 6.0)) {
            blocked = true;
            break;
          }
        }
        if (!blocked) {
          std::vector<uchar> rs, gs, bs;
          const int midY = (y + yEnd) / 2;
          const uchar* mbp = visualBgr.ptr<uchar>(midY);
          for (int x = bestX0; x <= bestX1; x += 3) {
            bs.push_back(mbp[3 * x]);
            gs.push_back(mbp[3 * x + 1]);
            rs.push_back(mbp[3 * x + 2]);
          }
          std::nth_element(rs.begin(), rs.begin() + static_cast<ptrdiff_t>(rs.size() / 2), rs.end());
          std::nth_element(gs.begin(), gs.begin() + static_cast<ptrdiff_t>(gs.size() / 2), gs.end());
          std::nth_element(bs.begin(), bs.begin() + static_cast<ptrdiff_t>(bs.size() / 2), bs.end());
          PageDividerRule rule;
          rule.y = 0.5 * (y + yEnd);
          rule.x0 = static_cast<double>(bestX0);
          rule.x1 = static_cast<double>(bestX1);
          rule.thicknessPx = static_cast<double>(thick);
          rule.hexColor = rgbToHex(rs[rs.size() / 2], gs[gs.size() / 2], bs[bs.size() / 2]);
          rules.push_back(std::move(rule));
        }
      }
    }
    y = yEnd + 4;
  }
  return rules;
}

// Rejects empty or hallucinated decoder loops from PP-FormulaNet_plus-M.
bool isSaneFormulaLatex(const std::string& latex) {
  const std::string s = trimUtf8(latex);
  if (s.empty() || s.size() > 1600) return false;
  // Detect pathological token repetition (e.g. same 3-12 char chunk repeated >= 10 times).
  if (s.size() >= 60) {
    for (size_t period = 2; period <= 16; ++period) {
      size_t run = 1;
      for (size_t i = period; i + period <= s.size(); i += period) {
        if (s.compare(i, period, s, i - period, period) == 0) {
          if (++run >= 10) return false;
        } else {
          run = 1;
        }
      }
    }
  }
  return true;
}

// Sanitizes FormulaNet LaTeX (unwrapping duplicate aligned/array rows & stray wrappers) and
// flags `*outSuspicious = true` when structural hallucinations warrant VLM cross-verification.
std::string sanitizeFormulaLatex(const std::string& raw, bool* outSuspicious) {
  if (outSuspicious) *outSuspicious = false;
  std::string s = trimUtf8(raw);
  if (!isSaneFormulaLatex(s)) {
    if (outSuspicious) *outSuspicious = true;
    return {};
  }
  auto stripOuter = [&](const std::string& l, const std::string& r) {
    if (s.size() >= l.size() + r.size() && s.compare(0, l.size(), l) == 0 &&
        s.compare(s.size() - r.size(), r.size(), r) == 0) {
      s = trimUtf8(s.substr(l.size(), s.size() - l.size() - r.size()));
      return true;
    }
    return false;
  };
  while (stripOuter("$$", "$$") || stripOuter("\\[", "\\]") || stripOuter("\\(", "\\)") ||
         stripOuter("$", "$")) {
  }
  if (s.find("\\frac{1}{\\int") != std::string::npos ||
      s.find("\\frac{1}{\\sum") != std::string::npos) {
    if (outSuspicious) *outSuspicious = true;
  }
  // Deduplicate identical rows inside \begin{aligned}...\end{aligned} or \begin{array}...\end{array}.
  for (const char* env : {"aligned", "array", "align", "align*"}) {
    const std::string beg = std::string("\\begin{") + env + "}";
    const std::string end = std::string("\\end{") + env + "}";
    const size_t bp = s.find(beg);
    const size_t ep = s.rfind(end);
    if (bp != std::string::npos && ep != std::string::npos && ep > bp + beg.size()) {
      size_t innerStart = bp + beg.size();
      // Skip optional {lcr} column spec on \begin{array}{...}
      if (std::strcmp(env, "array") == 0) {
        while (innerStart < ep && s[innerStart] == ' ') ++innerStart;
        if (innerStart < ep && s[innerStart] == '{') {
          const size_t cl = s.find('}', innerStart);
          if (cl != std::string::npos && cl < ep) innerStart = cl + 1;
        }
      }
      const std::string inner = s.substr(innerStart, ep - innerStart);
      std::vector<std::string> rows;
      size_t pos = 0;
      while (pos <= inner.size()) {
        const size_t sep = inner.find("\\\\", pos);
        std::string r = trimUtf8(sep == std::string::npos ? inner.substr(pos)
                                                          : inner.substr(pos, sep - pos));
        // Strip alignment '&' padding at front
        while (!r.empty() && (r.front() == '&' || r.front() == ' ')) r.erase(r.begin());
        if (!r.empty()) {
          bool dup = false;
          for (const auto& prev : rows) {
            if (prev == r) {
              dup = true;
              break;
            }
          }
          if (!dup) rows.push_back(std::move(r));
          else if (outSuspicious) *outSuspicious = true;
        }
        if (sep == std::string::npos) break;
        pos = sep + 2;
      }
      if (rows.size() == 1 && bp < 8 && ep + end.size() + 8 >= s.size()) {
        s = rows[0];
        break;
      }
    }
  }
  // Remove hallucinated trailing Chinese "其中" (or "\text{其中}") appended by FormulaNet on pure equations.
  const std::string kQizhong = "\xE5\x85\xB6\xE4\xB8\xAD";
  if (s.size() > kQizhong.size() + 4) {
    const size_t qpos = s.rfind(kQizhong);
    if (qpos != std::string::npos && qpos + kQizhong.size() + 12 >= s.size()) {
      size_t cut = qpos;
      // Also strip enclosing "\text{" / "\mathrm{" if immediately preceding "其中"
      for (const char* wrap : {"\\text{", "\\mathrm{", "\\textrm{"}) {
        const size_t wl = std::strlen(wrap);
        if (cut >= wl && s.compare(cut - wl, wl, wrap) == 0) {
          cut -= wl;
          break;
        }
      }
      while (cut > 0 && (s[cut - 1] == ' ' || s[cut - 1] == ',' || s[cut - 1] == ';' ||
                         s[cut - 1] == '\\')) {
        if (s[cut - 1] == '\\') {
          if (cut >= 2 && s[cut - 2] == '\\') { cut -= 2; continue; }
          break;
        }
        --cut;
      }
      if (cut >= 4) s = trimUtf8(s.substr(0, cut));
    }
  }
  return s;
}

// Suppresses duplex thin-paper back-side bleed-through on scanned pages when a distinct
// neutral faint-gray histogram lobe sits well separated between dark ink and bright paper.
cv::Mat maybeSuppressBleedThrough(const cv::Mat& bgr, const std::vector<RectD>& protectedRects) {
  if (bgr.empty() || bgr.type() != CV_8UC3 || bgr.rows < 200 || bgr.cols < 200) return bgr;
  const int H = bgr.rows, W = bgr.cols;
  cv::Mat gray;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);

  int hist[256] = {};
  int total = 0;
  // Sample interior 10%..90% width so left/right binding spine shadows don't pollute midValley.
  const int sx0 = W / 10;
  const int sx1 = W - W / 10;
  for (int y = 0; y < H; y += 2) {
    const uchar* gp = gray.ptr<uchar>(y);
    for (int x = sx0; x < sx1; x += 2) {
      ++hist[gp[x]];
      ++total;
    }
  }
  if (total < 1000) return bgr;
  int acc = 0, p90 = 255;
  for (int v = 0; v < 256; ++v) {
    acc += hist[v];
    if (acc * 10 >= total * 9) {
      p90 = v;
      break;
    }
  }
  if (p90 < 232) return bgr;

  int darkCnt = 0, midValley = 0, bleedBand = 0;
  for (int v = 0; v <= 128; ++v) darkCnt += hist[v];
  for (int v = 132; v <= 164; ++v) midValley += hist[v];
  for (int v = 172; v <= 230; ++v) bleedBand += hist[v];

  const double bleedFrac = static_cast<double>(bleedBand) / static_cast<double>(total);
  const double darkFrac = static_cast<double>(darkCnt) / static_cast<double>(total);
  // Require substantive dark ink, a real faint-gray bleed lobe (0.6%..25%), and a clear valley
  // between dark ink and bleed-through so genuine anti-aliased scans are left untouched.
  if (darkFrac < 0.004 || bleedFrac < 0.006 || bleedFrac > 0.25 ||
      bleedBand < 400 || bleedBand * 2 < midValley * 5) {
    return bgr;
  }

  // Build 2px dilation guard around dark ink so anti-aliased edges of real strokes are preserved.
  cv::Mat darkMask = (gray < 148);
  cv::Mat darkGuard;
  cv::dilate(darkMask, darkGuard, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 5)));

  cv::Mat protectMask = cv::Mat::zeros(H, W, CV_8UC1);
  for (const auto& pr : protectedRects) {
    const int x0 = std::clamp(static_cast<int>(std::floor(pr.x0)), 0, W);
    const int y0 = std::clamp(static_cast<int>(std::floor(pr.y0)), 0, H);
    const int x1 = std::clamp(static_cast<int>(std::ceil(pr.x1)), x0, W);
    const int y1 = std::clamp(static_cast<int>(std::ceil(pr.y1)), y0, H);
    if (x1 > x0 && y1 > y0) protectMask(cv::Rect(x0, y0, x1 - x0, y1 - y0)).setTo(255);
  }

  cv::Mat out = bgr.clone();
  int lifted = 0;
  for (int y = 0; y < H; ++y) {
    const uchar* gp = gray.ptr<uchar>(y);
    const uchar* dg = darkGuard.ptr<uchar>(y);
    const uchar* pm = protectMask.ptr<uchar>(y);
    uchar* op = out.ptr<uchar>(y);
    for (int x = 0; x < W; ++x) {
      if (dg[x] || pm[x]) continue;
      if (gp[x] >= 168 && gp[x] <= 242) {
        const int b = op[3 * x], g = op[3 * x + 1], r = op[3 * x + 2];
        if (std::max({b, g, r}) - std::min({b, g, r}) <= 22) {
          op[3 * x] = 255;
          op[3 * x + 1] = 255;
          op[3 * x + 2] = 255;
          ++lifted;
        }
      }
    }
  }
  return lifted >= 400 ? out : bgr;
}

// Detects and splits scanned landscape two-page book spreads along a clean center gutter or
// dark binding spine valley (rejecting wide single-page landscape tables/slides whose rules
// or text lines cross the page center).
std::vector<cv::Mat> detectAndSplitBookSpread(const cv::Mat& pageBgrIn, DocSpreadSplitMode mode) {
  if (pageBgrIn.empty() || mode == DocSpreadSplitMode::Off) return {pageBgrIn};
  const int H0 = pageBgrIn.rows;
  const int W0 = pageBgrIn.cols;
  if (W0 < static_cast<int>(H0 * 1.24) || W0 < 1200 || H0 < 800) return {pageBgrIn};

  // Pre-deskew landscape spreads before projecting the vertical center gutter / dark spine
  // valley so mild 1-4 deg scan tilt does not smear or occlude the binding crease.
  cv::Mat pageBgr = preprocess_detail::maybeDeskew(pageBgrIn, nullptr);
  const int H = pageBgr.rows;
  const int W = pageBgr.cols;

  if (mode == DocSpreadSplitMode::Always) {
    const int mid = W / 2;
    return {pageBgr(cv::Rect(0, 0, mid, H)).clone(),
            pageBgr(cv::Rect(mid, 0, W - mid, H)).clone()};
  }

  cv::Mat gray;
  cv::cvtColor(pageBgr, gray, cv::COLOR_BGR2GRAY);
  cv::Mat bin;
  cv::adaptiveThreshold(gray, bin, 255, cv::ADAPTIVE_THRESH_MEAN_C, cv::THRESH_BINARY_INV, 21, 10);

  // Reject single wide landscape tables or presentation slides with horizontal rules/text
  // continuously crossing the center 10% band.
  const int midL = static_cast<int>(W * 0.44);
  const int midR = static_cast<int>(W * 0.56);
  const int hKernLen = std::max(80, static_cast<int>(W * 0.14));
  cv::Mat hRules;
  cv::morphologyEx(bin, hRules, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hKernLen, 1)));
  int centerCrossingRules = 0;
  for (int y = H / 12; y < (H * 11) / 12; ++y) {
    const uchar* hp = hRules.ptr<uchar>(y);
    int hits = 0;
    for (int x = midL; x < midR; ++x) {
      if (hp[x]) ++hits;
    }
    if (hits >= (midR - midL) * 7 / 10) ++centerCrossingRules;
  }
  if (centerCrossingRules >= 2) return {pageBgr};

  // Compute column ink density & column mean luminance across interior vertical span.
  const int y0 = H / 14;
  const int y1 = H - H / 14;
  const int spanY = std::max(1, y1 - y0);
  std::vector<double> colInkFrac(static_cast<size_t>(W), 0.0);
  std::vector<double> colMeanLum(static_cast<size_t>(W), 255.0);
  for (int x = 0; x < W; ++x) {
    int ink = 0;
    long long lumSum = 0;
    for (int y = y0; y < y1; y += 2) {
      if (bin.at<uchar>(y, x)) ++ink;
      lumSum += gray.at<uchar>(y, x);
    }
    const double n = static_cast<double>((spanY + 1) / 2);
    colInkFrac[static_cast<size_t>(x)] = static_cast<double>(ink) / n;
    colMeanLum[static_cast<size_t>(x)] = static_cast<double>(lumSum) / n;
  }

  // Confirm substantive content on BOTH left half and right half.
  int leftActiveCols = 0, rightActiveCols = 0;
  for (int x = W / 20; x < static_cast<int>(W * 0.42); ++x) {
    if (colInkFrac[static_cast<size_t>(x)] >= 0.012) ++leftActiveCols;
  }
  for (int x = static_cast<int>(W * 0.58); x < W - W / 20; ++x) {
    if (colInkFrac[static_cast<size_t>(x)] >= 0.012) ++rightActiveCols;
  }
  if (leftActiveCols < W * 0.08 || rightActiveCols < W * 0.08) return {pageBgr};

  // Case 1: Clean blank white center gutter >= 4.2% of page width inside [0.43*W .. 0.57*W].
  int bestBlankX0 = -1, bestBlankX1 = -1;
  int curX0 = -1;
  for (int x = static_cast<int>(W * 0.41); x <= static_cast<int>(W * 0.59); ++x) {
    if (colInkFrac[static_cast<size_t>(x)] <= 0.008) {
      if (curX0 < 0) curX0 = x;
    } else if (curX0 >= 0) {
      if (x - curX0 > bestBlankX1 - bestBlankX0) {
        bestBlankX0 = curX0;
        bestBlankX1 = x;
      }
      curX0 = -1;
    }
  }
  if (curX0 >= 0 && static_cast<int>(W * 0.59) - curX0 > bestBlankX1 - bestBlankX0) {
    bestBlankX0 = curX0;
    bestBlankX1 = static_cast<int>(W * 0.59);
  }
  const int blankW = bestBlankX1 - bestBlankX0;
  if (blankW >= static_cast<int>(W * 0.042)) {
    const int splitX = (bestBlankX0 + bestBlankX1) / 2;
    return {pageBgr(cv::Rect(0, 0, splitX, H)).clone(),
            pageBgr(cv::Rect(splitX, 0, W - splitX, H)).clone()};
  }

  // Case 2: Dark book-spine binding shadow valley near center (mean luminance dips >= 35 below
  // adjacent paper on both sides with minimal text strokes across the spine).
  double sideLumSum = 0.0;
  int sideLumCnt = 0;
  for (int x = static_cast<int>(W * 0.34); x < static_cast<int>(W * 0.40); ++x) {
    sideLumSum += colMeanLum[static_cast<size_t>(x)];
    ++sideLumCnt;
  }
  for (int x = static_cast<int>(W * 0.60); x < static_cast<int>(W * 0.66); ++x) {
    sideLumSum += colMeanLum[static_cast<size_t>(x)];
    ++sideLumCnt;
  }
  const double refLum = sideLumCnt > 0 ? (sideLumSum / sideLumCnt) : 235.0;
  int minLumX = W / 2;
  double minLum = 255.0;
  for (int x = static_cast<int>(W * 0.45); x <= static_cast<int>(W * 0.55); ++x) {
    if (colMeanLum[static_cast<size_t>(x)] < minLum) {
      minLum = colMeanLum[static_cast<size_t>(x)];
      minLumX = x;
    }
  }
  if (refLum - minLum >= 36.0 && minLum < 195.0) {
    // Trim narrow spine shadow strip (up to 1.5% on each side) cleanly.
    const int trim = std::max(4, static_cast<int>(W * 0.012));
    const int leftW = std::max(200, minLumX - trim);
    const int rightX = std::min(W - 200, minLumX + trim);
    return {pageBgr(cv::Rect(0, 0, leftW, H)).clone(),
            pageBgr(cv::Rect(rightX, 0, W - rightX, H)).clone()};
  }

  return {pageBgr};
}

// Measures true glyph-ink height, relative stroke width (for bold detection), serif stroke
// asymmetry (SimSun/Times vs YaHei/Calibri), and foreground ink RGB color directly from pixels.
void analyzeTextLineVisuals(const cv::Mat& ocrBgr, const cv::Mat& visualBgr,
                            double effDpi, TextLine& tl) {
  if (ocrBgr.empty() || visualBgr.empty() || effDpi <= 1.0) return;
  const int W = ocrBgr.cols;
  const int H = ocrBgr.rows;
  const int x0 = std::clamp(static_cast<int>(std::floor(tl.box.x0)), 0, W - 1);
  const int y0 = std::clamp(static_cast<int>(std::floor(tl.box.y0)), 0, H - 1);
  const int x1 = std::clamp(static_cast<int>(std::ceil(tl.box.x1)), x0 + 1, W);
  const int y1 = std::clamp(static_cast<int>(std::ceil(tl.box.y1)), y0 + 1, H);
  const int cw = x1 - x0;
  const int ch = y1 - y0;
  if (cw < 4 || ch < 6) return;

  cv::Mat cropGray;
  cv::cvtColor(ocrBgr(cv::Rect(x0, y0, cw, ch)), cropGray, cv::COLOR_BGR2GRAY);

  std::vector<uchar> vals;
  vals.reserve(static_cast<size_t>(cw * ch));
  for (int y = 0; y < ch; ++y) {
    const uchar* p = cropGray.ptr<uchar>(y);
    vals.insert(vals.end(), p, p + cw);
  }
  if (vals.size() < 16) return;
  const size_t i90 = (vals.size() * 90) / 100;
  const size_t i05 = (vals.size() * 5) / 100;
  std::nth_element(vals.begin(), vals.begin() + static_cast<ptrdiff_t>(i90), vals.end());
  const int p90 = static_cast<int>(vals[i90]);
  std::nth_element(vals.begin(), vals.begin() + static_cast<ptrdiff_t>(i05),
                   vals.begin() + static_cast<ptrdiff_t>(i90));
  const int p05 = static_cast<int>(vals[i05]);
  const int contrast = p90 - p05;
  if (contrast < 22) return;

  // Determine background polarity from the 2px perimeter rim around the text box so dense
  // bold black headings on white/cream paper are NEVER mistaken for light-on-dark banner text!
  int bgRimLum = p90;
  {
    const int rx0 = std::max(0, x0 - 2);
    const int ry0 = std::max(0, y0 - 2);
    const int rx1 = std::min(W - 1, x1 + 1);
    const int ry1 = std::min(H - 1, y1 + 1);
    std::vector<uchar> rim;
    rim.reserve(static_cast<size_t>(2 * (rx1 - rx0 + ry1 - ry0 + 2)));
    auto pushLum = [&](int px, int py) {
      const cv::Vec3b c = visualBgr.at<cv::Vec3b>(py, px);
      rim.push_back(static_cast<uchar>((static_cast<int>(c[2]) + 2 * c[1] + c[0]) >> 2));
    };
    for (int x = rx0; x <= rx1; x += 2) { pushLum(x, ry0); pushLum(x, ry1); }
    for (int y = ry0; y <= ry1; y += 2) { pushLum(rx0, y); pushLum(rx1, y); }
    if (!rim.empty()) {
      std::nth_element(rim.begin(), rim.begin() + static_cast<ptrdiff_t>(rim.size() / 2), rim.end());
      bgRimLum = static_cast<int>(rim[rim.size() / 2]);
    }
  }
  const bool darkInk = (bgRimLum >= 145) || ((p90 - bgRimLum) <= (bgRimLum - p05));
  tl.lightOnDark = (!darkInk && bgRimLum < 135);
  const int inkDelta = std::max(22, static_cast<int>(std::lround(contrast * 0.36)));

  cv::Mat inkMask = cv::Mat::zeros(ch, cw, CV_8UC1);
  std::vector<int> rowInk(static_cast<size_t>(ch), 0);
  int maxRowInk = 0;
  int totalInk = 0;
  int inkMinX = cw, inkMaxX = -1;
  for (int y = 0; y < ch; ++y) {
    const uchar* gp = cropGray.ptr<uchar>(y);
    uchar* mp = inkMask.ptr<uchar>(y);
    int rCnt = 0;
    for (int x = 0; x < cw; ++x) {
      const bool isInk = darkInk ? (p90 - static_cast<int>(gp[x]) >= inkDelta)
                                 : (static_cast<int>(gp[x]) - p05 >= inkDelta);
      if (isInk) {
        mp[x] = 255;
        ++rCnt;
        if (x < inkMinX) inkMinX = x;
        if (x > inkMaxX) inkMaxX = x;
      }
    }
    rowInk[static_cast<size_t>(y)] = rCnt;
    maxRowInk = std::max(maxRowInk, rCnt);
    totalInk += rCnt;
  }
  if (totalInk < 10 || maxRowInk < 2 || inkMaxX < inkMinX) return;

  // Trim vertical empty / DBNet-unclip padding rows to measure true glyph ink height.
  const int rowFloor = std::max(2, static_cast<int>(std::lround(maxRowInk * 0.05)));
  int inkY0 = 0;
  while (inkY0 < ch - 1 && rowInk[static_cast<size_t>(inkY0)] < rowFloor) ++inkY0;
  int inkY1 = ch - 1;
  while (inkY1 > inkY0 && rowInk[static_cast<size_t>(inkY1)] < rowFloor) --inkY1;
  const int inkH = std::max(6, inkY1 - inkY0 + 1);
  const int inkW = std::max(4, inkMaxX - inkMinX + 1);

  // Estimate CJK vs Latin fraction to map ink height -> true typographic point size.
  int cjkCnt = 0, asciiCnt = 0;
  for (size_t i = 0; i < tl.text.size();) {
    const unsigned char b = static_cast<unsigned char>(tl.text[i]);
    if (b >= 0xE0 && i + 2 < tl.text.size()) {
      ++cjkCnt;
      i += 3;
    } else if (b >= 0xC0 && i + 1 < tl.text.size()) {
      ++asciiCnt;
      i += 2;
    } else {
      if (b > ' ') ++asciiCnt;
      ++i;
    }
  }
  const int totGlyph = std::max(1, cjkCnt + asciiCnt);
  const double cjkFrac = static_cast<double>(cjkCnt) / static_cast<double>(totGlyph);
  const double emFactor = 0.87 * cjkFrac + 0.74 * (1.0 - cjkFrac);
  const double estPt = (static_cast<double>(inkH) * 72.0 / effDpi) / emFactor;
  tl.fontSize = std::clamp(estPt, 7.5, 30.0);

  // Tighten box vertically toward actual ink with small 2px breathing room so inter-line
  // gap measurements reflect real leading instead of inflated DBNet unclip polygons.
  const double tightY0 = static_cast<double>(std::max(y0, y0 + inkY0 - 2));
  const double tightY1 = static_cast<double>(std::min(y1, y0 + inkY1 + 3));
  if (tightY1 > tightY0 + 4.0) {
    tl.box.y0 = tightY0;
    tl.box.y1 = tightY1;
  }

  // Relative stroke thickness via Euclidean distance transform (bold vs regular calibration)
  // AND stroke-width contrast (Songti/Times serif shows high vertical-vs-horizontal stroke
  // modulation whereas Heiti/YaHei/Arial sans-serif has uniform stroke thickness).
  cv::Mat dist;
  cv::distanceTransform(inkMask, dist, cv::DIST_L2, 3);
  std::vector<float> strokeVals;
  strokeVals.reserve(static_cast<size_t>(totalInk));
  double strokeSum = 0.0, strokeSqSum = 0.0;
  for (int y = inkY0; y <= inkY1; ++y) {
    const float* dp = dist.ptr<float>(y);
    const uchar* mp = inkMask.ptr<uchar>(y);
    for (int x = inkMinX; x <= inkMaxX; ++x) {
      if (mp[x] && dp[x] > 0.0f) {
        const float sw = dp[x] * 2.0f;
        strokeVals.push_back(sw);
        strokeSum += sw;
        strokeSqSum += static_cast<double>(sw) * static_cast<double>(sw);
      }
    }
  }
  if (!strokeVals.empty()) {
    const size_t i75 = (strokeVals.size() * 75) / 100;
    std::nth_element(strokeVals.begin(), strokeVals.begin() + static_cast<ptrdiff_t>(i75),
                     strokeVals.end());
    tl.relStroke = static_cast<double>(strokeVals[i75]) / static_cast<double>(inkH);

    // Measure serif asymmetry on crisp lines (>= 18px tall, >= 4 chars): horizontal run-lengths
    // of thin bars vs vertical stems. Songti/Times have much thinner horizontal strokes than
    // vertical stems (`vertStrokeMean / horizStrokeMean >= 1.38`).
    if (inkH >= 18 && totGlyph >= 4 && strokeVals.size() >= 120) {
      int hRunSum = 0, hRunCnt = 0;
      int vRunSum = 0, vRunCnt = 0;
      const int maxStrokeRun = std::max(4, inkH / 4);
      for (int y = inkY0; y <= inkY1; y += 2) {
        const uchar* mp = inkMask.ptr<uchar>(y);
        int run = 0;
        for (int x = inkMinX; x <= inkMaxX; ++x) {
          if (mp[x]) ++run;
          else if (run > 0) {
            if (run <= maxStrokeRun) { vRunSum += run; ++vRunCnt; }
            run = 0;
          }
        }
        if (run > 0 && run <= maxStrokeRun) { vRunSum += run; ++vRunCnt; }
      }
      for (int x = inkMinX; x <= inkMaxX; x += 2) {
        int run = 0;
        for (int y = inkY0; y <= inkY1; ++y) {
          if (inkMask.at<uchar>(y, x)) ++run;
          else if (run > 0) {
            if (run <= maxStrokeRun) { hRunSum += run; ++hRunCnt; }
            run = 0;
          }
        }
        if (run > 0 && run <= maxStrokeRun) { hRunSum += run; ++hRunCnt; }
      }
      if (vRunCnt >= 20 && hRunCnt >= 20) {
        const double meanVStem = static_cast<double>(vRunSum) / static_cast<double>(vRunCnt);
        const double meanHBar = static_cast<double>(hRunSum) / static_cast<double>(hRunCnt);
        const double meanS = strokeSum / static_cast<double>(strokeVals.size());
        const double varS = std::max(0.0, strokeSqSum / static_cast<double>(strokeVals.size()) - meanS * meanS);
        const double cvS = (meanS > 0.1) ? (std::sqrt(varS) / meanS) : 0.0;
        if (meanHBar > 0.5 && (meanVStem / meanHBar) >= 1.24 && cvS >= 0.28) {
          tl.serifStyle = true;
        }
      }
    }
  }
  tl.inkFill = static_cast<double>(totalInk) /
               std::max(1.0, static_cast<double>(inkW) * static_cast<double>(inkH));

  // Sample foreground color on visualBgr (original color stream) over the deepest ink core.
  if (x1 <= visualBgr.cols && y1 <= visualBgr.rows) {
    const int deepDelta = std::max(inkDelta, static_cast<int>(std::lround(contrast * 0.58)));
    cv::Mat visCrop = visualBgr(cv::Rect(x0, y0, cw, ch));
    cv::Mat visGray;
    cv::cvtColor(visCrop, visGray, cv::COLOR_BGR2GRAY);
    std::vector<uchar> rs, gs, bs;
    rs.reserve(static_cast<size_t>(totalInk / 2 + 8));
    gs.reserve(static_cast<size_t>(totalInk / 2 + 8));
    bs.reserve(static_cast<size_t>(totalInk / 2 + 8));
    for (int y = inkY0; y <= inkY1; ++y) {
      const uchar* mp = inkMask.ptr<uchar>(y);
      const uchar* vp = visCrop.ptr<uchar>(y);
      const uchar* vgp = visGray.ptr<uchar>(y);
      for (int x = inkMinX; x <= inkMaxX; ++x) {
        if (!mp[x]) continue;
        const bool deep = darkInk ? (p90 - static_cast<int>(vgp[x]) >= deepDelta)
                                  : (static_cast<int>(vgp[x]) - p05 >= deepDelta);
        if (!deep) continue;
        bs.push_back(vp[3 * x]);
        gs.push_back(vp[3 * x + 1]);
        rs.push_back(vp[3 * x + 2]);
      }
    }
    if (rs.size() >= 12) {
      const size_t mid = rs.size() / 2;
      std::nth_element(rs.begin(), rs.begin() + static_cast<ptrdiff_t>(mid), rs.end());
      std::nth_element(gs.begin(), gs.begin() + static_cast<ptrdiff_t>(mid), gs.end());
      std::nth_element(bs.begin(), bs.begin() + static_cast<ptrdiff_t>(mid), bs.end());
      const unsigned int r = rs[mid], g = gs[mid], b = bs[mid];
      const unsigned int maxC = std::max({r, g, b});
      const unsigned int minC = std::min({r, g, b});
      const unsigned int chroma = maxC - minC;
      if (tl.lightOnDark) {
        // Light-on-dark hero banner text (e.g. white or ice-blue text on navy card)
        tl.hexColor = rgbToHex(r, g, b);
      } else if (darkInk && ((chroma >= 30 && maxC >= 52 && minC <= 195) ||
                             (chroma < 30 && minC >= 82 && maxC <= 172))) {
        // Distinctly colored headings/accents or intentional muted gray subtitles/metadata
        tl.hexColor = rgbToHex(r, g, b);
      }
    }
  }
}

// Splits a single OCR line into fine-grained inline styled DocRuns when localized color accents
// (e.g. red numbers inside black prose), standard bold lead-ins ("备注：", "说明："), or
// inline superscript/subscript citations & chemical/unit markers ([1], ², ³, H2O, CO2) occur.
void splitInlineStyleRuns(const cv::Mat& visualBgr, const TextLine& tl, double paraFs,
                          bool paraBold, bool isHeading, std::vector<DocRun>& runs) {
  if (runs.empty() || isHeading) return;
  // Never disturb runs that already contain inline OMML formulas.
  for (const auto& r : runs) {
    if (r.isFormula) return;
  }

  // 1) Localized inline chromatic accent detection on a single neutral-black line (e.g. a red
  //    percentage "-12.5%" or blue highlight embedded inside a black sentence). Run BEFORE bold
  //    lead-in splitting so "备注：... -18.6% ..." gets BOTH bold lead-in AND red number!
  if (runs.size() == 1 && runs[0].hexColor.empty() && !tl.lightOnDark &&
      !visualBgr.empty() && tl.box.w() >= 80.0 && tl.box.h() >= 14.0 &&
      runs[0].text.size() >= 6) {
    const int x0 = std::clamp(static_cast<int>(std::floor(tl.box.x0)), 0, visualBgr.cols - 1);
    const int y0 = std::clamp(static_cast<int>(std::floor(tl.box.y0)), 0, visualBgr.rows - 1);
    const int x1 = std::clamp(static_cast<int>(std::ceil(tl.box.x1)), x0 + 1, visualBgr.cols);
    const int y1 = std::clamp(static_cast<int>(std::ceil(tl.box.y1)), y0 + 1, visualBgr.rows);
    const int cw = x1 - x0;
    const int ch = y1 - y0;
    if (cw >= 60 && ch >= 12) {
      const int nBins = std::clamp(cw / std::max(8, ch / 2), 6, 48);
      std::vector<int> binChromaCnt(static_cast<size_t>(nBins), 0);
      std::vector<int> binDarkCnt(static_cast<size_t>(nBins), 0);
      std::vector<long long> binR(static_cast<size_t>(nBins), 0);
      std::vector<long long> binG(static_cast<size_t>(nBins), 0);
      std::vector<long long> binB(static_cast<size_t>(nBins), 0);
      for (int y = y0; y < y1; ++y) {
        const uchar* p = visualBgr.ptr<uchar>(y);
        for (int x = x0; x < x1; ++x) {
          const int b = p[3 * x], g = p[3 * x + 1], r = p[3 * x + 2];
          const int mx = std::max({r, g, b});
          const int mn = std::min({r, g, b});
          const int lum = (r + 2 * g + b) >> 2;
          if (lum > 205) continue;
          const size_t bi = std::min(static_cast<size_t>(nBins - 1),
                                     static_cast<size_t>(((x - x0) * nBins) / cw));
          if (mx - mn >= 55 && mx >= 75 && mn <= 170) {
            ++binChromaCnt[bi];
            binR[bi] += r;
            binG[bi] += g;
            binB[bi] += b;
          } else if (lum < 120 && mx - mn < 28) {
            ++binDarkCnt[bi];
          }
        }
      }
      int coloredBins = 0, darkBins = 0;
      int cStart = -1, cEnd = -1;
      for (int bi = 0; bi < nBins; ++bi) {
        const bool isCol = (binChromaCnt[static_cast<size_t>(bi)] >= 10 &&
                            binChromaCnt[static_cast<size_t>(bi)] > binDarkCnt[static_cast<size_t>(bi)] * 2);
        if (isCol) {
          ++coloredBins;
          if (cStart < 0) cStart = bi;
          cEnd = bi;
        } else if (binDarkCnt[static_cast<size_t>(bi)] >= 8) {
          ++darkBins;
        }
      }
      // Require one compact colored span flanked by neutral black prose bins.
      if (coloredBins >= 1 && coloredBins * 2 <= nBins && darkBins >= 3 &&
          cStart >= 0 && (cEnd - cStart + 1) <= coloredBins + 1) {
        long long sr = 0, sg = 0, sb = 0, sc = 0;
        for (int bi = cStart; bi <= cEnd; ++bi) {
          sr += binR[static_cast<size_t>(bi)];
          sg += binG[static_cast<size_t>(bi)];
          sb += binB[static_cast<size_t>(bi)];
          sc += binChromaCnt[static_cast<size_t>(bi)];
        }
        if (sc >= 16) {
          const std::string accentHex = rgbToHex(
              static_cast<unsigned int>(sr / sc), static_cast<unsigned int>(sg / sc),
              static_cast<unsigned int>(sb / sc));
          // Map fractional X interval to UTF-8 codepoint boundaries (weighted: CJK=2, ASCII=1).
          const std::string& txt = runs[0].text;
          std::vector<size_t> bytePos;
          std::vector<double> cumW;
          double totW = 0.0;
          for (size_t i = 0; i < txt.size();) {
            bytePos.push_back(i);
            cumW.push_back(totW);
            const unsigned char c = static_cast<unsigned char>(txt[i]);
            if (c >= 0xF0) { i += 4; totW += 2.0; }
            else if (c >= 0xE0) { i += 3; totW += 2.0; }
            else if (c >= 0xC0) { i += 2; totW += 1.2; }
            else { i += 1; totW += (c == ' ' ? 0.6 : 1.0); }
          }
          bytePos.push_back(txt.size());
          cumW.push_back(totW);
          if (totW > 2.0) {
            const double f0 = static_cast<double>(cStart) / static_cast<double>(nBins);
            const double f1 = static_cast<double>(cEnd + 1) / static_cast<double>(nBins);
            size_t b0 = 0, b1 = txt.size();
            for (size_t k = 0; k < cumW.size(); ++k) {
              if (cumW[k] / totW <= f0 + 0.02) b0 = bytePos[k];
              if (cumW[k] / totW <= f1 + 0.02) b1 = bytePos[k];
            }
            if (b1 > b0 && (b0 > 0 || b1 < txt.size())) {
              std::vector<DocRun> splitRuns;
              if (b0 > 0) {
                DocRun r0 = runs[0];
                r0.text = txt.substr(0, b0);
                splitRuns.push_back(std::move(r0));
              }
              {
                DocRun rm = runs[0];
                rm.text = txt.substr(b0, b1 - b0);
                rm.hexColor = accentHex;
                splitRuns.push_back(std::move(rm));
              }
              if (b1 < txt.size()) {
                DocRun r2 = runs[0];
                r2.text = txt.substr(b1);
                splitRuns.push_back(std::move(r2));
              }
              runs = std::move(splitRuns);
            }
          }
        }
      }
    }
  }

  // 2) Bold lead-in label splitting on standard CJK/English labels ("摘要：", "说明：", "备注：", etc.)
  if (!runs.empty() && !runs[0].bold && runs[0].text.size() > 6) {
    static const char* kLeadLabels[] = {
        "\xE6\x91\x98\xE8\xA6\x81\xEF\xBC\x9A",              // 摘要：
        "\xE5\x85\xB3\xE9\x94\xAE\xE8\xAF\x8D\xEF\xBC\x9A",  // 关键词：
        "\xE5\xA4\x87\xE6\xB3\xA8\xEF\xBC\x9A",              // 备注：
        "\xE8\xAF\xB4\xE6\x98\x8E\xEF\xBC\x9A",              // 说明：
        "\xE9\x87\x8D\xE8\xA6\x81\xE6\x8F\x90\xE7\xA4\xBA\xEF\xBC\x9A",  // 重要提示：
        "\xE6\xB3\xA8\xE6\x84\x8F\xE4\xBA\x8B\xE9\xA1\xB9\xEF\xBC\x9A",  // 注意事项：
        "\xE6\xB3\xA8\xE6\x84\x8F\xEF\xBC\x9A",              // 注意：
        "\xE7\xBB\x93\xE8\xAE\xBA\xEF\xBC\x9A",              // 结论：
        "\xE5\xAE\x9E\xE6\xB5\x8B\xE6\x8F\x90\xE7\xA4\xBA\xEF\xBC\x9A",  // 实测提示：
        "\xE6\x96\x87\xE5\xAD\x97\xE8\xAF\xB4\xE6\x98\x8E\xEF\xBC\x9A",  // 文字说明：
        "\xE7\x9B\x98\xE7\x82\xB9\xE7\xBB\x93\xE8\xAE\xBA\xEF\xBC\x9A",  // 盘点结论：
        "Abstract:", "Keywords:", "Note:", "Summary:",
    };
    for (const char* lbl : kLeadLabels) {
      const size_t n = std::strlen(lbl);
      if (runs[0].text.size() > n && runs[0].text.compare(0, n, lbl) == 0) {
        DocRun head = runs[0];
        DocRun tail = runs[0];
        head.text = runs[0].text.substr(0, n);
        head.bold = true;
        tail.text = runs[0].text.substr(n);
        tail.bold = false;
        runs[0] = std::move(tail);
        runs.insert(runs.begin(), std::move(head));
        break;
      }
    }
  }

  // 3) Inline superscript/subscript splitting for mid-sentence citations ("[1]", "[1,2]")
  //    and common Unicode/scientific exponents ("²", "³", "CO2", "H2O").
  std::vector<DocRun> refined;
  refined.reserve(runs.size() + 4);
  for (size_t ri = 0; ri < runs.size(); ++ri) {
    const DocRun& r = runs[ri];
    if (r.isFormula || r.superscript || r.subscript || r.text.size() < 2) {
      refined.push_back(r);
      continue;
    }
    const std::string& s = r.text;
    size_t pos = 0;
    size_t segStart = 0;
    auto flushSeg = [&](size_t endPos) {
      if (endPos > segStart) {
        DocRun nr = r;
        nr.text = s.substr(segStart, endPos - segStart);
        refined.push_back(std::move(nr));
      }
    };
    while (pos < s.size()) {
      // Mid-sentence academic citation "[1]" / "[1,2]" / "[1-3]" (never at line start!)
      if (s[pos] == '[' && (ri > 0 || pos > 0)) {
        size_t q = pos + 1;
        int dCnt = 0;
        while (q < s.size() && ((s[q] >= '0' && s[q] <= '9') || s[q] == ',' || s[q] == '-')) {
          if (s[q] >= '0' && s[q] <= '9') ++dCnt;
          ++q;
        }
        if (dCnt >= 1 && dCnt <= 4 && q < s.size() && s[q] == ']' && (q - pos) <= 7) {
          flushSeg(pos);
          DocRun sup = r;
          sup.text = s.substr(pos, q - pos + 1);
          sup.superscript = true;
          sup.fontSizePt = std::max(7.5, (r.fontSizePt > 0.0 ? r.fontSizePt : paraFs) * 0.85);
          sup.bold = paraBold && r.bold;
          refined.push_back(std::move(sup));
          pos = q + 1;
          segStart = pos;
          continue;
        }
      }
      // Unicode superscript ² (0xC2 0xB2) / ³ (0xC2 0xB3)
      if (pos + 1 < s.size() && static_cast<unsigned char>(s[pos]) == 0xC2 &&
          (static_cast<unsigned char>(s[pos + 1]) == 0xB2 ||
           static_cast<unsigned char>(s[pos + 1]) == 0xB3)) {
        flushSeg(pos);
        DocRun sup = r;
        sup.text = (static_cast<unsigned char>(s[pos + 1]) == 0xB2) ? "2" : "3";
        sup.superscript = true;
        refined.push_back(std::move(sup));
        pos += 2;
        segStart = pos;
        continue;
      }
      // Common chemical subscripts: H2O, CO2, NO2, SO2, O2 (bounded by non-alnum)
      if (pos + 1 < s.size() && (s[pos] == 'O' || s[pos] == 'H') && s[pos + 1] == '2') {
        const bool isH2O = (s[pos] == 'H' && pos + 2 < s.size() && s[pos + 2] == 'O');
        const bool isXO2 =
            (s[pos] == 'O' && pos >= 1 && (s[pos - 1] == 'C' || s[pos - 1] == 'N' || s[pos - 1] == 'S') &&
             (pos + 2 >= s.size() || !std::isalnum(static_cast<unsigned char>(s[pos + 2]))));
        if (isH2O || isXO2) {
          flushSeg(pos + 1);
          DocRun sub = r;
          sub.text = "2";
          sub.subscript = true;
          refined.push_back(std::move(sub));
          pos += 2;
          segStart = pos;
          continue;
        }
      }
      ++pos;
    }
    flushSeg(s.size());
  }
  runs = std::move(refined);
}

// Detects TOC dot-leader lines ("第一章 绪论 ........ 12" / "2.1 方法 ···· 5") and converts
// them into clean title + right-aligned Word dot-leader tab stop + page number.
bool detectAndFormatTocLine(DocParagraph& para) {
  if (para.headingLevel > 0 || !para.tocPageNum.empty()) return false;
  const std::string s = trimUtf8(para.text);
  if (s.size() < 6) return false;
  // Locate trailing page number (1..4 digits or short Roman numeral)
  size_t numStart = s.size();
  while (numStart > 0 && s[numStart - 1] >= '0' && s[numStart - 1] <= '9') --numStart;
  if (numStart == s.size() || s.size() - numStart > 4 || numStart < 4) return false;
  const std::string pageStr = s.substr(numStart);

  // Scan backwards from numStart across spaces and leader dots ('.', '·', '…', '。', '-')
  size_t p = numStart;
  int dotCount = 0;
  while (p > 0) {
    if (s[p - 1] == ' ' || s[p - 1] == '\t') {
      --p;
    } else if (s[p - 1] == '.' || s[p - 1] == '-') {
      ++dotCount;
      --p;
    } else if (p >= 2 && static_cast<unsigned char>(s[p - 2]) == 0xC2 &&
               static_cast<unsigned char>(s[p - 1]) == 0xB7) {
      ++dotCount;
      p -= 2;
    } else if (p >= 3 && s.compare(p - 3, 3, "\xE2\x80\xA6") == 0) {  // …
      dotCount += 3;
      p -= 3;
    } else {
      break;
    }
  }
  if (dotCount < 4 || p < 2) return false;
  const std::string title = trimUtf8(s.substr(0, p));
  if (title.empty()) return false;

  para.text = title;
  para.tocPageNum = pageStr;
  para.justify = false;
  if (!para.runs.empty()) {
    // Rebuild runs from clean title preserving first run's style
    DocRun r = para.runs[0];
    r.text = title;
    para.runs = {std::move(r)};
  }
  return true;
}

// Promotes clean bulleted/numbered list paragraphs into native Word <w:numPr> auto-lists
// (keeping headings, bibliography [1] references, and checkbox items untouched).
void applyNativeWordList(DocParagraph& para, bool enableNativeLists, bool isReferenceContent) {
  if (!enableNativeLists || para.headingLevel > 0 || isReferenceContent ||
      para.align != CellAlign::Left || !para.tocPageNum.empty()) {
    return;
  }
  const std::string s = trimUtf8(para.text);
  if (s.size() < 4) return;

  size_t stripBytes = 0;
  ListStyle style = ListStyle::None;

  // Bullet markers: •, ●, ▪, ■, ○, ·, - , *
  static const char* kBullets[] = {
      "\xE2\x80\xA2", "\xE2\x97\x8F", "\xE2\x96\xAA", "\xE2\x96\xA0",
      "\xE2\x97\x8B", "\xC2\xB7", "- ", "* ",
  };
  for (const char* b : kBullets) {
    const size_t n = std::strlen(b);
    if (s.size() > n && s.compare(0, n, b) == 0) {
      stripBytes = n;
      style = ListStyle::Bullet;
      break;
    }
  }

  // Decimal list: "1. ..." / "2. ..." (only body prose items, never short section headings)
  if (style == ListStyle::None && s[0] >= '1' && s[0] <= '9') {
    size_t k = 0;
    while (k < s.size() && k < 3 && s[k] >= '0' && s[k] <= '9') ++k;
    if (k >= 1 && k + 1 < s.size() && s[k] == '.' &&
        (s[k + 1] == ' ' || static_cast<unsigned char>(s[k + 1]) >= 0x80)) {
      stripBytes = k + 1;
      style = ListStyle::Decimal;
    }
  }

  // Parenthesized decimal list: "(1) ..." / "（1）..."
  if (style == ListStyle::None) {
    if (s[0] == '(' && s.size() >= 4 && s[1] >= '1' && s[1] <= '9') {
      size_t k = 1;
      while (k < s.size() && k < 4 && s[k] >= '0' && s[k] <= '9') ++k;
      if (k < s.size() && s[k] == ')') {
        stripBytes = k + 1;
        style = ListStyle::ParenDecimal;
      }
    } else if (s.size() >= 8 && s.compare(0, 3, "\xEF\xBC\x88") == 0 && s[3] >= '1' && s[3] <= '9') {
      size_t k = 3;
      while (k < s.size() && k < 6 && s[k] >= '0' && s[k] <= '9') ++k;
      if (k + 3 <= s.size() && s.compare(k, 3, "\xEF\xBC\x89") == 0) {
        stripBytes = k + 3;
        style = ListStyle::ParenDecimal;
      }
    }
  }

  if (style == ListStyle::None || stripBytes == 0) return;
  while (stripBytes < s.size() && (s[stripBytes] == ' ' || s[stripBytes] == '\t')) ++stripBytes;
  if (stripBytes >= s.size()) return;

  const std::string stripped = s.substr(stripBytes);
  para.listStyle = style;
  para.listLevel = (para.leftIndentChars >= 3.5) ? 2 : ((para.leftIndentChars >= 2.2) ? 1 : 0);
  para.leftIndentChars = 0.0;
  para.firstLineChars = 0.0;
  para.text = stripped;
  if (!para.runs.empty() && !para.runs[0].isFormula) {
    // Strip the exact prefix from runs[0]
    std::string& r0 = para.runs[0].text;
    size_t leadWs = 0;
    while (leadWs < r0.size() && static_cast<unsigned char>(r0[leadWs]) <= ' ') ++leadWs;
    if (r0.size() > leadWs + stripBytes) {
      r0 = r0.substr(leadWs + stripBytes);
    } else {
      r0 = stripped;
      if (para.runs.size() > 1) para.runs.resize(1);
    }
  }
}

// Detects shaded colored hero banners & callout cards (e.g. a navy-blue cover banner with
// white text on the left and a logo graphic on the right) and groups them into native
// Word `DocBlock::Kind::BannerCard` blocks so the exported Word page mirrors the original.
void detectShadedBannerCards(const cv::Mat& visualBgr,
                             const std::vector<RectD>& confirmedTableRects,
                             const std::vector<RectD>& graphicRects,
                             const std::vector<std::string>& graphicLabels,
                             const std::vector<TextLine>& ocrLines,
                             double effDpi,
                             std::vector<PageBlockItem>& outItems,
                             std::vector<char>& consumedOcr,
                             std::vector<char>& consumedGraphic) {
  if (visualBgr.empty() || visualBgr.rows < 300 || visualBgr.cols < 300) return;
  const int H = visualBgr.rows, W = visualBgr.cols;

  cv::Mat gray;
  cv::cvtColor(visualBgr, gray, cv::COLOR_BGR2GRAY);
  // Estimate paper background color (90th percentile luminance).
  std::vector<uchar> bgS;
  bgS.reserve(2048);
  for (int y = 0; y < H; y += std::max(1, H / 48)) {
    const uchar* gp = gray.ptr<uchar>(y);
    for (int x = 0; x < W; x += std::max(1, W / 48)) bgS.push_back(gp[x]);
  }
  if (bgS.size() < 64) return;
  const size_t i90 = (bgS.size() * 90) / 100;
  std::nth_element(bgS.begin(), bgS.begin() + static_cast<ptrdiff_t>(i90), bgS.end());
  const int paperLum = bgS[i90];
  if (paperLum < 210) return;

  // Build mask of solid non-paper colored or clearly shaded fill regions (working at 1/4 scale).
  const double sc = 0.25;
  cv::Mat smallImg;
  cv::resize(visualBgr, smallImg, cv::Size(std::max(1, static_cast<int>(W * sc)),
                                           std::max(1, static_cast<int>(H * sc))),
             0, 0, cv::INTER_AREA);
  const int sh = smallImg.rows, sw = smallImg.cols;
  cv::Mat fillMask = cv::Mat::zeros(sh, sw, CV_8UC1);
  for (int y = 0; y < sh; ++y) {
    const uchar* sp = smallImg.ptr<uchar>(y);
    uchar* mp = fillMask.ptr<uchar>(y);
    for (int x = 0; x < sw; ++x) {
      const int b = sp[3 * x], g = sp[3 * x + 1], r = sp[3 * x + 2];
      const int lum = (r + 2 * g + b) >> 2;
      const int chroma = std::max({r, g, b}) - std::min({r, g, b});
      if ((paperLum - lum >= 22 && chroma >= 14) || (paperLum - lum >= 30 && lum >= 30)) {
        mp[x] = 255;
      }
    }
  }
  // Seal interior light-colored text strokes inside dark hero banners before heavy opening
  // so white headlines punched out of dark navy panels do not fracture the banner mask!
  cv::Mat preClosed;
  cv::morphologyEx(fillMask, preClosed, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(11, 11)));
  // Remove thin borders/lines via heavy morphological opening so ONLY solid rectangular panels survive.
  const int kW = std::max(12, sw / 16);
  const int kH = std::max(7, sh / 32);
  cv::Mat opened;
  cv::morphologyEx(preClosed, opened, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(kW, kH)));
  cv::Mat closed;
  cv::morphologyEx(opened, closed, cv::MORPH_CLOSE,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(11, 11)));

  std::vector<std::vector<cv::Point>> contours;
  cv::findContours(closed, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);

  for (const auto& cnt : contours) {
    const cv::Rect rcS = cv::boundingRect(cnt);
    const double areaS = cv::contourArea(cnt);
    const double rectFill = areaS / std::max(1.0, static_cast<double>(rcS.width * rcS.height));
    if (rectFill < 0.78) continue;  // must be a crisp rectangular banner/callout panel

    const RectD box = {
        std::clamp(static_cast<double>(rcS.x) / sc, 0.0, static_cast<double>(W)),
        std::clamp(static_cast<double>(rcS.y) / sc, 0.0, static_cast<double>(H)),
        std::clamp(static_cast<double>(rcS.x + rcS.width) / sc, 0.0, static_cast<double>(W)),
        std::clamp(static_cast<double>(rcS.y + rcS.height) / sc, 0.0, static_cast<double>(H)),
    };
    if (box.w() < W * 0.45 || box.h() < H * 0.055 || box.h() > H * 0.34) continue;

    // Never collide with confirmed tables or charts.
    bool blocked = false;
    for (const auto& trc : confirmedTableRects) {
      if (rectOverlapRatio(box, trc) > 0.15 || rectOverlapRatio(trc, box) > 0.15) {
        blocked = true;
        break;
      }
    }
    if (blocked) continue;
    for (size_t gi = 0; gi < graphicRects.size(); ++gi) {
      if (gi < graphicLabels.size() && graphicLabels[gi] == "chart" &&
          (rectOverlapRatio(box, graphicRects[gi]) > 0.20 ||
           rectOverlapRatio(graphicRects[gi], box) > 0.20)) {
        blocked = true;
        break;
      }
    }
    if (blocked) continue;

    // Collect enclosed OCR text lines (require >= 1 substantive text line inside the banner).
    std::vector<size_t> textIdx;
    for (size_t oi = 0; oi < ocrLines.size(); ++oi) {
      if (consumedOcr[oi]) continue;
      if (rectOverlapRatio(ocrLines[oi].box, box) > 0.55) {
        textIdx.push_back(oi);
      }
    }
    if (textIdx.empty()) continue;

    // Sample uniform background color of the banner (excluding enclosed text & image boxes).
    std::vector<size_t> imgIdx;
    std::vector<size_t> dupFullImgIdx;
    for (size_t gi = 0; gi < graphicRects.size(); ++gi) {
      if (consumedGraphic[gi]) continue;
      const double ovIn = rectOverlapRatio(graphicRects[gi], box);
      const double ovOut = rectOverlapRatio(box, graphicRects[gi]);
      if (ovIn > 0.45 && graphicRects[gi].w() < box.w() * 0.55) {
        imgIdx.push_back(gi);
      } else if (ovIn > 0.65 && ovOut > 0.65 &&
                 (gi >= graphicLabels.size() || graphicLabels[gi] != "chart")) {
        // DocLayout boxed the entire banner card itself as a generic `image` — consume it so
        // Stage 7 doesn't emit a duplicate full-banner screenshot below the editable BannerCard.
        dupFullImgIdx.push_back(gi);
      }
    }
    const int bx0 = std::clamp(static_cast<int>(box.x0) + 8, 0, W - 1);
    const int by0 = std::clamp(static_cast<int>(box.y0) + 8, 0, H - 1);
    const int bx1 = std::clamp(static_cast<int>(box.x1) - 8, bx0 + 1, W);
    const int by1 = std::clamp(static_cast<int>(box.y1) - 8, by0 + 1, H);
    std::vector<uchar> rs, gs, bs;
    for (int y = by0; y < by1; y += 6) {
      const uchar* vp = visualBgr.ptr<uchar>(y);
      for (int x = bx0; x < bx1; x += 6) {
        bool inChild = false;
        for (size_t oi : textIdx) {
          if (x >= ocrLines[oi].box.x0 - 4 && x <= ocrLines[oi].box.x1 + 4 &&
              y >= ocrLines[oi].box.y0 - 4 && y <= ocrLines[oi].box.y1 + 4) {
            inChild = true;
            break;
          }
        }
        if (!inChild) {
          for (size_t gi : imgIdx) {
            if (x >= graphicRects[gi].x0 - 4 && x <= graphicRects[gi].x1 + 4 &&
                y >= graphicRects[gi].y0 - 4 && y <= graphicRects[gi].y1 + 4) {
              inChild = true;
              break;
            }
          }
        }
        if (inChild) continue;
        bs.push_back(vp[3 * x]);
        gs.push_back(vp[3 * x + 1]);
        rs.push_back(vp[3 * x + 2]);
      }
    }
    if (rs.size() < 40) continue;
    const size_t mid = rs.size() / 2;
    std::nth_element(rs.begin(), rs.begin() + static_cast<ptrdiff_t>(mid), rs.end());
    std::nth_element(gs.begin(), gs.begin() + static_cast<ptrdiff_t>(mid), gs.end());
    std::nth_element(bs.begin(), bs.begin() + static_cast<ptrdiff_t>(mid), bs.end());
    const unsigned int bgR = rs[mid], bgG = gs[mid], bgB = bs[mid];
    const int bgLum = static_cast<int>((bgR + 2 * bgG + bgB) / 4);
    const bool isDarkCard = (bgLum < 135);
    const std::string fillHex = rgbToHex(bgR, bgG, bgB);

    std::sort(textIdx.begin(), textIdx.end(), [&](size_t a, size_t b) {
      return ocrLines[a].box.y0 < ocrLines[b].box.y0;
    });

    DocBlock blk;
    blk.kind = DocBlock::Kind::BannerCard;
    blk.banner.fillHex = fillHex;
    if (!isDarkCard) blk.banner.borderHex = "D0D7E2";

    double textMinX = box.x1, textMaxX = box.x0;
    for (size_t ti = 0; ti < textIdx.size(); ++ti) {
      const auto& tl = ocrLines[textIdx[ti]];
      textMinX = std::min(textMinX, tl.box.x0);
      textMaxX = std::max(textMaxX, tl.box.x1);
      DocParagraph lp;
      lp.text = tl.text;
      lp.fontSizePt = std::clamp(std::round(tl.fontSize * 2.0) / 2.0, 9.5, 24.0);
      lp.bold = tl.bold || (ti == 0 && lp.fontSizePt >= 14.0);
      std::string fgHex = tl.hexColor;
      if (isDarkCard && fgHex.empty()) fgHex = "FFFFFF";
      DocRun run;
      run.text = tl.text;
      run.fontSizePt = lp.fontSizePt;
      run.bold = lp.bold;
      run.hexColor = fgHex;
      lp.runs.push_back(std::move(run));
      blk.banner.lines.push_back(std::move(lp));
      consumedOcr[textIdx[ti]] = 1;
    }

    for (size_t g : dupFullImgIdx) consumedGraphic[g] = 1;

    if (!imgIdx.empty()) {
      const size_t gi = imgIdx[0];
      const RectD& ir = graphicRects[gi];
      const int ix0 = std::clamp(static_cast<int>(std::floor(ir.x0)), 0, W - 1);
      const int iy0 = std::clamp(static_cast<int>(std::floor(ir.y0)), 0, H - 1);
      const int ix1 = std::clamp(static_cast<int>(std::ceil(ir.x1)), ix0 + 1, W);
      const int iy1 = std::clamp(static_cast<int>(std::ceil(ir.y1)), iy0 + 1, H);
      cv::Mat icrop = visualBgr(cv::Rect(ix0, iy0, ix1 - ix0, iy1 - iy0));
      encodeMatToPng(icrop, blk.banner.sideImage.pngBytes);
      blk.banner.sideImage.pixelW = icrop.cols;
      blk.banner.sideImage.pixelH = icrop.rows;
      blk.banner.sideImage.widthIn = std::clamp(ir.w() / std::max(72.0, effDpi), 0.7, 2.2);
      blk.banner.sideImage.heightIn = std::clamp(ir.h() / std::max(72.0, effDpi), 0.5, 2.0);
      blk.banner.imageOnLeft = (ir.cx() < box.cx());
      blk.banner.imageColRatio = std::clamp((ir.w() / std::max(1.0, box.w())) + 0.08, 0.20, 0.42);
      for (size_t g : imgIdx) consumedGraphic[g] = 1;
    } else if (textMaxX < box.x0 + box.w() * 0.74) {
      // Probe the non-text right wing of the banner for an unboxed emblem/logo graphic.
      const int wx0 = std::clamp(static_cast<int>(std::ceil(textMaxX)) + 16, bx0, bx1 - 1);
      const int wx1 = bx1;
      const int wy0 = by0;
      const int wy1 = by1;
      if (wx1 - wx0 >= 48 && wy1 - wy0 >= 40) {
        int lx0 = wx1, ly0 = wy1, lx1 = wx0, ly1 = wy0, fgCnt = 0;
        for (int y = wy0; y < wy1; ++y) {
          const uchar* vp = visualBgr.ptr<uchar>(y);
          for (int x = wx0; x < wx1; ++x) {
            const int db = std::abs(static_cast<int>(vp[3 * x]) - static_cast<int>(bgB));
            const int dg = std::abs(static_cast<int>(vp[3 * x + 1]) - static_cast<int>(bgG));
            const int dr = std::abs(static_cast<int>(vp[3 * x + 2]) - static_cast<int>(bgR));
            if (dr + dg + db >= 90) {
              ++fgCnt;
              lx0 = std::min(lx0, x);
              ly0 = std::min(ly0, y);
              lx1 = std::max(lx1, x);
              ly1 = std::max(ly1, y);
            }
          }
        }
        const int wingArea = (wx1 - wx0) * (wy1 - wy0);
        if (fgCnt >= 180 && fgCnt * 100 >= wingArea * 2 && lx1 - lx0 >= 28 && ly1 - ly0 >= 24) {
          const int cx0 = std::max(wx0, lx0 - 8);
          const int cy0 = std::max(wy0, ly0 - 8);
          const int cx1 = std::min(wx1, lx1 + 8);
          const int cy1 = std::min(wy1, ly1 + 8);
          cv::Mat icrop = visualBgr(cv::Rect(cx0, cy0, cx1 - cx0, cy1 - cy0));
          encodeMatToPng(icrop, blk.banner.sideImage.pngBytes);
          blk.banner.sideImage.pixelW = icrop.cols;
          blk.banner.sideImage.pixelH = icrop.rows;
          blk.banner.sideImage.widthIn = std::clamp(icrop.cols / std::max(72.0, effDpi), 0.7, 2.0);
          blk.banner.sideImage.heightIn = std::clamp(icrop.rows / std::max(72.0, effDpi), 0.5, 1.8);
          blk.banner.imageOnLeft = false;
          blk.banner.imageColRatio = std::clamp((icrop.cols / std::max(1.0, box.w())) + 0.08, 0.20, 0.38);
        }
      }
    }

    int ro = -1;
    for (size_t oi : textIdx) {
      if (ocrLines[oi].readingOrder >= 0 && (ro < 0 || ocrLines[oi].readingOrder < ro)) {
        ro = ocrLines[oi].readingOrder;
      }
    }
    outItems.push_back({box.y0, box.x0, box, std::move(blk), ro});
  }
}

// Smart CJK/English line-joining helper with English end-of-line hyphenation removal.
bool smartJoinParagraphText(std::string& dstText, std::vector<DocRun>& dstRuns,
                            const TextLine& nxt, double fallbackFs) {
  std::string nxtText = nxt.text;
  std::vector<DocRun> nxtRuns = nxt.runs;
  if (nxtRuns.empty() && !nxtText.empty()) {
    DocRun r;
    r.text = nxtText;
    r.fontSizePt = std::clamp(nxt.fontSize > 0.0 ? nxt.fontSize : fallbackFs, 7.5, 28.0);
    r.bold = nxt.bold;
    r.hexColor = nxt.hexColor;
    nxtRuns.push_back(std::move(r));
  }

  // Preserve any pre-existing plain-text content in dstRuns before appending nxtRuns so
  // the first line of a paragraph is never lost when dstRuns starts empty.
  if (dstRuns.empty() && !dstText.empty()) {
    DocRun seed;
    seed.text = dstText;
    seed.fontSizePt = std::clamp(fallbackFs, 7.5, 28.0);
    dstRuns.push_back(std::move(seed));
  }

  // De-hyphenate wrapped English words: e.g. "recogni-" + "tion" -> "recognition".
  if (dstText.size() >= 2 && dstText.back() == '-' &&
      std::isalpha(static_cast<unsigned char>(dstText[dstText.size() - 2])) &&
      !nxtText.empty() && std::islower(static_cast<unsigned char>(nxtText.front()))) {
    dstText.pop_back();
    if (!dstRuns.empty() && !dstRuns.back().isFormula && !dstRuns.back().text.empty() &&
        dstRuns.back().text.back() == '-') {
      dstRuns.back().text.pop_back();
    }
    dstText += nxtText;
    appendRunsCoalesced(dstRuns, nxtRuns, /*addSpace=*/false);
    return false;
  }

  bool needSpace = false;
  if (!dstText.empty() && !nxtText.empty()) {
    const unsigned char lastCh = static_cast<unsigned char>(dstText.back());
    const unsigned char firstCh = static_cast<unsigned char>(nxtText.front());
    const bool lastAsciiAlnum = (lastCh < 0x80 && (std::isalnum(lastCh) || lastCh == ',' ||
                                                   lastCh == '.' || lastCh == ';' || lastCh == ':' ||
                                                   lastCh == ')' || lastCh == '%'));
    const bool firstAsciiAlnum = (firstCh < 0x80 && (std::isalnum(firstCh) || firstCh == '(' ||
                                                     firstCh == '[' || firstCh == '$'));
    if (lastAsciiAlnum && firstAsciiAlnum && lastCh != '-') needSpace = true;
  }
  if (needSpace) dstText.push_back(' ');
  dstText += nxtText;
  if (!dstRuns.empty()) {
    appendRunsCoalesced(dstRuns, nxtRuns, needSpace);
  } else {
    dstRuns = std::move(nxtRuns);
  }
  return needSpace;
}

double quantizeFontPtHalf(double pt) {
  return std::clamp(std::round(pt * 2.0) / 2.0, 8.0, 28.0);
}

// Reconstructs structured headings, body paragraphs, lists, captions, inline-formula paragraphs,
// and divider borders from scanned OCR lines (with optional PP-DocLayoutV4 semantic hints)
// operating accurately inside either a full-page width or a single column slice.
void buildScannedParagraphBlocks(std::vector<TextLine> lines, double colX0, double colX1,
                                 double pageW, double pageH, double pageBodyFs,
                                 double pageMedLineGap, double effDpi,
                                 const cv::Mat& visualBgr, bool enableNativeLists,
                                 double pageLineMult, const std::string& pageFontCjk,
                                 const std::string& pageFontLatin, bool isRedHeaderDoc,
                                 const std::vector<PageDividerRule>& dividerRules,
                                 std::vector<PageBlockItem>& outItems) {
  if (lines.empty()) return;
  const double colW = std::max(1.0, colX1 - colX0);
  const bool isNarrowCol = (pageW > 1.0 && colW < pageW * 0.54);

  // 0) Sort lines vertically and stitch same-Y horizontal fragments:
  //    (a) Directly adjacent fragments of the same line (e.g. inline bold "如表1" + "所示...",
  //        inline math formulas, or DBNet-split runs separated by <= 2.2 ems), preserving each
  //        fragment's individual DocRun style (bold / color / formula).
  //    (b) Spaced centered titles ("通  知") or compact metadata rows ("文档编号：... 发布日期：...").
  std::sort(lines.begin(), lines.end(), [](const TextLine& a, const TextLine& b) {
    if (std::fabs(a.box.cy() - b.box.cy()) > 4.0) return a.box.cy() < b.box.cy();
    return a.box.x0 < b.box.x0;
  });
  {
    auto mergeTwoHorizontal = [&](TextLine& dst, const TextLine& rhs, const std::string& sep) {
      if (dst.runs.empty() && !dst.text.empty()) {
        dst.runs.push_back({dst.text, dst.fontSize, dst.bold, false, false, dst.hexColor, false});
      }
      if (!rhs.runs.empty()) {
        if (!dst.runs.empty() && !dst.runs.back().isFormula && !rhs.runs.front().isFormula &&
            !sep.empty()) {
          dst.runs.back().text += sep;
        }
        appendRunsCoalesced(dst.runs, rhs.runs, /*addSpace=*/false);
      } else if (!rhs.text.empty()) {
        DocRun nr{rhs.text, rhs.fontSize, rhs.bold, false, false, rhs.hexColor, false};
        if (!dst.runs.empty() && !dst.runs.back().isFormula && !sep.empty()) {
          dst.runs.back().text += sep;
        }
        appendRunsCoalesced(dst.runs, {nr}, /*addSpace=*/false);
      }
      if (!dst.text.empty() && !rhs.text.empty() && !sep.empty()) dst.text += sep;
      dst.text += rhs.text;
      dst.box = rectUnion(dst.box, rhs.box);
      // If a short bold lead-in ("如表1", "注意：") stitched with regular prose, follow the
      // regular prose semantic & bold weight while keeping the bold lead-in DocRun intact.
      if (dst.semanticLabel == "paragraph_title" &&
          (rhs.semanticLabel == "text" || rhs.semanticLabel == "abstract" ||
           countCodepoints(rhs.text) >= 10)) {
        dst.semanticLabel = rhs.semanticLabel.empty() ? "text" : rhs.semanticLabel;
      } else if (dst.semanticLabel.empty() || dst.semanticLabel == "text") {
        if (!rhs.semanticLabel.empty() && rhs.semanticLabel != "text") {
          dst.semanticLabel = rhs.semanticLabel;
        }
      }
      if (dst.readingOrder < 0 ||
          (rhs.readingOrder >= 0 && rhs.readingOrder < dst.readingOrder)) {
        dst.readingOrder = rhs.readingOrder;
      }
      size_t boldCp = 0, totalCp = 0;
      for (const auto& r : dst.runs) {
        if (r.isFormula) continue;
        const size_t n = countCodepoints(r.text);
        totalCp += n;
        if (r.bold) boldCp += n;
      }
      if (totalCp > 0) dst.bold = (boldCp * 2 > totalCp);
    };

    std::vector<TextLine> stitched;
    stitched.reserve(lines.size());
    size_t idx = 0;
    while (idx < lines.size()) {
      size_t j = idx + 1;
      const double refCy = lines[idx].box.cy();
      const double refH = std::max(8.0, lines[idx].box.h());
      const double refFs = lines[idx].fontSize;
      while (j < lines.size() &&
             std::fabs(lines[j].box.cy() - refCy) <= std::max(5.0, refH * 0.48) &&
             std::fabs(lines[j].fontSize - refFs) <= std::max(3.0, refFs * 0.28)) {
        ++j;
      }
      const size_t cnt = j - idx;
      if (cnt >= 2) {
        std::sort(lines.begin() + static_cast<ptrdiff_t>(idx),
                  lines.begin() + static_cast<ptrdiff_t>(j),
                  [](const TextLine& a, const TextLine& b) { return a.box.x0 < b.box.x0; });

        // Pass 0a: merge directly adjacent fragments on the same line (gap <= 2.2 * refH)
        // or fragments containing inline formulas.
        std::vector<TextLine> rowItems;
        rowItems.reserve(cnt);
        rowItems.push_back(std::move(lines[idx]));
        for (size_t k = idx + 1; k < j; ++k) {
          TextLine& prev = rowItems.back();
          const TextLine& cur = lines[k];
          const double gap = cur.box.x0 - prev.box.x1;
          bool hasForm = false;
          for (const auto& r : prev.runs) if (r.isFormula) hasForm = true;
          for (const auto& r : cur.runs) if (r.isFormula) hasForm = true;
          const bool tightAdj = (gap >= -refH * 0.5 && gap <= std::max(16.0, refH * 2.2));
          const bool formulaAdj = (hasForm && gap >= -refH * 0.5 && gap <= colW * 0.25);
          if (tightAdj || formulaAdj) {
            bool needSpace = false;
            if (!hasForm && gap > std::max(4.0, refH * 0.35)) {
              needSpace = true;
            } else if (!hasForm && !prev.text.empty() && !cur.text.empty()) {
              const unsigned char lc = static_cast<unsigned char>(prev.text.back());
              const unsigned char fc = static_cast<unsigned char>(cur.text.front());
              if (lc < 0x80 && fc < 0x80 && (std::isalnum(lc) || lc == ':') &&
                  (std::isalnum(fc) || fc == '*')) {
                needSpace = true;
              }
            }
            mergeTwoHorizontal(prev, cur, needSpace ? " " : "");
          } else {
            rowItems.push_back(std::move(lines[k]));
          }
        }

        // Pass 0a-TOC: stitch TOC entry + right-aligned dot-leader/page-number tail on the same Y row
        // (e.g. "第一章 系统架构与核心算法" + "..1" / "...... 12" split across a wide leader gap).
        if (rowItems.size() == 2) {
          const std::string tailTrim = trimUtf8(rowItems[1].text);
          size_t digits = 0;
          bool validTocTail = !tailTrim.empty() && tailTrim.size() <= 32;
          for (size_t ti = 0; ti < tailTrim.size() && validTocTail;) {
            const unsigned char c = static_cast<unsigned char>(tailTrim[ti]);
            if (c >= '0' && c <= '9') { ++digits; ++ti; }
            else if (c == '.' || c == '-' || c == ' ' || c == '\t') { ++ti; }
            else if (ti + 1 < tailTrim.size() && c == 0xC2 &&
                     static_cast<unsigned char>(tailTrim[ti + 1]) == 0xB7) { ti += 2; }
            else if (ti + 2 < tailTrim.size() && tailTrim.compare(ti, 3, "\xE2\x80\xA6") == 0) {
              ti += 3;
            } else {
              validTocTail = false;
            }
          }
          const bool endsDigit = !tailTrim.empty() && tailTrim.back() >= '0' && tailTrim.back() <= '9';
          const bool hasWideLeaderGap = (rowItems[1].box.x0 - rowItems[0].box.x1 >= std::max(40.0, colW * 0.10));
          if (validTocTail && endsDigit && digits >= 1 && digits <= 4 && hasWideLeaderGap) {
            TextLine merged = std::move(rowItems[0]);
            mergeTwoHorizontal(merged, rowItems[1], " ...... ");
            merged.semanticLabel = "text";  // ensure TOC entry is never promoted to a heading
            stitched.push_back(std::move(merged));
            idx = j;
            continue;
          }
        }

        // Pass 0b: stitch remaining wider-spaced metadata fields or spaced centered titles.
        if (rowItems.size() >= 2 && rowItems.size() <= 8) {
          bool allShort = true;
          bool allVeryShort = true;
          bool reasonableGaps = true;
          bool hasHeadingOrProse = false;
          for (size_t k = 0; k < rowItems.size(); ++k) {
            const size_t cp = countCodepoints(rowItems[k].text);
            if (cp > 20) allShort = false;
            if (cp > 5) allVeryShort = false;
            if (rowItems[k].semanticLabel == "paragraph_title" ||
                rowItems[k].semanticLabel == "doc_title" ||
                startsWithSectionPrefix(rowItems[k].text) ||
                (!isNarrowCol && rowItems[k].box.w() > colW * 0.34)) {
              hasHeadingOrProse = true;
            }
            if (k > 0) {
              const double gap = rowItems[k].box.x0 - rowItems[k - 1].box.x1;
              if (gap > std::min(colW * 0.16, refH * 5.0)) reasonableGaps = false;
            }
          }
          const double spanX0 = rowItems.front().box.x0;
          const double spanX1 = rowItems.back().box.x1;
          const double spanCx = 0.5 * (spanX0 + spanX1);
          const bool centeredSpaced =
              (allVeryShort && std::fabs(spanCx - 0.5 * (colX0 + colX1)) < colW * 0.10 &&
               (spanX1 - spanX0) < colW * 0.72);
          const bool metadataRow =
              (allShort && !hasHeadingOrProse && reasonableGaps && rowItems.size() <= 5);
          if (centeredSpaced || metadataRow) {
            TextLine merged = std::move(rowItems[0]);
            for (size_t k = 1; k < rowItems.size(); ++k) {
              const double gap = rowItems[k].box.x0 - merged.box.x1;
              const std::string sep = (gap > std::max(18.0, refH * 1.6)) ? "    " : " ";
              mergeTwoHorizontal(merged, rowItems[k], sep);
            }
            stitched.push_back(std::move(merged));
            idx = j;
            continue;
          }
        }
        for (auto& ri : rowItems) stitched.push_back(std::move(ri));
        idx = j;
        continue;
      }
      stitched.push_back(std::move(lines[idx]));
      idx = j;
    }
    lines = std::move(stitched);
  }

  std::sort(lines.begin(), lines.end(), [](const TextLine& a, const TextLine& b) {
    if (std::fabs(a.box.y0 - b.box.y0) > 4.0) return a.box.y0 < b.box.y0;
    return a.box.x0 < b.box.x0;
  });

  // 1) Infer real left/right body bounds inside this column slice.
  std::vector<double> longLefts, longRights;
  for (const auto& l : lines) {
    if (l.box.w() >= colW * 0.42 &&
        std::fabs(l.fontSize - pageBodyFs) <= std::max(2.5, pageBodyFs * 0.25)) {
      longLefts.push_back(l.box.x0);
      longRights.push_back(l.box.x1);
    }
  }
  double bodyLeft = colX0;
  double bodyRight = colX1;
  if (longLefts.size() >= 2) {
    std::sort(longLefts.begin(), longLefts.end());
    std::sort(longRights.begin(), longRights.end());
    bodyLeft = longLefts[longLefts.size() * 15 / 100];
    bodyRight = longRights[std::min(longRights.size() - 1, longRights.size() * 85 / 100)];
  } else if (longLefts.size() == 1) {
    bodyLeft = longLefts[0];
    bodyRight = longRights[0];
  } else if (lines.size() >= 2) {
    double minX = 1e18, maxX = -1e18;
    for (const auto& l : lines) {
      minX = std::min(minX, l.box.x0);
      maxX = std::max(maxX, l.box.x1);
    }
    if (maxX - minX >= colW * 0.30) {
      bodyLeft = minX;
      bodyRight = maxX;
    }
  }
  const double bodyWidth = std::max(colW * 0.48, bodyRight - bodyLeft);
  const double bodyCenter = 0.5 * (bodyLeft + bodyRight);

  // 2) Sanitize PP-DocLayoutV4 false semantic labels using real visual & textual evidence:
  //    - Demote false `paragraph_title` fragments like "如表 1" sitting inline right above body text.
  //    - Promote false `figure_title` labels on genuine large/bold page titles or section headings.
  for (size_t i = 0; i < lines.size(); ++i) {
    auto& tl = lines[i];
    if (tl.semanticLabel == "paragraph_title") {
      const bool looksLikeHeading =
          tl.bold || tl.fontSize >= pageBodyFs * 1.12 || startsWithSectionPrefix(tl.text) ||
          tl.text == "\xE5\x8F\x82\xE8\x80\x83\xE6\x96\x87\xE7\x8C\xAE" ||  // 参考文献
          tl.text == "References" || tl.text == "Abstract";
      if (!looksLikeHeading && i + 1 < lines.size()) {
        const auto& nxt = lines[i + 1];
        const double gapY = nxt.box.y0 - tl.box.y1;
        const double lineH = std::max(10.0, tl.box.h());
        const bool sameLeft = std::fabs(nxt.box.x0 - tl.box.x0) <= lineH * 1.2;
        if (gapY >= -lineH * 0.3 && gapY <= std::max(lineH * 1.1, pageMedLineGap * 1.4) &&
            sameLeft && !endsWithSentencePunct(tl.text) &&
            (nxt.semanticLabel == "text" || nxt.semanticLabel == "abstract" ||
             nxt.semanticLabel.empty())) {
          tl.semanticLabel = "text";
        }
      }
    } else if (tl.semanticLabel == "figure_title") {
      if (!isCaptionLine(tl.text)) {
        const bool nearTop = (pageH > 1.0 && tl.box.y0 < pageH * 0.14 && i == 0);
        if (nearTop && (tl.fontSize >= pageBodyFs * 1.18 || tl.bold)) {
          tl.semanticLabel = "doc_title";
        } else if (tl.bold || tl.fontSize >= pageBodyFs * 1.15 ||
                   startsWithSectionPrefix(tl.text)) {
          tl.semanticLabel = "paragraph_title";
        }
      }
    }
  }

  auto classifyAlign = [&](const TextLine& tl) -> CellAlign {
    const double lu = std::max(tl.box.h(), 10.0);
    const double w = tl.box.w();
    const double marginPad = std::max(lu * 1.4, bodyWidth * 0.065);
    const bool narrower = (w < bodyWidth * 0.80);
    const bool insetBoth = (tl.box.x0 > bodyLeft + marginPad && tl.box.x1 < bodyRight - marginPad);
    const bool nearCenter =
        (std::fabs(tl.box.cx() - bodyCenter) < std::max(lu * 1.3, bodyWidth * 0.065)) ||
        (!isNarrowCol && pageW > 1.0 &&
         std::fabs(tl.box.cx() - pageW * 0.5) < std::max(lu * 1.3, pageW * 0.045));
    const bool longProse =
        (countCodepoints(tl.text) > 20 && endsWithSentencePunct(tl.text) &&
         tl.fontSize <= pageBodyFs * 1.08);
    if (narrower && insetBoth && nearCenter && !longProse) {
      return CellAlign::Center;
    }
    // Also recognize dead-center page titles/authors even when body lines below are narrower.
    if (!isNarrowCol && pageW > 1.0 && !longProse &&
        w < pageW * 0.78 && tl.box.x0 > pageW * 0.12 && tl.box.x1 < pageW * 0.88 &&
        std::fabs(tl.box.cx() - pageW * 0.5) < std::max(lu * 1.2, pageW * 0.035)) {
      return CellAlign::Center;
    }
    if (w < bodyWidth * 0.58 && tl.box.x0 > bodyLeft + bodyWidth * 0.34 &&
        tl.box.x1 >= bodyRight - std::max(lu * 3.0, bodyWidth * 0.14)) {
      return CellAlign::Right;
    }
    return CellAlign::Left;
  };

  auto detectHeading = [&](const TextLine& tl, CellAlign align) -> int {
    const size_t cp = countCodepoints(tl.text);
    if (cp == 0 || cp > 72) return 0;
    if (tl.semanticLabel == "figure_title" && isCaptionLine(tl.text)) return 0;
    if (tl.semanticLabel == "footnote" || tl.semanticLabel == "vision_footnote" ||
        tl.semanticLabel == "reference_content") {
      return 0;
    }
    if (tl.semanticLabel == "doc_title") {
      return (tl.fontSize >= pageBodyFs * 1.15 || cp <= 45) ? 1 : 2;
    }
    if (tl.semanticLabel == "paragraph_title") {
      if (tl.fontSize >= pageBodyFs * 1.36) return 1;
      return (tl.fontSize >= pageBodyFs * 1.12 || startsWithSectionPrefix(tl.text)) ? 2 : 3;
    }
    if (tl.fontSize >= pageBodyFs * 1.38 && cp <= 55) return 1;
    if (tl.fontSize >= pageBodyFs * 1.18 && cp <= 55 && !endsWithSentencePunct(tl.text)) return 2;
    if (tl.bold && cp <= 36 && tl.box.w() < bodyWidth * 0.90 &&
        (tl.fontSize >= pageBodyFs * 1.04 || startsWithSectionPrefix(tl.text)) &&
        !endsWithSentencePunct(tl.text) && align != CellAlign::Right) {
      return 3;
    }
    return 0;
  };

  const double qBodyFs = quantizeFontPtHalf(pageBodyFs);
  const size_t baseOutIdx = outItems.size();
  std::vector<char> used(lines.size(), 0);
  for (size_t i = 0; i < lines.size(); ++i) {
    if (used[i]) continue;
    used[i] = 1;
    const TextLine& first = lines[i];
    const double lineH = std::max(10.0, first.box.h());

    const CellAlign firstAlign = classifyAlign(first);
    const int heading = detectHeading(first, firstAlign);
    const bool firstIsCaption =
        (first.semanticLabel == "figure_title" && isCaptionLine(first.text)) ||
        (isCaptionLine(first.text) && countCodepoints(first.text) <= 48 && heading == 0);
    const bool firstIsFootnote =
        (first.semanticLabel == "footnote" || first.semanticLabel == "vision_footnote");

    // Snap font sizes near pageBodyFs to one clean quantized body size for uniform Word typography.
    auto snapFontPt = [&](double rawPt, int hLvl, bool isCap, bool isFn) {
      if (hLvl == 0 && !isCap && !isFn && std::fabs(rawPt - pageBodyFs) <= pageBodyFs * 0.14) {
        return qBodyFs;
      }
      if (isCap) return std::clamp(quantizeFontPtHalf(rawPt), 8.5, 10.5);
      if (isFn) return std::clamp(quantizeFontPtHalf(rawPt), 8.0, 9.5);
      return quantizeFontPtHalf(rawPt);
    };

    const double paraFs = snapFontPt(first.fontSize, heading, firstIsCaption, firstIsFootnote);
    DocBlock blk;
    blk.kind = DocBlock::Kind::Paragraph;
    blk.para.headingLevel = heading;
    blk.para.fontSizePt = paraFs;
    blk.para.bold = first.bold || (heading > 0);
    blk.para.align = firstAlign;
    blk.para.keepWithNext = (heading > 0) || firstIsCaption;
    blk.para.text = first.text;

    if (!first.runs.empty()) {
      blk.para.runs = first.runs;
      for (auto& r : blk.para.runs) {
        if (!r.isFormula) {
          r.fontSizePt = snapFontPt(r.fontSizePt > 0.0 ? r.fontSizePt : first.fontSize,
                                    heading, firstIsCaption, firstIsFootnote);
          if (heading > 0) r.bold = true;
          if (r.hexColor.empty() && !first.hexColor.empty()) r.hexColor = first.hexColor;
        }
      }
    } else if (!first.text.empty()) {
      blk.para.runs.push_back(
          {first.text, paraFs, blk.para.bold, false, false, first.hexColor, false});
    }
    splitInlineStyleRuns(visualBgr, first, paraFs, blk.para.bold, heading > 0, blk.para.runs);

    // Assign real typographic font family & measured line spacing (including GB/T 9704
    // official red-header document hierarchy: SimSun H1 / SimHei H2 / FangSong body).
    if (isRedHeaderDoc) {
      if (heading == 1 || firstAlign == CellAlign::Center) {
        blk.para.fontFamilyCjk = "SimSun";
      } else if (heading == 2) {
        blk.para.fontFamilyCjk = "SimHei";
      } else {
        blk.para.fontFamilyCjk = "FangSong";
      }
      blk.para.fontFamilyLatin = "Times New Roman";
    } else {
      blk.para.fontFamilyCjk = pageFontCjk;
      blk.para.fontFamilyLatin = pageFontLatin;
    }
    if (heading == 0 && pageLineMult >= 1.10) {
      blk.para.lineSpacingMult = pageLineMult;
    }

    bool firstIndented = false;
    const double firstIndentPx = first.box.x0 - bodyLeft;
    const double emPx = std::max(10.0, lineH * 0.92);
    if (heading == 0 && firstAlign == CellAlign::Left && !firstIsCaption) {
      if (startsWithListMarker(first.text) || first.semanticLabel == "reference_content") {
        const double indentCh =
            (firstIndentPx > emPx * 0.8 && firstIndentPx < emPx * 4.5)
                ? std::clamp(std::round((firstIndentPx / emPx) * 2.0) / 2.0, 1.5, 4.0)
                : 2.0;
        blk.para.leftIndentChars = indentCh;
        blk.para.firstLineChars = -2.0;
      } else if (firstIndentPx >= emPx * 1.15 && firstIndentPx <= emPx * 3.8) {
        firstIndented = true;
        const double chars = std::round((firstIndentPx / emPx) * 2.0) / 2.0;
        blk.para.firstLineChars = std::clamp(chars, 1.5, 3.0);
      }
    }

    RectD paraBox = first.box;
    double curBottom = first.box.y1;
    double lastLineRight = first.box.x1;
    double curMinX = first.box.x0;
    double curMaxX = first.box.x1;
    int mergedLineCount = 1;
    int fullWidthLines =
        (first.box.x1 >= bodyRight - std::max(emPx * 2.2, bodyWidth * 0.11)) ? 1 : 0;
    bool allSubsequentIndented = true;

    const double maxMergeGap = std::max(lineH * 1.38, pageMedLineGap * 1.55);
    const bool allowMerge =
        (heading == 0 && firstAlign == CellAlign::Left && !firstIsCaption &&
         first.semanticLabel != "reference_content");

    if (allowMerge) {
      for (size_t j = i + 1; j < lines.size(); ++j) {
        if (used[j]) continue;
        const TextLine& nxt = lines[j];
        const double gapY = nxt.box.y0 - curBottom;
        if (gapY > maxMergeGap) break;
        if (gapY < -lineH * 0.45) continue;

        // Do not cross a detected horizontal divider rule.
        bool ruleBetween = false;
        for (const auto& dr : dividerRules) {
          if (dr.y > curBottom - 2.0 && dr.y < nxt.box.y0 + 2.0 &&
              dr.x0 < curMaxX && dr.x1 > curMinX) {
            ruleBetween = true;
            break;
          }
        }
        if (ruleBetween) break;

        // Stop if previous line ended noticeably short of the right margin with sentence end.
        // When the previous line did NOT end with sentence punctuation (e.g. a mid-sentence wrap
        // before a wide English token), only break if it was truly super-short (< 40% of column)
        // or followed by a genuine paragraph-sized vertical gap.
        const bool prevEndedShort =
            (lastLineRight < bodyRight - std::max(emPx * 2.4, bodyWidth * 0.13));
        const bool prevSuperShort =
            (lastLineRight < bodyLeft + bodyWidth * 0.40);
        const bool wideGap = (gapY > std::max(lineH * 1.15, pageMedLineGap * 1.75));
        if (prevEndedShort &&
            (endsWithSentencePunct(blk.para.text) || prevSuperShort ||
             (wideGap && lastLineRight < bodyRight - std::max(emPx * 4.0, bodyWidth * 0.22)))) {
          break;
        }

        // Stop if next line begins a new first-line-indented paragraph.
        const double nxtIndentPx = nxt.box.x0 - bodyLeft;
        const bool nxtFirstIndented = (nxtIndentPx >= emPx * 1.15 && nxtIndentPx <= emPx * 3.8);
        if (nxtFirstIndented &&
            (mergedLineCount >= 2 || !firstIndented || endsWithSentencePunct(blk.para.text) ||
             std::fabs(nxt.box.x0 - first.box.x0) > emPx * 0.8)) {
          break;
        }

        const CellAlign nxtAlign = classifyAlign(nxt);
        if (nxtAlign == CellAlign::Center || nxtAlign == CellAlign::Right) break;
        if (detectHeading(nxt, nxtAlign) > 0) break;
        if (startsWithListMarker(nxt.text)) break;
        if (nxt.semanticLabel == "reference_content" || nxt.semanticLabel == "footnote" ||
            nxt.semanticLabel == "vision_footnote") {
          break;
        }
        if (isCaptionLine(nxt.text) && countCodepoints(nxt.text) <= 48) break;

        const double refLeft = std::min(curMinX, bodyLeft);
        if (std::fabs(nxt.box.x0 - refLeft) > emPx * 3.6 &&
            std::fabs(nxt.box.x0 - curMinX) > emPx * 2.5) {
          break;
        }
        if (std::fabs(nxt.fontSize - first.fontSize) > std::max(2.6, first.fontSize * 0.24)) break;
        const bool curTailBold = !blk.para.runs.empty() ? blk.para.runs.back().bold : first.bold;
        const bool nxtHeadBold = !nxt.runs.empty() ? nxt.runs.front().bold : nxt.bold;
        if (nxtHeadBold != curTailBold) break;

        TextLine nxtSnapped = nxt;
        nxtSnapped.fontSize = paraFs;
        if (nxtSnapped.runs.empty() && !nxtSnapped.text.empty()) {
          nxtSnapped.runs.push_back(
              {nxtSnapped.text, paraFs, nxtSnapped.bold, false, false, nxtSnapped.hexColor, false});
        } else {
          for (auto& r : nxtSnapped.runs) {
            if (!r.isFormula) r.fontSizePt = paraFs;
          }
        }
        splitInlineStyleRuns(visualBgr, nxtSnapped, paraFs, nxtSnapped.bold, false,
                             nxtSnapped.runs);
        smartJoinParagraphText(blk.para.text, blk.para.runs, nxtSnapped, paraFs);
        paraBox = rectUnion(paraBox, nxt.box);
        curBottom = std::max(curBottom, nxt.box.y1);
        lastLineRight = nxt.box.x1;
        curMinX = std::min(curMinX, nxt.box.x0);
        curMaxX = std::max(curMaxX, nxt.box.x1);
        ++mergedLineCount;
        if (nxt.box.x1 >= bodyRight - std::max(emPx * 2.2, bodyWidth * 0.11)) {
          ++fullWidthLines;
        }
        if (nxtIndentPx < emPx * 1.15) allSubsequentIndented = false;
        used[j] = 1;
      }
    }

    if (firstIndented && mergedLineCount >= 2 && allSubsequentIndented) {
      blk.para.leftIndentChars = blk.para.firstLineChars;
      blk.para.firstLineChars = 0.0;
    }

    if (heading == 0 && firstAlign == CellAlign::Left && !firstIsCaption &&
        mergedLineCount >= 2 && fullWidthLines >= 1) {
      blk.para.justify = true;
    }

    // TOC dot-leader tab stops & native Word <w:numPr> bullet/numbered lists.
    if (!detectAndFormatTocLine(blk.para)) {
      applyNativeWordList(blk.para, enableNativeLists,
                          first.semanticLabel == "reference_content");
    }

    outItems.push_back({paraBox.y0, paraBox.x0, paraBox, std::move(blk), first.readingOrder});
  }

  // Real geometric inter-paragraph spacing: convert measured pixel gaps between consecutive
  // paragraphs inside this column into exact Word spaceAfterPt / spaceBeforePt.
  const double pxToPtCol = 72.0 / std::max(72.0, effDpi);
  const double baseGapPt = pageMedLineGap * pxToPtCol;
  for (size_t k = baseOutIdx; k + 1 < outItems.size(); ++k) {
    auto& cur = outItems[k];
    auto& nxt = outItems[k + 1];
    if (cur.block.kind != DocBlock::Kind::Paragraph ||
        nxt.block.kind != DocBlock::Kind::Paragraph) {
      continue;
    }
    const double gapPx = nxt.box.y0 - cur.box.y1;
    if (gapPx <= 0.0 || gapPx > pageH * 0.20) continue;
    const double gapPt = gapPx * pxToPtCol;
    if (nxt.block.para.headingLevel > 0) {
      nxt.block.para.spaceBeforePt = std::clamp(std::round(gapPt * 2.0) / 2.0, 4.0, 18.0);
    } else if (gapPt > baseGapPt * 1.15) {
      cur.block.para.spaceAfterPt =
          std::clamp(std::round((gapPt - baseGapPt * 0.35) * 2.0) / 2.0, 2.0, 16.0);
    }
  }

  // Attach each horizontal divider rule to at most ONE paragraph: the closest paragraph sitting
  // directly above the rule (preventing a rule under a subtitle from duplicating on the title).
  for (const auto& dr : dividerRules) {
    int bestIdx = -1;
    double bestGap = 1e18;
    for (size_t k = baseOutIdx; k < outItems.size(); ++k) {
      const auto& it = outItems[k];
      if (it.block.kind != DocBlock::Kind::Paragraph) continue;
      if (dr.x0 >= it.box.x1 + 80.0 || dr.x1 <= it.box.x0 - 80.0) continue;
      const double gap = dr.y - it.box.y1;
      const double maxGap = std::max(36.0, std::min(120.0, it.box.h() * 2.0));
      if (gap >= -4.0 && gap <= maxGap && gap < bestGap) {
        bestGap = gap;
        bestIdx = static_cast<int>(k);
      }
    }
    if (bestIdx >= 0) {
      auto& para = outItems[static_cast<size_t>(bestIdx)].block.para;
      if (para.bottomBorderHex.empty()) {
        para.bottomBorderHex = dr.hexColor;
        para.bottomBorderPt = std::clamp(dr.thicknessPx * 0.55, 0.75, 3.0);
      }
    }
  }
}

// Validates a recognized raster table so degenerate empty / 1-column chart-grid artifacts
// never overwrite charts, diagrams, or body text.
bool isValidScannedTable(const TableResult& t) {
  if (t.grid.size() < 2) return false;
  size_t maxCols = 0;
  int nonEmptyCells = 0;
  size_t totalChars = 0;
  for (const auto& row : t.grid) {
    maxCols = std::max(maxCols, row.size());
    for (const auto& cell : row) {
      const std::string trimmed = trimUtf8(cell);
      if (!trimmed.empty()) {
        ++nonEmptyCells;
        totalChars += countCodepoints(trimmed);
      }
    }
  }
  if (maxCols < 2 && nonEmptyCells < 3) return false;
  if (nonEmptyCells < 2 || totalChars < 2) return false;
  return true;
}

// Verified whole-page orientation correction (0/90/180/270 deg) for scanned pages.
int verifyAndCorrectPageOrientation(cv::Mat& pageBgr, ClsModel* docOriModel,
                                    OcrPipeline* ocrPipe, const std::atomic<bool>* cancel) {
  if (pageBgr.empty()) return 0;
  int cwFix = 0;
  double docOriZeroScore = 0.0;
  if (docOriModel) {
    try {
      const auto [oriLbl, oriScore] = docOriModel->classifyWithScore(pageBgr);
      const int predAngle = std::atoi(oriLbl.c_str());
      if (predAngle == 0) docOriZeroScore = oriScore;
      const int candFix = (predAngle == 90 || predAngle == 180 || predAngle == 270)
                              ? ((360 - predAngle) % 360)
                              : 0;
      if (candFix != 0 && oriScore >= 0.55) {
        bool confirmed = (oriScore >= 0.94);
        if (!confirmed && ocrPipe) {
          const cv::Mat probe = orientation::downscaleToLongSide(pageBgr, 1280);
          if (candFix == 180) {
            int sampled = 0;
            const double upFrac = ocrPipe->probeUpsideDownFraction(probe, cancel, &sampled);
            if (sampled >= 3 && upFrac >= 0.55) confirmed = true;
          }
          if (!confirmed) {
            orientation::Config cfg;
            cfg.recSampleK = 6;
            auto detFn = [&](const cv::Mat& img, std::vector<double>* sc) {
              return ocrPipe->detectOnly(img, sc, cancel, /*keepDetLoaded=*/true);
            };
            auto recFn = [&](const std::vector<cv::Mat>& crops) {
              return ocrPipe->recognizeCrops(crops, cancel, /*deferRelease=*/true);
            };
            const double cOrig = orientation::recConfidence(probe, 0, detFn, recFn, cfg, cancel);
            const double cRot = orientation::recConfidence(probe, candFix, detFn, recFn, cfg, cancel);
            confirmed = (cRot >= 0.0 && (cOrig < 0.0 || cRot >= cOrig + 0.04));
          }
        }
        if (confirmed) cwFix = candFix;
      }
    } catch (const Cancelled&) {
      throw;
    } catch (...) {
    }
  } else if (ocrPipe) {
    try {
      orientation::Config cfg;
      cfg.probeMaxSide = 1280;
      auto detFn = [&](const cv::Mat& img, std::vector<double>* sc) {
        return ocrPipe->detectOnly(img, sc, cancel, /*keepDetLoaded=*/true);
      };
      auto recFn = [&](const std::vector<cv::Mat>& crops) {
        return ocrPipe->recognizeCrops(crops, cancel, /*deferRelease=*/true);
      };
      const auto dec = orientation::decideOrientation(pageBgr, detFn, recFn, cfg, cancel);
      cwFix = dec.degrees;
    } catch (const Cancelled&) {
      throw;
    } catch (...) {
    }
  }
  // Safety net for 180-deg upside-down scans missed by doc_ori (e.g. sparse tables/forms):
  // when doc_ori isn't overwhelmingly confident in 0 deg, consult textline_ori majority vote.
  if (cwFix == 0 && ocrPipe && docOriZeroScore < 0.96) {
    try {
      const cv::Mat probe = orientation::downscaleToLongSide(pageBgr, 1280);
      int sampled = 0;
      const double upFrac = ocrPipe->probeUpsideDownFraction(probe, cancel, &sampled);
      if (sampled >= 3 && upFrac >= 0.65) cwFix = 180;
    } catch (const Cancelled&) {
      throw;
    } catch (...) {
    }
  }
  if (cwFix == 90 || cwFix == 180 || cwFix == 270) {
    pageBgr = orientation::rotateMat(pageBgr, cwFix);
    return cwFix;
  }
  return 0;
}

struct RasterPageResult {
  std::vector<PageBlockItem> items;
  double pageW = 0.0;
  double pageH = 0.0;
  RectD contentBox{};
  bool hasContentBox = false;
  bool hadStandalonePageNum = false;
  std::vector<std::string> topMarginTexts;
  std::vector<std::string> botMarginTexts;
  std::vector<std::string> footnotes;
  std::string fontFamilyCjk;
  std::string fontFamilyLatin;
};

bool isCrimsonHexColor(const std::string& hex) {
  if (hex.size() != 6) return false;
  const unsigned int r = static_cast<unsigned int>(std::strtoul(hex.substr(0, 2).c_str(), nullptr, 16));
  const unsigned int g = static_cast<unsigned int>(std::strtoul(hex.substr(2, 2).c_str(), nullptr, 16));
  const unsigned int b = static_cast<unsigned int>(std::strtoul(hex.substr(4, 2).c_str(), nullptr, 16));
  return (r >= 135 && r >= g + 55 && r >= b + 55);
}

// Checks whether a small bottom-of-page line starts with a genuine footnote marker
// (e.g. "[1]", "①", "1.", "1 ", "*", "注：", "注1：") and optionally extracts its marker number.
bool parseFootnoteLeadingMarker(const std::string& raw, int* outNum, size_t* outStripBytes) {
  const std::string s = trimUtf8(raw);
  if (outNum) *outNum = 0;
  if (outStripBytes) *outStripBytes = 0;
  if (s.size() < 3) return false;

  // Unicode circled numbers ①..⑩ (U+2460..U+2469 -> E2 91 A0..A9)
  if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xE2 &&
      static_cast<unsigned char>(s[1]) == 0x91 &&
      static_cast<unsigned char>(s[2]) >= 0xA0 && static_cast<unsigned char>(s[2]) <= 0xA9) {
    if (outNum) *outNum = static_cast<int>(static_cast<unsigned char>(s[2]) - 0xA0) + 1;
    if (outStripBytes) *outStripBytes = 3;
    return true;
  }
  // Bracketed number: "[1] ..." or "(1) ..."
  if ((s[0] == '[' || s[0] == '(') && s[1] >= '1' && s[1] <= '9') {
    size_t k = 1;
    int val = 0;
    while (k < s.size() && k <= 3 && s[k] >= '0' && s[k] <= '9') {
      val = val * 10 + (s[k] - '0');
      ++k;
    }
    if (k < s.size() && ((s[0] == '[' && s[k] == ']') || (s[0] == '(' && s[k] == ')'))) {
      if (outNum) *outNum = val;
      if (outStripBytes) *outStripBytes = k + 1;
      return true;
    }
  }
  // Asterisk footnote: "* ..." or "† ..."
  if (s[0] == '*' && s.size() >= 4) {
    if (outStripBytes) *outStripBytes = 1;
    return true;
  }
  // Chinese "注：" / "注1：" / "注："
  if (s.size() >= 6 && s.compare(0, 3, "\xE6\xB3\xA8") == 0) {
    size_t k = 3;
    int val = 0;
    while (k < s.size() && s[k] >= '0' && s[k] <= '9') {
      val = val * 10 + (s[k] - '0');
      ++k;
    }
    if (k < s.size() && (s[k] == ':' || (k + 3 <= s.size() && s.compare(k, 3, "\xEF\xBC\x9A") == 0))) {
      if (outNum) *outNum = val;
      if (outStripBytes) *outStripBytes = k + (s[k] == ':' ? 1 : 3);
      return true;
    }
  }
  // Numbered footnote: "1. ..." or "1 ..." (single or two digits)
  if (s[0] >= '1' && s[0] <= '9') {
    size_t k = 0;
    int val = 0;
    while (k < s.size() && k < 2 && s[k] >= '0' && s[k] <= '9') {
      val = val * 10 + (s[k] - '0');
      ++k;
    }
    if (k < s.size() && (s[k] == '.' || s[k] == ' ')) {
      if (outNum) *outNum = val;
      if (outStripBytes) *outStripBytes = k + 1;
      return true;
    }
  }
  return false;
}

RasterPageResult processRasterPage(
    const cv::Mat& pageBgrIn, const DocConvertOptions& opt, int pageIndex, OcrPipeline* ocrPipe,
    ClsModel* docOriModel, LayoutDetModel* layoutModel,
    const std::function<FormulaRecModel*()>& getLazyFormulaModel,
    const std::function<mineru::VlmEngine*()>& getLazyVlmEngine,
    const std::function<Recognizer*()>& getLazyTableRec,
    bool preferDeepLearning, const std::atomic<bool>* cancel) {
  RasterPageResult pageRes;
  if (pageBgrIn.empty()) return pageRes;
  const double effDpi = (opt.renderDpi >= 72 && opt.renderDpi <= 600) ? opt.renderDpi : 240.0;

  // -------------------------------------------------------------------------
  // Stage 0: Verified orientation + geometric alignment (visualBgr) +
  //          illumination/noise normalization (illuBgr)
  // -------------------------------------------------------------------------
  cv::Mat visualBgr = pageBgrIn.clone();
  verifyAndCorrectPageOrientation(visualBgr, docOriModel, ocrPipe, cancel);
  neutralizeDarkScanBorders(visualBgr);

  if (preferDeepLearning && hasNeuralUnwarpModel()) {
    std::array<cv::Point2f, 4> quad;
    if (preprocess_detail::probePerspectiveQuad(visualBgr, &quad)) {
      cv::Mat unwarped;
      if (tryNeuralUnwarp(visualBgr, unwarped) && !unwarped.empty()) {
        visualBgr = std::move(unwarped);
      }
    }
  }
  visualBgr = preprocess_detail::maybeDeskew(visualBgr, nullptr);

  cv::Mat illuBgr = visualBgr.clone();
  // Erase thin-paper duplex bleed-through BEFORE illumination normalization stretches its contrast!
  illuBgr = maybeSuppressBleedThrough(illuBgr, {});
  illuBgr = preprocess_detail::maybeNormalizeScannedPage(illuBgr, nullptr);
  illuBgr = preprocess_detail::maybeDenoiseSpeckle(illuBgr, nullptr);
  illuBgr = preprocess_detail::maybeBoostFadedInk(illuBgr, nullptr);

  const int W = visualBgr.cols;
  const int H = visualBgr.rows;
  pageRes.pageW = static_cast<double>(W);
  pageRes.pageH = static_cast<double>(H);

  // -------------------------------------------------------------------------
  // Stage 1: Full 25-class PP-DocLayoutV4 detection + Cross-Class Conflict Resolution
  // -------------------------------------------------------------------------
  struct OrderedRect {
    RectD rect;
    double score = 0.0;
    int readingOrder = -1;
    std::string label;
  };
  std::vector<OrderedRect> tableRegions;
  std::vector<OrderedRect> formulaRegions;
  std::vector<OrderedRect> formulaNumberRegions;
  std::vector<OrderedRect> layoutGraphicRegions;
  std::vector<OrderedRect> semanticTextRegions;
  std::vector<OrderedRect> marginHeaderRegions;
  std::vector<OrderedRect> marginFooterRegions;
  std::vector<RectD> sealRegions;
  std::vector<RectD> strictExcludedRegions;  // header_image, footer_image, confirmed page number
  bool usedLayoutModel = false;

  // Honor user-curated interactive layout overrides (P3 GUI visual layout editor) for this page.
  std::vector<DocLayoutBox> pageOverrides;
  for (const auto& ov : opt.layoutOverrides) {
    if (ov.pageIndex == pageIndex && ov.x1 > ov.x0 + 0.005 && ov.y1 > ov.y0 + 0.005) {
      pageOverrides.push_back(ov);
    }
  }
  if (!pageOverrides.empty()) {
    usedLayoutModel = true;
    int autoOrder = 0;
    for (const auto& ov : pageOverrides) {
      const RectD r = {std::clamp(ov.x0 * W, 0.0, static_cast<double>(W)),
                       std::clamp(ov.y0 * H, 0.0, static_cast<double>(H)),
                       std::clamp(ov.x1 * W, 0.0, static_cast<double>(W)),
                       std::clamp(ov.y1 * H, 0.0, static_cast<double>(H))};
      if (r.w() < 10.0 || r.h() < 8.0) continue;
      const int ro = (ov.readingOrder >= 0) ? ov.readingOrder : autoOrder++;
      if (ov.kind == "table") {
        tableRegions.push_back({r, 1.0, ro, "table"});
      } else if (ov.kind == "formula") {
        formulaRegions.push_back({r, 1.0, ro, "display_formula"});
      } else if (ov.kind == "chart" || ov.kind == "image") {
        layoutGraphicRegions.push_back({r, 1.0, ro, ov.kind});
      } else if (ov.kind == "ignore") {
        strictExcludedRegions.push_back(r);
      } else if (ov.kind == "title") {
        semanticTextRegions.push_back({r, 1.0, ro, "paragraph_title"});
      } else {
        semanticTextRegions.push_back({r, 1.0, ro, "text"});
      }
    }
  } else if (layoutModel) {
    try {
      StageTimer lt("run_layout");
      auto regions = layoutModel->detect(illuBgr, 0.35);
      usedLayoutModel = true;
      std::vector<OrderedRect> candTables, candFormulas, candGraphics, candTexts;
      std::vector<OrderedRect> candHeaders, candFooters, candNumbers;

      for (const auto& reg : regions) {
        RectD r = {std::clamp(reg.box.x1, 0.0, static_cast<double>(W)),
                   std::clamp(reg.box.y1, 0.0, static_cast<double>(H)),
                   std::clamp(reg.box.x2, 0.0, static_cast<double>(W)),
                   std::clamp(reg.box.y2, 0.0, static_cast<double>(H))};
        if (r.w() < 12.0 || r.h() < 10.0) continue;
        OrderedRect oreg{r, reg.score, reg.readingOrder, reg.label};
        if (reg.label == "table" && reg.score >= 0.42 && r.w() >= 24.0 && r.h() >= 20.0) {
          candTables.push_back(std::move(oreg));
        } else if ((reg.label == "display_formula" || reg.label == "inline_formula") &&
                   reg.score >= 0.38) {
          candFormulas.push_back(std::move(oreg));
        } else if (reg.label == "formula_number" && reg.score >= 0.38) {
          formulaNumberRegions.push_back(std::move(oreg));
        } else if ((reg.label == "chart" || reg.label == "image") && reg.score >= 0.42) {
          if (!(r.w() > W * 0.95 && r.h() > H * 0.92)) {
            candGraphics.push_back(std::move(oreg));
          }
        } else if (reg.label == "header" && reg.score >= 0.42) {
          candHeaders.push_back(std::move(oreg));
        } else if (reg.label == "footer" && reg.score >= 0.42) {
          candFooters.push_back(std::move(oreg));
        } else if (reg.label == "number" && reg.score >= 0.45) {
          candNumbers.push_back(std::move(oreg));
        } else if (reg.label == "seal" && reg.score >= 0.45) {
          sealRegions.push_back(r);
        } else if ((reg.label == "header_image" || reg.label == "footer_image") &&
                   reg.score >= 0.50) {
          strictExcludedRegions.push_back(r);
        } else if ((reg.label == "doc_title" || reg.label == "paragraph_title" ||
                    reg.label == "figure_title" || reg.label == "text" ||
                    reg.label == "abstract" || reg.label == "content" ||
                    reg.label == "reference" || reg.label == "reference_content" ||
                    reg.label == "footnote" || reg.label == "vision_footnote" ||
                    reg.label == "aside_text" || reg.label == "algorithm" ||
                    reg.label == "vertical_text") &&
                   reg.score >= 0.38) {
          candTexts.push_back(std::move(oreg));
        }
      }

      auto nmsPush = [](std::vector<OrderedRect>& cands, std::vector<OrderedRect>& dst) {
        std::sort(cands.begin(), cands.end(),
                  [](const OrderedRect& a, const OrderedRect& b) { return a.score > b.score; });
        for (auto& kv : cands) {
          bool dup = false;
          for (const auto& ex : dst) {
            const double o1 = rectOverlapRatio(kv.rect, ex.rect);
            const double o2 = rectOverlapRatio(ex.rect, kv.rect);
            if (o1 > 0.55 || o2 > 0.55) {
              dup = true;
              break;
            }
          }
          if (!dup) dst.push_back(std::move(kv));
        }
      };

      // Cross-class table vs chart/image arbitration: never let a weaker table box eat a chart!
      std::vector<OrderedRect> filteredTables;
      for (auto& tb : candTables) {
        bool beatenByGraphic = false;
        for (const auto& gr : candGraphics) {
          if ((rectOverlapRatio(tb.rect, gr.rect) > 0.50 ||
               rectOverlapRatio(gr.rect, tb.rect) > 0.50) &&
              gr.score >= tb.score - 0.05) {
            beatenByGraphic = true;
            break;
          }
        }
        if (!beatenByGraphic) filteredTables.push_back(std::move(tb));
      }
      nmsPush(filteredTables, tableRegions);
      nmsPush(candFormulas, formulaRegions);
      nmsPush(candGraphics, layoutGraphicRegions);

      // Resolve `number` boxes: only exclude genuine top/bottom margin page numbers.
      for (const auto& nb : candNumbers) {
        const double ny = nb.rect.cy() / static_cast<double>(H);
        if ((ny < 0.11 || ny > 0.89) && nb.rect.w() < W * 0.35) {
          strictExcludedRegions.push_back(nb.rect);
          pageRes.hadStandalonePageNum = true;
        }
      }

      // Resolve `header` / `footer` conservatively: NEVER drop a large/prominent Page 1 title
      // or substantive text just because DocLayout labeled it `header`! Promote headers that
      // overlap a doc_title/paragraph_title or sit prominently at top of page with tall height.
      for (auto& hb : candHeaders) {
        bool overlapsTitle = false;
        for (const auto& tx : candTexts) {
          if ((tx.label == "doc_title" || tx.label == "paragraph_title") &&
              (rectOverlapRatio(hb.rect, tx.rect) > 0.45 ||
               rectOverlapRatio(tx.rect, hb.rect) > 0.45)) {
            overlapsTitle = true;
            break;
          }
        }
        if (overlapsTitle) continue;  // let the overlapping doc_title/paragraph_title keep it
        const double relH = hb.rect.h() / static_cast<double>(H);
        const double ny = hb.rect.cy() / static_cast<double>(H);
        // Prominent top box (>= 1.45% of page height, i.e. >= 14pt title) or below 8.5% margin
        // is a real page title/subtitle rather than a tiny 8-10pt running header.
        if (relH >= 0.0145 || ny >= 0.085) {
          OrderedRect promoted = hb;
          promoted.label = (relH >= 0.016) ? "doc_title" : "text";
          candTexts.push_back(std::move(promoted));
        } else {
          marginHeaderRegions.push_back(std::move(hb));
        }
      }
      for (auto& fb : candFooters) {
        const double ny = fb.rect.cy() / static_cast<double>(H);
        if (ny <= 0.90) {
          OrderedRect promoted = fb;
          promoted.label = "footnote";
          candTexts.push_back(std::move(promoted));
        } else {
          marginFooterRegions.push_back(std::move(fb));
        }
      }

      // Cross-class text NMS: prioritize more specific labels (doc_title > paragraph_title >
      // abstract > figure_title > reference_content > text > vision_footnote) while avoiding
      // letting a small fragment (e.g. "摘要：") suppress an enclosing abstract box.
      auto textPriority = [](const std::string& lbl) -> int {
        if (lbl == "doc_title") return 7;
        if (lbl == "abstract") return 6;
        if (lbl == "paragraph_title") return 5;
        if (lbl == "figure_title") return 4;
        if (lbl == "reference_content") return 4;
        if (lbl == "text" || lbl == "content" || lbl == "algorithm") return 3;
        if (lbl == "footnote" || lbl == "aside_text") return 2;
        if (lbl == "reference") return 1;  // prefer finer reference_content children over container
        return 1;
      };
      std::sort(candTexts.begin(), candTexts.end(),
                [&](const OrderedRect& a, const OrderedRect& b) {
                  const int pa = textPriority(a.label), pb = textPriority(b.label);
                  if (std::fabs(a.score - b.score) > 0.25) return a.score > b.score;
                  if (pa != pb) return pa > pb;
                  return a.score > b.score;
                });
      for (auto& kv : candTexts) {
        // Keep finer reference_content lines rather than enclosing `reference` container.
        if (kv.label == "reference") {
          bool hasChildren = false;
          for (const auto& other : candTexts) {
            if (other.label == "reference_content" && rectOverlapRatio(other.rect, kv.rect) > 0.50) {
              hasChildren = true;
              break;
            }
          }
          if (hasChildren) continue;
        }
        bool dup = false;
        for (const auto& ex : semanticTextRegions) {
          const double oIn = rectOverlapRatio(kv.rect, ex.rect);
          const double oEx = rectOverlapRatio(ex.rect, kv.rect);
          if (oIn > 0.60 && oEx > 0.60) {
            dup = true;
            break;
          }
          // Avoid tiny overlapping paragraph_title ("摘要：") colliding with abstract.
          if (kv.label == "paragraph_title" && ex.label == "abstract" && oIn > 0.60) {
            dup = true;
            break;
          }
        }
        if (!dup) semanticTextRegions.push_back(std::move(kv));
      }
    } catch (...) {
      usedLayoutModel = false;
      tableRegions.clear();
      formulaRegions.clear();
      formulaNumberRegions.clear();
      layoutGraphicRegions.clear();
      semanticTextRegions.clear();
      marginHeaderRegions.clear();
      marginFooterRegions.clear();
      sealRegions.clear();
      strictExcludedRegions.clear();
    }
  }

  // Safe morphological table fallback ONLY when layout model is absent, OR as a strict
  // safety net outside all detected chart/image/formula regions (requiring >= 3x3 closed grid).
  if (tableRegions.empty()) {
    cv::Mat gray, bin;
    cv::cvtColor(illuBgr, gray, cv::COLOR_BGR2GRAY);
    cv::adaptiveThreshold(~gray, bin, 255, cv::ADAPTIVE_THRESH_MEAN_C, cv::THRESH_BINARY, 15, -6);
    cv::Mat hLines = bin.clone();
    cv::Mat vLines = bin.clone();
    const int hSize = std::max(30, W / 18);
    const int vSize = std::max(30, H / 24);
    cv::Mat hKern = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hSize, 1));
    cv::Mat vKern = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, vSize));
    cv::erode(hLines, hLines, hKern);
    cv::dilate(hLines, hLines, hKern);
    cv::erode(vLines, vLines, vKern);
    cv::dilate(vLines, vLines, vKern);

    cv::Mat gridMask = hLines | vLines;
    cv::Mat joints = hLines & vLines;
    cv::Mat kClose = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(11, 11));
    cv::dilate(gridMask, gridMask, kClose);

    std::vector<std::vector<cv::Point>> contours;
    cv::findContours(gridMask, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);
    for (const auto& cnt : contours) {
      const cv::Rect rc = cv::boundingRect(cnt);
      if (rc.width < W * 0.25 || rc.height < 64) continue;
      const int minJoints = usedLayoutModel ? 9 : 6;
      if (cv::countNonZero(joints(rc)) < minJoints) continue;
      const RectD candR = {static_cast<double>(rc.x), static_cast<double>(rc.y),
                           static_cast<double>(rc.x + rc.width),
                           static_cast<double>(rc.y + rc.height)};
      bool hitsGraphicOrFormula = false;
      for (const auto& gr : layoutGraphicRegions) {
        if (rectOverlapRatio(candR, gr.rect) > 0.20 || rectOverlapRatio(gr.rect, candR) > 0.20) {
          hitsGraphicOrFormula = true;
          break;
        }
      }
      if (!hitsGraphicOrFormula) {
        for (const auto& fr : formulaRegions) {
          if (rectOverlapRatio(fr.rect, candR) > 0.30) {
            hitsGraphicOrFormula = true;
            break;
          }
        }
      }
      if (!hitsGraphicOrFormula) {
        tableRegions.push_back({candR, 0.80, -1, "table"});
      }
    }
  }

  // -------------------------------------------------------------------------
  // Stage 2: Build interference-cleaned OCR stream (ocrBgr) preserving chart/image colors
  // -------------------------------------------------------------------------
  cv::Mat ocrBgr = illuBgr.clone();
  {
    PreprocessInfo pi{};
    ocrBgr = preprocess_detail::maybeRemoveDiagonalWatermark(ocrBgr, &pi);
    ocrBgr = preprocess_detail::maybeRemoveWatermark(ocrBgr, &pi);
    ocrBgr = preprocess_detail::maybeRemoveRedStamp(ocrBgr, &pi);
    ocrBgr = preprocess_detail::maybeRemoveColoredOverlays(ocrBgr, &pi);
    {
      std::vector<RectD> protGraphics;
      protGraphics.reserve(layoutGraphicRegions.size());
      for (const auto& gr : layoutGraphicRegions) protGraphics.push_back(gr.rect);
      ocrBgr = maybeSuppressBleedThrough(ocrBgr, protGraphics);
    }
    // Clean any PP-DocLayoutV4-detected seal boxes on ocrBgr so underlying text is readable.
    for (const auto& sr : sealRegions) {
      const int sx0 = std::clamp(static_cast<int>(std::floor(sr.x0)) - 8, 0, W - 1);
      const int sy0 = std::clamp(static_cast<int>(std::floor(sr.y0)) - 8, 0, H - 1);
      const int sx1 = std::clamp(static_cast<int>(std::ceil(sr.x1)) + 8, sx0 + 1, W);
      const int sy1 = std::clamp(static_cast<int>(std::ceil(sr.y1)) + 8, sy0 + 1, H);
      cv::Rect roi(sx0, sy0, sx1 - sx0, sy1 - sy0);
      if (roi.width >= 32 && roi.height >= 32) {
        cv::Mat patch = ocrBgr(roi).clone();
        if (editor_detail::detectAndCleanChromaStamps(patch, /*probeOnly=*/false)) {
          patch.copyTo(ocrBgr(roi));
        }
      }
    }
    // Restore untouched illuBgr inside chart/image boxes so colors are never degraded.
    for (const auto& gr : layoutGraphicRegions) {
      const int gx0 = std::clamp(static_cast<int>(std::floor(gr.rect.x0)), 0, W - 1);
      const int gy0 = std::clamp(static_cast<int>(std::floor(gr.rect.y0)), 0, H - 1);
      const int gx1 = std::clamp(static_cast<int>(std::ceil(gr.rect.x1)), gx0 + 1, W);
      const int gy1 = std::clamp(static_cast<int>(std::ceil(gr.rect.y1)), gy0 + 1, H);
      illuBgr(cv::Rect(gx0, gy0, gx1 - gx0, gy1 - gy0))
          .copyTo(ocrBgr(cv::Rect(gx0, gy0, gx1 - gx0, gy1 - gy0)));
    }
  }

  // -------------------------------------------------------------------------
  // Stage 3: Table Recognition (PDF-mode runMat + Sanity Validator + Border/Fill Style)
  // -------------------------------------------------------------------------
  std::vector<RectD> confirmedTableRects;
  std::vector<RectD> confirmedTableMaskRects;  // tight unpadded rects for OCR whitening
  if (!tableRegions.empty() && getLazyTableRec) {
    Recognizer* tableRec = getLazyTableRec();
    if (tableRec) for (const OrderedRect& oreg : tableRegions) {
      const RectD& trc = oreg.rect;
      if (cancel && cancel->load()) throw Cancelled();
      const int padX = 12;
      const int padY = 12;
      int x0 = std::max(0, static_cast<int>(std::floor(trc.x0)) - padX);
      int y0 = std::max(0, static_cast<int>(std::floor(trc.y0)) - padY);
      int x1 = std::min(W, static_cast<int>(std::ceil(trc.x1)) + padX);
      int y1 = std::min(H, static_cast<int>(std::ceil(trc.y1)) + padY);
      // Clamp vertical padding away from nearby captions/headings outside `trc` so table
      // crops and OCR whitening never slice table captions (e.g. "表4：...") in half!
      for (const auto& treg : semanticTextRegions) {
        if (treg.rect.x1 <= trc.x0 || treg.rect.x0 >= trc.x1) continue;
        if (treg.rect.cy() < trc.y0 && treg.rect.y1 > static_cast<double>(y0)) {
          y0 = std::min(static_cast<int>(std::floor(trc.y0)),
                        static_cast<int>(std::ceil(treg.rect.y1)) + 1);
        } else if (treg.rect.cy() > trc.y1 && treg.rect.y0 < static_cast<double>(y1)) {
          y1 = std::max(static_cast<int>(std::ceil(trc.y1)),
                        static_cast<int>(std::floor(treg.rect.y0)) - 1);
        }
      }
      if (x1 - x0 < 32 || y1 - y0 < 24) continue;
      const RectD paddedRect = {static_cast<double>(x0), static_cast<double>(y0),
                                static_cast<double>(x1), static_cast<double>(y1)};
      cv::Mat ocrCrop = ocrBgr(cv::Rect(x0, y0, x1 - x0, y1 - y0)).clone();
      cv::Mat visCrop = visualBgr(cv::Rect(x0, y0, x1 - x0, y1 - y0));
      try {
        auto tables = tableRec->runMat(ocrCrop, nullptr, cancel, /*isPdfPage=*/true);
        bool anyAdded = false;
        for (auto& t : tables) {
          if (!isValidScannedTable(t)) continue;
          DocBlock blk;
          blk.kind = DocBlock::Kind::Table;
          TableBorderStyle bStyle = TableBorderStyle::FullGrid;
          std::string hdrFill;
          detectRasterTableStyle(visCrop, t.tableCls, t.rowPx, &bStyle, &hdrFill);
          blk.table.borderStyle = bStyle;
          blk.table.headerFillHex = std::move(hdrFill);
          blk.table.grid = std::move(t.grid);
          blk.table.spans = std::move(t.spans);
          blk.table.aligns = std::move(t.aligns);
          blk.table.colPx = std::move(t.colPx);
          blk.table.rowPx = std::move(t.rowPx);
          const double tblFrac = paddedRect.w() / std::max(1.0, static_cast<double>(W));
          blk.table.widthRatio = (tblFrac >= 0.72) ? 1.0 : std::clamp(tblFrac / 0.78, 0.58, 1.0);
          pageRes.items.push_back({paddedRect.y0, paddedRect.x0, paddedRect, std::move(blk),
                                   oreg.readingOrder});
          anyAdded = true;
        }
        if (anyAdded) {
          confirmedTableRects.push_back(trc);
          // Tight mask rect inset slightly from `trc` and clamped away from adjacent text blocks.
          RectD maskR = trc;
          for (const auto& treg : semanticTextRegions) {
            if (treg.rect.x1 <= maskR.x0 || treg.rect.x0 >= maskR.x1) continue;
            if (treg.rect.cy() < maskR.y0 && treg.rect.y1 > maskR.y0) {
              maskR.y0 = std::min(maskR.y1 - 4.0, treg.rect.y1 + 2.0);
            } else if (treg.rect.cy() > maskR.y1 && treg.rect.y0 < maskR.y1) {
              maskR.y1 = std::max(maskR.y0 + 4.0, treg.rect.y0 - 2.0);
            }
          }
          confirmedTableMaskRects.push_back(maskR);
        }
      } catch (const Cancelled&) {
        throw;
      } catch (...) {
      }
    }
  }

  // -------------------------------------------------------------------------
  // Stage 4: Graphic / Chart Regions outside confirmed tables
  // -------------------------------------------------------------------------
  std::vector<OrderedRect> graphicRegions;
  if (usedLayoutModel) {
    for (const auto& oreg : layoutGraphicRegions) {
      bool inTable = false;
      for (const auto& trc : confirmedTableRects) {
        if (rectOverlapRatio(oreg.rect, trc) > 0.30 || rectOverlapRatio(trc, oreg.rect) > 0.30) {
          inTable = true;
          break;
        }
      }
      if (!inTable) graphicRegions.push_back(oreg);
    }
  } else {
    cv::Mat hsv, satMask;
    cv::cvtColor(visualBgr, hsv, cv::COLOR_BGR2HSV);
    cv::inRange(hsv, cv::Scalar(0, 48, 40), cv::Scalar(180, 255, 245), satMask);
    for (const auto& trc : confirmedTableRects) {
      cv::Rect rc(static_cast<int>(trc.x0), static_cast<int>(trc.y0),
                  std::max(1, static_cast<int>(trc.w())),
                  std::max(1, static_cast<int>(trc.h())));
      rc &= cv::Rect(0, 0, W, H);
      if (rc.width > 0 && rc.height > 0) satMask(rc).setTo(0);
    }
    const int dilX = std::max(18, W / 28);
    const int dilY = std::max(14, H / 36);
    cv::Mat grouped;
    cv::dilate(satMask, grouped, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(dilX, dilY)));
    std::vector<std::vector<cv::Point>> contours;
    cv::findContours(grouped, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);
    std::vector<RectD> rawG;
    for (const auto& cnt : contours) {
      const cv::Rect rc = cv::boundingRect(cnt);
      if (rc.width < std::max(90, W / 7) || rc.height < std::max(70, H / 12)) continue;
      if (rc.width > W * 0.96 && rc.height > H * 0.92) continue;
      const int padX = std::max(24, static_cast<int>(rc.width * 0.14));
      const int padY = std::max(24, static_cast<int>(rc.height * 0.18));
      rawG.push_back({static_cast<double>(std::max(0, rc.x - padX)),
                      static_cast<double>(std::max(0, rc.y - padY)),
                      static_cast<double>(std::min(W, rc.x + rc.width + padX)),
                      static_cast<double>(std::min(H, rc.y + rc.height + padY))});
    }
    clusterGraphicRectsAvoidTables(rawG, 20.0, confirmedTableRects);
    for (const auto& gr : rawG) graphicRegions.push_back({gr, 1.0, -1, "chart"});
  }

  // -------------------------------------------------------------------------
  // Stage 5: High-Accuracy Multi-Worker OCR Pipeline (OcrPipeline with 2D Tiling,
  //          Low-Conf Super-Res Refinement, TextlineOri & HighAccRec Escalation)
  // -------------------------------------------------------------------------
  std::vector<TextLine> ocrLines;
  std::vector<int> detectedPageGutterMids;
  if (ocrPipe) {
    // Mask confirmed table interiors (using tight caption-safe rects) to paper-white before
    // whole-page body OCR so DBNet skips already-extracted table cells without clipping captions.
    cv::Mat ocrMasked = ocrBgr.clone();
    for (const auto& trc : confirmedTableMaskRects) {
      const int tx0 = std::clamp(static_cast<int>(std::floor(trc.x0)) + 2, 0, W);
      const int ty0 = std::clamp(static_cast<int>(std::floor(trc.y0)) + 2, 0, H);
      const int tx1 = std::clamp(static_cast<int>(std::ceil(trc.x1)) - 2, tx0, W);
      const int ty1 = std::clamp(static_cast<int>(std::ceil(trc.y1)) - 2, ty0, H);
      if (tx1 > tx0 && ty1 > ty0) {
        ocrMasked(cv::Rect(tx0, ty0, tx1 - tx0, ty1 - ty0)).setTo(cv::Scalar(255, 255, 255));
      }
    }

    OcrPipeline::RunOptions ropt;
    ropt.isPdfPage = true;
    ropt.pdfDetLimit = 1600;
    ropt.pdfRefineThresh = 0.88;
    ropt.pdfRefineMaxBoxes = 32;
    // Never auto-trigger 2D vertical-seam tiling on full-page prose: vertical tile seams
    // bisect wide text sentences and produce duplicate/chopped fragments. Single-pass DBNet
    // at limitSideLen>=1600 handles A4/Letter prose cleanly in one fast pass.
    ropt.enable2dTiling = false;
    ropt.force2dTiling = (opt.pdf.detTiling == DetTilingMode::Always);
    auto boxes = ocrPipe->run(ocrMasked, nullptr, cancel, nullptr, ropt);

    // Pixel-level vertical blank-gutter de-bridging for tight-gutter 2-/3-/4-column newspapers
    // (e.g. U.S. Federal Register / The Guardian): scan interior body height [15%..85%]
    // (excluding top masthead rules) allowing <=1.8% scan speckle and thin vertical divider rules.
    if (boxes.size() >= 16 && W >= 900 && H >= 900) {
      const int gy0 = (H * 15) / 100;
      const int gy1 = (H * 85) / 100;
      const int gSpanY = std::max(1, gy1 - gy0);
      std::vector<double> gColInk(static_cast<size_t>(W), 0.0);
      for (int x = 0; x < W; ++x) {
        int ink = 0;
        for (int y = gy0; y < gy1; y += 2) {
          const uchar* px = ocrMasked.ptr<uchar>(y) + x * 3;
          const int lum = (static_cast<int>(px[0]) + 2 * static_cast<int>(px[1]) + static_cast<int>(px[2])) >> 2;
          if (lum < 185) ++ink;
        }
        gColInk[static_cast<size_t>(x)] = static_cast<double>(ink) / static_cast<double>((gSpanY + 1) / 2);
      }
      // Treat a 1..3px vertical hairline rule flanked by white space as part of the gutter.
      std::vector<char> isGutterCol(static_cast<size_t>(W), 0);
      for (int x = W / 8; x <= W - W / 8; ++x) {
        if (gColInk[static_cast<size_t>(x)] <= 0.018) isGutterCol[static_cast<size_t>(x)] = 1;
      }
      for (int x = W / 8 + 4; x <= W - W / 8 - 4; ++x) {
        if (!isGutterCol[static_cast<size_t>(x)]) {
          bool leftW = isGutterCol[static_cast<size_t>(x - 2)] && isGutterCol[static_cast<size_t>(x - 3)];
          bool rightW = isGutterCol[static_cast<size_t>(x + 2)] && isGutterCol[static_cast<size_t>(x + 3)];
          if (leftW && rightW) isGutterCol[static_cast<size_t>(x)] = 1;
        }
      }
      struct ColGutter { int x0 = 0, x1 = 0, mid = 0; };
      std::vector<ColGutter> pageGutters;
      const int minGW = std::max(10, W / 150);
      int curS = -1;
      for (int x = W / 8; x <= W - W / 8; ++x) {
        if (isGutterCol[static_cast<size_t>(x)]) {
          if (curS < 0) curS = x;
        } else if (curS >= 0) {
          if (x - curS >= minGW) {
            pageGutters.push_back({curS, x, (curS + x) / 2});
          }
          curS = -1;
        }
      }
      if (curS >= 0 && (W - W / 8) - curS >= minGW) {
        pageGutters.push_back({curS, W - W / 8, (curS + (W - W / 8)) / 2});
      }
      // Keep only gutters with substantive active ink on both sides and outside tables/graphics.
      std::vector<ColGutter> validGutters;
      for (const auto& cg : pageGutters) {
        int lAct = 0, rAct = 0;
        for (int x = W / 20; x < cg.x0; ++x) {
          if (gColInk[static_cast<size_t>(x)] >= 0.025) ++lAct;
        }
        for (int x = cg.x1; x < W - W / 20; ++x) {
          if (gColInk[static_cast<size_t>(x)] >= 0.025) ++rAct;
        }
        if (lAct < W / 12 || rAct < W / 12) continue;
        bool inNonText = false;
        for (const auto& trc : confirmedTableRects) {
          if (cg.mid > trc.x0 && cg.mid < trc.x1 && trc.h() > H * 0.45) { inNonText = true; break; }
        }
        if (!inNonText) {
          validGutters.push_back(cg);
          detectedPageGutterMids.push_back(cg.mid);
        }
      }
      if (!validGutters.empty() && validGutters.size() <= 4) {
        struct SplitJob {
          size_t boxIdx = 0;
          std::vector<cv::Rect> segRects;
          size_t cropBase = 0;
        };
        std::vector<SplitJob> jobs;
        std::vector<cv::Mat> crops;
        for (size_t bi = 0; bi < boxes.size(); ++bi) {
          const auto& ob = boxes[bi];
          const int bx0 = std::clamp(static_cast<int>(std::floor(ob.rect.x1)), 0, W - 1);
          const int by0 = std::clamp(static_cast<int>(std::floor(ob.rect.y1)), 0, H - 1);
          const int bx1 = std::clamp(static_cast<int>(std::ceil(ob.rect.x2)), bx0 + 1, W);
          const int by1 = std::clamp(static_cast<int>(std::ceil(ob.rect.y2)), by0 + 1, H);
          if (by1 - by0 < 6 || bx1 - bx0 < 40) continue;
          // Find all valid gutters crossed by this box where the box itself is blank inside the gutter.
          std::vector<int> cutXs;
          for (const auto& cg : validGutters) {
            if (bx0 < cg.x0 - 8 && bx1 > cg.x1 + 8) {
              const int sx0 = std::max(bx0 + 6, cg.x0 - 4);
              const int sx1 = std::min(bx1 - 6, cg.x1 + 4);
              int bestRun = 0, bestMid = cg.mid, curR = -1;
              for (int x = sx0; x < sx1; ++x) {
                int ink = 0;
                for (int y = by0 + 1; y < by1 - 1; ++y) {
                  const uchar* px = ocrMasked.ptr<uchar>(y) + x * 3;
                  const int lum = (static_cast<int>(px[0]) + 2 * static_cast<int>(px[1]) + static_cast<int>(px[2])) >> 2;
                  if (lum < 195) ++ink;
                }
                if (ink <= 1) {
                  if (curR < 0) curR = x;
                } else if (curR >= 0) {
                  if (x - curR > bestRun) { bestRun = x - curR; bestMid = (curR + x) / 2; }
                  curR = -1;
                }
              }
              if (curR >= 0 && sx1 - curR > bestRun) {
                bestRun = sx1 - curR;
                bestMid = (curR + sx1) / 2;
              }
              if (bestRun >= std::max(8, (cg.x1 - cg.x0) / 3)) {
                cutXs.push_back(bestMid);
              }
            }
          }
          if (cutXs.empty()) continue;
          SplitJob job;
          job.boxIdx = bi;
          job.cropBase = crops.size();
          int segL = bx0;
          cutXs.push_back(bx1);
          for (int cxCut : cutXs) {
            const int segR = std::min(bx1, cxCut);
            if (segR - segL >= 10) {
              const int py0 = std::max(0, by0 - 2);
              const int py1 = std::min(H, by1 + 2);
              const cv::Rect rc(segL, py0, segR - segL, py1 - py0);
              job.segRects.push_back(rc);
              crops.push_back(ocrMasked(rc).clone());
            }
            segL = std::min(bx1, cxCut + 1);
          }
          if (job.segRects.size() >= 2) jobs.push_back(std::move(job));
        }
        if (!jobs.empty() && !crops.empty()) {
          try {
            auto recs = ocrPipe->recognizeCrops(crops, cancel, /*deferRelease=*/true);
            std::vector<char> replaced(boxes.size(), 0);
            std::vector<OcrBox> extraBoxes;
            for (const auto& job : jobs) {
              bool anyValid = false;
              std::vector<OcrBox> segs;
              for (size_t si = 0; si < job.segRects.size(); ++si) {
                const size_t ri = job.cropBase + si;
                if (ri >= recs.size()) continue;
                const std::string t = trimUtf8(recs[ri].first);
                if (t.empty()) continue;
                OcrBox nb;
                const cv::Rect& rc = job.segRects[si];
                nb.rect = {static_cast<double>(rc.x), static_cast<double>(rc.y),
                           static_cast<double>(rc.x + rc.width), static_cast<double>(rc.y + rc.height)};
                nb.poly = {cv::Point(rc.x, rc.y), cv::Point(rc.x + rc.width, rc.y),
                           cv::Point(rc.x + rc.width, rc.y + rc.height), cv::Point(rc.x, rc.y + rc.height)};
                nb.text = t;
                nb.score = recs[ri].second;
                segs.push_back(std::move(nb));
                anyValid = true;
              }
              if (anyValid && segs.size() >= 2) {
                replaced[job.boxIdx] = 1;
                for (auto& sb : segs) extraBoxes.push_back(std::move(sb));
              }
            }
            if (!extraBoxes.empty()) {
              std::vector<OcrBox> rebuilt;
              rebuilt.reserve(boxes.size() + extraBoxes.size());
              for (size_t bi = 0; bi < boxes.size(); ++bi) {
                if (!replaced[bi]) rebuilt.push_back(std::move(boxes[bi]));
              }
              for (auto& eb : extraBoxes) rebuilt.push_back(std::move(eb));
              boxes = std::move(rebuilt);
            }
          } catch (const Cancelled&) {
            throw;
          } catch (...) {
          }
        }
      }
    }

    auto isDiagonalWatermarkBox = [&](const OcrBox& ob, const RectD& rb) -> bool {
      if (ob.poly.size() < 4) return false;
      const double dx01 = static_cast<double>(ob.poly[1].x - ob.poly[0].x);
      const double dy01 = static_cast<double>(ob.poly[1].y - ob.poly[0].y);
      const double dx12 = static_cast<double>(ob.poly[2].x - ob.poly[1].x);
      const double dy12 = static_cast<double>(ob.poly[2].y - ob.poly[1].y);
      const double len01 = std::hypot(dx01, dy01);
      const double len12 = std::hypot(dx12, dy12);
      const double longDx = (len01 >= len12) ? dx01 : dx12;
      const double longDy = (len01 >= len12) ? dy01 : dy12;
      const double minEdge = std::min(len01, len12);
      const double maxEdge = std::max(len01, len12);
      if (maxEdge < 20.0 || maxEdge < minEdge * 1.15) return false;
      double deg = std::fabs(std::atan2(longDy, longDx) * (180.0 / 3.14159265358979323846));
      if (deg > 90.0) deg = 180.0 - deg;
      if (deg < 16.0 || deg > 74.0) return false;
      // On an already-deskewed scanned page, diagonal text that is oversized or low-contrast
      // on the original visual image is background watermark residue (not real document prose).
      if (minEdge >= 36.0) return true;
      const int x0 = std::clamp(static_cast<int>(std::floor(rb.x0)), 0, W - 1);
      const int y0 = std::clamp(static_cast<int>(std::floor(rb.y0)), 0, H - 1);
      const int x1 = std::clamp(static_cast<int>(std::ceil(rb.x1)), x0 + 1, W);
      const int y1 = std::clamp(static_cast<int>(std::ceil(rb.y1)), y0 + 1, H);
      cv::Mat g;
      cv::cvtColor(visualBgr(cv::Rect(x0, y0, x1 - x0, y1 - y0)), g, cv::COLOR_BGR2GRAY);
      std::vector<uchar> v(g.datastart, g.dataend);
      if (v.size() >= 16) {
        const size_t i05 = (v.size() * 5) / 100;
        const size_t i90 = (v.size() * 90) / 100;
        std::nth_element(v.begin(), v.begin() + static_cast<ptrdiff_t>(i90), v.end());
        const int p90 = v[i90];
        std::nth_element(v.begin(), v.begin() + static_cast<ptrdiff_t>(i05),
                         v.begin() + static_cast<ptrdiff_t>(i90));
        const int p05 = v[i05];
        if (p90 >= 190 && (p05 >= 110 || (p90 - p05) <= 135)) return true;
      }
      return false;
    };

    auto isRedSealText = [&](const RectD& rb, const std::string& hexCol) -> bool {
      bool inSeal = false;
      for (const auto& sr : sealRegions) {
        if (rectOverlapRatio(rb, sr) > 0.50) {
          inSeal = true;
          break;
        }
      }
      if (!inSeal) return false;
      if (hexCol.size() == 6) {
        const unsigned int r = static_cast<unsigned int>(std::strtoul(hexCol.substr(0, 2).c_str(), nullptr, 16));
        const unsigned int g = static_cast<unsigned int>(std::strtoul(hexCol.substr(2, 2).c_str(), nullptr, 16));
        const unsigned int b = static_cast<unsigned int>(std::strtoul(hexCol.substr(4, 2).c_str(), nullptr, 16));
        if (r >= g + 26 && r >= b + 26) return true;
      }
      // Also check dominant red pixel ratio inside the seal box on original visualBgr.
      const int x0 = std::clamp(static_cast<int>(std::floor(rb.x0)), 0, W - 1);
      const int y0 = std::clamp(static_cast<int>(std::floor(rb.y0)), 0, H - 1);
      const int x1 = std::clamp(static_cast<int>(std::ceil(rb.x1)), x0 + 1, W);
      const int y1 = std::clamp(static_cast<int>(std::ceil(rb.y1)), y0 + 1, H);
      int redInk = 0, darkNeutral = 0;
      for (int y = y0; y < y1; ++y) {
        const uchar* p = visualBgr.ptr<uchar>(y);
        for (int x = x0; x < x1; ++x) {
          const int b = p[3 * x], g = p[3 * x + 1], r = p[3 * x + 2];
          if (r >= g + 30 && r >= b + 30 && std::min({r, g, b}) < 215) ++redInk;
          else if (std::max({r, g, b}) < 115 && std::max({r, g, b}) - std::min({r, g, b}) < 25) ++darkNeutral;
        }
      }
      return redInk >= 20 && redInk > darkNeutral * 2;
    };

    ocrLines.reserve(boxes.size());
    for (auto& ob : boxes) {
      std::string txt = correctScannedOcrText(trimUtf8(ob.text));
      TR_LOG_DEBUG("docx", "ocr box (%.0f,%.0f,%.0f,%.0f) sc=%.3f txt=[%s]",
                   ob.rect.x1, ob.rect.y1, ob.rect.x2, ob.rect.y2, ob.score, txt.c_str());
      if (txt.empty() || ob.score < 0.35) continue;
      const RectD rb = {std::clamp(ob.rect.x1, 0.0, static_cast<double>(W)),
                        std::clamp(ob.rect.y1, 0.0, static_cast<double>(H)),
                        std::clamp(ob.rect.x2, 0.0, static_cast<double>(W)),
                        std::clamp(ob.rect.y2, 0.0, static_cast<double>(H))};
      if (rb.w() < 3.0 || rb.h() < 5.0) continue;
      if (isDiagonalWatermarkBox(ob, rb)) continue;
      bool skip = false;
      for (const auto& trc : confirmedTableRects) {
        if (rectOverlapRatio(rb, trc) > 0.35) {
          skip = true;
          break;
        }
      }
      if (!skip) {
        for (const auto& ex : strictExcludedRegions) {
          if (rectOverlapRatio(rb, ex) > 0.50) {
            skip = true;
            break;
          }
        }
      }
      if (skip) continue;

      TextLine tl;
      tl.box = rb;
      tl.fontSize = std::clamp(rb.h() * 72.0 / effDpi, 8.0, 26.0);
      tl.ocrScore = ob.score;
      tl.text = std::move(txt);
      bool underSeal = false;
      for (const auto& sr : sealRegions) {
        if (rectOverlapRatio(rb, sr) > 0.15) { underSeal = true; break; }
      }
      analyzeTextLineVisuals(ocrBgr, underSeal ? ocrBgr : visualBgr, effDpi, tl);
      if (isRedSealText(rb, tl.hexColor)) continue;
      ocrLines.push_back(std::move(tl));
    }

    // P0: VLM degraded text-block rescue (for blurry/faded/low-confidence scanned blocks).
    if (opt.vlmMode != DocVlmMode::Off && getLazyVlmEngine && !semanticTextRegions.empty()) {
      const double scoreThresh = (opt.vlmMode == DocVlmMode::Always) ? 0.88 : 0.68;
      const int maxRescues = (opt.vlmMode == DocVlmMode::Always) ? 8 : 1;
      int rescued = 0;
      for (const auto& treg : semanticTextRegions) {
        if (rescued >= maxRescues) break;
        if (cancel && cancel->load()) throw Cancelled();
        if (treg.label == "footnote" || treg.label == "vision_footnote") continue;
        if (treg.rect.w() < 60.0 || treg.rect.h() < 20.0) continue;
        if (opt.vlmMode == DocVlmMode::Auto && treg.rect.area() > 650000.0) continue;
        bool hitsNonText = false;
        for (const auto& trc : confirmedTableRects) {
          if (rectOverlapRatio(treg.rect, trc) > 0.25) { hitsNonText = true; break; }
        }
        if (!hitsNonText) {
          for (const auto& fr : formulaRegions) {
            if (rectOverlapRatio(fr.rect, treg.rect) > 0.25) { hitsNonText = true; break; }
          }
        }
        if (!hitsNonText) {
          for (const auto& gr : graphicRegions) {
            if (rectOverlapRatio(treg.rect, gr.rect) > 0.25) { hitsNonText = true; break; }
          }
        }
        if (hitsNonText) continue;

        std::vector<size_t> ovIdx;
        double scoreSum = 0.0;
        for (size_t oi = 0; oi < ocrLines.size(); ++oi) {
          if (rectOverlapRatio(ocrLines[oi].box, treg.rect) > 0.50) {
            ovIdx.push_back(oi);
            scoreSum += ocrLines[oi].ocrScore;
          }
        }
        if (ovIdx.empty()) continue;
        const double meanScore = scoreSum / static_cast<double>(ovIdx.size());
        if (meanScore >= scoreThresh) continue;

        mineru::VlmEngine* vlm = getLazyVlmEngine();
        if (!vlm) break;
        const int rx0 = std::clamp(static_cast<int>(std::floor(treg.rect.x0)) - 6, 0, W - 1);
        const int ry0 = std::clamp(static_cast<int>(std::floor(treg.rect.y0)) - 6, 0, H - 1);
        const int rx1 = std::clamp(static_cast<int>(std::ceil(treg.rect.x1)) + 6, rx0 + 1, W);
        const int ry1 = std::clamp(static_cast<int>(std::ceil(treg.rect.y1)) + 6, ry0 + 1, H);
        cv::Mat crop = ocrBgr(cv::Rect(rx0, ry0, rx1 - rx0, ry1 - ry0)).clone();
        std::string vlmTxt;
        if (!vlm->recognizeTextBlock(crop, vlmTxt, cancel)) continue;
        std::vector<std::string> vLines;
        size_t p = 0;
        while (p <= vlmTxt.size()) {
          const size_t nl = vlmTxt.find('\n', p);
          std::string seg = correctScannedOcrText(
              trimUtf8(nl == std::string::npos ? vlmTxt.substr(p) : vlmTxt.substr(p, nl - p)));
          if (!seg.empty()) vLines.push_back(std::move(seg));
          if (nl == std::string::npos) break;
          p = nl + 1;
        }
        if (vLines.empty()) continue;
        ++rescued;

        // Preserve averaged visual metrics from the replaced OCR lines.
        double avgFs = 10.5;
        bool anySerif = false;
        std::string hexCol;
        if (!ovIdx.empty()) {
          double fsSum = 0.0;
          for (size_t oi : ovIdx) {
            fsSum += ocrLines[oi].fontSize;
            if (ocrLines[oi].serifStyle) anySerif = true;
            if (hexCol.empty() && !ocrLines[oi].hexColor.empty()) hexCol = ocrLines[oi].hexColor;
          }
          avgFs = fsSum / static_cast<double>(ovIdx.size());
        }
        std::vector<char> dropMask(ocrLines.size(), 0);
        for (size_t oi : ovIdx) dropMask[oi] = 1;
        std::vector<TextLine> kept;
        kept.reserve(ocrLines.size() + vLines.size());
        for (size_t oi = 0; oi < ocrLines.size(); ++oi) {
          if (!dropMask[oi]) kept.push_back(std::move(ocrLines[oi]));
        }
        const double sliceH = treg.rect.h() / static_cast<double>(vLines.size());
        for (size_t li = 0; li < vLines.size(); ++li) {
          TextLine tl;
          tl.box = {treg.rect.x0, treg.rect.y0 + sliceH * static_cast<double>(li),
                    treg.rect.x1, treg.rect.y0 + sliceH * static_cast<double>(li + 1)};
          tl.fontSize = avgFs;
          tl.ocrScore = 0.95;
          tl.serifStyle = anySerif;
          tl.hexColor = hexCol;
          tl.semanticLabel = treg.label;
          tl.readingOrder = treg.readingOrder;
          tl.text = std::move(vLines[li]);
          analyzeTextLineVisuals(ocrBgr, visualBgr, effDpi, tl);
          kept.push_back(std::move(tl));
        }
        ocrLines = std::move(kept);
      }
    }
  }

  // -------------------------------------------------------------------------
  // Stage 6: Neural Formula Recognition (Display OMML + Inline OMML Stitching!)
  // -------------------------------------------------------------------------
  std::vector<RectD> consumedFormulaRects;
  std::vector<TextLine> inlineFormulaLines;
  // Prioritize display_formula before inline_formula and cap per-page FormulaNet calls so
  // dense technical standards with 40+ tiny inline variables never stall on CPU.
  std::stable_sort(formulaRegions.begin(), formulaRegions.end(),
                   [](const OrderedRect& a, const OrderedRect& b) {
                     const bool aDisp = (a.label != "inline_formula");
                     const bool bDisp = (b.label != "inline_formula");
                     if (aDisp != bDisp) return aDisp > bDisp;
                     return a.score > b.score;
                   });
  int autoVlmFormulaBudget = (opt.vlmMode == DocVlmMode::Always) ? 32 : 2;
  int inlineFormulaCount = 0;
  int displayFormulaCount = 0;
  int formulaTimeouts = 0;
  constexpr double kFormulaPageBudgetSec = 36.0;
  const auto formulaStageStart = std::chrono::steady_clock::now();
  for (const OrderedRect& freg : formulaRegions) {
    if (cancel && cancel->load()) throw Cancelled();
    const double fElapsed = std::chrono::duration<double>(
                                std::chrono::steady_clock::now() - formulaStageStart)
                                .count();
    if (fElapsed >= kFormulaPageBudgetSec) {
      TR_LOG_WARN("docx",
                  "formula_stage budget reached (%.1fs >= %.1fs, disp=%d, inl=%d, timeouts=%d); "
                  "preserving remaining formulas via OCR/fallback",
                  fElapsed, kFormulaPageBudgetSec, displayFormulaCount, inlineFormulaCount,
                  formulaTimeouts);
      break;
    }
    const RectD& fr = freg.rect;
    bool inTable = false;
    for (const auto& trc : confirmedTableRects) {
      if (rectOverlapRatio(fr, trc) > 0.35) {
        inTable = true;
        break;
      }
    }
    if (inTable) continue;

    // Guard against PP-DocLayoutV4 false-positive `inline_formula` detections on ordinary
    // titles or plain code/parameter strings (e.g. "/Rotate = 270)" inside a page heading),
    // which otherwise trigger a 60s FormulaNet decoder loop and emit a spurious image.
    const bool isInline = (freg.label == "inline_formula");
    if (isInline && inlineFormulaCount >= 8) continue;
    if (!isInline && displayFormulaCount >= 24) continue;
    if (inlineFormulaCount + displayFormulaCount >= 28) continue;
    // Skip oversized non-formula diagrams (e.g. wide multi-line chemical schematics) that push
    // FormulaNet into a 512-token CPU decoder loop without producing valid OMML.
    if (!isInline && fr.h() > H * 0.22 && fr.w() > W * 0.55) continue;
    bool coveredByOcr = false;
    if (isInline) {
      bool insideHeading = false;
      for (const auto& treg : semanticTextRegions) {
        if ((treg.label == "doc_title" || treg.label == "paragraph_title" ||
             treg.label == "figure_title") &&
            rectOverlapRatio(fr, treg.rect) > 0.45) {
          insideHeading = true;
          break;
        }
      }
      if (insideHeading) continue;

      bool coveredByCleanPlainText = false;
      for (size_t oi = 0; oi < ocrLines.size(); ++oi) {
        const auto& tl = ocrLines[oi];
        if (rectOverlapRatio(fr, tl.box) > 0.55 || rectOverlapRatio(tl.box, fr) > 0.55) {
          coveredByOcr = true;
          // If OCR already read clean text containing CJK or a 4+ letter English word (like
          // "Rotate", "CropBox", "PDF") inside a single-line box, OR read a compact single-line
          // inline expression with high confidence (>= 0.88), keep the clean OCR text.
          if (tl.ocrScore >= 0.88 && fr.h() <= std::max(28.0, effDpi * 0.21) &&
              tl.box.h() < fr.h() * 1.8) {
            coveredByCleanPlainText = true;
            break;
          }
          int alphaRun = 0, maxAlphaRun = 0;
          bool hasCjk = false;
          for (size_t k = 0; k < tl.text.size(); ++k) {
            const unsigned char c = static_cast<unsigned char>(tl.text[k]);
            if (c >= 0xE0) {
              hasCjk = true;
              alphaRun = 0;
            } else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
              ++alphaRun;
              maxAlphaRun = std::max(maxAlphaRun, alphaRun);
            } else {
              alphaRun = 0;
            }
          }
          if ((hasCjk || maxAlphaRun >= 4) && tl.box.h() < fr.h() * 1.8) {
            coveredByCleanPlainText = true;
            break;
          }
        }
      }
      if (coveredByCleanPlainText) continue;
    }
    if (isInline) ++inlineFormulaCount;
    else ++displayFormulaCount;

    const int pad = 4;
    const int x0 = std::clamp(static_cast<int>(std::floor(fr.x0)) - pad, 0, W - 1);
    const int y0 = std::clamp(static_cast<int>(std::floor(fr.y0)) - pad, 0, H - 1);
    const int x1 = std::clamp(static_cast<int>(std::ceil(fr.x1)) + pad, x0 + 1, W);
    const int y1 = std::clamp(static_cast<int>(std::ceil(fr.y1)) + pad, y0 + 1, H);
    if (x1 - x0 < 12 || y1 - y0 < 10) continue;
    cv::Mat crop = ocrBgr(cv::Rect(x0, y0, x1 - x0, y1 - y0)).clone();

    std::string latex;
    bool formulaSuspicious = false;
    auto tryVlmFormula = [&]() -> bool {
      if (opt.vlmMode == DocVlmMode::Off || !getLazyVlmEngine) return false;
      mineru::VlmEngine* vlm = getLazyVlmEngine();
      if (!vlm) return false;
      std::string vlmRaw;
      if (vlm->recognizeFormula(crop, vlmRaw, cancel)) {
        bool vlmSusp = false;
        std::string cleaned = sanitizeFormulaLatex(vlmRaw, &vlmSusp);
        if (!cleaned.empty()) {
          latex = std::move(cleaned);
          formulaSuspicious = vlmSusp;
          return true;
        }
      }
      return false;
    };

    if (opt.vlmMode == DocVlmMode::Always) {
      tryVlmFormula();
    }
    if (latex.empty() && getLazyFormulaModel) {
      if (FormulaRecModel* formulaModel = getLazyFormulaModel()) {
        const double curElapsed = std::chrono::duration<double>(
                                      std::chrono::steady_clock::now() - formulaStageStart)
                                      .count();
        const int remMs = static_cast<int>(std::floor((kFormulaPageBudgetSec - curElapsed) * 1000.0));
        if (remMs >= 2000) {
          const int perFormulaTimeoutMs = std::clamp(remMs, 2500, 12000);
          bool didTimeout = false;
          try {
            StageTimer ft("run_formula");
            std::string rawLatex =
                formulaModel->recognize(crop, cancel, perFormulaTimeoutMs, &didTimeout);
            if (didTimeout) {
              ++formulaTimeouts;
              TR_LOG_WARN("docx",
                          "formula_timeout (%dms) on crop %dx%d (disp=%d, inl=%d); falling back",
                          perFormulaTimeoutMs, crop.cols, crop.rows, displayFormulaCount,
                          inlineFormulaCount);
            } else {
              latex = sanitizeFormulaLatex(rawLatex, &formulaSuspicious);
            }
          } catch (const Cancelled&) {
            throw;
          } catch (...) {
            latex.clear();
          }
        }
      }
    }
    if (opt.vlmMode == DocVlmMode::Auto && (latex.empty() || formulaSuspicious) &&
        autoVlmFormulaBudget > 0) {
      --autoVlmFormulaBudget;
      tryVlmFormula();
    }

    // If an inline_formula failed/hallucinated and OCR already covers it, keep OCR text
    // instead of breaking the line with a bogus display-equation fallback image.
    if (isInline && latex.empty() && coveredByOcr) continue;

    // Check if this formula sits inline on the same vertical row as adjacent OCR text lines.
    if (isInline && !latex.empty()) {
      bool hasSiblingTextOnLine = false;
      for (const auto& tl : ocrLines) {
        if (rectOverlapRatio(tl.box, fr) > 0.45) continue;
        const double dy = std::fabs(tl.box.cy() - fr.cy());
        if (dy <= std::max(fr.h(), tl.box.h()) * 0.75) {
          hasSiblingTextOnLine = true;
          break;
        }
      }
      if (hasSiblingTextOnLine) {
        TextLine fl;
        fl.box = fr;
        fl.fontSize = std::clamp(fr.h() * 72.0 / effDpi, 8.5, 16.0);
        fl.text = latex;
        fl.readingOrder = freg.readingOrder;
        fl.runs.push_back({latex, fl.fontSize, false, false, false, "", /*isFormula=*/true});
        inlineFormulaLines.push_back(std::move(fl));
        consumedFormulaRects.push_back(fr);
        continue;
      }
    }

    // Capture any companion right-margin equation number (e.g. "(1)") for display formulas.
    if (!latex.empty()) {
      for (const auto& fnum : formulaNumberRegions) {
        if (std::fabs(fnum.rect.cy() - fr.cy()) <= std::max(fr.h(), fnum.rect.h()) * 0.85 &&
            fnum.rect.x0 >= fr.x1 - 8.0) {
          for (const auto& tl : ocrLines) {
            if (rectOverlapRatio(tl.box, fnum.rect) > 0.45 && !tl.text.empty()) {
              std::string numTxt = trimUtf8(tl.text);
              if (!numTxt.empty() && numTxt.front() == '(' && numTxt.back() == ')') {
                numTxt = numTxt.substr(1, numTxt.size() - 2);
              }
              if (!numTxt.empty() && countCodepoints(numTxt) <= 10) {
                latex += " \\tag{" + numTxt + "}";
              }
              consumedFormulaRects.push_back(fnum.rect);
              break;
            }
          }
          break;
        }
      }
    }

    const double widthIn = std::clamp((fr.w() / static_cast<double>(W)) * 6.0, 0.8, 5.8);
    const double heightIn = std::clamp(
        widthIn * (static_cast<double>(crop.rows) / std::max(1.0, static_cast<double>(crop.cols))),
        0.3, 2.5);
    DocBlock blk;
    blk.kind = DocBlock::Kind::Formula;
    blk.formula.latex = std::move(latex);
    blk.formula.display = true;
    blk.formula.widthIn = widthIn;
    blk.formula.heightIn = heightIn;
    encodeMatToPng(visualBgr(cv::Rect(x0, y0, x1 - x0, y1 - y0)), blk.formula.fallbackPng);
    pageRes.items.push_back({fr.y0, fr.x0, fr, std::move(blk), freg.readingOrder});
    consumedFormulaRects.push_back(fr);
  }

  // -------------------------------------------------------------------------
  // Stage 6.5: Shaded Hero Banners & Callout Cards (e.g. colored title bar + side logo)
  // -------------------------------------------------------------------------
  std::vector<char> bannerConsumedOcr(ocrLines.size(), 0);
  std::vector<char> bannerConsumedGraphic(graphicRegions.size(), 0);
  {
    std::vector<RectD> gRects;
    std::vector<std::string> gLabels;
    gRects.reserve(graphicRegions.size());
    gLabels.reserve(graphicRegions.size());
    for (const auto& gr : graphicRegions) {
      gRects.push_back(gr.rect);
      gLabels.push_back(gr.label);
    }
    detectShadedBannerCards(visualBgr, confirmedTableRects, gRects, gLabels, ocrLines, effDpi,
                            pageRes.items, bannerConsumedOcr, bannerConsumedGraphic);
  }

  // -------------------------------------------------------------------------
  // Stage 7: Graphic & Raster Chart Reconstruction (Normalized to PDF-Point Scale!)
  // -------------------------------------------------------------------------
  const double pxToPt = 72.0 / effDpi;
  std::vector<RectD> consumedGraphicRects;
  for (size_t gi = 0; gi < graphicRegions.size(); ++gi) {
    if (bannerConsumedGraphic[gi]) continue;
    const OrderedRect& oreg = graphicRegions[gi];
    RectD gr = oreg.rect;
    // Slightly pad `chart` bounds so tight PP-DocLayoutV4 boxes don't clip axis ticks/legends,
    // without encroaching onto tables or non-chart semantic headings/captions.
    if (oreg.label == "chart") {
      RectD padded = {std::max(0.0, gr.x0 - 24.0), std::max(0.0, gr.y0 - 20.0),
                      std::min(static_cast<double>(W), gr.x1 + 20.0),
                      std::min(static_cast<double>(H), gr.y1 + 24.0)};
      auto clampAway = [&](const RectD& obs) {
        if (!rectsOverlap(padded, obs, 0.0)) return;
        if (obs.y1 <= gr.y0 + 4.0) padded.y0 = std::max(padded.y0, obs.y1 + 1.0);
        else if (obs.y0 >= gr.y1 - 4.0) padded.y1 = std::min(padded.y1, obs.y0 - 1.0);
        else if (obs.x1 <= gr.x0 + 4.0) padded.x0 = std::max(padded.x0, obs.x1 + 1.0);
        else if (obs.x0 >= gr.x1 - 4.0) padded.x1 = std::min(padded.x1, obs.x0 - 1.0);
      };
      for (const auto& trc : confirmedTableRects) clampAway(trc);
      for (const auto& treg : semanticTextRegions) {
        if (treg.label == "figure_title" || treg.label == "paragraph_title" ||
            treg.label == "doc_title" || treg.label == "text") {
          clampAway(treg.rect);
        }
      }
      if (padded.w() >= gr.w() * 0.85 && padded.h() >= gr.h() * 0.85) gr = padded;
    }

    const int x0 = std::clamp(static_cast<int>(std::floor(gr.x0)), 0, W - 1);
    const int y0 = std::clamp(static_cast<int>(std::floor(gr.y0)), 0, H - 1);
    const int x1 = std::clamp(static_cast<int>(std::ceil(gr.x1)), x0 + 1, W);
    const int y1 = std::clamp(static_cast<int>(std::ceil(gr.y1)), y0 + 1, H);
    cv::Mat crop = visualBgr(cv::Rect(x0, y0, x1 - x0, y1 - y0));
    const double widthIn = std::clamp((gr.w() / static_cast<double>(W)) * 6.2, 1.8, 6.1);
    double heightIn =
        widthIn * (static_cast<double>(crop.rows) / std::max(1.0, static_cast<double>(crop.cols)));
    heightIn = std::clamp(heightIn, 1.0, 5.2);

    if (opt.tryEditableCharts && (oreg.label == "chart" || !usedLayoutModel)) {
      std::vector<TextLine> regionLabels;
      for (const auto& tl : ocrLines) {
        if (rectOverlapRatio(tl.box, gr) > 0.45) regionLabels.push_back(tl);
      }
      // Run a fast local OCR pass on the chart crop when whole-page OCR missed small axis ticks.
      if (regionLabels.size() < 8 && ocrPipe && crop.cols >= 80 && crop.rows >= 60) {
        try {
          OcrPipeline::RunOptions cropt;
          cropt.isPdfPage = true;
          cropt.pdfDetLimit = 1280;
          cropt.enable2dTiling = false;
          auto cboxes = ocrPipe->run(crop, nullptr, cancel, nullptr, cropt);
          if (cboxes.size() > regionLabels.size()) {
            regionLabels.clear();
            for (const auto& ob : cboxes) {
              const std::string t = trimUtf8(ob.text);
              if (t.empty() || ob.score < 0.35) continue;
              TextLine tl;
              tl.box = {gr.x0 + ob.rect.x1, gr.y0 + ob.rect.y1,
                        gr.x0 + ob.rect.x2, gr.y0 + ob.rect.y2};
              tl.fontSize = std::clamp((ob.rect.y2 - ob.rect.y1) * pxToPt, 7.0, 20.0);
              tl.text = t;
              regionLabels.push_back(std::move(tl));
            }
          }
        } catch (const Cancelled&) {
          throw;
        } catch (...) {
        }
      }

      // Convert chart region and labels to PDF-point coordinates so every geometric tolerance
      // inside tryExtractEditableChart (swatch size, axis distance, legend matching) is exact!
      const RectD grPt = {gr.x0 * pxToPt, gr.y0 * pxToPt, gr.x1 * pxToPt, gr.y1 * pxToPt};
      std::vector<TextLine> labelsPt;
      labelsPt.reserve(regionLabels.size());
      for (const auto& tl : regionLabels) {
        TextLine lp = tl;
        lp.box = {tl.box.x0 * pxToPt, tl.box.y0 * pxToPt, tl.box.x1 * pxToPt, tl.box.y1 * pxToPt};
        labelsPt.push_back(std::move(lp));
      }
      const bool hasAxes = detectRasterChartAxes(crop);
      DocChart ch = tryExtractEditableChart(grPt, labelsPt, {}, crop, widthIn, heightIn, hasAxes);
      if (ch.confidence < 0.55 && oreg.label == "chart" &&
          opt.vlmMode != DocVlmMode::Off && getLazyVlmEngine) {
        if (mineru::VlmEngine* vlm = getLazyVlmEngine()) {
          DocChart vlmCh;
          vlmCh.widthIn = widthIn;
          vlmCh.heightIn = heightIn;
          if (vlm->extractChart(crop, vlmCh, cancel) && vlmCh.confidence >= 0.55) {
            ch = std::move(vlmCh);
          }
        }
      }
      if (ch.confidence >= 0.55) {
        DocBlock blk;
        blk.kind = DocBlock::Kind::Chart;
        blk.chart = std::move(ch);
        pageRes.items.push_back({gr.y0, gr.x0, gr, std::move(blk), oreg.readingOrder});
        consumedGraphicRects.push_back(gr);
        continue;
      }
    }

    DocBlock blk;
    blk.kind = DocBlock::Kind::Image;
    encodeMatToPng(crop, blk.image.pngBytes);
    blk.image.pixelW = crop.cols;
    blk.image.pixelH = crop.rows;
    blk.image.widthIn = widthIn;
    blk.image.heightIn = heightIn;
    pageRes.items.push_back({gr.y0, gr.x0, gr, std::move(blk), oreg.readingOrder});
    consumedGraphicRects.push_back(gr);
  }

  // -------------------------------------------------------------------------
  // Stage 8: Pixel Typography Calibration + Column-Aware Semantic Paragraph Assembly
  // -------------------------------------------------------------------------
  std::vector<RectD> blockedForRules;
  for (const auto& r : confirmedTableRects) blockedForRules.push_back(r);
  for (const auto& r : consumedGraphicRects) blockedForRules.push_back(r);
  const auto dividerRules = detectPageHorizontalRules(visualBgr, blockedForRules);

  std::vector<TextLine> bodyLines;
  for (size_t oi = 0; oi < ocrLines.size(); ++oi) {
    if (bannerConsumedOcr[oi]) continue;
    auto& tl = ocrLines[oi];
    if (isStandalonePageNumberLine(tl, static_cast<double>(W), static_cast<double>(H))) {
      pageRes.hadStandalonePageNum = true;
      continue;
    }
    bool covered = false;
    for (const auto& fr : consumedFormulaRects) {
      if (rectOverlapRatio(tl.box, fr) > 0.45) {
        covered = true;
        break;
      }
    }
    if (!covered) {
      for (const auto& gr : consumedGraphicRects) {
        if (rectOverlapRatio(tl.box, gr) > 0.45) {
          covered = true;
          break;
        }
      }
    }
    if (covered) continue;

    // Track margin header/footer text for multi-page running-header/footer promotion.
    bool isMarginHdr = false, isMarginFtr = false;
    for (const auto& mh : marginHeaderRegions) {
      if (rectOverlapRatio(tl.box, mh.rect) > 0.50) {
        isMarginHdr = true;
        break;
      }
    }
    for (const auto& mf : marginFooterRegions) {
      if (rectOverlapRatio(tl.box, mf.rect) > 0.50) {
        isMarginFtr = true;
        break;
      }
    }
    if (isMarginHdr) {
      pageRes.topMarginTexts.push_back(tl.text);
      continue;
    }
    if (isMarginFtr) {
      pageRes.botMarginTexts.push_back(tl.text);
      continue;
    }

    // Attach best semantic hint & readingOrder from PP-DocLayoutV4.
    double bestOv = 0.40;
    for (const auto& treg : semanticTextRegions) {
      const double ov = rectOverlapRatio(tl.box, treg.rect);
      if (ov > bestOv) {
        bestOv = ov;
        tl.semanticLabel = treg.label;
        tl.readingOrder = treg.readingOrder;
      }
    }
    bodyLines.push_back(std::move(tl));
  }
  for (auto& fl : inlineFormulaLines) bodyLines.push_back(std::move(fl));

  if (!bodyLines.empty()) {
    // Page-wide character-weighted body font size & relative stroke-width bold calibration.
    std::vector<double> wFs;
    wFs.reserve(bodyLines.size() * 4);
    for (const auto& l : bodyLines) {
      const size_t wt = std::clamp<size_t>(countCodepoints(l.text), 1, 24);
      for (size_t w = 0; w < wt; ++w) wFs.push_back(l.fontSize);
    }
    std::sort(wFs.begin(), wFs.end());
    const double pageBodyFs = wFs[wFs.size() / 2];

    // P2: Promote genuine bottom-of-page footnotes out of bodyLines into native Word footnotes.
    {
      std::vector<TextLine> fnLines;
      std::vector<TextLine> nonFnLines;
      nonFnLines.reserve(bodyLines.size());
      for (auto& l : bodyLines) {
        const bool isDocLayoutFn =
            ((l.semanticLabel == "footnote" || l.semanticLabel == "vision_footnote") &&
             l.box.cy() > H * 0.72 && l.fontSize <= pageBodyFs * 0.96);
        int fnNum = 0;
        size_t fnStrip = 0;
        const bool isBottomMarkerFn =
            (l.box.cy() > H * 0.76 && l.fontSize <= pageBodyFs * 0.90 &&
             parseFootnoteLeadingMarker(l.text, &fnNum, &fnStrip));
        if (isDocLayoutFn || isBottomMarkerFn) {
          fnLines.push_back(std::move(l));
        } else {
          nonFnLines.push_back(std::move(l));
        }
      }
      if (!fnLines.empty()) {
        std::sort(fnLines.begin(), fnLines.end(), [](const TextLine& a, const TextLine& b) {
          if (std::fabs(a.box.y0 - b.box.y0) > 4.0) return a.box.y0 < b.box.y0;
          return a.box.x0 < b.box.x0;
        });
        for (const auto& fl : fnLines) {
          int dummyNum = 0;
          size_t dummyStrip = 0;
          const bool startsNew =
              pageRes.footnotes.empty() || parseFootnoteLeadingMarker(fl.text, &dummyNum, &dummyStrip);
          if (startsNew) {
            pageRes.footnotes.push_back(fl.text);
          } else {
            pageRes.footnotes.back() += " ";
            pageRes.footnotes.back() += fl.text;
          }
        }
      }
      bodyLines = std::move(nonFnLines);
    }

    // P1: Page font-family classification (Songti/Times serif vs YaHei/Calibri sans) &
    //     GB/T 9704 red-header official document detection (红头文件).
    size_t serifVotes = 0, totalFontVotes = 0;
    bool hasTopRedTitle = false;
    for (const auto& l : bodyLines) {
      const size_t cp = countCodepoints(l.text);
      if (cp >= 4) {
        totalFontVotes += cp;
        if (l.serifStyle) serifVotes += cp;
      }
      if (l.box.cy() < H * 0.28 && isCrimsonHexColor(l.hexColor) &&
          (l.fontSize >= pageBodyFs * 1.15 || l.semanticLabel == "doc_title")) {
        hasTopRedTitle = true;
      }
    }
    bool hasTopRedRule = false;
    for (const auto& dr : dividerRules) {
      if (dr.y < H * 0.34 && isCrimsonHexColor(dr.hexColor)) {
        hasTopRedRule = true;
        break;
      }
    }
    const bool isRedHeaderDoc = (hasTopRedTitle && hasTopRedRule) ||
                                (hasTopRedTitle && hasTopRedRule == false &&
                                 [&]() {
                                   for (const auto& l : bodyLines) {
                                     if (l.box.cy() < H * 0.26 && isCrimsonHexColor(l.hexColor) &&
                                         l.fontSize >= pageBodyFs * 1.45) {
                                       return true;
                                     }
                                   }
                                   return false;
                                 }());
    std::string pageFontCjk = "Microsoft YaHei";
    std::string pageFontLatin = "Calibri";
    if (isRedHeaderDoc) {
      pageFontCjk = "FangSong";
      pageFontLatin = "Times New Roman";
    } else if (totalFontVotes >= 16 && serifVotes * 10 >= totalFontVotes * 4) {
      pageFontCjk = "SimSun";
      pageFontLatin = "Times New Roman";
    }
    pageRes.fontFamilyCjk = pageFontCjk;
    pageRes.fontFamilyLatin = pageFontLatin;

    std::vector<double> bodyStrokes, bodyFills;
    for (const auto& l : bodyLines) {
      if (l.relStroke > 0.0 && std::fabs(l.fontSize - pageBodyFs) <= pageBodyFs * 0.22 &&
          l.semanticLabel != "doc_title" && l.semanticLabel != "paragraph_title") {
        bodyStrokes.push_back(l.relStroke);
        bodyFills.push_back(l.inkFill);
      }
    }
    if (bodyStrokes.size() >= 3) {
      std::sort(bodyStrokes.begin(), bodyStrokes.end());
      std::sort(bodyFills.begin(), bodyFills.end());
      const double medStroke = bodyStrokes[bodyStrokes.size() / 2];
      const double medFill = bodyFills[bodyFills.size() / 2];
      int boldBodyCnt = 0, totalBodyCnt = 0;
      for (const auto& l : bodyLines) {
        if (std::fabs(l.fontSize - pageBodyFs) <= pageBodyFs * 0.22) {
          ++totalBodyCnt;
          if (l.relStroke >= medStroke * 1.24 && l.inkFill >= medFill * 1.12) ++boldBodyCnt;
        }
      }
      const double strokeMult = (totalBodyCnt >= 5 && boldBodyCnt * 10 >= totalBodyCnt * 6) ? 1.38 : 1.24;
      for (auto& l : bodyLines) {
        if (l.relStroke > 0.0 && l.relStroke >= medStroke * strokeMult &&
            l.inkFill >= medFill * 1.10) {
          l.bold = true;
        }
      }
    }

    // Page-wide median vertical line gap between horizontally overlapping consecutive lines.
    std::vector<TextLine> ySorted = bodyLines;
    std::sort(ySorted.begin(), ySorted.end(), [](const TextLine& a, const TextLine& b) {
      if (std::fabs(a.box.y0 - b.box.y0) > 4.0) return a.box.y0 < b.box.y0;
      return a.box.x0 < b.box.x0;
    });
    std::vector<double> gaps;
    for (size_t k = 1; k < ySorted.size(); ++k) {
      const double g = ySorted[k].box.y0 - ySorted[k - 1].box.y1;
      const double lh = std::max(10.0, ySorted[k - 1].box.h());
      if (g >= -lh * 0.15 && g <= lh * 2.2 &&
          ySorted[k].box.x0 < ySorted[k - 1].box.x1 && ySorted[k].box.x1 > ySorted[k - 1].box.x0) {
        gaps.push_back(std::max(0.0, g));
      }
    }
    double pageMedGap = std::max(6.0, (pageBodyFs * effDpi / 72.0) * 0.50);
    if (!gaps.empty()) {
      std::sort(gaps.begin(), gaps.end());
      pageMedGap = std::clamp(gaps[gaps.size() / 2], 3.0, pageMedGap * 2.4);
    }
    const double bodyPx = std::max(8.0, pageBodyFs * effDpi / 72.0);
    const double pageLineMult =
        std::clamp(std::round(((bodyPx + pageMedGap) / bodyPx) * 20.0) / 20.0, 1.15, 1.75);

    // Segment bodyLines into horizontal bands around full-span / standalone centered headers
    // and wide obstacles, then apply recursive N-column XY-cut (supporting 2-, 3-, and 4-column
    // newspapers/magazines) while strictly guarding TOC right-margin page numbers from splitting.
    auto isShortTocPageNum = [](const std::string& raw) -> bool {
      const std::string s = trimUtf8(raw);
      if (s.empty() || s.size() > 6) return false;
      int digits = 0;
      for (char ch : s) {
        if (ch >= '0' && ch <= '9') { ++digits; continue; }
        if (ch == 'i' || ch == 'v' || ch == 'x' || ch == 'I' || ch == 'V' || ch == 'X' ||
            ch == '-' || ch == '.') continue;
        return false;
      }
      return digits >= 1 || s.size() <= 4;
    };
    // Helper to detect a real vertical blank whitespace column gutter inside a DBNet-bridged
    // line box on tight-gutter 3-/4-column newspapers (e.g. Federal Register / The Guardian).
    auto findLinePixelGap = [&](const RectD& box, double targetX, double* outGapX) -> bool {
      if (ocrBgr.empty()) return false;
      const int y0 = std::clamp(static_cast<int>(std::floor(box.y0)) + 2, 0, H - 1);
      const int y1 = std::clamp(static_cast<int>(std::ceil(box.y1)) - 2, y0 + 1, H);
      const int sx0 = std::clamp(static_cast<int>(std::floor(targetX)) - 28,
                                 static_cast<int>(std::floor(box.x0)) + 16, W - 1);
      const int sx1 = std::clamp(static_cast<int>(std::ceil(targetX)) + 28,
                                 sx0, static_cast<int>(std::ceil(box.x1)) - 16);
      if (sx1 - sx0 < 8 || y1 - y0 < 6) return false;
      int bestRun = 0, bestCenter = -1, curStart = -1;
      for (int x = sx0; x < sx1; ++x) {
        int ink = 0;
        for (int y = y0; y < y1; ++y) {
          const uchar* px = ocrBgr.ptr<uchar>(y) + x * 3;
          const int lum = (static_cast<int>(px[0]) + 2 * static_cast<int>(px[1]) + static_cast<int>(px[2])) >> 2;
          if (lum < 195) ++ink;
        }
        if (ink <= 1) {
          if (curStart < 0) curStart = x;
        } else if (curStart >= 0) {
          const int run = x - curStart;
          if (run > bestRun) { bestRun = run; bestCenter = (curStart + x) / 2; }
          curStart = -1;
        }
      }
      if (curStart >= 0 && sx1 - curStart > bestRun) {
        bestRun = sx1 - curStart;
        bestCenter = (curStart + sx1) / 2;
      }
      const int minGapPx = std::max(7, static_cast<int>(std::round(box.h() * 0.36)));
      if (bestRun >= minGapPx && bestCenter > 0) {
        if (outGapX) *outGapX = static_cast<double>(bestCenter);
        return true;
      }
      return false;
    };
    auto isFullSpanLine = [&](const TextLine& l, size_t idx) -> bool {
      // Never treat a multi-column body line bridging a confirmed pixel column gutter
      // (with verified blank whitespace inside the gutter) as a full-span heading barrier!
      bool crossesGutterWithSolidInk = false;
      for (int gMid : detectedPageGutterMids) {
        if (l.box.x0 < static_cast<double>(gMid) - 10.0 &&
            l.box.x1 > static_cast<double>(gMid) + 10.0) {
          if (l.box.cy() > H * 0.10 && l.box.cy() < H * 0.94 &&
              findLinePixelGap(l.box, static_cast<double>(gMid), nullptr)) {
            return false;
          }
          crossesGutterWithSolidInk = true;
        }
      }
      // Top masthead / bottom footer line with solid continuous text crossing a confirmed
      // multi-column gutter (e.g. "Federal Register/Vol. 89..." with right peer "2024/Notices"):
      // MUST be treated as a full-span barrier so it never contaminates the multi-column body!
      if (crossesGutterWithSolidInk && (l.box.cy() <= H * 0.14 || l.box.cy() >= H * 0.88)) {
        return true;
      }
      const double w = l.box.w();
      if (w >= W * 0.50 && l.box.x0 < W * 0.45 && l.box.x1 > W * 0.55) return true;
      // On 3+ column pages (detected via >=2 vertical pixel gutters), middle-column body lines
      // naturally cross [0.45W..0.55W] with narrow width (<0.48W); never treat them as full-span!
      if (detectedPageGutterMids.size() >= 2 && w < W * 0.48) return false;
      // Standalone centered title / author line crossing page center with zero horizontal peers.
      if (l.box.x0 < W * 0.45 && l.box.x1 > W * 0.55) {
        const double lh = std::max(10.0, l.box.h());
        for (size_t k = 0; k < ySorted.size(); ++k) {
          if (k == idx) continue;
          const auto& b = ySorted[k];
          if (std::fabs(b.box.cy() - l.box.cy()) <= std::max(lh, b.box.h()) * 0.9 &&
              (b.box.x1 <= l.box.x0 + 4.0 || b.box.x0 >= l.box.x1 - 4.0)) {
            return false;
          }
        }
        return true;
      }
      return false;
    };

    std::function<void(std::vector<TextLine>&, double, double, int)> flushColSlice =
        [&](std::vector<TextLine>& slice, double sX0, double sX1, int depth) {
          if (slice.empty()) return;
          const double sW = std::max(1.0, sX1 - sX0);
          double bestSplit = -1.0;
          double bestScore = -1.0;
          bool bestHasCrossings = false;
          if (depth < 4 && slice.size() >= 4 && sW >= W * 0.32) {
            std::vector<double> edges;
            edges.reserve(slice.size() * 2 + detectedPageGutterMids.size() * 2);
            for (const auto& l : slice) {
              edges.push_back(l.box.x0);
              edges.push_back(l.box.x1);
            }
            for (int gMid : detectedPageGutterMids) {
              edges.push_back(static_cast<double>(gMid) - 1.0);
              edges.push_back(static_cast<double>(gMid) + 1.0);
            }
            std::sort(edges.begin(), edges.end());
            const double minMid = sX0 + sW * 0.16;
            const double maxMid = sX1 - sW * 0.16;
            for (size_t i = 0; i + 1 < edges.size(); ++i) {
              if (edges[i + 1] - edges[i] < 1.0) continue;
              const double mid = 0.5 * (edges[i] + edges[i + 1]);
              if (mid < minMid || mid > maxMid) continue;
              int crossCnt = 0;
              int lCnt = 0, rCnt = 0, rPageNumCnt = 0;
              double maxL = -1e18, minR = 1e18;
              for (const auto& l : slice) {
                if (l.box.x0 < mid - 2.0 && l.box.x1 > mid + 2.0) {
                  ++crossCnt;
                } else if (l.box.cx() < mid) {
                  ++lCnt;
                  maxL = std::max(maxL, l.box.x1);
                } else {
                  ++rCnt;
                  minR = std::min(minR, l.box.x0);
                  if (isShortTocPageNum(l.text)) ++rPageNumCnt;
                }
              }
              if (rPageNumCnt * 4 >= std::max(1, rCnt) * 3) continue;
              const double g = minR - maxL;
              // Tight-gutter 3-/4-column newspapers (e.g. 27px printed gutter minus ~14px DBNet
              // unclip expansion) can have 4..13px box gaps across 10+ cleanly aligned column lines.
              const double denseMinGutter =
                  (lCnt >= 5 && rCnt >= 5) ? std::max(3.0, W * 0.002) : std::max(14.0, W * 0.014);
              const bool cleanSplit = (crossCnt == 0 && lCnt >= 2 && rCnt >= 2 &&
                                       g >= denseMinGutter);
              const bool softNewspaperSplit =
                  (crossCnt >= 1 && lCnt >= 5 && rCnt >= 5 &&
                   crossCnt * 10 <= (lCnt + rCnt) && g >= 0.0);
              if (cleanSplit || softNewspaperSplit) {
                const double sc = g + (cleanSplit ? 1000.0 : 0.0) - static_cast<double>(crossCnt) * 20.0;
                if (sc > bestScore) {
                  bestScore = sc;
                  bestSplit = mid;
                  bestHasCrossings = !cleanSplit;
                }
              }
            }
          }
          if (bestSplit > 0.0 && bestHasCrossings) {
            // Check if all crossing lines sit strictly ABOVE or strictly BELOW the multi-column
            // body (e.g. a newspaper masthead or section header spanning across columns).
            // If so, peel those top/bottom spanning lines off instead of aborting the split!
            double bodyMinY = 1e18, bodyMaxY = -1e18;
            std::vector<size_t> crossIdxs;
            for (size_t i = 0; i < slice.size(); ++i) {
              const auto& l = slice[i];
              if (l.box.x0 < bestSplit - 2.0 && l.box.x1 > bestSplit + 2.0) {
                crossIdxs.push_back(i);
              } else {
                bodyMinY = std::min(bodyMinY, l.box.y0);
                bodyMaxY = std::max(bodyMaxY, l.box.y1);
              }
            }
            bool allOutsideBody = !crossIdxs.empty() && crossIdxs.size() <= 4;
            for (size_t ci : crossIdxs) {
              const auto& l = slice[ci];
              if (!(l.box.y1 <= bodyMinY + 6.0 || l.box.y0 >= bodyMaxY - 6.0)) {
                allOutsideBody = false;
                break;
              }
            }
            if (allOutsideBody) {
              std::vector<TextLine> topSpan, midBody, botSpan;
              for (auto& l : slice) {
                if (l.box.y1 <= bodyMinY + 6.0) topSpan.push_back(std::move(l));
                else if (l.box.y0 >= bodyMaxY - 6.0) botSpan.push_back(std::move(l));
                else midBody.push_back(std::move(l));
              }
              slice.clear();
              if (!topSpan.empty()) {
                buildScannedParagraphBlocks(std::move(topSpan), sX0, sX1, static_cast<double>(W),
                                            static_cast<double>(H), pageBodyFs, pageMedGap, effDpi,
                                            visualBgr, opt.nativeLists, pageLineMult, pageFontCjk,
                                            pageFontLatin, isRedHeaderDoc, dividerRules,
                                            pageRes.items);
              }
              if (!midBody.empty()) flushColSlice(midBody, sX0, sX1, depth);
              if (!botSpan.empty()) {
                buildScannedParagraphBlocks(std::move(botSpan), sX0, sX1, static_cast<double>(W),
                                            static_cast<double>(H), pageBodyFs, pageMedGap, effDpi,
                                            visualBgr, opt.nativeLists, pageLineMult, pageFontCjk,
                                            pageFontLatin, isRedHeaderDoc, dividerRules,
                                            pageRes.items);
              }
              return;
            }
            int crossTotal = 0, gapVerified = 0;
            for (const auto& l : slice) {
              if (l.box.x0 < bestSplit - 2.0 && l.box.x1 > bestSplit + 2.0) {
                ++crossTotal;
                double gx = 0.0;
                if (findLinePixelGap(l.box, bestSplit, &gx)) ++gapVerified;
              }
            }
            if (crossTotal > 0 && gapVerified * 2 < crossTotal) {
              bestSplit = -1.0;
            }
          }
          if (bestSplit > 0.0) {
            std::vector<TextLine> leftLines, rightLines;
            std::vector<cv::Mat> splitCrops;
            struct PendingSplit {
              TextLine orig;
              RectD lBox, rBox;
              size_t cropIdxL = 0, cropIdxR = 0;
            };
            std::vector<PendingSplit> pending;
            for (auto& l : slice) {
              if (l.box.x0 < bestSplit - 2.0 && l.box.x1 > bestSplit + 2.0) {
                double gx = bestSplit;
                if (ocrPipe && findLinePixelGap(l.box, bestSplit, &gx)) {
                  const int ly0 = std::clamp(static_cast<int>(std::floor(l.box.y0)) - 2, 0, H - 1);
                  const int ly1 = std::clamp(static_cast<int>(std::ceil(l.box.y1)) + 2, ly0 + 1, H);
                  const int lx0 = std::clamp(static_cast<int>(std::floor(l.box.x0)) - 2, 0, W - 1);
                  const int lx1 = std::clamp(static_cast<int>(std::floor(gx)) - 1, lx0 + 1, W);
                  const int rx0 = std::clamp(static_cast<int>(std::ceil(gx)) + 1, 0, W - 1);
                  const int rx1 = std::clamp(static_cast<int>(std::ceil(l.box.x1)) + 2, rx0 + 1, W);
                  if (lx1 - lx0 >= 10 && rx1 - rx0 >= 10) {
                    PendingSplit ps;
                    ps.orig = std::move(l);
                    ps.lBox = {static_cast<double>(lx0), ps.orig.box.y0, static_cast<double>(lx1), ps.orig.box.y1};
                    ps.rBox = {static_cast<double>(rx0), ps.orig.box.y0, static_cast<double>(rx1), ps.orig.box.y1};
                    ps.cropIdxL = splitCrops.size();
                    splitCrops.push_back(ocrBgr(cv::Rect(lx0, ly0, lx1 - lx0, ly1 - ly0)).clone());
                    ps.cropIdxR = splitCrops.size();
                    splitCrops.push_back(ocrBgr(cv::Rect(rx0, ly0, rx1 - rx0, ly1 - ly0)).clone());
                    pending.push_back(std::move(ps));
                    continue;
                  }
                }
              }
              if (l.box.cx() < bestSplit) leftLines.push_back(std::move(l));
              else rightLines.push_back(std::move(l));
            }
            if (!pending.empty() && ocrPipe) {
              try {
                auto recs = ocrPipe->recognizeCrops(splitCrops, cancel, /*deferRelease=*/true);
                for (auto& ps : pending) {
                  std::string lt = (ps.cropIdxL < recs.size()) ? correctScannedOcrText(trimUtf8(recs[ps.cropIdxL].first)) : "";
                  std::string rt = (ps.cropIdxR < recs.size()) ? correctScannedOcrText(trimUtf8(recs[ps.cropIdxR].first)) : "";
                  if (!lt.empty() && !rt.empty()) {
                    TextLine nl = ps.orig;
                    nl.box = ps.lBox;
                    nl.text = std::move(lt);
                    nl.runs.clear();
                    TextLine nr = ps.orig;
                    nr.box = ps.rBox;
                    nr.text = std::move(rt);
                    nr.runs.clear();
                    leftLines.push_back(std::move(nl));
                    rightLines.push_back(std::move(nr));
                  } else {
                    if (ps.orig.box.cx() < bestSplit) leftLines.push_back(std::move(ps.orig));
                    else rightLines.push_back(std::move(ps.orig));
                  }
                }
              } catch (const Cancelled&) {
                throw;
              } catch (...) {
                for (auto& ps : pending) {
                  if (ps.orig.box.cx() < bestSplit) leftLines.push_back(std::move(ps.orig));
                  else rightLines.push_back(std::move(ps.orig));
                }
              }
            }
            slice.clear();
            flushColSlice(leftLines, sX0, bestSplit, depth + 1);
            flushColSlice(rightLines, bestSplit, sX1, depth + 1);
          } else {
            buildScannedParagraphBlocks(std::move(slice), sX0, sX1, static_cast<double>(W),
                                        static_cast<double>(H), pageBodyFs, pageMedGap, effDpi,
                                        visualBgr, opt.nativeLists, pageLineMult, pageFontCjk,
                                        pageFontLatin, isRedHeaderDoc, dividerRules, pageRes.items);
            slice.clear();
          }
        };
    auto flushLineBand = [&](std::vector<TextLine>& band) {
      flushColSlice(band, 0.0, static_cast<double>(W), 0);
    };

    // Collect vertical intervals of full-width non-text obstacles (wide tables/graphics/formulas)
    // so text above and below a wide table never merges across the table.
    std::vector<double> fullSpanBarriers;
    for (const auto& it : pageRes.items) {
      if (it.box.w() >= W * 0.52 && it.box.x0 < W * 0.44 && it.box.x1 > W * 0.56) {
        fullSpanBarriers.push_back(it.box.cy());
      }
    }
    std::sort(fullSpanBarriers.begin(), fullSpanBarriers.end());
    size_t barrierIdx = 0;

    auto hasHorizontalPeer = [&](size_t idx) -> bool {
      const auto& a = ySorted[idx];
      if (isShortTocPageNum(a.text)) return false;
      const double ah = std::max(10.0, a.box.h());
      for (size_t k = 0; k < ySorted.size(); ++k) {
        if (k == idx) continue;
        const auto& b = ySorted[k];
        if (isShortTocPageNum(b.text)) continue;
        if (std::fabs(b.box.cy() - a.box.cy()) > std::max(ah, b.box.h()) * 0.9) continue;
        const double peerGap = std::max(5.0, W * 0.004);
        if (b.box.x0 >= a.box.x1 + peerGap || a.box.x0 >= b.box.x1 + peerGap) {
          return true;
        }
      }
      return false;
    };
    auto hasRuleBetween = [&](double yTop, double yBot, double xMin, double xMax) -> bool {
      for (const auto& dr : dividerRules) {
        if (dr.y > yTop - 2.0 && dr.y < yBot + 2.0 && dr.x0 < xMax && dr.x1 > xMin) return true;
      }
      return false;
    };

    bool pageHasTwoColPairs = false;
    {
      int pairCnt = 0;
      for (size_t li = 0; li < ySorted.size(); ++li) {
        if (!isFullSpanLine(ySorted[li], li) && hasHorizontalPeer(li)) ++pairCnt;
      }
      pageHasTwoColPairs = (pairCnt >= 4);
    }

    std::vector<TextLine> curBand;
    bool curBandIsFullSpan = false;
    for (size_t li = 0; li < ySorted.size(); ++li) {
      auto& l = ySorted[li];
      while (barrierIdx < fullSpanBarriers.size() && l.box.y0 > fullSpanBarriers[barrierIdx]) {
        flushLineBand(curBand);
        curBandIsFullSpan = false;
        ++barrierIdx;
      }
      if (!pageHasTwoColPairs) {
        curBand.push_back(std::move(l));
        continue;
      }
      if (isFullSpanLine(l, li)) {
        if (!curBand.empty() && !curBandIsFullSpan) {
          flushLineBand(curBand);
        }
        curBand.push_back(std::move(l));
        curBandIsFullSpan = true;
      } else {
        if (!curBand.empty() && curBandIsFullSpan) {
          const auto& prev = curBand.back();
          const double gap = l.box.y0 - prev.box.y1;
          const double lh = std::max(10.0, prev.box.h());
          const bool isTitleOrList =
              (l.semanticLabel == "doc_title" || l.semanticLabel == "paragraph_title" ||
               startsWithSectionPrefix(l.text) || startsWithListMarker(l.text));
          const bool sameLeft = std::fabs(l.box.x0 - prev.box.x0) <= lh * 3.0;
          const bool tightGap = (gap >= -lh * 0.3 && gap <= std::max(lh * 1.15, pageMedGap * 1.45));
          const bool noRule = !hasRuleBetween(prev.box.y1, l.box.y0,
                                              std::min(prev.box.x0, l.box.x0),
                                              std::max(prev.box.x1, l.box.x1));
          const bool prevNotDone = !endsWithSentencePunct(prev.text) || sameLeft;
          if (!isTitleOrList && sameLeft && tightGap && noRule && prevNotDone &&
              !hasHorizontalPeer(li)) {
            curBand.push_back(std::move(l));
            // A short trailing tail line closes that full-width paragraph: flush immediately
            // so any subsequent two-column section starts a clean narrow band!
            flushLineBand(curBand);
            curBandIsFullSpan = false;
            continue;
          }
          flushLineBand(curBand);
          curBandIsFullSpan = false;
        }
        curBand.push_back(std::move(l));
      }
    }
    flushLineBand(curBand);
  }

  // Record overall content bounding box on this page for automatic Word margin inference.
  for (const auto& it : pageRes.items) {
    if (it.box.w() <= 0.0 || it.box.h() <= 0.0) continue;
    if (!pageRes.hasContentBox) {
      pageRes.contentBox = it.box;
      pageRes.hasContentBox = true;
    } else {
      pageRes.contentBox = rectUnion(pageRes.contentBox, it.box);
    }
  }
  return pageRes;
}

// Attempts to merge a continuation table at the start of the next page into the trailing
// table of the previous page (deduplicating repeated column headers via pdf_merge_detail).
bool tryMergeDocTablesAcrossPages(DocTable& prevTbl, const DocTable& nextTbl, bool stripNoise) {
  if (prevTbl.grid.empty() || nextTbl.grid.empty()) return false;
  PdfPageTable acc;
  acc.grid = prevTbl.grid;
  acc.spans = prevTbl.spans;
  acc.colPx = prevTbl.colPx;
  acc.rowPx = prevTbl.rowPx;
  pdf_merge_detail::ensureRectangular(&acc);

  PdfPageTable cand;
  cand.grid = nextTbl.grid;
  cand.spans = nextTbl.spans;
  cand.colPx = nextTbl.colPx;
  cand.rowPx = nextTbl.rowPx;
  pdf_merge_detail::ensureRectangular(&cand);

  if (acc.grid.empty() || cand.grid.empty()) return false;
  const size_t accCols = acc.grid[0].size();
  const size_t candCols = cand.grid[0].size();
  if (accCols < 2 || candCols < 2) return false;
  if (accCols != candCols) {
    if (!pdf_merge_detail::alignMinorColumnDrift(acc.grid, &cand)) return false;
  }

  if (stripNoise) pdf_merge_detail::stripTrailingNoiseRows(&acc);

  // Deduplicate ONLY genuine repeated header rows of `acc` (row 0, plus row 1 when row 0 is a
  // multi-row header span or single-cell title banner) — never match `cand` data rows against
  // `acc` data rows (which could drop sequential numbered rows like EQ-013/EQ-014 matching EQ-001).
  int accHeaderRows = 1;
  if (acc.grid.size() >= 2) {
    int r0Filled = 0;
    for (const auto& c : acc.grid[0]) {
      if (!trimUtf8(c).empty()) ++r0Filled;
    }
    bool r0HasMultiRowSpan = false;
    if (!acc.spans.empty()) {
      for (const auto& sp : acc.spans[0]) {
        if (sp.rowspan > 1) {
          r0HasMultiRowSpan = true;
          break;
        }
      }
    }
    if (r0Filled <= 1 || r0HasMultiRowSpan) accHeaderRows = 2;
  }

  int startRow = 0;
  const int candRows = static_cast<int>(cand.grid.size());
  if (stripNoise) {
    while (startRow < candRows && pdf_merge_detail::isPageNoiseRow(cand.grid[static_cast<size_t>(startRow)])) {
      ++startRow;
    }
  }
  int skippedHeaders = 0;
  while (startRow < candRows && skippedHeaders < accHeaderRows) {
    const auto& cr = cand.grid[static_cast<size_t>(startRow)];
    bool matched = false;
    for (int ar = 0; ar < accHeaderRows && ar < static_cast<int>(acc.grid.size()); ++ar) {
      if (pdf_merge_detail::rowsMatchAsHeader(acc.grid[static_cast<size_t>(ar)], cr)) {
        matched = true;
        break;
      }
    }
    if (!matched) break;
    ++startRow;
    ++skippedHeaders;
  }

  // Require either a repeated header match OR identical column count with non-empty data rows.
  if (skippedHeaders == 0 && accCols != candCols) return false;
  if (startRow >= candRows) return false;

  // Reject merging two unrelated tables that have completely different column headers!
  if (skippedHeaders == 0 && pdf_merge_detail::looksLikeHeaderRow(cand.grid[static_cast<size_t>(startRow)])) {
    bool headerMatches = false;
    for (int ar = 0; ar < accHeaderRows && ar < static_cast<int>(acc.grid.size()); ++ar) {
      if (pdf_merge_detail::rowsMatchAsHeader(acc.grid[static_cast<size_t>(ar)],
                                              cand.grid[static_cast<size_t>(startRow)])) {
        headerMatches = true;
        break;
      }
    }
    if (!headerMatches) return false;
  }

  pdf_merge_detail::appendRowsToTable(&acc, cand, startRow, static_cast<int>(cand.grid.size()));
  prevTbl.grid = std::move(acc.grid);
  prevTbl.spans = std::move(acc.spans);
  prevTbl.colPx = std::move(acc.colPx);
  prevTbl.rowPx = std::move(acc.rowPx);
  prevTbl.aligns.clear();
  return true;
}

}  // namespace

DocWriteStats convertDocumentToDocx(const std::string& inputPath, const std::string& outDocxPath,
                                    const ModelDirs& dirs, const DocConvertOptions& opt,
                                    const ProgressFn& progress,
                                    const std::atomic<bool>* cancel,
                                    const Recognizer::ProvisionFn& provision) {
  auto report = [&](int pct, const std::wstring& msg) {
    if (progress) progress(pct, msg);
  };
  auto checkCancel = [&]() {
    if (cancel && cancel->load()) throw Cancelled();
  };

  const int baseRenderDpi = (opt.renderDpi >= 72 && opt.renderDpi <= 600) ? opt.renderDpi : 200;
  // For scanned / OCR PDF pages, upgrade default 200 DPI to 240 DPI (A4 -> ~1984x2806 px) for
  // crisp small CJK glyphs, subscripts, formulas, and chart axis ticks while fitting cleanly
  // into single-pass high-res DBNet (limitSideLen=1600) without vertical-seam tiling.
  const int scannedRenderDpi =
      (baseRenderDpi >= 180 && baseRenderDpi < 240) ? 240 : baseRenderDpi;
  DocConvertOptions effOpt = opt;
  effOpt.renderDpi = baseRenderDpi;

  RichDocument doc;
  std::unique_ptr<OcrPipeline> ocrPipeline;
  std::unique_ptr<ClsModel> docOriModel;
  std::unique_ptr<LayoutDetModel> layoutModel;
  std::unique_ptr<FormulaRecModel> formulaModel;
  bool formulaInitAttempted = false;
  std::unique_ptr<mineru::VlmEngine> vlmChartEngine;
  bool vlmChartInitAttempted = false;
  std::unique_ptr<Recognizer> tableRec;
  bool tableRecInitAttempted = false;
  bool rasterModelsInit = false;
  EngineOptions cachedAuxOpt;
  std::string cachedHighAccRec;

  auto resolveOptSub = [&](const std::string& explicitDir, const char* defSub,
                           bool requireYml = false) -> std::string {
    if (!explicitDir.empty()) return explicitDir;
    if (!dirs.preferDeepLearning || dirs.modelsRoot.empty()) return {};
    std::string p = dirs.modelsRoot;
    if (!p.empty() && p.back() != '/' && p.back() != '\\') p.push_back('/');
    p += defSub;
    const DWORD attr = GetFileAttributesW((widenUtf8(p) + L"\\model.onnx").c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) return {};
    if (requireYml) {
      const DWORD yAttr = GetFileAttributesW((widenUtf8(p) + L"\\inference.yml").c_str());
      if (yAttr == INVALID_FILE_ATTRIBUTES || (yAttr & FILE_ATTRIBUTE_DIRECTORY) != 0) return {};
    }
    return p;
  };

  auto ensureOptModel = [&](const std::string& modelDir) -> bool {
    if (modelDir.empty()) return false;
    if (!provision) return true;
    std::string perr;
    if (!provision(modelDir, perr)) {
      checkCancel();
      return false;
    }
    checkCancel();
    return true;
  };

  auto getLazyFormulaModel = [&]() -> FormulaRecModel* {
    if (formulaInitAttempted) return formulaModel.get();
    formulaInitAttempted = true;
    const std::string effFormulaDir = dirs.formulaRec;
    if (!effFormulaDir.empty() && ensureOptModel(effFormulaDir)) {
      try {
        StageTimer lt("load_formula");
        EngineOptions formulaOpt = cachedAuxOpt;
        formulaOpt.threads = std::max(2, detectHardwareProfile().perfCores);
        formulaModel = std::make_unique<FormulaRecModel>(effFormulaDir, formulaOpt);
      } catch (const std::exception& e) {
        TR_LOG_WARN("docx", "optional formulaRec model load failed: %s", e.what());
      } catch (...) {
      }
    }
    return formulaModel.get();
  };

  auto getLazyTableRec = [&]() -> Recognizer* {
    if (tableRecInitAttempted) return tableRec.get();
    tableRecInitAttempted = true;
    if (!dirs.det.empty() || dirs.useTencentOcr || dirs.useCloudOcr ||
        isMinerUVlmAlgorithm(dirs.tableAlgorithm)) {
      ModelDirs tableDirs = dirs;
      tableDirs.cleanup = ImageCleanupConfig{};
      // Pages are already oriented and layout-segmented by processRasterPage: skip nested
      // docOri / layoutDet reloads inside table crops (faster & avoids double-cropping).
      tableDirs.docOri.clear();
      tableDirs.layoutDet.clear();
      tableDirs.enhance.autoOrient = false;
      // Avoid 120s CPU-only VLM table escalation inside --doc unless user explicitly opted in
      // (--doc-vlm always / --vlm-url / --vlm-device gpu) or a dedicated GPU (>=1.5 GB) exists.
      const bool explicitVlm = (effOpt.vlmMode == DocVlmMode::Always) ||
                               !dirs.vlm.serverUrl.empty() || dirs.vlm.device == VlmDevice::Gpu;
      if (!explicitVlm && tableDirs.tableAlgorithm == TableAlgorithm::Auto) {
        const DxgiGpuInfo gpu = probeDxgiGpu(dirs.ocrGpuId);
        const bool hasDedicatedGpu =
            gpu.hasHardwareGpu && !gpu.isIntegrated && gpu.dedicatedVramMB >= 1536ULL;
        if (!hasDedicatedGpu) tableDirs.allowAutoVlmEscalation = false;
      }
      if (tableDirs.highAccRec.empty() && !cachedHighAccRec.empty() &&
          cachedHighAccRec != tableDirs.rec) {
        tableDirs.highAccRec = cachedHighAccRec;
      }
      tableRec = std::make_unique<Recognizer>(tableDirs, provision, /*multiTable=*/true);
    }
    return tableRec.get();
  };

  auto getLazyVlmEngine = [&]() -> mineru::VlmEngine* {
    if (vlmChartInitAttempted) return vlmChartEngine.get();
    vlmChartInitAttempted = true;
    if (effOpt.vlmMode == DocVlmMode::Off || !dirs.preferDeepLearning || dirs.modelsRoot.empty()) {
      return nullptr;
    }
    // In Auto mode, avoid 60-120s CPU-only VLM stalls on laptops/iGPUs without a dedicated
    // GPU (>= 1.5 GiB VRAM); users can still opt in anytime via --doc-vlm always or --vlm-url.
    const bool explicitVlm = (effOpt.vlmMode == DocVlmMode::Always) ||
                             !dirs.vlm.serverUrl.empty() || dirs.vlm.device == VlmDevice::Gpu;
    if (!explicitVlm) {
      const DxgiGpuInfo gpu = probeDxgiGpu(dirs.ocrGpuId);
      const bool hasDedicatedGpu =
          gpu.hasHardwareGpu && !gpu.isIntegrated && gpu.dedicatedVramMB >= 1536ULL;
      if (!hasDedicatedGpu) return nullptr;
      MEMORYSTATUSEX ms{};
      ms.dwLength = sizeof(ms);
      if (GlobalMemoryStatusEx(&ms) &&
          !vlm_policy::hasEnoughRamForOpportunisticVlm(ms.ullAvailPhys)) {
        return nullptr;
      }
    }
    VlmOptions vlmOpts = dirs.vlm;
    std::string vlmErr;
    if (mineru::resolveVlmModelFiles(dirs.modelsRoot, vlmOpts, vlmErr) &&
        mineru::checkVlmRuntime(dirs.modelsRoot, vlmOpts, vlmErr)) {
      try {
        const int cpuThreads = std::max(1, detectHardwareProfile().perfCores);
        vlmChartEngine = std::make_unique<mineru::VlmEngine>(vlmOpts, dirs.modelsRoot, cpuThreads);
      } catch (...) {
        vlmChartEngine.reset();
      }
    }
    return vlmChartEngine.get();
  };

  // Promotes extracted bottom-of-page footnotes into true Word footnotes (`word/footnotes.xml`)
  // and links inline citation markers (`[1]`, `①`) or trailing body paragraph references.
  int nextFootnoteId = 1;
  auto attachPageFootnotes = [&](std::vector<DocBlock>& pageBlocks,
                                 const std::vector<std::string>& pageFootnotes) {
    if (pageFootnotes.empty()) return;
    for (const auto& rawFn : pageFootnotes) {
      std::string body = trimUtf8(rawFn);
      if (body.empty()) continue;
      int origNum = 0;
      size_t stripBytes = 0;
      if (parseFootnoteLeadingMarker(body, &origNum, &stripBytes) && stripBytes < body.size()) {
        body = trimUtf8(body.substr(stripBytes));
      }
      if (body.empty()) continue;
      const int fnId = nextFootnoteId++;
      doc.footnotes.push_back({fnId, body});

      bool linked = false;
      const std::string bracketTag =
          (origNum > 0) ? ("[" + std::to_string(origNum) + "]") : std::string();
      std::string circledTag;
      if (origNum >= 1 && origNum <= 10) {
        circledTag.push_back(static_cast<char>(0xE2));
        circledTag.push_back(static_cast<char>(0x91));
        circledTag.push_back(static_cast<char>(0xA0 + (origNum - 1)));
      }
      if (!bracketTag.empty()) {
        for (auto& blk : pageBlocks) {
          if (blk.kind != DocBlock::Kind::Paragraph || blk.para.headingLevel > 0) continue;
          for (auto& run : blk.para.runs) {
            if (run.isFormula || run.footnoteId > 0) continue;
            if (run.superscript && run.text == bracketTag) {
              run.text.clear();
              run.superscript = false;
              run.footnoteId = fnId;
              linked = true;
              break;
            }
            if (!circledTag.empty()) {
              const size_t cpPos = run.text.find(circledTag);
              if (cpPos != std::string::npos) {
                const std::string pre = run.text.substr(0, cpPos);
                const std::string post = run.text.substr(cpPos + circledTag.size());
                run.text = pre;
                DocRun refRun;
                refRun.footnoteId = fnId;
                const size_t idx = static_cast<size_t>(&run - blk.para.runs.data());
                std::vector<DocRun> ins;
                ins.push_back(std::move(refRun));
                if (!post.empty()) {
                  DocRun tail = run;
                  tail.text = post;
                  ins.push_back(std::move(tail));
                }
                blk.para.runs.insert(blk.para.runs.begin() + static_cast<ptrdiff_t>(idx + 1),
                                     ins.begin(), ins.end());
                linked = true;
                break;
              }
            }
          }
          if (linked) break;
        }
      }
      if (!linked) {
        // Guarantee every footnote in footnotes.xml has a matching <w:footnoteReference>
        // anchor in document.xml (attached to the last body paragraph on this page).
        for (size_t bi = pageBlocks.size(); bi-- > 0;) {
          auto& blk = pageBlocks[bi];
          if (blk.kind == DocBlock::Kind::Paragraph && blk.para.headingLevel == 0 &&
              !blk.para.text.empty()) {
            if (blk.para.runs.empty()) {
              DocRun base;
              base.text = blk.para.text;
              base.fontSizePt = blk.para.fontSizePt;
              base.bold = blk.para.bold;
              blk.para.runs.push_back(std::move(base));
            }
            DocRun refRun;
            refRun.footnoteId = fnId;
            blk.para.runs.push_back(std::move(refRun));
            linked = true;
            break;
          }
        }
      }
    }
  };

  auto ensureRasterModels = [&]() {
    if (rasterModelsInit) return;
    checkCancel();
    rasterModelsInit = true;
    if (dirs.preferDeepLearning) {
      NeuralModelPaths np;
      np.uvdoc = dirs.uvdoc;
      np.superRes = dirs.superRes;
      np.watermarkDet = dirs.watermarkDet;
      np.lama = dirs.lama;
      setNeuralServicePaths(np);
    } else {
      setNeuralServicePaths(NeuralModelPaths{});
    }
    auto ensureReqModel = [&](const std::string& modelDir) {
      if (modelDir.empty() || !provision) return;
      std::string perr;
      if (!provision(modelDir, perr)) {
        checkCancel();
        throw std::runtime_error(perr.empty() ? ("模型准备失败：" + modelDir) : perr);
      }
      checkCancel();
    };

    const HardwareProfile hw = detectHardwareProfile();
    EngineOptions detOpt;
    detOpt.device = (dirs.ocrDevice == OcrDevice::Cpu)
                        ? PaddleDevice::Cpu
                        : (dirs.ocrDevice == OcrDevice::Gpu ? PaddleDevice::Gpu : PaddleDevice::Auto);
    detOpt.gpuId = dirs.ocrGpuId;
    detOpt.enableOnednn = true;
    detOpt.onednnCacheCapacity = hw.onednnCacheCapacity;
    detOpt.threads = hw.tableBranchThreads;

    EngineOptions recOpt = detOpt;
    recOpt.enableOnednn = false;
    recOpt.threads = 1;

    EngineOptions auxOpt = detOpt;
    auxOpt.enableOnednn = false;
    cachedAuxOpt = auxOpt;

    const std::string effHighAccRec =
        !dirs.highAccRec.empty()
            ? dirs.highAccRec
            : (!resolveOptSub("", "PP-OCRv6_medium_rec", true).empty()
                   ? resolveOptSub("", "PP-OCRv6_medium_rec", true)
                   : resolveOptSub("", "PP-OCRv5_server_rec", true));
    cachedHighAccRec = effHighAccRec;

    if (!dirs.det.empty() && !dirs.rec.empty()) {
      ensureReqModel(dirs.det);
      ensureReqModel(dirs.rec);
      const int recWorkers =
          (detOpt.device != PaddleDevice::Cpu && ortCudaEpAvailable(detOpt.gpuId))
              ? 1
              : std::max(1, hw.recWorkers);
      ocrPipeline = std::make_unique<OcrPipeline>(
          dirs.det, dirs.rec, /*reuseModels=*/true, detOpt, recOpt, recWorkers,
          std::max(1600, hw.detHighResLimit), /*refine=*/true);
      if (!dirs.textlineOri.empty() && ensureOptModel(dirs.textlineOri)) {
        ocrPipeline->setTextlineOriDir(dirs.textlineOri);
      }
      if (!effHighAccRec.empty() && effHighAccRec != dirs.rec) {
        ocrPipeline->setHighAccRecDir(effHighAccRec);
      }
    }

    if (!dirs.docOri.empty() && ensureOptModel(dirs.docOri)) {
      try {
        StageTimer lt("load_doc_ori");
        docOriModel = std::make_unique<ClsModel>(dirs.docOri, auxOpt);
      } catch (const std::exception& e) {
        TR_LOG_WARN("docx", "optional docOri model load failed: %s", e.what());
      } catch (...) {
      }
    }
    if (!dirs.layoutDet.empty() && ensureOptModel(dirs.layoutDet)) {
      try {
        StageTimer lt("load_layout");
        layoutModel = std::make_unique<LayoutDetModel>(dirs.layoutDet, auxOpt);
      } catch (const std::exception& e) {
        TR_LOG_WARN("docx", "optional layoutDet model load failed: %s", e.what());
      } catch (...) {
      }
    }
  };

  if (isPdfPath(inputPath)) {
    report(5, L"正在打开 PDF 文档...");
    PdfOpenStatus openStatus = PdfOpenStatus::Ok;
    std::wstring why;
    PdfDoc pdfDoc = PdfDoc::open(inputPath, effOpt.pdf.password, &openStatus, &why, cancel);
    if (openStatus == PdfOpenStatus::PasswordRequired) {
      throw std::runtime_error(effOpt.pdf.password.empty()
                                   ? "PDF 已加密，请提供打开密码（命令行使用 --pdf-password）"
                                   : "PDF 密码错误，请检查后重试");
    }
    if (!pdfDoc.isOpen()) {
      throw std::runtime_error("无法打开 PDF：" + narrowUtf8(why));
    }
    const int totalPages = pdfDoc.pageCount();
    std::vector<int> pages;
    std::string pageErr;
    if (!parsePdfPageRange(effOpt.pdf.pageRange, totalPages, &pages, &pageErr)) {
      throw std::runtime_error("PDF 页码范围无效：" + pageErr);
    }
    if (pages.empty()) {
      for (int p = 0; p < totalPages; ++p) pages.push_back(p);
    }

    std::string fileBytes;
    {
      std::wstring rwhy;
      if (!readFileBytes(inputPath, fileBytes, &rwhy)) {
        throw std::runtime_error("无法读取 PDF 文件：" + narrowUtf8(rwhy));
      }
    }

    FPDF_DOCUMENT rawDoc = nullptr;
    if (effOpt.pdf.textLayer) {
      std::lock_guard<std::mutex> lock(pdfiumMutex());
      rawDoc = FPDF_LoadMemDocument(
          fileBytes.data(), static_cast<int>(fileBytes.size()),
          effOpt.pdf.password.empty() ? nullptr : effOpt.pdf.password.c_str());
    }
    struct RawDocGuard {
      FPDF_DOCUMENT d = nullptr;
      ~RawDocGuard() {
        if (d) {
          std::lock_guard<std::mutex> lock(pdfiumMutex());
          FPDF_CloseDocument(d);
        }
      }
    } docGuard{rawDoc};

    // Lightweight multi-page pre-pass for electronic PDF text lines & running headers/footers.
    struct CachedPdfPageText {
      bool loaded = false;
      double pageW = 595.0;
      double pageH = 842.0;
      std::vector<TextLine> lines;
    };
    std::vector<CachedPdfPageText> cachedPageTexts(pages.size());
    std::set<std::string> repeatingHeaders;
    std::set<std::string> repeatingFooters;
    if (rawDoc && effOpt.pdf.textLayer && pages.size() >= 2) {
      std::map<std::string, int> topPageCounts;
      std::map<std::string, int> botPageCounts;
      for (size_t pi = 0; pi < pages.size(); ++pi) {
        checkCancel();
        const int page0 = pages[pi];
        const bool cleanupThisPage =
            dirs.cleanup.isActive() &&
            (dirs.cleanup.applyToAllPdfPages || dirs.cleanup.targetPdfPage < 0 ||
             dirs.cleanup.targetPdfPage == page0);
        if (cleanupThisPage) continue;
        std::lock_guard<std::mutex> lock(pdfiumMutex());
        FPDF_PAGE page = FPDF_LoadPage(rawDoc, page0);
        if (!page) continue;
        auto& cp = cachedPageTexts[pi];
        cp.pageW = std::max(1.0, static_cast<double>(FPDF_GetPageWidthF(page)));
        cp.pageH = std::max(1.0, static_cast<double>(FPDF_GetPageHeightF(page)));
        const Affine2D ptd = buildPageToDisplay(page, cp.pageW, cp.pageH);
        extractPdfPageTextLines(page, ptd, cp.lines);
        cp.loaded = true;
        FPDF_ClosePage(page);

        std::set<std::string> pageTopKeys;
        std::set<std::string> pageBotKeys;
        for (const auto& tl : cp.lines) {
          if (tl.box.h() > cp.pageH * 0.05) continue;
          const double cy = tl.box.cy();
          const bool isTop = cy < cp.pageH * 0.11;
          const bool isBot = cy > cp.pageH * 0.89;
          if (!isTop && !isBot) continue;
          const std::string key = normalizeRunningMarginText(tl.text);
          if (key.empty()) continue;
          if (isTop) pageTopKeys.insert(key);
          if (isBot) pageBotKeys.insert(key);
        }
        for (const auto& k : pageTopKeys) ++topPageCounts[k];
        for (const auto& k : pageBotKeys) ++botPageCounts[k];
      }
      const int minRepeat = static_cast<int>(std::max<size_t>(2, (pages.size() + 1) / 2));
      for (const auto& kv : topPageCounts) {
        if (kv.second >= minRepeat) repeatingHeaders.insert(kv.first);
      }
      for (const auto& kv : botPageCounts) {
        if (kv.second >= minRepeat) repeatingFooters.insert(kv.first);
      }
    }

    struct AssembledPage {
      std::vector<PageBlockItem> items;
      double pageW = 595.28;
      double pageH = 841.89;
      double pageWPt = 595.28;
      double pageHPt = 841.89;
      bool isScanned = false;
      bool hasContentBox = false;
      RectD contentBox{};
      bool hadPageNumbers = false;
      std::vector<std::string> topMarginTexts;
      std::vector<std::string> botMarginTexts;
      std::vector<std::string> footnotes;
      std::string fontFamilyCjk;
      std::string fontFamilyLatin;
    };
    std::vector<AssembledPage> assembledPages;
    assembledPages.reserve(pages.size());

    for (size_t pi = 0; pi < pages.size(); ++pi) {
      checkCancel();
      const int page0 = pages[pi];
      const int page1 = page0 + 1;
      const int basePct = 10 + static_cast<int>((pi * 78) / std::max<size_t>(1, pages.size()));
      report(basePct, L"正在解析第 " + std::to_wstring(page1) + L" / " +
                          std::to_wstring(totalPages) + L" 页（文字、表格与图表）...");
      const bool cleanupThisPage =
          dirs.cleanup.isActive() &&
          (dirs.cleanup.applyToAllPdfPages || dirs.cleanup.targetPdfPage < 0 ||
           dirs.cleanup.targetPdfPage == page0);

      std::vector<TextLine> pdfLines;
      std::vector<RectD> imageRects;
      std::vector<RectD> vectorGraphicRects;
      std::vector<VectorBar> vectorBars;
      std::vector<AxisRuleSeg> axisLines;
      std::vector<PdfPageExtractedTable> extractedTables;
      bool hasFullPageScanImage = false;
      double pageW = 595.28;
      double pageH = 841.89;
      double pageWPt = 595.28;
      double pageHPt = 841.89;

      if (rawDoc && effOpt.pdf.textLayer && !cleanupThisPage) {
        std::lock_guard<std::mutex> lock(pdfiumMutex());
        FPDF_PAGE page = FPDF_LoadPage(rawDoc, page0);
        if (page) {
          pageW = std::max(1.0, static_cast<double>(FPDF_GetPageWidthF(page)));
          pageH = std::max(1.0, static_cast<double>(FPDF_GetPageHeightF(page)));
          pageWPt = pageW;
          pageHPt = pageH;
          const Affine2D ptd = buildPageToDisplay(page, pageW, pageH);
          if (cachedPageTexts[pi].loaded) {
            pdfLines = std::move(cachedPageTexts[pi].lines);
          } else {
            extractPdfPageTextLines(page, ptd, pdfLines);
          }
          extractPdfSinglePageTablesLocked(page, page1, &extractedTables);

          const int objCount = FPDFPage_CountObjects(page);
          const Affine2D ident;
          for (int oi = 0; oi < objCount; ++oi) {
            inspectPdfObjectRecursive(FPDFPage_GetObject(page, oi), ident, ptd, pageW, pageH,
                                      imageRects, vectorGraphicRects, vectorBars, axisLines, 0,
                                      &hasFullPageScanImage);
          }
          FPDF_ClosePage(page);
        }
      }

      size_t totalPdfChars = 0;
      for (const auto& tl : pdfLines) totalPdfChars += countCodepoints(tl.text);
      const bool fakeScanTextLayer = (hasFullPageScanImage && totalPdfChars < 45);

      AssembledPage ap;
      ap.pageW = pageW;
      ap.pageH = pageH;
      ap.pageWPt = pageWPt;
      ap.pageHPt = pageHPt;

      // Electronic PDF path when textLayer is enabled, no pixel cleanup is active on this page,
      // and the page carries a genuine non-stub text layer.
      if (effOpt.pdf.textLayer && !cleanupThisPage && !fakeScanTextLayer && pdfLines.size() >= 4) {
        std::vector<PageBlockItem>& pageItems = ap.items;
        // 1) Emit per-page native tables paired 1-to-1 with exact geometric display bounding boxes
        std::vector<RectD> tableRects;
        tableRects.reserve(extractedTables.size());
        for (auto& hit : extractedTables) {
          if (hit.table.grid.empty()) continue;
          const RectD trc = {std::max(0.0, hit.box.x0 * pageW - 2.0),
                             std::max(0.0, hit.box.y0 * pageH - 2.0),
                             std::min(pageW, hit.box.x1 * pageW + 2.0),
                             std::min(pageH, hit.box.y1 * pageH + 2.0)};
          tableRects.push_back(trc);

          DocBlock blk;
          blk.kind = DocBlock::Kind::Table;
          blk.table.grid = std::move(hit.table.grid);
          blk.table.spans = std::move(hit.table.spans);
          blk.table.aligns = std::move(hit.table.aligns);
          blk.table.colPx = std::move(hit.table.colPx);
          blk.table.rowPx = std::move(hit.table.rowPx);
          const double tblFrac = trc.w() / std::max(1.0, pageW);
          blk.table.widthRatio = (tblFrac >= 0.72) ? 1.0 : std::clamp(tblFrac / 0.76, 0.65, 1.0);
          pageItems.push_back({trc.y0, trc.x0, trc, std::move(blk)});
        }
        // 2) Cluster vector graphic regions outside table areas
        std::vector<RectD> vectorClusters;
        for (const auto& r : vectorGraphicRects) {
          bool inTbl = false;
          for (const auto& trc : tableRects) {
            if (rectOverlapRatio(r, trc) > 0.50) {
              inTbl = true;
              break;
            }
          }
          if (!inTbl) vectorClusters.push_back(r);
        }
        std::vector<AxisRuleSeg> nonTableAxes;
        for (const auto& al : axisLines) {
          bool inTbl = false;
          for (const auto& trc : tableRects) {
            if (rectOverlapRatio(al.box, trc) > 0.35 || rectsOverlap(al.box, trc, 4.0)) {
              inTbl = true;
              break;
            }
          }
          if (!inTbl) {
            const double ny = al.box.cy() / pageH;
            if (al.horiz && al.box.w() > pageW * 0.72 && (ny < 0.14 || ny > 0.88)) continue;
            vectorClusters.push_back(al.box);
            nonTableAxes.push_back(al);
          }
        }
        clusterGraphicRectsAvoidTables(vectorClusters, 18.0, tableRects);
        std::vector<RectD> mainChartRects;
        for (const auto& r : vectorClusters) {
          if (r.w() < 65.0 || r.h() < 45.0) continue;
          bool hitsTbl = false;
          for (const auto& trc : tableRects) {
            if (rectOverlapRatio(trc, r) > 0.20 || rectOverlapRatio(r, trc) > 0.25) {
              hitsTbl = true;
              break;
            }
          }
          if (!hitsTbl) mainChartRects.push_back(r);
        }
        for (auto& gr : mainChartRects) {
          for (const auto& vb : vectorBars) {
            const bool isSmallSwatch = (vb.box.w() <= 32.0 && vb.box.h() <= 24.0);
            if (!isSmallSwatch) continue;
            const bool rightNear = (vb.box.x0 >= gr.x1 - 4.0 && vb.box.x0 <= gr.x1 + 80.0 &&
                                    vb.box.cy() >= gr.y0 - 16.0 && vb.box.cy() <= gr.y1 + 16.0);
            const bool topNear = (vb.box.y1 <= gr.y0 + 4.0 && vb.box.y0 >= gr.y0 - 32.0 &&
                                  vb.box.cx() >= gr.x0 - 20.0 && vb.box.cx() <= gr.x1 + 40.0);
            if (rightNear || topNear) {
              gr = rectUnion(gr, vb.box);
              for (const auto& tl : pdfLines) {
                if (tl.box.x0 >= vb.box.x1 - 2.0 && tl.box.x0 <= vb.box.x1 + 24.0 &&
                    std::fabs(tl.box.cy() - vb.box.cy()) <= std::max(10.0, tl.fontSize * 0.9)) {
                  gr = rectUnion(gr, tl.box);
                }
              }
            }
          }
        }

        std::vector<RectD> pureImageRects;
        std::vector<bool> chartHasEmbeddedImage(mainChartRects.size(), false);
        for (const auto& ir : imageRects) {
          bool inTbl = false;
          for (const auto& trc : tableRects) {
            if (rectOverlapRatio(ir, trc) > 0.60) {
              inTbl = true;
              break;
            }
          }
          if (inTbl) continue;
          bool mergedIntoChart = false;
          for (size_t ci = 0; ci < mainChartRects.size(); ++ci) {
            if (rectsOverlap(ir, mainChartRects[ci], 12.0)) {
              mainChartRects[ci] = rectUnion(mainChartRects[ci], ir);
              chartHasEmbeddedImage[ci] = true;
              mergedIntoChart = true;
              break;
            }
          }
          if (!mergedIntoChart) pureImageRects.push_back(ir);
        }

        std::vector<RectD> expandedCharts;
        expandedCharts.reserve(mainChartRects.size());
        for (const auto& gr : mainChartRects) {
          RectD ex = {std::max(0.0, gr.x0 - 64.0), std::max(0.0, gr.y0 - 16.0),
                      std::min(pageW, gr.x1 + 24.0), std::min(pageH, gr.y1 + 28.0)};
          expandedCharts.push_back(ex);
        }

        cv::Mat pageBgr;
        if (!expandedCharts.empty() || !pureImageRects.empty()) {
          std::wstring rwhy;
          pdfDoc.renderPageBgr(page0, baseRenderDpi, 3200, &pageBgr, &rwhy, cancel);
        }

        auto cropPageRegion = [&](const RectD& r) -> cv::Mat {
          if (pageBgr.empty()) return {};
          const double sx = static_cast<double>(pageBgr.cols) / pageW;
          const double sy = static_cast<double>(pageBgr.rows) / pageH;
          const int x0 = std::clamp(static_cast<int>(std::floor(r.x0 * sx)), 0, pageBgr.cols - 1);
          const int y0 = std::clamp(static_cast<int>(std::floor(r.y0 * sy)), 0, pageBgr.rows - 1);
          const int x1 = std::clamp(static_cast<int>(std::ceil(r.x1 * sx)), x0 + 1, pageBgr.cols);
          const int y1 = std::clamp(static_cast<int>(std::ceil(r.y1 * sy)), y0 + 1, pageBgr.rows);
          return pageBgr(cv::Rect(x0, y0, x1 - x0, y1 - y0));
        };

        for (const auto& ir : pureImageRects) {
          cv::Mat cropBgr = cropPageRegion(ir);
          if (cropBgr.empty()) continue;
          const double widthIn = std::clamp((ir.w() / pageW) * 6.2, 1.5, 6.1);
          const double heightIn =
              std::clamp(widthIn * (ir.h() / std::max(1.0, ir.w())), 0.8, 5.5);
          DocBlock blk;
          blk.kind = DocBlock::Kind::Image;
          encodeMatToPng(cropBgr, blk.image.pngBytes);
          blk.image.pixelW = cropBgr.cols;
          blk.image.pixelH = cropBgr.rows;
          blk.image.widthIn = widthIn;
          blk.image.heightIn = heightIn;
          pageItems.push_back({ir.y0, ir.x0, ir, std::move(blk)});
        }

        std::vector<RectD> consumedChartRects;
        for (size_t gi = 0; gi < expandedCharts.size(); ++gi) {
          const RectD& gr = expandedCharts[gi];
          cv::Mat cropBgr = cropPageRegion(gr);
          const double widthIn = std::clamp((gr.w() / pageW) * 6.2, 2.0, 6.1);
          const double heightIn =
              std::clamp(widthIn * (gr.h() / std::max(1.0, gr.w())), 1.2, 5.2);

          std::vector<TextLine> regionLabels;
          for (const auto& tl : pdfLines) {
            bool inTbl = false;
            for (const auto& trc : tableRects) {
              if (rectOverlapRatio(tl.box, trc) > 0.45) {
                inTbl = true;
                break;
              }
            }
            if (!inTbl && rectOverlapRatio(tl.box, gr) > 0.45) regionLabels.push_back(tl);
          }
          std::vector<VectorBar> regionBars;
          for (const auto& vb : vectorBars) {
            if (rectOverlapRatio(vb.box, gr) > 0.45) regionBars.push_back(vb);
          }
          bool hasHorizAxis = false, hasVertAxis = false;
          for (const auto& al : nonTableAxes) {
            if (al.horiz) {
              if (al.box.cy() >= gr.y0 - 2.0 && al.box.cy() <= gr.y1 + 2.0) {
                const double ovX = std::min(al.box.x1, gr.x1) - std::max(al.box.x0, gr.x0);
                if (ovX >= gr.w() * 0.32) hasHorizAxis = true;
              }
            } else {
              if (al.box.cx() >= gr.x0 - 2.0 && al.box.cx() <= gr.x1 + 2.0) {
                const double ovY = std::min(al.box.y1, gr.y1) - std::max(al.box.y0, gr.y0);
                if (ovY >= gr.h() * 0.28) hasVertAxis = true;
              }
            }
          }

          if (effOpt.tryEditableCharts) {
            DocChart ch = tryExtractEditableChart(gr, regionLabels, regionBars, cropBgr, widthIn,
                                                  heightIn, hasHorizAxis && hasVertAxis);
            if (ch.confidence >= 0.55) {
              DocBlock blk;
              blk.kind = DocBlock::Kind::Chart;
              blk.chart = std::move(ch);
              pageItems.push_back({gr.y0, gr.x0, gr, std::move(blk)});
              consumedChartRects.push_back(gr);
              continue;
            }
          }

          if (!chartHasEmbeddedImage[gi]) {
            bool overlapsTbl = false;
            for (const auto& trc : tableRects) {
              if (rectOverlapRatio(trc, gr) > 0.15 || rectOverlapRatio(gr, trc) > 0.25) {
                overlapsTbl = true;
                break;
              }
            }
            size_t totalCp = 0;
            for (const auto& tl : regionLabels) totalCp += countCodepoints(tl.text);
            const bool hugePageWrap = (gr.w() > pageW * 0.85 && gr.h() > pageH * 0.50);
            const bool textBannerOrCard =
                (regionLabels.size() >= 2 && totalCp >= 12 &&
                 !(hasHorizAxis && hasVertAxis) && regionBars.size() <= 4);
            if (overlapsTbl || hugePageWrap || textBannerOrCard) {
              continue;
            }
          }

          if (!cropBgr.empty()) {
            DocBlock blk;
            blk.kind = DocBlock::Kind::Image;
            encodeMatToPng(cropBgr, blk.image.pngBytes);
            blk.image.pixelW = cropBgr.cols;
            blk.image.pixelH = cropBgr.rows;
            blk.image.widthIn = widthIn;
            blk.image.heightIn = heightIn;
            pageItems.push_back({gr.y0, gr.x0, gr, std::move(blk)});
            consumedChartRects.push_back(gr);
          }
        }

        // 3) Remaining text lines outside exact table boxes, pure images & consumed chart boxes
        std::vector<TextLine> bodyLines;
        for (const auto& tl : pdfLines) {
          bool covered = false;
          for (const auto& trc : tableRects) {
            if (rectOverlapRatio(tl.box, trc) > 0.45) {
              covered = true;
              break;
            }
          }
          if (!covered) {
            for (const auto& ir : pureImageRects) {
              if (rectOverlapRatio(tl.box, ir) > 0.55) {
                covered = true;
                break;
              }
            }
          }
          if (!covered) {
            for (const auto& gr : consumedChartRects) {
              if (rectOverlapRatio(tl.box, gr) > 0.45) {
                covered = true;
                break;
              }
            }
          }
          if (!covered) {
            if (isStandalonePageNumberLine(tl, pageW, pageH)) {
              covered = true;
            } else if ((!repeatingHeaders.empty() || !repeatingFooters.empty()) &&
                       tl.box.h() <= pageH * 0.05) {
              const double cy = tl.box.cy();
              const bool isTop = cy < pageH * 0.11;
              const bool isBot = cy > pageH * 0.89;
              if (isTop || isBot) {
                const std::string key = normalizeRunningMarginText(tl.text);
                if (!key.empty() &&
                    ((isTop && repeatingHeaders.count(key) > 0) ||
                     (isBot && repeatingFooters.count(key) > 0))) {
                  covered = true;
                }
              }
            }
          }
          if (!covered) bodyLines.push_back(tl);
        }
        buildParagraphBlocks(bodyLines, pageW, pageItems);
      } else {
        // Scanned / forced-OCR / interactive-cleaned PDF page: render at high DPI & run full OCR pipeline
        cv::Mat pageBgr;
        std::wstring rwhy;
        double origWpt = 595.28, origHpt = 841.89;
        pdfDoc.getPageSizePt(page0, &origWpt, &origHpt);
        const int maxEdge = (opt.pdf.maxLongEdgePx > 0) ? opt.pdf.maxLongEdgePx : 4200;
        const PdfRenderPlan plan = computePdfRenderPlan(origWpt, origHpt, scannedRenderDpi, maxEdge);
        if (pdfDoc.renderPageBgr(page0, scannedRenderDpi, maxEdge, &pageBgr, &rwhy, cancel) &&
            !pageBgr.empty()) {
          if (cleanupThisPage) {
            pageBgr = applyImageCleanup(pageBgr, dirs.cleanup, /*applyCrop=*/true);
          }
          ensureRasterModels();
          DocConvertOptions scanOpt = effOpt;
          scanOpt.renderDpi = std::max(72, plan.effectiveDpi);

          bool hasPageOverrides = false;
          for (const auto& ov : effOpt.layoutOverrides) {
            if (ov.pageIndex == page0) { hasPageOverrides = true; break; }
          }
          std::vector<cv::Mat> halves =
              hasPageOverrides ? std::vector<cv::Mat>{pageBgr}
                               : detectAndSplitBookSpread(pageBgr, effOpt.spreadSplit);

          for (size_t hi = 0; hi < halves.size(); ++hi) {
            RasterPageResult rres = processRasterPage(
                halves[hi], scanOpt, page0, ocrPipeline.get(), docOriModel.get(),
                layoutModel.get(), getLazyFormulaModel, getLazyVlmEngine, getLazyTableRec,
                dirs.preferDeepLearning, cancel);
            AssembledPage halfAp;
            halfAp.isScanned = true;
            halfAp.items = std::move(rres.items);
            halfAp.pageW = rres.pageW;
            halfAp.pageH = rres.pageH;
            halfAp.pageWPt = (rres.pageW * 72.0) / static_cast<double>(scanOpt.renderDpi);
            halfAp.pageHPt = (rres.pageH * 72.0) / static_cast<double>(scanOpt.renderDpi);
            halfAp.hasContentBox = rres.hasContentBox;
            halfAp.contentBox = rres.contentBox;
            halfAp.hadPageNumbers = rres.hadStandalonePageNum;
            halfAp.topMarginTexts = std::move(rres.topMarginTexts);
            halfAp.botMarginTexts = std::move(rres.botMarginTexts);
            halfAp.footnotes = std::move(rres.footnotes);
            halfAp.fontFamilyCjk = std::move(rres.fontFamilyCjk);
            halfAp.fontFamilyLatin = std::move(rres.fontFamilyLatin);
            assembledPages.push_back(std::move(halfAp));
          }
          continue;
        }
        ap.isScanned = true;
      }
      assembledPages.push_back(std::move(ap));
    }

    // -----------------------------------------------------------------------
    // Multi-Page Scanned Document Post-Processing:
    //   1) Infer Word page margins from median scanned content bounds
    //   2) Promote repeating running headers/footers & page numbers to native Word hdr/ftr
    //   3) Stitch cross-page continuation tables & split paragraphs seamlessly
    // -----------------------------------------------------------------------
    std::vector<double> leftMars, rightMars, topMars, botMars;
    std::map<std::string, std::pair<int, std::string>> scanHdrCounts, scanFtrCounts;
    int scannedPageCount = 0;
    int pagesWithPageNum = 0;

    for (const auto& ap : assembledPages) {
      if (!ap.isScanned) continue;
      ++scannedPageCount;
      if (ap.hadPageNumbers) ++pagesWithPageNum;
      if (ap.hasContentBox && ap.pageW > 1.0 && ap.pageH > 1.0) {
        const double lIn = (ap.contentBox.x0 / ap.pageW) * (ap.pageWPt / 72.0);
        const double rIn = ((ap.pageW - ap.contentBox.x1) / ap.pageW) * (ap.pageWPt / 72.0);
        const double tIn = (ap.contentBox.y0 / ap.pageH) * (ap.pageHPt / 72.0);
        const double bIn = ((ap.pageH - ap.contentBox.y1) / ap.pageH) * (ap.pageHPt / 72.0);
        if (lIn >= 0.25 && lIn <= 1.8) leftMars.push_back(lIn);
        if (rIn >= 0.25 && rIn <= 1.8) rightMars.push_back(rIn);
        if (tIn >= 0.25 && tIn <= 1.8) topMars.push_back(tIn);
        if (bIn >= 0.25 && bIn <= 1.8) botMars.push_back(bIn);
      }
      std::set<std::string> seenTop, seenBot;
      for (const auto& txt : ap.topMarginTexts) {
        const std::string key = normalizeRunningMarginText(txt);
        if (!key.empty() && seenTop.insert(key).second) {
          ++scanHdrCounts[key].first;
          if (scanHdrCounts[key].second.empty()) scanHdrCounts[key].second = txt;
        }
      }
      for (const auto& txt : ap.botMarginTexts) {
        const std::string key = normalizeRunningMarginText(txt);
        if (!key.empty() && seenBot.insert(key).second) {
          ++scanFtrCounts[key].first;
          if (scanFtrCounts[key].second.empty()) scanFtrCounts[key].second = txt;
        }
      }
      // Also check top-11% / bottom-11% single-line paragraphs for repeating headers/footers.
      for (const auto& it : ap.items) {
        if (it.block.kind != DocBlock::Kind::Paragraph || it.block.para.headingLevel > 0) continue;
        if (it.box.h() > ap.pageH * 0.05) continue;
        const double cy = it.box.cy();
        const std::string key = normalizeRunningMarginText(it.block.para.text);
        if (key.empty()) continue;
        if (cy < ap.pageH * 0.10 && seenTop.insert(key).second) {
          ++scanHdrCounts[key].first;
          if (scanHdrCounts[key].second.empty()) scanHdrCounts[key].second = it.block.para.text;
        } else if (cy > ap.pageH * 0.90 && seenBot.insert(key).second) {
          ++scanFtrCounts[key].first;
          if (scanFtrCounts[key].second.empty()) scanFtrCounts[key].second = it.block.para.text;
        }
      }
    }

    if (scannedPageCount > 0) {
      auto pickMedMargin = [](std::vector<double>& v, double fallback) {
        if (v.empty()) return fallback;
        std::sort(v.begin(), v.end());
        return std::clamp(v[v.size() / 2], 0.50, 1.05);
      };
      doc.marginLeftIn = pickMedMargin(leftMars, 0.78);
      doc.marginRightIn = pickMedMargin(rightMars, 0.78);
      doc.marginTopIn = pickMedMargin(topMars, 0.75);
      doc.marginBottomIn = pickMedMargin(botMars, 0.75);

      // Vote majority font family across scanned pages for consistent document Normal style.
      std::map<std::string, int> cjkVotes, latVotes;
      for (const auto& ap : assembledPages) {
        if (!ap.isScanned) continue;
        if (!ap.fontFamilyCjk.empty()) ++cjkVotes[ap.fontFamilyCjk];
        if (!ap.fontFamilyLatin.empty()) ++latVotes[ap.fontFamilyLatin];
      }
      int bestCjk = 0, bestLat = 0;
      for (const auto& kv : cjkVotes) {
        if (kv.second > bestCjk) { bestCjk = kv.second; doc.defaultFontCjk = kv.first; }
      }
      for (const auto& kv : latVotes) {
        if (kv.second > bestLat) { bestLat = kv.second; doc.defaultFontLatin = kv.first; }
      }
    }

    if (scannedPageCount == 1) {
      for (const auto& ap : assembledPages) {
        if (!ap.isScanned) continue;
        if (doc.headerText.empty() && !ap.topMarginTexts.empty()) {
          doc.headerText = ap.topMarginTexts.front();
        }
        if (doc.footerText.empty() && !ap.botMarginTexts.empty()) {
          doc.footerText = ap.botMarginTexts.front();
        }
        if (ap.hadPageNumbers) doc.showPageNumbers = true;
      }
    } else if (scannedPageCount >= 2) {
      const int minRep = std::max(2, (scannedPageCount + 1) / 2);
      std::set<std::string> stripTopKeys, stripBotKeys;
      int bestHdrCnt = 0, bestFtrCnt = 0;
      for (const auto& kv : scanHdrCounts) {
        if (kv.second.first >= minRep) {
          stripTopKeys.insert(kv.first);
          if (kv.second.first > bestHdrCnt) {
            bestHdrCnt = kv.second.first;
            doc.headerText = kv.second.second;
          }
        }
      }
      for (const auto& kv : scanFtrCounts) {
        if (kv.second.first >= minRep) {
          stripBotKeys.insert(kv.first);
          if (kv.second.first > bestFtrCnt) {
            bestFtrCnt = kv.second.first;
            doc.footerText = kv.second.second;
          }
        }
      }
      if (pagesWithPageNum >= minRep) doc.showPageNumbers = true;

      if (!stripTopKeys.empty() || !stripBotKeys.empty()) {
        for (auto& ap : assembledPages) {
          if (!ap.isScanned) continue;
          std::vector<PageBlockItem> kept;
          kept.reserve(ap.items.size());
          for (auto& it : ap.items) {
            bool drop = false;
            if (it.block.kind == DocBlock::Kind::Paragraph && it.block.para.headingLevel == 0 &&
                it.box.h() <= ap.pageH * 0.05) {
              const double cy = it.box.cy();
              const std::string key = normalizeRunningMarginText(it.block.para.text);
              if (!key.empty() && ((cy < ap.pageH * 0.10 && stripTopKeys.count(key) > 0) ||
                                   (cy > ap.pageH * 0.90 && stripBotKeys.count(key) > 0))) {
                drop = true;
              }
            }
            if (!drop) kept.push_back(std::move(it));
          }
          ap.items = std::move(kept);
        }
      }
    }

    // Emit assembled pages into `doc.blocks` with cross-page table & paragraph stitching.
    for (size_t pi = 0; pi < assembledPages.size(); ++pi) {
      auto& ap = assembledPages[pi];
      std::vector<DocBlock> pageBlocks;
      emitPageItemsWithColumns(ap.items, ap.pageW, ap.pageH, /*enableTrueTwoCol=*/ap.isScanned,
                               pageBlocks);
      if (ap.isScanned && !ap.footnotes.empty()) {
        attachPageFootnotes(pageBlocks, ap.footnotes);
      }
      if (pi == 0) {
        doc.pageWidthPt = ap.pageWPt;
        doc.pageHeightPt = ap.pageHPt;
        for (auto& b : pageBlocks) doc.blocks.push_back(std::move(b));
        continue;
      }

      const auto& prevAp = assembledPages[pi - 1];
      const bool samePageGeom =
          (std::fabs(ap.pageWPt - prevAp.pageWPt) <= 36.0 &&
           std::fabs(ap.pageHPt - prevAp.pageHPt) <= 36.0);
      bool mergedAcrossBreak = false;

      if (ap.isScanned && prevAp.isScanned && samePageGeom && !doc.blocks.empty() &&
          !pageBlocks.empty()) {
        // Case A: Cross-page continuation table merge (when pdf.mergePages is enabled).
        if (effOpt.pdf.mergePages && doc.blocks.back().kind == DocBlock::Kind::Table &&
            pageBlocks.front().kind == DocBlock::Kind::Table) {
          if (tryMergeDocTablesAcrossPages(doc.blocks.back().table, pageBlocks.front().table,
                                           effOpt.pdf.stripPageNoise)) {
            pageBlocks.erase(pageBlocks.begin());
            mergedAcrossBreak = true;
          }
        }
        // Case B: Cross-page split body sentence continuation (prev page ended mid-sentence
        // without terminal punctuation; next page begins directly with unindented body prose).
        else if (doc.blocks.back().kind == DocBlock::Kind::Paragraph &&
                 pageBlocks.front().kind == DocBlock::Kind::Paragraph) {
          auto& prevP = doc.blocks.back().para;
          const auto& nextP = pageBlocks.front().para;
          if (prevP.headingLevel == 0 && nextP.headingLevel == 0 &&
              prevP.align == CellAlign::Left && nextP.align == CellAlign::Left &&
              nextP.firstLineChars <= 0.05 && nextP.leftIndentChars <= 0.05 &&
              !startsWithListMarker(nextP.text) && !isCaptionLine(nextP.text) &&
              countCodepoints(prevP.text) >= 16 && !endsWithSentencePunct(prevP.text) &&
              std::fabs(prevP.fontSizePt - nextP.fontSizePt) <= 1.5) {
            TextLine fakeNxt;
            fakeNxt.text = nextP.text;
            fakeNxt.runs = nextP.runs;
            fakeNxt.fontSize = nextP.fontSizePt;
            fakeNxt.bold = nextP.bold;
            smartJoinParagraphText(prevP.text, prevP.runs, fakeNxt, prevP.fontSizePt);
            pageBlocks.erase(pageBlocks.begin());
            mergedAcrossBreak = true;
          }
        }
      }

      if (!mergedAcrossBreak) {
        DocBlock pb;
        pb.kind = DocBlock::Kind::PageBreak;
        pb.nextPageWidthPt = ap.pageWPt;
        pb.nextPageHeightPt = ap.pageHPt;
        doc.blocks.push_back(std::move(pb));
      }
      for (auto& b : pageBlocks) doc.blocks.push_back(std::move(b));
    }
  } else {
    // Standalone complex image (screenshot / scanned document with text + tables + charts)
    report(10, L"正在读取图片...");
    std::wstring why;
    cv::Mat bgr = decodeImageFile(inputPath, &why);
    if (bgr.empty()) {
      throw std::runtime_error("无法读取图片：" + narrowUtf8(why));
    }
    if (dirs.cleanup.isActive()) {
      bgr = applyImageCleanup(bgr, dirs.cleanup, /*applyCrop=*/true);
    }
    report(30, L"正在分析版面（文字、表格与图表）...");
    ensureRasterModels();
    // Estimate effective DPI for standalone full-page images (defaulting to ~200 DPI for A4).
    DocConvertOptions imgOpt = effOpt;
    const int longSide = std::max(bgr.cols, bgr.rows);
    if (longSide >= 2800) imgOpt.renderDpi = 280;
    else if (longSide >= 1900) imgOpt.renderDpi = 200;
    else if (longSide >= 1200) imgOpt.renderDpi = 150;
    else imgOpt.renderDpi = 120;

    std::vector<cv::Mat> halves =
        effOpt.layoutOverrides.empty()
            ? detectAndSplitBookSpread(bgr, effOpt.spreadSplit)
            : std::vector<cv::Mat>{bgr};
    for (size_t hi = 0; hi < halves.size(); ++hi) {
      RasterPageResult rres = processRasterPage(
          halves[hi], imgOpt, 0, ocrPipeline.get(), docOriModel.get(), layoutModel.get(),
          getLazyFormulaModel, getLazyVlmEngine, getLazyTableRec, dirs.preferDeepLearning, cancel);
      if (hi == 0) {
        if (rres.pageW > rres.pageH * 1.15) {
          doc.pageWidthPt = 841.89;
          doc.pageHeightPt = 595.28;
        }
        if (!rres.fontFamilyCjk.empty()) doc.defaultFontCjk = rres.fontFamilyCjk;
        if (!rres.fontFamilyLatin.empty()) doc.defaultFontLatin = rres.fontFamilyLatin;
        if (doc.headerText.empty() && !rres.topMarginTexts.empty()) {
          doc.headerText = rres.topMarginTexts.front();
        }
        if (doc.footerText.empty() && !rres.botMarginTexts.empty()) {
          doc.footerText = rres.botMarginTexts.front();
        }
        if (rres.hadStandalonePageNum) doc.showPageNumbers = true;
      } else {
        DocBlock pb;
        pb.kind = DocBlock::Kind::PageBreak;
        pb.nextPageWidthPt = (rres.pageW > rres.pageH * 1.15) ? 841.89 : 595.28;
        pb.nextPageHeightPt = (rres.pageW > rres.pageH * 1.15) ? 595.28 : 841.89;
        doc.blocks.push_back(std::move(pb));
      }
      std::vector<DocBlock> pageBlocks;
      emitPageItemsWithColumns(rres.items, rres.pageW, rres.pageH, /*enableTrueTwoCol=*/true,
                               pageBlocks);
      if (!rres.footnotes.empty()) attachPageFootnotes(pageBlocks, rres.footnotes);
      for (auto& b : pageBlocks) doc.blocks.push_back(std::move(b));
    }
  }

  checkCancel();
  report(92, L"正在生成 Word (.docx) 文档与可编辑图表...");
  DocWriteStats stats = writeRichDocx(outDocxPath, doc);
  report(100, L"Word 文档导出完成。");
  return stats;
}

std::string correctScannedOcrText(const std::string& raw) {
  std::string s = raw;
  if (s.empty()) return s;

  auto replaceAll = [&](const std::string& from, const std::string& to) {
    if (from.empty()) return;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
      s.replace(pos, from.size(), to);
      pos += to.size();
    }
  };

  // 1) Common unambiguous OCR file-extension confusions
  replaceAll(".xIsx", ".xlsx");
  replaceAll(".x1sx", ".xlsx");
  replaceAll(".xl5x", ".xlsx");
  replaceAll(".xls\xC3\x97", ".xlsx");
  replaceAll(".doc\xC3\x97", ".docx");
  replaceAll(".d0cx", ".docx");

  // 2) Digit/letter 'O'/'o' confusion inside 4-digit modern years before '年' or date '-' / '/'
  const std::string kNian = "\xE5\xB9\xB4";  // 年
  for (size_t i = 0; i + 4 <= s.size(); ++i) {
    if (s[i] != '1' && s[i] != '2') continue;
    if (i > 0 && std::isalnum(static_cast<unsigned char>(s[i - 1]))) continue;
    bool allYearChars = true;
    bool hasLetterO = false;
    for (size_t k = 1; k < 4; ++k) {
      const char c = s[i + k];
      if (c == 'O' || c == 'o') {
        hasLetterO = true;
      } else if (c < '0' || c > '9') {
        allYearChars = false;
        break;
      }
    }
    if (!allYearChars || !hasLetterO) continue;
    const size_t after = i + 4;
    const bool followedByNian =
        (after + kNian.size() <= s.size() && s.compare(after, kNian.size(), kNian) == 0);
    const bool followedByDateSep =
        (after + 1 < s.size() && (s[after] == '-' || s[after] == '/') &&
         s[after + 1] >= '0' && s[after + 1] <= '9');
    if (followedByNian || followedByDateSep) {
      for (size_t k = 1; k < 4; ++k) {
        if (s[i + k] == 'O' || s[i + k] == 'o') s[i + k] = '0';
      }
    }
  }

  // 3) Fullwidth percent '％' directly following a digit -> ASCII '%'
  const std::string kFullPct = "\xEF\xBC\x85";
  {
    size_t pos = 0;
    while ((pos = s.find(kFullPct, pos)) != std::string::npos) {
      if (pos > 0 && s[pos - 1] >= '0' && s[pos - 1] <= '9') {
        s.replace(pos, kFullPct.size(), "%");
        pos += 1;
      } else {
        pos += kFullPct.size();
      }
    }
  }

  // 4) Checkbox OCR normalization at line start or whitespace boundary
  auto replaceCheckboxPrefix = [&](const std::string& pat, const std::string& glyph) {
    size_t pos = 0;
    while ((pos = s.find(pat, pos)) != std::string::npos) {
      const bool leftOk = (pos == 0 || s[pos - 1] == ' ' || s[pos - 1] == '\t');
      const size_t end = pos + pat.size();
      const bool rightOk = (end < s.size() && (s[end] == ' ' ||
                            static_cast<unsigned char>(s[end]) >= 0x80 ||
                            std::isalpha(static_cast<unsigned char>(s[end]))));
      if (leftOk && rightOk) {
        const std::string rep = (s[end] == ' ') ? glyph : (glyph + " ");
        s.replace(pos, pat.size(), rep);
        pos += rep.size();
      } else {
        pos = end;
      }
    }
  };
  replaceCheckboxPrefix("[v]", "\xE2\x98\x91");          // ☑
  replaceCheckboxPrefix("[V]", "\xE2\x98\x91");          // ☑
  replaceCheckboxPrefix("[\xE2\x88\x9A]", "\xE2\x98\x91");  // [√] -> ☑
  replaceCheckboxPrefix("[\xE2\x9C\x93]", "\xE2\x98\x91");  // [✓] -> ☑
  replaceCheckboxPrefix("[ ]", "\xE2\x98\x90");          // ☐
  replaceCheckboxPrefix("[]", "\xE2\x98\x90");           // ☐

  // 5) Unbalanced mixed CJK/ASCII parentheses: e.g. "（备注)" -> "（备注）", "(说明）" -> "（说明）"
  const std::string kLFull = "\xEF\xBC\x88";  // （
  const std::string kRFull = "\xEF\xBC\x89";  // ）
  auto countSub = [&](const std::string& sub) {
    size_t cnt = 0, p = 0;
    while ((p = s.find(sub, p)) != std::string::npos) { ++cnt; p += sub.size(); }
    return cnt;
  };
  const size_t lFull = countSub(kLFull);
  const size_t rFull = countSub(kRFull);
  const size_t lAsc = countSub("(");
  const size_t rAsc = countSub(")");
  if (lFull == 1 && rFull == 0 && lAsc == 0 && rAsc == 1) {
    const size_t lp = s.find(kLFull);
    const size_t rp = s.find(')');
    if (rp != std::string::npos && rp > lp) {
      s.replace(rp, 1, kRFull);
    }
  } else if (lFull == 0 && rFull == 1 && lAsc == 1 && rAsc == 0) {
    const size_t lp = s.find('(');
    const size_t rp = s.find(kRFull);
    if (lp != std::string::npos && rp != std::string::npos && rp > lp) {
      s.replace(lp, 1, kLFull);
    }
  }

  return s;
}

std::vector<DocLayoutBox> detectDocumentPageLayout(const cv::Mat& pageBgr, const ModelDirs& dirs,
                                                   int pageIndex,
                                                   const std::atomic<bool>* cancel) {
  std::vector<DocLayoutBox> out;
  if (pageBgr.empty()) return out;
  if (cancel && cancel->load()) throw Cancelled();
  const int W = pageBgr.cols;
  const int H = pageBgr.rows;
  if (W < 32 || H < 32) return out;

  std::string layoutDir = dirs.layoutDet;
  if (layoutDir.empty() && !dirs.modelsRoot.empty()) {
    std::string p = dirs.modelsRoot;
    if (!p.empty() && p.back() != '/' && p.back() != '\\') p.push_back('/');
    p += "PP-DocLayoutV4";
    const DWORD attr = GetFileAttributesW((widenUtf8(p) + L"\\model.onnx").c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
      layoutDir = std::move(p);
    }
  }

  if (!layoutDir.empty()) {
    try {
      const HardwareProfile hw = detectHardwareProfile();
      EngineOptions auxOpt;
      auxOpt.device = (dirs.ocrDevice == OcrDevice::Cpu)
                          ? PaddleDevice::Cpu
                          : (dirs.ocrDevice == OcrDevice::Gpu ? PaddleDevice::Gpu : PaddleDevice::Auto);
      auxOpt.gpuId = dirs.ocrGpuId;
      auxOpt.enableOnednn = false;
      auxOpt.threads = std::max(1, hw.tableBranchThreads);

      LayoutDetModel model(layoutDir, auxOpt);
      if (cancel && cancel->load()) throw Cancelled();
      auto regions = model.detect(pageBgr, 0.36);

      auto mapGuiKind = [&](const std::string& lbl, const RectD& r) -> std::string {
        if (lbl == "table") return "table";
        if (lbl == "display_formula" || lbl == "inline_formula") return "formula";
        if (lbl == "chart") return "chart";
        if (lbl == "image") return "image";
        if (lbl == "doc_title" || lbl == "paragraph_title") return "title";
        if (lbl == "header_image" || lbl == "footer_image" || lbl == "seal") return "ignore";
        if (lbl == "number" && (r.cy() < H * 0.11 || r.cy() > H * 0.89)) return "ignore";
        if ((lbl == "header" && r.cy() < H * 0.085 && r.h() < H * 0.021) ||
            (lbl == "footer" && r.cy() > H * 0.91)) {
          return "ignore";
        }
        return "text";
      };

      std::sort(regions.begin(), regions.end(), [](const LayoutRegion& a, const LayoutRegion& b) {
        if (a.readingOrder >= 0 && b.readingOrder >= 0 && a.readingOrder != b.readingOrder) {
          return a.readingOrder < b.readingOrder;
        }
        return a.box.y1 < b.box.y1;
      });
      std::vector<RectD> keptRects;
      for (const auto& reg : regions) {
        RectD r = {std::clamp(reg.box.x1, 0.0, static_cast<double>(W)),
                   std::clamp(reg.box.y1, 0.0, static_cast<double>(H)),
                   std::clamp(reg.box.x2, 0.0, static_cast<double>(W)),
                   std::clamp(reg.box.y2, 0.0, static_cast<double>(H))};
        if (r.w() < 16.0 || r.h() < 12.0) continue;
        if (r.w() > W * 0.96 && r.h() > H * 0.94) continue;
        bool dup = false;
        for (const auto& ex : keptRects) {
          if (rectOverlapRatio(r, ex) > 0.65 && rectOverlapRatio(ex, r) > 0.65) {
            dup = true;
            break;
          }
        }
        if (dup) continue;
        keptRects.push_back(r);
        DocLayoutBox lb;
        lb.pageIndex = pageIndex;
        lb.x0 = r.x0 / static_cast<double>(W);
        lb.y0 = r.y0 / static_cast<double>(H);
        lb.x1 = r.x1 / static_cast<double>(W);
        lb.y1 = r.y1 / static_cast<double>(H);
        lb.kind = mapGuiKind(reg.label, r);
        lb.readingOrder = reg.readingOrder >= 0 ? reg.readingOrder : static_cast<int>(out.size());
        out.push_back(std::move(lb));
      }
      if (!out.empty()) return out;
    } catch (const Cancelled&) {
      throw;
    } catch (...) {
    }
  }

  // Morphological fallback when PP-DocLayoutV4 is not installed: wired tables + color graphics + text blocks.
  cv::Mat gray, bin;
  cv::cvtColor(pageBgr, gray, cv::COLOR_BGR2GRAY);
  cv::adaptiveThreshold(~gray, bin, 255, cv::ADAPTIVE_THRESH_MEAN_C, cv::THRESH_BINARY, 15, -6);

  // 1) Wired tables
  cv::Mat hL = bin.clone(), vL = bin.clone();
  cv::morphologyEx(hL, hL, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(std::max(30, W / 18), 1)));
  cv::morphologyEx(vL, vL, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, std::max(30, H / 24))));
  cv::Mat joints = hL & vL;
  cv::Mat gridM = hL | vL;
  cv::dilate(gridM, gridM, cv::getStructuringElement(cv::MORPH_RECT, cv::Size(11, 11)));
  std::vector<std::vector<cv::Point>> cnts;
  cv::findContours(gridM, cnts, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);
  std::vector<RectD> usedRects;
  for (const auto& c : cnts) {
    const cv::Rect rc = cv::boundingRect(c);
    if (rc.width < W * 0.25 || rc.height < 64 || cv::countNonZero(joints(rc)) < 6) continue;
    RectD r{static_cast<double>(rc.x), static_cast<double>(rc.y),
            static_cast<double>(rc.x + rc.width), static_cast<double>(rc.y + rc.height)};
    usedRects.push_back(r);
    out.push_back({pageIndex, r.x0 / W, r.y0 / H, r.x1 / W, r.y1 / H, "table",
                   static_cast<int>(out.size())});
  }

  // 2) Clustered text blocks outside detected tables
  cv::Mat txtMask = bin.clone();
  for (const auto& r : usedRects) {
    cv::Rect rc(static_cast<int>(r.x0), static_cast<int>(r.y0),
                std::max(1, static_cast<int>(r.w())), std::max(1, static_cast<int>(r.h())));
    rc &= cv::Rect(0, 0, W, H);
    if (rc.width > 0 && rc.height > 0) txtMask(rc).setTo(0);
  }
  cv::dilate(txtMask, txtMask,
             cv::getStructuringElement(cv::MORPH_RECT,
                                       cv::Size(std::max(16, W / 40), std::max(8, H / 85))));
  cnts.clear();
  cv::findContours(txtMask, cnts, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);
  for (const auto& c : cnts) {
    const cv::Rect rc = cv::boundingRect(c);
    if (rc.width < W * 0.08 || rc.height < 16 || (rc.width > W * 0.96 && rc.height > H * 0.94)) {
      continue;
    }
    out.push_back({pageIndex, static_cast<double>(rc.x) / W, static_cast<double>(rc.y) / H,
                   static_cast<double>(rc.x + rc.width) / W,
                   static_cast<double>(rc.y + rc.height) / H, "text",
                   static_cast<int>(out.size())});
  }
  std::sort(out.begin(), out.end(), [](const DocLayoutBox& a, const DocLayoutBox& b) {
    if (std::fabs(a.y0 - b.y0) > 0.02) return a.y0 < b.y0;
    return a.x0 < b.x0;
  });
  for (size_t i = 0; i < out.size(); ++i) out[i].readingOrder = static_cast<int>(i);
  return out;
}

}  // namespace tr
