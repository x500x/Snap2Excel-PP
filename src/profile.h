#pragma once
// Optional per-stage timing for the recognition pipeline. Enabled only when the
// environment variable SNAP2EXCEL_PROFILE is set to a non-zero value, so normal runs
// print nothing and behave exactly as before.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>

namespace tr {

inline bool profileEnabled() {
  static const bool on = [] {
    const char* v = std::getenv("SNAP2EXCEL_PROFILE");
    return v && *v && *v != '0';
  }();
  return on;
}

// Prints "<label> <ms> ms" to stderr when it leaves scope. The note (e.g. "boxes=12")
// is appended when set.
class StageTimer {
 public:
  explicit StageTimer(const char* label) : label_(label), enabled_(profileEnabled()) {
    if (enabled_) start_ = std::chrono::steady_clock::now();
  }
  ~StageTimer() {
    if (!enabled_) return;
    const auto ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - start_)
                        .count();
    std::fprintf(stderr, "[profile] %s %.1f ms%s%s\n", label_, ms,
                 note_.empty() ? "" : " ", note_.c_str());
  }
  StageTimer(const StageTimer&) = delete;
  StageTimer& operator=(const StageTimer&) = delete;
  void note(std::string n) { note_ = std::move(n); }

 private:
  const char* label_;
  bool enabled_;
  std::chrono::steady_clock::time_point start_;
  std::string note_;
};

}  // namespace tr
