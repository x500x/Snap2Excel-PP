// Based on MinerU v4.4.1 (https://github.com/opendatalab/MinerU,
// tag mineru-4.4.1-released). Ported to C++17 and modified for Snap2Excel-PP.
// Licensed under the MinerU Open Source License (Apache License 2.0 with
// additional terms); see the LICENSE and NOTICE files.

#include "mineru_vlm.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>
#endif

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "mineru_table.h"
#include "win_path.h"

#ifdef SNAP2EXCEL_ENABLE_LLAMA
#include "ggml-backend.h"
#include "llama.h"
#include "mtmd-helper.h"
#include "mtmd.h"
#endif

namespace tr {
namespace mineru {
namespace {

using json = nlohmann::json;

constexpr const char* kSystemPrompt = "You are a helpful assistant.";
constexpr const char* kTablePrompt = "\nTable Recognition:";
constexpr const char* kLayoutPrompt = "\nLayout Detection:";

constexpr const char* kOtslNl = "<nl>";
constexpr const char* kOtslFcel = "<fcel>";
constexpr const char* kOtslEcel = "<ecel>";
constexpr const char* kOtslLcel = "<lcel>";
constexpr const char* kOtslUcel = "<ucel>";
constexpr const char* kOtslXcel = "<xcel>";

inline void checkCancel(const std::atomic<bool>* cancel) {
  if (cancel && cancel->load()) throw Cancelled();
}

std::string trimAscii(const std::string& s) {
  size_t a = 0;
  while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  size_t b = s.size();
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

std::string toLowerAscii(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool startsWith(const std::string& s, const std::string& prefix) {
  return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

#ifdef _WIN32
bool endsWith(const std::string& s, const std::string& suffix) {
  return s.size() >= suffix.size() &&
         s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string joinPath(const std::string& a, const std::string& b) {
  if (a.empty()) return b;
  if (b.empty()) return a;
  const char last = a.back();
  if (last == '/' || last == '\\') return a + b;
  return a + "/" + b;
}

std::string dirName(const std::string& p) {
  const size_t pos = p.find_last_of("/\\");
  return pos == std::string::npos ? std::string() : p.substr(0, pos);
}
#endif

bool isOtslToken(const std::string& s) {
  return s == kOtslNl || s == kOtslFcel || s == kOtslEcel || s == kOtslLcel || s == kOtslUcel ||
         s == kOtslXcel;
}

// Strips optional markdown code fences (```html ... ``` or ``` ... ```).
std::string stripCodeFences(const std::string& input) {
  std::string s = trimAscii(input);
  if (startsWith(s, "```")) {
    const size_t nl = s.find('\n');
    if (nl != std::string::npos) {
      s = s.substr(nl + 1);
      const size_t close = s.rfind("```");
      if (close != std::string::npos) s = s.substr(0, close);
      s = trimAscii(s);
    }
  }
  return s;
}

// Extracts the first complete <table...>...</table> substring if present.
std::string extractHtmlTable(const std::string& s) {
  const std::string lower = toLowerAscii(s);
  const size_t start = lower.find("<table");
  if (start == std::string::npos) return {};
  const size_t end = lower.rfind("</table>");
  if (end == std::string::npos || end < start) return {};
  return s.substr(start, (end + 8) - start);
}

// Defensive fallback: converts a Markdown pipe table to HTML <table>...</table>.
std::string convertMarkdownTableToHtml(const std::string& s) {
  std::istringstream iss(s);
  std::string line;
  std::vector<std::vector<std::string>> rows;
  auto isSepLine = [](const std::vector<std::string>& cells) {
    if (cells.empty()) return false;
    for (const auto& c : cells) {
      std::string t = trimAscii(c);
      if (t.empty()) continue;
      for (char ch : t) {
        if (ch != '-' && ch != ':' && ch != ' ') return false;
      }
    }
    return true;
  };

  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::string t = trimAscii(line);
    if (t.find('|') == std::string::npos) continue;
    if (!t.empty() && t.front() == '|') t.erase(t.begin());
    if (!t.empty() && t.back() == '|') t.pop_back();
    std::vector<std::string> cells;
    size_t pos = 0;
    while (pos <= t.size()) {
      size_t bar = t.find('|', pos);
      if (bar == std::string::npos) bar = t.size();
      cells.push_back(trimAscii(t.substr(pos, bar - pos)));
      if (bar == t.size()) break;
      pos = bar + 1;
    }
    if (!cells.empty() && !isSepLine(cells)) rows.push_back(std::move(cells));
  }
  if (rows.empty()) return {};
  size_t maxCols = 0;
  for (const auto& r : rows) maxCols = std::max(maxCols, r.size());
  if (maxCols == 0) return {};

  std::string out = "<table>";
  for (const auto& r : rows) {
    out += "<tr>";
    for (size_t c = 0; c < maxCols; ++c) {
      out += "<td>";
      if (c < r.size()) out += escapeHtml(r[c]);
      out += "</td>";
    }
    out += "</tr>";
  }
  out += "</table>";
  return out;
}

// Scales `bgr` down while preserving aspect ratio if total pixels exceed `maxPixels`.
cv::Mat resizeForVlm(const cv::Mat& bgr, int maxPixels) {
  if (bgr.empty() || maxPixels <= 0) return bgr;
  const double pixels = static_cast<double>(bgr.cols) * static_cast<double>(bgr.rows);
  if (pixels <= static_cast<double>(maxPixels)) return bgr;
  const double scale = std::sqrt(static_cast<double>(maxPixels) / pixels);
  const int newW = std::max(28, static_cast<int>(std::round(bgr.cols * scale)));
  const int newH = std::max(28, static_cast<int>(std::round(bgr.rows * scale)));
  cv::Mat resized;
  cv::resize(bgr, resized, cv::Size(newW, newH), 0.0, 0.0, cv::INTER_AREA);
  return resized;
}

cv::Mat rotateImageUpright(const cv::Mat& bgr, int rotateDeg) {
  if (bgr.empty()) return bgr;
  cv::Mat out;
  // MinerU layout tags report clockwise rotation needed or orientation of the block:
  // rotate_right (90) -> rotate 90 CCW (270 CW) to upright; rotate_left (270) -> 90 CW;
  // rotate_down (180) -> 180.
  if (rotateDeg == 90) {
    cv::rotate(bgr, out, cv::ROTATE_90_COUNTERCLOCKWISE);
    return out;
  }
  if (rotateDeg == 180) {
    cv::rotate(bgr, out, cv::ROTATE_180);
    return out;
  }
  if (rotateDeg == 270) {
    cv::rotate(bgr, out, cv::ROTATE_90_CLOCKWISE);
    return out;
  }
  return bgr;
}

#ifdef _WIN32
std::string base64Encode(const unsigned char* data, size_t len) {
  static constexpr char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  for (size_t i = 0; i < len; i += 3) {
    const unsigned int v0 = data[i];
    const unsigned int v1 = (i + 1 < len) ? data[i + 1] : 0;
    const unsigned int v2 = (i + 2 < len) ? data[i + 2] : 0;
    const unsigned int triple = (v0 << 16) | (v1 << 8) | v2;
    out.push_back(kTable[(triple >> 18) & 0x3F]);
    out.push_back(kTable[(triple >> 12) & 0x3F]);
    out.push_back((i + 1 < len) ? kTable[(triple >> 6) & 0x3F] : '=');
    out.push_back((i + 2 < len) ? kTable[triple & 0x3F] : '=');
  }
  return out;
}
#endif

#ifdef _WIN32

bool fileExistsUtf8(const std::string& path) {
  if (path.empty()) return false;
  const DWORD attr = GetFileAttributesW(widenUtf8(path).c_str());
  return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool dirExistsUtf8(const std::string& path) {
  if (path.empty()) return false;
  const DWORD attr = GetFileAttributesW(widenUtf8(path).c_str());
  return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::string getExeDirUtf8() {
  std::wstring buf(MAX_PATH, L'\0');
  for (;;) {
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0) return {};
    if (n < buf.size()) {
      buf.resize(n);
      break;
    }
    buf.resize(buf.size() * 2);
  }
  const size_t slash = buf.find_last_of(L"\\/");
  if (slash != std::wstring::npos) buf.resize(slash);
  return narrowUtf8(buf);
}

std::vector<std::string> listFilesInDirUtf8(const std::string& dir) {
  std::vector<std::string> out;
  if (!dirExistsUtf8(dir)) return out;
  const std::wstring pattern = widenUtf8(joinPath(dir, "*"));
  WIN32_FIND_DATAW fd{};
  HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return out;
  do {
    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
    out.push_back(joinPath(dir, narrowUtf8(fd.cFileName)));
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  std::sort(out.begin(), out.end());
  return out;
}

std::string findExecutable(const std::string& exeName, const std::string& llamaBinDir,
                           const std::string& modelsRoot) {
  std::vector<std::string> dirs;
  if (!llamaBinDir.empty()) dirs.push_back(llamaBinDir);
  if (const char* envDir = std::getenv("SNAP2EXCEL_LLAMA_DIR")) {
    if (*envDir) dirs.push_back(envDir);
  }
  const std::string exeDir = getExeDirUtf8();
  if (!exeDir.empty()) {
    dirs.push_back(exeDir);
    dirs.push_back(joinPath(exeDir, "llama"));
    dirs.push_back(joinPath(exeDir, "third_party/llama/bin"));
  }
  if (!modelsRoot.empty()) {
    dirs.push_back(joinPath(modelsRoot, "llama"));
    dirs.push_back(modelsRoot);
  }
  dirs.push_back("third_party/llama/bin");

  for (const auto& d : dirs) {
    const std::string cand = joinPath(d, exeName);
    if (fileExistsUtf8(cand)) return cand;
  }

  // Fallback to PATH via SearchPathW.
  std::wstring found(MAX_PATH, L'\0');
  const DWORD n = SearchPathW(nullptr, widenUtf8(exeName).c_str(), nullptr,
                              static_cast<DWORD>(found.size()), found.data(), nullptr);
  if (n > 0 && n < found.size()) {
    found.resize(n);
    return narrowUtf8(found);
  }
  return {};
}

bool hasGpuBackendDllNear(const std::string& binDir) {
  if (binDir.empty()) return false;
  const char* const kGpuDlls[] = {
      "ggml-cuda.dll",
      "ggml-vulkan.dll",
      "ggml-sycl.dll",
      "ggml-kompute.dll",
      "ggml-hip.dll",
  };
  for (const char* dll : kGpuDlls) {
    if (fileExistsUtf8(joinPath(binDir, dll))) return true;
  }
  return false;
}

std::wstring quoteWinArg(const std::wstring& arg) {
  if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
  std::wstring out = L"\"";
  for (auto it = arg.begin();; ++it) {
    size_t backslashes = 0;
    while (it != arg.end() && *it == L'\\') {
      ++it;
      ++backslashes;
    }
    if (it == arg.end()) {
      out.append(backslashes * 2, L'\\');
      break;
    }
    if (*it == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
      out.push_back(L'"');
    } else {
      out.append(backslashes, L'\\');
      out.push_back(*it);
    }
  }
  out.push_back(L'"');
  return out;
}

struct ParsedHttpUrl {
  std::wstring host;
  INTERNET_PORT port = INTERNET_DEFAULT_HTTP_PORT;
  std::wstring path;
  bool secure = false;
};

ParsedHttpUrl parseVlmUrl(const std::string& rawUrl) {
  std::string s = trimAscii(rawUrl);
  while (!s.empty() && s.back() == '/') s.pop_back();
  const std::wstring w = widenUtf8(s);
  const size_t scheme = w.find(L"://");
  if (scheme == std::wstring::npos) {
    throw std::runtime_error("无效的 VLM 服务地址：" + rawUrl);
  }
  ParsedHttpUrl u;
  u.secure = (w.compare(0, 5, L"https") == 0);
  u.port = u.secure ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;

  const size_t hostStart = scheme + 3;
  size_t pathStart = w.find(L'/', hostStart);
  if (pathStart == std::wstring::npos) pathStart = w.size();
  const std::wstring authority = w.substr(hostStart, pathStart - hostStart);
  u.path = pathStart < w.size() ? w.substr(pathStart) : L"";

  const size_t colon = authority.rfind(L':');
  if (colon != std::wstring::npos && authority.find(L']') == std::wstring::npos) {
    u.host = authority.substr(0, colon);
    const std::wstring portStr = authority.substr(colon + 1);
    const int p = _wtoi(portStr.c_str());
    if (p > 0 && p <= 65535) u.port = static_cast<INTERNET_PORT>(p);
  } else {
    u.host = authority;
  }
  if (u.host.empty()) throw std::runtime_error("无效的 VLM 服务主机名：" + rawUrl);
  return u;
}

struct WinHttpGuard {
  HINTERNET h = nullptr;
  ~WinHttpGuard() {
    if (h) WinHttpCloseHandle(h);
  }
  WinHttpGuard() = default;
  WinHttpGuard(const WinHttpGuard&) = delete;
  WinHttpGuard& operator=(const WinHttpGuard&) = delete;
};

struct HttpResult {
  DWORD status = 0;
  std::string body;
};

HttpResult vlmHttpRequest(const ParsedHttpUrl& base, const std::wstring& subPath,
                          const std::wstring& method, const std::wstring& headers,
                          const std::string& body, int timeoutMs,
                          const std::atomic<bool>* cancel) {
  WinHttpGuard session, connect, request;
  session.h = WinHttpOpen(L"Snap2Excel-PP-VLM/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (!session.h) throw std::runtime_error("WinHTTP 初始化失败");
  WinHttpSetTimeouts(session.h, 10000, 10000, timeoutMs, timeoutMs);

  connect.h = WinHttpConnect(session.h, base.host.c_str(), base.port, 0);
  if (!connect.h) throw std::runtime_error("无法连接 VLM 服务");

  const std::wstring fullPath = base.path + subPath;
  request.h = WinHttpOpenRequest(connect.h, method.c_str(), fullPath.c_str(), nullptr,
                                 WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                 base.secure ? WINHTTP_FLAG_SECURE : 0);
  if (!request.h) throw std::runtime_error("无法创建 VLM HTTP 请求");

  checkCancel(cancel);
  LPCWSTR hdr = headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str();
  const DWORD hdrLen = headers.empty() ? 0 : static_cast<DWORD>(-1L);
  LPVOID data = body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data());
  if (!WinHttpSendRequest(request.h, hdr, hdrLen, data, static_cast<DWORD>(body.size()),
                          static_cast<DWORD>(body.size()), 0)) {
    throw std::runtime_error("VLM HTTP 请求发送失败 (WinHTTP " +
                             std::to_string(GetLastError()) + ")");
  }
  if (!WinHttpReceiveResponse(request.h, nullptr)) {
    throw std::runtime_error("VLM HTTP 响应超时或失败 (WinHTTP " +
                             std::to_string(GetLastError()) + ")");
  }

  HttpResult resp;
  DWORD statusSize = sizeof(resp.status);
  if (!WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                           WINHTTP_HEADER_NAME_BY_INDEX, &resp.status, &statusSize,
                           WINHTTP_NO_HEADER_INDEX)) {
    throw std::runtime_error("无法读取 VLM HTTP 状态码");
  }

  DWORD avail = 0;
  for (;;) {
    if (!WinHttpQueryDataAvailable(request.h, &avail)) {
      throw std::runtime_error("读取 VLM HTTP 响应失败 (WinHTTP " +
                               std::to_string(GetLastError()) + ")");
    }
    if (avail == 0) break;
    checkCancel(cancel);
    std::string chunk(avail, '\0');
    DWORD read = 0;
    if (!WinHttpReadData(request.h, chunk.data(), avail, &read)) {
      throw std::runtime_error("读取 VLM HTTP 数据失败 (WinHTTP " +
                               std::to_string(GetLastError()) + ")");
    }
    chunk.resize(read);
    resp.body += chunk;
  }
  return resp;
}

#endif  // _WIN32

}  // namespace

// ---------------------------------------------------------------------------
// Exact C++17 port of mineru_vl_utils/post_process/otsl2html.py
// ---------------------------------------------------------------------------
std::string convertOtslToHtml(const std::string& rawOutput) {
  const std::string cleaned = stripCodeFences(rawOutput);
  if (cleaned.empty()) return {};

  // Fast path: already HTML <table>...</table>.
  const std::string directHtml = extractHtmlTable(cleaned);
  if (!directHtml.empty()) return directHtml;

  // Tokenize OTSL tags and interleaved cell text.
  static const char* const kTags[] = {
      kOtslNl, kOtslFcel, kOtslEcel, kOtslLcel, kOtslUcel, kOtslXcel,
  };
  std::vector<std::string> tokens;
  std::vector<std::string> mixed;

  size_t pos = 0;
  while (pos < cleaned.size()) {
    size_t bestPos = std::string::npos;
    size_t bestLen = 0;
    for (const char* tag : kTags) {
      const size_t found = cleaned.find(tag, pos);
      if (found != std::string::npos && found < bestPos) {
        bestPos = found;
        bestLen = std::strlen(tag);
      }
    }
    if (bestPos == std::string::npos) {
      const std::string tail = trimAscii(cleaned.substr(pos));
      if (!tail.empty()) mixed.push_back(tail);
      break;
    }
    if (bestPos > pos) {
      const std::string between = trimAscii(cleaned.substr(pos, bestPos - pos));
      if (!between.empty()) mixed.push_back(between);
    }
    const std::string tok = cleaned.substr(bestPos, bestLen);
    tokens.push_back(tok);
    mixed.push_back(tok);
    pos = bestPos + bestLen;
  }

  if (tokens.empty()) {
    // Defensive fallback if an external OpenAI-compatible VLM returned a Markdown table.
    return convertMarkdownTableToHtml(cleaned);
  }

  // Group tokens into rows split by <nl>.
  std::vector<std::vector<std::string>> rows;
  std::vector<std::string> curRow;
  for (const auto& t : tokens) {
    if (t == kOtslNl) {
      if (!curRow.empty()) {
        rows.push_back(std::move(curRow));
        curRow.clear();
      }
    } else {
      curRow.push_back(t);
    }
  }
  if (!curRow.empty()) rows.push_back(std::move(curRow));
  if (rows.empty()) return {};

  size_t maxCols = 0;
  for (const auto& r : rows) maxCols = std::max(maxCols, r.size());
  if (maxCols == 0) return {};

  // Pad ragged rows to maxCols with <ecel> and rebuild mixed text stream to match.
  for (auto& r : rows) {
    while (r.size() < maxCols) r.push_back(kOtslEcel);
  }

  std::vector<std::string> texts;
  texts.reserve(mixed.size() + rows.size() * 2);
  size_t textIdx = 0;
  for (const auto& r : rows) {
    for (const auto& tok : r) {
      texts.push_back(tok);
      if (textIdx < mixed.size() && mixed[textIdx] == tok) {
        ++textIdx;
        if (textIdx < mixed.size() && !isOtslToken(mixed[textIdx])) {
          texts.push_back(mixed[textIdx]);
          ++textIdx;
        }
      }
    }
    texts.push_back(kOtslNl);
    if (textIdx < mixed.size() && mixed[textIdx] == kOtslNl) ++textIdx;
  }

  auto countRight = [&](size_t cIdx, size_t rIdx) -> int {
    int span = 0;
    while (cIdx < rows[rIdx].size() &&
           (rows[rIdx][cIdx] == kOtslLcel || rows[rIdx][cIdx] == kOtslXcel)) {
      ++cIdx;
      ++span;
    }
    return span;
  };
  auto countDown = [&](size_t cIdx, size_t rIdx) -> int {
    int span = 0;
    while (rIdx < rows.size() &&
           (rows[rIdx][cIdx] == kOtslUcel || rows[rIdx][cIdx] == kOtslXcel)) {
      ++rIdx;
      ++span;
    }
    return span;
  };

  struct OtslCell {
    std::string text;
    int rowSpan = 1;
    int colSpan = 1;
    size_t r0 = 0;
    size_t r1 = 1;
    size_t c0 = 0;
    size_t c1 = 1;
  };

  std::vector<OtslCell> cells;
  size_t rIdx = 0;
  size_t cIdx = 0;
  for (size_t i = 0; i < texts.size(); ++i) {
    const std::string& tok = texts[i];
    if (tok == kOtslFcel || tok == kOtslEcel) {
      std::string cellText;
      int rowSpan = 1;
      int colSpan = 1;
      size_t rightOffset = 1;
      if (tok != kOtslEcel && i + 1 < texts.size() && !isOtslToken(texts[i + 1])) {
        cellText = trimAscii(texts[i + 1]);
        rightOffset = 2;
      }

      const std::string nextRight = (i + rightOffset < texts.size()) ? texts[i + rightOffset] : "";
      const std::string nextBottom =
          (rIdx + 1 < rows.size() && cIdx < rows[rIdx + 1].size()) ? rows[rIdx + 1][cIdx] : "";

      if (nextRight == kOtslLcel || nextRight == kOtslXcel) {
        colSpan += countRight(cIdx + 1, rIdx);
      }
      if (nextBottom == kOtslUcel || nextBottom == kOtslXcel) {
        rowSpan += countDown(cIdx, rIdx + 1);
      }

      cells.push_back(OtslCell{std::move(cellText), rowSpan, colSpan, rIdx,
                               rIdx + static_cast<size_t>(rowSpan), cIdx,
                               cIdx + static_cast<size_t>(colSpan)});
    }
    if (tok == kOtslFcel || tok == kOtslEcel || tok == kOtslLcel || tok == kOtslUcel ||
        tok == kOtslXcel) {
      ++cIdx;
    }
    if (tok == kOtslNl) {
      ++rIdx;
      cIdx = 0;
    }
  }
  if (cells.empty()) return {};

  const size_t nRows = rows.size();
  const size_t nCols = maxCols;
  // Build grid of indices into `cells` (-1 = default empty 1x1 cell).
  std::vector<std::vector<int>> grid(nRows, std::vector<int>(nCols, -1));
  for (size_t idx = 0; idx < cells.size(); ++idx) {
    const auto& c = cells[idx];
    const size_t rEnd = std::min(c.r1, nRows);
    const size_t cEnd = std::min(c.c1, nCols);
    for (size_t r = std::min(c.r0, nRows); r < rEnd; ++r) {
      for (size_t col = std::min(c.c0, nCols); col < cEnd; ++col) {
        grid[r][col] = static_cast<int>(idx);
      }
    }
  }

  std::string html = "<table>";
  for (size_t r = 0; r < nRows; ++r) {
    html += "<tr>";
    for (size_t col = 0; col < nCols; ++col) {
      const int idx = grid[r][col];
      if (idx < 0) {
        html += "<td></td>";
        continue;
      }
      const auto& c = cells[static_cast<size_t>(idx)];
      if (c.r0 != r || c.c0 != col) continue;
      html += "<td";
      if (c.rowSpan > 1) html += " rowspan=\"" + std::to_string(c.rowSpan) + "\"";
      if (c.colSpan > 1) html += " colspan=\"" + std::to_string(c.colSpan) + "\"";
      html += ">";
      html += escapeHtml(c.text);
      html += "</td>";
    }
    html += "</tr>";
  }
  html += "</table>";
  return html;
}

// ---------------------------------------------------------------------------
// MinerU2.5 Layout Detection block parser
// ---------------------------------------------------------------------------
std::vector<VlmLayoutBlock> parseLayoutBlocks(const std::string& rawOutput) {
  std::vector<VlmLayoutBlock> parsed;
  const std::string kBoxStart = "<|box_start|>";
  const std::string kBoxEnd = "<|box_end|>";
  const std::string kRefStart = "<|ref_start|>";
  const std::string kRefEnd = "<|ref_end|>";

  size_t pos = 0;
  while (pos < rawOutput.size()) {
    const size_t bs = rawOutput.find(kBoxStart, pos);
    if (bs == std::string::npos) break;
    const size_t be = rawOutput.find(kBoxEnd, bs + kBoxStart.size());
    if (be == std::string::npos) break;
    const size_t rs = rawOutput.find(kRefStart, be + kBoxEnd.size());
    if (rs == std::string::npos) break;
    const size_t re = rawOutput.find(kRefEnd, rs + kRefStart.size());
    if (re == std::string::npos) break;

    const std::string coordsStr =
        rawOutput.substr(bs + kBoxStart.size(), be - (bs + kBoxStart.size()));
    const std::string typeStr =
        trimAscii(rawOutput.substr(rs + kRefStart.size(), re - (rs + kRefStart.size())));

    const size_t nextBs = rawOutput.find(kBoxStart, re + kRefEnd.size());
    const std::string tail =
        rawOutput.substr(re + kRefEnd.size(),
                         nextBs == std::string::npos ? std::string::npos
                                                     : (nextBs - (re + kRefEnd.size())));
    pos = (nextBs == std::string::npos) ? rawOutput.size() : nextBs;

    int x1 = -1, y1 = -1, x2 = -1, y2 = -1;
    std::istringstream iss(coordsStr);
    if (!(iss >> x1 >> y1 >> x2 >> y2)) continue;
    if (x1 < 0 || x1 > 1000 || y1 < 0 || y1 > 1000 || x2 < 0 || x2 > 1000 || y2 < 0 || y2 > 1000)
      continue;
    if (x2 < x1) std::swap(x1, x2);
    if (y2 < y1) std::swap(y1, y2);
    if (x1 == x2 || y1 == y2) continue;

    int rot = 0;
    if (tail.find("<|rotate_right|>") != std::string::npos) rot = 90;
    else if (tail.find("<|rotate_down|>") != std::string::npos) rot = 180;
    else if (tail.find("<|rotate_left|>") != std::string::npos) rot = 270;

    parsed.push_back(VlmLayoutBlock{x1 / 1000.0, y1 / 1000.0, x2 / 1000.0, y2 / 1000.0,
                                    toLowerAscii(typeStr), rot});
  }

  // Deduplicate overlapping same-type same-angle boxes (IoU > 0.9), preserving reading order.
  std::vector<VlmLayoutBlock> kept;
  for (const auto& b : parsed) {
    const double areaB = std::max(0.0, b.x1 - b.x0) * std::max(0.0, b.y1 - b.y0);
    bool dup = false;
    for (const auto& k : kept) {
      if (k.type != b.type || k.rotateDeg != b.rotateDeg) continue;
      const double ix0 = std::max(b.x0, k.x0);
      const double iy0 = std::max(b.y0, k.y0);
      const double ix1 = std::min(b.x1, k.x1);
      const double iy1 = std::min(b.y1, k.y1);
      const double inter = (ix1 > ix0 && iy1 > iy0) ? (ix1 - ix0) * (iy1 - iy0) : 0.0;
      const double areaK = std::max(0.0, k.x1 - k.x0) * std::max(0.0, k.y1 - k.y0);
      const double uni = areaB + areaK - inter;
      if (uni > 0.0 && inter / uni > 0.9) {
        dup = true;
        break;
      }
    }
    if (!dup) kept.push_back(b);
  }
  return kept;
}

TableResult buildTableResultFromVlmHtml(const std::string& html, int imgW, int imgH,
                                        const std::string& tableCls) {
  TableResult res;
  res.html = html;
  res.tableCls = tableCls;
  res.grid = htmlToGrid(html, &res.spans);
  if (!res.grid.empty()) {
    const size_t nRows = res.grid.size();
    const size_t nCols = res.grid[0].size();
    const double colW = nCols > 0 ? std::max(40.0, static_cast<double>(imgW) / nCols) : 80.0;
    const double rowH = nRows > 0 ? std::max(20.0, static_cast<double>(imgH) / nRows) : 28.0;
    res.colPx.assign(nCols, colW);
    res.rowPx.assign(nRows, rowH);
  }
  return res;
}

// ---------------------------------------------------------------------------
// VLM model file discovery
// ---------------------------------------------------------------------------
bool resolveVlmModelFiles(const std::string& modelsRoot, VlmOptions& opts, std::string& error) {
  if (opts.modelPath.empty()) {
    if (const char* env = std::getenv("SNAP2EXCEL_VLM_MODEL")) {
      if (*env) opts.modelPath = env;
    }
  }
  if (opts.mmprojPath.empty()) {
    if (const char* env = std::getenv("SNAP2EXCEL_VLM_MMPROJ")) {
      if (*env) opts.mmprojPath = env;
    }
  }

#ifdef _WIN32
  if (opts.modelPath.empty() || opts.mmprojPath.empty()) {
    std::vector<std::string> searchDirs;
    if (!modelsRoot.empty()) {
      searchDirs.push_back(joinPath(modelsRoot, "MinerU2.5-Pro-1.2B"));
      searchDirs.push_back(joinPath(modelsRoot, "MinerU2.5-Pro-2605-1.2B"));
      searchDirs.push_back(joinPath(modelsRoot, "MinerU2.5-Pro-2604-1.2B"));
      searchDirs.push_back(joinPath(modelsRoot, "vlm"));
      searchDirs.push_back(modelsRoot);
    }
    const std::string exeDir = getExeDirUtf8();
    if (!exeDir.empty()) {
      searchDirs.push_back(joinPath(exeDir, "models/MinerU2.5-Pro-1.2B"));
      searchDirs.push_back(joinPath(exeDir, "models/MinerU2.5-Pro-2605-1.2B"));
    }

    for (const auto& dir : searchDirs) {
      const auto files = listFilesInDirUtf8(dir);
      for (const auto& f : files) {
        const std::string low = toLowerAscii(f);
        if (!endsWith(low, ".gguf")) continue;
        const size_t slash = low.find_last_of("/\\");
        const std::string base = slash == std::string::npos ? low : low.substr(slash + 1);
        if (base.find("mmproj") != std::string::npos) {
          if (opts.mmprojPath.empty()) opts.mmprojPath = f;
        } else {
          if (opts.modelPath.empty()) opts.modelPath = f;
        }
      }
      if (!opts.modelPath.empty() && !opts.mmprojPath.empty()) break;
    }
  }

  if (opts.modelPath.empty() || !fileExistsUtf8(opts.modelPath)) {
    error = "未找到 MinerU2.5-Pro-1.2B VLM 模型文件（*.gguf）。请运行 "
            "\"python tools/fetch_llama.py --download-model\" 下载模型至 "
            "models/MinerU2.5-Pro-1.2B/，或通过 --vlm-model / --vlm-url 指定。";
    return false;
  }
  if (opts.mmprojPath.empty() || !fileExistsUtf8(opts.mmprojPath)) {
    error = "未找到 MinerU2.5-Pro-1.2B 视觉投影文件（mmproj*.gguf）。请将 mmproj GGUF "
            "放到 models/MinerU2.5-Pro-1.2B/，或通过 --vlm-mmproj / --vlm-url 指定。";
    return false;
  }
  return true;
#else
  (void)modelsRoot;
  if (opts.modelPath.empty() || opts.mmprojPath.empty()) {
    error = "VLM GGUF model or mmproj path is empty.";
    return false;
  }
  return true;
#endif
}

bool checkVlmRuntime(const std::string& modelsRoot, const VlmOptions& opts, std::string& error) {
  if (!opts.serverUrl.empty()) return true;
  if (const char* env = std::getenv("SNAP2EXCEL_VLM_URL")) {
    if (*env) return true;
  }
#ifdef SNAP2EXCEL_ENABLE_LLAMA
  (void)modelsRoot;
#ifdef _WIN32
  const std::string exeDir = getExeDirUtf8();
  const auto hasNativeDll = [&](const char* name) {
    if (!opts.llamaBinDir.empty() && fileExistsUtf8(joinPath(opts.llamaBinDir, name))) return true;
    if (!exeDir.empty() && fileExistsUtf8(joinPath(exeDir, name))) return true;
    if (!exeDir.empty() && fileExistsUtf8(joinPath(joinPath(exeDir, "llama"), name))) return true;
    return false;
  };
  if (!hasNativeDll("llama.dll") || !hasNativeDll("mtmd.dll")) {
    error = "程序目录缺少 llama.cpp 运行时组件（llama.dll / mtmd.dll）。"
            "请完整解压发布包，或运行 \"python tools/fetch_llama.py --backend vulkan\" 后重试。";
    return false;
  }
#endif
  return true;
#elif defined(_WIN32)
  if (!findExecutable("llama-server.exe", opts.llamaBinDir, modelsRoot).empty()) return true;
  if (!findExecutable("llama-mtmd-cli.exe", opts.llamaBinDir, modelsRoot).empty()) return true;
  error = "未找到 llama.cpp 运行时（llama-server.exe 或 llama-mtmd-cli.exe）。请运行 "
          "\"python tools/fetch_llama.py --backend vulkan\"（或 cpu / cuda）下载运行时，"
          "或通过 --llama-dir / --vlm-url 指定。";
  return false;
#else
  (void)modelsRoot;
  error = "当前构建未启用 llama.cpp VLM 后端。";
  return false;
#endif
}

// ---------------------------------------------------------------------------
// VlmEngine::Impl — CPU + GPU multi-backend llama.cpp inference
// ---------------------------------------------------------------------------
struct VlmEngine::Impl {
  VlmOptions opts;
  std::string modelsRoot;
  int defaultCpuThreads = 4;
  std::string activeDevice = "uninitialized";
  std::mutex mu;

#ifdef SNAP2EXCEL_ENABLE_LLAMA
  llama_model* model = nullptr;
  llama_context* ctx = nullptr;
  mtmd_context* mctx = nullptr;
  bool nativeLoaded = false;
  bool nativeUsingGpu = false;
#endif

#ifdef _WIN32
  // Managed local llama-server.exe process state (used when SNAP2EXCEL_ENABLE_LLAMA is off
  // and no external serverUrl is supplied).
  HANDLE serverProc = nullptr;
  HANDLE serverJob = nullptr;
  std::string managedServerUrl;
  bool managedUsingGpu = false;
#endif

  ~Impl() { releaseUnlocked(); }

  int effectiveThreads() const {
    if (opts.threads > 0) return opts.threads;
    return std::max(1, defaultCpuThreads);
  }

  int effectiveGpuLayers(bool useGpu) const {
    if (!useGpu) return 0;
    if (opts.gpuLayers > 0) return opts.gpuLayers;
    return 999;  // offload all layers
  }

  std::string effectiveServerUrl() const {
    if (!opts.serverUrl.empty()) return opts.serverUrl;
    if (const char* env = std::getenv("SNAP2EXCEL_VLM_URL")) {
      if (*env) return env;
    }
    return {};
  }

  void releaseUnlocked() {
#ifdef SNAP2EXCEL_ENABLE_LLAMA
    if (mctx) {
      mtmd_free(mctx);
      mctx = nullptr;
    }
    if (ctx) {
      llama_free(ctx);
      ctx = nullptr;
    }
    if (model) {
      llama_model_free(model);
      model = nullptr;
    }
    nativeLoaded = false;
    nativeUsingGpu = false;
#endif
#ifdef _WIN32
    if (serverProc) {
      TerminateProcess(serverProc, 0);
      WaitForSingleObject(serverProc, 2000);
      CloseHandle(serverProc);
      serverProc = nullptr;
    }
    if (serverJob) {
      CloseHandle(serverJob);
      serverJob = nullptr;
    }
    managedServerUrl.clear();
    managedUsingGpu = false;
#endif
    activeDevice = "uninitialized";
  }

#ifdef SNAP2EXCEL_ENABLE_LLAMA
  static void ensureLlamaBackendInit(const std::string& extraDir) {
    static std::once_flag once;
    std::call_once(once, [&]() {
      if (!extraDir.empty()) ggml_backend_load_all_from_path(extraDir.c_str());
#ifdef _WIN32
      const std::string exeDir = getExeDirUtf8();
      if (!exeDir.empty()) {
        ggml_backend_load_all_from_path(exeDir.c_str());
        const std::string llamaSub = joinPath(exeDir, "llama");
        if (dirExistsUtf8(llamaSub)) ggml_backend_load_all_from_path(llamaSub.c_str());
      }
#endif
      ggml_backend_load_all();
      llama_backend_init();
    });
  }

  static bool nativeGpuAvailable() {
    if (!llama_supports_gpu_offload()) return false;
    return ggml_backend_dev_by_type(GGML_BACKEND_DEVICE_TYPE_GPU) != nullptr;
  }

  bool loadNative(bool useGpu, std::string& error) {
    releaseUnlocked();
    ensureLlamaBackendInit(opts.llamaBinDir);

    if (useGpu && !nativeGpuAvailable()) {
      error = "当前 llama.cpp 运行时未检测到可用 GPU 后端（CUDA/Vulkan）。";
      return false;
    }

    llama_model_params mparams = llama_model_default_params();
    mparams.n_gpu_layers = effectiveGpuLayers(useGpu);

    model = llama_model_load_from_file(opts.modelPath.c_str(), mparams);
    if (!model) {
      error = "无法加载 VLM GGUF 模型：" + opts.modelPath;
      return false;
    }

    llama_context_params cparams = llama_context_default_params();
    cparams.n_ctx = static_cast<uint32_t>(std::max(2048, opts.nCtx));
    cparams.n_batch = 1024;
    cparams.n_ubatch = 512;
    cparams.n_threads = effectiveThreads();
    cparams.n_threads_batch = effectiveThreads();
    cparams.offload_kqv = useGpu;
    cparams.op_offload = useGpu;
    cparams.no_perf = true;

    ctx = llama_init_from_model(model, cparams);
    if (!ctx) {
      releaseUnlocked();
      error = "无法创建 llama.cpp 推理上下文（显存或内存不足）。";
      return false;
    }

    mtmd_context_params vparams = mtmd_context_params_default();
    vparams.use_gpu = useGpu;
    vparams.n_threads = effectiveThreads();
    vparams.print_timings = false;
    vparams.warmup = false;

    mctx = mtmd_init_from_file(opts.mmprojPath.c_str(), model, vparams);
    if (!mctx || !mtmd_support_vision(mctx)) {
      releaseUnlocked();
      error = "无法加载 VLM 视觉编码器（mmproj）：" + opts.mmprojPath;
      return false;
    }

    nativeLoaded = true;
    nativeUsingGpu = useGpu;
    activeDevice = useGpu ? "gpu" : "cpu";
    return true;
  }

  std::string inferNativeOnce(const cv::Mat& bgr, const std::string& userPrompt, bool isTable,
                              const ProgressFn& progress, const std::atomic<bool>* cancel) {
    checkCancel(cancel);
    cv::Mat rgb;
    cv::cvtColor(bgr, rgb, cv::COLOR_BGR2RGB);
    if (!rgb.isContinuous()) rgb = rgb.clone();

    mtmd_bitmap* bitmap = mtmd_bitmap_init(static_cast<uint32_t>(rgb.cols),
                                           static_cast<uint32_t>(rgb.rows), rgb.data);
    if (!bitmap) throw std::runtime_error("mtmd_bitmap_init 失败");

    struct BitmapGuard {
      mtmd_bitmap* p;
      ~BitmapGuard() {
        if (p) mtmd_bitmap_free(p);
      }
    } bmpGuard{bitmap};

    const char* marker = mtmd_default_marker();
    std::string fullPrompt;
    fullPrompt.reserve(256 + userPrompt.size());
    fullPrompt += "<|im_start|>system\n";
    fullPrompt += kSystemPrompt;
    fullPrompt += "<|im_end|>\n<|im_start|>user\n";
    fullPrompt += marker;
    fullPrompt += userPrompt;
    fullPrompt += "<|im_end|>\n<|im_start|>assistant\n";

    mtmd_input_chunks* chunks = mtmd_input_chunks_init();
    struct ChunksGuard {
      mtmd_input_chunks* p;
      ~ChunksGuard() {
        if (p) mtmd_input_chunks_free(p);
      }
    } chunksGuard{chunks};

    mtmd_input_text inp{};
    inp.text = fullPrompt.c_str();
    inp.text_len = fullPrompt.size();
    inp.add_special = false;
    inp.parse_special = true;

    const mtmd_bitmap* bitmaps[1] = {bitmap};
    if (mtmd_tokenize(mctx, chunks, &inp, bitmaps, 1) != 0) {
      throw std::runtime_error("mtmd_tokenize 失败（视觉输入编码错误）");
    }

    llama_memory_clear(llama_get_memory(ctx), true);
    llama_pos nPast = 0;
    const int32_t nBatch = static_cast<int32_t>(llama_n_batch(ctx));
    if (mtmd_helper_eval_chunks(mctx, ctx, chunks, 0, 0, nBatch, true, &nPast) != 0) {
      throw std::runtime_error("mtmd_helper_eval_chunks 推理失败");
    }
    checkCancel(cancel);

    const llama_vocab* vocab = llama_model_get_vocab(model);
    llama_sampler_chain_params sparams = llama_sampler_chain_default_params();
    sparams.no_perf = true;
    llama_sampler* smpl = llama_sampler_chain_init(sparams);
    struct SamplerGuard {
      llama_sampler* p;
      ~SamplerGuard() {
        if (p) llama_sampler_free(p);
      }
    } smplGuard{smpl};

    if (isTable) {
      // Matches MinerU2.5-Pro DEFAULT_SAMPLING_PARAMS["table"]:
      // presence_penalty=1.0, frequency_penalty=0.005, repeat_penalty=1.0, greedy decode.
      llama_sampler_chain_add(smpl, llama_sampler_init_penalties(llama_vocab_n_tokens(vocab), 512, 1.0f, 0.005f, 1.0f));
    }
    llama_sampler_chain_add(smpl, llama_sampler_init_greedy());

    llama_batch_ext* batch = llama_batch_ext_init(ctx);
    if (!batch) throw std::runtime_error("llama_batch_ext_init 失败");
    struct BatchGuard {
      llama_batch_ext* p;
      ~BatchGuard() {
        if (p) llama_batch_ext_free(p);
      }
    } batchGuard{batch};

    std::string output;
    output.reserve(2048);
    const int maxTokens = std::max(64, opts.maxNewTokens);
    const int ctxLimit = static_cast<int>(llama_n_ctx(ctx));
    char pieceBuf[256];

    for (int step = 0; step < maxTokens && nPast + 1 < ctxLimit; ++step) {
      checkCancel(cancel);
      const llama_token tok = llama_sampler_sample(smpl, ctx, -1);
      if (llama_vocab_is_eog(vocab, tok)) break;
      llama_sampler_accept(smpl, tok);

      const int32_t n = llama_token_to_piece(vocab, tok, pieceBuf, sizeof(pieceBuf), 0, true);
      if (n > 0) {
        output.append(pieceBuf, static_cast<size_t>(n));
      } else if (n < 0) {
        std::string big(static_cast<size_t>(-n), '\0');
        const int32_t n2 = llama_token_to_piece(vocab, tok, big.data(), -n, 0, true);
        if (n2 > 0) output.append(big.data(), static_cast<size_t>(n2));
      }

      if (progress && (step % 32 == 0)) {
        const int pct = std::min(92, 25 + (step * 65) / std::max(256, maxTokens / 2));
        progress(pct, nativeUsingGpu ? L"MinerU VLM（GPU）正在生成表格…"
                                     : L"MinerU VLM（CPU）正在生成表格…");
      }

      llama_batch_ext_clear(batch);
      const int32_t bIdx = llama_batch_ext_add_token(batch, 0, tok);
      if (bIdx < 0) throw std::runtime_error("llama_batch_ext_add_token 失败");
      llama_batch_ext_set_pos(batch, bIdx, &nPast);
      llama_batch_ext_set_output_logits(batch, bIdx, true);
      if (llama_process(ctx, LLAMA_PROCESS_TYPE_DECODE, batch) != 0) {
        throw std::runtime_error("llama_process 生成中断");
      }
      ++nPast;
    }
    return output;
  }

  std::string inferNative(const cv::Mat& bgr, const std::string& userPrompt, bool isTable,
                          const ProgressFn& progress, const std::atomic<bool>* cancel) {
    if (!nativeLoaded) {
      std::string err;
      if (opts.device == VlmDevice::Cpu) {
        if (!loadNative(false, err)) throw std::runtime_error(err);
      } else if (opts.device == VlmDevice::Gpu) {
        if (!loadNative(true, err)) throw std::runtime_error(err);
      } else {
        // Auto: prefer GPU when available, fall back seamlessly to CPU on any load error.
        if (!nativeGpuAvailable() || !loadNative(true, err)) {
          std::string cpuErr;
          if (!loadNative(false, cpuErr)) {
            throw std::runtime_error(err.empty() ? cpuErr : (err + "；CPU 回退失败：" + cpuErr));
          }
        }
      }
    }

    try {
      return inferNativeOnce(bgr, userPrompt, isTable, progress, cancel);
    } catch (const Cancelled&) {
      throw;
    } catch (const std::exception&) {
      if (opts.device == VlmDevice::Auto && nativeUsingGpu) {
        // GPU runtime failure (e.g. VRAM OOM on large table): fall back cleanly to CPU.
        std::string cpuErr;
        if (loadNative(false, cpuErr)) {
          return inferNativeOnce(bgr, userPrompt, isTable, progress, cancel);
        }
      }
      throw;
    }
  }
#endif  // SNAP2EXCEL_ENABLE_LLAMA

#ifdef _WIN32
  std::string inferOpenAiHttp(const std::string& baseUrl, const cv::Mat& bgr,
                              const std::string& userPrompt, bool isTable,
                              const std::atomic<bool>* cancel) {
    checkCancel(cancel);
    std::vector<uchar> png;
    if (!cv::imencode(".png", bgr, png)) {
      throw std::runtime_error("VLM 图片 PNG 编码失败");
    }
    const std::string dataUrl =
        "data:image/png;base64," + base64Encode(png.data(), png.size());

    json body = {
        {"model", "MinerU2.5-Pro-1.2B"},
        {"temperature", 0.0},
        {"top_p", 0.01},
        {"max_tokens", std::max(64, opts.maxNewTokens)},
        {"messages",
         json::array(
             {{{"role", "system"}, {"content", kSystemPrompt}},
              {{"role", "user"},
               {"content", json::array({
                               {{"type", "image_url"}, {"image_url", {{"url", dataUrl}}}},
                               {{"type", "text"}, {"text", userPrompt}},
                           })}}})},
    };
    if (isTable) {
      body["presence_penalty"] = 1.0;
      body["frequency_penalty"] = 0.005;
    }

    std::wstring headers = L"Content-Type: application/json\r\n";
    if (const char* apiKey = std::getenv("SNAP2EXCEL_VLM_API_KEY")) {
      if (*apiKey) headers += L"Authorization: Bearer " + widenUtf8(apiKey) + L"\r\n";
    }

    const ParsedHttpUrl parsed = parseVlmUrl(baseUrl);
    const std::wstring endpoint =
        endsWith(toLowerAscii(baseUrl), "/v1") ? L"/chat/completions" : L"/v1/chat/completions";
    const HttpResult resp =
        vlmHttpRequest(parsed, endpoint, L"POST", headers, body.dump(), 600000, cancel);
    if (resp.status < 200 || resp.status >= 300) {
      throw std::runtime_error("VLM 服务返回 HTTP " + std::to_string(resp.status) + "：" +
                               resp.body.substr(0, 240));
    }

    json j;
    try {
      j = json::parse(resp.body);
    } catch (const std::exception& e) {
      throw std::runtime_error(std::string("VLM 响应 JSON 解析失败：") + e.what());
    }
    if (!j.contains("choices") || !j["choices"].is_array() || j["choices"].empty()) {
      throw std::runtime_error("VLM 响应缺少 choices 字段");
    }
    const auto& msg = j["choices"][0]["message"];
    if (msg.contains("content") && msg["content"].is_string()) {
      return msg["content"].get<std::string>();
    }
    return {};
  }

  bool startManagedServer(const std::string& serverExe, bool useGpu,
                          const std::atomic<bool>* cancel, std::string& error) {
    releaseUnlocked();
    const int basePort = 18080 + static_cast<int>(GetCurrentProcessId() % 1000);
    const int port = basePort + (useGpu ? 0 : 1000);

    std::wstring cmd = quoteWinArg(widenUtf8(serverExe));
    cmd += L" -m " + quoteWinArg(widenUtf8(opts.modelPath));
    cmd += L" --mmproj " + quoteWinArg(widenUtf8(opts.mmprojPath));
    cmd += L" --host 127.0.0.1 --port " + std::to_wstring(port);
    cmd += L" -c " + std::to_wstring(std::max(2048, opts.nCtx));
    cmd += L" -t " + std::to_wstring(effectiveThreads());
    cmd += L" -ngl " + std::to_wstring(effectiveGpuLayers(useGpu));
    if (!useGpu) cmd += L" --no-mmproj-offload";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};

    std::wstring workDir = widenUtf8(dirName(serverExe));
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP, nullptr,
                        workDir.empty() ? nullptr : workDir.c_str(), &si, &pi)) {
      error = "无法启动 llama-server.exe（错误 " + std::to_string(GetLastError()) + "）";
      return false;
    }
    CloseHandle(pi.hThread);
    serverProc = pi.hProcess;

    // Tie child lifetime to our process via a Job Object so no orphan llama-server survives.
    serverJob = CreateJobObjectW(nullptr, nullptr);
    if (serverJob) {
      JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
      jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
      SetInformationJobObject(serverJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
      AssignProcessToJobObject(serverJob, serverProc);
    }

    managedServerUrl = "http://127.0.0.1:" + std::to_string(port);
    managedUsingGpu = useGpu;
    const ParsedHttpUrl healthUrl = parseVlmUrl(managedServerUrl);

    // Poll /health until llama-server finishes loading weights (up to 90s).
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
    while (std::chrono::steady_clock::now() < deadline) {
      checkCancel(cancel);
      DWORD exitCode = STILL_ACTIVE;
      if (GetExitCodeProcess(serverProc, &exitCode) && exitCode != STILL_ACTIVE) {
        releaseUnlocked();
        error = "llama-server.exe 启动后异常退出（退出码 " + std::to_string(exitCode) + "）";
        return false;
      }
      try {
        const HttpResult hr = vlmHttpRequest(healthUrl, L"/health", L"GET", L"", "", 2000, cancel);
        if (hr.status == 200) {
          activeDevice = useGpu ? "gpu" : "cpu";
          return true;
        }
      } catch (const Cancelled&) {
        releaseUnlocked();
        throw;
      } catch (...) {
        // Not ready yet; keep polling.
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    releaseUnlocked();
    error = "等待 llama-server.exe 加载模型超时";
    return false;
  }

  std::string inferManagedServer(const std::string& serverExe, const cv::Mat& bgr,
                                 const std::string& userPrompt, bool isTable,
                                 const ProgressFn& progress, const std::atomic<bool>* cancel) {
    if (managedServerUrl.empty()) {
      const bool gpuDllPresent = hasGpuBackendDllNear(dirName(serverExe));
      std::string err;
      if (opts.device == VlmDevice::Cpu) {
        if (progress) progress(15, L"正在启动 MinerU VLM（CPU）…");
        if (!startManagedServer(serverExe, false, cancel, err)) throw std::runtime_error(err);
      } else if (opts.device == VlmDevice::Gpu) {
        if (progress) progress(15, L"正在启动 MinerU VLM（GPU）…");
        if (!startManagedServer(serverExe, true, cancel, err)) throw std::runtime_error(err);
      } else {
        // Auto: try GPU when a GPU backend DLL is present, otherwise start directly on CPU;
        // if GPU launch fails, fall back automatically to CPU.
        bool started = false;
        if (gpuDllPresent) {
          if (progress) progress(15, L"正在启动 MinerU VLM（GPU）…");
          started = startManagedServer(serverExe, true, cancel, err);
        }
        if (!started) {
          if (progress) progress(18, L"正在启动 MinerU VLM（CPU）…");
          std::string cpuErr;
          if (!startManagedServer(serverExe, false, cancel, cpuErr)) {
            throw std::runtime_error(err.empty() ? cpuErr : (err + "；CPU 回退失败：" + cpuErr));
          }
        }
      }
    }

    try {
      if (progress) {
        progress(45, managedUsingGpu ? L"MinerU VLM（GPU）正在识别表格…"
                                     : L"MinerU VLM（CPU）正在识别表格…");
      }
      return inferOpenAiHttp(managedServerUrl, bgr, userPrompt, isTable, cancel);
    } catch (const Cancelled&) {
      throw;
    } catch (const std::exception&) {
      if (opts.device == VlmDevice::Auto && managedUsingGpu) {
        std::string cpuErr;
        if (progress) progress(25, L"GPU 推理失败，正在回退至 CPU…");
        if (startManagedServer(serverExe, false, cancel, cpuErr)) {
          return inferOpenAiHttp(managedServerUrl, bgr, userPrompt, isTable, cancel);
        }
      }
      throw;
    }
  }

  std::string inferMtmdCliOnce(const std::string& cliExe, const std::string& imgPath,
                               const std::string& userPrompt, bool isTable, bool useGpu,
                               const std::atomic<bool>* cancel) {
    std::wstring cmd = quoteWinArg(widenUtf8(cliExe));
    cmd += L" -m " + quoteWinArg(widenUtf8(opts.modelPath));
    cmd += L" --mmproj " + quoteWinArg(widenUtf8(opts.mmprojPath));
    cmd += L" --image " + quoteWinArg(widenUtf8(imgPath));
    cmd += L" -c " + std::to_wstring(std::max(2048, opts.nCtx));
    cmd += L" -n " + std::to_wstring(std::max(64, opts.maxNewTokens));
    cmd += L" -t " + std::to_wstring(effectiveThreads());
    cmd += L" -ngl " + std::to_wstring(effectiveGpuLayers(useGpu));
    if (!useGpu) cmd += L" --no-mmproj-offload";
    cmd += L" --temp 0 --top-k 1 --top-p 0.01 --no-display-prompt";
    if (isTable) cmd += L" --presence-penalty 1.0 --frequency-penalty 0.005";
    cmd += L" -sys " + quoteWinArg(widenUtf8(kSystemPrompt));
    cmd += L" -p " + quoteWinArg(widenUtf8(trimAscii(userPrompt)));

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE outRead = nullptr;
    HANDLE outWrite = nullptr;
    if (!CreatePipe(&outRead, &outWrite, &sa, 0)) {
      throw std::runtime_error("创建 llama-mtmd-cli 管道失败");
    }
    SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = outWrite;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};

    std::wstring workDir = widenUtf8(dirName(cliExe));
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    const BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW, nullptr,
                                   workDir.empty() ? nullptr : workDir.c_str(), &si, &pi);
    CloseHandle(outWrite);
    if (!ok) {
      CloseHandle(outRead);
      throw std::runtime_error("无法启动 llama-mtmd-cli.exe（错误 " +
                               std::to_string(GetLastError()) + "）");
    }
    CloseHandle(pi.hThread);

    std::string stdoutText;
    char buf[4096];
    for (;;) {
      if (cancel && cancel->load()) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(outRead);
        CloseHandle(pi.hProcess);
        throw Cancelled();
      }
      DWORD avail = 0;
      if (PeekNamedPipe(outRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
        DWORD read = 0;
        if (ReadFile(outRead, buf, std::min<DWORD>(avail, sizeof(buf)), &read, nullptr) &&
            read > 0) {
          stdoutText.append(buf, read);
        }
        continue;
      }
      const DWORD wait = WaitForSingleObject(pi.hProcess, 50);
      if (wait == WAIT_OBJECT_0) {
        DWORD read = 0;
        while (ReadFile(outRead, buf, sizeof(buf), &read, nullptr) && read > 0) {
          stdoutText.append(buf, read);
        }
        break;
      }
    }

    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(outRead);
    CloseHandle(pi.hProcess);
    if (exitCode != 0) {
      throw std::runtime_error("llama-mtmd-cli.exe 推理失败（退出码 " +
                               std::to_string(exitCode) + "）");
    }
    activeDevice = useGpu ? "gpu" : "cpu";
    return stdoutText;
  }

  std::string inferMtmdCli(const std::string& cliExe, const cv::Mat& bgr,
                           const std::string& userPrompt, bool isTable,
                           const ProgressFn& progress, const std::atomic<bool>* cancel) {
    wchar_t tmpDir[MAX_PATH];
    if (GetTempPathW(MAX_PATH, tmpDir) == 0) {
      throw std::runtime_error("无法获取系统临时目录");
    }
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::wstring tmpPath = std::wstring(tmpDir) + L"snap2excel_vlm_" +
                                 std::to_wstring(GetCurrentProcessId()) + L"_" +
                                 std::to_wstring(stamp) + L".png";
    struct TempFileGuard {
      std::wstring p;
      ~TempFileGuard() { DeleteFileW(p.c_str()); }
    } tmpGuard{tmpPath};

    std::vector<uchar> png;
    if (!cv::imencode(".png", bgr, png)) throw std::runtime_error("VLM 临时图片编码失败");
    {
      FILE* fp = _wfopen(tmpPath.c_str(), L"wb");
      if (!fp) throw std::runtime_error("无法写入 VLM 临时图片");
      const size_t written = std::fwrite(png.data(), 1, png.size(), fp);
      std::fclose(fp);
      if (written != png.size()) throw std::runtime_error("写入 VLM 临时图片不完整");
    }

    const std::string tmpUtf8 = narrowUtf8(tmpPath);
    const bool gpuDllPresent = hasGpuBackendDllNear(dirName(cliExe));
    if (opts.device == VlmDevice::Cpu) {
      if (progress) progress(40, L"MinerU VLM（CPU）正在识别表格…");
      return inferMtmdCliOnce(cliExe, tmpUtf8, userPrompt, isTable, false, cancel);
    }
    if (opts.device == VlmDevice::Gpu) {
      if (progress) progress(40, L"MinerU VLM（GPU）正在识别表格…");
      return inferMtmdCliOnce(cliExe, tmpUtf8, userPrompt, isTable, true, cancel);
    }
    if (gpuDllPresent) {
      try {
        if (progress) progress(40, L"MinerU VLM（GPU）正在识别表格…");
        return inferMtmdCliOnce(cliExe, tmpUtf8, userPrompt, isTable, true, cancel);
      } catch (const Cancelled&) {
        throw;
      } catch (...) {
        if (progress) progress(45, L"GPU 推理失败，正在回退至 CPU…");
      }
    } else if (progress) {
      progress(40, L"MinerU VLM（CPU）正在识别表格…");
    }
    return inferMtmdCliOnce(cliExe, tmpUtf8, userPrompt, isTable, false, cancel);
  }
#endif  // _WIN32

  std::string runPrompt(const cv::Mat& bgr, const std::string& userPrompt, bool isTable,
                        const ProgressFn& progress, const std::atomic<bool>* cancel) {
    checkCancel(cancel);
    const std::string extUrl = effectiveServerUrl();
#ifdef _WIN32
    if (!extUrl.empty()) {
      activeDevice = "remote";
      if (progress) progress(40, L"正在请求远程 VLM 服务…");
      return inferOpenAiHttp(extUrl, bgr, userPrompt, isTable, cancel);
    }
#endif

    std::string modelErr;
    if (!resolveVlmModelFiles(modelsRoot, opts, modelErr)) {
      throw std::runtime_error(modelErr);
    }

#ifdef SNAP2EXCEL_ENABLE_LLAMA
    return inferNative(bgr, userPrompt, isTable, progress, cancel);
#elif defined(_WIN32)
    const std::string serverExe = findExecutable("llama-server.exe", opts.llamaBinDir, modelsRoot);
    if (!serverExe.empty()) {
      return inferManagedServer(serverExe, bgr, userPrompt, isTable, progress, cancel);
    }
    const std::string cliExe = findExecutable("llama-mtmd-cli.exe", opts.llamaBinDir, modelsRoot);
    if (!cliExe.empty()) {
      return inferMtmdCli(cliExe, bgr, userPrompt, isTable, progress, cancel);
    }
    throw std::runtime_error(
        "未找到 llama.cpp 运行时（llama-server.exe 或 llama-mtmd-cli.exe）。请运行 "
        "\"python tools/fetch_llama.py --backend cpu\"（或 vulkan / cuda）下载运行时，"
        "或通过 --llama-dir / --vlm-url 指定。");
#else
    (void)bgr;
    (void)userPrompt;
    (void)isTable;
    (void)progress;
    throw std::runtime_error("当前构建未启用 llama.cpp VLM 后端。");
#endif
  }
};

// ---------------------------------------------------------------------------
// VlmEngine public interface
// ---------------------------------------------------------------------------
VlmEngine::VlmEngine(const VlmOptions& opts, const std::string& modelsRoot, int defaultCpuThreads)
    : impl_(std::make_unique<Impl>()) {
  impl_->opts = opts;
  impl_->modelsRoot = modelsRoot;
  impl_->defaultCpuThreads = std::max(1, defaultCpuThreads);
}

VlmEngine::~VlmEngine() = default;

void VlmEngine::release() {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->releaseUnlocked();
}

std::string VlmEngine::activeDeviceLabel() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->activeDevice;
}

std::vector<TableResult> VlmEngine::recognizeTables(const cv::Mat& bgr, bool isPdfPage,
                                                    const std::string& tableClsTag,
                                                    const ProgressFn& progress,
                                                    const std::atomic<bool>* cancel) {
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (bgr.empty()) throw std::runtime_error("VLM 输入图像为空");
  checkCancel(cancel);

  auto report = [&](int pct, const wchar_t* stage) {
    if (progress) progress(pct, stage);
  };

  // For full PDF pages, run MinerU2.5's two-step pipeline:
  //   Step 1: Layout Detection on downsampled page (<= 1036*1036) to locate table regions
  //           and rotation angles.
  //   Step 2: Table Recognition on each cropped table (falls back to whole page if layout
  //           detects no explicit table region).
  if (isPdfPage) {
    report(10, L"MinerU VLM 正在检测页面表格区域…");
    const cv::Mat layoutImg = resizeForVlm(bgr, 1036 * 1036);
    std::vector<VlmLayoutBlock> tableBlocks;
    try {
      const std::string layoutRaw =
          impl_->runPrompt(layoutImg, kLayoutPrompt, false, nullptr, cancel);
      const auto allBlocks = parseLayoutBlocks(layoutRaw);
      for (const auto& b : allBlocks) {
        if (b.type == "table") tableBlocks.push_back(b);
      }
    } catch (const Cancelled&) {
      throw;
    } catch (...) {
      // Layout pass is best-effort; fall through to whole-page Table Recognition.
      tableBlocks.clear();
    }

    if (!tableBlocks.empty()) {
      std::vector<TableResult> results;
      results.reserve(tableBlocks.size());
      for (size_t i = 0; i < tableBlocks.size(); ++i) {
        checkCancel(cancel);
        const auto& blk = tableBlocks[i];
        const int padX = std::max(4, static_cast<int>(bgr.cols * 0.005));
        const int padY = std::max(4, static_cast<int>(bgr.rows * 0.005));
        const int x0 = std::max(0, static_cast<int>(std::floor(blk.x0 * bgr.cols)) - padX);
        const int y0 = std::max(0, static_cast<int>(std::floor(blk.y0 * bgr.rows)) - padY);
        const int x1 = std::min(bgr.cols, static_cast<int>(std::ceil(blk.x1 * bgr.cols)) + padX);
        const int y1 = std::min(bgr.rows, static_cast<int>(std::ceil(blk.y1 * bgr.rows)) + padY);
        if (x1 - x0 < 16 || y1 - y0 < 16) continue;

        cv::Mat crop = bgr(cv::Rect(x0, y0, x1 - x0, y1 - y0)).clone();
        crop = rotateImageUpright(crop, blk.rotateDeg);
        crop = resizeForVlm(crop, 1280 * 1280);

        const int pctStart = 20 + static_cast<int>((i * 72) / tableBlocks.size());
        const int pctEnd = 20 + static_cast<int>(((i + 1) * 72) / tableBlocks.size());
        ProgressFn subProg;
        if (progress) {
          subProg = [&, pctStart, pctEnd](int subPct, const std::wstring& st) {
            const int mapped = pctStart + (subPct * (pctEnd - pctStart)) / 100;
            progress(mapped, st);
          };
        }

        const std::string raw = impl_->runPrompt(crop, kTablePrompt, true, subProg, cancel);
        const std::string html = convertOtslToHtml(raw);
        if (html.empty()) continue;
        TableResult trRes =
            buildTableResultFromVlmHtml(html, crop.cols, crop.rows, tableClsTag);
        if (!trRes.grid.empty()) results.push_back(std::move(trRes));
      }
      if (!results.empty()) {
        report(100, L"识别完成");
        return results;
      }
    }
  }

  // Direct single-table recognition (images / screenshots, or PDF page fallback).
  report(15, L"MinerU VLM 正在识别表格…");
  const cv::Mat tableImg = resizeForVlm(bgr, 1280 * 1280);
  const std::string raw = impl_->runPrompt(tableImg, kTablePrompt, true, progress, cancel);
  report(95, L"正在解析 VLM 表格结构…");
  const std::string html = convertOtslToHtml(raw);
  if (html.empty()) {
    throw std::runtime_error("MinerU VLM 未输出有效表格（OTSL/HTML 为空）");
  }
  TableResult res = buildTableResultFromVlmHtml(html, tableImg.cols, tableImg.rows, tableClsTag);
  report(100, L"识别完成");
  return {std::move(res)};
}

}  // namespace mineru
}  // namespace tr
