// Based on MinerU v4.4.1 (https://github.com/opendatalab/MinerU,
// tag mineru-4.4.1-released). Ported to C++17 and modified for Snap2Excel-PP.
// Licensed under the MinerU Open Source License (Apache License 2.0 with
// additional terms); see the LICENSE and NOTICE files.

#include "mineru_table.h"

#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <numeric>
#include <regex>
#include <set>
#include <sstream>
#include <unordered_set>

#include "wired_grid.h"

namespace tr {
namespace mineru {

namespace {

// ---------------------------------------------------------------------------
// UTF-8 decoding helpers for CJK/ASCII boundary & visual-width heuristics
// ---------------------------------------------------------------------------
uint32_t decodeUtf8At(const std::string& s, size_t pos, size_t* nextPos) {
  const unsigned char c = static_cast<unsigned char>(s[pos]);
  if (c < 0x80) {
    if (nextPos) *nextPos = pos + 1;
    return c;
  }
  uint32_t cp = 0;
  size_t len = 1;
  if ((c & 0xE0) == 0xC0 && pos + 1 < s.size()) {
    cp = (static_cast<uint32_t>(c & 0x1F) << 6) |
         static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 1]) & 0x3F);
    len = 2;
  } else if ((c & 0xF0) == 0xE0 && pos + 2 < s.size()) {
    cp = (static_cast<uint32_t>(c & 0x0F) << 12) |
         (static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 1]) & 0x3F) << 6) |
         static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 2]) & 0x3F);
    len = 3;
  } else if ((c & 0xF8) == 0xF0 && pos + 3 < s.size()) {
    cp = (static_cast<uint32_t>(c & 0x07) << 18) |
         (static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 1]) & 0x3F) << 12) |
         (static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 2]) & 0x3F) << 6) |
         static_cast<uint32_t>(static_cast<unsigned char>(s[pos + 3]) & 0x3F);
    len = 4;
  } else {
    cp = c;
    len = 1;
  }
  if (nextPos) *nextPos = pos + len;
  return cp;
}

void appendUtf8(std::string& out, uint32_t cp) {
  if (cp < 0x80) {
    out.push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0x10FFFF) {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

std::vector<uint32_t> toCodepoints(const std::string& s) {
  std::vector<uint32_t> cps;
  cps.reserve(s.size());
  size_t pos = 0;
  while (pos < s.size()) {
    size_t next = pos + 1;
    cps.push_back(decodeUtf8At(s, pos, &next));
    pos = next;
  }
  return cps;
}

std::string fromCodepoints(const std::vector<uint32_t>& cps, size_t start, size_t end) {
  std::string out;
  for (size_t i = start; i < end && i < cps.size(); ++i) appendUtf8(out, cps[i]);
  return out;
}

bool isWhitespaceCp(uint32_t cp) {
  return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\f' || cp == '\v' ||
         cp == 0x00A0 || cp == 0x3000;
}

bool isCjkCp(uint32_t cp) {
  return (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF) ||
         (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0x3000 && cp <= 0x303F) ||
         (cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0xFF00 && cp <= 0xFFEF);
}

bool isAsciiDigit(uint32_t cp) { return cp >= '0' && cp <= '9'; }
bool isAsciiAlpha(uint32_t cp) {
  return (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z');
}

std::string trimSpaces(const std::string& s) {
  size_t a = 0;
  while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  size_t b = s.size();
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

bool endsWithSoftHyphen(const std::string& s) {
  return s.size() >= 2 && static_cast<unsigned char>(s[s.size() - 2]) == 0xC2 &&
         static_cast<unsigned char>(s[s.size() - 1]) == 0xAD;
}

// Equivalent of docvortex.content.text.resolve_text_line_boundary for cell text lines.
std::string resolveTextLineBoundarySep(const std::string& context, const std::string& nextContent) {
  if (context.empty() || nextContent.empty()) return "";
  auto prevCps = toCodepoints(context);
  auto nextCps = toCodepoints(nextContent);
  if (prevCps.empty() || nextCps.empty()) return "";
  const uint32_t prevCp = prevCps.back();
  const uint32_t nextCp = nextCps.front();
  if (isWhitespaceCp(prevCp) || isWhitespaceCp(nextCp)) return "";
  if (isCjkCp(prevCp) || isCjkCp(nextCp)) return "";
  if (prevCp == '(' || prevCp == '[' || prevCp == '{' || prevCp == '/' || prevCp == '-' ||
      prevCp == 0x2013 || prevCp == 0x2014) {
    return "";
  }
  if (nextCp == ',' || nextCp == '.' || nextCp == ';' || nextCp == ':' || nextCp == '!' ||
      nextCp == '?' || nextCp == ')' || nextCp == ']' || nextCp == '}' || nextCp == '%') {
    return "";
  }
  return " ";
}

bool isCellStyleTag(const std::string& tag) {
  if (tag.size() < 3 || tag[0] != '<') return false;
  size_t i = 1;
  if (tag[i] == '/') ++i;
  std::string name;
  while (i < tag.size() && std::isalpha(static_cast<unsigned char>(tag[i]))) {
    name.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(tag[i]))));
    ++i;
  }
  if (i < tag.size() && std::isalnum(static_cast<unsigned char>(tag[i]))) return false;
  static const std::unordered_set<std::string> kStyle = {
      "b", "strong", "i", "em", "u", "s", "del", "strike", "sub", "sup"};
  return kStyle.count(name) > 0;
}

// Splits a line into alternating [text, markup, text, markup, ...], mirroring _CELL_MARKUP_RE.
std::vector<std::string> splitCellMarkup(const std::string& line) {
  if (line.find('<') == std::string::npos) return {line};
  static const std::regex kMarkupRe(
      R"((<eq>[\s\S]*?</eq>|<(?:[^<>"']|"[^"]*"|'[^']*')+>))", std::regex::icase);
  std::vector<std::string> chunks;
  size_t lastPos = 0;
  for (std::sregex_iterator it(line.begin(), line.end(), kMarkupRe), end; it != end; ++it) {
    const size_t pos = static_cast<size_t>(it->position());
    const size_t len = static_cast<size_t>(it->length());
    chunks.push_back(line.substr(lastPos, pos - lastPos));
    chunks.push_back(line.substr(pos, len));
    lastPos = pos + len;
  }
  chunks.push_back(line.substr(lastPos));
  return chunks;
}

std::pair<std::string, std::string> cellLineBoundary(const std::string& context,
                                                     const std::string& previous,
                                                     const std::string& following) {
  if (context.empty() || following.empty()) return {context, ""};
  const auto ctxCps = toCodepoints(context);
  const auto folCps = toCodepoints(following);
  if (ctxCps.empty() || folCps.empty()) return {context, ""};
  if (isWhitespaceCp(ctxCps.back()) || isWhitespaceCp(folCps.front())) {
    return {context, ""};
  }
  if (endsWithSoftHyphen(context)) {
    return {context.substr(0, context.size() - 2), ""};
  }
  const std::string sep = resolveTextLineBoundarySep(context, following);
  if (sep.empty() || !isAsciiDigit(folCps.front())) {
    return {context, sep};
  }
  const auto prevCps = toCodepoints(previous);
  if (prevCps.empty()) return {context, sep};
  const uint32_t tail = prevCps.back();
  const std::string continuation = trimSpaces(following);
  bool allAsciiDigits = !continuation.empty();
  for (unsigned char c : continuation) {
    if (!std::isdigit(c)) {
      allAsciiDigits = false;
      break;
    }
  }
  if (allAsciiDigits) {
    static const std::regex kDecimalEndRe(R"((?:[0-9][0-9,]*\.[0-9]*|\.[0-9]+)$)");
    if (std::regex_search(previous, kDecimalEndRe)) return {context, ""};
    if (continuation.size() == 1 && isAsciiDigit(tail)) return {context, ""};
  }
  const std::string prevTrimmed = trimSpaces(previous);
  static const std::regex kThreeLettersRe(R"([A-Za-z]{3,})");
  if (prevTrimmed == "+" || prevTrimmed == "-" || prevTrimmed == "\xE2\x88\x92" ||
      ((tail == ',' || tail == ';') && !std::regex_search(previous, kThreeLettersRe))) {
    return {context, ""};
  }
  return {context, sep};
}

// ---------------------------------------------------------------------------
// Wired table helpers (mineru/model/table/rec/unet_table/utils_table_recover.py)
// ---------------------------------------------------------------------------
double charVisualWeight(uint32_t cp) {
  if (cp >= 0x4E00 && cp <= 0x9FFF) return 1.8;
  if (isAsciiDigit(cp) || isAsciiAlpha(cp)) return 1.0;
  if (isWhitespaceCp(cp)) return 0.35;
  if (cp == ',' || cp == '.' || cp == '-' || cp == '+' || cp == '%' || cp == '/' || cp == ':' ||
      cp == ';' || cp == '\'' || cp == '"') {
    return 0.45;
  }
  return 0.8;
}

Rect4 intersectBox(const Rect4& box1, const Rect4& box2) {
  double x0 = std::max(box1[0], box2[0]);
  double y0 = std::max(box1[1], box2[1]);
  double x1 = std::min(box1[2], box2[2]);
  double y1 = std::min(box1[3], box2[3]);
  if (x1 <= x0) {
    x0 = box2[0];
    x1 = box2[2];
  }
  if (y1 <= y0) {
    y0 = box1[1];
    y1 = box1[3];
  }
  return {x0, y0, x1, y1};
}

Poly4x2 rectToQuad(const Rect4& r) {
  return {{{r[0], r[1]}, {r[2], r[1]}, {r[2], r[3]}, {r[0], r[3]}}};
}

Rect4 quadToRect02(const Poly4x2& q) { return {q[0][0], q[0][1], q[2][0], q[2][1]}; }

OcrItem makeSplitOcrItem(const OcrItem& orig, const Rect4& bbox, const std::string& text) {
  OcrItem item = orig;
  item.quad = rectToQuad(bbox);
  item.rect = bbox;
  item.text = text;
  return item;
}

// Mirrors _extract_cell_tokens in utils_table_recover.py.
std::vector<std::string> extractCellTokens(const std::string& text, size_t cellCount) {
  const std::string stripped = trimSpaces(text);
  if (stripped.empty()) return {};
  // UTF-8 CJK range [\u4e00-\u9fff] is matched by scanning codepoints / ASCII regex tokens.
  std::vector<std::string> tokens;
  size_t pos = 0;
  auto matchAsciiRegexAt = [&](const std::regex& re, std::string* out) -> size_t {
    std::smatch m;
    if (std::regex_search(stripped.begin() + static_cast<std::ptrdiff_t>(pos), stripped.end(), m,
                          re, std::regex_constants::match_continuous)) {
      *out = m.str(0);
      return static_cast<size_t>(m.length(0));
    }
    return 0;
  };
  static const std::regex kTokenRe(
      R"(^\d{4}[-/]\d{1,2}[-/]\d{1,2}|^[-+]?\d{1,3}(?:,\d{3})+(?:\.\d{2})?%?|^[-+]?\d+(?:\.\d+)?%?|[A-Za-z]+)");

  while (pos < stripped.size()) {
    if (std::isspace(static_cast<unsigned char>(stripped[pos]))) {
      ++pos;
      continue;
    }
    size_t nextPos = pos;
    uint32_t cp = decodeUtf8At(stripped, pos, &nextPos);
    if (cp >= 0x4E00 && cp <= 0x9FFF) {
      size_t start = pos;
      pos = nextPos;
      while (pos < stripped.size()) {
        size_t np = pos;
        uint32_t c2 = decodeUtf8At(stripped, pos, &np);
        if (c2 < 0x4E00 || c2 > 0x9FFF) break;
        pos = np;
      }
      tokens.push_back(stripped.substr(start, pos - start));
      continue;
    }
    std::string tok;
    size_t len = matchAsciiRegexAt(kTokenRe, &tok);
    if (len > 0) {
      tokens.push_back(std::move(tok));
      pos += len;
      continue;
    }
    // Uncovered non-whitespace character -> cannot split cleanly by tokens.
    return {};
  }
  if (tokens.size() != cellCount) return {};
  return tokens;
}

std::vector<std::string> splitTextByCellBoundaries(const std::string& text, const Rect4& ocrBox,
                                                   const std::vector<Rect4>& candidateBoxes) {
  const std::string stripped = trimSpaces(text);
  const auto cps = toCodepoints(stripped);
  if (cps.size() < candidateBoxes.size()) return {};
  const double ocrWidth = ocrBox[2] - ocrBox[0];
  if (ocrWidth <= 0.0) return {};

  std::vector<double> weights;
  weights.reserve(cps.size());
  double totalWeight = 0.0;
  for (uint32_t cp : cps) {
    double w = charVisualWeight(cp);
    weights.push_back(w);
    totalWeight += w;
  }
  if (totalWeight <= 0.0) return {};

  std::vector<double> cumWeights(cps.size(), 0.0);
  double acc = 0.0;
  for (size_t i = 0; i < cps.size(); ++i) {
    acc += weights[i];
    cumWeights[i] = acc;
  }

  std::vector<size_t> splitIndices;
  std::vector<double> splitBoundaries;
  size_t previousIdx = 0;
  for (size_t k = 0; k + 1 < candidateBoxes.size(); ++k) {
    const double boundaryX = (candidateBoxes[k][2] + candidateBoxes[k + 1][0]) * 0.5;
    const double ratio = std::clamp((boundaryX - ocrBox[0]) / ocrWidth, 0.0, 1.0);
    const double targetWeight = totalWeight * ratio;
    const size_t lb = static_cast<size_t>(
        std::lower_bound(cumWeights.begin(), cumWeights.end(), targetWeight) - cumWeights.begin());
    size_t splitIdx = lb + 1;

    const size_t remainingBoundaries = candidateBoxes.size() - splitIndices.size() - 1;
    const size_t minIdx = previousIdx + 1;
    const size_t maxIdx = cps.size() - remainingBoundaries;
    splitIdx = std::clamp(splitIdx, minIdx, maxIdx);
    if (splitIdx <= previousIdx) return {};
    splitIndices.push_back(splitIdx);
    splitBoundaries.push_back(std::clamp(boundaryX, ocrBox[0], ocrBox[2]));
    previousIdx = splitIdx;
  }

  std::vector<std::string> segments;
  size_t start = 0;
  splitIndices.push_back(cps.size());
  for (size_t splitIdx : splitIndices) {
    std::string seg = trimSpaces(fromCodepoints(cps, start, splitIdx));
    if (seg.empty()) return {};
    segments.push_back(std::move(seg));
    start = splitIdx;
  }

  std::vector<double> splitPositions;
  splitPositions.push_back(ocrBox[0]);
  splitPositions.insert(splitPositions.end(), splitBoundaries.begin(), splitBoundaries.end());
  splitPositions.push_back(ocrBox[2]);

  for (size_t k = 0; k < segments.size(); ++k) {
    const auto segCps = toCodepoints(segments[k]);
    double segWeight = 0.0;
    for (uint32_t cp : segCps) segWeight += charVisualWeight(cp);
    const double expectedWidth = ocrWidth * segWeight / totalWeight;
    if (splitPositions[k + 1] - splitPositions[k] < expectedWidth * 0.6) return {};
  }
  return segments;
}

double minProjectionSegmentWidth(const std::string& text, const Rect4& ocrBox) {
  const std::string stripped = trimSpaces(text);
  const double ocrWidth = ocrBox[2] - ocrBox[0];
  if (stripped.empty() || ocrWidth <= 0.0) return std::numeric_limits<double>::infinity();
  const auto cps = toCodepoints(stripped);
  if (cps.empty()) return std::numeric_limits<double>::infinity();
  double totalWeight = 0.0;
  double minW = std::numeric_limits<double>::infinity();
  for (uint32_t cp : cps) {
    double w = charVisualWeight(cp);
    totalWeight += w;
    minW = std::min(minW, w);
  }
  if (totalWeight <= 0.0) return std::numeric_limits<double>::infinity();
  return std::max(ocrWidth * minW / totalWeight * 0.7, ocrWidth * 0.04);
}

bool sameRowAdjacentCells(const std::vector<Rect4>& candidateBoxes) {
  if (candidateBoxes.size() < 2) return false;
  for (size_t k = 0; k + 1 < candidateBoxes.size(); ++k) {
    const Rect4& L = candidateBoxes[k];
    const Rect4& R = candidateBoxes[k + 1];
    const double yOverlap = std::min(L[3], R[3]) - std::max(L[1], R[1]);
    const double minH = std::min(L[3] - L[1], R[3] - R[1]);
    if (minH <= 0.0 || yOverlap / minH < 0.6) return false;
    const double gap = R[0] - L[2];
    const double minW = std::min(L[2] - L[0], R[2] - R[0]);
    if (std::abs(gap) > std::max(2.0, minW * 0.3)) return false;
  }
  return true;
}

std::vector<std::pair<int, OcrItem>> splitCrossCellOcrResult(
    const OcrItem& gtBox, const Rect4& ocrBox, const std::vector<Rect4>& predBoxes,
    const std::vector<int>& candidateIndices, bool allowWeightedSplit = true) {
  if (candidateIndices.size() < 2) return {};
  std::vector<int> sortedIndices = candidateIndices;
  std::sort(sortedIndices.begin(), sortedIndices.end(),
            [&](int a, int b) { return predBoxes[(size_t)a][0] < predBoxes[(size_t)b][0]; });
  std::vector<Rect4> candidateBoxes;
  candidateBoxes.reserve(sortedIndices.size());
  for (int idx : sortedIndices) candidateBoxes.push_back(predBoxes[(size_t)idx]);
  if (!sameRowAdjacentCells(candidateBoxes)) return {};

  std::vector<std::string> segments = extractCellTokens(gtBox.text, sortedIndices.size());
  if (segments.empty() && allowWeightedSplit) {
    segments = splitTextByCellBoundaries(gtBox.text, ocrBox, candidateBoxes);
  }
  if (segments.size() != sortedIndices.size()) return {};

  std::vector<std::pair<int, OcrItem>> out;
  out.reserve(sortedIndices.size());
  for (size_t k = 0; k < sortedIndices.size(); ++k) {
    Rect4 bbox = intersectBox(ocrBox, candidateBoxes[k]);
    out.emplace_back(sortedIndices[k], makeSplitOcrItem(gtBox, bbox, segments[k]));
  }
  return out;
}

int selectClearBestCell(const std::vector<int>& candidateIndices,
                        const std::vector<double>& coverageScores,
                        const std::vector<double>& iouScores, const Rect4& ocrBox,
                        const std::vector<Rect4>& predBoxes) {
  if (candidateIndices.empty()) return -1;
  if (candidateIndices.size() == 1) return candidateIndices[0];

  std::vector<int> ranked = candidateIndices;
  std::sort(ranked.begin(), ranked.end(), [&](int a, int b) {
    if (coverageScores[(size_t)a] != coverageScores[(size_t)b])
      return coverageScores[(size_t)a] > coverageScores[(size_t)b];
    return iouScores[(size_t)a] > iouScores[(size_t)b];
  });
  const int bestIdx = ranked[0];
  const int secondIdx = ranked[1];
  const double bestCov = coverageScores[(size_t)bestIdx];
  const double secondCov = coverageScores[(size_t)secondIdx];

  const double cx = (ocrBox[0] + ocrBox[2]) * 0.5;
  const double cy = (ocrBox[1] + ocrBox[3]) * 0.5;
  std::vector<int> centerHits;
  for (int idx : candidateIndices) {
    const Rect4& b = predBoxes[(size_t)idx];
    if (b[0] <= cx && cx < b[2] && b[1] <= cy && cy <= b[3]) centerHits.push_back(idx);
  }
  if (centerHits.size() == 1 && centerHits[0] == bestIdx) {
    if (bestCov >= 0.55 && bestCov - secondCov >= 0.15) return bestIdx;
  }
  if (bestCov >= 0.65 && bestCov - secondCov >= 0.20) return bestIdx;
  return -1;
}

double calculateContrastBgr(const cv::Mat& crop) {
  if (crop.empty() || crop.rows < 1 || crop.cols < 1) return 0.0;
  cv::Mat gray;
  if (crop.channels() == 3)
    cv::cvtColor(crop, gray, cv::COLOR_BGR2GRAY);
  else if (crop.channels() == 4)
    cv::cvtColor(crop, gray, cv::COLOR_BGRA2GRAY);
  else
    gray = crop;
  cv::Scalar meanVal, stdVal;
  cv::meanStdDev(gray, meanVal, stdVal);
  double minV = 0.0, maxV = 0.0;
  cv::minMaxLoc(gray, &minV, &maxV);
  // Standard normalized contrast in [0, 1].
  return (maxV - minV) / 255.0;
}

bool shouldDropBlankCellRecResult(const std::string& text, double score) {
  if (score < 0.6) return true;
  const std::string norm = trimSpaces(text);
  if (norm.empty()) return true;
  static const std::unordered_set<std::string> kDropTexts = {
      "1",        "\xE4\xB8\x80", "\xE2\x80\x94", "\xE5\x8F\xA3", "\xE2\x96\xA0",
      "\xEF\xBC\x88" "204\xE5\x8F\xB7", "\xEF\xBC\x88" "20", "\xEF\xBC\x88" "2",
      "\xEF\xBC\x88" "2\xE5\x8F\xB7", "\xEF\xBC\x88" "20\xE5\x8F\xB7", "\xE5\x8F\xB7",
      "\xEF\xBC\x88" "204"};
  return kDropTexts.count(norm) > 0;
}

int countTableCellsPhysical(const std::string& htmlCode) {
  if (htmlCode.empty()) return 0;
  std::string lower = htmlCode;
  for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  int count = 0;
  for (const char* tag : {"<td", "<th"}) {
    size_t pos = 0;
    while ((pos = lower.find(tag, pos)) != std::string::npos) {
      ++count;
      pos += 3;
    }
  }
  return count;
}

int countBlankCellsHtml(const std::string& htmlCode) {
  if (htmlCode.empty()) return 0;
  std::string lower = htmlCode;
  for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  int blanks = 0;
  size_t pos = 0;
  while (pos < lower.size()) {
    size_t td = lower.find("<td", pos);
    size_t th = lower.find("<th", pos);
    size_t start = std::min(td, th);
    if (start == std::string::npos) break;
    const bool isTd = (start == td);
    size_t openEnd = lower.find('>', start);
    if (openEnd == std::string::npos) break;
    const char* closeTag = isTd ? "</td>" : "</th>";
    size_t closePos = lower.find(closeTag, openEnd + 1);
    if (closePos == std::string::npos) break;
    std::string inner = stripInlineStyleTags(htmlCode.substr(openEnd + 1, closePos - openEnd - 1));
    if (trimSpaces(unescapeHtml(inner)).empty()) ++blanks;
    pos = closePos + 5;
  }
  return blanks;
}

double medianVec(std::vector<double> vals) {
  if (vals.empty()) return 0.0;
  std::sort(vals.begin(), vals.end());
  const size_t n = vals.size();
  if (n % 2 == 1) return vals[n / 2];
  return 0.5 * (vals[n / 2 - 1] + vals[n / 2]);
}

}  // namespace

// ---------------------------------------------------------------------------
// Public API implementations
// ---------------------------------------------------------------------------

std::string escapeHtml(const std::string& input) {
  std::string out;
  out.reserve(input.size());
  for (char c : input) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&#x27;"; break;
      default: out.push_back(c); break;
    }
  }
  return out;
}

std::string unescapeHtml(const std::string& input) {
  std::string out;
  out.reserve(input.size());
  for (size_t i = 0; i < input.size(); ++i) {
    if (input[i] != '&') {
      out.push_back(input[i]);
      continue;
    }
    const size_t semi = input.find(';', i + 1);
    if (semi == std::string::npos || semi - i > 10) {
      out.push_back('&');
      continue;
    }
    const std::string ent = input.substr(i + 1, semi - i - 1);
    if (ent == "amp") {
      out.push_back('&');
      i = semi;
    } else if (ent == "lt") {
      out.push_back('<');
      i = semi;
    } else if (ent == "gt") {
      out.push_back('>');
      i = semi;
    } else if (ent == "quot") {
      out.push_back('"');
      i = semi;
    } else if (ent == "apos") {
      out.push_back('\'');
      i = semi;
    } else if (ent == "nbsp") {
      out.push_back(' ');
      i = semi;
    } else if (ent == "shy") {
      appendUtf8(out, 0x00AD);
      i = semi;
    } else if (!ent.empty() && ent[0] == '#') {
      char* endPtr = nullptr;
      unsigned long val = 0;
      if (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X')) {
        val = std::strtoul(ent.c_str() + 2, &endPtr, 16);
      } else {
        val = std::strtoul(ent.c_str() + 1, &endPtr, 10);
      }
      if (endPtr && *endPtr == '\0' && val > 0 && val <= 0x10FFFF) {
        appendUtf8(out, static_cast<uint32_t>(val));
        i = semi;
      } else {
        out.push_back('&');
      }
    } else {
      out.push_back('&');
    }
  }
  return out;
}

std::string stripInlineStyleTags(const std::string& input) {
  if (input.find('<') == std::string::npos) return input;
  auto chunks = splitCellMarkup(input);
  std::string out;
  out.reserve(input.size());
  for (size_t i = 0; i < chunks.size(); ++i) {
    if (i % 2 == 1 && isCellStyleTag(chunks[i])) continue;
    out += chunks[i];
  }
  return out;
}

std::string joinCellLines(const std::vector<std::string>& lines) {
  std::vector<std::string> rows;
  rows.reserve(lines.size());
  for (const auto& l : lines) {
    if (!l.empty()) rows.push_back(l);
  }
  if (rows.empty()) return "";
  if (rows.size() == 1) return rows[0];

  std::vector<std::string> output;
  std::string context, previous;
  int lastText = -1;

  for (const std::string& line : rows) {
    auto chunks = splitCellMarkup(line);
    std::vector<std::string> runs = {""};
    int lastIndex = -1;
    for (size_t idx = 0; idx < chunks.size(); ++idx) {
      if (idx % 2 == 1) {
        if (!isCellStyleTag(chunks[idx])) {
          runs.push_back("");
          lastIndex = -1;
        }
      } else if (!chunks[idx].empty()) {
        runs.back() += unescapeHtml(chunks[idx]);
        lastIndex = static_cast<int>(idx);
      }
    }

    if (!context.empty() && !runs[0].empty()) {
      auto [processed, separator] = cellLineBoundary(context, previous, runs[0]);
      if (processed != context && lastText >= 0) {
        std::string& raw = output[static_cast<size_t>(lastText)];
        if (endsWithSoftHyphen(raw)) {
          raw.resize(raw.size() - 2);
        } else if (!raw.empty() && raw.back() == ';') {
          const size_t amp = raw.rfind('&');
          if (amp != std::string::npos && unescapeHtml(raw.substr(amp)) == "\xC2\xAD") {
            raw.resize(amp);
          }
        }
      }
      if (!separator.empty()) output.push_back(separator);
      context = processed + separator;
    }

    if (lastIndex >= 0) lastText = static_cast<int>(output.size()) + lastIndex;
    for (auto& ch : chunks) output.push_back(std::move(ch));

    if (runs.size() > 1) {
      context = runs.back();
      previous = runs.back();
    } else if (!runs[0].empty()) {
      context += runs[0];
      previous = runs[0];
    }
  }

  std::string result;
  for (const auto& s : output) result += s;
  return result;
}

// Mirrors mineru/model/table/rec/slanet_plus/matcher_utils.py:compute_iou
double computeIouMatcher(const Rect4& rec1, const Rect4& rec2) {
  const double s1 = (rec1[2] - rec1[0]) * (rec1[3] - rec1[1]);
  const double s2 = (rec2[2] - rec2[0]) * (rec2[3] - rec2[1]);
  const double sumArea = s1 + s2;
  const double leftLine = std::max(rec1[1], rec2[1]);
  const double rightLine = std::min(rec1[3], rec2[3]);
  const double topLine = std::max(rec1[0], rec2[0]);
  const double bottomLine = std::min(rec1[2], rec2[2]);
  if (leftLine >= rightLine || topLine >= bottomLine) return 0.0;
  const double inter = (rightLine - leftLine) * (bottomLine - topLine);
  const double uni = sumArea - inter;
  if (uni == 0.0) return 0.0;
  return inter / uni;
}

double boxDistance(const Rect4& box1, const Rect4& box2) {
  const double dis = std::abs(box2[0] - box1[0]) + std::abs(box2[1] - box1[1]) +
                     std::abs(box2[2] - box1[2]) + std::abs(box2[3] - box1[3]);
  const double dis2 = std::abs(box2[0] - box1[0]) + std::abs(box2[1] - box1[1]);
  const double dis3 = std::abs(box2[2] - box1[2]) + std::abs(box2[3] - box1[3]);
  return dis + std::min(dis2, dis3);
}

// Mirrors utils_table_recover.py:calculate_iou
double calculateIou(const Rect4& box1, const Rect4& box2) {
  if (box1[2] < box2[0] || box1[0] > box2[2] || box1[3] < box2[1] || box1[1] > box2[3])
    return 0.0;
  const double ix1 = std::max(box1[0], box2[0]);
  const double iy1 = std::max(box1[1], box2[1]);
  const double ix2 = std::min(box1[2], box2[2]);
  const double iy2 = std::min(box1[3], box2[3]);
  const double iArea = std::max(0.0, ix2 - ix1) * std::max(0.0, iy2 - iy1);
  const double b1Area = (box1[2] - box1[0]) * (box1[3] - box1[1]);
  const double b2Area = (box2[2] - box2[0]) * (box2[3] - box2[1]);
  const double uArea = b1Area + b2Area - iArea;
  if (uArea == 0.0) return 1.0;
  return iArea / uArea;
}

int isBoxContained(const Rect4& box1, const Rect4& box2, double threshold) {
  if (box1[2] < box2[0] || box1[0] > box2[2] || box1[3] < box2[1] || box1[1] > box2[3]) return 0;
  const double b1Area = (box1[2] - box1[0]) * (box1[3] - box1[1]);
  const double b2Area = (box2[2] - box2[0]) * (box2[3] - box2[1]);
  const double ix1 = std::max(box1[0], box2[0]);
  const double iy1 = std::max(box1[1], box2[1]);
  const double ix2 = std::min(box1[2], box2[2]);
  const double iy2 = std::min(box1[3], box2[3]);
  const double inter = std::max(0.0, ix2 - ix1) * std::max(0.0, iy2 - iy1);
  const double r1 = b1Area > 0.0 ? (b1Area - inter) / b1Area : 0.0;
  const double r2 = b2Area > 0.0 ? (b2Area - inter) / b2Area : 0.0;
  if (r1 < threshold) return 1;
  if (r2 < threshold) return 2;
  return 0;
}

int isSingleAxisContained(const Rect4& box1, const Rect4& box2, bool axisX, double threshold) {
  double b1Span, b2Span, iSpan;
  if (axisX) {
    b1Span = box1[2] - box1[0];
    b2Span = box2[2] - box2[0];
    iSpan = std::min(box1[2], box2[2]) - std::max(box1[0], box2[0]);
  } else {
    b1Span = box1[3] - box1[1];
    b2Span = box2[3] - box2[1];
    iSpan = std::min(box1[3], box2[3]) - std::max(box1[1], box2[1]);
  }
  const double r1 = b1Span > 0.0 ? (b1Span - iSpan) / b1Span : 0.0;
  const double r2 = b2Span > 0.0 ? (b2Span - iSpan) / b2Span : 0.0;
  if (r1 < threshold) return 1;
  if (r2 < threshold) return 2;
  return 0;
}

// Mirrors utils_table_recover.py:sorted_ocr_boxes
std::vector<int> sortedOcrBoxes(const std::vector<Rect4>& dtBoxes, double threshold) {
  const int n = static_cast<int>(dtBoxes.size());
  if (n <= 0) return {};
  std::vector<int> indices((size_t)n);
  std::iota(indices.begin(), indices.end(), 0);
  std::stable_sort(indices.begin(), indices.end(), [&](int a, int b) {
    if (dtBoxes[(size_t)a][1] != dtBoxes[(size_t)b][1])
      return dtBoxes[(size_t)a][1] < dtBoxes[(size_t)b][1];
    return dtBoxes[(size_t)a][0] < dtBoxes[(size_t)b][0];
  });
  std::vector<Rect4> boxes((size_t)n);
  for (int i = 0; i < n; ++i) boxes[(size_t)i] = dtBoxes[(size_t)indices[(size_t)i]];

  // Exact MinerU behavior: y-diff tolerance is 20 px.
  constexpr double kYThresh = 20.0;
  for (int i = 0; i < n - 1; ++i) {
    for (int j = i; j >= 0; --j) {
      const int cIdx = isSingleAxisContained(boxes[(size_t)j], boxes[(size_t)j + 1], false,
                                             threshold);
      if (cIdx != 0 && boxes[(size_t)j + 1][0] < boxes[(size_t)j][0] &&
          std::abs(boxes[(size_t)j][1] - boxes[(size_t)j + 1][1]) < kYThresh) {
        std::swap(boxes[(size_t)j], boxes[(size_t)j + 1]);
        std::swap(indices[(size_t)j], indices[(size_t)j + 1]);
      } else {
        break;
      }
    }
  }
  return indices;
}

// Mirrors utils_table_recover.py:gather_ocr_list_by_row
std::vector<OcrFragment> gatherOcrListByRow(std::vector<OcrFragment> ocrList, double threshold,
                                            bool spaceBetweenFragments) {
  constexpr double kSpaceThresh = 10.0;
  std::vector<char> alive(ocrList.size(), 1);
  for (size_t i = 0; i < ocrList.size(); ++i) {
    if (!alive[i]) continue;
    for (size_t j = i + 1; j < ocrList.size(); ++j) {
      if (!alive[j]) continue;
      auto& cur = ocrList[i];
      const auto& nxt = ocrList[j];
      if (isSingleAxisContained(cur.box, nxt.box, false, threshold) != 0) {
        std::string blankStr;
        if (spaceBetweenFragments) {
          const bool curEndsSpace =
              !cur.text.empty() && std::isspace(static_cast<unsigned char>(cur.text.back()));
          const bool nxtStartsSpace =
              !nxt.text.empty() && std::isspace(static_cast<unsigned char>(nxt.text.front()));
          blankStr = (curEndsSpace || nxtStartsSpace) ? "" : " ";
        } else {
          const double dis = std::max(nxt.box[0] - cur.box[2], 0.0);
          const int spaces = static_cast<int>(dis / kSpaceThresh);
          if (spaces > 0) blankStr.assign(static_cast<size_t>(spaces), ' ');
        }
        cur.text += blankStr + nxt.text;
        cur.box[0] = std::min(cur.box[0], nxt.box[0]);
        cur.box[1] = std::min(cur.box[1], nxt.box[1]);
        cur.box[2] = std::max(cur.box[2], nxt.box[2]);
        cur.box[3] = std::max(cur.box[3], nxt.box[3]);
        alive[j] = 0;
      }
    }
  }
  std::vector<OcrFragment> out;
  for (size_t i = 0; i < ocrList.size(); ++i) {
    if (alive[i]) out.push_back(std::move(ocrList[i]));
  }
  return out;
}

// ---------------------------------------------------------------------------
// SLANet_plus / PaddleTable (slanet_plus/main.py & matcher.py)
// ---------------------------------------------------------------------------
std::vector<OcrItem> buildOcrItems(const std::vector<OcrBox>& ocrBoxes, int imgH, int imgW) {
  std::vector<OcrItem> items;
  items.reserve(ocrBoxes.size());
  for (const auto& ob : ocrBoxes) {
    OcrItem item;
    double minX = ob.rect.x1, maxX = ob.rect.x2, minY = ob.rect.y1, maxY = ob.rect.y2;
    if (ob.poly.size() >= 4) {
      minX = maxX = static_cast<double>(ob.poly[0].x);
      minY = maxY = static_cast<double>(ob.poly[0].y);
      for (size_t k = 0; k < 4; ++k) {
        const double px = static_cast<double>(ob.poly[k].x);
        const double py = static_cast<double>(ob.poly[k].y);
        item.quad[k] = {px, py};
        minX = std::min(minX, px);
        maxX = std::max(maxX, px);
        minY = std::min(minY, py);
        maxY = std::max(maxY, py);
      }
    } else {
      item.quad = rectToQuad({minX, minY, maxX, maxY});
    }
    // Mirrors PaddleTable.get_boxes_recs: +-1 px expansion clamped to image bounds.
    item.rect = {std::max(0.0, minX - 1.0), std::max(0.0, minY - 1.0),
                 std::min(static_cast<double>(imgW), maxX + 1.0),
                 std::min(static_cast<double>(imgH), maxY + 1.0)};
    item.text = escapeHtml(ob.text);
    item.score = ob.score;
    items.push_back(std::move(item));
  }
  return items;
}

void adaptSlanetPlus(int imgH, int imgW, std::vector<std::array<double, 8>>& cellBboxes) {
  if (imgH <= 0 || imgW <= 0) return;
  constexpr double kResized = 488.0;
  const double ratio = std::min(kResized / imgH, kResized / imgW);
  const double wRatio = kResized / (imgW * ratio);
  const double hRatio = kResized / (imgH * ratio);
  for (auto& b : cellBboxes) {
    for (int k = 0; k < 4; ++k) {
      b[(size_t)(2 * k)] *= wRatio;
      b[(size_t)(2 * k + 1)] *= hRatio;
    }
  }
}

// Mirrors TableMatch.decode_logic_points in slanet_plus/matcher.py.
std::vector<LogicPoint> decodeLogicPoints(const std::vector<std::string>& predStructures) {
  std::vector<LogicPoint> logicPoints;
  int currentRow = 0;
  int currentCol = 0;
  std::set<std::pair<int, int>> occupied;

  auto isOccupied = [&](int r, int c) { return occupied.count({r, c}) > 0; };
  auto markOccupied = [&](int r, int c, int rs, int cs) {
    for (int rr = r; rr < r + rs; ++rr)
      for (int cc = c; cc < c + cs; ++cc) occupied.insert({rr, cc});
  };

  for (size_t i = 0; i < predStructures.size(); ++i) {
    const std::string& token = predStructures[i];
    if (token == "<tr>") {
      currentCol = 0;
    } else if (token == "</tr>") {
      ++currentRow;
    } else if (token.rfind("<td", 0) == 0) {
      int colspan = 1;
      int rowspan = 1;
      size_t j = i;
      if (token != "<td></td>") {
        ++j;
        while (j < predStructures.size() && predStructures[j].rfind(">", 0) != 0) {
          const std::string& attr = predStructures[j];
          auto parseAttr = [&](const char* key) -> int {
            size_t p = attr.find(key);
            if (p == std::string::npos) return -1;
            p += std::strlen(key);
            while (p < attr.size() && (attr[p] == '"' || attr[p] == '\'')) ++p;
            return std::atoi(attr.c_str() + p);
          };
          int cs = parseAttr("colspan=");
          int rs = parseAttr("rowspan=");
          if (cs > 0) colspan = cs;
          if (rs > 0) rowspan = rs;
          ++j;
        }
      }
      i = j;
      while (isOccupied(currentRow, currentCol)) ++currentCol;
      LogicPoint lp{currentRow, currentRow + rowspan - 1, currentCol, currentCol + colspan - 1};
      logicPoints.push_back(lp);
      markOccupied(lp.rowStart, lp.colStart, rowspan, colspan);
      currentCol += colspan;
    }
  }
  return logicPoints;
}

PaddleTableOutput runPaddleTableMatch(const std::vector<std::string>& predStructures,
                                      const std::vector<std::array<double, 8>>& cellBboxes8,
                                      const std::vector<OcrItem>& ocrItems,
                                      bool filterOcrResult) {
  PaddleTableOutput out;
  out.logicPoints = decodeLogicPoints(predStructures);

  // Normalize 8-point cell bboxes to [x0, y0, x1, y1].
  std::vector<Rect4> cellRects;
  cellRects.reserve(cellBboxes8.size());
  double minCellY = std::numeric_limits<double>::infinity();
  for (const auto& b : cellBboxes8) {
    const double x0 = std::min({b[0], b[2], b[4], b[6]});
    const double y0 = std::min({b[1], b[3], b[5], b[7]});
    const double x1 = std::max({b[0], b[2], b[4], b[6]});
    const double y1 = std::max({b[1], b[3], b[5], b[7]});
    cellRects.push_back({x0, y0, x1, y1});
    minCellY = std::min(minCellY, y0);
  }

  // _filter_ocr_result
  std::vector<OcrItem> filtered;
  if (filterOcrResult && !cellRects.empty()) {
    for (const auto& it : ocrItems) {
      if (std::max(it.rect[1], it.rect[3]) < minCellY) continue;
      filtered.push_back(it);
    }
  } else {
    filtered = ocrItems;
  }

  // match_result: select best cell minimizing (1 - IoU, distance)
  constexpr double kMinIou = 1e-8;
  std::map<int, std::vector<int>> matched;
  if (!filtered.empty() && !cellRects.empty()) {
    for (size_t oi = 0; oi < filtered.size(); ++oi) {
      const Rect4& dt = filtered[oi].rect;
      double bestInvIou = 2.0;
      double bestDist = std::numeric_limits<double>::infinity();
      int bestCell = -1;
      for (size_t ci = 0; ci < cellRects.size(); ++ci) {
        const double invIou = 1.0 - computeIouMatcher(dt, cellRects[ci]);
        const double dist = boxDistance(dt, cellRects[ci]);
        if (invIou < bestInvIou || (invIou == bestInvIou && dist < bestDist)) {
          bestInvIou = invIou;
          bestDist = dist;
          bestCell = static_cast<int>(ci);
        }
      }
      if (bestCell >= 0 && bestInvIou < 1.0 - kMinIou) {
        matched[bestCell].push_back(static_cast<int>(oi));
      }
    }
  }

  // _cell_content
  auto buildCellContent = [&](const std::vector<int>& indices) -> std::string {
    if (indices.empty()) return "";
    if (indices.size() == 1) return filtered[(size_t)indices[0]].text;
    std::vector<Rect4> subBoxes;
    subBoxes.reserve(indices.size());
    for (int idx : indices) subBoxes.push_back(filtered[(size_t)idx].rect);
    const std::vector<int> order = sortedOcrBoxes(subBoxes, 0.3);
    std::vector<OcrFragment> fragments;
    fragments.reserve(order.size());
    for (int offset : order) {
      const auto& item = filtered[(size_t)indices[(size_t)offset]];
      if (!item.text.empty()) fragments.push_back({item.rect, item.text});
    }
    const bool boldCell = !fragments.empty() && fragments[0].text == "<b>";
    std::vector<OcrFragment> cleanFrags;
    cleanFrags.reserve(fragments.size());
    for (auto& f : fragments) {
      if (f.text != "<b>" && f.text != "</b>") cleanFrags.push_back(std::move(f));
    }
    const auto rows = gatherOcrListByRow(std::move(cleanFrags), 0.3, true);
    std::vector<std::string> lineTexts;
    lineTexts.reserve(rows.size());
    for (const auto& r : rows) lineTexts.push_back(r.text);
    const std::string content = joinCellLines(lineTexts);
    return boldCell ? ("<b>" + content + "</b>") : content;
  };

  // get_pred_html
  static const std::unordered_set<std::string> kFilterElements = {"<thead>", "</thead>", "<tbody>",
                                                                  "</tbody>"};
  std::string htmlOut;
  int tdIndex = 0;
  for (const std::string& tag : predStructures) {
    if (kFilterElements.count(tag) > 0) continue;
    if (tag.find("</td>") == std::string::npos) {
      htmlOut += tag;
      continue;
    }
    if (tag == "<td></td>") htmlOut += "<td>";
    auto it = matched.find(tdIndex);
    if (it != matched.end()) htmlOut += buildCellContent(it->second);
    if (tag == "<td></td>")
      htmlOut += "</td>";
    else
      htmlOut += tag;
    ++tdIndex;
  }
  out.predHtml = std::move(htmlOut);

  // Filter placeholder all-zero bboxes.
  for (const auto& r : cellRects) {
    if (r[0] == 0.0 && r[1] == 0.0 && r[2] == 0.0 && r[3] == 0.0) continue;
    out.cellBboxes.push_back(r);
  }
  return out;
}

// ---------------------------------------------------------------------------
// Wired table recovery (unet_table/table_recover.py & utils_table_recover.py)
// ---------------------------------------------------------------------------
std::vector<Poly4x2> extractWiredCellPolygons(const cv::Mat& bgr, bool colorRules,
                                              GridSensitivity sensitivity) {
  if (bgr.empty() || bgr.rows < 20 || bgr.cols < 20) return {};
  const int h = bgr.rows, w = bgr.cols;

  auto tryTier = [&](wired_detail::MaskTier tier) -> std::vector<Poly4x2> {
    cv::Mat hMask, vMask;
    wired_detail::extractGridLineMasksAdaptive(bgr, &hMask, &vMask, colorRules, tier, nullptr);
    std::vector<int> rowProj((size_t)h, 0), colProj((size_t)w, 0);
    for (int y = 0; y < h; ++y) rowProj[(size_t)y] = cv::countNonZero(hMask.row(y));
    for (int x = 0; x < w; ++x) colProj[(size_t)x] = cv::countNonZero(vMask.col(x));

    int yFirst = -1, yLast = -1, xFirst = -1, xLast = -1;
    for (int y = 0; y < h; ++y) {
      if (rowProj[(size_t)y] >= w / 4) {
        if (yFirst < 0) yFirst = y;
        yLast = y;
      }
    }
    for (int x = 0; x < w; ++x) {
      if (colProj[(size_t)x] >= h / 4) {
        if (xFirst < 0) xFirst = x;
        xLast = x;
      }
    }
    if (yFirst < 0 || xFirst < 0) return {};

    const int effW = xLast - xFirst + 1;
    const int effH = yLast - yFirst + 1;
    const int rowThresh = std::max(3, static_cast<int>(effW * 0.30));
    const int colThresh = std::max(3, static_cast<int>(effH * 0.30));
    std::vector<char> rowKeep((size_t)h, 0), colKeep((size_t)w, 0);
    for (int y = yFirst; y <= yLast; ++y) rowKeep[(size_t)y] = rowProj[(size_t)y] >= rowThresh;
    for (int x = xFirst; x <= xLast; ++x) colKeep[(size_t)x] = colProj[(size_t)x] >= colThresh;

    const std::vector<int> xs = wired_detail::clusterProjectionPeaks(colProj, colKeep, 8);
    if (xs.size() < 3) return {};

    // A merged cell (e.g. a person's gender/age spanning several stacked award rows)
    // leaves a horizontal rule only inside the award column, so the full-width projection
    // drops it and those sub-rows collapse into one. Add every row that spans most of a
    // single column band as a boundary candidate; the DSU below keeps it where the line
    // exists and merges across it where it does not.
    std::vector<int> rowProjForCluster = rowProj;
    std::vector<char> rowKeepAll = rowKeep;
    std::vector<int> bandCount((size_t)h, 0);
    for (size_t ci = 0; ci + 1 < xs.size(); ++ci) {
      const int x0 = xs[ci], x1 = xs[ci + 1];
      const int bandW = x1 - x0;
      if (bandW < 24) continue;
      // A real partial rule spans the whole band; character strokes do not.
      const int need = static_cast<int>(bandW * 0.9);
      for (int y = yFirst; y <= yLast; ++y) {
        const uchar* p = hMask.ptr<uchar>(y);
        int count = 0;
        for (int x = x0; x < x1; ++x) count += p[x] ? 1 : 0;
        bandCount[(size_t)y] = count;
      }
      // Tolerate 1-2 px of anti-aliasing/slant by looking at adjacent rows.
      for (int y = yFirst; y <= yLast; ++y) {
        const int best = std::max({bandCount[(size_t)y],
                                   y > yFirst ? bandCount[(size_t)y - 1] : 0,
                                   y < yLast ? bandCount[(size_t)y + 1] : 0});
        if (best >= need) {
          rowKeepAll[(size_t)y] = 1;
          if (rowProjForCluster[(size_t)y] < 1) rowProjForCluster[(size_t)y] = 1;
        }
      }
    }
    std::vector<int> ys = wired_detail::clusterProjectionPeaks(rowProjForCluster, rowKeepAll, 6);
    if (ys.size() < 3) return {};
    // The bottom rule can sit on the image edge and be missed by line extraction,
    // dropping the last row. Extend to the image edge when the last line is within one
    // row pitch of it; an empty margin row is later trimmed as a noise edge.
    {
      std::vector<int> gaps;
      for (size_t i = 1; i < ys.size(); ++i) gaps.push_back(ys[i] - ys[i - 1]);
      std::sort(gaps.begin(), gaps.end());
      const int medGap = gaps.empty() ? 0 : gaps[gaps.size() / 2];
      if (ys.back() < h - 1 && h - 1 - ys.back() <= std::max(8, medGap)) ys.push_back(h - 1);
    }

    const int R = static_cast<int>(ys.size()) - 1;
    const int C = static_cast<int>(xs.size()) - 1;
    cv::Mat gray;
    cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
    wired_detail::Dsu dsu(R * C);
    constexpr double kMergeEdgeThresh = 0.45;
    constexpr int kEdgeGrad = 22;
    for (int r = 0; r < R; ++r) {
      for (int c = 0; c < C; ++c) {
        if (c + 1 < C) {
          const double cov = wired_detail::borderCoverage(
              vMask, gray, true, xs[(size_t)c + 1], ys[(size_t)r],
              ys[(size_t)r + 1] - ys[(size_t)r], kEdgeGrad);
          if (cov < kMergeEdgeThresh) dsu.unite(r * C + c, r * C + (c + 1));
        }
        if (r + 1 < R) {
          // Use the actual rule segment instead of raw mask coverage: a text line or
          // watermark crossing a wide column can look like a border to borderCoverage
          // and wrongly split a merged cell. A real rule spans most of the band.
          const int y = ys[(size_t)r + 1];
          const int x0 = xs[(size_t)c], x1 = xs[(size_t)c + 1];
          const int need = std::max(3, static_cast<int>((x1 - x0) * 0.6));
          bool line = false;
          for (int yy = std::max(0, y - 1); yy <= std::min(h - 1, y + 1) && !line; ++yy) {
            const uchar* p = hMask.ptr<uchar>(yy);
            int count = 0;
            for (int x = x0; x < x1; ++x) count += p[x] ? 1 : 0;
            line = count >= need;
          }
          if (!line) dsu.unite(r * C + c, (r + 1) * C + c);
        }
      }
    }

    std::vector<wired_detail::CellRegion> regs((size_t)(R * C));
    std::vector<char> hasReg((size_t)(R * C), 0);
    for (int r = 0; r < R; ++r) {
      for (int c = 0; c < C; ++c) {
        const int root = dsu.find(r * C + c);
        auto& rg = regs[(size_t)root];
        if (!hasReg[(size_t)root]) {
          rg = {r, c, r, c, 1};
          hasReg[(size_t)root] = 1;
        } else {
          rg.r0 = std::min(rg.r0, r);
          rg.c0 = std::min(rg.c0, c);
          rg.r1 = std::max(rg.r1, r);
          rg.c1 = std::max(rg.c1, c);
          ++rg.count;
        }
      }
    }

    // Collect valid rectangular regions in top-to-bottom, left-to-right order,
    // formatted as CCW 4-point polygons [TL, BL, BR, TR] expected by TableRecover.
    std::vector<wired_detail::CellRegion> valid;
    for (int i = 0; i < R * C; ++i) {
      if (!hasReg[(size_t)i]) continue;
      const auto& rg = regs[(size_t)i];
      if (rg.count != (rg.r1 - rg.r0 + 1) * (rg.c1 - rg.c0 + 1)) return {};
      valid.push_back(rg);
    }
    std::sort(valid.begin(), valid.end(), [](const wired_detail::CellRegion& a,
                                             const wired_detail::CellRegion& b) {
      if (a.r0 != b.r0) return a.r0 < b.r0;
      return a.c0 < b.c0;
    });

    std::vector<Poly4x2> polys;
    polys.reserve(valid.size());
    for (const auto& rg : valid) {
      const double x0 = static_cast<double>(xs[(size_t)rg.c0]);
      const double y0 = static_cast<double>(ys[(size_t)rg.r0]);
      const double x1 = static_cast<double>(xs[(size_t)rg.c1 + 1]);
      const double y1 = static_cast<double>(ys[(size_t)rg.r1 + 1]);
      // CCW: [0]=TL, [1]=BL, [2]=BR, [3]=TR
      polys.push_back({{{x0, y0}, {x0, y1}, {x1, y1}, {x1, y0}}});
    }
    return polys;
  };

  if (sensitivity == GridSensitivity::Standard) return tryTier(wired_detail::MaskTier::Standard);
  if (sensitivity == GridSensitivity::Adaptive) return tryTier(wired_detail::MaskTier::Adaptive);
  if (sensitivity == GridSensitivity::High) return tryTier(wired_detail::MaskTier::High);

  auto p = tryTier(wired_detail::MaskTier::Standard);
  if (p.size() >= 4) return p;
  p = tryTier(wired_detail::MaskTier::Adaptive);
  if (p.size() >= 4) return p;
  return tryTier(wired_detail::MaskTier::High);
}

// Mirrors mineru/model/table/rec/unet_table/table_recover.py:TableRecover.__call__
std::vector<LogicPoint> recoverTableLogicPoints(const std::vector<Poly4x2>& ccwPolygons,
                                                double rowsThresh, double colThresh) {
  const size_t n = ccwPolygons.size();
  if (n == 0) return {};

  auto computeL2 = [](const std::array<double, 2>& a, const std::array<double, 2>& b) {
    const double dx = b[0] - a[0];
    const double dy = b[1] - a[1];
    return std::sqrt(dx * dx + dy * dy);
  };

  // 1. get_rows
  std::map<int, std::vector<int>> rows;
  if (n == 1) {
    rows[0] = {0};
  } else {
    std::vector<size_t> splitIdxs;
    for (size_t i = 0; i + 1 < n; ++i) {
      if (std::abs(ccwPolygons[i + 1][0][1] - ccwPolygons[i][0][1]) > rowsThresh) {
        splitIdxs.push_back(i);
      }
    }
    if (splitIdxs.empty()) {
      for (size_t i = 0; i < n; ++i) rows[0].push_back(static_cast<int>(i));
    } else {
      if (splitIdxs.back() != n - 1) splitIdxs.push_back(n - 1);
      size_t startIdx = 0;
      for (size_t r = 0; r < splitIdxs.size(); ++r) {
        if (r != 0) startIdx = splitIdxs[r - 1] + 1;
        auto& vec = rows[static_cast<int>(r)];
        for (size_t idx = startIdx; idx <= splitIdxs[r]; ++idx) {
          vec.push_back(static_cast<int>(idx));
        }
      }
    }
  }

  // 2. get_benchmark_cols
  const std::vector<int>* longestRow = &rows.begin()->second;
  for (const auto& kv : rows) {
    if (kv.second.size() > longestRow->size()) longestRow = &kv.second;
  }
  std::vector<double> longestXStart;
  longestXStart.reserve(longestRow->size());
  for (int idx : *longestRow) longestXStart.push_back(ccwPolygons[(size_t)idx][0][0]);
  double minX = longestXStart.front();
  double maxX = ccwPolygons[(size_t)longestRow->back()][2][0];

  auto updateLongestCol = [&](double curV, bool insertLast) {
    for (size_t i = 0; i < longestXStart.size(); ++i) {
      const double v = longestXStart[i];
      if (curV - colThresh <= v && v <= curV + colThresh) break;
      if (curV < minX) {
        longestXStart.insert(longestXStart.begin(), curV);
        minX = curV;
        break;
      }
      if (curV > maxX) {
        if (insertLast) longestXStart.push_back(curV);
        maxX = curV;
        break;
      }
      if (curV < v) {
        longestXStart.insert(longestXStart.begin() + static_cast<std::ptrdiff_t>(i), curV);
        break;
      }
    }
  };

  for (const auto& kv : rows) {
    for (int idx : kv.second) {
      updateLongestCol(ccwPolygons[(size_t)idx][0][0], true);
      updateLongestCol(ccwPolygons[(size_t)idx][2][0], false);
    }
  }

  const int colNums = static_cast<int>(longestXStart.size());
  std::vector<double> eachColWidths;
  eachColWidths.reserve((size_t)colNums);
  for (int i = 0; i + 1 < colNums; ++i)
    eachColWidths.push_back(longestXStart[(size_t)i + 1] - longestXStart[(size_t)i]);
  eachColWidths.push_back(maxX - longestXStart.back());

  // 3. get_benchmark_rows
  std::vector<double> benchmarkY;
  benchmarkY.reserve(rows.size());
  for (const auto& kv : rows) benchmarkY.push_back(ccwPolygons[(size_t)kv.second.front()][0][1]);
  const int rowNums = static_cast<int>(benchmarkY.size());
  std::vector<double> eachRowHeights;
  eachRowHeights.reserve((size_t)rowNums);
  for (int i = 0; i + 1 < rowNums; ++i)
    eachRowHeights.push_back(benchmarkY[(size_t)i + 1] - benchmarkY[(size_t)i]);
  double maxLastH = 0.0;
  for (int idx : rows.rbegin()->second) {
    maxLastH = std::max(maxLastH, computeL2(ccwPolygons[(size_t)idx][1],
                                            ccwPolygons[(size_t)idx][0]));
  }
  eachRowHeights.push_back(maxLastH);

  // 4. get_merge_cells
  constexpr double kMergeThresh = 10.0;
  std::vector<LogicPoint> out(n);
  for (const auto& kv : rows) {
    const int curRow = kv.first;
    int colSumSoFar = 0;
    for (int oneCol : kv.second) {
      const auto& box = ccwPolygons[(size_t)oneCol];
      const double boxWidth = computeL2(box[3], box[0]);
      int locColIdx = 0;
      double bestDiff = std::abs(longestXStart[0] - box[0][0]);
      for (int c = 1; c < colNums; ++c) {
        double d = std::abs(longestXStart[(size_t)c] - box[0][0]);
        if (d < bestDiff) {
          bestDiff = d;
          locColIdx = c;
        }
      }
      const int colStart = std::min(colNums - 1, std::max(colSumSoFar, locColIdx));
      int colSpan = colNums - colStart;
      double colCum = 0.0;
      for (int i = colStart; i < colNums; ++i) {
        colCum += eachColWidths[(size_t)i];
        if (i == colStart && colCum > boxWidth) {
          colSpan = 1;
          break;
        } else if (std::abs(colCum - boxWidth) <= kMergeThresh) {
          colSpan = i + 1 - colStart;
          break;
        } else if (colCum > boxWidth) {
          const int chosen = (std::abs(colCum - boxWidth) <
                              std::abs(colCum - eachColWidths[(size_t)i] - boxWidth))
                                 ? i
                                 : (i - 1);
          colSpan = std::max(1, chosen + 1 - colStart);
          break;
        }
      }
      colSumSoFar += colSpan;
      const int colEnd = colStart + colSpan - 1;

      const double boxHeight = computeL2(box[1], box[0]);
      const int rowStart = curRow;
      int rowSpan = rowNums - rowStart;
      double rowCum = 0.0;
      for (int j = rowStart; j < rowNums; ++j) {
        rowCum += eachRowHeights[(size_t)j];
        if (j == rowStart && rowCum > boxHeight) {
          rowSpan = 1;
          break;
        } else if (std::abs(boxHeight - rowCum) <= kMergeThresh) {
          rowSpan = j + 1 - rowStart;
          break;
        } else if (rowCum > boxHeight) {
          const int chosen = (std::abs(rowCum - boxHeight) <
                              std::abs(rowCum - eachRowHeights[(size_t)j] - boxHeight))
                                 ? j
                                 : (j - 1);
          rowSpan = std::max(1, chosen + 1 - rowStart);
          break;
        }
      }
      const int rowEnd = rowStart + rowSpan - 1;
      out[(size_t)oneCol] = {rowStart, rowEnd, colStart, colEnd};
    }
  }
  return out;
}

// Mirrors utils_table_recover.py:match_ocr_cell
std::map<int, std::vector<OcrItem>> matchOcrCell(const std::vector<OcrItem>& dtRecBoxes,
                                                 const std::vector<Poly4x2>& cwPolygons) {
  std::map<int, std::vector<OcrItem>> matched;
  if (dtRecBoxes.empty() || cwPolygons.empty()) return matched;

  std::vector<Rect4> predBoxes;
  predBoxes.reserve(cwPolygons.size());
  for (const auto& p : cwPolygons) predBoxes.push_back(quadToRect02(p));

  const size_t nCells = predBoxes.size();
  for (const auto& gtBox : dtRecBoxes) {
    const Rect4 ocrBox = quadToRect02(gtBox.quad);
    const double ocrW = ocrBox[2] - ocrBox[0];
    const double ocrH = ocrBox[3] - ocrBox[1];
    const double ocrArea = ocrW * ocrH;

    std::vector<double> coverage(nCells, 0.0);
    std::vector<double> iou(nCells, 0.0);
    std::vector<double> interW(nCells, 0.0);
    std::vector<int> projectionIndices;
    std::vector<int> matchedIndices;

    for (size_t ci = 0; ci < nCells; ++ci) {
      const Rect4& pb = predBoxes[ci];
      const bool noInter =
          (ocrBox[2] < pb[0] || ocrBox[0] > pb[2] || ocrBox[3] < pb[1] || ocrBox[1] > pb[3]);
      if (noInter) continue;
      const double ix1 = std::max(ocrBox[0], pb[0]);
      const double iy1 = std::max(ocrBox[1], pb[1]);
      const double ix2 = std::min(ocrBox[2], pb[2]);
      const double iy2 = std::min(ocrBox[3], pb[3]);
      const double iw = std::max(0.0, ix2 - ix1);
      const double ih = std::max(0.0, iy2 - iy1);
      const double iArea = iw * ih;
      const double predArea = (pb[2] - pb[0]) * (pb[3] - pb[1]);
      const double uArea = ocrArea + predArea - iArea;

      interW[ci] = iw;
      const double outsideRatio = ocrArea > 0.0 ? (ocrArea - iArea) / ocrArea : 0.0;
      const bool contained = (outsideRatio < 0.6);
      iou[ci] = (uArea != 0.0) ? (iArea / uArea) : 1.0;
      coverage[ci] = ocrArea > 0.0 ? (iArea / ocrArea) : 0.0;
      if (contained || iou[ci] > 0.8) matchedIndices.push_back(static_cast<int>(ci));

      const double projYRatio = ocrH > 0.0 ? (ih / ocrH) : 0.0;
      if (projYRatio >= 0.6 && iw > 0.0) projectionIndices.push_back(static_cast<int>(ci));
    }

    if (projectionIndices.size() > 1) {
      const double minSegW = minProjectionSegmentWidth(gtBox.text, ocrBox);
      std::vector<int> filteredProj;
      for (int idx : projectionIndices) {
        if (interW[(size_t)idx] >= minSegW) filteredProj.push_back(idx);
      }
      auto splitRes = splitCrossCellOcrResult(gtBox, ocrBox, predBoxes, filteredProj);
      if (!splitRes.empty()) {
        for (auto& kv : splitRes) matched[kv.first].push_back(std::move(kv.second));
        continue;
      }
    }

    if (matchedIndices.empty()) continue;

    const int bestIdx = selectClearBestCell(matchedIndices, coverage, iou, ocrBox, predBoxes);
    if (bestIdx >= 0) {
      matched[bestIdx].push_back(gtBox);
      continue;
    }

    auto splitRes = splitCrossCellOcrResult(gtBox, ocrBox, predBoxes, matchedIndices);
    if (!splitRes.empty()) {
      for (auto& kv : splitRes) matched[kv.first].push_back(std::move(kv.second));
      continue;
    }
  }
  return matched;
}

void fillBlankRec(const cv::Mat& bgr, const std::vector<Poly4x2>& cwPolygons,
                  std::map<int, std::vector<OcrItem>>& cellBoxMap, const BlankCellRecFn& recFn) {
  if (!recFn || bgr.empty()) return;
  std::vector<cv::Mat> crops;
  std::vector<int> cellIndices;

  for (size_t i = 0; i < cwPolygons.size(); ++i) {
    auto it = cellBoxMap.find(static_cast<int>(i));
    if (it != cellBoxMap.end() && !it->second.empty()) continue;
    const auto& box = cwPolygons[i];
    const int x1 = static_cast<int>(box[0][0]) + 1;
    const int y1 = static_cast<int>(box[0][1]) + 1;
    const int x2 = static_cast<int>(box[2][0]) - 1;
    const int y2 = static_cast<int>(box[2][1]) - 1;
    if (x1 >= x2 || y1 >= y2 || x1 < 0 || y1 < 0 || x2 > bgr.cols || y2 > bgr.rows) continue;
    const double w = static_cast<double>(x2 - x1);
    const double h = static_cast<double>(y2 - y1);
    if (w / h > 20.0 || h / w > 20.0) continue;
    cv::Mat crop = bgr(cv::Rect(x1, y1, x2 - x1, y2 - y1));
    if (calculateContrastBgr(crop) <= 0.17) {
      OcrItem emptyItem;
      emptyItem.quad = box;
      emptyItem.rect = quadToRect02(box);
      emptyItem.score = 0.1;
      cellBoxMap[static_cast<int>(i)].push_back(std::move(emptyItem));
      continue;
    }
    crops.push_back(crop.clone());
    cellIndices.push_back(static_cast<int>(i));
  }

  if (crops.empty()) return;
  const auto recResults = recFn(crops);
  if (recResults.size() != crops.size()) return;
  for (size_t j = 0; j < cellIndices.size(); ++j) {
    const int ci = cellIndices[j];
    const auto& box = cwPolygons[(size_t)ci];
    OcrItem item;
    item.quad = box;
    item.rect = quadToRect02(box);
    if (shouldDropBlankCellRecResult(recResults[j].first, recResults[j].second)) {
      item.text.clear();
      item.score = 0.1;
    } else {
      item.text = escapeHtml(recResults[j].first);
      item.score = recResults[j].second;
    }
    cellBoxMap[ci].push_back(std::move(item));
  }
}

// Mirrors utils_table_recover.py:plot_html_table (with quoted attributes for HTML compatibility)
std::string plotHtmlTable(const std::vector<LogicPoint>& logicPoints,
                          const std::map<int, std::vector<std::string>>& cellTextMap,
                          const std::vector<Poly4x2>& cellPolygons) {
  if (logicPoints.empty()) return "<html><body><table></table></body></html>";

  int maxRow = 0, maxCol = 0;
  for (const auto& lp : logicPoints) {
    maxRow = std::max(maxRow, lp.rowEnd + 1);
    maxCol = std::max(maxCol, lp.colEnd + 1);
  }
  if (maxRow <= 0 || maxCol <= 0) return "<html><body><table></table></body></html>";

  struct GridSlot {
    int cellIdx = -1;
    int r0 = 0, r1 = 0, c0 = 0, c1 = 0;
  };
  std::vector<std::vector<GridSlot>> grid((size_t)maxRow, std::vector<GridSlot>((size_t)maxCol));
  for (size_t i = 0; i < logicPoints.size(); ++i) {
    const auto& lp = logicPoints[i];
    for (int r = std::max(0, lp.rowStart); r <= std::min(maxRow - 1, lp.rowEnd); ++r) {
      for (int c = std::max(0, lp.colStart); c <= std::min(maxCol - 1, lp.colEnd); ++c) {
        grid[(size_t)r][(size_t)c] = {static_cast<int>(i), lp.rowStart, lp.rowEnd, lp.colStart,
                                      lp.colEnd};
      }
    }
  }

  auto cellText = [&](int cellIdx) -> std::string {
    auto it = cellTextMap.find(cellIdx);
    if (it == cellTextMap.end()) return "";
    return joinCellLines(it->second);
  };
  auto cellHasText = [&](int cellIdx) -> bool { return !trimSpaces(cellText(cellIdx)).empty(); };

  auto estimateAxisSizes = [&](bool isCol, int axisCount) -> std::vector<double> {
    std::vector<double> sizes((size_t)axisCount, -1.0);
    if (cellPolygons.empty()) return sizes;
    std::vector<std::vector<double>> buckets((size_t)axisCount);
    for (size_t i = 0; i < logicPoints.size() && i < cellPolygons.size(); ++i) {
      const auto& poly = cellPolygons[i];
      const double x0 = std::min({poly[0][0], poly[1][0], poly[2][0], poly[3][0]});
      const double x1 = std::max({poly[0][0], poly[1][0], poly[2][0], poly[3][0]});
      const double y0 = std::min({poly[0][1], poly[1][1], poly[2][1], poly[3][1]});
      const double y1 = std::max({poly[0][1], poly[1][1], poly[2][1], poly[3][1]});
      const auto& lp = logicPoints[i];
      if (isCol) {
        const int span = std::max(lp.colEnd - lp.colStart + 1, 1);
        const double sz = std::max((x1 - x0) / span, 0.0);
        if (sz > 0.0) {
          for (int c = std::max(0, lp.colStart); c <= std::min(axisCount - 1, lp.colEnd); ++c)
            buckets[(size_t)c].push_back(sz);
        }
      } else {
        const int span = std::max(lp.rowEnd - lp.rowStart + 1, 1);
        const double sz = std::max((y1 - y0) / span, 0.0);
        if (sz > 0.0) {
          for (int r = std::max(0, lp.rowStart); r <= std::min(axisCount - 1, lp.rowEnd); ++r)
            buckets[(size_t)r].push_back(sz);
        }
      }
    }
    for (int i = 0; i < axisCount; ++i) {
      if (!buckets[(size_t)i].empty()) sizes[(size_t)i] = medianVec(buckets[(size_t)i]);
    }
    return sizes;
  };

  auto axisSizeAbnormal = [&](const std::vector<double>& axisSizes, int idx) -> bool {
    const double s = axisSizes[(size_t)idx];
    if (s <= 0.0) return false;
    std::vector<double> others;
    for (int i = 0; i < static_cast<int>(axisSizes.size()); ++i) {
      if (i != idx && axisSizes[(size_t)i] > 0.0) others.push_back(axisSizes[(size_t)i]);
    }
    if (others.empty()) return false;
    const double ref = medianVec(others);
    if (ref <= 0.0) return false;
    const double ratio = s / ref;
    return ratio < 0.35 || ratio > 2.5;
  };

  const std::vector<double> rowSizes = estimateAxisSizes(false, maxRow);
  const std::vector<double> colSizes = estimateAxisSizes(true, maxCol);

  auto isNoiseEdge = [&](bool isCol, int axisIdx, int r0, int r1, int c0, int c1) -> bool {
    int covered = 0;
    int total = 0;
    if (isCol) {
      total = r1 - r0 + 1;
      for (int r = r0; r <= r1; ++r) {
        const auto& sl = grid[(size_t)r][(size_t)axisIdx];
        if (sl.cellIdx >= 0) {
          ++covered;
          if (cellHasText(sl.cellIdx)) return false;
        }
      }
    } else {
      total = c1 - c0 + 1;
      for (int c = c0; c <= c1; ++c) {
        const auto& sl = grid[(size_t)axisIdx][(size_t)c];
        if (sl.cellIdx >= 0) {
          ++covered;
          if (cellHasText(sl.cellIdx)) return false;
        }
      }
    }
    if (covered == 0 || covered < total) return true;
    return axisSizeAbnormal(isCol ? colSizes : rowSizes, axisIdx);
  };

  int r0 = 0, r1 = maxRow - 1, c0 = 0, c1 = maxCol - 1;
  while (r0 <= r1 && isNoiseEdge(false, r0, r0, r1, c0, c1)) ++r0;
  while (r1 >= r0 && isNoiseEdge(false, r1, r0, r1, c0, c1)) --r1;
  while (c0 <= c1 && isNoiseEdge(true, c0, r0, r1, c0, c1)) ++c0;
  while (c1 >= c0 && isNoiseEdge(true, c1, r0, r1, c0, c1)) --c1;

  std::string html = "<html><body><table>";
  if (r0 > r1 || c0 > c1) return html + "</table></body></html>";

  for (int r = r0; r <= r1; ++r) {
    html += "<tr>";
    for (int c = c0; c <= c1; ++c) {
      const auto& sl = grid[(size_t)r][(size_t)c];
      if (sl.cellIdx < 0) {
        html += "<td></td>";
        continue;
      }
      const int clippedR0 = std::max(sl.r0, r0);
      const int clippedC0 = std::max(sl.c0, c0);
      if (r == clippedR0 && c == clippedC0) {
        const int rs = std::min(sl.r1, r1) - clippedR0 + 1;
        const int cs = std::min(sl.c1, c1) - clippedC0 + 1;
        html += "<td";
        if (rs > 1) html += " rowspan=\"" + std::to_string(rs) + "\"";
        if (cs > 1) html += " colspan=\"" + std::to_string(cs) + "\"";
        html += ">";
        html += cellText(sl.cellIdx);
        html += "</td>";
      }
    }
    html += "</tr>";
  }
  html += "</table></body></html>";
  return html;
}

WiredTableOutput runWiredTableRecognition(const cv::Mat& bgr,
                                          const std::vector<OcrItem>& ocrItems, bool colorRules,
                                          GridSensitivity sensitivity,
                                          const BlankCellRecFn& recFn) {
  WiredTableOutput out;
  std::vector<Poly4x2> polygons = extractWiredCellPolygons(bgr, colorRules, sensitivity);
  if (polygons.empty()) return out;

  out.logicPoints = recoverTableLogicPoints(polygons, 10.0, 15.0);
  if (out.logicPoints.size() != polygons.size()) return out;

  // Flip CCW -> CW (swap vertex 1 and vertex 3), matching WiredTableRecognition.__call__.
  for (auto& poly : polygons) std::swap(poly[1], poly[3]);

  auto cellBoxMap = matchOcrCell(ocrItems, polygons);
  fillBlankRec(bgr, polygons, cellBoxMap, recFn);

  std::map<int, std::vector<std::string>> cellTextMap;
  for (size_t i = 0; i < polygons.size(); ++i) {
    auto it = cellBoxMap.find(static_cast<int>(i));
    if (it == cellBoxMap.end() || it->second.empty()) continue;
    std::vector<Rect4> subRects;
    std::vector<OcrFragment> frags;
    subRects.reserve(it->second.size());
    frags.reserve(it->second.size());
    for (const auto& item : it->second) {
      Rect4 r = quadToRect02(item.quad);
      subRects.push_back(r);
      frags.push_back({r, item.text});
    }
    const auto sortedIdx = sortedOcrBoxes(subRects, 0.3);
    std::vector<OcrFragment> ordered;
    ordered.reserve(sortedIdx.size());
    for (int k : sortedIdx) ordered.push_back(std::move(frags[(size_t)k]));
    const auto gathered = gatherOcrListByRow(std::move(ordered), 0.3, false);
    std::vector<std::string> lines;
    lines.reserve(gathered.size());
    for (const auto& g : gathered) lines.push_back(g.text);
    cellTextMap[static_cast<int>(i)] = std::move(lines);
  }

  // Preserve table title line(s) sitting cleanly above the top horizontal grid line
  // as full-width spanning header row(s), matching how wired_grid retains titles.
  if (!polygons.empty() && !out.logicPoints.empty()) {
    double tableX0 = 1e18, tableY0 = 1e18, tableX1 = -1e18, tableY1 = -1e18;
    int maxCol = 0;
    for (size_t i = 0; i < polygons.size(); ++i) {
      for (int k = 0; k < 4; ++k) {
        tableX0 = std::min(tableX0, polygons[i][k][0]);
        tableY0 = std::min(tableY0, polygons[i][k][1]);
        tableX1 = std::max(tableX1, polygons[i][k][0]);
        tableY1 = std::max(tableY1, polygons[i][k][1]);
      }
      maxCol = std::max(maxCol, out.logicPoints[i].colEnd);
    }
    const double maxAboveGap = std::max(80.0, (tableY1 - tableY0) * 0.25);
    std::vector<Rect4> titleRects;
    std::vector<OcrFragment> titleFrags;
    for (const auto& item : ocrItems) {
      if (item.text.empty()) continue;
      const Rect4 r = quadToRect02(item.quad);
      const double cx = 0.5 * (r[0] + r[2]);
      const double cy = 0.5 * (r[1] + r[3]);
      if (cy < tableY0 - 2.0 && r[3] <= tableY0 + 6.0 && (tableY0 - cy) <= maxAboveGap &&
          cx >= tableX0 - 20.0 && cx <= tableX1 + 20.0) {
        titleRects.push_back(r);
        titleFrags.push_back({r, item.text});
      }
    }
    if (!titleFrags.empty()) {
      const auto sortedIdx = sortedOcrBoxes(titleRects, 0.3);
      std::vector<OcrFragment> ordered;
      ordered.reserve(sortedIdx.size());
      for (int k : sortedIdx) ordered.push_back(std::move(titleFrags[(size_t)k]));
      const auto titleRows = gatherOcrListByRow(std::move(ordered), 0.3, false);
      const int nTitle = static_cast<int>(titleRows.size());
      if (nTitle > 0) {
        std::vector<Poly4x2> newPolys;
        std::vector<LogicPoint> newLogic;
        std::map<int, std::vector<std::string>> newTextMap;
        newPolys.reserve(polygons.size() + (size_t)nTitle);
        newLogic.reserve(out.logicPoints.size() + (size_t)nTitle);
        for (int r = 0; r < nTitle; ++r) {
          const Rect4& tr = titleRows[(size_t)r].box;
          Poly4x2 tp;
          tp[0] = {tableX0, tr[1]};
          tp[1] = {tableX1, tr[1]};
          tp[2] = {tableX1, tr[3]};
          tp[3] = {tableX0, tr[3]};
          newPolys.push_back(tp);
          newLogic.push_back({r, r, 0, maxCol});
          newTextMap[r] = {titleRows[(size_t)r].text};
        }
        for (size_t i = 0; i < polygons.size(); ++i) {
          newPolys.push_back(polygons[i]);
          LogicPoint lp = out.logicPoints[i];
          lp.rowStart += nTitle;
          lp.rowEnd += nTitle;
          newLogic.push_back(lp);
          auto it = cellTextMap.find(static_cast<int>(i));
          if (it != cellTextMap.end()) {
            newTextMap[static_cast<int>(i) + nTitle] = std::move(it->second);
          }
        }
        polygons = std::move(newPolys);
        out.logicPoints = std::move(newLogic);
        cellTextMap = std::move(newTextMap);
      }
    }
  }

  out.predHtml = plotHtmlTable(out.logicPoints, cellTextMap, polygons);
  out.cellPolygons = std::move(polygons);
  return out;
}

// Mirrors UnetTableModel.predict wired-vs-wireless selection heuristic (unet_table/main.py:317-384).
bool shouldFallbackToWireless(const std::string& wiredHtml, const std::string& wirelessHtml,
                              const std::vector<OcrItem>& ocrItems) {
  if (wiredHtml.empty()) return true;
  if (wirelessHtml.empty()) return false;

  const int wiredLen = countTableCellsPhysical(wiredHtml);
  const int wirelessLen = countTableCellsPhysical(wirelessHtml);
  const int gapOfLen = wirelessLen - wiredLen;

  int wirelessTextCount = 0;
  int wiredTextCount = 0;
  for (const auto& item : ocrItems) {
    if (item.text.empty()) continue;
    if (wirelessHtml.find(item.text) != std::string::npos) ++wirelessTextCount;
    if (wiredHtml.find(item.text) != std::string::npos) ++wiredTextCount;
  }

  const int wirelessBlankCount = countBlankCellsHtml(wirelessHtml);
  const int wiredBlankCount = countBlankCellsHtml(wiredHtml);
  const int wirelessNonBlank = wirelessLen - wirelessBlankCount;
  const int wiredNonBlank = wiredLen - wiredBlankCount;

  bool switchFlag = false;
  if (wirelessNonBlank > wiredNonBlank) {
    const int wiredScale = static_cast<int>(std::lround(std::sqrt(std::max(0, wiredNonBlank))));
    const int scalePlus2Cols = wiredNonBlank + wiredScale * 2;
    const int scaleSqPlus2Rows = wiredScale * (wiredScale + 2);
    if (wirelessNonBlank + 3 >= std::max(scalePlus2Cols, scaleSqPlus2Rows)) {
      switchFlag = true;
    }
  }

  return switchFlag ||
         (0 <= gapOfLen && gapOfLen <= 5 &&
          wiredLen <= static_cast<int>(std::lround(wirelessLen * 0.75))) ||
         (gapOfLen == 0 && wiredLen <= 4) ||
         (wiredTextCount <= wirelessTextCount * 0.6 && wirelessTextCount >= 10);
}

TableResult buildTableResultFromHtml(const std::string& html,
                                     const std::vector<LogicPoint>& logicPoints,
                                     const std::vector<Rect4>& cellRects,
                                     const std::string& tableCls) {
  TableResult result;
  result.html = html;
  result.tableCls = tableCls;
  result.grid = htmlToGrid(html, &result.spans);

  // Convert HTML-escaped cell content back to clean UTF-8 text for Excel/TSV/UI display.
  for (auto& row : result.grid) {
    for (auto& cell : row) {
      if (!cell.empty()) {
        cell = unescapeHtml(stripInlineStyleTags(cell));
      }
    }
  }

  // Derive column widths and row heights in pixels from logic points + cell rects
  // so exported Excel sheets preserve the source table's proportions.
  const int gridRows = static_cast<int>(result.grid.size());
  const int gridCols = gridRows > 0 ? static_cast<int>(result.grid[0].size()) : 0;
  if (gridRows > 0 && gridCols > 0 && !logicPoints.empty() &&
      logicPoints.size() == cellRects.size()) {
    std::vector<double> xSum((size_t)gridCols + 1, 0.0), xCnt((size_t)gridCols + 1, 0.0);
    std::vector<double> ySum((size_t)gridRows + 1, 0.0), yCnt((size_t)gridRows + 1, 0.0);
    for (size_t i = 0; i < logicPoints.size(); ++i) {
      const auto& lp = logicPoints[i];
      const auto& r = cellRects[i];
      if (r[2] <= r[0] || r[3] <= r[1]) continue;
      const int c0 = std::clamp(lp.colStart, 0, gridCols - 1);
      const int c1 = std::clamp(lp.colEnd + 1, 1, gridCols);
      const int r0 = std::clamp(lp.rowStart, 0, gridRows - 1);
      const int r1 = std::clamp(lp.rowEnd + 1, 1, gridRows);
      xSum[(size_t)c0] += r[0];
      xCnt[(size_t)c0] += 1.0;
      xSum[(size_t)c1] += r[2];
      xCnt[(size_t)c1] += 1.0;
      ySum[(size_t)r0] += r[1];
      yCnt[(size_t)r0] += 1.0;
      ySum[(size_t)r1] += r[3];
      yCnt[(size_t)r1] += 1.0;
    }
    auto resolveBounds = [](int count, const std::vector<double>& sum,
                            const std::vector<double>& cnt) {
      std::vector<double> b((size_t)count + 1, 0.0);
      for (int i = 0; i <= count; ++i)
        b[(size_t)i] = cnt[(size_t)i] > 0.0 ? sum[(size_t)i] / cnt[(size_t)i] : 0.0;
      for (int i = 0; i <= count; ++i) {
        if (cnt[(size_t)i] > 0.0) continue;
        int lo = i - 1, hi = i + 1;
        while (lo >= 0 && cnt[(size_t)lo] == 0.0) --lo;
        while (hi <= count && cnt[(size_t)hi] == 0.0) ++hi;
        if (lo >= 0 && hi <= count)
          b[(size_t)i] = b[(size_t)lo] + (b[(size_t)hi] - b[(size_t)lo]) * (i - lo) / (hi - lo);
        else if (lo >= 0)
          b[(size_t)i] = b[(size_t)lo];
        else if (hi <= count)
          b[(size_t)i] = b[(size_t)hi];
      }
      for (int i = 1; i <= count; ++i) b[(size_t)i] = std::max(b[(size_t)i], b[(size_t)i - 1]);
      return b;
    };
    const auto bx = resolveBounds(gridCols, xSum, xCnt);
    const auto by = resolveBounds(gridRows, ySum, yCnt);
    if (bx.back() > bx.front() && by.back() > by.front()) {
      result.colPx.reserve((size_t)gridCols);
      result.rowPx.reserve((size_t)gridRows);
      for (int c = 0; c < gridCols; ++c)
        result.colPx.push_back(std::max(8.0, bx[(size_t)c + 1] - bx[(size_t)c]));
      for (int r = 0; r < gridRows; ++r)
        result.rowPx.push_back(std::max(8.0, by[(size_t)r + 1] - by[(size_t)r]));
    }
  }
  return result;
}

}  // namespace mineru
}  // namespace tr
