// Fluent-style Win32 + Direct2D GUI for the table recognition tool.
//
// Implements plan.md §8.2: Mica backdrop via DirectComposition (with an opaque fallback),
// custom caption bar with system-style buttons, owner-drawn rounded buttons and combo
// boxes with hover/pressed states, an animated progress ring, a D2D-drawn scrollable
// result grid, drag & drop, per-monitor DPI, and light/dark themes.
#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <d2d1_1.h>
#include <dcomp.h>
#include <d3d11.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <shobjidl_core.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "recognizer.h"
#include "xlsx.h"

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

namespace {

constexpr UINT WM_APP_PROGRESS = WM_APP + 1;
constexpr UINT WM_APP_DONE = WM_APP + 2;
constexpr UINT WM_APP_ERROR = WM_APP + 3;

const wchar_t kClassName[] = L"TableRecWindow";

// DWM attributes that are not in older SDK headers.
constexpr DWORD kDwmBackdropType = 38;   // DWMWA_SYSTEMBACKDROP_TYPE
constexpr DWORD kDwmCornerPref = 33;     // DWMWA_WINDOW_CORNER_PREFERENCE
constexpr DWORD kDwmDarkMode = 20;       // DWMWA_USE_IMMERSIVE_DARK_MODE
constexpr int kBackdropMica = 2;         // DWMSBT_MAINWINDOW
constexpr int kBackdropAcrylic = 3;      // DWMSBT_TRANSIENTWINDOW
constexpr int kCornerRound = 2;          // DWMWCP_ROUND

// ---------------------------------------------------------------------------
// Theme
// ---------------------------------------------------------------------------
struct Theme {
  D2D1_COLOR_F windowFill;   // translucent panel over the backdrop
  D2D1_COLOR_F panelFill;
  D2D1_COLOR_F cardFill;
  D2D1_COLOR_F cardStroke;
  D2D1_COLOR_F text;
  D2D1_COLOR_F textMuted;
  D2D1_COLOR_F accent;
  D2D1_COLOR_F accentHover;
  D2D1_COLOR_F controlFill;
  D2D1_COLOR_F controlHover;
  D2D1_COLOR_F controlPressed;
  D2D1_COLOR_F controlStroke;
  D2D1_COLOR_F disabledText;
  D2D1_COLOR_F headerRow;
  D2D1_COLOR_F gridLine;
  D2D1_COLOR_F hoverClose;  // caption close button hover (red)
};

D2D1_COLOR_F rgba(int r, int g, int b, float a = 1.0f) {
  return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

Theme lightTheme() {
  Theme t{};
  t.windowFill = rgba(243, 243, 243, 0.55f);
  t.panelFill = rgba(250, 250, 250);
  t.cardFill = rgba(255, 255, 255);
  t.cardStroke = rgba(0, 0, 0, 0.08f);
  t.text = rgba(26, 26, 26);
  t.textMuted = rgba(96, 96, 96);
  t.accent = rgba(0, 120, 212);
  t.accentHover = rgba(16, 110, 190);
  t.controlFill = rgba(255, 255, 255, 0.85f);
  t.controlHover = rgba(249, 249, 249, 1.0f);
  t.controlPressed = rgba(240, 240, 240, 1.0f);
  t.controlStroke = rgba(0, 0, 0, 0.16f);
  t.disabledText = rgba(160, 160, 160);
  t.headerRow = rgba(0, 0, 0, 0.035f);
  t.gridLine = rgba(0, 0, 0, 0.07f);
  t.hoverClose = rgba(196, 43, 28);
  return t;
}

Theme darkTheme() {
  Theme t{};
  t.windowFill = rgba(32, 32, 32, 0.55f);
  t.panelFill = rgba(38, 38, 38);
  t.cardFill = rgba(45, 45, 45);
  t.cardStroke = rgba(255, 255, 255, 0.09f);
  t.text = rgba(243, 243, 243);
  t.textMuted = rgba(160, 160, 160);
  t.accent = rgba(96, 178, 255);
  t.accentHover = rgba(120, 195, 255);
  t.controlFill = rgba(255, 255, 255, 0.06f);
  t.controlHover = rgba(255, 255, 255, 0.10f);
  t.controlPressed = rgba(255, 255, 255, 0.04f);
  t.controlStroke = rgba(255, 255, 255, 0.12f);
  t.disabledText = rgba(110, 110, 110);
  t.headerRow = rgba(255, 255, 255, 0.05f);
  t.gridLine = rgba(255, 255, 255, 0.08f);
  t.hoverClose = rgba(196, 43, 28);
  return t;
}

bool systemUsesDarkMode() {
  HKEY key;
  bool dark = false;
  if (RegOpenKeyExW(HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", 0,
                    KEY_READ, &key) == ERROR_SUCCESS) {
    DWORD value = 0, size = sizeof(value), type = 0;
    if (RegQueryValueExW(key, L"AppsUseLightTheme", nullptr, &type, (LPBYTE)&value, &size) ==
            ERROR_SUCCESS &&
        type == REG_DWORD)
      dark = value == 0;
    RegCloseKey(key);
  }
  return dark;
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
template <typename T>
void release(T*& p) {
  if (p) {
    p->Release();
    p = nullptr;
  }
}

std::wstring utf8ToWide(const std::string& s) {
  if (s.empty()) return L"";
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}

std::string wideToUtf8(const std::wstring& w) {
  if (w.empty()) return "";
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
  return s;
}

// ---------------------------------------------------------------------------
// Model choices
// ---------------------------------------------------------------------------
struct ModelChoice {
  const wchar_t* label;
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
// Custom control model (everything is owner-drawn)
// ---------------------------------------------------------------------------
enum class CtrlKind { Button, Combo, Checkbox };

struct Ctrl {
  CtrlKind kind = CtrlKind::Button;
  int id = 0;
  D2D1_RECT_F rect{};
  std::wstring label;
  const ModelChoice* items = nullptr;
  int itemCount = 0;
  int sel = 0;
  bool hot = false, down = false, enabled = true;
  bool primary = false;   // accent-filled button
  bool checked = true;    // checkbox state
};

struct Layout {
  D2D1_RECT_F caption{};
  D2D1_RECT_F captionClose{}, captionMax{}, captionMin{};
  D2D1_RECT_F preview{};
  D2D1_RECT_F progress{};
  D2D1_RECT_F table{};
  D2D1_RECT_F comboPopup{};  // popup of the currently open combo
  int popupCtrl = -1;
};

// ---------------------------------------------------------------------------
// Application state
// ---------------------------------------------------------------------------
struct AppState {
  HWND hwnd = nullptr;
  float dpi = 96.0f;
  Theme theme;
  bool dark = false;
  bool micaActive = false;

  // D3D / D2D / DirectComposition
  ID3D11Device* d3dDevice = nullptr;
  IDXGIDevice* dxgiDevice = nullptr;
  ID2D1Factory1* d2dFactory = nullptr;
  ID2D1Device* d2dDevice = nullptr;
  ID2D1DeviceContext* dc = nullptr;
  IDCompositionDevice* dcompDevice = nullptr;
  IDCompositionTarget* dcompTarget = nullptr;
  IDCompositionVisual* dcompVisual = nullptr;
  IDCompositionSurface* dcompSurface = nullptr;
  ID2D1Bitmap1* dcompBitmap = nullptr;
  UINT surfaceW = 0, surfaceH = 0;

  IDWriteFactory* dwrite = nullptr;
  IDWriteTextFormat* body = nullptr;    // 14 px
  IDWriteTextFormat* bodyStrong = nullptr;
  IDWriteTextFormat* caption = nullptr; // 12 px
  IDWriteTextFormat* pct = nullptr;     // 11 px, ring label
  IDWriteTextFormat* icon = nullptr;    // Segoe Fluent Icons
  ID2D1SolidColorBrush* brush = nullptr;

  // Image preview
  IWICImagingFactory* wic = nullptr;
  ID2D1Bitmap* preview = nullptr;
  std::wstring imagePath;
  bool dragOver = false;

  // Controls
  std::vector<Ctrl> controls;
  int hotCtrl = -1;
  int activeCtrl = -1;    // pressed
  int openCombo = -1;     // index into controls
  int hotPopupItem = -1;

  // Result grid
  std::vector<std::vector<std::string>> grid;
  int scrollRow = 0;
  int scrollTotalRows = 0;
  bool scrollThumbHot = false, scrollThumbDown = false;
  float scrollThumbY = 0, scrollThumbH = 0;

  // Progress
  bool busy = false;
  int progressPct = 0;
  std::wstring progressStage;
  float ringPhase = 0.0f;
  bool indeterminate = false;

  // Worker
  std::thread worker;
  std::atomic<bool> cancel{false};
  std::wstring modelsDir;
  std::wstring autoExportPath;

  // Layout cache
  Layout layout;
  D2D1_SIZE_F clientSize{};

  ~AppState() {
    if (worker.joinable()) {
      cancel = true;
      worker.join();
    }
    release(brush);
    release(body);
    release(bodyStrong);
    release(caption);
    release(pct);
    release(icon);
    release(dwrite);
    release(dcompBitmap);
    release(dcompSurface);
    release(dcompVisual);
    release(dcompTarget);
    release(dcompDevice);
    release(dc);
    release(d2dDevice);
    release(d2dFactory);
    release(dxgiDevice);
    release(d3dDevice);
    release(preview);
    release(wic);
  }
};

AppState* g = nullptr;

// ---------------------------------------------------------------------------
// Device resources
// ---------------------------------------------------------------------------
void createDeviceResources() {
  if (g->d3dDevice) return;

  D3D_FEATURE_LEVEL level;
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                      D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
  UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
  HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels,
                                 ARRAYSIZE(levels), D3D11_SDK_VERSION, &g->d3dDevice, &level,
                                 nullptr);
  if (FAILED(hr))
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels, ARRAYSIZE(levels),
                      D3D11_SDK_VERSION, &g->d3dDevice, &level, nullptr);

  g->d3dDevice->QueryInterface(IID_PPV_ARGS(&g->dxgiDevice));
  D2D1_FACTORY_OPTIONS options{};
  D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &options,
                    (void**)&g->d2dFactory);
  g->d2dFactory->CreateDevice(g->dxgiDevice, &g->d2dDevice);
  g->d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &g->dc);

  g->dc->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::Black), &g->brush);

  // DirectComposition for a transparent (Mica-showing) swap chain.
  if (SUCCEEDED(DCompositionCreateDevice(g->dxgiDevice, IID_PPV_ARGS(&g->dcompDevice)))) {
    g->dcompDevice->CreateTargetForHwnd(g->hwnd, TRUE, &g->dcompTarget);
    g->dcompDevice->CreateVisual(&g->dcompVisual);
    g->dcompTarget->SetRoot(g->dcompVisual);
  }
}

void resizeSurface(UINT w, UINT h) {
  if (!g->dcompDevice || (w == g->surfaceW && h == g->surfaceH)) return;
  release(g->dcompBitmap);
  release(g->dcompSurface);
  g->dcompDevice->CreateSurface(w, h, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED,
                                &g->dcompSurface);
  g->dcompVisual->SetContent(g->dcompSurface);
  g->surfaceW = w;
  g->surfaceH = h;
}

void createTextFormats() {
  if (!g->dwrite) {
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                        reinterpret_cast<IUnknown**>(&g->dwrite));
  }
  auto make = [](const wchar_t* family, float size, IDWriteTextFormat** out) {
    g->dwrite->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", out);
    (*out)->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    (*out)->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  };
  make(L"Microsoft YaHei UI", 14.0f, &g->body);
  g->dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 14.0f, L"zh-CN",
                              &g->bodyStrong);
  g->bodyStrong->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
  g->bodyStrong->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  make(L"Microsoft YaHei UI", 12.0f, &g->caption);
  make(L"Microsoft YaHei UI", 11.0f, &g->pct);
  make(L"Segoe Fluent Icons", 10.0f, &g->icon);
}

// ---------------------------------------------------------------------------
// Drawing primitives
// ---------------------------------------------------------------------------
void fillRound(ID2D1RenderTarget* rt, ID2D1Brush* b, const D2D1_RECT_F& r, float radius) {
  rt->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), b);
}
void strokeRound(ID2D1RenderTarget* rt, ID2D1Brush* b, const D2D1_RECT_F& r, float radius,
                 float width) {
  rt->DrawRoundedRectangle(D2D1::RoundedRect(r, radius, radius), b, width);
}

void setBrush(const D2D1_COLOR_F& c) { g->brush->SetColor(c); }

void drawText(const std::wstring& text, IDWriteTextFormat* fmt, const D2D1_RECT_F& r,
              const D2D1_COLOR_F& color, D2D1_DRAW_TEXT_OPTIONS opts = D2D1_DRAW_TEXT_OPTIONS_CLIP) {
  setBrush(color);
  g->dc->DrawTextW(text.c_str(), (UINT32)text.size(), fmt, r, g->brush, opts);
}

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------
float S(float v) { return v * g->dpi / 96.0f; }

void layoutControls() {
  const float W = g->clientSize.width, H = g->clientSize.height;
  // Preserve combo selections and enabled flags across relayouts.
  int prevSel[3] = {0, 0, 0};
  bool prevEnabled[8];
  if (g->controls.size() == 8) {
    prevSel[0] = g->controls[1].sel;
    prevSel[1] = g->controls[2].sel;
    prevSel[2] = g->controls[3].sel;
    for (int k = 0; k < 8; ++k) prevEnabled[k] = g->controls[k].enabled;
  } else {
    for (int k = 0; k < 8; ++k) prevEnabled[k] = true;
  }
  g->controls.assign(8, Ctrl{});  // 1 placeholder + 3 combos + 4 buttons
  for (int k = 0; k < 8; ++k) g->controls[k].enabled = prevEnabled[k];
  const float captionH = S(36);
  const float pad = S(16);
  const float panelW = S(232);

  g->layout.caption = D2D1::RectF(0, 0, W, captionH);
  const float btnW = S(46), btnH = captionH;
  g->layout.captionClose = D2D1::RectF(W - btnW, 0, W, btnH);
  g->layout.captionMax = D2D1::RectF(W - 2 * btnW, 0, W - btnW, btnH);
  g->layout.captionMin = D2D1::RectF(W - 3 * btnW, 0, W - 2 * btnW, btnH);

  const float contentTop = captionH;
  const float contentH = H - captionH;
  const float left = pad, top = contentTop + pad;
  const float rightX = left + panelW + pad;
  const float rightW = W - rightX - pad;

  // Preview occupies the top half of the right column.
  const float previewH = std::max(S(160), (contentH - 3 * pad) * 0.52f);
  g->layout.preview = D2D1::RectF(rightX, top, rightX + rightW, top + previewH);

  const float progY = g->layout.preview.bottom + pad;
  g->layout.progress = D2D1::RectF(rightX, progY, rightX + rightW, progY + S(56));

  const float tableTop = g->layout.progress.bottom + pad;
  g->layout.table = D2D1::RectF(rightX, tableTop, rightX + rightW, H - pad);

  // Controls (design units scaled by S()).
  int i = 0;
  auto place = [&](int id, CtrlKind kind, const wchar_t* label, float x, float y, float w,
                   float h) -> Ctrl& {
    g->controls[i].kind = kind;
    g->controls[i].id = id;
    g->controls[i].rect = D2D1::RectF(x, y, x + w, y + h);
    g->controls[i].label = label;
    return g->controls[i++];
  };
  const float cx = left, cw = panelW;
  float y = top + S(6);
  place(100, CtrlKind::Button, L"", cx, y, cw, S(0));  // header text drawn manually; placeholder
  y += S(30);
  Ctrl& comboStruct = place(101, CtrlKind::Combo, L"表格结构识别", cx, y, cw, S(40));
  comboStruct.items = kStructure;
  comboStruct.itemCount = ARRAYSIZE(kStructure);
  comboStruct.sel = prevSel[0];
  y += S(40) + S(16);
  Ctrl& comboDet = place(102, CtrlKind::Combo, L"文本检测", cx, y, cw, S(40));
  comboDet.items = kDet;
  comboDet.itemCount = ARRAYSIZE(kDet);
  comboDet.sel = prevSel[1];
  y += S(40) + S(16);
  Ctrl& comboRec = place(103, CtrlKind::Combo, L"文本识别", cx, y, cw, S(40));
  comboRec.items = kRec;
  comboRec.itemCount = ARRAYSIZE(kRec);
  comboRec.sel = prevSel[2];
  y += S(40) + S(20);

  place(104, CtrlKind::Button, L"恢复最优方案", cx, y, cw, S(36));
  y += S(36) + S(10);
  place(105, CtrlKind::Button, L"打开图片", cx, y, cw, S(36));
  y += S(36) + S(10);
  Ctrl& runBtn = place(106, CtrlKind::Button, L"开始识别", cx, y, cw, S(40));
  runBtn.primary = true;
  y += S(40) + S(10);
  place(107, CtrlKind::Button, L"导出 XLSX", cx, y, cw, S(36));
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------
void paintCaption() {
  const D2D1_RECT_F& c = g->layout.caption;
  // App icon: a small rounded square with a grid glyph.
  setBrush(g->theme.accent);
  D2D1_RECT_F iconRect = D2D1::RectF(S(16), (c.top + c.bottom) / 2 - S(9), S(16) + S(18),
                                     (c.top + c.bottom) / 2 + S(9));
  fillRound(g->dc, g->brush, iconRect, S(4));
  drawText(L"", g->icon, iconRect, rgba(255, 255, 255), D2D1_DRAW_TEXT_OPTIONS_NONE);
  drawText(L"表格识别工具", g->caption,
           D2D1::RectF(S(44), c.top, S(300), c.bottom), g->theme.text,
           D2D1_DRAW_TEXT_OPTIONS_NONE);

  auto captionButton = [&](const D2D1_RECT_F& r, const wchar_t* glyph, bool hot, bool close) {
    if (hot) {
      setBrush(close ? g->theme.hoverClose : g->theme.controlHover);
      g->dc->FillRectangle(r, g->brush);
    }
    setBrush(hot && close ? rgba(255, 255, 255) : g->theme.text);
    drawText(glyph, g->icon, r, hot && close ? rgba(255, 255, 255) : g->theme.text,
             D2D1_DRAW_TEXT_OPTIONS_NONE);
  };
  POINT pt;
  GetCursorPos(&pt);
  ScreenToClient(g->hwnd, &pt);
  auto inside = [&](const D2D1_RECT_F& r) {
    return pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom;
  };
  captionButton(g->layout.captionMin, L"", inside(g->layout.captionMin), false);
  captionButton(g->layout.captionMax, L"", inside(g->layout.captionMax), false);
  captionButton(g->layout.captionClose, L"", inside(g->layout.captionClose), true);
}

void paintPanelAndCards() {
  const float pad = S(16);
  const D2D1_RECT_F& preview = g->layout.preview;
  const D2D1_RECT_F& table = g->layout.table;

  // Left panel background.
  setBrush(g->theme.panelFill);
  g->dc->FillRectangle(D2D1::RectF(0, g->layout.caption.bottom, pad + S(232) + pad * 0.5f,
                                   g->clientSize.height),
                       g->brush);

  // Cards.
  auto card = [&](const D2D1_RECT_F& r) {
    setBrush(g->theme.cardFill);
    fillRound(g->dc, g->brush, r, S(8));
    setBrush(g->theme.cardStroke);
    strokeRound(g->dc, g->brush, r, S(8), 1.0f);
  };
  card(preview);
  card(table);

  // Preview content.
  if (g->preview) {
    D2D1_SIZE_F bmp = g->preview->GetSize();
    float availW = (preview.right - preview.left) - pad * 2;
    float availH = (preview.bottom - preview.top) - pad * 2;
    float scale = (bmp.width > 0 && bmp.height > 0)
                      ? std::min(availW / bmp.width, availH / bmp.height)
                      : 1.0f;
    float dw = bmp.width * scale, dh = bmp.height * scale;
    float dx = preview.left + pad + (availW - dw) / 2;
    float dy = preview.top + pad + (availH - dh) / 2;
    g->dc->DrawBitmap(g->preview, D2D1::RectF(dx, dy, dx + dw, dy + dh), 1.0f,
                      D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
  } else {
    drawText(L"拖入图片，或点击「打开图片」", g->body,
             D2D1::RectF(preview.left, preview.top, preview.right, preview.bottom),
             g->theme.textMuted);
  }
  if (g->dragOver) {
    setBrush(g->theme.accent);
    strokeRound(g->dc, g->brush, D2D1::RectF(preview.left + 1, preview.top + 1, preview.right - 1,
                                             preview.bottom - 1),
                S(8), 2.0f);
  }
}

void paintProgress() {
  const D2D1_RECT_F& r = g->layout.progress;
  const float ringSize = S(44);
  D2D1_POINT_2F center = D2D1::Point2F(r.left + ringSize / 2, (r.top + r.bottom) / 2);
  float radius = ringSize / 2 - S(3);

  setBrush(g->theme.gridLine);
  g->dc->DrawEllipse(D2D1::Ellipse(center, radius, radius), g->brush, S(3));

  auto arc = [&](float startDeg, float sweepDeg, const D2D1_COLOR_F& color) {
    if (sweepDeg <= 0) return;
    setBrush(color);
    D2D1_POINT_2F start = D2D1::Point2F(center.x + radius * std::cos(startDeg * 3.14159265f / 180),
                                        center.y + radius * std::sin(startDeg * 3.14159265f / 180));
    ID2D1PathGeometry* geo = nullptr;
    g->d2dFactory->CreatePathGeometry(&geo);
    ID2D1GeometrySink* sink = nullptr;
    geo->Open(&sink);
    sink->BeginFigure(start, D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddArc(D2D1::ArcSegment(
        D2D1::Point2F(center.x + radius * std::cos((startDeg + sweepDeg) * 3.14159265f / 180),
                      center.y + radius * std::sin((startDeg + sweepDeg) * 3.14159265f / 180)),
        D2D1::SizeF(radius, radius), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
        sweepDeg > 180 ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();
    g->dc->DrawGeometry(geo, g->brush, S(3));
    release(sink);
    release(geo);
  };

  if (g->busy && g->indeterminate) {
    float start = std::fmod(g->ringPhase, 360.0f);
    arc(start, 110.0f, g->theme.accent);
  } else if (g->progressPct > 0) {
    arc(-90.0f, 360.0f * g->progressPct / 100.0f, g->theme.accent);
  }
  if (g->progressPct > 0 || g->busy) {
    std::wstring pct = std::to_wstring(g->progressPct) + L"%";
    // Center the percentage inside the ring without overflowing it.
    setBrush(g->theme.text);
    g->dc->DrawTextW(pct.c_str(), (UINT32)pct.size(), g->pct,
                     D2D1::RectF(center.x - radius, center.y - S(9), center.x + radius,
                                 center.y + S(9)),
                     g->brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
  }

  const float textX = r.left + ringSize + S(12);
  drawText(g->progressStage.empty() ? L"就绪" : g->progressStage, g->body,
           D2D1::RectF(textX, r.top, r.right, r.bottom), g->theme.text);
}

void paintTable() {
  const D2D1_RECT_F& r = g->layout.table;
  const float pad = S(8);
  const float rowH = S(30);
  D2D1_RECT_F inner = D2D1::RectF(r.left + pad, r.top + pad, r.right - pad, r.bottom - pad);

  if (g->grid.empty()) {
    drawText(L"识别结果将显示在这里", g->body, inner, g->theme.textMuted);
    return;
  }

  int rows = (int)g->grid.size();
  int cols = rows ? (int)g->grid[0].size() : 0;
  float scrollW = S(10);
  float colW = cols ? (inner.right - inner.left - scrollW) / cols : S(100);

  int visible = std::max(1, (int)((inner.bottom - inner.top) / rowH));
  int maxScroll = std::max(0, rows - visible);
  g->scrollRow = std::clamp(g->scrollRow, 0, maxScroll);

  g->dc->PushAxisAlignedClip(D2D1::RectF(inner.left, inner.top, inner.right - scrollW,
                                         inner.bottom),
                             D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  for (int vis = 0; vis < visible; ++vis) {
    int row = g->scrollRow + vis;
    if (row >= rows) break;
    float y = inner.top + vis * rowH;
    if (row == 0) {
      setBrush(g->theme.headerRow);
      g->dc->FillRectangle(D2D1::RectF(inner.left, y, inner.right - scrollW, y + rowH), g->brush);
    }
    for (int c = 0; c < cols; ++c) {
      float x = inner.left + c * colW;
      setBrush(g->theme.gridLine);
      g->dc->DrawLine(D2D1::Point2F(x + colW, y), D2D1::Point2F(x + colW, y + rowH), g->brush,
                      1.0f);
      std::wstring text = utf8ToWide(g->grid[row][c]);
      drawText(text, row == 0 ? g->bodyStrong : g->body,
               D2D1::RectF(x + S(8), y, x + colW - S(6), y + rowH), g->theme.text);
    }
    setBrush(g->theme.gridLine);
    g->dc->DrawLine(D2D1::Point2F(inner.left, y + rowH),
                    D2D1::Point2F(inner.right - scrollW, y + rowH), g->brush, 1.0f);
  }
  g->dc->PopAxisAlignedClip();

  // Scrollbar.
  if (rows > visible) {
    float trackX = inner.right - scrollW;
    float trackH = inner.bottom - inner.top;
    float thumbH = std::max(S(24), trackH * visible / rows);
    float thumbY = inner.top + (trackH - thumbH) * g->scrollRow / std::max(1, maxScroll);
    g->scrollThumbY = thumbY;
    g->scrollThumbH = thumbH;
    setBrush(g->scrollThumbHot || g->scrollThumbDown ? g->theme.controlStroke
                                                     : g->theme.gridLine);
    D2D1_RECT_F thumb = D2D1::RectF(trackX + S(2), thumbY, trackX + scrollW - S(2),
                                    thumbY + thumbH);
    fillRound(g->dc, g->brush, thumb, S(3));
  }
  g->scrollTotalRows = rows;
}

void paintControls() {
  for (const Ctrl& c : g->controls) {
    if (c.kind == CtrlKind::Combo) {
      // Label above the control.
      drawText(c.label, g->caption,
               D2D1::RectF(c.rect.left + S(2), c.rect.top - S(22), c.rect.right,
                           c.rect.top - S(2)),
               g->theme.textMuted);
      D2D1_RECT_F box = c.rect;
      setBrush(!c.enabled ? g->theme.controlFill
                          : (c.down ? g->theme.controlPressed
                                    : (c.hot ? g->theme.controlHover : g->theme.controlFill)));
      fillRound(g->dc, g->brush, box, S(6));
      setBrush(g->theme.controlStroke);
      strokeRound(g->dc, g->brush, box, S(6), 1.0f);
      if (c.items && c.sel >= 0 && c.sel < c.itemCount) {
        drawText(c.items[c.sel].label, g->body,
                 D2D1::RectF(box.left + S(12), box.top, box.right - S(28), box.bottom),
                 c.enabled ? g->theme.text : g->theme.disabledText);
      }
      drawText(L"", g->icon,
               D2D1::RectF(box.right - S(26), box.top, box.right - S(8), box.bottom),
               g->theme.textMuted, D2D1_DRAW_TEXT_OPTIONS_NONE);
      continue;
    }

    // Button.
    D2D1_RECT_F box = c.rect;
    if (box.bottom <= box.top + 1) continue;  // placeholder row
    D2D1_COLOR_F fill;
    D2D1_COLOR_F textColor = c.enabled ? g->theme.text : g->theme.disabledText;
    if (c.primary) {
      fill = c.enabled ? (c.down ? g->theme.accentHover : g->theme.accent)
                       : g->theme.controlFill;
      if (c.enabled) textColor = rgba(255, 255, 255);
    } else {
      fill = !c.enabled ? g->theme.controlFill
                        : (c.down ? g->theme.controlPressed
                                  : (c.hot ? g->theme.controlHover : g->theme.controlFill));
    }
    setBrush(fill);
    fillRound(g->dc, g->brush, box, S(6));
    setBrush(c.primary && c.enabled ? g->theme.accent : g->theme.controlStroke);
    strokeRound(g->dc, g->brush, box, S(6), 1.0f);
    drawText(c.label, g->body, box, textColor);
  }
}

void paintComboPopup() {
  if (g->openCombo < 0) return;
  const Ctrl& c = g->controls[g->openCombo];
  if (!c.items) return;
  float itemH = S(34);
  float h = itemH * c.itemCount + S(8);
  D2D1_RECT_F pop = D2D1::RectF(c.rect.left, c.rect.bottom + S(4), c.rect.right,
                                c.rect.bottom + S(4) + h);
  // Keep the popup on screen.
  if (pop.bottom > g->clientSize.height - S(8))
    pop = D2D1::RectF(c.rect.left, c.rect.top - S(4) - h, c.rect.right, c.rect.top - S(4));

  // Drop shadow: a few offset translucent rounded rects.
  for (int k = 3; k >= 1; --k) {
    setBrush(rgba(0, 0, 0, 0.05f));
    fillRound(g->dc, g->brush,
              D2D1::RectF(pop.left - k, pop.top - k + S(2), pop.right + k, pop.bottom + k + S(2)),
              S(8));
  }
  // Opaque popup surface so underlying controls do not show through.
  setBrush(g->dark ? rgba(52, 52, 52) : rgba(255, 255, 255));
  fillRound(g->dc, g->brush, pop, S(8));
  setBrush(g->theme.controlStroke);
  strokeRound(g->dc, g->brush, pop, S(8), 1.0f);

  for (int i = 0; i < c.itemCount; ++i) {
    D2D1_RECT_F item = D2D1::RectF(pop.left + S(4), pop.top + S(4) + i * itemH,
                                   pop.right - S(4), pop.top + S(4) + (i + 1) * itemH);
    if (i == g->hotPopupItem) {
      setBrush(g->theme.controlHover);
      fillRound(g->dc, g->brush, item, S(4));
    }
    drawText(c.items[i].label, g->body,
             D2D1::RectF(item.left + S(10), item.top, item.right - S(8), item.bottom),
             g->theme.text);
    if (i == c.sel) {
      setBrush(g->theme.accent);
      g->dc->DrawLine(D2D1::Point2F(item.left + S(2), item.top + itemH / 2),
                      D2D1::Point2F(item.left + S(4), item.top + itemH / 2), g->brush, S(2));
    }
  }
  g->layout.comboPopup = pop;
  g->layout.popupCtrl = g->openCombo;
}

void paint() {
  createDeviceResources();
  createTextFormats();

  RECT rc;
  GetClientRect(g->hwnd, &rc);
  g->clientSize = D2D1::SizeF((float)(rc.right - rc.left), (float)(rc.bottom - rc.top));
  if (g->clientSize.width < 1 || g->clientSize.height < 1) return;

  layoutControls();
  resizeSurface((UINT)g->clientSize.width, (UINT)g->clientSize.height);
  if (!g->dcompSurface) return;

  // Every frame must open the composition surface, bind a bitmap to it, draw, then close.
  // Force a full-surface update so the previous frame is always fully cleared;
  // with a NULL update rect DComp may hand back a partial buffer and leave stale pixels.
  RECT fullRect = {0, 0, (LONG)g->clientSize.width, (LONG)g->clientSize.height};
  POINT offset{};
  IDXGISurface* dxgiSurface = nullptr;
  if (FAILED(g->dcompSurface->BeginDraw(&fullRect, IID_PPV_ARGS(&dxgiSurface), &offset))) return;
  {
    FILE* f = fopen("<redacted-path>", "a");
    if (f) { fprintf(f, "off=%ld,%ld client=%.0fx%.0f\n", offset.x, offset.y, g->clientSize.width, g->clientSize.height); fclose(f); }
  }
  D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
      D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
  release(g->dcompBitmap);
  g->dc->CreateBitmapFromDxgiSurface(dxgiSurface, props, &g->dcompBitmap);
  release(dxgiSurface);
  if (!g->dcompBitmap) {
    g->dcompSurface->EndDraw();
    return;
  }

  g->dc->SetTarget(g->dcompBitmap);
  g->dc->BeginDraw();
  g->dc->SetTransform(D2D1::Matrix3x2F::Identity());
  // BeginDraw may return a dirty-rect offset within a larger surface.
  g->dc->SetTransform(D2D1::Matrix3x2F::Translation((float)offset.x, (float)offset.y));
  // Opaque clear: a transparent Clear leaves stale pixels on the composition surface.
  g->dc->Clear(g->dark ? rgba(32, 32, 32) : rgba(243, 243, 243));


  paintCaption();
  paintPanelAndCards();
  paintProgress();
  paintTable();
  paintControls();
  paintComboPopup();

  HRESULT hr = g->dc->EndDraw();
  g->dc->SetTarget(nullptr);
  if (FAILED(hr)) {
    release(g->dcompBitmap);
    g->dcompSurface->EndDraw();
    release(g->dcompSurface);
    g->surfaceW = g->surfaceH = 0;
    return;
  }
  g->dcompSurface->EndDraw();
  g->dcompDevice->Commit();
}

// ---------------------------------------------------------------------------
// Hit testing
// ---------------------------------------------------------------------------
int hitControl(POINT pt) {
  for (int i = 0; i < (int)g->controls.size(); ++i) {
    const Ctrl& c = g->controls[i];
    if (c.rect.bottom <= c.rect.top + 1) continue;
    if (pt.x >= c.rect.left && pt.x < c.rect.right && pt.y >= c.rect.top &&
        pt.y < c.rect.bottom)
      return i;
  }
  return -1;
}

int hitPopupItem(POINT pt) {
  if (g->openCombo < 0) return -1;
  const Ctrl& c = g->controls[g->openCombo];
  const D2D1_RECT_F& pop = g->layout.comboPopup;
  if (pt.x < pop.left || pt.x >= pop.right || pt.y < pop.top || pt.y >= pop.bottom) return -1;
  float itemH = S(34);
  int idx = (int)((pt.y - pop.top - S(4)) / itemH);
  if (idx < 0 || idx >= c.itemCount) return -1;
  return idx;
}

int hitCaptionButton(POINT pt) {
  const Layout& l = g->layout;
  auto inside = [&](const D2D1_RECT_F& r) {
    return pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom;
  };
  if (inside(l.captionClose)) return 3;
  if (inside(l.captionMax)) return 2;
  if (inside(l.captionMin)) return 1;
  return 0;
}

// ---------------------------------------------------------------------------
// Window helpers
// ---------------------------------------------------------------------------
void applyBackdrop() {
  BOOL dark = g->dark ? TRUE : FALSE;
  DwmSetWindowAttribute(g->hwnd, kDwmDarkMode, &dark, sizeof(dark));
  int corner = kCornerRound;
  DwmSetWindowAttribute(g->hwnd, kDwmCornerPref, &corner, sizeof(corner));
  int backdrop = kBackdropMica;
  HRESULT hr = DwmSetWindowAttribute(g->hwnd, kDwmBackdropType, &backdrop, sizeof(backdrop));
  if (FAILED(hr)) {
    backdrop = kBackdropAcrylic;
    hr = DwmSetWindowAttribute(g->hwnd, kDwmBackdropType, &backdrop, sizeof(backdrop));
  }
  g->micaActive = SUCCEEDED(hr);
}

void applyTheme() {
  g->dark = systemUsesDarkMode();
  g->theme = g->dark ? darkTheme() : lightTheme();
  applyBackdrop();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void updateDpi(HWND hwnd) {
  UINT dpi = GetDpiForWindow(hwnd);
  g->dpi = dpi ? (float)dpi : 96.0f;
}

// ---------------------------------------------------------------------------
// Image loading
// ---------------------------------------------------------------------------
void loadPreview(const std::wstring& path) {
  release(g->preview);
  if (!g->wic) {
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g->wic));
  }
  IWICBitmapDecoder* decoder = nullptr;
  if (FAILED(g->wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                               WICDecodeMetadataCacheOnDemand, &decoder)))
    return;
  IWICBitmapFrameDecode* frame = nullptr;
  IWICFormatConverter* converter = nullptr;
  if (SUCCEEDED(decoder->GetFrame(0, &frame)) &&
      SUCCEEDED(g->wic->CreateFormatConverter(&converter)) &&
      SUCCEEDED(converter->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                      nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
    g->dc->CreateBitmapFromWicBitmap(converter, nullptr, &g->preview);
  }
  release(converter);
  release(frame);
  release(decoder);
}

// ---------------------------------------------------------------------------
// Worker
// ---------------------------------------------------------------------------
void startRecognition() {
  if (g->busy || g->imagePath.empty()) return;

  std::string base8 = wideToUtf8(g->modelsDir);
  auto join = [&](const std::string& sub) { return base8 + "/" + sub; };
  auto selDir = [](int comboId, const ModelChoice* choices, int count) {
    for (const Ctrl& c : g->controls)
      if (c.id == comboId) return c.sel >= 0 && c.sel < count ? choices[c.sel].dir : choices[0].dir;
    return choices[0].dir;
  };

  tr::ModelDirs dirs;
  dirs.structure = join(wideToUtf8(selDir(101, kStructure, ARRAYSIZE(kStructure))));
  dirs.det = join(wideToUtf8(selDir(102, kDet, ARRAYSIZE(kDet))));
  dirs.rec = join(wideToUtf8(selDir(103, kRec, ARRAYSIZE(kRec))));
  dirs.tableCls = join("PP-LCNet_x1_0_table_cls");
  dirs.wiredCell = join("RT-DETR-L_wired_table_cell_det");
  dirs.wirelessCell = join("RT-DETR-L_wireless_table_cell_det");
  std::string image8 = wideToUtf8(g->imagePath);

  g->busy = true;
  g->cancel = false;
  g->progressPct = 0;
  g->indeterminate = true;
  g->ringPhase = 0;
  g->progressStage = L"加载模型";
  SetTimer(g->hwnd, 1, 16, nullptr);
  InvalidateRect(g->hwnd, nullptr, FALSE);

  if (g->worker.joinable()) g->worker.join();
  g->worker = std::thread([dirs, image8]() {
    try {
      tr::Recognizer rec(dirs);
      tr::TableResult result = rec.run(
          image8,
          [](int pct, const std::wstring& stage) {
            auto* copy = new std::wstring(stage);
            if (!PostMessage(g->hwnd, WM_APP_PROGRESS, (WPARAM)pct, (LPARAM)copy)) delete copy;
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
  for (Ctrl& c : g->controls) {
    if (c.id == 106) c.enabled = !busy && !g->imagePath.empty();
    else if (c.id == 107) c.enabled = !busy && !g->grid.empty();
    else if (c.id == 105) c.enabled = !busy;
    else if (c.id >= 101 && c.id <= 104) c.enabled = !busy;
  }
}

// ---------------------------------------------------------------------------
// Dialogs
// ---------------------------------------------------------------------------
void openImageDialog() {
  IFileOpenDialog* dlg = nullptr;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&dlg))))
    return;
  COMDLG_FILTERSPEC filters[] = {{L"图片", L"*.png;*.jpg;*.jpeg;*.bmp;*.webp"},
                                 {L"所有文件", L"*.*"}};
  dlg->SetFileTypes(ARRAYSIZE(filters), filters);
  if (SUCCEEDED(dlg->Show(g->hwnd))) {
    IShellItem* item = nullptr;
    if (SUCCEEDED(dlg->GetResult(&item))) {
      PWSTR path = nullptr;
      if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
        g->imagePath = path;
        CoTaskMemFree(path);
        loadPreview(g->imagePath);
        g->grid.clear();
        g->scrollRow = 0;
        setBusy(g->busy);
        InvalidateRect(g->hwnd, nullptr, FALSE);
      }
      release(item);
    }
  }
  release(dlg);
}

void exportDialog() {
  if (g->grid.empty()) return;
  IFileSaveDialog* dlg = nullptr;
  if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&dlg))))
    return;
  COMDLG_FILTERSPEC filters[] = {{L"Excel 工作簿", L"*.xlsx"}};
  dlg->SetFileTypes(ARRAYSIZE(filters), filters);
  dlg->SetDefaultExtension(L"xlsx");
  dlg->SetFileName(L"table.xlsx");
  if (SUCCEEDED(dlg->Show(g->hwnd))) {
    IShellItem* item = nullptr;
    if (SUCCEEDED(dlg->GetResult(&item))) {
      PWSTR path = nullptr;
      if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
        try {
          tr::writeXlsx(wideToUtf8(path), g->grid, "Sheet1");
        } catch (std::exception& e) {
          MessageBoxW(g->hwnd, utf8ToWide(e.what()).c_str(), L"导出失败", MB_OK | MB_ICONERROR);
        }
        CoTaskMemFree(path);
      }
      release(item);
    }
  }
  release(dlg);
}

// ---------------------------------------------------------------------------
// Window procedure
// ---------------------------------------------------------------------------
void onCommand(int id) {
  switch (id) {
    case 104:  // restore defaults
      for (Ctrl& c : g->controls)
        if (c.kind == CtrlKind::Combo) c.sel = 0;
      break;
    case 105:  // open image
      openImageDialog();
      break;
    case 106:  // run
      startRecognition();
      break;
    case 107:  // export
      exportDialog();
      break;
  }
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void onSelectComboItem(int comboIdx, int item) {
  Ctrl& c = g->controls[comboIdx];
  if (item < 0 || item >= c.itemCount) return;
  c.sel = item;
  if (c.id == 102 && item == 1) {  // small_det
    MessageBoxW(g->hwnd, L"小字号文本可能漏检，建议使用 medium_det。", L"提示",
                MB_OK | MB_ICONWARNING);
  }
}

LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_CREATE: {
      g->hwnd = hwnd;
      updateDpi(hwnd);
      g->theme = systemUsesDarkMode() ? darkTheme() : lightTheme();
      DragAcceptFiles(hwnd, TRUE);
      createDeviceResources();
      createTextFormats();
      applyBackdrop();
      setBusy(false);
      return 0;
    }

    case WM_SIZE:
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;

    case WM_DPICHANGED: {
      updateDpi(hwnd);
      RECT* r = (RECT*)lParam;
      SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_SETTINGCHANGE:
      if (wParam == 0 && lParam && std::wstring((const wchar_t*)lParam) == L"ImmersiveColorSet")
        applyTheme();
      return 0;

    case WM_NCCALCSIZE: {
      // Remove the standard frame; the caption is drawn by us.
      if (wParam) {
        auto* params = (NCCALCSIZE_PARAMS*)lParam;
        int frameX = GetSystemMetrics(SM_CXSIZEFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
        int frameY = GetSystemMetrics(SM_CYSIZEFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
        RECT& r = params->rgrc[0];
        r.left += frameX;
        r.right -= frameX;
        r.bottom -= frameY;
        // Keep the top edge flush so the caption bar is ours.
        return 0;
      }
      return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    case WM_NCHITTEST: {
      LRESULT hit = DefWindowProcW(hwnd, msg, wParam, lParam);
      if (hit == HTCLIENT) {
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ScreenToClient(hwnd, &pt);
        if (hitCaptionButton(pt) != 0) return HTCLIENT;
        if (pt.y < g->layout.caption.bottom && pt.y >= 0) return HTCAPTION;
      }
      return hit;
    }

    case WM_PAINT: {
      PAINTSTRUCT ps;
      BeginPaint(hwnd, &ps);
      paint();
      EndPaint(hwnd, &ps);
      return 0;
    }

    case WM_ERASEBKGND:
      return 1;

    case WM_TIMER:
      if (wParam == 1) {
        if (g->busy && g->indeterminate) {
          g->ringPhase += 6.0f;
          InvalidateRect(hwnd, nullptr, FALSE);
        } else {
          KillTimer(hwnd, 1);
        }
      }
      return 0;

    case WM_MOUSEMOVE: {
      POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      if (g->openCombo >= 0) {
        int item = hitPopupItem(pt);
        if (item != g->hotPopupItem) {
          g->hotPopupItem = item;
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }
      int ctrl = hitControl(pt);
      if (ctrl != g->hotCtrl) {
        g->hotCtrl = ctrl;
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      if (g->scrollThumbDown) {
        // Drag the scrollbar thumb proportionally.
        D2D1_RECT_F t = g->layout.table;
        float trackTop = t.top + S(8), trackH = (t.bottom - S(8)) - trackTop;
        float frac = trackH > g->scrollThumbH ? (pt.y - trackTop) / (trackH - g->scrollThumbH) : 0;
        int visible = std::max(1, (int)((t.bottom - t.top - S(16)) / S(30)));
        int maxScroll = std::max(0, (int)g->grid.size() - visible);
        g->scrollRow = std::clamp((int)(frac * maxScroll), 0, maxScroll);
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      // Update the cursor for caption buttons and scrollbar.
      return 0;
    }

    case WM_LBUTTONDOWN: {
      POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      SetCapture(hwnd);
      if (g->openCombo >= 0) {
        int item = hitPopupItem(pt);
        if (item >= 0) {
          onSelectComboItem(g->openCombo, item);
          g->openCombo = -1;
          g->hotPopupItem = -1;
        } else if (hitControl(pt) != g->openCombo) {
          g->openCombo = -1;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      int cap = hitCaptionButton(pt);
      if (cap) {
        if (cap == 3) PostMessageW(hwnd, WM_CLOSE, 0, 0);
        else if (cap == 2) ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
        else if (cap == 1) ShowWindow(hwnd, SW_MINIMIZE);
        return 0;
      }
      // Scrollbar thumb.
      if (!g->grid.empty()) {
        D2D1_RECT_F t = g->layout.table;
        float trackX = t.right - S(16);
        if (pt.x >= trackX && pt.y >= g->scrollThumbY && pt.y <= g->scrollThumbY + g->scrollThumbH) {
          g->scrollThumbDown = true;
          return 0;
        }
      }
      int ctrl = hitControl(pt);
      if (ctrl >= 0 && g->controls[ctrl].enabled) {
        g->activeCtrl = ctrl;
        g->controls[ctrl].down = true;
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }

    case WM_LBUTTONUP: {
      // Read the active control *before* ReleaseCapture: that call synchronously delivers
      // WM_CAPTURECHANGED, which clears activeCtrl.
      int ctrl = g->activeCtrl;
      bool wasScrollDrag = g->scrollThumbDown;
      g->activeCtrl = -1;
      g->scrollThumbDown = false;
      ReleaseCapture();
      if (wasScrollDrag) return 0;
      if (ctrl >= 0) {
        g->controls[ctrl].down = false;
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (hitControl(pt) == ctrl) {
          if (g->controls[ctrl].kind == CtrlKind::Combo) {
            g->openCombo = (g->openCombo == ctrl) ? -1 : ctrl;
            g->hotPopupItem = -1;
          } else {
            onCommand(g->controls[ctrl].id);
          }
        }
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }

    case WM_CAPTURECHANGED:
      g->activeCtrl = -1;
      for (Ctrl& c : g->controls) c.down = false;
      g->scrollThumbDown = false;
      return 0;

    case WM_MOUSEWHEEL: {
      if (g->grid.empty()) return 0;
      int delta = GET_WHEEL_DELTA_WPARAM(wParam);
      D2D1_RECT_F t = g->layout.table;
      int visible = std::max(1, (int)((t.bottom - t.top - S(16)) / S(30)));
      int maxScroll = std::max(0, (int)g->grid.size() - visible);
      g->scrollRow = std::clamp(g->scrollRow + (delta > 0 ? -1 : 1), 0, maxScroll);
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_SETCURSOR: {
      POINT pt;
      GetCursorPos(&pt);
      ScreenToClient(hwnd, &pt);
      if (hitCaptionButton(pt) || hitControl(pt) >= 0 || g->openCombo >= 0) {
        SetCursor(LoadCursor(nullptr, IDC_ARROW));
        return TRUE;
      }
      break;
    }

    case WM_DROPFILES: {
      HDROP drop = (HDROP)wParam;
      wchar_t path[MAX_PATH] = L"";
      if (DragQueryFileW(drop, 0, path, MAX_PATH)) {
        g->imagePath = path;
        loadPreview(path);
        g->grid.clear();
        g->scrollRow = 0;
        setBusy(false);
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      DragFinish(drop);
      g->dragOver = false;
      return 0;
    }

    case WM_APP_PROGRESS: {
      auto* stage = (std::wstring*)lParam;
      g->progressPct = (int)wParam;
      if (stage) {
        g->progressStage = std::move(*stage);
        delete stage;
      }
      if (g->progressPct > 0) g->indeterminate = false;
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_APP_DONE: {
      auto* result = (tr::TableResult*)lParam;
      g->grid = std::move(result->grid);
      delete result;
      g->scrollRow = 0;
      g->progressPct = 100;
      g->indeterminate = false;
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
      g->indeterminate = false;
      g->progressStage.clear();
      if (g->worker.joinable()) g->worker.join();
      setBusy(false);
      InvalidateRect(hwnd, nullptr, FALSE);
      MessageBoxW(hwnd, w.c_str(), L"识别失败", MB_OK | MB_ICONERROR);
      return 0;
    }

    case WM_DESTROY:
      KillTimer(hwnd, 1);
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------------
// Command-line helpers
// ---------------------------------------------------------------------------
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

  g = new AppState();
  g->modelsDir = findModelsDir(lpCmdLine);

  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = wndProc;
  wc.hInstance = hInstance;
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  wc.hbrBackground = nullptr;
  wc.lpszClassName = kClassName;
  RegisterClassExW(&wc);

  HWND hwnd = CreateWindowExW(0, kClassName, L"表格识别工具", WS_OVERLAPPEDWINDOW,
                              CW_USEDEFAULT, CW_USEDEFAULT, 1180, 820, nullptr, nullptr, hInstance,
                              nullptr);
  ShowWindow(hwnd, nCmdShow);
  UpdateWindow(hwnd);

  // Optional scripting: preload an image, optionally run and export, then exit.
  std::wstring imageArg = argValue(lpCmdLine, L"--image");
  if (!imageArg.empty()) {
    g->imagePath = imageArg;
    loadPreview(imageArg);
    setBusy(false);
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

