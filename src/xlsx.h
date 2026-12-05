#pragma once
// Minimal, dependency-free XLSX writer.
//
// Produces a valid OOXML workbook with one worksheet, all cells written as inline strings
// (matching how paddlex's tablepyxl path materialises every cell as a string). ZIP entries are
// stored (method 0) so no compression library is needed.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace tr {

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

// Approximate display width in Excel character units (CJK counts as 2).
inline int displayWidth(const std::string& s) {
  int w = 0;
  for (size_t i = 0; i < s.size();) {
    unsigned char c = s[i];
    if (c < 0x80) {
      ++w;
      ++i;
    } else {
      int len = (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1;
      w += 2;
      i += len;
    }
  }
  return w;
}

}  // namespace xlsx_detail

// rows[r][c] is the cell text. Missing/short rows are treated as empty.
inline void writeXlsx(const std::string& path, const std::vector<std::vector<std::string>>& rows,
                      const std::string& sheetName = "Sheet1") {
  using namespace xlsx_detail;

  int maxCols = 0;
  for (const auto& r : rows) maxCols = std::max(maxCols, (int)r.size());

  std::vector<int> widths(std::max(0, maxCols), 0);
  for (const auto& r : rows) {
    for (size_t c = 0; c < r.size(); ++c) {
      widths[c] = std::max(widths[c], displayWidth(r[c]));
    }
  }

  std::string sheet;
  sheet += "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n";
  sheet += "<worksheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">";
  sheet += "<dimension ref=\"A1:" + colName(std::max(0, maxCols - 1)) +
           std::to_string(std::max<size_t>(1, rows.size())) + "\"/>";
  if (!widths.empty()) {
    sheet += "<cols>";
    for (int c = 0; c < maxCols; ++c) {
      int w = std::clamp(widths[c] + 2, 8, 60);
      sheet += "<col min=\"" + std::to_string(c + 1) + "\" max=\"" + std::to_string(c + 1) +
               "\" width=\"" + std::to_string(w) + "\" customWidth=\"1\"/>";
    }
    sheet += "</cols>";
  }
  sheet += "<sheetData>";
  for (size_t r = 0; r < rows.size(); ++r) {
    sheet += "<row r=\"" + std::to_string(r + 1) + "\">";
    for (size_t c = 0; c < rows[r].size(); ++c) {
      if (rows[r][c].empty()) continue;
      sheet += "<c r=\"" + colName((int)c) + std::to_string(r + 1) + "\" t=\"inlineStr\"><is><t xml:space=\"preserve\">";
      sheet += xmlEscape(rows[r][c]);
      sheet += "</t></is></c>";
    }
    sheet += "</row>";
  }
  sheet += "</sheetData></worksheet>";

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

  std::string styles =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
      "<styleSheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">"
      "<fonts count=\"1\"><font><sz val=\"11\"/><name val=\"Calibri\"/></font></fonts>"
      "<fills count=\"2\"><fill><patternFill patternType=\"none\"/></fill>"
      "<fill><patternFill patternType=\"gray125\"/></fill></fills>"
      "<borders count=\"1\"><border><left/><right/><top/><bottom/><diagonal/></border></borders>"
      "<cellStyleXfs count=\"1\"><xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"0\"/></cellStyleXfs>"
      "<cellXfs count=\"1\"><xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"0\" xfId=\"0\"/></cellXfs>"
      "</styleSheet>";

  std::vector<ZipEntry> entries = {
      {"[Content_Types].xml", contentTypes},
      {"_rels/.rels", rootRels},
      {"xl/workbook.xml", workbook},
      {"xl/_rels/workbook.xml.rels", workbookRels},
      {"xl/styles.xml", styles},
      {"xl/worksheets/sheet1.xml", sheet},
  };

  std::string out;
  std::vector<uint32_t> centralOffsets;
  for (auto& e : entries) {
    e.crc = crc32(e.data.data(), e.data.size());
    e.offset = (uint32_t)out.size();
    // Local file header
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

  std::ofstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot write xlsx: " + path);
  f.write(out.data(), (std::streamsize)out.size());
}

}  // namespace tr
