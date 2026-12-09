#pragma once
// Native PDF loader and high-DPI page rasterizer built on the vendored PDFium library.
//
// Uses PDFium (third_party/pdfium, shipped as pdfium.dll) for both loading and rasterizing,
// so recognition never touches Windows.Data.Pdf's Direct3D renderer. That matters on some
// Intel iGPU drivers, where Windows.Data.Pdf's D3D device teardown spins forever during
// process exit (the GUI would hang after close). Supports electronic/vector PDFs (online
// banking app exports) and scanned/image PDFs (offline self-service terminal printouts),
// including password-protected statements.
namespace cv {
class Mat;
}

#include <atomic>
#include <memory>
#include <mutex>
#include <string>

namespace tr {

// Process-wide mutex serializing PDFium calls across preview and recognition threads.
std::mutex& pdfiumMutex();

enum class PdfOpenStatus {
  Ok = 0,
  PasswordRequired = 1,  // PDF is encrypted and password is missing or wrong
  Error = 2,             // IO error, corrupt PDF, or unsupported OS/runtime
};

class PdfDoc {
 public:
  PdfDoc();
  ~PdfDoc();
  PdfDoc(PdfDoc&&) noexcept;
  PdfDoc& operator=(PdfDoc&&) noexcept;
  PdfDoc(const PdfDoc&) = delete;
  PdfDoc& operator=(const PdfDoc&) = delete;

  // Opens a PDF from a UTF-8 file path. `password` may be empty for unencrypted PDFs.
  // On failure returns an invalid PdfDoc, sets `*status`, and populates `*why` with a
  // concise Chinese reason.
  static PdfDoc open(const std::string& utf8Path, const std::string& password,
                     PdfOpenStatus* status, std::wstring* why,
                     const std::atomic<bool>* cancel = nullptr);

  bool isOpen() const;
  int pageCount() const;
  bool isPasswordProtected() const;

  // Renders 0-based `pageIndex` at `dpi` (clamped so the longer edge does not exceed
  // `maxLongEdgePx`) into PNG-encoded bytes on an opaque white background.
  bool renderPageToPngBytes(int pageIndex, int dpi, int maxLongEdgePx, std::string* outPng,
                            std::wstring* why,
                            const std::atomic<bool>* cancel = nullptr) const;

  // Renders 0-based `pageIndex` directly to a 3-channel BGR cv::Mat for recognition.
  bool renderPageBgr(int pageIndex, int dpi, int maxLongEdgePx, cv::Mat* outBgr,
                     std::wstring* why,
                     const std::atomic<bool>* cancel = nullptr) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace tr
