#include "model_fetch.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <winhttp.h>
#include <wincrypt.h>

#include <algorithm>
#include <cstdint>

#include "nlohmann/json.hpp"
#include "../resources/resource.h"

namespace tr {
namespace {

std::wstring widen(const std::string& s) {
  if (s.empty()) return L"";
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}

bool fileSizeOf(const std::wstring& path, long long& out) {
  WIN32_FILE_ATTRIBUTE_DATA fad;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return false;
  out = ((long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
  return true;
}

// Return lowercase hex sha256 of a file. ok=false if it cannot be hashed.
std::string sha256Hex(const std::wstring& path, bool& ok) {
  ok = false;
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return {};

  std::string hex;
  HCRYPTPROV prov = 0;
  HCRYPTHASH hash = 0;
  if (CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT)) {
    if (CryptCreateHash(prov, CALG_SHA_256, 0, 0, &hash)) {
      std::vector<BYTE> buf(1 << 20);
      DWORD read = 0;
      bool hashed = true;
      while (ReadFile(f, buf.data(), (DWORD)buf.size(), &read, nullptr) && read > 0) {
        if (!CryptHashData(hash, buf.data(), read, 0)) {
          hashed = false;
          break;
        }
      }
      BYTE digest[32];
      DWORD dlen = sizeof(digest);
      if (hashed && CryptGetHashParam(hash, HP_HASHVAL, digest, &dlen, 0)) {
        static const char* kHex = "0123456789abcdef";
        for (DWORD i = 0; i < dlen; ++i) {
          hex.push_back(kHex[digest[i] >> 4]);
          hex.push_back(kHex[digest[i] & 0xF]);
        }
        ok = true;
      }
      CryptDestroyHash(hash);
    }
    CryptReleaseContext(prov, 0);
  }
  CloseHandle(f);
  return hex;
}

bool iequalsAscii(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    char ca = a[i], cb = b[i];
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) return false;
  }
  return true;
}

// GET `url` into `destPath`, reporting download progress. Cancellable.
bool httpDownload(const std::wstring& url, const std::wstring& destPath,
                  const std::atomic<bool>* cancel, const std::function<void(int)>& onPct,
                  std::wstring& error) {
  URL_COMPONENTS uc{};
  uc.dwStructSize = sizeof(uc);
  uc.dwSchemeLength = uc.dwHostNameLength = uc.dwUrlPathLength = uc.dwExtraInfoLength = (DWORD)-1;
  if (!WinHttpCrackUrl(url.c_str(), (DWORD)url.size(), 0, &uc)) {
    error = L"模型下载地址无效";
    return false;
  }
  std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
  std::wstring path(uc.lpszUrlPath, uc.dwUrlPathLength);
  if (uc.dwExtraInfoLength) path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);

  HINTERNET session = WinHttpOpen(L"Snap2Excel-PP/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (!session) {
    error = L"网络初始化失败";
    return false;
  }
  WinHttpSetTimeouts(session, 30000, 30000, 60000, 120000);

  bool ok = false;
  HINTERNET connect = nullptr, request = nullptr;
  HANDLE file = INVALID_HANDLE_VALUE;
  do {
    connect = WinHttpConnect(session, host.c_str(), uc.nPort, 0);
    if (!connect) {
      error = L"无法连接模型服务器";
      break;
    }
    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    request = WinHttpOpenRequest(connect, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                 WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!request) {
      error = L"无法创建下载请求";
      break;
    }
    if (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA,
                            0, 0, 0) ||
        !WinHttpReceiveResponse(request, nullptr)) {
      error = L"模型下载请求失败（网络错误）";
      break;
    }

    DWORD status = 0, statusLen = sizeof(status);
    WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusLen, WINHTTP_NO_HEADER_INDEX);
    if (status != 200) {
      error = L"模型下载失败（HTTP " + std::to_wstring(status) + L"）";
      break;
    }

    unsigned long long total = 0;
    DWORD clen = 0, clenLen = sizeof(clen);
    if (WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &clen, &clenLen, WINHTTP_NO_HEADER_INDEX))
      total = clen;

    file = CreateFileW(destPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
      error = L"无法写入模型文件（磁盘/权限？）";
      break;
    }

    std::vector<BYTE> buf(1 << 16);
    unsigned long long received = 0;
    bool good = true;
    for (;;) {
      if (cancel && cancel->load()) {
        error = L"已取消";
        good = false;
        break;
      }
      DWORD read = 0;
      if (!WinHttpReadData(request, buf.data(), (DWORD)buf.size(), &read)) {
        error = L"模型下载中断（网络错误）";
        good = false;
        break;
      }
      if (read == 0) break;  // done
      DWORD written = 0;
      if (!WriteFile(file, buf.data(), read, &written, nullptr) || written != read) {
        error = L"写入模型文件失败";
        good = false;
        break;
      }
      received += read;
      if (onPct) onPct(total ? (int)(received * 100 / total) : -1);
    }
    if (!good) break;
    ok = true;
  } while (false);

  if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
  if (request) WinHttpCloseHandle(request);
  if (connect) WinHttpCloseHandle(connect);
  WinHttpCloseHandle(session);
  if (!ok) DeleteFileW(destPath.c_str());
  return ok;
}

void removeTree(const std::wstring& dir) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
      std::wstring full = dir + L"\\" + fd.cFileName;
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        removeTree(full);
      else
        DeleteFileW(full.c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  RemoveDirectoryW(dir.c_str());
}

// Move every regular file under srcDir (recursively) into dstDir, flattened by
// basename. Mirrors tools/fetch_models.py and tolerates any leading ./<name>_infer/.
bool flattenMove(const std::wstring& srcDir, const std::wstring& dstDir) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((srcDir + L"\\*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return true;
  bool ok = true;
  do {
    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
    std::wstring full = srcDir + L"\\" + fd.cFileName;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      if (!flattenMove(full, dstDir)) ok = false;
    } else if (!MoveFileExW(full.c_str(), (dstDir + L"\\" + fd.cFileName).c_str(),
                            MOVEFILE_REPLACE_EXISTING)) {
      ok = false;
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return ok;
}

// Extract a model tar into targetDir, flattening away any leading directory.
bool extractTar(const std::wstring& tarPath, const std::wstring& targetDir, std::wstring& error) {
  const std::wstring stage = targetDir + L".extract";
  removeTree(stage);
  CreateDirectoryW(stage.c_str(), nullptr);

  std::wstring cmd = L"tar.exe -xf \"" + tarPath + L"\" -C \"" + stage + L"\"";
  std::vector<wchar_t> cmdline(cmd.begin(), cmd.end());
  cmdline.push_back(0);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                      nullptr, &si, &pi)) {
    removeTree(stage);
    error = L"无法启动解包程序 tar.exe";
    return false;
  }
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 0;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  if (code != 0) {
    removeTree(stage);
    error = L"模型解包失败（tar 退出码 " + std::to_wstring(code) + L"）";
    return false;
  }

  CreateDirectoryW(targetDir.c_str(), nullptr);
  bool ok = flattenMove(stage, targetDir);
  removeTree(stage);
  if (!ok) {
    error = L"模型文件移动失败（磁盘/权限？）";
    return false;
  }
  return true;
}

std::wstring joinPath(const std::wstring& a, const std::string& b) {
  std::wstring r = a;
  if (!r.empty() && r.back() != L'\\' && r.back() != L'/') r.push_back(L'\\');
  return r + widen(b);
}

}  // namespace

bool loadEmbeddedModelCatalog(ModelCatalog& out) {
  HRSRC hrs = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_MODELS_JSON), RT_RCDATA);
  if (!hrs) return false;
  DWORD size = SizeofResource(nullptr, hrs);
  HGLOBAL hg = LoadResource(nullptr, hrs);
  if (!hg || size == 0) return false;
  const char* data = (const char*)LockResource(hg);
  if (!data) return false;

  auto j = nlohmann::json::parse(std::string(data, size), nullptr, false);
  if (j.is_discarded() || !j.is_object()) return false;

  out.urlTemplate = j.value("url_template", std::string());
  out.models.clear();
  for (const auto& m : j.value("models", nlohmann::json::array())) {
    ModelSpec s;
    s.id = m.value("id", std::string());
    s.dir = m.value("dir", s.id);
    s.display = m.value("display", s.id);
    s.size = m.value("size", (long long)0);
    s.sha256 = m.value("sha256", std::string());
    if (!s.id.empty()) out.models.push_back(std::move(s));
  }
  return !out.urlTemplate.empty();
}

const ModelSpec* findModelSpec(const ModelCatalog& cat, const std::string& id) {
  for (const auto& m : cat.models)
    if (m.id == id) return &m;
  return nullptr;
}

bool modelDirReady(const std::wstring& modelsDir, const std::string& dir) {
  std::wstring base = joinPath(modelsDir, dir);
  for (const wchar_t* f : {L"\\inference.json", L"\\inference.pdiparams", L"\\inference.yml"})
    if (GetFileAttributesW((base + f).c_str()) == INVALID_FILE_ATTRIBUTES) return false;
  return true;
}

bool ensureModels(const ModelCatalog& cat, const std::wstring& modelsDir,
                  const std::vector<std::string>& ids, const FetchProgress& progress,
                  const std::atomic<bool>* cancel, std::wstring& error) {
  CreateDirectoryW(modelsDir.c_str(), nullptr);

  for (const auto& id : ids) {
    if (modelDirReady(modelsDir, id)) continue;  // already installed

    const ModelSpec* spec = findModelSpec(cat, id);
    if (!spec) {
      error = L"未知模型：" + widen(id);
      return false;
    }
    const std::wstring label = widen(spec->display.empty() ? spec->id : spec->display);
    const std::wstring tarPath = joinPath(modelsDir, spec->id + "_infer.tar");
    const std::wstring targetDir = joinPath(modelsDir, spec->dir);

    // Reuse an already-downloaded archive if its size and hash match.
    bool haveTar = false;
    long long sz = 0;
    if (spec->size > 0 && fileSizeOf(tarPath, sz) && sz == spec->size) {
      haveTar = true;
      if (!spec->sha256.empty()) {
        bool ok = false;
        if (!iequalsAscii(sha256Hex(tarPath, ok), spec->sha256) || !ok) {
          DeleteFileW(tarPath.c_str());
          haveTar = false;
        }
      }
    }

    if (!haveTar) {
      std::string url = cat.urlTemplate;
      size_t pos = url.find("{name}");
      if (pos != std::string::npos) url.replace(pos, 6, spec->id);
      if (progress) progress(0, L"正在下载模型 " + label + L" …");
      bool ok = httpDownload(widen(url), tarPath, cancel,
                             [&](int pct) {
                               if (progress && pct >= 0)
                                 progress(pct, L"正在下载模型 " + label + L"  " +
                                                  std::to_wstring(pct) + L"%");
                             },
                             error);
      if (!ok) return false;

      long long got = 0;
      if (spec->size > 0 && (!fileSizeOf(tarPath, got) || got != spec->size)) {
        DeleteFileW(tarPath.c_str());
        error = L"模型大小校验失败：" + label;
        return false;
      }
      if (!spec->sha256.empty()) {
        bool ok2 = false;
        std::string h = sha256Hex(tarPath, ok2);
        if (!ok2 || !iequalsAscii(h, spec->sha256)) {
          DeleteFileW(tarPath.c_str());
          error = L"模型 SHA-256 校验失败：" + label;
          return false;
        }
      }
    }

    if (progress) progress(-1, L"正在解包模型 " + label + L" …");
    if (!extractTar(tarPath, targetDir, error)) return false;
    DeleteFileW(tarPath.c_str());

    if (!modelDirReady(modelsDir, spec->dir)) {
      error = L"模型解包后缺少文件：" + label;
      return false;
    }
  }
  return true;
}

}  // namespace tr
