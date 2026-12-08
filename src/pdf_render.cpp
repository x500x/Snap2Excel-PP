#include "pdf_render.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#pragma warning(push, 0)
#include <asyncinfo.h>
#include <roapi.h>
#include <shcore.h>
#include <wincodec.h>
#include <windows.data.pdf.h>
#include <windows.foundation.h>
#include <windows.storage.streams.h>
#include <winstring.h>
#pragma warning(pop)

#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "pdf_merge.h"
#include "win_path.h"

namespace tr {

namespace {

// Initializes WinRT on the calling thread. RPC_E_CHANGED_MODE means the thread is already
// an STA (e.g. the GUI main thread after OleInitialize); Windows.Data.Pdf works from both,
// and in that case we must not uninitialize WinRT.
struct RoScope {
  HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
  ~RoScope() {
    if (SUCCEEDED(hr)) RoUninitialize();
  }
};

template <class T>
struct ComPtr {
  T* p = nullptr;
  ComPtr() = default;
  ~ComPtr() { reset(); }
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;
  ComPtr(ComPtr&& o) noexcept : p(o.p) { o.p = nullptr; }
  ComPtr& operator=(ComPtr&& o) noexcept {
    if (this != &o) {
      reset();
      p = o.p;
      o.p = nullptr;
    }
    return *this;
  }
  T** operator&() { return &p; }
  T* operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
  void reset() {
    if (p) {
      p->Release();
      p = nullptr;
    }
  }
};

class HStringRef {
 public:
  HStringRef(const wchar_t* str, size_t len) {
    WindowsCreateStringReference(str, (UINT32)len, &header_, &hstr_);
  }
  explicit HStringRef(const std::wstring& s) : HStringRef(s.c_str(), s.size()) {}
  HSTRING get() const { return hstr_; }

 private:
  HSTRING_HEADER header_{};
  HSTRING hstr_ = nullptr;
};

// Agile completion handler for WinRT IAsyncOperation<T> / IAsyncAction. Implementing
// IAgileObject ensures WinRT invokes Invoke() directly on the worker thread instead of
// marshaling back to an STA UI thread (which would deadlock WaitForSingleObject).
template <class HandlerIface, class AsyncIface>
class AgileAsyncHandler final : public HandlerIface {
 public:
  explicit AgileAsyncHandler(HANDLE ev) : ev_(ev) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == IID_IUnknown || riid == __uuidof(HandlerIface) || riid == IID_IAgileObject) {
      *ppv = static_cast<HandlerIface*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }

  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG r = --ref_;
    if (r == 0) delete this;
    return r;
  }

  HRESULT STDMETHODCALLTYPE Invoke(AsyncIface*, ABI::Windows::Foundation::AsyncStatus status) override {
    status_.store(status);
    SetEvent(ev_);
    return S_OK;
  }

  ABI::Windows::Foundation::AsyncStatus status() const { return status_.load(); }

 private:
  ~AgileAsyncHandler() = default;
  std::atomic<ULONG> ref_{1};
  HANDLE ev_ = nullptr;
  std::atomic<AsyncStatus> status_{ABI::Windows::Foundation::AsyncStatus::Started};
};

// Waits for a WinRT async operation/action while polling `cancel` every 50 ms.
template <class HandlerIface, class AsyncIface>
HRESULT waitWinRtAsync(AsyncIface* op, const std::atomic<bool>* cancel, ABI::Windows::Foundation::AsyncStatus* outStatus,
                       bool* outCancelled) {
  if (outCancelled) *outCancelled = false;
  if (!op) return E_POINTER;

  HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!ev) return HRESULT_FROM_WIN32(GetLastError());

  auto* handler = new AgileAsyncHandler<HandlerIface, AsyncIface>(ev);
  HRESULT hr = op->put_Completed(handler);
  if (FAILED(hr)) {
    handler->Release();
    CloseHandle(ev);
    return hr;
  }

  bool cancelled = false;
  while (true) {
    const DWORD waitMs = cancel ? 50u : INFINITE;
    const DWORD wr = WaitForSingleObject(ev, waitMs);
    if (wr == WAIT_OBJECT_0) break;
    if (wr == WAIT_TIMEOUT && cancel && cancel->load()) {
      ComPtr<::IAsyncInfo> info;
      if (SUCCEEDED(op->QueryInterface(IID_PPV_ARGS(&info)))) info->Cancel();
      cancelled = true;
      WaitForSingleObject(ev, 2000);
      break;
    }
    if (wr != WAIT_TIMEOUT) {
      hr = HRESULT_FROM_WIN32(GetLastError());
      break;
    }
  }

  const ABI::Windows::Foundation::AsyncStatus st = handler->status();
  handler->Release();
  CloseHandle(ev);

  if (outStatus) *outStatus = st;
  if (outCancelled) *outCancelled = cancelled;
  if (FAILED(hr)) return hr;
  if (cancelled || st == ABI::Windows::Foundation::AsyncStatus::Canceled) return E_ABORT;

  if (st == ABI::Windows::Foundation::AsyncStatus::Error) {
    ComPtr<::IAsyncInfo> info;
    HRESULT errCode = E_FAIL;
    if (SUCCEEDED(op->QueryInterface(IID_PPV_ARGS(&info)))) info->get_ErrorCode(&errCode);
    return FAILED(errCode) ? errCode : E_FAIL;
  }
  return S_OK;
}

// Heuristic check for a PDF /Encrypt dictionary entry so we can reliably report
// PasswordRequired across all Windows 10/11 builds when LoadFromStreamAsync rejects an
// encrypted statement.
bool hasPdfEncryptMarker(const std::string& bytes) {
  return bytes.find("/Encrypt") != std::string::npos;
}

bool isPasswordErrorHr(HRESULT hr, bool encryptedPdf) {
  if (hr == HRESULT_FROM_WIN32(ERROR_WRONG_PASSWORD) ||
      hr == HRESULT_FROM_WIN32(ERROR_INVALID_PASSWORD)) {
    return true;
  }
  if (encryptedPdf && (hr == E_INVALIDARG || hr == E_ACCESSDENIED)) return true;
  return false;
}

bool createRandomAccessStreamFromBytes(
    const std::string& bytes,
    ComPtr<ABI::Windows::Storage::Streams::IRandomAccessStream>* outStream) {
  HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
  if (!hMem) return false;
  void* dst = GlobalLock(hMem);
  if (!dst) {
    GlobalFree(hMem);
    return false;
  }
  if (!bytes.empty()) std::memcpy(dst, bytes.data(), bytes.size());
  GlobalUnlock(hMem);

  ComPtr<IStream> comStream;
  if (FAILED(CreateStreamOnHGlobal(hMem, TRUE, &comStream))) {
    GlobalFree(hMem);
    return false;
  }
  return SUCCEEDED(CreateRandomAccessStreamOverStream(comStream.p, BSOS_DEFAULT,
                                                      IID_PPV_ARGS(&(*outStream))));
}

bool readRandomAccessStreamBytes(ABI::Windows::Storage::Streams::IRandomAccessStream* ras,
                                 std::string* out) {
  if (!ras || !out) return false;
  out->clear();
  if (FAILED(ras->Seek(0))) return false;
  ComPtr<IStream> comStream;
  if (FAILED(CreateStreamOverRandomAccessStream(ras, IID_PPV_ARGS(&comStream)))) return false;

  char buf[65536];
  while (true) {
    ULONG got = 0;
    const HRESULT hr = comStream->Read(buf, (ULONG)sizeof(buf), &got);
    if (FAILED(hr)) return false;
    if (got == 0) break;
    out->append(buf, got);
  }
  return !out->empty();
}

}  // namespace

struct PdfDoc::Impl {
  RoScope ro;
  // Keep the backing stream alive for the lifetime of the PdfDocument.
  ComPtr<ABI::Windows::Storage::Streams::IRandomAccessStream> sourceStream;
  ComPtr<ABI::Windows::Data::Pdf::IPdfDocument> doc;
  int pageCount = 0;
  bool passwordProtected = false;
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

  std::string bytes;
  std::wstring ioWhy;
  if (!readFileBytes(utf8Path, bytes, &ioWhy)) {
    return fail(PdfOpenStatus::Error, ioWhy.empty() ? L"无法读取文件" : ioWhy);
  }
  if (bytes.empty()) return fail(PdfOpenStatus::Error, L"文件为空（0 字节）");
  if (!hasPdfMagic(bytes)) return fail(PdfOpenStatus::Error, L"文件不是有效的 PDF 文档");

  const bool encryptedMarker = hasPdfEncryptMarker(bytes);

  auto impl = std::make_unique<Impl>();
  if (FAILED(impl->ro.hr) && impl->ro.hr != RPC_E_CHANGED_MODE) {
    return fail(PdfOpenStatus::Error, L"Windows PDF 运行时初始化失败");
  }
  if (!createRandomAccessStreamFromBytes(bytes, std::addressof(impl->sourceStream))) {
    return fail(PdfOpenStatus::Error, L"无法创建 PDF 内存流");
  }

  using PdfDocStatics = ABI::Windows::Data::Pdf::IPdfDocumentStatics;
  using PdfLoadOp = __FIAsyncOperation_1_Windows__CData__CPdf__CPdfDocument;
  using PdfLoadHandler = __FIAsyncOperationCompletedHandler_1_Windows__CData__CPdf__CPdfDocument;

  const HStringRef className(RuntimeClass_Windows_Data_Pdf_PdfDocument,
                             std::wcslen(RuntimeClass_Windows_Data_Pdf_PdfDocument));
  ComPtr<PdfDocStatics> statics;
  HRESULT hr = RoGetActivationFactory(className.get(), IID_PPV_ARGS(&statics));
  if (FAILED(hr) || !statics) {
    return fail(PdfOpenStatus::Error, L"当前系统不支持 Windows 内置 PDF 组件（需 Windows 10/11）");
  }

  ComPtr<PdfLoadOp> loadOp;
  if (password.empty()) {
    hr = statics->LoadFromStreamAsync(impl->sourceStream.p, &loadOp);
  } else {
    const std::wstring wPwd = widenUtf8(password);
    const HStringRef pwdRef(wPwd);
    hr = statics->LoadFromStreamWithPasswordAsync(impl->sourceStream.p, pwdRef.get(), &loadOp);
  }
  if (FAILED(hr) || !loadOp) {
    if (isPasswordErrorHr(hr, encryptedMarker)) {
      return fail(PdfOpenStatus::PasswordRequired,
                  password.empty() ? L"PDF 已加密，请输入打开密码" : L"PDF 密码错误");
    }
    return fail(PdfOpenStatus::Error, L"无法解析 PDF 文档（文件可能已损坏）");
  }

  ABI::Windows::Foundation::AsyncStatus asyncSt = ABI::Windows::Foundation::AsyncStatus::Started;
  bool cancelled = false;
  hr = waitWinRtAsync<PdfLoadHandler, PdfLoadOp>(loadOp.p, cancel, &asyncSt, &cancelled);
  if (cancelled) return fail(PdfOpenStatus::Error, L"已取消");
  if (FAILED(hr)) {
    if (isPasswordErrorHr(hr, encryptedMarker)) {
      return fail(PdfOpenStatus::PasswordRequired,
                  password.empty() ? L"PDF 已加密，请输入打开密码" : L"PDF 密码错误");
    }
    return fail(PdfOpenStatus::Error, L"PDF 打开失败（文件可能已损坏或使用了不受支持的加密方式）");
  }

  hr = loadOp->GetResults(&impl->doc);
  if (FAILED(hr) || !impl->doc) {
    if (isPasswordErrorHr(hr, encryptedMarker)) {
      return fail(PdfOpenStatus::PasswordRequired,
                  password.empty() ? L"PDF 已加密，请输入打开密码" : L"PDF 密码错误");
    }
    return fail(PdfOpenStatus::Error, L"无法获取 PDF 文档对象");
  }

  UINT32 count = 0;
  if (FAILED(impl->doc->get_PageCount(&count)) || count == 0) {
    return fail(PdfOpenStatus::Error, L"PDF 不包含任何页面");
  }
  boolean isProtected = FALSE;
  if (SUCCEEDED(impl->doc->get_IsPasswordProtected(&isProtected))) {
    impl->passwordProtected = (isProtected != FALSE);
  }
  impl->pageCount = (int)count;

  PdfDoc result;
  result.impl_ = std::move(impl);
  if (status) *status = PdfOpenStatus::Ok;
  return result;
}

bool PdfDoc::renderPageToPngBytes(int pageIndex, int dpi, int maxLongEdgePx, std::string* outPng,
                                  std::wstring* why, const std::atomic<bool>* cancel) const {
  auto fail = [&](const std::wstring& msg) {
    if (why) *why = msg;
    if (outPng) outPng->clear();
    return false;
  };
  if (!isOpen()) return fail(L"PDF 文档未打开");
  if (pageIndex < 0 || pageIndex >= impl_->pageCount) return fail(L"PDF 页码越界");
  if (!outPng) return fail(L"输出缓冲区无效");
  if (cancel && cancel->load()) return fail(L"已取消");

  const int clampedDpi = std::clamp(dpi, 72, 400);
  const int clampedMaxEdge = std::clamp(maxLongEdgePx, 512, 6000);

  ComPtr<ABI::Windows::Data::Pdf::IPdfPage> page;
  if (FAILED(impl_->doc->GetPage((UINT32)pageIndex, &page)) || !page) {
    return fail(L"无法读取 PDF 第 " + std::to_wstring(pageIndex + 1) + L" 页");
  }

  // Ensure IClosable::Close() is called on exit to release page D2D resources promptly.
  struct PageCloser {
    ABI::Windows::Data::Pdf::IPdfPage* p;
    ~PageCloser() {
      if (!p) return;
      ComPtr<ABI::Windows::Foundation::IClosable> closable;
      if (SUCCEEDED(p->QueryInterface(IID_PPV_ARGS(&closable)))) closable->Close();
    }
  } closer{page.p};

  ABI::Windows::Foundation::Size dipSize{};
  if (FAILED(page->get_Size(&dipSize)) || dipSize.Width <= 0.0f || dipSize.Height <= 0.0f) {
    return fail(L"无法获取 PDF 页面尺寸");
  }

  // Windows.Data.Pdf reports page size in DIPs (1/96 inch).
  double scale = (double)clampedDpi / 96.0;
  double targetW = dipSize.Width * scale;
  double targetH = dipSize.Height * scale;
  const double longEdge = std::max(targetW, targetH);
  if (longEdge > (double)clampedMaxEdge) {
    const double shrink = (double)clampedMaxEdge / longEdge;
    targetW *= shrink;
    targetH *= shrink;
  }
  const UINT32 dstW = (UINT32)std::max(1.0, (double)std::lround(targetW));
  const UINT32 dstH = (UINT32)std::max(1.0, (double)std::lround(targetH));

  // Activate PdfPageRenderOptions.
  const HStringRef optsClass(RuntimeClass_Windows_Data_Pdf_PdfPageRenderOptions,
                             std::wcslen(RuntimeClass_Windows_Data_Pdf_PdfPageRenderOptions));
  ComPtr<IInspectable> optsInsp;
  ComPtr<ABI::Windows::Data::Pdf::IPdfPageRenderOptions> opts;
  if (FAILED(RoActivateInstance(optsClass.get(), &optsInsp)) || !optsInsp ||
      FAILED(optsInsp->QueryInterface(IID_PPV_ARGS(&opts))) || !opts) {
    return fail(L"无法创建 PDF 渲染参数");
  }

  ABI::Windows::UI::Color white{255, 255, 255, 255};
  opts->put_DestinationWidth(dstW);
  opts->put_DestinationHeight(dstH);
  opts->put_BackgroundColor(white);
  opts->put_IsIgnoringHighContrast(TRUE);
  // Note: do NOT call put_BitmapEncoderId() here. Windows.Data.Pdf already encodes the
  // rendered stream as PNG by default; overriding it with GUID_ContainerFormatPng makes
  // RenderWithOptionsToStreamAsync fail with E_FAIL (0x80004005) on current Windows 11.

  // Activate InMemoryRandomAccessStream for the rendered PNG bytes.
  const HStringRef memClass(
      RuntimeClass_Windows_Storage_Streams_InMemoryRandomAccessStream,
      std::wcslen(RuntimeClass_Windows_Storage_Streams_InMemoryRandomAccessStream));
  ComPtr<IInspectable> memInsp;
  ComPtr<ABI::Windows::Storage::Streams::IRandomAccessStream> memStream;
  if (FAILED(RoActivateInstance(memClass.get(), &memInsp)) || !memInsp ||
      FAILED(memInsp->QueryInterface(IID_PPV_ARGS(&memStream))) || !memStream) {
    return fail(L"无法创建 PDF 输出内存流");
  }

  using IAsyncAction = ABI::Windows::Foundation::IAsyncAction;
  using IAsyncActionHandler = ABI::Windows::Foundation::IAsyncActionCompletedHandler;

  ComPtr<IAsyncAction> renderOp;
  HRESULT hr = page->RenderWithOptionsToStreamAsync(memStream.p, opts.p, &renderOp);
  if (FAILED(hr) || !renderOp) {
    return fail(L"PDF 第 " + std::to_wstring(pageIndex + 1) + L" 页渲染启动失败（HRESULT " +
                std::to_wstring((unsigned long)hr) + L"）");
  }

  ABI::Windows::Foundation::AsyncStatus asyncSt = ABI::Windows::Foundation::AsyncStatus::Started;
  bool cancelled = false;
  hr = waitWinRtAsync<IAsyncActionHandler, IAsyncAction>(renderOp.p, cancel, &asyncSt, &cancelled);
  if (cancelled) return fail(L"已取消");
  if (FAILED(hr)) {
    return fail(L"PDF 第 " + std::to_wstring(pageIndex + 1) + L" 页渲染失败（HRESULT " +
                std::to_wstring((unsigned long)hr) + L"）");
  }

  if (!readRandomAccessStreamBytes(memStream.p, outPng)) {
    return fail(L"无法读取 PDF 第 " + std::to_wstring(pageIndex + 1) + L" 页渲染结果");
  }
  return true;
}

bool PdfDoc::renderPageBgr(int pageIndex, int dpi, int maxLongEdgePx, cv::Mat* outBgr,
                           std::wstring* why, const std::atomic<bool>* cancel) const {
  if (!outBgr) return false;
  outBgr->release();
  std::string pngBytes;
  if (!renderPageToPngBytes(pageIndex, dpi, maxLongEdgePx, &pngBytes, why, cancel)) return false;

  cv::Mat encoded(1, (int)pngBytes.size(), CV_8U, pngBytes.data());
  cv::Mat bgr = cv::imdecode(encoded, cv::IMREAD_COLOR);
  if (bgr.empty()) {
    if (why) *why = L"PDF 页面图像解码失败";
    return false;
  }
  *outBgr = std::move(bgr);
  return true;
}

}  // namespace tr
