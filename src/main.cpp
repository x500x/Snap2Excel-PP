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

#include "logger.h"
#include "mineru_vlm.h"
#include "model_fetch.h"
#include "recognizer.h"
#include "win_path.h"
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
  bool styled = false;          // smart numeric types + borders/header shading
  tr::EnhanceOptions enhance;   // granular capture enhancements (all off by default)
  std::string preprocessMode;   // auto | clean | dark | scan | photo | watermark | color | manual
  std::string gridSensitivity;  // auto | standard | adaptive | high (default auto)
  std::string algorithm;        // self | mineru | standard | advanced (default mineru)
  std::string ocrDevice;        // auto | gpu | cpu (default auto)
  int ocrGpuId = 0;             // CUDA device index for Paddle Inference (default 0)
  std::string vlmDevice;        // auto | gpu | cpu (default auto)
  tr::VlmOptions vlm;           // MinerU2.5-Pro VLM options (Standard / Advanced)
  tr::PdfOptions pdf;           // PDF render/page/password/merge options
  bool autoDownload = true;     // auto-download missing MinerU VLM / Paddle models on demand
  std::string logLevel;         // trace | debug | info | warn | error | off
  std::string logFile;          // explicit log file path
  bool verbose = false;         // mirror logs to stderr
};

Args parseArgs(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    std::string s = argv[i];
    if (s == "--out" && i + 1 < argc) a.out = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--out-dir" && i + 1 < argc) a.outDir = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--list" && i + 1 < argc) a.list = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--models" && i + 1 < argc) a.models = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--cloud" && i + 1 < argc) a.cloud = argv[++i];
    else if (s == "--tencent" && i + 1 < argc) a.tencent = argv[++i];
    else if (s == "--styled") a.styled = true;
    else if (s == "--enhance") a.enhance = tr::EnhanceOptions::allEnabled();
    else if (s == "--enhance-crop") a.enhance.cropMargins = true;
    else if (s == "--enhance-invert") a.enhance.invertDarkMode = true;
    else if (s == "--enhance-deskew") a.enhance.deskew = true;
    else if (s == "--enhance-refine") a.enhance.refineLowConf = true;
    else if (s == "--enhance-color-rules") a.enhance.colorRules = true;
    else if (s == "--enhance-watermark") a.enhance.removeWatermark = true;
    else if (s == "--preprocess-mode" && i + 1 < argc) a.preprocessMode = argv[++i];
    else if (s == "--auto-orient") a.enhance.autoOrient = true;
    else if (s == "--no-auto-orient") a.enhance.autoOrient = false;
    else if (s == "--grid-sensitivity" && i + 1 < argc) a.gridSensitivity = argv[++i];
    else if (s == "--algorithm" && i + 1 < argc) a.algorithm = argv[++i];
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
    else if (s == "--pdf-no-merge") a.pdf.mergePages = false;
    else if (s == "--pdf-keep-noise") a.pdf.stripPageNoise = false;
    else if (s == "--pdf-force-ocr") a.pdf.textLayer = false;
    else if (s == "--no-auto-download") a.autoDownload = false;
    else if (s == "--log-level" && i + 1 < argc) a.logLevel = argv[++i];
    else if (s == "--log-file" && i + 1 < argc) a.logFile = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--verbose" || s == "-v") a.verbose = true;
    else if (!s.empty() && s[0] != '-') a.images.push_back(tr::fromActiveCodePage(argv[i]));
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
  const std::wstring w = tr::widenUtf8(dir);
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

}  // namespace

int main(int argc, char** argv) {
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
  struct LogShutdown {
    ~LogShutdown() { tr::shutdownLogger(); }
  } logGuard;
  if (!args.list.empty()) {
    std::string error;
    if (!readList(args.list, &args.images, &error)) {
      std::fprintf(stderr, "%s\n", error.c_str());
      return 2;
    }
  }
  std::string algoLower = args.algorithm;
  for (char& c : algoLower) c = (char)std::tolower((unsigned char)c);
  const bool isVlmAlgo = (algoLower == "standard" || algoLower == "mineru-standard" ||
                          algoLower == "advanced" || algoLower == "mineru-advanced");
  const bool hasExplicitVlm =
      !args.vlm.serverUrl.empty() ||
      (std::getenv("SNAP2EXCEL_VLM_URL") && *std::getenv("SNAP2EXCEL_VLM_URL")) ||
      (!args.vlm.modelPath.empty() && !args.vlm.mmprojPath.empty());
  if (args.models.empty() && args.tencent.empty() && !hasExplicitVlm && isVlmAlgo &&
      args.autoDownload) {
    args.models = tr::narrowUtf8(tr::exeDir() + L"\\models");
  }
  if (args.images.empty() || (args.models.empty() && args.tencent.empty() && !hasExplicitVlm)) {
    std::fprintf(stderr,
                 "usage: Snap2Excel-PP-cli <image-or-pdf>... --models <dir> "
                 "[--out out.xlsx | --out-dir <dir>] [--list <file>] "
                 "[--cloud PP-OCRv6|PP-OCRv5] [--tencent v1|v2|v3] "
                 "[--algorithm self|mineru|standard|advanced] [--styled] "
                 "[--ocr-device auto|gpu|cpu] [--ocr-gpu-id <n>] "
                 "[--vlm-device auto|gpu|cpu] [--vlm-model <gguf>] [--vlm-mmproj <gguf>] "
                 "[--vlm-gpu-layers <n>] [--vlm-threads <n>] [--vlm-url <url>] [--llama-dir <dir>] "
                 "[--preprocess-mode auto|wide|long|dense|merged|nested|diagonal|composite|hybrid|special_line|faint_line|occluded|zebra|mixed_content|rotated|warped|multi_table|manual] "
                 "[--enhance | --enhance-crop --enhance-invert --enhance-deskew "
                 "--enhance-refine --enhance-color-rules --enhance-watermark] "
                 "[--auto-orient | --no-auto-orient] "
                 "[--pdf-pages <spec>] [--pdf-password <pwd>] [--pdf-dpi <72..400>] "
                 "[--pdf-no-merge] [--pdf-keep-noise] [--pdf-force-ocr] [--no-auto-download]\n");
    return 2;
  }
  if (!args.cloud.empty() && !args.tencent.empty()) {
    std::fprintf(stderr, "--cloud 与 --tencent 不能同时使用\n");
    return 2;
  }
  const bool multi = args.images.size() > 1;
  if (multi && !args.out.empty()) {
    std::fprintf(stderr,
                 "识别 %zu 张图片时请用 --out-dir 指定输出目录（--out 仅用于单张图片）\n",
                 args.images.size());
    return 2;
  }
  if (!ensureDir(args.outDir)) {
    std::fprintf(stderr, "无法创建输出目录：%s\n", args.outDir.c_str());
    return 2;
  }

  tr::ModelDirs dirs;
  dirs.enhance = args.enhance;
  if (!args.preprocessMode.empty()) {
    tr::PreprocessMode pm = tr::PreprocessMode::Manual;
    if (!tr::parsePreprocessMode(args.preprocessMode, pm)) {
      std::fprintf(stderr,
                   "--preprocess-mode 只能取 auto、manual 或 16 种表格模式（wide/long/dense/merged/nested/diagonal/composite/hybrid/special_line/faint_line/occluded/zebra/mixed_content/rotated/warped/multi_table 或 01..16）\n");
      return 2;
    }
    if (pm == tr::PreprocessMode::Manual || pm == tr::PreprocessMode::Auto) {
      dirs.enhance.mode = pm;
    } else {
      dirs.enhance = tr::EnhanceOptions::forPreset(pm, dirs.enhance.autoOrient);
    }
  }
  dirs.pdf = args.pdf;
  if (dirs.pdf.dpi < 72 || dirs.pdf.dpi > 400) {
    std::fprintf(stderr, "--pdf-dpi 必须在 72..400 之间\n");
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
  if (!args.algorithm.empty()) {
    std::string algo = args.algorithm;
    for (char& c : algo) c = (char)std::tolower((unsigned char)c);
    if (algo == "self" || algo == "default" || algo == "native") {
      dirs.tableAlgorithm = tr::TableAlgorithm::SelfDeveloped;
    } else if (algo == "mineru" || algo == "mineru-basic" || algo == "basic" ||
               algo == "mineru-ppocr") {
      dirs.tableAlgorithm = tr::TableAlgorithm::MinerU;
    } else if (algo == "standard" || algo == "mineru-standard") {
      dirs.tableAlgorithm = tr::TableAlgorithm::MinerUStandard;
    } else if (algo == "advanced" || algo == "mineru-advanced") {
      dirs.tableAlgorithm = tr::TableAlgorithm::MinerUAdvanced;
    } else {
      std::fprintf(stderr, "--algorithm 只能取 self、mineru、standard 或 advanced\n");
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
    else if (dev == "gpu" || dev == "cuda") dirs.ocrDevice = tr::OcrDevice::Gpu;
    else if (dev == "cpu") dirs.ocrDevice = tr::OcrDevice::Cpu;
    else {
      std::fprintf(stderr, "--ocr-device 只能取 auto、gpu（或 cuda）或 cpu\n");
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
    dirs.modelsRoot = args.models;
    dirs.structure = joinPath(args.models, "SLANet_plus");
    dirs.det = joinPath(args.models, "PP-OCRv6_medium_det");
    dirs.rec = joinPath(args.models, "PP-OCRv6_small_rec");
    dirs.tableCls = joinPath(args.models, "PP-LCNet_x1_0_table_cls");
    dirs.wiredCell = joinPath(args.models, "RT-DETR-L_wired_table_cell_det");
    dirs.wirelessCell = joinPath(args.models, "RT-DETR-L_wireless_table_cell_det");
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

  // Batch mode keeps every stage's predictor loaded so the model-load time is paid once
  // for the whole run. A single image keeps the low-memory per-stage behavior.
  TR_LOG_INFO("cli", "start images=%zu multi=%d algorithm=%d ocr_dev=%d vlm_dev=%d models=%s",
              args.images.size(), multi ? 1 : 0, (int)dirs.tableAlgorithm,
              (int)dirs.ocrDevice, (int)dirs.vlm.device, dirs.modelsRoot.c_str());
  tr::Recognizer recognizer(dirs, provision, multi);
  int rc = 0;
  size_t ok = 0, failed = 0;
  std::set<std::string> usedOut;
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

      std::vector<tr::SheetLayout> layouts;
      layouts.reserve(results.size());
      std::vector<tr::SheetSpec> sheets;
      sheets.reserve(results.size());
      for (size_t ti = 0; ti < results.size(); ++ti) {
        layouts.push_back(tr::SheetLayout::fromPixels(results[ti].colPx, results[ti].rowPx));
        const std::string name =
            !results[ti].sheetName.empty()
                ? results[ti].sheetName
                : (results.size() == 1 ? std::string("Sheet1") : "Sheet" + std::to_string(ti + 1));
        sheets.push_back(tr::SheetSpec{name, &results[ti].grid, &results[ti].spans, &layouts[ti]});
      }
      const tr::XlsxOptions xlsxOpt{args.styled, args.styled};
      if (sheets.size() == 1)
        tr::writeXlsx(outPath, results[0].grid, sheets[0].name, &results[0].spans, &layouts[0],
                      xlsxOpt);
      else
        tr::writeXlsxMultiSheet(outPath, sheets, xlsxOpt);

      const auto ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(tEnd - t0).count();
      std::printf("total %lld ms\n", (long long)ms);
      const tr::TableResult& first = results.front();
      std::printf("table_cls=%s rows=%zu cols=%zu tables=%zu\n", first.tableCls.c_str(),
                  first.grid.size(), first.grid.empty() ? 0 : first.grid[0].size(),
                  results.size());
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
      TR_LOG_INFO("cli", "[%zu/%zu] done ms=%lld table_cls=%s tables=%zu rows=%zu cols=%zu",
                  i + 1, args.images.size(), (long long)ms, first.tableCls.c_str(),
                  results.size(), first.grid.size(),
                  first.grid.empty() ? 0 : first.grid[0].size());
      ++ok;
    } catch (const std::exception& e) {
      TR_LOG_ERROR("cli", "[%zu/%zu] failed input=%s error=%s", i + 1, args.images.size(),
                   image.c_str(), e.what());
      if (multi) std::fprintf(stderr, "  失败：%s\n", e.what());
      else std::fprintf(stderr, "%s\n", e.what());
      rc = 1;
      ++failed;
    }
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
