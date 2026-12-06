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

// nlohmann::json rejects a leading UTF-8 BOM; tolerate files saved with one.
std::string withoutBom(std::string s) {
  if (s.size() >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB &&
      (unsigned char)s[2] == 0xBF)
    s.erase(0, 3);
  return s;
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
                  std::wstring& error, bool quick = false) {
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
  // Model tars are large; the tiny config assets use short timeouts so shutdown (which
  // joins the update thread) never waits long on a stalled socket.
  WinHttpSetTimeouts(session, quick ? 5000 : 30000, quick ? 5000 : 30000,
                     quick ? 5000 : 60000, quick ? 10000 : 120000);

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
    // Follow HTTPS redirects (GitHub's /releases/latest/download/<asset> 302s to the
    // objects host), but never downgrade to plain HTTP.
    DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect));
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

std::string readResourceText(int id) {
  HRSRC hrs = FindResourceW(nullptr, MAKEINTRESOURCEW((WORD)id), RT_RCDATA);
  if (!hrs) return {};
  DWORD size = SizeofResource(nullptr, hrs);
  HGLOBAL hg = LoadResource(nullptr, hrs);
  if (!hg || size == 0) return {};
  const char* data = (const char*)LockResource(hg);
  return data ? std::string(data, size) : std::string();
}

bool readFileText(const std::wstring& path, std::string& out) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER sz{};
  bool ok = GetFileSizeEx(f, &sz) && sz.QuadPart <= (LONGLONG)64 * 1024 * 1024;
  if (ok) {
    out.resize((size_t)sz.QuadPart);
    DWORD read = 0;
    ok = out.empty() || (ReadFile(f, out.data(), (DWORD)out.size(), &read, nullptr) &&
                         read == out.size());
  }
  CloseHandle(f);
  return ok;
}

// Write via a sibling temp file then replace, so a partial write never corrupts the target.
bool writeFileAtomic(const std::wstring& dest, const std::string& bytes) {
  std::wstring tmp = dest + L".tmp";
  HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                         nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  DWORD written = 0;
  bool ok = bytes.empty() || (WriteFile(f, bytes.data(), (DWORD)bytes.size(), &written, nullptr) &&
                              written == bytes.size());
  CloseHandle(f);
  if (!ok || !MoveFileExW(tmp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileW(tmp.c_str());
    return false;
  }
  return true;
}

bool parseChoiceList(const nlohmann::json& arr, std::vector<Choice>& out, bool valueField) {
  if (!arr.is_array() || arr.empty()) return false;
  out.clear();
  for (const auto& item : arr) {
    if (!item.is_object()) return false;
    Choice c;
    c.label = widen(item.value("label", std::string()));
    c.dir = widen(item.value(valueField ? "value" : "dir", std::string()));
    c.isDefault = item.value("default", false);
    if (c.label.empty() || c.dir.empty()) return false;
    out.push_back(std::move(c));
  }
  return true;
}

bool parseAppConfigJson(const std::string& text, AppConfig& out) {
  try {
    auto j = nlohmann::json::parse(withoutBom(text));
    if (!j.is_object()) return false;
    AppConfig c;
    c.version = j.value("version", 0);
    if (!j.contains("github") || !j["github"].is_object()) return false;
    const auto& gh = j["github"];
    c.githubOwner = gh.value("owner", std::string());
    c.githubRepo = gh.value("repo", std::string());
    if (!gh.contains("assets") || !gh["assets"].is_array()) return false;
    for (const auto& a : gh["assets"])
      if (a.is_string()) c.updateAssets.push_back(a.get<std::string>());
    if (c.version <= 0 || c.githubOwner.empty() || c.githubRepo.empty() ||
        c.updateAssets.empty())
      return false;
    if (!j.contains("structure") || !parseChoiceList(j["structure"], c.structure, false))
      return false;
    if (!j.contains("det") || !parseChoiceList(j["det"], c.det, false)) return false;
    if (!j.contains("rec") || !parseChoiceList(j["rec"], c.rec, false)) return false;
    if (!j.contains("ocr_sources") || !parseChoiceList(j["ocr_sources"], c.ocrSources, true))
      return false;
    if (!j.contains("aux") || !j["aux"].is_object()) return false;
    const auto& aux = j["aux"];
    c.auxTableCls = aux.value("table_cls", std::string());
    c.auxCellWired = aux.value("cell_wired", std::string());
    c.auxCellWireless = aux.value("cell_wireless", std::string());
    if (c.auxTableCls.empty() || c.auxCellWired.empty() || c.auxCellWireless.empty())
      return false;
    out = std::move(c);
    return true;
  } catch (...) {
    return false;
  }
}

bool parseModelCatalogJson(const std::string& text, ModelCatalog& out) {
  try {
    auto j = nlohmann::json::parse(withoutBom(text));
    if (!j.is_object()) return false;
    ModelCatalog c;
    c.version = j.value("version", 0);
    c.urlTemplate = j.value("url_template", std::string());
    if (c.version <= 0 || c.urlTemplate.empty() || !j.contains("models") ||
        !j["models"].is_array() || j["models"].empty())
      return false;
    for (const auto& m : j["models"]) {
      if (!m.is_object()) return false;
      ModelSpec s;
      s.id = m.value("id", std::string());
      s.dir = m.value("dir", s.id);
      s.display = m.value("display", s.id);
      s.size = m.value("size", (long long)0);
      s.sha256 = m.value("sha256", std::string());
      if (s.id.empty()) return false;
      c.models.push_back(std::move(s));
    }
    out = std::move(c);
    return true;
  } catch (...) {
    return false;
  }
}

}  // namespace

std::wstring exeDir() {
  wchar_t p[MAX_PATH] = L"";
  GetModuleFileNameW(nullptr, p, MAX_PATH);
  std::wstring s = p;
  size_t slash = s.find_last_of(L"\\/");
  return slash == std::wstring::npos ? s : s.substr(0, slash);
}

bool loadAppConfig(AppConfig& out) {
  AppConfig embedded;
  const bool haveEmbedded = parseAppConfigJson(readResourceText(IDR_CONFIG_JSON), embedded);
  AppConfig disk;
  std::string text;
  const bool haveDisk =
      readFileText(exeDir() + L"\\config.json", text) && parseAppConfigJson(text, disk);
  if (haveDisk && (!haveEmbedded || disk.version >= embedded.version)) {
    out = std::move(disk);
    return true;
  }
  if (haveEmbedded) {
    out = std::move(embedded);
    return true;
  }
  return false;
}

bool loadModelCatalog(ModelCatalog& out) {
  ModelCatalog embedded;
  const bool haveEmbedded = parseModelCatalogJson(readResourceText(IDR_MODELS_JSON), embedded);
  ModelCatalog disk;
  std::string text;
  const bool haveDisk =
      readFileText(exeDir() + L"\\models.json", text) && parseModelCatalogJson(text, disk);
  if (haveDisk && (!haveEmbedded || disk.version >= embedded.version)) {
    out = std::move(disk);
    return true;
  }
  if (haveEmbedded) {
    out = std::move(embedded);
    return true;
  }
  return false;
}

bool updateConfigFromRelease(const std::string& owner, const std::string& repo,
                             const std::vector<std::string>& assets, int currentConfigVersion,
                             int currentModelsVersion, const std::wstring& dir,
                             const std::atomic<bool>* cancel, bool& updated) {
  updated = false;
  if (owner.empty() || repo.empty()) return false;

  for (const std::string& asset : assets) {
    if (cancel && cancel->load()) break;
    const std::wstring wAsset = widen(asset);
    const std::wstring url = L"https://github.com/" + widen(owner) + L"/" + widen(repo) +
                             L"/releases/latest/download/" + wAsset;
    const std::wstring tmp = dir + L"\\" + wAsset + L".tmp";

    std::wstring error;
    if (!httpDownload(url, tmp, cancel, nullptr, error, /*quick=*/true)) {
      DeleteFileW(tmp.c_str());
      continue;
    }
    std::string text;
    if (!readFileText(tmp, text)) {
      DeleteFileW(tmp.c_str());
      continue;
    }

    // Validate against the expected schema and compare versions.
    int remoteVersion = 0;
    bool valid = false;
    if (asset == "config.json") {
      AppConfig c;
      valid = parseAppConfigJson(text, c);
      remoteVersion = c.version;
    } else if (asset == "models.json") {
      ModelCatalog c;
      valid = parseModelCatalogJson(text, c);
      remoteVersion = c.version;
    } else {
      valid = false;
    }
    const int current = (asset == "config.json") ? currentConfigVersion : currentModelsVersion;

    if (valid && remoteVersion > current &&
        writeFileAtomic(dir + L"\\" + wAsset, text)) {
      updated = true;
    } else {
      DeleteFileW(tmp.c_str());
    }
  }
  return updated;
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
