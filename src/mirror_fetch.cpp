#include "mirror_fetch.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace tr {
namespace {

using Clock = std::chrono::steady_clock;

// Prefix proxies collected from sheep-programmer/mobilegh (built-in CDN nodes) and
// Ray-lea/Argus (PROXY_PRESETS). The list changes over time: a node that is down or
// throttled fails the probe and is skipped, so keeping a broad list costs one short
// parallel probe, not a stalled download. Wrong bytes from a working node are caught by
// the caller's SHA-256 check.
struct MirrorNode {
  const wchar_t* prefix;
};

const MirrorNode kMirrors[] = {
    {L"https://gh-proxy.com/"},        {L"https://gh-proxy.org/"},
    {L"https://ghfast.top/"},          {L"https://gh.ddlc.top/"},
    {L"https://cdn.gh-proxy.com/"},    {L"https://edgeone.gh-proxy.com/"},
    {L"https://hk.gh-proxy.com/"},     {L"https://gh.monlor.com/"},
    {L"https://gh.sixyin.com/"},       {L"https://gh.dpik.top/"},
    {L"https://gh.noki.icu/"},         {L"https://ghm.078465.xyz/"},
    {L"https://ghproxy.net/"},         {L"https://gh.chjina.com/"},
    {L"https://gh.llkk.cc/"},
};

struct Candidate {
  std::wstring url;
};

bool isGithubDownloadUrl(const std::wstring& url) {
  static const wchar_t* const kPrefixes[] = {
      L"https://github.com/", L"https://raw.githubusercontent.com/",
      L"https://codeload.github.com/", L"https://gist.githubusercontent.com/",
  };
  for (const wchar_t* prefix : kPrefixes) {
    const size_t length = wcslen(prefix);
    if (url.size() >= length && wcsncmp(url.c_str(), prefix, length) == 0) return true;
  }
  return false;
}

std::vector<Candidate> candidatesFor(const std::wstring& url) {
  std::vector<Candidate> candidates;
  candidates.push_back({url});
  for (const MirrorNode& mirror : kMirrors)
    candidates.push_back({std::wstring(mirror.prefix) + url});
  return candidates;
}

bool fileSizeOf(const std::wstring& path, long long& size) {
  WIN32_FILE_ATTRIBUTE_DATA attributes;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes)) return false;
  size = ((long long)attributes.nFileSizeHigh << 32) | attributes.nFileSizeLow;
  return true;
}

bool writeFileBytes(const std::wstring& path, const std::string& bytes) {
  const std::wstring temp = path + L".tmp";
  HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  DWORD written = 0;
  const bool ok =
      bytes.empty() || (WriteFile(file, bytes.data(), (DWORD)bytes.size(), &written, nullptr) &&
                        written == bytes.size());
  CloseHandle(file);
  if (!ok || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileW(temp.c_str());
    return false;
  }
  return true;
}

struct HttpRequest {
  HINTERNET session = nullptr;
  HINTERNET connect = nullptr;
  HINTERNET request = nullptr;

  HttpRequest() = default;
  HttpRequest(const HttpRequest&) = delete;
  HttpRequest& operator=(const HttpRequest&) = delete;
  ~HttpRequest() {
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    if (session) WinHttpCloseHandle(session);
  }
};

enum class TimeoutMode { Bulk, Quick, Probe };

HINTERNET openSession(TimeoutMode mode) {
  HINTERNET session = WinHttpOpen(L"Snap2Excel-PP/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (!session) return nullptr;
  // Small manifests use short timeouts so a blocked host fails over to a mirror quickly;
  // the probe is shorter still, because a mirror that cannot deliver 256 KiB in a few
  // seconds is not going to win the download.
  switch (mode) {
    case TimeoutMode::Probe:
      WinHttpSetTimeouts(session, 1500, 1500, 1500, 1500);
      break;
    case TimeoutMode::Quick:
      WinHttpSetTimeouts(session, 4000, 4000, 4000, 6000);
      break;
    case TimeoutMode::Bulk:
    default:
      WinHttpSetTimeouts(session, 10000, 10000, 10000, 30000);
      break;
  }
  return session;
}

bool openRequest(HttpRequest& handles, const std::wstring& url, TimeoutMode mode,
                 std::wstring& error) {
  URL_COMPONENTS components{};
  components.dwStructSize = sizeof(components);
  components.dwSchemeLength = components.dwHostNameLength = components.dwUrlPathLength =
      components.dwExtraInfoLength = (DWORD)-1;
  if (!WinHttpCrackUrl(url.c_str(), (DWORD)url.size(), 0, &components)) {
    error = L"下载地址无效";
    return false;
  }
  std::wstring host(components.lpszHostName, components.dwHostNameLength);
  std::wstring path(components.lpszUrlPath, components.dwUrlPathLength);
  if (components.dwExtraInfoLength) path.append(components.lpszExtraInfo, components.dwExtraInfoLength);

  handles.session = openSession(mode);
  if (!handles.session) {
    error = L"网络初始化失败";
    return false;
  }

  handles.connect = WinHttpConnect(handles.session, host.c_str(), components.nPort, 0);
  if (!handles.connect) {
    error = L"无法连接下载服务器";
    return false;
  }
  DWORD flags =
      (components.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
  if (mode == TimeoutMode::Quick) flags |= WINHTTP_FLAG_REFRESH;
  handles.request =
      WinHttpOpenRequest(handles.connect, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                         WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
  if (!handles.request) {
    error = L"无法创建下载请求";
    return false;
  }
  if (mode == TimeoutMode::Quick) {
    WinHttpAddRequestHeaders(handles.request,
                             L"Cache-Control: no-cache\r\nPragma: no-cache\r\n",
                             (DWORD)-1L,
                             WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
  }
  // Follow HTTPS redirects (GitHub's /releases/latest/download/<asset> 302s to the
  // objects host), but never downgrade to plain HTTP.
  DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
  WinHttpSetOption(handles.request, WINHTTP_OPTION_REDIRECT_POLICY, &redirect,
                   sizeof(redirect));
  return true;
}

DWORD queryStatus(HINTERNET request) {
  DWORD status = 0;
  DWORD length = sizeof(status);
  if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                           WINHTTP_HEADER_NAME_BY_INDEX, &status, &length,
                           WINHTTP_NO_HEADER_INDEX))
    return 0;
  return status;
}

bool queryHeaderString(HINTERNET request, DWORD level, LPCWSTR name, std::wstring& out) {
  DWORD length = 0;
  WinHttpQueryHeaders(request, level, name, WINHTTP_NO_OUTPUT_BUFFER, &length,
                      WINHTTP_NO_HEADER_INDEX);
  if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || length == 0) return false;
  std::vector<wchar_t> buffer(length / sizeof(wchar_t) + 1, L'\0');
  if (!WinHttpQueryHeaders(request, level, name, buffer.data(), &length,
                           WINHTTP_NO_HEADER_INDEX))
    return false;
  out.assign(buffer.data(), length / sizeof(wchar_t));
  while (!out.empty() && out.back() == L'\0') out.pop_back();
  return true;
}

bool resolveRedirectUrl(const std::wstring& baseUrl, const std::wstring& location,
                        std::wstring& outUrl) {
  if (location.empty()) return false;
  if (location.rfind(L"https://", 0) == 0) {
    outUrl = location;
    return true;
  }
  if (location.rfind(L"http://", 0) == 0) {
    // Disallow HTTPS -> HTTP downgrade.
    if (baseUrl.rfind(L"https://", 0) == 0) return false;
    outUrl = location;
    return true;
  }
  URL_COMPONENTS base{};
  base.dwStructSize = sizeof(base);
  base.dwSchemeLength = base.dwHostNameLength = base.dwUrlPathLength =
      base.dwExtraInfoLength = (DWORD)-1;
  if (!WinHttpCrackUrl(baseUrl.c_str(), (DWORD)baseUrl.size(), 0, &base)) return false;
  const std::wstring scheme(base.lpszScheme, base.dwSchemeLength);
  const std::wstring host(base.lpszHostName, base.dwHostNameLength);
  const bool defaultPort = (base.nScheme == INTERNET_SCHEME_HTTPS && base.nPort == 443) ||
                           (base.nScheme == INTERNET_SCHEME_HTTP && base.nPort == 80);
  const std::wstring origin =
      scheme + L"://" + host + (defaultPort ? L"" : (L":" + std::to_wstring(base.nPort)));
  if (location.rfind(L"//", 0) == 0) {
    outUrl = scheme + L":" + location;
    return true;
  }
  if (location[0] == L'/') {
    outUrl = origin + location;
    return true;
  }
  std::wstring basePath(base.lpszUrlPath, base.dwUrlPathLength);
  const size_t slash = basePath.find_last_of(L'/');
  const std::wstring dir = slash == std::wstring::npos ? L"/" : basePath.substr(0, slash + 1);
  outUrl = origin + dir + location;
  return true;
}

// Open, send, and receive a GET request, manually following HTTP 308 (Permanent Redirect)
// in addition to WinHTTP's built-in 301/302/307 handling. Mirrors like hf-mirror.com emit
// 308, which older Windows 10 WinHTTP builds do not follow automatically.
bool sendGetFollowRedirects(HttpRequest& handles, const std::wstring& initialUrl,
                            TimeoutMode mode, const std::wstring& extraHeaders,
                            DWORD& outStatus, std::wstring& error) {
  std::wstring currentUrl = initialUrl;
  outStatus = 0;
  for (int hop = 0; hop < 6; ++hop) {
    HttpRequest attempt;
    if (!openRequest(attempt, currentUrl, mode, error)) return false;
    if (!extraHeaders.empty()) {
      WinHttpAddRequestHeaders(attempt.request, extraHeaders.c_str(), (DWORD)-1L,
                               WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    }
    if (!WinHttpSendRequest(attempt.request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(attempt.request, nullptr)) {
      error = L"下载请求失败（网络错误）";
      return false;
    }
    const DWORD status = queryStatus(attempt.request);
    if (status == 308 || status == 307 || status == 302 || status == 301) {
      std::wstring location;
      std::wstring nextUrl;
      if (queryHeaderString(attempt.request, WINHTTP_QUERY_LOCATION,
                            WINHTTP_HEADER_NAME_BY_INDEX, location) &&
          resolveRedirectUrl(currentUrl, location, nextUrl)) {
        currentUrl = std::move(nextUrl);
        continue;
      }
    }
    handles.session = attempt.session;
    handles.connect = attempt.connect;
    handles.request = attempt.request;
    attempt.session = attempt.connect = attempt.request = nullptr;
    outStatus = status;
    return true;
  }
  error = L"重定向次数过多";
  return false;
}

long long queryContentLength(HINTERNET request) {
  std::wstring text;
  if (!queryHeaderString(request, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                         text) ||
      text.empty())
    return -1;
  wchar_t* end = nullptr;
  const long long value = wcstoll(text.c_str(), &end, 10);
  if (!end || end == text.c_str() || value < 0) return -1;
  return value;
}

bool looksLikeHtml(HINTERNET request) {
  std::wstring type;
  if (!queryHeaderString(request, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX, type))
    return false;
  for (wchar_t& c : type) c = (wchar_t)towlower(c);
  return type.find(L"text/html") != std::wstring::npos;
}

bool hasUnwantedEncoding(HINTERNET request) {
  std::wstring encoding;
  if (!queryHeaderString(request, WINHTTP_QUERY_CONTENT_ENCODING, WINHTTP_HEADER_NAME_BY_INDEX,
                         encoding))
    return false;
  for (wchar_t& c : encoding) c = (wchar_t)towlower(c);
  return !encoding.empty() && encoding != L"identity";
}

// "bytes 0-1023/82057522" -> begin, end, total.
bool parseContentRange(const std::wstring& value, long long& begin, long long& end,
                       long long& total) {
  const wchar_t* p = value.c_str();
  while (*p && (*p < L'0' || *p > L'9')) ++p;
  if (!*p) return false;
  wchar_t* next = nullptr;
  begin = wcstoll(p, &next, 10);
  if (!next || *next != L'-') return false;
  end = wcstoll(next + 1, &next, 10);
  if (!next || *next != L'/') return false;
  if (next[1] == L'*') {
    total = -1;
    return true;
  }
  total = wcstoll(next + 1, &next, 10);
  return next != nullptr && total >= 0;
}

// One stream to one URL, with the same resume semantics as the original downloader.
bool httpDownloadDirect(const std::wstring& url, const std::wstring& destPath,
                        const std::atomic<bool>* cancel,
                        const std::function<void(int)>& onPct, std::wstring& error,
                        bool quick, bool resumable) {
  long long resumeFrom = 0;
  if (resumable) {
    long long size = 0;
    if (fileSizeOf(destPath, size)) resumeFrom = size;
  }
  std::wstring rangeHeader;
  if (resumeFrom > 0) {
    rangeHeader = L"Range: bytes=" + std::to_wstring(resumeFrom) + L"-\r\n";
  }

  HttpRequest handles;
  DWORD status = 0;
  const bool sent = sendGetFollowRedirects(
      handles, url, quick ? TimeoutMode::Quick : TimeoutMode::Bulk, rangeHeader, status, error);
  const bool partial = resumeFrom > 0 && status == 206;
  if (sent && status == 416) {
    // The partial file is already at least as long as the remote one. Report success and
    // let the caller's size/SHA-256 check decide.
    return true;
  }
  if (!sent || (status != 200 && !partial)) {
    error = sent ? L"下载失败（HTTP " + std::to_wstring(status) + L"）"
                 : L"下载请求失败（网络错误）";
    return false;
  }
  if (looksLikeHtml(handles.request)) {
    error = L"下载地址返回了网页而不是文件";
    return false;
  }
  if (hasUnwantedEncoding(handles.request)) {
    error = L"下载地址返回了压缩内容";
    return false;
  }

  unsigned long long total = 0;
  const long long length = queryContentLength(handles.request);
  if (length >= 0)
    total = partial ? (unsigned long long)resumeFrom + (unsigned long long)length
                    : (unsigned long long)length;

  HANDLE file = CreateFileW(destPath.c_str(), GENERIC_WRITE, 0, nullptr,
                            partial ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                            nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    error = L"无法写入下载文件（磁盘/权限？）";
    return false;
  }
  if (partial) {
    LARGE_INTEGER offset{};
    offset.QuadPart = resumeFrom;
    if (!SetFilePointerEx(file, offset, nullptr, FILE_BEGIN)) {
      CloseHandle(file);
      error = L"无法写入下载文件（磁盘/权限？）";
      return false;
    }
  }

  std::vector<BYTE> buffer(1 << 16);
  unsigned long long received = partial ? (unsigned long long)resumeFrom : 0;
  Clock::time_point lastProgress{};
  int lastPercent = -2;
  auto emitPct = [&](bool force) {
    if (!onPct) return;
    const int pct = total ? (int)(received * 100 / total) : -1;
    const Clock::time_point now = Clock::now();
    if (!force && pct == lastPercent) return;
    if (!force && lastPercent != -2 && pct < 100 &&
        now - lastProgress < std::chrono::milliseconds(100))
      return;
    lastProgress = now;
    lastPercent = pct;
    onPct(pct);
  };
  bool ok = true;
  for (;;) {
    if (cancel && cancel->load()) {
      error = L"已取消";
      ok = false;
      break;
    }
    DWORD read = 0;
    if (!WinHttpReadData(handles.request, buffer.data(), (DWORD)buffer.size(), &read)) {
      error = L"下载中断（网络错误）";
      ok = false;
      break;
    }
    if (read == 0) break;
    DWORD written = 0;
    if (!WriteFile(file, buffer.data(), read, &written, nullptr) || written != read) {
      error = L"写入下载文件失败";
      ok = false;
      break;
    }
    received += read;
    emitPct(false);
  }
  CloseHandle(file);
  if (ok) emitPct(true);
  if (!ok && !resumable) DeleteFileW(destPath.c_str());
  return ok;
}

// Fetch a small manifest directly into memory so detached worker threads never leave
// orphan temp files or race on disk paths.
bool httpFetchToMemory(const std::wstring& url, const std::atomic<bool>* cancel,
                       std::string& out, std::wstring& error, size_t maxBytes = 8u << 20) {
  out.clear();
  HttpRequest handles;
  if (!openRequest(handles, url, TimeoutMode::Quick, error)) return false;
  if (cancel && cancel->load()) {
    error = L"已取消";
    return false;
  }
  const bool sent = WinHttpSendRequest(handles.request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                       WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                    WinHttpReceiveResponse(handles.request, nullptr);
  const DWORD status = sent ? queryStatus(handles.request) : 0;
  if (!sent || status != 200) {
    error = sent ? L"下载失败（HTTP " + std::to_wstring(status) + L"）"
                 : L"下载请求失败（网络错误）";
    return false;
  }
  if (looksLikeHtml(handles.request)) {
    error = L"下载地址返回了网页而不是文件";
    return false;
  }
  if (hasUnwantedEncoding(handles.request)) {
    error = L"下载地址返回了压缩内容";
    return false;
  }
  const long long length = queryContentLength(handles.request);
  if (length > (long long)maxBytes) {
    error = L"更新清单体积异常";
    return false;
  }
  if (length > 0) out.reserve((size_t)length);

  std::vector<char> buffer(1 << 14);
  for (;;) {
    if (cancel && cancel->load()) {
      out.clear();
      error = L"已取消";
      return false;
    }
    DWORD read = 0;
    if (!WinHttpReadData(handles.request, buffer.data(), (DWORD)buffer.size(), &read)) {
      out.clear();
      error = L"下载中断（网络错误）";
      return false;
    }
    if (read == 0) break;
    if (out.size() + read > maxBytes) {
      out.clear();
      error = L"更新清单体积异常";
      return false;
    }
    out.append(buffer.data(), read);
  }
  if (out.empty()) {
    error = L"下载内容为空";
    return false;
  }
  return true;
}

// A manifest is a trusted input (it names the update package and its hash), so it must not
// be taken from a single third-party proxy. github.com is authoritative on its own; a
// mirror's copy is accepted only when another independent mirror returns identical bytes.
// Both sources start together, so a slow direct connection does not delay the mirrors, and
// whichever trusted answer arrives first wins.
bool downloadTrusted(const std::vector<Candidate>& candidates, const std::wstring& destPath,
                     const std::atomic<bool>* cancel, std::wstring& error) {
  struct TrustedState {
    std::mutex mutex;
    std::condition_variable done;
    std::vector<bool> ok;
    std::vector<std::string> bodies;
    size_t completedCount = 0;  // mirrors that finished
    size_t successCount = 0;
    bool directDone = false;
    bool haveDirect = false;
    std::string directBody;
    bool haveAgreement = false;
    std::string agreed;
    std::atomic<bool> stop{false};
  };
  auto state = std::make_shared<TrustedState>();
  state->ok.assign(candidates.size(), false);
  state->bodies.resize(candidates.size());

  std::vector<std::thread> threads;
  threads.reserve(candidates.size());
  threads.emplace_back([state, url = candidates[0].url] {
    std::wstring directError;
    std::string body;
    const bool ok = httpFetchToMemory(url, &state->stop, body, directError);
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->directDone = true;
      if (ok && !body.empty() && !state->haveAgreement && !state->haveDirect) {
        state->directBody = std::move(body);
        state->haveDirect = true;
        state->stop = true;
      }
    }
    state->done.notify_all();
  });
  for (size_t i = 1; i < candidates.size(); ++i) {
    threads.emplace_back([state, i, url = candidates[i].url] {
      std::wstring mirrorError;
      std::string body;
      const bool ok = httpFetchToMemory(url, &state->stop, body, mirrorError);
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        ++state->completedCount;
        if (ok && !body.empty()) {
          state->ok[i] = true;
          state->bodies[i] = std::move(body);
          ++state->successCount;
          if (!state->haveAgreement && !state->haveDirect) {
            for (size_t j = 1; j < state->ok.size(); ++j) {
              if (j != i && state->ok[j] && state->bodies[j] == state->bodies[i]) {
                state->agreed = state->bodies[i];
                state->haveAgreement = true;
                state->stop = true;
                break;
              }
            }
          }
        }
      }
      state->done.notify_all();
    });
  }

  bool haveDirect = false;
  std::string directBody;
  bool haveAgreement = false;
  std::string agreed;
  size_t successes = 0;
  {
    std::unique_lock<std::mutex> lock(state->mutex);
    const Clock::time_point deadline = Clock::now() + std::chrono::seconds(10);
    while (!state->haveDirect && !state->haveAgreement &&
           !(state->directDone && state->completedCount == candidates.size() - 1)) {
      if (cancel && cancel->load()) break;
      if (Clock::now() >= deadline) break;
      state->done.wait_for(lock, std::chrono::milliseconds(100));
    }
    haveDirect = state->haveDirect;
    if (haveDirect) directBody = state->directBody;
    haveAgreement = state->haveAgreement;
    if (haveAgreement) agreed = state->agreed;
    successes = state->successCount;
  }
  state->stop = true;
  for (auto& thread : threads) thread.detach();

  if (cancel && cancel->load()) {
    error = L"已取消";
    return false;
  }
  if (haveDirect) {
    if (writeFileBytes(destPath, directBody)) return true;
    error = L"无法写入下载文件（磁盘/权限？）";
    return false;
  }
  if (haveAgreement) {
    if (writeFileBytes(destPath, agreed)) return true;
    error = L"无法写入下载文件（磁盘/权限？）";
    return false;
  }
  if (successes >= 2)
    error = L"镜像返回的清单不一致，已拒绝使用";
  else if (successes == 1)
    error = L"只有一个镜像可用，无法校验清单";
  else
    error = L"无法从 GitHub 或镜像下载";
  return false;
}

struct ProbeResult {
  bool ok = false;
  bool ranged = false;
  long long total = -1;
  double bytesPerSecond = 0.0;
  std::wstring error;
};

// State shared with probe threads that may outlive the probe phase. Once enough mirrors
// have answered, the remaining (dead or slow) probes are left to finish on their own so
// they cannot delay the download; the shared_ptr keeps this state alive until they do.
struct ProbeState {
  std::mutex mutex;
  std::condition_variable done;
  std::vector<ProbeResult> results;
  std::vector<bool> completed;
  size_t completedCount = 0;
  size_t rangedCount = 0;
  std::atomic<bool> stop{false};
};

// Download the first `probeLength` bytes of the real file. This both measures throughput
// and reveals the total size (from Content-Range) without a separate test asset.
ProbeResult probeMirror(const std::wstring& url, const std::atomic<bool>* stop,
                        size_t probeLength) {
  ProbeResult result;
  if (stop && stop->load()) {
    result.error = L"已取消";
    return result;
  }
  const std::wstring range =
      L"Range: bytes=0-" + std::to_wstring(probeLength - 1) + L"\r\n";
  HttpRequest handles;
  DWORD status = 0;
  const Clock::time_point start = Clock::now();
  if (!sendGetFollowRedirects(handles, url, TimeoutMode::Probe, range, status, result.error)) {
    return result;
  }
  if (stop && stop->load()) {
    result.error = L"已取消";
    return result;
  }
  if (status == 206) {
    result.ranged = true;
    std::wstring contentRange;
    long long begin = 0, end = 0, total = -1;
    if (!queryHeaderString(handles.request, WINHTTP_QUERY_CUSTOM, L"Content-Range",
                           contentRange) ||
        !parseContentRange(contentRange, begin, end, total) || begin != 0 || total <= 0) {
      result.error = L"镜像返回的分段信息无效";
      return result;
    }
    result.total = total;
  } else if (status == 200) {
    result.total = queryContentLength(handles.request);
    if (result.total < 0) {
      result.error = L"镜像未返回文件大小";
      return result;
    }
  } else {
    result.error = L"HTTP " + std::to_wstring(status);
    return result;
  }
  if (looksLikeHtml(handles.request)) {
    result.error = L"镜像返回了网页而不是文件";
    return result;
  }
  if (hasUnwantedEncoding(handles.request)) {
    result.error = L"镜像返回了压缩内容";
    return result;
  }

  const long long want = (std::min)((long long)probeLength, result.total);
  std::vector<BYTE> buffer(1 << 16);
  long long got = 0;
  const Clock::time_point deadline = start + std::chrono::seconds(3);
  while (got < want) {
    if (stop && stop->load()) {
      result.error = L"已取消";
      return result;
    }
    if (Clock::now() > deadline) {
      result.error = L"镜像响应过慢";
      return result;
    }
    DWORD read = 0;
    const DWORD ask = (DWORD)(std::min)((long long)buffer.size(), want - got);
    if (!WinHttpReadData(handles.request, buffer.data(), ask, &read)) {
      result.error = L"下载中断（网络错误）";
      return result;
    }
    if (read == 0) break;
    got += read;
  }
  if (got < want) {
    result.error = L"镜像返回的数据不完整";
    return result;
  }
  const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
  result.ok = true;
  result.bytesPerSecond = seconds > 0.0 ? (double)got / seconds : 0.0;
  return result;
}

struct RankedMirror {
  std::wstring url;
  double bytesPerSecond = 0.0;
  bool ranged = false;
  long long total = -1;
};

std::wstring partPath(const std::wstring& destPath, int index) {
  wchar_t suffix[16];
  swprintf_s(suffix, L".part%03d", index);
  return destPath + suffix;
}

void removePartFiles(const std::wstring& destPath) {
  WIN32_FIND_DATAW entry;
  HANDLE find = FindFirstFileW((destPath + L".part*").c_str(), &entry);
  if (find != INVALID_HANDLE_VALUE) {
    const size_t slash = destPath.find_last_of(L"\\/");
    const std::wstring directory = slash == std::wstring::npos ? L"." : destPath.substr(0, slash);
    do {
      DeleteFileW((directory + L"\\" + entry.cFileName).c_str());
    } while (FindNextFileW(find, &entry));
    FindClose(find);
  }
  DeleteFileW((destPath + L".parts").c_str());
}

bool savePartsMeta(const std::wstring& destPath, long long total, long long segmentSize) {
  FILE* file = _wfopen((destPath + L".parts").c_str(), L"wb");
  if (!file) return false;
  const bool ok = fprintf(file, "%lld %lld\n", total, segmentSize) > 0;
  fclose(file);
  return ok;
}

bool loadPartsMeta(const std::wstring& destPath, long long& total, long long& segmentSize) {
  FILE* file = _wfopen((destPath + L".parts").c_str(), L"rb");
  if (!file) return false;
  const bool ok = fscanf(file, "%lld %lld", &total, &segmentSize) == 2;
  fclose(file);
  return ok;
}

long long chooseSegmentSize(long long total) {
  const long long mib = 1024 * 1024;
  long long size = total / 16;
  if (size < mib) size = mib;
  if (size > 4 * mib) size = 4 * mib;
  size = (size / mib) * mib;
  return size < mib ? mib : size;
}

// Download [begin, end] of `url` into `path`, appending after whatever is already there.
// A failed transfer keeps its bytes so a retry (on this or another mirror) resumes.
bool fetchRange(const std::wstring& url, long long begin, long long end,
                const std::wstring& path, const std::atomic<bool>* cancel,
                const std::atomic<bool>* stop, long long expectedTotal,
                std::atomic<long long>& done, const std::function<void()>& onBytes,
                std::wstring& error) {
  long long existing = 0;
  if (!fileSizeOf(path, existing)) existing = 0;
  const long long from = begin + existing;
  if (from > end) return true;

  const std::wstring range =
      L"Range: bytes=" + std::to_wstring(from) + L"-" + std::to_wstring(end) + L"\r\n";
  HttpRequest handles;
  DWORD status = 0;
  if (!sendGetFollowRedirects(handles, url, TimeoutMode::Bulk, range, status, error)) {
    return false;
  }
  if (status == 416) {
    // Already at the end of the range. Anything else means the server rejected it.
    return existing == end - begin + 1;
  }
  if (status != 206) {
    error = L"镜像不支持分段下载（HTTP " + std::to_wstring(status) + L"）";
    return false;
  }
  if (looksLikeHtml(handles.request)) {
    error = L"镜像返回了网页而不是文件";
    return false;
  }
  if (hasUnwantedEncoding(handles.request)) {
    error = L"镜像返回了压缩内容";
    return false;
  }

  std::wstring contentRange;
  long long rangeBegin = 0, rangeEnd = 0, total = -1;
  if (!queryHeaderString(handles.request, WINHTTP_QUERY_CUSTOM, L"Content-Range",
                         contentRange) ||
      !parseContentRange(contentRange, rangeBegin, rangeEnd, total) || rangeBegin != from ||
      rangeEnd != end || (total > 0 && total != expectedTotal)) {
    error = L"镜像返回的分段范围不正确";
    return false;
  }
  const long long want = end - from + 1;
  const long long length = queryContentLength(handles.request);
  if (length >= 0 && length != want) {
    error = L"镜像返回的数据长度不正确";
    return false;
  }

  HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    error = L"无法写入下载文件（磁盘/权限？）";
    return false;
  }
  LARGE_INTEGER offset{};
  offset.QuadPart = existing;
  if (!SetFilePointerEx(file, offset, nullptr, FILE_BEGIN)) {
    CloseHandle(file);
    error = L"无法写入下载文件（磁盘/权限？）";
    return false;
  }

  std::vector<BYTE> buffer(1 << 16);
  long long got = 0;
  bool ok = true;
  while (got < want) {
    if ((cancel && cancel->load()) || (stop && stop->load())) {
      error = L"已取消";
      ok = false;
      break;
    }
    DWORD read = 0;
    const DWORD ask = (DWORD)(std::min)((long long)buffer.size(), want - got);
    if (!WinHttpReadData(handles.request, buffer.data(), ask, &read)) {
      error = L"下载中断（网络错误）";
      ok = false;
      break;
    }
    if (read == 0) break;
    DWORD written = 0;
    if (!WriteFile(file, buffer.data(), read, &written, nullptr) || written != read) {
      error = L"写入下载文件失败";
      ok = false;
      break;
    }
    got += read;
    done += read;
    if (onBytes) onBytes();
  }
  CloseHandle(file);
  if (!ok) return false;
  if (got != want) {
    error = L"镜像返回的数据不完整";
    return false;
  }
  return true;
}

// Join the parts through a temporary file so a failed assembly (for example a full disk)
// leaves the parts intact for the next attempt.
bool assembleParts(const std::wstring& destPath, int parts, long long total,
                   std::wstring& error) {
  const std::wstring temp = destPath + L".assembling";
  HANDLE out = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
  if (out == INVALID_HANDLE_VALUE) {
    error = L"无法写入下载文件（磁盘/权限？）";
    return false;
  }
  std::vector<BYTE> buffer(1 << 20);
  long long writtenTotal = 0;
  bool ok = true;
  for (int i = 0; i < parts && ok; ++i) {
    HANDLE in = CreateFileW(partPath(destPath, i).c_str(), GENERIC_READ, FILE_SHARE_READ,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (in == INVALID_HANDLE_VALUE) {
      error = L"下载分片丢失";
      ok = false;
      break;
    }
    for (;;) {
      DWORD read = 0;
      if (!ReadFile(in, buffer.data(), (DWORD)buffer.size(), &read, nullptr)) {
        error = L"读取下载分片失败";
        ok = false;
        break;
      }
      if (read == 0) break;
      DWORD written = 0;
      if (!WriteFile(out, buffer.data(), read, &written, nullptr) || written != read) {
        error = L"写入下载文件失败";
        ok = false;
        break;
      }
      writtenTotal += read;
    }
    CloseHandle(in);
  }
  CloseHandle(out);
  if (ok && writtenTotal != total) {
    error = L"下载文件大小校验失败";
    ok = false;
  }
  if (!ok) {
    DeleteFileW(temp.c_str());
    return false;
  }
  if (!MoveFileExW(temp.c_str(), destPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileW(temp.c_str());
    error = L"无法写入下载文件（磁盘/权限？）";
    return false;
  }
  for (int i = 0; i < parts; ++i) DeleteFileW(partPath(destPath, i).c_str());
  return true;
}

bool downloadSegmented(const std::wstring& destPath, long long total,
                       const std::vector<RankedMirror>& mirrors,
                       const std::atomic<bool>* cancel,
                       const std::function<void(int)>& onPct, std::wstring& error,
                       bool resumable) {
  if (total <= 0 || mirrors.empty()) {
    error = L"没有可用的镜像";
    return false;
  }
  const long long segmentSize = chooseSegmentSize(total);
  const long long partCount64 = (total + segmentSize - 1) / segmentSize;
  if (partCount64 > 100000) {
    error = L"下载文件过大";
    return false;
  }
  const int parts = (int)partCount64;

  long long metaTotal = 0, metaSegment = 0;
  if (!loadPartsMeta(destPath, metaTotal, metaSegment) || metaTotal != total ||
      metaSegment != segmentSize) {
    removePartFiles(destPath);
    savePartsMeta(destPath, total, segmentSize);  // best effort: only resume depends on it
  }
  for (int i = 0; i < parts; ++i) {
    const long long expected = (std::min)(segmentSize, total - (long long)i * segmentSize);
    long long size = 0;
    if (!fileSizeOf(partPath(destPath, i), size)) size = 0;
    if (size > expected) {
      removePartFiles(destPath);
      savePartsMeta(destPath, total, segmentSize);
      break;
    }
  }

  std::atomic<long long> done{0};
  std::mutex queueMutex;
  std::deque<int> queue;
  for (int i = 0; i < parts; ++i) {
    const long long expected = (std::min)(segmentSize, total - (long long)i * segmentSize);
    long long size = 0;
    if (fileSizeOf(partPath(destPath, i), size)) done += (std::min)(size, expected);
    if (size < expected) queue.push_back(i);
  }

  std::mutex stateMutex;
  std::vector<int> failures(mirrors.size(), 0);
  std::atomic<bool> fatal{false};
  std::wstring fatalError;

  std::mutex progressMutex;
  Clock::time_point lastProgress{};
  int lastPercent = -2;
  auto reportProgress = [&](bool force) {
    if (!onPct) return;
    int percent = -1;
    {
      std::lock_guard<std::mutex> lock(progressMutex);
      const Clock::time_point now = Clock::now();
      if (!force && now - lastProgress < std::chrono::milliseconds(100)) return;
      lastProgress = now;
      percent = total > 0 ? (int)((done.load() * 100) / total) : -1;
      if (percent == lastPercent) return;
      lastPercent = percent;
    }
    onPct(percent);
  };

  auto worker = [&]() {
    for (;;) {
      int part = -1;
      {
        std::lock_guard<std::mutex> lock(queueMutex);
        if (queue.empty()) return;
        part = queue.front();
        queue.pop_front();
      }
      const long long begin = (long long)part * segmentSize;
      const long long end = (std::min)(total - 1, begin + segmentSize - 1);
      bool partDone = false;
      for (int attempt = 0; attempt < 4 && !fatal; ++attempt) {
        if (cancel && cancel->load()) break;
        int mirrorIndex = 0;
        {
          std::lock_guard<std::mutex> lock(stateMutex);
          for (size_t i = 1; i < mirrors.size(); ++i)
            if (failures[i] < failures[mirrorIndex]) mirrorIndex = (int)i;
        }
        std::wstring rangeError;
        if (fetchRange(mirrors[mirrorIndex].url, begin, end, partPath(destPath, part), cancel,
                       &fatal, total, done, [&]() { reportProgress(false); }, rangeError)) {
          partDone = true;
          break;
        }
        if (cancel && cancel->load()) break;
        {
          std::lock_guard<std::mutex> lock(stateMutex);
          ++failures[mirrorIndex];
          int best = failures[0];
          for (int value : failures) best = (std::min)(best, value);
          if (best >= 3 && !fatal.exchange(true)) {
            fatalError = rangeError;
          }
        }
        reportProgress(false);
      }
      if (!partDone) {
        if (!(cancel && cancel->load())) {
          std::lock_guard<std::mutex> lock(stateMutex);
          if (!fatal.exchange(true)) {
            fatalError = L"所有镜像都无法完成下载";
          }
        }
        return;
      }
      reportProgress(false);
    }
  };

  const int workerCount = (std::min)(4, (int)queue.size());
  std::vector<std::thread> workers;
  workers.reserve((size_t)workerCount);
  for (int i = 0; i < workerCount; ++i) workers.emplace_back(worker);
  for (auto& thread : workers) thread.join();
  reportProgress(true);

  if (cancel && cancel->load()) {
    error = L"已取消";
    if (!resumable) removePartFiles(destPath);
    return false;
  }
  if (fatal) {
    error = fatalError.empty() ? L"下载失败" : fatalError;
    if (!resumable) removePartFiles(destPath);
    return false;
  }
  for (int i = 0; i < parts; ++i) {
    const long long expected = (std::min)(segmentSize, total - (long long)i * segmentSize);
    long long size = 0;
    if (!fileSizeOf(partPath(destPath, i), size) || size != expected) {
      error = L"下载分片不完整";
      if (!resumable) removePartFiles(destPath);
      return false;
    }
  }
  if (!assembleParts(destPath, parts, total, error)) {
    if (!resumable) removePartFiles(destPath);
    return false;
  }
  removePartFiles(destPath);
  if (onPct) onPct(100);
  return true;
}

bool downloadAcceleratedCandidates(const std::vector<Candidate>& candidates,
                                   const std::wstring& destPath,
                                   const std::atomic<bool>* cancel,
                                   const std::function<void(int)>& onPct, std::wstring& error,
                                   bool resumable) {
  error.clear();
  if (candidates.empty()) {
    error = L"未配置下载地址";
    return false;
  }
  if (onPct) onPct(-1);

  // Probe every candidate with a real slice of the target file. Each probe measures
  // throughput and reports the total size through Content-Range, so there is no separate
  // speed-test file and no second round of discovery.
  const size_t probeLength = 256 * 1024;
  // Probe a first batch of the most reliable nodes. Only when that batch yields fewer
  // than three working ranged mirrors do we spend time on the rest; this keeps the
  // common case fast even when a few public nodes are dead.
  const size_t kProbeBatch = 9;
  std::vector<ProbeResult> probes(candidates.size());
  size_t rangedSuccesses = 0;
  for (size_t batchStart = 0; batchStart < candidates.size(); batchStart += kProbeBatch) {
    if (cancel && cancel->load()) break;
    const size_t batchEnd = (std::min)(candidates.size(), batchStart + kProbeBatch);
    auto state = std::make_shared<ProbeState>();
    state->results.resize(batchEnd - batchStart);
    state->completed.assign(batchEnd - batchStart, false);
    {
      std::vector<std::thread> threads;
      threads.reserve(batchEnd - batchStart);
      for (size_t i = batchStart; i < batchEnd; ++i) {
        threads.emplace_back(
            [state, slot = i - batchStart, url = candidates[i].url, probeLength] {
              ProbeResult result = probeMirror(url, &state->stop, probeLength);
              {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->results[slot] = std::move(result);
                state->completed[slot] = true;
                ++state->completedCount;
                if (state->results[slot].ok && state->results[slot].ranged)
                  ++state->rangedCount;
              }
              state->done.notify_all();
            });
      }
      {
        std::unique_lock<std::mutex> lock(state->mutex);
        const Clock::time_point deadline = Clock::now() + std::chrono::seconds(3);
        while (state->completedCount < batchEnd - batchStart) {
          if (cancel && cancel->load()) break;
          // Enough responsive mirrors to rank them; the rest are dead or too slow to win.
          if (state->rangedCount >= 3 && state->completedCount >= 4) break;
          if (Clock::now() >= deadline) break;
          state->done.wait_for(lock, std::chrono::milliseconds(100));
        }
      }
      // Do not wait for dead nodes: their result is irrelevant once we have a working
      // set, and the thread only touches shared state that outlives this call.
      state->stop = true;
      for (auto& thread : threads) thread.detach();
    }
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      for (size_t i = batchStart; i < batchEnd; ++i)
        if (state->completed[i - batchStart]) probes[i] = state->results[i - batchStart];
      rangedSuccesses += state->rangedCount;
    }
    if (rangedSuccesses >= 3) break;
  }
  if (cancel && cancel->load()) {
    error = L"已取消";
    return false;
  }

  std::vector<RankedMirror> ranked;
  std::wstring firstError;
  for (size_t i = 0; i < probes.size(); ++i) {
    if (probes[i].ok) {
      ranked.push_back(
          {candidates[i].url, probes[i].bytesPerSecond, probes[i].ranged, probes[i].total});
    } else if (firstError.empty()) {
      firstError = probes[i].error;
    }
  }
  if (ranked.empty()) {
    error = firstError.empty() ? L"无法连接下载服务器" : firstError;
    return false;
  }
  std::sort(ranked.begin(), ranked.end(),
            [](const RankedMirror& a, const RankedMirror& b) {
              return a.bytesPerSecond > b.bytesPerSecond;
            });

  long long total = -1;
  for (const RankedMirror& mirror : ranked)
    if (mirror.ranged && mirror.total > 0) {
      total = mirror.total;
      break;
    }

  if (total <= 0) {
    // No mirror honoured Range: use the fastest one as a single stream.
    std::wstring lastError;
    for (const RankedMirror& mirror : ranked) {
      std::wstring directError;
      if (httpDownloadDirect(mirror.url, destPath, cancel, onPct, directError, false, resumable))
        return true;
      if (cancel && cancel->load()) {
        error = L"已取消";
        return false;
      }
      lastError = directError;
    }
    error = lastError.empty() ? L"下载失败" : lastError;
    return false;
  }

  std::vector<RankedMirror> ranged;
  for (const RankedMirror& mirror : ranked)
    if (mirror.ranged && mirror.total == total) ranged.push_back(mirror);
  if (ranged.empty()) {
    error = L"镜像返回的文件大小不一致";
    return false;
  }

  if (downloadSegmented(destPath, total, ranged, cancel, onPct, error, resumable)) return true;
  if (cancel && cancel->load()) return false;

  // Last resort: a proxy may accept the short probe range but reject longer ones. A
  // single stream is slower but still completes the file.
  std::wstring lastError = error;
  for (const RankedMirror& mirror : ranked) {
    std::wstring directError;
    if (httpDownloadDirect(mirror.url, destPath, cancel, onPct, directError, false, resumable)) {
      removePartFiles(destPath);
      return true;
    }
    if (cancel && cancel->load()) {
      error = L"已取消";
      return false;
    }
    lastError = directError;
  }
  error = lastError.empty() ? L"下载失败" : lastError;
  return false;
}

}  // namespace

bool httpDownloadAccelerated(const std::wstring& url, const std::wstring& destPath,
                             const std::atomic<bool>* cancel,
                             const std::function<void(int)>& onPct, std::wstring& error,
                             bool quick, bool resumable) {
  error.clear();
  if (!isGithubDownloadUrl(url))
    return httpDownloadDirect(url, destPath, cancel, onPct, error, quick, resumable);

  const std::vector<Candidate> candidates = candidatesFor(url);
  if (quick) return downloadTrusted(candidates, destPath, cancel, error);
  return downloadAcceleratedCandidates(candidates, destPath, cancel, onPct, error, resumable);
}

bool httpDownloadFromCandidates(const std::vector<std::wstring>& urls,
                                const std::wstring& destPath,
                                const std::atomic<bool>* cancel,
                                const std::function<void(int)>& onPct, std::wstring& error,
                                bool resumable) {
  error.clear();
  std::vector<Candidate> candidates;
  candidates.reserve(urls.size());
  for (const auto& u : urls) {
    if (!u.empty()) candidates.push_back({u});
  }
  if (candidates.empty()) {
    error = L"未配置下载地址";
    return false;
  }
  if (downloadAcceleratedCandidates(candidates, destPath, cancel, onPct, error, resumable))
    return true;
  if (cancel && cancel->load()) return false;

  // On slow/high-latency links the 3-second 256 KiB probe may time out even though a
  // normal bulk stream would succeed. Try each candidate directly in priority order.
  std::wstring lastError = error;
  for (const Candidate& c : candidates) {
    std::wstring directError;
    if (httpDownloadDirect(c.url, destPath, cancel, onPct, directError, false, resumable)) {
      removePartFiles(destPath);
      return true;
    }
    if (cancel && cancel->load()) {
      error = L"已取消";
      return false;
    }
    if (!directError.empty()) lastError = directError;
  }
  error = lastError.empty() ? L"下载失败" : lastError;
  return false;
}

}  // namespace tr
