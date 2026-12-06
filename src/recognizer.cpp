#include "recognizer.h"

#include <opencv2/imgcodecs.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <stdexcept>

#include "cloud_ocr.h"
#include "pipeline.h"

namespace tr {

struct Recognizer::Impl {
  ModelDirs dirs;
  ProvisionFn provision;
  std::unique_ptr<ClsModel> cls;
  std::unique_ptr<StructModel> structure;
  std::unique_ptr<OcrPipeline> ocr;
  std::unique_ptr<CloudOcr> cloudOcr;
};

Recognizer::Recognizer(const ModelDirs& dirs, ProvisionFn provision)
    : impl_(std::make_shared<Impl>()) {
  impl_->dirs = dirs;
  impl_->provision = std::move(provision);
  impl_->cls = std::make_unique<ClsModel>(dirs.tableCls);
  impl_->structure = std::make_unique<StructModel>(dirs.structure);
  if (dirs.useCloudOcr)
    impl_->cloudOcr = std::make_unique<CloudOcr>(dirs.cloudToken, dirs.cloudModel);
  else
    impl_->ocr = std::make_unique<OcrPipeline>(dirs.det, dirs.rec);
}

namespace {

void checkCancel(const std::atomic<bool>* cancel) {
  if (cancel && cancel->load()) throw Cancelled();
}

}  // namespace

TableResult Recognizer::run(const std::string& imagePath, const ProgressFn& progress,
                            const std::atomic<bool>* cancel) const {
  auto report = [&](int pct, const wchar_t* stage) {
    if (progress) progress(pct, stage);
  };

  report(2, L"读取图片");
  cv::Mat bgr = cv::imread(imagePath, cv::IMREAD_COLOR);
  if (bgr.empty()) throw std::runtime_error("无法读取图片");
  checkCancel(cancel);

  TableResult result;

  report(8, L"文本检测与识别");
  std::vector<OcrBox> ocrBoxes = impl_->cloudOcr
                                     ? impl_->cloudOcr->run(bgr, progress, cancel)
                                     : impl_->ocr->run(bgr);
  checkCancel(cancel);

  report(55, L"表格分类");
  result.tableCls = impl_->cls->classify(bgr);
  checkCancel(cancel);

  report(65, L"表格结构识别");
  StructResult structure = impl_->structure->run(bgr);
  checkCancel(cancel);

  report(80, L"单元格检测");
  // Only the cell detector for this table type is needed. Provision (download) it now
  // that classification has told us which one it is, then load just that model.
  const std::string& cellDir =
      (result.tableCls == "wireless_table") ? impl_->dirs.wirelessCell : impl_->dirs.wiredCell;
  if (impl_->provision) {
    std::string error;
    if (!impl_->provision(cellDir, error))
      throw std::runtime_error(error.empty() ? "单元格检测模型不可用" : error);
  }
  CellDetModel cellModel(cellDir);
  std::vector<Box> rawCells = cellModel.detect(bgr, 0.3);
  checkCancel(cancel);

  // cells_det_results_nms (IoU 0.3). RT-DETR output is already score-ordered.
  std::vector<Box> cells = rawCells;
  {
    int n = (int)cells.size();
    std::vector<char> removed(n, 0);
    std::vector<Box> kept;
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
  std::vector<CellBox> tableBox = {{0.0, 0.0, (double)bgr.cols - 1, (double)bgr.rows - 1}};
  std::vector<CellBox> ocrRel;
  {
    double xminT = tableBox[0].x1, yminT = tableBox[0].y1, xmaxT = tableBox[0].x2, ymaxT = tableBox[0].y2;
    for (const auto& ob : ocrBoxes) {
      if (ob.rect.x1 >= xminT && ob.rect.y1 >= yminT && ob.rect.x2 <= xmaxT && ob.rect.y2 <= ymaxT)
        ocrRel.push_back({ob.rect.x1 - xminT, ob.rect.y1 - yminT, ob.rect.x2 - xminT, ob.rect.y2 - yminT});
    }
  }

  // cells_det_results_reprocessing
  std::vector<CellBox> finalCells;
  {
    int htmlBoxes = (int)structure.bbox.size();
    std::vector<CellBox> cellBoxes;
    for (const auto& c : cells) cellBoxes.push_back({c.x1, c.y1, c.x2, c.y2});

    if ((int)cellBoxes.size() == htmlBoxes) {
      finalCells = cellBoxes;
    } else {
      if ((int)cellBoxes.size() > htmlBoxes) cellBoxes.resize(htmlBoxes);
      std::vector<CellBox> ocrMiss;
      for (const auto& ocrRect : ocrRel) {
        bool hasLarge = false;
        double sumIou = 0;
        for (const auto& cellRect : cellBoxes) {
          // compute_iou(ocr_rect, cell_rect) divides by the *OCR* box area.
          double iou = computeInter(cellRect, ocrRect);
          if (iou > 0) sumIou += iou;
          if (iou >= 0.6 || sumIou >= 0.6) { hasLarge = true; break; }
        }
        if (!hasLarge) ocrMiss.push_back(ocrRect);
      }
      if (ocrMiss.empty()) {
        finalCells = cellBoxes;
      } else {
        throw std::runtime_error(
            "该图片的单元格检测需要 KMeans 合并逻辑，当前版本不支持");
      }
    }
  }
  checkCancel(cancel);

  report(90, L"生成表格");
  std::vector<CellBox> sortedCells;
  std::vector<int> tableCellsFlag;
  sortTableCellsBoxes(finalCells, &sortedCells, &tableCellsFlag);
  std::vector<int> rowStartIndex = findRowStartIndex(structure.structure);
  tableCellsFlag = mapAndGetMax(tableCellsFlag, rowStartIndex);
  tableCellsFlag.push_back((int)sortedCells.size());
  rowStartIndex.push_back((int)sortedCells.size());

  std::vector<CellBox> ocrBoxesForMatch;
  std::vector<std::string> ocrTexts;
  for (const auto& ob : ocrBoxes) {
    ocrBoxesForMatch.push_back({ob.rect.x1, ob.rect.y1, ob.rect.x2, ob.rect.y2});
    ocrTexts.push_back(ob.text);
  }
  auto matched = matchTableAndOcr(sortedCells, ocrBoxesForMatch, tableCellsFlag, tableCellsFlag);
  std::string predHtml = getHtmlResult(matched, ocrTexts, structure.structure, rowStartIndex);

  result.html = predHtml;

  // Drop the leading/trailing empty rows SLANet_plus predicts.
  const std::string emptyRow = "<tr><td colspan=\"7\"></td></tr>";
  while (predHtml.find(emptyRow) != std::string::npos) {
    size_t p = predHtml.find(emptyRow);
    predHtml.erase(p, emptyRow.size());
  }

  result.grid = htmlToGrid(predHtml);
  report(100, L"完成");
  return result;
}

// ---------------------------------------------------------------------------
// HTML -> grid
// ---------------------------------------------------------------------------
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
      Cell c;
      c.text = html.substr(tdOpenEnd + 1, tdEnd - tdOpenEnd - 1);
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
        for (int dc = 0; dc < c.colspan && col + dc < maxWidth; ++dc)
          occupied[r + dr][col + dc] = true;
      grid[r][col] = c.text;
      col += c.colspan;
    }
  }
  return grid;
}

}  // namespace tr
