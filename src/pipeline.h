#pragma once
// End-to-end table recognition pipeline, mirroring paddlex 3.8.0
// TableRecognitionPipelineV2 (use_layout_detection=False, no doc preprocessor).
#include <opencv2/core.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <cmath>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "models.h"
#include "profile.h"

namespace tr {

// ---------------------------------------------------------------------------
// Table classification (PP-LCNet_x1_0_table_cls)
// ---------------------------------------------------------------------------
class ClsModel {
 public:
  explicit ClsModel(const std::string& dir, EngineOptions opt = EngineOptions{})
      : eng_(dir, opt) {
    YamlPtr y = loadYaml(dir + "/inference.yml");
    const auto& pp = y->at("PostProcess").at("Topk");
    if (pp.has("label_list"))
      for (const auto& e : pp.at("label_list").seq) labels_.push_back(e->str());
  }

  // Returns the label and confidence score of the argmax prediction.
  std::pair<std::string, double> classifyWithScore(const cv::Mat& bgrIn) {
    // ResizeImage resize_short=256, CropImage size=224 (center), Normalize, ToCHW.
    // Resizing before the BGR->RGB swap avoids a full-resolution colour copy; resize is
    // per-channel, so the two operations commute exactly.
    int h = bgrIn.rows, w = bgrIn.cols;
    double scale = 256.0 / std::min(h, w);
    int hResize = (int)pyRound(h * scale);
    int wResize = (int)pyRound(w * scale);
    cv::Mat resizedBgr, resized;
    cv::resize(bgrIn, resizedBgr, cv::Size(wResize, hResize));
    cv::cvtColor(resizedBgr, resized, cv::COLOR_BGR2RGB);  // ReadImage(format="RGB")

    int cw = 224, ch = 224;
    int x1 = std::max(0, (resized.cols - cw) / 2);
    int y1 = std::max(0, (resized.rows - ch) / 2);
    cv::Mat cropped = resized(cv::Rect(x1, y1, cw, ch)).clone();

    cv::Mat f;
    cropped.convertTo(f, CV_32FC3);
    std::vector<cv::Mat> chans;
    cv::split(f, chans);
    const double mean[3] = {0.485, 0.456, 0.406};
    const double stdv[3] = {0.229, 0.224, 0.225};
    for (int c = 0; c < 3; ++c) {
      float alpha = (float)((1.0 / 255.0) / stdv[c]);
      float beta = (float)(-mean[c] / stdv[c]);
      chans[c] = chans[c] * alpha + beta;
    }
    Tensor in;
    in.shape = {1, 3, ch, cw};
    in.data.resize((size_t)3 * ch * cw);
    for (int c = 0; c < 3; ++c)
      std::memcpy(in.data.data() + (size_t)c * ch * cw, chans[c].ptr<float>(),
                  sizeof(float) * (size_t)ch * cw);

    Tensor out = eng_.runSingle(in);
    int best = 0;
    for (int i = 1; i < (int)out.data.size(); ++i)
      if (out.data[i] > out.data[best]) best = i;
    const double score = out.data.empty() ? 0.0 : (double)out.data[best];
    const std::string label = labels_.empty() ? std::to_string(best) : labels_[best];
    return {label, score};
  }

  // Returns the label of the argmax score.
  std::string classify(const cv::Mat& bgrIn) {
    return classifyWithScore(bgrIn).first;
  }

 private:
  Engine eng_;
  std::vector<std::string> labels_;
};

// ---------------------------------------------------------------------------
// Table cell detection (RT-DETR-L)
// ---------------------------------------------------------------------------
class CellDetModel {
 public:
  explicit CellDetModel(const std::string& dir, EngineOptions opt = EngineOptions{})
      : eng_(dir, opt) {
    YamlPtr y = loadYaml(dir + "/inference.yml");
    if (y->has("label_list"))
      for (const auto& e : y->at("label_list").seq) labels_.push_back(e->str());
  }

  // Returns cell boxes [x1,y1,x2,y2] filtered by score, in original image coordinates.
  std::vector<Box> detect(const cv::Mat& bgrIn, double threshold) {
    int h = bgrIn.rows, w = bgrIn.cols;
    const int target = 640;
    // Resize (keep_ratio=False) -> (640, 640); Normalize none; Permute. Resizing before
    // the colour swap keeps a full-resolution copy of the image out of memory; resize is
    // per-channel, so the result is identical.
    cv::Mat resizedBgr, resized;
    cv::resize(bgrIn, resizedBgr, cv::Size(target, target), 0, 0, cv::INTER_CUBIC);
    cv::cvtColor(resizedBgr, resized, cv::COLOR_BGR2RGB);  // ReadImage(format="RGB")

    Tensor img;
    img.shape = {1, 3, target, target};
    img.data.resize((size_t)3 * target * target);
    std::vector<cv::Mat> chans;
    cv::split(resized, chans);
    for (int c = 0; c < 3; ++c) {
      const uint8_t* src = chans[c].ptr<uint8_t>();
      float* dst = img.data.data() + (size_t)c * target * target;
      for (size_t k = 0; k < (size_t)target * target; ++k) dst[k] = (float)src[k] * (1.0f / 255.0f);
    }

    Tensor imShape;
    imShape.shape = {1, 2};
    imShape.data = {(float)target, (float)target};
    // ToBatch reverses scale_factors -> [h_scale, w_scale].
    Tensor scaleFactor;
    scaleFactor.shape = {1, 2};
    scaleFactor.data = {(float)target / h, (float)target / w};

    auto outs = eng_.run({{"im_shape", imShape}, {"image", img}, {"scale_factor", scaleFactor}});
    const Tensor& boxes = outs[0];  // (N, 6) [cls, score, x1, y1, x2, y2]
    std::vector<Box> result;
    int n = boxes.shape[0];
    for (int i = 0; i < n; ++i) {
      double cls = boxes.data[(size_t)i * 6 + 0];
      double score = boxes.data[(size_t)i * 6 + 1];
      if (!(score > threshold) || !(cls > -1)) continue;
      double x1 = boxes.data[(size_t)i * 6 + 2];
      double y1 = boxes.data[(size_t)i * 6 + 3];
      double x2 = boxes.data[(size_t)i * 6 + 4];
      double y2 = boxes.data[(size_t)i * 6 + 5];
      x1 = std::max(0.0, x1);
      y1 = std::max(0.0, y1);
      x2 = std::min((double)w, x2);
      y2 = std::min((double)h, y2);
      if (x2 <= x1 || y2 <= y1) continue;
      result.push_back({x1, y1, x2, y2});
    }
    return result;
  }

 private:
  Engine eng_;
  std::vector<std::string> labels_;
};

// ---------------------------------------------------------------------------
// OCR pipeline (detect -> sort -> crop -> recognize)
// ---------------------------------------------------------------------------
struct OcrBox {
  std::vector<cv::Point> poly;  // 4 int points
  Box rect;                     // bounding rect (int)
  std::string text;
  double score = 0;
};

// SortQuadBoxes: sort by (y of first point, x of first point), then bubble neighbouring
// boxes whose first-point y differ by less than an adaptive row tolerance to the left.
inline std::vector<std::vector<cv::Point>> sortQuadBoxes(std::vector<std::vector<cv::Point>> polys) {
  double rowTol = 10.0;
  if (polys.size() >= 3) {
    std::vector<double> heights;
    heights.reserve(polys.size());
    for (const auto& poly : polys) {
      if (poly.empty()) continue;
      int minY = poly[0].y, maxY = poly[0].y;
      for (const auto& p : poly) {
        minY = std::min(minY, p.y);
        maxY = std::max(maxY, p.y);
      }
      if (maxY > minY) heights.push_back((double)(maxY - minY));
    }
    if (!heights.empty()) {
      std::sort(heights.begin(), heights.end());
      rowTol = std::clamp(heights[heights.size() / 2] * 0.45, 6.0, 25.0);
    }
  }
  std::stable_sort(polys.begin(), polys.end(),
                   [](const std::vector<cv::Point>& a, const std::vector<cv::Point>& b) {
                     if (a[0].y != b[0].y) return a[0].y < b[0].y;
                     return a[0].x < b[0].x;
                   });
  int n = (int)polys.size();
  for (int i = 0; i < n - 1; ++i) {
    for (int j = i; j >= 0; --j) {
      if ((double)std::abs(polys[j + 1][0].y - polys[j][0].y) < rowTol &&
          polys[j + 1][0].x < polys[j][0].x)
        std::swap(polys[j], polys[j + 1]);
      else
        break;
    }
  }
  return polys;
}

class OcrPipeline {
 public:
  // `reuseModels` keeps det/rec loaded between run() calls (batch mode). When false the
  // two are constructed one after the other and never alive at once: detection's
  // activation tensors are the largest transient in the whole pipeline, so the
  // recognizer's weights must not be resident while it runs.
  OcrPipeline(const std::string& detDir, const std::string& recDir, bool reuseModels = false,
              EngineOptions detOpt = EngineOptions{}, EngineOptions recOpt = EngineOptions{},
              int recWorkers = 0, int highResDetLimit = 1440, bool refine = false)
      : detDir_(detDir),
        recDir_(recDir),
        reuseModels_(reuseModels),
        detOpt_(detOpt),
        recOpt_(recOpt),
        recWorkers_(recWorkers),
        highResDetLimit_(highResDetLimit),
        refine_(refine) {}

  void setRefine(bool refine) { refine_ = refine; }

  // True for images so tall that DB detection must run on horizontal bands (see
  // detectTextPolys). Callers also use this to enable rule-based table recovery.
  static bool isExtremeTall(int rows, int cols) {
    return rows >= 3000 && (double)rows >= 3.0 * (double)cols;
  }

  struct RunOptions {
    bool isPdfPage = false;         // PDF-tuned det resolution, zero-blur crop, blank skip & parallel refinement
    int pdfDetLimit = 1600;         // DB det long-side limit for cropped PDF pages
    double pdfRefineThresh = 0.88;  // re-recognize PDF crops scoring below this threshold
    int pdfRefineMaxBoxes = 48;     // cap refined crops per page to bound latency
  };

  // `refinePolys` runs on the detected polygons before cropping; the caller uses it
  // to split a line of text that crossed a drawn column rule in a downscaled scan.
  using PolyRefiner = std::function<std::vector<std::vector<cv::Point>>(
      const cv::Mat&, const std::vector<std::vector<cv::Point>>&)>;
  std::vector<OcrBox> run(const cv::Mat& bgr,
                          const std::function<void(int done, int total)>& onRecProgress = nullptr,
                          const std::atomic<bool>* cancel = nullptr,
                          const PolyRefiner& refinePolys = nullptr,
                          const RunOptions& runOpt = RunOptions{}) {
    std::vector<std::vector<cv::Point>> polys;
    {
      if (!det_) {
        StageTimer lt("load_det");
        det_ = std::make_unique<DetModel>(detDir_, detOpt_);
      }
      // Effective params from table_recognition_v2.yaml GeneralOCR TextDetection.
      det_->config().limitSideLen = 960;
      det_->config().limitType = "max";
      det_->config().maxSideLimit = 4000;
      // A 960-px long side shrinks a high-resolution A4 scan ~4x: single small glyphs
      // (e.g. a one-digit weight) fall out of the DB score map, and text lines that
      // nearly touch a column rule merge across it. Later stages address original
      // pixels, so only detection needs the extra detail. Ordinary screenshots stay
      // on the PaddleX default; the cap keeps the det activation memory bounded.
      const int longSide = std::max(bgr.rows, bgr.cols);
      if (longSide > 1600) {
        det_->config().limitSideLen = highResDetLimit_;
      }
      det_->config().thresh = 0.3;
      det_->config().boxThresh = 0.4;
      det_->config().unclipRatio = 1.5;
      std::vector<double> scores;
      {
        StageTimer rt("run_det");
        polys = detectTextPolys(bgr, cancel, refinePolys, &scores);
      }
      if (!reuseModels_) det_.reset();
    }
    if (cancel && cancel->load()) return {};
    polys = sortQuadBoxes(polys);

    // Compute median text box height to protect narrow single-glyph cells from false
    // 90-degree vertical rotation in cropByQuad.
    double medianBoxHeight = 0.0;
    if (polys.size() >= 3) {
      std::vector<double> heights;
      heights.reserve(polys.size());
      for (const auto& poly : polys) {
        if (poly.empty()) continue;
        int minY = poly[0].y, maxY = poly[0].y;
        for (const auto& p : poly) {
          minY = std::min(minY, p.y);
          maxY = std::max(maxY, p.y);
        }
        if (maxY > minY) heights.push_back((double)(maxY - minY));
      }
      if (!heights.empty()) {
        std::sort(heights.begin(), heights.end());
        medianBoxHeight = heights[heights.size() / 2];
      }
    }

    // Fast blank/uniform-crop check used only for rasterized PDF pages to skip false-positive
    // empty boxes on faint grid intersections before invoking RecModel.
    auto isBlankCrop = [](const cv::Mat& m) -> bool {
      if (m.empty() || m.rows < 2 || m.cols < 2) return true;
      int lo = 255, hi = 0;
      const int stepY = std::max(1, m.rows / 12);
      const int stepX = std::max(1, m.cols / 32);
      for (int y = 0; y < m.rows; y += stepY) {
        const uchar* p = m.ptr<uchar>(y);
        for (int x = 0; x < m.cols; x += stepX) {
          const int lum = (p[3 * x] + 2 * p[3 * x + 1] + p[3 * x + 2]) >> 2;
          if (lum < lo) lo = lum;
          if (lum > hi) hi = lum;
          if (hi - lo >= 14) return false;
        }
      }
      return (hi - lo) < 14;
    };

    // Crop every poly, sort crops by aspect ratio, recognize, then map back.
    struct Item { int idx; double ratio; };
    std::vector<Item> order;
    order.reserve(polys.size());
    std::vector<cv::Mat> crops(polys.size());
    for (int i = 0; i < (int)polys.size(); ++i) {
      crops[(size_t)i] = runOpt.isPdfPage ? cropByQuadPdf(bgr, polys[(size_t)i], medianBoxHeight)
                                          : cropByQuad(bgr, polys[(size_t)i], medianBoxHeight);
      if (runOpt.isPdfPage && isBlankCrop(crops[(size_t)i])) continue;
      double ratio = (double)crops[(size_t)i].cols / (double)std::max(1, crops[(size_t)i].rows);
      order.push_back({i, ratio});
    }
    std::stable_sort(order.begin(), order.end(),
                     [](const Item& a, const Item& b) { return a.ratio < b.ratio; });

    const int total = (int)order.size();
    if (onRecProgress) onRecProgress(0, total);
    if (cancel && cancel->load()) return {};

    if (!rec_) {
      StageTimer lt("load_rec");
      // Recognition is a stream of many tiny crops: one crop under-utilizes the CPU, so
      // throughput comes from running several crops at once on predictor clones rather
      // than from intra-op threads (which add OMP dispatch overhead per 48-px crop).
      // Each clone is therefore single-threaded, and the number of clones scales with
      // the physical cores.
      const int workers = recWorkers_ > 0 ? recWorkers_ : detectHardwareProfile().recWorkers;
      EngineOptions opt = recOpt_;
      opt.threads = 1;
      rec_ = std::make_unique<RecModel>(recDir_, opt);
      rec_->setWorkers(workers);
    }
    std::vector<RecModel::Result> results(polys.size());
    {
      StageTimer rt("run_rec");
      rt.note("boxes=" + std::to_string(total));
      // Crops are recognized in parallel by predictor clones. Each item is still a
      // batch-of-one through recPreprocessOne, so every crop's input tensor (and thus
      // its output) is identical to the sequential path.
      std::vector<cv::Mat> orderedCrops;
      orderedCrops.reserve((size_t)total);
      for (const auto& it : order) orderedCrops.push_back(crops[it.idx]);
      std::vector<RecModel::Result> ordered = rec_->recognizeMany(
          orderedCrops, cancel, [&](int done, int all) {
            if (onRecProgress) onRecProgress(done, all);
          });
      if (ordered.empty() && total > 0) {
        if (!reuseModels_) rec_.reset();
        return {};
      }
      for (int k = 0; k < total; ++k) results[order[k].idx] = std::move(ordered[(size_t)k]);

      // Selective high-fidelity refinement for low-confidence crops.
      // Runs on rasterized PDF pages, when --enhance-refine is opted in, OR automatically
      // when the recognizer's own CTC confidence distribution signals a genuinely degraded
      // image (blur, low-res downscale, heavy JPEG compression, or faded ink). Clean digital
      // screenshots and Golden Tests (mean score ~0.97+) never trip the degraded gate.
      int nonEmptyRec = 0;
      int lowConfRec = 0;
      double scoreSum = 0.0;
      for (int i = 0; i < (int)polys.size(); ++i) {
        if (results[(size_t)i].text.empty()) continue;
        ++nonEmptyRec;
        scoreSum += results[(size_t)i].score;
        if (results[(size_t)i].score < 0.85) ++lowConfRec;
      }
      const double meanRecScore = nonEmptyRec > 0 ? (scoreSum / (double)nonEmptyRec) : 1.0;
      const double lowConfRatio = nonEmptyRec > 0 ? ((double)lowConfRec / (double)nonEmptyRec) : 0.0;
      const bool autoDegradedRefine =
          !runOpt.isPdfPage && nonEmptyRec >= 6 &&
          ((lowConfRec >= 4 && lowConfRatio >= 0.20) || meanRecScore < 0.88);
      const bool doRefine = refine_ || runOpt.isPdfPage || autoDegradedRefine;
      if (doRefine && total > 0) {
        const double scoreThresh =
            runOpt.isPdfPage ? runOpt.pdfRefineThresh : (autoDegradedRefine ? 0.88 : 0.85);
        const int maxBoxes =
            runOpt.isPdfPage ? runOpt.pdfRefineMaxBoxes : (autoDegradedRefine ? 128 : 24);
        const double minGain = (runOpt.isPdfPage || autoDegradedRefine) ? 0.02 : 0.03;

        std::vector<int> candIdx;
        std::vector<cv::Mat> candCrops;
        candIdx.reserve((size_t)maxBoxes);
        candCrops.reserve((size_t)maxBoxes);
        for (int i = 0; i < (int)polys.size() && (int)candIdx.size() < maxBoxes; ++i) {
          if (results[(size_t)i].text.empty() || results[(size_t)i].score >= scoreThresh) continue;
          cv::Mat padded;
          if (runOpt.isPdfPage || autoDegradedRefine) {
            int yMin = polys[(size_t)i][0].y, yMax = yMin;
            for (const auto& p : polys[(size_t)i]) {
              yMin = std::min(yMin, p.y);
              yMax = std::max(yMax, p.y);
            }
            const int bh = std::max(1, yMax - yMin);
            const int padX = std::clamp(bh / 5, 2, 6);
            const int padY = std::clamp(bh / 8, 1, 4);
            padded = cropByQuadPaddedXY(bgr, polys[(size_t)i], padX, padY, medianBoxHeight);
          } else {
            padded = cropByQuadPadded(bgr, polys[(size_t)i], 2, medianBoxHeight);
          }
          if (padded.empty()) continue;
          candIdx.push_back(i);
          candCrops.push_back(std::move(padded));
        }
        if (!candCrops.empty()) {
          std::vector<RecModel::Result> refined = rec_->recognizeManyEnhanced(candCrops, cancel);
          if (refined.size() == candIdx.size()) {
            for (size_t k = 0; k < candIdx.size(); ++k) {
              const int idx = candIdx[k];
              if (!refined[k].text.empty() && refined[k].score > results[(size_t)idx].score + minGain) {
                results[(size_t)idx] = std::move(refined[k]);
              }
            }
          }
        }
      }
    }
    if (!reuseModels_) rec_.reset();

    std::vector<OcrBox> out;
    for (int i = 0; i < (int)polys.size(); ++i) {
      // text_rec_score_thresh = 0: keep everything (including empty text with score 0).
      if (results[i].score < 0.0) continue;
      OcrBox b;
      b.poly = polys[i];
      int x1 = b.poly[0].x, x2 = b.poly[0].x, y1 = b.poly[0].y, y2 = b.poly[0].y;
      for (const auto& p : b.poly) {
        x1 = std::min(x1, p.x); x2 = std::max(x2, p.x);
        y1 = std::min(y1, p.y); y2 = std::max(y2, p.y);
      }
      b.rect = {(double)x1, (double)y1, (double)x2, (double)y2};
      b.text = results[i].text;
      b.score = results[i].score;
      out.push_back(std::move(b));
    }
    return out;
  }

  // Text-detection-only probe used by the page-orientation step. Loads det_ like run()
  // but skips recognition and all table stages, honoring the same DB config so the probe
  // sees what run() would see. Its polygons are advisory only and are never fed back into
  // run(), so upright-page detection/output is unchanged.
  std::vector<std::vector<cv::Point>> detectOnly(const cv::Mat& bgr, std::vector<double>* scores,
                                                 const std::atomic<bool>* cancel = nullptr) {
    if (!det_) {
      StageTimer lt("load_det");
      det_ = std::make_unique<DetModel>(detDir_, detOpt_);
    }
    det_->config().limitSideLen = 960;
    det_->config().limitType = "max";
    det_->config().maxSideLimit = 4000;
    const int longSide = std::max(bgr.rows, bgr.cols);
    if (longSide > 1600) det_->config().limitSideLen = highResDetLimit_;
    det_->config().thresh = 0.3;
    det_->config().boxThresh = 0.4;
    det_->config().unclipRatio = 1.5;
    std::vector<std::vector<cv::Point>> polys = detectTextPolys(bgr, cancel, {}, scores);
    if (!reuseModels_) det_.reset();
    return polys;
  }

  // Recognizes pre-cropped BGR text patches directly (used by MinerU fill_blank_rec).
  std::vector<std::pair<std::string, double>> recognizeCrops(
      const std::vector<cv::Mat>& crops, const std::atomic<bool>* cancel = nullptr) {
    std::vector<std::pair<std::string, double>> out;
    if (crops.empty()) return out;
    if (!rec_) {
      StageTimer lt("load_rec");
      const int workers = recWorkers_ > 0 ? recWorkers_ : detectHardwareProfile().recWorkers;
      EngineOptions opt = recOpt_;
      opt.threads = 1;
      rec_ = std::make_unique<RecModel>(recDir_, opt);
      rec_->setWorkers(workers);
    }
    std::vector<RecModel::Result> res = rec_->recognizeMany(crops, cancel);
    if (!reuseModels_) rec_.reset();
    out.reserve(res.size());
    for (auto& r : res) out.emplace_back(std::move(r.text), r.score);
    return out;
  }

 private:
  // DB detection resizes the long side to limitSideLen, so an extreme-aspect image
  // (e.g. an 11k-px scrolling screenshot) collapses to ~200 px wide and every glyph
  // disappears before detection. For such images detection runs on full-width bands;
  // each band's long side stays near the image width (0.8-0.9 scale), and the polygons
  // are translated back to full-image coordinates so every downstream stage is unchanged.
  static constexpr int kDetTileCoreHeight = 1024;  // rows owned by one band
  static constexpr int kDetTilePad = 256;          // context above/below the core

  // Returns DB polygons in full-image coordinates. `refinePolys` runs on the image the
  // polygons were detected on, before the band offset is added.
  std::vector<std::vector<cv::Point>> detectTextPolys(
      const cv::Mat& bgr, const std::atomic<bool>* cancel,
      const PolyRefiner& refinePolys, std::vector<double>* scores) {
    if (!isExtremeTall(bgr.rows, bgr.cols)) {
      std::vector<std::vector<cv::Point>> out = det_->run(bgr, scores);
      if (cancel && cancel->load()) return {};
      if (refinePolys) out = refinePolys(bgr, out);
      return out;
    }

    const int H = bgr.rows;
    // splitPolygonsAtGridRules returns early when the image's long side is <= 1600, so
    // narrow tall images keep the old whole-image refine to preserve behavior.
    const bool refinePerBand = bgr.cols > 1600;
    std::vector<std::vector<cv::Point>> out;
    for (int coreTop = 0; coreTop < H; coreTop += kDetTileCoreHeight) {
      if (cancel && cancel->load()) return {};
      const int coreBot = std::min(H, coreTop + kDetTileCoreHeight);
      const int bandTop = std::max(0, coreTop - kDetTilePad);
      const int bandBot = std::min(H, coreBot + kDetTilePad);
      const cv::Mat band = bgr.rowRange(bandTop, bandBot);
      std::vector<double> bandScores;
      std::vector<std::vector<cv::Point>> bp = det_->run(band, &bandScores);
      if (refinePerBand && refinePolys) bp = refinePolys(band, bp);
      for (auto& poly : bp) {
        if (poly.empty()) continue;
        int yMin = poly[0].y, yMax = poly[0].y;
        for (const auto& p : poly) {
          yMin = std::min(yMin, p.y);
          yMax = std::max(yMax, p.y);
        }
        // Core intervals partition [0,H), so a centre-in-core test assigns every text
        // line to exactly one band and drops duplicate detections from the padded seams.
        const double cy = (double)bandTop + (yMin + yMax) * 0.5;
        if (cy < (double)coreTop || cy >= (double)coreBot) continue;
        for (auto& p : poly) p.y += bandTop;
        out.push_back(std::move(poly));
      }
    }
    if (!refinePerBand && refinePolys) out = refinePolys(bgr, out);
    return out;
  }

  std::string detDir_;
  std::string recDir_;
  bool reuseModels_ = false;
  EngineOptions detOpt_;
  EngineOptions recOpt_;
  int recWorkers_ = 0;
  int highResDetLimit_ = 1440;
  bool refine_ = false;
  std::unique_ptr<DetModel> det_;
  std::unique_ptr<RecModel> rec_;
};

// ---------------------------------------------------------------------------
// Table post-processing (mirrors table_recognition_post_processing_v2.py)
// ---------------------------------------------------------------------------
struct CellBox {
  double x1, y1, x2, y2;
};

inline double computeInter(const CellBox& a, const CellBox& b) {
  double xl = std::max(a.x1, b.x1);
  double yt = std::max(a.y1, b.y1);
  double xr = std::min(a.x2, b.x2);
  double yb = std::min(a.y2, b.y2);
  double iw = std::max(0.0, xr - xl);
  double ih = std::max(0.0, yb - yt);
  double inter = iw * ih;
  double bArea = (b.x2 - b.x1) * (b.y2 - b.y1);
  if (bArea == 0) return 0;
  return inter / bArea;
}

// ---------------------------------------------------------------------------
// combine_rectangles (pipeline_v2.py) — merge rectangles into N by clustering
// their centers with sklearn's KMeans(n_clusters=N, random_state=0, n_init="auto").
//
// sklearn seeds numpy's legacy RandomState(0) (MT19937) for k-means++ and then runs
// Lloyd's algorithm. Both are reproduced here so the merge matches Python exactly.
// ---------------------------------------------------------------------------
class NpRandomState {  // numpy.random.RandomState seeded with an integer
 public:
  explicit NpRandomState(uint32_t seed) {
    mt_[0] = seed;
    for (uint32_t i = 1; i < 624; ++i)
      mt_[i] = 1812433253u * (mt_[i - 1] ^ (mt_[i - 1] >> 30)) + i;
    mti_ = 624;
  }

  // random_sample(): [0, 1) with 53 bits of randomness, as numpy does it.
  double randomSample() {
    uint32_t a = genrand() >> 5;
    uint32_t b = genrand() >> 6;
    return (a * 67108864.0 + b) / 9007199254740992.0;
  }

  // choice(n, p=uniform): p.cumsum(); cdf /= cdf[-1]; cdf.searchsorted(u, side='right').
  int choiceUniform(int n) {
    double u = randomSample();
    double p = 1.0 / n;
    std::vector<double> cdf(n);
    double s = 0.0;
    for (int i = 0; i < n; ++i) cdf[i] = (s += p);
    double total = cdf[n - 1];
    for (int i = 0; i < n; ++i) {
      if (cdf[i] / total > u) return i;
    }
    return n - 1;
  }

 private:
  uint32_t genrand() {
    if (mti_ >= 624) {
      for (uint32_t kk = 0; kk < 624 - 397; ++kk) {
        uint32_t y = (mt_[kk] & 0x80000000u) | (mt_[kk + 1] & 0x7FFFFFFFu);
        mt_[kk] = mt_[kk + 397] ^ (y >> 1) ^ ((y & 1) ? 0x9908B0DFu : 0u);
      }
      for (uint32_t kk = 624 - 397; kk < 623; ++kk) {
        uint32_t y = (mt_[kk] & 0x80000000u) | (mt_[kk + 1] & 0x7FFFFFFFu);
        mt_[kk] = mt_[kk + (397 - 624)] ^ (y >> 1) ^ ((y & 1) ? 0x9908B0DFu : 0u);
      }
      uint32_t y = (mt_[623] & 0x80000000u) | (mt_[0] & 0x7FFFFFFFu);
      mt_[623] = mt_[396] ^ (y >> 1) ^ ((y & 1) ? 0x9908B0DFu : 0u);
      mti_ = 0;
    }
    uint32_t y = mt_[mti_++];
    y ^= y >> 11;
    y ^= (y << 7) & 0x9D2C5680u;
    y ^= (y << 15) & 0xEFC60000u;
    y ^= y >> 18;
    return y;
  }

  uint32_t mt_[624];
  uint32_t mti_;
};

struct Pt2 {
  double x, y;
};

// Squared euclidean distance as sklearn's euclidean_distances(squared=True):
// ||a||^2 - 2 a·b + ||b||^2, clamped at 0.
inline double distSq(const Pt2& a, double aNorm, const Pt2& b, double bNorm) {
  double d = aNorm - 2.0 * (a.x * b.x + a.y * b.y) + bNorm;
  return d < 0 ? 0.0 : d;
}

// sklearn _kmeans_plusplus (greedy variant), X already mean-centered.
inline std::vector<Pt2> kmeansPlusPlus(const std::vector<Pt2>& X, int k, NpRandomState* rng) {
  int n = (int)X.size();
  std::vector<double> xn(n);
  for (int i = 0; i < n; ++i) xn[i] = X[i].x * X[i].x + X[i].y * X[i].y;

  int nLocalTrials = 2 + (int)std::log((double)k);
  std::vector<Pt2> centers(k);
  int first = rng->choiceUniform(n);
  centers[0] = X[first];
  std::vector<double> closest(n);
  for (int j = 0; j < n; ++j) closest[j] = distSq(X[first], xn[first], X[j], xn[j]);
  double pot = 0;
  for (int j = 0; j < n; ++j) pot += closest[j];

  for (int c = 1; c < k; ++c) {
    std::vector<double> randVals(nLocalTrials);
    for (int t = 0; t < nLocalTrials; ++t) randVals[t] = rng->randomSample() * pot;
    std::vector<double> cum(n);
    double s = 0;
    for (int j = 0; j < n; ++j) cum[j] = s += closest[j];
    std::vector<int> cand(nLocalTrials);
    for (int t = 0; t < nLocalTrials; ++t) {
      // np.searchsorted(cumsum, rand) (side='left'), then np.clip(..., None, size-1).
      int idx = n - 1;
      for (int j = 0; j < n; ++j)
        if (cum[j] >= randVals[t]) { idx = j; break; }
      cand[t] = idx;
    }
    std::vector<std::vector<double>> d2c(nLocalTrials, std::vector<double>(n));
    for (int t = 0; t < nLocalTrials; ++t)
      for (int j = 0; j < n; ++j)
        d2c[t][j] = distSq(X[cand[t]], xn[cand[t]], X[j], xn[j]);
    int bestT = 0;
    double bestPot = 0;
    for (int t = 0; t < nLocalTrials; ++t) {
      double p = 0;
      for (int j = 0; j < n; ++j) p += (d2c[t][j] = std::min(closest[j], d2c[t][j]));
      if (t == 0 || p < bestPot) { bestPot = p; bestT = t; }
    }
    pot = bestPot;
    closest = d2c[bestT];
    centers[c] = X[cand[bestT]];
  }
  return centers;
}

// sklearn _kmeans_single_lloyd for 2-D points (no sample weights).
inline std::vector<int> kmeansLloyd(const std::vector<Pt2>& X,
                                    std::vector<Pt2> centers, double tol) {
  int n = (int)X.size(), k = (int)centers.size();
  std::vector<double> xn(n);
  for (int i = 0; i < n; ++i) xn[i] = X[i].x * X[i].x + X[i].y * X[i].y;
  std::vector<int> labels(n, -1), labelsOld(n, -1);

  // sklearn's chunk update compares ||C||² - 2 X·Cᵀ (the ||X||² term is constant per
  // row and is never added), so it is left out here to keep ties identical.
  auto eStep = [&](const std::vector<Pt2>& c) {
    std::vector<double> cn(k);
    for (int j = 0; j < k; ++j) cn[j] = c[j].x * c[j].x + c[j].y * c[j].y;
    for (int i = 0; i < n; ++i) {
      int best = 0;
      double md = cn[0] - 2.0 * (X[i].x * c[0].x + X[i].y * c[0].y);
      for (int j = 1; j < k; ++j) {
        double d = cn[j] - 2.0 * (X[i].x * c[j].x + X[i].y * c[j].y);
        if (d < md) { md = d; best = j; }
      }
      labels[i] = best;
    }
  };

  bool strict = false;
  for (int it = 0; it < 300; ++it) {
    eStep(centers);
    std::vector<Pt2> newc(k, {0.0, 0.0});
    std::vector<double> w(k, 0.0);
    for (int i = 0; i < n; ++i) {
      w[labels[i]] += 1.0;
      newc[labels[i]].x += X[i].x;
      newc[labels[i]].y += X[i].y;
    }
    // _relocate_empty_clusters_dense
    std::vector<int> empty;
    for (int j = 0; j < k; ++j)
      if (w[j] == 0) empty.push_back(j);
    if (!empty.empty()) {
      std::vector<double> dists(n);
      for (int i = 0; i < n; ++i) {
        const Pt2& c = centers[labels[i]];
        dists[i] = (X[i].x - c.x) * (X[i].x - c.x) + (X[i].y - c.y) * (X[i].y - c.y);
      }
      if (*std::max_element(dists.begin(), dists.end()) != 0) {
        std::vector<int> order(n);
        for (int i = 0; i < n; ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(),
                         [&](int a, int b) { return dists[a] > dists[b]; });
        for (size_t idx = 0; idx < empty.size(); ++idx) {
          int farIdx = order[idx];
          int oldId = labels[farIdx];
          newc[oldId].x -= X[farIdx].x;
          newc[oldId].y -= X[farIdx].y;
          newc[empty[idx]] = X[farIdx];
          w[empty[idx]] = 1.0;
          w[oldId] -= 1.0;
        }
      }
    }
    // _average_centers
    int argmaxW = 0;
    for (int j = 1; j < k; ++j)
      if (w[j] > w[argmaxW]) argmaxW = j;
    for (int j = 0; j < k; ++j) {
      if (w[j] > 0) {
        double a = 1.0 / w[j];
        newc[j].x *= a;
        newc[j].y *= a;
      } else {
        newc[j] = newc[argmaxW];
      }
    }
    double shift = 0;
    for (int j = 0; j < k; ++j) {
      double dx = newc[j].x - centers[j].x, dy = newc[j].y - centers[j].y;
      shift += dx * dx + dy * dy;
    }
    centers = newc;
    if (labels == labelsOld) { strict = true; break; }
    if (shift <= tol) break;
    labelsOld = labels;
  }
  if (!strict) eStep(centers);  // make labels match the final centers
  return labels;
}

// combine_rectangles(rectangles, N) from pipeline_v2.py.
inline std::vector<CellBox> combineRectangles(const std::vector<CellBox>& rects, int N) {
  if (N <= 0) return {};  // sklearn would raise; an empty table beats a crash
  if (N >= (int)rects.size()) return rects;
  int n = (int)rects.size();
  std::vector<Pt2> raw(n), X(n);
  for (int i = 0; i < n; ++i) {
    raw[i] = {(rects[i].x1 + rects[i].x2) / 2.0, (rects[i].y1 + rects[i].y2) / 2.0};
  }
  // KMeans.fit: tol is measured on the raw data, then the mean is subtracted
  // before initialization and iterations (for numerical accuracy).
  double meanX = 0, meanY = 0;
  for (int i = 0; i < n; ++i) { meanX += raw[i].x; meanY += raw[i].y; }
  meanX /= n;
  meanY /= n;
  double varX = 0, varY = 0;
  for (int i = 0; i < n; ++i) {
    varX += (raw[i].x - meanX) * (raw[i].x - meanX);
    varY += (raw[i].y - meanY) * (raw[i].y - meanY);
  }
  double tol = (varX / n + varY / n) / 2.0 * 1e-4;
  for (int i = 0; i < n; ++i) X[i] = {raw[i].x - meanX, raw[i].y - meanY};

  NpRandomState rng(0);
  std::vector<int> labels = kmeansLloyd(X, kmeansPlusPlus(X, N, &rng), tol);

  std::vector<CellBox> out;
  for (int c = 0; c < N; ++c) {
    double x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    bool any = false;
    for (int i = 0; i < n; ++i) {
      if (labels[i] != c) continue;
      if (!any) {
        x1 = rects[i].x1; y1 = rects[i].y1; x2 = rects[i].x2; y2 = rects[i].y2;
        any = true;
      } else {
        x1 = std::min(x1, rects[i].x1);
        y1 = std::min(y1, rects[i].y1);
        x2 = std::max(x2, rects[i].x2);
        y2 = std::max(y2, rects[i].y2);
      }
    }
    if (any) out.push_back({x1, y1, x2, y2});
  }
  return out;
}

// cells_det_results_reprocessing (pipeline_v2.py): reconcile the detected cell count
// with the number of boxes predicted by the table-structure model.
inline std::vector<CellBox> cellsDetResultsReprocessing(std::vector<CellBox> cellsDet,
                                                        const std::vector<CellBox>& ocrDet,
                                                        int htmlBoxes) {
  if ((int)cellsDet.size() == htmlBoxes) return cellsDet;
  bool moreCellsFlag = false;
  if ((int)cellsDet.size() > htmlBoxes) {
    moreCellsFlag = true;
    // RT-DETR output is score-ordered, so truncation keeps the top scores
    // (Python sorts by score explicitly).
    cellsDet.resize(htmlBoxes);
  }

  // When cellsDet already covers a multi-cell table and has MORE boxes than htmlBoxes,
  // combineRectangles(cellsDet U ocrMiss, htmlBoxes) merges boxes via K-Means. On embedded
  // tables surrounded by document paragraphs/headers/footnotes, out-of-table OCR boxes
  // would otherwise steal K-Means slots and force real table cells to merge together.
  bool filterOutOfTableMiss = false;
  double tblYMin = 1e18, tblYMax = -1e18, tblMedH = 24.0;
  if (moreCellsFlag && cellsDet.size() >= 6) {
    std::vector<double> hs;
    hs.reserve(cellsDet.size());
    for (const auto& c : cellsDet) {
      tblYMin = std::min(tblYMin, c.y1);
      tblYMax = std::max(tblYMax, c.y2);
      if (c.y2 > c.y1) hs.push_back(c.y2 - c.y1);
    }
    if (!hs.empty()) {
      std::sort(hs.begin(), hs.end());
      tblMedH = hs[hs.size() / 2];
      filterOutOfTableMiss = true;
    }
  }

  const double iouThreshold = 0.6;
  std::vector<CellBox> ocrMiss;
  for (const auto& ocrRect : ocrDet) {
    if (filterOutOfTableMiss) {
      const double cy = (ocrRect.y1 + ocrRect.y2) * 0.5;
      if (cy < tblYMin - tblMedH * 1.5 || cy > tblYMax + tblMedH * 1.5) continue;
    }
    bool hasLarge = false;
    double sumIou = 0;
    for (const auto& cellRect : cellsDet) {
      double iou = computeInter(cellRect, ocrRect);  // divided by the OCR box area
      if (iou > 0) sumIou += iou;
      if (iou >= iouThreshold || sumIou >= iouThreshold) { hasLarge = true; break; }
    }
    if (!hasLarge) ocrMiss.push_back(ocrRect);
  }

  std::vector<CellBox> finalResults;
  if (ocrMiss.empty()) {
    finalResults = cellsDet;
  } else if (moreCellsFlag) {
    std::vector<CellBox> all = cellsDet;
    all.insert(all.end(), ocrMiss.begin(), ocrMiss.end());
    finalResults = combineRectangles(all, htmlBoxes);
  } else {
    std::vector<CellBox> supp = combineRectangles(ocrMiss, htmlBoxes - (int)cellsDet.size());
    finalResults = cellsDet;
    finalResults.insert(finalResults.end(), supp.begin(), supp.end());
  }
  if ((double)finalResults.size() <= 0.6 * htmlBoxes)
    finalResults = combineRectangles(ocrDet, htmlBoxes);
  return finalResults;
}

// sort_table_cells_boxes: group into rows using adaptive tolerance on y1, sort each row by x1.
inline void sortTableCellsBoxes(const std::vector<CellBox>& boxes, std::vector<CellBox>* sorted,
                                std::vector<int>* flag) {
  double rowTol = 10.0;
  if (boxes.size() >= 3) {
    std::vector<double> heights;
    heights.reserve(boxes.size());
    for (const auto& b : boxes) {
      if (b.y2 > b.y1) heights.push_back(b.y2 - b.y1);
    }
    if (!heights.empty()) {
      std::sort(heights.begin(), heights.end());
      rowTol = std::clamp(heights[heights.size() / 2] * 0.45, 6.0, 25.0);
    }
  }
  std::vector<CellBox> byY = boxes;
  std::stable_sort(byY.begin(), byY.end(), [](const CellBox& a, const CellBox& b) { return a.y1 < b.y1; });
  std::vector<std::vector<CellBox>> rows;
  std::vector<CellBox> currentRow;
  bool haveY = false;
  double currentY = 0;
  for (const auto& box : byY) {
    if (!haveY) { currentRow.push_back(box); currentY = box.y1; haveY = true; }
    else if (std::fabs(box.y1 - currentY) <= rowTol) currentRow.push_back(box);
    else {
      std::stable_sort(currentRow.begin(), currentRow.end(),
                       [](const CellBox& a, const CellBox& b) { return a.x1 < b.x1; });
      rows.push_back(currentRow);
      currentRow = {box};
      currentY = box.y1;
    }
  }
  if (!currentRow.empty()) {
    std::stable_sort(currentRow.begin(), currentRow.end(),
                     [](const CellBox& a, const CellBox& b) { return a.x1 < b.x1; });
    rows.push_back(currentRow);
  }
  sorted->clear();
  flag->clear();
  flag->push_back(0);
  for (size_t i = 0; i < rows.size(); ++i) {
    sorted->insert(sorted->end(), rows[i].begin(), rows[i].end());
    flag->push_back(flag->back() + (int)rows[i].size());
  }
}

inline std::vector<int> findRowStartIndex(const std::vector<std::string>& html) {
  std::vector<int> rowStart;
  int current = 0;
  bool insideRow = false;
  for (const auto& kw : html) {
    if (kw == "<tr>") insideRow = true;
    else if (kw == "</tr>") insideRow = false;
    else if ((kw == "<td></td>" || kw == "</td>") && insideRow) {
      rowStart.push_back(current);
      insideRow = false;
    }
    if (kw == "<td></td>" || kw == "</td>") current++;
  }
  return rowStart;
}

inline std::vector<int> mapAndGetMax(const std::vector<int>& tableCellsFlag,
                                     const std::vector<int>& rowStartIndex) {
  std::vector<int> maxValues;
  int i = 0;
  bool haveMax = false;
  int maxValue = 0;
  for (size_t j = 0; j < rowStartIndex.size(); ++j) {
    while (i < (int)tableCellsFlag.size() && tableCellsFlag[i] <= rowStartIndex[j]) {
      if (!haveMax || tableCellsFlag[i] > maxValue) { maxValue = tableCellsFlag[i]; haveMax = true; }
      i++;
    }
    maxValues.push_back(haveMax ? maxValue : rowStartIndex[j]);
  }
  return maxValues;
}

inline std::vector<std::map<int, std::vector<int>>> matchTableAndOcr(
    const std::vector<CellBox>& cells, const std::vector<CellBox>& ocrBoxes,
    const std::vector<int>& flags, const std::vector<int>& rowStart) {
  // Exclusive best-cell assignment: when overlapping boxes both cover an OCR box (> 0.7),
  // assign the OCR box only to the single best-fitting (highest coverage, tie-breaking by
  // smallest cell area) cell so container boxes never duplicate text from inner cells.
  // On non-overlapping grids each OCR box hits at most one cell, preserving exact parity.
  const int nOcr = (int)ocrBoxes.size();
  std::vector<int> bestK((size_t)nOcr, -1);
  std::vector<int> bestI((size_t)nOcr, -1);
  std::vector<double> bestCov((size_t)nOcr, 0.7);
  std::vector<double> bestArea((size_t)nOcr, 1e30);
  for (int k = 0; k < (int)flags.size() - 1; ++k) {
    for (int i = 0; i < flags[k + 1] - flags[k]; ++i) {
      const CellBox& tb = cells[(size_t)(flags[k] + i)];
      const double area = std::max(1.0, (tb.x2 - tb.x1) * (tb.y2 - tb.y1));
      for (int j = 0; j < nOcr; ++j) {
        const double cov = computeInter(tb, ocrBoxes[(size_t)j]);
        if (cov <= 0.7) continue;
        if (bestK[(size_t)j] < 0 || cov > bestCov[(size_t)j] + 0.05 ||
            (std::fabs(cov - bestCov[(size_t)j]) <= 0.05 && area < bestArea[(size_t)j])) {
          bestK[(size_t)j] = k;
          bestI[(size_t)j] = i;
          bestCov[(size_t)j] = cov;
          bestArea[(size_t)j] = area;
        }
      }
    }
  }

  std::vector<std::map<int, std::vector<int>>> allMatched;
  std::vector<char> claimed((size_t)nOcr, 0);
  for (int k = 0; k < (int)flags.size() - 1; ++k) {
    std::map<int, std::vector<int>> matched;
    for (int i = 0; i < flags[k + 1] - flags[k]; ++i) {
      for (int j = 0; j < nOcr; ++j) {
        if (bestK[(size_t)j] == k && bestI[(size_t)j] == i) {
          matched[i].push_back(j);
          claimed[(size_t)j] = 1;
        }
      }
    }
    int realLen = matched.empty() ? 0 : (matched.rbegin()->first + 1);
    if (flags[k + 1] < rowStart[k + 1]) {
      for (int s = 0; s < rowStart[k + 1] - flags[k + 1]; ++s) matched[realLen + s] = {};
    } else if (flags[k + 1] > rowStart[k + 1]) {
      for (int s = 0; s < flags[k + 1] - rowStart[k + 1]; ++s) {
        // Python appends the (possibly missing) list object itself; replicate faithfully.
        auto it = matched.find(realLen + s);
        if (it != matched.end()) matched[realLen - 1].insert(matched[realLen - 1].end(),
                                                             it->second.begin(), it->second.end());
      }
    }
    allMatched.push_back(matched);
  }

  // Center-point fallback for OCR boxes that straddled a border (< 0.7 area inside any
  // single cell) so narrow digits and single characters are not silently dropped.
  for (int j = 0; j < (int)ocrBoxes.size(); ++j) {
    if (claimed[(size_t)j]) continue;
    const double cx = (ocrBoxes[(size_t)j].x1 + ocrBoxes[(size_t)j].x2) * 0.5;
    const double cy = (ocrBoxes[(size_t)j].y1 + ocrBoxes[(size_t)j].y2) * 0.5;
    int bestCellK = -1, bestCellI = -1;
    double bestScore = 0.0;
    for (int k = 0; k < (int)flags.size() - 1; ++k) {
      for (int i = 0; i < flags[k + 1] - flags[k]; ++i) {
        const CellBox& tb = cells[(size_t)(flags[k] + i)];
        const bool centerIn = (cx >= tb.x1 && cx <= tb.x2 && cy >= tb.y1 && cy <= tb.y2);
        const double cov = computeInter(tb, ocrBoxes[(size_t)j]);
        if (!centerIn && cov <= 0.35) continue;
        const double score = (centerIn ? 1.0 : 0.0) + cov;
        if (score > bestScore) {
          bestScore = score;
          bestCellK = k;
          bestCellI = i;
        }
      }
    }
    if (bestCellK >= 0 && bestCellI >= 0) {
      allMatched[(size_t)bestCellK][bestCellI].push_back(j);
      claimed[(size_t)j] = 1;
    }
  }
  return allMatched;
}

inline std::string getHtmlResult(const std::vector<std::map<int, std::vector<int>>>& allMatched,
                                 const std::vector<std::string>& ocrTexts,
                                 const std::vector<std::string>& structure,
                                 const std::vector<int>& tableCellsFlag) {
  std::string predHtml;
  int tdIndex = 0, tdCount = 0, matchedListIndex = 0;
  for (int i = 0; i < 3; ++i) predHtml += structure[i];
  std::vector<std::string> tableStructure(structure.begin() + 3, structure.end() - 3);
  for (const auto& tag : tableStructure) {
    const auto& matchedIndex = allMatched[matchedListIndex];
    if (tag.find("</td>") != std::string::npos) {
      if (tag == "<td></td>") predHtml += "<td>";
      auto it = matchedIndex.find(tdIndex);
      if (it != matchedIndex.end() && !it->second.empty()) {
        bool bWith = false;
        const std::string& firstContent = ocrTexts[it->second[0]];
        if (firstContent.find("<b>") != std::string::npos && it->second.size() > 1) {
          bWith = true;
          predHtml += "<b>";
        }
        for (size_t k = 0; k < it->second.size(); ++k) {
          std::string content = ocrTexts[it->second[k]];
          if (it->second.size() > 1) {
            if (content.empty()) continue;
            if (content[0] == ' ') content = content.substr(1);
            if (content.find("<b>") != std::string::npos) content = content.substr(3);
            if (content.find("</b>") != std::string::npos) content = content.substr(0, content.size() - 4);
            if (content.empty()) continue;
            if (k != it->second.size() - 1 && (content.empty() || content.back() != ' ')) content += " ";
          }
          predHtml += content;
        }
        if (bWith) predHtml += "</b>";
      }
      if (tag == "<td></td>") predHtml += "</td>";
      else predHtml += tag;
      tdIndex++;
      tdCount++;
      if (tdCount >= tableCellsFlag[matchedListIndex + 1] &&
          matchedListIndex < (int)allMatched.size() - 1) {
        matchedListIndex++;
        tdIndex = 0;
      }
    } else {
      predHtml += tag;
    }
  }
  for (int i = (int)structure.size() - 3; i < (int)structure.size(); ++i) predHtml += structure[i];
  return predHtml;
}

}  // namespace tr

