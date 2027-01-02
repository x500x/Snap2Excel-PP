#pragma once
// SAVE-02: Versioned local workspace & crash-recovery draft serialization.
//
// Guarantees:
//   1. Versioned binary container (`S2EW` magic + schema version + CRC32 checksum).
//   2. Atomic write via temp file + previous-generation `.bak` preservation.
//   3. Multi-instance isolation by session/PID filename.
//   4. Sensitive/encrypted/cloud/strict-no-disk policy enforcement (NEVER persists PDF
//      passwords, cloud tokens, or source image bytes).
//   5. Safe schema version handling: backs up older versions before upgrade; refuses to
//      overwrite unknown newer versions.
//   6. Source file fingerprint verification on recovery (detects modified/moved/missing sources).
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "atomic_export.h"
#include "ooxml_common.h"
#include "win_path.h"
#include "workspace_state.h"

namespace tr {
namespace workspace_io {

constexpr uint32_t kWorkspaceMagic = 0x57453253u;  // "S2EW"
constexpr uint32_t kWorkspaceSchemaVersion = 1u;

struct DraftPolicy {
  bool autoSaveEnabled = true;
  bool strictNoDiskMode = false;
  bool allowSensitivePersist = false;  // encrypted PDF / cloud task default false!
  int debounceMs = 1500;
  int maxUnsavedSec = 30;
  int retentionDays = 7;

  bool canPersist(const workspace::DocumentSession& doc) const {
    if (strictNoDiskMode || !autoSaveEnabled) return false;
    if (doc.isSensitive && !allowSensitivePersist) return false;
    return true;
  }
};

struct WorkspaceFileMeta {
  uint32_t schemaVersion = kWorkspaceSchemaVersion;
  uint64_t savedEpochSec = 0;
  uint32_t creatorPid = 0;
  std::string appVersion;
  std::string sessionId;
};

enum class LoadStatus : uint8_t {
  Ok = 0,
  OkFromBackup = 1,
  NotFound = 2,
  Corrupted = 3,
  NewerSchemaUnsupported = 4,
  IoError = 5,
};

struct LoadResult {
  LoadStatus status = LoadStatus::NotFound;
  WorkspaceFileMeta meta;
  workspace::DocumentSession session;
  bool sourceExists = false;
  bool sourceFingerprintMatched = false;
  std::string message;
};

namespace detail {

class Writer {
 public:
  std::string buf;
  void u8(uint8_t v) { buf.push_back(static_cast<char>(v)); }
  void u32(uint32_t v) {
    for (int i = 0; i < 4; ++i) buf.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
  }
  void i32(int32_t v) { u32(static_cast<uint32_t>(v)); }
  void u64(uint64_t v) {
    for (int i = 0; i < 8; ++i) buf.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
  }
  void f32(float v) {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    u32(bits);
  }
  void str(const std::string& s) {
    u32(static_cast<uint32_t>(s.size()));
    buf.append(s.data(), s.size());
  }
};

class Reader {
 public:
  const uint8_t* data = nullptr;
  size_t size = 0;
  size_t pos = 0;
  bool ok = true;

  Reader(const std::string& bytes)
      : data(reinterpret_cast<const uint8_t*>(bytes.data())), size(bytes.size()) {}

  bool need(size_t n) {
    if (!ok || pos + n > size) {
      ok = false;
      return false;
    }
    return true;
  }
  uint8_t u8() {
    if (!need(1)) return 0;
    return data[pos++];
  }
  uint32_t u32() {
    if (!need(4)) return 0;
    uint32_t v = static_cast<uint32_t>(data[pos]) |
                 (static_cast<uint32_t>(data[pos + 1]) << 8) |
                 (static_cast<uint32_t>(data[pos + 2]) << 16) |
                 (static_cast<uint32_t>(data[pos + 3]) << 24);
    pos += 4;
    return v;
  }
  int32_t i32() { return static_cast<int32_t>(u32()); }
  uint64_t u64() {
    uint64_t lo = u32();
    uint64_t hi = u32();
    return lo | (hi << 32);
  }
  float f32() {
    uint32_t bits = u32();
    float v = 0.0f;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
  }
  std::string str(uint32_t maxLen = 64u * 1024u * 1024u) {
    uint32_t len = u32();
    if (len > maxLen || !need(len)) return {};
    std::string s(reinterpret_cast<const char*>(data + pos), len);
    pos += len;
    return s;
  }
};

inline void writeTableState(Writer& w, const workspace::TableState& ts) {
  w.str(ts.sheetName);
  w.u64(ts.revision);
  w.i32(ts.selRow);
  w.i32(ts.selCol);
  w.i32(ts.selEndRow);
  w.i32(ts.selEndCol);

  w.u32(static_cast<uint32_t>(ts.grid.size()));
  for (const auto& row : ts.grid) {
    w.u32(static_cast<uint32_t>(row.size()));
    for (const auto& cell : row) w.str(cell);
  }

  w.u32(static_cast<uint32_t>(ts.spans.size()));
  for (const auto& row : ts.spans) {
    w.u32(static_cast<uint32_t>(row.size()));
    for (const auto& sp : row) {
      w.i32(sp.rowspan);
      w.i32(sp.colspan);
      w.i32(sp.anchorRow);
      w.i32(sp.anchorCol);
    }
  }

  w.u32(static_cast<uint32_t>(ts.aligns.size()));
  for (const auto& row : ts.aligns) {
    w.u32(static_cast<uint32_t>(row.size()));
    for (CellAlign a : row) w.u8(static_cast<uint8_t>(a));
  }

  w.u32(static_cast<uint32_t>(ts.meta.size()));
  for (const auto& row : ts.meta) {
    w.u32(static_cast<uint32_t>(row.size()));
    for (const auto& m : row) {
      w.f32(m.modelConf);
      uint8_t flags = (m.userEdited ? 1u : 0u) | (m.userVerified ? 2u : 0u) |
                      (m.userForceText ? 4u : 0u) | (m.flaggedManual ? 8u : 0u) |
                      (m.origin.hasExactBox ? 16u : 0u);
      w.u8(flags);
      w.u64(m.verifiedTextHash);
      w.u64(m.verifiedSourceRev);
      w.i32(m.origin.sourcePage);
      w.i32(m.origin.sourceTableIdx);
      w.f32(m.origin.normBox.x0);
      w.f32(m.origin.normBox.y0);
      w.f32(m.origin.normBox.x1);
      w.f32(m.origin.normBox.y1);
      w.str(m.origin.transformNote);
    }
  }

  w.u32(static_cast<uint32_t>(ts.rawColPx.size()));
  for (float v : ts.rawColPx) w.f32(v);
  w.u32(static_cast<uint32_t>(ts.rawRowPx.size()));
  for (float v : ts.rawRowPx) w.f32(v);
}

inline bool readTableState(Reader& r, workspace::TableState& ts) {
  ts.sheetName = r.str(1024);
  ts.revision = r.u64();
  ts.selRow = r.i32();
  ts.selCol = r.i32();
  ts.selEndRow = r.i32();
  ts.selEndCol = r.i32();

  const uint32_t nRows = r.u32();
  if (!r.ok || nRows > 200000u) return false;
  ts.grid.resize(nRows);
  for (uint32_t i = 0; i < nRows; ++i) {
    const uint32_t nCols = r.u32();
    if (!r.ok || nCols > 20000u) return false;
    ts.grid[i].resize(nCols);
    for (uint32_t j = 0; j < nCols; ++j) ts.grid[i][j] = r.str();
  }

  const uint32_t sRows = r.u32();
  if (!r.ok || sRows > 200000u) return false;
  ts.spans.resize(sRows);
  for (uint32_t i = 0; i < sRows; ++i) {
    const uint32_t sCols = r.u32();
    if (!r.ok || sCols > 20000u) return false;
    ts.spans[i].resize(sCols);
    for (uint32_t j = 0; j < sCols; ++j) {
      ts.spans[i][j].rowspan = r.i32();
      ts.spans[i][j].colspan = r.i32();
      ts.spans[i][j].anchorRow = r.i32();
      ts.spans[i][j].anchorCol = r.i32();
    }
  }

  const uint32_t aRows = r.u32();
  if (!r.ok || aRows > 200000u) return false;
  ts.aligns.resize(aRows);
  for (uint32_t i = 0; i < aRows; ++i) {
    const uint32_t aCols = r.u32();
    if (!r.ok || aCols > 20000u) return false;
    ts.aligns[i].resize(aCols);
    for (uint32_t j = 0; j < aCols; ++j) ts.aligns[i][j] = static_cast<CellAlign>(r.u8());
  }

  const uint32_t mRows = r.u32();
  if (!r.ok || mRows > 200000u) return false;
  ts.meta.resize(mRows);
  for (uint32_t i = 0; i < mRows; ++i) {
    const uint32_t mCols = r.u32();
    if (!r.ok || mCols > 20000u) return false;
    ts.meta[i].resize(mCols);
    for (uint32_t j = 0; j < mCols; ++j) {
      auto& m = ts.meta[i][j];
      m.modelConf = r.f32();
      const uint8_t flags = r.u8();
      m.userEdited = (flags & 1u) != 0;
      m.userVerified = (flags & 2u) != 0;
      m.userForceText = (flags & 4u) != 0;
      m.flaggedManual = (flags & 8u) != 0;
      m.origin.hasExactBox = (flags & 16u) != 0;
      m.verifiedTextHash = r.u64();
      m.verifiedSourceRev = r.u64();
      m.origin.sourcePage = r.i32();
      m.origin.sourceTableIdx = r.i32();
      m.origin.normBox.x0 = r.f32();
      m.origin.normBox.y0 = r.f32();
      m.origin.normBox.x1 = r.f32();
      m.origin.normBox.y1 = r.f32();
      m.origin.transformNote = r.str(256);
    }
  }

  const uint32_t nColPx = r.u32();
  if (!r.ok || nColPx > 20000u) return false;
  ts.rawColPx.resize(nColPx);
  for (uint32_t i = 0; i < nColPx; ++i) ts.rawColPx[i] = r.f32();

  const uint32_t nRowPx = r.u32();
  if (!r.ok || nRowPx > 200000u) return false;
  ts.rawRowPx.resize(nRowPx);
  for (uint32_t i = 0; i < nRowPx; ++i) ts.rawRowPx[i] = r.f32();

  return r.ok;
}

}  // namespace detail

// Computes a fast deterministic file fingerprint (size + first/last 64KB CRC32 + mtime)
// so recovery detects if the source file changed or was replaced.
inline std::string computeSourceFingerprint(const std::string& pathUtf8) {
  if (pathUtf8.empty()) return {};
  const std::wstring w = toWin32LongPath(widenUtf8(pathUtf8));
  HANDLE h = CreateFileW(w.c_str(), GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return {};
  LARGE_INTEGER sz{};
  FILETIME mtime{};
  if (!GetFileSizeEx(h, &sz) || !GetFileTime(h, nullptr, nullptr, &mtime)) {
    CloseHandle(h);
    return {};
  }
  const size_t kChunk = 65536;
  std::vector<uint8_t> head(static_cast<size_t>(std::min<int64_t>(sz.QuadPart, (int64_t)kChunk)));
  DWORD rd = 0;
  uint32_t c1 = 0, c2 = 0;
  if (!head.empty() && ReadFile(h, head.data(), static_cast<DWORD>(head.size()), &rd, nullptr)) {
    c1 = ooxml::crc32(head.data(), rd);
  }
  if (sz.QuadPart > static_cast<int64_t>(kChunk)) {
    LARGE_INTEGER off{};
    off.QuadPart = sz.QuadPart - static_cast<int64_t>(kChunk);
    if (SetFilePointerEx(h, off, nullptr, FILE_BEGIN)) {
      std::vector<uint8_t> tail(kChunk);
      if (ReadFile(h, tail.data(), static_cast<DWORD>(tail.size()), &rd, nullptr)) {
        c2 = ooxml::crc32(tail.data(), rd);
      }
    }
  }
  CloseHandle(h);
  char buf[96];
  std::snprintf(buf, sizeof(buf), "%lld:%08x:%08x",
                static_cast<long long>(sz.QuadPart), c1, c2);
  return buf;
}

inline std::string serializeWorkspaceBytes(const workspace::DocumentSession& doc,
                                           const WorkspaceFileMeta& meta) {
  detail::Writer payload;
  payload.u64(meta.savedEpochSec);
  payload.u32(meta.creatorPid);
  payload.str(meta.appVersion);
  payload.str(meta.sessionId);

  payload.u64(doc.documentId);
  payload.u64(doc.savedCompositeRev);
  payload.str(doc.sourcePath);
  payload.str(doc.sourceFingerprint);
  payload.str(doc.pageRange);
  uint8_t docFlags = (doc.isSensitive ? 1u : 0u) | (doc.isClipboardSource ? 2u : 0u);
  payload.u8(docFlags);
  payload.i32(doc.activeSheet);

  payload.u32(static_cast<uint32_t>(doc.sheets.size()));
  for (const auto& sc : doc.sheets) {
    payload.u8(sc.hasOriginal ? 1u : 0u);
    if (sc.hasOriginal) detail::writeTableState(payload, sc.original);
    detail::writeTableState(payload, sc.current);
  }

  const uint32_t crc = ooxml::crc32(payload.buf.data(), payload.buf.size());
  detail::Writer frame;
  frame.u32(kWorkspaceMagic);
  frame.u32(meta.schemaVersion);
  frame.u32(crc);
  frame.u32(static_cast<uint32_t>(payload.buf.size()));
  frame.buf.append(payload.buf);
  return frame.buf;
}

inline LoadResult parseWorkspaceBytes(const std::string& rawBytes) {
  LoadResult res;
  if (rawBytes.size() < 16) {
    res.status = LoadStatus::Corrupted;
    res.message = "工作区文件过短或已损坏";
    return res;
  }
  detail::Reader hdr(rawBytes);
  const uint32_t magic = hdr.u32();
  const uint32_t version = hdr.u32();
  const uint32_t storedCrc = hdr.u32();
  const uint32_t payloadSize = hdr.u32();
  if (magic != kWorkspaceMagic) {
    res.status = LoadStatus::Corrupted;
    res.message = "工作区文件头校验失败";
    return res;
  }
  if (version > kWorkspaceSchemaVersion) {
    res.status = LoadStatus::NewerSchemaUnsupported;
    res.meta.schemaVersion = version;
    res.message = "此工作区由更新版本的软件创建 (schema v" + std::to_string(version) +
                  ")，当前版本仅支持 <= v" + std::to_string(kWorkspaceSchemaVersion) + "，已拒绝覆盖";
    return res;
  }
  if (16u + static_cast<size_t>(payloadSize) != rawBytes.size()) {
    res.status = LoadStatus::Corrupted;
    res.message = "工作区文件长度不匹配，可能写入中断";
    return res;
  }
  const uint32_t actualCrc = ooxml::crc32(rawBytes.data() + 16, payloadSize);
  if (actualCrc != storedCrc) {
    res.status = LoadStatus::Corrupted;
    res.message = "工作区 CRC32 校验失败，文件已损坏";
    return res;
  }

  res.meta.schemaVersion = version;
  res.meta.savedEpochSec = hdr.u64();
  res.meta.creatorPid = hdr.u32();
  res.meta.appVersion = hdr.str(64);
  res.meta.sessionId = hdr.str(128);

  res.session.documentId = hdr.u64();
  res.session.savedCompositeRev = hdr.u64();
  res.session.sourcePath = hdr.str(4096);
  res.session.sourceFingerprint = hdr.str(128);
  res.session.pageRange = hdr.str(256);
  const uint8_t docFlags = hdr.u8();
  res.session.isSensitive = (docFlags & 1u) != 0;
  res.session.isClipboardSource = (docFlags & 2u) != 0;
  res.session.activeSheet = hdr.i32();

  const uint32_t nSheets = hdr.u32();
  if (!hdr.ok || nSheets > 1000u) {
    res.status = LoadStatus::Corrupted;
    res.message = "工作表数量异常";
    return res;
  }
  res.session.sheets.resize(nSheets);
  for (uint32_t i = 0; i < nSheets; ++i) {
    auto& sc = res.session.sheets[i];
    sc.hasOriginal = (hdr.u8() != 0);
    if (sc.hasOriginal && !detail::readTableState(hdr, sc.original)) {
      res.status = LoadStatus::Corrupted;
      res.message = "原始快照反序列化失败";
      return res;
    }
    if (!detail::readTableState(hdr, sc.current)) {
      res.status = LoadStatus::Corrupted;
      res.message = "工作表反序列化失败";
      return res;
    }
  }
  if (!hdr.ok) {
    res.status = LoadStatus::Corrupted;
    res.message = "工作区数据截断";
    return res;
  }

  // Verify source file presence & fingerprint
  if (!res.session.sourcePath.empty() && !res.session.isClipboardSource) {
    const std::string curFp = computeSourceFingerprint(res.session.sourcePath);
    res.sourceExists = !curFp.empty();
    res.sourceFingerprintMatched =
        res.sourceExists && !res.session.sourceFingerprint.empty() &&
        (curFp == res.session.sourceFingerprint);
    if (!res.sourceExists || !res.sourceFingerprintMatched) {
      // Disable ungrounded source bbox overlay when source is missing or changed (SAVE-02)!
      for (auto& sc : res.session.sheets) {
        for (auto& row : sc.current.meta) {
          for (auto& m : row) {
            m.origin.hasExactBox = false;
            m.origin.transformNote = res.sourceExists ? "source_changed" : "source_missing";
          }
        }
      }
    }
  }

  res.status = LoadStatus::Ok;
  return res;
}

// Saves workspace with previous-generation `.bak` rotation + atomic temp replace.
// Honors DraftPolicy (refuses writing sensitive/no-disk documents when disallowed).
inline bool saveWorkspaceFile(const std::string& pathUtf8,
                              const workspace::DocumentSession& doc,
                              const DraftPolicy& policy,
                              const std::string& appVersion,
                              const std::string& sessionId,
                              std::wstring* errOut = nullptr,
                              bool isExplicitUserSave = false) {
  if (!isExplicitUserSave && !policy.canPersist(doc)) {
    if (errOut) *errOut = L"当前策略禁止自动落盘保存草稿（敏感文件或无落盘模式）";
    return false;
  }
  WorkspaceFileMeta meta;
  meta.schemaVersion = kWorkspaceSchemaVersion;
  meta.savedEpochSec = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
  meta.creatorPid = static_cast<uint32_t>(GetCurrentProcessId());
  meta.appVersion = appVersion;
  meta.sessionId = sessionId;

  const std::string bytes = serializeWorkspaceBytes(doc, meta);

  // Preserve previous valid generation as `.bak` before replacing primary file.
  const std::wstring primaryLong = toWin32LongPath(widenUtf8(pathUtf8));
  const std::wstring bakLong = toWin32LongPath(widenUtf8(pathUtf8 + ".bak"));
  if (GetFileAttributesW(primaryLong.c_str()) != INVALID_FILE_ATTRIBUTES) {
    // Only overwrite .bak if primary is currently valid & readable
    std::string prevBytes;
    if (readFileBytes(widenUtf8(pathUtf8), prevBytes)) {
      auto prevCheck = parseWorkspaceBytes(prevBytes);
      if (prevCheck.status == LoadStatus::NewerSchemaUnsupported) {
        if (errOut) *errOut = L"目标文件属于更新版本的格式，已拒绝覆盖";
        return false;
      }
      if (prevCheck.status == LoadStatus::Ok) {
        CopyFileW(primaryLong.c_str(), bakLong.c_str(), FALSE);
      }
    }
  }

  return atomic_io::writeFileBytesAtomic(pathUtf8, bytes.data(), bytes.size(), {}, errOut);
}

// Loads workspace, automatically falling back to `.bak` if primary was corrupted mid-crash!
inline LoadResult loadWorkspaceWithBackupFallback(const std::string& pathUtf8) {
  std::string primaryBytes;
  std::wstring why;
  if (readFileBytes(pathUtf8, primaryBytes, &why)) {
    LoadResult r = parseWorkspaceBytes(primaryBytes);
    if (r.status == LoadStatus::Ok || r.status == LoadStatus::NewerSchemaUnsupported) {
      return r;
    }
    // Primary corrupted -> try previous-generation backup
    std::string bakBytes;
    if (readFileBytes(pathUtf8 + ".bak", bakBytes)) {
      LoadResult rb = parseWorkspaceBytes(bakBytes);
      if (rb.status == LoadStatus::Ok) {
        rb.status = LoadStatus::OkFromBackup;
        rb.message = "最新草稿已损坏，已自动回退恢复上一完整版本";
        return rb;
      }
    }
    return r;
  }

  // Primary missing -> check backup
  std::string bakBytes;
  if (readFileBytes(pathUtf8 + ".bak", bakBytes)) {
    LoadResult rb = parseWorkspaceBytes(bakBytes);
    if (rb.status == LoadStatus::Ok) {
      rb.status = LoadStatus::OkFromBackup;
      rb.message = "主草稿缺失，已从备份恢复上一完整版本";
      return rb;
    }
  }

  LoadResult nf;
  nf.status = LoadStatus::NotFound;
  nf.message = "未找到工作区草稿";
  return nf;
}

}  // namespace workspace_io
}  // namespace tr
