#include "model_fetch.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <wincrypt.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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

#include "mirror_fetch.h"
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
  if (!CreateDirectoryW(dstDir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
    return false;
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

// Move all direct children of `srcDir` into `dstDir` while preserving subdirectories.
bool moveChildren(const std::wstring& srcDir, const std::wstring& dstDir) {
  if (!CreateDirectoryW(dstDir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
    return false;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((srcDir + L"\\*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return true;
  bool ok = true;
  do {
    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
    const std::wstring src = srcDir + L"\\" + fd.cFileName;
    const std::wstring dst = dstDir + L"\\" + fd.cFileName;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      if (!MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        if (!moveChildren(src, dst)) ok = false;
      }
    } else if (!MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
      ok = false;
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return ok;
}

// Move an extracted release package into `staging`. If the zip wrapped everything inside a
// single top-level folder (e.g. Snap2Excel-PP-v1.2.0/...), unwrap that one folder while
// preserving any nested subdirectories inside it.
bool moveExtractedPackage(const std::wstring& extractDir, const std::wstring& staging) {
  std::wstring singleDir;
  int entryCount = 0;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((extractDir + L"\\*").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
      ++entryCount;
      if (entryCount == 1 && (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        singleDir = extractDir + L"\\" + fd.cFileName;
      else
        singleDir.clear();
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  return moveChildren(singleDir.empty() ? extractDir : singleDir, staging);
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
  // RT_RCDATA is the integer resource type 10; spell it wide so this compiles in both the
  // Unicode GUI and the narrow CLI translation unit.
  HRSRC hrs = FindResourceW(nullptr, MAKEINTRESOURCEW((WORD)id), MAKEINTRESOURCEW(10));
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

struct ParsedVersion {
  std::vector<int> parts;
  bool prerelease = false;
};

ParsedVersion parseVersionEx(const std::string& v) {
  ParsedVersion out;
  size_t i = 0;
  while (i < v.size() && (v[i] == ' ' || v[i] == '\t' || v[i] == '\r' || v[i] == '\n')) ++i;
  if (i < v.size() && (v[i] == 'v' || v[i] == 'V')) ++i;
  while (i < v.size() && out.parts.size() < 4) {
    long long n = 0;
    bool any = false;
    while (i < v.size() && v[i] >= '0' && v[i] <= '9') {
      if (n < 100000000LL) n = n * 10 + (v[i] - '0');
      ++i;
      any = true;
    }
    if (!any) break;
    out.parts.push_back((int)n);
    if (i < v.size() && v[i] == '.') ++i;
    else break;
  }
  if (!out.parts.empty() && i < v.size() && v[i] == '-') out.prerelease = true;
  return out;
}

std::string normalizeSha256Hex(const std::string& raw) {
  size_t start = 0;
  while (start < raw.size() &&
         (raw[start] == ' ' || raw[start] == '\t' || raw[start] == '\r' || raw[start] == '\n'))
    ++start;
  size_t end = raw.size();
  while (end > start && (raw[end - 1] == ' ' || raw[end - 1] == '\t' ||
                         raw[end - 1] == '\r' || raw[end - 1] == '\n'))
    --end;
  if (end - start != 64) return {};
  std::string out;
  out.reserve(64);
  for (size_t i = start; i < end; ++i) {
    char ch = raw[i];
    if (ch >= 'A' && ch <= 'F') ch = (char)(ch - 'A' + 'a');
    if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return {};
    out.push_back(ch);
  }
  return out;
}

bool isSafeUrlSegment(const std::string& s) {
  if (s.empty() || s.find("..") != std::string::npos) return false;
  for (unsigned char c : s) {
    if (c <= 0x20 || c == '/' || c == '\\' || c == ':' || c == '?' || c == '#' || c == '%')
      return false;
  }
  return true;
}

bool parseSoftwareManifest(const std::string& text, SoftwareUpdateInfo& out) {
  try {
    auto j = nlohmann::json::parse(withoutBom(text));
    if (!j.is_object()) return false;
    SoftwareUpdateInfo m;
    m.version = j.value("version", std::string());
    if (j.contains("tag") && j["tag"].is_string()) m.tag = j["tag"].get<std::string>();
    m.zip = j.value("zip", std::string());
    m.sha256 = normalizeSha256Hex(j.value("sha256", std::string()));
    if (j.contains("notes") && j["notes"].is_string()) {
      m.notes = j["notes"].get<std::string>();
    }
    if (parseVersionEx(m.version).parts.empty() || m.sha256.size() != 64 ||
        !isSafeUrlSegment(m.zip))
      return false;
    if (!m.tag.empty() && !isSafeUrlSegment(m.tag)) return false;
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
    if (j.contains("table_algorithms") &&
        parseChoiceList(j["table_algorithms"], c.tableAlgorithms, true)) {
      // Parsed from config.json
    } else {
      c.tableAlgorithms = {
          {L"自研算法", L"self", false},
          {L"MinerU v4.4.1（推荐）", L"mineru", true},
          {L"MinerU2.5-Pro Standard（VLM 混合）", L"mineru-standard", false},
          {L"MinerU2.5-Pro Advanced（VLM 全量）", L"mineru-advanced", false},
      };
    }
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
    if (j.contains("vlm") && j["vlm"].is_object()) {
      const auto& vj = j["vlm"];
      VlmCatalog vlm;
      vlm.dir = vj.value("dir", std::string("MinerU2.5-Pro-1.2B"));
      if (vlm.dir.empty()) vlm.dir = "MinerU2.5-Pro-1.2B";
      if (vj.contains("sources") && vj["sources"].is_array()) {
        for (const auto& sj : vj["sources"]) {
          if (!sj.is_object() || !sj.contains("files") || !sj["files"].is_array()) continue;
          VlmSourceSpec src;
          src.id = sj.value("id", std::string());
          src.display = sj.value("display", src.id);
          for (const auto& fj : sj["files"]) {
            if (!fj.is_object()) continue;
            VlmFileSpec f;
            f.name = fj.value("name", std::string());
            f.display = fj.value("display", f.name);
            f.size = fj.value("size", (long long)0);
            f.sha256 = normalizeSha256Hex(fj.value("sha256", std::string()));
            if (fj.contains("urls") && fj["urls"].is_array()) {
              for (const auto& uj : fj["urls"]) {
                if (uj.is_string() && !uj.get<std::string>().empty())
                  f.urls.push_back(uj.get<std::string>());
              }
            }
            if (!f.name.empty() && !f.urls.empty()) src.files.push_back(std::move(f));
          }
          if (!src.files.empty()) vlm.sources.push_back(std::move(src));
        }
      }
      if (!vlm.sources.empty()) c.vlm = std::move(vlm);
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
    if (!httpDownloadAccelerated(url, tmp, cancel, nullptr, dlError, /*quick=*/true)) {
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

int compareVersions(const std::string& a, const std::string& b) {
  const ParsedVersion va = parseVersionEx(a);
  const ParsedVersion vb = parseVersionEx(b);
  for (size_t i = 0; i < 4; ++i) {
    const int x = i < va.parts.size() ? va.parts[i] : 0;
    const int y = i < vb.parts.size() ? vb.parts[i] : 0;
    if (x != y) return x < y ? -1 : 1;
  }
  if (va.prerelease != vb.prerelease) return va.prerelease ? -1 : 1;
  return 0;
}

bool hasStagedSoftwareUpdate(const std::wstring& dir) {
  return GetFileAttributesW((dir + L"\\update\\ready.txt").c_str()) != INVALID_FILE_ATTRIBUTES &&
         GetFileAttributesW((dir + L"\\update\\staging\\Snap2Excel-PP.exe").c_str()) !=
             INVALID_FILE_ATTRIBUTES;
}

void cleanupObsoleteStagedUpdate(const std::wstring& dir, const std::string& currentVersion) {
  const std::wstring updateDir = dir + L"\\update";
  const std::wstring readyPath = updateDir + L"\\ready.txt";
  const std::wstring stagingDir = updateDir + L"\\staging";
  if (!hasStagedSoftwareUpdate(dir)) {
    // Drop a dangling ready.txt whose staging payload is missing.
    DeleteFileW(readyPath.c_str());
    return;
  }
  const std::string staged = narrowUtf8(stagedSoftwareVersion(dir));
  if (parseVersionEx(staged).parts.empty() || compareVersions(staged, currentVersion) <= 0) {
    DeleteFileW(readyPath.c_str());
    removeTree(stagingDir);
  }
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

bool checkSoftwareUpdate(const std::string& owner, const std::string& repo,
                         const std::string& manifestAsset, const std::string& currentVersion,
                         const std::wstring& dir, const std::atomic<bool>* cancel,
                         SoftwareUpdateInfo& outInfo, std::wstring& error) {
  outInfo = SoftwareUpdateInfo{};
  error.clear();
  if (owner.empty() || repo.empty() || manifestAsset.empty()) {
    error = L"未配置更新源";
    return false;
  }

  const std::wstring base = L"https://github.com/" + widen(owner) + L"/" + widen(repo) +
                            L"/releases/latest/download/";
  const std::wstring updateDir = dir + L"\\update";
  CreateDirectoryW(updateDir.c_str(), nullptr);

  const std::wstring manifestTmp = updateDir + L"\\" + widen(manifestAsset) + L".tmp";
  std::wstring dlError;
  if (!httpDownloadAccelerated(base + widen(manifestAsset), manifestTmp, cancel, nullptr,
                               dlError, true)) {
    DeleteFileW(manifestTmp.c_str());
    if (cancel && cancel->load()) return false;
    error = L"无法下载更新清单：" + (dlError.empty() ? L"网络错误" : dlError);
    return false;
  }
  std::string text;
  const bool haveText = readFileText(manifestTmp, text);
  DeleteFileW(manifestTmp.c_str());
  SoftwareUpdateInfo m;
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
  outInfo = std::move(m);
  return true;
}

bool downloadAndStageSoftwareUpdate(const std::string& owner, const std::string& repo,
                                    const SoftwareUpdateInfo& info, const std::wstring& dir,
                                    const FetchProgress& progress,
                                    const std::atomic<bool>* cancel,
                                    std::wstring& stagedVersion, std::wstring& error) {
  error.clear();
  stagedVersion.clear();
  if (owner.empty() || repo.empty() || info.version.empty() || info.zip.empty()) {
    error = L"更新信息不完整";
    return false;
  }

  const std::wstring repoBase = L"https://github.com/" + widen(owner) + L"/" + widen(repo);
  std::string releaseTag = info.tag;
  if (releaseTag.empty()) {
    releaseTag =
        (!info.version.empty() && (info.version[0] == 'v' || info.version[0] == 'V'))
            ? info.version
            : ("v" + info.version);
  }
  const std::wstring pinnedUrl =
      repoBase + L"/releases/download/" + widen(releaseTag) + L"/" + widen(info.zip);
  const std::wstring latestUrl = repoBase + L"/releases/latest/download/" + widen(info.zip);
  const std::wstring updateDir = dir + L"\\update";
  CreateDirectoryW(updateDir.c_str(), nullptr);

  // Download the package and verify its SHA-256. The transfer is resumable so an
  // interrupted download continues from the bytes already on disk next time. The partial
  // file is keyed by the expected hash, so a partial of an older release can never be
  // resumed against a newer one (its prefix would not match).
  const std::string expected = normalizeSha256Hex(info.sha256);
  if (expected.size() != 64) {
    error = L"更新清单缺少有效的 SHA-256";
    return false;
  }
  const std::wstring verW = widen(info.version);
  const std::wstring verLabel =
      (!verW.empty() && verW[0] >= L'0' && verW[0] <= L'9') ? (L"v" + verW) : verW;
  const std::wstring zipTmp = updateDir + L"\\package-" + widen(expected.substr(0, 16)) + L".zip";

  auto cleanupZipArtifacts = [&zipTmp, &updateDir]() {
    DeleteFileW(zipTmp.c_str());
    DeleteFileW((zipTmp + L".parts").c_str());
    DeleteFileW((zipTmp + L".assembling").c_str());
    WIN32_FIND_DATAW pfd;
    HANDLE ph = FindFirstFileW((zipTmp + L".part*").c_str(), &pfd);
    if (ph != INVALID_HANDLE_VALUE) {
      do {
        DeleteFileW((updateDir + L"\\" + pfd.cFileName).c_str());
      } while (FindNextFileW(ph, &pfd));
      FindClose(ph);
    }
  };

  // Reuse an already-downloaded complete archive if its SHA-256 already matches.
  bool alreadyVerified = false;
  if (GetFileAttributesW(zipTmp.c_str()) != INVALID_FILE_ATTRIBUTES) {
    if (progress) progress(-1, L"正在校验已下载的更新包 " + verLabel + L"…");
    bool cachedHashOk = false;
    const std::string cachedActual = sha256Hex(zipTmp, cachedHashOk);
    if (cachedHashOk && iequalsAscii(expected, cachedActual)) {
      alreadyVerified = true;
    } else {
      DeleteFileW(zipTmp.c_str());
    }
  }

  if (!alreadyVerified) {
    if (progress) progress(-1, L"正在连接加速节点下载 " + verLabel + L"…");
    std::wstring dlError;
    const auto onPct = [&progress, &verLabel](int pct) {
      if (progress) progress(pct, L"正在下载更新包 " + verLabel + L"…");
    };
    // Prefer the version-pinned tag URL so CDN mirrors never mix bytes across releases;
    // fall back to /releases/latest/download/ only if the tag URL fails.
    bool downloaded =
        httpDownloadAccelerated(pinnedUrl, zipTmp, cancel, onPct, dlError, false, true);
    if (!downloaded && !(cancel && cancel->load()) && pinnedUrl != latestUrl) {
      std::wstring fallbackError;
      downloaded =
          httpDownloadAccelerated(latestUrl, zipTmp, cancel, onPct, fallbackError, false, true);
      if (!downloaded && !fallbackError.empty()) dlError = fallbackError;
    }
    if (!downloaded) {
      if (cancel && cancel->load()) return false;
      error = L"更新包下载失败：" + (dlError.empty() ? L"网络错误" : dlError);
      return false;
    }
    if (cancel && cancel->load()) return false;

    if (progress) progress(-1, L"正在校验更新包 SHA-256…");
    bool hashOk = false;
    const std::string actual = sha256Hex(zipTmp, hashOk);
    if (!hashOk) {
      cleanupZipArtifacts();
      error = L"无法计算更新包校验值";
      return false;
    }
    if (!iequalsAscii(expected, actual)) {
      cleanupZipArtifacts();
      error = L"更新包 SHA-256 校验失败";
      return false;
    }
  }
  if (cancel && cancel->load()) return false;

  // Extract and unwrap a single top-level folder if present, preserving subdirectories.
  if (progress) progress(-1, L"正在解压并验证更新文件…");
  const std::wstring extractDir = updateDir + L"\\extract";
  const std::wstring staging = updateDir + L"\\staging";
  removeTree(extractDir);
  removeTree(staging);
  CreateDirectoryW(extractDir.c_str(), nullptr);
  CreateDirectoryW(staging.c_str(), nullptr);
  const bool extracted = extractZipArchive(zipTmp, extractDir, error);
  bool staged = false;
  if (extracted) {
    staged = moveExtractedPackage(extractDir, staging);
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

  if (!writeFileAtomic(updateDir + L"\\ready.txt", info.version)) {
    removeTree(staging);
    error = L"更新状态写入失败（磁盘/权限？）";
    return false;
  }

  // Drop any partial downloads left from other releases; they can never be resumed
  // against this one. This release's own archive was already deleted after extraction.
  WIN32_FIND_DATAW fd;
  for (const wchar_t* pattern :
       {L"\\package-*.zip", L"\\package-*.zip.part*", L"\\package-*.zip.assembling"}) {
    HANDLE h = FindFirstFileW((updateDir + pattern).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) continue;
    do {
      DeleteFileW((updateDir + L"\\" + fd.cFileName).c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }

  stagedVersion = verW;
  if (progress) progress(100, L"更新包已准备就绪");
  return true;
}

bool stageSoftwareUpdate(const std::string& owner, const std::string& repo,
                         const std::string& manifestAsset, const std::string& currentVersion,
                         const std::wstring& dir, const std::atomic<bool>* cancel,
                         std::wstring& stagedVersion, std::wstring& error) {
  SoftwareUpdateInfo info;
  if (!checkSoftwareUpdate(owner, repo, manifestAsset, currentVersion, dir, cancel, info, error))
    return false;
  return downloadAndStageSoftwareUpdate(owner, repo, info, dir, nullptr, cancel, stagedVersion,
                                        error);
}

bool applyStagedUpdateOnExit(const std::wstring& dir, unsigned long pid, bool relaunch) {
  if (!hasStagedSoftwareUpdate(dir)) return false;
  const std::wstring updateDir = dir + L"\\update";
  const std::wstring script = updateDir + L"\\apply.cmd";

  // The helper waits for this process to release the exe/DLLs (bounded timeout), then
  // copies the staged files over the app directory with retries for transient AV/Explorer
  // locks. Paths are relative to the script (%~dp0), and the ready marker is only cleared
  // after a successful copy so a retry is possible.
  std::string body;
  body += "@echo off\r\n";
  body += "setlocal\r\n";
  body += "set /a WAIT_TRIES=0\r\n";
  body += ":wait\r\n";
  body += "tasklist /NH /FI \"PID eq %1\" 2>nul | findstr /R /C:\" %1 \" >nul\r\n";
  body += "if errorlevel 1 goto copy_init\r\n";
  body += "set /a WAIT_TRIES+=1\r\n";
  body += "if %WAIT_TRIES% GEQ 60 exit /b 1\r\n";
  body += "ping -n 2 127.0.0.1 >nul\r\n";
  body += "goto wait\r\n";
  body += ":copy_init\r\n";
  body += "set /a COPY_TRIES=0\r\n";
  body += ":copy\r\n";
  body += "xcopy /E /I /Y \"%~dp0staging\\*\" \"%~dp0..\\\" >nul 2>&1\r\n";
  body += "if not errorlevel 1 goto copy_ok\r\n";
  body += "set /a COPY_TRIES+=1\r\n";
  body += "if %COPY_TRIES% GEQ 6 exit /b 1\r\n";
  body += "ping -n 2 127.0.0.1 >nul\r\n";
  body += "goto copy\r\n";
  body += ":copy_ok\r\n";
  body += "del /Q \"%~dp0ready.txt\" 2>nul\r\n";
  body += "rmdir /S /Q \"%~dp0staging\" 2>nul\r\n";
  if (relaunch) {
    body += "start \"\" \"%~dp0..\\Snap2Excel-PP.exe\"\r\n";
  }
  body += "(goto) 2>nul & del \"%~f0\" >nul 2>&1\r\n";
  if (!writeFileAtomic(script, body)) return false;

  std::wstring cmd = L"cmd.exe /d /c \"\"" + script + L"\" " + std::to_wstring(pid) + L"\"";
  std::vector<wchar_t> cmdline(cmd.begin(), cmd.end());
  cmdline.push_back(0);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                      dir.c_str(), &si, &pi))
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
        bool ok = httpDownloadAccelerated(widen(url), tarPath, cancel,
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

bool isVlmModelId(const ModelCatalog& cat, const std::string& id) {
  if (id.empty()) return false;
  if (!cat.vlm.dir.empty() && iequalsAscii(id, cat.vlm.dir)) return true;
  return iequalsAscii(id, "MinerU2.5-Pro-1.2B") || iequalsAscii(id, "mineru-vlm");
}

namespace {

void cleanupDownloadArtifacts(const std::wstring& path) {
  DeleteFileW(path.c_str());
  DeleteFileW((path + L".parts").c_str());
  DeleteFileW((path + L".assembling").c_str());
  const size_t slash = path.find_last_of(L"\\/");
  const std::wstring dir = slash == std::wstring::npos ? L"." : path.substr(0, slash);
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((path + L".part*").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
}

std::vector<std::wstring> buildVlmCandidateUrls(const std::vector<std::string>& rawUrls) {
  std::vector<std::wstring> out;
  auto addUnique = [&out](const std::wstring& u) {
    if (u.empty()) return;
    if (std::find(out.begin(), out.end(), u) == out.end()) out.push_back(u);
  };

  std::string hfEndpoint;
  if (const char* env = std::getenv("HF_ENDPOINT")) {
    hfEndpoint = env;
    while (!hfEndpoint.empty() && (hfEndpoint.back() == '/' || hfEndpoint.back() == ' '))
      hfEndpoint.pop_back();
  }
  const std::string kHfPrefix = "https://huggingface.co/";
  if (!hfEndpoint.empty()) {
    for (const std::string& u : rawUrls) {
      if (u.rfind(kHfPrefix, 0) == 0) {
        addUnique(widen(hfEndpoint + "/" + u.substr(kHfPrefix.size())));
      }
    }
  }
  for (const std::string& u : rawUrls) addUnique(widen(u));
  return out;
}

bool vlmFileVerified(const std::wstring& path, const VlmFileSpec& spec) {
  long long sz = 0;
  if (!fileSizeOf(path, sz) || sz <= 0) return false;
  if (spec.size > 0 && sz != spec.size) return false;
  if (!spec.sha256.empty()) {
    bool ok = false;
    const std::string h = sha256Hex(path, ok);
    if (!ok || !iequalsAscii(h, spec.sha256)) return false;
  }
  return true;
}

}  // namespace

bool ensureVlmModels(const VlmCatalog& vlm, const std::wstring& modelsDir,
                     const FetchProgress& progress, const std::atomic<bool>* cancel,
                     std::wstring& error) {
  error.clear();
  if (vlm.sources.empty()) {
    error = L"内置模型清单未配置 MinerU VLM 下载源";
    return false;
  }
  CreateDirectoryW(modelsDir.c_str(), nullptr);
  const std::wstring targetDir = joinPath(modelsDir, vlm.dir.empty() ? "MinerU2.5-Pro-1.2B" : vlm.dir);
  CreateDirectoryW(targetDir.c_str(), nullptr);

  std::wstring lastError;
  for (size_t si = 0; si < vlm.sources.size(); ++si) {
    if (cancel && cancel->load()) {
      error = L"已取消";
      return false;
    }
    const VlmSourceSpec& source = vlm.sources[si];
    const size_t totalFiles = source.files.size();
    bool sourceOk = true;

    for (size_t fi = 0; fi < totalFiles; ++fi) {
      if (cancel && cancel->load()) {
        error = L"已取消";
        return false;
      }
      const VlmFileSpec& file = source.files[fi];
      const std::wstring finalPath = joinPath(targetDir, file.name);
      const std::wstring stagePath = finalPath + L".download";
      const std::wstring rawLabel = widen(file.display.empty() ? file.name : file.display);
      const std::wstring label =
          totalFiles > 1
              ? (L"(" + std::to_wstring(fi + 1) + L"/" + std::to_wstring(totalFiles) + L") " +
                 rawLabel)
              : rawLabel;

      // Reuse already-installed verified file.
      if (vlmFileVerified(finalPath, file)) continue;

      const std::vector<std::wstring> candidateUrls = buildVlmCandidateUrls(file.urls);
      bool fileOk = false;
      bool retriedFromZero = false;
      for (;;) {
        if (cancel && cancel->load()) {
          error = L"已取消";
          return false;
        }
        if (progress) progress(-1, L"正在连接国内节点下载 " + label + L"…");
        std::wstring dlError;
        const bool ok = httpDownloadFromCandidates(
            candidateUrls, stagePath, cancel,
            [&progress, &label](int pct) {
              if (progress && pct >= 0) progress(pct, L"正在下载 " + label);
            },
            dlError, /*resumable=*/true);
        if (!ok) {
          if (cancel && cancel->load()) {
            error = L"已取消";
            return false;
          }
          lastError = dlError.empty() ? (L"下载失败：" + label) : dlError;
          break;
        }

        if (progress) progress(-1, L"正在校验 " + label + L" …");
        long long got = 0;
        const bool sizeOk =
            file.size <= 0 || (fileSizeOf(stagePath, got) && got == file.size);
        bool hashOk = true;
        if (sizeOk && !file.sha256.empty()) {
          bool hashed = false;
          const std::string h = sha256Hex(stagePath, hashed);
          hashOk = hashed && iequalsAscii(h, file.sha256);
        }
        if (sizeOk && hashOk) {
          if (!MoveFileExW(stagePath.c_str(), finalPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            lastError = L"保存模型文件失败（磁盘/权限？）：" + label;
            break;
          }
          fileOk = true;
          break;
        }

        cleanupDownloadArtifacts(stagePath);
        if (retriedFromZero) {
          lastError = std::wstring(sizeOk ? L"模型 SHA-256 校验失败：" : L"模型大小校验失败：") + label;
          break;
        }
        retriedFromZero = true;
      }

      if (!fileOk) {
        sourceOk = false;
        break;
      }
    }

    if (sourceOk) return true;
  }

  error = lastError.empty() ? L"MinerU VLM 模型自动下载失败" : lastError;
  return false;
}

}  // namespace tr
