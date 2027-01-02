#pragma once
// Reusable end-to-end table recognition pipeline shared by the CLI and the GUI.
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "image_editor.h"
#include "xlsx.h"

namespace cv {
class Mat;
}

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
//   SelfDeveloped:  Snap2Excel-PP native pipeline (PP-OCR + SLANet/SLANeXt + RT-DETR cell det + CV wired grid)
//   MinerU:         MinerU basic C++ port (PP-OCR + SLANet_plus TableMatch + wired TableRecover)
//   MinerUStandard: MinerU standard — electronic PDFs prefer native text-layer tables; images,
//                   scanned PDFs, and complex tables use MinerU2.5-Pro-1.2B VLM (CPU + GPU)
//   MinerUAdvanced: MinerU advanced — thoroughly uses MinerU2.5-Pro-1.2B VLM end-to-end for
//                   all images and PDF pages (CPU + GPU)
//   Auto:           Recommended automatic router — electronic PDFs prefer native text layer;
//                   images/scans run SelfDeveloped first and escalate to MinerU Basic / local
//                   MinerU2.5-Pro VLM with bidirectional scorer arbitration only on anomalies.
enum class TableAlgorithm {
  SelfDeveloped = 0,
  MinerU = 1,
  MinerUStandard = 2,
  MinerUAdvanced = 3,
  Auto = 4,
};

inline bool isMinerUVlmAlgorithm(TableAlgorithm a) {
  return a == TableAlgorithm::MinerUStandard || a == TableAlgorithm::MinerUAdvanced;
}

inline bool usesSelfPipeline(TableAlgorithm a) {
  return a == TableAlgorithm::SelfDeveloped || a == TableAlgorithm::Auto;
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

// Preprocessing mode (model-first, orthogonal image-quality gating instead of brittle
// 16-class OpenCV scene heuristics):
//   Manual:       Honor individual EnhanceOptions flags (all off by default for Golden parity)
//   Auto:         Model-first adaptive mode: orthogonal, conservative image-quality checks
//                 (wide margins / dark mode / strong skew / watermark / red stamp / uneven scan)
//                 without guessing table topology or forcing aggressive CV grid overrides
//   RawModel:     Pure neural path: zero pixel-mutating OpenCV preprocessing, low-conf OCR refine only
//   ScanPhoto:    Scanned / photographed page: margin crop + deskew + illumination normalize + refine
//   Interference: Heavy stamp / watermark: watermark & red-stamp suppression + refine
//   DarkColor:    Dark-mode / colored rules: dark-mode invert + colored grid rules + refine
enum class PreprocessMode {
  Manual = 0,
  Auto = 1,
  RawModel = 2,
  ScanPhoto = 3,
  Interference = 4,
  DarkColor = 5,
  LowQuality = 6,
};

inline const char* preprocessModeKey(PreprocessMode m) {
  switch (m) {
    case PreprocessMode::Auto: return "auto";
    case PreprocessMode::RawModel: return "raw";
    case PreprocessMode::ScanPhoto: return "scan";
    case PreprocessMode::Interference: return "interference";
    case PreprocessMode::DarkColor: return "dark";
    case PreprocessMode::LowQuality: return "low_quality";
    case PreprocessMode::Manual:
    default: return "manual";
  }
}

inline const char* preprocessModeNameZh(PreprocessMode m) {
  switch (m) {
    case PreprocessMode::Auto: return "智能自适应";
    case PreprocessMode::RawModel: return "原图直出（纯模型）";
    case PreprocessMode::ScanPhoto: return "扫描/拍照增强";
    case PreprocessMode::Interference: return "水印/红章清理";
    case PreprocessMode::DarkColor: return "深色/彩底增强";
    case PreprocessMode::LowQuality: return "低质/模糊/褪色增强";
    case PreprocessMode::Manual:
    default: return "自定义";
  }
}

inline bool parsePreprocessMode(const std::string& raw, PreprocessMode& out) {
  std::string s;
  s.reserve(raw.size());
  for (unsigned char c : raw) {
    if (c >= 'A' && c <= 'Z') s.push_back((char)(c - 'A' + 'a'));
    else if (c == '-') s.push_back('_');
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
  if (s == "raw" || s == "model" || s == "neural" || s == "clean" || s == "standard") {
    out = PreprocessMode::RawModel;
    return true;
  }
  if (s == "scan" || s == "scanned" || s == "photo" || s == "camera" ||
      s == "warped" || s == "distorted" || s == "faint_line" || s == "broken_line" ||
      s == "10" || s == "15") {
    out = PreprocessMode::ScanPhoto;
    return true;
  }
  if (s == "interference" || s == "occluded" || s == "watermark" ||
      s == "stamp" || s == "seal" || s == "11") {
    out = PreprocessMode::Interference;
    return true;
  }
  if (s == "dark" || s == "dark_mode" || s == "color" || s == "zebra" ||
      s == "color_zebra" || s == "12") {
    out = PreprocessMode::DarkColor;
    return true;
  }
  if (s == "low_quality" || s == "lowquality" || s == "blur" || s == "deblur" ||
      s == "faded" || s == "thermal" || s == "photocopy" || s == "speckle" ||
      s == "noise" || s == "17") {
    out = PreprocessMode::LowQuality;
    return true;
  }
  if (s == "pure_wireless" || s == "multilingual" || s == "handwritten" ||
      s == "long_cell" || s == "web_ui" || s == "embedded" || s == "voucher" ||
      s == "invoice" || s == "18" || s == "19" || s == "20" || s == "21" ||
      s == "22" || s == "23" || s == "24") {
    out = PreprocessMode::Auto;
    return true;
  }
  // Backward-compatibility aliases for removed 16-scene topology keys: route to Auto.
  if (s == "wide" || s == "ultra_wide" || s == "long" || s == "ultra_long" ||
      s == "multipage" || s == "dense" || s == "high_density" || s == "merged" ||
      s == "merged_cells" || s == "nested" || s == "nested_table" || s == "diagonal" ||
      s == "diagonal_header" || s == "slash" || s == "composite" || s == "irregular" ||
      s == "stitched" || s == "hybrid" || s == "borderless" || s == "wireless" ||
      s == "special_line" || s == "dashed" || s == "dotted" || s == "mixed_content" ||
      s == "complex_content" || s == "complex" || s == "rotated" || s == "vertical" ||
      s == "rotate" || s == "multi_table" || s == "adjacent" || s == "side_by_side" ||
      s == "01" || s == "1" || s == "02" || s == "2" || s == "03" || s == "3" ||
      s == "04" || s == "4" || s == "05" || s == "5" || s == "06" || s == "6" ||
      s == "07" || s == "7" || s == "08" || s == "8" || s == "09" || s == "9" ||
      s == "13" || s == "14" || s == "16") {
    out = PreprocessMode::Auto;
    return true;
  }
  return false;
}

// Granular opt-in capture enhancements. Every flag defaults to false so ordinary
// screenshots match the Golden Test baseline bit-for-bit.
struct EnhanceOptions {
  // 裁切与几何校正
  bool cropMargins = false;        // crop wide solid borders (>= 8% width or height)
  bool stripWindowChrome = false;  // strip dark top browser/PDF-viewer window toolbar
  bool cropTableRoi = false;       // crop single closed bordered table from cluttered page
  bool dewarpPerspective = false;  // 4-point homography dewarp for angled table photos
  bool deskew = false;             // correct small rotation angles (0.6..15 deg) via Hough lines
  // 干扰与色彩清理
  bool invertDarkMode = false;     // detect dark-mode tables and invert to light background
  bool removeWatermark = false;    // erase diagonal & large translucent watermarks before recognition
  bool removeRedStamp = false;     // erase red circular official seals & bank stamps
  // 画质与扫描修复
  bool normalizeScan = false;      // normalize uneven paper illumination & shadows
  bool denoiseSpeckle = false;     // selective 3x3 impulse denoiser for salt-and-pepper noise
  bool boostFadedInk = false;      // contrast stretch for faded thermal/photocopy ink
  bool sharpenBlurry = false;      // unsharp mask for defocused/blurry captures
  // 识别与网格增强
  bool refineLowConf = false;      // sharpen + bicubic re-recognition for low-confidence (< 0.85) boxes
  bool colorRules = false;         // detect colored / low-contrast table grid lines
  // Automatic whole-page rotation (0/90/180/270) before the self pipeline. On by default
  // but strongly guarded: upright pages are detected as 0 and are left byte-for-byte
  // unchanged, so Golden parity holds. Kept OUT of any() so it never triggers the
  // pixel-transforming preprocessTableImage() path.
  bool autoOrient = true;
  // Scene-based preprocessing mode. Defaults to Manual so Golden Test runs without
  // explicit flags stay bit-for-bit identical to the accepted baseline.
  PreprocessMode mode = PreprocessMode::Manual;

  bool any() const {
    return cropMargins || stripWindowChrome || cropTableRoi || dewarpPerspective || deskew ||
           invertDarkMode || removeWatermark || removeRedStamp || normalizeScan ||
           denoiseSpeckle || boostFadedInk || sharpenBlurry || refineLowConf || colorRules;
  }
  bool hasActiveModeOrFlags() const {
    return mode != PreprocessMode::Manual || any();
  }
  bool all() const {
    return cropMargins && stripWindowChrome && cropTableRoi && dewarpPerspective && deskew &&
           invertDarkMode && removeWatermark && removeRedStamp && normalizeScan &&
           denoiseSpeckle && boostFadedInk && sharpenBlurry && refineLowConf && colorRules;
  }
  int enabledCount() const {
    return (cropMargins ? 1 : 0) + (stripWindowChrome ? 1 : 0) + (cropTableRoi ? 1 : 0) +
           (dewarpPerspective ? 1 : 0) + (deskew ? 1 : 0) + (invertDarkMode ? 1 : 0) +
           (removeWatermark ? 1 : 0) + (removeRedStamp ? 1 : 0) + (normalizeScan ? 1 : 0) +
           (denoiseSpeckle ? 1 : 0) + (boostFadedInk ? 1 : 0) + (sharpenBlurry ? 1 : 0) +
           (refineLowConf ? 1 : 0) + (colorRules ? 1 : 0);
  }
  bool sameFlags(const EnhanceOptions& o) const {
    return cropMargins == o.cropMargins && stripWindowChrome == o.stripWindowChrome &&
           cropTableRoi == o.cropTableRoi && dewarpPerspective == o.dewarpPerspective &&
           deskew == o.deskew && invertDarkMode == o.invertDarkMode &&
           removeWatermark == o.removeWatermark && removeRedStamp == o.removeRedStamp &&
           normalizeScan == o.normalizeScan && denoiseSpeckle == o.denoiseSpeckle &&
           boostFadedInk == o.boostFadedInk && sharpenBlurry == o.sharpenBlurry &&
           refineLowConf == o.refineLowConf && colorRules == o.colorRules;
  }
  static EnhanceOptions allEnabled() {
    EnhanceOptions o;
    o.cropMargins = true;
    o.stripWindowChrome = true;
    o.cropTableRoi = true;
    o.dewarpPerspective = true;
    o.deskew = true;
    o.invertDarkMode = true;
    o.removeWatermark = true;
    o.removeRedStamp = true;
    o.normalizeScan = true;
    o.denoiseSpeckle = true;
    o.boostFadedInk = true;
    o.sharpenBlurry = true;
    o.refineLowConf = true;
    o.colorRules = true;
    o.mode = PreprocessMode::Manual;
    return o;
  }
  static EnhanceOptions forPreset(PreprocessMode m, bool keepAutoOrient = true) {
    EnhanceOptions o;
    o.autoOrient = keepAutoOrient;
    o.mode = m;
    switch (m) {
      case PreprocessMode::RawModel:
        o.refineLowConf = true;
        break;
      case PreprocessMode::ScanPhoto:
        o.cropMargins = true;
        o.dewarpPerspective = true;
        o.deskew = true;
        o.normalizeScan = true;
        o.denoiseSpeckle = true;
        o.boostFadedInk = true;
        o.sharpenBlurry = true;
        o.refineLowConf = true;
        break;
      case PreprocessMode::Interference:
        o.cropMargins = true;
        o.removeWatermark = true;
        o.removeRedStamp = true;
        o.refineLowConf = true;
        break;
      case PreprocessMode::DarkColor:
        o.cropMargins = true;
        o.invertDarkMode = true;
        o.colorRules = true;
        o.refineLowConf = true;
        break;
      case PreprocessMode::LowQuality:
        o.cropMargins = true;
        o.deskew = true;
        o.normalizeScan = true;
        o.denoiseSpeckle = true;
        o.boostFadedInk = true;
        o.sharpenBlurry = true;
        o.refineLowConf = true;
        break;
      case PreprocessMode::Auto:
      case PreprocessMode::Manual:
      default:
        break;
    }
    return o;
  }

  bool operator==(const EnhanceOptions& o) const {
    return sameFlags(o) && autoOrient == o.autoOrient && mode == o.mode;
  }
  bool operator!=(const EnhanceOptions& o) const { return !(*this == o); }
};

// Policy for high-resolution 2D overlapping tile DBNet detection:
//   Auto:   Automatically tile large/dense pages when downscaled text height <= 12 px
//   Always: Force 2D overlapping tile detection on images larger than 1440 px
//   Off:    Disable 2D tiling (single full-page DBNet pass)
enum class DetTilingMode {
  Auto = 0,
  Always = 1,
  Off = 2,
};

// Options for PDF document recognition (e.g. multi-page bank statements exported from
// online banking apps or printed/scanned at offline self-service terminals).
struct PdfOptions {
  int dpi = 200;               // rasterization DPI (72..600); 200 DPI fits dense A4 statements
  int maxLongEdgePx = 0;       // 0 = auto (DPI + 64MP budget); otherwise explicit clamp (512..12000)
  std::string pageRange;       // 1-based range e.g. "1-5,8"; empty = all pages
  std::string password;        // optional password for encrypted PDF statements
  bool mergePages = true;      // stitch compatible consecutive page tables & dedupe headers
  bool stripPageNoise = true;  // strip page-number / print-timestamp footer rows on merge
  bool textLayer = true;       // use the PDF text layer for electronic PDFs; false forces render+OCR
  DetTilingMode detTiling = DetTilingMode::Auto;  // high-res 2D overlapping tile DBNet policy
  bool roiSupersample = true;  // adaptive 600 DPI PDFium local re-render for tiny/low-conf text

  bool operator==(const PdfOptions& o) const {
    return dpi == o.dpi && maxLongEdgePx == o.maxLongEdgePx && pageRange == o.pageRange &&
           password == o.password && mergePages == o.mergePages &&
           stripPageNoise == o.stripPageNoise && textLayer == o.textLayer &&
           detTiling == o.detTiling && roiSupersample == o.roiSupersample;
  }
  bool operator!=(const PdfOptions& o) const { return !(*this == o); }
};

// Resolved model directories (each contains inference.json / .pdiparams / .yml).
struct ModelDirs {
  std::string modelsRoot;  // base models folder (used for VLM GGUF auto-discovery)
  std::string structure;   // SLANet family
  std::string det;         // PP-OCRv6_*_det
  std::string rec;         // PP-OCRv6_*_rec
  std::string highAccRec;  // optional high-accuracy rec model for low-conf escalation (e.g. PP-OCRv6_medium_rec)
  std::string tableCls;    // PP-LCNet_x1_0_table_cls
  std::string wiredCell;   // RT-DETR-L_wired_table_cell_det
  std::string wirelessCell;  // RT-DETR-L_wireless_table_cell_det
  // Optional SelfDeveloped full-model pipeline extensions (empty = fallback to legacy).
  std::string docOri;             // PP-LCNet_x1_0_doc_ori (document orientation)
  std::string layoutDet;          // PP-DocLayoutV4 / PP-DocLayout_plus-L (layout + reading order)
  std::string wiredStructure;     // SLANeXt_wired (wired table structure)
  std::string wirelessStructure;  // SLANeXt_wireless (wireless table structure)
  // Full Deep Learning Suite extensions (DL-first with lightweight CV fallback when absent).
  std::string uvdoc;              // UVDoc (neural document geometric/curve unwarping)
  std::string textlineOri;        // PP-LCNet_x1_0_textline_ori (0/180 deg text-line orientation)
  std::string wiredLineSeg;       // WiredLineUNet (neural H/V table grid-line segmentation)
  std::string superRes;           // RealESRGAN_x4v3 (neural super-resolution for low-res/blurry text)
  std::string watermarkDet;       // WatermarkDet_YOLO11 (neural watermark/logo detection)
  std::string lama;               // LaMa (Big-LaMa Fourier-convolution large-mask inpainting)
  std::string formulaRec;         // PP-FormulaNet_plus-M (neural mathematical formula -> LaTeX)
  bool preferDeepLearning = true; // Use DL models by default ahead of CV heuristics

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
  // Wired-table gridline sensitivity (Auto / Standard / Adaptive / High).
  GridSensitivity gridSensitivity = GridSensitivity::Auto;

  // PDF rasterization, password, page selection, and cross-page merging options.
  PdfOptions pdf;

  // Table recognition algorithm (defaults to Auto, which runs SelfDeveloped first and
  // escalates to MinerU Basic / local MinerU2.5-Pro VLM only on detected anomalies).
  TableAlgorithm tableAlgorithm = TableAlgorithm::Auto;
  bool allowAutoVlmEscalation = true;  // False disables opportunistic CPU VLM stalls inside --doc
  OcrDevice ocrDevice = OcrDevice::Auto;
  int ocrGpuId = 0;

  // MinerU2.5-Pro VLM inference options (used by MinerUStandard and MinerUAdvanced).
  VlmOptions vlm;

  // Optional user-configured interactive image cleanup (eyedropper watermark/seal removal,
  // brush erase, scope mask, ROI crop, quarter rotation). Empty by default.
  ImageCleanupConfig cleanup;

  // Optional post-OCR watermark text filter (comma/semicolon/newline-separated literal
  // substrings or /regex/ rules stripped from every recognized cell). Empty by default.
  std::string watermarkTextFilter;

  // Returns true when all model paths and backend credentials match (ignoring runtime-only
  // image-enhancement flags that can be updated in place without reloading models).
  bool sameModels(const ModelDirs& o) const {
    return modelsRoot == o.modelsRoot && structure == o.structure && det == o.det &&
           rec == o.rec && highAccRec == o.highAccRec && tableCls == o.tableCls &&
           wiredCell == o.wiredCell && wirelessCell == o.wirelessCell &&
           docOri == o.docOri && layoutDet == o.layoutDet &&
           wiredStructure == o.wiredStructure && wirelessStructure == o.wirelessStructure &&
           uvdoc == o.uvdoc && textlineOri == o.textlineOri &&
           wiredLineSeg == o.wiredLineSeg && superRes == o.superRes &&
           watermarkDet == o.watermarkDet && lama == o.lama &&
           formulaRec == o.formulaRec && preferDeepLearning == o.preferDeepLearning &&
           useCloudOcr == o.useCloudOcr &&
           useTencentOcr == o.useTencentOcr && tencentVersion == o.tencentVersion &&
           tencentSecretId == o.tencentSecretId && tencentSecretKey == o.tencentSecretKey &&
           tencentRegion == o.tencentRegion && ocrDevice == o.ocrDevice &&
           ocrGpuId == o.ocrGpuId && vlm == o.vlm;
  }

  bool operator==(const ModelDirs& o) const {
    return sameModels(o) && enhance == o.enhance && gridSensitivity == o.gridSensitivity &&
           pdf == o.pdf && tableAlgorithm == o.tableAlgorithm &&
           allowAutoVlmEscalation == o.allowAutoVlmEscalation && cleanup == o.cleanup &&
           watermarkTextFilter == o.watermarkTextFilter;
  }
  bool operator!=(const ModelDirs& o) const { return !(*this == o); }
};

struct TableResult {
  std::vector<std::vector<std::string>> grid;  // UTF-8 cell text
  // Same shape as `grid`: merged ranges from the structure model. Empty when no spans.
  std::vector<std::vector<CellSpan>> spans;
  // Optional per-cell horizontal alignment overrides (auto-detected or edited in GUI).
  std::vector<std::vector<CellAlign>> aligns;
  // Optional per-cell visual styles sampled from the source image (fill/font color,
  // bold emphasis, per-edge border mask, diagonal slash header).
  std::vector<std::vector<CellVisualStyle>> cellStyles;
  // Optional per-cell minimum OCR confidence in [0..1] (-1 = empty/unmapped).
  std::vector<std::vector<float>> cellConf;
  // Optional per-cell normalized [0..1] bounding box on the source page image.
  std::vector<std::vector<CellNormRect>> cellBoxes;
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
  std::string engineUsed;                      // actual engine/route label for UI display (UTF-8)
  std::string routeReason;                     // TAB-01 machine-readable routing/arbitration reason
  bool fallbackUsed = false;                   // TAB-01 true when MinerU/VLM fallback replaced primary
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

  // Recognizes tables directly from an in-memory BGR Mat without temporary disk I/O.
  std::vector<TableResult> runMat(const cv::Mat& bgr, const ProgressFn& progress = nullptr,
                                  const std::atomic<bool>* cancel = nullptr,
                                  bool isPdfPage = false) const;

  // Frees every predictor held by a reuseModels instance (det/rec/cls/structure/cell/vlm).
  // Safe to call between runs; the next run() reloads them. No-op otherwise.
  void releaseModels() const;

  // Updates model residency policy in place; setting `reuse = false` immediately releases
  // any cached predictors and switches subsequent runs to non-overlapping stage lifetimes.
  void setReuseModels(bool reuse);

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

  // Updates interactive image-cleanup settings in place without reloading models.
  void setImageCleanup(const ImageCleanupConfig& cleanup);

  // Updates post-OCR custom watermark text filter rules in place without reloading models.
  void setWatermarkTextFilter(const std::string& filter);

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
