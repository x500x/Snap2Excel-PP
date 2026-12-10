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

#include "binary_delta.h"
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

// Return lowercase hex sha256 of a file. ok=false if it cannot be hashed or was cancelled.
std::string sha256Hex(const std::wstring& path, bool& ok,
                      const std::atomic<bool>* cancel = nullptr) {
  ok = false;
  if (cancel && cancel->load()) return {};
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
        if ((cancel && cancel->load()) || !CryptHashData(hash, buf.data(), read, 0)) {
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

struct ZipWriteCtx {
  HANDLE file = INVALID_HANDLE_VALUE;
  DWORD lastError = 0;
  bool ok = true;
};

size_t zipWriteCallback(void* opaque, mz_uint64 /*file_ofs*/, const void* pBuf, size_t n) {
  auto* ctx = static_cast<ZipWriteCtx*>(opaque);
  if (!ctx || !ctx->ok || ctx->file == INVALID_HANDLE_VALUE) return 0;
  const BYTE* p = static_cast<const BYTE*>(pBuf);
  size_t done = 0;
  while (done < n) {
    DWORD written = 0;
    const DWORD want = (DWORD)std::min<size_t>(n - done, 1u << 20);
    if (!WriteFile(ctx->file, p + done, want, &written, nullptr) || written == 0) {
      ctx->lastError = GetLastError();
      ctx->ok = false;
      return done;
    }
    done += written;
  }
  return done;
}

// Extract a deflated zip (release package, CUDA overlay, or diff archive) into dest using
// streaming file I/O so >1 GiB CUDA archives extract with minimal RAM and full Unicode
// Windows path support.
bool extractZipArchive(const std::wstring& archive, const std::wstring& dest,
                       std::wstring& error) {
  long long archiveSize = 0;
  if (!fileSizeOf(archive, archiveSize) || archiveSize <= 0) {
    error = L"无法打开更新包";
    return false;
  }
  FILE* fp = _wfopen(archive.c_str(), L"rb");
  if (!fp) {
    error = L"无法打开更新包";
    return false;
  }

  mz_zip_archive zip{};
  if (!mz_zip_reader_init_cfile(&zip, fp, (mz_uint64)archiveSize, 0)) {
    fclose(fp);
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
    HANDLE out = CreateFileW(full.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) {
      const DWORD e = GetLastError();
      if (e == ERROR_DISK_FULL || e == ERROR_HANDLE_DISK_FULL)
        error = L"写入更新文件失败：磁盘空间不足";
      else if (e == ERROR_ACCESS_DENIED)
        error = L"写入更新文件失败：没有写入权限";
      else
        error = L"写入更新文件失败（磁盘/权限？）";
      ok = false;
      break;
    }
    ZipWriteCtx ctx{out, 0, true};
    bool extracted = true;
    if (st.m_uncomp_size > 0) {
      extracted =
          mz_zip_reader_extract_to_callback(&zip, i, zipWriteCallback, &ctx, 0) != MZ_FALSE;
    }
    CloseHandle(out);
    if (!ctx.ok) {
      if (ctx.lastError == ERROR_DISK_FULL || ctx.lastError == ERROR_HANDLE_DISK_FULL)
        error = L"写入更新文件失败：磁盘空间不足";
      else
        error = L"写入更新文件失败（磁盘/权限？）";
      ok = false;
      break;
    }
    if (!extracted) {
      error = L"解包更新文件失败（压缩包已损坏）";
      ok = false;
      break;
    }
  }
  mz_zip_reader_end(&zip);
  fclose(fp);
  return ok;
}

bool applyBinaryDeltaFile(const std::wstring& oldPath, const std::wstring& deltaPath,
                          const std::wstring& newPath, std::wstring& error) {
  long long oldSize = 0;
  if (!fileSizeOf(oldPath, oldSize) || oldSize < 0) {
    error = L"缺少本地基准文件";
    return false;
  }
  HANDLE hOld = CreateFileW(oldPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (hOld == INVALID_HANDLE_VALUE) {
    error = L"无法打开本地基准文件";
    return false;
  }
  HANDLE hDelta = CreateFileW(deltaPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (hDelta == INVALID_HANDLE_VALUE) {
    CloseHandle(hOld);
    error = L"无法打开差分补丁文件";
    return false;
  }
  createParents(newPath);
  HANDLE hNew = CreateFileW(newPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (hNew == INVALID_HANDLE_VALUE) {
    CloseHandle(hDelta);
    CloseHandle(hOld);
    error = L"无法创建差分还原输出文件";
    return false;
  }

  auto readOld = [hOld](uint64_t offset, uint8_t* dst, size_t len) -> bool {
    LARGE_INTEGER li{};
    li.QuadPart = (LONGLONG)offset;
    if (!SetFilePointerEx(hOld, li, nullptr, FILE_BEGIN)) return false;
    size_t done = 0;
    while (done < len) {
      DWORD got = 0;
      const DWORD want = (DWORD)std::min<size_t>(len - done, 1u << 20);
      if (!ReadFile(hOld, dst + done, want, &got, nullptr) || got == 0) return false;
      done += got;
    }
    return true;
  };
  auto readDelta = [hDelta](uint8_t* dst, size_t len) -> bool {
    size_t done = 0;
    while (done < len) {
      DWORD got = 0;
      const DWORD want = (DWORD)std::min<size_t>(len - done, 1u << 20);
      if (!ReadFile(hDelta, dst + done, want, &got, nullptr) || got == 0) return false;
      done += got;
    }
    return true;
  };
  auto writeNew = [hNew](const uint8_t* src, size_t len) -> bool {
    size_t done = 0;
    while (done < len) {
      DWORD put = 0;
      const DWORD want = (DWORD)std::min<size_t>(len - done, 1u << 20);
      if (!WriteFile(hNew, src + done, want, &put, nullptr) || put == 0) return false;
      done += put;
    }
    return true;
  };

  std::string errUtf8;
  const bool ok = tr::delta::applyBinaryDeltaStream(readOld, (uint64_t)oldSize, readDelta, writeNew,
                                                    errUtf8);
  CloseHandle(hNew);
  CloseHandle(hDelta);
  CloseHandle(hOld);
  if (!ok) {
    DeleteFileW(newPath.c_str());
    error = errUtf8.empty() ? L"差分补丁还原失败" : widen(errUtf8);
  }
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
    if (j.contains("size") && j["size"].is_number_integer()) {
      const long long sz = j["size"].get<long long>();
      if (sz > 0) m.size = sz;
    }
    if (j.contains("notes") && j["notes"].is_string()) {
      m.notes = j["notes"].get<std::string>();
    }
    if (parseVersionEx(m.version).parts.empty() || m.sha256.size() != 64 ||
        !isSafeUrlSegment(m.zip))
      return false;
    if (!m.tag.empty() && !isSafeUrlSegment(m.tag)) return false;

    if (j.contains("packages") && j["packages"].is_object()) {
      for (auto it = j["packages"].begin(); it != j["packages"].end(); ++it) {
        if (!it.value().is_object()) continue;
        ReleasePackageAsset pkg;
        pkg.id = it.key();
        pkg.zip = it.value().value("zip", std::string());
        pkg.sha256 = normalizeSha256Hex(it.value().value("sha256", std::string()));
        if (it.value().contains("size") && it.value()["size"].is_number_integer()) {
          const long long sz = it.value()["size"].get<long long>();
          if (sz > 0) pkg.size = sz;
        }
        if (!pkg.id.empty() && isSafeUrlSegment(pkg.zip) && pkg.sha256.size() == 64) {
          m.packages.push_back(std::move(pkg));
        }
      }
    }

    if (j.contains("variants") && j["variants"].is_object()) {
      for (auto it = j["variants"].begin(); it != j["variants"].end(); ++it) {
        if (!it.value().is_object()) continue;
        SoftwareVariantInfo var;
        var.id = it.key();
        var.label = it.value().value("label", std::string());
        if (it.value().contains("packages") && it.value()["packages"].is_array()) {
          for (const auto& pid : it.value()["packages"]) {
            if (pid.is_string() && !pid.get<std::string>().empty())
              var.packageIds.push_back(pid.get<std::string>());
          }
        }
        if (it.value().contains("diffs") && it.value()["diffs"].is_array()) {
          for (const auto& dj : it.value()["diffs"]) {
            if (!dj.is_object()) continue;
            SoftwareDiffInfo d;
            d.fromVersion = dj.value("from", std::string());
            d.zip = dj.value("zip", std::string());
            d.sha256 = normalizeSha256Hex(dj.value("sha256", std::string()));
            if (dj.contains("size") && dj["size"].is_number_integer()) {
              const long long sz = dj["size"].get<long long>();
              if (sz > 0) d.size = sz;
            }
            if (!parseVersionEx(d.fromVersion).parts.empty() && isSafeUrlSegment(d.zip) &&
                d.sha256.size() == 64) {
              var.diffs.push_back(std::move(d));
            }
          }
        }
        if (!var.id.empty()) m.variants.push_back(std::move(var));
      }
    }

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
  if (GetFileAttributesW((dir + L"\\update\\ready.txt").c_str()) == INVALID_FILE_ATTRIBUTES)
    return false;
  const DWORD attrs = GetFileAttributesW((dir + L"\\update\\staging").c_str());
  return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

PackageVariant detectInstalledVariant(const std::wstring& dir) {
  const bool hasCudaVlm =
      GetFileAttributesW((dir + L"\\llama\\ggml-cuda.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
  const bool hasCudaOcr =
      GetFileAttributesW((dir + L"\\cudart64_110.dll").c_str()) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW((dir + L"\\cudnn64_8.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
  if (hasCudaOcr && hasCudaVlm) return PackageVariant::CudaFull;
  if (hasCudaOcr) return PackageVariant::CudaOcr;
  if (hasCudaVlm) return PackageVariant::CudaVlm;
  return PackageVariant::Win64;
}

std::string variantId(PackageVariant v) {
  switch (v) {
    case PackageVariant::CudaVlm:
      return "cuda-vlm";
    case PackageVariant::CudaOcr:
      return "cuda-ocr";
    case PackageVariant::CudaFull:
      return "cuda-full";
    case PackageVariant::Win64:
    default:
      return "win64";
  }
}

std::wstring variantDisplayName(PackageVariant v) {
  switch (v) {
    case PackageVariant::CudaVlm:
      return L"CUDA VLM 加速版";
    case PackageVariant::CudaOcr:
      return L"CUDA OCR 加速版";
    case PackageVariant::CudaFull:
      return L"完整 CUDA 版";
    case PackageVariant::Win64:
    default:
      return L"标准版 (CPU + Vulkan)";
  }
}

namespace {

const ReleasePackageAsset* findPackageAsset(const SoftwareUpdateInfo& info,
                                            const std::string& id) {
  for (const auto& pkg : info.packages) {
    if (pkg.id == id) return &pkg;
  }
  return nullptr;
}

const SoftwareVariantInfo* findVariantInfo(const SoftwareUpdateInfo& info,
                                           const std::string& id) {
  for (const auto& v : info.variants) {
    if (v.id == id) return &v;
  }
  return nullptr;
}

void resolveUpdatePlan(SoftwareUpdateInfo& info, const std::wstring& dir,
                       const std::string& baseVersion) {
  const PackageVariant detected = detectInstalledVariant(dir);
  info.installedVariant = variantId(detected);
  info.installedVariantLabel = variantDisplayName(detected);
  info.baseVersion = baseVersion;
  info.hasDiff = false;
  info.selectedDiff = SoftwareDiffInfo{};
  info.fullPackages.clear();
  info.fullTotalSize = 0;

  if (const SoftwareVariantInfo* var = findVariantInfo(info, info.installedVariant)) {
    if (!var->label.empty()) info.installedVariantLabel = widen(var->label);

    // Match an exact differential patch for the currently installed on-disk version.
    if (!baseVersion.empty()) {
      for (const auto& d : var->diffs) {
        if (compareVersions(d.fromVersion, baseVersion) == 0) {
          info.hasDiff = true;
          info.selectedDiff = d;
          break;
        }
      }
    }

    // Resolve ordered full packages for this variant (e.g. win64 -> cuda-ocr -> cuda-vlm).
    bool allResolved = !var->packageIds.empty();
    std::vector<ReleasePackageAsset> resolved;
    for (const std::string& pid : var->packageIds) {
      if (const ReleasePackageAsset* pkg = findPackageAsset(info, pid)) {
        resolved.push_back(*pkg);
      } else {
        allResolved = false;
        break;
      }
    }
    if (allResolved) info.fullPackages = std::move(resolved);
  }

  // Fallback for legacy update.json manifests (no `variants` section) or standard win64.
  if (info.fullPackages.empty() && !info.zip.empty() && info.sha256.size() == 64) {
    if (info.variants.empty() || info.installedVariant == "win64") {
      ReleasePackageAsset legacy;
      legacy.id = "win64";
      legacy.zip = info.zip;
      legacy.sha256 = info.sha256;
      legacy.size = info.size;
      info.fullPackages.push_back(std::move(legacy));
    }
  }

  long long total = 0;
  bool allKnown = !info.fullPackages.empty();
  for (const auto& pkg : info.fullPackages) {
    if (pkg.size <= 0) {
      allKnown = false;
      break;
    }
    total += pkg.size;
  }
  info.fullTotalSize = allKnown ? total : 0;
}

void cleanupArchiveParts(const std::wstring& zipTmp, const std::wstring& updateDir) {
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
}

void cleanupAllPackageArchives(const std::wstring& updateDir) {
  WIN32_FIND_DATAW fd;
  for (const wchar_t* pattern :
       {L"\\package-*.zip", L"\\package-*.zip.part*", L"\\package-*.zip.assembling",
        L"\\diff-*.zip", L"\\diff-*.zip.part*", L"\\diff-*.zip.assembling"}) {
    HANDLE h = FindFirstFileW((updateDir + pattern).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) continue;
    do {
      DeleteFileW((updateDir + L"\\" + fd.cFileName).c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
}

bool downloadAndVerifyReleaseZip(const std::wstring& repoBase, const std::string& releaseTag,
                                 const std::string& assetName, const std::string& rawSha256,
                                 const std::wstring& updateDir, const std::wstring& filePrefix,
                                 const std::wstring& stageLabel,
                                 const std::function<void(int, const std::wstring&)>& progress,
                                 const std::atomic<bool>* cancel, std::wstring& outZipPath,
                                 std::wstring& error) {
  outZipPath.clear();
  error.clear();
  const std::string expected = normalizeSha256Hex(rawSha256);
  if (expected.size() != 64 || !isSafeUrlSegment(assetName)) {
    error = L"更新清单缺少有效的校验信息";
    return false;
  }

  const std::wstring pinnedUrl =
      repoBase + L"/releases/download/" + widen(releaseTag) + L"/" + widen(assetName);
  const std::wstring latestUrl = repoBase + L"/releases/latest/download/" + widen(assetName);
  const std::wstring zipTmp =
      updateDir + L"\\" + filePrefix + L"-" + widen(expected.substr(0, 16)) + L".zip";

  bool alreadyVerified = false;
  if (GetFileAttributesW(zipTmp.c_str()) != INVALID_FILE_ATTRIBUTES) {
    if (progress) progress(-1, L"正在校验已下载的" + stageLabel + L"…");
    bool cachedHashOk = false;
    const std::string cachedActual = sha256Hex(zipTmp, cachedHashOk);
    if (cachedHashOk && iequalsAscii(expected, cachedActual)) {
      alreadyVerified = true;
    } else {
      DeleteFileW(zipTmp.c_str());
    }
  }

  if (!alreadyVerified) {
    if (progress) progress(-1, L"正在连接加速节点下载" + stageLabel + L"…");
    std::wstring dlError;
    const auto onPct = [&progress, &stageLabel](int pct) {
      if (progress) progress(pct, L"正在下载" + stageLabel + L"…");
    };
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
      error = stageLabel + L"下载失败：" + (dlError.empty() ? L"网络错误" : dlError);
      return false;
    }
    if (cancel && cancel->load()) return false;

    if (progress) progress(-1, L"正在校验" + stageLabel + L" SHA-256…");
    bool hashOk = false;
    const std::string actual = sha256Hex(zipTmp, hashOk);
    if (!hashOk) {
      cleanupArchiveParts(zipTmp, updateDir);
      error = L"无法计算" + stageLabel + L"校验值";
      return false;
    }
    if (!iequalsAscii(expected, actual)) {
      cleanupArchiveParts(zipTmp, updateDir);
      error = stageLabel + L" SHA-256 校验失败";
      return false;
    }
  }
  outZipPath = zipTmp;
  return true;
}

// Attempt a differential update into `dir\update\staging`. Sets `shouldFallback = true`
// whenever the diff cannot be applied (e.g., local base files modified/missing or diff
// asset unavailable) so the caller can seamlessly fall back to the variant's full packages.
bool tryStageDifferentialUpdate(const std::wstring& repoBase, const std::string& releaseTag,
                                const SoftwareUpdateInfo& info, const std::wstring& dir,
                                const std::wstring& verLabel, const FetchProgress& progress,
                                const std::atomic<bool>* cancel, bool& shouldFallback,
                                std::wstring& error) {
  shouldFallback = false;
  error.clear();
  if (!info.hasDiff) {
    shouldFallback = true;
    return false;
  }

  const std::wstring updateDir = dir + L"\\update";
  const std::wstring diffLabel = L"差分更新包 " + verLabel;
  std::wstring diffZip;
  if (!downloadAndVerifyReleaseZip(repoBase, releaseTag, info.selectedDiff.zip,
                                   info.selectedDiff.sha256, updateDir, L"diff", diffLabel,
                                   progress, cancel, diffZip, error)) {
    if (cancel && cancel->load()) return false;
    // If the diff asset is missing or failed to fetch, fall back to full packages.
    shouldFallback = true;
    return false;
  }
  if (cancel && cancel->load()) return false;

  if (progress) progress(-1, L"正在解压并应用差分更新…");
  const std::wstring diffExtract = updateDir + L"\\diff_extract";
  const std::wstring staging = updateDir + L"\\staging";
  removeTree(diffExtract);
  removeTree(staging);
  CreateDirectoryW(diffExtract.c_str(), nullptr);
  CreateDirectoryW(staging.c_str(), nullptr);

  const bool extracted = extractZipArchive(diffZip, diffExtract, error);
  DeleteFileW(diffZip.c_str());
  if (!extracted) {
    removeTree(diffExtract);
    removeTree(staging);
    shouldFallback = true;
    return false;
  }

  std::string manifestText;
  if (!readFileText(diffExtract + L"\\diff-manifest.json", manifestText)) {
    removeTree(diffExtract);
    removeTree(staging);
    error = L"差分更新包缺少 diff-manifest.json";
    shouldFallback = true;
    return false;
  }

  std::vector<std::wstring> deleteList;
  bool applyOk = false;
  try {
    auto j = nlohmann::json::parse(withoutBom(manifestText));
    const int fmt = j.value("format", 0);
    const std::string toVer = j.value("to_version", std::string());
    const std::string fromVer = j.value("from_version", std::string());
    const std::string var = j.value("variant", std::string());
    if (fmt != 1 || compareVersions(toVer, info.version) != 0 ||
        (!info.installedVariant.empty() && var != info.installedVariant) ||
        (!info.baseVersion.empty() && compareVersions(fromVer, info.baseVersion) != 0) ||
        !j.contains("entries") || !j["entries"].is_array()) {
      error = L"差分清单与当前安装版本不匹配";
      shouldFallback = true;
    } else {
      applyOk = true;
      const auto& entries = j["entries"];
      const size_t totalEntries = entries.size();
      for (size_t idx = 0; idx < totalEntries; ++idx) {
        if (cancel && cancel->load()) {
          applyOk = false;
          break;
        }
        const auto& e = entries[idx];
        if (!e.is_object()) {
          applyOk = false;
          shouldFallback = true;
          break;
        }
        const std::string relUtf8 = e.value("path", std::string());
        const std::string op = e.value("op", std::string());
        std::wstring relW;
        if (!safeEntryName(relUtf8, relW)) {
          error = L"差分清单包含非法路径";
          applyOk = false;
          shouldFallback = true;
          break;
        }
        if (progress && totalEntries > 0) {
          const int pct = (int)((idx * 100) / totalEntries);
          progress(pct, L"正在应用差分补丁 (" + std::to_wstring(idx + 1) + L"/" +
                            std::to_wstring(totalEntries) + L")…");
        }

        if (op == "delete") {
          deleteList.push_back(relW);
          continue;
        }

        const std::string newSha = normalizeSha256Hex(e.value("new_sha256", std::string()));
        const long long newSize = e.value("new_size", (long long)-1);
        if (newSha.size() != 64 || newSize < 0) {
          error = L"差分清单缺少目标文件校验值";
          applyOk = false;
          shouldFallback = true;
          break;
        }
        const std::wstring targetPath = staging + L"\\" + relW;
        createParents(targetPath);

        if (op == "replace") {
          std::wstring srcRelW;
          if (!safeEntryName(e.value("file", std::string()), srcRelW)) {
            applyOk = false;
            shouldFallback = true;
            break;
          }
          const std::wstring srcPath = diffExtract + L"\\" + srcRelW;
          long long gotSize = 0;
          bool hashOk = false;
          if (!fileSizeOf(srcPath, gotSize) || gotSize != newSize ||
              !iequalsAscii(sha256Hex(srcPath, hashOk), newSha) || !hashOk) {
            error = L"差分替换文件校验失败：" + relW;
            applyOk = false;
            shouldFallback = true;
            break;
          }
          if (!MoveFileExW(srcPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            error = L"移动差分文件失败（磁盘/权限？）";
            applyOk = false;
            break;
          }
        } else if (op == "patch") {
          std::wstring patchRelW;
          const std::string oldSha = normalizeSha256Hex(e.value("old_sha256", std::string()));
          const long long oldSize = e.value("old_size", (long long)-1);
          if (!safeEntryName(e.value("patch", std::string()), patchRelW) || oldSha.size() != 64 ||
              oldSize < 0) {
            applyOk = false;
            shouldFallback = true;
            break;
          }
          const std::wstring oldPath = dir + L"\\" + relW;
          const std::wstring patchPath = diffExtract + L"\\" + patchRelW;
          long long curSize = 0;
          bool oldHashOk = false;
          if (!fileSizeOf(oldPath, curSize) || curSize != oldSize ||
              !iequalsAscii(sha256Hex(oldPath, oldHashOk), oldSha) || !oldHashOk) {
            error = L"本地文件与基准版本不一致：" + relW;
            applyOk = false;
            shouldFallback = true;
            break;
          }
          std::wstring patchErr;
          if (!applyBinaryDeltaFile(oldPath, patchPath, targetPath, patchErr)) {
            error = patchErr.empty() ? (L"应用差分补丁失败：" + relW) : patchErr;
            applyOk = false;
            shouldFallback = true;
            break;
          }
          long long outSize = 0;
          bool outHashOk = false;
          if (!fileSizeOf(targetPath, outSize) || outSize != newSize ||
              !iequalsAscii(sha256Hex(targetPath, outHashOk), newSha) || !outHashOk) {
            error = L"差分还原结果 SHA-256 校验失败：" + relW;
            applyOk = false;
            shouldFallback = true;
            break;
          }
        } else {
          error = L"差分清单包含未知操作类型";
          applyOk = false;
          shouldFallback = true;
          break;
        }
      }
    }
  } catch (...) {
    error = L"差分清单解析失败";
    applyOk = false;
    shouldFallback = true;
  }

  removeTree(diffExtract);
  if (!applyOk) {
    removeTree(staging);
    return false;
  }

  // Persist optional file deletion list for apply.cmd.
  const std::wstring deletePath = updateDir + L"\\delete.txt";
  if (deleteList.empty()) {
    DeleteFileW(deletePath.c_str());
  } else {
    std::string delBody;
    for (const std::wstring& rel : deleteList) {
      delBody += narrowUtf8(rel);
      delBody += "\r\n";
    }
    if (!writeFileAtomic(deletePath, delBody)) {
      removeTree(staging);
      error = L"写入差分清理列表失败（磁盘/权限？）";
      return false;
    }
  }
  return true;
}

}  // namespace

void cleanupObsoleteStagedUpdate(const std::wstring& dir, const std::string& currentVersion) {
  const std::wstring updateDir = dir + L"\\update";
  const std::wstring readyPath = updateDir + L"\\ready.txt";
  const std::wstring deletePath = updateDir + L"\\delete.txt";
  const std::wstring stagingDir = updateDir + L"\\staging";
  if (!hasStagedSoftwareUpdate(dir)) {
    // Drop a dangling ready.txt whose staging payload is missing.
    DeleteFileW(readyPath.c_str());
    DeleteFileW(deletePath.c_str());
    return;
  }
  const std::string staged = narrowUtf8(stagedSoftwareVersion(dir));
  if (parseVersionEx(staged).parts.empty() || compareVersions(staged, currentVersion) <= 0) {
    DeleteFileW(readyPath.c_str());
    DeleteFileW(deletePath.c_str());
    removeTree(stagingDir);
    removeTree(updateDir + L"\\diff_extract");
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
                         SoftwareUpdateInfo& outInfo, std::wstring& error,
                         const std::string& installedVersion) {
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
  const std::string baseVer = installedVersion.empty() ? currentVersion : installedVersion;
  resolveUpdatePlan(m, dir, baseVer);
  outInfo = std::move(m);
  return true;
}

bool downloadAndStageSoftwareUpdate(const std::string& owner, const std::string& repo,
                                    const SoftwareUpdateInfo& rawInfo, const std::wstring& dir,
                                    const FetchProgress& progress,
                                    const std::atomic<bool>* cancel,
                                    std::wstring& stagedVersion, std::wstring& error) {
  error.clear();
  stagedVersion.clear();
  if (owner.empty() || repo.empty() || rawInfo.version.empty() || rawInfo.zip.empty()) {
    error = L"更新信息不完整";
    return false;
  }

  SoftwareUpdateInfo info = rawInfo;
  if (info.installedVariant.empty()) {
    resolveUpdatePlan(info, dir, info.baseVersion);
  }

  const std::wstring repoBase = L"https://github.com/" + widen(owner) + L"/" + widen(repo);
  std::string releaseTag = info.tag;
  if (releaseTag.empty()) {
    releaseTag =
        (!info.version.empty() && (info.version[0] == 'v' || info.version[0] == 'V'))
            ? info.version
            : ("v" + info.version);
  }
  const std::wstring updateDir = dir + L"\\update";
  CreateDirectoryW(updateDir.c_str(), nullptr);

  const std::wstring verW = widen(info.version);
  const std::wstring verLabel =
      (!verW.empty() && verW[0] >= L'0' && verW[0] <= L'9') ? (L"v" + verW) : verW;

  // 1. Prefer the matching per-variant differential patch when available.
  bool stagedByDiff = false;
  if (info.hasDiff) {
    bool shouldFallback = false;
    std::wstring diffError;
    if (tryStageDifferentialUpdate(repoBase, releaseTag, info, dir, verLabel, progress, cancel,
                                   shouldFallback, diffError)) {
      stagedByDiff = true;
    } else {
      if (cancel && cancel->load()) return false;
      if (!shouldFallback) {
        error = diffError.empty() ? L"差分更新失败" : diffError;
        return false;
      }
      if (progress) {
        progress(-1, L"差分校验不匹配，正在切换为" + info.installedVariantLabel + L"完整包更新…");
      }
    }
  }

  // 2. Full variant staging (composed in order: win64 -> cuda-ocr -> cuda-vlm) so the
  // user's installed CUDA OCR / VLM runtimes are preserved and updated together.
  if (!stagedByDiff) {
    if (info.fullPackages.empty()) {
      error = L"当前发布清单未包含" + info.installedVariantLabel +
              L"对应的完整安装包，请前往 GitHub Releases 手动下载。";
      return false;
    }

    const std::wstring extractDir = updateDir + L"\\extract";
    const std::wstring staging = updateDir + L"\\staging";
    removeTree(extractDir);
    removeTree(staging);
    CreateDirectoryW(staging.c_str(), nullptr);
    DeleteFileW((updateDir + L"\\delete.txt").c_str());

    const size_t totalPkgs = info.fullPackages.size();
    long long completedBytes = 0;
    const bool weightBySize = info.fullTotalSize > 0;

    for (size_t i = 0; i < totalPkgs; ++i) {
      if (cancel && cancel->load()) {
        removeTree(extractDir);
        removeTree(staging);
        return false;
      }
      const ReleasePackageAsset& pkg = info.fullPackages[i];
      std::wstring pkgLabel = L"更新包 " + verLabel;
      if (totalPkgs > 1) {
        std::wstring partName = L"主程序包";
        if (pkg.id == "cuda-ocr") partName = L"CUDA OCR 组件";
        else if (pkg.id == "cuda-vlm") partName = L"CUDA VLM 组件";
        pkgLabel = L"(" + std::to_wstring(i + 1) + L"/" + std::to_wstring(totalPkgs) + L") " +
                   partName + L" " + verLabel;
      }

      auto wrappedProgress = [&progress, i, totalPkgs, weightBySize, completedBytes,
                              pkgSize = pkg.size, totalSize = info.fullTotalSize](
                                 int pct, const std::wstring& stage) {
        if (!progress) return;
        if (pct < 0 || totalPkgs <= 1) {
          progress(pct, stage);
          return;
        }
        int overall = pct;
        if (weightBySize) {
          const long long cur = completedBytes + (pkgSize * pct) / 100;
          overall = (int)std::min(99LL, (cur * 100) / totalSize);
        } else {
          overall = (int)(((i * 100) + (size_t)pct) / totalPkgs);
        }
        progress(overall, stage);
      };

      std::wstring zipPath;
      if (!downloadAndVerifyReleaseZip(repoBase, releaseTag, pkg.zip, pkg.sha256, updateDir,
                                       L"package", pkgLabel, wrappedProgress, cancel, zipPath,
                                       error)) {
        removeTree(extractDir);
        removeTree(staging);
        return false;
      }
      if (cancel && cancel->load()) {
        removeTree(extractDir);
        removeTree(staging);
        return false;
      }

      if (progress) progress(-1, L"正在解压" + pkgLabel + L"…");
      removeTree(extractDir);
      CreateDirectoryW(extractDir.c_str(), nullptr);
      const bool extracted = extractZipArchive(zipPath, extractDir, error);
      bool moved = false;
      if (extracted) {
        moved = moveExtractedPackage(extractDir, staging);
        removeTree(extractDir);
      }
      DeleteFileW(zipPath.c_str());
      if (!moved) {
        removeTree(staging);
        if (error.empty()) error = L"更新文件移动失败（磁盘/权限？）";
        return false;
      }
      completedBytes += pkg.size;
    }
  }

  const std::wstring staging = updateDir + L"\\staging";
  if (!stagedByDiff &&
      GetFileAttributesW((staging + L"\\Snap2Excel-PP.exe").c_str()) == INVALID_FILE_ATTRIBUTES) {
    removeTree(staging);
    error = L"更新包缺少主程序 Snap2Excel-PP.exe";
    return false;
  }

  if (!writeFileAtomic(updateDir + L"\\ready.txt", info.version)) {
    removeTree(staging);
    DeleteFileW((updateDir + L"\\delete.txt").c_str());
    error = L"更新状态写入失败（磁盘/权限？）";
    return false;
  }

  cleanupAllPackageArchives(updateDir);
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
  // locks, removes any obsolete files listed in delete.txt (for differential updates),
  // and cleans up the staging area. Paths are relative to the script (%~dp0), and the
  // ready marker is only cleared after a successful copy so a retry is possible.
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
  body += "if exist \"%~dp0delete.txt\" (\r\n";
  body += "  for /f \"usebackq delims=\" %%F in (\"%~dp0delete.txt\") do del /Q \"%~dp0..\\%%F\" 2>nul\r\n";
  body += "  del /Q \"%~dp0delete.txt\" 2>nul\r\n";
  body += ")\r\n";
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
        if (progress) progress(-1, L"正在校验本地缓存 " + label + L"…");
        bool ok = false;
        const std::string h = sha256Hex(tarPath, ok, cancel);
        if (cancel && cancel->load()) {
          error = L"已取消";
          return false;
        }
        if (!ok || !iequalsAscii(h, spec->sha256)) {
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
          if (progress) progress(-1, L"正在校验模型 " + label + L"…");
          bool hashed = false;
          const std::string h = sha256Hex(tarPath, hashed, cancel);
          if (cancel && cancel->load()) {
            error = L"已取消";
            return false;
          }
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

bool vlmFileVerified(const std::wstring& path, const VlmFileSpec& spec,
                     const FetchProgress& progress, const std::wstring& label,
                     const std::atomic<bool>* cancel) {
  long long sz = 0;
  if (!fileSizeOf(path, sz) || sz <= 0) return false;
  if (spec.size > 0 && sz != spec.size) return false;
  if (!spec.sha256.empty()) {
    if (progress) progress(-1, L"正在校验本地模型 " + label + L"…");
    bool ok = false;
    const std::string h = sha256Hex(path, ok, cancel);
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
      if (vlmFileVerified(finalPath, file, progress, label, cancel)) continue;
      if (cancel && cancel->load()) {
        error = L"已取消";
        return false;
      }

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
          const std::string h = sha256Hex(stagePath, hashed, cancel);
          if (cancel && cancel->load()) {
            error = L"已取消";
            return false;
          }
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
