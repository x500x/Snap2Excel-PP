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
#include <cstdio>
#include <cstring>

// Archive extraction is done in-process: model packages are uncompressed ustar tars and
// release packages are deflated zips. Windows only ships tar.exe from 1709 onward (and
// slimmed-down images often remove it), so relying on it failed on older/trimmed systems.
// The zlib-compatible name macros are disabled so miniz's `crc32`/`z_stream` renames never
// leak into this translation unit.
#define MINIZ_NO_ZLIB_APIS
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz/miniz.h"
#include "microtar/microtar.h"

#include "nlohmann/json.hpp"
#include "win_path.h"
#include "../resources/resource.h"

namespace tr {
namespace {

std::wstring widen(const std::string& s) { return widenUtf8(s); }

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

// GET `url` into `destPath`, reporting download progress. Cancellable. When `resumable`
// is set and a partial file is already on disk, the transfer continues from where it
// stopped via an HTTP Range request (a server that ignores Range restarts it instead);
// on failure the partial file is kept so a later attempt can resume.
bool httpDownload(const std::wstring& url, const std::wstring& destPath,
                  const std::atomic<bool>* cancel, const std::function<void(int)>& onPct,
                  std::wstring& error, bool quick = false, bool resumable = false) {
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
  for (;;) {
    HINTERNET connect = WinHttpConnect(session, host.c_str(), uc.nPort, 0);
    if (!connect) {
      error = L"无法连接模型服务器";
      break;
    }
    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET request = WinHttpOpenRequest(connect, L"GET", path.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           flags);
    if (!request) {
      WinHttpCloseHandle(connect);
      error = L"无法创建下载请求";
      break;
    }
    // Follow HTTPS redirects (GitHub's /releases/latest/download/<asset> 302s to the
    // objects host), but never downgrade to plain HTTP.
    DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect));

    // Continue an interrupted transfer from the byte offset already on disk.
    long long resumeFrom = 0;
    if (resumable) fileSizeOf(destPath, resumeFrom);
    if (resumeFrom > 0) {
      const std::wstring range = L"Range: bytes=" + std::to_wstring(resumeFrom) + L"-\r\n";
      WinHttpAddRequestHeaders(request, range.c_str(), (DWORD)-1L,
                               WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    }

    const bool sent = WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                         WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                      WinHttpReceiveResponse(request, nullptr);

    DWORD status = 0, statusLen = sizeof(status);
    if (sent)
      WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                          WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusLen,
                          WINHTTP_NO_HEADER_INDEX);
    // 206 means the server honoured the range; 200 means it ignored it and sent the whole
    // file, so the partial copy must be discarded rather than appended to.
    const bool partial = resumeFrom > 0 && status == 206;
    if (sent && status == 416) {
      // The partial file is already at least as long as the remote one. Report success and
      // let the caller's size/SHA-256 check decide; a bad prefix is deleted and retried
      // there, which avoids re-downloading a large file that may well be complete.
      WinHttpCloseHandle(request);
      WinHttpCloseHandle(connect);
      ok = true;
      break;
    }
    if (!sent || (status != 200 && !partial)) {
      WinHttpCloseHandle(request);
      WinHttpCloseHandle(connect);
      error = sent ? L"模型下载失败（HTTP " + std::to_wstring(status) + L"）"
                   : L"模型下载请求失败（网络错误）";
      break;
    }

    unsigned long long total = 0;
    DWORD clen = 0, clenLen = sizeof(clen);
    if (WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &clen, &clenLen, WINHTTP_NO_HEADER_INDEX))
      total = partial ? (unsigned long long)resumeFrom + clen : clen;

    HANDLE file = CreateFileW(destPath.c_str(), GENERIC_WRITE, 0, nullptr,
                              partial ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
      WinHttpCloseHandle(request);
      WinHttpCloseHandle(connect);
      error = L"无法写入模型文件（磁盘/权限？）";
      break;
    }
    if (partial) {
      LARGE_INTEGER off{};
      off.QuadPart = resumeFrom;
      if (!SetFilePointerEx(file, off, nullptr, FILE_BEGIN)) {
        CloseHandle(file);
        WinHttpCloseHandle(request);
        WinHttpCloseHandle(connect);
        error = L"无法写入模型文件（磁盘/权限？）";
        break;
      }
    }

    std::vector<BYTE> buf(1 << 16);
    unsigned long long received = partial ? (unsigned long long)resumeFrom : 0;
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
    CloseHandle(file);
    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    if (good) ok = true;
    break;
  }
  WinHttpCloseHandle(session);
  // A resumable partial transfer is kept so the next attempt can continue it; anything
  // else that failed is a corrupt or unwanted file and is removed.
  if (!ok && !resumable) DeleteFileW(destPath.c_str());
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

// Create every parent directory of `path` (which itself is not created).
void createParents(const std::wstring& path) {
  for (size_t i = path.find_first_of(L"\\/"); i != std::wstring::npos;
       i = path.find_first_of(L"\\/", i + 1))
    CreateDirectoryW(path.substr(0, i).c_str(), nullptr);
}

// Turn an archive entry name into a path relative to the destination. Absolute paths,
// drive letters and ".." components are rejected so an archive can never write outside
// the directory it is being extracted into.
bool safeEntryName(std::string name, std::wstring& out) {
  for (char& c : name)
    if (c == '/') c = '\\';
  while (!name.empty() && (name[0] == '.' && name.size() > 1 && name[1] == '\\'))
    name.erase(0, 2);  // drop a leading "./"
  if (name.empty() || name[0] == '\\' || name.find(':') != std::string::npos) return false;
  size_t start = 0;
  while (start <= name.size()) {
    size_t sep = name.find('\\', start);
    if (sep == std::string::npos) sep = name.size();
    if (sep - start == 2 && name.compare(start, 2, "..") == 0) return false;
    start = sep + 1;
  }
  out = widen(name);
  return true;
}

int tarRead(mtar_t* tar, void* data, unsigned size) {
  return fread(data, 1, size, (FILE*)tar->stream) == size ? MTAR_ESUCCESS : MTAR_EREADFAIL;
}
int tarSeek(mtar_t* tar, unsigned pos) {
  return fseek((FILE*)tar->stream, (long)pos, SEEK_SET) == 0 ? MTAR_ESUCCESS : MTAR_ESEEKFAIL;
}
int tarClose(mtar_t* tar) {
  fclose((FILE*)tar->stream);
  return MTAR_ESUCCESS;
}

// Extract an uncompressed ustar archive (the model packages) into dest.
bool extractTarArchive(const std::wstring& archive, const std::wstring& dest,
                       std::wstring& error) {
  FILE* file = _wfopen(archive.c_str(), L"rb");
  if (!file) {
    error = L"无法打开模型压缩包";
    return false;
  }
  mtar_t tar{};
  tar.read = tarRead;
  tar.seek = tarSeek;
  tar.close = tarClose;
  tar.stream = file;

  bool ok = true;
  for (;;) {
    mtar_header_t h{};
    const int err = mtar_read_header(&tar, &h);
    if (err == MTAR_ENULLRECORD) break;  // end-of-archive marker
    if (err != MTAR_ESUCCESS) {
      error = L"模型压缩包已损坏（" + widen(mtar_strerror(err)) + L"）";
      ok = false;
      break;
    }
    std::wstring rel;
    if (!safeEntryName(h.name, rel)) {
      error = L"模型压缩包包含非法路径";
      ok = false;
      break;
    }
    const std::wstring full = dest + L"\\" + rel;
    if (h.type == MTAR_TDIR) {
      CreateDirectoryW(full.c_str(), nullptr);
      mtar_next(&tar);
      continue;
    }
    if (h.type != MTAR_TREG && h.type != '\0') {
      mtar_next(&tar);  // links/devices never appear in model packages; skip them
      continue;
    }
    createParents(full);
    HANDLE out = CreateFileW(full.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) {
      error = L"写入模型文件失败（磁盘/权限？）";
      ok = false;
      break;
    }
    unsigned remaining = h.size;
    while (remaining > 0) {
      char buf[64 * 1024];
      const unsigned chunk = remaining < sizeof(buf) ? remaining : (unsigned)sizeof(buf);
      DWORD written = 0;
      if (mtar_read_data(&tar, buf, chunk) != MTAR_ESUCCESS ||
          !WriteFile(out, buf, chunk, &written, nullptr) || written != chunk) {
        ok = false;
        break;
      }
      remaining -= chunk;
    }
    CloseHandle(out);
    if (!ok) {
      error = L"解包模型文件失败";
      break;
    }
    mtar_next(&tar);
  }
  mtar_close(&tar);
  return ok;
}

// Extract a deflated zip (the release package) into dest.
//
// miniz's file APIs take narrow paths and open them with the process code page, so the
// archive is read into memory and each entry is extracted to memory and written through
// CreateFileW instead. The package is ~80 MB, which is fine to hold briefly.
bool extractZipArchive(const std::wstring& archive, const std::wstring& dest,
                       std::wstring& error) {
  std::string archiveBytes;
  if (!readFileBytes(archive, archiveBytes)) {  // up to 1 GB; the package is ~80 MB
    error = L"无法打开更新包";
    return false;
  }

  mz_zip_archive zip{};
  if (!mz_zip_reader_init_mem(&zip, archiveBytes.data(), archiveBytes.size(), 0)) {
    error = L"无法打开更新包";
    return false;
  }
  bool ok = true;
  const mz_uint count = mz_zip_reader_get_num_files(&zip);
  for (mz_uint i = 0; i < count; ++i) {
    mz_zip_archive_file_stat st{};
    std::wstring rel;
    if (!mz_zip_reader_file_stat(&zip, i, &st) || !safeEntryName(st.m_filename, rel)) {
      error = L"更新包已损坏或包含非法路径";
      ok = false;
      break;
    }
    const std::wstring full = dest + L"\\" + rel;
    if (st.m_is_directory) {
      CreateDirectoryW(full.c_str(), nullptr);
      continue;
    }
    createParents(full);
    std::string data((size_t)st.m_uncomp_size, '\0');
    if (st.m_uncomp_size > 0 &&
        !mz_zip_reader_extract_to_mem(&zip, i, data.data(), data.size(), 0)) {
      error = L"解包更新文件失败（压缩包已损坏）";
      ok = false;
      break;
    }
    std::wstring why;
    if (!writeFileBytes(full, data.data(), data.size(), &why)) {
      error = L"写入更新文件失败：" + (why.empty() ? L"磁盘/权限？" : why);
      ok = false;
      break;
    }
  }
  mz_zip_reader_end(&zip);
  return ok;
}

// Extract a model tar into targetDir, flattening away any leading directory.
bool extractTar(const std::wstring& tarPath, const std::wstring& targetDir, std::wstring& error) {
  const std::wstring stage = targetDir + L".extract";
  removeTree(stage);
  CreateDirectoryW(stage.c_str(), nullptr);
  if (!extractTarArchive(tarPath, stage, error)) {
    removeTree(stage);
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

bool readFileText(const std::wstring& path, std::string& out) { return readFileBytes(path, out); }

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

std::vector<int> parseVersion(const std::string& v) {
  std::vector<int> parts;
  size_t i = 0;
  while (i < v.size() && (v[i] < '0' || v[i] > '9')) ++i;  // skip a leading "v"
  while (i < v.size() && parts.size() < 4) {
    int n = 0;
    bool any = false;
    while (i < v.size() && v[i] >= '0' && v[i] <= '9') {
      n = n * 10 + (v[i] - '0');
      ++i;
      any = true;
    }
    if (!any) break;
    parts.push_back(n);
    if (i < v.size() && v[i] == '.') ++i;
    else break;
  }
  return parts;
}

// Returns <0, 0, >0 comparing dotted numeric versions.
int compareVersions(const std::string& a, const std::string& b) {
  const std::vector<int> va = parseVersion(a), vb = parseVersion(b);
  for (size_t i = 0; i < 4; ++i) {
    const int x = i < va.size() ? va[i] : 0;
    const int y = i < vb.size() ? vb[i] : 0;
    if (x != y) return x < y ? -1 : 1;
  }
  return 0;
}

struct SoftwareManifest {
  std::string version, zip, sha256;
};

bool parseSoftwareManifest(const std::string& text, SoftwareManifest& out) {
  try {
    auto j = nlohmann::json::parse(withoutBom(text));
    if (!j.is_object()) return false;
    SoftwareManifest m;
    m.version = j.value("version", std::string());
    m.zip = j.value("zip", std::string());
    m.sha256 = j.value("sha256", std::string());
    // The zip name becomes a URL segment and a local file name: keep it a plain basename.
    if (m.version.empty() || m.zip.empty() || m.sha256.size() < 64 ||
        m.zip.find_first_of("\\/:") != std::string::npos ||
        m.zip.find("..") != std::string::npos)
      return false;
    out = std::move(m);
    return true;
  } catch (...) {
    return false;
  }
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
    c.softwareManifest = "update.json";
    if (gh.contains("software") && gh["software"].is_object()) {
      const std::string m = gh["software"].value("manifest", std::string());
      if (!m.empty()) c.softwareManifest = m;
    }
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
                             const std::atomic<bool>* cancel, bool& updated,
                             std::wstring& error) {
  updated = false;
  error.clear();
  if (owner.empty() || repo.empty()) return false;

  for (const std::string& asset : assets) {
    if (cancel && cancel->load()) break;
    const std::wstring wAsset = widen(asset);
    const std::wstring url = L"https://github.com/" + widen(owner) + L"/" + widen(repo) +
                             L"/releases/latest/download/" + wAsset;
    const std::wstring tmp = dir + L"\\" + wAsset + L".tmp";

    std::wstring dlError;
    if (!httpDownload(url, tmp, cancel, nullptr, dlError, /*quick=*/true)) {
      DeleteFileW(tmp.c_str());
      if (cancel && cancel->load()) break;
      error = L"下载 " + wAsset + L" 失败：" + (dlError.empty() ? L"网络错误" : dlError);
      continue;
    }
    std::string text;
    const bool readOk = readFileText(tmp, text);
    DeleteFileW(tmp.c_str());  // the temp copy is only an intermediate
    if (!readOk) {
      error = L"读取 " + wAsset + L" 失败";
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
      continue;  // not a config asset; nothing to validate or install
    }
    const int current = (asset == "config.json") ? currentConfigVersion : currentModelsVersion;

    if (!valid) {
      error = L"更新清单格式无效：" + wAsset;
    } else if (remoteVersion > current) {
      if (writeFileAtomic(dir + L"\\" + wAsset, text))
        updated = true;
      else
        error = L"写入 " + wAsset + L" 失败（磁盘/权限？）";
    }
  }
  return updated;
}

bool hasStagedSoftwareUpdate(const std::wstring& dir) {
  return GetFileAttributesW((dir + L"\\update\\ready.txt").c_str()) != INVALID_FILE_ATTRIBUTES &&
         GetFileAttributesW((dir + L"\\update\\staging\\Snap2Excel-PP.exe").c_str()) !=
             INVALID_FILE_ATTRIBUTES;
}

std::wstring stagedSoftwareVersion(const std::wstring& dir) {
  if (!hasStagedSoftwareUpdate(dir)) return L"";
  std::string text;
  if (!readFileText(dir + L"\\update\\ready.txt", text)) return L"";
  // ready.txt holds the version written by stageSoftwareUpdate (newline-terminated).
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
    text.pop_back();
  return widen(text);
}

bool stageSoftwareUpdate(const std::string& owner, const std::string& repo,
                         const std::string& manifestAsset, const std::string& currentVersion,
                         const std::wstring& dir, const std::atomic<bool>* cancel,
                         std::wstring& stagedVersion, std::wstring& error) {
  error.clear();
  if (owner.empty() || repo.empty() || manifestAsset.empty()) {
    error = L"未配置更新源";
    return false;
  }

  const std::wstring base = L"https://github.com/" + widen(owner) + L"/" + widen(repo) +
                            L"/releases/latest/download/";
  const std::wstring updateDir = dir + L"\\update";
  CreateDirectoryW(updateDir.c_str(), nullptr);

  // 1) Fetch and parse the software manifest (version + zip asset + sha256).
  const std::wstring manifestTmp = updateDir + L"\\" + widen(manifestAsset) + L".tmp";
  std::wstring dlError;
  if (!httpDownload(base + widen(manifestAsset), manifestTmp, cancel, nullptr, dlError, true)) {
    DeleteFileW(manifestTmp.c_str());
    if (cancel && cancel->load()) return false;
    error = L"无法下载更新清单：" + (dlError.empty() ? L"网络错误" : dlError);
    return false;
  }
  std::string text;
  const bool haveText = readFileText(manifestTmp, text);
  DeleteFileW(manifestTmp.c_str());
  SoftwareManifest m;
  if (!haveText) {
    error = L"无法读取更新清单";
    return false;
  }
  if (!parseSoftwareManifest(text, m)) {
    error = L"更新清单格式无效";
    return false;
  }
  if (compareVersions(m.version, currentVersion) <= 0) return false;  // already latest
  if (cancel && cancel->load()) return false;

  // 2) Download the package and verify its SHA-256. The transfer is resumable so an
  // interrupted download continues from the bytes already on disk next time. The partial
  // file is keyed by the expected hash, so a partial of an older release can never be
  // resumed against a newer one (its prefix would not match).
  std::string expected;
  for (char ch : m.sha256) {
    if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F'))
      expected.push_back(ch);
    if (expected.size() == 64) break;
  }
  if (expected.size() != 64) {
    error = L"更新清单缺少有效的 SHA-256";
    return false;
  }
  const std::wstring zipTmp = updateDir + L"\\package-" + widen(expected.substr(0, 16)) + L".zip";
  if (!httpDownload(base + widen(m.zip), zipTmp, cancel, nullptr, dlError, false, true)) {
    if (cancel && cancel->load()) return false;
    error = L"更新包下载失败：" + (dlError.empty() ? L"网络错误" : dlError);
    return false;
  }
  bool hashOk = false;
  const std::string actual = sha256Hex(zipTmp, hashOk);
  if (!hashOk) {
    DeleteFileW(zipTmp.c_str());
    error = L"无法计算更新包校验值";
    return false;
  }
  if (!iequalsAscii(expected, actual)) {
    DeleteFileW(zipTmp.c_str());
    error = L"更新包 SHA-256 校验失败";
    return false;
  }

  // 3) Extract and flatten (the zip may wrap files in a top-level folder).
  const std::wstring extractDir = updateDir + L"\\extract";
  const std::wstring staging = updateDir + L"\\staging";
  removeTree(extractDir);
  removeTree(staging);
  CreateDirectoryW(extractDir.c_str(), nullptr);
  const bool extracted = extractZipArchive(zipTmp, extractDir, error);
  bool staged = false;
  if (extracted) {
    staged = flattenMove(extractDir, staging);
    removeTree(extractDir);
  }
  DeleteFileW(zipTmp.c_str());
  if (!staged) {
    removeTree(staging);
    if (error.empty()) error = L"更新文件移动失败（磁盘/权限？）";
    return false;
  }
  if (GetFileAttributesW((staging + L"\\Snap2Excel-PP.exe").c_str()) == INVALID_FILE_ATTRIBUTES) {
    removeTree(staging);
    error = L"更新包缺少主程序 Snap2Excel-PP.exe";
    return false;
  }

  if (!writeFileAtomic(updateDir + L"\\ready.txt", m.version)) {
    removeTree(staging);
    error = L"更新状态写入失败（磁盘/权限？）";
    return false;
  }

  // Drop any partial downloads left from other releases; they can never be resumed
  // against this one. This release's own archive was already deleted after extraction.
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((updateDir + L"\\package-*.zip").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      DeleteFileW((updateDir + L"\\" + fd.cFileName).c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }

  stagedVersion = widen(m.version);
  return true;
}

bool applyStagedUpdateOnExit(const std::wstring& dir, unsigned long pid) {
  if (!hasStagedSoftwareUpdate(dir)) return false;
  const std::wstring updateDir = dir + L"\\update";
  const std::wstring script = updateDir + L"\\apply.cmd";

  // The helper waits for this process to release the exe/DLLs, then copies the staged
  // files over the app directory. Paths are relative to the script (%~dp0), and the
  // ready marker is only cleared after a successful copy so a retry is possible.
  std::string body;
  body += "@echo off\r\n";
  body += ":wait\r\n";
  body += "tasklist /FI \"PID eq %1\" 2>nul | findstr /C:\"%1\" >nul\r\n";
  body += "if not errorlevel 1 (\r\n";
  body += "  ping -n 2 127.0.0.1 >nul\r\n";
  body += "  goto wait\r\n";
  body += ")\r\n";
  body += "xcopy /E /I /Y \"%~dp0staging\\*\" \"%~dp0..\\\" >nul\r\n";
  body += "if errorlevel 1 exit /b 1\r\n";
  body += "del /Q \"%~dp0ready.txt\" 2>nul\r\n";
  body += "rmdir /S /Q \"%~dp0staging\" 2>nul\r\n";
  body += "(goto) 2>nul & del \"%~f0\" >nul 2>&1\r\n";
  if (!writeFileAtomic(script, body)) return false;

  std::wstring cmd = L"cmd.exe /c \"" + script + L"\" " + std::to_wstring(pid);
  std::vector<wchar_t> cmdline(cmd.begin(), cmd.end());
  cmdline.push_back(0);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                      nullptr, &si, &pi))
    return false;
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return true;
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

  int totalToFetch = 0;
  for (const auto& id : ids) {
    if (!modelDirReady(modelsDir, id)) ++totalToFetch;
  }
  int fetchIdx = 0;

  for (const auto& id : ids) {
    if (modelDirReady(modelsDir, id)) continue;  // already installed
    ++fetchIdx;

    const ModelSpec* spec = findModelSpec(cat, id);
    if (!spec) {
      error = L"未知模型：" + widen(id);
      return false;
    }
    const std::wstring rawLabel = widen(spec->display.empty() ? spec->id : spec->display);
    const std::wstring label =
        totalToFetch > 1
            ? (L"(" + std::to_wstring(fetchIdx) + L"/" + std::to_wstring(totalToFetch) + L") " +
               rawLabel)
            : rawLabel;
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
      // A leftover partial archive from an interrupted run is continued, not restarted.
      // If the resumed result then fails verification (e.g. the manifest's model was
      // replaced under the same id, so the old prefix is garbage), the partial file is
      // dropped and the transfer is retried once from zero.
      bool retriedFromZero = false;
      for (;;) {
        long long partialBytes = 0;
        const bool resuming = fileSizeOf(tarPath, partialBytes) && partialBytes > 0;
        const std::wstring verb = resuming ? L"继续下载模型 " : L"正在下载模型 ";
        int startPct = 0;
        if (resuming && spec->size > 0)
          startPct = (int)std::min(99LL, partialBytes * 100 / spec->size);
        if (progress) progress(startPct, verb + label);
        bool ok = httpDownload(widen(url), tarPath, cancel,
                               [&](int pct) {
                                 if (progress && pct >= 0) progress(pct, verb + label);
                               },
                               error, false, true);
        if (!ok) return false;

        long long got = 0;
        const bool sizeOk = spec->size <= 0 || (fileSizeOf(tarPath, got) && got == spec->size);
        bool hashOk = true;
        if (sizeOk && !spec->sha256.empty()) {
          bool hashed = false;
          const std::string h = sha256Hex(tarPath, hashed);
          hashOk = hashed && iequalsAscii(h, spec->sha256);
        }
        if (sizeOk && hashOk) break;

        DeleteFileW(tarPath.c_str());
        if (retriedFromZero) {
          error = std::wstring(sizeOk ? L"模型 SHA-256 校验失败：" : L"模型大小校验失败：") + label;
          return false;
        }
        retriedFromZero = true;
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
