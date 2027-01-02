#include "pdf_text.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#pragma warning(push, 0)
#include <fpdf_edit.h>
#include <fpdf_text.h>
#include <fpdfview.h>
#pragma warning(pop)

#include "pdf_merge.h"  // parsePdfPageRange
#include "pdf_render.h"
#include "win_path.h"

namespace tr {
namespace {

struct Glyph {
  double y0;   // tight ink bottom in top-down displayed points (bank-statement legacy compatible)
  double yc;   // typographic vertical center in top-down displayed points
  double x0;   // tight ink left
  double x1;   // tight ink right
  double lx0;  // loose typographic advance left
  double lx1;  // loose typographic advance right
  double fs;   // font size (points)
  std::string s;
};

using Line = std::vector<Glyph>;

std::string cpToUtf8(unsigned int cp) {
  std::string o;
  if (cp < 0x80) {
    o.push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    o.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    o.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    o.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    o.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    o.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    o.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
  return o;
}

std::string trim(const std::string& s) {
  size_t b = 0, e = s.size();
  while (b < e && static_cast<unsigned char>(s[b]) <= ' ') ++b;
  while (e > b && static_cast<unsigned char>(s[e - 1]) <= ' ') --e;
  return s.substr(b, e - b);
}

size_t countUtf8Codepoints(const std::string& s) {
  size_t n = 0;
  for (unsigned char c : s) {
    if ((c & 0xC0) != 0x80 && c > ' ') ++n;
  }
  return n;
}

bool isNumericOrCodeCell(const std::string& raw) {
  const std::string s = trim(raw);
  if (s.empty() || s.size() > 28) return false;
  int digits = 0, alpha = 0, other = 0;
  for (size_t i = 0; i < s.size();) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c >= '0' && c <= '9') {
      ++digits;
      ++i;
    } else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
      ++alpha;
      ++i;
    } else if (c == '.' || c == ',' || c == '-' || c == '+' || c == '%' || c == '/' ||
               c == ':' || c == '$' || c == '(' || c == ')' || c == '_' || c == ' ') {
      ++i;
    } else if (i + 1 < s.size() && c == 0xC2 && static_cast<unsigned char>(s[i + 1]) == 0xA5) {
      i += 2;
    } else if (i + 2 < s.size() && c == 0xEF && static_cast<unsigned char>(s[i + 1]) == 0xBF &&
               static_cast<unsigned char>(s[i + 2]) == 0xA5) {
      i += 3;
    } else {
      ++other;
      int len = (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1;
      i += static_cast<size_t>(len);
    }
  }
  if (other > 0) return false;
  return digits >= 1 && alpha <= 6;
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

struct Affine2D {
  double a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
  Affine2D compose(const Affine2D& inner) const {
    return {
        a * inner.a + c * inner.b,
        b * inner.a + d * inner.b,
        a * inner.c + c * inner.d,
        b * inner.c + d * inner.d,
        a * inner.e + c * inner.f + e,
        b * inner.e + d * inner.f + f,
    };
  }
  void apply(double x, double y, double* ox, double* oy) const {
    *ox = a * x + c * y + e;
    *oy = b * x + d * y + f;
  }
  void applyRect(double l, double bot, double r, double t,
                 double* minX, double* minY, double* maxX, double* maxY) const {
    double xs[4], ys[4];
    apply(l, bot, &xs[0], &ys[0]);
    apply(r, bot, &xs[1], &ys[1]);
    apply(l, t, &xs[2], &ys[2]);
    apply(r, t, &xs[3], &ys[3]);
    *minX = std::min({xs[0], xs[1], xs[2], xs[3]});
    *maxX = std::max({xs[0], xs[1], xs[2], xs[3]});
    *minY = std::min({ys[0], ys[1], ys[2], ys[3]});
    *maxY = std::max({ys[0], ys[1], ys[2], ys[3]});
  }
};

Affine2D buildPageToDisplay(FPDF_PAGE page, double pageW, double pageH) {
  const double scale = 16.0;
  const int devW = std::max(16, static_cast<int>(std::lround(pageW * scale)));
  const int devH = std::max(16, static_cast<int>(std::lround(pageH * scale)));
  int x0 = 0, y0 = 0, x1 = 0, y1 = 0, x2 = 0, y2 = 0;
  if (FPDF_PageToDevice(page, 0, 0, devW, devH, 0, 0.0, 0.0, &x0, &y0) &&
      FPDF_PageToDevice(page, 0, 0, devW, devH, 0, 100.0, 0.0, &x1, &y1) &&
      FPDF_PageToDevice(page, 0, 0, devW, devH, 0, 0.0, 100.0, &x2, &y2)) {
    const double invS = 1.0 / scale;
    const double ox = x0 * invS;
    const double oy = y0 * invS;
    return {(x1 - x0) * invS / 100.0, (y1 - y0) * invS / 100.0,
            (x2 - x0) * invS / 100.0, (y2 - y0) * invS / 100.0, ox, oy};
  }
  return {1.0, 0.0, 0.0, -1.0, 0.0, pageH};
}

std::vector<Glyph> loadPageGlyphs(FPDF_PAGE page, FPDF_TEXTPAGE tp, const Affine2D& ptd) {
  std::vector<Glyph> out;
  const int n = FPDFText_CountChars(tp);
  out.reserve(static_cast<size_t>(std::max(0, n)));
  const int rot = FPDFPage_GetRotation(page) & 3;
  constexpr double kHalfPi = 1.5707963267948966;
  for (int i = 0; i < n; ++i) {
    const double fs = FPDFText_GetFontSize(tp, i);
    const float ang = FPDFText_GetCharAngle(tp, i);
    if (fs > 18.0) continue;
    if (ang > -0.5f) {
      const double normAng = std::fmod(std::fabs(static_cast<double>(ang)), kHalfPi);
      const double distOrtho = std::min(normAng, kHalfPi - normAng);
      if (rot == 0 && std::fabs(static_cast<double>(ang)) > 0.1) continue;
      if (rot != 0 && distOrtho > 0.12) continue;
    }
    const unsigned int u = FPDFText_GetUnicode(tp, i);
    if (u == 0 || u == 0xFFFE || u == 0xFFFF || u == '\r' || u == '\n' || u == '\t' ||
        u == 0x0B || u == 0x0C) {
      continue;
    }
    double l = 0, r = 0, b = 0, t = 0;
    if (!FPDFText_GetCharBox(tp, i, &l, &r, &b, &t)) continue;
    double minX = 0, minY = 0, maxX = 0, maxY = 0;
    ptd.applyRect(l, b, r, t, &minX, &minY, &maxX, &maxY);

    Glyph g;
    g.x0 = minX;
    g.x1 = maxX;
    g.y0 = maxY;
    g.lx0 = minX;
    g.lx1 = maxX;
    g.yc = 0.5 * (minY + maxY);
    g.fs = fs > 0.0 ? fs : 10.0;

    FS_RECTF lr{};
    if (FPDFText_GetLooseCharBox(tp, i, &lr) &&
        (lr.right > lr.left || u == ' ') && lr.top > lr.bottom) {
      double lMinX = 0, lMinY = 0, lMaxX = 0, lMaxY = 0;
      ptd.applyRect(lr.left, lr.bottom, lr.right, lr.top, &lMinX, &lMinY, &lMaxX, &lMaxY);
      if (lMaxX >= lMinX && lMaxY > lMinY) {
        g.lx0 = lMinX;
        g.lx1 = lMaxX;
        g.yc = 0.5 * (lMinY + lMaxY);
      }
    }

    g.s = cpToUtf8(u);
    out.push_back(std::move(g));
  }
  return out;
}

// TAB-03: Detect broken ToUnicode / CID-to-Unicode font maps that emit U+FFFD or
// Private Use Area (U+E000..U+F8FF) mojibake so those pages cleanly fall back to OCR.
bool isGlyphStreamUsable(const std::vector<Glyph>& glyphs) {
  if (glyphs.empty()) return false;
  size_t nonSpace = 0;
  size_t garbled = 0;
  for (const auto& g : glyphs) {
    if (g.s.empty() || g.s == " ") continue;
    ++nonSpace;
    const unsigned char b0 = static_cast<unsigned char>(g.s[0]);
    uint32_t cp = b0;
    if ((b0 & 0xE0) == 0xC0 && g.s.size() >= 2) {
      cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(g.s[1]) & 0x3Fu);
    } else if ((b0 & 0xF0) == 0xE0 && g.s.size() >= 3) {
      cp = ((b0 & 0x0Fu) << 12) | ((static_cast<unsigned char>(g.s[1]) & 0x3Fu) << 6) |
           (static_cast<unsigned char>(g.s[2]) & 0x3Fu);
    }
    if (cp == 0xFFFDu || (cp >= 0xE000u && cp <= 0xF8FFu) || cp < 0x20u) {
      ++garbled;
    }
  }
  if (nonSpace == 0) return false;
  return (garbled * 100 <= nonSpace * 8);
}

// TAB-03: Detect hybrid pages where a large scanned raster image sits underneath a
// tiny header/footer text layer so inspectPdfPagesLayout routes them to OCR instead
// of skipping them as prose-only electronic pages.
bool pageHasLargeEmbeddedScanImage(FPDF_PAGE page, double W, double H) {
  if (!page || W <= 1.0 || H <= 1.0) return false;
  const int nObj = FPDFPage_CountObjects(page);
  const double pageArea = W * H;
  for (int i = 0; i < nObj; ++i) {
    FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
    if (!obj || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_IMAGE) continue;
    float l = 0, b = 0, r = 0, t = 0;
    if (FPDFPageObj_GetBounds(obj, &l, &b, &r, &t)) {
      const double area = std::max(0.0, static_cast<double>(r - l)) *
                          std::max(0.0, static_cast<double>(t - b));
      if (area >= pageArea * 0.35) return true;
    }
  }
  return false;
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

std::vector<Line> clusterLinesByCenter(std::vector<Glyph> glyphs, double minTol = 3.2) {
  glyphs.erase(
      std::remove_if(glyphs.begin(), glyphs.end(),
                     [](const Glyph& g) {
                       return g.s == " " && (g.x1 - g.x0) <= 1e-3 && (g.lx1 - g.lx0) <= 1e-3;
                     }),
      glyphs.end());
  std::sort(glyphs.begin(), glyphs.end(), [](const Glyph& a, const Glyph& b) {
    if (a.yc != b.yc) return a.yc < b.yc;
    return a.lx0 < b.lx0;
  });
  std::vector<Line> lines;
  Line cur;
  double meanYc = 0.0;
  for (auto& g : glyphs) {
    const double tol = std::max(minTol, g.fs * 0.40);
    if (!cur.empty() && std::fabs(g.yc - meanYc) > tol) {
      lines.push_back(std::move(cur));
      cur.clear();
      meanYc = 0.0;
    }
    const double n = static_cast<double>(cur.size());
    meanYc = (meanYc * n + g.yc) / (n + 1.0);
    cur.push_back(std::move(g));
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
  return sum / static_cast<double>(ln.size());
}

double lineCenterY(const Line& ln) {
  if (ln.empty()) return 0.0;
  double sum = 0;
  for (const auto& g : ln) sum += g.yc;
  return sum / static_cast<double>(ln.size());
}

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
  Seg cur{};
  bool have = false;
  double lastx1 = 0;
  for (const Glyph* g : ps) {
    if (have && g->x0 - lastx1 > gapT) {
      out.push_back(cur);
      cur = Seg{};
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

std::vector<Seg> splitSegsLoose(const Line& ln, double gapT) {
  std::vector<const Glyph*> ps;
  ps.reserve(ln.size());
  for (const auto& g : ln) {
    if (g.s == " " && g.x1 <= g.x0) continue;
    ps.push_back(&g);
  }
  std::sort(ps.begin(), ps.end(), [](const Glyph* a, const Glyph* b) { return a->lx0 < b->lx0; });
  std::vector<Seg> out;
  Seg cur{};
  bool have = false;
  double lastLx1 = 0;
  for (const Glyph* g : ps) {
    if (g->s == " ") {
      if (have && !cur.text.empty() && cur.text.back() != ' ' && g->lx1 - lastLx1 <= gapT) {
        cur.text.push_back(' ');
        lastLx1 = std::max(lastLx1, g->lx1);
      }
      continue;
    }
    if (have && g->lx0 - lastLx1 > gapT) {
      cur.text = trim(cur.text);
      if (!cur.text.empty()) out.push_back(cur);
      cur = Seg{};
      have = false;
    }
    if (!have || cur.text.empty()) {
      cur.x0 = g->lx0;
    }
    cur.text += g->s;
    cur.x1 = g->lx1;
    lastLx1 = g->lx1;
    have = true;
  }
  if (have) {
    cur.text = trim(cur.text);
    if (!cur.text.empty()) out.push_back(cur);
  }
  return out;
}

int columnOf(double cx, const std::vector<double>& bounds) {
  const int ncols = static_cast<int>(bounds.size()) - 1;
  int col = 0;
  while (col + 1 < ncols && cx > bounds[static_cast<size_t>(col + 1)]) ++col;
  return col;
}

std::vector<std::string> assignLine(const Line& ln, const std::vector<double>& bounds) {
  const int ncols = static_cast<int>(bounds.size()) - 1;
  std::vector<std::string> cells(static_cast<size_t>(ncols));
  std::vector<const Glyph*> ps;
  ps.reserve(ln.size());
  for (const auto& g : ln) ps.push_back(&g);
  std::sort(ps.begin(), ps.end(), [](const Glyph* a, const Glyph* b) { return a->x0 < b->x0; });
  for (const Glyph* g : ps) {
    const double cx = (g->x0 + g->x1) / 2.0;
    const int col = columnOf(cx, bounds);
    cells[static_cast<size_t>(col)] += g->s;
  }
  for (auto& c : cells) c = trim(c);
  return cells;
}

std::vector<std::string> assignSummary(const Line& ln, const std::vector<double>& bounds) {
  const int ncols = static_cast<int>(bounds.size()) - 1;
  std::vector<std::string> cells(static_cast<size_t>(ncols));
  for (const Seg& seg : splitSegs(ln, 8.0)) {
    const std::string txt = trim(seg.text);
    if (txt.empty()) continue;
    const int col = columnOf(seg.x0, bounds);
    if (!cells[static_cast<size_t>(col)].empty()) cells[static_cast<size_t>(col)] += " " + txt;
    else cells[static_cast<size_t>(col)] = txt;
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
  const int N = static_cast<int>(std::ceil(hi - lo)) + 1;
  if (N <= 0 || N > 200000) return {};
  std::vector<char> occ(static_cast<size_t>(N), 0);
  for (const Line* ln : dl) {
    for (const auto& g : *ln) {
      int a = static_cast<int>(g.x0 - lo);
      int b = static_cast<int>(g.x1 - lo);
      if (a < 0) a = 0;
      if (b >= N) b = N - 1;
      for (int k = a; k <= b; ++k) occ[static_cast<size_t>(k)] = 1;
    }
  }
  std::vector<double> bounds;
  bounds.push_back(lo - 1.0);
  int k = 0;
  while (k < N) {
    if (!occ[static_cast<size_t>(k)]) {
      int j = k;
      while (j < N && !occ[static_cast<size_t>(j)]) ++j;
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

inline void ensurePdfium() { ensurePdfiumInit(); }

// ---------------------------------------------------------------------------
// General electronic-PDF table extraction (vector grid + 3-line/zebra + wireless)
// ---------------------------------------------------------------------------
struct VecSeg {
  double coord;  // y for horizontal, x for vertical (top-down displayed page points)
  double a;      // start along perpendicular axis
  double b;      // end along perpendicular axis
};

void collectObjectSegments(FPDF_PAGEOBJECT obj, const Affine2D& parentCtm, const Affine2D& ptd,
                           std::vector<VecSeg>* hSegs, std::vector<VecSeg>* vSegs,
                           std::vector<VecSeg>* bandHSegs, int depth) {
  if (!obj || depth > 8) return;
  const int type = FPDFPageObj_GetType(obj);
  FS_MATRIX fm{1, 0, 0, 1, 0, 0};
  Affine2D local;
  if (FPDFPageObj_GetMatrix(obj, &fm)) {
    local = {fm.a, fm.b, fm.c, fm.d, fm.e, fm.f};
  }
  const Affine2D ctm = parentCtm.compose(local);

  if (type == FPDF_PAGEOBJ_FORM) {
    const int cnt = FPDFFormObj_CountObjects(obj);
    for (int i = 0; i < cnt; ++i) {
      collectObjectSegments(FPDFFormObj_GetObject(obj, static_cast<unsigned long>(i)), ctm, ptd,
                            hSegs, vSegs, bandHSegs, depth + 1);
    }
    return;
  }
  if (type != FPDF_PAGEOBJ_PATH) return;

  int fillMode = 0;
  FPDF_BOOL stroke = 0;
  if (!FPDFPath_GetDrawMode(obj, &fillMode, &stroke)) return;
  if (fillMode == 0 && !stroke) return;

  const int nSeg = FPDFPath_CountSegments(obj);
  if (nSeg < 2) return;

  auto addSegment = [&](double x1, double y1, double x2, double y2) {
    const double dx = std::fabs(x2 - x1);
    const double dy = std::fabs(y2 - y1);
    if (dy <= 1.8 && dx >= 8.0) {
      hSegs->push_back({0.5 * (y1 + y2), std::min(x1, x2), std::max(x1, x2)});
    } else if (dx <= 1.8 && dy >= 8.0) {
      vSegs->push_back({0.5 * (x1 + x2), std::min(y1, y2), std::max(y1, y2)});
    }
  };

  // Query fill color once so multi-subpath filled-rectangle border paths (commonly emitted by
  // Microsoft Word, WPS, Chrome, and LibreOffice PDF exporters) can extract every thin border
  // bar per subpath instead of collapsing the whole path into one page-sized bounding box.
  bool usableFill = false;
  bool nonWhiteFill = false;
  if (fillMode != 0) {
    unsigned int fr = 255, fg = 255, fb = 255, fa = 0;
    if (FPDFPageObj_GetFillColor(obj, &fr, &fg, &fb, &fa) && fa > 30) {
      usableFill = true;
      nonWhiteFill = !(fr > 246 && fg > 246 && fb > 246);
    } else {
      usableFill = true;
      nonWhiteFill = true;
    }
  }

  double subMinX = 1e18, subMaxX = -1e18, subMinY = 1e18, subMaxY = -1e18;
  int subPts = 0;
  auto flushFilledSubpath = [&]() {
    if (!usableFill || !nonWhiteFill || subPts < 2) {
      subMinX = 1e18;
      subMaxX = -1e18;
      subMinY = 1e18;
      subMaxY = -1e18;
      subPts = 0;
      return;
    }
    const double bw = subMaxX - subMinX;
    const double bh = subMaxY - subMinY;
    if (bh <= 4.0 && bw >= 8.0) {
      hSegs->push_back({0.5 * (subMinY + subMaxY), subMinX, subMaxX});
    } else if (bw <= 4.0 && bh >= 8.0) {
      vSegs->push_back({0.5 * (subMinX + subMaxX), subMinY, subMaxY});
    } else if (bandHSegs && bw >= 80.0 && bh >= 10.0 && bh <= 48.0) {
      bandHSegs->push_back({subMinY, subMinX, subMaxX});
      bandHSegs->push_back({subMaxY, subMinX, subMaxX});
    }
    subMinX = 1e18;
    subMaxX = -1e18;
    subMinY = 1e18;
    subMaxY = -1e18;
    subPts = 0;
  };

  double curX = 0, curY = 0, startX = 0, startY = 0;
  bool haveCur = false;

  for (int i = 0; i < nSeg; ++i) {
    FPDF_PATHSEGMENT seg = FPDFPath_GetPathSegment(obj, i);
    if (!seg) continue;
    float fx = 0, fy = 0;
    if (!FPDFPathSegment_GetPoint(seg, &fx, &fy)) continue;
    double tx = 0, ty = 0;
    ctm.apply(static_cast<double>(fx), static_cast<double>(fy), &tx, &ty);
    double px = 0, py = 0;
    ptd.apply(tx, ty, &px, &py);

    const int segType = FPDFPathSegment_GetType(seg);
    if (segType == FPDF_SEGMENT_MOVETO) {
      if (subPts > 0) flushFilledSubpath();
      curX = startX = px;
      curY = startY = py;
      haveCur = true;
    } else if (segType == FPDF_SEGMENT_LINETO) {
      if (haveCur && stroke) addSegment(curX, curY, px, py);
      curX = px;
      curY = py;
      haveCur = true;
    } else {
      curX = px;
      curY = py;
      haveCur = true;
    }

    subMinX = std::min(subMinX, px);
    subMaxX = std::max(subMaxX, px);
    subMinY = std::min(subMinY, py);
    subMaxY = std::max(subMaxY, py);
    ++subPts;

    if (FPDFPathSegment_GetClose(seg) && haveCur) {
      if (stroke) addSegment(curX, curY, startX, startY);
      curX = startX;
      curY = startY;
      flushFilledSubpath();
    }
  }
  if (subPts > 0) flushFilledSubpath();
}

std::vector<double> clusterAxisCoords(const std::vector<VecSeg>& segs, double tol,
                                      double minTotalSpan) {
  if (segs.empty()) return {};
  std::vector<size_t> idx(segs.size());
  for (size_t i = 0; i < segs.size(); ++i) idx[i] = i;
  std::sort(idx.begin(), idx.end(),
            [&](size_t a, size_t b) { return segs[a].coord < segs[b].coord; });

  std::vector<double> out;
  size_t i = 0;
  while (i < idx.size()) {
    size_t j = i + 1;
    double wSum = 0.0, cSum = 0.0;
    std::vector<std::pair<double, double>> spans;
    while (j < idx.size() && segs[idx[j]].coord - segs[idx[i]].coord <= tol) ++j;
    for (size_t k = i; k < j; ++k) {
      const VecSeg& s = segs[idx[k]];
      const double len = std::max(0.0, s.b - s.a);
      wSum += len;
      cSum += s.coord * len;
      spans.push_back({s.a, s.b});
    }
    std::sort(spans.begin(), spans.end());
    double covered = 0.0;
    double curA = spans[0].first, curB = spans[0].second;
    for (size_t k = 1; k < spans.size(); ++k) {
      if (spans[k].first <= curB + 2.0) {
        curB = std::max(curB, spans[k].second);
      } else {
        covered += std::max(0.0, curB - curA);
        curA = spans[k].first;
        curB = spans[k].second;
      }
    }
    covered += std::max(0.0, curB - curA);
    if (covered >= minTotalSpan && wSum > 0.0) out.push_back(cSum / wSum);
    i = j;
  }
  return out;
}

double segmentCoverageAt(const std::vector<VecSeg>& segs, double coord, double a, double b,
                         double coordTol) {
  if (!(b > a)) return 0.0;
  std::vector<std::pair<double, double>> ivs;
  for (const auto& s : segs) {
    if (std::fabs(s.coord - coord) > coordTol) continue;
    const double lo = std::max(a, s.a);
    const double hi = std::min(b, s.b);
    if (hi > lo) ivs.push_back({lo, hi});
  }
  if (ivs.empty()) return 0.0;
  std::sort(ivs.begin(), ivs.end());
  double cov = 0.0;
  double curA = ivs[0].first, curB = ivs[0].second;
  for (size_t i = 1; i < ivs.size(); ++i) {
    if (ivs[i].first <= curB + 1.5) {
      curB = std::max(curB, ivs[i].second);
    } else {
      cov += (curB - curA);
      curA = ivs[i].first;
      curB = ivs[i].second;
    }
  }
  cov += (curB - curA);
  return cov / (b - a);
}

std::string assembleCellGlyphs(const std::vector<const Glyph*>& cellGlyphs) {
  if (cellGlyphs.empty()) return {};
  std::vector<Glyph> copy;
  copy.reserve(cellGlyphs.size());
  for (const Glyph* g : cellGlyphs) copy.push_back(*g);
  std::vector<Line> lines = clusterLinesByCenter(std::move(copy), 3.2);
  std::string out;
  for (auto& ln : lines) {
    std::sort(ln.begin(), ln.end(), [](const Glyph& a, const Glyph& b) {
      const double ac = 0.5 * (a.lx0 + a.lx1);
      const double bc = 0.5 * (b.lx0 + b.lx1);
      return ac < bc;
    });
    std::string rowText;
    for (size_t k = 0; k < ln.size(); ++k) {
      if (k > 0) {
        const double looseGap = ln[k].lx0 - ln[k - 1].lx1;
        const double inkGap = ln[k].x0 - ln[k - 1].x1;
        const double fs = std::max(6.0, ln[k].fs);
        if (looseGap > std::max(2.2, fs * 0.24) && inkGap > std::max(3.5, fs * 0.45) &&
            !rowText.empty() && rowText.back() != ' ' &&
            !ln[k].s.empty() && ln[k].s[0] != ' ') {
          rowText.push_back(' ');
        }
      }
      rowText += ln[k].s;
    }
    rowText = trim(rowText);
    if (rowText.empty()) continue;
    if (!out.empty()) out.push_back('\n');
    out += rowText;
  }
  return out;
}

std::vector<std::string> assignLineClean(const Line& ln, const std::vector<double>& bounds) {
  const int ncols = static_cast<int>(bounds.size()) - 1;
  std::vector<std::vector<const Glyph*>> buckets(static_cast<size_t>(ncols));
  for (const auto& g : ln) {
    const double cx = 0.5 * (g.lx0 + g.lx1);
    const int col = columnOf(cx, bounds);
    buckets[static_cast<size_t>(col)].push_back(&g);
  }
  std::vector<std::string> cells(static_cast<size_t>(ncols));
  for (int c = 0; c < ncols; ++c) {
    cells[static_cast<size_t>(c)] = assembleCellGlyphs(buckets[static_cast<size_t>(c)]);
  }
  return cells;
}

bool extractVectorGridComponent(const std::vector<VecSeg>& hSegs, const std::vector<VecSeg>& vSegs,
                                double pageW, double pageH, const std::vector<Glyph>& glyphs,
                                int pageNum1Based, PdfTextTable* out, PdfNormRect* outBox) {
  if (hSegs.size() < 3 || vSegs.size() < 3) return false;

  double minX = 1e18, maxX = -1e18, minY = 1e18, maxY = -1e18;
  for (const auto& s : hSegs) {
    minX = std::min(minX, s.a);
    maxX = std::max(maxX, s.b);
    minY = std::min(minY, s.coord);
    maxY = std::max(maxY, s.coord);
  }
  for (const auto& s : vSegs) {
    minX = std::min(minX, s.coord);
    maxX = std::max(maxX, s.coord);
    minY = std::min(minY, s.a);
    maxY = std::max(maxY, s.b);
  }
  const double spanW = maxX - minX;
  const double spanH = maxY - minY;
  if (spanW < 60.0 || spanH < 24.0) return false;

  std::vector<double> xs =
      clusterAxisCoords(vSegs, 2.8, std::max(10.0, std::min(18.0, spanH * 0.03)));
  std::vector<double> ys =
      clusterAxisCoords(hSegs, 2.8, std::max(14.0, std::min(24.0, spanW * 0.04)));

  // Collapse double-line borders or sub-6pt ghost bands that contain no glyph centers.
  auto collapseTinyBands = [&](std::vector<double>& coords, bool isX) {
    if (coords.size() < 3) return;
    std::vector<double> merged;
    merged.reserve(coords.size());
    merged.push_back(coords[0]);
    for (size_t i = 1; i < coords.size(); ++i) {
      const double a = merged.back();
      const double b = coords[i];
      if (b - a < 5.5) {
        bool hasGlyphInside = false;
        for (const auto& g : glyphs) {
          const double gx = 0.5 * (g.lx0 + g.lx1);
          const double gy = g.yc;
          if (gx < minX - 2.0 || gx > maxX + 2.0 || gy < minY - 2.0 || gy > maxY + 2.0) continue;
          const double v = isX ? gx : gy;
          if (v > a && v < b) {
            hasGlyphInside = true;
            break;
          }
        }
        if (!hasGlyphInside) {
          merged.back() = 0.5 * (a + b);
          continue;
        }
      }
      merged.push_back(b);
    }
    coords = std::move(merged);
  };
  collapseTinyBands(xs, true);
  collapseTinyBands(ys, false);
  if (xs.size() < 3 || ys.size() < 3) return false;

  const int R = static_cast<int>(ys.size()) - 1;
  const int C = static_cast<int>(xs.size()) - 1;
  if (R < 2 || C < 2 || R > 500 || C > 80) return false;

  std::vector<int> parent(static_cast<size_t>(R * C));
  for (int i = 0; i < R * C; ++i) parent[static_cast<size_t>(i)] = i;
  auto find = [&](int x) {
    while (parent[static_cast<size_t>(x)] != x) {
      parent[static_cast<size_t>(x)] = parent[static_cast<size_t>(parent[static_cast<size_t>(x)])];
      x = parent[static_cast<size_t>(x)];
    }
    return x;
  };
  auto unite = [&](int a, int b) {
    a = find(a);
    b = find(b);
    if (a != b) parent[static_cast<size_t>(b)] = a;
  };

  for (int r = 0; r < R; ++r) {
    for (int c = 0; c < C; ++c) {
      if (c + 1 < C) {
        const double cov = segmentCoverageAt(vSegs, xs[static_cast<size_t>(c + 1)],
                                             ys[static_cast<size_t>(r)],
                                             ys[static_cast<size_t>(r + 1)], 2.8);
        if (cov < 0.45) unite(r * C + c, r * C + (c + 1));
      }
      if (r + 1 < R) {
        const double cov = segmentCoverageAt(hSegs, ys[static_cast<size_t>(r + 1)],
                                             xs[static_cast<size_t>(c)],
                                             xs[static_cast<size_t>(c + 1)], 2.8);
        if (cov < 0.45) unite(r * C + c, (r + 1) * C + c);
      }
    }
  }

  struct Region {
    int r0 = 1000000000, c0 = 1000000000, r1 = -1, c1 = -1, count = 0;
  };
  std::vector<Region> rawRegs(static_cast<size_t>(R * C));
  for (int r = 0; r < R; ++r) {
    for (int c = 0; c < C; ++c) {
      Region& rg = rawRegs[static_cast<size_t>(find(r * C + c))];
      rg.r0 = std::min(rg.r0, r);
      rg.c0 = std::min(rg.c0, c);
      rg.r1 = std::max(rg.r1, r);
      rg.c1 = std::max(rg.c1, c);
      ++rg.count;
    }
  }

  // Validate each merged component independently: valid rectangular merges are preserved
  // intact, while any rare non-rectangular (L/T-shaped) component is decomposed row-by-row
  // into valid horizontal spans so one local border imperfection never destroys all merges.
  struct FinalRect {
    int r0 = 0, c0 = 0, r1 = 0, c1 = 0;
  };
  std::vector<FinalRect> finalRects;
  std::vector<int> cellToRect(static_cast<size_t>(R * C), -1);
  for (int i = 0; i < R * C; ++i) {
    const Region& rg = rawRegs[static_cast<size_t>(i)];
    if (rg.count == 0) continue;
    const bool isRect = ((rg.r1 - rg.r0 + 1) * (rg.c1 - rg.c0 + 1) == rg.count);
    if (isRect) {
      const int idx = static_cast<int>(finalRects.size());
      finalRects.push_back({rg.r0, rg.c0, rg.r1, rg.c1});
      for (int rr = rg.r0; rr <= rg.r1; ++rr) {
        for (int cc = rg.c0; cc <= rg.c1; ++cc) {
          cellToRect[static_cast<size_t>(rr * C + cc)] = idx;
        }
      }
    } else {
      for (int rr = rg.r0; rr <= rg.r1; ++rr) {
        int cc = rg.c0;
        while (cc <= rg.c1) {
          if (find(rr * C + cc) != i) {
            ++cc;
            continue;
          }
          int cEnd = cc;
          while (cEnd + 1 <= rg.c1 && find(rr * C + (cEnd + 1)) == i) ++cEnd;
          const int idx = static_cast<int>(finalRects.size());
          finalRects.push_back({rr, cc, rr, cEnd});
          for (int k = cc; k <= cEnd; ++k) {
            cellToRect[static_cast<size_t>(rr * C + k)] = idx;
          }
          cc = cEnd + 1;
        }
      }
    }
  }

  std::vector<std::vector<const Glyph*>> buckets(finalRects.size());
  int assignedGlyphs = 0;
  for (const auto& g : glyphs) {
    const double cx = 0.5 * (g.lx0 + g.lx1);
    const double cy = g.yc;
    if (cx < xs.front() - 2.0 || cx > xs.back() + 2.0 ||
        cy < ys.front() - 2.0 || cy > ys.back() + 2.0) {
      continue;
    }
    int c = static_cast<int>(std::upper_bound(xs.begin(), xs.end(), cx) - xs.begin()) - 1;
    int r = static_cast<int>(std::upper_bound(ys.begin(), ys.end(), cy) - ys.begin()) - 1;
    c = std::clamp(c, 0, C - 1);
    r = std::clamp(r, 0, R - 1);
    const int owner = cellToRect[static_cast<size_t>(r * C + c)];
    if (owner >= 0 && static_cast<size_t>(owner) < buckets.size()) {
      buckets[static_cast<size_t>(owner)].push_back(&g);
      ++assignedGlyphs;
    }
  }
  if (assignedGlyphs < 4) return false;

  PdfTextTable tbl;
  tbl.grid.assign(static_cast<size_t>(R), std::vector<std::string>(static_cast<size_t>(C)));
  tbl.spans.assign(static_cast<size_t>(R), std::vector<CellSpan>(static_cast<size_t>(C)));
  tbl.aligns.assign(static_cast<size_t>(R),
                    std::vector<CellAlign>(static_cast<size_t>(C), CellAlign::Default));
  bool hasAnyMerge = false;
  int nonEmptyCells = 0;
  int nonEmptyRows = 0;
  std::vector<char> rowHas(static_cast<size_t>(R), 0);

  for (size_t fi = 0; fi < finalRects.size(); ++fi) {
    const FinalRect& fr = finalRects[fi];
    const auto& cellGlyphs = buckets[fi];
    const std::string txt = assembleCellGlyphs(cellGlyphs);
    tbl.grid[static_cast<size_t>(fr.r0)][static_cast<size_t>(fr.c0)] = txt;
    if (!txt.empty()) {
      ++nonEmptyCells;
      rowHas[static_cast<size_t>(fr.r0)] = 1;

      // Infer per-cell horizontal alignment from glyph ink bounds relative to cell borders.
      const double cellX0 = xs[static_cast<size_t>(fr.c0)];
      const double cellX1 = xs[static_cast<size_t>(fr.c1 + 1)];
      const double cellW = std::max(1.0, cellX1 - cellX0);
      double minGx = 1e18, maxGx = -1e18;
      for (const Glyph* g : cellGlyphs) {
        if (g->s == " " || g->s == "\t") continue;
        minGx = std::min(minGx, g->x0);
        maxGx = std::max(maxGx, g->x1);
      }
      if (maxGx > minGx) {
        const double textW = maxGx - minGx;
        const double padL = std::max(0.0, minGx - cellX0);
        const double padR = std::max(0.0, cellX1 - maxGx);
        CellAlign inferred = CellAlign::Left;
        if (textW < cellW * 0.78) {
          if (std::fabs(padL - padR) <= std::max(4.5, cellW * 0.14) && padL >= 2.5) {
            inferred = CellAlign::Center;
          } else if (padR <= std::max(7.0, cellW * 0.16) &&
                     padL > padR + std::max(6.0, cellW * 0.14)) {
            inferred = CellAlign::Right;
          }
        }
        tbl.aligns[static_cast<size_t>(fr.r0)][static_cast<size_t>(fr.c0)] = inferred;
      }
    }
    CellSpan& anchor = tbl.spans[static_cast<size_t>(fr.r0)][static_cast<size_t>(fr.c0)];
    anchor.rowspan = fr.r1 - fr.r0 + 1;
    anchor.colspan = fr.c1 - fr.c0 + 1;
    if (anchor.rowspan > 1 || anchor.colspan > 1) hasAnyMerge = true;
    for (int rr = fr.r0; rr <= fr.r1; ++rr) {
      for (int cc = fr.c0; cc <= fr.c1; ++cc) {
        if (rr == fr.r0 && cc == fr.c0) continue;
        tbl.spans[static_cast<size_t>(rr)][static_cast<size_t>(cc)].anchorRow = fr.r0;
        tbl.spans[static_cast<size_t>(rr)][static_cast<size_t>(cc)].anchorCol = fr.c0;
      }
    }
  }
  if (!hasAnyMerge) tbl.spans.clear();

  for (char f : rowHas) {
    if (f) ++nonEmptyRows;
  }
  if (nonEmptyCells < 4 || nonEmptyRows < 2) return false;

  tbl.colPx.resize(static_cast<size_t>(C));
  for (int c = 0; c < C; ++c) {
    tbl.colPx[static_cast<size_t>(c)] =
        std::max(12.0, xs[static_cast<size_t>(c + 1)] - xs[static_cast<size_t>(c)]);
  }
  tbl.rowPx.resize(static_cast<size_t>(R));
  for (int r = 0; r < R; ++r) {
    tbl.rowPx[static_cast<size_t>(r)] =
        std::max(10.0, ys[static_cast<size_t>(r + 1)] - ys[static_cast<size_t>(r)]);
  }
  tbl.pageStart = pageNum1Based;
  tbl.pageEnd = pageNum1Based;
  if (out) *out = std::move(tbl);
  if (outBox && pageW > 0.0 && pageH > 0.0) {
    outBox->x0 = std::clamp(xs.front() / pageW, 0.0, 1.0);
    outBox->y0 = std::clamp(ys.front() / pageH, 0.0, 1.0);
    outBox->x1 = std::clamp(xs.back() / pageW, 0.0, 1.0);
    outBox->y1 = std::clamp(ys.back() / pageH, 0.0, 1.0);
  }
  return true;
}

void extractVectorGridTables(FPDF_PAGE page, double pageW, double pageH,
                             const Affine2D& ptd,
                             const std::vector<Glyph>& glyphs, int pageNum1Based,
                             std::vector<PdfTextTable>* outTables,
                             std::vector<PdfNormRect>* outBoxes,
                             std::vector<VecSeg>* outAllHSegs = nullptr,
                             std::vector<VecSeg>* outBandHSegs = nullptr) {
  std::vector<VecSeg> hSegs, vSegs, bandHSegs;
  const int objCount = FPDFPage_CountObjects(page);
  const Affine2D ident;
  for (int i = 0; i < objCount; ++i) {
    collectObjectSegments(FPDFPage_GetObject(page, i), ident, ptd, &hSegs, &vSegs, &bandHSegs, 0);
  }
  if (outAllHSegs) *outAllHSegs = hSegs;
  if (outBandHSegs) *outBandHSegs = bandHSegs;
  if (hSegs.size() < 3 || vSegs.size() < 3) return;

  auto crosses = [](const VecSeg& h, const VecSeg& v) {
    return v.coord >= h.a - 4.0 && v.coord <= h.b + 4.0 &&
           h.coord >= v.a - 4.0 && h.coord <= v.b + 4.0;
  };

  std::vector<VecSeg> kh, kv;
  for (const auto& h : hSegs) {
    int cnt = 0;
    for (const auto& v : vSegs) {
      if (crosses(h, v) && ++cnt >= 2) break;
    }
    if (cnt >= 2) kh.push_back(h);
  }
  for (const auto& v : vSegs) {
    int cnt = 0;
    for (const auto& h : kh) {
      if (crosses(h, v) && ++cnt >= 2) break;
    }
    if (cnt >= 2) kv.push_back(v);
  }
  if (kh.size() < 3 || kv.size() < 3) return;

  const size_t nH = kh.size();
  const size_t nV = kv.size();
  std::vector<size_t> par(nH + nV);
  for (size_t i = 0; i < par.size(); ++i) par[i] = i;
  auto findP = [&](size_t x) {
    while (par[x] != x) {
      par[x] = par[par[x]];
      x = par[x];
    }
    return x;
  };
  auto uniteP = [&](size_t a, size_t b) {
    a = findP(a);
    b = findP(b);
    if (a != b) par[b] = a;
  };
  for (size_t i = 0; i < nH; ++i) {
    for (size_t j = 0; j < nV; ++j) {
      if (crosses(kh[i], kv[j])) uniteP(i, nH + j);
    }
  }

  struct Comp {
    std::vector<VecSeg> hs;
    std::vector<VecSeg> vs;
    double minY = 1e18;
    double minX = 1e18;
  };
  std::vector<size_t> rootToIdx(nH + nV, static_cast<size_t>(-1));
  std::vector<Comp> comps;
  for (size_t i = 0; i < nH; ++i) {
    const size_t rt = findP(i);
    if (rootToIdx[rt] == static_cast<size_t>(-1)) {
      rootToIdx[rt] = comps.size();
      comps.emplace_back();
    }
    Comp& cp = comps[rootToIdx[rt]];
    cp.hs.push_back(kh[i]);
    cp.minY = std::min(cp.minY, kh[i].coord);
    cp.minX = std::min(cp.minX, kh[i].a);
  }
  for (size_t j = 0; j < nV; ++j) {
    const size_t rt = findP(nH + j);
    if (rootToIdx[rt] == static_cast<size_t>(-1)) {
      rootToIdx[rt] = comps.size();
      comps.emplace_back();
    }
    Comp& cp = comps[rootToIdx[rt]];
    cp.vs.push_back(kv[j]);
    cp.minY = std::min(cp.minY, kv[j].a);
    cp.minX = std::min(cp.minX, kv[j].coord);
  }

  std::sort(comps.begin(), comps.end(), [](const Comp& a, const Comp& b) {
    if (std::fabs(a.minY - b.minY) > 10.0) return a.minY < b.minY;
    return a.minX < b.minX;
  });

  for (const auto& cp : comps) {
    PdfTextTable tbl;
    PdfNormRect box;
    if (extractVectorGridComponent(cp.hs, cp.vs, pageW, pageH, glyphs, pageNum1Based, &tbl, &box)) {
      if (outTables) outTables->push_back(std::move(tbl));
      if (outBoxes) outBoxes->push_back(box);
    }
  }
}

bool isGenericPageFooter(const std::string& s) {
  const std::string t = trim(s);
  if (t.empty() || t.size() > 32) return false;
  if (t.find("Page ") == 0 || t.find("page ") == 0) return true;
  if (t.find("第") != std::string::npos && t.find("页") != std::string::npos) return true;
  bool onlyPageChars = true;
  bool hasDigit = false;
  for (char c : t) {
    if (c >= '0' && c <= '9') hasDigit = true;
    else if (c != '/' && c != '-' && c != ' ') onlyPageChars = false;
  }
  return hasDigit && onlyPageChars &&
         (t.find('/') != std::string::npos || t.find('-') != std::string::npos);
}

bool hasSentenceEndPunct(const std::string& s) {
  return s.find("。") != std::string::npos || s.find("！") != std::string::npos ||
         s.find("？") != std::string::npos || s.find("；") != std::string::npos ||
         s.find(". ") != std::string::npos;
}

bool hasClausePunct(const std::string& s) {
  return hasSentenceEndPunct(s) || s.find("，") != std::string::npos ||
         s.find(", ") != std::string::npos;
}

bool isListMarker(const std::string& s) {
  const std::string t = trim(s);
  if (t.empty() || t.size() > 10) return false;
  if (t == "-" || t == "*" || t == "•" || t == "·" || t == "●" || t == "▪") return true;
  if (t.find("、") != std::string::npos && t.size() <= 9) return true;
  bool allMarker = true;
  bool hasDigit = false;
  for (char c : t) {
    if (c >= '0' && c <= '9') hasDigit = true;
    else if (c != '.' && c != ')' && c != '(' && c != '-') allMarker = false;
  }
  return hasDigit && allMarker;
}

bool isProseOrBulletLine(const std::vector<Seg>& segs) {
  if (segs.size() < 2) return true;
  if (segs.size() == 2 && isListMarker(segs[0].text) &&
      (countUtf8Codepoints(segs[1].text) > 14 || hasClausePunct(segs[1].text))) {
    return true;
  }
  int sentencePunct = 0;
  for (const auto& sg : segs) {
    const size_t cps = countUtf8Codepoints(sg.text);
    if (cps > 22 && hasClausePunct(sg.text)) return true;
    if (hasSentenceEndPunct(sg.text)) ++sentencePunct;
  }
  return sentencePunct >= 2;
}

int appendBodyLinesWithWrap(const std::vector<Line>& bodyLines, const std::vector<double>& bounds,
                            std::vector<std::vector<std::string>>* grid) {
  if (bodyLines.empty() || !grid) return 0;
  std::vector<double> lineYs(bodyLines.size(), 0.0);
  for (size_t i = 0; i < bodyLines.size(); ++i) lineYs[i] = lineCenterY(bodyLines[i]);

  std::vector<double> dys;
  for (size_t i = 1; i < lineYs.size(); ++i) {
    const double d = lineYs[i] - lineYs[i - 1];
    if (d > 4.0 && d < 60.0) dys.push_back(d);
  }
  double medDy = 16.0;
  if (!dys.empty()) {
    std::sort(dys.begin(), dys.end());
    medDy = std::clamp(dys[dys.size() / 2], 9.0, 30.0);
  }

  const size_t initialRows = grid->size();
  double prevLineY = -1e9;
  int prevRowNonEmpty = 0;
  int totalFilled = 0;

  for (size_t i = 0; i < bodyLines.size(); ++i) {
    std::vector<std::string> row = assignLineClean(bodyLines[i], bounds);
    int nonEmpty = 0;
    int onlyCol = -1;
    for (size_t c = 0; c < row.size(); ++c) {
      if (!row[c].empty()) {
        ++nonEmpty;
        onlyCol = static_cast<int>(c);
      }
    }
    if (nonEmpty == 0) continue;

    if (nonEmpty >= 2) {
      totalFilled += nonEmpty;
      prevRowNonEmpty = nonEmpty;
      prevLineY = lineYs[i];
      grid->push_back(std::move(row));
      continue;
    }

    const bool hasPrevBodyRow = (grid->size() > initialRows);
    const double dy = lineYs[i] - prevLineY;
    const bool prevCellHasText =
        hasPrevBodyRow && onlyCol >= 0 && !grid->back()[static_cast<size_t>(onlyCol)].empty();
    const bool isWrappedContinuation =
        prevCellHasText && dy > 0.0 &&
        ((onlyCol > 0 && dy <= medDy * 1.38) ||
         (onlyCol == 0 && prevRowNonEmpty >= 2 && dy < medDy * 0.86));

    if (isWrappedContinuation) {
      std::string& dst = grid->back()[static_cast<size_t>(onlyCol)];
      dst += "\n" + row[static_cast<size_t>(onlyCol)];
      prevLineY = lineYs[i];
    } else {
      totalFilled += 1;
      prevRowNonEmpty = 1;
      prevLineY = lineYs[i];
      grid->push_back(std::move(row));
    }
  }
  return totalFilled;
}

bool looksLikeMultiColumnProseTable(const std::vector<std::vector<std::string>>& grid, int ncols) {
  if (grid.empty() || ncols < 2 || ncols > 3) return false;
  std::vector<size_t> cpSum(static_cast<size_t>(ncols), 0);
  std::vector<size_t> colFilled(static_cast<size_t>(ncols), 0);
  size_t totalFilled = 0;
  size_t numericCells = 0;
  size_t proseClauseCells = 0;

  for (const auto& row : grid) {
    for (int c = 0; c < ncols && static_cast<size_t>(c) < row.size(); ++c) {
      const std::string& cell = row[static_cast<size_t>(c)];
      if (cell.empty()) continue;
      ++totalFilled;
      ++colFilled[static_cast<size_t>(c)];
      const size_t cps = countUtf8Codepoints(cell);
      cpSum[static_cast<size_t>(c)] += cps;
      if (isNumericOrCodeCell(cell)) ++numericCells;
      if (cps >= 11 && hasClausePunct(cell)) ++proseClauseCells;
    }
  }
  if (totalFilled == 0) return true;

  const double numericRatio = static_cast<double>(numericCells) / static_cast<double>(totalFilled);
  if (proseClauseCells * 4 >= totalFilled && numericRatio < 0.20) return true;

  bool allColsLongNarrative = true;
  for (int c = 0; c < ncols; ++c) {
    if (colFilled[static_cast<size_t>(c)] == 0) {
      allColsLongNarrative = false;
      break;
    }
    const double avgCp = static_cast<double>(cpSum[static_cast<size_t>(c)]) /
                         static_cast<double>(colFilled[static_cast<size_t>(c)]);
    if (avgCp < 11.0) {
      allColsLongNarrative = false;
      break;
    }
  }
  if (allColsLongNarrative && numericRatio < 0.15) return true;
  return false;
}

void extractHorizontalRuleTables(const std::vector<VecSeg>& rawHSegs,
                                 const std::vector<VecSeg>& bandHSegs, double pageW, double pageH,
                                 const std::vector<Glyph>& glyphs, int pageNum1Based,
                                 const std::vector<PdfNormRect>& excludeBoxes,
                                 std::vector<PdfTextTable>* outTables,
                                 std::vector<PdfNormRect>* outBoxes) {
  std::vector<VecSeg> cand;
  auto addIfOutside = [&](const std::vector<VecSeg>& src) {
    for (const auto& s : src) {
      if (s.b - s.a < 80.0) continue;
      const double nx = 0.5 * (s.a + s.b) / std::max(1.0, pageW);
      const double ny = s.coord / std::max(1.0, pageH);
      if (ny < 0.05 || ny > 0.95) continue;
      bool covered = false;
      for (const auto& eb : excludeBoxes) {
        if (nx >= eb.x0 - 0.01 && nx <= eb.x1 + 0.01 &&
            ny >= eb.y0 - 0.01 && ny <= eb.y1 + 0.01) {
          covered = true;
          break;
        }
      }
      if (!covered) cand.push_back(s);
    }
  };
  addIfOutside(rawHSegs);
  addIfOutside(bandHSegs);
  if (cand.size() < 3) return;

  std::sort(cand.begin(), cand.end(), [](const VecSeg& a, const VecSeg& b) {
    if (std::fabs(a.coord - b.coord) > 2.5) return a.coord < b.coord;
    return a.a < b.a;
  });
  std::vector<VecSeg> merged;
  for (const auto& s : cand) {
    if (!merged.empty() && std::fabs(merged.back().coord - s.coord) <= 2.5 &&
        s.a <= merged.back().b + 10.0) {
      merged.back().a = std::min(merged.back().a, s.a);
      merged.back().b = std::max(merged.back().b, s.b);
      merged.back().coord = 0.5 * (merged.back().coord + s.coord);
    } else {
      merged.push_back(s);
    }
  }
  if (merged.size() < 3) return;

  std::vector<Line> pageLines = clusterLinesByCenter(glyphs, 3.2);
  const double maxBodySpanY = std::max(320.0, pageH * 0.88);

  std::vector<char> used(merged.size(), 0);
  for (size_t i = 0; i < merged.size(); ++i) {
    if (used[i]) continue;
    std::vector<VecSeg> grp;
    grp.push_back(merged[i]);
    used[i] = 1;
    double refA = merged[i].a;
    double refB = merged[i].b;
    double lastY = merged[i].coord;

    for (size_t j = i + 1; j < merged.size(); ++j) {
      if (used[j]) continue;
      const double dy = merged[j].coord - lastY;
      if (dy > maxBodySpanY) break;
      if (std::fabs(merged[j].a - refA) > 18.0 || std::fabs(merged[j].b - refB) > 18.0) {
        continue;
      }

      int linesBetween = 0;
      bool hasInterveningProseOrOutside = false;
      for (const auto& ln : pageLines) {
        const double ly = lineCenterY(ln);
        if (ly <= lastY + 2.0 || ly >= merged[j].coord - 2.0) continue;
        double lMin = 1e18, lMax = -1e18;
        for (const auto& g : ln) {
          lMin = std::min(lMin, g.x0);
          lMax = std::max(lMax, g.x1);
        }
        if (lMin < refA - 22.0 || lMax > refB + 22.0) {
          hasInterveningProseOrOutside = true;
          break;
        }
        ++linesBetween;
        const std::vector<Seg> segs = splitSegsLoose(ln, 10.0);
        const std::string joined = lineJoined(ln);
        if (segs.size() == 1 &&
            ((lMax - lMin) > (refB - refA) * 0.48 || hasClausePunct(joined))) {
          hasInterveningProseOrOutside = true;
          break;
        }
      }

      if (hasInterveningProseOrOutside) break;
      if (grp.size() >= 3 && linesBetween == 0 && dy > 14.0) break;

      grp.push_back(merged[j]);
      used[j] = 1;
      refA = std::min(refA, merged[j].a);
      refB = std::max(refB, merged[j].b);
      lastY = merged[j].coord;
    }

    if (grp.size() < 3) continue;
    const double topY = grp.front().coord;
    const double botY = grp.back().coord;
    if (botY - topY < 26.0) continue;

    std::vector<Glyph> boxGlyphs;
    for (const auto& g : glyphs) {
      const double cx = 0.5 * (g.lx0 + g.lx1);
      if (cx >= refA - 4.0 && cx <= refB + 4.0 && g.yc >= topY - 2.0 && g.yc <= botY + 2.0) {
        boxGlyphs.push_back(g);
      }
    }
    if (boxGlyphs.size() < 6) continue;

    std::vector<Line> lines = clusterLinesByCenter(boxGlyphs, 3.2);
    if (lines.size() < 2) continue;

    const double lo = refA - 2.0;
    const double hi = refB + 2.0;
    const int N = static_cast<int>(std::ceil(hi - lo)) + 1;
    if (N <= 20 || N > 200000) continue;
    std::vector<char> occ(static_cast<size_t>(N), 0);
    for (const auto& g : boxGlyphs) {
      int a = std::clamp(static_cast<int>(g.x0 - lo), 0, N - 1);
      int b = std::clamp(static_cast<int>(g.x1 - lo), 0, N - 1);
      for (int k = a; k <= b; ++k) occ[static_cast<size_t>(k)] = 1;
    }
    std::vector<double> bounds;
    bounds.push_back(lo - 1.0);
    int k = 0;
    while (k < N) {
      if (!occ[static_cast<size_t>(k)]) {
        int j = k;
        while (j < N && !occ[static_cast<size_t>(j)]) ++j;
        if (j - k >= 8 && k > 0 && j < N) bounds.push_back(lo + (k + j) / 2.0);
        k = j;
      } else {
        ++k;
      }
    }
    bounds.push_back(hi + 1.0);
    const int ncols = static_cast<int>(bounds.size()) - 1;
    if (ncols < 2 || ncols > 25) continue;

    PdfTextTable tbl;
    tbl.colPx.assign(static_cast<size_t>(ncols), 60.0);
    for (int c = 0; c < ncols; ++c) {
      const double w = bounds[static_cast<size_t>(c + 1)] - bounds[static_cast<size_t>(c)];
      if (w > 1.0 && w < 2000.0) tbl.colPx[static_cast<size_t>(c)] = w;
    }

    double maxBandH = 0.0;
    for (size_t ri = 0; ri + 1 < grp.size(); ++ri) {
      maxBandH = std::max(maxBandH, grp[ri + 1].coord - grp[ri].coord);
    }
    const bool isRowRuled = (grp.size() >= 4 && maxBandH <= 96.0);

    int totalFilled = 0;
    if (isRowRuled) {
      for (size_t ri = 0; ri + 1 < grp.size(); ++ri) {
        const double y0 = grp[ri].coord;
        const double y1 = grp[ri + 1].coord;
        if (y1 - y0 < 6.0) continue;
        std::vector<std::vector<const Glyph*>> colGlyphs(static_cast<size_t>(ncols));
        for (const auto& g : boxGlyphs) {
          if (g.yc >= y0 - 1.0 && g.yc <= y1 + 1.0) {
            const int c = columnOf(0.5 * (g.lx0 + g.lx1), bounds);
            colGlyphs[static_cast<size_t>(c)].push_back(&g);
          }
        }
        std::vector<std::string> row(static_cast<size_t>(ncols));
        int nonEmpty = 0;
        for (int c = 0; c < ncols; ++c) {
          row[static_cast<size_t>(c)] = assembleCellGlyphs(colGlyphs[static_cast<size_t>(c)]);
          if (!row[static_cast<size_t>(c)].empty()) ++nonEmpty;
        }
        if (nonEmpty > 0) {
          totalFilled += nonEmpty;
          tbl.grid.push_back(std::move(row));
        }
      }
    } else {
      const double hdrBotY = grp[1].coord;
      std::vector<std::vector<const Glyph*>> hdrColGlyphs(static_cast<size_t>(ncols));
      std::vector<Glyph> bodyGlyphs;
      for (const auto& g : boxGlyphs) {
        if (g.yc <= hdrBotY + 1.5) {
          const int c = columnOf(0.5 * (g.lx0 + g.lx1), bounds);
          hdrColGlyphs[static_cast<size_t>(c)].push_back(&g);
        } else {
          bodyGlyphs.push_back(g);
        }
      }
      std::vector<std::string> hdrRow(static_cast<size_t>(ncols));
      int hdrNonEmpty = 0;
      for (int c = 0; c < ncols; ++c) {
        hdrRow[static_cast<size_t>(c)] = assembleCellGlyphs(hdrColGlyphs[static_cast<size_t>(c)]);
        if (!hdrRow[static_cast<size_t>(c)].empty()) ++hdrNonEmpty;
      }
      if (hdrNonEmpty >= 2) {
        totalFilled += hdrNonEmpty;
        tbl.grid.push_back(std::move(hdrRow));
      }
      std::vector<Line> bodyLines = clusterLinesByCenter(std::move(bodyGlyphs), 3.2);
      totalFilled += appendBodyLinesWithWrap(bodyLines, bounds, &tbl.grid);
    }

    if (tbl.grid.size() < 2) continue;
    const double fillRatio =
        static_cast<double>(totalFilled) / static_cast<double>(tbl.grid.size() * static_cast<size_t>(ncols));
    if (fillRatio < 0.38) continue;
    if (looksLikeMultiColumnProseTable(tbl.grid, ncols)) continue;

    tbl.pageStart = pageNum1Based;
    tbl.pageEnd = pageNum1Based;
    if (outTables) outTables->push_back(std::move(tbl));
    if (outBoxes && pageW > 0.0 && pageH > 0.0) {
      outBoxes->push_back({std::clamp(refA / pageW, 0.0, 1.0),
                           std::clamp(topY / pageH, 0.0, 1.0),
                           std::clamp(refB / pageW, 0.0, 1.0),
                           std::clamp(botY / pageH, 0.0, 1.0)});
    }
  }
}

void extractWirelessTextTables(const std::vector<Glyph>& glyphs, double pageW, double pageH,
                               int pageNum1Based, const std::vector<PdfNormRect>& excludeBoxes,
                               std::vector<PdfTextTable>* outTables,
                               std::vector<PdfNormRect>* outBoxes) {
  if (glyphs.size() < 12) return;
  std::vector<Glyph> filtered;
  filtered.reserve(glyphs.size());
  for (const auto& g : glyphs) {
    const double nx = 0.5 * (g.lx0 + g.lx1) / std::max(1.0, pageW);
    const double ny = g.yc / std::max(1.0, pageH);
    bool inEx = false;
    for (const auto& eb : excludeBoxes) {
      if (nx >= eb.x0 - 0.006 && nx <= eb.x1 + 0.006 &&
          ny >= eb.y0 - 0.006 && ny <= eb.y1 + 0.006) {
        inEx = true;
        break;
      }
    }
    if (!inEx) filtered.push_back(g);
  }
  if (filtered.size() < 12) return;

  std::vector<Line> lines = clusterLinesByCenter(std::move(filtered), 3.2);
  if (lines.size() < 3) return;

  std::vector<double> ys(lines.size(), 0.0);
  for (size_t i = 0; i < lines.size(); ++i) ys[i] = lineCenterY(lines[i]);
  std::vector<double> dys;
  for (size_t i = 1; i < ys.size(); ++i) {
    const double d = ys[i] - ys[i - 1];
    if (d > 4.0 && d < 60.0) dys.push_back(d);
  }
  double medDy = 15.0;
  if (!dys.empty()) {
    std::sort(dys.begin(), dys.end());
    medDy = std::clamp(dys[dys.size() / 2], 8.0, 28.0);
  }
  const double maxRowGap = std::max(32.0, medDy * 2.6);

  std::vector<std::vector<size_t>> runs;
  std::vector<size_t> curRun;
  for (size_t i = 0; i < lines.size(); ++i) {
    const std::string joined = trim(lineJoined(lines[i]));
    if (joined.empty()) continue;
    const std::vector<Seg> segs = splitSegsLoose(lines[i], 12.0);
    if (isGenericPageFooter(joined) || (segs.size() <= 1 && isNoise(joined))) {
      if (!curRun.empty()) {
        runs.push_back(std::move(curRun));
        curRun.clear();
      }
      continue;
    }

    const bool isCand = (segs.size() >= 2 && !isProseOrBulletLine(segs));
    if (!isCand) {
      double lMin = 1e18, lMax = -1e18;
      for (const auto& g : lines[i]) {
        lMin = std::min(lMin, g.x0);
        lMax = std::max(lMax, g.x1);
      }
      const double spanW = lMax - lMin;
      if (!curRun.empty() && segs.size() == 1 && spanW <= pageW * 0.38 &&
          !hasSentenceEndPunct(joined) && (ys[i] - ys[curRun.back()] <= medDy * 1.40)) {
        curRun.push_back(i);
        continue;
      }
      if (!curRun.empty() && (spanW > pageW * 0.42 || hasClausePunct(joined))) {
        runs.push_back(std::move(curRun));
        curRun.clear();
      }
      continue;
    }

    if (!curRun.empty() && ys[i] - ys[curRun.back()] > maxRowGap) {
      runs.push_back(std::move(curRun));
      curRun.clear();
    }
    curRun.push_back(i);
  }
  if (!curRun.empty()) runs.push_back(std::move(curRun));

  for (const auto& tabLineIdx : runs) {
    if (tabLineIdx.size() < 3) continue;

    double lo = 1e18, hi = -1e18, yMin = 1e18, yMax = -1e18;
    std::vector<Line> runLines;
    runLines.reserve(tabLineIdx.size());
    int multiSegLines = 0;
    for (size_t idx : tabLineIdx) {
      runLines.push_back(lines[idx]);
      if (splitSegsLoose(lines[idx], 12.0).size() >= 2) ++multiSegLines;
      for (const auto& g : lines[idx]) {
        lo = std::min(lo, g.x0);
        hi = std::max(hi, g.x1);
        yMin = std::min(yMin, g.yc - g.fs * 0.65);
        yMax = std::max(yMax, g.yc + g.fs * 0.65);
      }
    }
    if (multiSegLines < 3 || !(hi > lo + 60.0)) continue;
    const int N = static_cast<int>(std::ceil(hi - lo)) + 1;
    if (N <= 0 || N > 200000) continue;

    std::vector<char> occ(static_cast<size_t>(N), 0);
    for (const auto& ln : runLines) {
      for (const auto& g : ln) {
        int a = std::clamp(static_cast<int>(g.x0 - lo), 0, N - 1);
        int b = std::clamp(static_cast<int>(g.x1 - lo), 0, N - 1);
        for (int k = a; k <= b; ++k) occ[static_cast<size_t>(k)] = 1;
      }
    }

    std::vector<double> bounds;
    bounds.push_back(lo - 1.0);
    int k = 0;
    while (k < N) {
      if (!occ[static_cast<size_t>(k)]) {
        int j = k;
        while (j < N && !occ[static_cast<size_t>(j)]) ++j;
        if (j - k >= 10 && k > 0 && j < N) bounds.push_back(lo + (k + j) / 2.0);
        k = j;
      } else {
        ++k;
      }
    }
    bounds.push_back(hi + 1.0);
    const int ncols = static_cast<int>(bounds.size()) - 1;
    if (ncols < 2 || ncols > 25) continue;

    PdfTextTable tbl;
    tbl.colPx.assign(static_cast<size_t>(ncols), 60.0);
    for (int c = 0; c < ncols; ++c) {
      const double w = bounds[static_cast<size_t>(c + 1)] - bounds[static_cast<size_t>(c)];
      if (w > 1.0 && w < 2000.0) tbl.colPx[static_cast<size_t>(c)] = w;
    }

    const int totalFilled = appendBodyLinesWithWrap(runLines, bounds, &tbl.grid);
    if (tbl.grid.size() < 3) continue;
    const double fillRatio =
        static_cast<double>(totalFilled) / static_cast<double>(tbl.grid.size() * static_cast<size_t>(ncols));
    if (fillRatio < 0.50) continue;
    if (looksLikeMultiColumnProseTable(tbl.grid, ncols)) continue;

    tbl.pageStart = pageNum1Based;
    tbl.pageEnd = pageNum1Based;
    if (outTables) outTables->push_back(std::move(tbl));
    if (outBoxes && pageW > 0.0 && pageH > 0.0) {
      outBoxes->push_back({std::clamp(lo / pageW, 0.0, 1.0),
                           std::clamp(yMin / pageH, 0.0, 1.0),
                           std::clamp(hi / pageW, 0.0, 1.0),
                           std::clamp(yMax / pageH, 0.0, 1.0)});
    }
  }
}

void extractGeneralPageTablesImpl(FPDF_PAGE page, double W, double H, const Affine2D& ptd,
                                  const std::vector<Glyph>& glyphs, int pageNum1Based,
                                  std::vector<PdfPageExtractedTable>* outPairs) {
  if (!outPairs) return;
  outPairs->clear();

  std::vector<PdfTextTable> tables;
  std::vector<PdfNormRect> boxes;
  std::vector<VecSeg> allHSegs, bandHSegs;

  extractVectorGridTables(page, W, H, ptd, glyphs, pageNum1Based, &tables, &boxes, &allHSegs,
                          &bandHSegs);
  extractHorizontalRuleTables(allHSegs, bandHSegs, W, H, glyphs, pageNum1Based, boxes, &tables,
                              &boxes);
  extractWirelessTextTables(glyphs, W, H, pageNum1Based, boxes, &tables, &boxes);

  const size_t n = std::min(tables.size(), boxes.size());
  outPairs->reserve(n);
  for (size_t i = 0; i < n; ++i) {
    outPairs->push_back({std::move(tables[i]), boxes[i]});
  }
  std::sort(outPairs->begin(), outPairs->end(),
            [](const PdfPageExtractedTable& a, const PdfPageExtractedTable& b) {
              if (std::fabs(a.box.y0 - b.box.y0) > 0.015) return a.box.y0 < b.box.y0;
              return a.box.x0 < b.box.x0;
            });
}

}  // namespace

void extractPdfSinglePageTablesLocked(void* fpdfPageHandle, int pageNum1Based,
                                      std::vector<PdfPageExtractedTable>* out) {
  if (!out) return;
  out->clear();
  FPDF_PAGE page = reinterpret_cast<FPDF_PAGE>(fpdfPageHandle);
  if (!page) return;

  FPDF_TEXTPAGE tp = FPDFText_LoadPage(page);
  if (!tp) return;
  const double W = std::max(1.0, static_cast<double>(FPDF_GetPageWidthF(page)));
  const double H = std::max(1.0, static_cast<double>(FPDF_GetPageHeightF(page)));
  const Affine2D ptd = buildPageToDisplay(page, W, H);
  std::vector<Glyph> glyphs = loadPageGlyphs(page, tp, ptd);
  FPDFText_ClosePage(tp);
  if (!isGlyphStreamUsable(glyphs)) return;

  std::vector<Line> lines = clusterLines(glyphs, 3.0);
  int hi = -1;
  for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
    const std::string j = lineJoined(lines[static_cast<size_t>(i)]);
    if ((j.find("记账日期") != std::string::npos || j.find("交易日期") != std::string::npos) &&
        j.find("余额") != std::string::npos) {
      hi = i;
      break;
    }
  }
  if (hi >= 0) {
    std::vector<Line> below(lines.begin() + hi + 1, lines.end());
    const std::vector<Seg> hs = splitSegs(lines[static_cast<size_t>(hi)], 10.0);
    const int hdrCols = static_cast<int>(hs.size());
    std::vector<double> bounds = dataBounds(below);
    int ncols = static_cast<int>(bounds.size()) - 1;
    if (hdrCols < 2 || ncols != hdrCols) {
      std::vector<double> centers;
      centers.reserve(hs.size());
      for (const Seg& s : hs) centers.push_back((s.x0 + s.x1) / 2.0);
      std::sort(centers.begin(), centers.end());
      if (static_cast<int>(centers.size()) >= 2) {
        bounds.clear();
        bounds.push_back(-1e9);
        for (size_t i = 0; i + 1 < centers.size(); ++i)
          bounds.push_back((centers[i] + centers[i + 1]) / 2.0);
        bounds.push_back(1e9);
        ncols = static_cast<int>(bounds.size()) - 1;
      }
    }
    if (ncols >= 2) {
      PdfPageExtractedTable hit;
      hit.table.pageStart = pageNum1Based;
      hit.table.pageEnd = pageNum1Based;
      hit.table.isBankStatement = true;
      hit.table.colPx.assign(static_cast<size_t>(ncols), 60.0);
      for (int c = 0; c < ncols; ++c) {
        const double w = bounds[static_cast<size_t>(c + 1)] - bounds[static_cast<size_t>(c)];
        if (w > 1.0 && w < 2000.0) hit.table.colPx[static_cast<size_t>(c)] = w;
      }
      hit.table.grid.push_back(assignLine(lines[static_cast<size_t>(hi)], bounds));

      double xMin = 1e18, xMax = -1e18, yMin = 1e18, yMax = -1e18;
      for (const auto& g : lines[static_cast<size_t>(hi)]) {
        xMin = std::min(xMin, g.x0);
        xMax = std::max(xMax, g.x1);
        yMin = std::min(yMin, g.y0 - g.fs);
        yMax = std::max(yMax, g.y0 + 2.0);
      }

      std::vector<int> anchorLineIdx;
      std::vector<double> anchorY;
      for (int i = hi + 1; i < static_cast<int>(lines.size()); ++i) {
        const std::vector<std::string> cells = assignLine(lines[static_cast<size_t>(i)], bounds);
        if (!cells.empty() && isDateStr(cells[0])) {
          anchorLineIdx.push_back(i);
          anchorY.push_back(lineY(lines[static_cast<size_t>(i)]));
        }
      }
      std::vector<std::vector<std::vector<std::pair<double, std::string>>>> rm(
          anchorY.size(),
          std::vector<std::vector<std::pair<double, std::string>>>(static_cast<size_t>(ncols)));
      std::vector<std::vector<std::string>> extras;
      for (int i = hi + 1; i < static_cast<int>(lines.size()); ++i) {
        const std::string j = lineJoined(lines[static_cast<size_t>(i)]);
        if (isNoise(j)) continue;
        for (const auto& g : lines[static_cast<size_t>(i)]) {
          xMin = std::min(xMin, g.x0);
          xMax = std::max(xMax, g.x1);
          yMin = std::min(yMin, g.y0 - g.fs);
          yMax = std::max(yMax, g.y0 + 2.0);
        }
        const std::vector<std::string> cells = assignLine(lines[static_cast<size_t>(i)], bounds);
        if (!cells.empty() && isDateStr(cells[0])) continue;
        if (j.find("合计") != std::string::npos) {
          extras.push_back(assignSummary(lines[static_cast<size_t>(i)], bounds));
          continue;
        }
        if (anchorY.empty()) continue;
        const double ly = lineY(lines[static_cast<size_t>(i)]);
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
          if (!cells[static_cast<size_t>(c)].empty())
            rm[best][static_cast<size_t>(c)].push_back({ly, cells[static_cast<size_t>(c)]});
        }
      }
      for (size_t a = 0; a < anchorLineIdx.size(); ++a) {
        const std::vector<std::string> cells =
            assignLine(lines[static_cast<size_t>(anchorLineIdx[a])], bounds);
        for (int c = 0; c < ncols; ++c) {
          if (!cells[static_cast<size_t>(c)].empty())
            rm[a][static_cast<size_t>(c)].push_back({anchorY[a], cells[static_cast<size_t>(c)]});
        }
      }
      for (size_t a = 0; a < anchorLineIdx.size(); ++a) {
        std::vector<std::string> row(static_cast<size_t>(ncols));
        for (int c = 0; c < ncols; ++c) row[static_cast<size_t>(c)] = joinFrags(rm[a][static_cast<size_t>(c)]);
        hit.table.grid.push_back(std::move(row));
      }
      for (auto& e : extras) hit.table.grid.push_back(std::move(e));
      if (hit.table.grid.size() >= 2 && xMax > xMin) {
        hit.box = {std::clamp(xMin / W, 0.0, 1.0), std::clamp(yMin / H, 0.0, 1.0),
                   std::clamp(xMax / W, 0.0, 1.0), std::clamp(yMax / H, 0.0, 1.0)};
        out->push_back(std::move(hit));
        return;
      }
    }
  }

  extractGeneralPageTablesImpl(page, W, H, ptd, glyphs, pageNum1Based, out);
}

bool extractPdfTextTables(const std::string& utf8Path, const std::string& password,
                          const std::string& pageRange, std::vector<PdfTextTable>* out,
                          std::wstring* why, bool mergePages, bool stripPageNoise) {
  (void)stripPageNoise;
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
  FPDF_DOCUMENT doc = FPDF_LoadMemDocument(bytes.data(), static_cast<int>(bytes.size()),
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
  std::vector<PdfTextTable> mergedBankSegments;
  std::vector<PdfTextTable> unmergedBankPages;
  std::vector<PdfTextTable> generalTables;

  auto flushMergedBankSegment = [&]() {
    if (rows.empty()) return;
    PdfTextTable t;
    t.grid = std::move(rows);
    t.colPx = std::move(colPx);
    t.pageStart = firstPage;
    t.pageEnd = lastPage;
    t.isBankStatement = true;
    mergedBankSegments.push_back(std::move(t));
    rows.clear();
    colPx.clear();
    headerAdded = false;
    firstPage = 0;
    lastPage = 0;
  };

  for (int p : pages) {
    FPDF_PAGE page = FPDF_LoadPage(doc, p);
    if (!page) continue;
    struct PageGuard {
      FPDF_PAGE pg;
      ~PageGuard() { FPDF_ClosePage(pg); }
    } pgGuard{page};

    FPDF_TEXTPAGE tp = FPDFText_LoadPage(page);
    if (!tp) continue;
    const double W = std::max(1.0, static_cast<double>(FPDF_GetPageWidthF(page)));
    const double H = std::max(1.0, static_cast<double>(FPDF_GetPageHeightF(page)));
    const Affine2D ptd = buildPageToDisplay(page, W, H);
    std::vector<Glyph> glyphs = loadPageGlyphs(page, tp, ptd);
    FPDFText_ClosePage(tp);
    if (!isGlyphStreamUsable(glyphs)) continue;

    std::vector<Line> lines = clusterLines(glyphs, 3.0);
    int hi = -1;
    for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
      const std::string j = lineJoined(lines[static_cast<size_t>(i)]);
      if ((j.find("记账日期") != std::string::npos || j.find("交易日期") != std::string::npos) &&
          j.find("余额") != std::string::npos) {
        hi = i;
        break;
      }
    }
    if (hi < 0) {
      std::vector<PdfPageExtractedTable> pageHits;
      extractGeneralPageTablesImpl(page, W, H, ptd, glyphs, p + 1, &pageHits);
      for (auto& hit : pageHits) {
        generalTables.push_back(std::move(hit.table));
      }
      continue;
    }

    std::vector<Line> below(lines.begin() + hi + 1, lines.end());
    const std::vector<Seg> hs = splitSegs(lines[static_cast<size_t>(hi)], 10.0);
    const int hdrCols = static_cast<int>(hs.size());
    std::vector<double> bounds = dataBounds(below);
    int ncols = static_cast<int>(bounds.size()) - 1;
    if (hdrCols < 2 || ncols != hdrCols) {
      std::vector<double> centers;
      centers.reserve(hs.size());
      for (const Seg& s : hs) centers.push_back((s.x0 + s.x1) / 2.0);
      std::sort(centers.begin(), centers.end());
      if (static_cast<int>(centers.size()) < 2) continue;
      bounds.clear();
      bounds.push_back(-1e9);
      for (size_t i = 0; i + 1 < centers.size(); ++i)
        bounds.push_back((centers[i] + centers[i + 1]) / 2.0);
      bounds.push_back(1e9);
      ncols = static_cast<int>(bounds.size()) - 1;
    }

    std::vector<std::vector<std::string>> pageRows;
    std::vector<double> pageColPx(static_cast<size_t>(ncols), 60.0);
    for (int c = 0; c < ncols; ++c) {
      const double w = bounds[static_cast<size_t>(c + 1)] - bounds[static_cast<size_t>(c)];
      if (w > 1.0 && w < 2000.0) pageColPx[static_cast<size_t>(c)] = w;
    }

    // TAB-03: Never merge across non-contiguous page gaps (e.g. --pdf-pages "1-3,5") or
    // column-count changes between consecutive bank-statement segments.
    if (mergePages && headerAdded &&
        ((lastPage > 0 && p + 1 != lastPage + 1) ||
         (!rows.empty() && static_cast<int>(rows[0].size()) != ncols))) {
      flushMergedBankSegment();
    }

    if (!mergePages) {
      pageRows.push_back(assignLine(lines[static_cast<size_t>(hi)], bounds));
    } else if (!headerAdded) {
      rows.push_back(assignLine(lines[static_cast<size_t>(hi)], bounds));
      headerAdded = true;
      firstPage = p + 1;
      colPx = pageColPx;
    }
    lastPage = p + 1;

    std::vector<int> anchorLineIdx;
    std::vector<double> anchorY;
    for (int i = hi + 1; i < static_cast<int>(lines.size()); ++i) {
      const std::vector<std::string> cells = assignLine(lines[static_cast<size_t>(i)], bounds);
      if (!cells.empty() && isDateStr(cells[0])) {
        anchorLineIdx.push_back(i);
        anchorY.push_back(lineY(lines[static_cast<size_t>(i)]));
      }
    }

    std::vector<std::vector<std::vector<std::pair<double, std::string>>>> rm(
        anchorY.size(),
        std::vector<std::vector<std::pair<double, std::string>>>(static_cast<size_t>(ncols)));
    std::vector<std::vector<std::string>> extras;

    for (int i = hi + 1; i < static_cast<int>(lines.size()); ++i) {
      const std::string j = lineJoined(lines[static_cast<size_t>(i)]);
      if (isNoise(j)) continue;
      const std::vector<std::string> cells = assignLine(lines[static_cast<size_t>(i)], bounds);
      if (!cells.empty() && isDateStr(cells[0])) continue;
      if (j.find("合计") != std::string::npos) {
        extras.push_back(assignSummary(lines[static_cast<size_t>(i)], bounds));
        continue;
      }
      if (anchorY.empty()) continue;
      const double ly = lineY(lines[static_cast<size_t>(i)]);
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
        if (!cells[static_cast<size_t>(c)].empty())
          rm[best][static_cast<size_t>(c)].push_back({ly, cells[static_cast<size_t>(c)]});
      }
    }

    for (size_t a = 0; a < anchorLineIdx.size(); ++a) {
      const std::vector<std::string> cells =
          assignLine(lines[static_cast<size_t>(anchorLineIdx[a])], bounds);
      for (int c = 0; c < ncols; ++c) {
        if (!cells[static_cast<size_t>(c)].empty())
          rm[a][static_cast<size_t>(c)].push_back({anchorY[a], cells[static_cast<size_t>(c)]});
      }
    }

    auto& dstRows = mergePages ? rows : pageRows;
    for (size_t a = 0; a < anchorLineIdx.size(); ++a) {
      std::vector<std::string> row(static_cast<size_t>(ncols));
      for (int c = 0; c < ncols; ++c) row[static_cast<size_t>(c)] = joinFrags(rm[a][static_cast<size_t>(c)]);
      dstRows.push_back(std::move(row));
    }
    for (auto& e : extras) dstRows.push_back(std::move(e));

    if (!mergePages && !pageRows.empty()) {
      PdfTextTable bt;
      bt.grid = std::move(pageRows);
      bt.colPx = std::move(pageColPx);
      bt.pageStart = p + 1;
      bt.pageEnd = p + 1;
      bt.isBankStatement = true;
      unmergedBankPages.push_back(std::move(bt));
    }
  }

  if (mergePages) {
    flushMergedBankSegment();
    if (!mergedBankSegments.empty()) {
      *out = std::move(mergedBankSegments);
      return true;
    }
  }
  if (!mergePages && !unmergedBankPages.empty()) {
    *out = std::move(unmergedBankPages);
    return true;
  }

  if (!generalTables.empty()) {
    *out = std::move(generalTables);
    return true;
  }

  return fail(L"PDF 无可用文本层表格");
}

std::vector<PdfPageLayoutInfo> inspectPdfPagesLayout(const std::string& utf8Path,
                                                     const std::string& password,
                                                     const std::vector<int>& pages0Based) {
  std::vector<PdfPageLayoutInfo> results(pages0Based.size());
  if (pages0Based.empty()) return results;

  std::string bytes;
  std::wstring ioWhy;
  if (!readFileBytes(utf8Path, bytes, &ioWhy) || bytes.empty()) return results;

  std::lock_guard<std::mutex> pdfLock(pdfiumMutex());
  ensurePdfium();
  FPDF_DOCUMENT doc = FPDF_LoadMemDocument(bytes.data(), static_cast<int>(bytes.size()),
                                           password.empty() ? nullptr : password.c_str());
  if (!doc) return results;
  struct DocGuard {
    FPDF_DOCUMENT d;
    ~DocGuard() { FPDF_CloseDocument(d); }
  } dg{doc};

  for (size_t pi = 0; pi < pages0Based.size(); ++pi) {
    FPDF_PAGE page = FPDF_LoadPage(doc, pages0Based[pi]);
    if (!page) continue;
    struct PageGuard {
      FPDF_PAGE pg;
      ~PageGuard() { FPDF_ClosePage(pg); }
    } pgGuard{page};

    FPDF_TEXTPAGE tp = FPDFText_LoadPage(page);
    if (!tp) continue;
    const double W = std::max(1.0, static_cast<double>(FPDF_GetPageWidthF(page)));
    const double H = std::max(1.0, static_cast<double>(FPDF_GetPageHeightF(page)));
    const Affine2D ptd = buildPageToDisplay(page, W, H);
    std::vector<Glyph> glyphs = loadPageGlyphs(page, tp, ptd);
    FPDFText_ClosePage(tp);
    if (!isGlyphStreamUsable(glyphs) || glyphs.size() < 20) continue;
    // Hybrid page: sparse electronic header/footer + full-page scanned table image -> route to OCR.
    if (glyphs.size() < 60 && pageHasLargeEmbeddedScanImage(page, W, H)) continue;

    PdfPageLayoutInfo& info = results[pi];
    info.hasTextLayer = true;

    std::vector<Line> lines = clusterLinesByCenter(glyphs, 3.2);
    bool isBankStmt = false;
    for (const auto& ln : lines) {
      const std::string j = lineJoined(ln);
      if ((j.find("记账日期") != std::string::npos || j.find("交易日期") != std::string::npos) &&
          j.find("余额") != std::string::npos) {
        isBankStmt = true;
        break;
      }
    }
    if (isBankStmt) {
      info.tableBoxes.push_back({0.0, 0.0, 1.0, 1.0});
      continue;
    }

    std::vector<PdfPageExtractedTable> hits;
    extractGeneralPageTablesImpl(page, W, H, ptd, glyphs, pages0Based[pi] + 1, &hits);
    for (const auto& h : hits) info.tableBoxes.push_back(h.box);

    for (const auto& ln : lines) {
      const std::string j = trim(lineJoined(ln));
      if (j.empty() || isGenericPageFooter(j) || isNoise(j)) continue;
      double lMin = 1e18, lMax = -1e18;
      for (const auto& g : ln) {
        lMin = std::min(lMin, g.lx0);
        lMax = std::max(lMax, g.lx1);
      }
      const double nx = 0.5 * (lMin + lMax) / W;
      const double ny = lineCenterY(ln) / H;
      bool inTbl = false;
      for (const auto& tb : info.tableBoxes) {
        if (nx >= tb.x0 - 0.02 && nx <= tb.x1 + 0.02 &&
            ny >= tb.y0 - 0.01 && ny <= tb.y1 + 0.01) {
          inTbl = true;
          break;
        }
      }
      if (!inTbl) ++info.nonTableTextLines;
    }
  }
  return results;
}

}  // namespace tr
