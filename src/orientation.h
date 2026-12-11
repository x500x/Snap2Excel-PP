// Automatic page-orientation correction for the self (native CV) table pipeline.
//
// Scanned documents are sometimes rotated 90/180/270 degrees. The downstream
// pipeline (SLANet at 488 px, RT-DETR cells at 640x640) is orientation-sensitive
// and misreads a rotated table. This header probes the page cheaply with text
// detection only (no recognition, no table models) and, ONLY when the whole page
// is clearly rotated, reports the clockwise rotation to apply before every stage.
//
// Design goals:
//   * General: decisions come from the distribution of detected text-box aspect
//     ratios, not from any specific document/category.
//   * Zero effect on upright pages: an upright page has a dominant horizontal
//     text layout, so decideOrientation() returns 0 before any rotation — the
//     caller then feeds the original cv::Mat through unchanged (golden parity).
//   * Distinguish whole-page rotation from an upright table that merely has some
//     vertical header text: a whole rotated page is dominated by vertical boxes
//     (vFrac near 1.0), whereas vertical headers are a minority.
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

namespace tr {
namespace orientation {

struct Config {
  int minBoxes = 8;              // statistical floor; fewer => do not judge
  double vFracEnter = 0.65;      // fraction of vertical boxes to treat page as rotated
  double hFracMaxV = 0.30;       // max horizontal fraction still allowed when rotated
  double hFracH = 0.60;          // fraction of horizontal boxes to treat page as upright
  double aspect = 1.4;           // per-box width/height (or h/w) ratio to call it H/V
  double minBoxScore = 0.5;      // ignore weak detections in the vote
  int minBoxSide = 6;            // ignore slivers
  int recSampleK = 6;            // crops per direction/180 test
  double recConfMargin = 0.06;   // CW vs CCW confidence margin
  double dbMeanFastPath = 0.55;  // upright quick path: skip the 180 test
  double conf180Gain = 0.10;     // 180 accepted only if conf improves by this
  double scoreMargin = 0.15;     // commit only with an absolute orientation-score gain
  double scoreRatio = 1.5;       // ... and a relative gain
  int probeMaxSide = 1024;       // downscale the probe copy to this long side
};

struct Stats {
  int n = 0;          // boxes that passed the filters
  double hFrac = 0.0; // fraction wider-than-tall
  double vFrac = 0.0; // fraction taller-than-wide
  double meanDb = 0.0;
};

inline Stats analyzeBoxes(const std::vector<std::vector<cv::Point>>& polys,
                          const std::vector<double>& scores, const Config& cfg) {
  Stats st;
  double sumScore = 0.0;
  int counted = 0, horiz = 0, vert = 0;
  for (size_t i = 0; i < polys.size(); ++i) {
    const auto& p = polys[i];
    if (p.size() < 2) continue;
    int minX = p[0].x, maxX = p[0].x, minY = p[0].y, maxY = p[0].y;
    for (const auto& q : p) {
      minX = std::min(minX, q.x);
      maxX = std::max(maxX, q.x);
      minY = std::min(minY, q.y);
      maxY = std::max(maxY, q.y);
    }
    const int w = maxX - minX;
    const int h = maxY - minY;
    if (w < cfg.minBoxSide || h < cfg.minBoxSide) continue;
    const double sc = i < scores.size() ? scores[i] : 1.0;
    if (sc < cfg.minBoxScore) continue;
    ++counted;
    sumScore += sc;
    const double ar = h > 0 ? (double)w / (double)h : 1.0;
    if (ar >= cfg.aspect) ++horiz;
    else if (ar <= 1.0 / cfg.aspect) ++vert;
  }
  st.n = counted;
  if (counted > 0) {
    st.hFrac = (double)horiz / counted;
    st.vFrac = (double)vert / counted;
    st.meanDb = sumScore / counted;
  }
  return st;
}

// Higher when the page looks upright: most boxes are horizontal and detection is
// confident. Used to accept a rotation only when it clearly beats the original.
inline double orientationScore(const Stats& s) {
  return s.hFrac * (s.meanDb > 0.0 ? s.meanDb : 1.0);
}

inline cv::Mat rotateMat(const cv::Mat& in, int clockwiseDeg) {
  cv::Mat out;
  switch (clockwiseDeg) {
    case 90: cv::rotate(in, out, cv::ROTATE_90_CLOCKWISE); return out;
    case 180: cv::rotate(in, out, cv::ROTATE_180); return out;
    case 270: cv::rotate(in, out, cv::ROTATE_90_COUNTERCLOCKWISE); return out;
    default: return in;
  }
}

struct OrientationDecision {
  int degrees = 0;   // clockwise rotation to apply (0/90/180/270)
  int axis = 0;      // 0 unknown, 1 vertical text, 2 horizontal text
  Stats stats;
  double origScore = 0.0;
  double candScore = 0.0;
  const char* reason = "";
};

// det: returns polygons + per-box scores for one image.
// rec: recognizes a batch of crops -> (text, score).
using DetFn = std::function<std::vector<std::vector<cv::Point>>(const cv::Mat&, std::vector<double>*)>;
using RecFn = std::function<std::vector<std::pair<std::string, double>>(const std::vector<cv::Mat>&)>;

inline cv::Mat downscaleToLongSide(const cv::Mat& bgr, int maxSide) {
  const int m = std::max(bgr.rows, bgr.cols);
  if (m <= maxSide) return bgr;
  const double s = (double)maxSide / (double)m;
  cv::Mat out;
  cv::resize(bgr, out,
             cv::Size(std::max(1, (int)std::lround(bgr.cols * s)),
                      std::max(1, (int)std::lround(bgr.rows * s))),
             0, 0, cv::INTER_AREA);
  return out;
}

inline cv::Mat axisCrop(const cv::Mat& img, const std::vector<cv::Point>& pts, int pad) {
  int x1 = pts[0].x, y1 = pts[0].y, x2 = x1, y2 = y1;
  for (const auto& p : pts) {
    x1 = std::min(x1, p.x);
    x2 = std::max(x2, p.x);
    y1 = std::min(y1, p.y);
    y2 = std::max(y2, p.y);
  }
  x1 = std::max(0, x1 - pad);
  y1 = std::max(0, y1 - pad);
  x2 = std::min(img.cols, x2 + pad);
  y2 = std::min(img.rows, y2 + pad);
  if (x2 <= x1 || y2 <= y1) return {};
  return img(cv::Rect(x1, y1, x2 - x1, y2 - y1)).clone();
}

// Mean recognition confidence of the strongest detections after applying `deg`.
// Returns < 0 when nothing usable was detected/recognized.
inline double recConfidence(const cv::Mat& base, int deg, const DetFn& det, const RecFn& rec,
                            const Config& cfg, const std::atomic<bool>* cancel) {
  const cv::Mat rot = rotateMat(base, deg);
  std::vector<double> scores;
  auto polys = det(rot, &scores);
  if (cancel && cancel->load()) return -1.0;
  if (polys.empty()) return -1.0;
  std::vector<size_t> idx(polys.size());
  for (size_t i = 0; i < idx.size(); ++i) idx[i] = i;
  std::sort(idx.begin(), idx.end(), [&](size_t a, size_t b) {
    return (a < scores.size() ? scores[a] : 0.0) > (b < scores.size() ? scores[b] : 0.0);
  });
  std::vector<cv::Mat> crops;
  for (size_t k = 0; k < idx.size() && (int)crops.size() < cfg.recSampleK; ++k) {
    cv::Mat c = axisCrop(rot, polys[idx[k]], 3);
    if (!c.empty()) crops.push_back(c);
  }
  if (crops.empty()) return -1.0;
  auto res = rec(crops);
  double sum = 0.0;
  int cnt = 0;
  for (const auto& r : res) {
    if (!r.first.empty()) {
      sum += r.second;
      ++cnt;
    }
  }
  if (cnt == 0) return -1.0;
  return sum / cnt;
}

inline Stats statsForRotation(const cv::Mat& base, int deg, const DetFn& det, const Config& cfg,
                              const std::atomic<bool>* cancel) {
  std::vector<double> scores;
  auto polys = det(rotateMat(base, deg), &scores);
  (void)cancel;
  return analyzeBoxes(polys, scores, cfg);
}

inline OrientationDecision decideOrientation(const cv::Mat& bgr, const DetFn& det, const RecFn& rec,
                                             const Config& cfg,
                                             const std::atomic<bool>* cancel) {
  OrientationDecision d;
  const cv::Mat base = downscaleToLongSide(bgr, cfg.probeMaxSide);

  std::vector<double> s0;
  auto p0 = det(base, &s0);
  d.stats = analyzeBoxes(p0, s0, cfg);
  if (cancel && cancel->load()) {
    d.reason = "cancel";
    return d;
  }
  if (d.stats.n < cfg.minBoxes) {
    d.reason = "too_few_boxes";
    return d;
  }

  const bool vertical = (d.stats.vFrac >= cfg.vFracEnter && d.stats.hFrac <= cfg.hFracMaxV);
  const bool horizontal = (d.stats.hFrac >= cfg.hFracH);
  if (!vertical && !horizontal) {
    d.reason = "ambiguous_axis";
    return d;
  }

  if (vertical) {
    d.axis = 1;
    const double c90 = recConfidence(base, 90, det, rec, cfg, cancel);
    const double c270 = recConfidence(base, 270, det, rec, cfg, cancel);
    if (cancel && cancel->load()) {
      d.reason = "cancel";
      return d;
    }
    int cand = (c90 >= c270) ? 90 : 270;
    const double best = std::max(c90, c270);
    const double other = std::min(c90, c270);
    if (best < 0.0) {
      d.reason = "no_rec";
      return d;
    }
    if (best - other < cfg.recConfMargin) {
      d.reason = "dir_ambiguous";
      return d;
    }
    const Stats stc = statsForRotation(base, cand, det, cfg, cancel);
    d.origScore = orientationScore(d.stats);
    d.candScore = orientationScore(stc);
    if (!(d.candScore >= d.origScore + cfg.scoreMargin &&
          d.candScore >= cfg.scoreRatio * d.origScore)) {
      d.reason = "no_gain";
      return d;
    }
    d.degrees = cand;
    d.reason = "vertical_rotated";
    return d;
  }

  // Horizontal text layout: distinguish 0 from 180 without paying recognition on
  // every upright page (fast path when detection is already confident).
  d.axis = 2;
  if (d.stats.meanDb >= cfg.dbMeanFastPath) {
    d.reason = "upright_fast";
    return d;
  }
  const double c0 = recConfidence(base, 0, det, rec, cfg, cancel);
  const double c180 = recConfidence(base, 180, det, rec, cfg, cancel);
  if (cancel && cancel->load()) {
    d.reason = "cancel";
    return d;
  }
  if (c180 - c0 >= cfg.conf180Gain) {
    const Stats stc = statsForRotation(base, 180, det, cfg, cancel);
    d.origScore = orientationScore(d.stats);
    d.candScore = orientationScore(stc);
    if (d.candScore >= d.origScore + cfg.scoreMargin) {
      d.degrees = 180;
      d.reason = "horizontal_180";
      return d;
    }
  }
  d.reason = "upright";
  return d;
}

}  // namespace orientation
}  // namespace tr
