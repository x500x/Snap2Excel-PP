#include "tencent_ocr.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <ctime>
#include <stdexcept>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "http_client.h"
#include "win_path.h"

namespace tr {
namespace {

using json = nlohmann::json;

constexpr const wchar_t* kHost = L"ocr.tencentcloudapi.com";
constexpr const char* kContentType = "application/json; charset=utf-8";
constexpr const char* kHostName = "ocr.tencentcloudapi.com";

// ---------------------------------------------------------------------------
// Crypto: SHA-256 / HMAC-SHA256 via Windows CNG (no OpenSSL dependency)
// ---------------------------------------------------------------------------

std::string toHex(const unsigned char* data, size_t len) {
  static const char* digits = "0123456789abcdef";
  std::string out;
  out.resize(len * 2);
  for (size_t i = 0; i < len; ++i) {
    out[i * 2] = digits[data[i] >> 4];
    out[i * 2 + 1] = digits[data[i] & 0x0F];
  }
  return out;
}

std::vector<unsigned char> sha256Raw(const std::string& data) {
  BCRYPT_ALG_HANDLE alg = nullptr;
  NTSTATUS st = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
  if (st < 0) throw std::runtime_error("SHA-256 初始化失败");
  DWORD objLen = 0, cb = 0;
  if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&objLen, sizeof(objLen), &cb, 0) < 0) {
    BCryptCloseAlgorithmProvider(alg, 0);
    throw std::runtime_error("SHA-256 初始化失败");
  }
  std::vector<UCHAR> obj(objLen ? objLen : 1);
  BCRYPT_HASH_HANDLE hash = nullptr;
  st = BCryptCreateHash(alg, &hash, obj.data(), (ULONG)obj.size(), nullptr, 0, 0);
  if (st < 0) {
    BCryptCloseAlgorithmProvider(alg, 0);
    throw std::runtime_error("SHA-256 初始化失败");
  }
  std::vector<unsigned char> out(32);
  st = BCryptHashData(hash, (PUCHAR)data.data(), (ULONG)data.size(), 0);
  if (st >= 0) st = BCryptFinishHash(hash, out.data(), (ULONG)out.size(), 0);
  BCryptDestroyHash(hash);
  BCryptCloseAlgorithmProvider(alg, 0);
  if (st < 0) throw std::runtime_error("SHA-256 计算失败");
  return out;
}

std::string sha256Hex(const std::string& data) {
  const auto d = sha256Raw(data);
  return toHex(d.data(), d.size());
}

std::vector<unsigned char> hmacSha256Raw(const std::string& key, const std::string& data) {
  BCRYPT_ALG_HANDLE alg = nullptr;
  NTSTATUS st = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr,
                                            BCRYPT_ALG_HANDLE_HMAC_FLAG);
  if (st < 0) throw std::runtime_error("HMAC 初始化失败");
  DWORD objLen = 0, cb = 0;
  if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&objLen, sizeof(objLen), &cb, 0) < 0) {
    BCryptCloseAlgorithmProvider(alg, 0);
    throw std::runtime_error("HMAC 初始化失败");
  }
  std::vector<UCHAR> obj(objLen ? objLen : 1);
  BCRYPT_HASH_HANDLE hash = nullptr;
  st = BCryptCreateHash(alg, &hash, obj.data(), (ULONG)obj.size(), (PUCHAR)key.data(),
                        (ULONG)key.size(), 0);
  if (st < 0) {
    BCryptCloseAlgorithmProvider(alg, 0);
    throw std::runtime_error("HMAC 初始化失败");
  }
  std::vector<unsigned char> out(32);
  st = BCryptHashData(hash, (PUCHAR)data.data(), (ULONG)data.size(), 0);
  if (st >= 0) st = BCryptFinishHash(hash, out.data(), (ULONG)out.size(), 0);
  BCryptDestroyHash(hash);
  BCryptCloseAlgorithmProvider(alg, 0);
  if (st < 0) throw std::runtime_error("HMAC 计算失败");
  return out;
}

std::string hmacSha256(const std::string& key, const std::string& data) {
  const auto d = hmacSha256Raw(key, data);
  return std::string(reinterpret_cast<const char*>(d.data()), d.size());
}

std::string buildAuthorization(const std::string& secretId, const std::string& secretKey,
                               long long timestamp, const std::string& date,
                               const std::string& payload) {
  const std::string service = "ocr";
  std::string canonical = "POST\n/\n\n";
  canonical += "content-type:";
  canonical += kContentType;
  canonical += "\nhost:";
  canonical += kHostName;
  canonical += "\n\ncontent-type;host\n";
  canonical += sha256Hex(payload);

  const std::string scope = date + "/" + service + "/tc3_request";
  std::string toSign = "TC3-HMAC-SHA256\n";
  toSign += std::to_string(timestamp);
  toSign += "\n";
  toSign += scope;
  toSign += "\n";
  toSign += sha256Hex(canonical);

  const std::string secretDate = hmacSha256("TC3" + secretKey, date);
  const std::string secretService = hmacSha256(secretDate, service);
  const std::string secretSigning = hmacSha256(secretService, "tc3_request");
  const auto signatureRaw = hmacSha256Raw(secretSigning, toSign);
  const std::string signature = toHex(signatureRaw.data(), signatureRaw.size());

  return "TC3-HMAC-SHA256 Credential=" + secretId + "/" + scope +
         ", SignedHeaders=content-type;host, Signature=" + signature;
}

// ---------------------------------------------------------------------------
// Base64 / image encoding
// ---------------------------------------------------------------------------

std::string base64Encode(const unsigned char* data, size_t len) {
  static const char* table =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  size_t i = 0;
  for (; i + 2 < len; i += 3) {
    unsigned int n = ((unsigned)data[i] << 16) | ((unsigned)data[i + 1] << 8) | data[i + 2];
    out.push_back(table[(n >> 18) & 0x3F]);
    out.push_back(table[(n >> 12) & 0x3F]);
    out.push_back(table[(n >> 6) & 0x3F]);
    out.push_back(table[n & 0x3F]);
  }
  if (i < len) {
    unsigned int n = (unsigned)data[i] << 16;
    if (i + 1 < len) n |= (unsigned)data[i + 1] << 8;
    out.push_back(table[(n >> 18) & 0x3F]);
    out.push_back(table[(n >> 12) & 0x3F]);
    out.push_back(i + 1 < len ? table[(n >> 6) & 0x3F] : '=');
    out.push_back('=');
  }
  return out;
}

size_t base64Length(size_t bytes) { return ((bytes + 2) / 3) * 4; }

std::string encodeImageBase64(const cv::Mat& bgr, size_t limit,
                              const std::atomic<bool>* cancel) {
  std::vector<uchar> buf;
  cv::imencode(".png", bgr, buf, {cv::IMWRITE_PNG_COMPRESSION, 9});
  if (base64Length(buf.size()) <= limit)
    return base64Encode(buf.data(), buf.size());

  for (int q : {92, 85, 78, 70, 62, 55}) {
    http::checkCancel(cancel);
    cv::imencode(".jpg", bgr, buf, {cv::IMWRITE_JPEG_QUALITY, q});
    if (base64Length(buf.size()) <= limit)
      return base64Encode(buf.data(), buf.size());
  }

  cv::Mat scaled = bgr;
  while (scaled.cols >= 320 && scaled.rows >= 320) {
    http::checkCancel(cancel);
    cv::resize(scaled, scaled, cv::Size(), 0.85, 0.85, cv::INTER_AREA);
    for (int q : {85, 75, 65}) {
      cv::imencode(".jpg", scaled, buf, {cv::IMWRITE_JPEG_QUALITY, q});
      if (base64Length(buf.size()) <= limit)
        return base64Encode(buf.data(), buf.size());
    }
  }
  throw std::runtime_error("图片过大，无法压缩到腾讯云接口限制");
}

// ---------------------------------------------------------------------------
// Response -> TableResult
// ---------------------------------------------------------------------------

std::string utcDate(std::time_t t) {
  std::tm tm{};
  gmtime_s(&tm, &t);
  char buf[16] = {};
  std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tm);
  return buf;
}

int intField(const json& j, const char* key) {
  if (!j.contains(key)) return -1;
  const auto& v = j[key];
  if (v.is_number_integer()) return v.get<int>();
  if (v.is_number()) return (int)v.get<double>();
  return -1;
}

std::string stringField(const json& j, const char* key) {
  if (!j.contains(key) || !j[key].is_string()) return {};
  return j[key].get<std::string>();
}

std::string toLower(std::string s) {
  for (char& c : s) c = (char)std::tolower((unsigned char)c);
  return s;
}

// The API returns cell text with inline HTML: a line break inside a cell arrives
// as <br> (and occasionally <br/> or <BR />). The break is part of the source
// cell's layout, so it becomes a real '\n' rather than being flattened -- the
// writer turns it into a wrapped, multi-line cell. Anything that is not a <br>
// tag is left untouched, so text that merely contains angle brackets (e.g.
// "完成率<100%") survives.
std::string replaceBrWithNewline(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '<') {
      const size_t end = in.find('>', i + 1);
      if (end != std::string::npos) {
        size_t nameBegin = i + 1;
        if (nameBegin < end && in[nameBegin] == '/') ++nameBegin;
        size_t nameEnd = nameBegin;
        while (nameEnd < end && std::isalnum((unsigned char)in[nameEnd])) ++nameEnd;
        bool attrsOnly = true;
        for (size_t k = nameEnd; k < end; ++k) {
          const char c = in[k];
          attrsOnly = std::isalnum((unsigned char)c) || c == ' ' || c == '=' || c == '"' ||
                      c == '\'' || c == '/';
          if (!attrsOnly) break;
        }
        if (attrsOnly && toLower(in.substr(nameBegin, nameEnd - nameBegin)) == "br") {
          // Drop the padding around the tag so "a <br> b" -> "a\nb", and never
          // emit a break at the start or end of the text.
          while (!out.empty() && out.back() == ' ') out.pop_back();
          if (!out.empty() && out.back() != '\n') out += '\n';
          i = end;
          while (i + 1 < in.size() && in[i + 1] == ' ') ++i;
          continue;
        }
      }
    }
    out += in[i];
  }
  while (!out.empty() && (out.back() == ' ' || out.back() == '\n')) out.pop_back();
  return out;
}

std::string normalizeText(std::string s) {
  s = replaceBrWithNewline(s);
  // Line breaks are cell content; every other control whitespace is flattened.
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (c == '\r') {
      if (i + 1 < s.size() && s[i + 1] == '\n') continue;  // CRLF -> LF
      c = '\n';
    } else if (c == '\t') {
      c = ' ';
    }
    out += c;
  }
  return out;
}

std::string cellText(const json& c) {
  std::string text = stringField(c, "Text");
  if (text.empty()) text = stringField(c, "DetectedText");
  if (text.empty() && c.contains("TextDetections") && c["TextDetections"].is_array()) {
    for (const auto& item : c["TextDetections"]) {
      if (item.is_object()) {
        std::string part = stringField(item, "DetectedText");
        if (part.empty()) part = stringField(item, "Text");
        if (!part.empty()) {
          if (!text.empty()) text += ' ';
          text += part;
        }
      }
    }
  }
  return normalizeText(std::move(text));
}

struct CellRec {
  int r1 = 0, r2 = 0, c1 = 0, c2 = 0;
  std::string text;
  bool hasPoly = false;
  double x1 = 0, y1 = 0, x2 = 0, y2 = 0;
};

// Builds one table from a flat cell array. Returns false when no cell has usable
// coordinates (v1 can return only -1 header cells).
bool buildTable(const json& cells, const std::string& cls, TableResult* out) {
  std::vector<CellRec> valid;
  int rows = 0, cols = 0;
  for (const auto& c : cells) {
    if (!c.is_object()) continue;
    CellRec rec;
    rec.r1 = intField(c, "RowTl");
    rec.r2 = intField(c, "RowBr");
    rec.c1 = intField(c, "ColTl");
    rec.c2 = intField(c, "ColBr");
    if (rec.r1 < 0 || rec.c1 < 0 || rec.r2 <= rec.r1 || rec.c2 <= rec.c1) continue;
    rec.text = cellText(c);
    if (c.contains("Polygon") && c["Polygon"].is_array() && !c["Polygon"].empty()) {
      double minX = 1e300, minY = 1e300, maxX = -1e300, maxY = -1e300;
      bool any = false;
      for (const auto& p : c["Polygon"]) {
        if (!p.is_object() || !p.contains("X") || !p.contains("Y")) continue;
        const auto& px = p["X"];
        const auto& py = p["Y"];
        if (!px.is_number() || !py.is_number()) continue;
        const double x = px.get<double>(), y = py.get<double>();
        minX = std::min(minX, x);
        minY = std::min(minY, y);
        maxX = std::max(maxX, x);
        maxY = std::max(maxY, y);
        any = true;
      }
      if (any) {
        rec.hasPoly = true;
        rec.x1 = minX;
        rec.y1 = minY;
        rec.x2 = maxX;
        rec.y2 = maxY;
      }
    }
    rows = std::max(rows, rec.r2);
    cols = std::max(cols, rec.c2);
    valid.push_back(std::move(rec));
  }
  if (valid.empty() || rows <= 0 || cols <= 0) return false;

  TableResult t;
  t.tableCls = cls;
  t.grid.assign((size_t)rows, std::vector<std::string>((size_t)cols));
  t.spans.assign((size_t)rows, std::vector<CellSpan>((size_t)cols));
  std::vector<std::vector<bool>> occupied((size_t)rows, std::vector<bool>((size_t)cols, false));

  std::vector<double> xSum((size_t)cols + 1, 0.0), xCnt((size_t)cols + 1, 0.0);
  std::vector<double> ySum((size_t)rows + 1, 0.0), yCnt((size_t)rows + 1, 0.0);
  bool hasX = false, hasY = false;

  for (const auto& cell : valid) {
    bool conflict = false;
    for (int r = cell.r1; r < cell.r2 && !conflict; ++r)
      for (int c = cell.c1; c < cell.c2; ++c)
        if (occupied[(size_t)r][(size_t)c]) {
          conflict = true;
          break;
        }
    if (conflict) continue;

    for (int r = cell.r1; r < cell.r2; ++r)
      for (int c = cell.c1; c < cell.c2; ++c) occupied[(size_t)r][(size_t)c] = true;

    t.grid[(size_t)cell.r1][(size_t)cell.c1] = cell.text;
    CellSpan& anchor = t.spans[(size_t)cell.r1][(size_t)cell.c1];
    anchor.rowspan = cell.r2 - cell.r1;
    anchor.colspan = cell.c2 - cell.c1;
    for (int r = cell.r1; r < cell.r2; ++r) {
      for (int c = cell.c1; c < cell.c2; ++c) {
        if (r == cell.r1 && c == cell.c1) continue;
        t.spans[(size_t)r][(size_t)c].anchorRow = cell.r1;
        t.spans[(size_t)r][(size_t)c].anchorCol = cell.c1;
      }
    }

    if (cell.hasPoly) {
      hasX = true;
      hasY = true;
      xSum[(size_t)cell.c1] += cell.x1;
      xCnt[(size_t)cell.c1] += 1;
      xSum[(size_t)cell.c2] += cell.x2;
      xCnt[(size_t)cell.c2] += 1;
      ySum[(size_t)cell.r1] += cell.y1;
      yCnt[(size_t)cell.r1] += 1;
      ySum[(size_t)cell.r2] += cell.y2;
      yCnt[(size_t)cell.r2] += 1;
    }
  }

  auto resolve = [](int count, const std::vector<double>& sum, const std::vector<double>& cnt) {
    std::vector<double> b((size_t)count + 1, 0.0);
    for (int i = 0; i <= count; ++i) b[(size_t)i] = cnt[(size_t)i] > 0 ? sum[(size_t)i] / cnt[(size_t)i] : 0.0;
    for (int i = 0; i <= count; ++i) {
      if (cnt[(size_t)i] > 0) continue;
      int lo = i - 1, hi = i + 1;
      while (lo >= 0 && cnt[(size_t)lo] == 0) --lo;
      while (hi <= count && cnt[(size_t)hi] == 0) ++hi;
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

  if (hasX) {
    const std::vector<double> bx = resolve(cols, xSum, xCnt);
    t.colPx.resize((size_t)cols);
    for (int c = 0; c < cols; ++c)
      t.colPx[(size_t)c] = std::max(8.0, bx[(size_t)c + 1] - bx[(size_t)c]);
  }
  if (hasY) {
    const std::vector<double> by = resolve(rows, ySum, yCnt);
    t.rowPx.resize((size_t)rows);
    for (int r = 0; r < rows; ++r)
      t.rowPx[(size_t)r] = std::max(8.0, by[(size_t)r + 1] - by[(size_t)r]);
  }

  *out = std::move(t);
  return true;
}

void sleepWithCancel(std::chrono::milliseconds total, const std::atomic<bool>* cancel) {
  const auto end = std::chrono::steady_clock::now() + total;
  while (std::chrono::steady_clock::now() < end) {
    http::checkCancel(cancel);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

std::string apiError(const std::string& code, const std::string& message, DWORD status) {
  std::string s = "腾讯云识别失败：";
  s += message.empty() ? "未知错误" : message;
  if (!code.empty()) s += "（" + code + "）";
  if (status != 200) s += "，HTTP " + std::to_string(status);
  return s;
}

bool isRetryableCode(const std::string& code) {
  return code.rfind("RequestLimitExceeded", 0) == 0 || code == "LimitExceeded" ||
         code == "InternalError" || code == "ServiceUnavailable";
}

}  // namespace

TencentOcr::TencentOcr(TencentConfig cfg) : cfg_(std::move(cfg)) {
  cfg_.version = toLower(cfg_.version);
}

std::vector<TableResult> TencentOcr::run(const cv::Mat& bgr,
                                         const ProgressFn& progress,
                                         const std::atomic<bool>* cancel) const {
  auto report = [&](int pct, const wchar_t* stage) {
    if (progress) progress(pct, stage);
  };

  if (cfg_.secretId.empty() || cfg_.secretKey.empty())
    throw std::runtime_error("未配置腾讯云 SecretId / SecretKey");

  const char* action = nullptr;
  size_t limit = 0;
  if (cfg_.version == "v3") {
    action = "RecognizeTableAccurateOCR";
    limit = (size_t)10 * 1024 * 1024;
  } else if (cfg_.version == "v2") {
    action = "RecognizeTableOCR";
    limit = (size_t)7 * 1024 * 1024;
  } else if (cfg_.version == "v1") {
    action = "TableOCR";
    limit = (size_t)3 * 1024 * 1024;
  } else {
    throw std::runtime_error("未知的腾讯云表格识别版本：" + cfg_.version);
  }

  report(10, L"编码图片");
  const std::string imageBase64 = encodeImageBase64(bgr, limit, cancel);
  http::checkCancel(cancel);

  json body;
  body["ImageBase64"] = imageBase64;
  if (cfg_.version == "v3") {
    body["UseNewModel"] = true;
    body["EnableTableCellCoord"] = true;
  }
  const std::string payload = body.dump();

  report(40, L"提交腾讯云识别");
  const http::Url url{kHost, L"/", true};
  json response;
  for (int attempt = 0;; ++attempt) {
    http::checkCancel(cancel);
    const std::time_t now = std::time(nullptr);
    const long long timestamp = (long long)now;
    const std::string date = utcDate(now);
    const std::string auth =
        buildAuthorization(cfg_.secretId, cfg_.secretKey, timestamp, date, payload);

    std::wstring headers = L"Content-Type: application/json; charset=utf-8\r\n";
    headers += L"X-TC-Action: " + widenUtf8(action) + L"\r\n";
    headers += L"X-TC-Version: 2018-11-19\r\n";
    headers += L"X-TC-Timestamp: " + widenUtf8(std::to_string(timestamp)) + L"\r\n";
    if (!cfg_.region.empty()) headers += L"X-TC-Region: " + widenUtf8(cfg_.region) + L"\r\n";
    headers += L"Authorization: " + widenUtf8(auth) + L"\r\n";

    const http::HttpResponse resp = http::httpRequest(url, L"POST", headers, payload, cancel);
    bool parsed = false;
    try {
      response = json::parse(resp.body);
      parsed = true;
    } catch (...) {
      parsed = false;
    }

    if (resp.status == 200 && parsed && response.contains("Response") &&
        response["Response"].is_object()) {
      const json& r = response["Response"];
      if (r.contains("Error") && r["Error"].is_object()) {
        const std::string code = r["Error"].value("Code", std::string());
        const std::string message = r["Error"].value("Message", std::string());
        if (isRetryableCode(code) && attempt < 3) {
          report(40, L"腾讯云限频，正在重试");
          sleepWithCancel(std::chrono::milliseconds(500 * (1 << attempt)), cancel);
          continue;
        }
        throw std::runtime_error(apiError(code, message, resp.status));
      }
      break;
    }

    if ((resp.status == 429 || resp.status >= 500) && attempt < 3) {
      report(40, L"腾讯云繁忙，正在重试");
      sleepWithCancel(std::chrono::milliseconds(500 * (1 << attempt)), cancel);
      continue;
    }
    if (!parsed)
      throw std::runtime_error("腾讯云返回了无法解析的响应 (HTTP " +
                               std::to_string(resp.status) + ")");
    throw std::runtime_error(apiError("", "", resp.status));
  }

  report(80, L"解析腾讯云结果");
  const json& r = response["Response"];
  const std::string cls = "tencent-" + cfg_.version;
  std::vector<TableResult> tables;

  if (cfg_.version == "v1") {
    if (!r.contains("TextDetections") || !r["TextDetections"].is_array())
      throw std::runtime_error("腾讯云未返回 TextDetections");
    TableResult t;
    if (buildTable(r["TextDetections"], cls, &t)) tables.push_back(std::move(t));
  } else {
    if (!r.contains("TableDetections") || !r["TableDetections"].is_array())
      throw std::runtime_error("腾讯云未返回单元格坐标（TableDetections 为空）");
    for (const auto& det : r["TableDetections"]) {
      if (!det.is_object() || !det.contains("Cells") || !det["Cells"].is_array()) continue;
      TableResult t;
      if (buildTable(det["Cells"], cls, &t)) tables.push_back(std::move(t));
    }
  }

  if (tables.empty())
    throw std::runtime_error("腾讯云未返回可用的单元格坐标，请改用 V2 / V3 或检查图片");
  report(100, L"腾讯云识别完成");
  return tables;
}

}  // namespace tr
