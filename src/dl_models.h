#pragma once
// Unified C++17 Deep Learning model wrappers for Snap2Excel-PP:
//   - DocUnwarpModel    (UVDoc: geometric / curved / perspective document unwarping)
//   - TextlineOriModel  (PP-LCNet_x1_0_textline_ori: 0/180 deg text-line orientation)
//   - WiredLineSegModel (WiredLineUNet: deep semantic H/V table grid-line segmentation)
//   - SuperResModel     (RealESRGAN_x4v3: neural super-resolution for tiny/blurry text)
//   - WatermarkDetModel (WatermarkDet_YOLO11: neural watermark/logo region detection)
//   - LaMaInpaintModel  (Big-LaMa FP32: Fourier-convolution large-mask inpainting)
//   - FormulaRecModel   (PP-FormulaNet_plus-M: mathematical formula image -> LaTeX)
//
// Also provides a thread-local RAII bridge (`ScopedNeuralGridMasks`) so wired_grid.h and
// table_scorer.h consume precomputed WiredLineUNet H/V masks without redundant inference,
// plus a lazy-cached `NeuralToolkit` used by preprocess.h and image_editor.h.
#include <opencv2/core.hpp>

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "engine.h"

namespace tr {

// ---------------------------------------------------------------------------
// 1. Document Unwarping (UVDoc)
// ---------------------------------------------------------------------------
class DocUnwarpModel {
 public:
  explicit DocUnwarpModel(const std::string& modelDir, EngineOptions opt = EngineOptions{});

  // Unwarps a distorted/photographed/curved document image. Preserves full resolution
  // up to `maxLongSide` pixels (default 2048). Returns a BGR CV_8UC3 Mat.
  cv::Mat unwarp(const cv::Mat& bgr, int maxLongSide = 2048);

 private:
  Engine eng_;
  std::string inputName_;
};

// ---------------------------------------------------------------------------
// 2. Text-Line Orientation Classification (PP-LCNet_x1_0_textline_ori)
// ---------------------------------------------------------------------------
class TextlineOriModel {
 public:
  explicit TextlineOriModel(const std::string& modelDir, EngineOptions opt = EngineOptions{});

  // Returns (angleDeg /* 0 or 180 */, confidence) for one text-line crop.
  std::pair<int, double> classify(const cv::Mat& bgrCrop);

  // Batched classification (up to 16 crops per forward pass) for fast OCR pipelines.
  std::vector<std::pair<int, double>> classifyBatch(const std::vector<cv::Mat>& crops);

 private:
  Engine eng_;
  std::vector<std::string> labels_;
};

// ---------------------------------------------------------------------------
// 3. Neural Wired Table Grid-Line Segmentation (WiredLineUNet)
// ---------------------------------------------------------------------------
class WiredLineSegModel {
 public:
  explicit WiredLineSegModel(const std::string& modelDir, EngineOptions opt = EngineOptions{});

  // Predicts clean binary (0/255 CV_8UC1) horizontal and vertical table line masks
  // at the original image resolution, thinned to crisp centerlines.
  bool segmentLines(const cv::Mat& bgr, cv::Mat* hMask, cv::Mat* vMask, int workSize = 1024);

 private:
  Engine eng_;
  std::string inputName_;
};

// Thread-local RAII hook that injects precomputed WiredLineUNet H/V masks into
// wired_grid.h::extractGridLineMasksAdaptive for the exact matching image size.
struct ActiveNeuralGridMasks {
  int rows = 0;
  int cols = 0;
  const cv::Mat* hMask = nullptr;
  const cv::Mat* vMask = nullptr;
};

const ActiveNeuralGridMasks* currentNeuralGridMasks();

class ScopedNeuralGridMasks {
 public:
  ScopedNeuralGridMasks(const cv::Mat& img, const cv::Mat& hMask, const cv::Mat& vMask);
  ~ScopedNeuralGridMasks();

  ScopedNeuralGridMasks(const ScopedNeuralGridMasks&) = delete;
  ScopedNeuralGridMasks& operator=(const ScopedNeuralGridMasks&) = delete;

 private:
  ActiveNeuralGridMasks prev_;
  bool hadPrev_ = false;
  bool installed_ = false;
};

// ---------------------------------------------------------------------------
// 4. Neural Super-Resolution (RealESRGAN_x4v3)
// ---------------------------------------------------------------------------
class SuperResModel {
 public:
  explicit SuperResModel(const std::string& modelDir, EngineOptions opt = EngineOptions{});

  // Upscales `bgr` by `targetScale` (clamped to [1.25, 4.0]). Runs native 4x CNN SR
  // (tiled with smooth overlap blending for large images) and downsamples via INTER_AREA
  // when targetScale < 4.0 for sharp anti-aliased strokes.
  cv::Mat upscale(const cv::Mat& bgr, double targetScale = 2.0, int tileSize = 256);

 private:
  cv::Mat runTile4x(const cv::Mat& tileBgr);

  Engine eng_;
  std::string inputName_;
};

// ---------------------------------------------------------------------------
// 5. Neural Watermark / Logo Detection (WatermarkDet_YOLO11)
// ---------------------------------------------------------------------------
struct WatermarkBox {
  cv::Rect rect;
  double score = 0.0;
};

class WatermarkDetModel {
 public:
  explicit WatermarkDetModel(const std::string& modelDir, EngineOptions opt = EngineOptions{});

  // Detects watermark / logo bounding boxes in original image coordinates.
  std::vector<WatermarkBox> detect(const cv::Mat& bgr, double confThresh = 0.42,
                                   double iouThresh = 0.45);

 private:
  Engine eng_;
  std::string inputName_;
};

// ---------------------------------------------------------------------------
// 6. Neural Large-Mask Inpainting (Big-LaMa FP32)
// ---------------------------------------------------------------------------
class LaMaInpaintModel {
 public:
  explicit LaMaInpaintModel(const std::string& modelDir, EngineOptions opt = EngineOptions{});

  // Inpaints non-zero regions of `mask8u` (CV_8UC1) in `bgr` (CV_8UC3) using 512x512
  // Fourier-convolution LaMa patches, compositing only the masked pixels back so
  // unmasked document text remains 100% full-resolution sharp.
  cv::Mat inpaint(const cv::Mat& bgr, const cv::Mat& mask8u);

 private:
  cv::Mat runPatch512(const cv::Mat& patchBgr, const cv::Mat& patchMask);

  Engine eng_;
  std::string imgInputName_;
  std::string maskInputName_;
};

// ---------------------------------------------------------------------------
// 7. Neural Mathematical Formula Recognition (PP-FormulaNet_plus-M)
// ---------------------------------------------------------------------------
class FormulaRecModel {
 public:
  explicit FormulaRecModel(const std::string& modelDir, EngineOptions opt = EngineOptions{});

  // Recognizes a cropped formula image (display or inline) and returns clean LaTeX.
  // Supports per-call timeout & cancellation so runaway autoregressive loops never stall export.
  std::string recognize(const cv::Mat& bgrCrop, const std::atomic<bool>* cancel = nullptr,
                        int timeoutMs = 15000, bool* timedOut = nullptr);

 private:
  std::string decodeTokens(const std::vector<int64_t>& ids) const;

  Engine eng_;
  std::string inputName_;
  int inputSize_ = 384;
  std::vector<std::string> idToToken_;
};

// ---------------------------------------------------------------------------
// Shared lazy-cached Neural Cleanup & Preprocessing Service
// ---------------------------------------------------------------------------
// Allows preprocess.h and image_editor.h (CLI & GUI) to invoke UVDoc, SuperRes,
// WatermarkDet, and LaMa without reloading weights on every call. Thread-safe.
struct NeuralModelPaths {
  std::string uvdoc;
  std::string superRes;
  std::string watermarkDet;
  std::string lama;
};

// Configures the global model directories used by neural preprocessing & cleanup.
void setNeuralServicePaths(const NeuralModelPaths& paths);
NeuralModelPaths getNeuralServicePaths();
void releaseNeuralServiceModels();

// Convenience helpers returning true when the corresponding neural model is available
// and successfully processed the image (false => caller may fall back to lightweight CV).
bool tryNeuralUnwarp(const cv::Mat& bgr, cv::Mat& outBgr);
bool tryNeuralSuperRes(const cv::Mat& bgr, double targetScale, cv::Mat& outBgr);
bool tryNeuralDetectWatermarks(const cv::Mat& bgr, std::vector<WatermarkBox>& outBoxes,
                               double confThresh = 0.42);
bool tryNeuralInpaint(const cv::Mat& bgr, const cv::Mat& mask8u, cv::Mat& outBgr);
bool hasNeuralInpaintModel();
bool hasNeuralUnwarpModel();
bool hasNeuralSuperResModel();

}  // namespace tr
