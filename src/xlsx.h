#pragma once
// Minimal, dependency-free XLSX writer.
//
// Produces a valid OOXML workbook with one worksheet, all cells written as inline strings
// (matching how paddlex's tablepyxl path materialises every cell as a string). ZIP entries are
// stored (method 0) so no compression library is needed.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <stdexcept>
#include <string>
#include <vector>

#include "win_path.h"

namespace tr {

// Merge information for one grid cell. A cell is either the anchor of a merge
// (anchorRow < 0) or hidden underneath one (anchorRow/anchorCol point at the anchor).
struct CellSpan {
  int rowspan = 1;
  int colspan = 1;
  int anchorRow = -1;
  int anchorCol = -1;
};

namespace xlsx_detail {

inline uint32_t crc32(const void* data, size_t len) {
  static uint32_t table[256];
  static bool init = false;
  if (!init) {
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      table[i] = c;
    }
    init = true;
  }
  uint32_t crc = 0xFFFFFFFFu;
  const uint8_t* p = (const uint8_t*)data;
  for (size_t i = 0; i < len; ++i) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
  return crc ^ 0xFFFFFFFFu;
}

inline void put16(std::string& s, uint16_t v) {
  s.push_back((char)(v & 0xFF));
  s.push_back((char)((v >> 8) & 0xFF));
}
inline void put32(std::string& s, uint32_t v) {
  for (int i = 0; i < 4; ++i) s.push_back((char)((v >> (8 * i)) & 0xFF));
}

struct ZipEntry {
  std::string name;
  std::string data;
  uint32_t crc = 0;
  uint32_t offset = 0;
};

// UTF-8 -> XML-escaped text (also escapes characters outside the XML 1.0 range).
inline std::string xmlEscape(const std::string& in) {
  std::string out;
  out.reserve(in.size() + 16);
  size_t i = 0;
  while (i < in.size()) {
    unsigned char c = in[i];
    if (c == '&') { out += "&amp;"; i++; }
    else if (c == '<') { out += "&lt;"; i++; }
    else if (c == '>') { out += "&gt;"; i++; }
    else if (c == '"') { out += "&quot;"; i++; }
    else if (c == '\'') { out += "&apos;"; i++; }
    // A line break inside a cell (OCR text spanning two lines) must survive as a
    // character reference: a raw newline in element content is normalised away.
    else if (c == '\n') { out += "&#10;"; i++; }
    else if (c < 0x20) { i++; }  // strip control chars
    else if (c < 0x80) { out.push_back((char)c); i++; }
    else {
      // Copy a full UTF-8 sequence.
      int len = (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1;
      if (i + len > in.size()) break;
      out.append(in, i, len);
      i += len;
    }
  }
  return out;
}

inline std::string colName(int col0) {  // 0-based -> A, B, ... AA
  std::string s;
  int n = col0;
  while (true) {
    s.insert(s.begin(), (char)('A' + n % 26));
    n = n / 26 - 1;
    if (n < 0) break;
  }
  return s;
}

// Approximate display width in Excel character units (CJK counts as 2). A cell
// with line breaks is only as wide as its longest line.
inline int displayWidth(const std::string& s) {
  int w = 0, line = 0;
  for (size_t i = 0; i < s.size();) {
    unsigned char c = s[i];
    if (c == '\n') {
      w = std::max(w, line);
      line = 0;
      ++i;
    } else if (c < 0x80) {
      ++line;
      ++i;
    } else {
      int len = (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1;
      line += 2;
      i += len;
    }
  }
  return std::max(w, line);
}

}  // namespace xlsx_detail

// Sheet geometry in Excel's own units. Empty vectors mean "derive from the text".
struct SheetLayout {
  std::vector<int> colWidth;   // Excel character widths
  std::vector<int> rowHeight;  // points

  // Keeps the proportions of the source image: Excel's default column is ~7 px and
  // its default row is 15 pt (20 px) at 96 DPI.
  static SheetLayout fromPixels(const std::vector<double>& colPx,
                                const std::vector<double>& rowPx) {
    SheetLayout l;
    for (double px : colPx)
      l.colWidth.push_back((int)std::clamp(std::lround(px / 7.0), 4L, 80L));
    for (double px : rowPx)
      l.rowHeight.push_back((int)std::clamp(std::lround(px * 0.75), 12L, 240L));
    return l;
  }
};

// Optional formatting upgrades for user-facing exports. Defaults stay false so
// Golden Test cell-by-cell string comparison remains bit-compatible.
struct XlsxOptions {
  bool smartTypes = false;   // write numbers/percentages/amounts as native numeric cells
  bool visualStyle = false;  // thin borders, shaded bold header row, alignment & wrapping
};

// One worksheet for the multi-sheet writer. Pointers must outlive the call.
struct SheetSpec {
  std::string name;
  const std::vector<std::vector<std::string>>* rows = nullptr;
  const std::vector<std::vector<CellSpan>>* spans = nullptr;
  const SheetLayout* layout = nullptr;
};

namespace xlsx_detail {

struct ParsedNumber {
  bool ok = false;
  double value = 0.0;
  bool isPercent = false;
  bool hasCommaOrCurrency = false;
};

// Recognizes plain integers, decimals, percentages, and comma/currency amounts while
// keeping leading-zero codes (e.g. "00123") and >=12-digit IDs as text.
inline ParsedNumber tryParseExcelNumber(const std::string& raw) {
  ParsedNumber out;
  size_t b = 0, e = raw.size();
  while (b < e && (raw[b] == ' ' || raw[b] == '\t')) ++b;
  while (e > b && (raw[e - 1] == ' ' || raw[e - 1] == '\t')) --e;
  if (b >= e) return out;

  std::string s = raw.substr(b, e - b);
  if (s.rfind("¥", 0) == 0) {
    s.erase(0, 2);
    out.hasCommaOrCurrency = true;
  } else if (s.rfind("￥", 0) == 0) {
    s.erase(0, 3);
    out.hasCommaOrCurrency = true;
  } else if (!s.empty() && s[0] == '$') {
    s.erase(0, 1);
    out.hasCommaOrCurrency = true;
  }
  while (!s.empty() && s[0] == ' ') s.erase(0, 1);
  if (s.empty()) return out;

  if (s.back() == '%') {
    out.isPercent = true;
    s.pop_back();
    while (!s.empty() && s.back() == ' ') s.pop_back();
  }
  if (s.empty()) return out;

  std::string clean;
  clean.reserve(s.size());
  int intDigits = 0;
  bool seenDot = false;
  size_t startIdx = (s[0] == '+' || s[0] == '-') ? 1 : 0;
  if (startIdx == 1) clean.push_back(s[0]);
  if (startIdx >= s.size()) return out;

  // Reject leading-zero codes like "00123" (allow "0" or "0.xxx").
  if (s[startIdx] == '0' && startIdx + 1 < s.size() && s[startIdx + 1] != '.') return out;

  for (size_t i = startIdx; i < s.size(); ++i) {
    const char ch = s[i];
    if (ch >= '0' && ch <= '9') {
      clean.push_back(ch);
      if (!seenDot) ++intDigits;
    } else if (ch == '.') {
      if (seenDot) return out;
      seenDot = true;
      clean.push_back(ch);
    } else if (ch == ',' && !seenDot) {
      out.hasCommaOrCurrency = true;
    } else {
      return out;
    }
  }
  if (intDigits == 0 && !seenDot) return out;
  if (intDigits >= 12) return out;  // preserve IDs/phone/account numbers as text

  char* endPtr = nullptr;
  double v = std::strtod(clean.c_str(), &endPtr);
  if (!endPtr || *endPtr != '\0' || !std::isfinite(v)) return out;
  if (out.isPercent) v /= 100.0;
  out.ok = true;
  out.value = v;
  return out;
}

inline std::string buildStylesXml() {
  return "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
         "<styleSheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">"
         "<fonts count=\"2\">"
         "<font><sz val=\"11\"/><name val=\"Calibri\"/></font>"
         "<font><b/><sz val=\"11\"/><name val=\"Calibri\"/></font>"
         "</fonts>"
         "<fills count=\"3\">"
         "<fill><patternFill patternType=\"none\"/></fill>"
         "<fill><patternFill patternType=\"gray125\"/></fill>"
         "<fill><patternFill patternType=\"solid\"><fgColor rgb=\"FFEDF2F7\"/></patternFill></fill>"
         "</fills>"
         "<borders count=\"2\">"
         "<border><left/><right/><top/><bottom/><diagonal/></border>"
         "<border>"
         "<left style=\"thin\"><color rgb=\"FFD0D7DE\"/></left>"
         "<right style=\"thin\"><color rgb=\"FFD0D7DE\"/></right>"
         "<top style=\"thin\"><color rgb=\"FFD0D7DE\"/></top>"
         "<bottom style=\"thin\"><color rgb=\"FFD0D7DE\"/></bottom>"
         "<diagonal/></border>"
         "</borders>"
         "<cellStyleXfs count=\"1\"><xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"0\"/></cellStyleXfs>"
         "<cellXfs count=\"7\">"
         "<xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"0\" xfId=\"0\"/>"
         "<xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"0\" xfId=\"0\" applyAlignment=\"1\">"
         "<alignment wrapText=\"1\" vertical=\"center\"/></xf>"
         "<xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"1\" xfId=\"0\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment wrapText=\"1\" vertical=\"center\"/></xf>"
         "<xf numFmtId=\"0\" fontId=\"1\" fillId=\"2\" borderId=\"1\" xfId=\"0\" applyFont=\"1\" applyFill=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"center\" vertical=\"center\" wrapText=\"1\"/></xf>"
         "<xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"1\" xfId=\"0\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"right\" vertical=\"center\"/></xf>"
         "<xf numFmtId=\"10\" fontId=\"0\" fillId=\"0\" borderId=\"1\" xfId=\"0\" applyNumberFormat=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"right\" vertical=\"center\"/></xf>"
         "<xf numFmtId=\"4\" fontId=\"0\" fillId=\"0\" borderId=\"1\" xfId=\"0\" applyNumberFormat=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"right\" vertical=\"center\"/></xf>"
         "</cellXfs>"
         "</styleSheet>";
}

// Builds the <worksheet> XML for one table (shared by the single- and multi-sheet writers).
inline std::string buildWorksheetXml(const std::vector<std::vector<std::string>>& rows,
                                     const std::vector<std::vector<CellSpan>>* spans,
                                     const SheetLayout* layout,
                                     const XlsxOptions& opt = XlsxOptions{}) {
  int maxCols = 0;
  for (const auto& r : rows) maxCols = std::max(maxCols, (int)r.size());

  auto spanAt = [&](size_t r, size_t c) -> CellSpan {
    if (!spans || r >= spans->size() || c >= (*spans)[r].size()) return {};
    return (*spans)[r][c];
  };
  auto isCovered = [&](size_t r, size_t c) { return spanAt(r, c).anchorRow >= 0; };

  std::vector<int> widths(std::max(0, maxCols), 0);
  for (const auto& r : rows) {
    for (size_t c = 0; c < r.size(); ++c) {
      widths[c] = std::max(widths[c], displayWidth(r[c]));
    }
  }
  if (layout) {
    for (size_t c = 0; c < widths.size() && c < layout->colWidth.size(); ++c)
      widths[c] = layout->colWidth[c];
  }

  std::string sheet;
  sheet += "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n";
  sheet += "<worksheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">";
  sheet += "<dimension ref=\"A1:" + colName(std::max(0, maxCols - 1)) +
           std::to_string(std::max<size_t>(1, rows.size())) + "\"/>";
  if (!widths.empty()) {
    sheet += "<cols>";
    for (int c = 0; c < maxCols; ++c) {
      // Layout widths are already in Excel units; text-derived ones need a little padding.
      int w = layout ? std::clamp(widths[c], 4, 255) : std::clamp(widths[c] + 2, 8, 60);
      sheet += "<col min=\"" + std::to_string(c + 1) + "\" max=\"" + std::to_string(c + 1) +
               "\" width=\"" + std::to_string(w) + "\" customWidth=\"1\"/>";
    }
    sheet += "</cols>";
  }
  sheet += "<sheetData>";
  for (size_t r = 0; r < rows.size(); ++r) {
    sheet += "<row r=\"" + std::to_string(r + 1) + "\"";
    if (layout && r < layout->rowHeight.size())
      sheet += " ht=\"" + std::to_string(layout->rowHeight[r]) + "\" customHeight=\"1\"";
    sheet += ">";
    for (size_t c = 0; c < rows[r].size(); ++c) {
      if (isCovered(r, c)) {
        if (opt.visualStyle) {
          const int st = (r == 0) ? 3 : 2;
          sheet += "<c r=\"" + colName((int)c) + std::to_string(r + 1) + "\" s=\"" +
                   std::to_string(st) + "\"/>";
        }
        continue;
      }
      if (rows[r][c].empty()) {
        if (opt.visualStyle) {
          const int st = (r == 0) ? 3 : 2;
          sheet += "<c r=\"" + colName((int)c) + std::to_string(r + 1) + "\" s=\"" +
                   std::to_string(st) + "\"/>";
        }
        continue;
      }
      const std::string ref = colName((int)c) + std::to_string(r + 1);
      if (opt.smartTypes && r > 0) {
        const ParsedNumber pn = tryParseExcelNumber(rows[r][c]);
        if (pn.ok) {
          int st = 0;
          if (opt.visualStyle)
            st = pn.isPercent ? 5 : (pn.hasCommaOrCurrency ? 6 : 4);
          else if (pn.isPercent)
            st = 5;
          char numBuf[64];
          std::snprintf(numBuf, sizeof(numBuf), "%.15g", pn.value);
          sheet += "<c r=\"" + ref + "\"" +
                   (st > 0 ? (" s=\"" + std::to_string(st) + "\"") : "") +
                   "><v>" + numBuf + "</v></c>";
          continue;
        }
      }
      // Multi-line text (an OCR cell that had a <br>) needs wrapText or Excel
      // renders it on one line and clips the rest.
      const bool multiline = rows[r][c].find('\n') != std::string::npos;
      int st = multiline ? 1 : 0;
      if (opt.visualStyle) st = (r == 0) ? 3 : 2;
      sheet += "<c r=\"" + ref + "\"" +
               (st > 0 ? (" s=\"" + std::to_string(st) + "\"") : "") +
               " t=\"inlineStr\"><is><t xml:space=\"preserve\">";
      sheet += xmlEscape(rows[r][c]);
      sheet += "</t></is></c>";
    }
    sheet += "</row>";
  }
  sheet += "</sheetData>";
  if (spans) {
    std::string merges;
    int mergeCount = 0;
    for (size_t r = 0; r < spans->size(); ++r) {
      for (size_t c = 0; c < (*spans)[r].size(); ++c) {
        const CellSpan& s = (*spans)[r][c];
        if (s.anchorRow >= 0 || (s.rowspan == 1 && s.colspan == 1)) continue;
        int r2 = std::min((int)r + s.rowspan, (int)rows.size());
        int c2 = std::min((int)c + s.colspan, maxCols);
        if (r2 - (int)r < 2 && c2 - (int)c < 2) continue;
        merges += "<mergeCell ref=\"" + colName((int)c) + std::to_string(r + 1) + ":" +
                  colName(c2 - 1) + std::to_string(r2) + "\"/>";
        ++mergeCount;
      }
    }
    if (mergeCount > 0)
      sheet += "<mergeCells count=\"" + std::to_string(mergeCount) + "\">" + merges +
               "</mergeCells>";
  }
  sheet += "</worksheet>";
  return sheet;
}

// Writes a complete ZIP package from the given entries.
inline void writeZipFile(const std::string& path, std::vector<ZipEntry>& entries) {
  std::string out;
  for (auto& e : entries) {
    e.crc = crc32(e.data.data(), e.data.size());
    e.offset = (uint32_t)out.size();
    put32(out, 0x04034b50);
    put16(out, 20);        // version needed
    put16(out, 0x0800);    // flags: UTF-8 names
    put16(out, 0);         // method: store
    put16(out, 0);         // mod time
    put16(out, 0x21);      // mod date (1980-01-01)
    put32(out, e.crc);
    put32(out, (uint32_t)e.data.size());
    put32(out, (uint32_t)e.data.size());
    put16(out, (uint16_t)e.name.size());
    put16(out, 0);
    out += e.name;
    out += e.data;
  }
  uint32_t centralStart = (uint32_t)out.size();
  for (const auto& e : entries) {
    put32(out, 0x02014b50);
    put16(out, 20);
    put16(out, 20);
    put16(out, 0x0800);
    put16(out, 0);
    put16(out, 0);
    put16(out, 0x21);
    put32(out, e.crc);
    put32(out, (uint32_t)e.data.size());
    put32(out, (uint32_t)e.data.size());
    put16(out, (uint16_t)e.name.size());
    put16(out, 0);
    put16(out, 0);
    put16(out, 0);
    put16(out, 0);
    put32(out, 0);
    put32(out, e.offset);
    out += e.name;
  }
  uint32_t centralSize = (uint32_t)out.size() - centralStart;
  put32(out, 0x06054b50);
  put16(out, 0);
  put16(out, 0);
  put16(out, (uint16_t)entries.size());
  put16(out, (uint16_t)entries.size());
  put32(out, centralSize);
  put32(out, centralStart);
  put16(out, 0);

  std::wstring why;
  if (!writeFileBytes(path, out.data(), out.size(), &why))
    throw std::runtime_error("无法写入 xlsx：" + path + "（" +
                             narrowUtf8(why.empty() ? L"未知原因" : why) + "）");
}

}  // namespace xlsx_detail

// rows[r][c] is the cell text. Missing/short rows are treated as empty. `spans`, when
// given, is the same shape as `rows` and marks merged ranges (covered cells are skipped).
inline void writeXlsx(const std::string& path, const std::vector<std::vector<std::string>>& rows,
                      const std::string& sheetName = "Sheet1",
                      const std::vector<std::vector<CellSpan>>* spans = nullptr,
                      const SheetLayout* layout = nullptr,
                      const XlsxOptions& opt = XlsxOptions{}) {
  using namespace xlsx_detail;
  std::string sheet = buildWorksheetXml(rows, spans, layout, opt);

  std::string contentTypes =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
      "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
      "<Default Extension=\"xml\" ContentType=\"application/xml\"/>"
      "<Override PartName=\"/xl/workbook.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml\"/>"
      "<Override PartName=\"/xl/worksheets/sheet1.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml\"/>"
      "<Override PartName=\"/xl/styles.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml\"/>"
      "</Types>";

  std::string rootRels =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
      "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"xl/workbook.xml\"/>"
      "</Relationships>";

  std::string workbook =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<workbook xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\" "
      "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
      "<sheets><sheet name=\"" + xmlEscape(sheetName) + "\" sheetId=\"1\" r:id=\"rId1\"/></sheets></workbook>";

  std::string workbookRels =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
      "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" Target=\"worksheets/sheet1.xml\"/>"
      "<Relationship Id=\"rId2\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles\" Target=\"styles.xml\"/>"
      "</Relationships>";

  std::string styles = buildStylesXml();

  std::vector<ZipEntry> entries = {
      {"[Content_Types].xml", contentTypes},
      {"_rels/.rels", rootRels},
      {"xl/workbook.xml", workbook},
      {"xl/_rels/workbook.xml.rels", workbookRels},
      {"xl/styles.xml", styles},
      {"xl/worksheets/sheet1.xml", sheet},
  };

  xlsx_detail::writeZipFile(path, entries);
}

// Writes one workbook with one worksheet per spec.
inline void writeXlsxMultiSheet(const std::string& path,
                                const std::vector<SheetSpec>& sheets,
                                const XlsxOptions& opt = XlsxOptions{}) {
  using namespace xlsx_detail;
  if (sheets.empty()) throw std::runtime_error("没有可写入的工作表");

  auto lower = [](std::wstring s) {
    for (wchar_t& c : s) c = (wchar_t)towlower(c);
    return s;
  };
  std::vector<std::wstring> usedNames;

  std::string contentTypes =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
      "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
      "<Default Extension=\"xml\" ContentType=\"application/xml\"/>"
      "<Override PartName=\"/xl/workbook.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml\"/>"
      "<Override PartName=\"/xl/styles.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml\"/>";
  std::string workbook =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<workbook xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\" "
      "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\"><sheets>";
  std::string workbookRels =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">";
  std::vector<ZipEntry> sheetEntries;

  for (size_t i = 0; i < sheets.size(); ++i) {
    const SheetSpec& spec = sheets[i];
    if (!spec.rows) throw std::runtime_error("工作表缺少数据");
    // Excel: max 31 UTF-16 chars, no : \ / ? * [ ], no leading/trailing apostrophe,
    // unique names, and "History" is reserved.
    std::wstring w = widenUtf8(spec.name);
    for (wchar_t& c : w) {
      if (c == L':' || c == L'\\' || c == L'/' || c == L'?' || c == L'*' || c == L'[' ||
          c == L']')
        c = L'_';
    }
    while (!w.empty() && (w.back() == L' ' || w.back() == L'\'')) w.pop_back();
    while (!w.empty() && (w.front() == L' ' || w.front() == L'\'')) w.erase(w.begin());
    if (w.size() > 31) w.resize(31);
    if (w.empty() || lower(w) == L"history") w = L"Sheet" + std::to_wstring(i + 1);

    std::wstring candidate = w;
    for (int suffix = 2;; ++suffix) {
      bool taken = false;
      for (const auto& n : usedNames)
        if (lower(n) == lower(candidate)) {
          taken = true;
          break;
        }
      if (!taken) break;
      const std::wstring tag = L" (" + std::to_wstring(suffix) + L")";
      candidate = w;
      if (candidate.size() + tag.size() > 31) candidate.resize(31 - tag.size());
      candidate += tag;
    }
    usedNames.push_back(candidate);
    const std::string name = narrowUtf8(candidate);

    const std::string target = "worksheets/sheet" + std::to_string(i + 1) + ".xml";
    const std::string rid = "rId" + std::to_string(i + 1);
    workbook += "<sheet name=\"" + xmlEscape(name) + "\" sheetId=\"" + std::to_string(i + 1) +
                "\" r:id=\"" + rid + "\"/>";
    workbookRels += "<Relationship Id=\"" + rid +
                    "\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" Target=\"" +
                    target + "\"/>";
    contentTypes += "<Override PartName=\"/xl/" + target +
                    "\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml\"/>";
    sheetEntries.push_back({"xl/" + target, buildWorksheetXml(*spec.rows, spec.spans, spec.layout, opt)});
  }

  workbook += "</sheets></workbook>";
  workbookRels += "<Relationship Id=\"rId" + std::to_string(sheets.size() + 1) +
                  "\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles\" Target=\"styles.xml\"/>"
                  "</Relationships>";
  contentTypes += "</Types>";

  const std::string rootRels =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
      "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"xl/workbook.xml\"/>"
      "</Relationships>";
  const std::string styles = buildStylesXml();

  std::vector<ZipEntry> entries = {
      {"[Content_Types].xml", contentTypes},
      {"_rels/.rels", rootRels},
      {"xl/workbook.xml", workbook},
      {"xl/_rels/workbook.xml.rels", workbookRels},
      {"xl/styles.xml", styles},
  };
  for (auto& e : sheetEntries) entries.push_back(std::move(e));
  writeZipFile(path, entries);
}

}  // namespace tr
