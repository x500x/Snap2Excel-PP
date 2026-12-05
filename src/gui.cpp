// Win32 + Direct2D GUI for the table recognition tool.
//
// Layout (plan.md §8): a left config panel (model combo boxes) and a right column with an
// image preview on top, controls + progress in the middle, and a scrollable result grid.
// Recognition runs on a worker thread; results come back via PostMessage.
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <d2d1.h>
#include <d2d1helper.h>
#include <dwrite.h>
#include <shlobj.h>
#include <shellapi.h>
#include <wincodec.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "recognizer.h"
#include "xlsx.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

namespace {

constexpr UINT WM_APP_PROGRESS = WM_APP + 1;
constexpr UINT WM_APP_DONE = WM_APP + 2;
constexpr UINT WM_APP_ERROR = WM_APP + 3;
constexpr UINT WM_APP_MODELS_READY = WM_APP + 4;

const wchar_t kClassName[] = L"TableRecWindow";

// Model choices exposed in the combo boxes. The default combination is the verified one.
struct ModelChoice {
  const wchar_t* id;
  const wchar_t* dir;
};
const ModelChoice kStructure[] = {{L"SLANet_plus（推荐）", L"SLANet_plus"},
                                  {L"SLANet", L"SLANet"},
                                  {L"SLANeXt_wired", L"SLANeXt_wired"},
                                  {L"SLANeXt_wireless", L"SLANeXt_wireless"}};
const ModelChoice kDet[] = {{L"PP-OCRv6_medium_det（推荐）", L"PP-OCRv6_medium_det"},
                            {L"PP-OCRv6_small_det", L"PP-OCRv6_small_det"},
                            {L"PP-OCRv6_tiny_det", L"PP-OCRv6_tiny_det"},
                            {L"PP-OCRv5_server_det", L"PP-OCRv5_server_det"},
                            {L"PP-OCRv5_mobile_det", L"PP-OCRv5_mobile_det"}};
const ModelChoice kRec[] = {{L"PP-OCRv6_small_rec（推荐）", L"PP-OCRv6_small_rec"},
                            {L"PP-OCRv6_medium_rec", L"PP-OCRv6_medium_rec"},
                            {L"PP-OCRv6_tiny_rec", L"PP-OCRv6_tiny_rec"},
                            {L"PP-OCRv5_server_rec", L"PP-OCRv5_server_rec"},
                            {L"PP-OCRv5_mobile_rec", L"PP-OCRv5_mobile_rec"}};

// ---------------------------------------------------------------------------
// Direct2D helpers
// ---------------------------------------------------------------------------
template <typename T>
void safeRelease(T*& p) {
  if (p) {
    p->Release();
    p = nullptr;
  }
}

struct AppState {
  HWND hwnd = nullptr;
  float dpiScale = 1.0f;  // layout units are 96-DPI; multiply by this when painting

  // Direct2D
  ID2D1Factory* d2dFactory = nullptr;
  IDWriteFactory* dwriteFactory = nullptr;
  ID2D1HwndRenderTarget* rt = nullptr;
  IDWriteTextFormat* textFormat = nullptr;
  IDWriteTextFormat* headerFormat = nullptr;
  ID2D1SolidColorBrush* brush = nullptr;

  // Image preview
  IWICImagingFactory* wicFactory = nullptr;
  ID2D1Bitmap* previewBitmap = nullptr;
  std::wstring imagePath;
  bool dragging = false;

  // Result grid
  std::vector<std::vector<std::string>> grid;
  int scrollRow = 0;

  // Controls
  HWND btnOpen = nullptr, btnRun = nullptr, btnExport = nullptr, btnReset = nullptr;
  HWND cbStructure = nullptr, cbDet = nullptr, cbRec = nullptr;
  HFONT uiFont = nullptr;

  // Worker
  std::thread worker;
  std::atomic<bool> cancel{false};
  std::atomic<bool> busy{false};
  std::mutex modelMutex;
  std::unique_ptr<tr::Recognizer> recognizer;
  std::wstring modelsDir;
  std::wstring autoExportPath;  // non-empty: write here after a successful run, then exit
  int progressPct = 0;
  std::wstring progressStage;

  // Model choices currently selected
  int selStructure = 0, selDet = 0, selRec = 0;

  ~AppState() {
    if (worker.joinable()) {
      cancel = true;
      worker.join();
    }
    safeRelease(brush);
    safeRelease(headerFormat);
    safeRelease(textFormat);
    safeRelease(rt);
    safeRelease(dwriteFactory);
    safeRelease(d2dFactory);
    safeRelease(previewBitmap);
    safeRelease(wicFactory);
  }
};

AppState* g = nullptr;

// UTF-8 (from OCR) -> UTF-16 for DirectWrite.
std::wstring utf8ToWide(const std::string& s) {
  if (s.empty()) return L"";
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}

void createDeviceResources() {
  if (g->rt) return;
  RECT rc;
  GetClientRect(g->hwnd, &rc);
  D2D1_SIZE_U size = D2D1::SizeU(rc.right - rc.left, rc.bottom - rc.top);
  g->d2dFactory->CreateHwndRenderTarget(D2D1::RenderTargetProperties(),
                                        D2D1::HwndRenderTargetProperties(g->hwnd, size), &g->rt);
  g->rt->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::Black), &g->brush);
}

void discardDeviceResources() {
  safeRelease(g->brush);
  safeRelease(g->rt);
}

void loadPreview(const std::wstring& path) {
  safeRelease(g->previewBitmap);
  if (!g->wicFactory) {
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g->wicFactory));
  }
  IWICBitmapDecoder* decoder = nullptr;
  if (FAILED(g->wicFactory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                      WICDecodeMetadataCacheOnDemand, &decoder)))
    return;
  IWICBitmapFrameDecode* frame = nullptr;
  IWICFormatConverter* converter = nullptr;
  if (SUCCEEDED(decoder->GetFrame(0, &frame)) &&
      SUCCEEDED(g->wicFactory->CreateFormatConverter(&converter)) &&
      SUCCEEDED(converter->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                      nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
    createDeviceResources();
    g->rt->CreateBitmapFromWicBitmap(converter, nullptr, &g->previewBitmap);
  }
  safeRelease(converter);
  safeRelease(frame);
  safeRelease(decoder);
}

// Rounded-rect fill helper.
void fillRoundRect(ID2D1RenderTarget* rt, ID2D1Brush* brush, const D2D1_RECT_F& r, float radius) {
  D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, radius, radius);
  rt->FillRoundedRectangle(rr, brush);
}
void drawRoundRect(ID2D1RenderTarget* rt, ID2D1Brush* brush, const D2D1_RECT_F& r, float radius,
                   float width) {
  D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, radius, radius);
  rt->DrawRoundedRectangle(rr, brush, width);
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------
constexpr float kPanelW = 210.0f;
constexpr float kTopBarH = 0.0f;

void paint() {
  createDeviceResources();
  g->rt->BeginDraw();
  g->rt->SetTransform(D2D1::Matrix3x2F::Identity());
  g->rt->Clear(D2D1::ColorF(0xF3F3F3));

  RECT rc;
  GetClientRect(g->hwnd, &rc);
  // Work in 96-DPI logical units; the render target transform handles scaling.
  float scale = g->dpiScale;
  g->rt->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale));
  float W = (float)(rc.right - rc.left) / scale, H = (float)(rc.bottom - rc.top) / scale;
  float contentH = H;

  // Left panel background
  g->brush->SetColor(D2D1::ColorF(0xEAEAEA));
  g->rt->FillRectangle(D2D1::RectF(0, 0, kPanelW, contentH), g->brush);

  float x0 = kPanelW + 16.0f;
  float fullW = W - x0 - 16.0f;

  // Preview area (top half)
  float previewH = (contentH - 120.0f) * 0.5f;
  D2D1_RECT_F previewRect = D2D1::RectF(x0, 16.0f, x0 + fullW, 16.0f + previewH);
  g->brush->SetColor(D2D1::ColorF(0xFFFFFF));
  fillRoundRect(g->rt, g->brush, previewRect, 8.0f);
  g->brush->SetColor(g->dragging ? D2D1::ColorF(0x0078D4) : D2D1::ColorF(0xCCCCCC));
  drawRoundRect(g->rt, g->brush, previewRect, 8.0f, g->dragging ? 2.0f : 1.0f);

  if (g->previewBitmap) {
    D2D1_SIZE_F bmp = g->previewBitmap->GetSize();
    float availW = previewRect.right - previewRect.left - 16.0f;
    float availH = previewRect.bottom - previewRect.top - 16.0f;
    float scale = (bmp.width > 0 && bmp.height > 0)
                      ? std::min(availW / bmp.width, availH / bmp.height)
                      : 1.0f;
    float dw = bmp.width * scale, dh = bmp.height * scale;
    float dx = previewRect.left + (availW - dw) / 2.0f + 8.0f;
    float dy = previewRect.top + (availH - dh) / 2.0f + 8.0f;
    g->rt->DrawBitmap(g->previewBitmap, D2D1::RectF(dx, dy, dx + dw, dy + dh), 1.0f,
                      D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
  } else {
    g->brush->SetColor(D2D1::ColorF(0x999999));
    const wchar_t* hint = L"拖入图片，或点击「打开图片」";
    g->rt->DrawTextW(hint, (UINT32)wcslen(hint), g->textFormat,
                     D2D1::RectF(previewRect.left, previewRect.top + previewH / 2 - 12,
                                 previewRect.right, previewRect.bottom),
                     g->brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
  }

  // Progress bar
  float progY = previewRect.bottom + 12.0f;
  D2D1_RECT_F progBg = D2D1::RectF(x0, progY, x0 + fullW, progY + 8.0f);
  g->brush->SetColor(D2D1::ColorF(0xDDDDDD));
  fillRoundRect(g->rt, g->brush, progBg, 4.0f);
  if (g->progressPct > 0) {
    float fw = fullW * (g->progressPct / 100.0f);
    g->brush->SetColor(D2D1::ColorF(0x0078D4));
    fillRoundRect(g->rt, g->brush, D2D1::RectF(x0, progY, x0 + fw, progY + 8.0f), 4.0f);
  }
  if (!g->progressStage.empty()) {
    g->brush->SetColor(D2D1::ColorF(0x555555));
    g->rt->DrawTextW(g->progressStage.c_str(), (UINT32)g->progressStage.size(), g->textFormat,
                     D2D1::RectF(x0, progY + 12, x0 + fullW, progY + 36), g->brush);
  }

  // Result grid
  float gridTop = progY + 44.0f;
  D2D1_RECT_F gridRect = D2D1::RectF(x0, gridTop, x0 + fullW, contentH - 16.0f);
  g->brush->SetColor(D2D1::ColorF(0xFFFFFF));
  fillRoundRect(g->rt, g->brush, gridRect, 8.0f);
  g->brush->SetColor(D2D1::ColorF(0xCCCCCC));
  drawRoundRect(g->rt, g->brush, gridRect, 8.0f, 1.0f);

  if (g->grid.empty()) {
    g->brush->SetColor(D2D1::ColorF(0x999999));
    const wchar_t* hint = L"识别结果将显示在这里";
    g->rt->DrawTextW(hint, (UINT32)wcslen(hint), g->textFormat,
                     D2D1::RectF(gridRect.left + 16, gridTop + 16, gridRect.right, gridRect.bottom),
                     g->brush);
  } else {
    const float rowH = 24.0f;
    const float cellPad = 6.0f;
    int rows = (int)g->grid.size();
    int cols = rows ? (int)g->grid[0].size() : 0;
    float colW = cols ? (fullW - 2 * 8.0f) / cols : 100.0f;

    // Clip drawing to the grid rect.
    g->rt->PushAxisAlignedClip(D2D1::RectF(gridRect.left + 8, gridTop + 8, gridRect.right - 8,
                                           gridRect.bottom - 8),
                               D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    int visibleRows = (int)((gridRect.bottom - gridTop - 16) / rowH) + 1;
    for (int r = g->scrollRow; r < rows && r < g->scrollRow + visibleRows; ++r) {
      float y = gridTop + 8 + (r - g->scrollRow) * rowH;
      for (int c = 0; c < cols; ++c) {
        float cx = gridRect.left + 8 + c * colW;
        if (r == 0) {
          g->brush->SetColor(D2D1::ColorF(0xF0F0F0));
          g->rt->FillRectangle(D2D1::RectF(cx, y, cx + colW, y + rowH), g->brush);
        }
        g->brush->SetColor(D2D1::ColorF(0xEEEEEE));
        g->rt->DrawLine(D2D1::Point2F(cx, y + rowH), D2D1::Point2F(cx + colW, y + rowH), g->brush);
        g->rt->DrawLine(D2D1::Point2F(cx + colW, y), D2D1::Point2F(cx + colW, y + rowH), g->brush);

        std::wstring text = utf8ToWide(g->grid[r][c]);
        g->brush->SetColor(D2D1::ColorF(0x222222));
        g->rt->DrawTextW(text.c_str(), (UINT32)text.size(), g->textFormat,
                         D2D1::RectF(cx + cellPad, y + 4, cx + colW - cellPad, y + rowH), g->brush,
                         D2D1_DRAW_TEXT_OPTIONS_CLIP);
      }
    }
    g->rt->PopAxisAlignedClip();
  }

  HRESULT hr = g->rt->EndDraw();
  if (hr == D2DERR_RECREATE_TARGET) discardDeviceResources();
}

// ---------------------------------------------------------------------------
// Worker
// ---------------------------------------------------------------------------
std::string wideToUtf8(const std::wstring& w) {
  if (w.empty()) return "";
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
  return s;
}

void startRecognition() {
  if (g->busy || g->imagePath.empty()) return;

  // Model dirs come from the combo boxes; aux models are fixed.
  int sIdx = (int)SendMessageW(g->cbStructure, CB_GETCURSEL, 0, 0);
  int dIdx = (int)SendMessageW(g->cbDet, CB_GETCURSEL, 0, 0);
  int rIdx = (int)SendMessageW(g->cbRec, CB_GETCURSEL, 0, 0);
  if (sIdx < 0) sIdx = 0;
  if (dIdx < 0) dIdx = 0;
  if (rIdx < 0) rIdx = 0;

  std::string base8 = wideToUtf8(g->modelsDir);
  auto join = [&](const std::string& sub) { return base8 + "/" + sub; };

  tr::ModelDirs dirs;
  dirs.structure = join(wideToUtf8(kStructure[sIdx].dir));
  dirs.det = join(wideToUtf8(kDet[dIdx].dir));
  dirs.rec = join(wideToUtf8(kRec[rIdx].dir));
  dirs.tableCls = join("PP-LCNet_x1_0_table_cls");
  dirs.wiredCell = join("RT-DETR-L_wired_table_cell_det");
  dirs.wirelessCell = join("RT-DETR-L_wireless_table_cell_det");
  std::string image8 = wideToUtf8(g->imagePath);

  g->busy = true;
  g->cancel = false;
  g->progressPct = 0;
  g->progressStage = L"加载模型";
  EnableWindow(g->btnRun, FALSE);
  EnableWindow(g->btnOpen, FALSE);
  InvalidateRect(g->hwnd, nullptr, FALSE);

  if (g->worker.joinable()) g->worker.join();
  g->worker = std::thread([dirs, image8]() {
    try {
      // Models are reloaded per run so combo-box changes take effect. A missing model
      // directory surfaces as an error dialog.
      tr::Recognizer rec(dirs);
      tr::TableResult result = rec.run(
          image8,
          [](int pct, const std::wstring& stage) {
            // The stage string is heap-owned by the UI thread after delivery; the worker
            // must not touch AppState directly.
            auto* stageCopy = new std::wstring(stage);
            if (!PostMessage(g->hwnd, WM_APP_PROGRESS, (WPARAM)pct, (LPARAM)stageCopy))
              delete stageCopy;
          },
          &g->cancel);
      auto* payload = new tr::TableResult(std::move(result));
      PostMessage(g->hwnd, WM_APP_DONE, 0, (LPARAM)payload);
    } catch (tr::Cancelled&) {
      PostMessage(g->hwnd, WM_APP_PROGRESS, 0, 0);
    } catch (std::exception& e) {
      auto* msg = new std::string(e.what());
      PostMessage(g->hwnd, WM_APP_ERROR, 0, (LPARAM)msg);
    }
  });
}

void setBusy(bool busy) {
  g->busy = busy;
  EnableWindow(g->btnRun, !busy && !g->imagePath.empty());
  EnableWindow(g->btnOpen, !busy);
  EnableWindow(g->btnExport, !busy && !g->grid.empty());
}

// ---------------------------------------------------------------------------
// File dialogs
// ---------------------------------------------------------------------------
void openImageDialog() {
  wchar_t path[MAX_PATH] = L"";
  OPENFILENAMEW ofn = {};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = g->hwnd;
  ofn.lpstrFilter = L"图片 (*.png;*.jpg;*.jpeg;*.bmp)\0*.png;*.jpg;*.jpeg;*.bmp\0所有文件\0*.*\0";
  ofn.lpstrFile = path;
  ofn.nMaxFile = MAX_PATH;
  ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
  if (GetOpenFileNameW(&ofn)) {
    g->imagePath = path;
    loadPreview(path);
    g->grid.clear();
    g->scrollRow = 0;
    EnableWindow(g->btnRun, !g->busy);
    EnableWindow(g->btnExport, FALSE);
    InvalidateRect(g->hwnd, nullptr, FALSE);
  }
}

void exportDialog() {
  if (g->grid.empty()) return;
  wchar_t path[MAX_PATH] = L"table.xlsx";
  OPENFILENAMEW ofn = {};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = g->hwnd;
  ofn.lpstrFilter = L"Excel 工作簿 (*.xlsx)\0*.xlsx\0";
  ofn.lpstrFile = path;
  ofn.nMaxFile = MAX_PATH;
  ofn.lpstrDefExt = L"xlsx";
  ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
  if (!GetSaveFileNameW(&ofn)) return;

  int n = WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0, nullptr, nullptr);
  std::string path8(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, path, -1, path8.data(), n, nullptr, nullptr);
  if (!path8.empty() && path8.back() == '\0') path8.pop_back();
  try {
    tr::writeXlsx(path8, g->grid, "Sheet1");
    MessageBoxW(g->hwnd, L"已导出。", L"导出 XLSX", MB_OK | MB_ICONINFORMATION);
  } catch (std::exception& e) {
    MessageBoxW(g->hwnd, utf8ToWide(e.what()).c_str(), L"导出失败", MB_OK | MB_ICONERROR);
  }
}

// ---------------------------------------------------------------------------
// Window procedure
// ---------------------------------------------------------------------------
void createControls(HWND hwnd) {
  // Native controls are positioned in physical pixels, so scale the 96-DPI design units.
  const int s = (int)(g->dpiScale + 0.5f);
  auto S = [&](int v) { return v * s; };

  g->uiFont = CreateFontW(S(15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                          DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");

  auto makeLabel = [&](const wchar_t* text, int x, int y, int w, int h) {
    HWND hw = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE, S(x), S(y), S(w), S(h),
                              hwnd, nullptr, nullptr, nullptr);
    SendMessageW(hw, WM_SETFONT, (WPARAM)g->uiFont, TRUE);
    return hw;
  };
  auto makeCombo = [&](const ModelChoice* choices, int count, int x, int y, int w) {
    HWND cb = CreateWindowExW(0, L"COMBOBOX", nullptr,
                              WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL, S(x), S(y), S(w),
                              S(220), hwnd, nullptr, nullptr, nullptr);
    SendMessageW(cb, WM_SETFONT, (WPARAM)g->uiFont, TRUE);
    for (int i = 0; i < count; ++i) SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)choices[i].id);
    SendMessageW(cb, CB_SETCURSEL, 0, 0);
    return cb;
  };
  auto makeButton = [&](const wchar_t* text, int x, int y, int w, int h) {
    HWND b = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, S(x), S(y),
                             S(w), S(h), hwnd, nullptr, nullptr, nullptr);
    SendMessageW(b, WM_SETFONT, (WPARAM)g->uiFont, TRUE);
    return b;
  };

  int px = 16, py = 20;
  makeLabel(L"表格结构识别", px, py, 180, 20);
  g->cbStructure = makeCombo(kStructure, 4, px, py + 24, 178);
  py += 84;
  makeLabel(L"文本检测", px, py, 180, 20);
  g->cbDet = makeCombo(kDet, 5, px, py + 24, 178);
  py += 84;
  makeLabel(L"文本识别", px, py, 180, 20);
  g->cbRec = makeCombo(kRec, 5, px, py + 24, 178);
  py += 96;
  g->btnReset = makeButton(L"恢复最优方案", px, py, 178, 30);
  g->btnOpen = makeButton(L"打开图片", px, py + 42, 178, 30);
  g->btnRun = makeButton(L"开始识别", px, py + 84, 178, 36);
  g->btnExport = makeButton(L"导出 XLSX", px, py + 132, 178, 30);
  EnableWindow(g->btnRun, FALSE);
  EnableWindow(g->btnExport, FALSE);
}

LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_CREATE:
      g->hwnd = hwnd;
      DragAcceptFiles(hwnd, TRUE);
      createControls(hwnd);
      return 0;

    case WM_SIZE:
      if (g->rt) {
        RECT rc;
        GetClientRect(hwnd, &rc);
        g->rt->Resize(D2D1::SizeU(rc.right - rc.left, rc.bottom - rc.top));
      }
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;

    case WM_ERASEBKGND:
      return 1;

    case WM_PAINT: {
      PAINTSTRUCT ps;
      BeginPaint(hwnd, &ps);
      paint();
      EndPaint(hwnd, &ps);
      return 0;
    }

    case WM_COMMAND: {
      HWND ctl = (HWND)lParam;
      int code = HIWORD(wParam);
      if (ctl == g->btnOpen) {
        openImageDialog();
      } else if (ctl == g->btnRun) {
        startRecognition();
      } else if (ctl == g->btnExport) {
        exportDialog();
      } else if (ctl == g->btnReset) {
        SendMessageW(g->cbStructure, CB_SETCURSEL, 0, 0);
        SendMessageW(g->cbDet, CB_SETCURSEL, 0, 0);
        SendMessageW(g->cbRec, CB_SETCURSEL, 0, 0);
      } else if ((ctl == g->cbStructure || ctl == g->cbDet || ctl == g->cbRec) &&
                 code == CBN_SELCHANGE) {
        if (ctl == g->cbDet) {
          int sel = (int)SendMessageW(g->cbDet, CB_GETCURSEL, 0, 0);
          if (sel == 1)  // small_det
            MessageBoxW(hwnd, L"小字号文本可能漏检，建议使用 medium_det。", L"提示",
                        MB_OK | MB_ICONWARNING);
        }
      }
      return 0;
    }

    case WM_APP_PROGRESS: {
      auto* stage = (std::wstring*)lParam;
      g->progressPct = (int)wParam;
      if (stage) {
        g->progressStage = std::move(*stage);
        delete stage;
      }
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_APP_DONE: {
      auto* result = (tr::TableResult*)lParam;
      g->grid = std::move(result->grid);
      delete result;
      g->scrollRow = 0;
      g->progressPct = 100;
      g->progressStage = L"完成";
      if (g->worker.joinable()) g->worker.join();
      setBusy(false);
      InvalidateRect(hwnd, nullptr, FALSE);
      if (!g->autoExportPath.empty()) {
        try {
          tr::writeXlsx(wideToUtf8(g->autoExportPath), g->grid, "Sheet1");
          DestroyWindow(hwnd);
        } catch (std::exception& e) {
          MessageBoxW(hwnd, utf8ToWide(e.what()).c_str(), L"导出失败", MB_OK | MB_ICONERROR);
        }
      }
      return 0;
    }

    case WM_APP_ERROR: {
      auto* msg = (std::string*)lParam;
      std::wstring w = utf8ToWide(*msg);
      delete msg;
      g->progressPct = 0;
      g->progressStage.clear();
      if (g->worker.joinable()) g->worker.join();
      setBusy(false);
      InvalidateRect(hwnd, nullptr, FALSE);
      MessageBoxW(hwnd, w.c_str(), L"识别失败", MB_OK | MB_ICONERROR);
      return 0;
    }

    case WM_MOUSEWHEEL: {
      if (g->grid.empty()) break;
      int delta = GET_WHEEL_DELTA_WPARAM(wParam);
      int maxScroll = std::max(0, (int)g->grid.size() - 1);
      g->scrollRow -= (delta > 0 ? 1 : -1);
      if (g->scrollRow < 0) g->scrollRow = 0;
      if (g->scrollRow > maxScroll) g->scrollRow = maxScroll;
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_DROPFILES: {
      HDROP drop = (HDROP)wParam;
      wchar_t path[MAX_PATH] = L"";
      if (DragQueryFileW(drop, 0, path, MAX_PATH)) {
        g->imagePath = path;
        loadPreview(path);
        g->grid.clear();
        g->scrollRow = 0;
        EnableWindow(g->btnRun, !g->busy);
        EnableWindow(g->btnExport, FALSE);
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      DragFinish(drop);
      return 0;
    }

    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// Returns the value following `flag` in the raw command line, or "" when absent.
// `lpCmdLine` is passed to wWinMain (no program name).
std::wstring argValue(const wchar_t* cmdLine, const wchar_t* flag) {
  std::wstring line = cmdLine ? cmdLine : L"";
  size_t pos = line.find(flag);
  if (pos == std::wstring::npos) return L"";
  size_t start = pos + wcslen(flag);
  while (start < line.size() && line[start] == L' ') ++start;
  if (start >= line.size()) return L"";
  if (line[start] == L'"') {
    size_t end = line.find(L'"', start + 1);
    if (end == std::wstring::npos) return L"";
    return line.substr(start + 1, end - start - 1);
  }
  size_t end = line.find(L' ', start);
  return line.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
}

// Locate the models directory: next to the exe (./models) or a --models argument.
std::wstring findModelsDir(const wchar_t* cmdLine) {
  std::wstring val = argValue(cmdLine, L"--models");
  if (!val.empty()) return val;
  wchar_t exe[MAX_PATH] = L"";
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::wstring dir = exe;
  size_t slash = dir.find_last_of(L"\\/");
  if (slash != std::wstring::npos) dir = dir.substr(0, slash);
  return dir + L"\\models";
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR lpCmdLine, int nCmdShow) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  InitCommonControls();

  g = new AppState();
  g->modelsDir = findModelsDir(lpCmdLine);
  g->dpiScale = (float)GetDpiForSystem() / 96.0f;

  D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g->d2dFactory);
  DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                      reinterpret_cast<IUnknown**>(&g->dwriteFactory));
  g->dwriteFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                     DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 15.0f,
                                     L"zh-CN", &g->textFormat);
  if (g->textFormat) {
    g->textFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    g->textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }

  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = wndProc;
  wc.hInstance = hInstance;
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  wc.hbrBackground = nullptr;
  wc.lpszClassName = kClassName;
  RegisterClassExW(&wc);

  HWND hwnd = CreateWindowExW(0, kClassName, L"表格识别工具", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                              CW_USEDEFAULT, 1100, 760, nullptr, nullptr, hInstance, nullptr);
  ShowWindow(hwnd, nCmdShow);

  // Optional: preload an image and start recognition (useful for scripting/smoke tests).
  std::wstring imageArg = argValue(lpCmdLine, L"--image");
  if (!imageArg.empty()) {
    g->imagePath = imageArg;
    loadPreview(imageArg);
    EnableWindow(g->btnRun, TRUE);
    InvalidateRect(hwnd, nullptr, FALSE);
    g->autoExportPath = argValue(lpCmdLine, L"--export");
    if (argValue(lpCmdLine, L"--run") == L"1") startRecognition();
  }

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0)) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  if (g->worker.joinable()) g->worker.join();
  delete g;
  g = nullptr;
  CoUninitialize();
  return 0;
}
