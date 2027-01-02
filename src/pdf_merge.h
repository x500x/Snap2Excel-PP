#pragma once
// Pure C++17 PDF utility helpers and bank-statement-aware multi-page table merger.
//
// Designed for multi-page PDF tables — especially bank transaction statements exported
// from online banking apps or printed/scanned at offline self-service terminals:
//   - Parses flexible 1-based page ranges ("1-5,8", "2-", "-3").
//   - Strips page-number / print-timestamp footer noise rows at page boundaries.
//   - Deduplicates repeated column headers (single-row or 2-row merged headers) across
//     pages, even when Page 1 has account metadata rows above the column header or when
//     OCR introduces minor 1-character noise on a continuation page's header.
//   - Re-anchors CellSpan::anchorRow offsets and merges colPx/rowPx geometry safely.
//   - Keeps structurally incompatible tables as separate worksheets instead of corrupting
//     columns.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cwctype>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "xlsx.h"

namespace tr {

inline bool isPdfPath(const std::string& utf8Path) {
  const size_t dot = utf8Path.find_last_of('.');
  if (dot == std::string::npos) return false;
  const size_t slash = utf8Path.find_last_of("/\\");
  if (slash != std::string::npos && dot < slash) return false;
  std::string ext = utf8Path.substr(dot);
  for (char& c : ext) c = (char)std::tolower((unsigned char)c);
  return ext == ".pdf";
}

inline bool isPdfPathW(const std::wstring& path) {
  const size_t dot = path.find_last_of(L'.');
  if (dot == std::wstring::npos) return false;
  const size_t slash = path.find_last_of(L"/\\");
  if (slash != std::wstring::npos && dot < slash) return false;
  std::wstring ext = path.substr(dot);
  for (wchar_t& c : ext) c = (wchar_t)std::towlower(c);
  return ext == L".pdf";
}

inline bool hasPdfMagic(const std::string& bytes) {
  const size_t limit = std::min<size_t>(bytes.size(), 1024);
  return bytes.find("%PDF-", 0) < limit;
}

// Parses a 1-based page range spec like "1-3,5,8-" into sorted, deduplicated 0-based
// page indices. Empty spec selects all pages [0, totalPages).
inline bool parsePdfPageRange(const std::string& spec, int totalPages,
                              std::vector<int>* outPages, std::string* error) {
  if (!outPages) return false;
  outPages->clear();
  if (totalPages <= 0) {
    if (error) *error = "PDF 不包含任何页面";
    return false;
  }

  auto trim = [](const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char)s[b])) ++b;
    while (e > b && std::isspace((unsigned char)s[e - 1])) --e;
    return s.substr(b, e - b);
  };

  const std::string trimmed = trim(spec);
  if (trimmed.empty()) {
    outPages->reserve((size_t)totalPages);
    for (int i = 0; i < totalPages; ++i) outPages->push_back(i);
    return true;
  }

  auto parsePositiveInt = [](const std::string& tok, int* val) -> bool {
    if (tok.empty()) return false;
    long long v = 0;
    for (char c : tok) {
      if (c < '0' || c > '9') return false;
      v = v * 10 + (c - '0');
      if (v > 1000000) return false;
    }
    if (v <= 0) return false;
    *val = (int)v;
    return true;
  };

  std::set<int> chosen;
  size_t pos = 0;
  while (pos <= trimmed.size()) {
    size_t comma = trimmed.find(',', pos);
    if (comma == std::string::npos) comma = trimmed.size();
    const std::string part = trim(trimmed.substr(pos, comma - pos));
    if (!part.empty()) {
      const size_t dash = part.find('-');
      if (dash == std::string::npos) {
        int p = 0;
        if (!parsePositiveInt(part, &p) || p > totalPages) {
          if (error) {
            *error = "页码超出范围或格式无效：" + part + "（总页数 " +
                     std::to_string(totalPages) + "）";
          }
          return false;
        }
        chosen.insert(p - 1);
      } else {
        const std::string left = trim(part.substr(0, dash));
        const std::string right = trim(part.substr(dash + 1));
        int lo = 1, hi = totalPages;
        if (!left.empty() && !parsePositiveInt(left, &lo)) {
          if (error) *error = "页码范围格式无效：" + part;
          return false;
        }
        if (!right.empty() && !parsePositiveInt(right, &hi)) {
          if (error) *error = "页码范围格式无效：" + part;
          return false;
        }
        if (left.empty() && right.empty()) {
          if (error) *error = "页码范围格式无效：" + part;
          return false;
        }
        if (lo > hi || lo < 1 || hi > totalPages) {
          if (error) {
            *error = "页码范围超出总页数：" + part + "（总页数 " +
                     std::to_string(totalPages) + "）";
          }
          return false;
        }
        for (int p = lo; p <= hi; ++p) chosen.insert(p - 1);
      }
    }
    if (comma == trimmed.size()) break;
    pos = comma + 1;
  }

  if (chosen.empty()) {
    if (error) *error = "页码范围未选中任何页面";
    return false;
  }
  outPages->assign(chosen.begin(), chosen.end());
  return true;
}

// Lightweight table representation mirroring tr::TableResult so pdf_merge.h stays
// self-contained and unit-testable without OpenCV or Paddle headers.
struct PdfPageTable {
  std::vector<std::vector<std::string>> grid;
  std::vector<std::vector<CellSpan>> spans;
  std::vector<double> colPx;
  std::vector<double> rowPx;
  std::string html;
  std::string tableCls;
  std::string sheetName;
  int pageStart = 0;  // 1-based first PDF page
  int pageEnd = 0;    // 1-based last PDF page
};

namespace pdf_merge_detail {

// Decodes UTF-8 into Unicode code points for accurate CJK similarity comparisons.
inline std::vector<uint32_t> utf8ToCodepoints(const std::string& s) {
  std::vector<uint32_t> out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    const unsigned char c = (unsigned char)s[i];
    if (c < 0x80) {
      out.push_back(c);
      ++i;
    } else if ((c >> 5) == 0x6 && i + 1 < s.size()) {
      out.push_back(((uint32_t)(c & 0x1F) << 6) | ((uint32_t)s[i + 1] & 0x3F));
      i += 2;
    } else if ((c >> 4) == 0xE && i + 2 < s.size()) {
      out.push_back(((uint32_t)(c & 0x0F) << 12) | (((uint32_t)s[i + 1] & 0x3F) << 6) |
                    ((uint32_t)s[i + 2] & 0x3F));
      i += 3;
    } else if ((c >> 3) == 0x1E && i + 3 < s.size()) {
      out.push_back(((uint32_t)(c & 0x07) << 18) | (((uint32_t)s[i + 1] & 0x3F) << 12) |
                    (((uint32_t)s[i + 2] & 0x3F) << 6) | ((uint32_t)s[i + 3] & 0x3F));
      i += 4;
    } else {
      ++i;
    }
  }
  return out;
}

// Normalizes a cell string for header/noise matching: strips whitespace and common
// punctuation, and lowercases ASCII.
inline std::string normalizeCellText(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    const unsigned char c = (unsigned char)s[i];
    if (c < 0x80) {
      if (std::isalnum(c)) out.push_back((char)std::tolower(c));
      ++i;
    } else {
      const size_t len = (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1;
      if (i + len > s.size()) break;
      const std::string ch = s.substr(i, len);
      // Skip common full-width punctuation / spaces (U+3000, ：, （, ）, ／, ·, 、, ，).
      if (ch != "\xE3\x80\x80" && ch != "\xEF\xBC\x9A" && ch != "\xEF\xBC\x88" &&
          ch != "\xEF\xBC\x89" && ch != "\xEF\xBC\x8F" && ch != "\xC2\xB7" &&
          ch != "\xE3\x80\x81" && ch != "\xEF\xBC\x8C") {
        out += ch;
      }
      i += len;
    }
  }
  return out;
}

inline bool isRowEmpty(const std::vector<std::string>& row) {
  for (const auto& cell : row) {
    for (unsigned char c : cell) {
      if (!std::isspace(c)) return false;
    }
  }
  return true;
}

inline int nonEmptyCount(const std::vector<std::string>& row) {
  int n = 0;
  for (const auto& cell : row) {
    for (unsigned char c : cell) {
      if (!std::isspace(c)) {
        ++n;
        break;
      }
    }
  }
  return n;
}

inline std::string joinRowNormalized(const std::vector<std::string>& row) {
  std::string out;
  for (const auto& cell : row) out += normalizeCellText(cell);
  return out;
}

inline bool containsAny(const std::string& hay, const std::vector<const char*>& needles) {
  for (const char* n : needles) {
    if (hay.find(n) != std::string::npos) return true;
  }
  return false;
}

// Detects page-number / print-footer / watermark-only noise rows commonly found at the
// top or bottom of multi-page bank statements (both online app exports and offline
// self-service terminal printouts). Never strips real summary rows ("合计", "小计").
inline bool isPageNoiseRow(const std::vector<std::string>& row) {
  if (isRowEmpty(row)) return true;
  const int filled = nonEmptyCount(row);
  const int cols = (int)row.size();
  const std::string joined = joinRowNormalized(row);
  if (joined.empty()) return true;

  // Never drop summary / total rows.
  if (containsAny(joined, {"合计", "小计", "总计", "收入笔数", "支出笔数", "本期发生"}))
    return false;

  // Long footer/legend lines ("说明：本文件为...", "本明细仅供参考") that the length
  // gate below would otherwise keep because they exceed 48 chars.
  if (containsAny(joined, {"说明：", "本文件为", "仅供参考", "本明细仅供"})) return true;

  // Page-number indicators: "第1页", "第1页共8页", "共8页第1页", "page1of8", "1/8".
  const bool hasChinesePage =
      (joined.find("第") != std::string::npos && joined.find("页") != std::string::npos) ||
      (joined.find("共") != std::string::npos && joined.find("页") != std::string::npos);
  const bool hasEnglishPage = joined.find("page") != std::string::npos &&
                              (joined.find("of") != std::string::npos || filled <= 2);

  if ((hasChinesePage || hasEnglishPage) && (filled <= 2 || cols <= 2)) {
    // Make sure it is not a long transaction description that happens to mention "第...页".
    if (joined.size() <= 48) return true;
  }

  // Pure "N/M" or "N" page number in a single cell on a multi-column table.
  if (filled == 1 && cols >= 3) {
    std::string raw;
    for (const auto& cell : row) {
      if (!cell.empty()) {
        for (char c : cell) {
          if (!std::isspace((unsigned char)c)) raw.push_back(c);
        }
        if (!raw.empty()) break;
      }
    }
    const size_t slash = raw.find('/');
    if (slash != std::string::npos && slash > 0 && slash + 1 < raw.size()) {
      bool allDigits = true;
      for (size_t i = 0; i < raw.size(); ++i) {
        if (i == slash) continue;
        if (raw[i] < '0' || raw[i] > '9') {
          allDigits = false;
          break;
        }
      }
      if (allDigits && raw.size() <= 9) return true;
    }
  }

  // Print-footer / export-timestamp rows occupying 1-2 cells on a wide table.
  if (filled <= 2 && cols >= 3 && joined.size() <= 96) {
    if (containsAny(joined,
                    {"打印日期", "打印时间", "制表日期", "制表时间", "导出时间", "查询时间",
                     "本明细仅供", "仅供参考", "电子印章", "验真码", "验证码"})) {
      return true;
    }
  }

  return false;
}

// Normalized codepoint similarity in [0, 1] using LCS (handles 1-char OCR noise in
// repeated headers like "联机余额" vs "联机余领").
inline double textSimilarity(const std::string& aNorm, const std::string& bNorm) {
  if (aNorm == bNorm) return 1.0;
  if (aNorm.empty() || bNorm.empty()) return 0.0;
  const std::vector<uint32_t> a = utf8ToCodepoints(aNorm);
  const std::vector<uint32_t> b = utf8ToCodepoints(bNorm);
  const size_t m = a.size(), n = b.size();
  if (m == 0 || n == 0) return 0.0;
  // Cap DP size to avoid slow work on unusually long prose cells.
  if (m > 64 || n > 64) return 0.0;
  std::vector<int> prev(n + 1, 0), cur(n + 1, 0);
  for (size_t i = 1; i <= m; ++i) {
    for (size_t j = 1; j <= n; ++j) {
      if (a[i - 1] == b[j - 1]) cur[j] = prev[j - 1] + 1;
      else cur[j] = std::max(prev[j], cur[j - 1]);
    }
    std::swap(prev, cur);
    std::fill(cur.begin(), cur.end(), 0);
  }
  const int lcs = prev[n];
  return (double)lcs / (double)std::max(m, n);
}

// Returns true when two rows represent the same table header (tolerating minor OCR drift).
inline bool rowsMatchAsHeader(const std::vector<std::string>& refRow,
                              const std::vector<std::string>& candRow) {
  const size_t cols = std::min(refRow.size(), candRow.size());
  if (cols == 0) return false;
  int refNonEmpty = 0;
  int matched = 0;
  for (size_t c = 0; c < cols; ++c) {
    const std::string a = normalizeCellText(refRow[c]);
    const std::string b = normalizeCellText(candRow[c]);
    if (a.empty() && b.empty()) continue;
    if (!a.empty()) ++refNonEmpty;
    if (!a.empty() && !b.empty() && textSimilarity(a, b) >= 0.72) ++matched;
  }
  if (refNonEmpty == 0) return false;
  // Single-cell title row (e.g. "招商银行交易流水") repeated at the top of each page.
  if (refNonEmpty == 1) {
    const std::string aAll = joinRowNormalized(refRow);
    const std::string bAll = joinRowNormalized(candRow);
    return !aAll.empty() && aAll.size() >= 6 && textSimilarity(aAll, bAll) >= 0.85;
  }
  const int needed = std::max(2, (int)std::ceil(refNonEmpty * 0.6));
  return matched >= needed;
}

// Checks whether a row looks like a bank statement / tabular column header rather than
// a transaction data row (so we don't accidentally deduplicate two identical transaction
// rows if a page starts with an identical transaction!).
inline bool looksLikeHeaderRow(const std::vector<std::string>& row) {
  const std::string joined = joinRowNormalized(row);
  if (joined.empty()) return false;
  if (containsAny(joined, {"日期", "时间", "摘要", "金额", "余额", "收入", "支出", "借方",
                           "贷方", "对方", "户名", "账号", "币种", "货币", "交易", "记账",
                           "渠道", "附言", "备注", "凭证", "序号", "网点", "钞汇", "流水",
                           "date", "time", "amount", "balance", "debit", "credit",
                           "description", "currency", "account"})) {
    return true;
  }
  // Fallback: a row with >= 2 non-empty cells and almost no digits is very likely a header.
  int filled = 0, digits = 0, totalChars = 0;
  for (const auto& cell : row) {
    const std::string norm = normalizeCellText(cell);
    if (norm.empty()) continue;
    ++filled;
    for (unsigned char c : norm) {
      ++totalChars;
      if (c >= '0' && c <= '9') ++digits;
    }
  }
  return filled >= 2 && totalChars > 0 && digits * 5 <= totalChars;
}

// Finds how many leading rows of `cand` should be skipped because they repeat header/title
// rows already present near the top of `acc`.
inline int findRepeatedHeaderEnd(const std::vector<std::vector<std::string>>& acc,
                                 const std::vector<std::vector<std::string>>& cand,
                                 bool stripNoise) {
  const int accProbe = std::min<int>((int)acc.size(), 8);
  const int candRows = (int)cand.size();
  int startRow = 0;

  // Step 1: skip leading page-number / watermark noise rows.
  if (stripNoise) {
    while (startRow < candRows && isPageNoiseRow(cand[(size_t)startRow])) ++startRow;
  }

  // Step 2: skip up to 3 repeated title/header rows matching any header row in acc[0..7].
  int skippedHeaders = 0;
  while (startRow < candRows && skippedHeaders < 3) {
    const auto& cr = cand[(size_t)startRow];
    if (!looksLikeHeaderRow(cr)) break;
    bool matched = false;
    for (int ar = 0; ar < accProbe; ++ar) {
      if (rowsMatchAsHeader(acc[(size_t)ar], cr)) {
        matched = true;
        break;
      }
    }
    if (!matched) break;
    ++startRow;
    ++skippedHeaders;
  }
  return startRow;
}

// Finds an alignment mapping from `candCols` to `accCols` when |candCols - accCols| == 1
// and a repeated header row confirms column correspondence. Returns empty when no reliable
// 1-column drift alignment exists.
inline bool alignMinorColumnDrift(const std::vector<std::vector<std::string>>& acc,
                                  PdfPageTable* cand) {
  if (!cand || acc.empty() || cand->grid.empty()) return false;
  const int accCols = (int)acc[0].size();
  const int candCols = (int)cand->grid[0].size();
  if (accCols < 3 || std::abs(accCols - candCols) != 1) return false;

  // Locate a matching header pair between acc[0..7] and cand[0..3].
  const int accProbe = std::min<int>((int)acc.size(), 8);
  const int candProbe = std::min<int>((int)cand->grid.size(), 4);
  int bestAccRow = -1, bestCandRow = -1, bestScore = 0;

  for (int ar = 0; ar < accProbe; ++ar) {
    if (!looksLikeHeaderRow(acc[(size_t)ar])) continue;
    for (int cr = 0; cr < candProbe; ++cr) {
      if (!looksLikeHeaderRow(cand->grid[(size_t)cr])) continue;
      int matches = 0;
      int ai = 0, ci = 0;
      while (ai < accCols && ci < candCols) {
        const std::string a = normalizeCellText(acc[(size_t)ar][(size_t)ai]);
        const std::string b = normalizeCellText(cand->grid[(size_t)cr][(size_t)ci]);
        if (!a.empty() && !b.empty() && textSimilarity(a, b) >= 0.72) {
          ++matches;
          ++ai;
          ++ci;
        } else if (accCols > candCols) {
          ++ai;
        } else {
          ++ci;
        }
      }
      if (matches > bestScore) {
        bestScore = matches;
        bestAccRow = ar;
        bestCandRow = cr;
      }
    }
  }

  const int minNeeded = std::max(2, (int)std::ceil(std::min(accCols, candCols) * 0.6));
  if (bestScore < minNeeded || bestAccRow < 0 || bestCandRow < 0) return false;

  // Determine which single column index is missing (accCols > candCols) or extra
  // (candCols > accCols) by greedy monotone header matching.
  const auto& refH = acc[(size_t)bestAccRow];
  const auto& candH = cand->grid[(size_t)bestCandRow];

  if (accCols == candCols + 1) {
    int missingCol = accCols - 1;
    for (int c = 0; c < candCols; ++c) {
      const std::string a = normalizeCellText(refH[(size_t)c]);
      const std::string b = normalizeCellText(candH[(size_t)c]);
      if (textSimilarity(a, b) < 0.72) {
        missingCol = c;
        break;
      }
    }
    for (size_t r = 0; r < cand->grid.size(); ++r) {
      cand->grid[r].insert(cand->grid[r].begin() + missingCol, std::string());
      if (r < cand->spans.size() && (int)cand->spans[r].size() == candCols) {
        cand->spans[r].insert(cand->spans[r].begin() + missingCol, CellSpan{});
        for (int c = 0; c < accCols; ++c) {
          if (cand->spans[r][(size_t)c].anchorCol >= missingCol)
            cand->spans[r][(size_t)c].anchorCol += 1;
        }
      }
    }
    if ((int)cand->colPx.size() == candCols)
      cand->colPx.insert(cand->colPx.begin() + missingCol, 60.0);
    return true;
  }

  // candCols == accCols + 1: merge the extra column into its neighbor.
  int extraCol = candCols - 1;
  for (int c = 0; c < accCols; ++c) {
    const std::string a = normalizeCellText(refH[(size_t)c]);
    const std::string b = normalizeCellText(candH[(size_t)c]);
    if (textSimilarity(a, b) < 0.72) {
      extraCol = c;
      break;
    }
  }
  const int mergeInto = extraCol > 0 ? extraCol - 1 : 0;
  for (size_t r = 0; r < cand->grid.size(); ++r) {
    if (!cand->grid[r][(size_t)extraCol].empty()) {
      if (!cand->grid[r][(size_t)mergeInto].empty()) cand->grid[r][(size_t)mergeInto] += " ";
      cand->grid[r][(size_t)mergeInto] += cand->grid[r][(size_t)extraCol];
    }
    cand->grid[r].erase(cand->grid[r].begin() + extraCol);
    if (r < cand->spans.size() && (int)cand->spans[r].size() == candCols) {
      cand->spans[r].erase(cand->spans[r].begin() + extraCol);
      for (int c = 0; c < accCols; ++c) {
        if (cand->spans[r][(size_t)c].anchorCol > extraCol)
          cand->spans[r][(size_t)c].anchorCol -= 1;
        else if (cand->spans[r][(size_t)c].anchorCol == extraCol)
          cand->spans[r][(size_t)c] = CellSpan{};
      }
    }
  }
  if ((int)cand->colPx.size() == candCols) {
    cand->colPx[(size_t)mergeInto] += cand->colPx[(size_t)extraCol];
    cand->colPx.erase(cand->colPx.begin() + extraCol);
  }
  return true;
}

inline void ensureRectangular(PdfPageTable* t) {
  if (!t || t->grid.empty()) return;
  size_t maxCols = 0;
  for (const auto& r : t->grid) maxCols = std::max(maxCols, r.size());
  for (auto& r : t->grid) r.resize(maxCols);
  if (!t->spans.empty()) {
    t->spans.resize(t->grid.size());
    for (auto& s : t->spans) s.resize(maxCols);
  }
}

inline void stripTrailingNoiseRows(PdfPageTable* t) {
  if (!t || t->grid.empty()) return;
  while (t->grid.size() > 1 && isPageNoiseRow(t->grid.back())) {
    t->grid.pop_back();
    if (t->spans.size() > t->grid.size()) t->spans.pop_back();
    if (t->rowPx.size() > t->grid.size()) t->rowPx.pop_back();
  }
  // Clamp any rowspan that extended into a removed trailing noise row.
  const int rows = (int)t->grid.size();
  for (int r = 0; r < (int)t->spans.size(); ++r) {
    for (auto& sp : t->spans[(size_t)r]) {
      if (sp.anchorRow < 0 && r + sp.rowspan > rows) sp.rowspan = std::max(1, rows - r);
    }
  }
}

inline void appendRowsToTable(PdfPageTable* acc, const PdfPageTable& next, int startRow,
                              int endRow) {
  if (!acc || startRow >= endRow) return;
  const int targetCols = acc->grid.empty() ? 0 : (int)acc->grid[0].size();
  const int nextCols = next.grid.empty() ? 0 : (int)next.grid[0].size();
  const int baseRow = (int)acc->grid.size();
  const bool trackSpans = !acc->spans.empty() || !next.spans.empty();
  if (trackSpans && acc->spans.size() < acc->grid.size()) {
    acc->spans.resize(acc->grid.size(), std::vector<CellSpan>((size_t)targetCols));
  }

  for (int r = startRow; r < endRow; ++r) {
    std::vector<std::string> row((size_t)targetCols);
    for (int c = 0; c < std::min(nextCols, targetCols); ++c) {
      row[(size_t)c] = next.grid[(size_t)r][(size_t)c];
    }
    acc->grid.push_back(std::move(row));

    if (trackSpans) {
      std::vector<CellSpan> spRow((size_t)targetCols);
      if (r < (int)next.spans.size()) {
        for (int c = 0; c < std::min((int)next.spans[(size_t)r].size(), targetCols); ++c) {
          CellSpan sp = next.spans[(size_t)r][(size_t)c];
          if (sp.anchorRow >= 0) {
            if (sp.anchorRow < startRow) {
              sp = CellSpan{};
            } else {
              sp.anchorRow = baseRow + (sp.anchorRow - startRow);
            }
          } else if (r + sp.rowspan > endRow) {
            sp.rowspan = std::max(1, endRow - r);
          }
          spRow[(size_t)c] = sp;
        }
      }
      acc->spans.push_back(std::move(spRow));
    }

    if (r < (int)next.rowPx.size()) {
      acc->rowPx.push_back(next.rowPx[(size_t)r]);
    } else if (!acc->rowPx.empty()) {
      acc->rowPx.push_back(acc->rowPx.back());
    }
  }

  if (acc->colPx.size() == next.colPx.size()) {
    for (size_t c = 0; c < acc->colPx.size(); ++c) {
      acc->colPx[c] = std::max(acc->colPx[c], next.colPx[c]);
    }
  }
  if (next.pageEnd > 0) acc->pageEnd = next.pageEnd;
}

// ---- OCR-page structural cleanup helpers ----------------------------------
// These operate on OCR results for PDF pages, which (unlike the text layer) come
// back with the page title / account block / blank rows / footer absorbed into the
// table and with the column header often merged into a single cell. Cleanup turns
// such a page into a proper header row + data rows so it can be merged/deduped and
// compared cleanly. (It cannot fix OCR mis-recognised characters — only layout.)
inline bool ocrIsDateCell(const std::string& raw) {
  size_t b = 0, e = raw.size();
  while (b < e && (unsigned char)raw[b] <= ' ') ++b;
  while (e > b && (unsigned char)raw[e - 1] <= ' ') --e;
  if (e - b < 8) return false;

  // Allow an optional time suffix after whitespace/newline (e.g. "2026-01-05 14:32:10").
  size_t dateEnd = b;
  while (dateEnd < e && (unsigned char)raw[dateEnd] > ' ') ++dateEnd;
  const size_t len = dateEnd - b;
  if (len < 8 || len > 10) return false;

  // Compact YYYYMMDD (e.g. 20260105).
  if (len == 8) {
    bool allDig = true;
    for (size_t i = b; i < dateEnd; ++i) {
      if (raw[i] < '0' || raw[i] > '9') { allDig = false; break; }
    }
    if (allDig) {
      const int yr = (raw[b] - '0') * 1000 + (raw[b + 1] - '0') * 100 +
                     (raw[b + 2] - '0') * 10 + (raw[b + 3] - '0');
      const int mo = (raw[b + 4] - '0') * 10 + (raw[b + 5] - '0');
      const int dy = (raw[b + 6] - '0') * 10 + (raw[b + 7] - '0');
      return yr >= 1990 && yr <= 2099 && mo >= 1 && mo <= 12 && dy >= 1 && dy <= 31;
    }
  }

  // Delimited YYYY-MM-DD, YYYY/MM/DD, or YYYY.MM.DD (also allowing single-digit M/D).
  for (size_t i = 0; i < 4; ++i) {
    if (raw[b + i] < '0' || raw[b + i] > '9') return false;
  }
  const char sep = raw[b + 4];
  if (sep != '-' && sep != '/' && sep != '.') return false;

  size_t pos = b + 5;
  int moDigits = 0;
  while (pos < dateEnd && raw[pos] >= '0' && raw[pos] <= '9') { ++pos; ++moDigits; }
  if (moDigits < 1 || moDigits > 2 || pos >= dateEnd || raw[pos] != sep) return false;
  ++pos;
  int dyDigits = 0;
  while (pos < dateEnd && raw[pos] >= '0' && raw[pos] <= '9') { ++pos; ++dyDigits; }
  return pos == dateEnd && dyDigits >= 1 && dyDigits <= 2;
}

inline int ocrNonEmptyCount(const std::vector<std::string>& row) {
  int n = 0;
  for (const auto& c : row) {
    for (unsigned char ch : c) {
      if (!std::isspace(ch)) { ++n; break; }
    }
  }
  return n;
}

inline int ocrHeaderScore(const std::vector<std::string>& row) {
  std::string j;
  for (const auto& c : row) j += c;
  static const char* kKw[] = {"交易日期", "记账日期", "交易时间", "币种", "金额",
                              "余额", "摘要", "户名", "借方", "贷方", "账户",
                              "序号", "对方", "渠道"};
  int s = 0;
  for (const char* k : kKw) {
    if (j.find(k) != std::string::npos) ++s;
  }
  return s;
}

inline std::vector<std::string> ocrSplitWs(const std::string& s) {
  std::vector<std::string> toks;
  std::string cur;
  for (unsigned char ch : s) {
    if (std::isspace(ch)) {
      if (!cur.empty()) { toks.push_back(cur); cur.clear(); }
    } else {
      cur.push_back((char)ch);
    }
  }
  if (!cur.empty()) toks.push_back(cur);
  return toks;
}

// "A/B" -> "A / B": reference headers render the slash with surrounding spaces.
inline std::string ocrSpaceSlash(const std::string& t) {
  std::string o;
  for (char c : t) {
    if (c == '/') o += " / ";
    else o.push_back(c);
  }
  std::string r;
  bool prevSp = false;
  for (char c : o) {
    const bool sp = (c == ' ');
    if (sp && prevSp) continue;
    r.push_back(c);
    prevSp = sp;
  }
  return r;
}

inline std::vector<std::string> ocrReduceToK(std::vector<std::string> t, int K) {
  while ((int)t.size() > K && t.size() > 1) {
    int pi = -1;
    for (int i = 1; i + 1 < (int)t.size(); ++i) {
      if (t[(size_t)i].size() <= 3 &&
          t[(size_t)i].find_first_not_of(" /\\-_.|") == std::string::npos) {
        pi = i;
        break;
      }
    }
    if (pi >= 0) {
      std::string merged = t[(size_t)(pi - 1)] + " " + t[(size_t)pi] + " " + t[(size_t)(pi + 1)];
      t[(size_t)(pi - 1)] = merged;
      t.erase(t.begin() + pi, t.begin() + pi + 2);
    } else {
      size_t bi = 0, bl = (size_t)-1;
      for (int i = 0; i + 1 < (int)t.size(); ++i) {
        const size_t l = t[(size_t)i].size() + t[(size_t)(i + 1)].size();
        if (l < bl) { bl = l; bi = (size_t)i; }
      }
      t[bi] = t[bi] + " " + t[bi + 1];
      t.erase(t.begin() + (std::ptrdiff_t)bi + 1);
    }
  }
  while ((int)t.size() < K) t.push_back(std::string());
  return t;
}

// Normalises an OCR cell: collapse whitespace, trim, and render parentheses in the
// full-width form used by the reference tables (OCR often returns half-width "()"
// with a stray space, e.g. "李建国 (房租)" -> "李建国（房租）").
inline std::string ocrNormalizeCell(const std::string& in) {
  std::string s;
  bool prevSp = true;  // trims leading whitespace
  for (unsigned char ch : in) {
    if (ch == ' ' || ch == '\t') {
      if (!prevSp) { s.push_back(' '); prevSp = true; }
    } else {
      s.push_back((char)ch);
      prevSp = false;
    }
  }
  while (!s.empty() && s.back() == ' ') s.pop_back();

  std::string t;
  for (char c : s) {
    if (c == '(') t += "\xEF\xBC\x88";       // （
    else if (c == ')') t += "\xEF\xBC\x89";  // ）
    else t.push_back(c);
  }
  auto replaceAll = [](std::string& str, const std::string& a, const std::string& b) {
    size_t p = 0;
    while ((p = str.find(a, p)) != std::string::npos) {
      str.replace(p, a.size(), b);
      p += b.size();
    }
  };
  replaceAll(t, " \xEF\xBC\x88", "\xEF\xBC\x88");  // " （" -> "（"
  replaceAll(t, "\xEF\xBC\x89 ", "\xEF\xBC\x89");  // "） " -> "）"

  // "摘要/对手" -> "摘要 / 对手" but keep ASCII-adjacent forms like "柜面/ATM".
  std::string u;
  u.reserve(t.size() + 8);
  for (size_t i = 0; i < t.size(); ++i) {
    const unsigned char c = (unsigned char)t[i];
    if (c == '/' && i > 0 && i + 1 < t.size() && (unsigned char)t[i - 1] >= 0x80 &&
        (unsigned char)t[i + 1] >= 0x80) {
      u += " / ";
    } else {
      u.push_back((char)c);
    }
  }
  // A sub-field label starts a new line in the source layout: "...月付）附言：..."
  // -> "...月付）\n附言：...". Insert a line break before 附言/备注/户号/账号 (dropping
  // any space that precedes it) unless it is already at the start of a line.
  {
    auto nlBefore = [&](std::string& s, const std::string& label) {
      size_t p = 0;
      while (p < s.size()) {
        size_t q = s.find(label, p);
        if (q == std::string::npos) break;
        if (q > 0 && s[q - 1] == ' ') { s.erase(q - 1, 1); --q; }
        if (q > 0 && s[q - 1] != '\n') { s.insert(q, "\n"); p = q + 1 + label.size(); }
        else p = q + label.size();
      }
    };
    nlBefore(u, "\xE9\x99\x84\xE8\xA8\x80\xEF\xBC\x9A");  // 附言：
    nlBefore(u, "\xE5\xA4\x87\xE6\xB3\xA8\xEF\xBC\x9A");  // 备注：
    nlBefore(u, "\xE6\x88\xB7\xE5\x8F\xB7\xEF\xBC\x9A");  // 户号：
    nlBefore(u, "\xE8\xB4\xA6\xE5\x8F\xB7\xEF\xBC\x9A");  // 账号：
  }

  // Drop a spurious space that sits between two CJK characters ("有限公 司" ->
  // "有限公司"), while keeping spaces adjacent to ASCII (e.g. "尾号 4321", "5**** 8899").
  std::string v;
  v.reserve(u.size());
  for (size_t i = 0; i < u.size(); ++i) {
    const unsigned char c = (unsigned char)u[i];
    if (c == ' ' && i > 0 && i + 1 < u.size()) {
      const unsigned char p = (unsigned char)u[i - 1];
      const unsigned char nx = (unsigned char)u[i + 1];
      if (p >= 0x80 && p <= 0xBF && nx >= 0xE0 && nx <= 0xEF) continue;  // between CJK
    }
    v.push_back((char)c);
  }

  // Clean stray spaces inside numeric/date tokens ("1, 234.56" -> "1,234.56",
  // "123 .45" -> "123.45", "2026 - 01 - 05" -> "2026-01-05", "- 500.00" -> "-500.00").
  auto isDig = [](unsigned char ch) { return ch >= '0' && ch <= '9'; };
  std::string w;
  w.reserve(v.size());
  for (size_t i = 0; i < v.size(); ++i) {
    const unsigned char c = (unsigned char)v[i];
    if (c == ' ' && i > 0 && i + 1 < v.size()) {
      const unsigned char p = (unsigned char)v[i - 1];
      const unsigned char nx = (unsigned char)v[i + 1];
      // Space between comma/dot and digit: "1, 234" or "123 .45"
      if ((p == ',' || p == '.') && isDig(nx)) continue;
      if (isDig(p) && (nx == ',' || nx == '.')) continue;
      // Space around '-' between digits (date or hyphenated account code)
      if (isDig(p) && nx == '-' && i + 2 < v.size() &&
          (isDig((unsigned char)v[i + 2]) || v[i + 2] == ' '))
        continue;
      if (p == '-' && isDig(nx)) {
        // Leading sign "- 500.00" or date "2026- 01"
        if (i == 1 || v[i - 2] == '\n' || v[i - 2] == ' ' || isDig((unsigned char)v[i - 2]))
          continue;
      }
      if (p == '+' && isDig(nx) && (i == 1 || v[i - 2] == '\n' || v[i - 2] == ' ')) continue;
    }
    w.push_back((char)c);
  }
  return w;
}

inline bool ocrLooksLikeAmount(const std::string& raw) {
  size_t b = 0, e = raw.size();
  while (b < e && (unsigned char)raw[b] <= ' ') ++b;
  while (e > b && (unsigned char)raw[e - 1] <= ' ') --e;
  if (e - b < 3) return false;
  bool hasDot = false;
  int digits = 0;
  for (size_t i = b; i < e; ++i) {
    const char c = raw[i];
    if (c >= '0' && c <= '9') {
      ++digits;
    } else if (c == '.') {
      if (hasDot) return false;
      hasDot = true;
    } else if (c == ',' || c == '+' || c == '-') {
      continue;
    } else {
      return false;
    }
  }
  return hasDot && digits >= 2;
}

inline bool ocrStartsSubField(const std::string& s) {
  static const char* kPrefixes[] = {"\xE9\x99\x84\xE8\xA8\x80\xEF\xBC\x9A",   // 附言：
                                    "\xE5\xA4\x87\xE6\xB3\xA8\xEF\xBC\x9A",   // 备注：
                                    "\xE6\x88\xB7\xE5\x8F\xB7\xEF\xBC\x9A",   // 户号：
                                    "\xE8\xB4\xA6\xE5\x8F\xB7\xEF\xBC\x9A"};  // 账号：
  for (const char* p : kPrefixes) {
    const size_t n = std::char_traits<char>::length(p);
    if (s.size() >= n && s.compare(0, n, p) == 0) return true;
  }
  return false;
}

inline std::string ocrRepairCurrencyToken(const std::string& cell) {
  size_t b = 0, e = cell.size();
  while (b < e && (unsigned char)cell[b] <= ' ') ++b;
  while (e > b && (unsigned char)cell[e - 1] <= ' ') --e;
  if (e - b != 3) return cell;
  std::string up;
  up.reserve(3);
  for (size_t i = b; i < e; ++i) {
    const unsigned char c = (unsigned char)cell[i];
    if (c >= 'a' && c <= 'z') up.push_back((char)(c - 'a' + 'A'));
    else up.push_back((char)c);
  }
  if (up == "ENY" || up == "GNY" || up == "CNV" || up == "CMY" || up == "ONY") return "CNY";
  if (up == "USO" || up == "U5D") return "USD";
  if (up == "HK0") return "HKD";
  if (up == "EVR") return "EUR";
  if (up == "JPV") return "JPY";
  return cell;
}

}  // namespace pdf_merge_detail

// Cleans one OCR-recognised PDF page table: strips the leading title/account block
// and trailing page footer, drops fully-empty rows/columns, and splits a merged
// single-cell column header into the data's column count. No-op when the page has
// no recognisable header and no leading noise.
inline void cleanOcrPageTable(PdfPageTable* t) {
  using namespace pdf_merge_detail;
  if (!t || t->grid.empty()) return;
  ensureRectangular(t);
  std::vector<std::vector<std::string>>& g = t->grid;
  bool structureChanged = false;

  int limit = (int)g.size() < 12 ? (int)g.size() : 12;
  int hdr = -1, best = 0;
  for (int i = 0; i < limit; ++i) {
    const int sc = ocrHeaderScore(g[(size_t)i]);
    if (sc > best) { best = sc; hdr = i; }
  }
  int firstData = -1;
  for (int i = 0; i < (int)g.size(); ++i) {
    bool hasDate = false;
    for (const auto& c : g[(size_t)i]) {
      if (ocrIsDateCell(c)) { hasDate = true; break; }
    }
    if (hasDate) { firstData = i; break; }
  }

  // Preserve physical empty rows, empty columns, and rowspan/colspan merges on non-bank
  // structured wired grids (e.g. printable Habit Trackers, checklists, blank tax/entry
  // forms), where deleting blank rows/columns collapses the true form geometry.
  const bool isBankStatementLike = (best >= 2 || firstData >= 0);
  const int origCols = g.empty() ? 0 : (int)g[0].size();
  if (!isBankStatementLike && t->tableCls == "wired_table" && origCols >= 4) {
    // Only trim trailing outer non-empty page-number / timestamp noise rows (never blank
    // physical wired rows or covered bottom rowspan rows) and normalize cell text.
    while (g.size() > 1 && !isRowEmpty(g.back()) && isPageNoiseRow(g.back())) {
      g.pop_back();
      if (t->spans.size() > g.size()) t->spans.pop_back();
      if (t->rowPx.size() > g.size()) t->rowPx.pop_back();
    }
    const int keptRows = (int)g.size();
    for (int r = 0; r < (int)t->spans.size(); ++r) {
      for (auto& sp : t->spans[(size_t)r]) {
        if (sp.anchorRow < 0 && r + sp.rowspan > keptRows) {
          sp.rowspan = std::max(1, keptRows - r);
        }
      }
    }
    for (auto& r : g) {
      for (auto& c : r) {
        if (!c.empty()) c = ocrNormalizeCell(c);
      }
    }
    return;
  }

  if (best >= 3) {
    if (hdr > 0) {
      g.erase(g.begin(), g.begin() + hdr);
      structureChanged = true;
    }
  } else if (firstData > 0) {
    g.erase(g.begin(), g.begin() + firstData);
    structureChanged = true;
  }
  if (g.empty()) return;

  {
    int ncols = 0;
    for (const auto& r : g) ncols = std::max(ncols, (int)r.size());
    std::vector<int> keep;
    for (int c = 0; c < ncols; ++c) {
      bool any = false;
      for (const auto& r : g) {
        if (c < (int)r.size() && ocrNonEmptyCount({r[(size_t)c]}) > 0) { any = true; break; }
      }
      if (any) keep.push_back(c);
    }
    if ((int)keep.size() != ncols && !keep.empty()) {
      std::vector<std::vector<std::string>> ng;
      ng.reserve(g.size());
      for (auto& r : g) {
        std::vector<std::string> nr;
        nr.reserve(keep.size());
        for (int c : keep) nr.push_back(c < (int)r.size() ? r[(size_t)c] : std::string());
        ng.push_back(std::move(nr));
      }
      g.swap(ng);
      structureChanged = true;
    }
  }

  int K = 0;
  for (size_t r = 1; r < g.size(); ++r) K = std::max(K, ocrNonEmptyCount(g[r]));
  if (K >= 2 && ocrNonEmptyCount(g[0]) == 1) {
    std::string htext;
    for (const auto& c : g[0]) {
      if (ocrNonEmptyCount({c}) > 0) { htext = c; break; }
    }
    std::vector<std::string> toks = ocrReduceToK(ocrSplitWs(htext), K);
    for (auto& tok : toks) tok = ocrSpaceSlash(tok);
    if ((int)toks.size() == K) {
      std::vector<std::string> hrow((size_t)K);
      for (int c = 0; c < K; ++c) hrow[(size_t)c] = toks[(size_t)c];
      g[0] = std::move(hrow);
      structureChanged = true;
    }
  }

  {
    std::vector<std::vector<std::string>> ng;
    ng.reserve(g.size());
    for (auto& r : g) {
      if (ocrNonEmptyCount(r) > 0) ng.push_back(std::move(r));
    }
    if (ng.size() != g.size()) structureChanged = true;
    g.swap(ng);
  }

  const size_t rowsBeforeNoise = g.size();
  stripTrailingNoiseRows(t);
  if (g.size() != rowsBeforeNoise) structureChanged = true;

  for (auto& r : g) {
    for (auto& c : r) c = ocrNormalizeCell(c);
  }

  // Repair rows shifted right by one: a stray empty leading cell pushed the date
  // into column 2. Shift such a row left (keeping the width) so columns realign.
  for (auto& r : g) {
    if (r.size() > 1 && ocrNonEmptyCount({r[0]}) == 0 && ocrIsDateCell(r[1])) {
      r.erase(r.begin());
      r.push_back(std::string());
      structureChanged = true;
    }
  }

  // Column-header-aware currency OCR typo repair (e.g. ENY -> CNY in a 币种/货币 column).
  if (g.size() >= 2) {
    for (size_t c = 0; c < g[0].size(); ++c) {
      const std::string hNorm = normalizeCellText(g[0][c]);
      if (hNorm.find("币种") != std::string::npos || hNorm.find("货币") != std::string::npos ||
          hNorm.find("currency") != std::string::npos) {
        for (size_t r = 1; r < g.size(); ++r) {
          if (c < g[r].size() && !g[r][c].empty()) g[r][c] = ocrRepairCurrencyToken(g[r][c]);
        }
      }
    }
  }

  // Fold orphan wrapped-continuation rows back into the preceding dated transaction row:
  // when SLANet splits a 2-line description/memo into an extra row with empty date & amount
  // cells, merge its 1-2 text cells back into the previous data row.
  if (g.size() >= 4 && !g[0].empty()) {
    int datedRows = 0;
    for (size_t r = 1; r < g.size(); ++r) {
      if (ocrIsDateCell(g[r][0])) ++datedRows;
    }
    if (datedRows >= 3) {
      std::vector<std::vector<std::string>> folded;
      folded.reserve(g.size());
      folded.push_back(std::move(g[0]));
      for (size_t r = 1; r < g.size(); ++r) {
        auto& row = g[r];
        const int filled = ocrNonEmptyCount(row);
        bool isSummary = false;
        const std::string joined = joinRowNormalized(row);
        if (containsAny(joined, {"合计", "小计", "总计", "收入笔数", "支出笔数", "本期发生"}))
          isSummary = true;
        bool hasAmount = false;
        for (const auto& cell : row) {
          if (ocrLooksLikeAmount(cell)) { hasAmount = true; break; }
        }
        const bool canFold = !folded.empty() && folded.size() > 1 &&
                             ocrIsDateCell(folded.back()[0]) && !isSummary && !hasAmount &&
                             ocrHeaderScore(row) < 2 && ocrNonEmptyCount({row[0]}) == 0 &&
                             filled >= 1 && filled <= 2;
        if (canFold) {
          auto& prev = folded.back();
          for (size_t c = 1; c < std::min(prev.size(), row.size()); ++c) {
            if (row[c].empty()) continue;
            if (prev[c].empty()) {
              prev[c] = std::move(row[c]);
            } else {
              const bool useNl = ocrStartsSubField(row[c]) ||
                                 prev[c].find('\n') != std::string::npos;
              if (useNl) {
                prev[c] += "\n" + row[c];
              } else {
                const unsigned char lastCh = (unsigned char)prev[c].back();
                const unsigned char firstCh = (unsigned char)row[c].front();
                const bool bothCjk = (lastCh >= 0x80 && firstCh >= 0xE0);
                if (!bothCjk) prev[c] += " ";
                prev[c] += row[c];
              }
            }
          }
        } else {
          folded.push_back(std::move(row));
        }
      }
      if (folded.size() != g.size()) structureChanged = true;
      g.swap(folded);
    }
  }

  if (structureChanged || t->spans.size() != g.size() ||
      (!g.empty() && !t->spans.empty() && t->spans[0].size() != g[0].size())) {
    t->spans.clear();
  }
  if (!g.empty() && (int)t->colPx.size() != (int)g[0].size()) t->colPx.clear();
  if (t->rowPx.size() > g.size()) t->rowPx.resize(g.size());
}

// Merges compatible consecutive PDF page tables into continuous tables (e.g. a 12-month
// bank statement spanning 15 pages becomes 1 clean table with repeated headers and page
// footers removed). Incompatible tables remain separate worksheets.
inline std::vector<PdfPageTable> mergePdfPageTables(std::vector<PdfPageTable> pageTables,
                                                    bool stripPageNoise = true) {
  using namespace pdf_merge_detail;
  std::vector<PdfPageTable> out;
  for (auto& pt : pageTables) {
    if (pt.grid.empty()) continue;
    ensureRectangular(&pt);
    if (stripPageNoise) stripTrailingNoiseRows(&pt);
    if (pt.grid.empty()) continue;

    if (out.empty()) {
      out.push_back(std::move(pt));
      continue;
    }

    PdfPageTable& acc = out.back();
    const int accCols = acc.grid.empty() ? 0 : (int)acc.grid[0].size();
    int candCols = pt.grid.empty() ? 0 : (int)pt.grid[0].size();

    // Only merge tables from consecutive pages (never same-page tables or tables separated
    // by prose-only pages).
    const bool nonConsecutive = (acc.pageEnd > 0 && pt.pageStart > 0 && pt.pageStart != acc.pageEnd + 1);
    bool compatible = !nonConsecutive && (accCols >= 2 && candCols == accCols);
    if (!nonConsecutive && !compatible && accCols >= 3 && std::abs(accCols - candCols) == 1) {
      if (alignMinorColumnDrift(acc.grid, &pt)) {
        candCols = (int)pt.grid[0].size();
        compatible = (candCols == accCols);
      }
    }

    if (!compatible) {
      out.push_back(std::move(pt));
      continue;
    }

    // TAB-03 Guard: If both tables start with an explicit account/period metadata banner
    // (e.g. "账号：6222...1111" vs "账号：6222...9999", or different statement months/periods)
    // whose digit signatures disagree, treat as distinct statements rather than silently merging.
    {
      auto extractMetaSignature = [](const std::vector<std::vector<std::string>>& g) -> std::string {
        const size_t probe = std::min<size_t>(g.size(), 3);
        for (size_t r = 0; r < probe; ++r) {
          const std::string j = joinRowNormalized(g[r]);
          if (containsAny(j, {"账号", "卡号", "户号", "账户", "账期", "对账期间", "accountno", "statementperiod"})) {
            std::string digs;
            for (unsigned char ch : j) {
              if (ch >= '0' && ch <= '9') digs.push_back((char)ch);
            }
            if (digs.size() >= 4) return digs;
          }
        }
        return {};
      };
      const std::string accSig = extractMetaSignature(acc.grid);
      const std::string candSig = extractMetaSignature(pt.grid);
      if (!accSig.empty() && !candSig.empty() && accSig != candSig) {
        out.push_back(std::move(pt));
        continue;
      }
    }

    const int startRow = findRepeatedHeaderEnd(acc.grid, pt.grid, stripPageNoise);
    if (startRow == 0 && !acc.grid.empty() && !pt.grid.empty()) {
      // If the next page starts with a brand-new text header unrelated to the previous
      // table's header, treat it as a separate table rather than a continuation.
      auto looksLikeTextHeader = [](const std::vector<std::string>& row) {
        int filled = 0, withDigits = 0;
        for (const auto& cell : row) {
          const std::string n = normalizeCellText(cell);
          if (n.empty()) continue;
          ++filled;
          for (char c : n) {
            if (c >= '0' && c <= '9') {
              ++withDigits;
              break;
            }
          }
        }
        return filled >= 2 && withDigits * 4 <= filled;
      };
      if (looksLikeTextHeader(acc.grid[0]) && looksLikeTextHeader(pt.grid[0])) {
        const int nCols = std::min((int)acc.grid[0].size(), (int)pt.grid[0].size());
        int matched = 0;
        for (int c = 0; c < nCols; ++c) {
          const std::string a = normalizeCellText(acc.grid[0][(size_t)c]);
          const std::string b = normalizeCellText(pt.grid[0][(size_t)c]);
          if (!a.empty() && a == b) ++matched;
        }
        if (nCols > 0 && matched * 4 < nCols) {
          out.push_back(std::move(pt));
          continue;
        }
      }
    }
    const int endRow = (int)pt.grid.size();
    if (startRow < endRow) {
      appendRowsToTable(&acc, pt, startRow, endRow);
    } else if (pt.pageEnd > 0) {
      // Page only contained a repeated header / footer; still advance the page span.
      acc.pageEnd = pt.pageEnd;
    }
  }

  // Assign readable sheet names when multiple tables remain; keep single table as "Sheet1".
  if (out.size() == 1) {
    out[0].sheetName = "Sheet1";
  } else {
    std::map<int, int> singlePageTotals;
    for (const auto& t : out) {
      if (t.pageStart > 0 && t.pageStart == t.pageEnd) ++singlePageTotals[t.pageStart];
    }
    std::map<int, int> singlePageSeen;
    for (size_t i = 0; i < out.size(); ++i) {
      if (out[i].pageStart > 0 && out[i].pageEnd > out[i].pageStart) {
        out[i].sheetName = "第" + std::to_string(out[i].pageStart) + "-" +
                           std::to_string(out[i].pageEnd) + "页";
      } else if (out[i].pageStart > 0) {
        const int p = out[i].pageStart;
        const int idx = ++singlePageSeen[p];
        out[i].sheetName = (singlePageTotals[p] > 1)
                               ? ("第" + std::to_string(p) + "页-表" + std::to_string(idx))
                               : ("第" + std::to_string(p) + "页");
      } else {
        out[i].sheetName = "Sheet" + std::to_string(i + 1);
      }
    }
  }
  return out;
}

}  // namespace tr
