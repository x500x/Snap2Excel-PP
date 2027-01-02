#pragma once
// Tabular recognition result exporters:
//   - Excel (.xlsx)      -> via xlsx.h (native spreadsheet)
//   - Markdown (.md)     -> pipe tables
//   - Plain Text (.txt)  -> TSV
//   - Table-only (.docx) -> delegates to doc_docx.h (writeRichDocx) so all Word OOXML
//                           generation lives exclusively in the .docx module.
#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string>
#include <vector>

#include "atomic_export.h"
#include "doc_docx.h"
#include "win_path.h"
#include "xlsx.h"

namespace tr {

enum class ExportFormat {
  Xlsx = 0,
  Docx = 1,
  Markdown = 2,
  PlainText = 3,
};

inline ExportFormat detectExportFormat(const std::string& path) {
  const size_t dot = path.find_last_of('.');
  if (dot == std::string::npos) return ExportFormat::Xlsx;
  std::string ext = path.substr(dot + 1);
  for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (ext == "docx") return ExportFormat::Docx;
  if (ext == "md" || ext == "markdown") return ExportFormat::Markdown;
  if (ext == "txt" || ext == "tsv") return ExportFormat::PlainText;
  return ExportFormat::Xlsx;
}

namespace export_detail {

inline void writeUtf8File(const std::string& path, const std::string& content) {
  std::wstring why;
  if (!atomic_io::writeFileBytesAtomic(path, content.data(), content.size(), {}, &why)) {
    throw std::runtime_error("无法写入文件：" + path +
                             (why.empty() ? "" : ("（" + narrowUtf8(why) + "）")));
  }
}

inline std::string escapeMdCell(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (c == '|') {
      out += "\\|";
    } else if (c == '\r') {
      continue;
    } else if (c == '\n') {
      out += "<br>";
    } else {
      out.push_back(c);
    }
  }
  return out;
}

inline std::string escapeTxtCell(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    if (c == '\r') continue;
    if (c == '\t' || c == '\n') out.push_back(' ');
    else out.push_back(c);
  }
  return out;
}

}  // namespace export_detail

inline void writeMarkdownTables(const std::string& path, const std::vector<SheetSpec>& sheets) {
  if (sheets.empty()) throw std::runtime_error("没有可导出的表格");
  std::string out;
  for (size_t si = 0; si < sheets.size(); ++si) {
    const SheetSpec& spec = sheets[si];
    if (!spec.rows || spec.rows->empty()) continue;
    if (sheets.size() > 1) {
      if (!out.empty()) out += "\n";
      out += "## " + (spec.name.empty() ? ("Table " + std::to_string(si + 1)) : spec.name) + "\n\n";
    }
    const auto& rows = *spec.rows;
    size_t maxCols = 0;
    for (const auto& r : rows) maxCols = std::max(maxCols, r.size());
    if (maxCols == 0) continue;

    for (size_t r = 0; r < rows.size(); ++r) {
      out += "|";
      for (size_t c = 0; c < maxCols; ++c) {
        std::string val = c < rows[r].size() ? rows[r][c] : "";
        out += " " + export_detail::escapeMdCell(val) + " |";
      }
      out += "\n";
      if (r == 0) {
        out += "|";
        for (size_t c = 0; c < maxCols; ++c) out += " --- |";
        out += "\n";
      }
    }
  }
  export_detail::writeUtf8File(path, out);
}

inline void writePlainTextTables(const std::string& path, const std::vector<SheetSpec>& sheets) {
  if (sheets.empty()) throw std::runtime_error("没有可导出的表格");
  std::string out;
  for (size_t si = 0; si < sheets.size(); ++si) {
    const SheetSpec& spec = sheets[si];
    if (!spec.rows || spec.rows->empty()) continue;
    if (sheets.size() > 1) {
      if (!out.empty()) out += "\n";
      out += "=== " + (spec.name.empty() ? ("Table " + std::to_string(si + 1)) : spec.name) + " ===\n";
    }
    for (const auto& row : *spec.rows) {
      for (size_t c = 0; c < row.size(); ++c) {
        if (c > 0) out.push_back('\t');
        out += export_detail::escapeTxtCell(row[c]);
      }
      out.push_back('\n');
    }
  }
  export_detail::writeUtf8File(path, out);
}

inline void writeDocxTables(const std::string& path, const std::vector<SheetSpec>& sheets) {
  if (sheets.empty()) throw std::runtime_error("没有可导出的表格");
  RichDocument doc;
  for (size_t si = 0; si < sheets.size(); ++si) {
    const SheetSpec& spec = sheets[si];
    if (!spec.rows || spec.rows->empty()) continue;
    if (sheets.size() > 1) {
      DocBlock h;
      h.kind = DocBlock::Kind::Paragraph;
      h.para.headingLevel = 2;
      h.para.fontSizePt = 13.0;
      h.para.bold = true;
      h.para.text = spec.name.empty() ? ("表格 " + std::to_string(si + 1)) : spec.name;
      doc.blocks.push_back(std::move(h));
    }
    DocBlock tb;
    tb.kind = DocBlock::Kind::Table;
    tb.table.grid = *spec.rows;
    if (spec.spans) tb.table.spans = *spec.spans;
    if (spec.aligns) tb.table.aligns = *spec.aligns;
    if (spec.layout && !spec.layout->colWidth.empty()) {
      tb.table.colPx = spec.layout->colWidth;
    }
    doc.blocks.push_back(std::move(tb));
  }
  if (doc.blocks.empty()) throw std::runtime_error("没有可导出的表格");
  writeRichDocx(path, doc);
}

inline void writeTablesByExtension(const std::string& path,
                                   const std::vector<SheetSpec>& sheets,
                                   const XlsxOptions& opt = XlsxOptions{}) {
  switch (detectExportFormat(path)) {
    case ExportFormat::Docx:
      writeDocxTables(path, sheets);
      return;
    case ExportFormat::Markdown:
      writeMarkdownTables(path, sheets);
      return;
    case ExportFormat::PlainText:
      writePlainTextTables(path, sheets);
      return;
    case ExportFormat::Xlsx:
    default:
      if (sheets.size() == 1 && sheets[0].rows) {
        writeXlsx(path, *sheets[0].rows, sheets[0].name, sheets[0].spans, sheets[0].layout, opt,
                  sheets[0].aligns, sheets[0].cellStyles, sheets[0].cellConf,
                  sheets[0].forceTextMask);
      } else {
        writeXlsxMultiSheet(path, sheets, opt);
      }
      return;
  }
}

}  // namespace tr
