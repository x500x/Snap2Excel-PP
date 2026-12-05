// Table recognition CLI: image -> xlsx, matching paddlex 3.8.0 TableRecognitionPipelineV2.
//
// Usage:
//   table_rec <image> [--out out.xlsx] [--models <dir>]
//
// <dir> must contain subdirectories:
//   SLANet_plus, PP-OCRv6_medium_det, PP-OCRv6_small_rec,
//   PP-LCNet_x1_0_table_cls, RT-DETR-L_wired_table_cell_det, RT-DETR-L_wireless_table_cell_det
// (tools/fetch_models.py produces exactly this layout).
#include <chrono>
#include <cstdio>
#include <string>

#include "recognizer.h"
#include "xlsx.h"

namespace {

struct Args {
  std::string image;
  std::string out;
  std::string models;
};

Args parseArgs(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    std::string s = argv[i];
    if (s == "--out" && i + 1 < argc) a.out = argv[++i];
    else if (s == "--models" && i + 1 < argc) a.models = argv[++i];
    else if (!s.empty() && s[0] != '-') a.image = s;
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
    std::fprintf(stderr, "usage: table_rec <image> --models <dir> [--out out.xlsx]\n");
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

  auto t0 = std::chrono::steady_clock::now();
  tr::Recognizer recognizer(dirs);
  auto tInit = std::chrono::steady_clock::now();

  tr::TableResult result = recognizer.run(args.image, nullptr, nullptr);
  auto tEnd = std::chrono::steady_clock::now();

  tr::writeXlsx(out, result.grid, "Sheet1");

  auto ms = [](auto a, auto b) { return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count(); };
  std::printf("init %lld ms | total %lld ms\n", (long long)ms(t0, tInit), (long long)ms(t0, tEnd));
  std::printf("table_cls=%s rows=%zu cols=%zu\n", result.tableCls.c_str(), result.grid.size(),
              result.grid.empty() ? 0 : result.grid[0].size());
  return 0;
}
