#include "recognizer.h"

#include <opencv2/imgcodecs.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <stdexcept>

#include "cloud_ocr.h"
#include "image_decode.h"
#include "pipeline.h"
#include "tencent_ocr.h"
#include "win_path.h"

namespace tr {

struct Recognizer::Impl {
  ModelDirs dirs;
  ProvisionFn provision;
  bool reuseModels = false;
  // Populated only when reuseModels is set; run() is const, so these are mutable.
  // At most one cell detector is kept: a batch that mixes wired and wireless tables
  // reloads it when the table type changes rather than holding both 123 MB models.
  mutable std::unique_ptr<OcrPipeline> ocr;
  mutable std::unique_ptr<ClsModel> cls;
  mutable std::unique_ptr<StructModel> structure;
  mutable std::unique_ptr<CellDetModel> cell;
  mutable std::string cellDir;
};

Recognizer::Recognizer(const ModelDirs& dirs, ProvisionFn provision, bool reuseModels)
    : impl_(std::make_shared<Impl>()) {
  impl_->dirs = dirs;
  impl_->provision = std::move(provision);
  impl_->reuseModels = reuseModels;
}

namespace {
void checkCancel(const std::atomic<bool>* cancel) {
  if (cancel && cancel->load()) throw Cancelled();
}

inline bool buildGeometryGrid(const std::vector<CellBox>& cells, const std::vector<OcrBox>& ocr,
                              int rows, int cols, std::vector<std::vector<std::string>>* grid,
                              std::vector<std::vector<CellSpan>>* spans);
inline bool structureIsRectangular(const std::vector<std::string>& structure);
inline std::vector<int> structureRowWidths(const std::vector<std::string>& structure);
inline bool detectorMergedCells(const std::vector<CellBox>& detected,
                                const std::vector<CellBox>& structure, int rows, int cols);

// Axis-aligned bounds of a structure model cell quad.
inline CellBox quadBounds(const std::array<int, 8>& q) {
  return {(double)std::min({q[0], q[2], q[4], q[6]}),
          (double)std::min({q[1], q[3], q[5], q[7]}),
          (double)std::max({q[0], q[2], q[4], q[6]}),
          (double)std::max({q[1], q[3], q[5], q[7]})};
}

// Measures column widths / row heights in pixels from the structure model's cell boxes.
// Walks the token stream directly rather than pred_html: every `<td` token consumes
// exactly one bbox entry, whereas pred_html drops cells that matched no OCR text and
// would shift the alignment. A colspan=5 header is one wide box, so its edges still pin
// down both boundaries it spans; every observed edge is averaged per grid boundary,
// which keeps the sheet's proportions close to the source image without letting one
// noisy box shift everything to its right.
void deriveGeometry(const std::vector<std::string>& structure,
                    const std::vector<std::array<int, 8>>& bbox,
                    std::vector<double>* colPx, std::vector<double>* rowPx) {
  struct Placed { int row, col, rowspan, colspan; const std::array<int, 8>* q; };
  std::vector<Placed> cells;
  std::vector<std::vector<bool>> occupied;
  int row = 0, col = 0, rows = 0, cols = 0;
  size_t bi = 0;
  int rowspan = 1, colspan = 1;
  bool inAttrs = false;

  auto place = [&]() {
    if (bi >= bbox.size()) return;
    while (occupied.size() > (size_t)row && col < (int)occupied[row].size() &&
           occupied[row][col])
      ++col;
    cells.push_back({row, col, rowspan, colspan, &bbox[bi++]});
    while ((int)occupied.size() < row + rowspan) occupied.emplace_back();
    for (auto& r : occupied)
      if ((int)r.size() < col + colspan) r.resize(col + colspan, false);
    for (int r = row; r < row + rowspan; ++r)
      for (int c = col; c < col + colspan; ++c) occupied[r][c] = true;
    cols = std::max(cols, col + colspan);
    col += colspan;
    rowspan = colspan = 1;
  };

  for (const auto& t : structure) {
    if (t == "<tr>") {
      col = 0;
      inAttrs = false;
    } else if (t == "</tr>") {
      rows = ++row;
    } else if (t == "<td>" || t == "<td></td>") {
      rowspan = colspan = 1;
      place();
    } else if (t == "<td") {
      rowspan = colspan = 1;
      inAttrs = true;
    } else if (inAttrs) {
      size_t cs = t.find("colspan=\"");
      size_t rs = t.find("rowspan=\"");
      if (cs != std::string::npos) colspan = std::atoi(t.c_str() + cs + 9);
      if (rs != std::string::npos) rowspan = std::atoi(t.c_str() + rs + 9);
      if (t == ">") {
        inAttrs = false;
        place();
      }
    }
  }
  if (cells.empty() || rows <= 0 || cols <= 0) return;

  std::vector<double> xSum(cols + 1, 0.0), xCnt(cols + 1, 0.0);
  std::vector<double> ySum(rows + 1, 0.0), yCnt(rows + 1, 0.0);
  for (const auto& c : cells) {
    const auto& q = *c.q;
    double x1 = std::min({q[0], q[2], q[4], q[6]});
    double x2 = std::max({q[0], q[2], q[4], q[6]});
    double y1 = std::min({q[1], q[3], q[5], q[7]});
    double y2 = std::max({q[1], q[3], q[5], q[7]});
    int c2 = std::min(c.col + c.colspan, cols);
    int r2 = std::min(c.row + c.rowspan, rows);
    if (c.col < cols) { xSum[c.col] += x1; xCnt[c.col] += 1; }
    if (c2 > 0) { xSum[c2] += x2; xCnt[c2] += 1; }
    if (c.row < rows) { ySum[c.row] += y1; yCnt[c.row] += 1; }
    if (r2 > 0) { ySum[r2] += y2; yCnt[r2] += 1; }
  }
  auto resolve = [](int count, const std::vector<double>& sum, const std::vector<double>& cnt) {
    std::vector<double> b(count + 1, 0.0);
    for (int i = 0; i <= count; ++i) b[i] = cnt[i] > 0 ? sum[i] / cnt[i] : 0.0;
    // Boundaries no cell touched interpolate between their neighbours.
    for (int i = 0; i <= count; ++i) {
      if (cnt[i] > 0) continue;
      int lo = i - 1, hi = i + 1;
      while (lo >= 0 && cnt[lo] == 0) --lo;
      while (hi <= count && cnt[hi] == 0) ++hi;
      if (lo >= 0 && hi <= count) b[i] = b[lo] + (b[hi] - b[lo]) * (i - lo) / (hi - lo);
      else if (lo >= 0) b[i] = b[lo];
      else if (hi <= count) b[i] = b[hi];
    }
    for (int i = 1; i <= count; ++i) b[i] = std::max(b[i], b[i - 1]);
    return b;
  };
  std::vector<double> bx = resolve(cols, xSum, xCnt);
  std::vector<double> by = resolve(rows, ySum, yCnt);
  colPx->clear();
  rowPx->clear();
  for (int c = 0; c < cols; ++c) colPx->push_back(std::max(8.0, bx[c + 1] - bx[c]));
  for (int r = 0; r < rows; ++r) rowPx->push_back(std::max(8.0, by[r + 1] - by[r]));
}

}  // namespace

std::vector<TableResult> Recognizer::run(const std::string& imagePath,
                                         const ProgressFn& progress,
                                         const std::atomic<bool>* cancel) const {
  auto report = [&](int pct, const wchar_t* stage) {
    if (progress) progress(pct, stage);
  };

  report(2, L"正在读取图片…");
  // Read through the wide API (cv::imread takes a narrow path and would decode it with the
  // process code page, failing on non-ASCII names such as "E:\表\图.png"), then decode with
  // a WIC fallback for the formats this OpenCV build has no codec for.
  std::wstring why;
  cv::Mat bgr = decodeImageFile(imagePath, &why);
  if (bgr.empty())
    throw std::runtime_error("无法读取图片：" + narrowUtf8(why.empty() ? L"未知原因" : why));
  checkCancel(cancel);

  // Tencent's table API returns the whole table, so it bypasses structure/classification/
  // cell detection entirely and can return several tables for one image.
  if (impl_->dirs.useTencentOcr) {
    TencentOcr tencent(TencentConfig{impl_->dirs.tencentVersion, impl_->dirs.tencentSecretId,
                                     impl_->dirs.tencentSecretKey, impl_->dirs.tencentRegion});
    return tencent.run(bgr, progress, cancel);
  }

  TableResult result;

  // Each stage constructs its model on entry and destroys it on exit, so the heavy
  // predictors never overlap: OCR (det+rec) is gone before the structure model loads,
  // and all of them are gone before the 100+ MB cell detector is loaded below.
  std::vector<OcrBox> ocrBoxes;
  if (impl_->dirs.useCloudOcr) {
    report(8, L"准备云端识别…");
    CloudOcr cloudOcr(impl_->dirs.cloudToken, impl_->dirs.cloudModel);
    ocrBoxes = cloudOcr.run(bgr, progress, cancel);
  } else {
    report(8, L"正在检测文本区域…");
    if (!impl_->ocr)
      impl_->ocr = std::make_unique<OcrPipeline>(impl_->dirs.det, impl_->dirs.rec,
                                                 impl_->reuseModels);
    int lastReportedPct = -1;
    auto onRecProgress = [&](int done, int total) {
      if (!progress) return;
      const int pct = total > 0 ? (22 + (32 * done) / total) : 54;
      if (done == 0 || done == total || pct != lastReportedPct) {
        lastReportedPct = pct;
        if (total > 0) {
          progress(pct, L"正在识别文本 (" + std::to_wstring(done) + L"/" +
                            std::to_wstring(total) + L")");
        } else {
          progress(pct, L"文本识别完成");
        }
      }
    };
    ocrBoxes = impl_->ocr->run(bgr, onRecProgress, cancel);
    if (!impl_->reuseModels) impl_->ocr.reset();
  }
  checkCancel(cancel);

  report(56, L"正在判断表格类型…");
  if (!impl_->cls) impl_->cls = std::make_unique<ClsModel>(impl_->dirs.tableCls);
  result.tableCls = impl_->cls->classify(bgr);
  if (!impl_->reuseModels) impl_->cls.reset();
  checkCancel(cancel);

  report(66, L"正在解析表格结构…");
  if (!impl_->structure)
    impl_->structure = std::make_unique<StructModel>(impl_->dirs.structure);
  StructResult structure = impl_->structure->run(bgr);
  if (!impl_->reuseModels) impl_->structure.reset();
  checkCancel(cancel);

  report(80, L"正在检测单元格…");
  // Only the cell detector for this table type is needed. Provision (download) it now
  // that classification has told us which one it is, then load just that model.
  const std::string& cellDir =
      (result.tableCls == "wireless_table") ? impl_->dirs.wirelessCell : impl_->dirs.wiredCell;
  if (impl_->provision) {
    std::string error;
    if (!impl_->provision(cellDir, error))
      throw std::runtime_error(error.empty() ? "单元格检测模型不可用" : error);
    // Restore the recognition stage after an on-demand model download finishes.
    report(82, L"正在检测单元格…");
  }
  const int imgW = bgr.cols, imgH = bgr.rows;
  if (!impl_->cell || impl_->cellDir != cellDir) {
    impl_->cell = std::make_unique<CellDetModel>(cellDir);
    impl_->cellDir = cellDir;
  }
  std::vector<Box> rawCells = impl_->cell->detect(bgr, 0.3);
  if (!impl_->reuseModels) {
    impl_->cell.reset();
    impl_->cellDir.clear();
  }
  checkCancel(cancel);
  // Nothing below needs the pixels; release the full-size image before the O(N^2)
  // post-processing so it does not sit in memory alongside the result buffers.
  bgr.release();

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
  std::vector<CellBox> ocrRel;
  {
    double xminT = 0.0, yminT = 0.0;
    double xmaxT = (double)imgW - 1, ymaxT = (double)imgH - 1;
    for (const auto& ob : ocrBoxes) {
      if (ob.rect.x1 >= xminT && ob.rect.y1 >= yminT && ob.rect.x2 <= xmaxT && ob.rect.y2 <= ymaxT)
        ocrRel.push_back({ob.rect.x1 - xminT, ob.rect.y1 - yminT, ob.rect.x2 - xminT, ob.rect.y2 - yminT});
    }
  }

  std::vector<CellBox> cellBoxes;
  for (const auto& c : cells) cellBoxes.push_back({c.x1, c.y1, c.x2, c.y2});
  std::vector<CellBox> finalCells =
      cellsDetResultsReprocessing(cellBoxes, ocrRel, (int)structure.bbox.size());
  checkCancel(cancel);

  report(92, L"正在生成表格…");
  std::vector<CellBox> sortedCells;
  std::vector<int> detRowFlag;
  sortTableCellsBoxes(finalCells, &sortedCells, &detRowFlag);
  std::vector<int> rowStartIndex = findRowStartIndex(structure.structure);
  std::vector<int> tableCellsFlag = mapAndGetMax(detRowFlag, rowStartIndex);
  tableCellsFlag.push_back((int)sortedCells.size());
  rowStartIndex.push_back((int)sortedCells.size());

  // The cell detector sometimes returns a spurious extra row outside the table (the
  // border band below the last row, or a fragment above the title). Row grouping then
  // has one more row than the structure tokens, so mapAndGetMax pushes a whole extra
  // row's cells into the last token row and that row's text is lost — on this sales
  // table it dropped "5 / 蓝牙耳机 / 199.00 / 30 / 5970.00" and glued its "5" into the
  // row above. When the token grid is rectangular and the detected rows reduce to
  // exactly one per token row after dropping those whose centre lies outside the
  // table's y extent, pair them 1:1 instead of letting mapAndGetMax realign them.
  std::vector<int> rowWidths = structureRowWidths(structure.structure);
  int structRows = (int)rowWidths.size();
  int structCols = rowWidths.empty() ? 0 : rowWidths.front();
  bool rectangular = structureIsRectangular(structure.structure);
  std::vector<CellBox> structCells;
  if (!structure.bbox.empty())
    for (const auto& q : structure.bbox) structCells.push_back(quadBounds(q));
  bool merged = rectangular && structRows > 1 &&
                (int)structCells.size() == structRows * structCols &&
                detectorMergedCells(finalCells, structCells, structRows, structCols);
  if (rectangular && !merged && structRows > 1 &&
      structRows == (int)rowStartIndex.size() - 1 &&
      (int)detRowFlag.size() - 1 != structRows) {
    double yMin = 1e18, yMax = -1e18;
    for (const auto& b : structCells) {
      yMin = std::min(yMin, b.y1);
      yMax = std::max(yMax, b.y2);
    }
    std::vector<CellBox> kept;
    std::vector<int> strictFlag{0};
    for (int r = 0; r + 1 < (int)detRowFlag.size(); ++r) {
      int b = detRowFlag[r], e = detRowFlag[r + 1];
      if (b >= e) continue;
      double cy = 0.0;
      for (int i = b; i < e; ++i) cy += (sortedCells[i].y1 + sortedCells[i].y2) * 0.5;
      cy /= (e - b);
      if (cy < yMin || cy > yMax) continue;  // detected row outside the table
      kept.insert(kept.end(), sortedCells.begin() + b, sortedCells.begin() + e);
      strictFlag.push_back((int)kept.size());
    }
    if ((int)strictFlag.size() - 1 == structRows) {
      sortedCells = std::move(kept);
      tableCellsFlag = std::move(strictFlag);
      rowStartIndex.back() = (int)sortedCells.size();
    }
  }

  std::vector<CellBox> ocrBoxesForMatch;
  std::vector<std::string> ocrTexts;
  for (const auto& ob : ocrBoxes) {
    ocrBoxesForMatch.push_back({ob.rect.x1, ob.rect.y1, ob.rect.x2, ob.rect.y2});
    ocrTexts.push_back(ob.text);
  }
  auto matched = matchTableAndOcr(sortedCells, ocrBoxesForMatch, tableCellsFlag, tableCellsFlag);
  std::string predHtml = getHtmlResult(matched, ocrTexts, structure.structure, rowStartIndex);

  result.html = predHtml;

  // Measure the geometry from the structure model's own token stream, before the
  // empty-row cleanup below renumbers rows.
  deriveGeometry(structure.structure, structure.bbox, &result.colPx, &result.rowPx);

  // Drop the leading/trailing empty rows SLANet_plus predicts. Each is a whole <tr>, so
  // every later row shifts up; the same indices trim the measured row heights.
  const std::string emptyRow = "<tr><td colspan=\"7\"></td></tr>";
  std::vector<int> droppedRows;
  for (size_t p = predHtml.find(emptyRow); p != std::string::npos;) {
    int row = 0;
    for (size_t q = predHtml.find("<tr"); q != std::string::npos && q < p;
         q = predHtml.find("<tr", q + 1))
      ++row;
    droppedRows.push_back(row);
    predHtml.erase(p, emptyRow.size());
    p = predHtml.find(emptyRow, p);
  }

  result.grid = htmlToGrid(predHtml, &result.spans);
  for (auto it = droppedRows.rbegin(); it != droppedRows.rend(); ++it)
    if (*it >= 0 && *it < (int)result.rowPx.size())
      result.rowPx.erase(result.rowPx.begin() + *it);

  // SLANet sometimes under-predicts a rowspan, which makes one row narrower than the
  // rest and shifts its cells left. The detected boxes do not have that defect, so
  // rebuild the grid from them when the token structure does not add up.
  if (!structureIsRectangular(structure.structure)) {
    std::vector<std::vector<std::string>> geoGrid;
    std::vector<std::vector<CellSpan>> geoSpans;
    int rows = (int)result.rowPx.size(), cols = (int)result.colPx.size();
    if (buildGeometryGrid(finalCells, ocrBoxes, rows, cols, &geoGrid, &geoSpans)) {
      result.grid = std::move(geoGrid);
      result.spans = std::move(geoSpans);
    }
  } else if (droppedRows.empty() && merged) {
    // The opposite failure: the cell detector merges two stacked cells into one tall
    // box (seen on a 6x4 file list, where the detector's last-column box spanned rows 1
    // and 2). Both rows' text then matches that one box and lands in a single cell.
    // When the token stream is rectangular and every token is one 1x1 cell, the
    // structure model's per-token boxes are a clean rows x cols grid to fall back on.
    std::vector<std::vector<std::string>> geoGrid;
    std::vector<std::vector<CellSpan>> geoSpans;
    if (buildGeometryGrid(structCells, ocrBoxes, structRows, structCols, &geoGrid, &geoSpans)) {
      result.grid = std::move(geoGrid);
      result.spans = std::move(geoSpans);
    }
  }

  // pred_html drops a <td> whose cell matched no OCR text, so in rare cases the grid is
  // narrower than the token stream. The measured widths would then be off by one column;
  // fall back to text-derived sizing rather than misalign the sheet.
  int gridCols = result.grid.empty() ? 0 : (int)result.grid[0].size();
  if ((int)result.colPx.size() != gridCols || (int)result.rowPx.size() != (int)result.grid.size()) {
    result.colPx.clear();
    result.rowPx.clear();
  }
  report(100, L"完成");
  std::vector<TableResult> out;
  out.push_back(std::move(result));
  return out;
}

// ---------------------------------------------------------------------------
// Structure from cell geometry
// ---------------------------------------------------------------------------
// SLANet occasionally under-predicts rowspan/colspan (a merged cell is emitted as a
// plain <td>), which shifts every following cell in that row to the left. The cell
// detector's boxes do not have that problem: a merged cell is simply one big box.
//
// buildGeometryGrid rebuilds the grid from those boxes. The row/column counts still come
// from the structure tokens (they are reliable), and the detected edges are snapped to
// exactly that many lines so a noisy edge cannot add or drop a row.
namespace {

// Clusters nearby edge values, then merges/splits the closest gaps until exactly
// `target` lines remain.
inline std::vector<double> fitGridLines(std::vector<double> vals, int target) {
  std::sort(vals.begin(), vals.end());
  std::vector<double> lines;
  for (double v : vals) {
    if (lines.empty() || v - lines.back() > 5.0) lines.push_back(v);
    else lines.back() = (lines.back() + v) * 0.5;
  }
  while ((int)lines.size() > target && lines.size() > 1) {
    size_t i = 0;
    for (size_t k = 1; k + 1 < lines.size(); ++k)
      if (lines[k + 1] - lines[k] < lines[i + 1] - lines[i]) i = k;
    lines[i] = (lines[i] + lines[i + 1]) * 0.5;
    lines.erase(lines.begin() + i + 1);
  }
  while ((int)lines.size() < target) {
    size_t i = 0;
    for (size_t k = 1; k + 1 < lines.size(); ++k)
      if (lines[k + 1] - lines[k] > lines[i + 1] - lines[i]) i = k;
    lines.insert(lines.begin() + i + 1, (lines[i] + lines[i + 1]) * 0.5);
  }
  return lines;
}

inline int nearestLine(const std::vector<double>& lines, double v) {
  int best = 0;
  for (int i = 1; i < (int)lines.size(); ++i)
    if (std::abs(lines[i] - v) < std::abs(lines[best] - v)) best = i;
  return best;
}

// Fills `grid` / `spans` from the detected cell boxes. Returns false when the boxes do
// not tile the grid cleanly enough to trust.
inline bool buildGeometryGrid(const std::vector<CellBox>& cells, const std::vector<OcrBox>& ocr,
                              int rows, int cols, std::vector<std::vector<std::string>>* grid,
                              std::vector<std::vector<CellSpan>>* spans) {
  if (rows <= 0 || cols <= 0 || cells.empty()) return false;
  std::vector<double> xs, ys;
  for (const auto& c : cells) {
    xs.push_back(c.x1);
    xs.push_back(c.x2);
    ys.push_back(c.y1);
    ys.push_back(c.y2);
  }
  std::vector<double> xl = fitGridLines(xs, cols + 1);
  std::vector<double> yl = fitGridLines(ys, rows + 1);
  if (xl.size() != (size_t)cols + 1 || yl.size() != (size_t)rows + 1) return false;

  // Assign every box to the grid range it covers. The detector is score-ordered, so the
  // first box to claim a cell wins and duplicates are ignored.
  std::vector<std::vector<int>> owner(rows, std::vector<int>(cols, -1));
  std::vector<std::vector<int>> ranges;
  for (int i = 0; i < (int)cells.size(); ++i) {
    int c1 = nearestLine(xl, cells[i].x1), c2 = nearestLine(xl, cells[i].x2);
    int r1 = nearestLine(yl, cells[i].y1), r2 = nearestLine(yl, cells[i].y2);
    if (c2 <= c1 || r2 <= r1 || c1 >= cols || r1 >= rows) continue;
    ranges.push_back({r1, c1, r2, c2});
    for (int r = r1; r < r2; ++r)
      for (int c = c1; c < c2; ++c)
        if (owner[r][c] < 0) owner[r][c] = (int)ranges.size() - 1;
  }

  int covered = 0;
  for (int r = 0; r < rows; ++r)
    for (int c = 0; c < cols; ++c) covered += owner[r][c] >= 0;
  if (covered < rows * cols * 9 / 10) return false;  // leave holes to the caller

  grid->assign(rows, std::vector<std::string>(cols));
  spans->assign(rows, std::vector<CellSpan>(cols));
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < cols; ++c) {
      int id = owner[r][c];
      if (id < 0) continue;
      const auto& rg = ranges[id];
      if (rg[0] != r || rg[1] != c) continue;  // covered by an anchor drawn elsewhere
      CellSpan& s = (*spans)[r][c];
      s.rowspan = rg[2] - rg[0];
      s.colspan = rg[3] - rg[1];
      for (int rr = r; rr < rg[2]; ++rr)
        for (int cc = c; cc < rg[3]; ++cc) {
          if (rr == r && cc == c) continue;
          (*spans)[rr][cc].anchorRow = r;
          (*spans)[rr][cc].anchorCol = c;
        }
      // Text: OCR boxes lying almost entirely inside this cell, in reading order. Using
      // the same 0.7 coverage rule as the HTML path keeps stray detections on a grid
      // intersection (a sliver straddling two cells) from being claimed by either.
      double x1 = xl[rg[1]], x2 = xl[rg[3]], y1 = yl[rg[0]], y2 = yl[rg[2]];
      CellBox cellRect{x1, y1, x2, y2};
      std::vector<std::pair<double, double>> hits;  // (top, left) for reading order
      std::vector<int> hitIdx;
      for (int k = 0; k < (int)ocr.size(); ++k) {
        if (computeInter(cellRect, {ocr[k].rect.x1, ocr[k].rect.y1, ocr[k].rect.x2,
                                    ocr[k].rect.y2}) <= 0.7)
          continue;
        hits.push_back({ocr[k].rect.y1, ocr[k].rect.x1});
        hitIdx.push_back(k);
      }
      std::vector<int> order(hits.size());
      for (size_t k = 0; k < order.size(); ++k) order[k] = (int)k;
      std::stable_sort(order.begin(), order.end(),
                       [&](int a, int b) { return hits[a] < hits[b]; });
      std::string text;
      for (int k : order) {
        if (!text.empty() && !ocr[hitIdx[k]].text.empty()) text += " ";
        text += ocr[hitIdx[k]].text;
      }
      (*grid)[r][c] = text;
    }
  }
  return true;
}

// Number of grid columns each <tr> occupies. A rowspan that was missed makes its row
// one column short, which is exactly the misalignment buildGeometryGrid repairs.
inline std::vector<int> structureRowWidths(const std::vector<std::string>& structure) {
  std::vector<int> rowWidth;
  int col = 0, row = 0;
  std::vector<std::vector<bool>> occupied;
  int rowspan = 1, colspan = 1;
  bool inAttrs = false;
  auto place = [&]() {
    while ((int)occupied.size() <= row) occupied.emplace_back();
    while ((int)occupied[row].size() <= col) occupied[row].push_back(false);
    while (col < (int)occupied[row].size() && occupied[row][col]) ++col;
    while ((int)occupied.size() <= row + rowspan) occupied.emplace_back();
    for (int r = row; r < row + rowspan; ++r) {
      while ((int)occupied[r].size() < col + colspan) occupied[r].push_back(false);
      for (int c = col; c < col + colspan; ++c) occupied[r][c] = true;
    }
    col += colspan;
    rowspan = colspan = 1;
  };
  for (const auto& t : structure) {
    if (t == "<tr>") {
      col = 0;
      inAttrs = false;
    } else if (t == "</tr>") {
      if ((int)rowWidth.size() <= row) rowWidth.resize(row + 1, 0);
      rowWidth[row] = std::max(rowWidth[row], col);
      ++row;
    } else if (t == "<td>" || t == "<td></td>") {
      rowspan = colspan = 1;
      place();
    } else if (t == "<td") {
      rowspan = colspan = 1;
      inAttrs = true;
    } else if (inAttrs) {
      size_t cs = t.find("colspan=\"");
      size_t rs = t.find("rowspan=\"");
      if (cs != std::string::npos) colspan = std::atoi(t.c_str() + cs + 9);
      if (rs != std::string::npos) rowspan = std::atoi(t.c_str() + rs + 9);
      if (t == ">") {
        inAttrs = false;
        place();
      }
    }
  }
  while (!rowWidth.empty() && rowWidth.back() == 0) rowWidth.pop_back();
  return rowWidth;
}

// True when every row of the token stream occupies the same number of grid columns.
inline bool structureIsRectangular(const std::vector<std::string>& structure) {
  std::vector<int> rowWidth = structureRowWidths(structure);
  if (rowWidth.size() < 2) return true;
  return std::all_of(rowWidth.begin(), rowWidth.end(),
                     [&](int w) { return w == rowWidth.front(); });
}

// True when a detected box covers two or more cells of the rectangular token grid.
// When every <td> is a plain 1x1 cell the detector should return one box per grid
// cell; a box that substantially overlaps a second cell in either direction has
// merged them (the file-list case: the last column's box spanned rows 1 and 2).
// Overlap is measured against the smaller extent so a box that is larger than a cell
// still counts as covering it, while a few pixels of jitter do not.
inline bool detectorMergedCells(const std::vector<CellBox>& detected,
                                const std::vector<CellBox>& structure, int rows, int cols) {
  if ((int)structure.size() != rows * cols) return false;
  for (const auto& d : detected) {
    int covered = 0;
    for (const auto& cell : structure) {
      double xOverlap = std::min(d.x2, cell.x2) - std::max(d.x1, cell.x1);
      double yOverlap = std::min(d.y2, cell.y2) - std::max(d.y1, cell.y1);
      double xBase = std::min(d.x2 - d.x1, cell.x2 - cell.x1);
      double yBase = std::min(d.y2 - d.y1, cell.y2 - cell.y1);
      if (xBase <= 0 || yBase <= 0) continue;
      if (xOverlap > xBase * 0.5 && yOverlap > yBase * 0.5) ++covered;
    }
    if (covered > 1) return true;
  }
  return false;
}

}  // namespace

// ---------------------------------------------------------------------------
// HTML -> grid
// ---------------------------------------------------------------------------
std::vector<std::vector<std::string>> htmlToGrid(const std::string& html,
                                                 std::vector<std::vector<CellSpan>>* spans) {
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
  if (spans) spans->assign(rows.size(), std::vector<CellSpan>(maxWidth));

  for (size_t r = 0; r < rows.size(); ++r) {
    int col = 0;
    for (const auto& c : rows[r]) {
      while (col < maxWidth && occupied[r][col]) ++col;
      if (col >= maxWidth) break;
      int rowEnd = std::min<int>((int)r + c.rowspan, (int)rows.size());
      int colEnd = std::min(col + c.colspan, maxWidth);
      for (int rr = (int)r; rr < rowEnd; ++rr)
        for (int cc = col; cc < colEnd; ++cc) occupied[rr][cc] = true;
      grid[r][col] = c.text;
      if (spans) {
        CellSpan& anchor = (*spans)[r][col];
        anchor.rowspan = rowEnd - (int)r;
        anchor.colspan = colEnd - col;
        for (int rr = (int)r; rr < rowEnd; ++rr) {
          for (int cc = col; cc < colEnd; ++cc) {
            if (rr == (int)r && cc == col) continue;
            (*spans)[rr][cc].anchorRow = (int)r;
            (*spans)[rr][cc].anchorCol = col;
          }
        }
      }
      col += c.colspan;
    }
  }
  return grid;
}

}  // namespace tr
