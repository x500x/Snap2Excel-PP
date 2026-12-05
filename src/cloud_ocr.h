#pragma once
// Optional cloud OCR through the PaddleOCR AI Studio async job API.
// Only the ocrResults shape (PP-OCRv5 / PP-OCRv6) is supported: text lines + boxes.
#include <atomic>
#include <functional>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "pipeline.h"

namespace tr {

class CloudOcr {
 public:
  CloudOcr(std::string token, std::string model);

  // Returns text lines in the original image coordinate space. Throws Cancelled or
  // std::runtime_error. `progress` may be null.
  std::vector<OcrBox> run(const cv::Mat& bgr,
                          const std::function<void(int, const std::wstring&)>& progress,
                          const std::atomic<bool>* cancel) const;

 private:
  std::string token_;
  std::string model_;
};

}  // namespace tr
