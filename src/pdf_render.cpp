#include "pdf_render.h"

#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "pdf_merge.h"
#include "pdfium_lock.h"
#include "win_path.h"

namespace tr {

namespace {

bool hasPdfEncryptMarker(const std::string& bytes) {
  return bytes.find("/Encrypt") != std::string::npos;
}

}  // namespace

struct PdfDoc::Impl {
  // Backing PDF bytes must stay alive for the entire lifetime of FPDF_DOCUMENT
  // created via FPDF_LoadMemDocument.
  std::string bytes;
  FPDF_DOCUMENT doc = nullptr;
  int pageCount = 0;
  bool passwordProtected = false;

  ~Impl() {
    if (doc) {
      std::lock_guard<std::mutex> lock(pdfiumMutex());
      FPDF_CloseDocument(doc);
      doc = nullptr;
    }
  }
};

PdfDoc::PdfDoc() = default;
PdfDoc::~PdfDoc() = default;
PdfDoc::PdfDoc(PdfDoc&&) noexcept = default;
PdfDoc& PdfDoc::operator=(PdfDoc&&) noexcept = default;

bool PdfDoc::isOpen() const { return impl_ && impl_->doc && impl_->pageCount > 0; }
int PdfDoc::pageCount() const { return impl_ ? impl_->pageCount : 0; }
bool PdfDoc::isPasswordProtected() const { return impl_ && impl_->passwordProtected; }

PdfDoc PdfDoc::open(const std::string& utf8Path, const std::string& password,
                    PdfOpenStatus* status, std::wstring* why,
                    const std::atomic<bool>* cancel) {
  auto fail = [&](PdfOpenStatus st, const std::wstring& msg) {
    if (status) *status = st;
    if (why) *why = msg;
    return PdfDoc();
  };

  if (cancel && cancel->load()) return fail(PdfOpenStatus::Error, L"已取消");

  auto impl = std::make_unique<Impl>();
  std::wstring ioWhy;
  if (!readFileBytes(utf8Path, impl->bytes, &ioWhy)) {
    return fail(PdfOpenStatus::Error, ioWhy.empty() ? L"无法读取文件" : ioWhy);
  }
  if (impl->bytes.empty()) return fail(PdfOpenStatus::Error, L"文件为空（0 字节）");
  if (!hasPdfMagic(impl->bytes)) return fail(PdfOpenStatus::Error, L"文件不是有效的 PDF 文档");
  if (cancel && cancel->load()) return fail(PdfOpenStatus::Error, L"已取消");

  const bool encryptedMarker = hasPdfEncryptMarker(impl->bytes);

  unsigned long errCode = 0;
  {
    std::lock_guard<std::mutex> lock(pdfiumMutex());
    ensurePdfiumInit();
    impl->doc = FPDF_LoadMemDocument(impl->bytes.data(), (int)impl->bytes.size(),
                                     password.empty() ? nullptr : password.c_str());
    if (!impl->doc) {
      errCode = FPDF_GetLastError();
    } else {
      impl->pageCount = FPDF_GetPageCount(impl->doc);
    }
  }

  if (!impl->doc) {
    if (errCode == FPDF_ERR_PASSWORD) {
      return fail(PdfOpenStatus::PasswordRequired,
                  password.empty() ? L"PDF 已加密，请输入打开密码" : L"PDF 密码错误");
    }
    if (errCode == FPDF_ERR_SECURITY) {
      return fail(PdfOpenStatus::Error, L"PDF 使用了不受支持的加密方式");
    }
    if (encryptedMarker && errCode == FPDF_ERR_FORMAT) {
      return fail(PdfOpenStatus::PasswordRequired,
                  password.empty() ? L"PDF 已加密，请输入打开密码" : L"PDF 密码错误");
    }
    return fail(PdfOpenStatus::Error, L"无法解析 PDF 文档（文件可能已损坏）");
  }

  if (impl->pageCount <= 0) {
    return fail(PdfOpenStatus::Error, L"PDF 不包含任何页面");
  }

  impl->passwordProtected = !password.empty() || encryptedMarker;

  PdfDoc result;
  result.impl_ = std::move(impl);
  if (status) *status = PdfOpenStatus::Ok;
  return result;
}

bool PdfDoc::renderPageBgr(int pageIndex, int dpi, int maxLongEdgePx, cv::Mat* outBgr,
                           std::wstring* why, const std::atomic<bool>* cancel) const {
  auto fail = [&](const std::wstring& msg) {
    if (why) *why = msg;
    if (outBgr) outBgr->release();
    return false;
  };
  if (!isOpen()) return fail(L"PDF 文档未打开");
  if (pageIndex < 0 || pageIndex >= impl_->pageCount) return fail(L"PDF 页码越界");
  if (!outBgr) return fail(L"输出缓冲区无效");
  if (cancel && cancel->load()) return fail(L"已取消");

  const int clampedDpi = std::clamp(dpi, 72, 400);
  const int clampedMaxEdge = std::clamp(maxLongEdgePx, 512, 6000);

  std::lock_guard<std::mutex> lock(pdfiumMutex());
  if (cancel && cancel->load()) return fail(L"已取消");

  FPDF_PAGE page = FPDF_LoadPage(impl_->doc, pageIndex);
  if (!page) {
    return fail(L"无法读取 PDF 第 " + std::to_wstring(pageIndex + 1) + L" 页");
  }

  struct PageGuard {
    FPDF_PAGE p;
    ~PageGuard() {
      if (p) FPDF_ClosePage(p);
    }
  } pageGuard{page};

  // PDFium page dimensions are in PDF points (1/72 inch).
  const double widthPt = (double)FPDF_GetPageWidthF(page);
  const double heightPt = (double)FPDF_GetPageHeightF(page);
  if (widthPt <= 0.0 || heightPt <= 0.0) {
    return fail(L"无法获取 PDF 页面尺寸");
  }

  const double scale = (double)clampedDpi / 72.0;
  double targetW = widthPt * scale;
  double targetH = heightPt * scale;
  const double longEdge = std::max(targetW, targetH);
  if (longEdge > (double)clampedMaxEdge) {
    const double shrink = (double)clampedMaxEdge / longEdge;
    targetW *= shrink;
    targetH *= shrink;
  }
  const int dstW = std::max(1, (int)std::lround(targetW));
  const int dstH = std::max(1, (int)std::lround(targetH));

  // Render annotations and print-quality content with standard grayscale anti-aliasing
  // (intentionally omitting FPDF_LCD_TEXT so RGB subpixel color fringes do not degrade OCR).
  const int renderFlags = FPDF_ANNOT | FPDF_PRINTING;

  cv::Mat bgr(dstH, dstW, CV_8UC3);
  const bool directAligned = (bgr.step % 4 == 0);

  FPDF_BITMAP bmp = nullptr;
  if (directAligned) {
    bmp = FPDFBitmap_CreateEx(dstW, dstH, FPDFBitmap_BGR, bgr.data, (int)bgr.step);
  } else {
    bmp = FPDFBitmap_CreateEx(dstW, dstH, FPDFBitmap_BGR, nullptr, 0);
  }
  if (!bmp) {
    return fail(L"PDF 第 " + std::to_wstring(pageIndex + 1) + L" 页渲染位图分配失败");
  }

  struct BitmapGuard {
    FPDF_BITMAP b;
    ~BitmapGuard() {
      if (b) FPDFBitmap_Destroy(b);
    }
  } bmpGuard{bmp};

  // Opaque white page background.
  FPDFBitmap_FillRect(bmp, 0, 0, dstW, dstH, 0xFFFFFFFFu);
  FPDF_RenderPageBitmap(bmp, page, 0, 0, dstW, dstH, 0, renderFlags);

  if (!directAligned) {
    const unsigned char* src = static_cast<const unsigned char*>(FPDFBitmap_GetBuffer(bmp));
    const int srcStride = FPDFBitmap_GetStride(bmp);
    if (!src || srcStride < dstW * 3) {
      return fail(L"无法读取 PDF 第 " + std::to_wstring(pageIndex + 1) + L" 页渲染像素");
    }
    const size_t rowBytes = (size_t)dstW * 3;
    for (int y = 0; y < dstH; ++y) {
      std::memcpy(bgr.ptr<unsigned char>(y), src + (size_t)y * (size_t)srcStride, rowBytes);
    }
  }

  if (cancel && cancel->load()) return fail(L"已取消");
  *outBgr = std::move(bgr);
  return true;
}

bool PdfDoc::renderPageToPngBytes(int pageIndex, int dpi, int maxLongEdgePx, std::string* outPng,
                                  std::wstring* why, const std::atomic<bool>* cancel) const {
  if (!outPng) {
    if (why) *why = L"输出缓冲区无效";
    return false;
  }
  outPng->clear();

  cv::Mat bgr;
  if (!renderPageBgr(pageIndex, dpi, maxLongEdgePx, &bgr, why, cancel)) return false;

  std::vector<uchar> encoded;
  if (!cv::imencode(".png", bgr, encoded) || encoded.empty()) {
    if (why) *why = L"PDF 页面 PNG 编码失败";
    return false;
  }
  outPng->assign(reinterpret_cast<const char*>(encoded.data()), encoded.size());
  return true;
}

}  // namespace tr
