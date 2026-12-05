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
#include <cstring>
#include <string>
#include <vector>

#include "pipeline.h"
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

// Parse an HTML fragment into a rectangular string grid, handling rowspan/colspan.
std::vector<std::vector<std::string>> htmlToGrid(const std::string& html) {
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
      std::string inner = html.substr(tdOpenEnd + 1, tdEnd - tdOpenEnd - 1);
      Cell c;
      c.text = inner;
      size_t cs = attrs.find("colspan=\"");
      if (cs != std::string::npos) c.colspan = std::atoi(attrs.c_str() + cs + 9);
      size_t rs = attrs.find("rowspan=\"");
      if (rs != std::string::npos) c.rowspan = std::atoi(attrs.c_str() + rs + 9);
      row.push_back(c);
      p = tdEnd + 5;
    }
    rows.push_back(row);
    pos = trClose + 5;
  }

  // Determine grid width.
  int maxWidth = 0;
  for (const auto& r : rows) {
    int w = 0;
    for (const auto& c : r) w += c.colspan;
    maxWidth = std::max(maxWidth, w);
  }
  std::vector<std::vector<std::string>> grid(rows.size(), std::vector<std::string>(maxWidth, ""));
  std::vector<std::vector<bool>> occupied(rows.size(), std::vector<bool>(maxWidth, false));

  for (size_t r = 0; r < rows.size(); ++r) {
    int col = 0;
    for (const auto& c : rows[r]) {
      while (col < maxWidth && occupied[r][col]) ++col;
      if (col >= maxWidth) break;
      for (int dr = 0; dr < c.rowspan && r + dr < rows.size(); ++dr)
        for (int dc = 0; dc < c.colspan && col + dc < maxWidth; ++dc) occupied[r + dr][col + dc] = true;
      grid[r][col] = c.text;
      col += c.colspan;
    }
  }
  return grid;
}

}  // namespace

int main(int argc, char** argv) {
  Args args = parseArgs(argc, argv);
  if (args.image.empty() || args.models.empty()) {
    std::fprintf(stderr, "usage: table_rec <image> --models <dir> [--out out.xlsx]\n");
    return 2;
  }
  std::string out = args.out.empty() ? "out.xlsx" : args.out;

  auto t0 = std::chrono::steady_clock::now();
  cv::Mat bgr = cv::imread(args.image, cv::IMREAD_COLOR);
  if (bgr.empty()) {
    std::fprintf(stderr, "cannot read image: %s\n", args.image.c_str());
    return 3;
  }
  auto tLoad = std::chrono::steady_clock::now();

  std::string M = args.models;
  std::string structDir = joinPath(M, "SLANet_plus");
  std::string detDir = joinPath(M, "PP-OCRv6_medium_det");
  std::string recDir = joinPath(M, "PP-OCRv6_small_rec");
  std::string clsDir = joinPath(M, "PP-LCNet_x1_0_table_cls");
  std::string cellWiredDir = joinPath(M, "RT-DETR-L_wired_table_cell_det");
  std::string cellWirelessDir = joinPath(M, "RT-DETR-L_wireless_table_cell_det");

  tr::ClsModel cls(clsDir);
  tr::StructModel structModel(structDir);
  tr::CellDetModel cellWired(cellWiredDir);
  tr::CellDetModel cellWireless(cellWirelessDir);
  tr::OcrPipeline ocr(detDir, recDir);
  auto tInit = std::chrono::steady_clock::now();

  // 1. OCR over the whole image.
  std::vector<tr::OcrBox> ocrBoxes = ocr.run(bgr);
  auto tOcr = std::chrono::steady_clock::now();

  // 2. Table classification.
  std::string tableCls = cls.classify(bgr);

  // 3. Structure recognition.
  tr::StructResult structure = structModel.run(bgr);

  // 4. Cell detection (threshold 0.3), NMS (IoU 0.3), then reprocessing.
  tr::CellDetModel& cellModel = (tableCls == "wireless_table") ? cellWireless : cellWired;
  std::vector<tr::Box> rawCells = cellModel.detect(bgr, 0.3);

  // cells_det_results_nms. RT-DETR emits boxes in descending score order and the pipeline
  // never re-sorts them, so the incoming order already matches Python's argsort.
  std::vector<tr::Box> cells = rawCells;
  {
    int n = (int)cells.size();
    std::vector<char> removed(n, 0);
    std::vector<tr::Box> kept;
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

  // get_region_ocr_det_boxes: OCR boxes fully inside the table box, relative to it.
  std::vector<tr::CellBox> tableBox = {{0.0, 0.0, (double)bgr.cols - 1, (double)bgr.rows - 1}};
  std::vector<tr::CellBox> ocrRel;
  {
    double xminT = tableBox[0].x1, yminT = tableBox[0].y1, xmaxT = tableBox[0].x2, ymaxT = tableBox[0].y2;
    for (const auto& ob : ocrBoxes) {
      if (ob.rect.x1 >= xminT && ob.rect.y1 >= yminT && ob.rect.x2 <= xmaxT && ob.rect.y2 <= ymaxT)
        ocrRel.push_back({ob.rect.x1 - xminT, ob.rect.y1 - yminT, ob.rect.x2 - xminT, ob.rect.y2 - yminT});
    }
  }

  // cells_det_results_reprocessing
  std::vector<tr::CellBox> finalCells;
  {
    int htmlBoxes = (int)structure.bbox.size();
    std::vector<tr::CellBox> cellBoxes;
    for (const auto& c : cells) cellBoxes.push_back({c.x1, c.y1, c.x2, c.y2});

    if ((int)cellBoxes.size() == htmlBoxes) {
      finalCells = cellBoxes;
    } else {
      // Keep the top htmlBoxes by score. RT-DETR output is score-ordered, so take a prefix.
      if ((int)cellBoxes.size() > htmlBoxes) cellBoxes.resize(htmlBoxes);
      std::vector<tr::CellBox> ocrMiss;
      for (const auto& ocrRect : ocrRel) {
        bool hasLarge = false;
        double sumIou = 0;
        for (const auto& cellRect : cellBoxes) {
          // compute_iou(ocr_rect, cell_rect) divides by the *OCR* box area.
          double iou = tr::computeInter(cellRect, ocrRect);
          if (iou > 0) sumIou += iou;
          if (iou >= 0.6 || sumIou >= 0.6) { hasLarge = true; break; }
        }
        if (!hasLarge) ocrMiss.push_back(ocrRect);
      }
      if (ocrMiss.empty()) {
        finalCells = cellBoxes;
      } else {
        throw std::runtime_error(
            "cell detection needs KMeans-based rectangle combination; this input is not supported");
      }
    }
  }

  auto tModels = std::chrono::steady_clock::now();

  // 5. Cell -> OCR matching and HTML generation.
  std::vector<tr::CellBox> sortedCells;
  std::vector<int> tableCellsFlag;
  tr::sortTableCellsBoxes(finalCells, &sortedCells, &tableCellsFlag);
  std::vector<int> rowStartIndex = tr::findRowStartIndex(structure.structure);
  tableCellsFlag = tr::mapAndGetMax(tableCellsFlag, rowStartIndex);
  tableCellsFlag.push_back((int)sortedCells.size());
  rowStartIndex.push_back((int)sortedCells.size());

  std::vector<tr::CellBox> ocrBoxesForMatch;
  std::vector<std::string> ocrTexts;
  for (const auto& ob : ocrBoxes) {
    ocrBoxesForMatch.push_back({ob.rect.x1, ob.rect.y1, ob.rect.x2, ob.rect.y2});
    ocrTexts.push_back(ob.text);
  }
  auto matched = tr::matchTableAndOcr(sortedCells, ocrBoxesForMatch, tableCellsFlag, tableCellsFlag);
  std::string predHtml = tr::getHtmlResult(matched, ocrTexts, structure.structure, rowStartIndex);

  // 6. Drop the leading/trailing empty rows SLANet_plus predicts.
  const std::string emptyRow = "<tr><td colspan=\"7\"></td></tr>";
  while (predHtml.find(emptyRow) != std::string::npos) {
    size_t p = predHtml.find(emptyRow);
    predHtml.erase(p, emptyRow.size());
  }

  auto grid = htmlToGrid(predHtml);
  tr::writeXlsx(out, grid, "Sheet1");

  auto tEnd = std::chrono::steady_clock::now();
  auto ms = [](auto a, auto b) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
  };
  std::printf("load %lld ms | init %lld ms | ocr %lld ms | models %lld ms | total %lld ms\n",
              (long long)ms(t0, tLoad), (long long)ms(tLoad, tInit), (long long)ms(tInit, tOcr),
              (long long)ms(tOcr, tModels), (long long)ms(t0, tEnd));
  std::printf("table_cls=%s rows=%zu cols=%zu\n", tableCls.c_str(), grid.size(),
              grid.empty() ? 0 : grid[0].size());
  return 0;
}
