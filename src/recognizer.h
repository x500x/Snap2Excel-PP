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
// 16 complex table modes (grouped by size/density, topology, line style, and content/warp)
// plus Auto (CV-detected before processing) and Manual (granular checkboxes, default for Golden Test):
//   01 UltraWide          超宽表           (wide)
//   02 UltraLong          超长/跨页表      (long)
//   03 Dense              密集/高密表      (dense)
//   04 MergedCells        合并单元格表     (merged)
//   05 NestedTable        嵌套表（表中表）  (nested)
//   06 DiagonalHeader     斜线表头表       (diagonal)
//   07 CompositeIrregular 异形/拼接复合表   (composite)
//   08 HybridBorderless   无线/有线混合表   (hybrid)
//   09 SpecialLineStyle   特殊线型表       (special_line)
//   10 FaintBrokenLine    浅色线/断线表    (faint_line)
//   11 HeavyInterference  强干扰/遮挡表    (occluded)
//   12 ColorZebra         彩底/斑马纹表    (zebra)
//   13 ComplexContent     复杂内容混排表   (mixed_content)
//   14 RotatedVertical    旋转/竖排表      (rotated)
//   15 WarpedDistorted    形变/畸变表      (warped)
//   16 MultiTableAdjacent 多表紧邻/并排表   (multi_table)
enum class PreprocessMode {
  Manual = 0,
  Auto = 1,
  UltraWide = 2,
  UltraLong = 3,
  Dense = 4,
  MergedCells = 5,
  NestedTable = 6,
  DiagonalHeader = 7,
  CompositeIrregular = 8,
  HybridBorderless = 9,
  SpecialLineStyle = 10,
  FaintBrokenLine = 11,
  HeavyInterference = 12,
  ColorZebra = 13,
  ComplexContent = 14,
  RotatedVertical = 15,
  WarpedDistorted = 16,
  MultiTableAdjacent = 17,
};

inline const char* preprocessModeKey(PreprocessMode m) {
  switch (m) {
    case PreprocessMode::Auto: return "auto";
    case PreprocessMode::UltraWide: return "wide";
    case PreprocessMode::UltraLong: return "long";
    case PreprocessMode::Dense: return "dense";
    case PreprocessMode::MergedCells: return "merged";
    case PreprocessMode::NestedTable: return "nested";
    case PreprocessMode::DiagonalHeader: return "diagonal";
    case PreprocessMode::CompositeIrregular: return "composite";
    case PreprocessMode::HybridBorderless: return "hybrid";
    case PreprocessMode::SpecialLineStyle: return "special_line";
    case PreprocessMode::FaintBrokenLine: return "faint_line";
    case PreprocessMode::HeavyInterference: return "occluded";
    case PreprocessMode::ColorZebra: return "zebra";
    case PreprocessMode::ComplexContent: return "mixed_content";
    case PreprocessMode::RotatedVertical: return "rotated";
    case PreprocessMode::WarpedDistorted: return "warped";
    case PreprocessMode::MultiTableAdjacent: return "multi_table";
    case PreprocessMode::Manual:
    default: return "manual";
  }
}

inline const char* preprocessModeNameZh(PreprocessMode m) {
  switch (m) {
    case PreprocessMode::Auto: return "自动识别";
    case PreprocessMode::UltraWide: return "超宽表";
    case PreprocessMode::UltraLong: return "超长/跨页表";
    case PreprocessMode::Dense: return "密集/高密表";
    case PreprocessMode::MergedCells: return "合并单元格表";
    case PreprocessMode::NestedTable: return "嵌套表（表中表）";
    case PreprocessMode::DiagonalHeader: return "斜线表头表";
    case PreprocessMode::CompositeIrregular: return "异形/拼接复合表";
    case PreprocessMode::HybridBorderless: return "无线/有线混合表";
    case PreprocessMode::SpecialLineStyle: return "特殊线型表";
    case PreprocessMode::FaintBrokenLine: return "浅色线/断线表";
    case PreprocessMode::HeavyInterference: return "强干扰/遮挡表";
    case PreprocessMode::ColorZebra: return "彩底/斑马纹表";
    case PreprocessMode::ComplexContent: return "复杂内容混排表";
    case PreprocessMode::RotatedVertical: return "旋转/竖排表";
    case PreprocessMode::WarpedDistorted: return "形变/畸变表";
    case PreprocessMode::MultiTableAdjacent: return "多表紧邻/并排表";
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
  if (s == "wide" || s == "ultra_wide" || s == "01" || s == "1") {
    out = PreprocessMode::UltraWide;
    return true;
  }
  if (s == "long" || s == "ultra_long" || s == "multipage" || s == "02" || s == "2") {
    out = PreprocessMode::UltraLong;
    return true;
  }
  if (s == "dense" || s == "high_density" || s == "03" || s == "3") {
    out = PreprocessMode::Dense;
    return true;
  }
  if (s == "merged" || s == "merged_cells" || s == "clean" || s == "standard" || s == "04" || s == "4") {
    out = PreprocessMode::MergedCells;
    return true;
  }
  if (s == "nested" || s == "nested_table" || s == "05" || s == "5") {
    out = PreprocessMode::NestedTable;
    return true;
  }
  if (s == "diagonal" || s == "diagonal_header" || s == "slash" || s == "06" || s == "6") {
    out = PreprocessMode::DiagonalHeader;
    return true;
  }
  if (s == "composite" || s == "irregular" || s == "stitched" || s == "07" || s == "7") {
    out = PreprocessMode::CompositeIrregular;
    return true;
  }
  if (s == "hybrid" || s == "borderless" || s == "wireless" || s == "08" || s == "8") {
    out = PreprocessMode::HybridBorderless;
    return true;
  }
  if (s == "special_line" || s == "dashed" || s == "dotted" || s == "09" || s == "9") {
    out = PreprocessMode::SpecialLineStyle;
    return true;
  }
  if (s == "faint_line" || s == "broken_line" || s == "scan" || s == "scanned" || s == "10") {
    out = PreprocessMode::FaintBrokenLine;
    return true;
  }
  if (s == "occluded" || s == "interference" || s == "watermark" || s == "stamp" || s == "seal" || s == "11") {
    out = PreprocessMode::HeavyInterference;
    return true;
  }
  if (s == "zebra" || s == "color_zebra" || s == "color" || s == "dark" || s == "dark_mode" || s == "12") {
    out = PreprocessMode::ColorZebra;
    return true;
  }
  if (s == "mixed_content" || s == "complex_content" || s == "complex" || s == "13") {
    out = PreprocessMode::ComplexContent;
    return true;
  }
  if (s == "rotated" || s == "vertical" || s == "rotate" || s == "14") {
    out = PreprocessMode::RotatedVertical;
    return true;
  }
  if (s == "warped" || s == "distorted" || s == "photo" || s == "camera" || s == "15") {
    out = PreprocessMode::WarpedDistorted;
    return true;
  }
  if (s == "multi_table" || s == "adjacent" || s == "side_by_side" || s == "16") {
    out = PreprocessMode::MultiTableAdjacent;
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
      case PreprocessMode::UltraWide:
      case PreprocessMode::UltraLong:
      case PreprocessMode::Dense:
      case PreprocessMode::MergedCells:
      case PreprocessMode::NestedTable:
      case PreprocessMode::CompositeIrregular:
      case PreprocessMode::MultiTableAdjacent:
        o.cropMargins = true;
        o.refineLowConf = true;
        break;
      case PreprocessMode::DiagonalHeader:
      case PreprocessMode::HybridBorderless:
      case PreprocessMode::SpecialLineStyle:
      case PreprocessMode::FaintBrokenLine:
      case PreprocessMode::ComplexContent:
        o.cropMargins = true;
        o.colorRules = true;
        o.refineLowConf = true;
        break;
      case PreprocessMode::HeavyInterference:
        o.cropMargins = true;
        o.removeWatermark = true;
        o.colorRules = true;
        o.refineLowConf = true;
        break;
      case PreprocessMode::ColorZebra:
        o.cropMargins = true;
        o.invertDarkMode = true;
        o.colorRules = true;
        o.refineLowConf = true;
        break;
      case PreprocessMode::RotatedVertical:
        o.cropMargins = true;
        o.autoOrient = true;
        o.refineLowConf = true;
        break;
      case PreprocessMode::WarpedDistorted:
        o.cropMargins = true;
        o.deskew = true;
        o.colorRules = true;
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
