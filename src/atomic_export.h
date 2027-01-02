#pragma once
// OUT-01: Atomic same-directory temp-file export with post-write structural verification
// and Excel capacity checks. Guarantees failed/cancelled/locked/disk-full exports NEVER
// corrupt or overwrite an existing target file.
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "ooxml_common.h"
#include "win_path.h"

namespace tr {
namespace atomic_io {

inline std::atomic<uint64_t>& tempCounter() {
  static std::atomic<uint64_t> c{1};
  return c;
}

// Lightweight zero-dependency ZIP End-of-Central-Directory + entry presence validator.
// Verifies the written file on disk is non-empty, starts with local file header PK\x03\x04,
// has a valid EOCD record PK\x05\x06, and contains every required OOXML member name.
inline std::wstring formatWin32Err(DWORD e) {
  if (e == ERROR_ACCESS_DENIED) return L"没有访问或写入权限";
  if (e == ERROR_PATH_NOT_FOUND || e == ERROR_FILE_NOT_FOUND) return L"路径不存在";
  if (e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION) return L"文件正被其他程序占用";
  if (e == ERROR_DISK_FULL || e == ERROR_HANDLE_DISK_FULL) return L"磁盘空间不足";
  return L"错误码 " + std::to_wstring(e);
}

inline bool verifyZipFileOnDisk(const std::wstring& winPath,
                                const std::vector<std::string>& requiredMembers,
                                std::wstring* errOut = nullptr) {
  std::string bytes;
  std::wstring why;
  if (!readFileBytes(winPath, bytes, &why)) {
    if (errOut) *errOut = L"回读校验失败：" + why;
    return false;
  }
  if (bytes.size() < 64) {
    if (errOut) *errOut = L"生成的文件为空或长度异常";
    return false;
  }
  if (bytes[0] != 'P' || bytes[1] != 'K' || bytes[2] != '\x03' || bytes[3] != '\x04') {
    if (errOut) *errOut = L"文件头不是有效的 ZIP/OOXML 容器";
    return false;
  }
  // Locate EOCD signature 0x06054b50 within last 64KB + 22 bytes
  const size_t minPos = (bytes.size() > 65558) ? (bytes.size() - 65558) : 0;
  size_t eocd = std::string::npos;
  for (size_t i = bytes.size() - 22; ; --i) {
    if (static_cast<unsigned char>(bytes[i]) == 0x50 &&
        static_cast<unsigned char>(bytes[i + 1]) == 0x4B &&
        static_cast<unsigned char>(bytes[i + 2]) == 0x05 &&
        static_cast<unsigned char>(bytes[i + 3]) == 0x06) {
      eocd = i;
      break;
    }
    if (i == minPos) break;
  }
  if (eocd == std::string::npos) {
    if (errOut) *errOut = L"ZIP 中央目录结束标记缺失，容器可能已截断";
    return false;
  }
  auto rd16 = [&](size_t off) -> uint16_t {
    return static_cast<uint16_t>(static_cast<unsigned char>(bytes[off]) |
                                 (static_cast<unsigned char>(bytes[off + 1]) << 8));
  };
  auto rd32 = [&](size_t off) -> uint32_t {
    return static_cast<uint32_t>(static_cast<unsigned char>(bytes[off])) |
           (static_cast<uint32_t>(static_cast<unsigned char>(bytes[off + 1])) << 8) |
           (static_cast<uint32_t>(static_cast<unsigned char>(bytes[off + 2])) << 16) |
           (static_cast<uint32_t>(static_cast<unsigned char>(bytes[off + 3])) << 24);
  };
  const uint16_t entryCount = rd16(eocd + 10);
  const uint32_t cdSize = rd32(eocd + 12);
  const uint32_t cdOff = rd32(eocd + 16);
  if (entryCount == 0 || static_cast<uint64_t>(cdOff) + static_cast<uint64_t>(cdSize) > eocd) {
    if (errOut) *errOut = L"ZIP 中央目录偏移越界";
    return false;
  }

  // Parse central directory entry names
  std::vector<std::string> foundNames;
  foundNames.reserve(entryCount);
  size_t pos = cdOff;
  for (uint16_t k = 0; k < entryCount && pos + 46 <= cdOff + cdSize; ++k) {
    if (rd32(pos) != 0x02014b50u) {
      if (errOut) *errOut = L"ZIP 中央目录条目损坏";
      return false;
    }
    const uint16_t nameLen = rd16(pos + 28);
    const uint16_t extraLen = rd16(pos + 30);
    const uint16_t commentLen = rd16(pos + 32);
    if (pos + 46 + nameLen + extraLen + commentLen > cdOff + cdSize) {
      if (errOut) *errOut = L"ZIP 条目名称越界";
      return false;
    }
    foundNames.emplace_back(bytes.data() + pos + 46, nameLen);
    pos += 46 + nameLen + extraLen + commentLen;
  }

  for (const auto& req : requiredMembers) {
    bool found = false;
    for (const auto& nm : foundNames) {
      if (nm == req) {
        found = true;
        break;
      }
    }
    if (!found) {
      if (errOut) *errOut = L"OOXML 缺少必要部件：" + widenUtf8(req);
      return false;
    }
  }
  return true;
}

// Writes `data` to a unique temp file in the SAME directory as `targetPath`, flushes to disk,
// runs optional ZIP/OOXML structural verification, and atomically replaces `targetPath`.
// If any step fails, the temp file is deleted and any pre-existing file at `targetPath` is
// guaranteed to remain completely intact.
inline bool writeFileBytesAtomic(const std::string& targetPathUtf8, const void* data, size_t size,
                                 const std::vector<std::string>& verifyZipMembers = {},
                                 std::wstring* errOut = nullptr) {
  if (size == 0) {
    if (errOut) *errOut = L"拒绝写出空文件";
    return false;
  }
  const std::wstring dstW = widenUtf8(targetPathUtf8);
  const std::wstring dstLong = toWin32LongPath(dstW);

  const uint64_t seq = tempCounter().fetch_add(1, std::memory_order_relaxed);
  const DWORD pid = GetCurrentProcessId();
  const std::wstring tmpW =
      dstW + L".s2e." + std::to_wstring(pid) + L"." + std::to_wstring(seq) + L".tmp";
  const std::wstring tmpLong = toWin32LongPath(tmpW);

  auto cleanupTmp = [&]() { DeleteFileW(tmpLong.c_str()); };

  HANDLE h = CreateFileW(tmpLong.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    if (errOut) *errOut = formatWin32Err(GetLastError());
    return false;
  }

  const char* p = static_cast<const char*>(data);
  size_t remaining = size;
  while (remaining > 0) {
    const DWORD chunk = static_cast<DWORD>(remaining > 0x40000000u ? 0x40000000u : remaining);
    DWORD written = 0;
    if (!WriteFile(h, p, chunk, &written, nullptr) || written != chunk) {
      const DWORD gle = GetLastError();
      CloseHandle(h);
      cleanupTmp();
      if (errOut) *errOut = L"写入临时文件失败（可能是磁盘已满或权限不足）：" + formatWin32Err(gle);
      return false;
    }
    p += written;
    remaining -= written;
  }

  if (!FlushFileBuffers(h)) {
    const DWORD gle = GetLastError();
    CloseHandle(h);
    cleanupTmp();
    if (errOut) *errOut = L"落盘刷新失败：" + formatWin32Err(gle);
    return false;
  }
  CloseHandle(h);

  // Verify size on disk
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW(tmpLong.c_str(), GetFileExInfoStandard, &fad)) {
    cleanupTmp();
    if (errOut) *errOut = L"临时文件校验失败：文件不存在";
    return false;
  }
  const uint64_t diskSize =
      (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
  if (diskSize != static_cast<uint64_t>(size)) {
    cleanupTmp();
    if (errOut) *errOut = L"临时文件字节数与预期不符";
    return false;
  }

  // Optional OOXML/ZIP structure check before replacing target
  if (!verifyZipMembers.empty()) {
    std::wstring zipErr;
    if (!verifyZipFileOnDisk(tmpW, verifyZipMembers, &zipErr)) {
      cleanupTmp();
      if (errOut) *errOut = zipErr;
      return false;
    }
  }

  // Atomic commit: replace existing file cleanly. If target is locked by Excel/WPS,
  // MoveFileExW fails without harming the existing target file!
  if (!MoveFileExW(tmpLong.c_str(), dstLong.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    const DWORD gle = GetLastError();
    cleanupTmp();
    if (errOut) {
      if (gle == ERROR_SHARING_VIOLATION || gle == ERROR_LOCK_VIOLATION || gle == ERROR_ACCESS_DENIED) {
        *errOut = L"目标文件可能正被 Excel/WPS 占用或目录只读，原文件已保持完好（请关闭占用程序或另存为新文件名）：" +
                  formatWin32Err(gle);
      } else {
        *errOut = L"提交目标文件失败，原文件已保持完好：" + formatWin32Err(gle);
      }
    }
    return false;
  }
  return true;
}

// Validates Excel OOXML format hard limits (OUT-01: stop instead of silent truncation).
inline bool checkExcelGridLimits(const std::vector<std::vector<std::string>>& rows,
                                 std::string& errOut) {
  constexpr size_t kMaxExcelRows = 1048576;
  constexpr size_t kMaxExcelCols = 16384;
  constexpr size_t kMaxExcelCellChars = 32767;
  if (rows.size() > kMaxExcelRows) {
    errOut = "表格行数 (" + std::to_string(rows.size()) +
             ") 超过 Excel 单个工作表上限 (1,048,576)，请先拆分后再导出";
    return false;
  }
  for (size_t r = 0; r < rows.size(); ++r) {
    if (rows[r].size() > kMaxExcelCols) {
      errOut = "第 " + std::to_string(r + 1) + " 行列数 (" + std::to_string(rows[r].size()) +
               ") 超过 Excel 单表上限 (16,384 列)，请先拆分后再导出";
      return false;
    }
    for (size_t c = 0; c < rows[r].size(); ++c) {
      if (rows[r][c].size() > kMaxExcelCellChars) {
        errOut = "单元格 " + ooxml::colName(static_cast<int>(c)) + std::to_string(r + 1) +
                 " 内容长度 (" + std::to_string(rows[r][c].size()) +
                 ") 超过 Excel 单元格字符上限 (32,767)，请拆分或导出为 Markdown/TXT";
        return false;
      }
    }
  }
  return true;
}

}  // namespace atomic_io
}  // namespace tr
