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

#include "atomic_export.h"
#include "financial_value.h"
#include "ooxml_common.h"
#include "win_path.h"

namespace tr {
namespace xlsx_detail {

using ooxml::ZipEntry;
using ooxml::buildZipBytes;
using ooxml::colName;
using ooxml::crc32;
using ooxml::put16;
using ooxml::put32;
using ooxml::writeZipFile;
using ooxml::xmlEscape;

// Approximate display width in Excel character units (11pt Calibri / CJK).
inline double measureLineWidth(const std::string& s, size_t start, size_t end,
                               bool bold = false) {
  double w = 0.0;
  for (size_t i = start; i < end;) {
    unsigned char c = s[i];
    if (c < 0x20) {
      ++i;
    } else if (c < 0x80) {
      if (c == 'W' || c == 'M')
        w += 1.25;
      else if ((c >= 'A' && c <= 'Z') || c == '%' || c == '@' || c == '#' || c == '&')
        w += 1.12;
      else if (c == 'i' || c == 'l' || c == 'I' || c == '.' || c == ',' || c == ':' ||
               c == ';' || c == '!' || c == '|' || c == '\'' || c == ' ' || c == '(' ||
               c == ')' || c == '[' || c == ']')
        w += 0.72;
      else
        w += 1.0;
      ++i;
    } else {
      int len = (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1;
      w += (len == 2) ? 1.15 : 2.25;
      i += (size_t)len;
    }
  }
  return bold ? (w * 1.08) : w;
}

inline double maxLineWidth(const std::string& s, bool bold = false) {
  double best = 0.0;
  size_t pos = 0;
  while (pos <= s.size()) {
    size_t nl = s.find('\n', pos);
    size_t end = (nl == std::string::npos) ? s.size() : nl;
    best = std::max(best, measureLineWidth(s, pos, end, bold));
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  return best;
}

inline int displayWidth(const std::string& s) {
  return (int)std::ceil(maxLineWidth(s, false));
}

// Visual line count when `s` is wrapped inside a cell spanning `colWidthUnits` Excel chars.
inline int countWrappedLines(const std::string& s, double colWidthUnits, bool bold = false) {
  if (s.empty()) return 1;
  const double usableW = std::max(4.0, colWidthUnits - 2.5);
  int lines = 0;
  size_t pos = 0;
  while (pos <= s.size()) {
    size_t nl = s.find('\n', pos);
    size_t end = (nl == std::string::npos) ? s.size() : nl;
    double lw = measureLineWidth(s, pos, end, bold);
    lines += (lw <= 0.0) ? 1 : std::max(1, (int)std::ceil(lw / usableW));
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  return std::max(1, lines);
}

inline bool cellNeedsWrap(const std::string& s, double colWidthUnits, bool bold = false) {
  return s.find('\n') != std::string::npos || countWrappedLines(s, colWidthUnits, bold) > 1;
}

inline std::string fmtMetric(double v) {
  double r = std::round(v * 2.0) / 2.0;
  char buf[32];
  if (std::abs(r - std::round(r)) < 0.01)
    std::snprintf(buf, sizeof(buf), "%.0f", r);
  else
    std::snprintf(buf, sizeof(buf), "%.1f", r);
  return buf;
}

}  // namespace xlsx_detail

// Sheet geometry in Excel's own units. Empty vectors mean "derive from the text".
struct SheetLayout {
  std::vector<double> colWidth;   // Excel character widths
  std::vector<double> rowHeight;  // points

  static SheetLayout fromPixels(const std::vector<double>& colPx,
                                const std::vector<double>& rowPx) {
    SheetLayout l;
    for (double px : colPx)
      l.colWidth.push_back(std::clamp(std::round(px / 7.0), 4.0, 80.0));
    for (double px : rowPx)
      l.rowHeight.push_back(std::clamp(std::round(px * 0.75), 12.0, 240.0));
    return l;
  }

  // Content-aware auto-fit: sizes columns from text (respecting colspan merges and a
  // readable max width), then sizes rows from wrapped line count (respecting rowspan merges).
  // Content- and geometry-aware auto-fit: preserves original image column/row
  // proportions when `colPx`/`rowPx` are available while guaranteeing short labels fit
  // on one line and wrapped paragraphs never clip.
  static SheetLayout autoFit(const std::vector<std::vector<std::string>>& rows,
                             const std::vector<std::vector<CellSpan>>* spans = nullptr,
                             bool boldHeader = false,
                             const std::vector<double>* colPx = nullptr,
                             const std::vector<double>* rowPx = nullptr) {
    constexpr double kMinColW = 8.0;
    constexpr double kMaxColW = 48.0;
    constexpr double kMaxGeomColW = 56.0;
    constexpr double kMergedMaxColW = 24.0;
    constexpr double kShortLabelCap = 18.0;
    constexpr double kColPad = 3.0;
    constexpr double kMinRowH = 22.0;
    constexpr double kMaxRowH = 409.0;
    constexpr double kMaxGeomRowH = 120.0;
    constexpr double kLineH = 16.5;
    constexpr double kRowPad = 8.0;

    SheetLayout out;
    int maxCols = 0;
    for (const auto& r : rows) maxCols = std::max(maxCols, (int)r.size());
    if (rows.empty() || maxCols == 0) return out;

    auto spanAt = [&](size_t r, size_t c) -> CellSpan {
      if (!spans || r >= spans->size() || c >= (*spans)[r].size()) return {};
      return (*spans)[r][c];
    };

    // Pass 1: unmerged (colspan == 1) cells determine base text widths.
    std::vector<double> textColW((size_t)maxCols, 0.0);
    for (size_t r = 0; r < rows.size(); ++r) {
      const bool bold = boldHeader && r == 0;
      for (size_t c = 0; c < rows[r].size(); ++c) {
        if (rows[r][c].empty()) continue;
        CellSpan sp = spanAt(r, c);
        if (sp.anchorRow >= 0 || sp.colspan > 1) continue;
        double need = xlsx_detail::maxLineWidth(rows[r][c], bold) + kColPad;
        textColW[c] = std::max(textColW[c], std::clamp(need, kMinColW, kMaxColW));
      }
    }

    bool useGeomCols = colPx && (int)colPx->size() == maxCols;
    double totalColPx = 0.0;
    if (useGeomCols) {
      for (double px : *colPx) {
        if (px <= 0.0) {
          useGeomCols = false;
          break;
        }
        totalColPx += px;
      }
    }

    out.colWidth.assign((size_t)maxCols, kMinColW);
    if (useGeomCols && totalColPx > 0.0) {
      std::vector<double> ratios;
      ratios.reserve((size_t)maxCols);
      double sumBase = 0.0;
      for (int c = 0; c < maxCols; ++c) {
        double bw = textColW[(size_t)c] > 0.0 ? textColW[(size_t)c] : kMinColW;
        sumBase += bw;
        if (textColW[(size_t)c] > 0.0) ratios.push_back((*colPx)[(size_t)c] / textColW[(size_t)c]);
      }
      double pxPerChar = 7.5;
      if (!ratios.empty()) {
        std::sort(ratios.begin(), ratios.end());
        pxPerChar = ratios[ratios.size() / 2];
      } else {
        pxPerChar = totalColPx / std::clamp(sumBase, 40.0, 120.0);
      }
      pxPerChar = std::max(2.0, pxPerChar);
      for (int c = 0; c < maxCols; ++c) {
        double geomW = std::clamp((*colPx)[(size_t)c] / pxPerChar, kMinColW, kMaxGeomColW);
        double shortNeed = std::min(textColW[(size_t)c], kShortLabelCap);
        out.colWidth[(size_t)c] = std::max(geomW, shortNeed);
      }
    } else {
      for (int c = 0; c < maxCols; ++c) {
        out.colWidth[(size_t)c] = std::max(kMinColW, textColW[(size_t)c]);
      }
    }

    // Pass 2: horizontally merged cells gently widen spanned columns for short values
    // (capped at kMergedMaxColW per column so long paragraphs wrap instead of stretching).
    for (size_t r = 0; r < rows.size(); ++r) {
      const bool bold = boldHeader && r == 0;
      for (size_t c = 0; c < rows[r].size(); ++c) {
        if (rows[r][c].empty()) continue;
        CellSpan sp = spanAt(r, c);
        if (sp.anchorRow >= 0 || sp.colspan <= 1) continue;
        int cEnd = std::min(maxCols, (int)c + sp.colspan);
        if (cEnd - (int)c <= 1) continue;
        double need = xlsx_detail::maxLineWidth(rows[r][c], bold) + kColPad;
        if (need > 40.0) continue;  // long merged paragraphs should wrap cleanly
        double sumW = 0.0;
        for (int cc = (int)c; cc < cEnd; ++cc) sumW += out.colWidth[(size_t)cc];
        double deficit = need - sumW;
        while (deficit > 0.25) {
          int growable = 0;
          for (int cc = (int)c; cc < cEnd; ++cc) {
            if (out.colWidth[(size_t)cc] < kMergedMaxColW - 0.01) ++growable;
          }
          if (growable == 0) break;
          double share = deficit / (double)growable;
          double added = 0.0;
          for (int cc = (int)c; cc < cEnd; ++cc) {
            double room = kMergedMaxColW - out.colWidth[(size_t)cc];
            if (room <= 0.01) continue;
            double delta = std::min(room, share);
            out.colWidth[(size_t)cc] += delta;
            added += delta;
          }
          if (added <= 0.01) break;
          deficit -= added;
        }
      }
    }
    for (double& w : out.colWidth) w = std::round(w * 2.0) / 2.0;

    // Pass 3: row heights from wrapped line counts (single-row first, then rowspan merges).
    out.rowHeight.assign(rows.size(), kMinRowH);
    for (size_t r = 0; r < rows.size(); ++r) {
      const bool bold = boldHeader && r == 0;
      for (size_t c = 0; c < rows[r].size(); ++c) {
        if (rows[r][c].empty()) continue;
        CellSpan sp = spanAt(r, c);
        if (sp.anchorRow >= 0 || sp.rowspan > 1) continue;
        int cEnd = std::min(maxCols, (int)c + std::max(1, sp.colspan));
        double spanW = 0.0;
        for (int cc = (int)c; cc < cEnd; ++cc) spanW += out.colWidth[(size_t)cc];
        int lines = xlsx_detail::countWrappedLines(rows[r][c], spanW, bold);
        double needH = std::clamp(lines * kLineH + kRowPad, kMinRowH, kMaxRowH);
        out.rowHeight[r] = std::max(out.rowHeight[r], needH);
      }
    }
    for (size_t r = 0; r < rows.size(); ++r) {
      const bool bold = boldHeader && r == 0;
      for (size_t c = 0; c < rows[r].size(); ++c) {
        if (rows[r][c].empty()) continue;
        CellSpan sp = spanAt(r, c);
        if (sp.anchorRow >= 0 || sp.rowspan <= 1) continue;
        int cEnd = std::min(maxCols, (int)c + std::max(1, sp.colspan));
        int rEnd = std::min((int)rows.size(), (int)r + sp.rowspan);
        if (rEnd - (int)r <= 1) continue;
        double spanW = 0.0;
        for (int cc = (int)c; cc < cEnd; ++cc) spanW += out.colWidth[(size_t)cc];
        int lines = xlsx_detail::countWrappedLines(rows[r][c], spanW, bold);
        double needH = lines * kLineH + kRowPad;
        double spanH = 0.0;
        for (int rr = (int)r; rr < rEnd; ++rr) spanH += out.rowHeight[(size_t)rr];
        if (needH > spanH) {
          double extra = (needH - spanH) / (double)(rEnd - (int)r);
          for (int rr = (int)r; rr < rEnd; ++rr)
            out.rowHeight[(size_t)rr] = std::min(kMaxRowH, out.rowHeight[(size_t)rr] + extra);
        }
      }
    }

    // Pass 4: preserve proportional tall rows from original image geometry (e.g. signature boxes)
    // as a minimum floor so form rows keep their visual spacing.
    if (rowPx && rowPx->size() == rows.size()) {
      std::vector<double> posRows;
      posRows.reserve(rowPx->size());
      for (double px : *rowPx) {
        if (px > 0.0) posRows.push_back(px);
      }
      if (posRows.size() == rows.size()) {
        std::sort(posRows.begin(), posRows.end());
        const double baseRowPx = std::max(8.0, posRows[posRows.size() / 4]);
        for (size_t r = 0; r < rows.size(); ++r) {
          double geomH = std::clamp(((*rowPx)[r] / baseRowPx) * 24.0, kMinRowH, kMaxGeomRowH);
          out.rowHeight[r] = std::max(out.rowHeight[r], geomH);
        }
      }
    }
    for (double& h : out.rowHeight) h = std::round(h * 2.0) / 2.0;
    return out;
  }
};

// Optional formatting upgrades for user-facing exports. Defaults stay false so
// Golden Test cell-by-cell string comparison remains bit-compatible.
struct XlsxOptions {
  bool smartTypes = false;        // native numbers, preserved currencies, accounting negatives, %, dates
  bool visualStyle = false;       // source fills/font colors/bold/per-edge & diagonal borders/alignment/wrapping
  bool verifySums = false;        // detect subtotal/total rows & flag mismatches (never alters detail values)
  bool writeSumFormulas = true;   // when verifySums is true, emit =SUM(...) ONLY on exact unambiguous matches; set false to audit without formulas
  bool highlightLowConf = false;  // softly highlight low-confidence (< 0.85) cells for review
  bool freezeHeader = false;      // freeze top header row(s) via <pane state="frozen"/>
  bool printFitWidth = false;     // fit-to-1-page-wide & auto-landscape print setup
};
// One worksheet for the multi-sheet writer. Pointers must outlive the call.
struct SheetSpec {
  std::string name;
  const std::vector<std::vector<std::string>>* rows = nullptr;
  const std::vector<std::vector<CellSpan>>* spans = nullptr;
  const SheetLayout* layout = nullptr;
  const std::vector<std::vector<CellAlign>>* aligns = nullptr;
  const std::vector<std::vector<CellVisualStyle>>* cellStyles = nullptr;
  const std::vector<std::vector<float>>* cellConf = nullptr;
  const std::vector<std::vector<bool>>* forceTextMask = nullptr;  // REV-03: per-cell user preserve-as-text override
};

namespace xlsx_detail {

using CurrencyKind = fin::CurrencyKind;

struct ParsedNumber {
  bool ok = false;
  double value = 0.0;
  bool isPercent = false;
  bool hasCommaOrCurrency = false;
  bool isDate = false;
  bool isAccountingNeg = false;
  bool hasDecimals = false;
  CurrencyKind currency = CurrencyKind::None;
};

// Delegates to unified 3-layer financial parser (src/financial_value.h) so GUI, CLI,
// proofread engine, and XLSX writer share identical protection for IDs, leading zeros,
// ambiguous dates, European decimals, and Chinese scale units.
inline ParsedNumber tryParseExcelNumber(const std::string& raw, bool forceText = false) {
  ParsedNumber out;
  const fin::CellValueLayers v = fin::parseFinancialCell(raw, forceText);
  if (!v.exportAsNumber) return out;
  out.ok = true;
  out.value = v.numericValue;
  out.isPercent = v.isPercent;
  out.hasCommaOrCurrency = v.hasThousandsSep || (v.currency != CurrencyKind::None);
  out.isDate = v.isDate;
  out.isAccountingNeg = v.isAccountingNeg;
  out.hasDecimals = v.hasDecimals;
  out.currency = v.currency;
  return out;
}

// ---------------------------------------------------------------------------
// Financial subtotal / total arithmetic audit (=SUM verification)
// ---------------------------------------------------------------------------
struct SumAuditCell {
  int row = -1;
  int col = -1;
  double actual = 0.0;
  double expected = 0.0;
  bool exactMatch = false;
  bool mismatch = false;
  std::string formula;  // e.g. "SUM(C2:C10)" or "C5+C10" when exactMatch
};

inline bool isTotalLabel(const std::string& raw, bool* isGrandOut = nullptr) {
  return fin::isTotalLabel(raw, isGrandOut);
}

inline bool isNonAdditiveHeader(const std::string& raw) {
  return fin::isNonAdditiveHeader(raw);
}

inline std::vector<SumAuditCell> auditSheetSums(
    const std::vector<std::vector<std::string>>& rows,
    const std::vector<std::vector<CellSpan>>* spans = nullptr) {
  const auto finAudits = fin::auditFinancialSums(rows, spans);
  std::vector<SumAuditCell> out;
  out.reserve(finAudits.size());
  for (const auto& fa : finAudits) {
    if (fa.status == fin::SumCheckStatus::Matched || fa.status == fin::SumCheckStatus::Mismatch) {
      SumAuditCell sc;
      sc.row = fa.row;
      sc.col = fa.col;
      sc.actual = fa.actual;
      sc.expected = fa.expected;
      sc.exactMatch = (fa.status == fin::SumCheckStatus::Matched);
      sc.mismatch = (fa.status == fin::SumCheckStatus::Mismatch);
      sc.formula = fa.formula;
      out.push_back(std::move(sc));
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// Dynamic OOXML Style Registry (deduplicates numFmts / fonts / fills / borders / cellXfs)
// ---------------------------------------------------------------------------
struct StyleRegistry {
  struct CustomNumFmt {
    int id = 164;
    std::string code;
  };
  struct FontSpec {
    bool bold = false;
    int sizePt = 11;
    bool hasColor = false;
    uint32_t rgb = 0;
    bool operator==(const FontSpec& o) const {
      return bold == o.bold && sizePt == o.sizePt && hasColor == o.hasColor && rgb == o.rgb;
    }
  };
  struct FillSpec {
    bool solid = false;
    uint32_t rgb = 0;
    bool operator==(const FillSpec& o) const { return solid == o.solid && rgb == o.rgb; }
  };
  struct BorderSpec {
    uint8_t mask = 0;  // bit0=top, bit1=right, bit2=bottom, bit3=left, bit4=diagDown, bit5=diagUp
    bool operator==(const BorderSpec& o) const { return mask == o.mask; }
  };
  struct XfSpec {
    int numFmtId = 0;
    int fontId = 0;
    int fillId = 0;
    int borderId = 0;
    CellAlign align = CellAlign::Default;  // Default => no horizontal attr
    bool wrapText = false;
    bool operator==(const XfSpec& o) const {
      return numFmtId == o.numFmtId && fontId == o.fontId && fillId == o.fillId &&
             borderId == o.borderId && align == o.align && wrapText == o.wrapText;
    }
  };

  std::vector<CustomNumFmt> numFmts;
  std::vector<FontSpec> fonts;
  std::vector<FillSpec> fills;       // 0=none, 1=gray125 (OOXML required)
  std::vector<BorderSpec> borders;   // 0=none, 1=all4 thin
  std::vector<XfSpec> xfs;           // 0=default

  StyleRegistry() {
    fonts.push_back({false, 11, false, 0});
    fills.push_back({false, 0});
    fills.push_back({false, 0xFFFFFFFFu});  // sentinel for gray125
    borders.push_back({0x00});
    borders.push_back({0x0F});
    xfs.push_back({0, 0, 0, 0, CellAlign::Default, false});
  }

  int internNumFmt(const std::string& code) {
    for (const auto& nf : numFmts) {
      if (nf.code == code) return nf.id;
    }
    const int id = 164 + static_cast<int>(numFmts.size());
    numFmts.push_back({id, code});
    return id;
  }

  int internFont(bool bold, int sizePt, bool hasColor, uint32_t rgb) {
    FontSpec fs{bold, sizePt > 0 ? sizePt : 11, hasColor, hasColor ? (rgb & 0xFFFFFFu) : 0u};
    for (size_t i = 0; i < fonts.size(); ++i) {
      if (fonts[i] == fs) return static_cast<int>(i);
    }
    fonts.push_back(fs);
    return static_cast<int>(fonts.size() - 1);
  }

  int internSolidFill(uint32_t rgb) {
    FillSpec fs{true, rgb & 0xFFFFFFu};
    for (size_t i = 2; i < fills.size(); ++i) {
      if (fills[i] == fs) return static_cast<int>(i);
    }
    fills.push_back(fs);
    return static_cast<int>(fills.size() - 1);
  }

  int internBorder(uint8_t mask) {
    BorderSpec bs{static_cast<uint8_t>(mask & 0x3Fu)};
    for (size_t i = 0; i < borders.size(); ++i) {
      if (borders[i] == bs) return static_cast<int>(i);
    }
    borders.push_back(bs);
    return static_cast<int>(borders.size() - 1);
  }

  int internXf(int numFmtId, int fontId, int fillId, int borderId, CellAlign align, bool wrapText) {
    XfSpec xs{numFmtId, fontId, fillId, borderId, align, wrapText};
    for (size_t i = 0; i < xfs.size(); ++i) {
      if (xfs[i] == xs) return static_cast<int>(i);
    }
    xfs.push_back(xs);
    return static_cast<int>(xfs.size() - 1);
  }

  static std::string hexRgb(uint32_t rgb) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "FF%06X", static_cast<unsigned>(rgb & 0xFFFFFFu));
    return buf;
  }

  int numFmtForParsed(const ParsedNumber& pn) {
    if (pn.isDate) return internNumFmt("yyyy-mm-dd");
    if (pn.isPercent) return pn.hasDecimals ? 10 : 9;
    if (pn.currency != CurrencyKind::None) {
      const char* sym = "";
      switch (pn.currency) {
        case CurrencyKind::Cny: sym = "\"\xC2\xA5\""; break;
        case CurrencyKind::Usd: sym = "\"$\""; break;
        case CurrencyKind::Eur: sym = "\"\xE2\x82\xAC\""; break;
        case CurrencyKind::Gbp: sym = "\"\xC2\xA3\""; break;
        case CurrencyKind::Hkd: sym = "\"HK$\""; break;
        default: break;
      }
      const std::string pat = pn.hasDecimals ? "#,##0.00" : "#,##0";
      if (pn.isAccountingNeg) {
        return internNumFmt(std::string(sym) + pat + ";(" + sym + pat + ")");
      }
      return internNumFmt(std::string(sym) + pat);
    }
    if (pn.isAccountingNeg) {
      return internNumFmt(pn.hasDecimals ? "#,##0.00;(#,##0.00)" : "#,##0;(#,##0)");
    }
    if (pn.hasCommaOrCurrency) return pn.hasDecimals ? 4 : 3;
    return 0;
  }

  std::string toXml() const {
    std::string xml =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
        "<styleSheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">";
    if (!numFmts.empty()) {
      xml += "<numFmts count=\"" + std::to_string(numFmts.size()) + "\">";
      for (const auto& nf : numFmts) {
        xml += "<numFmt numFmtId=\"" + std::to_string(nf.id) + "\" formatCode=\"" +
               xmlEscape(nf.code) + "\"/>";
      }
      xml += "</numFmts>";
    }
    xml += "<fonts count=\"" + std::to_string(fonts.size()) + "\">";
    for (const auto& f : fonts) {
      xml += "<font>";
      if (f.bold) xml += "<b/>";
      xml += "<sz val=\"" + std::to_string(f.sizePt) + "\"/>";
      if (f.hasColor) xml += "<color rgb=\"" + hexRgb(f.rgb) + "\"/>";
      xml += "<name val=\"Calibri\"/></font>";
    }
    xml += "</fonts>";
    xml += "<fills count=\"" + std::to_string(fills.size()) + "\">";
    xml += "<fill><patternFill patternType=\"none\"/></fill>";
    xml += "<fill><patternFill patternType=\"gray125\"/></fill>";
    for (size_t i = 2; i < fills.size(); ++i) {
      xml += "<fill><patternFill patternType=\"solid\"><fgColor rgb=\"" + hexRgb(fills[i].rgb) +
             "\"/></patternFill></fill>";
    }
    xml += "</fills>";
    xml += "<borders count=\"" + std::to_string(borders.size()) + "\">";
    for (const auto& b : borders) {
      const bool diagDown = (b.mask & 0x10u) != 0;
      const bool diagUp = (b.mask & 0x20u) != 0;
      xml += "<border";
      if (diagDown) xml += " diagonalDown=\"1\"";
      if (diagUp) xml += " diagonalUp=\"1\"";
      xml += ">";
      auto edge = [&](const char* tag, bool on) {
        if (on) {
          xml += std::string("<") + tag +
                 " style=\"thin\"><color rgb=\"FF000000\"/></" + tag + ">";
        } else {
          xml += std::string("<") + tag + "/>";
        }
      };
      edge("left", (b.mask & 0x08u) != 0);
      edge("right", (b.mask & 0x02u) != 0);
      edge("top", (b.mask & 0x01u) != 0);
      edge("bottom", (b.mask & 0x04u) != 0);
      edge("diagonal", diagDown || diagUp);
      xml += "</border>";
    }
    xml += "</borders>";
    xml += "<cellXfs count=\"" + std::to_string(xfs.size()) + "\">";
    for (const auto& x : xfs) {
      xml += "<xf numFmtId=\"" + std::to_string(x.numFmtId) + "\" fontId=\"" +
             std::to_string(x.fontId) + "\" fillId=\"" + std::to_string(x.fillId) +
             "\" borderId=\"" + std::to_string(x.borderId) + "\" xfId=\"0\"";
      if (x.numFmtId != 0) xml += " applyNumberFormat=\"1\"";
      if (x.fontId != 0) xml += " applyFont=\"1\"";
      if (x.fillId != 0) xml += " applyFill=\"1\"";
      if (x.borderId != 0) xml += " applyBorder=\"1\"";
      xml += " applyAlignment=\"1\"><alignment";
      if (x.align == CellAlign::Left) xml += " horizontal=\"left\"";
      else if (x.align == CellAlign::Center) xml += " horizontal=\"center\"";
      else if (x.align == CellAlign::Right) xml += " horizontal=\"right\"";
      xml += " vertical=\"center\"";
      if (x.wrapText) xml += " wrapText=\"1\"";
      xml += "/></xf>";
    }
    xml += "</cellXfs></styleSheet>";
    return xml;
  }
};

inline bool usesRichStyleRegistry(const XlsxOptions& opt,
                                  const std::vector<std::vector<CellVisualStyle>>* cellStyles,
                                  const std::vector<std::vector<float>>* cellConf) {
  return opt.visualStyle || opt.smartTypes || opt.verifySums || opt.highlightLowConf ||
         (cellStyles && !cellStyles->empty()) || (cellConf && !cellConf->empty());
}

inline int detectFreezeHeaderRows(const std::vector<std::vector<std::string>>& rows,
                                  const std::vector<std::vector<CellSpan>>* spans) {
  if (rows.size() < 4) return 0;
  int hdrRows = 1;
  if (spans && !spans->empty()) {
    // Expand freeze depth if row 0 contains vertical merges spanning rows 0..k-1.
    for (const auto& sp : (*spans)[0]) {
      if (sp.anchorRow < 0 && sp.rowspan > hdrRows && sp.rowspan <= 4) {
        hdrRows = sp.rowspan;
      }
    }
  }
  return (hdrRows < static_cast<int>(rows.size()) - 1) ? hdrRows : 0;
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
         "<left style=\"thin\"><color rgb=\"FF000000\"/></left>"
         "<right style=\"thin\"><color rgb=\"FF000000\"/></right>"
         "<top style=\"thin\"><color rgb=\"FF000000\"/></top>"
         "<bottom style=\"thin\"><color rgb=\"FF000000\"/></bottom>"
         "<diagonal/></border>"
         "</borders>"
         "<cellXfs count=\"27\">"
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
         "<xf numFmtId=\"0\" fontId=\"1\" fillId=\"2\" borderId=\"1\" xfId=\"0\" applyFont=\"1\" applyFill=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"center\" vertical=\"center\"/></xf>"
         "<xf numFmtId=\"10\" fontId=\"1\" fillId=\"2\" borderId=\"1\" xfId=\"0\" applyNumberFormat=\"1\" applyFont=\"1\" applyFill=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"center\" vertical=\"center\"/></xf>"
         "<xf numFmtId=\"4\" fontId=\"1\" fillId=\"2\" borderId=\"1\" xfId=\"0\" applyNumberFormat=\"1\" applyFont=\"1\" applyFill=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"center\" vertical=\"center\"/></xf>"
         // 10..12: explicit text alignment (left / center / right) for data cells
         "<xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"1\" xfId=\"0\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"left\" vertical=\"center\" wrapText=\"1\"/></xf>"
         "<xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"1\" xfId=\"0\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"center\" vertical=\"center\" wrapText=\"1\"/></xf>"
         "<xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"1\" xfId=\"0\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"right\" vertical=\"center\" wrapText=\"1\"/></xf>"
         // 13..14: explicit text alignment (left / right) for styled header cells (center is 3)
         "<xf numFmtId=\"0\" fontId=\"1\" fillId=\"2\" borderId=\"1\" xfId=\"0\" applyFont=\"1\" applyFill=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"left\" vertical=\"center\" wrapText=\"1\"/></xf>"
         "<xf numFmtId=\"0\" fontId=\"1\" fillId=\"2\" borderId=\"1\" xfId=\"0\" applyFont=\"1\" applyFill=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"right\" vertical=\"center\" wrapText=\"1\"/></xf>"
         // 15..17: numeric data cells centered (general / percent / comma)
         "<xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"1\" xfId=\"0\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"center\" vertical=\"center\"/></xf>"
         "<xf numFmtId=\"10\" fontId=\"0\" fillId=\"0\" borderId=\"1\" xfId=\"0\" applyNumberFormat=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"center\" vertical=\"center\"/></xf>"
         "<xf numFmtId=\"4\" fontId=\"0\" fillId=\"0\" borderId=\"1\" xfId=\"0\" applyNumberFormat=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"center\" vertical=\"center\"/></xf>"
         // 18..20: numeric data cells left-aligned (general / percent / comma)
         "<xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"1\" xfId=\"0\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"left\" vertical=\"center\"/></xf>"
         "<xf numFmtId=\"10\" fontId=\"0\" fillId=\"0\" borderId=\"1\" xfId=\"0\" applyNumberFormat=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"left\" vertical=\"center\"/></xf>"
         "<xf numFmtId=\"4\" fontId=\"0\" fillId=\"0\" borderId=\"1\" xfId=\"0\" applyNumberFormat=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"left\" vertical=\"center\"/></xf>"
         // 21..23: numeric styled header cells left-aligned (general / percent / comma)
         "<xf numFmtId=\"0\" fontId=\"1\" fillId=\"2\" borderId=\"1\" xfId=\"0\" applyFont=\"1\" applyFill=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"left\" vertical=\"center\"/></xf>"
         "<xf numFmtId=\"10\" fontId=\"1\" fillId=\"2\" borderId=\"1\" xfId=\"0\" applyNumberFormat=\"1\" applyFont=\"1\" applyFill=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"left\" vertical=\"center\"/></xf>"
         "<xf numFmtId=\"4\" fontId=\"1\" fillId=\"2\" borderId=\"1\" xfId=\"0\" applyNumberFormat=\"1\" applyFont=\"1\" applyFill=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"left\" vertical=\"center\"/></xf>"
         // 24..26: numeric styled header cells right-aligned (general / percent / comma)
         "<xf numFmtId=\"0\" fontId=\"1\" fillId=\"2\" borderId=\"1\" xfId=\"0\" applyFont=\"1\" applyFill=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"right\" vertical=\"center\"/></xf>"
         "<xf numFmtId=\"10\" fontId=\"1\" fillId=\"2\" borderId=\"1\" xfId=\"0\" applyNumberFormat=\"1\" applyFont=\"1\" applyFill=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"right\" vertical=\"center\"/></xf>"
         "<xf numFmtId=\"4\" fontId=\"1\" fillId=\"2\" borderId=\"1\" xfId=\"0\" applyNumberFormat=\"1\" applyFont=\"1\" applyFill=\"1\" applyBorder=\"1\" applyAlignment=\"1\">"
         "<alignment horizontal=\"right\" vertical=\"center\"/></xf>"
         "</cellXfs>"
         "</styleSheet>";
}

// Builds the <worksheet> XML for one table (shared by the single- and multi-sheet writers).
inline std::string buildWorksheetXml(
    const std::vector<std::vector<std::string>>& rows,
    const std::vector<std::vector<CellSpan>>* spans, const SheetLayout* layout,
    const XlsxOptions& opt = XlsxOptions{},
    const std::vector<std::vector<CellAlign>>* aligns = nullptr,
    const std::vector<std::vector<CellVisualStyle>>* cellStyles = nullptr,
    const std::vector<std::vector<float>>* cellConf = nullptr,
    StyleRegistry* styleReg = nullptr,
    const std::vector<std::vector<bool>>* forceTextMask = nullptr) {
  int maxCols = 0;
  for (const auto& row : rows) maxCols = std::max(maxCols, (int)row.size());

  auto spanAt = [&](size_t r, size_t c) -> CellSpan {
    if (!spans || r >= spans->size() || c >= (*spans)[r].size()) return {};
    return (*spans)[r][c];
  };
  auto isCovered = [&](size_t r, size_t c) { return spanAt(r, c).anchorRow >= 0; };

  const bool hasLayout = layout && layout->colWidth.size() >= (size_t)maxCols &&
                         layout->rowHeight.size() >= rows.size();
  SheetLayout computed;
  if (!hasLayout) computed = SheetLayout::autoFit(rows, spans, opt.visualStyle);
  const SheetLayout& eff = hasLayout ? *layout : computed;

  const bool richMode = (styleReg != nullptr);
  std::vector<SumAuditCell> sumAudit;
  if (opt.verifySums) {
    sumAudit = auditSheetSums(rows, spans);
  }
  auto findSumAudit = [&](int r, int c) -> const SumAuditCell* {
    for (const auto& sa : sumAudit) {
      if (sa.row == r && sa.col == c) return &sa;
    }
    return nullptr;
  };

  bool hasSourceFills = false;
  if (opt.visualStyle && cellStyles) {
    for (const auto& rowS : *cellStyles) {
      for (const auto& cs : rowS) {
        if (cs.hasFill) {
          hasSourceFills = true;
          break;
        }
      }
      if (hasSourceFills) break;
    }
  }

  std::string sheet;
  sheet += "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n";
  sheet += "<worksheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">";
  if (opt.printFitWidth) {
    sheet += "<sheetPr><pageSetUpPr fitToPage=\"1\"/></sheetPr>";
  }
  sheet += "<dimension ref=\"A1:" + colName(std::max(0, maxCols - 1)) +
           std::to_string(std::max<size_t>(1, rows.size())) + "\"/>";
  if (opt.freezeHeader) {
    const int fRows = detectFreezeHeaderRows(rows, spans);
    if (fRows > 0) {
      sheet += "<sheetViews><sheetView tabSelected=\"1\" workbookViewId=\"0\">"
               "<pane ySplit=\"" + std::to_string(fRows) + "\" topLeftCell=\"A" +
               std::to_string(fRows + 1) + "\" activePane=\"bottomLeft\" state=\"frozen\"/>"
               "</sheetView></sheetViews>";
    }
  }
  if (maxCols > 0) {
    sheet += "<cols>";
    for (int c = 0; c < maxCols; ++c) {
      double w = std::clamp(eff.colWidth[(size_t)c], 4.0, 255.0);
      sheet += "<col min=\"" + std::to_string(c + 1) + "\" max=\"" + std::to_string(c + 1) +
               "\" width=\"" + fmtMetric(w) + "\" bestFit=\"1\" customWidth=\"1\"/>";
    }
    sheet += "</cols>";
  }
  sheet += "<sheetData>";
  for (size_t r = 0; r < rows.size(); ++r) {
    sheet += "<row r=\"" + std::to_string(r + 1) + "\"";
    if (r < eff.rowHeight.size()) {
      double h = std::clamp(eff.rowHeight[r], 12.0, 409.0);
      sheet += " ht=\"" + fmtMetric(h) + "\" customHeight=\"1\"";
    }
    sheet += ">";
    for (size_t c = 0; c < (size_t)maxCols; ++c) {
      CellAlign align = CellAlign::Default;
      if (aligns && r < aligns->size() && c < (*aligns)[r].size()) {
        align = (*aligns)[r][c];
      }
      const bool isHeader = (opt.visualStyle && r == 0);
      const CellVisualStyle* srcStyle =
          (opt.visualStyle && cellStyles && r < cellStyles->size() && c < (*cellStyles)[r].size())
              ? &(*cellStyles)[r][c]
              : nullptr;
      const float confVal =
          (cellConf && r < cellConf->size() && c < (*cellConf)[r].size()) ? (*cellConf)[r][c]
                                                                           : -1.0f;
      const bool isLowConf =
          opt.highlightLowConf && confVal >= 0.0f && confVal < 0.85f;
      const SumAuditCell* sa =
          opt.verifySums ? findSumAudit(static_cast<int>(r), static_cast<int>(c)) : nullptr;

      const std::string ref = colName((int)c) + std::to_string(r + 1);
      const bool emptyOrCovered = isCovered(r, c) || c >= rows[r].size() || rows[r][c].empty();

      if (richMode) {
        bool bold = isHeader || (srcStyle && srcStyle->bold);
        int fontSz = (srcStyle && srcStyle->fontSizePt > 0) ? static_cast<int>(srcStyle->fontSizePt) : 11;
        bool hasFontRgb = srcStyle && srcStyle->hasFontColor;
        uint32_t fontRgb = hasFontRgb ? srcStyle->fontRgb : 0u;

        int fillId = 0;
        if (sa && sa->mismatch) {
          fillId = styleReg->internSolidFill(0xFEE2E2u);  // soft coral arithmetic mismatch warning
          hasFontRgb = true;
          fontRgb = 0xB91C1Cu;
          bold = true;
        } else if (isLowConf && !emptyOrCovered) {
          fillId = styleReg->internSolidFill(confVal < 0.72f ? 0xFDE8E8u : 0xFEF3C7u);
        } else if (srcStyle && srcStyle->hasFill) {
          fillId = styleReg->internSolidFill(srcStyle->fillRgb);
        } else if (isHeader && !hasSourceFills) {
          fillId = styleReg->internSolidFill(0xEDF2F7u);
        }

        const uint8_t bMask =
            (srcStyle && srcStyle->hasExplicitBorders) ? srcStyle->borderMask : 0x0Fu;
        const int borderId = styleReg->internBorder(bMask);
        const int fontId = styleReg->internFont(bold, fontSz, hasFontRgb, fontRgb);

        if (emptyOrCovered) {
          const CellAlign effAlign =
              (align != CellAlign::Default) ? align : (isHeader ? CellAlign::Center : CellAlign::Default);
          const int st = styleReg->internXf(0, fontId, fillId, borderId, effAlign, true);
          sheet += "<c r=\"" + ref + "\" s=\"" + std::to_string(st) + "\"/>";
          continue;
        }

        const bool forceText =
            (forceTextMask && r < forceTextMask->size() && c < (*forceTextMask)[r].size() &&
             (*forceTextMask)[r][c]);
        const bool allowFormula =
            opt.verifySums && opt.writeSumFormulas && !forceText && sa && sa->exactMatch &&
            !sa->formula.empty();
        if (!forceText && (opt.smartTypes || allowFormula)) {
          const ParsedNumber pn = tryParseExcelNumber(rows[r][c], forceText);
          if (pn.ok) {
            const int nfId = styleReg->numFmtForParsed(pn);
            const CellAlign effAlign =
                (align != CellAlign::Default)
                    ? align
                    : (isHeader ? CellAlign::Center
                                : (pn.isDate ? CellAlign::Center : CellAlign::Right));
            const int st = styleReg->internXf(nfId, fontId, fillId, borderId, effAlign, false);
            char numBuf[64];
            std::snprintf(numBuf, sizeof(numBuf), "%.15g", pn.value);
            if (allowFormula) {
              sheet += "<c r=\"" + ref + "\" s=\"" + std::to_string(st) + "\"><f>" +
                       xmlEscape(sa->formula) + "</f><v>" + numBuf + "</v></c>";
            } else {
              sheet += "<c r=\"" + ref + "\" s=\"" + std::to_string(st) + "\"><v>" + numBuf +
                       "</v></c>";
            }
            continue;
          }
        }

        const CellAlign effAlign =
            (align != CellAlign::Default) ? align : (isHeader ? CellAlign::Center : CellAlign::Default);
        const int st = styleReg->internXf(0, fontId, fillId, borderId, effAlign, true);
        sheet += "<c r=\"" + ref + "\" s=\"" + std::to_string(st) +
                 "\" t=\"inlineStr\"><is><t xml:space=\"preserve\">";
        sheet += xmlEscape(rows[r][c]);
        sheet += "</t></is></c>";
        continue;
      }

      // Legacy minimal path (default XlsxOptions{} — 100% Golden bit-compatible).
      int baseSt = isHeader ? 3 : 2;
      if (align != CellAlign::Default) {
        if (isHeader) {
          baseSt = (align == CellAlign::Left) ? 13 : (align == CellAlign::Right ? 14 : 3);
        } else {
          baseSt = (align == CellAlign::Left) ? 10 : (align == CellAlign::Center ? 11 : 12);
        }
      }
      if (emptyOrCovered) {
        sheet += "<c r=\"" + ref + "\" s=\"" + std::to_string(baseSt) + "\"/>";
        continue;
      }
      sheet += "<c r=\"" + ref + "\" s=\"" + std::to_string(baseSt) +
               "\" t=\"inlineStr\"><is><t xml:space=\"preserve\">";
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
  if (opt.printFitWidth) {
    double totalW = 0.0;
    for (double w : eff.colWidth) totalW += w;
    const bool landscape = (maxCols >= 8 || totalW > 85.0);
    sheet += "<pageMargins left=\"0.5\" right=\"0.5\" top=\"0.6\" bottom=\"0.6\" "
             "header=\"0.3\" footer=\"0.3\"/>";
    sheet += std::string("<pageSetup orientation=\"") + (landscape ? "landscape" : "portrait") +
             "\" fitToWidth=\"1\" fitToHeight=\"0\"/>";
  }
  sheet += "</worksheet>";
  return sheet;
}
}  // namespace xlsx_detail

// Builds a single-sheet XLSX workbook in memory (used both by writeXlsx and by DOCX
// editable chart embedding).
inline std::string buildXlsxBytes(
    const std::vector<std::vector<std::string>>& rows, const std::string& sheetName = "Sheet1",
    const std::vector<std::vector<CellSpan>>* spans = nullptr,
    const SheetLayout* layout = nullptr, const XlsxOptions& opt = XlsxOptions{},
    const std::vector<std::vector<CellAlign>>* aligns = nullptr,
    const std::vector<std::vector<CellVisualStyle>>* cellStyles = nullptr,
    const std::vector<std::vector<float>>* cellConf = nullptr,
    const std::vector<std::vector<bool>>* forceTextMask = nullptr) {
  using namespace xlsx_detail;
  std::string capErr;
  if (!atomic_io::checkExcelGridLimits(rows, capErr)) {
    throw std::runtime_error(capErr);
  }
  const bool rich = usesRichStyleRegistry(opt, cellStyles, cellConf);
  StyleRegistry reg;
  std::string sheet =
      buildWorksheetXml(rows, spans, layout, opt, aligns, cellStyles, cellConf,
                        rich ? &reg : nullptr, forceTextMask);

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

  std::string styles = rich ? reg.toXml() : buildStylesXml();

  std::vector<ZipEntry> entries = {
      {"[Content_Types].xml", contentTypes},
      {"_rels/.rels", rootRels},
      {"xl/workbook.xml", workbook},
      {"xl/_rels/workbook.xml.rels", workbookRels},
      {"xl/styles.xml", styles},
      {"xl/worksheets/sheet1.xml", sheet},
  };

  return xlsx_detail::buildZipBytes(entries);
}

// rows[r][c] is the cell text. Missing/short rows are treated as empty. `spans`, when
// given, is the same shape as `rows` and marks merged ranges (covered cells are skipped).
inline void writeXlsx(const std::string& path, const std::vector<std::vector<std::string>>& rows,
                      const std::string& sheetName = "Sheet1",
                      const std::vector<std::vector<CellSpan>>* spans = nullptr,
                      const SheetLayout* layout = nullptr,
                      const XlsxOptions& opt = XlsxOptions{},
                      const std::vector<std::vector<CellAlign>>* aligns = nullptr,
                      const std::vector<std::vector<CellVisualStyle>>* cellStyles = nullptr,
                      const std::vector<std::vector<float>>* cellConf = nullptr,
                      const std::vector<std::vector<bool>>* forceTextMask = nullptr) {
  std::string bytes =
      buildXlsxBytes(rows, sheetName, spans, layout, opt, aligns, cellStyles, cellConf,
                     forceTextMask);
  std::wstring why;
  const std::vector<std::string> req = {"[Content_Types].xml", "xl/workbook.xml",
                                        "xl/worksheets/sheet1.xml"};
  if (!atomic_io::writeFileBytesAtomic(path, bytes.data(), bytes.size(), req, &why))
    throw std::runtime_error("无法写入 xlsx：" + path + "（" +
                             narrowUtf8(why.empty() ? L"未知原因" : why) + "）");
}

inline void writeXlsxMultiSheet(const std::string& path, const std::vector<SheetSpec>& sheets,
                                const XlsxOptions& opt = XlsxOptions{}) {
  using namespace xlsx_detail;
  if (sheets.empty()) throw std::runtime_error("没有可写入的工作表");

  bool rich = usesRichStyleRegistry(opt, nullptr, nullptr);
  for (const auto& sp : sheets) {
    if ((sp.cellStyles && !sp.cellStyles->empty()) || (sp.cellConf && !sp.cellConf->empty())) {
      rich = true;
      break;
    }
  }
  StyleRegistry reg;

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
    std::string capErr;
    if (!atomic_io::checkExcelGridLimits(*spec.rows, capErr)) {
      throw std::runtime_error(capErr);
    }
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
    sheetEntries.push_back(
        {"xl/" + target,
         buildWorksheetXml(*spec.rows, spec.spans, spec.layout, opt, spec.aligns, spec.cellStyles,
                           spec.cellConf, rich ? &reg : nullptr, spec.forceTextMask)});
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
  const std::string styles = rich ? reg.toXml() : buildStylesXml();

  std::vector<ZipEntry> entries = {
      {"[Content_Types].xml", contentTypes},
      {"_rels/.rels", rootRels},
      {"xl/workbook.xml", workbook},
      {"xl/_rels/workbook.xml.rels", workbookRels},
      {"xl/styles.xml", styles},
  };
  for (auto& e : sheetEntries) entries.push_back(std::move(e));
  const std::string zipBytes = buildZipBytes(entries);
  std::wstring why;
  const std::vector<std::string> req = {"[Content_Types].xml", "xl/workbook.xml",
                                        "xl/worksheets/sheet1.xml"};
  if (!atomic_io::writeFileBytesAtomic(path, zipBytes.data(), zipBytes.size(), req, &why)) {
    throw std::runtime_error("无法写入 xlsx：" + path + "（" +
                             narrowUtf8(why.empty() ? L"未知原因" : why) + "）");
  }
}

}  // namespace tr
