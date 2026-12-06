// Table recognition CLI: image -> xlsx, matching paddlex 3.8.0 TableRecognitionPipelineV2.
//
// Usage:
//   table_rec <image> [--out out.xlsx] [--models <dir>] [--cloud PP-OCRv6|PP-OCRv5]
//
// --cloud replaces local det+rec with the PaddleOCR AI Studio API; PADDLEOCR_TOKEN
// must be set. Table structure / classification / cell detection stay local.
//
// <dir> must contain subdirectories:
//   SLANet_plus, PP-OCRv6_medium_det, PP-OCRv6_small_rec,
//   PP-LCNet_x1_0_table_cls, RT-DETR-L_wired_table_cell_det, RT-DETR-L_wireless_table_cell_det
// (tools/fetch_models.py produces exactly this layout).
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "recognizer.h"
#include "win_path.h"
#include "xlsx.h"

namespace {

struct Args {
  std::string image;
  std::string out;
  std::string models;
  std::string cloud;  // PP-OCRv6 / PP-OCRv5; empty = local det+rec
};

Args parseArgs(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    std::string s = argv[i];
    if (s == "--out" && i + 1 < argc) a.out = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--models" && i + 1 < argc) a.models = tr::fromActiveCodePage(argv[++i]);
    else if (s == "--cloud" && i + 1 < argc) a.cloud = argv[++i];
    else if (!s.empty() && s[0] != '-') a.image = tr::fromActiveCodePage(argv[i]);
  }
  return a;
}

std::string joinPath(const std::string& a, const std::string& b) {
  if (a.empty()) return b;
  char last = a.back();
  if (last == '/' || last == '\\') return a + b;
  return a + "/" + b;
}

}  // namespace

int main(int argc, char** argv) {
  Args args = parseArgs(argc, argv);
  if (args.image.empty() || args.models.empty()) {
    std::fprintf(stderr,
                 "usage: table_rec <image> --models <dir> [--out out.xlsx] "
                 "[--cloud PP-OCRv6|PP-OCRv5]\n");
    return 2;
  }
  std::string out = args.out.empty() ? "out.xlsx" : args.out;

  tr::ModelDirs dirs;
  dirs.structure = joinPath(args.models, "SLANet_plus");
  dirs.det = joinPath(args.models, "PP-OCRv6_medium_det");
  dirs.rec = joinPath(args.models, "PP-OCRv6_small_rec");
  dirs.tableCls = joinPath(args.models, "PP-LCNet_x1_0_table_cls");
  dirs.wiredCell = joinPath(args.models, "RT-DETR-L_wired_table_cell_det");
  dirs.wirelessCell = joinPath(args.models, "RT-DETR-L_wireless_table_cell_det");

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

  auto t0 = std::chrono::steady_clock::now();
  // Without this the runtime_error thrown by the pipeline (unreadable image, missing
  // model, …) escapes main and terminates the process with 0xC0000409, printing nothing.
  int rc = 0;
  tr::TableResult result;
  try {
    tr::Recognizer recognizer(dirs);

    result = recognizer.run(args.image, nullptr, nullptr);
    auto tEnd = std::chrono::steady_clock::now();

    tr::SheetLayout layout = tr::SheetLayout::fromPixels(result.colPx, result.rowPx);
    tr::writeXlsx(out, result.grid, "Sheet1", &result.spans, &layout);

    auto ms = [](auto a, auto b) {
      return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
    };
    // Models load lazily inside run(), so there is no separate init phase to report.
    std::printf("total %lld ms\n", (long long)ms(t0, tEnd));
    std::printf("table_cls=%s rows=%zu cols=%zu\n", result.tableCls.c_str(), result.grid.size(),
                result.grid.empty() ? 0 : result.grid[0].size());
    if (result.grid.empty()) std::fprintf(stderr, "未识别出表格内容\n");
  } catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    rc = 1;
  }
  return rc;
}
