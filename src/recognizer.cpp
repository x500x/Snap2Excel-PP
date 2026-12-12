#include "recognizer.h"

#include <opencv2/imgcodecs.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <future>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>

#include "cloud_ocr.h"
#include "image_decode.h"
#include "logger.h"
#include "mineru_table.h"
#include "mineru_vlm.h"
#include "orientation.h"
#include "pdf_merge.h"
#include "pdf_render.h"
#include "pdf_text.h"
#include "pipeline.h"
#include "preprocess.h"
#include "profile.h"
#include "runtime_check.h"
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

  cv::Mat gray;
  cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
  cv::Mat dark;
  cv::threshold(gray, dark, 175, 255, cv::THRESH_BINARY_INV);

  const int hk = std::max(40, w / 5);
  const int vk = std::max(40, h / 5);
  cv::Mat hMask, vMask;
  cv::morphologyEx(dark, hMask, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(hk, 1)));
  cv::morphologyEx(dark, vMask, cv::MORPH_OPEN,
                   cv::getStructuringElement(cv::MORPH_RECT, cv::Size(1, vk)));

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
    bool solid = false;  // true = ■, false = □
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

    if (fill >= 0.80) {
      const int q = std::max(2, std::min(bw, bh) / 4);
      if (bw <= 2 * q || bh <= 2 * q) continue;
      const double core = meanPatch(q, q, bw - q, bh - q);
      const double c1 = meanPatch(0, 0, q, q);
      const double c2 = meanPatch(bw - q, 0, bw, q);
      const double c3 = meanPatch(0, bh - q, q, bh);
      const double c4 = meanPatch(bw - q, bh - q, bw, bh);
      if (core >= 0.90 && std::min({c1, c2, c3, c4}) >= 0.75) {
        cands.push_back({x, y, bw, bh, true});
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
        cands.push_back({x, y, bw, bh, false});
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
        if (preInk < 6) insideLeftEdge = true;
      }
      if (!outsideLeft && !insideLeftEdge) continue;

      // Ensure no vertical grid line separates the checkbox from the text box.
      if (crossesVLineBetween(cRight, bx0, std::min(by0, c.y), std::max(by1, c.y + c.bh)))
        continue;

      // Ensure no OTHER OCR box covers this checkbox candidate.
      bool coveredByOther = false;
      const double cCx = c.x + 0.5 * c.bw;
      for (size_t oi = 0; oi < ocrBoxes.size(); ++oi) {
        if (oi == bi) continue;
        const auto& other = ocrBoxes[oi];
        if (cCx >= other.rect.x1 && cCx <= other.rect.x2 &&
            cCy >= other.rect.y1 && cCy <= other.rect.y2) {
          coveredByOther = true;
          break;
        }
      }
      if (coveredByOther) continue;

      // For hollow □, also require clean whitespace to its left (not part of a word).
      if (!c.solid) {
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
      ob.text = std::string(c.solid ? "\xE2\x96\xA0 " : "\xE2\x96\xA1 ") + ob.text;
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
  mutable std::unique_ptr<StructModel> structure;
  mutable std::unique_ptr<CellDetModel> cell;
  mutable std::string cellDir_;
  mutable std::unique_ptr<mineru::VlmEngine> vlmEngine;

  // One image end to end. `isPdfPage` enables PDF-tuned OCR detection resolution,
  // zero-blur axis-aligned cropping, parallel low-confidence refinement, and dense
  // A4 portrait row-band slicing without affecting ordinary image Golden Tests.
  std::vector<TableResult> runImage(const cv::Mat& bgr, const ProgressFn& progress,
                                    const std::atomic<bool>* cancel,
                                    bool isPdfPage = false) const;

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
  o.cell.enableOnednn = true;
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
      if (v == "gpu" || v == "cuda") eff = OcrDevice::Gpu;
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
  const bool useGpuRuntime =
      needsPaddle && ((paddleDev == PaddleDevice::Gpu) ||
                      (paddleDev == PaddleDevice::Auto && paddleGpuAvailable(gpuId)));
  if (useGpuRuntime) {
    impl_->hwProfile.allowParallelBranches = false;
    impl_->hwProfile.recWorkers = 1;
  }
  TR_LOG_INFO("recognizer",
              "init algo=%d reuse=%d cores=%d/%d mem_low=%d mem_high=%d parallel=%d rec_workers=%d paddle_gpu=%d",
              (int)dirs.tableAlgorithm, reuseModels ? 1 : 0,
              impl_->hwProfile.perfCores, impl_->hwProfile.physicalCores,
              impl_->hwProfile.lowMemory ? 1 : 0, impl_->hwProfile.highMemory ? 1 : 0,
              impl_->hwProfile.allowParallelBranches ? 1 : 0, impl_->hwProfile.recWorkers,
              useGpuRuntime ? 1 : 0);
}

void Recognizer::releaseModels() const {
  impl_->ocr.reset();
  impl_->cls.reset();
  impl_->structure.reset();
  impl_->cell.reset();
  impl_->cellDir_.clear();
  if (impl_->vlmEngine) impl_->vlmEngine->release();
  impl_->vlmEngine.reset();
}

const ModelDirs& Recognizer::dirs() const { return impl_->dirs; }

void Recognizer::setProvision(ProvisionFn provision) {
  impl_->provision = std::move(provision);
}

void Recognizer::setEnhance(const EnhanceOptions& enhance) {
  impl_->dirs.enhance = enhance;
  if (impl_->ocr) impl_->ocr->setRefine(enhance.refineLowConf);
}

void Recognizer::setPdfOptions(const PdfOptions& pdf) {
  impl_->dirs.pdf = pdf;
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
    if (!wired_detail::buildMergedCellsFromMasks(hMask, vMask, gray, xs, ys, cfg, &regions) ||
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

  std::vector<double> xc, yc;
  for (const auto& b : ocrBoxes) {
    if (b.text.empty()) continue;
    const double w = b.rect.x2 - b.rect.x1, h = b.rect.y2 - b.rect.y1;
    if (w < 0.35 * imgW) xc.push_back((b.rect.x1 + b.rect.x2) * 0.5);
    if (h < 0.5 * imgH) yc.push_back((b.rect.y1 + b.rect.y2) * 0.5);
  }
  std::vector<double> colC = cluster1DCenters(xc, std::max(8.0, 0.02 * imgW));
  const std::vector<double> rowC = cluster1DCenters(yc, std::max(6.0, 0.6 * medH));
  // Fallback for left-aligned, right-aligned, or sparse pure-borderless tables where
  // varying cell widths scatter box centers: detect vertical whitespace gutters between
  // horizontal OCR spans (ignoring wide title boxes spanning > 45% of image width).
  if ((int)colC.size() <= outerCols && imgW >= 120.0) {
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
    const int minGutter = std::max(6, (int)std::lround(medH * 0.45));
    std::vector<double> gutterCols;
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
      if (segEnd > segStart) gutterCols.push_back(0.5 * (double)(segStart + segEnd));
    }
    if ((int)gutterCols.size() > (int)colC.size()) colC = std::move(gutterCols);
  }
  const int K = (int)colC.size(), R = (int)rowC.size();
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

  struct Cell {
    std::vector<std::pair<double, double>> pos;
    std::vector<std::string> txt;
  };
  std::vector<Cell> cells((size_t)R * (size_t)K);
  for (const auto& b : ocrBoxes) {
    if (b.text.empty()) continue;
    const int c = nearest(colC, (b.rect.x1 + b.rect.x2) * 0.5);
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
        impl_->dirs.tableAlgorithm != TableAlgorithm::MinerU &&
        impl_->dirs.tableAlgorithm != TableAlgorithm::MinerUAdvanced;
    if (allowPdfTextLayer) {
      std::vector<PdfTextTable> textTables;
      std::wstring textWhy;
      if (extractPdfTextTables(imagePath, impl_->dirs.pdf.password, impl_->dirs.pdf.pageRange,
                               &textTables, &textWhy) &&
          !textTables.empty()) {
        std::vector<TableResult> out;
        out.reserve(textTables.size());
        for (auto& tt : textTables) {
          TableResult r;
          r.grid = std::move(tt.grid);
          r.colPx = std::move(tt.colPx);
          r.sheetName = textTables.size() == 1 ? "Sheet1" : ("Sheet" + std::to_string(out.size() + 1));
          r.pageStart = tt.pageStart;
          r.pageEnd = tt.pageEnd;
          out.push_back(std::move(r));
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
          impl->structure.reset();
          impl->cell.reset();
          impl->cellDir_.clear();
          if (impl->vlmEngine) impl->vlmEngine->release();
          impl->vlmEngine.reset();
        }
      }
    } reuseGuard{impl_.get(), prevReuse};
    if (pages.size() > 1) impl_->reuseModels = true;

    struct PreparedPdfPage {
      cv::Mat bgr;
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
      {
        StageTimer pt("preprocess_pdf_page");
        pp.bgr = preprocessPdfPageImage(raw);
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

    std::vector<PdfPageTable> collected;
    std::string firstPreprocessMode;
    std::string firstPreprocessDetail;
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

      std::vector<TableResult> pageResults =
          impl_->runImage(prepared.bgr, pageProgress, cancel, /*isPdfPage=*/true);
      for (auto& trRes : pageResults) {
        if (firstPreprocessMode.empty() && !trRes.preprocessMode.empty()) {
          firstPreprocessMode = trRes.preprocessMode;
          firstPreprocessDetail = trRes.preprocessDetail;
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
        for (size_t i = 0; i < finalPages.size(); ++i) {
          finalPages[i].sheetName =
              finalPages[i].pageStart > 0
                  ? ("第" + std::to_string(finalPages[i].pageStart) + "页")
                  : ("Sheet" + std::to_string(i + 1));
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
      out.push_back(std::move(r));
    }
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
  checkCancel(cancel);
  return impl_->runImage(bgr, progress, cancel);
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
                                               bool isPdfPage, const ProgressFn& progress) {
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

  // Manual mode: honor the user's individual flags (all off by default for Golden Test parity).
  const PreprocessOptions ppOpt =
      isPdfPage
          ? PreprocessOptions{false, enhance.invertDarkMode, false, false, false, false,
                              enhance.denoiseSharpen, enhance.denoiseSharpen,
                              enhance.denoiseSharpen, false}
          : PreprocessOptions{enhance.cropMargins, enhance.invertDarkMode, enhance.deskew,
                              enhance.removeWatermark, false, enhance.denoiseSharpen,
                              enhance.denoiseSharpen, enhance.denoiseSharpen,
                              enhance.denoiseSharpen, enhance.cropMargins};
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
  const cv::Mat bgr = suppressTableInterference(applied.image);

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

  recoverVisualCheckboxes(bgr, ocrBoxes);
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
  // Free cached Paddle predictors before initializing VLM so Paddle's GPU memory pool
  // does not starve llama.cpp when both use CUDA in the same session.
  ocr.reset();
  cls.reset();
  structure.reset();
  cell.reset();
  cellDir_.clear();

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
  }
  return tables;
}

std::vector<TableResult> Recognizer::Impl::runImage(const cv::Mat& bgrIn,
                                                    const ProgressFn& progress,
                                                    const std::atomic<bool>* cancel,
                                                    bool isPdfPage) const {
  auto report = [&](int pct, const wchar_t* stage) {
    if (progress) progress(pct, stage);
  };

  // Tencent's table API returns the whole table, so it bypasses structure/classification/
  // cell detection entirely and can return several tables for one image.
  if (dirs.useTencentOcr) {
    TencentOcr tencent(TencentConfig{dirs.tencentVersion, dirs.tencentSecretId,
                                     dirs.tencentSecretKey, dirs.tencentRegion});
    return tencent.run(bgrIn, progress, cancel);
  }

  if (dirs.tableAlgorithm == TableAlgorithm::MinerU) {
    return runImageMinerU(bgrIn, progress, cancel, isPdfPage);
  }
  if (isMinerUVlmAlgorithm(dirs.tableAlgorithm)) {
    return runImageMinerUVlm(bgrIn, progress, cancel, isPdfPage);
  }

  // Automatic whole-page orientation correction (self pipeline only — every other
  // backend returned above). A cheap text-detection probe decides whether the page is
  // rotated 90/180/270. Upright pages return 0 and pass through unchanged, so golden
  // parity holds. The rotation is applied before every stage, so no coordinate remapping
  // is needed downstream.
  cv::Mat orientedIn = bgrIn;
  if (dirs.enhance.autoOrient && !dirs.useCloudOcr) {
    auto ensureOcr = [&]() -> OcrPipeline& {
      // Auto mode resolves its refine flag only after preprocessing detection below;
      // the orientation probe just needs a working pipeline, and the later ensureOcr
      // paths re-apply effRefine once it is known.
      if (!ocr)
        ocr = std::make_unique<OcrPipeline>(dirs.det, dirs.rec, reuseModels, engineOpts.det,
                                            engineOpts.rec, hwProfile.recWorkers,
                                            hwProfile.detHighResLimit, dirs.enhance.refineLowConf);
      return *ocr;
    };
    ensureOcr();
    auto detFn = [&](const cv::Mat& img, std::vector<double>* sc) {
      return ocr->detectOnly(img, sc, cancel);
    };
    auto recFn = [&](const std::vector<cv::Mat>& crops) {
      return ocr->recognizeCrops(crops, cancel);
    };
    report(3, L"正在检测页面方向…");
    const orientation::OrientationDecision dec =
        orientation::decideOrientation(bgrIn, detFn, recFn, orientation::Config{}, cancel);
    if (dec.degrees != 0) {
      TR_LOG_INFO("orient", "rotated degrees=%d reason=%s", dec.degrees, dec.reason);
      orientedIn = orientation::rotateMat(bgrIn, dec.degrees);
      std::wstring msg = L"正在校正页面方向(" + std::to_wstring(dec.degrees) + L"°)…";
      report(6, msg.c_str());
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

  // Opt-in pure-CV preprocessing (margin crop, dark-mode inversion, deskew). Each
  // step is toggled independently and off by default because preprocessing rescales or
  // transforms detection input, which can change recognised text; the Golden Test
  // compares against references made without them.
  // PDF pages have already passed through preprocessPdfPageImage() (margin crop, deskew,
  // watermark/red-stamp removal, scan normalization), so only honor dark-mode inversion
  // if explicitly requested.
  const AppliedPreprocess applied =
      applyConfiguredPreprocessing(orientedIn, dirs.enhance, isPdfPage, progress);
  const bool effRefine = applied.refineLowConf;
  const bool effColorRules = applied.colorRules;
  const GridSensitivity effGridSens =
      (dirs.gridSensitivity == GridSensitivity::Auto) ? applied.gridSensitivity : dirs.gridSensitivity;
  const cv::Mat bgr = suppressTableInterference(applied.image);

  TableResult result;

  if (vlmEngine) {
    vlmEngine->release();
    vlmEngine.reset();
  }

  // The OCR branch (det+rec) and the table branch (cls -> struct -> cell) only read
  // `bgr`, so they can run concurrently when both core count and available RAM allow.
  const bool parallelBranches =
      hwProfile.allowParallelBranches && !dirs.useCloudOcr && !dirs.useTencentOcr;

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
      if (isPdfPage) {
        ocrOpt.isPdfPage = true;
        ocrOpt.pdfDetLimit =
            hwProfile.lowMemory ? 1280 : (hwProfile.highMemory ? 1920 : 1600);
      }
      // Grid-rule splitting repairs text lines that a downscaled detection merged across
      // a column rule. Extreme-aspect images are now detected on bands at ~0.85 scale, so
      // their lines are already clean; splitting them only fragments the text and hurts
      // the rule-based recovery below. Skip it there.
      OcrPipeline::PolyRefiner splitAtRules;
      if (!OcrPipeline::isExtremeTall(bgr.rows, bgr.cols)) {
        splitAtRules = [colorRules, gridSens](const cv::Mat& img,
                                              const std::vector<std::vector<cv::Point>>& polys) {
          return wired_detail::splitPolygonsAtGridRules(img, polys, colorRules, gridSens);
        };
      }
      ocrBoxes = ocr->run(bgr, onRecProgress, cancel, splitAtRules, ocrOpt);
      if (!reuseModels) ocr.reset();
    }
  };

  const bool strongWired = hasStrongWiredGrid(bgr);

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
      if (tableCls == "wireless_table" && strongWired) {
        tableCls = "wired_table";
      }
    }
    if (!reuseModels) cls.reset();
    checkBranch();

    tblReport(66, L"正在解析表格结构…");
    if (!structure) {
      StageTimer lt("load_struct");
      structure = std::make_unique<StructModel>(dirs.structure, engineOpts.structure);
    }
    {
      StageTimer rt("run_struct");
      structRes = structure->run(bgr);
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
  };

  if (parallelBranches) {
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
    auto serialReport = [&](int pct, const std::wstring& stage) {
      if (progress) progress(pct, stage);
    };
    runOcrBranch(serialReport);
    checkCancel(cancel);
    runTableBranch(serialReport);
    checkCancel(cancel);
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
  // The rebuild is attempted even when the classifier says wireless: a scan whose
  // rules are visible is judged by the rules themselves. It is a few ms of CV and
  // reuses the OCR boxes, so the strict checks inside (strictly rectangular merges,
  // rows or columns recovered, >=95% of the text kept) are what decide.
  if (!result.grid.empty() && !result.grid[0].empty() && ocrRows >= 6) {
    const int outerChars = wired_detail::textCharCount(result.grid);
    bool improved = false;
    TableResult rebuilt;
    // Wireless tables: recover columns crammed together by the structure model, using the
    // OCR boxes' own horizontal clustering (no gridlines exist to count them).
    if (result.tableCls == "wireless_table") {
      TableResult wr;
      if (refineWirelessColumnsByOcr(bgr, ocrBoxes, result, &wr)) {
        result = std::move(wr);
        improved = true;
      }
    }
    int outerDenseRows = 0;
    const bool allowRowReduction = isOverSegmented(result.grid, &outerDenseRows);
    // Model-first quality gate: in RawModel mode skip CV grid replacement completely;
    // in Auto mode only let OpenCV wired_grid replace the neural (SLANet+RT-DETR) result
    // when the neural output shows concrete structural degradation (collapsed rows/cols,
    // severe over-segmentation, or significant dropped OCR boxes). Manual mode preserves
    // the original path for bit-for-bit Golden Test parity.
    bool allowCvGridOverride = true;
    if (dirs.enhance.mode == PreprocessMode::RawModel) {
      allowCvGridOverride = false;
    } else if (dirs.enhance.mode == PreprocessMode::Auto) {
      int nonEmptyOcr = 0;
      for (const auto& b : ocrBoxes) {
        if (!b.text.empty()) ++nonEmptyOcr;
      }
      const double ocrCoverage =
          nonEmptyOcr > 0 ? (double)matchedOcr / (double)nonEmptyOcr : 1.0;
      const bool rowsCollapsed = outerRows < (int)(ocrRows * 0.85);
      const bool colsCollapsed = outerCols <= 1 && ocrRows >= 6;
      const bool lowOcrCoverage = nonEmptyOcr >= 8 && ocrCoverage < 0.88;
      allowCvGridOverride = rowsCollapsed || colsCollapsed || allowRowReduction || lowOcrCoverage;
      if (!allowCvGridOverride) {
        TR_LOG_INFO("pipeline",
                    "model_first: keep neural grid (rows=%d/%d cols=%d ocr_cov=%.2f), skip CV override",
                    outerRows, ocrRows, outerCols, ocrCoverage);
      }
    }
    if (!improved && allowCvGridOverride &&
        reconstructWiredTableFromGridLines(bgr, ocrBoxes, outerRows, outerCols, ocrRows,
                                           matchedOcr, outerChars, &rebuilt,
                                           effColorRules, {}, effGridSens,
                                           allowRowReduction, outerDenseRows)) {
      result = std::move(rebuilt);
      improved = true;
    } else if (result.tableCls == "wired_table" &&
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
          result = std::move(stitched);
          improved = true;
        }
      }
    }

    // Ultra-wide tables: rebuild from full-resolution rules and re-recognize each cell crop
    // at native resolution (whole-image OCR merges adjacent narrow cells into one box).
    if (!improved && result.tableCls == "wired_table" && outerCols >= 5 && bgr.cols > 1600) {
      const bool rowsPlausible =
          outerRows < 2 || ocrRows <= outerRows + std::max(2, outerRows / 4);
      if (rowsPlausible) {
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
        if (recoverWideTableByRules(bgr, ocrBoxes, outerRows, outerCols, ocrRows,
                                    effColorRules, effGridSens, recBatch,
                                    &wide)) {
          result = std::move(wide);
          improved = true;
        }
      }
    }

    // Layer 2b: Tall dense tables exceed SLANet's 488-px vertical budget.
    // Standard A4 portrait PDF pages have aspect ratio ~1.41, so PDF pages use a 1.15
    // aspect threshold and 20-row trigger; ordinary images keep the 1.8 / 25 defaults.
    const double minAspect = isPdfPage ? 1.15 : 1.8;
    const int minBandTriggerRows = isPdfPage ? 20 : 25;
    if (!improved && bgr.rows > (int)(bgr.cols * minAspect) && ocrRows >= minBandTriggerRows &&
        outerRows < (int)(ocrRows * 0.85) && structure && cell) {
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
            result = std::move(stitched);
            improved = true;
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
    const bool ocrWellMatched =
        ocrBoxes.empty() || matchedOcr >= (int)(ocrBoxes.size() * 0.80);
    const bool wiredMultilineProtected = strongWired && outerRows >= 3 && ocrWellMatched;
    const bool severeDrop =
        outerRows < (int)(ocrRows * 0.85) ||
        (ocrBoxes.size() >= 8 && matchedOcr < (int)(ocrBoxes.size() * 0.80));
    if (!improved && severeDrop && !wiredMultilineProtected) {
      TableResult wirelessRebuilt;
      if (reconstructWirelessTableFromOcr(bgr, ocrBoxes, outerRows, matchedOcr, outerChars,
                                          &wirelessRebuilt)) {
        // Guard against the wireless rebuild splitting a multi-line cell into one row per
        // visual text line: `ocrRows` (distinct OCR text lines) over-counts real rows when
        // cells wrap, so "severeDrop" can fire on an already-good grid. If the rebuild
        // EXPLODES the row count (>3x the current grid) and is itself over-segmented, it has
        // manufactured continuation rows — keep the denser grid. Bounded to catastrophic
        // cases so milder grids (which the loose metric may even reward) are left untouched.
        int wDenseRows = 0;
        const bool wOver = isOverSegmented(wirelessRebuilt.grid, &wDenseRows);
        const bool catastrophic = (int)wirelessRebuilt.grid.size() > outerRows * 3;
        if (!(wOver && catastrophic)) {
          result = std::move(wirelessRebuilt);
        }
      }
    }

    // Extreme-aspect screenshots: the SLANet token grid collapses on the full image, so
    // the layers above either under-segment or fall back to one row per OCR text line.
    // MinerU's image-rule recovery builds the grid from the table's own rules at full
    // resolution and groups those lines into real cells. Reuse it as a fallback, and
    // accept only when it groups rows without losing recognised text.
    if (OcrPipeline::isExtremeTall(bgr.rows, bgr.cols)) {
      const std::vector<mineru::OcrItem> ocrItems =
          mineru::buildOcrItems(ocrBoxes, bgr.rows, bgr.cols);
      // Re-recognize empty cells from their pixels, as MinerU does; tiled OCR can miss a
      // small glyph whose box fell between bands, and the cell crop still has it.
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
          auto res = ocr->recognizeCrops(crops, cancel);
          if (!reuseModels) ocr.reset();
          return res;
        };
      }
      const mineru::WiredTableOutput wiredOut =
          mineru::runWiredTableRecognition(bgr, ocrItems, effColorRules,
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
        const int selfRows = (int)result.grid.size();
        const int recoveredRows = (int)recovered.grid.size();
        const int recoveredCols =
            recovered.grid.empty() ? 0 : (int)recovered.grid[0].size();
        const bool groupedRows = recoveredRows > 0 && recoveredRows < selfRows;
        const bool selfUnderSegmented = selfRows < (int)(ocrRows * 0.85);
        const bool keepsText =
            wired_detail::textCharCount(recovered.grid) >=
            (int)(wired_detail::textCharCount(result.grid) * 0.90);
        if (recoveredCols >= 2 && (groupedRows || selfUnderSegmented) && keepsText) {
          result = std::move(recovered);
        }
      }
    }
  }
  if (!reuseModels) {
    ocr.reset();
    cls.reset();
    structure.reset();
    cell.reset();
    cellDir_.clear();
  }
  result.preprocessMode = applied.modeLabel;
  result.preprocessDetail = applied.modeDetail;
  report(100, L"完成");
  std::vector<TableResult> out;
  out.push_back(std::move(result));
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
        const int tryRows = moreRows ? detPopRows : curRows;
        const int tryCols = moreCols ? detCols : curCols;
        std::vector<std::vector<std::string>> geoGrid;
        std::vector<std::vector<CellSpan>> geoSpans;
        if (buildGeometryGrid(cellBoxes, ocrBoxes, tryRows, tryCols, &geoGrid, &geoSpans)) {
          int geoNonEmpty = 0, geoChars = 0;
          for (const auto& row : geoGrid) {
            for (const auto& c : row) {
              if (!c.empty()) {
                ++geoNonEmpty;
                geoChars += (int)c.size();
              }
            }
          }
          const bool preservesText = geoChars >= (int)(curChars * 0.98);
          const bool recoversCells = geoNonEmpty >= curNonEmpty + 2;
          const bool recoversChars = geoChars >= curChars + 6 && geoNonEmpty >= curNonEmpty;
          if (preservesText && (recoversCells || recoversChars)) {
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
  if (!structure || !cell) return false;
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
  if (!structure || !cell) return false;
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
