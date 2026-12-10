// Based on MinerU v4.4.1 (https://github.com/opendatalab/MinerU,
// tag mineru-4.4.1-released). Ported to C++17 and modified for Snap2Excel-PP.
// Licensed under the MinerU Open Source License (Apache License 2.0 with
// additional terms); see the LICENSE and NOTICE files.

#pragma once
// C++17 port of MinerU's PP-OCR-based table recognition pipeline:
//   - PaddleTable (SLANet_plus): TableMatch, adapt_slanet_plus, decode_logic_points
//     (mineru/model/table/rec/slanet_plus/{main.py,matcher.py,matcher_utils.py})
//   - WiredTableRecognition & UnetTableModel selection logic:
//     TableRecover, match_ocr_cell (with cross-cell OCR splitting), fill_blank_rec,
//     sorted_ocr_boxes, gather_ocr_list_by_row, plot_html_table, and wired-vs-wireless
//     HTML selection heuristic
//     (mineru/model/table/rec/unet_table/{main.py,table_recover.py,utils_table_recover.py})
//   - Cell line joining with CJK/Latin/numeric word-boundary rules
//     (mineru/integrations/table_text.py)

#include <opencv2/core.hpp>

#include <array>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "pipeline.h"
#include "recognizer.h"

namespace tr {
namespace mineru {

struct LogicPoint {
  int rowStart = 0;
  int rowEnd = 0;
  int colStart = 0;
  int colEnd = 0;
};

using Poly4x2 = std::array<std::array<double, 2>, 4>;
using Rect4 = std::array<double, 4>;  // [x0, y0, x1, y1]

struct OcrItem {
  Poly4x2 quad{};
  Rect4 rect{};
  std::string text;  // HTML-escaped text (matches MinerU's OCR preprocessing)
  double score = 0.0;
};

struct PaddleTableOutput {
  std::string predHtml;
  std::vector<Rect4> cellBboxes;
  std::vector<LogicPoint> logicPoints;
};

struct WiredTableOutput {
  std::string predHtml;
  std::vector<Poly4x2> cellPolygons;
  std::vector<LogicPoint> logicPoints;
};

// Callback used by fillBlankRec to recognize cropped empty cells when local RecModel
// is available. Given a list of BGR crops, returns (text, score) per crop.
using BlankCellRecFn =
    std::function<std::vector<std::pair<std::string, double>>(const std::vector<cv::Mat>&)>;

// ---------------------------------------------------------------------------
// HTML escaping / unescaping & MinerU table_text.py line joining
// ---------------------------------------------------------------------------
std::string escapeHtml(const std::string& input);
std::string unescapeHtml(const std::string& input);
std::string stripInlineStyleTags(const std::string& input);
std::string joinCellLines(const std::vector<std::string>& lines);

// ---------------------------------------------------------------------------
// Geometry & OCR box sorting / row gathering (utils_table_recover.py)
// ---------------------------------------------------------------------------
double computeIouMatcher(const Rect4& rec1, const Rect4& rec2);
double boxDistance(const Rect4& box1, const Rect4& box2);
double calculateIou(const Rect4& box1, const Rect4& box2);
int isBoxContained(const Rect4& box1, const Rect4& box2, double threshold = 0.2);
int isSingleAxisContained(const Rect4& box1, const Rect4& box2, bool axisX, double threshold = 0.2);

std::vector<int> sortedOcrBoxes(const std::vector<Rect4>& dtBoxes, double threshold = 0.2);

struct OcrFragment {
  Rect4 box{};
  std::string text;
};
std::vector<OcrFragment> gatherOcrListByRow(std::vector<OcrFragment> ocrList,
                                            double threshold = 0.2,
                                            bool spaceBetweenFragments = false);

// ---------------------------------------------------------------------------
// SLANet_plus / PaddleTable (slanet_plus/main.py & matcher.py)
// ---------------------------------------------------------------------------
std::vector<OcrItem> buildOcrItems(const std::vector<OcrBox>& ocrBoxes, int imgH, int imgW);

void adaptSlanetPlus(int imgH, int imgW, std::vector<std::array<double, 8>>& cellBboxes);

std::vector<LogicPoint> decodeLogicPoints(const std::vector<std::string>& predStructures);

PaddleTableOutput runPaddleTableMatch(const std::vector<std::string>& predStructures,
                                      const std::vector<std::array<double, 8>>& cellBboxes8,
                                      const std::vector<OcrItem>& ocrItems,
                                      bool filterOcrResult = true);

// ---------------------------------------------------------------------------
// Wired table recovery (unet_table/table_recover.py & utils_table_recover.py)
// ---------------------------------------------------------------------------
// Extracts ruled-line table cell polygons in CCW order [TL, BL, BR, TR] from BGR image.
std::vector<Poly4x2> extractWiredCellPolygons(const cv::Mat& bgr, bool colorRules,
                                              GridSensitivity sensitivity);

// TableRecover: maps CCW cell polygons to [row_start, row_end, col_start, col_end].
std::vector<LogicPoint> recoverTableLogicPoints(const std::vector<Poly4x2>& ccwPolygons,
                                                double rowsThresh = 10.0,
                                                double colThresh = 15.0);

// Matches OCR boxes to CW cell polygons with cross-cell splitting.
std::map<int, std::vector<OcrItem>> matchOcrCell(const std::vector<OcrItem>& dtRecBoxes,
                                                 const std::vector<Poly4x2>& cwPolygons);

// Re-recognizes empty cells with sufficient contrast using local RecModel callback.
void fillBlankRec(const cv::Mat& bgr, const std::vector<Poly4x2>& cwPolygons,
                  std::map<int, std::vector<OcrItem>>& cellBoxMap, const BlankCellRecFn& recFn);

// Renders HTML table from logic points + per-cell text lines, trimming outer noise edges.
std::string plotHtmlTable(const std::vector<LogicPoint>& logicPoints,
                          const std::map<int, std::vector<std::string>>& cellTextMap,
                          const std::vector<Poly4x2>& cellPolygons);

// Full MinerU wired table pipeline on extracted cell polygons.
WiredTableOutput runWiredTableRecognition(const cv::Mat& bgr,
                                          const std::vector<OcrItem>& ocrItems,
                                          bool colorRules, GridSensitivity sensitivity,
                                          const BlankCellRecFn& recFn = nullptr);

// MinerU UnetTableModel.predict wired-vs-wireless selection heuristic.
// Returns true when wireless HTML should be selected over wired HTML.
bool shouldFallbackToWireless(const std::string& wiredHtml, const std::string& wirelessHtml,
                              const std::vector<OcrItem>& ocrItems);

// Converts MinerU HTML + geometry into Snap2Excel-PP's native TableResult.
TableResult buildTableResultFromHtml(const std::string& html,
                                     const std::vector<LogicPoint>& logicPoints,
                                     const std::vector<Rect4>& cellRects,
                                     const std::string& tableCls);

}  // namespace mineru
}  // namespace tr
