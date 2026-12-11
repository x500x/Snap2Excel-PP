#pragma once
// Optional per-stage timing for the recognition pipeline. Enabled on stderr when
// SNAP2EXCEL_PROFILE is set to a non-zero value, and also emitted to the logger at
// Debug level when debug logging is active.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>

#include "logger.h"

namespace tr {

inline bool profileEnabled() {
  static const bool on = [] {
    const char* v = std::getenv("SNAP2EXCEL_PROFILE");
    return v && *v && *v != '0';
  }();
  return on;
}

// Prints "<label> <ms> ms" to stderr when it leaves scope (if SNAP2EXCEL_PROFILE is set)
// and logs it at Debug level. The note (e.g. "boxes=12") is appended when set.
class StageTimer {
 public:
  explicit StageTimer(const char* label)
      : label_(label),
        profileOn_(profileEnabled()),
        logOn_(TR_LOG_ENABLED(LogLevel::Debug)) {
    if (profileOn_ || logOn_) start_ = std::chrono::steady_clock::now();
  }
  ~StageTimer() {
    if (!profileOn_ && !logOn_) return;
    const auto ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - start_)
                        .count();
    if (profileOn_) {
      std::fprintf(stderr, "[profile] %s %.1f ms%s%s\n", label_, ms,
                   note_.empty() ? "" : " ", note_.c_str());
    }
    if (logOn_) {
      TR_LOG_DEBUG("profile", "%s %.1f ms%s%s", label_, ms,
                   note_.empty() ? "" : " ", note_.c_str());
    }
  }
  StageTimer(const StageTimer&) = delete;
  StageTimer& operator=(const StageTimer&) = delete;
  void note(std::string n) { note_ = std::move(n); }

 private:
  const char* label_;
  bool profileOn_;
  bool logOn_;
  std::chrono::steady_clock::time_point start_;
  std::string note_;
};

}  // namespace tr
