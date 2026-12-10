#pragma once
// Self-contained binary delta patcher (S2ED v1) used by the differential software updater.
//
// Format (all integers little-endian):
//   Header (24 bytes):
//     [0..3]   magic     = "S2ED"
//     [4..7]   version   = 1 (uint32)
//     [8..15]  old_size  = exact byte size of base file (uint64)
//     [16..23] new_size  = exact byte size of target file (uint64)
//   Instruction stream (repeats until OP_END):
//     0x00 OP_END
//     0x01 OP_COPY      : uint64 old_offset, uint32 length
//                         copies `length` bytes from old[old_offset..] to output
//     0x02 OP_ADD       : uint32 length, uint8[length] literal_bytes
//                         appends `literal_bytes` to output
//     0x03 OP_DIFF_COPY : uint64 old_offset, uint32 length, uint8[length] diff_bytes
//                         writes (uint8_t)(old[old_offset + i] + diff_bytes[i]) to output
//
// The delta stream itself is stored uncompressed inside the deflated differential zip, so
// zip DEFLATE compresses the opcodes and diff bytes directly without double compression.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace tr {
namespace delta {

constexpr uint32_t kFormatVersion = 1;
constexpr size_t kHeaderSize = 24;

constexpr uint8_t kOpEnd = 0x00;
constexpr uint8_t kOpCopy = 0x01;
constexpr uint8_t kOpAdd = 0x02;
constexpr uint8_t kOpDiffCopy = 0x03;

inline uint32_t readLe32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

inline uint64_t readLe64(const uint8_t* p) {
  return (uint64_t)readLe32(p) | ((uint64_t)readLe32(p + 4) << 32);
}

// Callback signatures for streaming patch application:
//   readOld(offset, dst, len)   -> true iff exactly `len` bytes were read from old file.
//   readDelta(dst, len)         -> true iff exactly `len` bytes were read from delta stream.
//   writeNew(src, len)          -> true iff exactly `len` bytes were written to output file.
using ReadOldFn = std::function<bool(uint64_t offset, uint8_t* dst, size_t len)>;
using ReadDeltaFn = std::function<bool(uint8_t* dst, size_t len)>;
using WriteNewFn = std::function<bool(const uint8_t* src, size_t len)>;

inline bool applyBinaryDeltaStream(const ReadOldFn& readOld, uint64_t actualOldSize,
                                   const ReadDeltaFn& readDelta, const WriteNewFn& writeNew,
                                   std::string& errorUtf8) {
  errorUtf8.clear();
  uint8_t hdr[kHeaderSize] = {};
  if (!readDelta(hdr, kHeaderSize)) {
    errorUtf8 = "差分补丁文件头不完整";
    return false;
  }
  if (hdr[0] != 'S' || hdr[1] != '2' || hdr[2] != 'E' || hdr[3] != 'D') {
    errorUtf8 = "差分补丁格式标识无效";
    return false;
  }
  const uint32_t version = readLe32(hdr + 4);
  if (version != kFormatVersion) {
    errorUtf8 = "不支持的差分补丁版本";
    return false;
  }
  const uint64_t expectedOldSize = readLe64(hdr + 8);
  const uint64_t expectedNewSize = readLe64(hdr + 16);
  if (actualOldSize != expectedOldSize) {
    errorUtf8 = "本地基准文件大小与差分补丁不匹配";
    return false;
  }

  constexpr size_t kChunk = 64 * 1024;
  std::vector<uint8_t> oldBuf(kChunk);
  std::vector<uint8_t> diffBuf(kChunk);
  uint64_t written = 0;

  for (;;) {
    uint8_t op = 0;
    if (!readDelta(&op, 1)) {
      errorUtf8 = "差分补丁数据意外截断";
      return false;
    }
    if (op == kOpEnd) {
      if (written != expectedNewSize) {
        errorUtf8 = "差分补丁还原后的文件大小不匹配";
        return false;
      }
      return true;
    }

    if (op == kOpCopy) {
      uint8_t args[12] = {};
      if (!readDelta(args, sizeof(args))) {
        errorUtf8 = "差分补丁 COPY 指令不完整";
        return false;
      }
      const uint64_t offset = readLe64(args);
      const uint32_t length = readLe32(args + 8);
      if (offset > expectedOldSize || (uint64_t)length > expectedOldSize - offset) {
        errorUtf8 = "差分补丁 COPY 偏移越界";
        return false;
      }
      if ((uint64_t)length > expectedNewSize - written) {
        errorUtf8 = "差分补丁输出超出目标大小";
        return false;
      }
      uint64_t curOff = offset;
      uint32_t rem = length;
      while (rem > 0) {
        const size_t n = std::min<size_t>(rem, kChunk);
        if (!readOld(curOff, oldBuf.data(), n)) {
          errorUtf8 = "读取本地基准文件失败";
          return false;
        }
        if (!writeNew(oldBuf.data(), n)) {
          errorUtf8 = "写入目标文件失败";
          return false;
        }
        curOff += n;
        rem -= (uint32_t)n;
        written += n;
      }
    } else if (op == kOpAdd) {
      uint8_t args[4] = {};
      if (!readDelta(args, sizeof(args))) {
        errorUtf8 = "差分补丁 ADD 指令不完整";
        return false;
      }
      const uint32_t length = readLe32(args);
      if ((uint64_t)length > expectedNewSize - written) {
        errorUtf8 = "差分补丁输出超出目标大小";
        return false;
      }
      uint32_t rem = length;
      while (rem > 0) {
        const size_t n = std::min<size_t>(rem, kChunk);
        if (!readDelta(diffBuf.data(), n)) {
          errorUtf8 = "差分补丁 ADD 数据不完整";
          return false;
        }
        if (!writeNew(diffBuf.data(), n)) {
          errorUtf8 = "写入目标文件失败";
          return false;
        }
        rem -= (uint32_t)n;
        written += n;
      }
    } else if (op == kOpDiffCopy) {
      uint8_t args[12] = {};
      if (!readDelta(args, sizeof(args))) {
        errorUtf8 = "差分补丁 DIFF_COPY 指令不完整";
        return false;
      }
      const uint64_t offset = readLe64(args);
      const uint32_t length = readLe32(args + 8);
      if (offset > expectedOldSize || (uint64_t)length > expectedOldSize - offset) {
        errorUtf8 = "差分补丁 DIFF_COPY 偏移越界";
        return false;
      }
      if ((uint64_t)length > expectedNewSize - written) {
        errorUtf8 = "差分补丁输出超出目标大小";
        return false;
      }
      uint64_t curOff = offset;
      uint32_t rem = length;
      while (rem > 0) {
        const size_t n = std::min<size_t>(rem, kChunk);
        if (!readOld(curOff, oldBuf.data(), n)) {
          errorUtf8 = "读取本地基准文件失败";
          return false;
        }
        if (!readDelta(diffBuf.data(), n)) {
          errorUtf8 = "差分补丁 DIFF_COPY 数据不完整";
          return false;
        }
        for (size_t i = 0; i < n; ++i) {
          oldBuf[i] = (uint8_t)(oldBuf[i] + diffBuf[i]);
        }
        if (!writeNew(oldBuf.data(), n)) {
          errorUtf8 = "写入目标文件失败";
          return false;
        }
        curOff += n;
        rem -= (uint32_t)n;
        written += n;
      }
    } else {
      errorUtf8 = "差分补丁包含未知操作码";
      return false;
    }
  }
}

inline bool applyBinaryDeltaMem(const uint8_t* oldData, size_t oldSize, const uint8_t* deltaData,
                                size_t deltaSize, std::string& outNew, std::string& errorUtf8) {
  outNew.clear();
  size_t deltaPos = 0;
  auto readOld = [oldData, oldSize](uint64_t offset, uint8_t* dst, size_t len) -> bool {
    if (offset > oldSize || len > oldSize - (size_t)offset) return false;
    if (len > 0) std::memcpy(dst, oldData + (size_t)offset, len);
    return true;
  };
  auto readDelta = [deltaData, deltaSize, &deltaPos](uint8_t* dst, size_t len) -> bool {
    if (len > deltaSize - deltaPos) return false;
    if (len > 0) std::memcpy(dst, deltaData + deltaPos, len);
    deltaPos += len;
    return true;
  };
  auto writeNew = [&outNew](const uint8_t* src, size_t len) -> bool {
    if (len > 0) outNew.append(reinterpret_cast<const char*>(src), len);
    return true;
  };
  return applyBinaryDeltaStream(readOld, (uint64_t)oldSize, readDelta, writeNew, errorUtf8);
}

}  // namespace delta
}  // namespace tr
