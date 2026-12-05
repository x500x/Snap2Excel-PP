#include "cloud_ocr.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>

#include <opencv2/imgcodecs.hpp>

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <thread>

#include <nlohmann/json.hpp>

#include "recognizer.h"  // Cancelled

namespace tr {
namespace {

using json = nlohmann::json;

constexpr const wchar_t* kApiHost = L"paddleocr.aistudio-app.com";
constexpr const wchar_t* kJobsPath = L"/api/v2/ocr/jobs";

std::wstring utf8ToWide(const std::string& s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring out(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n);
  return out;
}

void checkCancel(const std::atomic<bool>* cancel) {
  if (cancel && cancel->load()) throw Cancelled();
}

struct WinHttpHandle {
  HINTERNET h = nullptr;
  ~WinHttpHandle() {
    if (h) WinHttpCloseHandle(h);
  }
  WinHttpHandle() = default;
  WinHttpHandle(const WinHttpHandle&) = delete;
  WinHttpHandle& operator=(const WinHttpHandle&) = delete;
};

struct HttpResponse {
  DWORD status = 0;
  std::string body;
};

struct Url {
  std::wstring host;
  std::wstring path;
  bool secure = true;
};

Url parseUrl(const std::string& url) {
  std::wstring w = utf8ToWide(url);
  size_t scheme = w.find(L"://");
  if (scheme == std::wstring::npos) throw std::runtime_error("无效的云端结果 URL");
  size_t hostStart = scheme + 3;
  size_t pathStart = w.find(L'/', hostStart);
  if (pathStart == std::wstring::npos) pathStart = w.size();
  Url u;
  u.host = w.substr(hostStart, pathStart - hostStart);
  u.path = pathStart < w.size() ? w.substr(pathStart) : L"/";
  u.secure = w.compare(0, 5, L"https") == 0;
  if (u.host.empty()) throw std::runtime_error("无效的云端结果 URL");
  return u;
}

HttpResponse httpRequest(const Url& url, const std::wstring& method, const std::wstring& headers,
                         const std::string& body, const std::atomic<bool>* cancel) {
  WinHttpHandle session, connect, request;
  session.h = WinHttpOpen(L"table_rec/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (!session.h) throw std::runtime_error("WinHTTP 初始化失败");
  WinHttpSetTimeouts(session.h, 30000, 30000, 60000, 60000);

  connect.h = WinHttpConnect(session.h, url.host.c_str(),
                             url.secure ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT,
                             0);
  if (!connect.h) throw std::runtime_error("无法连接云端服务");

  request.h = WinHttpOpenRequest(connect.h, method.c_str(), url.path.c_str(), nullptr,
                                 WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                 url.secure ? WINHTTP_FLAG_SECURE : 0);
  if (!request.h) throw std::runtime_error("无法创建云端请求");
  DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
  WinHttpSetOption(request.h, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect));

  checkCancel(cancel);
  LPCWSTR hdr = headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str();
  DWORD hdrLen = headers.empty() ? 0 : (DWORD)-1L;
  LPVOID data = body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)body.data();
  if (!WinHttpSendRequest(request.h, hdr, hdrLen, data, (DWORD)body.size(), (DWORD)body.size(), 0))
    throw std::runtime_error("云端请求发送失败 (WinHTTP " + std::to_string(GetLastError()) + ")");
  if (!WinHttpReceiveResponse(request.h, nullptr))
    throw std::runtime_error("云端响应接收失败 (WinHTTP " + std::to_string(GetLastError()) + ")");

  HttpResponse resp;
  DWORD statusSize = sizeof(resp.status);
  if (!WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                           WINHTTP_HEADER_NAME_BY_INDEX, &resp.status, &statusSize,
                           WINHTTP_NO_HEADER_INDEX))
    throw std::runtime_error("无法读取云端响应状态");

  DWORD avail = 0;
  while (true) {
    if (!WinHttpQueryDataAvailable(request.h, &avail))
      throw std::runtime_error("云端响应读取失败 (WinHTTP " + std::to_string(GetLastError()) + ")");
    if (avail == 0) break;
    checkCancel(cancel);
    std::string chunk(avail, '\0');
    DWORD read = 0;
    if (!WinHttpReadData(request.h, chunk.data(), avail, &read))
      throw std::runtime_error("云端响应读取失败 (WinHTTP " + std::to_string(GetLastError()) + ")");
    chunk.resize(read);
    resp.body += chunk;
  }
  return resp;
}

std::string buildMultipart(const std::string& boundary, const std::string& model,
                           const std::string& optionalPayload, const std::vector<uchar>& image) {
  std::string b;
  auto field = [&](const char* name, const std::string& value) {
    b += "--" + boundary + "\r\n";
    b += "Content-Disposition: form-data; name=\"" + std::string(name) + "\"\r\n\r\n";
    b += value + "\r\n";
  };
  field("model", model);
  field("optionalPayload", optionalPayload);
  b += "--" + boundary + "\r\n";
  b += "Content-Disposition: form-data; name=\"file\"; filename=\"image.png\"\r\n";
  b += "Content-Type: image/png\r\n\r\n";
  b.append((const char*)image.data(), image.size());
  b += "\r\n--" + boundary + "--\r\n";
  return b;
}

std::string apiError(const HttpResponse& resp, const json& j) {
  std::string msg = "云端识别失败";
  if (j.contains("msg") && j["msg"].is_string()) msg += "：" + j["msg"].get<std::string>();
  if (j.contains("code") && j["code"].is_number_integer())
    msg += " (code " + std::to_string(j["code"].get<int>()) + ")";
  if (resp.status != 200) msg += "，HTTP " + std::to_string(resp.status);
  return msg;
}

void sleepOneSecond(const std::atomic<bool>* cancel) {
  std::this_thread::sleep_for(std::chrono::seconds(1));
  checkCancel(cancel);
}

}  // namespace

CloudOcr::CloudOcr(std::string token, std::string model)
    : token_(std::move(token)), model_(std::move(model)) {}

std::vector<OcrBox> CloudOcr::run(const cv::Mat& bgr,
                                  const std::function<void(int, const std::wstring&)>& progress,
                                  const std::atomic<bool>* cancel) const {
  auto report = [&](int pct, const wchar_t* stage) {
    if (progress) progress(pct, stage);
  };

  report(10, L"编码图片");
  std::vector<uchar> png;
  if (!cv::imencode(".png", bgr, png)) throw std::runtime_error("图片编码失败");

  checkCancel(cancel);
  report(15, L"提交云端任务");
  const std::string optional =
      R"({"useDocOrientationClassify":false,"useDocUnwarping":false,"useTextlineOrientation":false})";
  const std::string boundary = "----table_rec_cloud_boundary";
  const std::string body = buildMultipart(boundary, model_, optional, png);
  const std::wstring auth = L"Authorization: bearer " + utf8ToWide(token_);
  const std::wstring submitHeaders =
      auth + L"\r\nContent-Type: multipart/form-data; boundary=" + utf8ToWide(boundary) + L"\r\n";

  const Url api{kApiHost, kJobsPath, true};
  json submit;
  for (int attempt = 0;; ++attempt) {
    checkCancel(cancel);
    HttpResponse resp = httpRequest(api, L"POST", submitHeaders, body, cancel);
    try {
      submit = json::parse(resp.body);
    } catch (...) {
      throw std::runtime_error("云端返回了无法解析的响应 (HTTP " + std::to_string(resp.status) + ")");
    }
    if (resp.status == 200 && submit.value("code", -1) == 0) break;
    // 10010: the per-model submission queue is full. A couple of short retries cover
    // transient spikes; longer waits are left to the user (the GUI has a cancel button).
    if (submit.value("code", 0) == 10010 && attempt < 2) {
      report(15, L"云端队列繁忙，正在重试");
      for (int i = 0; i < 3 + attempt * 3; ++i) sleepOneSecond(cancel);
      continue;
    }
    throw std::runtime_error(apiError(resp, submit));
  }

  std::string jobId;
  if (submit.contains("data") && submit["data"].is_object())
    jobId = submit["data"].value("jobId", "");
  if (jobId.empty()) throw std::runtime_error("云端未返回 jobId");

  report(20, L"云端排队中");
  std::string jsonlUrl;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(10);
  while (true) {
    checkCancel(cancel);
    if (std::chrono::steady_clock::now() > deadline)
      throw std::runtime_error("云端任务超时，仍在排队。请稍后重试或改用 PP-OCRv5 / 本地模型。");

    const Url jobUrl{kApiHost, std::wstring(kJobsPath) + L"/" + utf8ToWide(jobId), true};
    HttpResponse resp = httpRequest(jobUrl, L"GET", auth + L"\r\n", "", cancel);
    json j;
    try {
      j = json::parse(resp.body);
    } catch (...) {
      throw std::runtime_error("云端返回了无法解析的任务状态");
    }
    if (resp.status != 200 || j.value("code", -1) != 0) throw std::runtime_error(apiError(resp, j));
    if (!j.contains("data") || !j["data"].is_object())
      throw std::runtime_error("云端任务状态缺少 data");

    const json& data = j["data"];
    const std::string state = data.value("state", "");
    if (state == "done") {
      if (data.contains("resultUrl") && data["resultUrl"].is_object())
        jsonlUrl = data["resultUrl"].value("jsonUrl", "");
      if (jsonlUrl.empty()) throw std::runtime_error("云端任务完成但没有结果 URL");
      break;
    }
    if (state == "failed") {
      throw std::runtime_error("云端识别失败：" + data.value("errorMsg", "未知错误"));
    }
    if (state == "running" && data.contains("extractProgress") &&
        data["extractProgress"].is_object()) {
      const int total = data["extractProgress"].value("totalPages", 0);
      const int done = data["extractProgress"].value("extractedPages", 0);
      report(total > 0 ? 20 + 20 * done / total : 25, L"云端识别中");
    } else {
      report(20, L"云端排队中");
    }
    sleepOneSecond(cancel);
    sleepOneSecond(cancel);
  }

  report(45, L"下载云端结果");
  HttpResponse resp = httpRequest(parseUrl(jsonlUrl), L"GET", L"", "", cancel);
  if (resp.status != 200)
    throw std::runtime_error("云端结果下载失败 (HTTP " + std::to_string(resp.status) + ")");

  // JSONL: one line per page. This tool handles a single image, so read the first page.
  std::string line;
  size_t start = 0;
  while (start < resp.body.size()) {
    size_t end = resp.body.find('\n', start);
    if (end == std::string::npos) end = resp.body.size();
    size_t first = resp.body.find_first_not_of(" \t\r\n", start);
    if (first != std::string::npos && first < end) {
      line = resp.body.substr(first, end - first);
      break;
    }
    start = end + 1;
  }
  if (line.empty()) throw std::runtime_error("云端结果为空");

  json page;
  try {
    page = json::parse(line);
  } catch (...) {
    throw std::runtime_error("云端结果不是有效的 JSONL");
  }
  if (page.value("errorCode", 0) != 0)
    throw std::runtime_error("云端结果错误：" + page.value("errorMsg", "未知错误"));
  if (!page.contains("result") || !page["result"].is_object())
    throw std::runtime_error("云端结果缺少 result");

  const json& result = page["result"];
  if (!result.contains("ocrResults") || !result["ocrResults"].is_array() ||
      result["ocrResults"].empty())
    throw std::runtime_error("该云端模型不返回 ocrResults，请使用 PP-OCRv5 / PP-OCRv6");
  const json& first = result["ocrResults"][0];
  if (!first.is_object() || !first.contains("prunedResult"))
    throw std::runtime_error("云端结果缺少 prunedResult");
  const json& pr = first["prunedResult"];
  if (!pr.contains("rec_texts") || !pr.contains("rec_boxes"))
    throw std::runtime_error("云端结果缺少 rec_texts / rec_boxes");

  const json& texts = pr["rec_texts"];
  const json& boxes = pr["rec_boxes"];
  const json* scores = (pr.contains("rec_scores") && pr["rec_scores"].is_array())
                           ? &pr["rec_scores"]
                           : nullptr;

  std::vector<OcrBox> out;
  const size_t n = std::min(texts.size(), boxes.size());
  out.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    const json& r = boxes[i];
    if (!r.is_array() || r.size() < 4) continue;
    if (!r[0].is_number() || !r[1].is_number() || !r[2].is_number() || !r[3].is_number()) continue;
    if (!texts[i].is_string()) continue;
    OcrBox b;
    b.rect = {r[0].get<double>(), r[1].get<double>(), r[2].get<double>(), r[3].get<double>()};
    b.text = texts[i].get<std::string>();
    if (scores && i < scores->size() && (*scores)[i].is_number())
      b.score = (*scores)[i].get<double>();
    out.push_back(std::move(b));
  }
  report(55, L"云端识别完成");
  return out;
}

}  // namespace tr
