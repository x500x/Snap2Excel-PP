// Table recognition CLI: image -> xlsx, matching paddlex 3.8.0 TableRecognitionPipelineV2.
//
// Usage:
//   Snap2Excel-PP-cli <image>... [--models <dir>] [--out out.xlsx | --out-dir <dir>]
//                       [--list <file>] [--cloud PP-OCRv6|PP-OCRv5] [--tencent v1|v2|v3]
//
// One image writes --out (default out.xlsx). Several images run in one process and load
// each model once: --out-dir names the folder for <image-stem>.xlsx, otherwise every
// workbook is written next to its image. --list appends image paths, one per line.
//
// --cloud replaces local det+rec with the PaddleOCR AI Studio API; PADDLEOCR_TOKEN
// must be set. Table structure / classification / cell detection stay local.
//
// --tencent sends the whole image to Tencent Cloud table recognition (v1/v2/v3) and
// bypasses all local models; TENCENTCLOUD_SECRET_ID / TENCENTCLOUD_SECRET_KEY are
// required (TENCENTCLOUD_REGION optional). One workbook is written per image, with one
// worksheet per detected table.
//
// <dir> must contain subdirectories:
//   SLANet_plus, PP-OCRv6_medium_det, PP-OCRv6_small_rec,
//   PP-LCNet_x1_0_table_cls, RT-DETR-L_wired_table_cell_det, RT-DETR-L_wireless_table_cell_det
// (tools/fetch_models.py produces exactly this layout).
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "../resources/app_version.h"
#include "atomic_export.h"
#include "doc_converter.h"
#include "crash_dump.h"
#include "logger.h"
#include "mineru_vlm.h"
#include "model_fetch.h"
#include "recognizer.h"
#include "win_path.h"
#include "export_formats.h"
#include "xlsx.h"

namespace {

struct Args {
  std::vector<std::string> images;
  std::string out;      // single-image output file
  std::string outDir;   // folder for <stem>.xlsx
  std::string list;     // file with one image path per line
  std::string models;
  std::string cloud;    // PP-OCRv6 / PP-OCRv5; empty = local det+rec
  std::string tencent;  // v1 / v2 / v3; empty = not Tencent
  bool styled = false;            // smart numeric/date/currency types + source styles + freeze/print
  bool verifySums = false;        // detect subtotal/total rows & flag mismatches
  bool writeSumFormulas = true;   // when --verify-sums is set, emit =SUM(...) on exact matches (--no-sum-formulas disables)
  bool highlightLowConf = false;  // highlight low-confidence (< 0.85) cells in exported .xlsx
  bool strictOffline = false;     // PRIV-01: forbid auto-download and all cloud OCR endpoints
  std::string traceJsonPath;      // QA-01 / TAB-01: optional per-image structured telemetry JSON output
  tr::EnhanceOptions enhance;   // granular capture enhancements (all off by default)
  std::string watermarkFilter;  // post-OCR watermark text filter rules
  std::string preprocessMode;   // auto | clean | dark | scan | photo | watermark | color | manual
  std::string gridSensitivity;  // auto | standard | adaptive | high (default auto)
  std::string algorithm;        // self | mineru | standard | advanced (default self)
  std::string recTier;          // fast | accurate | hybrid (default fast)
  std::string highAccRec;       // optional explicit high-acc rec model dir for low-conf escalation
  std::string ocrDevice;        // auto | gpu | cpu (default auto)
  int ocrGpuId = 0;             // CUDA device index for Paddle Inference (default 0)
  std::string vlmDevice;        // auto | gpu | cpu (default auto)
  tr::VlmOptions vlm;           // MinerU2.5-Pro VLM options (Standard / Advanced)
  tr::PdfOptions pdf;           // PDF render/page/password/merge options
  bool autoDownload = true;     // auto-download missing MinerU VLM / Paddle models on demand
  std::string logLevel;         // trace | debug | info | warn | error | off
  std::string logFile;          // explicit log file path
  bool verbose = false;         // mirror logs to stderr
  bool docMode = false;         // complex PDF/image -> rich Word (.docx)
  bool editableCharts = true;   // attempt chart data -> native editable Word chart in --doc mode
  std::string docVlmMode = "auto";      // off | auto | always
  std::string docSpreadSplit = "auto";  // off | auto | always
  bool docNativeLists = true;           // emit native Word <w:numPr> lists in --doc mode
  bool useDocOri = true;        // use PP-LCNet_x1_0_doc_ori when present
  bool useLayout = true;        // use PP-DocLayoutV4 / PP-DocLayout_plus-L when present
  bool useSlaNext = true;       // use SLANeXt_wired / SLANeXt_wireless when present
  bool preferDeepLearning = true;  // full DL-first suite (UVDoc, textline_ori, WiredLineUNet, SuperRes, LaMa, FormulaNet)
  bool useUvdoc = true;
  bool useTextlineOri = true;
  bool useWiredLineSeg = true;
  bool useSuperRes = true;
  bool useWatermarkDet = true;
  bool useLama = true;
  bool useFormulaRec = true;
  bool showHelp = false;
  bool showVersion = false;
  std::string unknownFlag;      // first unrecognized option starting with '-'
};

Args parseArgs(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    std::string s = argv[i];
    if (s == "--help" || s == "-h" || s == "/?") a.showHelp = true;
    else if (s == "--version" || s == "-V") a.showVersion = true;
    else if (s == "--out" && i + 1 < argc) a.out = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--out-dir" && i + 1 < argc) a.outDir = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--list" && i + 1 < argc) a.list = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--models" && i + 1 < argc) a.models = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--cloud" && i + 1 < argc) a.cloud = argv[++i];
    else if (s == "--tencent" && i + 1 < argc) a.tencent = argv[++i];
    else if (s == "--styled") a.styled = true;
    else if (s == "--verify-sums") a.verifySums = true;
    else if (s == "--no-sum-formulas") a.writeSumFormulas = false;
    else if (s == "--highlight-low-conf") a.highlightLowConf = true;
    else if (s == "--strict-offline" || s == "--offline") {
      a.strictOffline = true;
      a.autoDownload = false;
    }
    else if (s == "--trace-json" && i + 1 < argc) a.traceJsonPath = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--enhance") a.enhance = tr::EnhanceOptions::allEnabled();
    else if (s == "--enhance-crop") a.enhance.cropMargins = true;
    else if (s == "--enhance-chrome") a.enhance.stripWindowChrome = true;
    else if (s == "--enhance-table-roi") a.enhance.cropTableRoi = true;
    else if (s == "--enhance-dewarp") a.enhance.dewarpPerspective = true;
    else if (s == "--enhance-deskew") a.enhance.deskew = true;
    else if (s == "--enhance-invert") a.enhance.invertDarkMode = true;
    else if (s == "--enhance-watermark") a.enhance.removeWatermark = true;
    else if (s == "--watermark-filter" && i + 1 < argc) a.watermarkFilter = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--enhance-red-stamp") a.enhance.removeRedStamp = true;
    else if (s == "--enhance-normalize") a.enhance.normalizeScan = true;
    else if (s == "--enhance-denoise") a.enhance.denoiseSpeckle = true;
    else if (s == "--enhance-faded") a.enhance.boostFadedInk = true;
    else if (s == "--enhance-sharpen") a.enhance.sharpenBlurry = true;
    else if (s == "--enhance-refine") a.enhance.refineLowConf = true;
    else if (s == "--enhance-color-rules") a.enhance.colorRules = true;
    else if (s == "--enhance-low-quality") {
      a.enhance.normalizeScan = true;
      a.enhance.denoiseSpeckle = true;
      a.enhance.boostFadedInk = true;
      a.enhance.sharpenBlurry = true;
    }
    else if (s == "--preprocess-mode" && i + 1 < argc) a.preprocessMode = argv[++i];
    else if (s == "--grid-sensitivity" && i + 1 < argc) a.gridSensitivity = argv[++i];
    else if (s == "--auto-orient") a.enhance.autoOrient = true;
    else if (s == "--no-auto-orient") a.enhance.autoOrient = false;
    else if (s == "--no-doc-ori") a.useDocOri = false;
    else if (s == "--no-layout") a.useLayout = false;
    else if (s == "--no-slanext") a.useSlaNext = false;
    else if (s == "--wireless-slanext") a.useSlaNext = true;
    else if (s == "--no-dl" || s == "--legacy-cv") a.preferDeepLearning = false;
    else if (s == "--no-uvdoc") a.useUvdoc = false;
    else if (s == "--no-textline-ori") a.useTextlineOri = false;
    else if (s == "--no-wired-unet") a.useWiredLineSeg = false;
    else if (s == "--no-superres") a.useSuperRes = false;
    else if (s == "--no-watermark-det") a.useWatermarkDet = false;
    else if (s == "--no-lama") a.useLama = false;
    else if (s == "--no-formula") a.useFormulaRec = false;
    else if (s == "--algorithm" && i + 1 < argc) a.algorithm = argv[++i];
    else if (s == "--rec-tier" && i + 1 < argc) a.recTier = argv[++i];
    else if (s == "--high-acc-rec" && i + 1 < argc) a.highAccRec = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--mineru") a.algorithm = "mineru";
    else if (s == "--mineru-standard") a.algorithm = "mineru-standard";
    else if (s == "--mineru-advanced") a.algorithm = "mineru-advanced";
    else if (s == "--ocr-device" && i + 1 < argc) a.ocrDevice = argv[++i];
    else if (s == "--ocr-gpu-id" && i + 1 < argc) a.ocrGpuId = std::atoi(argv[++i]);
    else if (s == "--vlm-device" && i + 1 < argc) a.vlmDevice = argv[++i];
    else if (s == "--vlm-model" && i + 1 < argc) a.vlm.modelPath = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--vlm-mmproj" && i + 1 < argc) a.vlm.mmprojPath = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--vlm-gpu-layers" && i + 1 < argc) a.vlm.gpuLayers = std::atoi(argv[++i]);
    else if (s == "--vlm-threads" && i + 1 < argc) a.vlm.threads = std::atoi(argv[++i]);
    else if (s == "--vlm-url" && i + 1 < argc) a.vlm.serverUrl = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--llama-dir" && i + 1 < argc) a.vlm.llamaBinDir = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--pdf-pages" && i + 1 < argc) a.pdf.pageRange = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--pdf-password" && i + 1 < argc) a.pdf.password = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--pdf-dpi" && i + 1 < argc) a.pdf.dpi = std::atoi(argv[++i]);
    else if (s == "--pdf-max-edge" && i + 1 < argc) a.pdf.maxLongEdgePx = std::atoi(argv[++i]);
    else if (s == "--det-tiling" && i + 1 < argc) {
      std::string tm = argv[++i];
      for (char& c : tm) c = (char)std::tolower((unsigned char)c);
      if (tm == "on" || tm == "always" || tm == "force" || tm == "1")
        a.pdf.detTiling = tr::DetTilingMode::Always;
      else if (tm == "off" || tm == "none" || tm == "0")
        a.pdf.detTiling = tr::DetTilingMode::Off;
      else
        a.pdf.detTiling = tr::DetTilingMode::Auto;
    } else if (s == "--pdf-roi-supersample") a.pdf.roiSupersample = true;
    else if (s == "--no-pdf-roi-supersample") a.pdf.roiSupersample = false;
    else if (s == "--pdf-no-merge") a.pdf.mergePages = false;
    else if (s == "--pdf-keep-noise") a.pdf.stripPageNoise = false;
    else if (s == "--pdf-force-ocr") a.pdf.textLayer = false;
    else if (s == "--no-auto-download") a.autoDownload = false;
    else if (s == "--log-level" && i + 1 < argc) a.logLevel = argv[++i];
    else if (s == "--log-file" && i + 1 < argc) a.logFile = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--verbose" || s == "-v") a.verbose = true;
    else if (s == "--doc" || s == "--to-docx") a.docMode = true;
    else if (s == "--no-editable-charts") a.editableCharts = false;
    else if (s == "--doc-vlm" && i + 1 < argc) a.docVlmMode = argv[++i];
    else if (s == "--doc-split-spread" && i + 1 < argc) a.docSpreadSplit = argv[++i];
    else if (s == "--no-native-lists") a.docNativeLists = false;
    else if (!s.empty() && s[0] == '-') {
      if (a.unknownFlag.empty()) a.unknownFlag = s;
    } else if (!s.empty()) {
      a.images.push_back(tr::fromActiveCodePage(argv[i]));
    }
  }
  return a;
}

std::string joinPath(const std::string& a, const std::string& b) {
  if (a.empty()) return b;
  char last = a.back();
  if (last == '/' || last == '\\') return a + b;
  return a + "/" + b;
}

std::string pathDir(const std::string& p) {
  const size_t slash = p.find_last_of("/\\");
  return slash == std::string::npos ? "" : p.substr(0, slash);
}

std::string pathStem(const std::string& p) {
  const size_t slash = p.find_last_of("/\\");
  const std::string base = slash == std::string::npos ? p : p.substr(slash + 1);
  const size_t dot = base.find_last_of('.');
  return (dot == std::string::npos || dot == 0) ? base : base.substr(0, dot);
}

bool ensureDir(const std::string& dir) {
  if (dir.empty()) return true;
  const std::wstring w = tr::toWin32LongPath(tr::widenUtf8(dir));
  if (CreateDirectoryW(w.c_str(), nullptr)) return true;
  if (GetLastError() != ERROR_ALREADY_EXISTS) return false;
  const DWORD attr = GetFileAttributesW(w.c_str());
  return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

// A list file may be UTF-8 (what this program writes) or ANSI (an older editor's
// default); decode whichever the bytes are valid as.
std::string decodeListLine(const std::string& raw) {
  const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(), (int)raw.size(),
                                    nullptr, 0);
  if (n <= 0) return tr::fromActiveCodePage(raw.c_str());
  std::wstring w((size_t)n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, raw.data(), (int)raw.size(), w.data(), n);
  return tr::narrowUtf8(w);
}

bool readList(const std::string& path, std::vector<std::string>* images, std::string* error) {
  std::string bytes;
  std::wstring why;
  if (!tr::readFileBytes(path, bytes, &why)) {
    *error = "无法读取列表文件：" + path + "（" +
             tr::narrowUtf8(why.empty() ? L"未知原因" : why) + "）";
    return false;
  }
  if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
      static_cast<unsigned char>(bytes[1]) == 0xBB &&
      static_cast<unsigned char>(bytes[2]) == 0xBF)
    bytes.erase(0, 3);
  size_t start = 0;
  while (start <= bytes.size()) {
    size_t end = bytes.find('\n', start);
    if (end == std::string::npos) end = bytes.size();
    std::string line = bytes.substr(start, end - start);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (!line.empty()) images->push_back(decodeListLine(line));
    if (end == bytes.size()) break;
    start = end + 1;
  }
  return true;
}

void printUsage(FILE* stream) {
  std::fprintf(stream,
               "usage: Snap2Excel-PP-cli <image-or-pdf>... [--models <dir>] "
               "[--out out.xlsx | --out-dir <dir>] [--list <file>] [--doc [--no-editable-charts]] "
               "[--cloud PP-OCRv6|PP-OCRv5] [--tencent v1|v2|v3] "
               "[--algorithm auto|self|mineru|standard|advanced] [--styled] [--verify-sums] [--highlight-low-conf] "
               "[--ocr-device auto|gpu|cpu] [--ocr-gpu-id <n>] "
               "[--vlm-device auto|gpu|cpu] [--vlm-model <gguf>] [--vlm-mmproj <gguf>] "
               "[--vlm-gpu-layers <n>] [--vlm-threads <n>] [--vlm-url <url>] [--llama-dir <dir>] "
               "[--preprocess-mode auto|raw|scan|interference|dark|low_quality|manual] "
               "[--grid-sensitivity auto|standard|adaptive|high] "
               "[--enhance | --enhance-crop --enhance-invert --enhance-deskew "
               "--enhance-refine --enhance-color-rules --enhance-watermark --enhance-low-quality] "
               "[--auto-orient | --no-auto-orient] [--watermark-filter <rules>] "
               "[--pdf-pages <spec>] [--pdf-password <pwd>] [--pdf-dpi <72..600>] "
               "[--pdf-max-edge <0|512..12000>] [--det-tiling auto|on|off] "
               "[--pdf-roi-supersample | --no-pdf-roi-supersample] "
               "[--pdf-no-merge] [--pdf-keep-noise] [--pdf-force-ocr] [--no-auto-download] "
               "[--help | --version]\n");
}

}  // namespace

int main(int argc, char** argv) {
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
  Args args = parseArgs(argc, argv);
  tr::LogConfig logCfg;
  logCfg.appName = "cli";
  logCfg.filePath = args.logFile;
  if (!args.logLevel.empty()) {
    logCfg.fileLevel = tr::detail::parseLogLevel(args.logLevel, tr::LogLevel::Info);
  }
  if (args.verbose) {
    logCfg.stderrLevel = args.logLevel.empty() ? tr::LogLevel::Debug : logCfg.fileLevel;
    if (args.logLevel.empty()) logCfg.fileLevel = tr::LogLevel::Debug;
  }
  tr::initLogger(logCfg);
  tr::installCrashDumpHandler(L"cli", tr::exeDir() + L"\\logs");
  struct LogShutdown {
    ~LogShutdown() { tr::shutdownLogger(); }
  } logGuard;
  if (args.showHelp) {
    printUsage(stdout);
    return 0;
  }
  if (args.showVersion) {
    std::printf("Snap2Excel-PP-cli %s\n", APP_VERSION_STRING);
    return 0;
  }
  if (!args.unknownFlag.empty()) {
    std::fprintf(stderr, "未知参数：%s%s\n", args.unknownFlag.c_str(),
                 args.unknownFlag == "-o" ? "（提示：指定输出文件请使用 --out）" : "");
    return 2;
  }
  if (!args.list.empty()) {
    std::string error;
    if (!readList(args.list, &args.images, &error)) {
      std::fprintf(stderr, "%s\n", error.c_str());
      return 2;
    }
  }
  const bool hasExplicitVlm =
      !args.vlm.serverUrl.empty() ||
      (std::getenv("SNAP2EXCEL_VLM_URL") && *std::getenv("SNAP2EXCEL_VLM_URL")) ||
      (!args.vlm.modelPath.empty() && !args.vlm.mmprojPath.empty());
  if (args.models.empty() && args.tencent.empty() && !hasExplicitVlm) {
    auto isDir = [](const std::wstring& p) {
      const DWORD attr = GetFileAttributesW(p.c_str());
      return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    };
    const std::wstring localModels = tr::exeDir() + L"\\models";
    const std::wstring parentModels = tr::exeDir() + L"\\..\\models";
    const std::wstring defaultModels =
        (!isDir(localModels) && isDir(parentModels)) ? parentModels : localModels;
    if (args.autoDownload || isDir(defaultModels)) {
      args.models = tr::narrowUtf8(defaultModels);
    }
  }
  if (args.images.empty() ||
      (!args.docMode && args.models.empty() && args.tencent.empty() && !hasExplicitVlm)) {
    printUsage(stderr);
    return 2;
  }
  if (!args.cloud.empty() && !args.tencent.empty()) {
    std::fprintf(stderr, "--cloud 与 --tencent 不能同时使用\n");
    return 2;
  }
  if (args.strictOffline && (!args.cloud.empty() || !args.tencent.empty())) {
    std::fprintf(stderr, "严格离线模式 (--strict-offline) 下禁止使用 --cloud 或 --tencent 云端识别\n");
    return 2;
  }
  const bool multi = args.images.size() > 1;
  if (multi && !args.out.empty()) {
    std::fprintf(stderr,
                 "识别 %zu 张图片时请用 --out-dir 指定输出目录（--out 仅用于单张图片）\n",
                 args.images.size());
    return 2;
  }
  auto lowerExtOf = [](const std::string& p) -> std::string {
    const size_t slash = p.find_last_of("/\\");
    const std::string base = slash == std::string::npos ? p : p.substr(slash + 1);
    const size_t dot = base.find_last_of('.');
    if (dot == std::string::npos) return "";
    std::string ext = base.substr(dot);
    for (char& c : ext) c = (char)std::tolower((unsigned char)c);
    return ext;
  };
  if (args.docMode && !args.out.empty()) {
    const std::string ext = lowerExtOf(args.out);
    if (!ext.empty() && ext != ".docx") {
      std::fprintf(stderr,
                   "--doc 整页文档还原模式仅支持输出 .docx 文件（当前 --out 为 %s）；"
                   "若需提取表格为 Excel (.xlsx)，请去掉 --doc 参数\n",
                   args.out.c_str());
      return 2;
    }
  }
  if (!args.docMode && !args.out.empty() && lowerExtOf(args.out) == ".docx") {
    std::fprintf(stderr,
                 "[提示] 当前为表格识别模式，--out %s 仅导出纯表格到 Word；"
                 "若需还原整页排版、正文段落、插图与可编辑图表，请加上 --doc\n",
                 args.out.c_str());
  }
  if (!ensureDir(args.outDir)) {
    std::fprintf(stderr, "无法创建输出目录：%s\n", args.outDir.c_str());
    return 2;
  }

  tr::ModelDirs dirs;
  dirs.enhance = args.enhance;
  dirs.watermarkTextFilter = args.watermarkFilter;
  if (!args.preprocessMode.empty()) {
    tr::PreprocessMode pm = tr::PreprocessMode::Manual;
    if (!tr::parsePreprocessMode(args.preprocessMode, pm)) {
      std::fprintf(stderr,
                   "--preprocess-mode 只能取 auto（智能自适应）、raw（原图直出）、scan（扫描/拍照）、interference（去水印/红章）、dark（深色/彩底）、low_quality（低质/模糊/褪色）或 manual（自定义）\n");
      return 2;
    }
    if (pm == tr::PreprocessMode::Manual || pm == tr::PreprocessMode::Auto) {
      dirs.enhance.mode = pm;
    } else {
      dirs.enhance = tr::EnhanceOptions::forPreset(pm, dirs.enhance.autoOrient);
    }
  }
  dirs.pdf = args.pdf;
  if (dirs.pdf.dpi < 72 || dirs.pdf.dpi > 600) {
    std::fprintf(stderr, "--pdf-dpi 必须在 72..600 之间\n");
    return 2;
  }
  if (dirs.pdf.maxLongEdgePx != 0 &&
      (dirs.pdf.maxLongEdgePx < 512 || dirs.pdf.maxLongEdgePx > 12000)) {
    std::fprintf(stderr, "--pdf-max-edge 必须为 0（自动）或在 512..12000 之间\n");
    return 2;
  }
  if (dirs.pdf.password.empty()) {
    if (const char* envPwd = std::getenv("SNAP2EXCEL_PDF_PASSWORD")) dirs.pdf.password = envPwd;
  }
  if (!args.gridSensitivity.empty()) {
    std::string mode = args.gridSensitivity;
    for (char& c : mode) c = (char)std::tolower((unsigned char)c);
    if (mode == "auto") dirs.gridSensitivity = tr::GridSensitivity::Auto;
    else if (mode == "standard") dirs.gridSensitivity = tr::GridSensitivity::Standard;
    else if (mode == "adaptive") dirs.gridSensitivity = tr::GridSensitivity::Adaptive;
    else if (mode == "high") dirs.gridSensitivity = tr::GridSensitivity::High;
    else {
      std::fprintf(stderr, "--grid-sensitivity 只能取 auto、standard、adaptive 或 high\n");
      return 2;
    }
  }
  dirs.tableAlgorithm = tr::TableAlgorithm::Auto;
  if (!args.algorithm.empty()) {
    std::string algo = args.algorithm;
    for (char& c : algo) c = (char)std::tolower((unsigned char)c);
    if (algo == "auto" || algo == "default") {
      dirs.tableAlgorithm = tr::TableAlgorithm::Auto;
    } else if (algo == "self" || algo == "native") {
      dirs.tableAlgorithm = tr::TableAlgorithm::SelfDeveloped;
    } else if (algo == "mineru" || algo == "mineru-basic" || algo == "basic" ||
               algo == "mineru-ppocr") {
      dirs.tableAlgorithm = tr::TableAlgorithm::MinerU;
    } else if (algo == "standard" || algo == "mineru-standard") {
      dirs.tableAlgorithm = tr::TableAlgorithm::MinerUStandard;
    } else if (algo == "advanced" || algo == "mineru-advanced") {
      dirs.tableAlgorithm = tr::TableAlgorithm::MinerUAdvanced;
    } else {
      std::fprintf(stderr, "--algorithm 只能取 auto、self、mineru、standard 或 advanced\n");
      return 2;
    }
  }
  if (args.ocrGpuId < 0) {
    std::fprintf(stderr, "--ocr-gpu-id 必须为非负整数\n");
    return 2;
  }
  dirs.ocrGpuId = args.ocrGpuId;
  if (!args.ocrDevice.empty()) {
    std::string dev = args.ocrDevice;
    for (char& c : dev) c = (char)std::tolower((unsigned char)c);
    if (dev == "auto") dirs.ocrDevice = tr::OcrDevice::Auto;
    else if (dev == "gpu" || dev == "cuda" || dev == "dml" || dev == "directml")
      dirs.ocrDevice = tr::OcrDevice::Gpu;
    else if (dev == "cpu") dirs.ocrDevice = tr::OcrDevice::Cpu;
    else {
      std::fprintf(stderr, "--ocr-device 只能取 auto、gpu（含 cuda/dml）或 cpu\n");
      return 2;
    }
  }
  dirs.vlm = args.vlm;
  if (!args.vlmDevice.empty()) {
    std::string dev = args.vlmDevice;
    for (char& c : dev) c = (char)std::tolower((unsigned char)c);
    if (dev == "auto") dirs.vlm.device = tr::VlmDevice::Auto;
    else if (dev == "gpu" || dev == "cuda" || dev == "vulkan") dirs.vlm.device = tr::VlmDevice::Gpu;
    else if (dev == "cpu") dirs.vlm.device = tr::VlmDevice::Cpu;
    else {
      std::fprintf(stderr, "--vlm-device 只能取 auto、gpu 或 cpu\n");
      return 2;
    }
  }
  if (!args.models.empty()) {
    auto hasModelYml = [](const std::string& dir) {
      const DWORD attr = GetFileAttributesW(tr::widenUtf8(joinPath(dir, "inference.yml")).c_str());
      return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
    };
    auto pickModelSubdir = [&](std::initializer_list<const char*> candidates) -> std::string {
      for (const char* sub : candidates) {
        const std::string p = joinPath(args.models, sub);
        if (hasModelYml(p)) return p;
      }
      return joinPath(args.models, *candidates.begin());
    };
    dirs.modelsRoot = args.models;
    dirs.structure = pickModelSubdir({"SLANet_plus", "SLANet", "SLANeXt_wired"});
    dirs.det = pickModelSubdir(
        {"PP-OCRv6_medium_det", "PP-OCRv6_small_det", "PP-OCRv5_server_det",
         "PP-OCRv5_mobile_det", "PP-OCRv6_tiny_det"});
    dirs.rec = pickModelSubdir(
        {"PP-OCRv6_small_rec", "PP-OCRv6_medium_rec", "PP-OCRv5_server_rec",
         "PP-OCRv5_mobile_rec", "PP-OCRv6_tiny_rec"});
    dirs.tableCls = joinPath(args.models, "PP-LCNet_x1_0_table_cls");
    auto hasModelReady = [&](const std::string& dir) {
      if (!hasModelYml(dir)) return false;
      auto hasFile = [&](const char* f) {
        const DWORD attr = GetFileAttributesW(tr::widenUtf8(joinPath(dir, f)).c_str());
        return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
      };
      return hasFile("model.onnx") || hasFile("inference.onnx") || hasFile("inference.json") ||
             hasFile("inference.pdmodel");
    };
    dirs.tableCls = joinPath(args.models, "PP-LCNet_x1_0_table_cls");
    dirs.wiredCell = joinPath(args.models, "RT-DETR-L_wired_table_cell_det");
    dirs.wirelessCell = joinPath(args.models, "RT-DETR-L_wireless_table_cell_det");
    dirs.preferDeepLearning = args.preferDeepLearning;
    auto hasOnnxOnly = [&](const std::string& dir) {
      const DWORD attr = GetFileAttributesW(tr::widenUtf8(joinPath(dir, "model.onnx")).c_str());
      return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
    };
    if (args.useDocOri) {
      const std::string p = joinPath(args.models, "PP-LCNet_x1_0_doc_ori");
      if (args.autoDownload || hasModelReady(p)) dirs.docOri = p;
    }
    if (args.useLayout) {
      const std::string pv4 = joinPath(args.models, "PP-DocLayoutV4");
      const std::string pplus = joinPath(args.models, "PP-DocLayout_plus-L");
      if (hasModelReady(pv4) || (args.autoDownload && !hasModelReady(pplus))) {
        dirs.layoutDet = pv4;
      } else if (args.autoDownload || hasModelReady(pplus)) {
        dirs.layoutDet = pplus;
      }
    }
    if (args.useSlaNext) {
      const std::string pw = joinPath(args.models, "SLANeXt_wired");
      const std::string pwl = joinPath(args.models, "SLANeXt_wireless");
      if (args.autoDownload || hasModelReady(pw)) dirs.wiredStructure = pw;
      if (args.autoDownload || hasModelReady(pwl)) dirs.wirelessStructure = pwl;
    }
    if (args.preferDeepLearning) {
      if (args.useUvdoc) {
        const std::string p = joinPath(args.models, "UVDoc");
        if (hasModelReady(p)) dirs.uvdoc = p;
      } else {
        dirs.uvdoc = "__off__";
      }
      if (args.useTextlineOri) {
        const std::string p = joinPath(args.models, "PP-LCNet_x1_0_textline_ori");
        if (args.autoDownload || hasModelReady(p)) dirs.textlineOri = p;
      } else {
        dirs.textlineOri = "__off__";
      }
      if (args.useWiredLineSeg) {
        const std::string p = joinPath(args.models, "WiredLineUNet");
        if (args.autoDownload || hasOnnxOnly(p)) dirs.wiredLineSeg = p;
      } else {
        dirs.wiredLineSeg = "__off__";
      }
      if (args.useSuperRes) {
        const std::string p = joinPath(args.models, "RealESRGAN_x4v3");
        if (hasOnnxOnly(p)) dirs.superRes = p;
      } else {
        dirs.superRes = "__off__";
      }
      if (args.useWatermarkDet) {
        const std::string p = joinPath(args.models, "WatermarkDet_YOLO11");
        if (hasOnnxOnly(p)) dirs.watermarkDet = p;
      } else {
        dirs.watermarkDet = "__off__";
      }
      if (args.useLama) {
        const std::string p = joinPath(args.models, "LaMa");
        if (hasOnnxOnly(p)) dirs.lama = p;
      } else {
        dirs.lama = "__off__";
      }
      if (args.useFormulaRec) {
        const std::string p = joinPath(args.models, "PP-FormulaNet_plus-M");
        if (hasModelReady(p)) dirs.formulaRec = p;
      } else {
        dirs.formulaRec = "__off__";
      }
    }
    if (!args.highAccRec.empty()) {
      dirs.highAccRec = args.highAccRec;
    } else if (args.recTier == "accurate") {
      const std::string med = joinPath(args.models, "PP-OCRv6_medium_rec");
      const std::string srv = joinPath(args.models, "PP-OCRv5_server_rec");
      if (hasModelYml(med)) dirs.rec = med;
      else if (hasModelYml(srv)) dirs.rec = srv;
    } else if (args.recTier == "hybrid") {
      const std::string med = joinPath(args.models, "PP-OCRv6_medium_rec");
      const std::string srv = joinPath(args.models, "PP-OCRv5_server_rec");
      if (hasModelYml(med)) dirs.highAccRec = med;
      else if (hasModelYml(srv)) dirs.highAccRec = srv;
    }
  }

  if (!args.cloud.empty()) {
    const char* token = std::getenv("PADDLEOCR_TOKEN");
    if (!token || !*token) {
      std::fprintf(stderr, "PADDLEOCR_TOKEN is not set\n");
      return 2;
    }
    dirs.useCloudOcr = true;
    dirs.cloudToken = token;
    dirs.cloudModel = args.cloud;
  }

  if (!args.tencent.empty()) {
    std::string version = args.tencent;
    for (char& c : version) c = (char)std::tolower((unsigned char)c);
    if (version != "v1" && version != "v2" && version != "v3") {
      std::fprintf(stderr, "--tencent 只能取 v1、v2 或 v3\n");
      return 2;
    }
    const char* secretId = std::getenv("TENCENTCLOUD_SECRET_ID");
    const char* secretKey = std::getenv("TENCENTCLOUD_SECRET_KEY");
    if (!secretId || !*secretId || !secretKey || !*secretKey) {
      std::fprintf(stderr, "TENCENTCLOUD_SECRET_ID / TENCENTCLOUD_SECRET_KEY is not set\n");
      return 2;
    }
    dirs.useTencentOcr = true;
    dirs.tencentVersion = version;
    dirs.tencentSecretId = secretId;
    dirs.tencentSecretKey = secretKey;
    if (const char* region = std::getenv("TENCENTCLOUD_REGION")) dirs.tencentRegion = region;
  }

  // Optional on-demand model provisioner (enabled by default; disable with --no-auto-download).
  // Automatically downloads missing MinerU2.5-Pro VLM GGUF weights (China-first ModelScope ->
  // HF-Mirror -> Hugging Face) or cell detectors when needed.
  tr::Recognizer::ProvisionFn provision;
  if (args.autoDownload && !dirs.useTencentOcr && !dirs.modelsRoot.empty()) {
    tr::ModelCatalog catalog;
    const bool haveCatalog = tr::loadModelCatalog(catalog);
    const std::wstring modelsDirW = tr::widenUtf8(dirs.modelsRoot);
    auto cliProgress = [](int pct, const std::wstring& stage) {
      const std::string stageUtf8 = tr::narrowUtf8(stage);
      if (pct >= 0) {
        std::fprintf(stderr, "\r[下载] %3d%% %s   ", pct, stageUtf8.c_str());
        if (pct >= 100) std::fprintf(stderr, "\n");
      } else {
        std::fprintf(stderr, "\n[下载] %s\n", stageUtf8.c_str());
      }
      std::fflush(stderr);
    };
    provision = [catalog, haveCatalog, modelsDirW, dirs, cliProgress](
                    const std::string& modelDir, std::string& error) -> bool {
      const size_t slash = modelDir.find_last_of("/\\");
      const std::string id =
          slash == std::string::npos ? modelDir : modelDir.substr(slash + 1);
      if (tr::isVlmModelId(catalog, id)) {
        tr::VlmOptions vlmProbe = dirs.vlm;
        std::string probeErr;
        if (tr::mineru::resolveVlmModelFiles(dirs.modelsRoot, vlmProbe, probeErr)) return true;
        if (!tr::mineru::checkVlmRuntime(dirs.modelsRoot, dirs.vlm, error)) return false;
        if (!haveCatalog || catalog.vlm.sources.empty()) {
          error = "内置模型清单未配置 MinerU VLM 下载源";
          return false;
        }
        std::wstring werr;
        if (!tr::ensureVlmModels(catalog.vlm, modelsDirW, cliProgress, nullptr, werr)) {
          error = tr::narrowUtf8(werr);
          return false;
        }
        return true;
      }
      if (tr::modelDirReady(modelsDirW, id)) return true;
      if (!haveCatalog) {
        error = "内置模型清单读取失败";
        return false;
      }
      std::wstring werr;
      if (!tr::ensureModels(catalog, modelsDirW, {id}, cliProgress, nullptr, werr)) {
        error = tr::narrowUtf8(werr);
        return false;
      }
      return true;
    };
  }

  // Complex document (PDF / image) -> rich Word (.docx) mode.
  if (args.docMode) {
    if (!args.outDir.empty() && !ensureDir(args.outDir)) {
      std::fprintf(stderr, "无法创建输出目录：%s\n", args.outDir.c_str());
      return 2;
    }
    int rc = 0;
    size_t ok = 0, failed = 0;
    std::set<std::string> usedOut;
    const auto batchStart = std::chrono::steady_clock::now();
    tr::DocConvertOptions docOpt;
    docOpt.pdf = dirs.pdf;
    docOpt.tryEditableCharts = args.editableCharts;
    docOpt.nativeLists = args.docNativeLists;
    if (args.docVlmMode == "off") docOpt.vlmMode = tr::DocVlmMode::Off;
    else if (args.docVlmMode == "always") docOpt.vlmMode = tr::DocVlmMode::Always;
    else docOpt.vlmMode = tr::DocVlmMode::Auto;
    if (args.docSpreadSplit == "off") docOpt.spreadSplit = tr::DocSpreadSplitMode::Off;
    else if (args.docSpreadSplit == "always") docOpt.spreadSplit = tr::DocSpreadSplitMode::Always;
    else docOpt.spreadSplit = tr::DocSpreadSplitMode::Auto;
    if (dirs.pdf.dpi >= 72 && dirs.pdf.dpi <= 600) docOpt.renderDpi = dirs.pdf.dpi;
    for (size_t i = 0; i < args.images.size(); ++i) {
      const std::string& input = args.images[i];
      std::string outPath;
      if (multi) {
        const std::string dir = args.outDir.empty() ? pathDir(input) : args.outDir;
        const std::string stem = pathStem(input);
        outPath = joinPath(dir, stem + ".docx");
        for (int k = 2; usedOut.count(outPath); ++k)
          outPath = joinPath(dir, stem + "-" + std::to_string(k) + ".docx");
        usedOut.insert(outPath);
        std::printf("[%zu/%zu] %s -> %s\n", i + 1, args.images.size(), input.c_str(),
                    outPath.c_str());
      } else if (!args.out.empty()) {
        outPath = args.out;
      } else if (!args.outDir.empty()) {
        outPath = joinPath(args.outDir, pathStem(input) + ".docx");
      } else {
        outPath = pathStem(input) + ".docx";
      }
      const auto t0 = std::chrono::steady_clock::now();
      try {
        const tr::DocWriteStats st =
            tr::convertDocumentToDocx(input, outPath, dirs, docOpt, nullptr, nullptr, provision);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        std::printf("docx ok (%lld ms) paragraphs=%d tables=%d charts=%d formulas=%d images=%d -> %s\n",
                    (long long)ms, st.paragraphs, st.tables, st.editableCharts, st.formulas, st.images,
                    outPath.c_str());
        ++ok;
      } catch (const std::exception& e) {
        std::fprintf(stderr, "转 Word 失败（%s）：%s\n", input.c_str(), e.what());
        rc = 1;
        ++failed;
      }
    }
    if (multi) {
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - batchStart).count();
      std::printf("完成：成功 %zu，失败 %zu，共 %lld ms\n", ok, failed, (long long)ms);
    }
    return rc;
  }

  // Batch mode keeps every stage's predictor loaded so the model-load time is paid once
  // for the whole run. A single image keeps the low-memory per-stage behavior.
  TR_LOG_INFO("cli", "start images=%zu multi=%d algorithm=%d ocr_dev=%d vlm_dev=%d models=%s",
              args.images.size(), multi ? 1 : 0, (int)dirs.tableAlgorithm,
              (int)dirs.ocrDevice, (int)dirs.vlm.device, dirs.modelsRoot.c_str());
  tr::Recognizer recognizer(dirs, provision, multi);
  int rc = 0;
  size_t ok = 0, failed = 0;
  std::set<std::string> usedOut;
  nlohmann::json traceItems = nlohmann::json::array();
  const auto batchStart = std::chrono::steady_clock::now();

  for (size_t i = 0; i < args.images.size(); ++i) {
    const std::string& image = args.images[i];
    std::string outPath;
    if (multi) {
      const std::string dir = args.outDir.empty() ? pathDir(image) : args.outDir;
      const std::string stem = pathStem(image);
      outPath = joinPath(dir, stem + ".xlsx");
      // Two images from different folders can share a stem; never overwrite a result.
      for (int k = 2; usedOut.count(outPath); ++k)
        outPath = joinPath(dir, stem + "-" + std::to_string(k) + ".xlsx");
      usedOut.insert(outPath);
      std::printf("[%zu/%zu] %s -> %s\n", i + 1, args.images.size(), image.c_str(),
                  outPath.c_str());
    } else if (!args.out.empty()) {
      outPath = args.out;
    } else if (!args.outDir.empty()) {
      outPath = joinPath(args.outDir, pathStem(image) + ".xlsx");
    } else {
      outPath = "out.xlsx";
    }

    TR_LOG_INFO("cli", "[%zu/%zu] begin input=%s out=%s", i + 1, args.images.size(),
                image.c_str(), outPath.c_str());
    const auto t0 = std::chrono::steady_clock::now();
    // Without the catch the runtime_error thrown by the pipeline (unreadable image,
    // missing model, …) escapes main and terminates the process with 0xC0000409,
    // printing nothing. In batch mode one bad image must not stop the rest.
    try {
      tr::ProgressFn cliRecProgress;
      if (dirs.enhance.hasActiveModeOrFlags()) {
        cliRecProgress = [](int /*pct*/, const std::wstring& stage) {
          if (stage.find(L"已识别模式：") != std::wstring::npos ||
              stage.find(L"预处理模式：") != std::wstring::npos) {
            std::printf("[预处理] %s\n", tr::narrowUtf8(stage).c_str());
            std::fflush(stdout);
          }
        };
      }
      std::vector<tr::TableResult> results = recognizer.run(image, cliRecProgress, nullptr);
      const auto tEnd = std::chrono::steady_clock::now();
      if (results.empty()) throw std::runtime_error("未识别出表格内容");

      tr::XlsxOptions xlsxOpt;
      xlsxOpt.smartTypes = args.styled || (args.verifySums && args.writeSumFormulas);
      xlsxOpt.visualStyle = args.styled;
      xlsxOpt.verifySums = args.verifySums;
      xlsxOpt.writeSumFormulas = args.writeSumFormulas;
      xlsxOpt.highlightLowConf = args.highlightLowConf;
      xlsxOpt.freezeHeader = args.styled;
      xlsxOpt.printFitWidth = args.styled;
      const bool emitRichMeta =
          xlsxOpt.visualStyle || xlsxOpt.verifySums || xlsxOpt.highlightLowConf;
      std::vector<tr::SheetLayout> layouts;
      layouts.reserve(results.size());
      std::vector<tr::SheetSpec> sheets;
      sheets.reserve(results.size());
      for (size_t ti = 0; ti < results.size(); ++ti) {
        layouts.push_back(tr::SheetLayout::autoFit(results[ti].grid, &results[ti].spans,
                                                   xlsxOpt.visualStyle, &results[ti].colPx,
                                                   &results[ti].rowPx));
        const std::string name =
            !results[ti].sheetName.empty()
                ? results[ti].sheetName
                : (results.size() == 1 ? std::string("Sheet1") : "Sheet" + std::to_string(ti + 1));
        tr::SheetSpec spec;
        spec.name = name;
        spec.rows = &results[ti].grid;
        spec.spans = &results[ti].spans;
        spec.layout = &layouts[ti];
        if (emitRichMeta) {
          spec.aligns = results[ti].aligns.empty() ? nullptr : &results[ti].aligns;
          spec.cellStyles = results[ti].cellStyles.empty() ? nullptr : &results[ti].cellStyles;
          spec.cellConf = results[ti].cellConf.empty() ? nullptr : &results[ti].cellConf;
        }
        sheets.push_back(spec);
      }
      tr::writeTablesByExtension(outPath, sheets, xlsxOpt);

      const auto ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(tEnd - t0).count();
      const auto e2eMs =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - t0)
              .count();
      std::printf("total %lld ms\n", (long long)ms);
      const tr::TableResult& first = results.front();
      std::printf("table_cls=%s rows=%zu cols=%zu tables=%zu", first.tableCls.c_str(),
                  first.grid.size(), first.grid.empty() ? 0 : first.grid[0].size(),
                  results.size());
      if (!first.engineUsed.empty()) std::printf(" engine=%s", first.engineUsed.c_str());
      if (!first.routeReason.empty()) std::printf(" route=%s", first.routeReason.c_str());
      std::printf("\n");
      if (!first.preprocessMode.empty()) {
        std::printf("preprocess_mode=%s%s%s\n", first.preprocessMode.c_str(),
                    first.preprocessDetail.empty() ? "" : " | ",
                    first.preprocessDetail.c_str());
      }
      if (results.size() > 1) {
        for (size_t ti = 0; ti < results.size(); ++ti)
          std::printf("  table[%zu] rows=%zu cols=%zu\n", ti + 1, results[ti].grid.size(),
                      results[ti].grid.empty() ? 0 : results[ti].grid[0].size());
      }
      if (first.grid.empty()) std::fprintf(stderr, "未识别出表格内容\n");
      TR_LOG_INFO("cli", "[%zu/%zu] done ms=%lld table_cls=%s engine=%s tables=%zu rows=%zu cols=%zu",
                  i + 1, args.images.size(), (long long)ms, first.tableCls.c_str(),
                  first.engineUsed.c_str(), results.size(), first.grid.size(),
                  first.grid.empty() ? 0 : first.grid[0].size());
      if (!args.traceJsonPath.empty()) {
        traceItems.push_back({
            {"input", image},
            {"output", outPath},
            {"status", "ok"},
            {"infer_ms", ms},
            {"e2e_ms", e2eMs},
            {"tables", results.size()},
            {"rows", first.grid.size()},
            {"cols", first.grid.empty() ? 0 : first.grid[0].size()},
            {"table_cls", first.tableCls},
            {"engine_used", first.engineUsed},
            {"route_reason", first.routeReason},
            {"fallback_used", first.fallbackUsed},
            {"preprocess_mode", first.preprocessMode},
            {"preprocess_detail", first.preprocessDetail},
        });
      }
      ++ok;
    } catch (const std::exception& e) {
      TR_LOG_ERROR("cli", "[%zu/%zu] failed input=%s error=%s", i + 1, args.images.size(),
                   image.c_str(), e.what());
      if (!args.traceJsonPath.empty()) {
        traceItems.push_back({
            {"input", image},
            {"output", outPath},
            {"status", "error"},
            {"error", e.what()},
        });
      }
      if (multi) std::fprintf(stderr, "  失败：%s\n", e.what());
      else std::fprintf(stderr, "%s\n", e.what());
      rc = 1;
      ++failed;
    }
  }

  if (!args.traceJsonPath.empty()) {
    nlohmann::json traceDoc = {
        {"version", APP_VERSION_STRING},
        {"algorithm_arg", args.algorithm.empty() ? "auto" : args.algorithm},
        {"strict_offline", args.strictOffline},
        {"ok", ok},
        {"failed", failed},
        {"items", std::move(traceItems)},
    };
    const std::string txt = traceDoc.dump(2) + "\n";
    tr::atomic_io::writeFileBytesAtomic(args.traceJsonPath, txt.data(), txt.size());
  }

  if (multi) {
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - batchStart)
            .count();
    std::printf("完成：成功 %zu，失败 %zu，共 %lld ms\n", ok, failed, (long long)ms);
    TR_LOG_INFO("cli", "batch done ok=%zu failed=%zu total_ms=%lld", ok, failed, (long long)ms);
  }
  return rc;
}
