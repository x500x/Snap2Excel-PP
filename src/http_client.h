#pragma once
// Minimal WinHTTP transport shared by the optional cloud backends.
//
// Both the PaddleOCR AI Studio client and the Tencent Cloud table client need the same
// "open session -> send -> read body -> close" primitive. Keeping it in one inline
// header means both reuse the exact timeout / redirect / cancellation behaviour.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>

#include <atomic>
#include <stdexcept>
#include <string>

#include "recognizer.h"  // Cancelled
#include "win_path.h"    // widenUtf8

namespace tr {
namespace http {

struct Url {
  std::wstring host;
  std::wstring path;
  bool secure = true;
};

struct HttpResponse {
  DWORD status = 0;
  std::string body;
};

inline void checkCancel(const std::atomic<bool>* cancel) {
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

inline Url parseUrl(const std::string& url) {
  std::wstring w = widenUtf8(url);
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

inline HttpResponse httpRequest(const Url& url, const std::wstring& method,
                                const std::wstring& headers, const std::string& body,
                                const std::atomic<bool>* cancel) {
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

}  // namespace http
}  // namespace tr
