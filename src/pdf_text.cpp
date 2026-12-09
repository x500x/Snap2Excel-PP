#include "pdf_text.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#pragma warning(push, 0)
#include <fpdf_text.h>
#include <fpdfview.h>
#pragma warning(pop)

#include "pdf_merge.h"  // parsePdfPageRange
#include "pdf_render.h"
#include "win_path.h"

namespace tr {
namespace {

struct Glyph {
  double y0;   // top edge, converted to top-down page coordinates (points)
  double x0;   // left
  double x1;   // right
  std::string s;
};

using Line = std::vector<Glyph>;

std::string cpToUtf8(unsigned int cp) {
  std::string o;
  if (cp < 0x80) {
    o.push_back((char)cp);
  } else if (cp < 0x800) {
    o.push_back((char)(0xC0 | (cp >> 6)));
    o.push_back((char)(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    o.push_back((char)(0xE0 | (cp >> 12)));
    o.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
    o.push_back((char)(0x80 | (cp & 0x3F)));
  } else {
    o.push_back((char)(0xF0 | (cp >> 18)));
    o.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
    o.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
    o.push_back((char)(0x80 | (cp & 0x3F)));
  }
  return o;
}

std::string trim(const std::string& s) {
  size_t b = 0, e = s.size();
  while (b < e && (unsigned char)s[b] <= ' ') ++b;
  while (e > b && (unsigned char)s[e - 1] <= ' ') --e;
  return s.substr(b, e - b);
}

bool isDateStr(const std::string& s) {
  const std::string t = trim(s);
  if (t.size() < 8 || t.size() > 10) return false;
  int digits = 0;
  for (size_t i = 0; i < t.size(); ++i) {
    const char c = t[i];
    if (i == 4 || i == 7) {
      if (c != '-') return false;
    } else if (c >= '0' && c <= '9') {
      ++digits;
    } else {
      return false;
    }
  }
  return digits >= 6;
}

bool isNoise(const std::string& s) {
  const std::string t = trim(s);
  if (t.empty()) return true;
  auto has = [&](const char* n) { return t.find(n) != std::string::npos; };
  if (has("打印时间") || has("本人核对") || has("说明：")) return true;
  if (has("页") && (has("共") || has("/"))) return true;
  return false;
}

bool startsField(const std::string& s) {
  static const char* kFields[] = {"附言", "备注", "户号", "账号", "对方", "摘要", "户名"};
  for (const char* f : kFields) {
    const size_t n = std::strlen(f);
    if (s.size() >= n && s.compare(0, n, f) == 0) return true;
  }
  return false;
}

std::vector<Glyph> loadPageGlyphs(FPDF_TEXTPAGE tp, double H) {
  std::vector<Glyph> out;
  const int n = FPDFText_CountChars(tp);
  out.reserve((size_t)std::max(0, n));
  for (int i = 0; i < n; ++i) {
    const double fs = FPDFText_GetFontSize(tp, i);
    const float ang = FPDFText_GetCharAngle(tp, i);
    if (fs > 18.0 || (ang > -0.5f && std::fabs((double)ang) > 0.1)) continue;  // watermark
    const unsigned int u = FPDFText_GetUnicode(tp, i);
    if (u == 0 || u == 0xFFFE || u == 0xFFFF || u == '\r' || u == '\n' || u == '\t') continue;
    double l = 0, r = 0, b = 0, t = 0;
    if (!FPDFText_GetCharBox(tp, i, &l, &r, &b, &t)) continue;
    Glyph g;
    g.y0 = H - b;  // baseline (bottom) — punctuation/star glyphs share the text baseline
    g.x0 = l;
    g.x1 = r;
    g.s = cpToUtf8(u);
    (void)t;  // top edge not needed; baseline (bottom) is used for clustering
    out.push_back(std::move(g));
  }
  return out;
}

std::vector<Line> clusterLines(std::vector<Glyph> glyphs, double tol) {
  std::sort(glyphs.begin(), glyphs.end(), [](const Glyph& a, const Glyph& b) {
    if (a.y0 != b.y0) return a.y0 < b.y0;
    return a.x0 < b.x0;
  });
  std::vector<Line> lines;
  Line cur;
  double lasty = 0;
  bool have = false;
  for (auto& g : glyphs) {
    if (have && g.y0 - lasty > tol) {
      lines.push_back(std::move(cur));
      cur.clear();
    }
    cur.push_back(std::move(g));
    lasty = cur.back().y0;
    have = true;
  }
  if (!cur.empty()) lines.push_back(std::move(cur));
  return lines;
}

std::string lineJoined(const Line& ln) {
  std::vector<const Glyph*> ps;
  ps.reserve(ln.size());
  for (const auto& g : ln) ps.push_back(&g);
  std::sort(ps.begin(), ps.end(), [](const Glyph* a, const Glyph* b) { return a->x0 < b->x0; });
  std::string s;
  for (const Glyph* g : ps) s += g->s;
  return s;
}

double lineY(const Line& ln) {
  if (ln.empty()) return 0.0;
  double sum = 0;
  for (const auto& g : ln) sum += g.y0;
  return sum / (double)ln.size();
}

// Splits a line into horizontal segments at gaps > gapT, returning per-segment text + left x.
struct Seg {
  std::string text;
  double x0;
  double x1;
};
std::vector<Seg> splitSegs(const Line& ln, double gapT) {
  std::vector<const Glyph*> ps;
  ps.reserve(ln.size());
  for (const auto& g : ln) ps.push_back(&g);
  std::sort(ps.begin(), ps.end(), [](const Glyph* a, const Glyph* b) { return a->x0 < b->x0; });
  std::vector<Seg> out;
  Seg cur;
  bool have = false;
  double lastx1 = 0;
  for (const Glyph* g : ps) {
    if (have && g->x0 - lastx1 > gapT) {
      out.push_back(cur);
      cur = Seg();
    }
    if (!have || cur.text.empty()) {
      cur.x0 = g->x0;
    }
    cur.text += g->s;
    cur.x1 = g->x1;
    lastx1 = g->x1;
    have = true;
  }
  if (have) out.push_back(cur);
  return out;
}

int columnOf(double cx, const std::vector<double>& bounds) {
  const int ncols = (int)bounds.size() - 1;
  int col = 0;
  while (col + 1 < ncols && cx > bounds[(size_t)(col + 1)]) ++col;
  return col;
}

std::vector<std::string> assignLine(const Line& ln, const std::vector<double>& bounds) {
  const int ncols = (int)bounds.size() - 1;
  std::vector<std::string> cells((size_t)ncols);
  std::vector<const Glyph*> ps;
  ps.reserve(ln.size());
  for (const auto& g : ln) ps.push_back(&g);
  std::sort(ps.begin(), ps.end(), [](const Glyph* a, const Glyph* b) { return a->x0 < b->x0; });
  for (const Glyph* g : ps) {
    const double cx = (g->x0 + g->x1) / 2.0;
    const int col = columnOf(cx, bounds);
    cells[(size_t)col] += g->s;
  }
  for (auto& c : cells) c = trim(c);
  return cells;
}

std::vector<std::string> assignSummary(const Line& ln, const std::vector<double>& bounds) {
  const int ncols = (int)bounds.size() - 1;
  std::vector<std::string> cells((size_t)ncols);
  for (const Seg& seg : splitSegs(ln, 8.0)) {
    const std::string txt = trim(seg.text);
    if (txt.empty()) continue;
    const int col = columnOf(seg.x0, bounds);
    if (!cells[(size_t)col].empty()) cells[(size_t)col] += " " + txt;
    else cells[(size_t)col] = txt;
  }
  return cells;
}

std::vector<double> dataBounds(const std::vector<Line>& lines) {
  std::vector<const Line*> dl;
  for (const auto& ln : lines) {
    const std::vector<Seg> segs = splitSegs(ln, 10.0);
    if (!segs.empty() && isDateStr(segs[0].text)) dl.push_back(&ln);
  }
  if (dl.empty()) return {};
  double lo = 1e18, hi = -1e18;
  for (const Line* ln : dl) {
    for (const auto& g : *ln) {
      lo = std::min(lo, g.x0);
      hi = std::max(hi, g.x1);
    }
  }
  if (!(hi > lo)) return {};
  const int N = (int)std::ceil(hi - lo) + 1;
  if (N <= 0 || N > 200000) return {};
  std::vector<char> occ((size_t)N, 0);
  for (const Line* ln : dl) {
    for (const auto& g : *ln) {
      int a = (int)(g.x0 - lo);
      int b = (int)(g.x1 - lo);
      if (a < 0) a = 0;
      if (b >= N) b = N - 1;
      for (int k = a; k <= b; ++k) occ[(size_t)k] = 1;
    }
  }
  std::vector<double> bounds;
  bounds.push_back(lo - 1.0);
  int k = 0;
  while (k < N) {
    if (!occ[(size_t)k]) {
      int j = k;
      while (j < N && !occ[(size_t)j]) ++j;
      if (j - k >= 6 && k > 0 && j < N) bounds.push_back(lo + (k + j) / 2.0);
      k = j;
    } else {
      ++k;
    }
  }
  bounds.push_back(hi + 1.0);
  return bounds;
}

std::string joinFrags(const std::vector<std::pair<double, std::string>>& frags) {
  if (frags.empty()) return std::string();
  std::vector<std::pair<double, std::string>> v = frags;
  std::sort(v.begin(), v.end(),
            [](const std::pair<double, std::string>& a, const std::pair<double, std::string>& b) {
              return a.first < b.first;
            });
  std::string out = v[0].second;
  for (size_t i = 1; i < v.size(); ++i) {
    if (startsField(v[i].second)) out += "\n" + v[i].second;
    else out += v[i].second;
  }
  return out;
}

void ensurePdfium() {
  static std::once_flag once;
  std::call_once(once, [] { FPDF_InitLibrary(); });
}

}  // namespace

bool extractPdfTextTables(const std::string& utf8Path, const std::string& password,
                          const std::string& pageRange, std::vector<PdfTextTable>* out,
                          std::wstring* why) {
  if (!out) return false;
  out->clear();
  auto fail = [&](const wchar_t* msg) {
    if (why) *why = msg;
    return false;
  };

  std::string bytes;
  std::wstring ioWhy;
  if (!readFileBytes(utf8Path, bytes, &ioWhy)) return fail(ioWhy.c_str());
  if (bytes.empty()) return fail(L"PDF 文件为空");

  std::lock_guard<std::mutex> pdfLock(pdfiumMutex());
  ensurePdfium();
  FPDF_DOCUMENT doc = FPDF_LoadMemDocument(bytes.data(), (int)bytes.size(),
                                           password.empty() ? nullptr : password.c_str());
  if (!doc) return fail(L"PDFium 无法打开文档");

  struct DocGuard {
    FPDF_DOCUMENT d;
    ~DocGuard() { FPDF_CloseDocument(d); }
  } dg{doc};

  const int pageCount = FPDF_GetPageCount(doc);
  std::vector<int> pages;
  std::string rangeErr;
  if (!parsePdfPageRange(pageRange, pageCount, &pages, &rangeErr)) return fail(L"PDF 页码范围无效");

  std::vector<std::vector<std::string>> rows;
  std::vector<double> colPx;
  bool headerAdded = false;
  int firstPage = 0, lastPage = 0;

  for (int p : pages) {
    FPDF_PAGE page = FPDF_LoadPage(doc, p);
    if (!page) continue;
    FPDF_TEXTPAGE tp = FPDFText_LoadPage(page);
    if (!tp) {
      FPDF_ClosePage(page);
      continue;
    }
    const double H = (double)FPDF_GetPageHeightF(page);
    std::vector<Glyph> glyphs = loadPageGlyphs(tp, H);
    FPDFText_ClosePage(tp);
    FPDF_ClosePage(page);
    if (glyphs.empty()) continue;

    std::vector<Line> lines = clusterLines(std::move(glyphs), 3.0);
    int hi = -1;
    for (int i = 0; i < (int)lines.size(); ++i) {
      const std::string j = lineJoined(lines[(size_t)i]);
      if ((j.find("记账日期") != std::string::npos || j.find("交易日期") != std::string::npos) &&
          j.find("余额") != std::string::npos) {
        hi = i;
        break;
      }
    }
    if (hi < 0) continue;

    std::vector<Line> below(lines.begin() + hi + 1, lines.end());
    const std::vector<Seg> hs = splitSegs(lines[(size_t)hi], 10.0);
    const int hdrCols = (int)hs.size();
    std::vector<double> bounds = dataBounds(below);
    int ncols = (int)bounds.size() - 1;
    if (hdrCols < 2 || ncols != hdrCols) {
      // Data projection can merge physically-abutting columns (e.g. a right-aligned
      // balance column touching a left-aligned summary column). When its column count
      // disagrees with the header's segment count, rebuild boundaries from the header
      // segment centres instead.
      std::vector<double> centers;
      centers.reserve(hs.size());
      for (const Seg& s : hs) centers.push_back((s.x0 + s.x1) / 2.0);
      std::sort(centers.begin(), centers.end());
      if ((int)centers.size() < 2) continue;
      bounds.clear();
      bounds.push_back(-1e9);
      for (size_t i = 0; i + 1 < centers.size(); ++i)
        bounds.push_back((centers[i] + centers[i + 1]) / 2.0);
      bounds.push_back(1e9);
      ncols = (int)bounds.size() - 1;
    }

    if (!headerAdded) {
      rows.push_back(assignLine(lines[(size_t)hi], bounds));
      headerAdded = true;
      firstPage = p + 1;
      // Column widths from the detected boundaries (clamped positive).
      colPx.assign((size_t)ncols, 60.0);
      for (int c = 0; c < ncols; ++c) {
        const double w = bounds[(size_t)(c + 1)] - bounds[(size_t)c];
        if (w > 1.0 && w < 2000.0) colPx[(size_t)c] = w;
      }
    }
    lastPage = p + 1;

    // Row anchors: lines whose first cell is a date.
    std::vector<int> anchorLineIdx;
    std::vector<double> anchorY;
    for (int i = hi + 1; i < (int)lines.size(); ++i) {
      const std::vector<std::string> cells = assignLine(lines[(size_t)i], bounds);
      if (!cells.empty() && isDateStr(cells[0])) {
        anchorLineIdx.push_back(i);
        anchorY.push_back(lineY(lines[(size_t)i]));
      }
    }

    std::vector<std::vector<std::vector<std::pair<double, std::string>>>> rm(
        anchorY.size(), std::vector<std::vector<std::pair<double, std::string>>>(  // NOLINT
                          (size_t)ncols));
    std::vector<std::vector<std::string>> extras;

    for (int i = hi + 1; i < (int)lines.size(); ++i) {
      const std::string j = lineJoined(lines[(size_t)i]);
      if (isNoise(j)) continue;
      const std::vector<std::string> cells = assignLine(lines[(size_t)i], bounds);
      if (!cells.empty() && isDateStr(cells[0])) continue;  // anchor line, added below
      if (j.find("合计") != std::string::npos) {
        extras.push_back(assignSummary(lines[(size_t)i], bounds));
        continue;
      }
      if (anchorY.empty()) continue;
      const double ly = lineY(lines[(size_t)i]);
      size_t best = 0;
      double bestd = 1e18;
      for (size_t a = 0; a < anchorY.size(); ++a) {
        const double d = std::fabs(anchorY[a] - ly);
        if (d < bestd) {
          bestd = d;
          best = a;
        }
      }
      for (int c = 0; c < ncols; ++c) {
        if (!cells[(size_t)c].empty()) rm[best][(size_t)c].push_back({ly, cells[(size_t)c]});
      }
    }

    for (size_t a = 0; a < anchorLineIdx.size(); ++a) {
      const std::vector<std::string> cells = assignLine(lines[(size_t)anchorLineIdx[a]], bounds);
      for (int c = 0; c < ncols; ++c) {
        if (!cells[(size_t)c].empty())
          rm[a][(size_t)c].push_back({anchorY[a], cells[(size_t)c]});
      }
    }

    for (size_t a = 0; a < anchorLineIdx.size(); ++a) {
      std::vector<std::string> row((size_t)ncols);
      for (int c = 0; c < ncols; ++c) row[(size_t)c] = joinFrags(rm[a][(size_t)c]);
      rows.push_back(std::move(row));
    }
    for (auto& e : extras) rows.push_back(std::move(e));
  }

  if (rows.empty()) return fail(L"PDF 无可用文本层表格");

  PdfTextTable t;
  t.grid = std::move(rows);
  t.colPx = std::move(colPx);
  t.pageStart = firstPage;
  t.pageEnd = lastPage;
  out->push_back(std::move(t));
  return true;
}

}  // namespace tr
