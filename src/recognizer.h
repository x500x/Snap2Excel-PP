#pragma once
// Reusable end-to-end table recognition pipeline shared by the CLI and the GUI.
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "xlsx.h"

namespace tr {

// Sensitivity policy for CV table grid-line detection (wired_grid.h).
// Auto tries Standard first (preserving Golden Test parity on clean screenshots)
// and escalates through Adaptive (faint/uneven-lighting/colored rules) and High
// (dashed/dotted/ultra-faint rules) only when the previous tier cannot recover a
// valid rectangular table grid.
enum class GridSensitivity {
  Auto = 0,
  Standard = 1,
  Adaptive = 2,
  High = 3,
};

// Table recognition algorithm backend:
//   SelfDeveloped:  Snap2Excel-PP native pipeline (PP-OCR + SLANet + RT-DETR cell det + CV wired grid)
//   MinerU:         MinerU basic C++ port (PP-OCR + SLANet_plus TableMatch + wired TableRecover)
//   MinerUStandard: MinerU standard — electronic PDFs prefer native text-layer tables; images,
//                   scanned PDFs, and complex tables use MinerU2.5-Pro-1.2B VLM (CPU + GPU)
//   MinerUAdvanced: MinerU advanced — thoroughly uses MinerU2.5-Pro-1.2B VLM end-to-end for
//                   all images and PDF pages (CPU + GPU)
enum class TableAlgorithm {
  SelfDeveloped = 0,
  MinerU = 1,
  MinerUStandard = 2,
  MinerUAdvanced = 3,
};

inline bool isMinerUVlmAlgorithm(TableAlgorithm a) {
  return a == TableAlgorithm::MinerUStandard || a == TableAlgorithm::MinerUAdvanced;
}

// Execution device preference for MinerU2.5-Pro VLM (llama.cpp):
//   Auto: prefer GPU (CUDA / Vulkan) when available, automatically fall back to CPU
//   Gpu:  require GPU offload (CUDA / Vulkan)
//   Cpu:  force CPU-only execution (n_gpu_layers = 0, no mmproj GPU offload)
enum class VlmDevice {
  Auto = 0,
  Gpu = 1,
  Cpu = 2,
};

// Execution device preference for local Paddle Inference (PP-OCR / SLANet / PP-LCNet / RT-DETR):
//   Auto: prefer CUDA GPU when a GPU-enabled Paddle runtime and NVIDIA GPU are available,
//         otherwise seamlessly fall back to CPU.
//   Gpu:  require CUDA GPU execution.
//   Cpu:  force CPU execution (preserves exact Golden Test parity and CPU multi-core path).
enum class OcrDevice {
  Auto = 0,
  Gpu = 1,
  Cpu = 2,
};

// Configuration for MinerU2.5-Pro-1.2B VLM inference (Standard / Advanced).
struct VlmOptions {
  std::string modelPath;    // optional explicit GGUF decoder path; empty = auto-discover
  std::string mmprojPath;   // optional explicit GGUF vision projector path; empty = auto-discover
  VlmDevice device = VlmDevice::Auto;
  int gpuLayers = -1;       // -1 = all layers on GPU (when GPU active), 0 = CPU only
  int threads = 0;          // 0 = auto from HardwareProfile P-core budget
  int nCtx = 8192;          // context window size (image tokens + generated OTSL/HTML tokens)
  int maxNewTokens = 4096;  // maximum generated tokens per table
  std::string serverUrl;    // optional OpenAI-compatible VLM endpoint (llama-server/vLLM/LMDeploy)
  std::string llamaBinDir;  // optional folder containing llama-server.exe / llama-mtmd-cli.exe

  bool operator==(const VlmOptions& o) const {
    return modelPath == o.modelPath && mmprojPath == o.mmprojPath && device == o.device &&
           gpuLayers == o.gpuLayers && threads == o.threads && nCtx == o.nCtx &&
           maxNewTokens == o.maxNewTokens && serverUrl == o.serverUrl &&
           llamaBinDir == o.llamaBinDir;
  }
  bool operator!=(const VlmOptions& o) const { return !(*this == o); }
};

// Preprocessing scene mode:
//   Manual:          Use individual EnhanceOptions toggle flags (all off by default for Golden parity)
//   Auto:            Automatically classify the input image scene, display the detected mode,
//                    and apply the matching preprocessing preset before recognition
//   CleanScreenshot: Clean digital light-mode screenshot (keep pixels crisp, crop wide margins only)
//   DarkMode:        Dark background + light text (invert to light background + margin crop)
//   ScannedDoc:      Scanned paper document (margin crop + deskew + illumination norm + watermark/stamp + refine)
//   PhotoCapture:    Camera photo of screen/paper (margin crop + deskew + illumination norm + refine + color rules)
//   WatermarkStamp:  Table with translucent watermarks or red/colored stamps (watermark + stamp + color rules)
//   ColorTable:      Table with colored/pastel borders and headers (margin crop + color rules + refine)
enum class PreprocessMode {
  Manual = 0,
  Auto = 1,
  CleanScreenshot = 2,
  DarkMode = 3,
  ScannedDoc = 4,
  PhotoCapture = 5,
  WatermarkStamp = 6,
  ColorTable = 7,
};

inline const char* preprocessModeKey(PreprocessMode m) {
  switch (m) {
    case PreprocessMode::Auto: return "auto";
    case PreprocessMode::CleanScreenshot: return "clean";
    case PreprocessMode::DarkMode: return "dark";
    case PreprocessMode::ScannedDoc: return "scan";
    case PreprocessMode::PhotoCapture: return "photo";
    case PreprocessMode::WatermarkStamp: return "watermark";
    case PreprocessMode::ColorTable: return "color";
    case PreprocessMode::Manual:
    default: return "manual";
  }
}

inline const char* preprocessModeNameZh(PreprocessMode m) {
  switch (m) {
    case PreprocessMode::Auto: return "自动识别";
    case PreprocessMode::CleanScreenshot: return "标准截图";
    case PreprocessMode::DarkMode: return "深色模式";
    case PreprocessMode::ScannedDoc: return "扫描文档";
    case PreprocessMode::PhotoCapture: return "拍照翻拍";
    case PreprocessMode::WatermarkStamp: return "水印/印章";
    case PreprocessMode::ColorTable: return "彩色表格";
    case PreprocessMode::Manual:
    default: return "自定义";
  }
}

inline bool parsePreprocessMode(const std::string& raw, PreprocessMode& out) {
  std::string s;
  s.reserve(raw.size());
  for (unsigned char c : raw) {
    if (c >= 'A' && c <= 'Z') s.push_back((char)(c - 'A' + 'a'));
    else s.push_back((char)c);
  }
  if (s == "manual" || s == "custom" || s == "off") {
    out = PreprocessMode::Manual;
    return true;
  }
  if (s == "auto") {
    out = PreprocessMode::Auto;
    return true;
  }
  if (s == "clean" || s == "screenshot" || s == "standard") {
    out = PreprocessMode::CleanScreenshot;
    return true;
  }
  if (s == "dark" || s == "dark-mode" || s == "darkmode") {
    out = PreprocessMode::DarkMode;
    return true;
  }
  if (s == "scan" || s == "scanned" || s == "document") {
    out = PreprocessMode::ScannedDoc;
    return true;
  }
  if (s == "photo" || s == "camera") {
    out = PreprocessMode::PhotoCapture;
    return true;
  }
  if (s == "watermark" || s == "stamp" || s == "seal") {
    out = PreprocessMode::WatermarkStamp;
    return true;
  }
  if (s == "color" || s == "color-table" || s == "colorful") {
    out = PreprocessMode::ColorTable;
    return true;
  }
  return false;
}

// Granular opt-in capture enhancements. Every flag defaults to false so ordinary
// screenshots match the Golden Test baseline bit-for-bit.
struct EnhanceOptions {
  bool cropMargins = false;     // crop wide solid borders (>= 8% width or height)
  bool invertDarkMode = false;  // detect dark-mode tables and invert to light background
  bool deskew = false;          // correct small rotation angles (0.6..15 deg) via Hough lines
  bool refineLowConf = false;   // sharpen + bicubic re-recognition for low-confidence (< 0.85) boxes
  bool colorRules = false;      // detect colored / low-contrast table grid lines
  bool removeWatermark = false; // erase large translucent watermarks before recognition
  // Automatic whole-page rotation (0/90/180/270) before the self pipeline. On by default
  // but strongly guarded: upright pages are detected as 0 and are left byte-for-byte
  // unchanged, so Golden parity holds. Kept OUT of any() so it never triggers the
  // pixel-transforming preprocessTableImage() path.
  bool autoOrient = true;
  // Scene-based preprocessing mode. Defaults to Manual so Golden Test runs without
  // explicit flags stay bit-for-bit identical to the accepted baseline.
  PreprocessMode mode = PreprocessMode::Manual;

  bool any() const {
    return cropMargins || invertDarkMode || deskew || refineLowConf || colorRules ||
           removeWatermark;
  }
  bool hasActiveModeOrFlags() const {
    return mode != PreprocessMode::Manual || any();
  }
  bool all() const {
    return cropMargins && invertDarkMode && deskew && refineLowConf && colorRules &&
           removeWatermark;
  }
  int enabledCount() const {
    return (cropMargins ? 1 : 0) + (invertDarkMode ? 1 : 0) + (deskew ? 1 : 0) +
           (refineLowConf ? 1 : 0) + (colorRules ? 1 : 0) + (removeWatermark ? 1 : 0);
  }
  static EnhanceOptions allEnabled() {
    EnhanceOptions o;
    o.cropMargins = true;
    o.invertDarkMode = true;
    o.deskew = true;
    o.refineLowConf = true;
    o.colorRules = true;
    o.removeWatermark = true;
    o.mode = PreprocessMode::Manual;
    return o;
  }
  static EnhanceOptions forPreset(PreprocessMode m, bool keepAutoOrient = true) {
    EnhanceOptions o;
    o.autoOrient = keepAutoOrient;
    o.mode = m;
    switch (m) {
      case PreprocessMode::CleanScreenshot:
        break;
      case PreprocessMode::DarkMode:
        o.cropMargins = true;
        o.invertDarkMode = true;
        break;
      case PreprocessMode::ScannedDoc:
        o.cropMargins = true;
        o.deskew = true;
        o.removeWatermark = true;
        o.refineLowConf = true;
        break;
      case PreprocessMode::PhotoCapture:
        o.cropMargins = true;
        o.deskew = true;
        o.refineLowConf = true;
        o.colorRules = true;
        break;
      case PreprocessMode::WatermarkStamp:
        o.removeWatermark = true;
        o.colorRules = true;
        break;
      case PreprocessMode::ColorTable:
        o.cropMargins = true;
        o.refineLowConf = true;
        o.colorRules = true;
        break;
      case PreprocessMode::Auto:
      case PreprocessMode::Manual:
      default:
        break;
    }
    return o;
  }

  bool operator==(const EnhanceOptions& o) const {
    return cropMargins == o.cropMargins && invertDarkMode == o.invertDarkMode &&
           deskew == o.deskew && refineLowConf == o.refineLowConf &&
           colorRules == o.colorRules && removeWatermark == o.removeWatermark &&
           autoOrient == o.autoOrient && mode == o.mode;
  }
  bool operator!=(const EnhanceOptions& o) const { return !(*this == o); }
};

// Options for PDF document recognition (e.g. multi-page bank statements exported from
// online banking apps or printed/scanned at offline self-service terminals).
struct PdfOptions {
  int dpi = 200;               // rasterization DPI (72..400); 200 DPI fits dense A4 statements
  int maxLongEdgePx = 3200;    // clamp rendered page long edge to bound peak RAM
  std::string pageRange;       // 1-based range e.g. "1-5,8"; empty = all pages
  std::string password;        // optional password for encrypted PDF statements
  bool mergePages = true;      // stitch compatible consecutive page tables & dedupe headers
  bool stripPageNoise = true;  // strip page-number / print-timestamp footer rows on merge
  bool textLayer = true;       // use the PDF text layer for electronic PDFs; false forces render+OCR

  bool operator==(const PdfOptions& o) const {
    return dpi == o.dpi && maxLongEdgePx == o.maxLongEdgePx && pageRange == o.pageRange &&
           password == o.password && mergePages == o.mergePages &&
           stripPageNoise == o.stripPageNoise && textLayer == o.textLayer;
  }
  bool operator!=(const PdfOptions& o) const { return !(*this == o); }
};

// Resolved model directories (each contains inference.json / .pdiparams / .yml).
struct ModelDirs {
  std::string modelsRoot;  // base models folder (used for VLM GGUF auto-discovery)
  std::string structure;   // SLANet family
  std::string det;         // PP-OCRv6_*_det
  std::string rec;         // PP-OCRv6_*_rec
  std::string tableCls;    // PP-LCNet_x1_0_table_cls
  std::string wiredCell;   // RT-DETR-L_wired_table_cell_det
  std::string wirelessCell;  // RT-DETR-L_wireless_table_cell_det

  // Optional cloud OCR (PP-OCRv5 / PP-OCRv6). When enabled, det/rec are not loaded
  // and the OCR stage calls the PaddleOCR AI Studio API instead.
  bool useCloudOcr = false;
  std::string cloudToken;
  std::string cloudModel = "PP-OCRv6";

  // Optional Tencent Cloud table-recognition backend (v1/v2/v3). When enabled the
  // whole table comes from the Tencent API; no local model is loaded.
  bool useTencentOcr = false;
  std::string tencentVersion = "v3";
  std::string tencentSecretId;
  std::string tencentSecretKey;
  std::string tencentRegion;

  // Granular opt-in capture enhancements (margin crop, dark-mode inversion, deskew,
  // low-confidence re-recognition, colored grid-line detection). All off by default
  // because they can change the recognised text; the Golden Test's references were
  // produced without them.
  EnhanceOptions enhance;

  // Grid-line detection sensitivity policy for dense wired-table recovery and
  // high-res column-rule text splitting. Defaults to Auto (progressive escalation).
  GridSensitivity gridSensitivity = GridSensitivity::Auto;

  // PDF rasterization, password, page selection, and cross-page merging options.
  PdfOptions pdf;

  // Table recognition algorithm (defaults to MinerU basic; select SelfDeveloped explicitly
  // for the self-developed pipeline and Golden Test parity, or MinerUStandard / MinerUAdvanced
  // for MinerU2.5-Pro VLM).
  TableAlgorithm tableAlgorithm = TableAlgorithm::MinerU;

  // Execution device for local Paddle Inference (PP-OCR / SLANet / PP-LCNet / RT-DETR).
  OcrDevice ocrDevice = OcrDevice::Auto;
  int ocrGpuId = 0;

  // MinerU2.5-Pro VLM inference options (used by MinerUStandard and MinerUAdvanced).
  VlmOptions vlm;

  // Returns true when all model paths and backend credentials match (ignoring runtime-only
  // image-enhancement flags that can be updated in place without reloading models).
  bool sameModels(const ModelDirs& o) const {
    return modelsRoot == o.modelsRoot && structure == o.structure && det == o.det &&
           rec == o.rec && tableCls == o.tableCls && wiredCell == o.wiredCell &&
           wirelessCell == o.wirelessCell && useCloudOcr == o.useCloudOcr &&
           cloudToken == o.cloudToken && cloudModel == o.cloudModel &&
           useTencentOcr == o.useTencentOcr && tencentVersion == o.tencentVersion &&
           tencentSecretId == o.tencentSecretId && tencentSecretKey == o.tencentSecretKey &&
           tencentRegion == o.tencentRegion && ocrDevice == o.ocrDevice &&
           ocrGpuId == o.ocrGpuId && vlm == o.vlm;
  }

  bool operator==(const ModelDirs& o) const {
    return sameModels(o) && enhance == o.enhance && gridSensitivity == o.gridSensitivity &&
           pdf == o.pdf && tableAlgorithm == o.tableAlgorithm;
  }
  bool operator!=(const ModelDirs& o) const { return !(*this == o); }
};

struct TableResult {
  std::vector<std::vector<std::string>> grid;  // UTF-8 cell text
  // Same shape as `grid`: merged ranges from the structure model. Empty when no spans.
  std::vector<std::vector<CellSpan>> spans;
  // Column widths / row heights in pixels, measured from the structure model's cell
  // boxes so the sheet keeps the proportions of the source image.
  std::vector<double> colPx;
  std::vector<double> rowPx;
  std::string html;                            // pred_html before empty-row stripping
  std::string tableCls;                        // "wired_table" / "wireless_table" / "mineru_vlm_*"
  std::string sheetName;                       // optional worksheet name (e.g. PDF page range)
  int pageStart = 0;                           // 1-based first PDF page (0 for images)
  int pageEnd = 0;                             // 1-based last PDF page (0 for images)
  std::string preprocessMode;                  // resolved preprocess mode label (UTF-8)
  std::string preprocessDetail;                // detection reason or applied steps (UTF-8)
};

// Progress is reported as 0..100 plus a short human-readable stage name.
using ProgressFn = std::function<void(int percent, const std::wstring& stage)>;

class Cancelled {};

// Loads each model only for the stage that uses it and frees it afterwards, so the
// predictors never overlap (the cell detector alone is ~123 MB). Constructing is cheap;
// the first run pays the model-load time.
class Recognizer {
 public:
  // Optional: provision a model folder on demand. The GUI uses it to download the
  // cell-detection model after the table type (wired/wireless) is known, so only the
  // one actually needed is fetched. Return false and set `error` on failure.
  using ProvisionFn = std::function<bool(const std::string& modelDir, std::string& error)>;
  // `reuseModels` keeps each stage's predictor alive between run() calls, so a batch
  // caller pays the model-load time once instead of per image. All predictors then stay
  // resident (only one cell detector at a time), which raises steady-state memory; the
  // single-shot GUI leaves it false.
  explicit Recognizer(const ModelDirs& dirs, ProvisionFn provision = nullptr,
                      bool reuseModels = false);

  // Runs the full pipeline on one image. `cancel` may be null. Throws Cancelled or
  // std::runtime_error. Returns one entry per detected table (local pipeline yields one;
  // the Tencent and VLM backends can yield several), each with cell text as a rectangular grid.
  std::vector<TableResult> run(const std::string& imagePath, const ProgressFn& progress,
                               const std::atomic<bool>* cancel) const;

  // Frees every predictor held by a reuseModels instance (det/rec/cls/structure/cell/vlm).
  // Safe to call between runs; the next run() reloads them. No-op otherwise.
  void releaseModels() const;

  // Replaces the on-demand model provisioner. The GUI uses this so a long-lived
  // recognizer picks up the current run's download callback instead of a stale one.
  void setProvision(ProvisionFn provision);

  // Updates runtime image-enhancement flags in place so toggling enhancements never
  // discards already-loaded neural network predictors.
  void setEnhance(const EnhanceOptions& enhance);

  // Updates PDF options (password, page range, DPI, cross-page merge) without reloading models.
  void setPdfOptions(const PdfOptions& pdf);

  // Updates the table recognition algorithm in place without reloading neural models.
  void setTableAlgorithm(TableAlgorithm algorithm);

  // Updates VLM options; releases the cached VLM engine if device/model/endpoint changed.
  void setVlmOptions(const VlmOptions& vlm);

  // The directory set this recognizer was constructed with.
  const ModelDirs& dirs() const;

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

// Parses pred_html into a rectangular grid, applying rowspan/colspan. `spans`, when
// given, receives one CellSpan per grid cell; merged ranges are marked on the anchor
// and every covered cell points back at it.
std::vector<std::vector<std::string>> htmlToGrid(const std::string& html,
                                                 std::vector<std::vector<CellSpan>>* spans = nullptr);

}  // namespace tr
