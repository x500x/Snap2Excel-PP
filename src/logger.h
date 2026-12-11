#pragma once
// Thread-safe, UTF-8 native logging system for Snap2Excel-PP (CLI and GUI).
// Writes structured log lines to a rotating file under %LOCALAPPDATA%\Snap2Excel-PP\logs
// (or a custom path/directory) and optionally mirrors to stderr / OutputDebugStringW.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "win_path.h"

namespace tr {

enum class LogLevel : int {
  Trace = 0,
  Debug = 1,
  Info = 2,
  Warn = 3,
  Error = 4,
  Off = 5,
};

struct LogConfig {
  std::string appName = "app";
  std::string filePath;
  std::string logDir;
  LogLevel fileLevel = LogLevel::Info;
  LogLevel stderrLevel = LogLevel::Off;
  bool debugOutput = false;
  size_t maxFileBytes = 5u * 1024u * 1024u;
  int maxFiles = 14;
};

namespace detail {

inline std::string toLowerAscii(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

inline LogLevel parseLogLevel(const std::string& raw, LogLevel fallback) {
  const std::string s = toLowerAscii(raw);
  if (s == "trace" || s == "all") return LogLevel::Trace;
  if (s == "debug" || s == "dbg") return LogLevel::Debug;
  if (s == "info") return LogLevel::Info;
  if (s == "warn" || s == "warning") return LogLevel::Warn;
  if (s == "err" || s == "error") return LogLevel::Error;
  if (s == "off" || s == "none" || s == "0" || s == "false") return LogLevel::Off;
  return fallback;
}

inline const char* levelTag(LogLevel level) {
  switch (level) {
    case LogLevel::Trace: return "TRACE";
    case LogLevel::Debug: return "DEBUG";
    case LogLevel::Info:  return "INFO ";
    case LogLevel::Warn:  return "WARN ";
    case LogLevel::Error: return "ERROR";
    default:              return "OFF  ";
  }
}

inline std::string getEnvUtf8(const wchar_t* name) {
  const DWORD need = GetEnvironmentVariableW(name, nullptr, 0);
  if (need == 0) return "";
  std::wstring buf(need, L'\0');
  const DWORD got = GetEnvironmentVariableW(name, buf.data(), need);
  if (got == 0 || got >= need) return "";
  buf.resize(got);
  return narrowUtf8(buf);
}

inline void createDirsRecursiveW(const std::wstring& dir) {
  if (dir.empty()) return;
  std::wstring cur;
  cur.reserve(dir.size());
  for (size_t i = 0; i < dir.size(); ++i) {
    const wchar_t ch = dir[i];
    cur.push_back(ch);
    if ((ch == L'\\' || ch == L'/') && cur.size() > 1) {
      if (cur.size() == 3 && cur[1] == L':') continue;
      if (cur == L"\\\\") continue;
      CreateDirectoryW(cur.c_str(), nullptr);
    }
  }
  CreateDirectoryW(cur.c_str(), nullptr);
}

inline std::wstring defaultLogDirW() {
  std::string localAppData = getEnvUtf8(L"LOCALAPPDATA");
  if (!localAppData.empty()) {
    return widenUtf8(localAppData) + L"\\Snap2Excel-PP\\logs";
  }
  wchar_t exe[MAX_PATH] = L"";
  const DWORD len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
  if (len > 0 && len < MAX_PATH) {
    std::wstring dir(exe, len);
    const size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) dir.resize(slash);
    return dir + L"\\logs";
  }
  return L"logs";
}

}  // namespace detail

class Logger {
 public:
  static Logger& instance() {
    static Logger inst;
    return inst;
  }

  void init(const LogConfig& userCfg) {
    std::lock_guard<std::mutex> lock(mu_);
    closeFileLocked();

    cfg_ = userCfg;
    if (cfg_.appName.empty()) cfg_.appName = "app";

    const std::string envLevel = detail::getEnvUtf8(L"SNAP2EXCEL_LOG_LEVEL");
    if (!envLevel.empty()) {
      cfg_.fileLevel = detail::parseLogLevel(envLevel, cfg_.fileLevel);
    }

    const std::string envFile = detail::getEnvUtf8(L"SNAP2EXCEL_LOG_FILE");
    if (cfg_.filePath.empty() && !envFile.empty()) {
      const std::string low = detail::toLowerAscii(envFile);
      if (low == "none" || low == "off" || low == "0" || low == "false") {
        cfg_.fileLevel = LogLevel::Off;
      } else {
        cfg_.filePath = envFile;
      }
    }

    const std::string envStderr = detail::getEnvUtf8(L"SNAP2EXCEL_LOG_STDERR");
    if (!envStderr.empty()) {
      const std::string low = detail::toLowerAscii(envStderr);
      if (low == "1" || low == "true" || low == "on") {
        cfg_.stderrLevel = (cfg_.fileLevel < LogLevel::Off) ? cfg_.fileLevel : LogLevel::Info;
      } else if (low == "0" || low == "false" || low == "off") {
        cfg_.stderrLevel = LogLevel::Off;
      } else {
        cfg_.stderrLevel = detail::parseLogLevel(envStderr, cfg_.stderrLevel);
      }
    }

    explicitFile_ = !cfg_.filePath.empty();
    if (explicitFile_) {
      currentPathW_ = widenUtf8(cfg_.filePath);
      const size_t slash = currentPathW_.find_last_of(L"\\/");
      if (slash != std::wstring::npos) {
        logDirW_ = currentPathW_.substr(0, slash);
        detail::createDirsRecursiveW(logDirW_);
      }
    } else if (!cfg_.logDir.empty()) {
      logDirW_ = widenUtf8(cfg_.logDir);
    } else {
      logDirW_ = detail::defaultLogDirW();
    }

    initialized_ = true;
    partIndex_ = 0;
    currentDate_.clear();
    updateMinLevelLocked();

    if (cfg_.fileLevel < LogLevel::Off) {
      SYSTEMTIME st{};
      GetLocalTime(&st);
      ensureFileLocked(st);
    }
  }

  void shutdown() {
    std::lock_guard<std::mutex> lock(mu_);
    closeFileLocked();
    cfg_.fileLevel = LogLevel::Off;
    cfg_.stderrLevel = LogLevel::Off;
    cfg_.debugOutput = false;
    updateMinLevelLocked();
  }

  void setStderrLevel(LogLevel level) {
    std::lock_guard<std::mutex> lock(mu_);
    cfg_.stderrLevel = level;
    updateMinLevelLocked();
  }

  void setFileLevel(LogLevel level) {
    std::lock_guard<std::mutex> lock(mu_);
    cfg_.fileLevel = level;
    updateMinLevelLocked();
  }

  bool shouldLog(LogLevel level) const {
    return static_cast<int>(level) >= minLevel_.load(std::memory_order_relaxed);
  }

  std::string logDir() const {
    std::lock_guard<std::mutex> lock(mu_);
    return narrowUtf8(logDirW_);
  }

  std::string logFilePath() const {
    std::lock_guard<std::mutex> lock(mu_);
    return narrowUtf8(currentPathW_);
  }

  void write(LogLevel level, const char* tag, const std::string& msg) {
    if (!shouldLog(level)) return;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    const DWORD pid = GetCurrentProcessId();
    const DWORD tid = GetCurrentThreadId();

    std::string clean = msg;
    while (!clean.empty() && (clean.back() == '\n' || clean.back() == '\r')) {
      clean.pop_back();
    }

    char header[128];
    const int hlen = std::snprintf(
        header, sizeof(header),
        "[%04u-%02u-%02u %02u:%02u:%02u.%03u] [%s] [p:%lu t:%lu] [%s] ",
        static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth),
        static_cast<unsigned>(st.wDay), static_cast<unsigned>(st.wHour),
        static_cast<unsigned>(st.wMinute), static_cast<unsigned>(st.wSecond),
        static_cast<unsigned>(st.wMilliseconds), detail::levelTag(level),
        static_cast<unsigned long>(pid), static_cast<unsigned long>(tid),
        (tag && *tag) ? tag : "app");
    if (hlen <= 0) return;

    std::string line;
    line.reserve(static_cast<size_t>(hlen) + clean.size() + 1);
    line.append(header, static_cast<size_t>(hlen));
    line.append(clean);
    line.push_back('\n');

    std::lock_guard<std::mutex> lock(mu_);
    if (!shouldLogLocked(level)) return;

    if (initialized_ && static_cast<int>(level) >= static_cast<int>(cfg_.fileLevel)) {
      ensureFileLocked(st);
      if (fileHandle_ != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        const DWORD bytes = static_cast<DWORD>(line.size());
        if (WriteFile(fileHandle_, line.data(), bytes, &written, nullptr)) {
          currentBytes_ += written;
        }
      }
    }

    if (static_cast<int>(level) >= static_cast<int>(cfg_.stderrLevel)) {
      std::fwrite(line.data(), 1, line.size(), stderr);
      if (level >= LogLevel::Warn) std::fflush(stderr);
    }

    if (cfg_.debugOutput || (IsDebuggerPresent() && level >= LogLevel::Debug)) {
      const std::wstring wline = widenUtf8(line);
      if (!wline.empty()) OutputDebugStringW(wline.c_str());
    }
  }

  void writeFmt(LogLevel level, const char* tag, const char* fmt, ...) {
    if (!shouldLog(level) || !fmt) return;
    char stackBuf[1024];
    va_list ap;
    va_start(ap, fmt);
    va_list apCopy;
    va_copy(apCopy, ap);
    const int n = std::vsnprintf(stackBuf, sizeof(stackBuf), fmt, ap);
    va_end(ap);
    if (n < 0) {
      va_end(apCopy);
      return;
    }
    if (static_cast<size_t>(n) < sizeof(stackBuf)) {
      va_end(apCopy);
      write(level, tag, std::string(stackBuf, static_cast<size_t>(n)));
      return;
    }
    std::string heapBuf(static_cast<size_t>(n) + 1, '\0');
    std::vsnprintf(heapBuf.data(), heapBuf.size(), fmt, apCopy);
    va_end(apCopy);
    heapBuf.resize(static_cast<size_t>(n));
    write(level, tag, heapBuf);
  }

 private:
  Logger() {
    const std::string envStderr = detail::getEnvUtf8(L"SNAP2EXCEL_LOG_STDERR");
    if (!envStderr.empty()) {
      const std::string low = detail::toLowerAscii(envStderr);
      if (low == "1" || low == "true" || low == "on") {
        cfg_.stderrLevel = LogLevel::Info;
      } else {
        cfg_.stderrLevel = detail::parseLogLevel(envStderr, LogLevel::Off);
      }
    }
    cfg_.fileLevel = LogLevel::Off;
    updateMinLevelLocked();
  }

  ~Logger() { closeFileLocked(); }

  Logger(const Logger&) = delete;
  Logger& operator=(const Logger&) = delete;

  bool shouldLogLocked(LogLevel level) const {
    const int lv = static_cast<int>(level);
    const int minF = initialized_ ? static_cast<int>(cfg_.fileLevel) : static_cast<int>(LogLevel::Off);
    const int minS = static_cast<int>(cfg_.stderrLevel);
    const int minD = (cfg_.debugOutput || IsDebuggerPresent()) ? static_cast<int>(LogLevel::Debug)
                                                               : static_cast<int>(LogLevel::Off);
    const int effective = std::min({minF, minS, minD});
    return lv >= effective && lv < static_cast<int>(LogLevel::Off);
  }

  void updateMinLevelLocked() {
    const int minF = initialized_ ? static_cast<int>(cfg_.fileLevel) : static_cast<int>(LogLevel::Off);
    const int minS = static_cast<int>(cfg_.stderrLevel);
    const int minD = cfg_.debugOutput ? static_cast<int>(LogLevel::Debug)
                                      : static_cast<int>(LogLevel::Off);
    minLevel_.store(std::min({minF, minS, minD}), std::memory_order_relaxed);
  }

  void closeFileLocked() {
    if (fileHandle_ != INVALID_HANDLE_VALUE) {
      CloseHandle(fileHandle_);
      fileHandle_ = INVALID_HANDLE_VALUE;
    }
    currentBytes_ = 0;
  }

  std::wstring buildDatedPathLocked(const std::string& dateStr, int part) const {
    std::string name = "snap2excel-" + cfg_.appName + "-" + dateStr;
    if (part > 0) name += "." + std::to_string(part);
    name += ".log";
    return logDirW_ + L"\\" + widenUtf8(name);
  }

  void pruneOldLogsLocked() const {
    if (explicitFile_ || cfg_.maxFiles <= 0 || logDirW_.empty()) return;
    const std::wstring pattern =
        logDirW_ + L"\\snap2excel-" + widenUtf8(cfg_.appName) + L"-*.log";
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;

    struct Entry {
      std::wstring name;
      FILETIME writeTime;
    };
    std::vector<Entry> files;
    do {
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
      files.push_back(Entry{fd.cFileName, fd.ftLastWriteTime});
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);

    if (static_cast<int>(files.size()) <= cfg_.maxFiles) return;
    std::sort(files.begin(), files.end(), [](const Entry& a, const Entry& b) {
      return CompareFileTime(&a.writeTime, &b.writeTime) < 0;
    });
    const size_t removeCount = files.size() - static_cast<size_t>(cfg_.maxFiles);
    for (size_t i = 0; i < removeCount; ++i) {
      const std::wstring full = logDirW_ + L"\\" + files[i].name;
      if (full != currentPathW_) DeleteFileW(full.c_str());
    }
  }

  void ensureFileLocked(const SYSTEMTIME& st) {
    if (cfg_.fileLevel >= LogLevel::Off) return;

    char dateBuf[16];
    std::snprintf(dateBuf, sizeof(dateBuf), "%04u%02u%02u",
                  static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth),
                  static_cast<unsigned>(st.wDay));
    const std::string dateStr(dateBuf);

    const bool dateChanged = !explicitFile_ && dateStr != currentDate_;
    const bool sizeExceeded =
        !explicitFile_ && cfg_.maxFileBytes > 0 && currentBytes_ >= cfg_.maxFileBytes;

    if (fileHandle_ != INVALID_HANDLE_VALUE && !dateChanged && !sizeExceeded) {
      return;
    }

    closeFileLocked();
    if (!logDirW_.empty()) detail::createDirsRecursiveW(logDirW_);

    if (explicitFile_) {
      openAppendLocked(currentPathW_);
      return;
    }

    if (dateChanged) {
      currentDate_ = dateStr;
      partIndex_ = 0;
    } else if (sizeExceeded) {
      ++partIndex_;
    }

    for (int attempt = 0; attempt < 100; ++attempt) {
      const std::wstring candidate = buildDatedPathLocked(currentDate_, partIndex_);
      WIN32_FILE_ATTRIBUTE_DATA fad{};
      if (cfg_.maxFileBytes > 0 &&
          GetFileAttributesExW(candidate.c_str(), GetFileExInfoStandard, &fad)) {
        const unsigned long long sz =
            (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) |
            static_cast<unsigned long long>(fad.nFileSizeLow);
        if (sz >= cfg_.maxFileBytes) {
          ++partIndex_;
          continue;
        }
      }
      currentPathW_ = candidate;
      openAppendLocked(currentPathW_);
      pruneOldLogsLocked();
      return;
    }
  }

  void openAppendLocked(const std::wstring& pathW) {
    HANDLE h = CreateFileW(pathW.c_str(), FILE_APPEND_DATA | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      fileHandle_ = INVALID_HANDLE_VALUE;
      currentBytes_ = 0;
      return;
    }
    LARGE_INTEGER sz{};
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0) {
      currentBytes_ = static_cast<size_t>(sz.QuadPart);
    } else {
      currentBytes_ = 0;
    }
    fileHandle_ = h;
  }

  mutable std::mutex mu_;
  LogConfig cfg_;
  std::atomic<int> minLevel_{static_cast<int>(LogLevel::Off)};
  bool initialized_ = false;
  bool explicitFile_ = false;
  std::wstring logDirW_;
  std::wstring currentPathW_;
  std::string currentDate_;
  int partIndex_ = 0;
  HANDLE fileHandle_ = INVALID_HANDLE_VALUE;
  size_t currentBytes_ = 0;
};

inline void initLogger(const LogConfig& cfg) { Logger::instance().init(cfg); }
inline void shutdownLogger() { Logger::instance().shutdown(); }

}  // namespace tr

#define TR_LOG_ENABLED(lvl) (::tr::Logger::instance().shouldLog(lvl))

#define TR_LOG_TRACE(tag, fmt, ...)                                         \
  do {                                                                      \
    if (TR_LOG_ENABLED(::tr::LogLevel::Trace)) {                            \
      ::tr::Logger::instance().writeFmt(::tr::LogLevel::Trace, tag, fmt,    \
                                        ##__VA_ARGS__);                     \
    }                                                                       \
  } while (0)

#define TR_LOG_DEBUG(tag, fmt, ...)                                         \
  do {                                                                      \
    if (TR_LOG_ENABLED(::tr::LogLevel::Debug)) {                            \
      ::tr::Logger::instance().writeFmt(::tr::LogLevel::Debug, tag, fmt,    \
                                        ##__VA_ARGS__);                     \
    }                                                                       \
  } while (0)

#define TR_LOG_INFO(tag, fmt, ...)                                          \
  do {                                                                      \
    if (TR_LOG_ENABLED(::tr::LogLevel::Info)) {                             \
      ::tr::Logger::instance().writeFmt(::tr::LogLevel::Info, tag, fmt,     \
                                        ##__VA_ARGS__);                     \
    }                                                                       \
  } while (0)

#define TR_LOG_WARN(tag, fmt, ...)                                          \
  do {                                                                      \
    if (TR_LOG_ENABLED(::tr::LogLevel::Warn)) {                             \
      ::tr::Logger::instance().writeFmt(::tr::LogLevel::Warn, tag, fmt,     \
                                        ##__VA_ARGS__);                     \
    }                                                                       \
  } while (0)

#define TR_LOG_ERROR(tag, fmt, ...)                                         \
  do {                                                                      \
    if (TR_LOG_ENABLED(::tr::LogLevel::Error)) {                            \
      ::tr::Logger::instance().writeFmt(::tr::LogLevel::Error, tag, fmt,    \
                                        ##__VA_ARGS__);                     \
    }                                                                       \
  } while (0)
