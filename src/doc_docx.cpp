#include "doc_docx.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <stdexcept>

#include "atomic_export.h"
#include "minidocx.hpp"
#include "xlsx.h"

namespace tr {
namespace {

constexpr int64_t kEmuPerInch = 914400;

std::string fmtDouble(double v) {
  if (!std::isfinite(v)) return "0";
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.6g", v);
  return std::string(buf);
}

std::string defaultSeriesHex(size_t idx) {
  static const char* kPalette[] = {
      "4472C4", "ED7D31", "A5A5A5", "FFC000", "5B9BD5", "70AD47", "264478", "9E480E",
  };
  return kPalette[idx % (sizeof(kPalette) / sizeof(kPalette[0]))];
}

std::string sanitizeHexColor(const std::string& hex, size_t fallbackIdx) {
  std::string out;
  for (char c : hex) {
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F')) {
      out.push_back(c);
    } else if (c >= 'a' && c <= 'f') {
      out.push_back((char)(c - 'a' + 'A'));
    }
  }
  return (out.size() == 6) ? out : defaultSeriesHex(fallbackIdx);
}

size_t countUtf8CharsDoc(const std::string& s) {
  size_t n = 0;
  for (unsigned char c : s) {
    if ((c & 0xC0) != 0x80 && c > ' ') ++n;
  }
  return n;
}

bool looksLikeDataValueCell(const std::string& s) {
  int digits = 0;
  int nonNum = 0;
  for (unsigned char c : s) {
    if (c <= ' ') continue;
    if (c >= '0' && c <= '9') {
      ++digits;
    } else if (c == '.' || c == '-' || c == '/' || c == ':' || c == '%' || c == ',' || c == '+') {
      // numeric/date punctuation
    } else {
      ++nonNum;
    }
  }
  return digits >= 2 && nonNum == 0;
}

bool looksLikeStructuredHeaderRow(const DocTable& tbl, size_t maxCols) {
  if (tbl.grid.size() < 3 || maxCols < 2) return false;
  const auto& r0 = tbl.grid[0];
  size_t nonEmpty = 0;
  size_t shortCells = 0;
  size_t colonEnding = 0;
  size_t dataValCells = 0;
  for (size_t c = 0; c < r0.size(); ++c) {
    const std::string& s = r0[c];
    if (s.empty()) continue;
    ++nonEmpty;
    const size_t cp = countUtf8CharsDoc(s);
    if (cp <= 14) ++shortCells;
    if (s.back() == ':' || (s.size() >= 3 && s.compare(s.size() - 3, 3, "\xEF\xBC\x9A") == 0)) {
      ++colonEnding;
    }
    if (looksLikeDataValueCell(s)) ++dataValCells;
  }
  if (nonEmpty < 2) return false;
  // Key-value forms (e.g. "姓名 | 张三 | 性别 | 男 | 出生年月 | 1990.05") often have
  // colon-ending labels, empty value cells, or filled numeric/date values on row 0.
  if (colonEnding >= 1 || dataValCells >= 1) return false;
  // If row 0 is a single full-width merged title banner, it's a banner, not a repeating column header.
  if (!tbl.spans.empty() && !tbl.spans[0].empty() &&
      tbl.spans[0][0].colspan >= static_cast<int>(maxCols)) {
    return false;
  }
  // If row 0 has alternating empty cells typical of blank fill-in forms (Label | [blank] | Label | [blank])
  if (maxCols >= 4 && nonEmpty * 2 <= maxCols) return false;
  // If most body rows below row 0 have wide horizontal merges (>= maxCols - 1) while row 0
  // is unmerged across 4+ columns, this is an asymmetric fill-in form rather than a columnar table.
  if (maxCols >= 4 && tbl.spans.size() == tbl.grid.size()) {
    int r0MaxSpan = 1;
    for (const auto& sp : tbl.spans[0]) r0MaxSpan = std::max(r0MaxSpan, sp.colspan);
    if (r0MaxSpan == 1) {
      size_t wideMergedBodyRows = 0;
      const size_t bodyRows = tbl.spans.size() - 1;
      for (size_t r = 1; r < tbl.spans.size(); ++r) {
        int rMax = 1;
        for (const auto& sp : tbl.spans[r]) rMax = std::max(rMax, sp.colspan);
        if (rMax >= static_cast<int>(maxCols) - 1) ++wideMergedBodyRows;
      }
      if (wideMergedBodyRows * 2 >= bodyRows) return false;
    }
  }
  return (shortCells * 4 >= nonEmpty * 3);
}

std::string buildDocxTableXml(const DocTable& tbl, int printableTwips) {
  if (tbl.grid.empty()) return "";
  size_t maxCols = 0;
  for (const auto& r : tbl.grid) maxCols = std::max(maxCols, r.size());
  if (maxCols == 0) return "";

  auto spanAt = [&](size_t r, size_t c) -> CellSpan {
    if (r >= tbl.spans.size() || c >= tbl.spans[r].size()) return {};
    return tbl.spans[r][c];
  };
  auto alignAt = [&](size_t r, size_t c) -> CellAlign {
    if (r >= tbl.aligns.size() || c >= tbl.aligns[r].size()) return CellAlign::Default;
    return tbl.aligns[r][c];
  };

  // Compute proportional column widths in twips against the active section's printable width
  const double widthScale = std::clamp(tbl.widthRatio, 0.55, 1.0);
  const int totalTwips = std::max(4320, static_cast<int>(std::llround(printableTwips * widthScale)));
  const int minColTwips =
      std::min(360, std::max(140, totalTwips / std::max<int>(1, static_cast<int>(maxCols))));
  std::vector<int> colTwips(maxCols, std::max(minColTwips, totalTwips / static_cast<int>(maxCols)));
  if (tbl.colPx.size() == maxCols) {
    double sumPx = 0.0;
    for (double v : tbl.colPx) sumPx += std::max(1.0, v);
    if (sumPx > 1.0) {
      int assigned = 0;
      const int minPropTwips =
          std::min(420, std::max(160, totalTwips / std::max<int>(1, static_cast<int>(maxCols))));
      for (size_t c = 0; c < maxCols; ++c) {
        int w = std::max(
            minPropTwips,
            static_cast<int>(std::round((std::max(1.0, tbl.colPx[c]) / sumPx) * totalTwips)));
        colTwips[c] = w;
        assigned += w;
      }
      if (assigned > 0 && assigned != totalTwips) {
        const double scale = static_cast<double>(totalTwips) / static_cast<double>(assigned);
        for (size_t c = 0; c < maxCols; ++c) {
          colTwips[c] = std::max(minColTwips, static_cast<int>(std::round(colTwips[c] * scale)));
        }
      }
    }
  }
  int sumColTwips = 0;
  for (int w : colTwips) sumColTwips += w;
  if (sumColTwips <= 0) sumColTwips = totalTwips;

  const bool styleHeaderRow = looksLikeStructuredHeaderRow(tbl, maxCols);
  // Adapt cell font size to column density so wide attachment tables avoid excessive vertical wrapping.
  const int cellFontHalfPt = (maxCols >= 11) ? 16 : ((maxCols >= 8) ? 18 : 19);
  const std::string cellSzStr = std::to_string(cellFontHalfPt);

  auto cleanHexOpt = [](const std::string& raw) -> std::string {
    std::string out;
    for (char c : raw) {
      if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F')) out.push_back(c);
      else if (c >= 'a' && c <= 'f') out.push_back(static_cast<char>(c - 'a' + 'A'));
    }
    return out.size() == 6 ? out : std::string();
  };
  const std::string customHdrFill = cleanHexOpt(tbl.headerFillHex);
  const bool isThreeLine = (tbl.borderStyle == TableBorderStyle::ThreeLine);
  const bool isBorderless = (tbl.borderStyle == TableBorderStyle::Borderless);

  std::string xml;
  xml += "<w:tbl><w:tblPr>"
         "<w:tblW w:w=\"" + std::to_string(sumColTwips) + "\" w:type=\"dxa\"/>"
         "<w:jc w:val=\"center\"/>"
         "<w:tblLayout w:type=\"fixed\"/>"
         "<w:tblBorders>";
  if (isThreeLine) {
    xml += "<w:top w:val=\"single\" w:sz=\"12\" w:space=\"0\" w:color=\"222222\"/>"
           "<w:left w:val=\"none\" w:sz=\"0\" w:space=\"0\" w:color=\"auto\"/>"
           "<w:bottom w:val=\"single\" w:sz=\"12\" w:space=\"0\" w:color=\"222222\"/>"
           "<w:right w:val=\"none\" w:sz=\"0\" w:space=\"0\" w:color=\"auto\"/>"
           "<w:insideH w:val=\"none\" w:sz=\"0\" w:space=\"0\" w:color=\"auto\"/>"
           "<w:insideV w:val=\"none\" w:sz=\"0\" w:space=\"0\" w:color=\"auto\"/>";
  } else if (isBorderless) {
    xml += "<w:top w:val=\"single\" w:sz=\"6\" w:space=\"0\" w:color=\"BFBFBF\"/>"
           "<w:left w:val=\"none\" w:sz=\"0\" w:space=\"0\" w:color=\"auto\"/>"
           "<w:bottom w:val=\"single\" w:sz=\"6\" w:space=\"0\" w:color=\"BFBFBF\"/>"
           "<w:right w:val=\"none\" w:sz=\"0\" w:space=\"0\" w:color=\"auto\"/>"
           "<w:insideH w:val=\"single\" w:sz=\"4\" w:space=\"0\" w:color=\"E6E6E6\"/>"
           "<w:insideV w:val=\"none\" w:sz=\"0\" w:space=\"0\" w:color=\"auto\"/>";
  } else {
    xml += "<w:top w:val=\"single\" w:sz=\"4\" w:space=\"0\" w:color=\"8C8C8C\"/>"
           "<w:left w:val=\"single\" w:sz=\"4\" w:space=\"0\" w:color=\"8C8C8C\"/>"
           "<w:bottom w:val=\"single\" w:sz=\"4\" w:space=\"0\" w:color=\"8C8C8C\"/>"
           "<w:right w:val=\"single\" w:sz=\"4\" w:space=\"0\" w:color=\"8C8C8C\"/>"
           "<w:insideH w:val=\"single\" w:sz=\"4\" w:space=\"0\" w:color=\"8C8C8C\"/>"
           "<w:insideV w:val=\"single\" w:sz=\"4\" w:space=\"0\" w:color=\"8C8C8C\"/>";
  }
  xml += "</w:tblBorders>"
         "<w:tblCellMar>"
         "<w:top w:w=\"55\" w:type=\"dxa\"/><w:bottom w:w=\"55\" w:type=\"dxa\"/>"
         "<w:left w:w=\"85\" w:type=\"dxa\"/><w:right w:w=\"85\" w:type=\"dxa\"/>"
         "</w:tblCellMar>"
         "</w:tblPr><w:tblGrid>";
  for (size_t c = 0; c < maxCols; ++c) {
    xml += "<w:gridCol w:w=\"" + std::to_string(colTwips[c]) + "\"/>";
  }
  xml += "</w:tblGrid>";

  for (size_t r = 0; r < tbl.grid.size(); ++r) {
    size_t rowBytes = 0;
    for (const auto& cellText : tbl.grid[r]) rowBytes += cellText.size();
    const bool isHeader = (r == 0 && styleHeaderRow);
    const bool cantSplit = (rowBytes <= 600);

    xml += "<w:tr>";
    if (isHeader || cantSplit) {
      xml += "<w:trPr>";
      if (isHeader) xml += "<w:tblHeader/>";
      if (cantSplit) xml += "<w:cantSplit/>";
      xml += "</w:trPr>";
    }
    size_t c = 0;
    while (c < maxCols) {
      const CellSpan sp = spanAt(r, c);
      if (sp.anchorRow >= 0 && (size_t)sp.anchorRow < r && (size_t)sp.anchorCol == c) {
        // Legitimate vertical continuation of a rowspan anchor in an earlier row.
        const CellSpan anchorSp = spanAt((size_t)sp.anchorRow, (size_t)sp.anchorCol);
        const int cs = std::clamp(anchorSp.colspan, 1, (int)(maxCols - c));
        int wSum = 0;
        for (int k = 0; k < cs; ++k) wSum += colTwips[c + (size_t)k];
        xml += "<w:tc><w:tcPr><w:tcW w:w=\"" + std::to_string(wSum) + "\" w:type=\"dxa\"/>";
        if (cs > 1) xml += "<w:gridSpan w:val=\"" + std::to_string(cs) + "\"/>";
        xml += "<w:vMerge/><w:vAlign w:val=\"center\"/></w:tcPr><w:p/></w:tc>";
        c += (size_t)cs;
        continue;
      }
      if (sp.anchorRow >= 0) {
        // Defensive fallback: any horizontally-covered cell should already have been jumped over
        // by `c += cs` on its anchor. If an inconsistent span matrix lands here, emit a 1-col
        // empty cell so row gridSpan sum ALWAYS equals maxCols in Word.
        xml += "<w:tc><w:tcPr><w:tcW w:w=\"" + std::to_string(colTwips[c]) +
               "\" w:type=\"dxa\"/><w:vAlign w:val=\"center\"/></w:tcPr><w:p/></w:tc>";
        ++c;
        continue;
      }

      const int cs = std::clamp(sp.colspan, 1, (int)(maxCols - c));
      const int rs = std::max(1, sp.rowspan);
      int wSum = 0;
      for (int k = 0; k < cs; ++k) wSum += colTwips[c + (size_t)k];
      const std::string val = (c < tbl.grid[r].size()) ? ooxml::sanitizeXmlText(tbl.grid[r][c]) : "";
      const CellAlign align = alignAt(r, c);

      xml += "<w:tc><w:tcPr><w:tcW w:w=\"" + std::to_string(wSum) + "\" w:type=\"dxa\"/>";
      if (cs > 1) xml += "<w:gridSpan w:val=\"" + std::to_string(cs) + "\"/>";
      if (rs > 1) xml += "<w:vMerge w:val=\"restart\"/>";
      if (isThreeLine && r == 0) {
        xml += "<w:tcBorders><w:bottom w:val=\"single\" w:sz=\"6\" w:space=\"0\" w:color=\"444444\"/></w:tcBorders>";
      }
      if (isHeader) {
        if (!customHdrFill.empty()) {
          xml += "<w:shd w:val=\"clear\" w:color=\"auto\" w:fill=\"" + customHdrFill + "\"/>";
        } else if (!isThreeLine) {
          xml += "<w:shd w:val=\"clear\" w:color=\"auto\" w:fill=\"F2F4F8\"/>";
        }
      }
      xml += "<w:vAlign w:val=\"center\"/></w:tcPr><w:p><w:pPr><w:spacing w:before=\"0\" w:after=\"0\" w:line=\"260\" w:lineRule=\"auto\"/>";
      if (align == CellAlign::Center ||
          (align == CellAlign::Default && (isHeader || cs > 1 || rs > 1))) {
        xml += "<w:jc w:val=\"center\"/>";
      } else if (align == CellAlign::Right) {
        xml += "<w:jc w:val=\"right\"/>";
      } else {
        xml += "<w:jc w:val=\"left\"/>";
      }
      xml += "</w:pPr>";
      if (!val.empty()) {
        xml += "<w:r><w:rPr>";
        if (isHeader) xml += "<w:b/>";
        xml += "<w:rFonts w:ascii=\"Calibri\" w:hAnsi=\"Calibri\" w:eastAsia=\"Microsoft YaHei\"/>"
               "<w:sz w:val=\"" + cellSzStr + "\"/><w:szCs w:val=\"" + cellSzStr + "\"/></w:rPr>";
        size_t pos = 0;
        while (pos <= val.size()) {
          size_t nl = val.find('\n', pos);
          std::string seg = (nl == std::string::npos) ? val.substr(pos) : val.substr(pos, nl - pos);
          if (!seg.empty() && seg.back() == '\r') seg.pop_back();
          if (pos > 0) xml += "<w:br/>";
          xml += "<w:t xml:space=\"preserve\">" + ooxml::xmlEscape(seg) + "</w:t>";
          if (nl == std::string::npos) break;
          pos = nl + 1;
        }
        xml += "</w:r>";
      }
      xml += "</w:p></w:tc>";
      c += (size_t)cs;
    }
    xml += "</w:tr>";
  }
  xml += "</w:tbl><w:p><w:pPr><w:spacing w:before=\"0\" w:after=\"100\"/></w:pPr></w:p>";
  return xml;
}

std::string buildInlineImageParagraphXml(const std::string& relId, int docPrId,
                                         const std::string& name, int64_t cx, int64_t cy) {
  std::string xml;
  xml += "<w:p><w:pPr><w:jc w:val=\"center\"/><w:spacing w:before=\"100\" w:after=\"100\"/></w:pPr>"
         "<w:r><w:drawing>"
         "<wp:inline distT=\"0\" distB=\"0\" distL=\"0\" distR=\"0\" "
         "xmlns:wp=\"http://schemas.openxmlformats.org/drawingml/2006/wordprocessingDrawing\">"
         "<wp:extent cx=\"" + std::to_string(cx) + "\" cy=\"" + std::to_string(cy) + "\"/>"
         "<wp:effectExtent l=\"0\" t=\"0\" r=\"0\" b=\"0\"/>"
         "<wp:docPr id=\"" + std::to_string(docPrId) + "\" name=\"" + ooxml::xmlEscape(name) + "\"/>"
         "<wp:cNvGraphicFramePr>"
         "<a:graphicFrameLocks xmlns:a=\"http://schemas.openxmlformats.org/drawingml/2006/main\" noChangeAspect=\"1\"/>"
         "</wp:cNvGraphicFramePr>"
         "<a:graphic xmlns:a=\"http://schemas.openxmlformats.org/drawingml/2006/main\">"
         "<a:graphicData uri=\"http://schemas.openxmlformats.org/drawingml/2006/picture\">"
         "<pic:pic xmlns:pic=\"http://schemas.openxmlformats.org/drawingml/2006/picture\">"
         "<pic:nvPicPr>"
         "<pic:cNvPr id=\"" + std::to_string(docPrId) + "\" name=\"" + ooxml::xmlEscape(name) + "\"/>"
         "<pic:cNvPicPr/>"
         "</pic:nvPicPr>"
         "<pic:blipFill>"
         "<a:blip r:embed=\"" + relId + "\" xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\"/>"
         "<a:stretch><a:fillRect/></a:stretch>"
         "</pic:blipFill>"
         "<pic:spPr>"
         "<a:xfrm><a:off x=\"0\" y=\"0\"/><a:ext cx=\"" + std::to_string(cx) + "\" cy=\"" + std::to_string(cy) + "\"/></a:xfrm>"
         "<a:prstGeom prst=\"rect\"><a:avLst/></a:prstGeom>"
         "</pic:spPr>"
         "</pic:pic>"
         "</a:graphicData>"
         "</a:graphic>"
         "</wp:inline>"
         "</w:drawing></w:r></w:p>";
  return xml;
}

std::string buildInlineChartParagraphXml(const std::string& relId, int docPrId,
                                         const std::string& name, int64_t cx, int64_t cy) {
  std::string xml;
  xml += "<w:p><w:pPr><w:jc w:val=\"center\"/><w:spacing w:before=\"120\" w:after=\"120\"/></w:pPr>"
         "<w:r><w:drawing>"
         "<wp:inline distT=\"0\" distB=\"0\" distL=\"0\" distR=\"0\" "
         "xmlns:wp=\"http://schemas.openxmlformats.org/drawingml/2006/wordprocessingDrawing\">"
         "<wp:extent cx=\"" + std::to_string(cx) + "\" cy=\"" + std::to_string(cy) + "\"/>"
         "<wp:effectExtent l=\"0\" t=\"0\" r=\"0\" b=\"0\"/>"
         "<wp:docPr id=\"" + std::to_string(docPrId) + "\" name=\"" + ooxml::xmlEscape(name) + "\"/>"
         "<wp:cNvGraphicFramePr/>"
         "<a:graphic xmlns:a=\"http://schemas.openxmlformats.org/drawingml/2006/main\">"
         "<a:graphicData uri=\"http://schemas.openxmlformats.org/drawingml/2006/chart\">"
         "<c:chart xmlns:c=\"http://schemas.openxmlformats.org/drawingml/2006/chart\" "
         "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\" "
         "r:id=\"" + relId + "\"/>"
         "</a:graphicData>"
         "</a:graphic>"
         "</wp:inline>"
         "</w:drawing></w:r></w:p>";
  return xml;
}

// Builds the embedded Excel workbook (.xlsx bytes) backing a native editable Word chart.
std::string buildChartWorkbookBytes(const DocChart& ch) {
  const size_t nCats = ch.categories.size();
  const size_t nSer = ch.series.size();
  std::vector<std::vector<std::string>> grid(nCats + 1, std::vector<std::string>(nSer + 1));
  grid[0][0] = "类别";
  for (size_t s = 0; s < nSer; ++s) {
    grid[0][s + 1] = ch.series[s].name.empty() ? ("系列" + std::to_string(s + 1)) : ch.series[s].name;
  }
  for (size_t i = 0; i < nCats; ++i) {
    grid[i + 1][0] = ch.categories[i];
    for (size_t s = 0; s < nSer; ++s) {
      double v = (i < ch.series[s].values.size()) ? ch.series[s].values[i] : 0.0;
      grid[i + 1][s + 1] = fmtDouble(v);
    }
  }
  XlsxOptions opt;
  opt.smartTypes = true;
  opt.visualStyle = false;
  return buildXlsxBytes(grid, "Sheet1", nullptr, nullptr, opt, nullptr);
}

// Builds standard ECMA-376 DrawingML Chart XML (word/charts/chartN.xml) linked to an
// embedded .xlsx workbook (rId1).
std::string buildChartXml(const DocChart& ch) {
  const size_t nCats = ch.categories.size();
  const size_t nSer = ch.series.size();
  const std::string catRange = "Sheet1!$A$2:$A$" + std::to_string(nCats + 1);

  std::string xml;
  xml += "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
         "<c:chartSpace xmlns:c=\"http://schemas.openxmlformats.org/drawingml/2006/chart\" "
         "xmlns:a=\"http://schemas.openxmlformats.org/drawingml/2006/main\" "
         "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
         "<c:lang val=\"zh-CN\"/>"
         "<c:roundedCorners val=\"0\"/>"
         "<c:chart>";

  if (!ch.title.empty()) {
    xml += "<c:title><c:tx><c:rich><a:bodyPr/><a:lstStyle/><a:p>"
           "<a:pPr><a:defRPr sz=\"1200\" b=\"1\">"
           "<a:latin typeface=\"Calibri\"/><a:ea typeface=\"Microsoft YaHei\"/>"
           "</a:defRPr></a:pPr>"
           "<a:r><a:rPr lang=\"zh-CN\" sz=\"1200\" b=\"1\"/>"
           "<a:t>" + ooxml::xmlEscape(ch.title) + "</a:t></a:r>"
           "</a:p></c:rich></c:tx><c:overlay val=\"0\"/></c:title>";
  }
  xml += "<c:autoTitleDeleted val=\"" + std::string(ch.title.empty() ? "1" : "0") + "\"/>";
  xml += "<c:plotArea><c:layout/>";

  auto emitSeries = [&](size_t sIdx, bool isPie) {
    const ChartSeries& ser = ch.series[sIdx];
    const std::string col = ooxml::colName((int)(sIdx + 1));
    const std::string nameRef = "Sheet1!$" + col + "$1";
    const std::string valRef = "Sheet1!$" + col + "$2:$" + col + "$" + std::to_string(nCats + 1);
    const std::string sName = ser.name.empty() ? ("系列" + std::to_string(sIdx + 1)) : ser.name;
    const std::string hex = sanitizeHexColor(ser.hexColor, sIdx);

    xml += "<c:ser><c:idx val=\"" + std::to_string(sIdx) + "\"/><c:order val=\"" +
           std::to_string(sIdx) + "\"/>";
    xml += "<c:tx><c:strRef><c:f>" + nameRef + "</c:f>"
           "<c:strCache><c:ptCount val=\"1\"/><c:pt idx=\"0\"><c:v>" +
           ooxml::xmlEscape(sName) + "</c:v></c:pt></c:strCache></c:strRef></c:tx>";

    if (!isPie) {
      if (ch.type == ChartType::Line) {
        xml += "<c:spPr><a:ln w=\"25400\"><a:solidFill><a:srgbClr val=\"" + hex +
               "\"/></a:solidFill></a:ln></c:spPr>"
               "<c:marker><c:symbol val=\"circle\"/><c:size val=\"5\"/></c:marker>";
      } else {
        xml += "<c:spPr><a:solidFill><a:srgbClr val=\"" + hex + "\"/></a:solidFill></c:spPr>";
      }
    }

    // Categories
    xml += "<c:cat><c:strRef><c:f>" + catRange + "</c:f><c:strCache><c:ptCount val=\"" +
           std::to_string(nCats) + "\"/>";
    for (size_t i = 0; i < nCats; ++i) {
      xml += "<c:pt idx=\"" + std::to_string(i) + "\"><c:v>" +
             ooxml::xmlEscape(ch.categories[i]) + "</c:v></c:pt>";
    }
    xml += "</c:strCache></c:strRef></c:cat>";

    // Values
    xml += "<c:val><c:numRef><c:f>" + valRef + "</c:f><c:numCache><c:formatCode>General</c:formatCode>"
           "<c:ptCount val=\"" + std::to_string(nCats) + "\"/>";
    for (size_t i = 0; i < nCats; ++i) {
      double v = (i < ser.values.size()) ? ser.values[i] : 0.0;
      xml += "<c:pt idx=\"" + std::to_string(i) + "\"><c:v>" + fmtDouble(v) + "</c:v></c:pt>";
    }
    xml += "</c:numCache></c:numRef></c:val>";

    if (ch.type == ChartType::Line) {
      xml += "<c:smooth val=\"0\"/>";
    }
    xml += "</c:ser>";
  };

  if (ch.type == ChartType::Pie) {
    xml += "<c:pieChart><c:varyColors val=\"1\"/>";
    if (nSer > 0) emitSeries(0, true);
    xml += "<c:dLbls><c:showLegendKey val=\"0\"/><c:showVal val=\"0\"/>"
           "<c:showCatName val=\"1\"/><c:showSerName val=\"0\"/><c:showPercent val=\"1\"/>"
           "<c:showBubbleSize val=\"0\"/></c:dLbls>";
    xml += "</c:pieChart>";
  } else if (ch.type == ChartType::Line) {
    xml += "<c:lineChart><c:grouping val=\"standard\"/><c:varyColors val=\"0\"/>";
    for (size_t s = 0; s < nSer; ++s) emitSeries(s, false);
    xml += "<c:dLbls><c:showLegendKey val=\"0\"/><c:showVal val=\"0\"/>"
           "<c:showCatName val=\"0\"/><c:showSerName val=\"0\"/><c:showPercent val=\"0\"/>"
           "<c:showBubbleSize val=\"0\"/></c:dLbls>";
    xml += "<c:axId val=\"1001\"/><c:axId val=\"1002\"/></c:lineChart>";
  } else {
    const char* dir = (ch.type == ChartType::BarHoriz) ? "bar" : "col";
    const bool stacked = (ch.type == ChartType::BarStacked);
    xml += std::string("<c:barChart><c:barDir val=\"") + dir +
           "\"/><c:grouping val=\"" + (stacked ? "stacked" : "clustered") +
           "\"/><c:varyColors val=\"0\"/>";
    for (size_t s = 0; s < nSer; ++s) emitSeries(s, false);
    xml += "<c:dLbls><c:showLegendKey val=\"0\"/><c:showVal val=\"1\"/>"
           "<c:showCatName val=\"0\"/><c:showSerName val=\"0\"/><c:showPercent val=\"0\"/>"
           "<c:showBubbleSize val=\"0\"/></c:dLbls>"
           "<c:gapWidth val=\"120\"/>";
    if (stacked) xml += "<c:overlap val=\"100\"/>";
    xml += "<c:axId val=\"1001\"/><c:axId val=\"1002\"/></c:barChart>";
  }

  if (ch.type != ChartType::Pie) {
    const char* catPos = (ch.type == ChartType::BarHoriz) ? "l" : "b";
    const char* valPos = (ch.type == ChartType::BarHoriz) ? "b" : "l";
    xml += "<c:catAx><c:axId val=\"1001\"/><c:scaling><c:orientation val=\"minMax\"/></c:scaling>"
           "<c:delete val=\"0\"/><c:axPos val=\"" + std::string(catPos) + "\"/>"
           "<c:majorTickMark val=\"out\"/><c:minorTickMark val=\"none\"/>"
           "<c:tickLblPos val=\"nextTo\"/><c:crossAx val=\"1002\"/>"
           "<c:crosses val=\"autoZero\"/><c:auto val=\"1\"/><c:lblAlgn val=\"ctr\"/>"
           "<c:lblOffset val=\"100\"/></c:catAx>";
    xml += "<c:valAx><c:axId val=\"1002\"/><c:scaling><c:orientation val=\"minMax\"/></c:scaling>"
           "<c:delete val=\"0\"/><c:axPos val=\"" + std::string(valPos) + "\"/>"
           "<c:majorGridlines/><c:numFmt formatCode=\"General\" sourceLinked=\"1\"/>"
           "<c:majorTickMark val=\"out\"/><c:minorTickMark val=\"none\"/>"
           "<c:tickLblPos val=\"nextTo\"/><c:crossAx val=\"1001\"/>"
           "<c:crosses val=\"autoZero\"/><c:crossBetween val=\"between\"/></c:valAx>";
  }

  xml += "</c:plotArea>";
  if (nSer > 1 || ch.type == ChartType::Pie) {
    xml += "<c:legend><c:legendPos val=\"b\"/><c:overlay val=\"0\"/></c:legend>";
  }
  xml += "<c:plotVisOnly val=\"1\"/><c:dispBlanksAs val=\"gap\"/></c:chart>"
         "<c:externalData r:id=\"rId1\"><c:autoUpdate val=\"0\"/></c:externalData>"
         "</c:chartSpace>";
  return xml;
}

// ---------------------------------------------------------------------------
// Recursive-descent LaTeX -> Word Office Math Markup Language (OMML) converter
// Produces native editable Word equations (<m:oMathPara><m:oMath>...</m:oMath></m:oMathPara>).
// ---------------------------------------------------------------------------
std::string ommlRun(const std::string& text, bool plainText = false) {
  if (text.empty()) return {};
  std::string xml = "<m:r>";
  if (plainText) xml += "<m:rPr><m:nor/></m:rPr>";
  xml += "<w:rPr><w:rFonts w:ascii=\"Cambria Math\" w:hAnsi=\"Cambria Math\"/></w:rPr>"
         "<m:t xml:space=\"preserve\">" + ooxml::xmlEscape(text) + "</m:t></m:r>";
  return xml;
}

std::string mapLatexSymbol(const std::string& cmd) {
  static const std::pair<const char*, const char*> kSyms[] = {
      {"alpha", "\xCE\xB1"}, {"beta", "\xCE\xB2"}, {"gamma", "\xCE\xB3"},
      {"delta", "\xCE\xB4"}, {"epsilon", "\xCE\xB5"}, {"varepsilon", "\xCE\xB5"},
      {"zeta", "\xCE\xB6"}, {"eta", "\xCE\xB7"}, {"theta", "\xCE\xB8"},
      {"vartheta", "\xCF\x91"}, {"iota", "\xCE\xB9"}, {"kappa", "\xCE\xBA"},
      {"lambda", "\xCE\xBB"}, {"mu", "\xCE\xBC"}, {"nu", "\xCE\xBD"},
      {"xi", "\xCE\xBE"}, {"pi", "\xCF\x80"}, {"varpi", "\xCF\x96"},
      {"rho", "\xCF\x81"}, {"varrho", "\xCF\xB1"}, {"sigma", "\xCF\x83"},
      {"varsigma", "\xCF\x82"}, {"tau", "\xCF\x84"}, {"upsilon", "\xCF\x85"},
      {"phi", "\xCF\x86"}, {"varphi", "\xCF\x86"}, {"chi", "\xCF\x87"},
      {"psi", "\xCF\x88"}, {"omega", "\xCF\x89"},
      {"Gamma", "\xCE\x93"}, {"Delta", "\xCE\x94"}, {"Theta", "\xCE\x98"},
      {"Lambda", "\xCE\x9B"}, {"Xi", "\xCE\x9E"}, {"Pi", "\xCE\xA0"},
      {"Sigma", "\xCE\xA3"}, {"Upsilon", "\xCE\xA5"}, {"Phi", "\xCE\xA6"},
      {"Psi", "\xCE\xA8"}, {"Omega", "\xCE\xA9"},
      {"pm", "\xC2\xB1"}, {"mp", "\xE2\x88\x93"}, {"times", "\xC3\x97"},
      {"div", "\xC3\xB7"}, {"cdot", "\xC2\xB7"}, {"ast", "\xE2\x88\x97"},
      {"star", "\xE2\x8B\x86"}, {"circ", "\xE2\x88\x98"}, {"bullet", "\xE2\x80\xA2"},
      {"oplus", "\xE2\x8A\x95"}, {"otimes", "\xE2\x8A\x97"},
      {"leq", "\xE2\x89\xA4"}, {"le", "\xE2\x89\xA4"}, {"leqslant", "\xE2\x89\xA4"},
      {"geq", "\xE2\x89\xA5"}, {"ge", "\xE2\x89\xA5"}, {"geqslant", "\xE2\x89\xA5"},
      {"neq", "\xE2\x89\xA0"}, {"ne", "\xE2\x89\xA0"}, {"not", "\xC2\xAC"},
      {"approx", "\xE2\x89\x88"}, {"equiv", "\xE2\x89\xA1"}, {"sim", "\xE2\x88\xBC"},
      {"simeq", "\xE2\x89\x83"}, {"cong", "\xE2\x89\x85"}, {"propto", "\xE2\x88\x9D"},
      {"ll", "\xE2\x89\xAA"}, {"gg", "\xE2\x89\xAB"},
      {"infty", "\xE2\x88\x9E"}, {"partial", "\xE2\x88\x82"}, {"nabla", "\xE2\x88\x87"},
      {"forall", "\xE2\x88\x80"}, {"exists", "\xE2\x88\x83"}, {"neg", "\xC2\xAC"},
      {"in", "\xE2\x88\x88"}, {"notin", "\xE2\x88\x89"}, {"ni", "\xE2\x88\x8B"},
      {"subset", "\xE2\x8A\x82"}, {"subseteq", "\xE2\x8A\x86"},
      {"supset", "\xE2\x8A\x83"}, {"supseteq", "\xE2\x8A\x87"},
      {"cup", "\xE2\x88\xAA"}, {"cap", "\xE2\x88\xA9"}, {"setminus", "\xE2\x88\x96"},
      {"emptyset", "\xE2\x88\x85"}, {"varnothing", "\xE2\x88\x85"},
      {"to", "\xE2\x86\x92"}, {"rightarrow", "\xE2\x86\x92"}, {"longrightarrow", "\xE2\x86\x92"},
      {"leftarrow", "\xE2\x86\x90"}, {"longleftarrow", "\xE2\x86\x90"},
      {"leftrightarrow", "\xE2\x86\x94"}, {"iff", "\xE2\x87\x94"},
      {"Rightarrow", "\xE2\x87\x92"}, {"implies", "\xE2\x87\x92"},
      {"Leftarrow", "\xE2\x87\x90"},
      {"Leftrightarrow", "\xE2\x87\x94"}, {"mapsto", "\xE2\x86\xA6"},
      {"ldots", "\xE2\x80\xA6"}, {"cdots", "\xE2\x8B\xAF"}, {"dots", "\xE2\x80\xA6"},
      {"vdots", "\xE2\x8B\xAE"}, {"ddots", "\xE2\x8B\xB1"},
      {"angle", "\xE2\x88\xA0"}, {"perp", "\xE2\x8A\xA5"}, {"parallel", "\xE2\x88\xA5"},
      {"therefore", "\xE2\x88\xB4"}, {"because", "\xE2\x88\xB5"},
      {"prime", "\xE2\x80\xB2"}, {"degree", "\xC2\xB0"},
      {"langle", "\xE2\x9F\xA8"}, {"rangle", "\xE2\x9F\xA9"},
      {"lfloor", "\xE2\x8C\x8A"}, {"rfloor", "\xE2\x8C\x8B"},
      {"lceil", "\xE2\x8C\x88"}, {"rceil", "\xE2\x8C\x89"},
      {"vert", "|"}, {"Vert", "\xE2\x80\x96"}, {"|", "\xE2\x80\x96"},
      {"{", "{"}, {"}", "}"}, {"%", "%"}, {"&", "&"}, {"_", "_"}, {",", " "},
      {";", " "}, {":", " "}, {" ", " "}, {"quad", "  "}, {"qquad", "    "},
  };
  for (const auto& kv : kSyms) {
    if (cmd == kv.first) return kv.second;
  }
  return {};
}

class LatexToOmmlParser {
 public:
  explicit LatexToOmmlParser(const std::string& src) : s_(src) {}

  std::string parseSequence(int depth = 0, const std::string& stopCmd = "") {
    if (depth > 24) return {};
    std::string out;
    while (pos_ < s_.size()) {
      skipWs();
      if (pos_ >= s_.size()) break;
      if (s_[pos_] == '}' || s_[pos_] == ']') break;
      if (!stopCmd.empty() && s_[pos_] == '\\') {
        const size_t saved = pos_;
        const std::string cmd = readCommand();
        if (cmd == stopCmd) return out;
        pos_ = saved;
      }
      if (s_[pos_] == '&') break;
      if (pos_ + 1 < s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == '\\') break;

      std::string atom = parseAtom(depth + 1);
      if (atom.empty()) continue;

      std::string subXml, supXml;
      for (int k = 0; k < 2; ++k) {
        skipWs();
        if (pos_ < s_.size() && s_[pos_] == '_' && subXml.empty()) {
          ++pos_;
          subXml = parseArgOrAtom(depth + 1);
        } else if (pos_ < s_.size() && s_[pos_] == '^' && supXml.empty()) {
          ++pos_;
          supXml = parseArgOrAtom(depth + 1);
        } else {
          break;
        }
      }
      if (!subXml.empty() && !supXml.empty()) {
        out += "<m:sSubSup><m:e>" + atom + "</m:e><m:sub>" + subXml + "</m:sub><m:sup>" +
               supXml + "</m:sup></m:sSubSup>";
      } else if (!supXml.empty()) {
        out += "<m:sSup><m:e>" + atom + "</m:e><m:sup>" + supXml + "</m:sup></m:sSup>";
      } else if (!subXml.empty()) {
        out += "<m:sSub><m:e>" + atom + "</m:e><m:sub>" + subXml + "</m:sub></m:sSub>";
      } else {
        out += atom;
      }
    }
    return out;
  }

 private:
  void skipWs() {
    while (pos_ < s_.size() && static_cast<unsigned char>(s_[pos_]) <= ' ') ++pos_;
  }

  std::string readCommand() {
    if (pos_ >= s_.size() || s_[pos_] != '\\') return {};
    ++pos_;
    if (pos_ >= s_.size()) return {};
    if (!std::isalpha(static_cast<unsigned char>(s_[pos_]))) {
      return std::string(1, s_[pos_++]);
    }
    const size_t start = pos_;
    while (pos_ < s_.size() && std::isalpha(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    return s_.substr(start, pos_ - start);
  }

  std::string readBracedRaw() {
    skipWs();
    if (pos_ >= s_.size() || s_[pos_] != '{') return {};
    ++pos_;
    int depth = 1;
    const size_t start = pos_;
    while (pos_ < s_.size() && depth > 0) {
      if (s_[pos_] == '\\' && pos_ + 1 < s_.size()) {
        pos_ += 2;
        continue;
      }
      if (s_[pos_] == '{') ++depth;
      else if (s_[pos_] == '}') --depth;
      ++pos_;
    }
    const size_t end = (depth == 0 && pos_ > start) ? (pos_ - 1) : pos_;
    return s_.substr(start, end - start);
  }

  std::string parseArgOrAtom(int depth) {
    skipWs();
    if (pos_ >= s_.size()) return {};
    if (s_[pos_] == '{') {
      ++pos_;
      std::string inner = parseSequence(depth + 1);
      if (pos_ < s_.size() && s_[pos_] == '}') ++pos_;
      return inner;
    }
    return parseAtom(depth + 1);
  }

  std::string parseAtom(int depth) {
    skipWs();
    if (pos_ >= s_.size() || depth > 24) return {};
    const char ch = s_[pos_];
    if (ch == '{') {
      ++pos_;
      std::string inner = parseSequence(depth + 1);
      if (pos_ < s_.size() && s_[pos_] == '}') ++pos_;
      return inner;
    }
    if (ch == '\\') {
      const std::string cmd = readCommand();
      if (cmd == "frac" || cmd == "dfrac" || cmd == "tfrac" || cmd == "cfrac") {
        const std::string num = parseArgOrAtom(depth + 1);
        const std::string den = parseArgOrAtom(depth + 1);
        return "<m:f><m:num>" + num + "</m:num><m:den>" + den + "</m:den></m:f>";
      }
      if (cmd == "binom" || cmd == "dbinom" || cmd == "tbinom") {
        const std::string num = parseArgOrAtom(depth + 1);
        const std::string den = parseArgOrAtom(depth + 1);
        return "<m:d><m:dPr><m:begChr m:val=\"(\"/><m:endChr m:val=\")\"/></m:dPr><m:e>"
               "<m:f><m:fPr><m:type m:val=\"noBar\"/></m:fPr><m:num>" +
               num + "</m:num><m:den>" + den + "</m:den></m:f></m:e></m:d>";
      }
      if (cmd == "sqrt") {
        skipWs();
        std::string degXml;
        if (pos_ < s_.size() && s_[pos_] == '[') {
          ++pos_;
          degXml = parseSequence(depth + 1);
          if (pos_ < s_.size() && s_[pos_] == ']') ++pos_;
        }
        const std::string body = parseArgOrAtom(depth + 1);
        if (degXml.empty()) {
          return "<m:rad><m:radPr><m:degHide m:val=\"1\"/></m:radPr><m:deg/><m:e>" + body +
                 "</m:e></m:rad>";
        }
        return "<m:rad><m:deg>" + degXml + "</m:deg><m:e>" + body + "</m:e></m:rad>";
      }
      if (cmd == "sum" || cmd == "prod" || cmd == "int" || cmd == "iint" || cmd == "oint" ||
          cmd == "bigcup" || cmd == "bigcap") {
        std::string sym = "\xE2\x88\x91";
        if (cmd == "prod") sym = "\xE2\x88\x8F";
        else if (cmd == "int") sym = "\xE2\x88\xAB";
        else if (cmd == "iint") sym = "\xE2\x88\xAC";
        else if (cmd == "oint") sym = "\xE2\x88\xAE";
        else if (cmd == "bigcup") sym = "\xE2\x8B\x83";
        else if (cmd == "bigcap") sym = "\xE2\x8B\x82";
        std::string subXml, supXml;
        for (int k = 0; k < 2; ++k) {
          skipWs();
          if (pos_ < s_.size() && s_[pos_] == '_' && subXml.empty()) {
            ++pos_;
            subXml = parseArgOrAtom(depth + 1);
          } else if (pos_ < s_.size() && s_[pos_] == '^' && supXml.empty()) {
            ++pos_;
            supXml = parseArgOrAtom(depth + 1);
          } else {
            break;
          }
        }
        return "<m:nary><m:naryPr><m:chr m:val=\"" + ooxml::xmlEscape(sym) + "\"/>" +
               (subXml.empty() ? "<m:subHide m:val=\"1\"/>" : "") +
               (supXml.empty() ? "<m:supHide m:val=\"1\"/>" : "") +
               "</m:naryPr><m:sub>" + subXml + "</m:sub><m:sup>" + supXml +
               "</m:sup><m:e/></m:nary>";
      }
      if (cmd == "left") {
        skipWs();
        std::string openDelim = "(";
        if (pos_ < s_.size()) {
          if (s_[pos_] == '\\') openDelim = readCommand();
          else openDelim = std::string(1, s_[pos_++]);
        }
        if (openDelim == ".") openDelim.clear();
        const std::string inner = parseSequence(depth + 1, "right");
        skipWs();
        std::string closeDelim = ")";
        if (pos_ < s_.size()) {
          if (s_[pos_] == '\\') closeDelim = readCommand();
          else closeDelim = std::string(1, s_[pos_++]);
        }
        if (closeDelim == ".") closeDelim.clear();
        return "<m:d><m:dPr><m:begChr m:val=\"" + ooxml::xmlEscape(openDelim) +
               "\"/><m:endChr m:val=\"" + ooxml::xmlEscape(closeDelim) +
               "\"/></m:dPr><m:e>" + inner + "</m:e></m:d>";
      }
      if (cmd == "right" || cmd == "limits" || cmd == "nolimits" || cmd == "displaystyle" ||
          cmd == "textstyle" || cmd == "scriptstyle" || cmd == "big" || cmd == "Big" ||
          cmd == "bigg" || cmd == "Bigg" || cmd == "!" || cmd == "hspace" || cmd == "vspace") {
        if (cmd == "hspace" || cmd == "vspace") (void)readBracedRaw();
        return {};
      }
      if (cmd == "text" || cmd == "mathrm" || cmd == "textrm" || cmd == "operatorname" ||
          cmd == "mbox") {
        const std::string raw = readBracedRaw();
        return ommlRun(raw, true);
      }
      if (cmd == "mathbb") {
        const std::string raw = readBracedRaw();
        if (raw == "R") return ommlRun("\xE2\x84\x9D", true);
        if (raw == "N") return ommlRun("\xE2\x84\x95", true);
        if (raw == "Z") return ommlRun("\xE2\x84\xA4", true);
        if (raw == "Q") return ommlRun("\xE2\x84\x9A", true);
        if (raw == "C") return ommlRun("\xE2\x84\x82", true);
        if (raw == "E") return ommlRun("\xF0\x9D\x94\xBC", true);
        if (raw == "P") return ommlRun("\xE2\x84\x99", true);
        return ommlRun(raw, true);
      }
      if (cmd == "mathbf" || cmd == "boldsymbol" || cmd == "mathcal" ||
          cmd == "mathit" || cmd == "mathsf" || cmd == "bm" || cmd == "bf") {
        return parseArgOrAtom(depth + 1);
      }
      if (cmd == "hat" || cmd == "widehat" || cmd == "bar" || cmd == "vec" ||
          cmd == "overrightarrow" || cmd == "tilde" || cmd == "widetilde" || cmd == "dot" ||
          cmd == "ddot" || cmd == "overline" || cmd == "underline") {
        const std::string body = parseArgOrAtom(depth + 1);
        if (cmd == "bar" || cmd == "overline") {
          return "<m:bar><m:barPr><m:pos m:val=\"top\"/></m:barPr><m:e>" + body + "</m:e></m:bar>";
        }
        if (cmd == "underline") {
          return "<m:bar><m:barPr><m:pos m:val=\"bot\"/></m:barPr><m:e>" + body + "</m:e></m:bar>";
        }
        std::string acc = "\xCC\x82";
        if (cmd == "vec" || cmd == "overrightarrow") acc = "\xE2\x83\x97";
        else if (cmd == "tilde" || cmd == "widetilde") acc = "\xCC\x83";
        else if (cmd == "dot") acc = "\xCC\x87";
        else if (cmd == "ddot") acc = "\xCC\x88";
        return "<m:acc><m:accPr><m:chr m:val=\"" + acc + "\"/></m:accPr><m:e>" + body +
               "</m:e></m:acc>";
      }
      if (cmd == "tag") {
        const std::string raw = readBracedRaw();
        return ommlRun("  (" + raw + ")", true);
      }
      if (cmd == "begin") {
        const std::string env = readBracedRaw();
        if (env == "array") (void)readBracedRaw();
        std::vector<std::vector<std::string>> rows;
        std::vector<std::string> curRow;
        while (pos_ < s_.size()) {
          curRow.push_back(parseSequence(depth + 1, "end"));
          skipWs();
          if (pos_ < s_.size() && s_[pos_] == '&') {
            ++pos_;
            continue;
          }
          if (pos_ + 1 < s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == '\\') {
            pos_ += 2;
            rows.push_back(std::move(curRow));
            curRow.clear();
            continue;
          }
          (void)readBracedRaw();
          if (!curRow.empty()) rows.push_back(std::move(curRow));
          break;
        }
        if (rows.empty()) return {};
        size_t maxCols = 1;
        for (const auto& r : rows) maxCols = std::max(maxCols, r.size());
        std::string mXml = "<m:m><m:mPr><m:mcs><m:mc><m:mcPr><m:count m:val=\"" +
                           std::to_string(maxCols) +
                           "\"/><m:mcJc m:val=\"center\"/></m:mcPr></m:mc></m:mcs></m:mPr>";
        for (const auto& r : rows) {
          mXml += "<m:mr>";
          for (size_t c = 0; c < maxCols; ++c) {
            mXml += "<m:e>" + (c < r.size() ? r[c] : std::string()) + "</m:e>";
          }
          mXml += "</m:mr>";
        }
        mXml += "</m:m>";
        if (env == "pmatrix") {
          return "<m:d><m:dPr><m:begChr m:val=\"(\"/><m:endChr m:val=\")\"/></m:dPr><m:e>" +
                 mXml + "</m:e></m:d>";
        }
        if (env == "bmatrix") {
          return "<m:d><m:dPr><m:begChr m:val=\"[\"/><m:endChr m:val=\"]\"/></m:dPr><m:e>" +
                 mXml + "</m:e></m:d>";
        }
        if (env == "cases") {
          return "<m:d><m:dPr><m:begChr m:val=\"{\"/><m:endChr m:val=\"\"/></m:dPr><m:e>" +
                 mXml + "</m:e></m:d>";
        }
        if (env == "vmatrix") {
          return "<m:d><m:dPr><m:begChr m:val=\"|\"/><m:endChr m:val=\"|\"/></m:dPr><m:e>" +
                 mXml + "</m:e></m:d>";
        }
        if (env == "Vmatrix") {
          return "<m:d><m:dPr><m:begChr m:val=\"\xE2\x80\x96\"/><m:endChr m:val=\"\xE2\x80\x96\"/></m:dPr><m:e>" +
                 mXml + "</m:e></m:d>";
        }
        if (env == "Bmatrix") {
          return "<m:d><m:dPr><m:begChr m:val=\"{\"/><m:endChr m:val=\"}\"/></m:dPr><m:e>" +
                 mXml + "</m:e></m:d>";
        }
        return mXml;
      }
      const std::string sym = mapLatexSymbol(cmd);
      if (!sym.empty()) return ommlRun(sym);
      return ommlRun(cmd, true);
    }

    if (std::isdigit(static_cast<unsigned char>(ch))) {
      const size_t start = pos_;
      while (pos_ < s_.size() &&
             (std::isdigit(static_cast<unsigned char>(s_[pos_])) || s_[pos_] == '.')) {
        ++pos_;
      }
      return ommlRun(s_.substr(start, pos_ - start));
    }
    const size_t start = pos_;
    const unsigned char b0 = static_cast<unsigned char>(s_[pos_]);
    if (b0 < 0x80) ++pos_;
    else if ((b0 & 0xE0) == 0xC0 && pos_ + 1 < s_.size()) pos_ += 2;
    else if ((b0 & 0xF0) == 0xE0 && pos_ + 2 < s_.size()) pos_ += 3;
    else if ((b0 & 0xF8) == 0xF0 && pos_ + 3 < s_.size()) pos_ += 4;
    else ++pos_;
    return ommlRun(s_.substr(start, pos_ - start));
  }

  const std::string& s_;
  size_t pos_ = 0;
};

std::string stripOuterFormulaDelimiters(std::string s) {
  auto trim = [](std::string& x) {
    size_t a = 0, b = x.size();
    while (a < b && static_cast<unsigned char>(x[a]) <= ' ') ++a;
    while (b > a && static_cast<unsigned char>(x[b - 1]) <= ' ') --b;
    x = x.substr(a, b - a);
  };
  trim(s);
  if (s.size() >= 4 && s.compare(0, 2, "$$") == 0 && s.compare(s.size() - 2, 2, "$$") == 0) {
    s = s.substr(2, s.size() - 4);
    trim(s);
  } else if (s.size() >= 4 && s.compare(0, 2, "\\[") == 0 &&
             s.compare(s.size() - 2, 2, "\\]") == 0) {
    s = s.substr(2, s.size() - 4);
    trim(s);
  } else if (s.size() >= 2 && s.front() == '$' && s.back() == '$') {
    s = s.substr(1, s.size() - 2);
    trim(s);
  } else if (s.size() >= 2 && s.front() == '[' && s.back() == ']') {
    s = s.substr(1, s.size() - 2);
    trim(s);
  }
  return s;
}

std::string buildInlineOmmlXml(const std::string& rawLatex) {
  const std::string cleaned = stripOuterFormulaDelimiters(ooxml::sanitizeXmlText(rawLatex));
  if (cleaned.empty()) return {};
  LatexToOmmlParser parser(cleaned);
  std::string body = parser.parseSequence();
  if (body.empty()) body = ommlRun(cleaned, true);
  return "<m:oMath xmlns:m=\"http://schemas.openxmlformats.org/officeDocument/2006/math\">" + body +
         "</m:oMath>";
}

std::string buildOmmlFormulaParagraphXml(const std::string& rawLatex, bool display) {
  const std::string cleaned = stripOuterFormulaDelimiters(ooxml::sanitizeXmlText(rawLatex));
  if (cleaned.empty()) return {};
  LatexToOmmlParser parser(cleaned);
  std::string body = parser.parseSequence();
  if (body.empty()) body = ommlRun(cleaned, true);

  std::string xml = "<w:p><w:pPr>";
  if (display) {
    xml += "<w:jc w:val=\"center\"/><w:spacing w:before=\"100\" w:after=\"100\"/>";
  } else {
    xml += "<w:spacing w:before=\"40\" w:after=\"40\"/>";
  }
  xml += "</w:pPr>";
  if (display) {
    xml += "<m:oMathPara xmlns:m=\"http://schemas.openxmlformats.org/officeDocument/2006/math\">"
           "<m:oMath>" + body + "</m:oMath></m:oMathPara>";
  } else {
    xml += "<m:oMath xmlns:m=\"http://schemas.openxmlformats.org/officeDocument/2006/math\">" +
           body + "</m:oMath>";
  }
  xml += "</w:p>";
  return xml;
}

std::string sanitizeOptHex6(const std::string& raw) {
  std::string out;
  for (char c : raw) {
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F')) out.push_back(c);
    else if (c >= 'a' && c <= 'f') out.push_back(static_cast<char>(c - 'a' + 'A'));
  }
  return out.size() == 6 ? out : std::string();
}

// Serializes a rich paragraph directly as OOXML when advanced paragraph features are needed
// (inline OMML formulas, heading outline levels, keepNext/keepLines, bottom divider borders,
// custom font families, paragraph shading, native lists, TOC dot leaders, or inline sup/sub/footnotes).
std::string buildRichParagraphXml(const DocParagraph& para, bool hasRunText,
                                  const std::string& cleanParaText, double effSz, bool effBold,
                                  const std::string& docFontCjk, const std::string& docFontLatin,
                                  int printableTwips) {
  const std::string baseCjk =
      !para.fontFamilyCjk.empty() ? para.fontFamilyCjk
                                  : (!docFontCjk.empty() ? docFontCjk : std::string("Microsoft YaHei"));
  const std::string baseLatin =
      !para.fontFamilyLatin.empty() ? para.fontFamilyLatin
                                    : (!docFontLatin.empty() ? docFontLatin : std::string("Calibri"));

  std::string xml = "<w:p><w:pPr>";
  const bool keepNext = para.keepWithNext || (para.headingLevel > 0);
  if (keepNext) xml += "<w:keepNext/><w:keepLines/>";

  if (para.listStyle != ListStyle::None) {
    const int numId = static_cast<int>(para.listStyle);
    const int ilvl = std::clamp(para.listLevel, 0, 2);
    xml += "<w:numPr><w:ilvl w:val=\"" + std::to_string(ilvl) + "\"/><w:numId w:val=\"" +
           std::to_string(numId) + "\"/></w:numPr>";
  }

  const std::string bdrHex = sanitizeOptHex6(para.bottomBorderHex);
  if (!bdrHex.empty() && para.bottomBorderPt > 0.1) {
    const int szEighths = std::clamp(static_cast<int>(std::llround(para.bottomBorderPt * 8.0)), 4, 48);
    xml += "<w:pBdr><w:bottom w:val=\"single\" w:sz=\"" + std::to_string(szEighths) +
           "\" w:space=\"4\" w:color=\"" + bdrHex + "\"/></w:pBdr>";
  }

  const std::string shdHex = sanitizeOptHex6(para.fillHex);
  if (!shdHex.empty()) {
    xml += "<w:shd w:val=\"clear\" w:color=\"auto\" w:fill=\"" + shdHex + "\"/>";
  }

  const std::string cleanTocPage = ooxml::sanitizeXmlText(para.tocPageNum);
  if (!cleanTocPage.empty()) {
    const int tabPos = std::max(3600, printableTwips);
    xml += "<w:tabs><w:tab w:val=\"right\" w:leader=\"dot\" w:pos=\"" +
           std::to_string(tabPos) + "\"/></w:tabs>";
  }

  int beforeTwip = -1;
  int afterTwip = -1;
  int lineTwip = 0;
  if (para.headingLevel == 1) {
    beforeTwip = para.spaceBeforePt >= 0.0 ? static_cast<int>(std::llround(para.spaceBeforePt * 20.0)) : 200;
    afterTwip = para.spaceAfterPt >= 0.0 ? static_cast<int>(std::llround(para.spaceAfterPt * 20.0)) : 120;
  } else if (para.headingLevel == 2) {
    beforeTwip = para.spaceBeforePt >= 0.0 ? static_cast<int>(std::llround(para.spaceBeforePt * 20.0)) : 160;
    afterTwip = para.spaceAfterPt >= 0.0 ? static_cast<int>(std::llround(para.spaceAfterPt * 20.0)) : 80;
  } else if (para.headingLevel == 3) {
    beforeTwip = para.spaceBeforePt >= 0.0 ? static_cast<int>(std::llround(para.spaceBeforePt * 20.0)) : 120;
    afterTwip = para.spaceAfterPt >= 0.0 ? static_cast<int>(std::llround(para.spaceAfterPt * 20.0)) : 60;
  } else {
    if (para.spaceBeforePt >= 0.0) beforeTwip = static_cast<int>(std::llround(para.spaceBeforePt * 20.0));
    afterTwip = para.spaceAfterPt >= 0.0 ? static_cast<int>(std::llround(para.spaceAfterPt * 20.0)) : 70;
    const double mult = (para.lineSpacingMult > 0.5) ? para.lineSpacingMult : 1.25;
    lineTwip = std::clamp(static_cast<int>(std::llround(mult * 240.0)), 200, 600);
  }
  xml += "<w:spacing";
  if (beforeTwip >= 0) xml += " w:before=\"" + std::to_string(beforeTwip) + "\"";
  if (afterTwip >= 0) xml += " w:after=\"" + std::to_string(afterTwip) + "\"";
  if (lineTwip > 0) xml += " w:line=\"" + std::to_string(lineTwip) + "\" w:lineRule=\"auto\"";
  xml += "/>";

  const double charTwips = std::clamp(effSz, 8.0, 22.0) * 20.0;
  const bool hasLeft = (para.listStyle == ListStyle::None && para.leftIndentChars > 0.05);
  const bool hasFirst = (para.listStyle == ListStyle::None && para.firstLineChars > 0.05);
  const bool hasHang = (para.listStyle == ListStyle::None && para.firstLineChars < -0.05);
  if (hasLeft || hasFirst || hasHang) {
    xml += "<w:ind";
    if (hasLeft) {
      xml += " w:left=\"" + std::to_string(static_cast<int>(std::llround(para.leftIndentChars * charTwips))) +
             "\" w:leftChars=\"" + std::to_string(static_cast<int>(std::llround(para.leftIndentChars * 100.0))) + "\"";
    }
    if (hasFirst) {
      xml += " w:firstLine=\"" + std::to_string(static_cast<int>(std::llround(para.firstLineChars * charTwips))) +
             "\" w:firstLineChars=\"" + std::to_string(static_cast<int>(std::llround(para.firstLineChars * 100.0))) + "\"";
    } else if (hasHang) {
      const double hc = -para.firstLineChars;
      xml += " w:hanging=\"" + std::to_string(static_cast<int>(std::llround(hc * charTwips))) +
             "\" w:hangingChars=\"" + std::to_string(static_cast<int>(std::llround(hc * 100.0))) + "\"";
    }
    xml += "/>";
  }

  const char* jcVal = "left";
  if (para.align == CellAlign::Center) jcVal = "center";
  else if (para.align == CellAlign::Right) jcVal = "right";
  else if (para.justify && para.headingLevel == 0 && cleanTocPage.empty()) jcVal = "both";
  xml += std::string("<w:jc w:val=\"") + jcVal + "\"/>";

  if (para.headingLevel >= 1 && para.headingLevel <= 3) {
    xml += "<w:outlineLvl w:val=\"" + std::to_string(para.headingLevel - 1) + "\"/>";
  }
  xml += "</w:pPr>";

  auto emitRunXml = [&](const std::string& rawText, double runSz, bool runBold, bool runItalic,
                        bool runUnderline, bool runStrike, bool runSup, bool runSub,
                        const std::string& hexColor, const std::string& hlHex,
                        const std::string& runCjk, const std::string& runLatin, int fnId) {
    const double rsz = (runSz > 0.0) ? runSz : effSz;
    const int halfPt = std::clamp(static_cast<int>(std::llround(rsz * 2.0)), 12, 72);
    const std::string szStr = std::to_string(halfPt);
    const std::string cleanHex = sanitizeOptHex6(hexColor);
    const std::string cleanHl = sanitizeOptHex6(hlHex);
    const std::string effCjk = runCjk.empty() ? baseCjk : runCjk;
    const std::string effLat = runLatin.empty() ? baseLatin : runLatin;

    if (!rawText.empty()) {
      xml += "<w:r><w:rPr>"
             "<w:rFonts w:ascii=\"" + ooxml::xmlEscape(effLat) +
             "\" w:hAnsi=\"" + ooxml::xmlEscape(effLat) +
             "\" w:eastAsia=\"" + ooxml::xmlEscape(effCjk) + "\"/>";
      if (runBold) xml += "<w:b/>";
      if (runItalic) xml += "<w:i/>";
      if (runStrike) xml += "<w:strike/>";
      if (!cleanHex.empty()) xml += "<w:color w:val=\"" + cleanHex + "\"/>";
      xml += "<w:sz w:val=\"" + szStr + "\"/><w:szCs w:val=\"" + szStr + "\"/>";
      if (!cleanHl.empty()) {
        xml += "<w:shd w:val=\"clear\" w:color=\"auto\" w:fill=\"" + cleanHl + "\"/>";
      }
      if (runUnderline) xml += "<w:u w:val=\"single\"/>";
      if (runSup) xml += "<w:vertAlign w:val=\"superscript\"/>";
      else if (runSub) xml += "<w:vertAlign w:val=\"subscript\"/>";
      xml += "</w:rPr>";
      size_t pos = 0;
      while (pos <= rawText.size()) {
        const size_t nl = rawText.find('\n', pos);
        std::string seg =
            (nl == std::string::npos) ? rawText.substr(pos) : rawText.substr(pos, nl - pos);
        if (!seg.empty() && seg.back() == '\r') seg.pop_back();
        if (pos > 0) xml += "<w:br/>";
        xml += "<w:t xml:space=\"preserve\">" + ooxml::xmlEscape(seg) + "</w:t>";
        if (nl == std::string::npos) break;
        pos = nl + 1;
      }
      xml += "</w:r>";
    }
    if (fnId > 0) {
      xml += "<w:r><w:rPr><w:rFonts w:ascii=\"" + ooxml::xmlEscape(effLat) +
             "\" w:hAnsi=\"" + ooxml::xmlEscape(effLat) +
             "\" w:eastAsia=\"" + ooxml::xmlEscape(effCjk) +
             "\"/><w:sz w:val=\"" + szStr + "\"/><w:vertAlign w:val=\"superscript\"/></w:rPr>"
             "<w:footnoteReference w:id=\"" + std::to_string(fnId) + "\"/></w:r>";
    }
  };

  if (hasRunText) {
    for (const auto& r : para.runs) {
      if (r.isFormula) {
        const std::string mXml = buildInlineOmmlXml(r.text);
        if (!mXml.empty()) xml += mXml;
        continue;
      }
      const std::string cleanRun = ooxml::sanitizeXmlText(r.text);
      if (cleanRun.empty() && r.footnoteId <= 0) continue;
      double runSz = (r.fontSizePt > 0.0) ? r.fontSizePt : effSz;
      if (para.headingLevel > 0) runSz = std::max(runSz, effSz);
      const bool runBold = (para.headingLevel > 0) ? true : r.bold;
      emitRunXml(cleanRun, runSz, runBold, r.italic, r.underline, r.strikethrough,
                 r.superscript, r.subscript, r.hexColor, r.highlightHex,
                 r.fontFamilyCjk, r.fontFamilyLatin, r.footnoteId);
    }
  } else {
    emitRunXml(cleanParaText, effSz, effBold, false, false, false, false, false, "", "", "", "", 0);
  }

  if (!cleanTocPage.empty()) {
    const int halfPt = std::clamp(static_cast<int>(std::llround(effSz * 2.0)), 14, 40);
    const std::string szStr = std::to_string(halfPt);
    xml += "<w:r><w:rPr><w:rFonts w:ascii=\"" + ooxml::xmlEscape(baseLatin) +
           "\" w:hAnsi=\"" + ooxml::xmlEscape(baseLatin) +
           "\" w:eastAsia=\"" + ooxml::xmlEscape(baseCjk) +
           "\"/><w:sz w:val=\"" + szStr + "\"/><w:szCs w:val=\"" + szStr +
           "\"/></w:rPr><w:tab/><w:t>" + ooxml::xmlEscape(cleanTocPage) + "</w:t></w:r>";
  }
  xml += "</w:p>";
  return xml;
}

std::string buildNumberingXml() {
  return "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
         "<w:numbering xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\">"
         // Abstract 1: Bullet list (3 levels)
         "<w:abstractNum w:abstractNumId=\"1\">"
         "<w:lvl w:ilvl=\"0\"><w:start w:val=\"1\"/><w:numFmt w:val=\"bullet\"/>"
         "<w:lvlText w:val=\"\xE2\x80\xA2\"/><w:lvlJc w:val=\"left\"/>"
         "<w:pPr><w:ind w:left=\"420\" w:hanging=\"260\"/></w:pPr>"
         "<w:rPr><w:rFonts w:ascii=\"Calibri\" w:hAnsi=\"Calibri\" w:eastAsia=\"Microsoft YaHei\"/></w:rPr></w:lvl>"
         "<w:lvl w:ilvl=\"1\"><w:start w:val=\"1\"/><w:numFmt w:val=\"bullet\"/>"
         "<w:lvlText w:val=\"\xE2\x97\xA6\"/><w:lvlJc w:val=\"left\"/>"
         "<w:pPr><w:ind w:left=\"840\" w:hanging=\"260\"/></w:pPr></w:lvl>"
         "<w:lvl w:ilvl=\"2\"><w:start w:val=\"1\"/><w:numFmt w:val=\"bullet\"/>"
         "<w:lvlText w:val=\"\xE2\x96\xAA\"/><w:lvlJc w:val=\"left\"/>"
         "<w:pPr><w:ind w:left=\"1260\" w:hanging=\"260\"/></w:pPr></w:lvl>"
         "</w:abstractNum>"
         // Abstract 2: Decimal list (1. / 2. / 3.)
         "<w:abstractNum w:abstractNumId=\"2\">"
         "<w:lvl w:ilvl=\"0\"><w:start w:val=\"1\"/><w:numFmt w:val=\"decimal\"/>"
         "<w:lvlText w:val=\"%1.\"/><w:lvlJc w:val=\"left\"/>"
         "<w:pPr><w:ind w:left=\"420\" w:hanging=\"300\"/></w:pPr></w:lvl>"
         "<w:lvl w:ilvl=\"1\"><w:start w:val=\"1\"/><w:numFmt w:val=\"decimal\"/>"
         "<w:lvlText w:val=\"%1.%2.\"/><w:lvlJc w:val=\"left\"/>"
         "<w:pPr><w:ind w:left=\"840\" w:hanging=\"360\"/></w:pPr></w:lvl>"
         "<w:lvl w:ilvl=\"2\"><w:start w:val=\"1\"/><w:numFmt w:val=\"decimal\"/>"
         "<w:lvlText w:val=\"(%3)\"/><w:lvlJc w:val=\"left\"/>"
         "<w:pPr><w:ind w:left=\"1260\" w:hanging=\"360\"/></w:pPr></w:lvl>"
         "</w:abstractNum>"
         // Abstract 3: Parenthesized decimal list ((1) / (2) / (3))
         "<w:abstractNum w:abstractNumId=\"3\">"
         "<w:lvl w:ilvl=\"0\"><w:start w:val=\"1\"/><w:numFmt w:val=\"decimal\"/>"
         "<w:lvlText w:val=\"(%1)\"/><w:lvlJc w:val=\"left\"/>"
         "<w:pPr><w:ind w:left=\"460\" w:hanging=\"340\"/></w:pPr></w:lvl>"
         "<w:lvl w:ilvl=\"1\"><w:start w:val=\"1\"/><w:numFmt w:val=\"lowerLetter\"/>"
         "<w:lvlText w:val=\"(%2)\"/><w:lvlJc w:val=\"left\"/>"
         "<w:pPr><w:ind w:left=\"880\" w:hanging=\"340\"/></w:pPr></w:lvl>"
         "<w:lvl w:ilvl=\"2\"><w:start w:val=\"1\"/><w:numFmt w:val=\"lowerRoman\"/>"
         "<w:lvlText w:val=\"%3.\"/><w:lvlJc w:val=\"left\"/>"
         "<w:pPr><w:ind w:left=\"1300\" w:hanging=\"340\"/></w:pPr></w:lvl>"
         "</w:abstractNum>"
         "<w:num w:numId=\"1\"><w:abstractNumId w:val=\"1\"/></w:num>"
         "<w:num w:numId=\"2\"><w:abstractNumId w:val=\"2\"/></w:num>"
         "<w:num w:numId=\"3\"><w:abstractNumId w:val=\"3\"/></w:num>"
         "</w:numbering>";
}

std::string buildFootnotesXml(const std::vector<DocFootnote>& footnotes,
                              const std::string& cjkFont, const std::string& latFont) {
  const std::string cf = cjkFont.empty() ? std::string("Microsoft YaHei") : cjkFont;
  const std::string lf = latFont.empty() ? std::string("Calibri") : latFont;
  std::string xml =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<w:footnotes xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\">"
      "<w:footnote w:type=\"separator\" w:id=\"-1\"><w:p><w:r><w:separator/></w:r></w:p></w:footnote>"
      "<w:footnote w:type=\"continuationSeparator\" w:id=\"0\"><w:p><w:r><w:continuationSeparator/></w:r></w:p></w:footnote>";
  for (const auto& fn : footnotes) {
    if (fn.id <= 0) continue;
    const std::string clean = ooxml::sanitizeXmlText(fn.text);
    xml += "<w:footnote w:id=\"" + std::to_string(fn.id) + "\"><w:p>"
           "<w:pPr><w:spacing w:after=\"40\" w:line=\"240\" w:lineRule=\"auto\"/></w:pPr>"
           "<w:r><w:rPr><w:rFonts w:ascii=\"" + ooxml::xmlEscape(lf) +
           "\" w:hAnsi=\"" + ooxml::xmlEscape(lf) +
           "\" w:eastAsia=\"" + ooxml::xmlEscape(cf) +
           "\"/><w:sz w:val=\"17\"/><w:vertAlign w:val=\"superscript\"/></w:rPr>"
           "<w:footnoteRef/></w:r>"
           "<w:r><w:rPr><w:rFonts w:ascii=\"" + ooxml::xmlEscape(lf) +
           "\" w:hAnsi=\"" + ooxml::xmlEscape(lf) +
           "\" w:eastAsia=\"" + ooxml::xmlEscape(cf) +
           "\"/><w:color w:val=\"444444\"/><w:sz w:val=\"18\"/><w:szCs w:val=\"18\"/></w:rPr>"
           "<w:t xml:space=\"preserve\"> " + ooxml::xmlEscape(clean) + "</w:t></w:r>"
           "</w:p></w:footnote>";
  }
  xml += "</w:footnotes>";
  return xml;
}

std::string buildBannerCardTableXml(const DocBannerCard& card, int printableTwips,
                                    const std::string& imgRelId, int docPrId,
                                    const std::string& imgName, int64_t imgCx, int64_t imgCy,
                                    const std::string& docFontCjk,
                                    const std::string& docFontLatin) {
  const std::string fillHex = sanitizeOptHex6(card.fillHex);
  const std::string bdrHex = sanitizeOptHex6(card.borderHex);
  const bool hasImg = !imgRelId.empty();
  const int totalW = std::max(4320, printableTwips);
  const double imgFrac = hasImg ? std::clamp(card.imageColRatio, 0.16, 0.48) : 0.0;
  const int imgColW = hasImg ? std::max(1080, static_cast<int>(std::llround(totalW * imgFrac))) : 0;
  const int txtColW = std::max(2400, totalW - imgColW);

  const std::string bdrXml =
      !bdrHex.empty()
          ? ("<w:top w:val=\"single\" w:sz=\"6\" w:space=\"0\" w:color=\"" + bdrHex + "\"/>"
             "<w:left w:val=\"single\" w:sz=\"6\" w:space=\"0\" w:color=\"" + bdrHex + "\"/>"
             "<w:bottom w:val=\"single\" w:sz=\"6\" w:space=\"0\" w:color=\"" + bdrHex + "\"/>"
             "<w:right w:val=\"single\" w:sz=\"6\" w:space=\"0\" w:color=\"" + bdrHex + "\"/>"
             "<w:insideH w:val=\"none\" w:sz=\"0\" w:space=\"0\" w:color=\"auto\"/>"
             "<w:insideV w:val=\"none\" w:sz=\"0\" w:space=\"0\" w:color=\"auto\"/>")
          : "<w:top w:val=\"none\" w:sz=\"0\" w:space=\"0\" w:color=\"auto\"/>"
            "<w:left w:val=\"none\" w:sz=\"0\" w:space=\"0\" w:color=\"auto\"/>"
            "<w:bottom w:val=\"none\" w:sz=\"0\" w:space=\"0\" w:color=\"auto\"/>"
            "<w:right w:val=\"none\" w:sz=\"0\" w:space=\"0\" w:color=\"auto\"/>"
            "<w:insideH w:val=\"none\" w:sz=\"0\" w:space=\"0\" w:color=\"auto\"/>"
            "<w:insideV w:val=\"none\" w:sz=\"0\" w:space=\"0\" w:color=\"auto\"/>";

  const std::string shdXml =
      fillHex.empty() ? std::string()
                      : ("<w:shd w:val=\"clear\" w:color=\"auto\" w:fill=\"" + fillHex + "\"/>");

  auto buildTextCell = [&]() {
    std::string c = "<w:tc><w:tcPr><w:tcW w:w=\"" + std::to_string(txtColW) + "\" w:type=\"dxa\"/>" +
                    shdXml + "<w:vAlign w:val=\"center\"/></w:tcPr>";
    if (card.lines.empty()) {
      c += "<w:p/>";
    } else {
      for (const auto& lp : card.lines) {
        bool hasRun = false;
        for (const auto& r : lp.runs) {
          if (!ooxml::sanitizeXmlText(r.text).empty()) {
            hasRun = true;
            break;
          }
        }
        const std::string clean = ooxml::sanitizeXmlText(lp.text);
        if (!hasRun && clean.empty()) continue;
        DocParagraph copy = lp;
        copy.fillHex.clear();  // cell already provides card shading
        if (copy.spaceBeforePt < 0.0) copy.spaceBeforePt = 2.0;
        if (copy.spaceAfterPt < 0.0) copy.spaceAfterPt = 4.0;
        const double sz = copy.fontSizePt > 0.0 ? copy.fontSizePt : 12.0;
        c += buildRichParagraphXml(copy, hasRun, clean, sz, copy.bold, docFontCjk, docFontLatin,
                                   txtColW);
      }
    }
    c += "</w:tc>";
    return c;
  };
  auto buildImgCell = [&]() {
    std::string c = "<w:tc><w:tcPr><w:tcW w:w=\"" + std::to_string(imgColW) + "\" w:type=\"dxa\"/>" +
                    shdXml + "<w:vAlign w:val=\"center\"/></w:tcPr>";
    c += buildInlineImageParagraphXml(imgRelId, docPrId, imgName, imgCx, imgCy);
    c += "</w:tc>";
    return c;
  };

  std::string xml = "<w:tbl><w:tblPr>"
                    "<w:tblW w:w=\"" + std::to_string(totalW) + "\" w:type=\"dxa\"/>"
                    "<w:jc w:val=\"center\"/><w:tblLayout w:type=\"fixed\"/>"
                    "<w:tblBorders>" + bdrXml + "</w:tblBorders>"
                    "<w:tblCellMar>"
                    "<w:top w:w=\"140\" w:type=\"dxa\"/><w:bottom w:w=\"140\" w:type=\"dxa\"/>"
                    "<w:left w:w=\"200\" w:type=\"dxa\"/><w:right w:w=\"200\" w:type=\"dxa\"/>"
                    "</w:tblCellMar></w:tblPr><w:tblGrid>";
  if (hasImg) {
    if (card.imageOnLeft) {
      xml += "<w:gridCol w:w=\"" + std::to_string(imgColW) + "\"/><w:gridCol w:w=\"" +
             std::to_string(txtColW) + "\"/>";
    } else {
      xml += "<w:gridCol w:w=\"" + std::to_string(txtColW) + "\"/><w:gridCol w:w=\"" +
             std::to_string(imgColW) + "\"/>";
    }
  } else {
    xml += "<w:gridCol w:w=\"" + std::to_string(txtColW) + "\"/>";
  }
  xml += "</w:tblGrid><w:tr><w:trPr><w:cantSplit/></w:trPr>";
  if (hasImg) {
    xml += card.imageOnLeft ? (buildImgCell() + buildTextCell()) : (buildTextCell() + buildImgCell());
  } else {
    xml += buildTextCell();
  }
  xml += "</w:tr></w:tbl>";
  return xml;
}

std::string buildHeaderXml(const std::string& headerText) {
  const std::string clean = ooxml::sanitizeXmlText(headerText);
  return "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
         "<w:hdr xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\">"
         "<w:p><w:pPr>"
         "<w:pBdr><w:bottom w:val=\"single\" w:sz=\"4\" w:space=\"2\" w:color=\"BFBFBF\"/></w:pBdr>"
         "<w:jc w:val=\"center\"/></w:pPr>"
         "<w:r><w:rPr>"
         "<w:rFonts w:ascii=\"Calibri\" w:hAnsi=\"Calibri\" w:eastAsia=\"Microsoft YaHei\"/>"
         "<w:color w:val=\"666666\"/><w:sz w:val=\"18\"/><w:szCs w:val=\"18\"/>"
         "</w:rPr><w:t xml:space=\"preserve\">" +
         ooxml::xmlEscape(clean) + "</w:t></w:r></w:p></w:hdr>";
}

std::string buildFooterXml(const std::string& footerText, bool showPageNumbers) {
  const std::string clean = ooxml::sanitizeXmlText(footerText);
  std::string xml =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<w:ftr xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\">"
      "<w:p><w:pPr><w:jc w:val=\"center\"/></w:pPr>";
  const std::string rPr =
      "<w:rPr><w:rFonts w:ascii=\"Calibri\" w:hAnsi=\"Calibri\" w:eastAsia=\"Microsoft YaHei\"/>"
      "<w:color w:val=\"666666\"/><w:sz w:val=\"18\"/><w:szCs w:val=\"18\"/></w:rPr>";
  if (!clean.empty()) {
    xml += "<w:r>" + rPr + "<w:t xml:space=\"preserve\">" + ooxml::xmlEscape(clean) +
           (showPageNumbers ? "    " : "") + "</w:t></w:r>";
  }
  if (showPageNumbers) {
    xml += "<w:r>" + rPr + "<w:t xml:space=\"preserve\">\xE7\xAC\xAC </w:t></w:r>"
           "<w:r>" + rPr + "<w:fldChar w:fldCharType=\"begin\"/></w:r>"
           "<w:r>" + rPr + "<w:instrText xml:space=\"preserve\"> PAGE </w:instrText></w:r>"
           "<w:r>" + rPr + "<w:fldChar w:fldCharType=\"separate\"/></w:r>"
           "<w:r>" + rPr + "<w:t>1</w:t></w:r>"
           "<w:r>" + rPr + "<w:fldChar w:fldCharType=\"end\"/></w:r>"
           "<w:r>" + rPr + "<w:t xml:space=\"preserve\"> \xE9\xA1\xB5 / \xE5\x85\xB1 </w:t></w:r>"
           "<w:r>" + rPr + "<w:fldChar w:fldCharType=\"begin\"/></w:r>"
           "<w:r>" + rPr + "<w:instrText xml:space=\"preserve\"> NUMPAGES </w:instrText></w:r>"
           "<w:r>" + rPr + "<w:fldChar w:fldCharType=\"separate\"/></w:r>"
           "<w:r>" + rPr + "<w:t>1</w:t></w:r>"
           "<w:r>" + rPr + "<w:fldChar w:fldCharType=\"end\"/></w:r>"
           "<w:r>" + rPr + "<w:t xml:space=\"preserve\"> \xE9\xA1\xB5</w:t></w:r>";
  }
  xml += "</w:p></w:ftr>";
  return xml;
}

}  // namespace

DocWriteStats writeRichDocx(const std::string& outPath, const RichDocument& doc) {
  DocWriteStats stats;
  docx::Document md;

  const double mTopIn = std::clamp(doc.marginTopIn, 0.45, 1.35);
  const double mBotIn = std::clamp(doc.marginBottomIn, 0.45, 1.35);
  const double mLeftIn = std::clamp(doc.marginLeftIn, 0.45, 1.35);
  const double mRightIn = std::clamp(doc.marginRightIn, 0.45, 1.35);
  const int marTopTwip = docx::Inch2Twip(mTopIn);
  const int marBotTwip = docx::Inch2Twip(mBotIn);
  const int marLeftTwip = docx::Inch2Twip(mLeftIn);
  const int marRightTwip = docx::Inch2Twip(mRightIn);

  auto clampPagePt = [](double pt, double fallback) {
    return (pt >= 200.0 && pt <= 2400.0) ? pt : fallback;
  };
  double curPageWPt = clampPagePt(doc.pageWidthPt, 595.28);
  double curPageHPt = clampPagePt(doc.pageHeightPt, 841.89);
  int curColumnCount = 1;
  int curColSpaceTwips = 425;
  bool curSectionContinuous = false;

  const bool hasDocHeader = !ooxml::sanitizeXmlText(doc.headerText).empty();
  const bool hasDocFooter = !ooxml::sanitizeXmlText(doc.footerText).empty() || doc.showPageNumbers;

  auto calcPrintableTwips = [&](double pwPt, int colCnt, int colGapTwips) -> int {
    const int pwTwips = static_cast<int>(std::llround(pwPt * 20.0));
    const int fullW = std::max(4320, pwTwips - marLeftTwip - marRightTwip);
    if (colCnt <= 1) return fullW;
    return std::max(2400, (fullW - (colCnt - 1) * std::clamp(colGapTwips, 180, 720)) / colCnt);
  };

  std::vector<ooxml::ZipEntry> extraEntries;
  std::string extraDocRels;
  std::string extraContentTypes;
  bool hasPng = false;
  bool hasXlsx = false;
  bool hasNumbering = false;
  for (const auto& b : doc.blocks) {
    if (b.kind == DocBlock::Kind::Paragraph && b.para.listStyle != ListStyle::None) {
      hasNumbering = true;
      break;
    }
  }
  const bool hasFootnotes = !doc.footnotes.empty();
  int nextRelId = 10;  // minidocx reserves rId1 (footer), rId2 (settings)
  int nextDocPrId = 1;
  int imageIdx = 0;
  int chartIdx = 0;

  if (hasNumbering) {
    const std::string numRelId = "rId" + std::to_string(nextRelId++);
    extraEntries.push_back({"word/numbering.xml", buildNumberingXml()});
    extraDocRels += "<Relationship Id=\"" + numRelId +
                    "\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/numbering\" "
                    "Target=\"numbering.xml\"/>";
    extraContentTypes += "<Override PartName=\"/word/numbering.xml\" "
                         "ContentType=\"application/vnd.openxmlformats-officedocument.wordprocessingml.numbering+xml\"/>";
  }
  if (hasFootnotes) {
    const std::string fnRelId = "rId" + std::to_string(nextRelId++);
    extraEntries.push_back({"word/footnotes.xml",
                            buildFootnotesXml(doc.footnotes, doc.defaultFontCjk, doc.defaultFontLatin)});
    extraDocRels += "<Relationship Id=\"" + fnRelId +
                    "\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/footnotes\" "
                    "Target=\"footnotes.xml\"/>";
    extraContentTypes += "<Override PartName=\"/word/footnotes.xml\" "
                         "ContentType=\"application/vnd.openxmlformats-officedocument.wordprocessingml.footnotes+xml\"/>";
  }

  std::string headerRelId;
  std::string footerRelId;
  if (hasDocHeader) {
    headerRelId = "rId" + std::to_string(nextRelId++);
    extraEntries.push_back({"word/header1.xml", buildHeaderXml(doc.headerText)});
    extraDocRels += "<Relationship Id=\"" + headerRelId +
                    "\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/header\" "
                    "Target=\"header1.xml\"/>";
    extraContentTypes += "<Override PartName=\"/word/header1.xml\" "
                         "ContentType=\"application/vnd.openxmlformats-officedocument.wordprocessingml.header+xml\"/>";
  }
  if (hasDocFooter) {
    footerRelId = "rId" + std::to_string(nextRelId++);
    extraEntries.push_back({"word/footer1.xml", buildFooterXml(doc.footerText, doc.showPageNumbers)});
    extraDocRels += "<Relationship Id=\"" + footerRelId +
                    "\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/footer\" "
                    "Target=\"footer1.xml\"/>";
    extraContentTypes += "<Override PartName=\"/word/footer1.xml\" "
                         "ContentType=\"application/vnd.openxmlformats-officedocument.wordprocessingml.footer+xml\"/>";
  }

  std::string sectHdrFtrRefs;
  if (!headerRelId.empty()) {
    sectHdrFtrRefs += "<w:headerReference w:type=\"default\" r:id=\"" + headerRelId + "\"/>";
  }
  if (!footerRelId.empty()) {
    sectHdrFtrRefs += "<w:footerReference w:type=\"default\" r:id=\"" + footerRelId + "\"/>";
  }

  auto buildSectPrXml = [&](double pwPt, double phPt, int colCnt, int colGapTwips,
                            bool continuous) -> std::string {
    const int pwTwips = static_cast<int>(std::llround(pwPt * 20.0));
    const int phTwips = static_cast<int>(std::llround(phPt * 20.0));
    const bool landscape = (pwTwips > phTwips);
    std::string s = "<w:p><w:pPr><w:sectPr>" + sectHdrFtrRefs;
    if (continuous) s += "<w:type w:val=\"continuous\"/>";
    s += "<w:pgSz w:w=\"" + std::to_string(pwTwips) + "\" w:h=\"" + std::to_string(phTwips) + "\"";
    if (landscape) s += " w:orient=\"landscape\"";
    s += "/><w:pgMar w:top=\"" + std::to_string(marTopTwip) +
         "\" w:right=\"" + std::to_string(marRightTwip) +
         "\" w:bottom=\"" + std::to_string(marBotTwip) +
         "\" w:left=\"" + std::to_string(marLeftTwip) +
         "\" w:header=\"720\" w:footer=\"720\" w:gutter=\"0\"/>";
    if (colCnt > 1) {
      s += "<w:cols w:num=\"" + std::to_string(std::clamp(colCnt, 2, 3)) +
           "\" w:space=\"" + std::to_string(std::clamp(colGapTwips, 180, 720)) + "\"/>";
    } else {
      s += "<w:cols w:space=\"425\"/>";
    }
    s += "</w:sectPr></w:pPr></w:p>";
    return s;
  };

  int curPrintableTwips = calcPrintableTwips(curPageWPt, curColumnCount, curColSpaceTwips);

  auto appendImageBytes = [&](const std::vector<uint8_t>& png, double widthIn, double heightIn,
                              const std::string& caption) {
    if (png.empty()) return;
    ++imageIdx;
    const std::string relId = "rId" + std::to_string(nextRelId++);
    const std::string mediaPath = "word/media/image" + std::to_string(imageIdx) + ".png";
    const std::string target = "media/image" + std::to_string(imageIdx) + ".png";
    extraEntries.push_back({mediaPath, std::string(reinterpret_cast<const char*>(png.data()), png.size())});
    extraDocRels += "<Relationship Id=\"" + relId +
                    "\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/image\" "
                    "Target=\"" + target + "\"/>";
    hasPng = true;

    const double maxImgW = std::max(3.5, static_cast<double>(curPrintableTwips) / 1440.0);
    const double clampedW = std::clamp(widthIn, 1.0, maxImgW);
    const double clampedH = std::clamp(heightIn, 0.6, 8.8);
    const int64_t cx = (int64_t)std::llround(clampedW * kEmuPerInch);
    const int64_t cy = (int64_t)std::llround(clampedH * kEmuPerInch);
    if (!md.AppendRawBodyXml(buildInlineImageParagraphXml(
            relId, nextDocPrId++, "Image " + std::to_string(imageIdx), cx, cy))) {
      throw std::runtime_error("写入 Word 插图 XML 节点失败");
    }
    ++stats.images;

    const std::string cleanCaption = ooxml::sanitizeXmlText(caption);
    if (!cleanCaption.empty()) {
      docx::Paragraph cp = md.AppendParagraph(cleanCaption, 9.5, "Calibri", "Microsoft YaHei");
      cp.SetAlignment(docx::Paragraph::Alignment::Centered);
      cp.SetAfterSpacing(100);
    }
  };

  for (const DocBlock& blk : doc.blocks) {
    switch (blk.kind) {
      case DocBlock::Kind::Paragraph: {
        bool hasRunText = false;
        bool hasInlineFormula = false;
        bool hasAdvancedRun = false;
        for (const auto& r : blk.para.runs) {
          if (r.superscript || r.subscript || r.strikethrough || !r.highlightHex.empty() ||
              !r.fontFamilyCjk.empty() || !r.fontFamilyLatin.empty() || r.footnoteId > 0) {
            hasAdvancedRun = true;
          }
          if (r.isFormula) {
            if (!ooxml::sanitizeXmlText(r.text).empty()) {
              hasRunText = true;
              hasInlineFormula = true;
            }
          } else if (!ooxml::sanitizeXmlText(r.text).empty() || r.footnoteId > 0) {
            hasRunText = true;
          }
        }
        const std::string cleanParaText = ooxml::sanitizeXmlText(blk.para.text);
        if (!hasRunText && cleanParaText.empty()) break;

        double sz = blk.para.fontSizePt;
        bool bold = blk.para.bold;
        if (blk.para.headingLevel == 1) {
          sz = std::max(sz, 16.0);
          bold = true;
          ++stats.headings;
        } else if (blk.para.headingLevel == 2) {
          sz = std::max(sz, 13.5);
          bold = true;
          ++stats.headings;
        } else if (blk.para.headingLevel == 3) {
          sz = std::max(sz, 11.5);
          bold = true;
          ++stats.headings;
        } else {
          if (sz <= 0.0) sz = 10.5;
          ++stats.paragraphs;
        }
        if (hasInlineFormula) {
          for (const auto& r : blk.para.runs) {
            if (r.isFormula && !ooxml::sanitizeXmlText(r.text).empty()) ++stats.formulas;
          }
        }

        const bool useRawRichPara =
            hasInlineFormula || hasAdvancedRun || blk.para.headingLevel > 0 ||
            blk.para.keepWithNext || blk.para.listStyle != ListStyle::None ||
            !blk.para.fillHex.empty() || !blk.para.tocPageNum.empty() ||
            !blk.para.fontFamilyCjk.empty() || !blk.para.fontFamilyLatin.empty() ||
            !doc.defaultFontCjk.empty() || !doc.defaultFontLatin.empty() ||
            (!blk.para.bottomBorderHex.empty() && blk.para.bottomBorderPt > 0.1);
        if (useRawRichPara) {
          const std::string pXml =
              buildRichParagraphXml(blk.para, hasRunText, cleanParaText, sz, bold,
                                    doc.defaultFontCjk, doc.defaultFontLatin, curPrintableTwips);
          if (!md.AppendRawBodyXml(pXml)) {
            throw std::runtime_error("写入 Word 富文本段落 XML 节点失败");
          }
          break;
        }

        docx::Paragraph p = md.AppendParagraph();
        if (blk.para.spaceBeforePt >= 0.0) {
          p.SetBeforeSpacing(static_cast<int>(std::llround(blk.para.spaceBeforePt * 20.0)));
        }
        p.SetAfterSpacing(blk.para.spaceAfterPt >= 0.0
                              ? static_cast<int>(std::llround(blk.para.spaceAfterPt * 20.0))
                              : 70);
        const double mult = (blk.para.lineSpacingMult > 0.5) ? blk.para.lineSpacingMult : 1.25;
        p.SetLineSpacingLines(mult);

        if (blk.para.align == CellAlign::Center) {
          p.SetAlignment(docx::Paragraph::Alignment::Centered);
        } else if (blk.para.align == CellAlign::Right) {
          p.SetAlignment(docx::Paragraph::Alignment::Right);
        } else if (blk.para.justify && blk.para.headingLevel == 0) {
          p.SetAlignment(docx::Paragraph::Alignment::Justified);
        } else {
          p.SetAlignment(docx::Paragraph::Alignment::Left);
        }

        const double charTwips = std::clamp(sz, 8.0, 22.0) * 20.0;
        if (blk.para.leftIndentChars > 0.05) {
          p.SetLeftIndent(static_cast<int>(std::llround(blk.para.leftIndentChars * charTwips)));
          p.SetLeftIndentChars(blk.para.leftIndentChars);
        }
        if (blk.para.firstLineChars > 0.05) {
          p.SetFirstLine(static_cast<int>(std::llround(blk.para.firstLineChars * charTwips)));
          p.SetFirstLineChars(blk.para.firstLineChars);
        } else if (blk.para.firstLineChars < -0.05) {
          const double hangChars = -blk.para.firstLineChars;
          p.SetHanging(static_cast<int>(std::llround(hangChars * charTwips)));
          p.SetHangingChars(hangChars);
        }

        auto emitStyledText = [&](const std::string& rawText, double runSz, bool runBold,
                                  bool runItalic, bool runUnderline, const std::string& hexColor) {
          const double effSz = (runSz > 0.0) ? runSz : sz;
          unsigned int styleBits = 0;
          if (runBold) styleBits |= static_cast<unsigned int>(docx::Run::Bold);
          if (runItalic) styleBits |= static_cast<unsigned int>(docx::Run::Italic);
          if (runUnderline) styleBits |= static_cast<unsigned int>(docx::Run::Underline);

          size_t pos = 0;
          while (pos <= rawText.size()) {
            size_t nl = rawText.find('\n', pos);
            std::string seg = (nl == std::string::npos) ? rawText.substr(pos)
                                                        : rawText.substr(pos, nl - pos);
            if (!seg.empty() && seg.back() == '\r') seg.pop_back();
            docx::Run run = p.AppendRun(seg, effSz, "Calibri", "Microsoft YaHei");
            if (styleBits != 0) {
              run.SetFontStyle(static_cast<docx::Run::FontStyle>(styleBits));
            }
            if (hexColor.size() == 6) {
              run.SetFontColor(hexColor);
            }
            if (nl != std::string::npos) run.AppendLineBreak();
            if (nl == std::string::npos) break;
            pos = nl + 1;
          }
        };

        if (hasRunText) {
          for (const auto& r : blk.para.runs) {
            const std::string cleanRun = ooxml::sanitizeXmlText(r.text);
            if (cleanRun.empty()) continue;
            double runSz = (r.fontSizePt > 0.0) ? r.fontSizePt : sz;
            emitStyledText(cleanRun, runSz, r.bold, r.italic, r.underline, r.hexColor);
          }
        } else {
          emitStyledText(cleanParaText, sz, bold, false, false, "");
        }
        break;
      }

      case DocBlock::Kind::Table: {
        std::string tblXml = buildDocxTableXml(blk.table, curPrintableTwips);
        if (!tblXml.empty()) {
          if (!md.AppendRawBodyXml(tblXml)) {
            throw std::runtime_error("写入 Word 表格 XML 节点失败");
          }
          ++stats.tables;
        }
        break;
      }

      case DocBlock::Kind::Image: {
        appendImageBytes(blk.image.pngBytes, blk.image.widthIn, blk.image.heightIn,
                         blk.image.caption);
        break;
      }

      case DocBlock::Kind::Chart: {
        const DocChart& ch = blk.chart;
        const bool canEmitNative =
            ch.confidence >= 0.55 && ch.categories.size() >= 2 && !ch.series.empty();
        if (canEmitNative) {
          ++chartIdx;
          const std::string relId = "rId" + std::to_string(nextRelId++);
          const std::string chartPart = "word/charts/chart" + std::to_string(chartIdx) + ".xml";
          const std::string chartRelsPart =
              "word/charts/_rels/chart" + std::to_string(chartIdx) + ".xml.rels";
          const std::string embedFile =
              "Microsoft_Excel_Worksheet" + std::to_string(chartIdx) + ".xlsx";
          const std::string embedPart = "word/embeddings/" + embedFile;

          extraEntries.push_back({chartPart, buildChartXml(ch)});
          extraEntries.push_back({embedPart, buildChartWorkbookBytes(ch)});
          const std::string chartRels =
              "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
              "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
              "<Relationship Id=\"rId1\" "
              "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/package\" "
              "Target=\"../embeddings/" + embedFile + "\"/>"
              "</Relationships>";
          extraEntries.push_back({chartRelsPart, chartRels});

          extraDocRels += "<Relationship Id=\"" + relId +
                          "\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/chart\" "
                          "Target=\"charts/chart" + std::to_string(chartIdx) + ".xml\"/>";
          extraContentTypes += "<Override PartName=\"/" + chartPart +
                               "\" ContentType=\"application/vnd.openxmlformats-officedocument.drawingml.chart+xml\"/>";
          hasXlsx = true;

          const double maxChartW = std::max(3.5, static_cast<double>(curPrintableTwips) / 1440.0);
          const double clampedW = std::clamp(ch.widthIn, 2.5, maxChartW);
          const double clampedH = std::clamp(ch.heightIn, 2.0, 5.2);
          const int64_t cx = (int64_t)std::llround(clampedW * kEmuPerInch);
          const int64_t cy = (int64_t)std::llround(clampedH * kEmuPerInch);
          if (!md.AppendRawBodyXml(buildInlineChartParagraphXml(
                  relId, nextDocPrId++, "Chart " + std::to_string(chartIdx), cx, cy))) {
            throw std::runtime_error("写入 Word 图表 XML 节点失败");
          }
          ++stats.editableCharts;
        } else if (!ch.fallbackPng.empty()) {
          appendImageBytes(ch.fallbackPng, ch.widthIn, ch.heightIn, ch.title);
        }
        break;
      }

      case DocBlock::Kind::Formula: {
        const std::string ommlXml =
            buildOmmlFormulaParagraphXml(blk.formula.latex, blk.formula.display);
        if (!ommlXml.empty()) {
          if (!md.AppendRawBodyXml(ommlXml)) {
            throw std::runtime_error("写入 Word 数学公式 OMML 节点失败");
          }
          ++stats.formulas;
        } else if (!blk.formula.fallbackPng.empty()) {
          appendImageBytes(blk.formula.fallbackPng, blk.formula.widthIn, blk.formula.heightIn, "");
        }
        break;
      }

      case DocBlock::Kind::SectionColumns: {
        const int targetCols = std::clamp(blk.nextColumnCount, 1, 3);
        const int targetGap = std::clamp(blk.colSpaceTwips, 180, 720);
        if (targetCols != curColumnCount) {
          // Close the preceding section with its own start-type & column count, then start a
          // continuous section with `targetCols` columns.
          if (!md.AppendRawBodyXml(buildSectPrXml(curPageWPt, curPageHPt, curColumnCount,
                                                  curColSpaceTwips, curSectionContinuous))) {
            throw std::runtime_error("写入 Word 多栏连续分节符 XML 节点失败");
          }
          curColumnCount = targetCols;
          curColSpaceTwips = targetGap;
          curSectionContinuous = true;
          curPrintableTwips = calcPrintableTwips(curPageWPt, curColumnCount, curColSpaceTwips);
        }
        break;
      }

      case DocBlock::Kind::ColumnBreak: {
        if (!md.AppendRawBodyXml("<w:p><w:r><w:br w:type=\"column\"/></w:r></w:p>")) {
          throw std::runtime_error("写入 Word 分栏符 XML 节点失败");
        }
        break;
      }

      case DocBlock::Kind::BannerCard: {
        std::string imgRelId;
        std::string imgName;
        int docPrId = 0;
        int64_t cx = 0, cy = 0;
        if (!blk.banner.sideImage.pngBytes.empty()) {
          ++imageIdx;
          imgRelId = "rId" + std::to_string(nextRelId++);
          const std::string mediaPath = "word/media/image" + std::to_string(imageIdx) + ".png";
          const std::string target = "media/image" + std::to_string(imageIdx) + ".png";
          extraEntries.push_back({mediaPath,
                                  std::string(reinterpret_cast<const char*>(blk.banner.sideImage.pngBytes.data()),
                                              blk.banner.sideImage.pngBytes.size())});
          extraDocRels += "<Relationship Id=\"" + imgRelId +
                          "\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/image\" "
                          "Target=\"" + target + "\"/>";
          hasPng = true;
          docPrId = nextDocPrId++;
          imgName = "Banner Image " + std::to_string(imageIdx);
          const double maxImgW =
              std::max(0.8, (static_cast<double>(curPrintableTwips) / 1440.0) *
                                std::clamp(blk.banner.imageColRatio, 0.16, 0.46) - 0.25);
          const double clampedW = std::clamp(blk.banner.sideImage.widthIn, 0.5, maxImgW);
          const double aspect = (blk.banner.sideImage.pixelW > 0 && blk.banner.sideImage.pixelH > 0)
                                    ? (static_cast<double>(blk.banner.sideImage.pixelH) /
                                       static_cast<double>(blk.banner.sideImage.pixelW))
                                    : (blk.banner.sideImage.heightIn / std::max(0.1, blk.banner.sideImage.widthIn));
          const double clampedH = std::clamp(clampedW * aspect, 0.4, 2.8);
          cx = static_cast<int64_t>(std::llround(clampedW * kEmuPerInch));
          cy = static_cast<int64_t>(std::llround(clampedH * kEmuPerInch));
          ++stats.images;
        }
        const std::string cardXml = buildBannerCardTableXml(
            blk.banner, curPrintableTwips, imgRelId, docPrId, imgName, cx, cy,
            doc.defaultFontCjk, doc.defaultFontLatin);
        if (!md.AppendRawBodyXml(cardXml)) {
          throw std::runtime_error("写入 Word 横幅卡片 XML 节点失败");
        }
        for (const auto& lp : blk.banner.lines) {
          if (lp.headingLevel > 0) ++stats.headings;
          else ++stats.paragraphs;
        }
        break;
      }

      case DocBlock::Kind::PageBreak: {
        const double nextW = (blk.nextPageWidthPt >= 200.0 && blk.nextPageWidthPt <= 2400.0)
                                 ? blk.nextPageWidthPt
                                 : curPageWPt;
        const double nextH = (blk.nextPageHeightPt >= 200.0 && blk.nextPageHeightPt <= 2400.0)
                                 ? blk.nextPageHeightPt
                                 : curPageHPt;
        const bool sizeChanged =
            (std::fabs(nextW - curPageWPt) > 36.0 || std::fabs(nextH - curPageHPt) > 36.0);
        if (sizeChanged || curColumnCount > 1 || curSectionContinuous) {
          if (!md.AppendRawBodyXml(buildSectPrXml(curPageWPt, curPageHPt, curColumnCount,
                                                  curColSpaceTwips, curSectionContinuous))) {
            throw std::runtime_error("写入 Word 分节符 XML 节点失败");
          }
          curPageWPt = nextW;
          curPageHPt = nextH;
          curColumnCount = 1;
          curColSpaceTwips = 425;
          curSectionContinuous = false;
          curPrintableTwips = calcPrintableTwips(curPageWPt, curColumnCount, curColSpaceTwips);
        } else {
          docx::Paragraph bp = md.AppendParagraph();
          bp.AppendPageBreak();
        }
        ++stats.pages;
        break;
      }
    }
  }

  // Finalize the trailing document section with the active page size, orientation, columns, and margins.
  docx::Section sec = md.LastSection();
  if (sec) {
    const int pwTwips = static_cast<int>(std::llround(curPageWPt * 20.0));
    const int phTwips = static_cast<int>(std::llround(curPageHPt * 20.0));
    if (pwTwips > phTwips) {
      sec.SetPageSize(phTwips, pwTwips);
      sec.SetPageOrient(docx::Section::Orientation::Landscape);
    } else {
      sec.SetPageSize(pwTwips, phTwips);
    }
    sec.SetPageMargin(marTopTwip, marBotTwip, marLeftTwip, marRightTwip);
  }
  std::string docXml = md.GetDocumentXml();
  const size_t lastSect = docXml.rfind("<w:sectPr>");
  if (lastSect != std::string::npos) {
    if (curColumnCount > 1) {
      const std::string colsTag = "<w:cols w:num=\"" +
                                  std::to_string(std::clamp(curColumnCount, 2, 3)) +
                                  "\" w:space=\"" +
                                  std::to_string(std::clamp(curColSpaceTwips, 180, 720)) + "\"/>";
      const size_t colsPos = docXml.find("<w:cols", lastSect);
      if (colsPos != std::string::npos) {
        const size_t colsEnd = docXml.find("/>", colsPos);
        if (colsEnd != std::string::npos) {
          docXml.replace(colsPos, (colsEnd + 2) - colsPos, colsTag);
        }
      } else {
        const size_t sectClose = docXml.find("</w:sectPr>", lastSect);
        if (sectClose != std::string::npos) docXml.insert(sectClose, colsTag);
      }
    }
    if (!sectHdrFtrRefs.empty() || curSectionContinuous) {
      std::string prefix = sectHdrFtrRefs;
      if (curSectionContinuous) prefix += "<w:type w:val=\"continuous\"/>";
      docXml.insert(lastSect + std::strlen("<w:sectPr>"), prefix);
    }
  }
  // Assemble the complete OOXML .docx package from minidocx's serialized DOM + media/chart parts
  const std::string rootRels =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
      "<Relationship Id=\"rId1\" "
      "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" "
      "Target=\"word/document.xml\"/>"
      "</Relationships>";

  const std::string docRels =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
      "<Relationship Id=\"rId2\" "
      "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/settings\" "
      "Target=\"settings.xml\"/>" +
      extraDocRels + "</Relationships>";

  std::string contentTypes =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
      "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
      "<Default Extension=\"xml\" ContentType=\"application/xml\"/>";
  if (hasPng) {
    contentTypes += "<Default Extension=\"png\" ContentType=\"image/png\"/>";
  }
  if (hasXlsx) {
    contentTypes +=
        "<Default Extension=\"xlsx\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet\"/>";
  }
  contentTypes +=
      "<Override PartName=\"/word/document.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml\"/>"
      "<Override PartName=\"/word/settings.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.wordprocessingml.settings+xml\"/>" +
      extraContentTypes + "</Types>";

  std::vector<ooxml::ZipEntry> entries;
  entries.reserve(5 + extraEntries.size());
  entries.push_back({"[Content_Types].xml", contentTypes});
  entries.push_back({"_rels/.rels", rootRels});
  entries.push_back({"word/_rels/document.xml.rels", docRels});
  entries.push_back({"word/document.xml", std::move(docXml)});
  entries.push_back({"word/settings.xml", md.GetSettingsXml()});
  for (auto& e : extraEntries) entries.push_back(std::move(e));

  const std::string docxBytes = ooxml::buildZipBytes(entries);
  std::wstring why;
  const std::vector<std::string> req = {"[Content_Types].xml", "_rels/.rels", "word/document.xml"};
  if (!atomic_io::writeFileBytesAtomic(outPath, docxBytes.data(), docxBytes.size(), req, &why)) {
    throw std::runtime_error("无法写入 Word 文档：" + outPath + "（" +
                             narrowUtf8(why.empty() ? L"未知原因" : why) + "）");
  }
  return stats;
}

}  // namespace tr
