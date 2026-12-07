#pragma once
// Optional Tencent Cloud table-recognition backend (v1 / v2 / v3).
//
// Unlike CloudOcr (PaddleOCR AI Studio), which only supplies text lines, Tencent's
// table APIs return the whole table as cells with row/col spans, so this backend
// produces a complete TableResult per detected table and bypasses the local
// structure / classification / cell-detection stages.
#include <atomic>
#include <functional>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "recognizer.h"

namespace tr {

struct TencentConfig {
  std::string version;  // "v1", "v2", "v3"
  std::string secretId;
  std::string secretKey;
  std::string region;   // optional, may be empty
};

class TencentOcr {
 public:
  explicit TencentOcr(TencentConfig cfg);

  // Returns one TableResult per detected table. Throws Cancelled or std::runtime_error.
  std::vector<TableResult> run(const cv::Mat& bgr,
                               const ProgressFn& progress,
                               const std::atomic<bool>* cancel) const;

 private:
  TencentConfig cfg_;
};

}  // namespace tr
