// Based on MinerU v4.4.1 (https://github.com/opendatalab/MinerU,
// tag mineru-4.4.1-released). Ported to C++17 and modified for Snap2Excel-PP.
// Licensed under the MinerU Open Source License (Apache License 2.0 with
// additional terms); see the LICENSE and NOTICE files.

#pragma once
// C++17 MinerU2.5-Pro-1.2B VLM table recognition backend for MinerU Standard / Advanced.
//
// Supports both CPU and GPU (CUDA / Vulkan / Auto with automatic CPU fallback) through:
//   1. Native in-process llama.cpp + mtmd C API (compiled automatically when
//      third_party/llama is present; defines SNAP2EXCEL_ENABLE_LLAMA).
//   2. External OpenAI-compatible VLM server (llama-server / vLLM / LMDeploy) via WinHTTP
//      when VlmOptions::serverUrl or SNAP2EXCEL_VLM_URL is set.
//   3. Managed local llama-server.exe child process (warm model reuse across PDF pages and
//      batch images, automatic CPU fallback, Windows Job Object lifecycle management).
//   4. Direct llama-mtmd-cli.exe subprocess fallback when only the CLI binary is present.
//
// Also provides exact C++17 ports of MinerU2.5's OTSL-to-HTML converter
// (mineru_vl_utils/post_process/otsl2html.py) and layout detection block parser.

#include <opencv2/core.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "recognizer.h"

namespace tr {
namespace mineru {

// A single region emitted by MinerU2.5's "\nLayout Detection:" pass.
struct VlmLayoutBlock {
  double x0 = 0.0;  // normalized [0, 1]
  double y0 = 0.0;
  double x1 = 0.0;
  double y1 = 0.0;
  std::string type;   // "table", "text", "title", "equation", "image", ...
  int rotateDeg = 0;  // 0, 90, 180, 270
};

// ---------------------------------------------------------------------------
// Pure-C++ post-processing helpers (OTSL -> HTML, layout parsing, TableResult)
// ---------------------------------------------------------------------------

// Converts MinerU2.5 OTSL output (<fcel>, <ecel>, <lcel>, <ucel>, <xcel>, <nl>)
// to standard HTML <table>...</table>, matching mineru_vl_utils/post_process/otsl2html.py.
// Also passes through direct <table>...</table> HTML and converts Markdown pipe tables
// as a defensive fallback for custom OpenAI-compatible VLM endpoints.
std::string convertOtslToHtml(const std::string& rawOutput);

// Parses MinerU2.5 Layout Detection output:
//   <|box_start|>x1 y1 x2 y2<|box_end|><|ref_start|>type<|ref_end|>[<|rotate_*|>]
// Coordinates are normalized to [0, 1] and duplicate overlapping boxes (IoU > 0.9) are removed.
std::vector<VlmLayoutBlock> parseLayoutBlocks(const std::string& rawOutput);

// Converts VLM-produced HTML into Snap2Excel-PP's TableResult (with rowspan/colspan spans
// and proportional column/row pixel geometry derived from the image dimensions).
TableResult buildTableResultFromVlmHtml(const std::string& html, int imgW, int imgH,
                                        const std::string& tableCls);

// Resolves VLM GGUF decoder + mmproj paths from explicit options, environment variables
// (SNAP2EXCEL_VLM_MODEL / SNAP2EXCEL_VLM_MMPROJ), or auto-discovery under `modelsRoot`.
// Returns true on success; on failure sets a descriptive UTF-8 `error`.
bool resolveVlmModelFiles(const std::string& modelsRoot, VlmOptions& opts, std::string& error);

// Preflight check for the llama.cpp VLM runtime (native DLLs, llama-server.exe,
// llama-mtmd-cli.exe, or an explicit remote serverUrl / SNAP2EXCEL_VLM_URL).
// Returns true when usable; otherwise sets a descriptive UTF-8 `error`.
bool checkVlmRuntime(const std::string& modelsRoot, const VlmOptions& opts, std::string& error);

// ---------------------------------------------------------------------------
// Reusable MinerU2.5-Pro VLM inference engine (CPU + GPU)
// ---------------------------------------------------------------------------
class VlmEngine {
 public:
  VlmEngine(const VlmOptions& opts, const std::string& modelsRoot, int defaultCpuThreads);
  ~VlmEngine();

  VlmEngine(const VlmEngine&) = delete;
  VlmEngine& operator=(const VlmEngine&) = delete;

  // Runs end-to-end VLM table recognition on one BGR image or rasterized PDF page.
  // - When `isPdfPage` is true, performs MinerU2.5's two-step extraction:
  //   (1) Layout Detection to locate all table regions + rotations;
  //   (2) Table Recognition on each cropped table (falls back to whole-page Table Recognition
  //       if no table block is detected).
  // - When `isPdfPage` is false, runs Table Recognition directly on the table image.
  std::vector<TableResult> recognizeTables(const cv::Mat& bgr, bool isPdfPage,
                                           const std::string& tableClsTag,
                                           const ProgressFn& progress,
                                           const std::atomic<bool>* cancel);

  // Releases loaded models / shuts down any managed llama-server child process.
  void release();

  // Returns the active execution device label after initialization ("gpu" or "cpu" or "remote").
  std::string activeDeviceLabel() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mineru
}  // namespace tr
