#pragma once
// UTF-8 <-> wide conversion and file I/O that does not depend on the process ANSI code
// page.
//
// Internally every path is a UTF-8 std::string. MSVC's narrow CRT APIs (std::ifstream,
// fopen) and OpenCV's imread / Paddle's Config::SetModel decode those with the *process*
// code page, which is CP936 on Chinese Windows, so a non-ASCII path resolves to a
// non-existent file. The app manifest opts the process into the UTF-8 code page to fix
// that, but <activeCodePage> is only honoured on Windows 10 1803+ and is silently ignored
// elsewhere. These helpers call the wide Win32 API directly, so they are correct no
// matter what the active code page is.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <string>

namespace tr {

inline std::wstring widenUtf8(const std::string& s) {
  if (s.empty()) return L"";
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  if (n <= 0) return L"";
  std::wstring w((size_t)n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}

inline std::string narrowUtf8(const std::wstring& w) {
  if (w.empty()) return "";
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr,
                                    nullptr);
  if (n <= 0) return "";
  std::string s((size_t)n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
  return s;
}

// Reads the whole file into `out`. False when it cannot be opened or read.
inline bool readFileBytes(const std::wstring& path, std::string& out) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 || size.QuadPart > (long long)(1 << 30)) {
    CloseHandle(h);
    return false;
  }
  out.resize((size_t)size.QuadPart);
  size_t done = 0;
  while (done < out.size()) {
    DWORD read = 0;
    const DWORD want = (DWORD)std::min<size_t>(out.size() - done, 1u << 20);
    if (!ReadFile(h, out.data() + done, want, &read, nullptr) || read == 0) break;
    done += read;
  }
  CloseHandle(h);
  if (done != out.size()) {
    out.clear();
    return false;
  }
  return true;
}

// Writes `size` bytes to `path`, replacing any existing file.
inline bool writeFileBytes(const std::wstring& path, const void* data, size_t size) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  const char* p = (const char*)data;
  size_t done = 0;
  while (done < size) {
    DWORD written = 0;
    const DWORD want = (DWORD)std::min<size_t>(size - done, 1u << 20);
    if (!WriteFile(h, p + done, want, &written, nullptr) || written == 0) break;
    done += written;
  }
  CloseHandle(h);
  return done == size;
}

// UTF-8 path overloads: everything outside model_fetch.cpp keeps paths as std::string.
inline bool readFileBytes(const std::string& utf8Path, std::string& out) {
  return readFileBytes(widenUtf8(utf8Path), out);
}
inline bool writeFileBytes(const std::string& utf8Path, const void* data, size_t size) {
  return writeFileBytes(widenUtf8(utf8Path), data, size);
}

// Narrow form for third-party APIs that open paths with the process code page (Paddle's
// Config::SetModel, OpenCV's imread). Converting to CP_ACP keeps the path correct whether
// or not the manifest's <activeCodePage> is honoured: with it ACP is 65001 (UTF-8), without
// it ACP is the system code page (CP936 on Chinese Windows).
inline std::string toActiveCodePage(const std::wstring& path) {
  if (path.empty()) return "";
  const int n = WideCharToMultiByte(CP_ACP, 0, path.data(), (int)path.size(), nullptr, 0, nullptr,
                                    nullptr);
  if (n <= 0) return "";
  std::string s((size_t)n, '\0');
  WideCharToMultiByte(CP_ACP, 0, path.data(), (int)path.size(), s.data(), n, nullptr, nullptr);
  return s;
}

// Converts a command-line argument to UTF-8. main()'s argv is encoded in the process code
// page, not UTF-8: with the manifest active that is 65001 and this is a no-op, but on a
// system that ignores <activeCodePage> it is CP936 and passing argv straight to the
// UTF-8 path helpers would mangle every Chinese argument.
inline std::string fromActiveCodePage(const char* arg) {
  if (!arg || !*arg) return "";
  const int len = (int)std::strlen(arg);
  const int n = MultiByteToWideChar(CP_ACP, 0, arg, len, nullptr, 0);
  if (n <= 0) return arg;
  std::wstring w((size_t)n, L'\0');
  MultiByteToWideChar(CP_ACP, 0, arg, len, w.data(), n);
  return narrowUtf8(w);
}

}  // namespace tr
