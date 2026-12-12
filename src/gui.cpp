// Fluent Design System (WinUI 3 style) Win32 + Direct2D + DirectComposition GUI
// for the table recognition tool. Pure Windows API — no third-party UI frameworks.
//
// Layout: 3-Column Fluent Workspace
//   [Left: Controls & Model Config] | [Middle: Interactive Image Preview] | [Right: Result DataGrid]
//
// Features:
// - True Windows 11 Mica / Acrylic backdrop via DWM + DirectComposition (with opaque fallback)
// - Dynamic Windows Accent Color & automatic/manual Light/Dark theme switching
// - Per-monitor DPI v2 awareness in pure DIP coordinates (crisp text & vector icons at any scale)
// - Custom title bar with Windows 11 Snap Layouts (HTMAXBUTTON), proper maximized insets,
//   and an always-on-top pin toggle
// - WinUI 3 elevation borders, smooth hover/press animations, and custom vector icons
// - Real-time OLE IDropTarget drag & drop with visual drop overlay + Ctrl+V clipboard screenshot paste
// - Interactive image preview (zoom, pan, fit-to-view) & draggable vertical splitter
// - Non-blocking Fluent InfoBar for warnings, status, copy feedback, and errors
// - Sticky-header DataGrid with row numbers, cell selection, TSV clipboard copy, H/V scrollbars
// - Full keyboard shortcuts (Ctrl+O, Ctrl+V, Ctrl+Enter/F5, Ctrl+S, Ctrl+C, Esc) & Cancel support

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <windowsx.h>
#include <wincrypt.h>
#include <dwmapi.h>
#include <d2d1_1.h>
#include <dcomp.h>
#include <d3d11.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <ole2.h>
#include <oleauto.h>
#include <comdef.h>
#include <shellapi.h>
#include <shobjidl_core.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "logger.h"
#include "mineru_vlm.h"
#include "model_fetch.h"
#include "pdf_merge.h"
#include "pdf_render.h"
#include "recognizer.h"
#include "runtime_check.h"
#include "xlsx.h"

#include "../resources/app_version.h"
#include "../resources/resource.h"

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "crypt32.lib")

namespace {

constexpr UINT WM_APP_PROGRESS = WM_APP + 1;
constexpr UINT WM_APP_DONE = WM_APP + 2;
constexpr UINT WM_APP_ERROR = WM_APP + 3;
constexpr UINT WM_APP_CANCELLED = WM_APP + 4;
constexpr UINT WM_APP_TRAY = WM_APP + 5;
constexpr UINT WM_APP_UPDATE_CHECK_DONE = WM_APP + 6;
constexpr UINT WM_APP_ACTIVATE = WM_APP + 7;  // another launch asks this instance to show itself
constexpr UINT WM_APP_UPDATE_PROGRESS = WM_APP + 8;
constexpr UINT WM_APP_UPDATE_STAGE_DONE = WM_APP + 9;
constexpr UINT WM_APP_PDF_PAGE_READY = WM_APP + 10;
constexpr UINT WM_APP_WPS_DONE = WM_APP + 11;

// Global hotkey (Ctrl+Win+V), tray icon and its context menu. The hotkey id is
// thread-local to this process; menu ids live well above the control ids (101-122).
constexpr int kHotkeyId = 0x5344;
constexpr int kTrayIconId = 1;
constexpr int kTrayMenuShow = 9001;
constexpr int kTrayMenuHotkey = 9002;
constexpr int kTrayMenuExit = 9003;
constexpr int kTrayMenuSettings = 9004;
constexpr int kTrayMenuUpdate = 9005;
constexpr int kTrayMenuAutoCopyTsv = 9006;

#ifndef MAPVK_VSC_TO_VK_EX
#define MAPVK_VSC_TO_VK_EX 3
#endif

// All customizable shortcuts (1 global + 7 in-app). Leaving a shortcut empty (vk == 0) disables
// it; setting a non-conflicting key combination enables it immediately — no separate toggle switch.
enum ShortcutId {
  kScGlobalClipboard = 0,
  kScOpenImage,
  kScPasteImage,
  kScStartRec,
  kScCancelOrClose,
  kScExportXlsx,
  kScCopyResult,
  kScFocusToken,
  kShortcutCount
};

struct ShortcutBinding {
  UINT mods = 0;
  UINT vk = 0;
  bool empty() const { return vk == 0; }
  bool matches(UINT m, UINT k) const { return vk != 0 && mods == m && vk == k; }
};

struct ShortcutMeta {
  const wchar_t* label;
  const wchar_t* regModsName;
  const wchar_t* regVkName;
  UINT defaultMods;
  UINT defaultVk;
  bool isGlobal;
};

constexpr ShortcutMeta kShortcutMeta[kShortcutCount] = {
    {L"识别剪贴板图片", L"HotkeyMods", L"HotkeyVk", MOD_CONTROL | MOD_WIN, 'V', true},
    {L"打开文件", L"ScOpenMods", L"ScOpenVk", MOD_CONTROL, 'O', false},
    {L"粘贴剪贴板截图", L"ScPasteMods", L"ScPasteVk", MOD_CONTROL, 'V', false},
    {L"开始识别", L"ScRunMods", L"ScRunVk", 0, VK_F5, false},
    {L"取消识别 / 关闭弹层", L"ScCancelMods", L"ScCancelVk", 0, VK_ESCAPE, false},
    {L"导出 XLSX", L"ScExportMods", L"ScExportVk", MOD_CONTROL, 'S', false},
    {L"复制单元格 / 整张表格", L"ScCopyMods", L"ScCopyVk", MOD_CONTROL, 'C', false},
    {L"聚焦云端 Token 输入框", L"ScTokenMods", L"ScTokenVk", MOD_CONTROL, 'T', false},
};

// Legacy registry value from earlier versions; read once for migration and removed on save.
constexpr const wchar_t* kLegacyHotkeyEnabledValue = L"HotkeyEnabled";
constexpr const wchar_t* kLegacyEnhanceValue = L"Enhance";
constexpr const wchar_t* kAutoCopyTsvValue = L"AutoCopyTsv";
constexpr const wchar_t* kAutoCopyTsvBackgroundValue = L"AutoCopyTsvBackground";
constexpr const wchar_t* kAutoRecognizeValue = L"AutoRecognize";
constexpr const wchar_t* kEnhanceCropMarginsValue = L"EnhanceCropMargins";
constexpr const wchar_t* kEnhanceInvertDarkModeValue = L"EnhanceInvertDarkMode";
constexpr const wchar_t* kEnhanceDeskewValue = L"EnhanceDeskew";
constexpr const wchar_t* kEnhanceRefineLowConfValue = L"EnhanceRefineLowConf";
constexpr const wchar_t* kEnhanceColorRulesValue = L"EnhanceColorRules";
constexpr const wchar_t* kEnhanceWatermarkValue = L"EnhanceWatermark";
constexpr const wchar_t* kEnhanceDenoiseSharpenValue = L"EnhanceDenoiseSharpen";
constexpr const wchar_t* kPreprocessModeValue = L"PreprocessMode";
constexpr const wchar_t* kXlsxSmartTypesValue = L"XlsxSmartTypes";
constexpr const wchar_t* kXlsxVisualStyleValue = L"XlsxVisualStyle";
constexpr const wchar_t* kCloseActionValue = L"CloseAction";
constexpr const wchar_t* kThemeModeValue = L"ThemeMode";
constexpr const wchar_t* kModelCachePolicyValue = L"ModelCachePolicy";
constexpr const wchar_t* kAutoCheckUpdateValue = L"AutoCheckUpdate";
constexpr const wchar_t* kTableAlgorithmValue = L"TableAlgorithm";
constexpr const wchar_t* kVlmDeviceValue = L"VlmDevice";
constexpr const wchar_t* kOcrDeviceValue = L"OcrDevice";
constexpr const wchar_t* kPdfTextLayerValue = L"PdfTextLayer";
constexpr const wchar_t* kPdfMergePagesValue = L"PdfMergePages";
constexpr const wchar_t* kPdfStripPageNoiseValue = L"PdfStripPageNoise";
constexpr const wchar_t* kPdfDpiValue = L"PdfDpi";

enum SettingsTab {
  kSettingsTabRecognition = 0,
  kSettingsTabEnhance = 1,
  kSettingsTabPdf = 2,
  kSettingsTabShortcuts = 3,
  kSettingsTabGeneral = 4,
  kSettingsTabCount = 5,
};

enum CloseActionMode {
  kCloseAsk = 0,
  kCloseMinimizeToTray = 1,
  kCloseExitDirect = 2,
};

enum ThemeModeSetting {
  kThemeFollowSystem = 0,
  kThemeLight = 1,
  kThemeDark = 2,
};

enum ModelCachePolicy {
  kModelCacheReleaseNow = 0,
  kModelCacheIdle5Min = 1,
  kModelCacheKeepResident = 2,
};

// Hit-test target IDs inside the Settings (设置) modal.
constexpr int kSetHitNone = 0;
constexpr int kSetHitClose = 1;
constexpr int kSetHitDone = 2;
constexpr int kSetHitResetAll = 3;
constexpr int kSetHitAutoCopyTsv = 4;
constexpr int kSetHitEnhanceCrop = 5;
constexpr int kSetHitXlsxSmartTypes = 6;
constexpr int kSetHitXlsxVisualStyle = 7;
constexpr int kSetHitAutoCheckUpdate = 8;

enum class UpdateDialogPhase {
  Idle = 0,
  Checking,
  Available,
  Downloading,
  Ready,
  UpToDate,
  Error,
};

constexpr int kUpdHitNone = 0;
constexpr int kUpdHitPrimary = 1;
constexpr int kUpdHitSecondary = 2;
constexpr int kUpdHitClose = 3;
constexpr int kUpdHitLink = 4;

constexpr int kInpHitNone = 0;
constexpr int kInpHitPrimary = 1;
constexpr int kInpHitSecondary = 2;
constexpr int kInpHitClose = 3;
constexpr int kInpHitEdit = 4;
constexpr int kInpHitReveal = 5;
constexpr int kSetHitEnhanceInvert = 9;
constexpr int kSetHitEnhanceDeskew = 10;
constexpr int kSetHitEnhanceRefine = 11;
constexpr int kSetHitEnhanceColorRules = 12;
constexpr int kSetHitAutoRecognize = 13;
constexpr int kSetHitEnhanceWatermark = 14;
constexpr int kSetHitAutoCopyTsvBackground = 15;
constexpr int kSetHitPdfTextLayer = 16;
constexpr int kSetHitPdfMergePages = 17;
constexpr int kSetHitPdfStripNoise = 18;
constexpr int kSetHitTabBase = 50;          // 50..54: left nav tabs
constexpr int kSetHitCloseActionBase = 60;  // 60..62: 3-way segmented control
constexpr int kSetHitThemeModeBase = 70;    // 70..72: 3-way segmented control
constexpr int kSetHitCachePolicyBase = 80;  // 80..82: 3-way segmented control
constexpr int kSetHitPdfDpiBase = 90;       // 90..92: 3-way segmented control (150/200/300 DPI)

struct EnhanceItemMeta {
  const wchar_t* shortLabel;
  const wchar_t* title;
  const wchar_t* subtitle;
  bool tr::EnhanceOptions::*field;
};

constexpr int kEnhanceItemCount = 6;
constexpr EnhanceItemMeta kEnhanceItems[kEnhanceItemCount] = {
    {L"去留白", L"纯色留白裁剪", L"裁掉四周占比 ≥ 8% 的纯色留白或壁纸", &tr::EnhanceOptions::cropMargins},
    {L"深色反色", L"深色模式反色", L"深色背景与浅色文字自动反色为浅色底", &tr::EnhanceOptions::invertDarkMode},
    {L"纠偏", L"轻微倾斜校正", L"检测 0.6°~15° 拍摄或截图倾斜并拉正", &tr::EnhanceOptions::deskew},
    {L"二次精识", L"低置信度二次识别", L"对低置信度文本区域扩边锐化后重识别", &tr::EnhanceOptions::refineLowConf},
    {L"彩色格线", L"彩色表格线检测", L"额外检测浅蓝、浅绿等低对比度彩色边框", &tr::EnhanceOptions::colorRules},
    {L"去水印", L"水印去除", L"识别前擦除覆盖在表格上的大面积半透明水印", &tr::EnhanceOptions::removeWatermark},
};

constexpr float kToggleSwitchW = 34.0f;
constexpr float kToggleSwitchH = 18.0f;
constexpr float kToggleSwitchPadR = 4.0f;
constexpr int kSetHitFieldBase = 100;
constexpr int kSetHitClearBase = 200;

// Hit-test target IDs inside the Quick Export Chooser (快捷键识别完成导出) popup.
constexpr int kExpHitNone = 0;
constexpr int kExpHitClose = 1;
constexpr int kExpHitViewResult = 2;
constexpr int kExpHitConfirm = 3;
constexpr int kExpHitOptionBase = 100;

enum ExportActionId {
  kExportCopyTsv = 0,
  kExportSendWps,
  kExportSaveXlsx,
  kExportOptionCount
};

constexpr UINT_PTR kAnimTimerId = 1;
constexpr UINT_PTR kCaretTimerId = 2;
constexpr UINT_PTR kModelIdleTimerId = 3;
constexpr UINT kModelIdleReleaseMs = 5 * 60 * 1000;  // free cached models after 5 min idle
constexpr wchar_t kClassName[] = L"TableRecFluentWindow";
// Result popup: its own top-level Fluent window so it never drags the main window along.
constexpr wchar_t kPopupClassName[] = L"TableRecResultPopup";
constexpr float kPi = 3.14159265358979323846f;

// DWM attributes (defined explicitly for compatibility with older Windows SDKs).
constexpr DWORD kDwmUseImmersiveDarkMode = 20;
constexpr DWORD kDwmWindowCornerPreference = 33;
constexpr DWORD kDwmSystemBackdropType = 38;
constexpr int kCornerRound = 2;          // DWMWCP_ROUND
constexpr int kBackdropMica = 2;         // DWMSBT_MAINWINDOW
constexpr int kBackdropAcrylic = 3;      // DWMSBT_TRANSIENTWINDOW

// Control IDs
constexpr int kCtrlOpenImage = 101;
constexpr int kCtrlPasteImage = 102;
constexpr int kCtrlComboStruct = 103;
constexpr int kCtrlComboDet = 104;
constexpr int kCtrlComboRec = 105;
constexpr int kCtrlComboSource = 118;
constexpr int kCtrlCloudTokenEdit = 119;
constexpr int kCtrlCloudTokenSave = 121;
constexpr int kCtrlResetModels = 106;
constexpr int kCtrlRunOrCancel = 107;
constexpr int kCtrlExportXlsx = 108;
constexpr int kCtrlCopyTable = 109;
constexpr int kCtrlZoomOut = 110;
constexpr int kCtrlZoomFit = 111;
constexpr int kCtrlZoomIn = 112;
constexpr int kCtrlThemeToggle = 113;
constexpr int kCtrlInfoClose = 114;
constexpr int kCtrlInfoCopy = 115;
constexpr int kCtrlSendToWps = 116;
constexpr int kCtrlPinToggle = 117;
constexpr int kCtrlAbout = 122;
constexpr int kCtrlSettings = 123;
constexpr int kCtrlCheckUpdate = 124;
constexpr int kCtrlZoom100 = 125;
constexpr int kCtrlTencentIdEdit = 126;
constexpr int kCtrlTencentKeyEdit = 127;
constexpr int kCtrlTencentSave = 128;
constexpr int kCtrlTablePrev = 129;
constexpr int kCtrlTableNext = 130;
constexpr int kCtrlTableZoomOut = 131;
constexpr int kCtrlTableZoomFit = 132;
constexpr int kCtrlTableZoom100 = 133;
constexpr int kCtrlTableZoomIn = 134;
constexpr int kCtrlToggleAutoCopy = 136;
constexpr int kCtrlEnhanceChipBase = 137;  // 137..142: direct 1-click enhance toggle chips
constexpr int kCtrlEnhanceClear = 143;     // reset all enhance chips to off
constexpr int kCtrlClearImage = 144;       // clear current image and recognition result
constexpr int kCtrlComboAlgorithm = 145;   // table algorithm selector (Self / MinerU Basic / Standard / Advanced)
constexpr int kCtrlComboVlmDevice = 146;   // VLM execution device selector (Auto / GPU / CPU)
constexpr int kCtrlPdfPrev = 147;          // previous PDF preview page
constexpr int kCtrlPdfNext = 148;          // next PDF preview page
constexpr int kCtrlPdfPageJump = 149;      // current/total PDF page button -> jump dialog
constexpr int kCtrlPdfRangeEdit = 150;     // PDF page-range edit box (e.g. "1-3,5")
constexpr int kCtrlPdfRangeCurrent = 151;  // 1-click toggle for current preview page
constexpr int kCtrlPdfChipTextLayer = 152; // PDF native text-layer preference chip
constexpr int kCtrlPdfChipMerge = 153;     // PDF cross-page merge chip
constexpr int kCtrlPdfChipStripNoise = 154;// PDF strip page-number/footer noise chip
constexpr int kCtrlComboOcrDevice = 155;   // Paddle/PP-OCR execution device selector (Auto / GPU / CPU)
constexpr int kCtrlComboPreprocessMode = 156;  // 1-click enhance preset template picker
constexpr int kCtrlEnhanceAuto = 157;          // standalone smart-auto preprocessing toggle chip

// Unified Fluent UI design tokens
constexpr float kGridGutterW = 42.0f;
constexpr float kGridColHeaderH = 26.0f;
constexpr float kGridDefaultRowH = 30.0f;
constexpr float kGridSbSize = 10.0f;
constexpr float kTableZoomMin = 0.25f;
constexpr float kTableZoomMax = 4.0f;
constexpr float kRadiusCard = 10.0f;
constexpr float kRadiusCtrl = 6.0f;
constexpr float kRadiusInfoBar = 8.0f;
constexpr float kRadiusModal = 10.0f;

// ---------------------------------------------------------------------------
// Utility Helpers
// ---------------------------------------------------------------------------
template <typename T>
void release(T*& p) {
  if (p) {
    p->Release();
    p = nullptr;
  }
}

D2D1_COLOR_F rgba(int r, int g, int b, float a = 1.0f) {
  return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

D2D1_COLOR_F lerpColor(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b, float t) {
  t = std::clamp(t, 0.0f, 1.0f);
  return D2D1::ColorF(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t,
                      a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t);
}

D2D1_COLOR_F adjustLuminance(const D2D1_COLOR_F& c, float factor) {
  return D2D1::ColorF(std::clamp(c.r * factor, 0.0f, 1.0f),
                      std::clamp(c.g * factor, 0.0f, 1.0f),
                      std::clamp(c.b * factor, 0.0f, 1.0f), c.a);
}

bool ptInRect(const D2D1_RECT_F& r, float x, float y) {
  return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

std::wstring utf8ToWide(const std::string& s) {
  if (s.empty()) return L"";
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  if (n <= 0) return L"";
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
  return w;
}

std::string wideToUtf8(const std::wstring& w) {
  if (w.empty()) return "";
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  if (n <= 0) return "";
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
  return s;
}

// Secrets are stored per user as DPAPI-protected blobs under one registry key.
constexpr const wchar_t* kSettingsKey = L"Software\\PPTableOCR";
constexpr const wchar_t* kTokenValue = L"CloudToken";
constexpr const wchar_t* kTencentIdValue = L"TencentSecretId";
constexpr const wchar_t* kTencentKeyValue = L"TencentSecretKey";

std::string loadSecret(const wchar_t* valueName) {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, KEY_READ, &key) != ERROR_SUCCESS)
    return {};
  DWORD type = 0, size = 0;
  if (RegQueryValueExW(key, valueName, nullptr, &type, nullptr, &size) != ERROR_SUCCESS ||
      type != REG_BINARY || size == 0) {
    RegCloseKey(key);
    return {};
  }
  std::vector<BYTE> blob(size);
  if (RegQueryValueExW(key, valueName, nullptr, nullptr, blob.data(), &size) != ERROR_SUCCESS) {
    RegCloseKey(key);
    return {};
  }
  RegCloseKey(key);

  DATA_BLOB in{(DWORD)size, blob.data()};
  DATA_BLOB out{};
  if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
    return {};
  std::string token((const char*)out.pbData, out.cbData);
  LocalFree(out.pbData);
  return token;
}

bool saveSecret(const wchar_t* valueName, const std::string& secret) {
  HKEY key = nullptr;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, nullptr, 0, KEY_WRITE, nullptr, &key,
                      nullptr) != ERROR_SUCCESS)
    return false;
  bool ok = true;
  if (secret.empty()) {
    RegDeleteValueW(key, valueName);
  } else {
    DATA_BLOB in{(DWORD)secret.size(), (BYTE*)secret.data()};
    DATA_BLOB out{};
    if (CryptProtectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
      ok = RegSetValueExW(key, valueName, 0, REG_BINARY, out.pbData, out.cbData) == ERROR_SUCCESS;
      LocalFree(out.pbData);
    } else {
      ok = false;
    }
  }
  RegCloseKey(key);
  return ok;
}

std::string loadCloudToken() { return loadSecret(kTokenValue); }
bool saveCloudToken(const std::string& token) { return saveSecret(kTokenValue, token); }

std::wstring trimWide(const std::wstring& s) {
  size_t a = 0;
  while (a < s.size() && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) ++a;
  size_t b = s.size();
  while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) --b;
  return s.substr(a, b - a);
}

int pdfDpiToSegIndex(int dpi) {
  if (dpi <= 175) return 0;
  if (dpi >= 250) return 2;
  return 1;
}

int segIndexToPdfDpi(int idx) {
  if (idx == 0) return 150;
  if (idx == 2) return 300;
  return 200;
}

std::wstring fileNameFromPath(const std::wstring& path) {
  size_t pos = path.find_last_of(L"\\/");
  return pos == std::wstring::npos ? path : path.substr(pos + 1);
}

bool isSupportedImagePath(const std::wstring& path) {
  size_t dot = path.find_last_of(L'.');
  if (dot == std::wstring::npos) return false;
  std::wstring ext = path.substr(dot);
  for (wchar_t& ch : ext) ch = (wchar_t)towlower(ch);
  return ext == L".png" || ext == L".jpg" || ext == L".jpeg" || ext == L".bmp" ||
         ext == L".webp" || ext == L".tif" || ext == L".tiff" || ext == L".pdf";
}

// ---------------------------------------------------------------------------
// Fluent Theme & Windows Accent Color
// ---------------------------------------------------------------------------
struct Theme {
  // Surfaces
  D2D1_COLOR_F windowFallback;
  D2D1_COLOR_F cardFill;
  D2D1_COLOR_F cardFillSecondary;
  D2D1_COLOR_F cardStroke;
  D2D1_COLOR_F divider;
  D2D1_COLOR_F flyoutFill;
  D2D1_COLOR_F flyoutStroke;
  D2D1_COLOR_F modalFill;
  D2D1_COLOR_F modalCardFill;
  D2D1_COLOR_F modalFooterFill;
  D2D1_COLOR_F modalRailFill;
  D2D1_COLOR_F modalScrim;
  D2D1_COLOR_F segTrackFill;

  // Text
  D2D1_COLOR_F textPrimary;
  D2D1_COLOR_F textSecondary;
  D2D1_COLOR_F textTertiary;
  D2D1_COLOR_F textDisabled;
  D2D1_COLOR_F textOnAccent;

  // Accent
  D2D1_COLOR_F accent;
  D2D1_COLOR_F accentHover;
  D2D1_COLOR_F accentPressed;
  D2D1_COLOR_F accentSubtle;

  // Controls
  D2D1_COLOR_F ctrlFill;
  D2D1_COLOR_F ctrlHover;
  D2D1_COLOR_F ctrlPressed;
  D2D1_COLOR_F ctrlDisabled;
  D2D1_COLOR_F ctrlStroke;
  D2D1_COLOR_F ctrlStrokeBottom;
  D2D1_COLOR_F subtleHover;
  D2D1_COLOR_F subtlePressed;

  // DataGrid
  D2D1_COLOR_F gridHeaderFill;
  D2D1_COLOR_F gridRowAlt;
  D2D1_COLOR_F gridRowHover;
  D2D1_COLOR_F gridLine;
  D2D1_COLOR_F scrollThumb;
  D2D1_COLOR_F scrollThumbHover;

  // Semantic (InfoBar / Danger / Caption Close)
  D2D1_COLOR_F infoBg, infoAccent;
  D2D1_COLOR_F warnBg, warnAccent;
  D2D1_COLOR_F successBg, successAccent;
  D2D1_COLOR_F errorBg, errorAccent;
  D2D1_COLOR_F closeHover;
};

bool systemUsesDarkMode() {
  HKEY key = nullptr;
  bool dark = false;
  if (RegOpenKeyExW(HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", 0,
                    KEY_READ, &key) == ERROR_SUCCESS) {
    DWORD value = 1, size = sizeof(value), type = 0;
    if (RegQueryValueExW(key, L"AppsUseLightTheme", nullptr, &type, (LPBYTE)&value, &size) ==
            ERROR_SUCCESS &&
        type == REG_DWORD) {
      dark = (value == 0);
    }
    RegCloseKey(key);
  }
  return dark;
}

D2D1_COLOR_F queryWindowsAccent(bool dark) {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\DWM", 0, KEY_READ, &key) ==
      ERROR_SUCCESS) {
    DWORD abgr = 0, size = sizeof(abgr), type = 0;
    if (RegQueryValueExW(key, L"AccentColor", nullptr, &type, (LPBYTE)&abgr, &size) ==
            ERROR_SUCCESS &&
        type == REG_DWORD) {
      RegCloseKey(key);
      float r = (abgr & 0xFF) / 255.0f;
      float g = ((abgr >> 8) & 0xFF) / 255.0f;
      float b = ((abgr >> 16) & 0xFF) / 255.0f;
      float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
      if (dark && lum < 0.42f) {
        r = std::min(1.0f, r * 0.65f + 0.35f);
        g = std::min(1.0f, g * 0.65f + 0.35f);
        b = std::min(1.0f, b * 0.65f + 0.35f);
      } else if (!dark && lum > 0.52f) {
        r *= 0.72f;
        g *= 0.72f;
        b *= 0.72f;
      }
      return D2D1::ColorF(r, g, b, 1.0f);
    }
    RegCloseKey(key);
  }
  return dark ? rgba(96, 205, 255) : rgba(0, 103, 192);
}

Theme buildTheme(bool dark) {
  Theme t{};
  D2D1_COLOR_F acc = queryWindowsAccent(dark);
  float accLum = 0.2126f * acc.r + 0.7152f * acc.g + 0.0722f * acc.b;

  if (!dark) {
    t.windowFallback = rgba(243, 243, 243, 1.0f);
    t.cardFill = rgba(255, 255, 255, 0.76f);
    t.cardFillSecondary = rgba(249, 249, 249, 0.65f);
    t.cardStroke = rgba(0, 0, 0, 0.075f);
    t.divider = rgba(0, 0, 0, 0.065f);
    t.flyoutFill = rgba(252, 252, 252, 0.98f);
    t.flyoutStroke = rgba(0, 0, 0, 0.12f);
    t.modalFill = rgba(249, 249, 249, 0.99f);
    t.modalCardFill = rgba(255, 255, 255, 0.92f);
    t.modalFooterFill = rgba(243, 243, 243, 0.99f);
    t.modalRailFill = rgba(243, 243, 243, 0.99f);
    t.modalScrim = rgba(0, 0, 0, 0.26f);
    t.segTrackFill = rgba(0, 0, 0, 0.045f);

    t.textPrimary = rgba(26, 26, 26, 0.94f);
    t.textSecondary = rgba(26, 26, 26, 0.62f);
    t.textTertiary = rgba(26, 26, 26, 0.45f);
    t.textDisabled = rgba(26, 26, 26, 0.36f);
    t.textOnAccent = (accLum > 0.55f) ? rgba(0, 0, 0, 0.92f) : rgba(255, 255, 255, 1.0f);

    t.accent = acc;
    t.accentHover = adjustLuminance(acc, 0.91f);
    t.accentPressed = adjustLuminance(acc, 0.80f);
    t.accentSubtle = D2D1::ColorF(acc.r, acc.g, acc.b, 0.10f);

    t.ctrlFill = rgba(255, 255, 255, 0.78f);
    t.ctrlHover = rgba(249, 249, 249, 0.92f);
    t.ctrlPressed = rgba(242, 242, 242, 0.72f);
    t.ctrlDisabled = rgba(249, 249, 249, 0.36f);
    t.ctrlStroke = rgba(0, 0, 0, 0.08f);
    t.ctrlStrokeBottom = rgba(0, 0, 0, 0.17f);
    t.subtleHover = rgba(0, 0, 0, 0.045f);
    t.subtlePressed = rgba(0, 0, 0, 0.075f);

    t.gridHeaderFill = rgba(247, 247, 249, 0.95f);
    t.gridRowAlt = rgba(0, 0, 0, 0.018f);
    t.gridRowHover = rgba(0, 0, 0, 0.038f);
    t.gridLine = rgba(0, 0, 0, 0.065f);
    t.scrollThumb = rgba(0, 0, 0, 0.28f);
    t.scrollThumbHover = rgba(0, 0, 0, 0.48f);

    t.infoBg = rgba(240, 246, 255, 0.92f);
    t.infoAccent = rgba(0, 103, 192, 1.0f);
    t.warnBg = rgba(255, 244, 206, 0.95f);
    t.warnAccent = rgba(157, 93, 0, 1.0f);
    t.successBg = rgba(223, 246, 221, 0.95f);
    t.successAccent = rgba(15, 123, 15, 1.0f);
    t.errorBg = rgba(253, 231, 233, 0.95f);
    t.errorAccent = rgba(196, 43, 28, 1.0f);
    t.closeHover = rgba(196, 43, 28, 1.0f);
  } else {
    t.windowFallback = rgba(32, 32, 32, 1.0f);
    t.cardFill = rgba(255, 255, 255, 0.055f);
    t.cardFillSecondary = rgba(255, 255, 255, 0.035f);
    t.cardStroke = rgba(255, 255, 255, 0.08f);
    t.divider = rgba(255, 255, 255, 0.08f);
    t.flyoutFill = rgba(44, 44, 44, 0.98f);
    t.flyoutStroke = rgba(255, 255, 255, 0.11f);
    t.modalFill = rgba(39, 39, 39, 0.99f);
    t.modalCardFill = rgba(255, 255, 255, 0.055f);
    t.modalFooterFill = rgba(32, 32, 32, 0.99f);
    t.modalRailFill = rgba(32, 32, 32, 0.99f);
    t.modalScrim = rgba(0, 0, 0, 0.45f);
    t.segTrackFill = rgba(0, 0, 0, 0.28f);

    t.textPrimary = rgba(255, 255, 255, 0.95f);
    t.textSecondary = rgba(255, 255, 255, 0.72f);
    t.textTertiary = rgba(255, 255, 255, 0.52f);
    t.textDisabled = rgba(255, 255, 255, 0.36f);
    t.textOnAccent = (accLum > 0.45f) ? rgba(0, 0, 0, 0.92f) : rgba(255, 255, 255, 1.0f);

    t.accent = acc;
    t.accentHover = adjustLuminance(acc, 0.92f);
    t.accentPressed = adjustLuminance(acc, 0.80f);
    t.accentSubtle = D2D1::ColorF(acc.r, acc.g, acc.b, 0.16f);

    t.ctrlFill = rgba(255, 255, 255, 0.065f);
    t.ctrlHover = rgba(255, 255, 255, 0.095f);
    t.ctrlPressed = rgba(255, 255, 255, 0.04f);
    t.ctrlDisabled = rgba(255, 255, 255, 0.035f);
    t.ctrlStroke = rgba(255, 255, 255, 0.09f);
    t.ctrlStrokeBottom = rgba(255, 255, 255, 0.06f);
    t.subtleHover = rgba(255, 255, 255, 0.065f);
    t.subtlePressed = rgba(255, 255, 255, 0.04f);

    t.gridHeaderFill = rgba(46, 46, 48, 0.94f);
    t.gridRowAlt = rgba(255, 255, 255, 0.022f);
    t.gridRowHover = rgba(255, 255, 255, 0.055f);
    t.gridLine = rgba(255, 255, 255, 0.075f);
    t.scrollThumb = rgba(255, 255, 255, 0.30f);
    t.scrollThumbHover = rgba(255, 255, 255, 0.52f);

    t.infoBg = rgba(37, 52, 68, 0.92f);
    t.infoAccent = rgba(96, 205, 255, 1.0f);
    t.warnBg = rgba(67, 53, 25, 0.95f);
    t.warnAccent = rgba(252, 225, 0, 1.0f);
    t.successBg = rgba(57, 61, 27, 0.95f);
    t.successAccent = rgba(108, 203, 95, 1.0f);
    t.errorBg = rgba(68, 39, 38, 0.95f);
    t.errorAccent = rgba(255, 153, 164, 1.0f);
    t.closeHover = rgba(196, 43, 28, 1.0f);
  }
  return t;
}

// ---------------------------------------------------------------------------
// Model Choices (loaded from resources/config.json; see g_config)
// ---------------------------------------------------------------------------
using ModelChoice = tr::Choice;

// Index of the item flagged `default` in config.json, else 0.
int defaultChoiceIndex(const ModelChoice* items, int count) {
  for (int i = 0; items && i < count; ++i)
    if (items[i].isDefault) return i;
  return 0;
}

// ---------------------------------------------------------------------------
// UI Control Model & State
// ---------------------------------------------------------------------------
enum class CtrlKind { Button, Combo, Edit, Toggle, Chip };
enum class BtnVariant { Standard, Accent, Subtle, Danger };
enum class IconKind {
  None,
  OpenFolder,
  Clipboard,
  Play,
  Stop,
  Export,
  Copy,
  Reset,
  ZoomIn,
  ZoomOut,
  ZoomFit,
  ChevronLeft,
  ChevronRight,
  Sun,
  Moon,
  Close,
  Pin,
  Info,
  Eye,
  EyeOff,
  Check,
  Settings,
  GitHub,
  GitHubUpdate,
  TrayMinimize,
  PowerExit,
  Spreadsheet,
  Sliders,
  Keyboard,
  Document,
};

struct ExportOptionMeta {
  const wchar_t* title;
  const wchar_t* subtitle;
  IconKind icon;
  const wchar_t* shortcutKey;
};

constexpr ExportOptionMeta kExportOptions[kExportOptionCount] = {
    {L"复制表格 (TSV)", L"复制到剪贴板，可直接粘贴到 Excel / WPS", IconKind::Copy, L"1"},
    {L"写入 WPS", L"直接写入当前 WPS 工作表并自动调整列宽", IconKind::Spreadsheet, L"2"},
    {L"导出 XLSX", L"保存为标准 Excel (.xlsx) 工作簿文件", IconKind::Export, L"3"},
};

struct Ctrl {
  int id = 0;
  CtrlKind kind = CtrlKind::Button;
  BtnVariant variant = BtnVariant::Standard;
  IconKind icon = IconKind::None;
  D2D1_RECT_F rect{};
  std::wstring label;
  std::wstring captionLabel;
  std::wstring tooltip;
  const ModelChoice* items = nullptr;
  int itemCount = 0;
  int sel = 0;
  bool enabled = true;
  bool visible = true;
  bool checked = false;  // toggled-on state (e.g. always-on-top pin)
  std::wstring text;     // Edit contents
  std::wstring placeholder;  // shown when text is empty
  bool focused = false;
  int caret = 0;
  bool masked = true;
  bool revealable = true;  // show the eye glyph / allow toggling the mask
  bool eyeHot = false;   // pointer over the inline reveal glyph
  bool hot = false;
  bool down = false;
  float hoverAnim = 0.0f;
};

enum class InfoSeverity { None, Info, Warning, Success, Error };

struct InfoBarState {
  InfoSeverity severity = InfoSeverity::None;
  std::wstring message;
  bool visible() const { return severity != InfoSeverity::None && !message.empty(); }
};

enum class ProgressPhase { None, ModelDownload, Recognition };

struct ProgressUpdate {
  int pct = -1;
  ProgressPhase phase = ProgressPhase::Recognition;
  std::wstring stage;
};

struct Layout {
  D2D1_RECT_F titleBar{};
  D2D1_RECT_F capMin{}, capMax{}, capClose{};
  D2D1_RECT_F sidebar{};
  D2D1_RECT_F modelCard{};
  float modelOptionsDividerY = 0.0f;
  D2D1_RECT_F infoBar{};
  D2D1_RECT_F previewCard{};
  D2D1_RECT_F previewHeader{};
  D2D1_RECT_F previewPdfBar{};
  D2D1_RECT_F previewPdfRangeLabel{};
  D2D1_RECT_F previewCanvas{};
  D2D1_RECT_F previewClickZone{};
  D2D1_RECT_F previewZoomDock{};
  D2D1_RECT_F previewPageDock{};
  float previewActionDividerX = 0.0f;
  D2D1_RECT_F splitter{};
  D2D1_RECT_F tableCard{};
  D2D1_RECT_F tableHeader{};
  D2D1_RECT_F tableBody{};
  D2D1_RECT_F enhanceHeader{};
  D2D1_RECT_F comboPopup{};
};

class FluentDropTarget;

// A standalone DirectComposition-composed surface (its own top-level window + swap chain).
// Used by the result popup so it draws through the shared D2D helpers without touching the
// main window.
struct CompSurface {
  HWND hwnd = nullptr;
  IDXGISwapChain1* swapChain = nullptr;
  IDCompositionTarget* dcompTarget = nullptr;
  IDCompositionVisual* dcompVisual = nullptr;
  ID2D1DeviceContext* dc = nullptr;
  ID2D1Bitmap1* bmp = nullptr;
  ID2D1SolidColorBrush* brush = nullptr;
  UINT w = 0, h = 0;
  float dpi = 96.0f;
  float surfaceDpi = 0.0f;

  void releaseAll() {
    if (dc) dc->SetTarget(nullptr);
    release(bmp);
    release(swapChain);
    release(brush);
    release(dcompVisual);
    release(dcompTarget);
    release(dc);
  }
};

struct AppState {
  HWND hwnd = nullptr;
  float dpi = 96.0f;
  D2D1_SIZE_F clientDip{};
  UINT surfaceW = 0, surfaceH = 0;
  float surfaceDpi = 0.0f;

  bool dark = false;
  bool manualThemeOverride = false;
  bool alwaysOnTop = false;
  bool micaActive = false;
  bool windowActive = true;
  bool trackingMouse = false;
  Theme theme{};

  // Direct3D / Direct2D / DirectComposition
  ID3D11Device* d3dDevice = nullptr;
  IDXGIDevice* dxgiDevice = nullptr;
  IDXGIFactory2* dxgiFactory = nullptr;
  IDXGISwapChain1* swapChain = nullptr;
  ID2D1Factory1* d2dFactory = nullptr;
  ID2D1Device* d2dDevice = nullptr;
  ID2D1DeviceContext* dc = nullptr;
  IDCompositionDevice* dcompDevice = nullptr;
  IDCompositionTarget* dcompTarget = nullptr;
  IDCompositionVisual* dcompVisual = nullptr;
  ID2D1Bitmap1* backBufferBmp = nullptr;
  ID2D1SolidColorBrush* brush = nullptr;
  ID2D1StrokeStyle* roundStroke = nullptr;
  ID2D1StrokeStyle* dashStroke = nullptr;

  // DirectWrite
  IDWriteFactory* dwrite = nullptr;
  IDWriteTextFormat* fmtTitle = nullptr;
  IDWriteTextFormat* fmtDialogTitle = nullptr;
  IDWriteTextFormat* fmtSection = nullptr;
  IDWriteTextFormat* fmtBody = nullptr;
  IDWriteTextFormat* fmtBodyStrong = nullptr;
  IDWriteTextFormat* fmtBodyCenter = nullptr;
  IDWriteTextFormat* fmtCellWrap = nullptr;
  IDWriteTextFormat* fmtCellWrapCenter = nullptr;
  IDWriteTextFormat* fmtCellZoom = nullptr;
  IDWriteTextFormat* fmtCellZoomCenter = nullptr;
  float cachedTableFontZoom = 0.0f;
  IDWriteTextFormat* fmtCaption = nullptr;
  IDWriteTextFormat* fmtCaptionWrapCenter = nullptr;
  IDWriteTextFormat* fmtMicro = nullptr;
  IDWriteInlineObject* ellipsisSign = nullptr;

  // WIC & Preview Image
  IWICImagingFactory* wic = nullptr;
  ID2D1Bitmap* previewBmp = nullptr;
  std::wstring imagePath;
  std::wstring tempClipboardFile;
  struct PdfCachedPage {
    int pageIndex = 0;
    ID2D1Bitmap* bmp = nullptr;
    UINT pixelW = 0;
    UINT pixelH = 0;
  };
  static constexpr size_t kMaxPdfPreviewCache = 8;
  std::shared_ptr<tr::PdfDoc> pdfDoc;     // open PDF handle kept for multi-page preview
  int pdfPageCount = 0;                   // >0 when current file is a PDF
  int pdfCurrentPage = 0;                 // 0-based page index currently shown in preview
  int pdfLoadingPage = -1;                // 0-based page index rendering async (-1 = idle)
  uint64_t pdfRenderGen = 0;              // invalidates stale async page-render completions
  std::shared_ptr<std::atomic<bool>> pdfRenderCancel;
  std::thread pdfRenderWorker;
  std::vector<PdfCachedPage> pdfPageCache;  // bounded LRU cache of rendered PDF preview pages
  std::wstring pdfPassword;               // cached password for current encrypted PDF
  tr::PdfOptions pdfOpts;                 // PDF rasterization / page-range / merge options
  UINT imgPixelW = 0, imgPixelH = 0;
  float previewZoom = 1.0f;
  bool previewFitMode = true;
  float previewPanX = 0.0f, previewPanY = 0.0f;
  bool panningPreview = false;
  POINT panStartPt{};
  float panStartX = 0.0f, panStartY = 0.0f;

  // Drag & Drop and centered empty-preview click zone hover state
  FluentDropTarget* dropTarget = nullptr;
  bool dragOver = false;
  bool previewClickHot = false;
  float previewClickAnim = 0.0f;

  // Vertical Splitter (between middle preview and right result table)
  float splitRatio = 0.46f;
  bool splitterHot = false;
  bool splitterDragging = false;

  // Controls
  std::vector<Ctrl> controls;
  int hotCtrl = -1;
  int activeCtrl = -1;
  int openCombo = -1;
  float comboScrollY = 0.0f;
  float comboMaxScrollY = 0.0f;
  int focusEdit = -1;
  bool caretPhase = true;
  int hotPopupItem = -1;
  int hotCaptionBtn = 0;  // 0=none, 1=min, 2=max, 3=close
  InfoBarState infoBar;

  // System tray, global hotkey, and the close-confirmation modal.
  NOTIFYICONDATAW trayIcon{};
  bool trayAdded = false;
  bool hotkeyRegistered = false;
  ShortcutBinding shortcuts[kShortcutCount]{};  // configurable, persisted to the registry
  bool autoCopyTsv = false;               // copy TSV after an in-window recognition
  bool autoCopyTsvBackground = false;     // copy TSV after a hotkey/tray (background) recognition
  bool autoRecognize = false;             // start recognition automatically after loading an image
  tr::EnhanceOptions enhance;             // granular capture enhancements
  tr::TableAlgorithm tableAlgorithm = tr::TableAlgorithm::MinerU;  // 0=self, 1=basic, 2=standard, 3=advanced
  tr::VlmDevice vlmDevice = tr::VlmDevice::Auto;                   // 0=auto, 1=gpu, 2=cpu
  tr::OcrDevice ocrDevice = tr::OcrDevice::Auto;                   // 0=auto, 1=gpu, 2=cpu
  bool xlsxSmartTypes = false;            // write numbers/percentages/amounts as native numbers
  bool xlsxVisualStyle = false;           // borders, shaded bold header, alignment & wrapping
  int closeAction = kCloseAsk;            // 0=ask, 1=minimize to tray, 2=exit directly
  int themeMode = kThemeFollowSystem;     // 0=system, 1=light, 2=dark
  int modelCachePolicy = kModelCacheIdle5Min;  // 0=release immediately, 1=5 min, 2=resident
  bool autoCheckUpdate = true;            // check GitHub updates automatically on startup
  bool showExportDialogAfterRun = false;  // hotkey flow: open export chooser modal on done
  bool hotkeyTriggeredFromTray = false;   // true if main window was hidden/minimized on hotkey
  bool firstTrayTipShown = false;
  bool closeDialogOpen = false;
  int closeDialogHot = 0;          // 1 = 最小化到托盘, 2 = 完全退出, 3 = 关闭按钮, 0 = none
  int closeDialogDown = 0;
  D2D1_RECT_F closeDialogRect{};
  D2D1_RECT_F closeDialogMinBtn{};
  D2D1_RECT_F closeDialogExitBtn{};
  D2D1_RECT_F closeDialogCloseBtn{};

  // Unified in-app Fluent input modal (PDF password / page jump).
  struct InputModalState {
    bool open = false;
    bool done = false;
    bool accepted = false;
    bool masked = false;
    bool revealable = false;
    bool numericOnly = false;
    bool hasRange = false;
    int minInt = 1;
    int maxInt = 1;
    bool selectAll = false;
    int caret = 0;
    int hot = kInpHitNone;
    int down = kInpHitNone;
    IconKind headerIcon = IconKind::Document;
    std::wstring title;
    std::wstring message;
    std::wstring placeholder;
    std::wstring errorMsg;
    std::wstring primaryLabel;
    std::wstring secondaryLabel;
    std::wstring text;
    D2D1_RECT_F rect{};
    D2D1_RECT_F closeBtn{};
    D2D1_RECT_F editRect{};
    D2D1_RECT_F revealRect{};
    D2D1_RECT_F primaryBtn{};
    D2D1_RECT_F secondaryBtn{};
  } inputModal;

  // Independent result popup (its own top-level Fluent window, never the main window).
  bool resultPopupOpen = false;
  bool popupReturnToTray = false;
  bool popupMicaActive = false;
  bool popupActive = true;
  HWND popupHwnd = nullptr;
  CompSurface popupSurface{};
  bool popupTrackingMouse = false;
  int popupHot = kExpHitNone;
  int popupDown = kExpHitNone;
  int popupSelected = 0;
  D2D1_RECT_F popupRect{};
  D2D1_RECT_F popupInfoBarRect{};
  D2D1_RECT_F popupCardRect{};
  D2D1_RECT_F popupCloseBtn{};
  D2D1_RECT_F popupViewBtn{};
  D2D1_RECT_F popupConfirmBtn{};
  D2D1_RECT_F popupOptionRects[kExportOptionCount]{};

  // Settings (设置) modal with left navigation categories.
  bool settingsOpen = false;
  int settingsTab = kSettingsTabRecognition;
  int capturingSlot = -1;          // >= 0: armed to capture shortcut for this ShortcutId
  UINT capturingMods = 0;          // live held modifiers while capturing
  std::wstring hotkeyError;        // inline validation message
  int settingsHot = kSetHitNone;
  int settingsDown = kSetHitNone;
  D2D1_RECT_F settingsRect{};
  float settingsNavRight = 0.0f;
  float settingsFooterTop = 0.0f;
  D2D1_RECT_F settingsTabRects[kSettingsTabCount]{};
  // Tab 0: 识别与导出
  D2D1_RECT_F settingsAutoCopyRect{};
  D2D1_RECT_F settingsAutoCopyBackgroundRect{};
  D2D1_RECT_F settingsAutoRecognizeRect{};
  D2D1_RECT_F settingsXlsxSmartRect{};
  D2D1_RECT_F settingsXlsxStyleRect{};
  // Tab 1: 图像增强
  D2D1_RECT_F settingsEnhanceCropRect{};
  D2D1_RECT_F settingsEnhanceInvertRect{};
  D2D1_RECT_F settingsEnhanceDeskewRect{};
  D2D1_RECT_F settingsEnhanceWatermarkRect{};
  D2D1_RECT_F settingsEnhanceRefineRect{};
  D2D1_RECT_F settingsEnhanceColorRulesRect{};
  // Tab 2: PDF 文档
  D2D1_RECT_F settingsPdfTextLayerRect{};
  D2D1_RECT_F settingsPdfMergeRect{};
  D2D1_RECT_F settingsPdfStripNoiseRect{};
  D2D1_RECT_F settingsPdfDpiCardRect{};
  D2D1_RECT_F settingsPdfDpiSegRects[3]{};
  // Tab 3: 快捷键
  D2D1_RECT_F settingsFieldRects[kShortcutCount]{};
  D2D1_RECT_F settingsClearRects[kShortcutCount]{};
  // Tab 3: 常规
  D2D1_RECT_F settingsCloseCardRect{};
  D2D1_RECT_F settingsCloseSegRects[3]{};
  D2D1_RECT_F settingsThemeCardRect{};
  D2D1_RECT_F settingsThemeSegRects[3]{};
  D2D1_RECT_F settingsCacheCardRect{};
  D2D1_RECT_F settingsCacheSegRects[3]{};
  D2D1_RECT_F settingsAutoUpdateRect{};
  // Shared footer/header buttons
  D2D1_RECT_F settingsResetBtn{};
  D2D1_RECT_F settingsDoneBtn{};
  D2D1_RECT_F settingsCloseBtn{};

  // Result DataGrid: `tables` holds every detected table; `grid`/`spans`/... are a
  // working copy of the active table so the existing drawing/selection code is unchanged.
  std::vector<tr::TableResult> tables;
  int activeTable = 0;
  std::vector<std::vector<std::string>> grid;
  std::vector<std::vector<tr::CellSpan>> spans;  // merged ranges; empty when none
  tr::SheetLayout sheetLayout;                   // column/row sizes matching the image
  std::vector<float> rawColPx;                   // exact column widths from structure model
  std::vector<float> rawRowPx;                   // exact row heights from structure model
  std::vector<float> colWidths;
  std::vector<float> rowHeights;
  float tableZoom = 1.0f;
  bool tableFitMode = false;
  float scrollY = 0.0f;
  float scrollX = 0.0f;
  float maxScrollY = 0.0f;
  float maxScrollX = 0.0f;
  int hoverRow = -1;
  int hoverCol = -1;
  int selRow = -1, selCol = -1;
  D2D1_RECT_F vThumbRect{}, hThumbRect{};
  bool vThumbHot = false, vThumbDown = false;
  bool hThumbHot = false, hThumbDown = false;
  float thumbDragOffset = 0.0f;

  // Recognition progress & animations
  bool busy = false;
  ProgressPhase progressPhase = ProgressPhase::None;
  int progressPct = 0;
  float animProgressPct = 0.0f;
  std::wstring progressStage;
  float ringPhase = 0.0f;
  bool indeterminate = false;
  bool animTimerRunning = false;

  // Worker
  std::thread worker;
  std::atomic<bool> cancel{false};

  // WPS COM write runs off the UI thread: a busy WPS instance can block an
  // automation call for seconds, which would freeze the window.
  std::thread wpsWriter;
  bool wpsWriting = false;
  bool wpsReturnToTray = false;
  std::wstring modelsDir;
  std::wstring autoExportPath;

  // Persistent recognizer so repeat runs skip the 1.4-2.2 s model load. Guarded by
  // recMutex; rebuilt when the selected models or backend change, released after a
  // period of inactivity to give the memory back.
  std::unique_ptr<tr::Recognizer> cachedRec;
  tr::ModelDirs cachedDirs;
  std::mutex recMutex;

  // GitHub config & software update worker + interactive update dialog state.
  std::thread updater;
  std::atomic<bool> updateCancel{false};
  bool updateChecking = false;
  bool updateDownloading = false;
  bool updateManualCheck = false;
  bool updateConfigUpdated = false;
  bool relaunchAfterUpdate = false;
  bool updateDialogOpen = false;
  UpdateDialogPhase updatePhase = UpdateDialogPhase::Idle;
  int updateDialogHot = kUpdHitNone;
  int updateDialogDown = kUpdHitNone;
  D2D1_RECT_F updateDialogRect{};
  D2D1_RECT_F updateDialogCloseBtn{};
  D2D1_RECT_F updateDialogPrimaryBtn{};
  D2D1_RECT_F updateDialogSecondaryBtn{};
  D2D1_RECT_F updateDialogLinkRect{};
  tr::SoftwareUpdateInfo availableUpdate;
  int updateProgressPct = -1;
  float animUpdateProgressPct = 0.0f;
  std::wstring updateProgressStage;
  std::wstring updateErrorMessage;
  std::wstring stagedUpdateVersion;
  bool stagedUpdateReminded = false;  // balloon about a staged update already shown
  float updateSpinPhase = 0.0f;
  int startupConfigVersion = 0;
  int startupModelsVersion = 0;

  Layout layout{};

  ~AppState() {
    if (worker.joinable()) {
      cancel = true;
      worker.join();
    }
    if (wpsWriter.joinable()) wpsWriter.join();
    updateCancel = true;
    if (updater.joinable()) updater.join();
    if (pdfRenderCancel) pdfRenderCancel->store(true);
    if (pdfRenderWorker.joinable()) pdfRenderWorker.join();
    for (auto& cp : pdfPageCache) release(cp.bmp);
    pdfPageCache.clear();
    pdfDoc.reset();
    if (!tempClipboardFile.empty()) {
      DeleteFileW(tempClipboardFile.c_str());
    }
    popupSurface.releaseAll();
    release(ellipsisSign);
    release(fmtTitle);
    release(fmtDialogTitle);
    release(fmtSection);
    release(fmtBody);
    release(fmtBodyStrong);
    release(fmtBodyCenter);
    release(fmtCellWrap);
    release(fmtCellWrapCenter);
    release(fmtCellZoom);
    release(fmtCellZoomCenter);
    release(fmtCaption);
    release(fmtCaptionWrapCenter);
    release(fmtMicro);
    release(dwrite);
    release(dashStroke);
    release(roundStroke);
    release(brush);
    if (dc) dc->SetTarget(nullptr);
    release(backBufferBmp);
    release(swapChain);
    release(dcompVisual);
    release(dcompTarget);
    release(dcompDevice);
    release(dc);
    release(d2dDevice);
    release(d2dFactory);
    release(dxgiFactory);
    release(dxgiDevice);
    release(d3dDevice);
    release(previewBmp);
    release(wic);
  }
};

AppState* g = nullptr;
// Effective UI/model config (embedded, or a newer downloaded copy next to the exe).
// Its choice vectors back Ctrl::items pointers and must not be mutated after initControls.
tr::AppConfig g_config;
const std::vector<ModelChoice> g_vlmDeviceChoices = {
    {L"自动（GPU 优先 / CPU 回退）", L"auto", true},
    {L"仅 GPU（CUDA / Vulkan）", L"gpu", false},
    {L"仅 CPU", L"cpu", false},
};
const std::vector<ModelChoice> g_ocrDeviceChoices = {
    {L"自动（CUDA 优先 / CPU 回退）", L"auto", true},
    {L"仅 GPU（CUDA）", L"gpu", false},
    {L"仅 CPU", L"cpu", false},
};
const std::vector<ModelChoice> g_preprocessModeChoices = {
    {L"预设模板…", L"custom", true},
    {L"扫描 / 拍照", L"scan", false},
    {L"水印 / 红章", L"interference", false},
    {L"深色 / 彩底", L"dark", false},
    {L"低质 / 模糊", L"low_quality", false},
    {L"全部开启", L"all", false},
    {L"全部关闭", L"none", false},
};

// Forward declarations
void layoutUI();
void layoutModals();
void loadImageFromPath(const std::wstring& path, bool keepPdfPageRange = false);
void startRecognition();
void ensureAnimTimer();
void setInfoBar(InfoSeverity sev, const std::wstring& msg);
void syncControlStates();
std::wstring hotkeyToString(UINT mods, UINT vk);
bool isGlobalHotkeyActive();
void updateTrayTooltip();
void startUpdateCheck(bool manual);
void startUpdateDownload();
void cancelUpdateDownload();
void openUpdateDialog(bool bringToFront = true);
void closeUpdateDialog();
void confirmInputModal();
void cancelInputModal();
void openReleaseNotesPage();
void triggerRestartToUpdate();
void requestExit();

std::wstring formatVersionLabel(const std::wstring& ver) {
  if (ver.empty()) return L"";
  if (ver[0] >= L'0' && ver[0] <= L'9') return L"v" + ver;
  return ver;
}
void closeResultPopup();
void openResultPopup(bool returnToTray);
void executeExportDialogOption(int idx);
void showTrayBalloon(const std::wstring& title, const std::wstring& msg);
void applyPopupBackdrop();
void createResultPopupWindow();
void saveHotkeySettings();
void applyModelCachePolicyAfterRun();
void applyThemeMode(int mode, bool persist);

// ---------------------------------------------------------------------------
// OLE IDropTarget for Real-Time Fluent Drag-Over Feedback
// ---------------------------------------------------------------------------
class FluentDropTarget final : public IDropTarget {
 public:
  ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refCount_); }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG count = InterlockedDecrement(&refCount_);
    if (count == 0) delete this;
    return count;
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDropTarget) {
      *ppv = static_cast<IDropTarget*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* pDataObj, DWORD, POINTL,
                                      DWORD* pdwEffect) override {
    canAccept_ = extractFirstImage(pDataObj, nullptr);
    if (pdwEffect) *pdwEffect = canAccept_ ? DROPEFFECT_COPY : DROPEFFECT_NONE;
    if (g && g->dragOver != canAccept_) {
      g->dragOver = canAccept_;
      InvalidateRect(g->hwnd, nullptr, FALSE);
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD* pdwEffect) override {
    if (pdwEffect) *pdwEffect = canAccept_ ? DROPEFFECT_COPY : DROPEFFECT_NONE;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE DragLeave() override {
    canAccept_ = false;
    if (g && g->dragOver) {
      g->dragOver = false;
      InvalidateRect(g->hwnd, nullptr, FALSE);
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE Drop(IDataObject* pDataObj, DWORD, POINTL,
                                 DWORD* pdwEffect) override {
    std::wstring path;
    bool ok = extractFirstImage(pDataObj, &path);
    if (pdwEffect) *pdwEffect = ok ? DROPEFFECT_COPY : DROPEFFECT_NONE;
    if (g) {
      g->dragOver = false;
      if (ok && !g->busy) {
        loadImageFromPath(path);
        if (g->autoRecognize && !g->imagePath.empty()) startRecognition();
      } else if (ok && g->busy) {
        setInfoBar(InfoSeverity::Warning, L"正在识别中，请先取消或等待当前任务完成。");
      } else {
        setInfoBar(InfoSeverity::Warning,
                   L"不支持的文件格式，请拖入 PNG / JPG / BMP / WebP / TIFF 图片或 PDF 文档。");
      }
      InvalidateRect(g->hwnd, nullptr, FALSE);
    }
    return S_OK;
  }

 private:
  bool extractFirstImage(IDataObject* pDataObj, std::wstring* outPath) {
    if (!pDataObj) return false;
    FORMATETC fmt = {CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM stg{};
    if (FAILED(pDataObj->GetData(&fmt, &stg))) return false;
    bool found = false;
    HDROP hDrop = static_cast<HDROP>(GlobalLock(stg.hGlobal));
    if (hDrop) {
      UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
      for (UINT i = 0; i < count; ++i) {
        UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
        if (len > 0) {
          std::wstring p(len + 1, L'\0');
          DragQueryFileW(hDrop, i, p.data(), len + 1);
          p.resize(len);
          if (isSupportedImagePath(p)) {
            if (outPath) *outPath = std::move(p);
            found = true;
            break;
          }
        }
      }
      GlobalUnlock(stg.hGlobal);
    }
    ReleaseStgMedium(&stg);
    return found;
  }

  LONG refCount_ = 1;
  bool canAccept_ = false;
};

// ---------------------------------------------------------------------------
// Direct2D / DirectComposition Device & Typography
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
  if (FAILED(hr)) {
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels, ARRAYSIZE(levels),
                      D3D11_SDK_VERSION, &g->d3dDevice, &level, nullptr);
  }
  if (!g->d3dDevice) return;

  g->d3dDevice->QueryInterface(IID_PPV_ARGS(&g->dxgiDevice));
  if (g->dxgiDevice) {
    IDXGIAdapter* adapter = nullptr;
    if (SUCCEEDED(g->dxgiDevice->GetAdapter(&adapter))) {
      adapter->GetParent(IID_PPV_ARGS(&g->dxgiFactory));
      release(adapter);
    }
  }
  D2D1_FACTORY_OPTIONS options{};
  D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &options,
                    reinterpret_cast<void**>(&g->d2dFactory));
  g->d2dFactory->CreateDevice(g->dxgiDevice, &g->d2dDevice);
  g->d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &g->dc);
  g->dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  g->dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &g->brush);

  D2D1_STROKE_STYLE_PROPERTIES roundProps = D2D1::StrokeStyleProperties(
      D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
  g->d2dFactory->CreateStrokeStyle(roundProps, nullptr, 0, &g->roundStroke);

  const float dashes[] = {5.0f, 4.0f};
  D2D1_STROKE_STYLE_PROPERTIES dashProps = D2D1::StrokeStyleProperties(
      D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND,
      10.0f, D2D1_DASH_STYLE_CUSTOM, 0.0f);
  g->d2dFactory->CreateStrokeStyle(dashProps, dashes, ARRAYSIZE(dashes), &g->dashStroke);

  if (SUCCEEDED(DCompositionCreateDevice(g->dxgiDevice, IID_PPV_ARGS(&g->dcompDevice)))) {
    g->dcompDevice->CreateTargetForHwnd(g->hwnd, TRUE, &g->dcompTarget);
    g->dcompDevice->CreateVisual(&g->dcompVisual);
    g->dcompTarget->SetRoot(g->dcompVisual);
  }
}

void createTextFormats() {
  if (g->dwrite) return;
  DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                      reinterpret_cast<IUnknown**>(&g->dwrite));
  if (!g->dwrite) return;

  auto makeFmt = [&](float size, DWRITE_FONT_WEIGHT weight, DWRITE_TEXT_ALIGNMENT align,
                     DWRITE_WORD_WRAPPING wrap, IDWriteTextFormat** out) {
    g->dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", out);
    if (*out) {
      (*out)->SetWordWrapping(wrap);
      (*out)->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      (*out)->SetTextAlignment(align);
    }
  };

  makeFmt(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING,
          DWRITE_WORD_WRAPPING_NO_WRAP, &g->fmtTitle);
  makeFmt(17.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING,
          DWRITE_WORD_WRAPPING_NO_WRAP, &g->fmtDialogTitle);
  makeFmt(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING,
          DWRITE_WORD_WRAPPING_NO_WRAP, &g->fmtSection);
  makeFmt(13.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING,
          DWRITE_WORD_WRAPPING_NO_WRAP, &g->fmtBody);
  makeFmt(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING,
          DWRITE_WORD_WRAPPING_NO_WRAP, &g->fmtBodyStrong);
  makeFmt(13.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER,
          DWRITE_WORD_WRAPPING_NO_WRAP, &g->fmtBodyCenter);
  makeFmt(12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING,
          DWRITE_WORD_WRAPPING_WRAP, &g->fmtCellWrap);
  makeFmt(12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER,
          DWRITE_WORD_WRAPPING_WRAP, &g->fmtCellWrapCenter);
  makeFmt(11.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING,
          DWRITE_WORD_WRAPPING_NO_WRAP, &g->fmtCaption);
  makeFmt(11.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER,
          DWRITE_WORD_WRAPPING_WRAP, &g->fmtCaptionWrapCenter);
  makeFmt(10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER,
          DWRITE_WORD_WRAPPING_NO_WRAP, &g->fmtMicro);

  if (g->fmtBody) {
    g->dwrite->CreateEllipsisTrimmingSign(g->fmtBody, &g->ellipsisSign);
    DWRITE_TRIMMING trimming = {DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    auto setTrim = [&](IDWriteTextFormat* f) {
      if (f && g->ellipsisSign) f->SetTrimming(&trimming, g->ellipsisSign);
    };
    setTrim(g->fmtTitle);
    setTrim(g->fmtBody);
    setTrim(g->fmtBodyStrong);
    setTrim(g->fmtCaption);
  }
}

void ensureTableZoomFormats(float zoom) {
  if (!g->dwrite) return;
  const float clamped = std::clamp(zoom, kTableZoomMin, kTableZoomMax);
  if (g->fmtCellZoom && g->fmtCellZoomCenter &&
      std::fabs(clamped - g->cachedTableFontZoom) < 0.005f) {
    return;
  }
  release(g->fmtCellZoom);
  release(g->fmtCellZoomCenter);
  const float fontSize = std::max(4.0f, 12.5f * clamped);
  auto makeCellFmt = [&](DWRITE_TEXT_ALIGNMENT align, IDWriteTextFormat** out) {
    g->dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, fontSize,
                                L"zh-CN", out);
    if (*out) {
      (*out)->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
      (*out)->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      (*out)->SetTextAlignment(align);
    }
  };
  makeCellFmt(DWRITE_TEXT_ALIGNMENT_LEADING, &g->fmtCellZoom);
  makeCellFmt(DWRITE_TEXT_ALIGNMENT_CENTER, &g->fmtCellZoomCenter);
  g->cachedTableFontZoom = clamped;
}

void resizeSurface(UINT pxW, UINT pxH) {
  if (!g->dcompDevice || !g->dxgiFactory || !g->dc || pxW < 1 || pxH < 1) return;
  if (pxW == g->surfaceW && pxH == g->surfaceH && g->surfaceDpi == g->dpi && g->swapChain &&
      g->backBufferBmp) {
    return;
  }

  g->dc->SetTarget(nullptr);
  release(g->backBufferBmp);

  if (!g->swapChain) {
    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = pxW;
    scDesc.Height = pxH;
    scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scDesc.Stereo = FALSE;
    scDesc.SampleDesc.Count = 1;
    scDesc.SampleDesc.Quality = 0;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 2;
    scDesc.Scaling = DXGI_SCALING_STRETCH;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    scDesc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    if (FAILED(g->dxgiFactory->CreateSwapChainForComposition(g->dxgiDevice, &scDesc, nullptr,
                                                             &g->swapChain))) {
      return;
    }
    g->dcompVisual->SetContent(g->swapChain);
    g->dcompDevice->Commit();
  } else if (pxW != g->surfaceW || pxH != g->surfaceH) {
    if (FAILED(g->swapChain->ResizeBuffers(0, pxW, pxH, DXGI_FORMAT_B8G8R8A8_UNORM, 0))) {
      release(g->swapChain);
      g->surfaceW = g->surfaceH = 0;
      g->surfaceDpi = 0.0f;
      return;
    }
  }

  IDXGISurface* dxgiSurface = nullptr;
  if (SUCCEEDED(g->swapChain->GetBuffer(0, IID_PPV_ARGS(&dxgiSurface)))) {
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), g->dpi,
        g->dpi);
    g->dc->CreateBitmapFromDxgiSurface(dxgiSurface, props, &g->backBufferBmp);
    release(dxgiSurface);
  }

  if (g->backBufferBmp) {
    g->surfaceW = pxW;
    g->surfaceH = pxH;
    g->surfaceDpi = g->dpi;
  }
}

// ---------------------------------------------------------------------------
// Drawing Primitives & Vector Fluent Icons (Pure Direct2D)
// ---------------------------------------------------------------------------
void setBrush(const D2D1_COLOR_F& c) { g->brush->SetColor(c); }

void fillRound(const D2D1_RECT_F& r, float radius, const D2D1_COLOR_F& color) {
  setBrush(color);
  g->dc->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), g->brush);
}

void strokeRound(const D2D1_RECT_F& r, float radius, float width, const D2D1_COLOR_F& color,
                 ID2D1StrokeStyle* style = nullptr) {
  setBrush(color);
  g->dc->DrawRoundedRectangle(D2D1::RoundedRect(r, radius, radius), g->brush, width, style);
}

void drawText(const std::wstring& text, IDWriteTextFormat* fmt, const D2D1_RECT_F& r,
              const D2D1_COLOR_F& color) {
  if (!fmt || text.empty() || r.right <= r.left || r.bottom <= r.top) return;
  setBrush(color);
  g->dc->DrawTextW(text.c_str(), (UINT32)text.size(), fmt, r, g->brush,
                   D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

float textWidth(const std::wstring& text, IDWriteTextFormat* fmt) {
  if (!g->dwrite || !fmt || text.empty()) return 0.0f;
  IDWriteTextLayout* layout = nullptr;
  if (FAILED(g->dwrite->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt, 10000.0f, 100.0f,
                                         &layout)))
    return 0.0f;
  DWRITE_TEXT_METRICS metrics{};
  layout->GetMetrics(&metrics);
  layout->Release();
  return metrics.widthIncludingTrailingWhitespace;
}

float measureWrappedTextHeight(const std::wstring& text, IDWriteTextFormat* fmt, float maxW) {
  if (!g->dwrite || !fmt || text.empty() || maxW <= 1.0f) return 0.0f;
  IDWriteTextLayout* layout = nullptr;
  if (FAILED(g->dwrite->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt, maxW, 2000.0f,
                                         &layout)))
    return 0.0f;
  DWRITE_TEXT_METRICS metrics{};
  layout->GetMetrics(&metrics);
  layout->Release();
  return metrics.height;
}

std::wstring excelColNameW(int col0) {
  std::wstring s;
  int n = col0;
  while (n >= 0) {
    s.insert(s.begin(), static_cast<wchar_t>(L'A' + (n % 26)));
    n = n / 26 - 1;
  }
  return s;
}

void drawIcon(IconKind kind, float cx, float cy, float size, const D2D1_COLOR_F& color,
              bool filled = false) {
  if (kind == IconKind::None) return;
  setBrush(color);
  const float h = size * 0.5f;
  const float sw = 1.35f;
  ID2D1StrokeStyle* st = g->roundStroke;

  switch (kind) {
    case IconKind::OpenFolder: {
      D2D1_RECT_F body = D2D1::RectF(cx - h, cy - h * 0.55f, cx + h, cy + h * 0.78f);
      g->dc->DrawRoundedRectangle(D2D1::RoundedRect(body, 2.0f, 2.0f), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - h + 1.0f, cy - h * 0.55f),
                      D2D1::Point2F(cx - h * 0.1f, cy - h * 0.85f), g->brush, sw, st);
      break;
    }
    case IconKind::Clipboard: {
      D2D1_RECT_F board = D2D1::RectF(cx - h * 0.72f, cy - h * 0.65f, cx + h * 0.72f, cy + h * 0.9f);
      g->dc->DrawRoundedRectangle(D2D1::RoundedRect(board, 2.0f, 2.0f), g->brush, sw, st);
      D2D1_RECT_F clip = D2D1::RectF(cx - h * 0.34f, cy - h * 0.92f, cx + h * 0.34f, cy - h * 0.42f);
      g->dc->DrawRoundedRectangle(D2D1::RoundedRect(clip, 1.2f, 1.2f), g->brush, sw, st);
      break;
    }
    case IconKind::Play: {
      ID2D1PathGeometry* geo = nullptr;
      if (SUCCEEDED(g->d2dFactory->CreatePathGeometry(&geo))) {
        ID2D1GeometrySink* sink = nullptr;
        if (SUCCEEDED(geo->Open(&sink))) {
          sink->BeginFigure(D2D1::Point2F(cx - h * 0.45f, cy - h * 0.72f), D2D1_FIGURE_BEGIN_FILLED);
          sink->AddLine(D2D1::Point2F(cx + h * 0.72f, cy));
          sink->AddLine(D2D1::Point2F(cx - h * 0.45f, cy + h * 0.72f));
          sink->EndFigure(D2D1_FIGURE_END_CLOSED);
          sink->Close();
          g->dc->FillGeometry(geo, g->brush);
          release(sink);
        }
        release(geo);
      }
      break;
    }
    case IconKind::Stop: {
      D2D1_RECT_F sq = D2D1::RectF(cx - h * 0.55f, cy - h * 0.55f, cx + h * 0.55f, cy + h * 0.55f);
      g->dc->FillRoundedRectangle(D2D1::RoundedRect(sq, 2.0f, 2.0f), g->brush);
      break;
    }
    case IconKind::Export: {
      g->dc->DrawLine(D2D1::Point2F(cx, cy - h * 0.75f), D2D1::Point2F(cx, cy + h * 0.25f), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.42f, cy - h * 0.28f), D2D1::Point2F(cx, cy - h * 0.75f), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx + h * 0.42f, cy - h * 0.28f), D2D1::Point2F(cx, cy - h * 0.75f), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.78f, cy + h * 0.35f), D2D1::Point2F(cx - h * 0.78f, cy + h * 0.78f), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.78f, cy + h * 0.78f), D2D1::Point2F(cx + h * 0.78f, cy + h * 0.78f), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx + h * 0.78f, cy + h * 0.78f), D2D1::Point2F(cx + h * 0.78f, cy + h * 0.35f), g->brush, sw, st);
      break;
    }
    case IconKind::Copy: {
      D2D1_RECT_F front = D2D1::RectF(cx - h * 0.35f, cy - h * 0.35f, cx + h * 0.78f, cy + h * 0.78f);
      g->dc->DrawRoundedRectangle(D2D1::RoundedRect(front, 1.8f, 1.8f), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.78f, cy + h * 0.35f), D2D1::Point2F(cx - h * 0.78f, cy - h * 0.78f), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.78f, cy - h * 0.78f), D2D1::Point2F(cx + h * 0.35f, cy - h * 0.78f), g->brush, sw, st);
      break;
    }
    case IconKind::Reset: {
      g->dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), h * 0.68f, h * 0.68f), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.85f, cy - h * 0.45f), D2D1::Point2F(cx - h * 0.45f, cy - h * 0.45f), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.45f, cy - h * 0.45f), D2D1::Point2F(cx - h * 0.45f, cy - h * 0.85f), g->brush, sw, st);
      break;
    }
    case IconKind::ZoomIn: {
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.6f, cy), D2D1::Point2F(cx + h * 0.6f, cy), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx, cy - h * 0.6f), D2D1::Point2F(cx, cy + h * 0.6f), g->brush, sw, st);
      break;
    }
    case IconKind::ZoomOut: {
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.6f, cy), D2D1::Point2F(cx + h * 0.6f, cy), g->brush, sw, st);
      break;
    }
    case IconKind::ZoomFit: {
      float d = h * 0.65f, leg = h * 0.35f;
      g->dc->DrawLine(D2D1::Point2F(cx - d, cy - d + leg), D2D1::Point2F(cx - d, cy - d), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx - d + leg, cy - d), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx + d - leg, cy - d), D2D1::Point2F(cx + d, cy - d), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx + d, cy - d + leg), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - d, cy + d - leg), D2D1::Point2F(cx - d, cy + d), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - d, cy + d), D2D1::Point2F(cx - d + leg, cy + d), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx + d - leg, cy + d), D2D1::Point2F(cx + d, cy + d), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx + d, cy + d), D2D1::Point2F(cx + d, cy + d - leg), g->brush, sw, st);
      break;
    }
    case IconKind::ChevronLeft: {
      g->dc->DrawLine(D2D1::Point2F(cx + h * 0.25f, cy - h * 0.58f),
                      D2D1::Point2F(cx - h * 0.30f, cy), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.30f, cy),
                      D2D1::Point2F(cx + h * 0.25f, cy + h * 0.58f), g->brush, sw, st);
      break;
    }
    case IconKind::ChevronRight: {
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.25f, cy - h * 0.58f),
                      D2D1::Point2F(cx + h * 0.30f, cy), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx + h * 0.30f, cy),
                      D2D1::Point2F(cx - h * 0.25f, cy + h * 0.58f), g->brush, sw, st);
      break;
    }
    case IconKind::Sun: {
      g->dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), h * 0.40f, h * 0.40f), g->brush, sw,
                         st);
      for (int i = 0; i < 8; ++i) {
        float ang = i * kPi * 0.25f;
        g->dc->DrawLine(
            D2D1::Point2F(cx + std::cos(ang) * h * 0.68f, cy + std::sin(ang) * h * 0.68f),
            D2D1::Point2F(cx + std::cos(ang) * h * 0.92f, cy + std::sin(ang) * h * 0.92f),
            g->brush, sw, st);
      }
      break;
    }
    case IconKind::Moon: {
      // Crisp Fluent crescent moon built from two intersecting circular arcs.
      ID2D1PathGeometry* geo = nullptr;
      if (SUCCEEDED(g->d2dFactory->CreatePathGeometry(&geo))) {
        ID2D1GeometrySink* sink = nullptr;
        if (SUCCEEDED(geo->Open(&sink))) {
          const float r = h * 0.78f;
          const float rCut = h * 0.66f;
          D2D1_POINT_2F pTop = D2D1::Point2F(cx + r * 0.10f, cy - r * 0.94f);
          D2D1_POINT_2F pRight = D2D1::Point2F(cx + r * 0.94f, cy + r * 0.16f);
          sink->BeginFigure(pTop, D2D1_FIGURE_BEGIN_HOLLOW);
          sink->AddArc(D2D1::ArcSegment(pRight, D2D1::SizeF(r, r), 0.0f,
                                        D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE,
                                        D2D1_ARC_SIZE_LARGE));
          sink->AddArc(D2D1::ArcSegment(pTop, D2D1::SizeF(rCut, rCut), 0.0f,
                                        D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                        D2D1_ARC_SIZE_SMALL));
          sink->EndFigure(D2D1_FIGURE_END_CLOSED);
          sink->Close();
          g->dc->DrawGeometry(geo, g->brush, sw, st);
          release(sink);
        }
        release(geo);
      }
      break;
    }
    case IconKind::Close: {
      float d = h * 0.56f;
      g->dc->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx + d, cy + d), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx - d, cy + d), g->brush, sw, st);
      break;
    }
    case IconKind::Pin: {
      // Modern 45-degree tilted Fluent pushpin. Filled body when pinned.
      D2D1_MATRIX_3X2_F prev;
      g->dc->GetTransform(&prev);
      g->dc->SetTransform(D2D1::Matrix3x2F::Rotation(45.0f, D2D1::Point2F(cx, cy)) * prev);
      ID2D1PathGeometry* geo = nullptr;
      if (SUCCEEDED(g->d2dFactory->CreatePathGeometry(&geo))) {
        ID2D1GeometrySink* sink = nullptr;
        if (SUCCEEDED(geo->Open(&sink))) {
          sink->BeginFigure(D2D1::Point2F(cx - h * 0.42f, cy - h * 0.84f),
                            filled ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
          sink->AddLine(D2D1::Point2F(cx + h * 0.42f, cy - h * 0.84f));
          sink->AddLine(D2D1::Point2F(cx + h * 0.30f, cy - h * 0.14f));
          sink->AddLine(D2D1::Point2F(cx + h * 0.62f, cy + h * 0.16f));
          sink->AddLine(D2D1::Point2F(cx - h * 0.62f, cy + h * 0.16f));
          sink->AddLine(D2D1::Point2F(cx - h * 0.30f, cy - h * 0.14f));
          sink->EndFigure(D2D1_FIGURE_END_CLOSED);
          sink->Close();
          if (filled) {
            g->dc->FillGeometry(geo, g->brush);
          } else {
            g->dc->DrawGeometry(geo, g->brush, sw, st);
          }
          release(sink);
        }
        release(geo);
      }
      g->dc->DrawLine(D2D1::Point2F(cx, cy + h * 0.18f), D2D1::Point2F(cx, cy + h * 0.92f),
                      g->brush, sw, st);
      g->dc->SetTransform(prev);
      break;
    }
    case IconKind::Info: {
      g->dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), h * 0.82f, h * 0.82f), g->brush, sw,
                         st);
      g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - h * 0.38f), h * 0.11f, h * 0.11f),
                         g->brush);
      g->dc->DrawLine(D2D1::Point2F(cx, cy - h * 0.1f), D2D1::Point2F(cx, cy + h * 0.52f), g->brush,
                      sw, st);
      break;
    }
    case IconKind::Eye:
    case IconKind::EyeOff: {
      g->dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), h * 0.92f, h * 0.58f), g->brush, sw,
                         st);
      g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), h * 0.24f, h * 0.24f), g->brush);
      if (kind == IconKind::EyeOff) {
        g->dc->DrawLine(D2D1::Point2F(cx - h * 0.95f, cy + h * 0.75f),
                        D2D1::Point2F(cx + h * 0.95f, cy - h * 0.75f), g->brush, sw, st);
      }
      break;
    }
    case IconKind::Check: {
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.6f, cy + h * 0.02f),
                      D2D1::Point2F(cx - h * 0.12f, cy + h * 0.5f), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.12f, cy + h * 0.5f),
                      D2D1::Point2F(cx + h * 0.62f, cy - h * 0.5f), g->brush, sw, st);
      break;
    }
    case IconKind::Settings: {
      // Crisp 6-tooth Fluent cogwheel: smooth proportional ring + rounded teeth.
      float rOuter = h * 0.62f;
      float rInner = h * 0.27f;
      g->dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rOuter, rOuter), g->brush, sw, st);
      g->dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rInner, rInner), g->brush, sw, st);
      for (int i = 0; i < 6; ++i) {
        float a = (float)i * (kPi / 3.0f) - kPi * 0.5f;
        float c = std::cos(a), s = std::sin(a);
        g->dc->DrawLine(D2D1::Point2F(cx + c * (rOuter + 0.3f), cy + s * (rOuter + 0.3f)),
                        D2D1::Point2F(cx + c * (h * 0.90f), cy + s * (h * 0.90f)),
                        g->brush, sw * 1.25f, st);
      }
      break;
    }
    case IconKind::GitHub: {
      // Recognizable minimalist GitHub mark: circular badge with Octocat ear silhouette.
      const float r = h * 0.86f;
      g->dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), g->brush, sw, st);
      ID2D1PathGeometry* geo = nullptr;
      if (SUCCEEDED(g->d2dFactory->CreatePathGeometry(&geo))) {
        ID2D1GeometrySink* sink = nullptr;
        if (SUCCEEDED(geo->Open(&sink))) {
          // Head with two cat ears + shoulders rising from bottom rim
          sink->BeginFigure(D2D1::Point2F(cx - h * 0.26f, cy + h * 0.78f),
                            D2D1_FIGURE_BEGIN_HOLLOW);
          sink->AddLine(D2D1::Point2F(cx - h * 0.26f, cy + h * 0.30f));
          sink->AddBezier(D2D1::BezierSegment(
              D2D1::Point2F(cx - h * 0.56f, cy + h * 0.22f),
              D2D1::Point2F(cx - h * 0.56f, cy - h * 0.20f),
              D2D1::Point2F(cx - h * 0.36f, cy - h * 0.34f)));
          sink->AddLine(D2D1::Point2F(cx - h * 0.38f, cy - h * 0.56f));
          sink->AddLine(D2D1::Point2F(cx - h * 0.16f, cy - h * 0.42f));
          sink->AddLine(D2D1::Point2F(cx + h * 0.16f, cy - h * 0.42f));
          sink->AddLine(D2D1::Point2F(cx + h * 0.38f, cy - h * 0.56f));
          sink->AddLine(D2D1::Point2F(cx + h * 0.36f, cy - h * 0.34f));
          sink->AddBezier(D2D1::BezierSegment(
              D2D1::Point2F(cx + h * 0.56f, cy - h * 0.20f),
              D2D1::Point2F(cx + h * 0.56f, cy + h * 0.22f),
              D2D1::Point2F(cx + h * 0.26f, cy + h * 0.30f)));
          sink->AddLine(D2D1::Point2F(cx + h * 0.26f, cy + h * 0.78f));
          sink->EndFigure(D2D1_FIGURE_END_OPEN);
          sink->Close();
          g->dc->DrawGeometry(geo, g->brush, sw * 0.92f, st);
          release(sink);
        }
        release(geo);
      }
      break;
    }
    case IconKind::GitHubUpdate: {
      // Dual-arc update/sync icon (spins smoothly while checking or downloading updates).
      D2D1_MATRIX_3X2_F prev;
      g->dc->GetTransform(&prev);
      if (g->updateChecking || g->updateDownloading) {
        g->dc->SetTransform(
            D2D1::Matrix3x2F::Rotation(g->updateSpinPhase, D2D1::Point2F(cx, cy)) * prev);
      }
      const float r = h * 0.78f;
      auto drawArcArrow = [&](float aStartDeg, float aEndDeg) {
        float a1 = aStartDeg * kPi / 180.0f;
        float a2 = aEndDeg * kPi / 180.0f;
        ID2D1PathGeometry* geo = nullptr;
        if (SUCCEEDED(g->d2dFactory->CreatePathGeometry(&geo))) {
          ID2D1GeometrySink* sink = nullptr;
          if (SUCCEEDED(geo->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(cx + r * std::cos(a1), cy + r * std::sin(a1)),
                              D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(
                D2D1::Point2F(cx + r * std::cos(a2), cy + r * std::sin(a2)),
                D2D1::SizeF(r, r), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
            g->dc->DrawGeometry(geo, g->brush, sw, st);
            release(sink);
          }
          release(geo);
        }
        // Arrowhead at a2 tangent
        float ex = cx + r * std::cos(a2);
        float ey = cy + r * std::sin(a2);
        float tx = -std::sin(a2), ty = std::cos(a2);  // clockwise tangent
        float nx = std::cos(a2), ny = std::sin(a2);   // outward normal
        float al = h * 0.34f;
        g->dc->DrawLine(D2D1::Point2F(ex, ey),
                        D2D1::Point2F(ex - tx * al + nx * al * 0.45f,
                                      ey - ty * al + ny * al * 0.45f),
                        g->brush, sw, st);
        g->dc->DrawLine(D2D1::Point2F(ex, ey),
                        D2D1::Point2F(ex - tx * al * 0.65f - nx * al * 0.72f,
                                      ey - ty * al * 0.65f - ny * al * 0.72f),
                        g->brush, sw, st);
      };
      drawArcArrow(-145.0f, -18.0f);
      drawArcArrow(35.0f, 162.0f);
      g->dc->SetTransform(prev);
      break;
    }
    case IconKind::TrayMinimize: {
      // Downward arrow settling into a tray bar at the bottom.
      g->dc->DrawLine(D2D1::Point2F(cx, cy - h * 0.78f), D2D1::Point2F(cx, cy + h * 0.24f),
                      g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.42f, cy - h * 0.16f),
                      D2D1::Point2F(cx, cy + h * 0.28f), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx + h * 0.42f, cy - h * 0.16f),
                      D2D1::Point2F(cx, cy + h * 0.28f), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.78f, cy + h * 0.36f),
                      D2D1::Point2F(cx - h * 0.78f, cy + h * 0.76f), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.78f, cy + h * 0.76f),
                      D2D1::Point2F(cx + h * 0.78f, cy + h * 0.76f), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx + h * 0.78f, cy + h * 0.76f),
                      D2D1::Point2F(cx + h * 0.78f, cy + h * 0.36f), g->brush, sw, st);
      break;
    }
    case IconKind::PowerExit: {
      // Clean Fluent power glyph: open ring with vertical top stem.
      const float r = h * 0.74f;
      const float aStart = (-90.0f + 36.0f) * kPi / 180.0f;
      const float aEnd = (-90.0f + 324.0f) * kPi / 180.0f;
      ID2D1PathGeometry* geo = nullptr;
      if (SUCCEEDED(g->d2dFactory->CreatePathGeometry(&geo))) {
        ID2D1GeometrySink* sink = nullptr;
        if (SUCCEEDED(geo->Open(&sink))) {
          sink->BeginFigure(D2D1::Point2F(cx + r * std::cos(aStart), cy + r * std::sin(aStart)),
                            D2D1_FIGURE_BEGIN_HOLLOW);
          sink->AddArc(D2D1::ArcSegment(
              D2D1::Point2F(cx + r * std::cos(aEnd), cy + r * std::sin(aEnd)), D2D1::SizeF(r, r),
              0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
          sink->EndFigure(D2D1_FIGURE_END_OPEN);
          sink->Close();
          g->dc->DrawGeometry(geo, g->brush, sw, st);
          release(sink);
        }
        release(geo);
      }
      g->dc->DrawLine(D2D1::Point2F(cx, cy - h * 0.88f), D2D1::Point2F(cx, cy - h * 0.08f),
                      g->brush, sw, st);
      break;
    }
    case IconKind::Spreadsheet: {
      // Crisp mini spreadsheet grid matching the app's titlebar table motif.
      D2D1_RECT_F box = D2D1::RectF(cx - h * 0.80f, cy - h * 0.74f, cx + h * 0.80f, cy + h * 0.74f);
      g->dc->DrawRoundedRectangle(D2D1::RoundedRect(box, 2.0f, 2.0f), g->brush, sw, st);
      float rowY = cy - h * 0.18f;
      float rowY2 = cy + h * 0.30f;
      float colX = cx - h * 0.18f;
      g->dc->DrawLine(D2D1::Point2F(box.left, rowY), D2D1::Point2F(box.right, rowY), g->brush,
                      sw * 0.9f, st);
      g->dc->DrawLine(D2D1::Point2F(box.left, rowY2), D2D1::Point2F(box.right, rowY2), g->brush,
                      sw * 0.85f, st);
      g->dc->DrawLine(D2D1::Point2F(colX, rowY), D2D1::Point2F(colX, box.bottom), g->brush,
                      sw * 0.85f, st);
      break;
    }
    case IconKind::Sliders: {
      // Three horizontal Fluent adjustment sliders with circular thumbs.
      const float r = std::max(1.8f, h * 0.22f);
      const float ys[3] = {cy - h * 0.56f, cy, cy + h * 0.56f};
      const float ks[3] = {cx - h * 0.26f, cx + h * 0.30f, cx - h * 0.08f};
      const float xL = cx - h * 0.82f;
      const float xR = cx + h * 0.82f;
      for (int i = 0; i < 3; ++i) {
        if (ks[i] - r > xL) {
          g->dc->DrawLine(D2D1::Point2F(xL, ys[i]), D2D1::Point2F(ks[i] - r, ys[i]), g->brush, sw,
                          st);
        }
        if (ks[i] + r < xR) {
          g->dc->DrawLine(D2D1::Point2F(ks[i] + r, ys[i]), D2D1::Point2F(xR, ys[i]), g->brush, sw,
                          st);
        }
        g->dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(ks[i], ys[i]), r, r), g->brush, sw);
      }
      break;
    }
    case IconKind::Keyboard: {
      // Clean Fluent keyboard outline with two key rows and a spacebar.
      D2D1_RECT_F box = D2D1::RectF(cx - h * 0.86f, cy - h * 0.58f, cx + h * 0.86f, cy + h * 0.58f);
      g->dc->DrawRoundedRectangle(D2D1::RoundedRect(box, 2.2f, 2.2f), g->brush, sw, st);
      const float row1 = cy - h * 0.18f;
      const float row2 = cy + h * 0.24f;
      for (int k = -2; k <= 2; ++k) {
        float kx = cx + (float)k * h * 0.28f;
        g->dc->DrawLine(D2D1::Point2F(kx - h * 0.05f, row1), D2D1::Point2F(kx + h * 0.05f, row1),
                        g->brush, sw * 1.15f, st);
      }
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.42f, row2), D2D1::Point2F(cx + h * 0.42f, row2),
                      g->brush, sw, st);
      break;
    }
    case IconKind::Document: {
      // Clean Fluent document page outline with folded corner and text lines.
      const float xL = cx - h * 0.66f;
      const float xR = cx + h * 0.66f;
      const float yT = cy - h * 0.82f;
      const float yB = cy + h * 0.82f;
      const float fold = h * 0.42f;
      g->dc->DrawLine(D2D1::Point2F(xL, yT), D2D1::Point2F(xR - fold, yT), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(xR - fold, yT), D2D1::Point2F(xR, yT + fold), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(xR, yT + fold), D2D1::Point2F(xR, yB), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(xR, yB), D2D1::Point2F(xL, yB), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(xL, yB), D2D1::Point2F(xL, yT), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(xR - fold, yT), D2D1::Point2F(xR - fold, yT + fold), g->brush,
                      sw * 0.85f, st);
      g->dc->DrawLine(D2D1::Point2F(xR - fold, yT + fold), D2D1::Point2F(xR, yT + fold), g->brush,
                      sw * 0.85f, st);
      g->dc->DrawLine(D2D1::Point2F(xL + h * 0.28f, cy + h * 0.04f),
                      D2D1::Point2F(xR - h * 0.28f, cy + h * 0.04f), g->brush, sw * 0.9f, st);
      g->dc->DrawLine(D2D1::Point2F(xL + h * 0.28f, cy + h * 0.38f),
                      D2D1::Point2F(xR - h * 0.42f, cy + h * 0.38f), g->brush, sw * 0.9f, st);
      break;
    }
    default:
      break;
  }
}

void drawChevronDown(float cx, float cy, float size, const D2D1_COLOR_F& color) {
  setBrush(color);
  float w = size * 0.42f, h = size * 0.24f;
  g->dc->DrawLine(D2D1::Point2F(cx - w, cy - h), D2D1::Point2F(cx, cy + h), g->brush, 1.3f,
                  g->roundStroke);
  g->dc->DrawLine(D2D1::Point2F(cx, cy + h), D2D1::Point2F(cx + w, cy - h), g->brush, 1.3f,
                  g->roundStroke);
}

// ---------------------------------------------------------------------------
// Controls Initialization & 3-Column Responsive Layout (Pure DIPs)
// ---------------------------------------------------------------------------
Ctrl* findCtrl(int id) {
  for (Ctrl& c : g->controls) {
    if (c.id == id) return &c;
  }
  return nullptr;
}

// The OCR source combo has three states: local, Paddle cloud (AI Studio), Tencent.
// Do not assume index 0 because config.json can reorder the list.
std::wstring selectedSource() {
  Ctrl* c = findCtrl(kCtrlComboSource);
  if (!c || !c->items || c->sel < 0 || c->sel >= c->itemCount) return L"local";
  return c->items[c->sel].dir;
}

bool sourceIsTencent() {
  const std::wstring s = selectedSource();
  return s.rfind(L"tencent-", 0) == 0;
}

bool sourceIsPaddleCloud() {
  const std::wstring s = selectedSource();
  return s != L"local" && !sourceIsTencent();
}

std::wstring algorithmToDir(tr::TableAlgorithm algo) {
  switch (algo) {
    case tr::TableAlgorithm::MinerU: return L"mineru";
    case tr::TableAlgorithm::MinerUStandard: return L"mineru-standard";
    case tr::TableAlgorithm::MinerUAdvanced: return L"mineru-advanced";
    case tr::TableAlgorithm::SelfDeveloped:
    default: return L"self";
  }
}

tr::TableAlgorithm dirToAlgorithm(const std::wstring& dir) {
  if (dir == L"mineru" || dir == L"mineru-basic" || dir == L"basic")
    return tr::TableAlgorithm::MinerU;
  if (dir == L"mineru-standard" || dir == L"standard")
    return tr::TableAlgorithm::MinerUStandard;
  if (dir == L"mineru-advanced" || dir == L"advanced")
    return tr::TableAlgorithm::MinerUAdvanced;
  return tr::TableAlgorithm::SelfDeveloped;
}

std::wstring vlmDeviceToDir(tr::VlmDevice dev) {
  switch (dev) {
    case tr::VlmDevice::Gpu: return L"gpu";
    case tr::VlmDevice::Cpu: return L"cpu";
    case tr::VlmDevice::Auto:
    default: return L"auto";
  }
}

tr::VlmDevice dirToVlmDevice(const std::wstring& dir) {
  if (dir == L"gpu") return tr::VlmDevice::Gpu;
  if (dir == L"cpu") return tr::VlmDevice::Cpu;
  return tr::VlmDevice::Auto;
}

std::wstring ocrDeviceToDir(tr::OcrDevice dev) {
  switch (dev) {
    case tr::OcrDevice::Gpu: return L"gpu";
    case tr::OcrDevice::Cpu: return L"cpu";
    case tr::OcrDevice::Auto:
    default: return L"auto";
  }
}

tr::OcrDevice dirToOcrDevice(const std::wstring& dir) {
  if (dir == L"gpu") return tr::OcrDevice::Gpu;
  if (dir == L"cpu") return tr::OcrDevice::Cpu;
  return tr::OcrDevice::Auto;
}

int matchEnhanceTemplateIndex(const tr::EnhanceOptions& e) {
  if (e.mode == tr::PreprocessMode::Auto) return 0;
  if (e.all()) return 5;
  if (e.cropMargins && !e.invertDarkMode && e.deskew && e.refineLowConf && !e.colorRules &&
      !e.removeWatermark && e.denoiseSharpen) {
    return 4;
  }
  if (e.cropMargins && !e.invertDarkMode && e.deskew && e.refineLowConf && !e.colorRules &&
      !e.removeWatermark && !e.denoiseSharpen) {
    return 1;
  }
  if (e.cropMargins && !e.invertDarkMode && !e.deskew && e.refineLowConf && !e.colorRules &&
      e.removeWatermark && !e.denoiseSharpen) {
    return 2;
  }
  if (e.cropMargins && e.invertDarkMode && !e.deskew && e.refineLowConf && e.colorRules &&
      !e.removeWatermark && !e.denoiseSharpen) {
    return 3;
  }
  return 0;
}

std::wstring selectedAlgorithm() {
  Ctrl* c = findCtrl(kCtrlComboAlgorithm);
  if (!c || !c->items || c->sel < 0 || c->sel >= c->itemCount) {
    return g ? algorithmToDir(g->tableAlgorithm) : L"mineru";
  }
  return c->items[c->sel].dir;
}

tr::TableAlgorithm currentTableAlgorithm() {
  return dirToAlgorithm(selectedAlgorithm());
}

bool algorithmUsesVlm() {
  return tr::isMinerUVlmAlgorithm(currentTableAlgorithm());
}

tr::VlmDevice currentVlmDevice() {
  Ctrl* c = findCtrl(kCtrlComboVlmDevice);
  if (!c || !c->items || c->sel < 0 || c->sel >= c->itemCount) {
    return g ? g->vlmDevice : tr::VlmDevice::Auto;
  }
  return dirToVlmDevice(c->items[c->sel].dir);
}

tr::OcrDevice currentOcrDevice() {
  Ctrl* c = findCtrl(kCtrlComboOcrDevice);
  if (!c || !c->items || c->sel < 0 || c->sel >= c->itemCount) {
    return g ? g->ocrDevice : tr::OcrDevice::Auto;
  }
  return dirToOcrDevice(c->items[c->sel].dir);
}

void initControls() {
  if (!g->controls.empty()) return;
  auto addBtn = [&](int id, const wchar_t* label, BtnVariant var, IconKind icon) {
    Ctrl c{};
    c.id = id;
    c.kind = CtrlKind::Button;
    c.variant = var;
    c.icon = icon;
    c.label = label;
    g->controls.push_back(std::move(c));
  };
  auto addCombo = [&](int id, const wchar_t* caption, const std::vector<ModelChoice>& items) {
    Ctrl c{};
    c.id = id;
    c.kind = CtrlKind::Combo;
    c.captionLabel = caption;
    c.items = items.empty() ? nullptr : items.data();
    c.itemCount = (int)items.size();
    c.sel = defaultChoiceIndex(c.items, c.itemCount);
    g->controls.push_back(std::move(c));
  };
  auto addEdit = [&](int id, const wchar_t* caption, const std::wstring& initial,
                     const wchar_t* placeholder, bool masked, bool revealable) {
    Ctrl c{};
    c.id = id;
    c.kind = CtrlKind::Edit;
    c.captionLabel = caption;
    c.text = initial;
    c.placeholder = placeholder;
    c.masked = masked;
    c.revealable = revealable;
    c.caret = (int)c.text.size();
    g->controls.push_back(std::move(c));
  };
  auto envWide = [](const char* name) -> std::wstring {
    const char* v = std::getenv(name);
    return v && *v ? utf8ToWide(v) : std::wstring();
  };

  auto addToggle = [&](int id, const wchar_t* label, const wchar_t* tip) {
    Ctrl c{};
    c.id = id;
    c.kind = CtrlKind::Toggle;
    c.label = label;
    c.tooltip = tip;
    g->controls.push_back(std::move(c));
  };
  auto addChip = [&](int id, const wchar_t* label, const std::wstring& tip) {
    Ctrl c{};
    c.id = id;
    c.kind = CtrlKind::Chip;
    c.label = label;
    c.tooltip = tip;
    g->controls.push_back(std::move(c));
  };
  auto setTip = [&](int id, const wchar_t* tip) {
    if (Ctrl* c = findCtrl(id)) c->tooltip = tip;
  };
  addBtn(kCtrlPinToggle, L"", BtnVariant::Subtle, IconKind::Pin);
  addBtn(kCtrlThemeToggle, L"", BtnVariant::Subtle, IconKind::Moon);
  addBtn(kCtrlAbout, L"", BtnVariant::Subtle, IconKind::GitHub);
  addBtn(kCtrlCheckUpdate, L"", BtnVariant::Subtle, IconKind::GitHubUpdate);
  addBtn(kCtrlSettings, L"", BtnVariant::Subtle, IconKind::Settings);
  addBtn(kCtrlInfoClose, L"", BtnVariant::Subtle, IconKind::Close);
  addBtn(kCtrlInfoCopy, L"", BtnVariant::Subtle, IconKind::Copy);
  setTip(kCtrlSettings, L"设置");
  setTip(kCtrlCheckUpdate, L"检查 GitHub 更新 (v" APP_VERSION_W L")");
  setTip(kCtrlAbout, L"打开 GitHub 仓库");
  setTip(kCtrlPinToggle, L"窗口置顶");
  setTip(kCtrlThemeToggle, L"切换深色/浅色主题");
  setTip(kCtrlInfoClose, L"关闭提示");
  setTip(kCtrlInfoCopy, L"复制错误信息");
  addBtn(kCtrlOpenImage, L"打开文件", BtnVariant::Subtle, IconKind::OpenFolder);
  addBtn(kCtrlPasteImage, L"粘贴截图", BtnVariant::Subtle, IconKind::Clipboard);
  addBtn(kCtrlClearImage, L"", BtnVariant::Subtle, IconKind::Close);
  setTip(kCtrlClearImage, L"清空当前文件与识别结果");
  addCombo(kCtrlComboAlgorithm, L"识别算法", g_config.tableAlgorithms);
  if (Ctrl* alg = findCtrl(kCtrlComboAlgorithm)) {
    const std::wstring target = algorithmToDir(g->tableAlgorithm);
    for (int i = 0; i < alg->itemCount; ++i) {
      if (alg->items[i].dir == target) {
        alg->sel = i;
        break;
      }
    }
  }
  addCombo(kCtrlComboVlmDevice, L"VLM 推理设备", g_vlmDeviceChoices);
  if (Ctrl* dev = findCtrl(kCtrlComboVlmDevice)) {
    const std::wstring target = vlmDeviceToDir(g->vlmDevice);
    for (int i = 0; i < dev->itemCount; ++i) {
      if (dev->items[i].dir == target) {
        dev->sel = i;
        break;
      }
    }
  }
  addCombo(kCtrlComboOcrDevice, L"OCR 推理设备", g_ocrDeviceChoices);
  if (Ctrl* dev = findCtrl(kCtrlComboOcrDevice)) {
    const std::wstring target = ocrDeviceToDir(g->ocrDevice);
    for (int i = 0; i < dev->itemCount; ++i) {
      if (dev->items[i].dir == target) {
        dev->sel = i;
        break;
      }
    }
  }
  addCombo(kCtrlComboSource, L"文本来源", g_config.ocrSources);
  addCombo(kCtrlComboStruct, L"表格结构识别", g_config.structure);
  addCombo(kCtrlComboDet, L"文本检测", g_config.det);
  addCombo(kCtrlComboRec, L"文本识别", g_config.rec);
  {
    std::wstring token = utf8ToWide(loadCloudToken());
    if (token.empty()) token = envWide("PADDLEOCR_TOKEN");
    addEdit(kCtrlCloudTokenEdit, L"云端 Token", token, L"粘贴访问令牌", true, true);
  }
  addBtn(kCtrlCloudTokenSave, L"保存 Token", BtnVariant::Subtle, IconKind::Check);
  {
    std::wstring id = utf8ToWide(loadSecret(kTencentIdValue));
    if (id.empty()) id = envWide("TENCENTCLOUD_SECRET_ID");
    addEdit(kCtrlTencentIdEdit, L"腾讯云 SecretId", id, L"SecretId", false, false);
    std::wstring key = utf8ToWide(loadSecret(kTencentKeyValue));
    if (key.empty()) key = envWide("TENCENTCLOUD_SECRET_KEY");
    addEdit(kCtrlTencentKeyEdit, L"腾讯云 SecretKey", key, L"SecretKey", true, true);
  }
  addBtn(kCtrlTencentSave, L"保存腾讯云密钥", BtnVariant::Subtle, IconKind::Check);
  addChip(kCtrlEnhanceAuto, L"智能自动",
          L"开启后自动检测图像画质并按需修复（优先原图直出，仅检测到确凿缺陷时处理）；"
          L"点击下方任意单项开关或套用模板将自动切换为手动组合");
  addCombo(kCtrlComboPreprocessMode, L"", g_preprocessModeChoices);
  if (Ctrl* pm = findCtrl(kCtrlComboPreprocessMode)) {
    pm->sel = matchEnhanceTemplateIndex(g->enhance);
    pm->tooltip = L"一键勾选下方图像增强开关组合（套用后可直接点下方选项微调）";
  }
  for (int i = 0; i < kEnhanceItemCount; ++i) {
    addChip(kCtrlEnhanceChipBase + i, kEnhanceItems[i].shortLabel,
            std::wstring(kEnhanceItems[i].title) + L"：" + kEnhanceItems[i].subtitle);
  }
  addBtn(kCtrlEnhanceClear, L"清空", BtnVariant::Subtle, IconKind::None);
  setTip(kCtrlEnhanceClear, L"关闭智能自动并清空所有图像增强选项");
  addToggle(kCtrlToggleAutoCopy, L"识别后自动复制 TSV",
            L"仅影响窗口内发起的识别：完成后自动复制表格，可直接粘贴到 Excel / WPS。"
            L"快捷键/托盘的后台识别由设置中的独立开关控制");
  addBtn(kCtrlResetModels, L"恢复推荐方案", BtnVariant::Subtle, IconKind::Reset);
  addBtn(kCtrlRunOrCancel, L"开始识别", BtnVariant::Accent, IconKind::Play);
  addBtn(kCtrlExportXlsx, L"导出 XLSX", BtnVariant::Standard, IconKind::Export);
  addBtn(kCtrlCopyTable, L"复制表格 (TSV)", BtnVariant::Standard, IconKind::Copy);
  addBtn(kCtrlSendToWps, L"写入 WPS", BtnVariant::Standard, IconKind::Export);
  addBtn(kCtrlTablePrev, L"<", BtnVariant::Subtle, IconKind::None);
  addBtn(kCtrlTableNext, L">", BtnVariant::Subtle, IconKind::None);
  addBtn(kCtrlZoomOut, L"", BtnVariant::Subtle, IconKind::ZoomOut);
  addBtn(kCtrlZoomFit, L"适应", BtnVariant::Subtle, IconKind::None);
  addBtn(kCtrlZoom100, L"1:1", BtnVariant::Subtle, IconKind::None);
  addBtn(kCtrlZoomIn, L"", BtnVariant::Subtle, IconKind::ZoomIn);
  setTip(kCtrlZoomOut, L"缩小预览");
  setTip(kCtrlZoomFit, L"适应窗口大小");
  setTip(kCtrlZoom100, L"原始尺寸 (100%)");
  setTip(kCtrlZoomIn, L"放大预览");
  addBtn(kCtrlPdfPrev, L"", BtnVariant::Subtle, IconKind::ChevronLeft);
  addBtn(kCtrlPdfPageJump, L"1 / 1", BtnVariant::Subtle, IconKind::None);
  addBtn(kCtrlPdfNext, L"", BtnVariant::Subtle, IconKind::ChevronRight);
  setTip(kCtrlPdfPrev, L"上一页 (PageUp / Shift+滚轮)");
  setTip(kCtrlPdfPageJump, L"点击跳转到指定页码");
  setTip(kCtrlPdfNext, L"下一页 (PageDown / Shift+滚轮)");
  addEdit(kCtrlPdfRangeEdit, L"", L"", L"全部 (如 1-3,5)", false, false);
  setTip(kCtrlPdfRangeEdit, L"指定要识别的 PDF 页码范围，如 1-3,5；留空则识别全部页面");
  addChip(kCtrlPdfRangeCurrent, L"仅当前页", L"一键仅识别当前预览页，再次点击恢复全部页面");
  addChip(kCtrlPdfChipTextLayer, L"文本层",
          L"电子版 PDF 优先直接提取原生文本层；关闭则强制渲染后 OCR");
  addChip(kCtrlPdfChipMerge, L"跨页合并", L"自动拼接连续页面上的同结构表格并去除重复表头");
  addChip(kCtrlPdfChipStripNoise, L"去页眉脚",
          L"跨页合并时过滤页码、打印时间等页眉页脚噪点行");
  addBtn(kCtrlTableZoomOut, L"", BtnVariant::Subtle, IconKind::ZoomOut);
  addBtn(kCtrlTableZoomFit, L"适应", BtnVariant::Subtle, IconKind::None);
  addBtn(kCtrlTableZoom100, L"100%", BtnVariant::Subtle, IconKind::None);
  addBtn(kCtrlTableZoomIn, L"", BtnVariant::Subtle, IconKind::ZoomIn);
  setTip(kCtrlTableZoomOut, L"缩小结果 (Ctrl+滚轮 / Ctrl+-)");
  setTip(kCtrlTableZoomFit, L"适应面板宽度");
  setTip(kCtrlTableZoom100, L"重置缩放 (100% / Ctrl+0)");
  setTip(kCtrlTableZoomIn, L"放大结果 (Ctrl+滚轮 / Ctrl++)");
}

void syncControlStates() {
  initControls();
  auto setState = [&](int id, bool enabled, bool visible = true) {
    if (Ctrl* c = findCtrl(id)) {
      c->enabled = enabled;
      c->visible = visible;
    }
  };

  const bool hasImg = !g->imagePath.empty();
  const bool hasGrid = !g->grid.empty();
  const bool paddleCloud = sourceIsPaddleCloud();
  const bool tencent = sourceIsTencent();
  const bool cloud = paddleCloud || tencent;

  setState(kCtrlOpenImage, !g->busy);
  setState(kCtrlPasteImage, !g->busy);
  setState(kCtrlClearImage, !g->busy && hasImg, hasImg);
  auto shortcutSuffix = [&](ShortcutId sid) -> std::wstring {
    if (g->shortcuts[sid].empty()) return L"";
    return L" (" + hotkeyToString(g->shortcuts[sid].mods, g->shortcuts[sid].vk) + L")";
  };
  if (Ctrl* openBtn = findCtrl(kCtrlOpenImage)) {
    openBtn->tooltip = L"打开图片或 PDF 文件" + shortcutSuffix(kScOpenImage);
  }
  if (Ctrl* pasteBtn = findCtrl(kCtrlPasteImage)) {
    pasteBtn->tooltip = L"粘贴剪贴板截图" + shortcutSuffix(kScPasteImage);
  }
  const bool vlm = !tencent && algorithmUsesVlm();
  setState(kCtrlComboAlgorithm, !g->busy && !tencent, !tencent);
  setState(kCtrlComboVlmDevice, !g->busy && vlm, vlm);
  setState(kCtrlComboOcrDevice, !g->busy && !tencent && !vlm, !tencent && !vlm);
  setState(kCtrlComboSource, !g->busy);
  setState(kCtrlComboStruct, !g->busy && !vlm, !tencent && !vlm);
  setState(kCtrlComboDet, !g->busy && !cloud && !vlm, !cloud && !vlm);
  setState(kCtrlComboRec, !g->busy && !cloud && !vlm, !cloud && !vlm);
  setState(kCtrlCloudTokenEdit, !g->busy && !vlm, paddleCloud && !vlm);
  setState(kCtrlCloudTokenSave, !g->busy && !vlm, paddleCloud && !vlm);
  setState(kCtrlTencentIdEdit, !g->busy, tencent);
  setState(kCtrlTencentKeyEdit, !g->busy, tencent);
  setState(kCtrlTencentSave, !g->busy, tencent);
  const bool multiTables = g->tables.size() > 1;
  setState(kCtrlTablePrev, !g->busy && multiTables, multiTables);
  setState(kCtrlTableNext, !g->busy && multiTables, multiTables);
  const bool autoEnhanceOn = (g->enhance.mode == tr::PreprocessMode::Auto);
  if (Ctrl* au = findCtrl(kCtrlEnhanceAuto)) {
    au->enabled = !g->busy && !tencent;
    au->visible = !tencent;
    au->checked = autoEnhanceOn;
    au->tooltip =
        tencent
            ? L"腾讯云模式由云端直接处理，不适用本地图像增强"
            : L"开启后自动检测图像画质并按需修复（优先原图直出，仅检测到确凿缺陷时处理）；"
              L"点击下方任意单项开关或套用模板将自动切换为手动组合";
  }
  setState(kCtrlComboPreprocessMode, !g->busy && !tencent, !tencent);
  if (Ctrl* pm = findCtrl(kCtrlComboPreprocessMode)) {
    pm->sel = matchEnhanceTemplateIndex(g->enhance);
  }
  for (int i = 0; i < kEnhanceItemCount; ++i) {
    if (Ctrl* chip = findCtrl(kCtrlEnhanceChipBase + i)) {
      chip->enabled = !g->busy && !tencent;
      chip->visible = true;
      chip->checked = !autoEnhanceOn && (g->enhance.*(kEnhanceItems[i].field));
      if (tencent) {
        chip->tooltip = L"腾讯云模式由云端直接处理，不适用本地图像增强";
      } else if (autoEnhanceOn) {
        chip->tooltip = std::wstring(kEnhanceItems[i].title) + L"：" +
                        kEnhanceItems[i].subtitle +
                        L"（当前为智能自动，点击将切回手动并启用此项）";
      } else {
        chip->tooltip = std::wstring(kEnhanceItems[i].title) + L"：" +
                        kEnhanceItems[i].subtitle;
      }
    }
  }
  const bool hasAnyEnhance = g->enhance.hasActiveModeOrFlags();
  setState(kCtrlEnhanceClear, !g->busy && !tencent && hasAnyEnhance, !tencent && hasAnyEnhance);
  setState(kCtrlToggleAutoCopy, !g->busy, true);
  if (Ctrl* ac = findCtrl(kCtrlToggleAutoCopy)) {
    ac->checked = g->autoCopyTsv;
  }
  setState(kCtrlResetModels, !g->busy);
  setState(kCtrlExportXlsx, !g->busy && hasGrid);
  setState(kCtrlCopyTable, !g->busy && hasGrid);
  setState(kCtrlSendToWps, !g->busy && hasGrid && !g->wpsWriting);
  setState(kCtrlZoomOut, hasImg, hasImg);
  setState(kCtrlZoomFit, hasImg, hasImg);
  setState(kCtrlZoom100, hasImg, hasImg);
  setState(kCtrlZoomIn, hasImg, hasImg);
  const bool hasPdf = hasImg && g->pdfPageCount > 0;
  const bool multiPdf = hasImg && g->pdfPageCount > 1;
  setState(kCtrlPdfPrev, multiPdf && g->pdfCurrentPage > 0, multiPdf);
  setState(kCtrlPdfPageJump, multiPdf, multiPdf);
  setState(kCtrlPdfNext, multiPdf && g->pdfCurrentPage + 1 < g->pdfPageCount, multiPdf);
  if (Ctrl* pageBtn = findCtrl(kCtrlPdfPageJump); pageBtn && multiPdf) {
    pageBtn->label =
        std::to_wstring(g->pdfCurrentPage + 1) + L" / " + std::to_wstring(g->pdfPageCount);
  }
  setState(kCtrlPdfRangeEdit, !g->busy && multiPdf, multiPdf);
  setState(kCtrlPdfRangeCurrent, !g->busy && multiPdf, multiPdf);
  if (Ctrl* curBtn = findCtrl(kCtrlPdfRangeCurrent)) {
    const std::wstring curStr = std::to_wstring(g->pdfCurrentPage + 1);
    std::wstring rangeStr;
    if (Ctrl* rangeEdit = findCtrl(kCtrlPdfRangeEdit)) rangeStr = trimWide(rangeEdit->text);
    curBtn->checked = multiPdf && (rangeStr == curStr);
  }
  const tr::TableAlgorithm curAlgo = currentTableAlgorithm();
  const bool algoSupportsTextLayer =
      !tencent && curAlgo != tr::TableAlgorithm::MinerU &&
      curAlgo != tr::TableAlgorithm::MinerUAdvanced;
  setState(kCtrlPdfChipTextLayer, !g->busy && hasPdf && !tencent, hasPdf);
  if (Ctrl* tl = findCtrl(kCtrlPdfChipTextLayer)) {
    tl->checked = g->pdfOpts.textLayer;
    if (tencent) {
      tl->tooltip = L"腾讯云模式由云端直接处理，不使用本地 PDF 文本层";
    } else if (!algoSupportsTextLayer) {
      tl->tooltip =
          L"当前算法始终走渲染识别；切换为「自研」或「MinerU2.5-Pro 标准版」时优先提取电子 PDF 文本层";
    } else {
      tl->tooltip = L"电子版 PDF 优先直接提取原生文本层；关闭则强制渲染后 OCR";
    }
  }
  setState(kCtrlPdfChipMerge, !g->busy && multiPdf, multiPdf);
  if (Ctrl* mg = findCtrl(kCtrlPdfChipMerge)) {
    mg->checked = g->pdfOpts.mergePages;
  }
  setState(kCtrlPdfChipStripNoise, !g->busy && multiPdf && g->pdfOpts.mergePages, multiPdf);
  if (Ctrl* sn = findCtrl(kCtrlPdfChipStripNoise)) {
    sn->checked = g->pdfOpts.stripPageNoise && g->pdfOpts.mergePages;
  }
  setState(kCtrlTableZoomOut, !g->busy && hasGrid, hasGrid);
  setState(kCtrlTableZoomFit, !g->busy && hasGrid, hasGrid);
  setState(kCtrlTableZoom100, !g->busy && hasGrid, hasGrid);
  setState(kCtrlTableZoomIn, !g->busy && hasGrid, hasGrid);
  setState(kCtrlInfoClose, true, g->infoBar.visible());
  setState(kCtrlInfoCopy, true,
           g->infoBar.visible() && g->infoBar.severity == InfoSeverity::Error);

  if (Ctrl* themeBtn = findCtrl(kCtrlThemeToggle)) {
    themeBtn->icon = g->dark ? IconKind::Sun : IconKind::Moon;
    themeBtn->tooltip = g->dark ? L"切换到浅色模式" : L"切换到深色模式";
  }
  if (Ctrl* pinBtn = findCtrl(kCtrlPinToggle)) {
    pinBtn->checked = g->alwaysOnTop;
    pinBtn->tooltip = g->alwaysOnTop ? L"取消窗口置顶" : L"窗口置顶";
  }
  if (Ctrl* updBtn = findCtrl(kCtrlCheckUpdate)) {
    updBtn->enabled = true;
    updBtn->checked = !g->stagedUpdateVersion.empty() || !g->availableUpdate.version.empty();
    if (g->updateDownloading) {
      const std::wstring pctStr =
          g->updateProgressPct >= 0 ? (L" (" + std::to_wstring(g->updateProgressPct) + L"%)") : L"";
      updBtn->tooltip = L"正在下载更新 " + formatVersionLabel(utf8ToWide(g->availableUpdate.version)) + pctStr +
                        L"（点击查看进度）";
    } else if (g->updateChecking) {
      updBtn->tooltip = L"正在检查 GitHub 更新…（点击查看）";
    } else if (!g->stagedUpdateVersion.empty()) {
      updBtn->tooltip = L"新版本 " + formatVersionLabel(g->stagedUpdateVersion) + L" 已就绪（点击立即重启更新）";
    } else if (!g->availableUpdate.version.empty()) {
      updBtn->tooltip =
          L"发现新版本 " + formatVersionLabel(utf8ToWide(g->availableUpdate.version)) + L"（点击查看更新）";
    } else {
      updBtn->tooltip = L"检查 GitHub 更新 (v" APP_VERSION_W L")";
    }
  }
  if (Ctrl* runBtn = findCtrl(kCtrlRunOrCancel)) {
    if (g->busy) {
      const bool cancelling = g->cancel.load();
      runBtn->enabled = !cancelling;
      runBtn->variant = BtnVariant::Danger;
      runBtn->icon = IconKind::Stop;
      runBtn->label = cancelling ? L"正在取消…" : L"取消识别";
    } else {
      runBtn->enabled = hasImg;
      runBtn->variant = BtnVariant::Accent;
      runBtn->icon = IconKind::Play;
      runBtn->label = hasGrid ? L"重新识别" : L"开始识别";
    }
  }
}

void layoutUI() {
  initControls();
  if (g->hwnd) {
    RECT rc{};
    GetClientRect(g->hwnd, &rc);
    float scale = g->dpi / 96.0f;
    g->clientDip = D2D1::SizeF((rc.right - rc.left) / scale, (rc.bottom - rc.top) / scale);
  }
  const float W = g->clientDip.width;
  const float H = g->clientDip.height;
  if (W < 10.0f || H < 10.0f) return;

  const float titleH = 44.0f;
  const float capBtnW = 46.0f;
  const float pad = 16.0f;
  const float sidebarW = 264.0f;

  // Title bar
  g->layout.titleBar = D2D1::RectF(0, 0, W, titleH);
  g->layout.capClose = D2D1::RectF(W - capBtnW, 0, W, titleH);
  g->layout.capMax = D2D1::RectF(W - 2 * capBtnW, 0, W - capBtnW, titleH);
  g->layout.capMin = D2D1::RectF(W - 3 * capBtnW, 0, W - 2 * capBtnW, titleH);

  // Uniform titlebar utility icon row (right-to-left before the caption divider).
  const float tbBtnW = 32.0f;
  const float tbBtnGap = 4.0f;
  const float tbTop = 7.0f;
  const float tbBot = titleH - 7.0f;
  float tbRight = g->layout.capMin.left - 12.0f;
  for (int id : {kCtrlThemeToggle, kCtrlPinToggle, kCtrlAbout, kCtrlCheckUpdate, kCtrlSettings}) {
    if (Ctrl* c = findCtrl(id)) {
      c->rect = D2D1::RectF(tbRight - tbBtnW, tbTop, tbRight, tbBot);
      tbRight -= (tbBtnW + tbBtnGap);
    }
  }

  // Column 1 (Left): Model Configuration & Recognition/Export Actions
  g->layout.sidebar = D2D1::RectF(0, titleH, sidebarW, H);
  const float sx = pad;
  const float sw = sidebarW - 2 * pad;
  const float halfW = (sw - 8.0f) * 0.5f;
  const float cardTop = titleH + 10.0f;
  const float innerX = sx + 12.0f;
  const float innerW = sw - 24.0f;
  float cy = cardTop + 32.0f;

  auto placeCombo = [&](int id) {
    cy += 17.0f;
    if (Ctrl* c = findCtrl(id)) c->rect = D2D1::RectF(innerX, cy, innerX + innerW, cy + 31.0f);
    cy += 31.0f + 5.0f;
  };
  const bool paddleCloud = sourceIsPaddleCloud();
  const bool tencent = sourceIsTencent();

  auto placeEdit = [&](int id) {
    cy += 17.0f;
    if (Ctrl* e = findCtrl(id)) e->rect = D2D1::RectF(innerX, cy, innerX + innerW, cy + 31.0f);
    cy += 31.0f + 5.0f;
  };

  const bool vlm = !tencent && algorithmUsesVlm();
  placeCombo(kCtrlComboSource);
  if (!tencent) placeCombo(kCtrlComboAlgorithm);
  if (vlm) placeCombo(kCtrlComboVlmDevice);
  if (!tencent && !vlm) placeCombo(kCtrlComboOcrDevice);
  if (paddleCloud && !vlm) {
    placeEdit(kCtrlCloudTokenEdit);
    if (Ctrl* b = findCtrl(kCtrlCloudTokenSave))
      b->rect = D2D1::RectF(innerX, cy, innerX + innerW, cy + 30.0f);
    cy += 30.0f + 6.0f;
  }
  if (tencent) {
    placeEdit(kCtrlTencentIdEdit);
    placeEdit(kCtrlTencentKeyEdit);
    if (Ctrl* b = findCtrl(kCtrlTencentSave))
      b->rect = D2D1::RectF(innerX, cy, innerX + innerW, cy + 30.0f);
    cy += 30.0f + 6.0f;
  }
  if (!tencent && !vlm) placeCombo(kCtrlComboStruct);
  if (!paddleCloud && !tencent && !vlm) {
    placeCombo(kCtrlComboDet);
    placeCombo(kCtrlComboRec);
  }

  // Hairline divider + direct 1-click image-enhancement chips + auto-copy toggle.
  g->layout.modelOptionsDividerY = cy + 2.0f;
  cy += 7.0f;
  g->layout.enhanceHeader = D2D1::RectF(innerX, cy, innerX + innerW - 42.0f, cy + 18.0f);
  if (Ctrl* clr = findCtrl(kCtrlEnhanceClear)) {
    clr->rect = D2D1::RectF(innerX + innerW - 38.0f, cy - 1.0f, innerX + innerW + 2.0f, cy + 19.0f);
  }
  cy += 21.0f;
  if (!tencent) {
    const float autoW = 74.0f;
    const float rowGap = 6.0f;
    if (Ctrl* au = findCtrl(kCtrlEnhanceAuto)) {
      au->rect = D2D1::RectF(innerX, cy, innerX + autoW, cy + 29.0f);
    }
    if (Ctrl* pm = findCtrl(kCtrlComboPreprocessMode)) {
      pm->rect = D2D1::RectF(innerX + autoW + rowGap, cy, innerX + innerW, cy + 29.0f);
    }
    cy += 29.0f + 6.0f;
  }
  const float chipGap = 5.0f;
  const float chipH = 24.0f;
  const float chipW3 = (innerW - 2.0f * chipGap) / 3.0f;
  for (int i = 0; i < kEnhanceItemCount; ++i) {
    const int row = i / 3, col = i % 3;
    if (Ctrl* c = findCtrl(kCtrlEnhanceChipBase + i)) {
      const float x0 = innerX + (float)col * (chipW3 + chipGap);
      const float y0 = cy + (float)row * (chipH + chipGap);
      c->rect = D2D1::RectF(x0, y0, x0 + chipW3, y0 + chipH);
    }
  }
  cy += 2.0f * chipH + chipGap + 6.0f;

  if (Ctrl* c = findCtrl(kCtrlToggleAutoCopy)) {
    c->rect = D2D1::RectF(innerX - 4.0f, cy, innerX + innerW + 4.0f, cy + 26.0f);
  }
  cy += 26.0f + 5.0f;

  if (Ctrl* c = findCtrl(kCtrlResetModels)) {
    c->rect = D2D1::RectF(innerX, cy, innerX + innerW, cy + 28.0f);
  }
  cy += 28.0f + 8.0f;
  g->layout.modelCard = D2D1::RectF(sx, cardTop, sx + sw, cy);

  const float bottomGroupH = 42.0f + 10.0f + 36.0f + 8.0f + 36.0f;
  float by = std::max(cy + 8.0f, H - pad - bottomGroupH);
  if (Ctrl* c = findCtrl(kCtrlRunOrCancel)) c->rect = D2D1::RectF(sx, by, sx + sw, by + 42.0f);
  by += 42.0f + 10.0f;
  if (Ctrl* c = findCtrl(kCtrlExportXlsx)) {
    c->rect = D2D1::RectF(sx, by, sx + halfW, by + 36.0f);
  }
  if (Ctrl* c = findCtrl(kCtrlSendToWps)) {
    c->rect = D2D1::RectF(sx + halfW + 8.0f, by, sx + sw, by + 36.0f);
  }
  by += 36.0f + 8.0f;
  if (Ctrl* c = findCtrl(kCtrlCopyTable)) c->rect = D2D1::RectF(sx, by, sx + sw, by + 36.0f);

  // Columns 2 & 3 workspace (Middle: Image Preview | Right: Result DataGrid)
  const float rx = sidebarW + 4.0f;
  const float rw = std::max(320.0f, W - rx - pad);
  float ry = titleH + 10.0f;

  // Optional Fluent InfoBar spanning across middle + right columns
  if (g->infoBar.visible()) {
    g->layout.infoBar = D2D1::RectF(rx, ry, rx + rw, ry + 40.0f);
    if (Ctrl* c = findCtrl(kCtrlInfoClose)) {
      c->rect = D2D1::RectF(rx + rw - 34.0f, ry + 6.0f, rx + rw - 6.0f, ry + 34.0f);
    }
    if (Ctrl* c = findCtrl(kCtrlInfoCopy)) {
      c->rect = D2D1::RectF(rx + rw - 64.0f, ry + 6.0f, rx + rw - 36.0f, ry + 34.0f);
    }
    ry += 40.0f + 12.0f;
  } else {
    g->layout.infoBar = D2D1::RectF(0, 0, 0, 0);
  }

  const float botY = H - pad;
  const float splitterW = 12.0f;
  const float minMidW = 250.0f;
  const float minRightW = 280.0f;
  const float cardHdrH = 42.0f;

  float previewW = (rw - splitterW) * g->splitRatio;
  previewW = std::clamp(previewW, minMidW, std::max(minMidW, rw - splitterW - minRightW));

  // Column 2 (Middle): Document / Image Preview Card
  const float midL = rx;
  const float midR = rx + previewW;
  const bool hasImg = !g->imagePath.empty();
  const bool hasPdf = hasImg && g->pdfPageCount > 0;
  const bool multiPdf = hasImg && g->pdfPageCount > 1;
  g->layout.previewCard = D2D1::RectF(midL, ry, midR, botY);
  g->layout.previewHeader = D2D1::RectF(midL, ry, midR, ry + cardHdrH);
  float pdfBarH = 0.0f;
  g->layout.previewPdfRangeLabel = D2D1::RectF(0, 0, 0, 0);
  if (hasPdf) {
    const float barL = midL + 12.0f;
    const float barR = midR - 12.0f;
    const float barT = ry + cardHdrH;
    if (!multiPdf) {
      pdfBarH = 36.0f;
      g->layout.previewPdfRangeLabel = D2D1::RectF(barL, barT, barL + 84.0f, barT + pdfBarH);
      const float chipY = barT + (pdfBarH - 24.0f) * 0.5f;
      if (Ctrl* c = findCtrl(kCtrlPdfChipTextLayer)) {
        c->rect = D2D1::RectF(barR - 64.0f, chipY, barR, chipY + 24.0f);
      }
    } else if (previewW >= 460.0f) {
      pdfBarH = 40.0f;
      const float midBarY = barT + pdfBarH * 0.5f;
      const float pdfChipGap = 5.0f;
      const float wStrip = 64.0f;
      const float wMerge = 64.0f;
      const float wText = 54.0f;
      float rxChip = barR;
      if (Ctrl* c = findCtrl(kCtrlPdfChipStripNoise)) {
        c->rect = D2D1::RectF(rxChip - wStrip, midBarY - 12.0f, rxChip, midBarY + 12.0f);
        rxChip -= (wStrip + pdfChipGap);
      }
      if (Ctrl* c = findCtrl(kCtrlPdfChipMerge)) {
        c->rect = D2D1::RectF(rxChip - wMerge, midBarY - 12.0f, rxChip, midBarY + 12.0f);
        rxChip -= (wMerge + pdfChipGap);
      }
      if (Ctrl* c = findCtrl(kCtrlPdfChipTextLayer)) {
        c->rect = D2D1::RectF(rxChip - wText, midBarY - 12.0f, rxChip, midBarY + 12.0f);
        rxChip -= (wText + 10.0f);
      }
      g->layout.previewPdfRangeLabel = D2D1::RectF(barL, barT, barL + 30.0f, barT + pdfBarH);
      const float editL = barL + 32.0f;
      const float curBtnW = 62.0f;
      const float editW = std::clamp(rxChip - editL - curBtnW - 6.0f, 82.0f, 136.0f);
      if (Ctrl* c = findCtrl(kCtrlPdfRangeEdit)) {
        c->rect = D2D1::RectF(editL, midBarY - 13.0f, editL + editW, midBarY + 13.0f);
      }
      if (Ctrl* c = findCtrl(kCtrlPdfRangeCurrent)) {
        c->rect = D2D1::RectF(editL + editW + 6.0f, midBarY - 12.0f, editL + editW + 6.0f + curBtnW,
                              midBarY + 12.0f);
      }
    } else {
      pdfBarH = 70.0f;
      const float row1T = barT + 6.0f;
      const float row1B = row1T + 26.0f;
      g->layout.previewPdfRangeLabel = D2D1::RectF(barL, row1T, barL + 30.0f, row1B);
      const float curBtnW = 62.0f;
      const float editL = barL + 32.0f;
      const float editR = std::max(editL + 48.0f, barR - curBtnW - 6.0f);
      if (Ctrl* c = findCtrl(kCtrlPdfRangeEdit)) {
        c->rect = D2D1::RectF(editL, row1T, editR, row1B);
      }
      if (Ctrl* c = findCtrl(kCtrlPdfRangeCurrent)) {
        c->rect = D2D1::RectF(editR + 6.0f, row1T + 1.0f, barR, row1B - 1.0f);
      }
      const float row2T = row1B + 8.0f;
      const float row2B = row2T + 24.0f;
      const float pdfChipGap = 5.0f;
      const float chipW = std::max(40.0f, (barR - barL - 2.0f * pdfChipGap) / 3.0f);
      const int chipIds[3] = {kCtrlPdfChipTextLayer, kCtrlPdfChipMerge, kCtrlPdfChipStripNoise};
      for (int k = 0; k < 3; ++k) {
        if (Ctrl* c = findCtrl(chipIds[k])) {
          const float x0 = barL + (float)k * (chipW + pdfChipGap);
          c->rect = D2D1::RectF(x0, row2T, x0 + chipW, row2B);
        }
      }
    }
    g->layout.previewPdfBar = D2D1::RectF(midL + 1.0f, barT, midR - 1.0f, barT + pdfBarH);
  } else {
    g->layout.previewPdfBar = D2D1::RectF(0, 0, 0, 0);
  }
  g->layout.previewCanvas =
      D2D1::RectF(midL + 1.0f, ry + cardHdrH + pdfBarH, midR - 1.0f, botY - 1.0f);
  g->layout.previewActionDividerX = 0.0f;
  {
    // Centered empty-state drop card housing primary image-input actions.
    const float cW = std::max(0.0f, g->layout.previewCanvas.right - g->layout.previewCanvas.left);
    const float cH = std::max(0.0f, g->layout.previewCanvas.bottom - g->layout.previewCanvas.top);
    const float czW = std::min(std::clamp(cW * 0.66f, 224.0f, 304.0f), std::max(0.0f, cW - 24.0f));
    const float czH = std::min(std::clamp(cH * 0.44f, 196.0f, 224.0f), std::max(0.0f, cH - 24.0f));
    const float ccx = (g->layout.previewCanvas.left + g->layout.previewCanvas.right) * 0.5f;
    const float ccy = (g->layout.previewCanvas.top + g->layout.previewCanvas.bottom) * 0.5f;
    g->layout.previewClickZone =
        D2D1::RectF(ccx - czW * 0.5f, ccy - czH * 0.5f, ccx + czW * 0.5f, ccy + czH * 0.5f);
  }

  if (!hasImg) {
    // Empty state: integrate Open & Paste directly inside the centered drop card.
    g->layout.previewZoomDock = D2D1::RectF(0, 0, 0, 0);
    g->layout.previewPageDock = D2D1::RectF(0, 0, 0, 0);
    const D2D1_RECT_F& dz = g->layout.previewClickZone;
    const float dcx = (dz.left + dz.right) * 0.5f;
    const float dcy = (dz.top + dz.bottom) * 0.5f;
    const float btnGap = 8.0f;
    const float btnRowW = std::max(120.0f, (dz.right - dz.left) - 36.0f);
    const float btnW = (btnRowW - btnGap) * 0.5f;
    const float btnL = dcx - btnRowW * 0.5f;
    const float by1 = dcy + 22.0f;
    const float by2 = by1 + 34.0f;
    if (Ctrl* c = findCtrl(kCtrlOpenImage)) {
      c->variant = BtnVariant::Accent;
      c->label = (btnW >= 88.0f) ? L"打开文件" : L"打开";
      c->rect = D2D1::RectF(btnL, by1, btnL + btnW, by2);
    }
    if (Ctrl* c = findCtrl(kCtrlPasteImage)) {
      c->variant = BtnVariant::Standard;
      c->label = (btnW >= 88.0f) ? L"粘贴截图" : L"粘贴";
      c->rect = D2D1::RectF(btnL + btnW + btnGap, by1, btnL + btnRowW, by2);
    }
  } else {
    // Loaded state: blend Open / Paste / Clear into previewHeader as subtle Fluent actions.
    const float hy1 = ry + 8.0f;
    const float hy2 = ry + cardHdrH - 8.0f;
    float hx = midR - 10.0f;
    if (Ctrl* c = findCtrl(kCtrlClearImage)) {
      c->rect = D2D1::RectF(hx - 26.0f, hy1, hx, hy2);
      hx -= 26.0f;
    }
    g->layout.previewActionDividerX = hx - 6.0f;
    hx -= 12.0f;
    const bool fullLbl = (previewW >= 360.0f);
    const bool shortLbl = (!fullLbl && previewW >= 290.0f);
    const float actW = fullLbl ? 82.0f : (shortLbl ? 56.0f : 28.0f);
    if (Ctrl* c = findCtrl(kCtrlPasteImage)) {
      c->variant = BtnVariant::Subtle;
      c->label = fullLbl ? L"粘贴截图" : (shortLbl ? L"粘贴" : L"");
      c->rect = D2D1::RectF(hx - actW, hy1, hx, hy2);
      hx -= (actW + 4.0f);
    }
    if (Ctrl* c = findCtrl(kCtrlOpenImage)) {
      c->variant = BtnVariant::Subtle;
      c->label = fullLbl ? L"打开文件" : (shortLbl ? L"打开" : L"");
      c->rect = D2D1::RectF(hx - actW, hy1, hx, hy2);
    }

    // Floating bottom-center zoom capsule (+ PDF page capsule when multi-page) inside previewCanvas.
    const D2D1_RECT_F& cv = g->layout.previewCanvas;
    const float dockW = 164.0f;
    const float dockH = 34.0f;
    const float dockCx = (cv.left + cv.right) * 0.5f;
    const float dockB = cv.bottom - 12.0f;
    const float dockT = dockB - dockH;
    float dockL = dockCx - dockW * 0.5f;
    if (g->pdfPageCount > 1) {
      const std::wstring pageLbl =
          std::to_wstring(g->pdfCurrentPage + 1) + L" / " + std::to_wstring(g->pdfPageCount);
      const float lblW = std::max(44.0f, textWidth(pageLbl, g->fmtBodyCenter) + 16.0f);
      const float pageDockW = 8.0f + 26.0f + 2.0f + lblW + 2.0f + 26.0f + 8.0f;
      const float dockGap = 8.0f;
      const float canvasW = std::max(0.0f, cv.right - cv.left);
      float pageDockL = 0.0f;
      float pageDockT = 0.0f;
      if (canvasW >= pageDockW + dockGap + dockW + 16.0f) {
        const float totalW = pageDockW + dockGap + dockW;
        pageDockL = dockCx - totalW * 0.5f;
        pageDockT = dockT;
        dockL = pageDockL + pageDockW + dockGap;
      } else {
        pageDockL = dockCx - pageDockW * 0.5f;
        pageDockT = dockT - dockH - 6.0f;
        dockL = dockCx - dockW * 0.5f;
      }
      g->layout.previewPageDock =
          D2D1::RectF(pageDockL, pageDockT, pageDockL + pageDockW, pageDockT + dockH);
      float px = pageDockL + 8.0f;
      const float py1 = pageDockT + 4.0f, py2 = pageDockT + dockH - 4.0f;
      if (Ctrl* c = findCtrl(kCtrlPdfPrev)) {
        c->rect = D2D1::RectF(px, py1, px + 26.0f, py2);
        px += 28.0f;
      }
      if (Ctrl* c = findCtrl(kCtrlPdfPageJump)) {
        c->rect = D2D1::RectF(px, py1, px + lblW, py2);
        px += lblW + 2.0f;
      }
      if (Ctrl* c = findCtrl(kCtrlPdfNext)) {
        c->rect = D2D1::RectF(px, py1, px + 26.0f, py2);
      }
    } else {
      g->layout.previewPageDock = D2D1::RectF(0, 0, 0, 0);
    }
    const float dockR = dockL + dockW;
    g->layout.previewZoomDock = D2D1::RectF(dockL, dockT, dockR, dockB);
    float zx = dockL + 8.0f;
    const float zy1 = dockT + 4.0f, zy2 = dockB - 4.0f;
    if (Ctrl* c = findCtrl(kCtrlZoomOut)) {
      c->rect = D2D1::RectF(zx, zy1, zx + 28.0f, zy2);
      zx += 32.0f;
    }
    if (Ctrl* c = findCtrl(kCtrlZoomFit)) {
      c->rect = D2D1::RectF(zx, zy1, zx + 44.0f, zy2);
      zx += 48.0f;
    }
    if (Ctrl* c = findCtrl(kCtrlZoom100)) {
      c->rect = D2D1::RectF(zx, zy1, zx + 36.0f, zy2);
      zx += 40.0f;
    }
    if (Ctrl* c = findCtrl(kCtrlZoomIn)) {
      c->rect = D2D1::RectF(zx, zy1, zx + 28.0f, zy2);
    }
  }

  // Vertical Splitter
  g->layout.splitter = D2D1::RectF(midR, ry, midR + splitterW, botY);

  // Column 3 (Right): Result DataGrid Card
  const float rightL = midR + splitterW;
  const float rightR = rx + rw;
  g->layout.tableCard = D2D1::RectF(rightL, ry, rightR, botY);
  g->layout.tableHeader = D2D1::RectF(rightL, ry, rightR, ry + cardHdrH);
  g->layout.tableBody = D2D1::RectF(rightL + 1.0f, ry + cardHdrH, rightR - 1.0f, botY - 1.0f);
  {
    float tx = rightR - 10.0f;
    const float ty1 = ry + 8.0f, ty2 = ry + cardHdrH - 8.0f;
    if (Ctrl* c = findCtrl(kCtrlTableZoomIn)) {
      c->rect = D2D1::RectF(tx - 28.0f, ty1, tx, ty2);
      tx -= 32.0f;
    }
    if (Ctrl* c = findCtrl(kCtrlTableZoom100)) {
      c->rect = D2D1::RectF(tx - 46.0f, ty1, tx, ty2);
      tx -= 50.0f;
    }
    if (Ctrl* c = findCtrl(kCtrlTableZoomFit)) {
      c->rect = D2D1::RectF(tx - 44.0f, ty1, tx, ty2);
      tx -= 48.0f;
    }
    if (Ctrl* c = findCtrl(kCtrlTableZoomOut)) {
      c->rect = D2D1::RectF(tx - 28.0f, ty1, tx, ty2);
      tx -= 36.0f;
    }
    if (g->tables.size() > 1) {
      const float bw = 26.0f, gap = 4.0f;
      const float midY = ry + cardHdrH * 0.5f;
      if (Ctrl* next = findCtrl(kCtrlTableNext)) {
        next->rect = D2D1::RectF(tx - bw, midY - 13.0f, tx, midY + 13.0f);
        tx -= bw + gap;
      }
      if (Ctrl* prev = findCtrl(kCtrlTablePrev)) {
        prev->rect = D2D1::RectF(tx - bw, midY - 13.0f, tx, midY + 13.0f);
      }
    }
  }

  layoutModals();

  syncControlStates();
}

// Centred Fluent modals. Computed from the current client size so they stay centred and fit
// regardless of when DPI/exact dimensions settle (layoutUI and paint both call this).
void layoutModals() {
  const float W = g->clientDip.width, H = g->clientDip.height;
  if (W < 10.0f || H < 10.0f) return;

  // Close-confirmation dialog (unified Fluent card-modal proportions).
  {
    const float dlgW = std::min(448.0f, W - 40.0f);
    const float dlgH = 212.0f;
    const float footerH = 58.0f;
    const float dcx = W * 0.5f, dcy = H * 0.5f;
    D2D1_RECT_F& d = g->closeDialogRect;
    d = D2D1::RectF(dcx - dlgW * 0.5f, dcy - dlgH * 0.5f, dcx + dlgW * 0.5f, dcy + dlgH * 0.5f);
    g->closeDialogCloseBtn =
        D2D1::RectF(d.right - 40.0f, d.top + 12.0f, d.right - 12.0f, d.top + 40.0f);
    const float bH = 34.0f, bGap = 10.0f, bPadR = 22.0f;
    const float footerMidY = d.bottom - footerH * 0.5f;
    const float btnTop = footerMidY - bH * 0.5f;
    const float btnBottom = footerMidY + bH * 0.5f;
    const float btnRight = d.right - bPadR;
    const float minW = 140.0f, exitW = 108.0f;
    g->closeDialogMinBtn = D2D1::RectF(btnRight - minW, btnTop, btnRight, btnBottom);
    g->closeDialogExitBtn = D2D1::RectF(btnRight - minW - bGap - exitW, btnTop,
                                        btnRight - minW - bGap, btnBottom);
  }

  // Update dialog (unified Fluent card-modal proportions).
  {
    const float dlgW = std::min(484.0f, W - 40.0f);
    const float dlgH = 290.0f;
    const float footerH = 58.0f;
    const float dcx = W * 0.5f, dcy = H * 0.5f;
    D2D1_RECT_F& d = g->updateDialogRect;
    d = D2D1::RectF(dcx - dlgW * 0.5f, dcy - dlgH * 0.5f, dcx + dlgW * 0.5f, dcy + dlgH * 0.5f);
    g->updateDialogCloseBtn =
        D2D1::RectF(d.right - 40.0f, d.top + 12.0f, d.right - 12.0f, d.top + 40.0f);

    const float bH = 34.0f, bGap = 10.0f, bPadR = 22.0f;
    const float footerMidY = d.bottom - footerH * 0.5f;
    const float btnTop = footerMidY - bH * 0.5f;
    const float btnBottom = footerMidY + bH * 0.5f;
    const float btnRight = d.right - bPadR;

    float priW = 132.0f;
    float secW = 104.0f;
    bool hasSec = true;
    switch (g->updatePhase) {
      case UpdateDialogPhase::Checking:
        priW = 112.0f;
        hasSec = false;
        break;
      case UpdateDialogPhase::Available:
        priW = 136.0f;
        secW = 100.0f;
        break;
      case UpdateDialogPhase::Downloading:
        priW = 116.0f;
        secW = 104.0f;
        break;
      case UpdateDialogPhase::Ready:
        priW = 148.0f;
        secW = 108.0f;
        break;
      case UpdateDialogPhase::UpToDate:
        priW = 104.0f;
        hasSec = false;
        break;
      case UpdateDialogPhase::Error:
        priW = 104.0f;
        secW = 92.0f;
        break;
      default:
        priW = 104.0f;
        hasSec = false;
        break;
    }
    g->updateDialogPrimaryBtn = D2D1::RectF(btnRight - priW, btnTop, btnRight, btnBottom);
    if (hasSec) {
      g->updateDialogSecondaryBtn =
          D2D1::RectF(btnRight - priW - bGap - secW, btnTop, btnRight - priW - bGap, btnBottom);
    } else {
      g->updateDialogSecondaryBtn = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }

    const bool hasLink =
        (g->updatePhase == UpdateDialogPhase::Available ||
         g->updatePhase == UpdateDialogPhase::Ready ||
         g->updatePhase == UpdateDialogPhase::Error) &&
        !g_config.githubOwner.empty() && !g_config.githubRepo.empty();
    if (hasLink) {
      g->updateDialogLinkRect = D2D1::RectF(d.left + 22.0f, d.bottom - footerH - 28.0f,
                                            d.left + 228.0f, d.bottom - footerH - 6.0f);
    } else {
      g->updateDialogLinkRect = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
  }

  // Settings dialog: WinUI 3 two-pane Fluent layout (left nav rail + right content pane).
  {
    const float setW = std::min(744.0f, W - 40.0f);
    const float setH = std::min(568.0f, H - 40.0f);
    const float scx = W * 0.5f, scy = H * 0.5f;
    D2D1_RECT_F& sr = g->settingsRect;
    sr = D2D1::RectF(scx - setW * 0.5f, scy - setH * 0.5f, scx + setW * 0.5f, scy + setH * 0.5f);
    const float L = sr.left, T = sr.top, R = sr.right, B = sr.bottom;
    const float footerH = 60.0f;
    const float footerTop = B - footerH;
    const float navW = 166.0f;
    const float navR = L + navW;
    g->settingsNavRight = navR;
    g->settingsFooterTop = footerTop;

    g->settingsCloseBtn = D2D1::RectF(R - 40.0f, T + 12.0f, R - 12.0f, T + 40.0f);
    g->settingsResetBtn = D2D1::RectF(L + 24.0f, B - 47.0f, L + 156.0f, B - 13.0f);
    g->settingsDoneBtn = D2D1::RectF(R - 116.0f, B - 47.0f, R - 24.0f, B - 13.0f);

    // Left navigation rail items
    for (int i = 0; i < kSettingsTabCount; ++i) {
      float ty = T + 62.0f + (float)i * 42.0f;
      g->settingsTabRects[i] = D2D1::RectF(L + 12.0f, ty, navR - 12.0f, ty + 38.0f);
    }

    const float contentL = navR + 24.0f;
    const float contentR = R - 24.0f;

    // Tab 0: 识别与导出
    g->settingsAutoCopyRect = D2D1::RectF(contentL, T + 96.0f, contentR, T + 152.0f);
    g->settingsAutoCopyBackgroundRect = D2D1::RectF(contentL, T + 160.0f, contentR, T + 216.0f);
    g->settingsAutoRecognizeRect = D2D1::RectF(contentL, T + 224.0f, contentR, T + 280.0f);
    g->settingsXlsxSmartRect = D2D1::RectF(contentL, T + 318.0f, contentR, T + 374.0f);
    g->settingsXlsxStyleRect = D2D1::RectF(contentL, T + 382.0f, contentR, T + 438.0f);

    // Tab 1: 图像增强 (six 56-high cards; tighter 6 px gap keeps them above the footer)
    g->settingsEnhanceCropRect = D2D1::RectF(contentL, T + 92.0f, contentR, T + 148.0f);
    g->settingsEnhanceInvertRect = D2D1::RectF(contentL, T + 154.0f, contentR, T + 210.0f);
    g->settingsEnhanceDeskewRect = D2D1::RectF(contentL, T + 216.0f, contentR, T + 272.0f);
    g->settingsEnhanceWatermarkRect = D2D1::RectF(contentL, T + 278.0f, contentR, T + 334.0f);
    g->settingsEnhanceRefineRect = D2D1::RectF(contentL, T + 372.0f, contentR, T + 428.0f);
    g->settingsEnhanceColorRulesRect = D2D1::RectF(contentL, T + 434.0f, contentR, T + 490.0f);

    // Tab 2: PDF 文档
    g->settingsPdfTextLayerRect = D2D1::RectF(contentL, T + 96.0f, contentR, T + 152.0f);
    g->settingsPdfMergeRect = D2D1::RectF(contentL, T + 160.0f, contentR, T + 216.0f);
    g->settingsPdfStripNoiseRect = D2D1::RectF(contentL, T + 224.0f, contentR, T + 280.0f);

    // Tab 3: 快捷键
    const float fieldL = contentL + 196.0f;
    const float fieldR = contentR;
    const float gTop = T + 94.0f;
    const float gH = 34.0f;
    g->settingsFieldRects[kScGlobalClipboard] = D2D1::RectF(fieldL, gTop, fieldR, gTop + gH);
    g->settingsClearRects[kScGlobalClipboard] =
        D2D1::RectF(fieldR - 28.0f, gTop + 5.0f, fieldR - 4.0f, gTop + 29.0f);

    const float listTop = T + 196.0f;
    const float listBot = footerTop - 14.0f;
    const int inAppCount = kShortcutCount - 1;
    const float availH = std::max(140.0f, listBot - listTop);
    const float rowStep = std::min(40.0f, availH / (float)inAppCount);
    const float rowH = std::min(32.0f, std::max(24.0f, rowStep - 8.0f));
    for (int i = 1; i < kShortcutCount; ++i) {
      float ry = listTop + (float)(i - 1) * rowStep;
      g->settingsFieldRects[i] = D2D1::RectF(fieldL, ry, fieldR, ry + rowH);
      float cy = ry + rowH * 0.5f;
      g->settingsClearRects[i] =
          D2D1::RectF(fieldR - 28.0f, cy - 12.0f, fieldR - 4.0f, cy + 12.0f);
    }

    // Tab 3: 常规 (segmented cards + update toggle)
    auto layoutSegCard = [&](D2D1_RECT_F& card, D2D1_RECT_F segs[3], float top, float totalW) {
      card = D2D1::RectF(contentL, top, contentR, top + 62.0f);
      const float trackR = card.right - 14.0f;
      const float trackL = trackR - totalW;
      const float midY = (card.top + card.bottom) * 0.5f;
      const float segTop = midY - 15.0f;
      const float segBot = midY + 15.0f;
      const float segW = (totalW - 6.0f) / 3.0f;
      for (int k = 0; k < 3; ++k) {
        float x0 = trackL + 3.0f + (float)k * segW;
        segs[k] = D2D1::RectF(x0, segTop + 2.0f, x0 + segW, segBot - 2.0f);
      }
    };
    layoutSegCard(g->settingsPdfDpiCardRect, g->settingsPdfDpiSegRects, T + 318.0f, 228.0f);
    layoutSegCard(g->settingsCloseCardRect, g->settingsCloseSegRects, T + 96.0f, 246.0f);
    layoutSegCard(g->settingsThemeCardRect, g->settingsThemeSegRects, T + 166.0f, 216.0f);
    layoutSegCard(g->settingsCacheCardRect, g->settingsCacheSegRects, T + 270.0f, 228.0f);
    g->settingsAutoUpdateRect = D2D1::RectF(contentL, T + 340.0f, contentR, T + 396.0f);
  }

  // Unified in-app Fluent input modal (PDF password / page jump).
  if (g->inputModal.open) {
    auto& m = g->inputModal;
    const float headerH = 52.0f;
    const float footerH = 58.0f;
    const float errH = m.errorMsg.empty() ? 0.0f : 22.0f;
    const float dlgW = std::min(420.0f, W - 40.0f);
    const float dlgH = headerH + 106.0f + errH + footerH;
    const float dcx = W * 0.5f, dcy = H * 0.5f;
    D2D1_RECT_F& d = m.rect;
    d = D2D1::RectF(dcx - dlgW * 0.5f, dcy - dlgH * 0.5f, dcx + dlgW * 0.5f, dcy + dlgH * 0.5f);
    m.closeBtn = D2D1::RectF(d.right - 40.0f, d.top + 12.0f, d.right - 12.0f, d.top + 40.0f);
    const float editTop = d.top + headerH + 54.0f;
    m.editRect = D2D1::RectF(d.left + 22.0f, editTop, d.right - 22.0f, editTop + 34.0f);
    m.revealRect = D2D1::RectF(m.editRect.right - 30.0f, m.editRect.top + 4.0f,
                               m.editRect.right - 4.0f, m.editRect.bottom - 4.0f);
    const float bH = 34.0f, bGap = 10.0f, bPadR = 22.0f;
    const float footerMidY = d.bottom - footerH * 0.5f;
    const float btnTop = footerMidY - bH * 0.5f;
    const float btnBottom = footerMidY + bH * 0.5f;
    const float btnRight = d.right - bPadR;
    const float priW = 88.0f, secW = 80.0f;
    m.primaryBtn = D2D1::RectF(btnRight - priW, btnTop, btnRight, btnBottom);
    m.secondaryBtn =
        D2D1::RectF(btnRight - priW - bGap - secW, btnTop, btnRight - priW - bGap, btnBottom);
  }
}

// ---------------------------------------------------------------------------
// InfoBar & Animation Timer Helpers
// ---------------------------------------------------------------------------
void setInfoBar(InfoSeverity sev, const std::wstring& msg) {
  bool wasVisible = g->infoBar.visible();
  g->infoBar.severity = sev;
  g->infoBar.message = msg;
  if (wasVisible != g->infoBar.visible()) layoutUI();
  syncControlStates();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void clearInfoBar() {
  if (!g->infoBar.visible()) return;
  g->infoBar.severity = InfoSeverity::None;
  g->infoBar.message.clear();
  layoutUI();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}


void ensureAnimTimer() {
  if (!g->animTimerRunning && g->hwnd) {
    SetTimer(g->hwnd, kAnimTimerId, 16, nullptr);
    g->animTimerRunning = true;
  }
}

void tickAnimations() {
  bool keepRunning = false;

  for (Ctrl& c : g->controls) {
    float target = (c.hot && c.enabled) ? 1.0f : 0.0f;
    float diff = target - c.hoverAnim;
    if (std::fabs(diff) > 0.01f) {
      c.hoverAnim += diff * 0.28f;
      keepRunning = true;
    } else {
      c.hoverAnim = target;
    }
  }

  float dzTarget = g->previewClickHot ? 1.0f : 0.0f;
  float dzDiff = dzTarget - g->previewClickAnim;
  if (std::fabs(dzDiff) > 0.01f) {
    g->previewClickAnim += dzDiff * 0.25f;
    keepRunning = true;
  } else {
    g->previewClickAnim = dzTarget;
  }

  if (g->busy && (g->indeterminate || g->cancel.load())) {
    g->ringPhase = std::fmod(g->ringPhase + 5.5f, 360.0f);
    keepRunning = true;
  }

  if (g->updateChecking || g->updateDownloading) {
    g->updateSpinPhase = std::fmod(g->updateSpinPhase + 6.5f, 360.0f);
    keepRunning = true;
  }
  if (g->updateDownloading && g->updateProgressPct >= 0) {
    float uDiff = (float)g->updateProgressPct - g->animUpdateProgressPct;
    if (std::fabs(uDiff) > 0.25f) {
      g->animUpdateProgressPct += uDiff * 0.22f;
      keepRunning = true;
    } else {
      g->animUpdateProgressPct = (float)g->updateProgressPct;
    }
  }

  float pDiff = (float)g->progressPct - g->animProgressPct;
  if (std::fabs(pDiff) > 0.25f) {
    g->animProgressPct += pDiff * 0.22f;
    keepRunning = true;
  } else {
    g->animProgressPct = (float)g->progressPct;
  }

  if (!keepRunning && g->animTimerRunning) {
    KillTimer(g->hwnd, kAnimTimerId);
    g->animTimerRunning = false;
  }
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

// ---------------------------------------------------------------------------
// DataGrid Metrics & Clipboard
// ---------------------------------------------------------------------------
tr::CellSpan gridSpanAt(int r, int c) {
  if (r < 0 || r >= (int)g->spans.size() || c < 0 || c >= (int)g->spans[r].size())
    return tr::CellSpan{};
  return g->spans[r][c];
}

void recomputeColumnWidths() {
  g->colWidths.clear();
  g->rowHeights.clear();
  if (g->grid.empty()) return;

  size_t maxCols = 0;
  for (const auto& row : g->grid) maxCols = std::max(maxCols, row.size());
  if (maxCols == 0) return;

  // 1) Column widths: prefer exact pixel geometry from the structure model so proportions
  //    match the source image faithfully; fall back to SheetLayout or measured text widths.
  if (g->rawColPx.size() == maxCols) {
    g->colWidths.resize(maxCols);
    for (size_t c = 0; c < maxCols; ++c) {
      g->colWidths[c] = std::clamp(g->rawColPx[c], 36.0f, 640.0f);
    }
  } else if (g->sheetLayout.colWidth.size() >= maxCols) {
    g->colWidths.resize(maxCols);
    for (size_t c = 0; c < maxCols; ++c) {
      g->colWidths[c] = std::clamp((float)g->sheetLayout.colWidth[c] * 7.0f, 42.0f, 560.0f);
    }
  } else {
    g->colWidths.assign(maxCols, 72.0f);
    for (size_t r = 0; r < g->grid.size(); ++r) {
      for (size_t c = 0; c < g->grid[r].size(); ++c) {
        tr::CellSpan sp = gridSpanAt((int)r, (int)c);
        if (sp.anchorRow >= 0 || sp.colspan > 1) continue;
        std::wstring w = utf8ToWide(g->grid[r][c]);
        float tw = textWidth(w, g->fmtCellWrap ? g->fmtCellWrap : g->fmtBody);
        float est = (tw > 0.0f ? tw : (float)w.size() * 11.0f) + 20.0f;
        g->colWidths[c] = std::max(g->colWidths[c], std::clamp(est, 64.0f, 320.0f));
      }
    }
  }

  // 2) Row heights: preserve exact pixel row proportions from the image, then gently expand
  //    any row whose wrapped text would otherwise clip.
  const size_t totalRows = g->grid.size();
  g->rowHeights.assign(totalRows, kGridDefaultRowH);
  if (g->rawRowPx.size() == totalRows) {
    for (size_t r = 0; r < totalRows; ++r) {
      g->rowHeights[r] = std::clamp(g->rawRowPx[r], 24.0f, 360.0f);
    }
  } else if (g->sheetLayout.rowHeight.size() >= totalRows) {
    for (size_t r = 0; r < totalRows; ++r) {
      g->rowHeights[r] = std::clamp((float)g->sheetLayout.rowHeight[r] * 1.333f, 24.0f, 360.0f);
    }
  }

  if (g->dwrite && g->fmtCellWrap) {
    for (size_t r = 0; r < totalRows; ++r) {
      for (size_t c = 0; c < g->grid[r].size() && c < maxCols; ++c) {
        if (g->grid[r][c].empty()) continue;
        tr::CellSpan sp = gridSpanAt((int)r, (int)c);
        if (sp.anchorRow >= 0) continue;
        int cEnd = std::min<int>((int)c + std::max(1, sp.colspan), (int)maxCols);
        int rEnd = std::min<int>((int)r + std::max(1, sp.rowspan), (int)totalRows);
        float cellW = 0.0f;
        for (int cc = (int)c; cc < cEnd; ++cc) cellW += g->colWidths[cc];
        float availW = std::max(20.0f, cellW - 14.0f);
        IDWriteTextFormat* fmt =
            (sp.colspan > 1 || sp.rowspan > 1) ? g->fmtCellWrapCenter : g->fmtCellWrap;
        float textH = measureWrappedTextHeight(utf8ToWide(g->grid[r][c]), fmt, availW);
        float needH = std::min(260.0f, textH + 10.0f);
        float spanH = 0.0f;
        for (int rr = (int)r; rr < rEnd; ++rr) spanH += g->rowHeights[rr];
        if (needH > spanH) {
          float extra = (needH - spanH) / (float)std::max(1, rEnd - (int)r);
          for (int rr = (int)r; rr < rEnd; ++rr) g->rowHeights[rr] += extra;
        }
      }
    }
  }
}

bool copyTextToClipboard(const std::wstring& text, const std::string& html = {}) {
  if (text.empty() || !OpenClipboard(g->hwnd)) return false;
  if (!EmptyClipboard()) {
    CloseClipboard();
    return false;
  }
  bool ok = true;
  auto put = [&](UINT format, const void* data, size_t bytes) {
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!hMem) {
      ok = false;
      return;
    }
    if (void* ptr = GlobalLock(hMem)) {
      memcpy(ptr, data, bytes);
      GlobalUnlock(hMem);
      if (!SetClipboardData(format, hMem)) {
        GlobalFree(hMem);
        ok = false;
      }
    } else {
      GlobalFree(hMem);
      ok = false;
    }
  };
  put(CF_UNICODETEXT, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
  if (!html.empty()) {
    put(RegisterClipboardFormatW(L"HTML Format"), html.c_str(), html.size() + 1);
  }
  CloseClipboard();
  return ok;
}

bool copyTableAsTsv() {
  if (g->grid.empty()) return false;
  std::wstring out;
  std::string body = "<table>";
  auto spanAt = [&](size_t r, size_t c) {
    if (r >= g->spans.size() || c >= g->spans[r].size()) return tr::CellSpan{};
    return g->spans[r][c];
  };
  for (size_t r = 0; r < g->grid.size(); ++r) {
    body += "<tr>";
    for (size_t c = 0; c < g->grid[r].size(); ++c) {
      // TSV cannot carry a line break inside a field, so it becomes a space; the
      // HTML fragment keeps the break as <br> for Excel / WPS to render.
      std::string tsvCell;
      std::string htmlCell;
      for (char ch : g->grid[r][c]) {
        if (ch == '\n') {
          htmlCell += "<br>";
          tsvCell += ' ';
        } else if (ch == '\r' || ch == '\t') {
          htmlCell += ' ';
          tsvCell += ' ';
        } else if (ch == '&') {
          htmlCell += "&amp;";
          tsvCell += ch;
        } else if (ch == '<') {
          htmlCell += "&lt;";
          tsvCell += ch;
        } else if (ch == '>') {
          htmlCell += "&gt;";
          tsvCell += ch;
        } else {
          htmlCell += ch;
          tsvCell += ch;
        }
      }
      // TSV has no merge concept, so every grid cell keeps its tab to preserve columns.
      if (c > 0) out += L'\t';
      out += utf8ToWide(tsvCell);
      tr::CellSpan span = spanAt(r, c);
      if (span.anchorRow >= 0) continue;  // covered by a merge; the anchor emits it
      std::string attrs;
      if (span.colspan > 1) attrs += " colspan=\"" + std::to_string(span.colspan) + "\"";
      if (span.rowspan > 1) attrs += " rowspan=\"" + std::to_string(span.rowspan) + "\"";
      // Without this Excel treats the <br> as a row separator instead of an
      // in-cell line break.
      if (g->grid[r][c].find('\n') != std::string::npos)
        attrs += " style=\"mso-data-placement:same-cell\"";
      // x:str makes WPS/Excel keep the exact OCR text. Otherwise WPS re-parses
      // numbers ("40.000" -> "40") and shows ###### for values with thousands
      // separators that do not fit its default column width.
      body += "<td" + attrs + " x:str>" + htmlCell + "</td>";
    }
    body += "</tr>";
    if (r + 1 < g->grid.size()) out += L"\r\n";
  }
  body += "</table>";

  // CF_HTML: offsets are byte positions in the UTF-8 payload.
  const std::string open =
      "<html xmlns:x=\"urn:schemas-microsoft-com:office:excel\"><body><!--StartFragment-->";
  const std::string close = "<!--EndFragment--></body></html>";
  const std::string doc = open + body + close;
  const std::string headerTemplate =
      "Version:0.9\r\nStartHTML:00000000\r\nEndHTML:00000000\r\n"
      "StartFragment:00000000\r\nEndFragment:00000000\r\n";
  size_t startHtml = headerTemplate.size();
  size_t startFrag = startHtml + open.size();
  size_t endFrag = startFrag + body.size();
  size_t endHtml = startHtml + doc.size();
  auto pad8 = [](size_t v) {
    std::string s = std::to_string(v);
    if (s.size() < 8) s.insert(0, 8 - s.size(), '0');
    return s;
  };
  std::string html = "Version:0.9\r\nStartHTML:" + pad8(startHtml) +
                     "\r\nEndHTML:" + pad8(endHtml) +
                     "\r\nStartFragment:" + pad8(startFrag) +
                     "\r\nEndFragment:" + pad8(endFrag) + "\r\n" + doc;

  if (!copyTextToClipboard(out, html)) {
    setInfoBar(InfoSeverity::Error, L"复制失败：无法访问剪贴板。");
    return false;
  }
  setInfoBar(InfoSeverity::Success, L"已复制整张表格（TSV），可直接粘贴到 Excel / WPS。");
  return true;
}

// ---------------------------------------------------------------------------
// WPS COM bridge
//
// WPS ignores column widths from every clipboard format an external app can
// write, so write the grid straight into the active WPS sheet instead. The
// cells are formatted as text first to keep the exact OCR strings, then the
// column widths are applied explicitly.
// ---------------------------------------------------------------------------
DISPID wpsDispId(IDispatch* d, const wchar_t* name) {
  if (!d) return DISPID_UNKNOWN;
  DISPID id = DISPID_UNKNOWN;
  OLECHAR* n = const_cast<OLECHAR*>(name);
  d->GetIDsOfNames(IID_NULL, &n, 1, LOCALE_USER_DEFAULT, &id);
  return id;
}

_variant_t wpsGet(IDispatch* d, const wchar_t* name,
                  std::initializer_list<_variant_t> args = {}) {
  DISPID id = wpsDispId(d, name);
  if (id == DISPID_UNKNOWN) return _variant_t();
  std::vector<VARIANT> vars;
  vars.reserve(args.size());
  for (auto it = args.end(); it != args.begin();) {
    --it;
    vars.push_back(*it);
  }
  DISPPARAMS params = {vars.empty() ? nullptr : vars.data(), nullptr,
                       (UINT)vars.size(), 0};
  _variant_t result;
  d->Invoke(id, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYGET, &params,
            &result, nullptr, nullptr);
  return result;
}

_variant_t wpsCall(IDispatch* d, const wchar_t* name,
                   std::initializer_list<_variant_t> args = {}) {
  DISPID id = wpsDispId(d, name);
  if (id == DISPID_UNKNOWN) return _variant_t();
  std::vector<VARIANT> vars;
  vars.reserve(args.size());
  for (auto it = args.end(); it != args.begin();) {
    --it;
    vars.push_back(*it);
  }
  DISPPARAMS params = {vars.empty() ? nullptr : vars.data(), nullptr,
                       (UINT)vars.size(), 0};
  _variant_t result;
  d->Invoke(id, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_METHOD, &params,
            &result, nullptr, nullptr);
  return result;
}

bool wpsPut(IDispatch* d, const wchar_t* name, const _variant_t& value) {
  DISPID id = wpsDispId(d, name);
  if (id == DISPID_UNKNOWN) return false;
  DISPID putId = DISPID_PROPERTYPUT;
  VARIANT v = value;
  DISPPARAMS params = {&v, &putId, 1, 1};
  return SUCCEEDED(d->Invoke(id, IID_NULL, LOCALE_USER_DEFAULT,
                             DISPATCH_PROPERTYPUT, &params, nullptr, nullptr,
                             nullptr));
}

// Assign the whole grid with one Range.Value2 put. Per-cell Invoke calls dominate
// the write time because every one of them is a cross-process COM round trip.
bool wpsPutGrid(IDispatch* range, const std::vector<std::vector<std::string>>& grid,
                const std::vector<std::vector<tr::CellSpan>>& spans, size_t rows,
                size_t cols) {
  SAFEARRAYBOUND bounds[2];
  bounds[0].lLbound = 1;
  bounds[0].cElements = (ULONG)rows;
  bounds[1].lLbound = 1;
  bounds[1].cElements = (ULONG)cols;
  SAFEARRAY* sa = SafeArrayCreate(VT_VARIANT, 2, bounds);
  if (!sa) return false;

  bool ok = true;
  for (size_t r = 0; r < rows && ok; ++r) {
    for (size_t c = 0; c < cols && ok; ++c) {
      // Cells hidden under a merge stay empty; the anchor carries the text.
      const bool covered = r < spans.size() && c < spans[r].size() &&
                           spans[r][c].anchorRow >= 0;
      const std::wstring text =
          (!covered && c < grid[r].size()) ? utf8ToWide(grid[r][c]) : std::wstring();
      VARIANT v;
      VariantInit(&v);
      v.vt = VT_BSTR;
      v.bstrVal = SysAllocStringLen(text.data(), (UINT)text.size());
      if (!v.bstrVal) {
        ok = false;
        break;
      }
      long idx[2] = {(long)r + 1, (long)c + 1};
      ok = SUCCEEDED(SafeArrayPutElement(sa, idx, &v));
      VariantClear(&v);
    }
  }
  if (!ok) {
    SafeArrayDestroy(sa);
    return false;
  }
  _variant_t arr;
  arr.vt = VT_ARRAY | VT_VARIANT;
  arr.parray = sa;  // ownership transfers; _variant_t destroys the array
  return wpsPut(range, L"Value2", arr);
}

// Result of a background WPS write, handed back to the UI thread via WM_APP_WPS_DONE.
struct WpsWriteResult {
  bool ok = false;
  std::wstring error;
  long wpsHwnd = 0;
};

// `grid`/`spans`/`layout` are a snapshot taken on the UI thread; this function runs
// on the WPS worker thread and must not touch the shared app state.
bool sendTableToWps(const std::vector<std::vector<std::string>>& grid,
                    const std::vector<std::vector<tr::CellSpan>>& spans,
                    const tr::SheetLayout& layout, std::wstring& error, long& wpsHwnd) {
  error.clear();
  wpsHwnd = 0;
  if (grid.empty()) {
    error = L"没有可写入的表格内容。";
    return false;
  }

  CLSID clsid;
  if (FAILED(CLSIDFromProgID(L"KET.Application", &clsid))) {
    error = L"未安装 WPS 表格。";
    return false;
  }

  IUnknown* unknown = nullptr;
  bool created = false;
  if (FAILED(GetActiveObject(clsid, nullptr, &unknown))) {
    if (FAILED(CoCreateInstance(clsid, nullptr, CLSCTX_LOCAL_SERVER,
                                IID_IUnknown, (void**)&unknown))) {
      error = L"无法启动 WPS 表格，请先打开 WPS 并新建或打开一个工作表。";
      return false;
    }
    created = true;
  }

  IDispatch* app = nullptr;
  unknown->QueryInterface(IID_IDispatch, (void**)&app);
  unknown->Release();
  if (!app) {
    error = L"无法连接 WPS 自动化接口。";
    return false;
  }

  // WPS may already be running headless (for example after a COM automation
  // run). Make sure the instance we write into is actually visible.
  wpsPut(app, L"Visible", _variant_t(true));
  if (created) {
    _variant_t workbooks = wpsGet(app, L"Workbooks");
    if (workbooks.pdispVal) wpsCall(workbooks.pdispVal, L"Add");
  }

  _variant_t sheet = wpsGet(app, L"ActiveSheet");
  if (!sheet.pdispVal) {
    _variant_t workbooks = wpsGet(app, L"Workbooks");
    if (workbooks.pdispVal) wpsCall(workbooks.pdispVal, L"Add");
    sheet = wpsGet(app, L"ActiveSheet");
  }
  if (!sheet.pdispVal) {
    app->Release();
    error = L"WPS 中没有可用的工作表，请新建或打开一个工作表。";
    return false;
  }

  _variant_t active = wpsGet(app, L"ActiveCell");
  if (!active.pdispVal) {
    app->Release();
    error = L"无法获取 WPS 的当前单元格。";
    return false;
  }
  long row = (long)wpsGet(active.pdispVal, L"Row");
  long col = (long)wpsGet(active.pdispVal, L"Column");

  size_t rows = grid.size();
  size_t cols = 0;
  for (const auto& r : grid) cols = std::max(cols, r.size());
  if (cols == 0) {
    app->Release();
    error = L"表格没有可写入的列。";
    return false;
  }

  _variant_t start = wpsGet(sheet.pdispVal, L"Cells",
                            {_variant_t(row), _variant_t(col)});
  _variant_t end = wpsGet(sheet.pdispVal, L"Cells",
                          {_variant_t(row + (long)rows - 1),
                           _variant_t(col + (long)cols - 1)});
  _variant_t range = wpsGet(sheet.pdispVal, L"Range", {start, end});
  bool ok = range.pdispVal != nullptr;
  if (ok) {
    ok = wpsPut(range.pdispVal, L"NumberFormat", _variant_t(L"@"));
    // Wrap is turned on per cell below only where the text has a line break, so
    // single-line cells keep their row height.
    ok = wpsPut(range.pdispVal, L"WrapText", _variant_t(false)) && ok;
  }

  auto spanAt = [&](size_t r, size_t c) {
    if (r >= spans.size() || c >= spans[r].size()) return tr::CellSpan{};
    return spans[r][c];
  };
  // One array put covers every cell. Fall back to per-cell writes only if the
  // automation server rejects the array assignment.
  const bool batchOk = ok && wpsPutGrid(range.pdispVal, grid, spans, rows, cols);
  if (!batchOk) {
    for (size_t r = 0; r < rows; ++r) {
      for (size_t c = 0; c < grid[r].size(); ++c) {
        if (spanAt(r, c).anchorRow >= 0) continue;  // filled by the merge below
        _variant_t cell = wpsGet(sheet.pdispVal, L"Cells",
                                 {_variant_t(row + (long)r),
                                  _variant_t(col + (long)c)});
        if (!cell.pdispVal) {
          ok = false;
          continue;
        }
        std::wstring text = utf8ToWide(grid[r][c]);
        ok = wpsPut(cell.pdispVal, L"Value2", _variant_t(text.c_str())) && ok;
        if (grid[r][c].find('\n') != std::string::npos)
          ok = wpsPut(cell.pdispVal, L"WrapText", _variant_t(true)) && ok;
      }
    }
  }

  // WPS auto-wraps batch-assigned cells that contain a line break, but set it
  // explicitly so the row height stays correct regardless of that behavior.
  if (batchOk) {
    for (size_t r = 0; r < rows; ++r) {
      for (size_t c = 0; c < grid[r].size(); ++c) {
        if (grid[r][c].find('\n') == std::string::npos) continue;
        if (spanAt(r, c).anchorRow >= 0) continue;
        _variant_t cell = wpsGet(sheet.pdispVal, L"Cells",
                                 {_variant_t(row + (long)r),
                                  _variant_t(col + (long)c)});
        if (cell.pdispVal)
          ok = wpsPut(cell.pdispVal, L"WrapText", _variant_t(true)) && ok;
      }
    }
  }

  // Merge after filling so WPS keeps the anchor's value.
  for (size_t r = 0; r < rows; ++r) {
    for (size_t c = 0; c < grid[r].size(); ++c) {
      tr::CellSpan span = spanAt(r, c);
      if (span.anchorRow >= 0 || (span.rowspan == 1 && span.colspan == 1)) continue;
      long r2 = row + (long)r + span.rowspan - 1;
      long c2 = col + (long)c + span.colspan - 1;
      _variant_t s = wpsGet(sheet.pdispVal, L"Cells", {_variant_t(row + (long)r), _variant_t(col + (long)c)});
      _variant_t e = wpsGet(sheet.pdispVal, L"Cells", {_variant_t(r2), _variant_t(c2)});
      _variant_t merged = wpsGet(sheet.pdispVal, L"Range", {s, e});
      if (merged.pdispVal) wpsCall(merged.pdispVal, L"Merge");
    }
  }

  for (size_t c = 0; c < cols; ++c) {
    int w = 0;
    if (c < layout.colWidth.size()) {
      w = layout.colWidth[c];
    } else {
      for (const auto& r : grid) {
        if (c < r.size()) w = std::max(w, tr::xlsx_detail::displayWidth(r[c]));
      }
    }
    _variant_t column = wpsGet(sheet.pdispVal, L"Columns",
                               {_variant_t(col + (long)c)});
    if (!column.pdispVal) {
      ok = false;
      continue;
    }
    ok = wpsPut(column.pdispVal, L"ColumnWidth",
                _variant_t((double)std::clamp(w + 2, 8, 60))) && ok;
  }

  for (size_t r = 0; r < layout.rowHeight.size() && r < rows; ++r) {
    _variant_t rowObj = wpsGet(sheet.pdispVal, L"Rows", {_variant_t(row + (long)r)});
    if (rowObj.pdispVal)
      wpsPut(rowObj.pdispVal, L"RowHeight",
             _variant_t((double)std::clamp(layout.rowHeight[r], 12, 240)));
  }

  // Bringing WPS to the foreground is done on the UI thread once the write finishes.
  wpsHwnd = (long)wpsGet(app, L"Hwnd");

  if (!ok) error = L"写入 WPS 单元格时出错，部分内容可能未写入。";
  app->Release();
  return ok;
}

// Snapshot the active table and write it to WPS on a worker thread so the COM
// automation calls cannot block the message pump.
void beginSendTableToWps(bool returnToTray) {
  if (g->wpsWriting) return;
  if (g->grid.empty()) {
    setInfoBar(InfoSeverity::Warning, L"没有可写入的表格内容。");
    return;
  }
  g->wpsWriting = true;
  g->wpsReturnToTray = returnToTray;
  setInfoBar(InfoSeverity::Info, L"正在写入 WPS 当前工作表…");
  syncControlStates();
  if (g->wpsWriter.joinable()) g->wpsWriter.join();

  // Recognition may replace the grid while the write runs, so copy everything the
  // worker needs before handing it off.
  const HWND hwnd = g->hwnd;
  auto grid = g->grid;
  auto spans = g->spans;
  auto layout = g->sheetLayout;
  g->wpsWriter = std::thread([hwnd, grid = std::move(grid), spans = std::move(spans),
                              layout = std::move(layout)]() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    auto* res = new WpsWriteResult;
    res->ok = sendTableToWps(grid, spans, layout, res->error, res->wpsHwnd);
    CoUninitialize();
    if (!PostMessageW(hwnd, WM_APP_WPS_DONE, 0, (LPARAM)res)) delete res;
  });
}

// ---------------------------------------------------------------------------
// Image Loading & Clipboard Paste (Pure WIC + Win32 Clipboard)
// ---------------------------------------------------------------------------
void ensureWic() {
  if (!g->wic) {
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g->wic));
  }
}

// Unified in-app Direct2D Fluent input modal (replaces legacy Win32 dialogs for PDF password
// entry and PDF page jumping so every prompt shares the main window's theme & typography).
void cancelInputModal() {
  if (!g || !g->inputModal.open) return;
  g->inputModal.accepted = false;
  g->inputModal.done = true;
}

void confirmInputModal() {
  if (!g || !g->inputModal.open) return;
  auto& m = g->inputModal;
  if (m.hasRange) {
    const std::wstring trimmed = trimWide(m.text);
    const int val = trimmed.empty() ? -1 : _wtoi(trimmed.c_str());
    if (trimmed.empty() || val < m.minInt || val > m.maxInt) {
      m.errorMsg = L"请输入 " + std::to_wstring(m.minInt) + L" 到 " + std::to_wstring(m.maxInt) +
                   L" 之间的有效页码";
      m.selectAll = !m.text.empty();
      m.caret = (int)m.text.size();
      layoutModals();
      if (g->hwnd) InvalidateRect(g->hwnd, nullptr, FALSE);
      return;
    }
  }
  m.accepted = true;
  m.done = true;
}

bool runInputModal(HWND owner, IconKind headerIcon, const std::wstring& title,
                   const std::wstring& message, const std::wstring& placeholder,
                   const std::wstring& initialText, const std::wstring& initialError,
                   const std::wstring& primaryLabel, const std::wstring& secondaryLabel,
                   bool masked, bool numericOnly, bool hasRange, int minInt, int maxInt,
                   std::wstring* outText) {
  if (!g || !g->hwnd || !outText) return false;
  (void)owner;

  closeResultPopup();
  g->closeDialogOpen = false;
  g->updateDialogOpen = false;
  g->settingsOpen = false;
  g->openCombo = -1;
  if (g->focusEdit >= 0 && g->focusEdit < (int)g->controls.size()) {
    g->controls[g->focusEdit].focused = false;
    g->focusEdit = -1;
  }

  auto& m = g->inputModal;
  m = {};
  m.open = true;
  m.done = false;
  m.accepted = false;
  m.masked = masked;
  m.revealable = masked;
  m.numericOnly = numericOnly;
  m.hasRange = hasRange;
  m.minInt = minInt;
  m.maxInt = maxInt;
  m.headerIcon = headerIcon;
  m.title = title;
  m.message = message;
  m.placeholder = placeholder;
  m.errorMsg = initialError;
  m.primaryLabel = primaryLabel;
  m.secondaryLabel = secondaryLabel;
  m.text = initialText;
  m.caret = (int)m.text.size();
  m.selectAll = !m.text.empty();

  if (!IsWindowVisible(g->hwnd)) ShowWindow(g->hwnd, SW_SHOW);
  if (IsIconic(g->hwnd)) ShowWindow(g->hwnd, SW_RESTORE);
  SetForegroundWindow(g->hwnd);
  SetFocus(g->hwnd);

  g->caretPhase = true;
  SetTimer(g->hwnd, kCaretTimerId, 530, nullptr);
  layoutModals();
  InvalidateRect(g->hwnd, nullptr, FALSE);

  MSG msg{};
  bool gotQuit = false;
  WPARAM quitCode = 0;
  while (m.open && !m.done && IsWindow(g->hwnd)) {
    const BOOL r = GetMessageW(&msg, nullptr, 0, 0);
    if (r <= 0) {
      gotQuit = true;
      quitCode = msg.wParam;
      break;
    }
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  const bool accepted = m.accepted;
  std::wstring resultText = std::move(m.text);
  m = {};
  if (IsWindow(g->hwnd)) {
    KillTimer(g->hwnd, kCaretTimerId);
    InvalidateRect(g->hwnd, nullptr, FALSE);
  }
  if (gotQuit) PostQuitMessage((int)quitCode);
  if (!accepted) return false;
  *outText = std::move(resultText);
  return true;
}

bool promptPdfPasswordDialog(HWND owner, const std::wstring& fileName, bool wrongPassword,
                             std::wstring* outPassword) {
  if (!outPassword) return false;
  const std::wstring message = L"「" + fileName + L"」已加密，请输入 PDF 打开密码：";
  const std::wstring err = wrongPassword ? L"密码错误，请核对后重新输入" : L"";
  return runInputModal(owner, IconKind::Document, L"输入 PDF 打开密码", message, L"请输入密码…",
                       L"", err, L"确定", L"取消", true, false, false, 0, 0, outPassword);
}

bool promptPdfPageJumpDialog(HWND owner, int currentPage1Based, int pageCount,
                             int* outPage1Based) {
  if (!outPage1Based || pageCount <= 1) return false;
  const int initPage = std::clamp(currentPage1Based, 1, pageCount);
  const std::wstring message = L"请输入要跳转的页码（1 - " + std::to_wstring(pageCount) + L"）：";
  std::wstring entered;
  if (!runInputModal(owner, IconKind::Document, L"跳转到指定页码", message, L"输入页码…",
                     std::to_wstring(initPage), L"", L"跳转", L"取消", false, true, true, 1,
                     pageCount, &entered)) {
    return false;
  }
  const int val = _wtoi(trimWide(entered).c_str());
  if (val < 1 || val > pageCount) return false;
  *outPage1Based = val;
  return true;
}

struct PdfPageRenderResult {
  uint64_t gen = 0;
  int pageIndex = 0;
  bool ok = false;
  bool cancelled = false;
  std::string pngBytes;
  std::wstring err;
};

void clampPreviewPan();

void clearPdfPreviewCache() {
  for (auto& cp : g->pdfPageCache) release(cp.bmp);
  g->pdfPageCache.clear();
}

void stopPdfPreviewRender() {
  ++g->pdfRenderGen;
  g->pdfLoadingPage = -1;
  if (g->pdfRenderCancel) g->pdfRenderCancel->store(true);
  if (g->pdfRenderWorker.joinable()) g->pdfRenderWorker.join();
  g->pdfRenderCancel.reset();
}

void storePdfPageInCache(int pageIndex, ID2D1Bitmap* bmp, UINT w, UINT h) {
  if (!bmp) return;
  for (auto it = g->pdfPageCache.begin(); it != g->pdfPageCache.end(); ++it) {
    if (it->pageIndex == pageIndex) {
      release(it->bmp);
      g->pdfPageCache.erase(it);
      break;
    }
  }
  while (g->pdfPageCache.size() >= AppState::kMaxPdfPreviewCache) {
    release(g->pdfPageCache.front().bmp);
    g->pdfPageCache.erase(g->pdfPageCache.begin());
  }
  bmp->AddRef();
  g->pdfPageCache.push_back({pageIndex, bmp, w, h});
}

bool applyCachedPdfPage(int pageIndex) {
  for (size_t i = 0; i < g->pdfPageCache.size(); ++i) {
    if (g->pdfPageCache[i].pageIndex == pageIndex) {
      AppState::PdfCachedPage entry = g->pdfPageCache[i];
      g->pdfPageCache.erase(g->pdfPageCache.begin() + (ptrdiff_t)i);
      g->pdfPageCache.push_back(entry);
      release(g->previewBmp);
      g->previewBmp = entry.bmp;
      if (g->previewBmp) g->previewBmp->AddRef();
      g->imgPixelW = entry.pixelW;
      g->imgPixelH = entry.pixelH;
      g->previewPanX = g->previewPanY = 0.0f;
      clampPreviewPan();
      return true;
    }
  }
  return false;
}

void startPdfPageRender(int pageIndex) {
  if (g->pdfRenderWorker.joinable() || !g->pdfDoc || !g->pdfDoc->isOpen()) return;
  auto doc = g->pdfDoc;
  auto cancel = std::make_shared<std::atomic<bool>>(false);
  g->pdfRenderCancel = cancel;
  g->pdfLoadingPage = pageIndex;
  const uint64_t gen = g->pdfRenderGen;
  HWND hwnd = g->hwnd;
  g->pdfRenderWorker = std::thread([hwnd, doc, pageIndex, gen, cancel]() {
    auto* res = new PdfPageRenderResult();
    res->gen = gen;
    res->pageIndex = pageIndex;
    res->ok = doc->renderPageToPngBytes(pageIndex, 150, 2400, &res->pngBytes, &res->err,
                                        cancel.get());
    res->cancelled = cancel->load();
    if (!hwnd || !PostMessageW(hwnd, WM_APP_PDF_PAGE_READY, 0,
                               reinterpret_cast<LPARAM>(res))) {
      delete res;
    }
  });
}

void navigatePdfPage(int targetPage) {
  if (g->pdfPageCount <= 1 || !g->pdfDoc || !g->pdfDoc->isOpen()) return;
  targetPage = std::clamp(targetPage, 0, g->pdfPageCount - 1);
  if (targetPage == g->pdfCurrentPage && g->pdfLoadingPage < 0) return;

  g->pdfCurrentPage = targetPage;
  ++g->pdfRenderGen;
  if (g->pdfRenderCancel) g->pdfRenderCancel->store(true);

  if (applyCachedPdfPage(targetPage)) {
    g->pdfLoadingPage = -1;
  } else {
    g->pdfLoadingPage = targetPage;
    if (!g->pdfRenderWorker.joinable()) {
      startPdfPageRender(targetPage);
    }
  }
  layoutUI();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

bool decodePreviewBitmapFromMemory(const std::string& bytes, ID2D1Bitmap** outBmp, UINT* outW,
                                   UINT* outH, std::wstring* err) {
  if (!outBmp || !outW || !outH) return false;
  *outBmp = nullptr;
  *outW = *outH = 0;
  createDeviceResources();
  ensureWic();
  if (!g->wic || !g->dc) {
    if (err) *err = L"图形设备初始化失败";
    return false;
  }
  IWICStream* stream = nullptr;
  IWICBitmapDecoder* decoder = nullptr;
  IWICBitmapFrameDecode* frame = nullptr;
  IWICFormatConverter* converter = nullptr;
  bool ok = false;
  if (SUCCEEDED(g->wic->CreateStream(&stream)) &&
      SUCCEEDED(stream->InitializeFromMemory(
          const_cast<BYTE*>(reinterpret_cast<const BYTE*>(bytes.data())), (DWORD)bytes.size())) &&
      SUCCEEDED(g->wic->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand,
                                                &decoder)) &&
      SUCCEEDED(decoder->GetFrame(0, &frame))) {
    frame->GetSize(outW, outH);
    if (SUCCEEDED(g->wic->CreateFormatConverter(&converter)) &&
        SUCCEEDED(converter->Initialize(frame, GUID_WICPixelFormat32bppPBGRA,
                                        WICBitmapDitherTypeNone, nullptr, 0.0,
                                        WICBitmapPaletteTypeCustom))) {
      ok = SUCCEEDED(g->dc->CreateBitmapFromWicBitmap(converter, nullptr, outBmp));
    }
  }
  if (!ok && err) *err = L"PDF 预览解码失败";
  release(converter);
  release(frame);
  release(decoder);
  release(stream);
  return ok;
}

bool loadPreviewBitmap(const std::wstring& path, std::wstring* err) {
  stopPdfPreviewRender();
  clearPdfPreviewCache();
  g->pdfDoc.reset();
  release(g->previewBmp);
  g->imgPixelW = g->imgPixelH = 0;
  g->pdfPageCount = 0;
  g->pdfCurrentPage = 0;
  createDeviceResources();
  ensureWic();
  if (!g->wic || !g->dc) {
    if (err) *err = L"图形设备初始化失败";
    return false;
  }

  if (tr::isPdfPathW(path)) {
    std::wstring pwd = (path == g->imagePath) ? g->pdfPassword : L"";
    if (pwd.empty() && !g->pdfOpts.password.empty()) pwd = utf8ToWide(g->pdfOpts.password);
    bool wrongPwd = false;
    while (true) {
      // Open + render the first page on a dedicated worker thread so a large PDF does not
      // freeze the UI while PDFium rasterizes it.
      tr::PdfOpenStatus st = tr::PdfOpenStatus::Error;
      std::wstring pdfWhy;
      std::string pngBytes;
      int pageCount = 0;
      std::shared_ptr<tr::PdfDoc> openedDoc;
      std::thread renderThread([&]() {
        auto doc = std::make_shared<tr::PdfDoc>(
            tr::PdfDoc::open(wideToUtf8(path), wideToUtf8(pwd), &st, &pdfWhy));
        if (st == tr::PdfOpenStatus::Ok && doc->isOpen()) {
          pageCount = doc->pageCount();
          std::wstring renderWhy;
          if (!doc->renderPageToPngBytes(0, 150, 2400, &pngBytes, &renderWhy)) {
            st = tr::PdfOpenStatus::Error;
            pdfWhy = renderWhy.empty() ? L"PDF 首页渲染失败" : renderWhy;
            pngBytes.clear();
          } else {
            openedDoc = std::move(doc);
          }
        }
      });
      renderThread.join();
      if (st == tr::PdfOpenStatus::Ok && !pngBytes.empty() && openedDoc) {
        ID2D1Bitmap* firstBmp = nullptr;
        UINT w = 0, h = 0;
        if (!decodePreviewBitmapFromMemory(pngBytes, &firstBmp, &w, &h, err)) return false;
        g->previewBmp = firstBmp;
        g->imgPixelW = w;
        g->imgPixelH = h;
        g->pdfDoc = std::move(openedDoc);
        g->pdfPageCount = pageCount;
        g->pdfCurrentPage = 0;
        g->pdfPassword = std::move(pwd);
        storePdfPageInCache(0, firstBmp, w, h);
        return true;
      }
      if (st == tr::PdfOpenStatus::PasswordRequired) {
        if (!g->autoExportPath.empty()) {
          if (err) *err = L"PDF 已加密，请通过 --pdf-password 指定密码";
          return false;
        }
        std::wstring entered;
        if (!promptPdfPasswordDialog(g->hwnd, fileNameFromPath(path), wrongPwd, &entered)) {
          if (err) *err = L"已取消输入 PDF 密码";
          return false;
        }
        pwd = std::move(entered);
        wrongPwd = true;
        continue;
      }
      if (err) *err = pdfWhy.empty() ? L"无法打开 PDF 文档" : pdfWhy;
      return false;
    }
  }

  g->pdfPassword.clear();

  IWICBitmapDecoder* decoder = nullptr;
  HRESULT hr = g->wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                 WICDecodeMetadataCacheOnDemand, &decoder);
  if (FAILED(hr)) {
    // CreateDecoderFromFilename surfaces the underlying CreateFile error, so the reason
    // for "cannot load" is available here rather than needing a second probe.
    if (err) {
      switch (hr & 0xFFFF) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND: *err = L"文件不存在或路径无效"; break;
        case ERROR_ACCESS_DENIED: *err = L"没有访问权限"; break;
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION: *err = L"文件正被其他程序占用"; break;
        default:
          *err = hr == WINCODEC_ERR_COMPONENTNOTFOUND ? L"格式不受支持"
                                                      : L"文件已损坏或格式不受支持";
      }
    }
    return false;
  }
  IWICBitmapFrameDecode* frame = nullptr;
  IWICFormatConverter* converter = nullptr;
  bool ok = false;
  if (SUCCEEDED(decoder->GetFrame(0, &frame))) {
    frame->GetSize(&g->imgPixelW, &g->imgPixelH);
    if (SUCCEEDED(g->wic->CreateFormatConverter(&converter)) &&
        SUCCEEDED(converter->Initialize(frame, GUID_WICPixelFormat32bppPBGRA,
                                        WICBitmapDitherTypeNone, nullptr, 0.0,
                                        WICBitmapPaletteTypeCustom))) {
      ok = SUCCEEDED(g->dc->CreateBitmapFromWicBitmap(converter, nullptr, &g->previewBmp));
    }
  }
  if (!ok && err) *err = L"文件已损坏或格式不受支持";
  release(converter);
  release(frame);
  release(decoder);
  return ok;
}

void loadImageFromPath(const std::wstring& path, bool keepPdfPageRange) {
  std::wstring err;
  if (!loadPreviewBitmap(path, &err)) {
    setInfoBar(InfoSeverity::Error, L"无法加载文件：" + fileNameFromPath(path) + L"（" +
                                        (err.empty() ? L"未知原因" : err) + L"）");
    return;
  }
  if (!keepPdfPageRange) {
    g->pdfOpts.pageRange.clear();
  }
  initControls();
  if (Ctrl* rangeEdit = findCtrl(kCtrlPdfRangeEdit)) {
    rangeEdit->text = utf8ToWide(g->pdfOpts.pageRange);
    rangeEdit->caret = (int)rangeEdit->text.size();
  }
  g->imagePath = path;
  g->previewFitMode = true;
  g->previewZoom = 1.0f;
  g->previewPanX = g->previewPanY = 0.0f;
  g->tables.clear();
  g->activeTable = 0;
  g->grid.clear();
  g->spans.clear();
  g->sheetLayout = tr::SheetLayout{};
  g->rawColPx.clear();
  g->rawRowPx.clear();
  g->colWidths.clear();
  g->rowHeights.clear();
  g->tableZoom = 1.0f;
  g->tableFitMode = false;
  g->scrollX = g->scrollY = 0.0f;
  g->hoverRow = g->hoverCol = -1;
  g->selRow = g->selCol = -1;
  g->progressPhase = ProgressPhase::None;
  g->progressPct = 0;
  g->animProgressPct = 0.0f;
  g->progressStage.clear();
  clearInfoBar();
  if (g->pdfPageCount > 1) {
    setInfoBar(InfoSeverity::Info,
               L"已加载 PDF（共 " + std::to_wstring(g->pdfPageCount) +
                   L" 页，支持翻页预览），识别时将自动逐页提取并合并跨页表格。");
  } else if (g->pdfPageCount == 1) {
    setInfoBar(InfoSeverity::Info,
               L"已加载 PDF（共 1 页），点击「开始识别」即可提取表格。");
  }
  layoutUI();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void clearImage() {
  if (g->busy) return;
  stopPdfPreviewRender();
  clearPdfPreviewCache();
  g->pdfDoc.reset();
  release(g->previewBmp);
  if (!g->tempClipboardFile.empty()) {
    DeleteFileW(g->tempClipboardFile.c_str());
    g->tempClipboardFile.clear();
  }
  g->imagePath.clear();
  g->imgPixelW = g->imgPixelH = 0;
  g->pdfPageCount = 0;
  g->pdfCurrentPage = 0;
  g->pdfPassword.clear();
  g->pdfOpts.pageRange.clear();
  if (Ctrl* rangeEdit = findCtrl(kCtrlPdfRangeEdit)) {
    rangeEdit->text.clear();
    rangeEdit->caret = 0;
  }
  g->previewFitMode = true;
  g->previewZoom = 1.0f;
  g->previewPanX = g->previewPanY = 0.0f;
  g->tables.clear();
  g->activeTable = 0;
  g->grid.clear();
  g->spans.clear();
  g->sheetLayout = tr::SheetLayout{};
  g->rawColPx.clear();
  g->rawRowPx.clear();
  g->colWidths.clear();
  g->rowHeights.clear();
  g->tableZoom = 1.0f;
  g->tableFitMode = false;
  g->scrollX = g->scrollY = 0.0f;
  g->hoverRow = g->hoverCol = -1;
  g->selRow = g->selCol = -1;
  g->progressPhase = ProgressPhase::None;
  g->progressPct = 0;
  g->animProgressPct = 0.0f;
  g->progressStage.clear();
  clearInfoBar();
  layoutUI();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

// Copies one of the detected tables into the existing working fields so all the drawing,
// selection and clipboard/WPS code keeps operating on a single active grid.
void activateTable(int idx) {
  if (idx < 0 || idx >= (int)g->tables.size()) return;
  g->activeTable = idx;
  const tr::TableResult& t = g->tables[(size_t)idx];
  g->grid = t.grid;
  g->spans = t.spans;
  g->rawColPx.clear();
  g->rawColPx.reserve(t.colPx.size());
  for (double v : t.colPx) g->rawColPx.push_back((float)v);
  g->rawRowPx.clear();
  g->rawRowPx.reserve(t.rowPx.size());
  for (double v : t.rowPx) g->rawRowPx.push_back((float)v);
  g->sheetLayout = tr::SheetLayout::fromPixels(t.colPx, t.rowPx);
  recomputeColumnWidths();
  g->scrollX = g->scrollY = 0.0f;
  g->hoverRow = g->hoverCol = -1;
  g->selRow = g->selCol = -1;
  if (g->pdfPageCount > 1 && t.pageStart >= 1 && t.pageStart <= g->pdfPageCount &&
      (t.pageStart - 1) != g->pdfCurrentPage) {
    navigatePdfPage(t.pageStart - 1);
  }
  syncControlStates();
  layoutUI();
  InvalidateRect(g->hwnd, nullptr, FALSE);
  if (g->popupHwnd) InvalidateRect(g->popupHwnd, nullptr, FALSE);
}

bool saveHBitmapToPng(HBITMAP hBmp, const std::wstring& outPath) {
  ensureWic();
  if (!g->wic) return false;
  IWICBitmap* wicBmp = nullptr;
  if (FAILED(g->wic->CreateBitmapFromHBITMAP(hBmp, nullptr, WICBitmapIgnoreAlpha, &wicBmp))) {
    return false;
  }
  IWICStream* stream = nullptr;
  IWICBitmapEncoder* encoder = nullptr;
  IWICBitmapFrameEncode* frame = nullptr;
  bool ok = false;
  if (SUCCEEDED(g->wic->CreateStream(&stream)) &&
      SUCCEEDED(stream->InitializeFromFilename(outPath.c_str(), GENERIC_WRITE)) &&
      SUCCEEDED(g->wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
      SUCCEEDED(encoder->Initialize(stream, WICBitmapEncoderNoCache)) &&
      SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) &&
      SUCCEEDED(frame->Initialize(nullptr)) &&
      SUCCEEDED(frame->WriteSource(wicBmp, nullptr)) &&
      SUCCEEDED(frame->Commit()) &&
      SUCCEEDED(encoder->Commit())) {
    ok = true;
  }
  release(frame);
  release(encoder);
  release(stream);
  release(wicBmp);
  return ok;
}

// Reads the newest image on the clipboard into a file path. For a copied file (CF_HDROP)
// it returns that file's own path (outIsTemp=false); for a bitmap/screenshot (CF_BITMAP)
// it saves a temp PNG (outIsTemp=true, to be deleted later). Returns false with `err` set
// when there is nothing usable.
bool readClipboardImageToPath(std::wstring& outPath, bool& outIsTemp, std::wstring& err) {
  outIsTemp = false;
  if (!OpenClipboard(g->hwnd)) {
    err = L"无法打开剪贴板。";
    return false;
  }

  if (IsClipboardFormatAvailable(CF_HDROP)) {
    HDROP hDrop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
    if (hDrop) {
      UINT len = DragQueryFileW(hDrop, 0, nullptr, 0);
      if (len > 0) {
        std::wstring path(len + 1, L'\0');
        DragQueryFileW(hDrop, 0, path.data(), len + 1);
        path.resize(len);
        CloseClipboard();
        if (!isSupportedImagePath(path)) {
          err = L"剪贴板中的文件不是支持的图片格式。";
          return false;
        }
        outPath = std::move(path);
        return true;
      }
    }
  }

  if (IsClipboardFormatAvailable(CF_BITMAP)) {
    HBITMAP hBmp = static_cast<HBITMAP>(GetClipboardData(CF_BITMAP));
    if (hBmp) {
      wchar_t tempDir[MAX_PATH] = L"";
      GetTempPathW(MAX_PATH, tempDir);
      std::wstring tmpPath = std::wstring(tempDir) + L"table_rec_clipboard_" +
                             std::to_wstring(GetTickCount64()) + L".png";
      bool saved = saveHBitmapToPng(hBmp, tmpPath);
      CloseClipboard();
      if (!saved) {
        err = L"保存剪贴板图片失败。";
        return false;
      }
      outPath = std::move(tmpPath);
      outIsTemp = true;
      return true;
    }
  }

  CloseClipboard();
  err = L"剪贴板中没有可用的图片。";
  return false;
}

void pasteImageFromClipboard() {
  if (g->busy) return;
  std::wstring path, err;
  bool isTemp = false;
  if (!readClipboardImageToPath(path, isTemp, err)) {
    setInfoBar(InfoSeverity::Warning, err);
    return;
  }
  if (isTemp) {
    if (!g->tempClipboardFile.empty()) DeleteFileW(g->tempClipboardFile.c_str());
    g->tempClipboardFile = path;
  }
  loadImageFromPath(path);
  if (g->autoRecognize && !g->imagePath.empty()) {
    startRecognition();
  } else if (isTemp) {
    setInfoBar(InfoSeverity::Info, L"已从剪贴板导入图片。");
  }
}

// ---------------------------------------------------------------------------
// Dialogs (Modern COM Shell File Dialogs)
// ---------------------------------------------------------------------------
void openImageDialog() {
  IFileOpenDialog* dlg = nullptr;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&dlg)))) {
    setInfoBar(InfoSeverity::Error, L"无法打开文件选择对话框。");
    return;
  }
  COMDLG_FILTERSPEC filters[] = {
      {L"图片和 PDF 文件 (*.png;*.jpg;*.bmp;*.webp;*.tif;*.pdf)",
       L"*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.tif;*.tiff;*.pdf"},
      {L"PDF 文档 (*.pdf)", L"*.pdf"},
      {L"图片文件 (*.png;*.jpg;*.bmp;*.webp;*.tif)",
       L"*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.tif;*.tiff"},
      {L"所有文件 (*.*)", L"*.*"},
  };
  dlg->SetTitle(L"选择要识别的表格图片或 PDF");
  dlg->SetFileTypes(ARRAYSIZE(filters), filters);
  if (SUCCEEDED(dlg->Show(g->hwnd))) {
    IShellItem* item = nullptr;
    if (FAILED(dlg->GetResult(&item))) {
      setInfoBar(InfoSeverity::Error, L"无法读取所选文件。");
    } else {
      PWSTR path = nullptr;
      if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
        setInfoBar(InfoSeverity::Error, L"无法读取所选文件的路径。");
      } else {
        std::wstring wpath = path;
        CoTaskMemFree(path);
        loadImageFromPath(wpath);
        if (g->autoRecognize && !g->imagePath.empty()) startRecognition();
      }
      release(item);
    }
  }
  release(dlg);
}

// Writes every detected table: one worksheet per table, or the single-sheet writer when
// there is only one (keeps the Golden-equivalent output path).
bool writeAllTablesXlsx(const std::wstring& path, bool useDefaultOptions = false) {
  if (g->tables.empty()) return false;
  std::vector<tr::SheetLayout> layouts;
  layouts.reserve(g->tables.size());
  std::vector<tr::SheetSpec> sheets;
  sheets.reserve(g->tables.size());
  for (size_t i = 0; i < g->tables.size(); ++i) {
    layouts.push_back(tr::SheetLayout::fromPixels(g->tables[i].colPx, g->tables[i].rowPx));
    const std::string name =
        !g->tables[i].sheetName.empty()
            ? g->tables[i].sheetName
            : (g->tables.size() == 1 ? std::string("Sheet1") : "Sheet" + std::to_string(i + 1));
    sheets.push_back(
        {name, &g->tables[i].grid, &g->tables[i].spans, &layouts[i]});
  }
  const tr::XlsxOptions opt =
      useDefaultOptions ? tr::XlsxOptions{} : tr::XlsxOptions{g->xlsxSmartTypes, g->xlsxVisualStyle};
  if (sheets.size() == 1)
    tr::writeXlsx(wideToUtf8(path), g->tables[0].grid, sheets[0].name, &g->tables[0].spans,
                  &layouts[0], opt);
  else
    tr::writeXlsxMultiSheet(wideToUtf8(path), sheets, opt);
  return true;
}

bool exportXlsxDialog() {
  if (g->grid.empty()) return false;
  IFileSaveDialog* dlg = nullptr;
  if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&dlg)))) {
    setInfoBar(InfoSeverity::Error, L"无法打开保存对话框。");
    return false;
  }
  COMDLG_FILTERSPEC filters[] = {{L"Excel 工作簿 (*.xlsx)", L"*.xlsx"}};
  dlg->SetTitle(L"导出识别结果");
  dlg->SetFileTypes(ARRAYSIZE(filters), filters);
  dlg->SetDefaultExtension(L"xlsx");

  std::wstring defaultName = L"table.xlsx";
  if (!g->imagePath.empty()) {
    std::wstring base = fileNameFromPath(g->imagePath);
    size_t dot = base.find_last_of(L'.');
    if (dot != std::wstring::npos) base = base.substr(0, dot);
    if (!base.empty()) defaultName = base + L".xlsx";
  }
  dlg->SetFileName(defaultName.c_str());

  bool exported = false;
  if (SUCCEEDED(dlg->Show(g->hwnd))) {
    IShellItem* item = nullptr;
    if (FAILED(dlg->GetResult(&item))) {
      setInfoBar(InfoSeverity::Error, L"无法读取保存位置。");
    } else {
      PWSTR path = nullptr;
      if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
        setInfoBar(InfoSeverity::Error, L"无法读取保存路径。");
      } else {
        std::wstring outPath = path;
        CoTaskMemFree(path);
        try {
          writeAllTablesXlsx(outPath);
          setInfoBar(InfoSeverity::Success, L"已导出到：" + fileNameFromPath(outPath));
          exported = true;
        } catch (const std::exception& e) {
          setInfoBar(InfoSeverity::Error, L"导出失败：" + utf8ToWide(e.what()));
        }
      }
      release(item);
    }
  }
  release(dlg);
  return exported;
}

// ---------------------------------------------------------------------------
// Recognition Worker
// ---------------------------------------------------------------------------
void startRecognition() {
  if (g->busy || g->imagePath.empty()) return;
  // A run is about to use the cached recognizer; cancel any pending idle release.
  KillTimer(g->hwnd, kModelIdleTimerId);

  std::string base8 = wideToUtf8(g->modelsDir);
  auto join = [&](const std::string& sub) { return base8 + "/" + sub; };
  auto selDir = [&](int comboId, const std::vector<ModelChoice>& choices) {
    if (Ctrl* c = findCtrl(comboId)) {
      if (c->sel >= 0 && c->sel < (int)choices.size()) return choices[c->sel].dir;
    }
    return choices.empty() ? std::wstring() : choices[0].dir;
  };

  const std::wstring source = selDir(kCtrlComboSource, g_config.ocrSources);
  const std::string sourceUtf8 = wideToUtf8(source);
  const bool tencent = source.rfind(L"tencent-", 0) == 0;

  std::string structId, detId, recId;
  tr::ModelDirs dirs;
  dirs.modelsRoot = base8;
  if (g->pdfPageCount > 1) {
    if (Ctrl* rangeEdit = findCtrl(kCtrlPdfRangeEdit)) {
      g->pdfOpts.pageRange = wideToUtf8(trimWide(rangeEdit->text));
    }
    if (!g->pdfOpts.pageRange.empty()) {
      std::vector<int> parsedPages;
      std::string rangeErr;
      if (!tr::parsePdfPageRange(g->pdfOpts.pageRange, g->pdfPageCount, &parsedPages, &rangeErr)) {
        setInfoBar(InfoSeverity::Error,
                   L"PDF 页码范围无效：" + utf8ToWide(rangeErr) + L"（示例：1-3,5）");
        return;
      }
    }
  } else {
    g->pdfOpts.pageRange.clear();
  }
  dirs.enhance = g->enhance;
  dirs.pdf = g->pdfOpts;
  dirs.tableAlgorithm = currentTableAlgorithm();
  dirs.vlm.device = currentVlmDevice();
  dirs.ocrDevice = currentOcrDevice();
  const bool useVlm = !tencent && tr::isMinerUVlmAlgorithm(dirs.tableAlgorithm);
  if (!g->pdfPassword.empty()) dirs.pdf.password = wideToUtf8(g->pdfPassword);
  if (!tencent && !useVlm) {
    structId = wideToUtf8(selDir(kCtrlComboStruct, g_config.structure));
    detId = wideToUtf8(selDir(kCtrlComboDet, g_config.det));
    recId = wideToUtf8(selDir(kCtrlComboRec, g_config.rec));
    if (structId.empty() || detId.empty() || recId.empty()) {
      setInfoBar(InfoSeverity::Error, L"模型配置无效（缺少结构/检测/识别模型）。");
      return;
    }
    dirs.structure = join(structId);
    dirs.det = join(detId);
    dirs.rec = join(recId);
    dirs.tableCls = join(g_config.auxTableCls);
    dirs.wiredCell = join(g_config.auxCellWired);
    dirs.wirelessCell = join(g_config.auxCellWireless);
  }

  if (tencent) {
    std::string id, key;
    if (Ctrl* edit = findCtrl(kCtrlTencentIdEdit)) id = wideToUtf8(edit->text);
    if (Ctrl* edit = findCtrl(kCtrlTencentKeyEdit)) key = wideToUtf8(edit->text);
    if (id.empty()) {
      const char* env = std::getenv("TENCENTCLOUD_SECRET_ID");
      if (env && *env) id = env;
    }
    if (key.empty()) {
      const char* env = std::getenv("TENCENTCLOUD_SECRET_KEY");
      if (env && *env) key = env;
    }
    if (id.empty() || key.empty()) {
      setInfoBar(InfoSeverity::Error,
                 L"请先在「腾讯云 SecretId / SecretKey」中填写密钥，或设置 "
                 L"TENCENTCLOUD_SECRET_ID / TENCENTCLOUD_SECRET_KEY。");
      return;
    }
    dirs.useTencentOcr = true;
    dirs.tencentVersion = sourceUtf8.size() > 8 ? sourceUtf8.substr(8) : "v3";
    dirs.tencentSecretId = std::move(id);
    dirs.tencentSecretKey = std::move(key);
    if (const char* region = std::getenv("TENCENTCLOUD_REGION")) dirs.tencentRegion = region;
  } else if (!useVlm && source != L"local") {
    std::string token;
    if (Ctrl* edit = findCtrl(kCtrlCloudTokenEdit)) token = wideToUtf8(edit->text);
    if (token.empty()) {
      const char* env = std::getenv("PADDLEOCR_TOKEN");
      if (env && *env) token = env;
    }
    if (token.empty()) {
      setInfoBar(InfoSeverity::Error,
                 L"请先在「云端 Token」中填写访问令牌，或设置 PADDLEOCR_TOKEN。");
      return;
    }
    dirs.useCloudOcr = true;
    dirs.cloudToken = std::move(token);
    dirs.cloudModel = sourceUtf8;
  }

  // Model folders this run needs up front: the selected structure, table classification,
  // and (local OCR only) the selected det/rec. The cell-detection model depends on the
  // table type, which is only known after classification — so it is downloaded later,
  // once recognised, and only the wired or wireless variant that is actually used.
  std::vector<std::string> missingModels;
  bool missingVlmUpfront = false;
  if (!dirs.useTencentOcr && !useVlm) {
    std::vector<std::string> required = {structId, g_config.auxTableCls};
    if (!dirs.useCloudOcr) {
      required.push_back(detId);
      required.push_back(recId);
    }
    for (const auto& id : required)
      if (!tr::modelDirReady(g->modelsDir, id)) missingModels.push_back(id);
  } else if (useVlm && dirs.vlm.serverUrl.empty()) {
    const char* envUrl = std::getenv("SNAP2EXCEL_VLM_URL");
    if (!envUrl || !*envUrl) {
      const bool inputIsPdf =
          g->imagePath.size() >= 4 &&
          _wcsicmp(g->imagePath.c_str() + g->imagePath.size() - 4, L".pdf") == 0;
      const bool willUseVlmUpfront =
          dirs.tableAlgorithm == tr::TableAlgorithm::MinerUAdvanced || !inputIsPdf ||
          !dirs.pdf.textLayer;
      if (willUseVlmUpfront) {
        tr::VlmOptions vlmProbe = dirs.vlm;
        std::string probeErr;
        if (!tr::mineru::resolveVlmModelFiles(dirs.modelsRoot, vlmProbe, probeErr))
          missingVlmUpfront = true;
      }
    }
  }

  std::string image8 = wideToUtf8(g->imagePath);

  g->busy = true;
  g->cancel = false;
  if (g->focusEdit >= 0) {
    g->controls[g->focusEdit].focused = false;
    g->focusEdit = -1;
    KillTimer(g->hwnd, kCaretTimerId);
  }
  const bool expectDownload = !missingModels.empty() || missingVlmUpfront;
  g->progressPhase = expectDownload ? ProgressPhase::ModelDownload : ProgressPhase::Recognition;
  g->progressPct = 0;
  g->animProgressPct = 0.0f;
  g->indeterminate = true;
  g->ringPhase = 0.0f;
  g->progressStage = expectDownload ? L"正在检查缺失模型…" : L"正在准备识别…";
  g->openCombo = -1;
  clearInfoBar();
  syncControlStates();
  ensureAnimTimer();
  InvalidateRect(g->hwnd, nullptr, FALSE);
  // Remind the user immediately that recognition has started (also when the window is hidden
  // in the tray, where the in-window progress indicator is invisible).
  showTrayBalloon(L"开始识别", L"正在识别表格，完成后会弹出导出选项。");

  if (g->worker.joinable()) g->worker.join();
  const std::wstring modelsDir = g->modelsDir;
  g->worker = std::thread([dirs, image8, missingModels, modelsDir, expectDownload]() {
    try {
      auto postProgress = [](ProgressPhase phase, int pct, const std::wstring& stage) {
        auto* upd = new ProgressUpdate{pct, phase, stage};
        if (!PostMessageW(g->hwnd, WM_APP_PROGRESS, 0, (LPARAM)upd)) delete upd;
      };
      auto downloadProgress = [postProgress](int pct, const std::wstring& stage) {
        postProgress(ProgressPhase::ModelDownload, pct, stage);
      };
      auto recProgress = [postProgress](int pct, const std::wstring& stage) {
        postProgress(ProgressPhase::Recognition, pct, stage);
      };

      // Check the local engine before downloading models: the DLL is delay-loaded, so
      // this is its first load attempt and the only place the reason (no AVX, missing
      // vcomp140.dll, policy-blocked DLL) can be reported as an ordinary error instead of
      // a loader crash. Runs on the worker thread because loading ~190 MB of DLLs would
      // otherwise freeze the window.
      if (!dirs.useTencentOcr && !tr::isMinerUVlmAlgorithm(dirs.tableAlgorithm)) {
        const ProgressPhase initPhase =
            expectDownload ? ProgressPhase::ModelDownload : ProgressPhase::Recognition;
        postProgress(initPhase, -1, L"正在检查本地推理引擎…");
        const std::wstring runtimeError = tr::checkLocalRuntime(
            [&](const std::wstring& dllName) {
              postProgress(initPhase, -1, L"正在加载本地推理引擎 (" + dllName + L")…");
            },
            &g->cancel);
        if (g->cancel) throw tr::Cancelled();
        if (!runtimeError.empty()) throw std::runtime_error(wideToUtf8(runtimeError));
      }

      tr::ModelCatalog catalog;
      const bool haveCatalog = tr::loadModelCatalog(catalog);

      // Download the selected/required base models.
      if (!missingModels.empty()) {
        if (!haveCatalog) throw std::runtime_error("内置模型清单读取失败");
        downloadProgress(-1, L"正在检查缺失模型…");
        std::wstring err;
        if (!tr::ensureModels(catalog, modelsDir, missingModels, downloadProgress, &g->cancel,
                              err)) {
          if (g->cancel) throw tr::Cancelled();
          throw std::runtime_error(wideToUtf8(err));
        }
      }

      // On-demand model provisioner:
      //  * Cell detector: fetched after classification for whichever variant (wired or
      //    wireless) this image actually uses.
      //  * MinerU2.5-Pro VLM: fetched lazily on first actual VLM inference (so electronic
      //    PDFs handled via the text layer in MinerU Standard skip the 1.2 GB download).
      auto provision = [catalog, haveCatalog, modelsDir, dirs, downloadProgress](
                           const std::string& modelDir, std::string& error) -> bool {
        const size_t slash = modelDir.find_last_of("/\\");
        const std::string id =
            slash == std::string::npos ? modelDir : modelDir.substr(slash + 1);
        if (tr::isVlmModelId(catalog, id)) {
          tr::VlmOptions vlmProbe = dirs.vlm;
          std::string probeErr;
          if (tr::mineru::resolveVlmModelFiles(dirs.modelsRoot, vlmProbe, probeErr)) return true;
          downloadProgress(-1, L"正在检查 VLM 运行时与模型…");
          if (!tr::mineru::checkVlmRuntime(dirs.modelsRoot, dirs.vlm, error)) return false;
          if (!haveCatalog || catalog.vlm.sources.empty()) {
            error = "内置模型清单未配置 MinerU VLM 下载源";
            return false;
          }
          std::wstring werr;
          if (!tr::ensureVlmModels(catalog.vlm, modelsDir, downloadProgress, &g->cancel, werr)) {
            error = wideToUtf8(werr);
            return false;
          }
          return true;
        }
        if (tr::modelDirReady(modelsDir, id)) return true;
        if (!haveCatalog) {
          error = "内置模型清单读取失败";
          return false;
        }
        std::wstring werr;
        if (!tr::ensureModels(catalog, modelsDir, {id}, downloadProgress, &g->cancel, werr)) {
          error = wideToUtf8(werr);
          return false;
        }
        return true;
      };

      // Reuse the cached recognizer when the selected models and backend are unchanged;
      // toggling image-enhancement options updates them in place without reloading models.
      tr::Recognizer* rec;
      {
        std::lock_guard<std::mutex> lock(g->recMutex);
        if (!g->cachedRec || !g->cachedDirs.sameModels(dirs)) {
          g->cachedRec = std::make_unique<tr::Recognizer>(dirs, provision, true);
          g->cachedDirs = dirs;
        } else {
          if (g->cachedDirs.enhance != dirs.enhance) {
            g->cachedRec->setEnhance(dirs.enhance);
            g->cachedDirs.enhance = dirs.enhance;
          }
          if (g->cachedDirs.pdf != dirs.pdf) {
            g->cachedRec->setPdfOptions(dirs.pdf);
            g->cachedDirs.pdf = dirs.pdf;
          }
          if (g->cachedDirs.tableAlgorithm != dirs.tableAlgorithm) {
            g->cachedRec->setTableAlgorithm(dirs.tableAlgorithm);
            g->cachedDirs.tableAlgorithm = dirs.tableAlgorithm;
          }
        }
        g->cachedRec->setProvision(provision);
        rec = g->cachedRec.get();
      }
      TR_LOG_INFO("gui", "recognize start path=%s algo=%d", image8.c_str(), (int)dirs.tableAlgorithm);
      std::vector<tr::TableResult> results = rec->run(image8, recProgress, &g->cancel);
      TR_LOG_INFO("gui", "recognize done tables=%zu", results.size());
      auto* payload = new std::vector<tr::TableResult>(std::move(results));
      if (!PostMessageW(g->hwnd, WM_APP_DONE, 0, (LPARAM)payload)) delete payload;
    } catch (const tr::Cancelled&) {
      TR_LOG_INFO("gui", "recognize cancelled");
      PostMessageW(g->hwnd, WM_APP_CANCELLED, 0, 0);
    } catch (const std::exception& e) {
      if (g->cancel) {
        TR_LOG_INFO("gui", "recognize cancelled");
        PostMessageW(g->hwnd, WM_APP_CANCELLED, 0, 0);
      } else {
        TR_LOG_ERROR("gui", "recognize error=%s", e.what());
        auto* msg = new std::string(e.what());
        if (!PostMessageW(g->hwnd, WM_APP_ERROR, 0, (LPARAM)msg)) delete msg;
      }
    }
  });
}

void cancelRecognition() {
  if (!g->busy || g->cancel.load()) return;
  g->cancel = true;
  g->indeterminate = true;
  g->progressStage = L"正在停止当前任务，请稍候…";
  syncControlStates();
  ensureAnimTimer();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

// ---------------------------------------------------------------------------
// Painting: Title Bar, Sidebar, InfoBar, Preview, Splitter, DataGrid, Controls
// ---------------------------------------------------------------------------
void paintAppIconBadge(const D2D1_RECT_F& badge) {
  // App icon badge (matches resources/app.ico: squircle + table with filled header bar)
  fillRound(badge, 6.0f, g->theme.accent);
  strokeRound(D2D1::RectF(badge.left + 0.5f, badge.top + 0.5f, badge.right - 0.5f, badge.bottom - 0.5f),
              5.5f, 0.8f, rgba(255, 255, 255, 0.20f));
  setBrush(g->theme.textOnAccent);
  D2D1_RECT_F tbl = D2D1::RectF(badge.left + 4.8f, badge.top + 5.2f, badge.right - 4.8f,
                                badge.bottom - 5.2f);
  g->dc->DrawRoundedRectangle(D2D1::RoundedRect(tbl, 1.6f, 1.6f), g->brush, 1.25f);
  const float tblHdrBot = tbl.top + (tbl.bottom - tbl.top) * 0.34f;
  g->dc->FillRectangle(D2D1::RectF(tbl.left + 0.5f, tbl.top + 0.5f, tbl.right - 0.5f, tblHdrBot),
                       g->brush);
  const float tblMidY = tblHdrBot + (tbl.bottom - tblHdrBot) * 0.50f;
  const float tblColX = tbl.left + (tbl.right - tbl.left) * 0.44f;
  g->dc->DrawLine(D2D1::Point2F(tbl.left + 0.8f, tblMidY),
                  D2D1::Point2F(tbl.right - 0.8f, tblMidY), g->brush, 1.05f);
  g->dc->DrawLine(D2D1::Point2F(tblColX, tblHdrBot),
                  D2D1::Point2F(tblColX, tbl.bottom - 0.8f), g->brush, 1.05f);
}

void paintTitleBar() {
  const D2D1_RECT_F& bar = g->layout.titleBar;
  const float midY = (bar.top + bar.bottom) * 0.5f;

  paintAppIconBadge(D2D1::RectF(16.0f, midY - 11.0f, 38.0f, midY + 11.0f));

  const D2D1_COLOR_F titleCol = g->windowActive ? g->theme.textPrimary : g->theme.textTertiary;
  drawText(L"表格识别工具", g->fmtTitle, D2D1::RectF(48.0f, bar.top, 166.0f, bar.bottom), titleCol);

  if (!g->imagePath.empty()) {
    std::wstring fname = fileNameFromPath(g->imagePath);
    float leftEdgeOfIcons = g->layout.capMin.left - 196.0f;
    if (Ctrl* sc = findCtrl(kCtrlSettings)) leftEdgeOfIcons = sc->rect.left - 12.0f;
    if (leftEdgeOfIcons > 210.0f) {
      float measured = textWidth(fname, g->fmtCaption);
      float pillW = std::min(leftEdgeOfIcons - 168.0f, std::max(56.0f, measured + 22.0f));
      D2D1_RECT_F pill = D2D1::RectF(168.0f, midY - 11.0f, 168.0f + pillW, midY + 11.0f);
      fillRound(pill, 11.0f, g->theme.cardFill);
      strokeRound(pill, 11.0f, 1.0f, g->theme.cardStroke);
      drawText(fname, g->fmtCaption,
               D2D1::RectF(pill.left + 11.0f, pill.top, pill.right - 11.0f, pill.bottom),
               g->theme.textSecondary);
    }
  }

  // Subtle vertical separator between utility icons and Windows caption buttons
  setBrush(g->theme.divider);
  g->dc->DrawLine(D2D1::Point2F(g->layout.capMin.left - 5.5f, midY - 8.0f),
                  D2D1::Point2F(g->layout.capMin.left - 5.5f, midY + 8.0f), g->brush, 1.0f);

  auto paintCapBtn = [&](const D2D1_RECT_F& r, int btnId, bool isClose) {
    bool hot = (g->hotCaptionBtn == btnId);
    if (hot) {
      setBrush(isClose ? g->theme.closeHover : g->theme.subtleHover);
      g->dc->FillRectangle(r, g->brush);
    }
    D2D1_COLOR_F glyphCol =
        (hot && isClose) ? rgba(255, 255, 255)
                         : (g->windowActive ? g->theme.textPrimary : g->theme.textTertiary);
    setBrush(glyphCol);
    float cx = (r.left + r.right) * 0.5f;
    float cy = (r.top + r.bottom) * 0.5f;
    if (btnId == 1) {
      g->dc->DrawLine(D2D1::Point2F(cx - 5.0f, cy), D2D1::Point2F(cx + 5.0f, cy), g->brush, 1.1f);
    } else if (btnId == 2) {
      if (IsZoomed(g->hwnd)) {
        g->dc->DrawRectangle(D2D1::RectF(cx - 4.5f, cy - 2.5f, cx + 2.5f, cy + 4.5f), g->brush, 1.1f);
        g->dc->DrawLine(D2D1::Point2F(cx - 2.5f, cy - 4.5f), D2D1::Point2F(cx + 4.5f, cy - 4.5f),
                        g->brush, 1.1f);
        g->dc->DrawLine(D2D1::Point2F(cx + 4.5f, cy - 4.5f), D2D1::Point2F(cx + 4.5f, cy + 2.5f),
                        g->brush, 1.1f);
      } else {
        g->dc->DrawRectangle(D2D1::RectF(cx - 4.5f, cy - 4.5f, cx + 4.5f, cy + 4.5f), g->brush, 1.1f);
      }
    } else if (btnId == 3) {
      g->dc->DrawLine(D2D1::Point2F(cx - 4.8f, cy - 4.8f), D2D1::Point2F(cx + 4.8f, cy + 4.8f),
                      g->brush, 1.15f, g->roundStroke);
      g->dc->DrawLine(D2D1::Point2F(cx + 4.8f, cy - 4.8f), D2D1::Point2F(cx - 4.8f, cy + 4.8f),
                      g->brush, 1.15f, g->roundStroke);
    }
  };
  paintCapBtn(g->layout.capMin, 1, false);
  paintCapBtn(g->layout.capMax, 2, false);
  paintCapBtn(g->layout.capClose, 3, true);
}

void paintSidebarSurface() {
  const D2D1_RECT_F& mc = g->layout.modelCard;
  fillRound(mc, kRadiusCard, g->theme.cardFill);
  strokeRound(mc, kRadiusCard, 1.0f, g->theme.cardStroke);
  drawText(L"识别配置", g->fmtSection,
           D2D1::RectF(mc.left + 12.0f, mc.top + 7.0f, mc.right - 12.0f, mc.top + 30.0f),
           g->theme.textPrimary);
  setBrush(g->theme.divider);
  g->dc->DrawLine(D2D1::Point2F(mc.left + 12.0f, mc.top + 32.0f),
                  D2D1::Point2F(mc.right - 12.0f, mc.top + 32.0f), g->brush, 1.0f);
  if (g->layout.modelOptionsDividerY > mc.top + 40.0f &&
      g->layout.modelOptionsDividerY < mc.bottom - 10.0f) {
    g->dc->DrawLine(D2D1::Point2F(mc.left + 12.0f, g->layout.modelOptionsDividerY),
                    D2D1::Point2F(mc.right - 12.0f, g->layout.modelOptionsDividerY), g->brush,
                    1.0f);
  }
  if (g->layout.enhanceHeader.bottom > g->layout.enhanceHeader.top) {
    drawText(L"图像增强", g->fmtCaption, g->layout.enhanceHeader,
             sourceIsTencent() ? g->theme.textDisabled : g->theme.textSecondary);
  }
}

void paintInfoBar() {
  if (!g->infoBar.visible()) return;
  const D2D1_RECT_F& r = g->layout.infoBar;
  D2D1_COLOR_F bg = g->theme.infoBg, acc = g->theme.infoAccent;
  const wchar_t* glyph = L"i";
  switch (g->infoBar.severity) {
    case InfoSeverity::Warning:
      bg = g->theme.warnBg;
      acc = g->theme.warnAccent;
      glyph = L"!";
      break;
    case InfoSeverity::Success:
      bg = g->theme.successBg;
      acc = g->theme.successAccent;
      glyph = L"✓";
      break;
    case InfoSeverity::Error:
      bg = g->theme.errorBg;
      acc = g->theme.errorAccent;
      glyph = L"✕";
      break;
    default:
      break;
  }

  fillRound(r, kRadiusInfoBar, bg);
  strokeRound(r, kRadiusInfoBar, 1.0f, g->theme.cardStroke);

  float cy = (r.top + r.bottom) * 0.5f;
  float cx = r.left + 20.0f;
  setBrush(acc);
  g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 8.5f, 8.5f), g->brush);
  D2D1_COLOR_F glyphCol = (g->dark && g->infoBar.severity != InfoSeverity::Error)
                              ? rgba(20, 20, 20)
                              : rgba(255, 255, 255);
  drawText(glyph, g->fmtMicro, D2D1::RectF(cx - 8.0f, cy - 8.0f, cx + 8.0f, cy + 8.0f), glyphCol);

  // Error messages get a copy button, so keep the text clear of it.
  const float textRight =
      r.right - (g->infoBar.severity == InfoSeverity::Error ? 70.0f : 40.0f);
  drawText(g->infoBar.message, g->fmtBody,
           D2D1::RectF(r.left + 38.0f, r.top, textRight, r.bottom), g->theme.textPrimary);
}

D2D1_RECT_F previewStageRect(const D2D1_RECT_F& canvas) {
  const float cH = canvas.bottom - canvas.top;
  const bool stackedDocks =
      g->layout.previewPageDock.bottom > g->layout.previewPageDock.top &&
      g->layout.previewZoomDock.bottom > g->layout.previewZoomDock.top &&
      g->layout.previewPageDock.top < g->layout.previewZoomDock.top - 1.0f;
  const float dockReserve =
      stackedDocks ? ((cH > 180.0f) ? 86.0f : 0.0f) : ((cH > 140.0f) ? 46.0f : 0.0f);
  return D2D1::RectF(canvas.left, canvas.top, canvas.right, canvas.bottom - dockReserve);
}

float computePreviewFitScale(const D2D1_RECT_F& canvas) {
  if (!g->previewBmp) return 1.0f;
  D2D1_SIZE_F bmp = g->previewBmp->GetSize();
  if (bmp.width <= 0.0f || bmp.height <= 0.0f) return 1.0f;
  const D2D1_RECT_F stage = previewStageRect(canvas);
  const float pad = 12.0f;
  float availW = std::max(1.0f, (stage.right - stage.left) - 2.0f * pad);
  float availH = std::max(1.0f, (stage.bottom - stage.top) - 2.0f * pad);
  return std::min(availW / bmp.width, availH / bmp.height);
}

float currentPreviewScale(const D2D1_RECT_F& canvas) {
  return g->previewFitMode ? computePreviewFitScale(canvas) : g->previewZoom;
}

void clampPreviewPan() {
  if (!g->previewBmp) {
    g->previewPanX = g->previewPanY = 0.0f;
    return;
  }
  const D2D1_RECT_F& canvas = g->layout.previewCanvas;
  const D2D1_RECT_F stage = previewStageRect(canvas);
  float stageW = std::max(1.0f, stage.right - stage.left);
  float stageH = std::max(1.0f, stage.bottom - stage.top);
  D2D1_SIZE_F bmp = g->previewBmp->GetSize();
  float scale = currentPreviewScale(canvas);
  float dw = bmp.width * scale;
  float dh = bmp.height * scale;
  if (dw <= stageW) {
    g->previewPanX = 0.0f;
  } else {
    float maxPanX = (dw - stageW) * 0.5f + 24.0f;
    g->previewPanX = std::clamp(g->previewPanX, -maxPanX, maxPanX);
  }
  if (dh <= stageH) {
    g->previewPanY = 0.0f;
  } else {
    float maxPanY = (dh - stageH) * 0.5f + 36.0f;
    g->previewPanY = std::clamp(g->previewPanY, -maxPanY, maxPanY);
  }
}

void zoomPreviewAt(float targetScale, float anchorX, float anchorY) {
  if (!g->previewBmp) return;
  const D2D1_RECT_F& canvas = g->layout.previewCanvas;
  const D2D1_RECT_F stage = previewStageRect(canvas);
  float fitScale = computePreviewFitScale(canvas);
  float oldScale = currentPreviewScale(canvas);
  float minScale = std::min(0.15f, fitScale * 0.5f);
  float newScale = std::clamp(targetScale, minScale, 12.0f);
  float ratio = (oldScale > 1e-4f) ? (newScale / oldScale) : 1.0f;
  float cx = (stage.left + stage.right) * 0.5f;
  float cy = (stage.top + stage.bottom) * 0.5f;
  float relX = anchorX - (cx + g->previewPanX);
  float relY = anchorY - (cy + g->previewPanY);
  g->previewPanX = (anchorX - cx) - relX * ratio;
  g->previewPanY = (anchorY - cy) - relY * ratio;
  g->previewZoom = newScale;
  g->previewFitMode = false;
  clampPreviewPan();
}

void paintPreviewCard() {
  const D2D1_RECT_F& card = g->layout.previewCard;
  const D2D1_RECT_F& hdr = g->layout.previewHeader;
  const D2D1_RECT_F& canvas = g->layout.previewCanvas;

  fillRound(card, kRadiusCard, g->theme.cardFill);
  strokeRound(card, kRadiusCard, 1.0f, g->theme.cardStroke);

  const float effectiveScale = g->previewBmp ? currentPreviewScale(canvas) : 1.0f;
  const int zoomPct = std::max(1, (int)std::lround(effectiveScale * 100.0f));

  drawText(g->pdfPageCount > 0 ? L"PDF 预览" : L"图片预览", g->fmtSection,
           D2D1::RectF(hdr.left + 14.0f, hdr.top, hdr.left + 86.0f, hdr.bottom),
           g->theme.textPrimary);
  if (g->imgPixelW > 0 && g->imgPixelH > 0) {
    float metaRight = hdr.right - 14.0f;
    if (Ctrl* openBtn = findCtrl(kCtrlOpenImage); openBtn && openBtn->visible) {
      metaRight = std::min(metaRight, openBtn->rect.left - 8.0f);
    }
    const float metaLeft = hdr.left + 84.0f;
    const float availMetaW = metaRight - metaLeft;
    if (availMetaW >= 34.0f) {
      std::wstring shortMeta = std::to_wstring(zoomPct) + L"%";
      std::wstring shown;
      if (g->pdfPageCount > 0) {
        const std::wstring encPrefix = g->pdfPassword.empty() ? L"" : L"已加密 · ";
        const std::wstring fullMeta = encPrefix + fileNameFromPath(g->imagePath) + L" · 共 " +
                                      std::to_wstring(g->pdfPageCount) + L" 页 · " + shortMeta;
        const std::wstring midMeta =
            encPrefix + L"共 " + std::to_wstring(g->pdfPageCount) + L" 页 · " + shortMeta;
        if (textWidth(fullMeta, g->fmtCaption) <= availMetaW) {
          shown = fullMeta;
        } else if (textWidth(midMeta, g->fmtCaption) <= availMetaW) {
          shown = midMeta;
        } else {
          shown = shortMeta;
        }
      } else {
        std::wstring fullMeta = std::to_wstring(g->imgPixelW) + L" × " +
                                std::to_wstring(g->imgPixelH) + L" · " + shortMeta;
        shown = (textWidth(fullMeta, g->fmtCaption) <= availMetaW) ? fullMeta : shortMeta;
      }
      if (textWidth(shown, g->fmtCaption) <= availMetaW) {
        drawText(shown, g->fmtCaption, D2D1::RectF(metaLeft, hdr.top, metaRight, hdr.bottom),
                 g->theme.textTertiary);
      }
    }
  }
  if (g->layout.previewActionDividerX > hdr.left + 80.0f) {
    const float midY = (hdr.top + hdr.bottom) * 0.5f;
    setBrush(g->theme.divider);
    g->dc->DrawLine(D2D1::Point2F(g->layout.previewActionDividerX, midY - 7.0f),
                    D2D1::Point2F(g->layout.previewActionDividerX, midY + 7.0f), g->brush, 1.0f);
  }
  setBrush(g->theme.divider);
  g->dc->DrawLine(D2D1::Point2F(card.left + 1.0f, hdr.bottom),
                  D2D1::Point2F(card.right - 1.0f, hdr.bottom), g->brush, 1.0f);

  // Contextual PDF options toolbar docked right beneath previewHeader when a PDF is loaded.
  if (g->layout.previewPdfBar.bottom > g->layout.previewPdfBar.top) {
    const D2D1_RECT_F& pb = g->layout.previewPdfBar;
    setBrush(g->theme.cardFillSecondary);
    g->dc->FillRectangle(pb, g->brush);
    if (g->layout.previewPdfRangeLabel.right > g->layout.previewPdfRangeLabel.left) {
      drawText(g->pdfPageCount > 1 ? L"页码" : L"单页 PDF", g->fmtCaption,
               g->layout.previewPdfRangeLabel, g->theme.textSecondary);
    }
    setBrush(g->theme.divider);
    g->dc->DrawLine(D2D1::Point2F(card.left + 1.0f, pb.bottom),
                    D2D1::Point2F(card.right - 1.0f, pb.bottom), g->brush, 1.0f);
  }

  if (Ctrl* fitBtn = findCtrl(kCtrlZoomFit)) {
    fitBtn->label = L"适应";
    fitBtn->checked = g->previewBmp && g->previewFitMode;
  }
  if (Ctrl* btn100 = findCtrl(kCtrlZoom100)) {
    btn100->checked = g->previewBmp && !g->previewFitMode && std::fabs(effectiveScale - 1.0f) < 0.02f;
  }

  g->dc->PushAxisAlignedClip(canvas, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  if (g->previewBmp) {
    // Subtle recessed viewer stage so light-background table screenshots stand out crisply.
    setBrush(g->dark ? rgba(12, 12, 14, 0.55f) : rgba(229, 234, 241, 0.55f));
    g->dc->FillRectangle(canvas, g->brush);

    clampPreviewPan();
    const D2D1_RECT_F stage = previewStageRect(canvas);
    D2D1_SIZE_F bmp = g->previewBmp->GetSize();
    float dw = bmp.width * effectiveScale;
    float dh = bmp.height * effectiveScale;
    float cx = (stage.left + stage.right) * 0.5f + g->previewPanX;
    float cy = (stage.top + stage.bottom) * 0.5f + g->previewPanY;
    D2D1_RECT_F dst = D2D1::RectF(cx - dw * 0.5f, cy - dh * 0.5f, cx + dw * 0.5f, cy + dh * 0.5f);

    // Soft elevation shadow + hairline frame around the image.
    fillRound(D2D1::RectF(dst.left - 3.0f, dst.top - 1.0f, dst.right + 3.0f, dst.bottom + 6.0f),
              4.0f, rgba(0, 0, 0, g->dark ? 0.28f : 0.06f));
    fillRound(D2D1::RectF(dst.left - 1.0f, dst.top - 1.0f, dst.right + 1.0f, dst.bottom + 2.0f),
              2.0f, rgba(0, 0, 0, g->dark ? 0.42f : 0.12f));

    D2D1_INTERPOLATION_MODE interp = (effectiveScale >= 4.0f)
                                         ? D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR
                                         : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC;
    g->dc->DrawBitmap(g->previewBmp, dst, 1.0f, interp, nullptr, nullptr);

    setBrush(g->dark ? rgba(255, 255, 255, 0.12f) : rgba(0, 0, 0, 0.10f));
    g->dc->DrawRectangle(D2D1::RectF(dst.left - 0.5f, dst.top - 0.5f, dst.right + 0.5f, dst.bottom + 0.5f),
                         g->brush, 1.0f);

    // Subtle top-center badge while rendering a new PDF page asynchronously.
    if (g->pdfLoadingPage >= 0) {
      const std::wstring loadTxt =
          L"正在加载第 " + std::to_wstring(g->pdfLoadingPage + 1) + L" 页…";
      const float pw = textWidth(loadTxt, g->fmtCaption) + 22.0f;
      const float ph = 26.0f;
      const float pcx = (canvas.left + canvas.right) * 0.5f;
      const D2D1_RECT_F pill =
          D2D1::RectF(pcx - pw * 0.5f, canvas.top + 10.0f, pcx + pw * 0.5f, canvas.top + 10.0f + ph);
      fillRound(pill, ph * 0.5f,
                g->dark ? rgba(30, 30, 34, 0.90f) : rgba(255, 255, 255, 0.94f));
      strokeRound(pill, ph * 0.5f, 1.0f, g->theme.cardStroke);
      drawText(loadTxt, g->fmtCaptionWrapCenter, pill, g->theme.textSecondary);
    }

    // Floating translucent capsules anchored at the bottom-center of the preview stage.
    auto paintFloatingDock = [&](const D2D1_RECT_F& dock) {
      if (dock.right <= dock.left || dock.bottom <= dock.top) return;
      const float dockR = (dock.bottom - dock.top) * 0.5f;
      fillRound(D2D1::RectF(dock.left - 1.0f, dock.top + 2.0f, dock.right + 1.0f, dock.bottom + 5.0f),
                dockR, rgba(0, 0, 0, g->dark ? 0.34f : 0.10f));
      fillRound(dock, dockR,
                g->dark ? rgba(30, 30, 34, 0.90f) : rgba(255, 255, 255, 0.94f));
      strokeRound(dock, dockR, 1.0f, g->theme.cardStroke);
    };
    paintFloatingDock(g->layout.previewPageDock);
    paintFloatingDock(g->layout.previewZoomDock);
  } else {
    const D2D1_RECT_F& dz = g->layout.previewClickZone;
    const float t = g->previewClickAnim;
    D2D1_COLOR_F dzFill = lerpColor(g->theme.cardFillSecondary, g->theme.accentSubtle, t * 0.75f);
    D2D1_COLOR_F dzStroke = lerpColor(g->theme.cardStroke, g->theme.accent, t * 0.85f);
    fillRound(dz, 12.0f, dzFill);
    strokeRound(dz, 12.0f, 1.25f + t * 0.35f, dzStroke, g->dashStroke);

    float cx = (dz.left + dz.right) * 0.5f;
    float cy = (dz.top + dz.bottom) * 0.5f;
    fillRound(D2D1::RectF(cx - 21.0f, cy - 82.0f, cx + 21.0f, cy - 40.0f), 21.0f,
              g->theme.accentSubtle);
    drawIcon(IconKind::OpenFolder, cx, cy - 61.0f, 19.0f, g->theme.accent);

    drawText(L"拖入图片或 PDF，或选择来源", g->fmtBodyCenter,
             D2D1::RectF(dz.left + 12.0f, cy - 30.0f, dz.right - 12.0f, cy - 8.0f),
             g->theme.textPrimary);
    drawText(L"支持 PNG · JPG · BMP · WebP · PDF", g->fmtCaptionWrapCenter,
             D2D1::RectF(dz.left + 12.0f, cy - 6.0f, dz.right - 12.0f, cy + 12.0f),
             g->theme.textTertiary);

    // Dynamic shortcut hint below the embedded Open/Paste action row.
    std::wstring hint;
    if (!g->shortcuts[kScOpenImage].empty()) {
      hint += hotkeyToString(g->shortcuts[kScOpenImage].mods, g->shortcuts[kScOpenImage].vk) +
              L" 打开";
    }
    if (!g->shortcuts[kScPasteImage].empty()) {
      if (!hint.empty()) hint += L"  ·  ";
      hint += hotkeyToString(g->shortcuts[kScPasteImage].mods, g->shortcuts[kScPasteImage].vk) +
              L" 粘贴";
    }
    if (!hint.empty()) {
      drawText(hint, g->fmtCaptionWrapCenter,
               D2D1::RectF(dz.left + 12.0f, cy + 66.0f, dz.right - 12.0f, cy + 84.0f),
               g->theme.textTertiary);
    }
  }
  g->dc->PopAxisAlignedClip();

  if (g->dragOver) {
    fillRound(card, kRadiusCard, g->theme.accentSubtle);
    strokeRound(D2D1::RectF(card.left + 1.0f, card.top + 1.0f, card.right - 1.0f, card.bottom - 1.0f),
                kRadiusCard, 2.0f, g->theme.accent, g->dashStroke);
    float cx = (card.left + card.right) * 0.5f;
    float cy = (card.top + card.bottom) * 0.5f;
    D2D1_RECT_F badge = D2D1::RectF(cx - 88.0f, cy - 20.0f, cx + 88.0f, cy + 20.0f);
    fillRound(badge, 20.0f, g->theme.accent);
    drawText(L"释放以导入文件", g->fmtBodyCenter, badge, g->theme.textOnAccent);
  }
}

void paintSplitter() {
  const D2D1_RECT_F& sp = g->layout.splitter;
  float cx = (sp.left + sp.right) * 0.5f;
  float cy = (sp.top + sp.bottom) * 0.5f;
  float pillH = (g->splitterHot || g->splitterDragging) ? 56.0f : 36.0f;
  D2D1_COLOR_F col = g->splitterDragging
                         ? g->theme.accent
                         : (g->splitterHot ? g->theme.scrollThumbHover : g->theme.cardStroke);
  fillRound(D2D1::RectF(cx - 2.0f, cy - pillH * 0.5f, cx + 2.0f, cy + pillH * 0.5f), 2.0f, col);
}

void paintRecognitionProgress(const D2D1_RECT_F& body, bool overlay) {
  g->dc->PushAxisAlignedClip(body, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

  if (overlay) {
    setBrush(g->dark ? rgba(24, 24, 24, 0.78f) : rgba(255, 255, 255, 0.80f));
    g->dc->FillRectangle(body, g->brush);
  }

  const float bodyW = body.right - body.left;
  const float bodyH = body.bottom - body.top;
  if (bodyW < 80.0f || bodyH < 60.0f) {
    g->dc->PopAxisAlignedClip();
    return;
  }

  const bool cancelling = g->cancel.load();
  const bool showSteps = !cancelling && g->progressPhase == ProgressPhase::Recognition &&
                         bodyW >= 290.0f && bodyH >= 156.0f;
  const float cardW = std::min(380.0f, std::max(140.0f, bodyW - 32.0f));
  const float cardH = showSteps ? 136.0f : 96.0f;
  const float padX = 22.0f;
  const float padY = 18.0f;

  const float cx = (body.left + body.right) * 0.5f;
  const float cy = (body.top + body.bottom) * 0.5f;
  D2D1_RECT_F box =
      D2D1::RectF(cx - cardW * 0.5f, cy - cardH * 0.5f, cx + cardW * 0.5f, cy + cardH * 0.5f);
  fillRound(box, kRadiusCard, overlay ? g->theme.flyoutFill : g->theme.cardFillSecondary);
  strokeRound(box, kRadiusCard, 1.0f, g->theme.cardStroke);

  const float innerL = box.left + padX;
  const float innerR = box.right - padX;
  const float barW = std::max(1.0f, innerR - innerL);

  const std::wstring title =
      cancelling
          ? L"正在取消识别"
          : (g->progressPhase == ProgressPhase::ModelDownload ? L"正在准备模型" : L"正在识别表格");
  const bool isIndet = cancelling || g->indeterminate;
  const std::wstring pctText =
      cancelling ? L"请稍候…" : (isIndet ? L"处理中…" : (std::to_wstring(g->progressPct) + L"%"));
  const float pctW = textWidth(pctText, g->fmtBodyStrong) + 4.0f;

  const float titleTop = box.top + padY;
  drawText(title, g->fmtBodyStrong,
           D2D1::RectF(innerL, titleTop, std::max(innerL, innerR - pctW - 8.0f), titleTop + 20.0f),
           g->theme.textPrimary);
  drawText(pctText, g->fmtBodyStrong,
           D2D1::RectF(innerR - pctW, titleTop, innerR, titleTop + 20.0f),
           cancelling ? g->theme.warnAccent
                      : (isIndet ? g->theme.textSecondary : g->theme.accent));

  // Single unified Fluent ProgressBar
  const float barTop = titleTop + 28.0f;
  const float barH = 6.0f;
  const float barBot = barTop + barH;
  fillRound(D2D1::RectF(innerL, barTop, innerR, barBot), 3.0f,
            g->dark ? rgba(255, 255, 255, 0.10f) : rgba(0, 0, 0, 0.08f));

  const D2D1_COLOR_F fillCol = cancelling ? g->theme.warnAccent : g->theme.accent;
  if (isIndet) {
    const float segW = barW * 0.30f;
    const float t = std::fmod(g->ringPhase / 360.0f, 1.0f);
    const float x1 = innerL + (barW + segW) * t - segW;
    const float x2 = x1 + segW;
    const float cx1 = std::max(innerL, x1);
    const float cx2 = std::min(innerR, x2);
    if (cx2 > cx1 + 1.0f) {
      fillRound(D2D1::RectF(cx1, barTop, cx2, barBot), 3.0f, fillCol);
    }
  } else {
    const float fillW = barW * std::clamp(g->animProgressPct / 100.0f, 0.0f, 1.0f);
    if (fillW > 0.5f) {
      const float clampedW = std::min(barW, std::max(fillW, barH));
      fillRound(D2D1::RectF(innerL, barTop, innerL + clampedW, barBot), 3.0f, fillCol);
    }
  }

  // Current stage detail
  const float stageTop = barBot + 10.0f;
  const std::wstring detail = g->progressStage.empty() ? L"正在处理…" : g->progressStage;
  drawText(detail, g->fmtCaption, D2D1::RectF(innerL, stageTop, innerR, stageTop + 18.0f),
           g->theme.textSecondary);

  // 5-step pipeline indicator during recognition
  if (showSteps) {
    static const wchar_t* const kSteps[5] = {L"读取", L"文字", L"分类", L"结构", L"表格"};
    int activeStep = 0;
    if (g->progressPct >= 92) {
      activeStep = 4;
    } else if (g->progressPct >= 66) {
      activeStep = 3;
    } else if (g->progressPct >= 56) {
      activeStep = 2;
    } else if (g->progressPct >= 8) {
      activeStep = 1;
    }

    const float railL = innerL + 16.0f;
    const float railR = innerR - 16.0f;
    const float stepGap = (railR - railL) / 4.0f;
    const float dotY = stageTop + 30.0f;
    const D2D1_COLOR_F pendingDot =
        g->dark ? rgba(255, 255, 255, 0.22f) : rgba(0, 0, 0, 0.18f);

    for (int i = 0; i < 4; ++i) {
      const float x1 = railL + stepGap * (float)i + 6.0f;
      const float x2 = railL + stepGap * (float)(i + 1) - 6.0f;
      if (x2 > x1) {
        setBrush(i < activeStep ? g->theme.accent : g->theme.divider);
        g->dc->DrawLine(D2D1::Point2F(x1, dotY), D2D1::Point2F(x2, dotY), g->brush, 1.5f);
      }
    }

    for (int i = 0; i < 5; ++i) {
      const float nx = railL + stepGap * (float)i;
      if (i == activeStep) {
        setBrush(g->theme.accentSubtle);
        g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(nx, dotY), 7.0f, 7.0f), g->brush);
        setBrush(g->theme.accent);
        g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(nx, dotY), 3.8f, 3.8f), g->brush);
      } else if (i < activeStep) {
        setBrush(g->theme.accent);
        g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(nx, dotY), 3.8f, 3.8f), g->brush);
      } else {
        setBrush(pendingDot);
        g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(nx, dotY), 3.2f, 3.2f), g->brush);
      }

      const D2D1_COLOR_F lblCol = (i == activeStep)
                                      ? g->theme.accent
                                      : (i < activeStep ? g->theme.textSecondary
                                                        : g->theme.textTertiary);
      drawText(kSteps[i], g->fmtMicro,
               D2D1::RectF(nx - 24.0f, dotY + 8.0f, nx + 24.0f, dotY + 24.0f), lblCol);
    }
  }

  g->dc->PopAxisAlignedClip();
}

struct TableMetrics {
  float viewW = 1.0f;
  float viewH = 1.0f;
  float zoom = 1.0f;
  float totalDataW = 0.0f;
  float totalDataH = 0.0f;
  float maxScrollX = 0.0f;
  float maxScrollY = 0.0f;
  std::vector<float> colX;
  std::vector<float> rowY;
};

float computeTableBaseColScale(float viewW) {
  float rawTotalW = 0.0f;
  for (float w : g->colWidths) rawTotalW += w;
  if (rawTotalW <= 0.0f) return 1.0f;
  if (rawTotalW < viewW) return std::min(viewW / rawTotalW, 1.35f);
  if (viewW / rawTotalW >= 0.72f) return viewW / rawTotalW;
  return 1.0f;
}

float computeTableFitScale(const D2D1_RECT_F& body) {
  if (g->colWidths.empty()) return 1.0f;
  const float viewW = std::max(1.0f, (body.right - body.left) - kGridGutterW - kGridSbSize);
  float rawTotalW = 0.0f;
  for (float w : g->colWidths) rawTotalW += w;
  if (rawTotalW <= 0.0f) return 1.0f;
  const float baseTotalW = rawTotalW * computeTableBaseColScale(viewW);
  if (baseTotalW <= 0.0f) return 1.0f;
  return std::clamp(viewW / baseTotalW, kTableZoomMin, kTableZoomMax);
}

float currentTableScale(const D2D1_RECT_F& body) {
  return g->tableFitMode ? computeTableFitScale(body)
                         : std::clamp(g->tableZoom, kTableZoomMin, kTableZoomMax);
}

TableMetrics computeTableMetrics(const D2D1_RECT_F& body) {
  TableMetrics m;
  m.viewW = std::max(1.0f, (body.right - body.left) - kGridGutterW - kGridSbSize);
  m.viewH = std::max(1.0f, (body.bottom - body.top) - kGridColHeaderH - kGridSbSize);

  const size_t cols = g->colWidths.size();
  const size_t rows = g->grid.size();
  m.colX.assign(cols + 1, 0.0f);
  m.rowY.assign(rows + 1, 0.0f);
  if (cols == 0 || rows == 0) return m;

  // Keep proportions faithful to the real table: gently fill viewport when close in width,
  // avoid extreme stretching on narrow tables, and apply user zoom uniformly.
  const float baseColScale = computeTableBaseColScale(m.viewW);
  const float baseRowScale = std::clamp(baseColScale, 0.85f, 1.25f);
  m.zoom = currentTableScale(body);

  const float colScale = baseColScale * m.zoom;
  for (size_t c = 0; c < cols; ++c) {
    m.colX[c + 1] = m.colX[c] + g->colWidths[c] * colScale;
  }
  for (size_t r = 0; r < rows; ++r) {
    float baseH = (r < g->rowHeights.size() && g->rowHeights[r] > 0.0f) ? g->rowHeights[r]
                                                                        : kGridDefaultRowH;
    m.rowY[r + 1] = m.rowY[r] + std::max(8.0f, std::max(24.0f, baseH * baseRowScale) * m.zoom);
  }

  m.totalDataW = m.colX.back();
  m.totalDataH = m.rowY.back();
  m.maxScrollX = std::max(0.0f, m.totalDataW - m.viewW);
  m.maxScrollY = std::max(0.0f, m.totalDataH - m.viewH);
  return m;
}

void zoomTableAt(float targetScale, float anchorX, float anchorY) {
  if (g->grid.empty() || g->colWidths.empty()) return;
  const D2D1_RECT_F& body = g->layout.tableBody;
  const float dataLeft = body.left + kGridGutterW;
  const float dataTop = body.top + kGridColHeaderH;
  const float dataRight = std::max(dataLeft + 1.0f, body.right - kGridSbSize);
  const float dataBottom = std::max(dataTop + 1.0f, body.bottom - kGridSbSize);

  const float ax = std::clamp(anchorX, dataLeft, dataRight);
  const float ay = std::clamp(anchorY, dataTop, dataBottom);
  const float localX = ax - dataLeft;
  const float localY = ay - dataTop;
  const float contentX = g->scrollX + localX;
  const float contentY = g->scrollY + localY;

  const float oldScale = currentTableScale(body);
  const float newScale = std::clamp(targetScale, kTableZoomMin, kTableZoomMax);
  const float ratio = (oldScale > 1e-4f) ? (newScale / oldScale) : 1.0f;

  g->tableZoom = newScale;
  g->tableFitMode = false;

  TableMetrics tm = computeTableMetrics(body);
  g->maxScrollX = tm.maxScrollX;
  g->maxScrollY = tm.maxScrollY;
  g->scrollX = std::clamp(contentX * ratio - localX, 0.0f, g->maxScrollX);
  g->scrollY = std::clamp(contentY * ratio - localY, 0.0f, g->maxScrollY);
}

void paintTableCard() {
  const D2D1_RECT_F& card = g->layout.tableCard;
  const D2D1_RECT_F& hdr = g->layout.tableHeader;
  const D2D1_RECT_F& body = g->layout.tableBody;

  fillRound(card, kRadiusCard, g->theme.cardFill);
  strokeRound(card, kRadiusCard, 1.0f, g->theme.cardStroke);

  drawText(L"识别结果", g->fmtSection,
           D2D1::RectF(hdr.left + 14.0f, hdr.top, hdr.left + 86.0f, hdr.bottom),
           g->theme.textPrimary);

  float statusX = hdr.left + 84.0f;
  float midY = (hdr.top + hdr.bottom) * 0.5f;
  if (g->busy) {
    const bool cancelling = g->cancel.load();
    std::wstring badgeText =
        cancelling
            ? L"正在取消"
            : (g->progressPhase == ProgressPhase::ModelDownload ? L"准备模型" : L"识别中");
    float bw = textWidth(badgeText, g->fmtMicro) + 18.0f;
    D2D1_RECT_F badge = D2D1::RectF(statusX, midY - 10.0f, statusX + bw, midY + 10.0f);
    fillRound(badge, 10.0f, cancelling ? g->theme.warnBg : g->theme.accentSubtle);
    drawText(badgeText, g->fmtMicro, badge, cancelling ? g->theme.warnAccent : g->theme.accent);

    if (!cancelling && hdr.right - (badge.right + 12.0f) > 120.0f) {
      drawText(L"点击左侧「取消识别」可中止", g->fmtCaption,
               D2D1::RectF(badge.right + 10.0f, hdr.top, hdr.right - 14.0f, hdr.bottom),
               g->theme.textTertiary);
    }
  } else if (!g->grid.empty()) {
    float toolbarLeft = hdr.right - 14.0f;
    if (Ctrl* zOut = findCtrl(kCtrlTableZoomOut); zOut && zOut->visible) {
      toolbarLeft = std::min(toolbarLeft, zOut->rect.left - 8.0f);
    }
    if (g->tables.size() > 1) {
      if (Ctrl* prev = findCtrl(kCtrlTablePrev); prev && prev->visible) {
        std::wstring label = L"第 " + std::to_wstring(g->activeTable + 1) + L"/" +
                             std::to_wstring(g->tables.size()) + L" 张";
        const float lw = textWidth(label, g->fmtMicro) + 12.0f;
        toolbarLeft = std::min(toolbarLeft, prev->rect.left - lw - 4.0f);
      }
    }

    size_t rows = g->grid.size();
    size_t cols = g->colWidths.size();
    std::wstring badgeText = std::to_wstring(rows) + L" 行 × " + std::to_wstring(cols) + L" 列";
    float bw = textWidth(badgeText, g->fmtMicro) + 18.0f;
    float nextX = statusX;
    if (statusX + bw <= toolbarLeft) {
      D2D1_RECT_F badge = D2D1::RectF(statusX, midY - 10.0f, statusX + bw, midY + 10.0f);
      fillRound(badge, 10.0f, g->theme.accentSubtle);
      drawText(badgeText, g->fmtMicro, badge, g->theme.accent);
      nextX = badge.right + 8.0f;
    }

    if (g->activeTable >= 0 && g->activeTable < (int)g->tables.size()) {
      const tr::TableResult& curTbl = g->tables[(size_t)g->activeTable];
      if (curTbl.pageStart > 0) {
        std::wstring pageBadge =
            (curTbl.pageEnd > curTbl.pageStart)
                ? (L"第 " + std::to_wstring(curTbl.pageStart) + L"–" +
                   std::to_wstring(curTbl.pageEnd) + L" 页")
                : (L"第 " + std::to_wstring(curTbl.pageStart) + L" 页");
        float pw = textWidth(pageBadge, g->fmtMicro) + 14.0f;
        if (nextX + pw <= toolbarLeft) {
          D2D1_RECT_F pBadge = D2D1::RectF(nextX, midY - 10.0f, nextX + pw, midY + 10.0f);
          fillRound(pBadge, 10.0f, g->theme.ctrlFill);
          strokeRound(pBadge, 10.0f, 1.0f, g->theme.ctrlStroke);
          drawText(pageBadge, g->fmtMicro, pBadge, g->theme.textSecondary);
          nextX = pBadge.right + 8.0f;
        }
      }
    }

    if (g->selRow >= 0 && g->selCol >= 0 && g->selRow < (int)rows && g->selCol < (int)cols) {
      tr::CellSpan selSp = gridSpanAt(g->selRow, g->selCol);
      int r2 = std::min<int>(g->selRow + std::max(1, selSp.rowspan), (int)rows) - 1;
      int c2 = std::min<int>(g->selCol + std::max(1, selSp.colspan), (int)cols) - 1;
      std::wstring coord = excelColNameW(g->selCol) + std::to_wstring(g->selRow + 1);
      if (r2 > g->selRow || c2 > g->selCol) {
        coord += L":" + excelColNameW(c2) + std::to_wstring(r2 + 1);
      }
      float cw = textWidth(coord, g->fmtMicro) + 14.0f;
      if (nextX + cw <= toolbarLeft) {
        D2D1_RECT_F cBadge = D2D1::RectF(nextX, midY - 10.0f, nextX + cw, midY + 10.0f);
        fillRound(cBadge, 10.0f, g->theme.ctrlFill);
        strokeRound(cBadge, 10.0f, 1.0f, g->theme.ctrlStroke);
        drawText(coord, g->fmtMicro, cBadge, g->theme.textSecondary);
        nextX = cBadge.right + 8.0f;
      }
    }

    if (toolbarLeft - (nextX + 4.0f) > 100.0f) {
      drawText(L"双击复制 · Ctrl+滚轮缩放 · Shift+滚轮横滚", g->fmtCaption,
               D2D1::RectF(nextX + 2.0f, hdr.top, toolbarLeft, hdr.bottom),
               g->theme.textTertiary);
    }
  } else {
    drawText(g->progressStage.empty() ? L"就绪" : g->progressStage, g->fmtCaption,
             D2D1::RectF(statusX, hdr.top, hdr.right - 14.0f, hdr.bottom), g->theme.textTertiary);
  }

  // Header divider
  setBrush(g->theme.divider);
  g->dc->DrawLine(D2D1::Point2F(card.left + 1.0f, hdr.bottom),
                  D2D1::Point2F(card.right - 1.0f, hdr.bottom), g->brush, 1.0f);

  if (g->tables.size() > 1) {
    if (Ctrl* prev = findCtrl(kCtrlTablePrev)) {
      std::wstring label = L"第 " + std::to_wstring(g->activeTable + 1) + L"/" +
                           std::to_wstring(g->tables.size()) + L" 张";
      const float w = textWidth(label, g->fmtMicro) + 8.0f;
      drawText(label, g->fmtMicro,
               D2D1::RectF(prev->rect.left - w, hdr.top, prev->rect.left - 4.0f, hdr.bottom),
               g->theme.textSecondary);
    }
  }

  if (g->grid.empty()) {
    if (g->busy) {
      paintRecognitionProgress(body, false);
    } else {
      drawText(L"识别结果将显示在这里", g->fmtBodyCenter, body, g->theme.textTertiary);
    }
    return;
  }

  TableMetrics tm = computeTableMetrics(body);
  g->maxScrollX = tm.maxScrollX;
  g->maxScrollY = tm.maxScrollY;
  g->scrollX = std::clamp(g->scrollX, 0.0f, g->maxScrollX);
  g->scrollY = std::clamp(g->scrollY, 0.0f, g->maxScrollY);

  const int zoomPct = std::max(1, (int)std::lround(tm.zoom * 100.0f));
  if (Ctrl* fitBtn = findCtrl(kCtrlTableZoomFit)) {
    fitBtn->label = L"适应";
    fitBtn->checked = g->tableFitMode;
  }
  if (Ctrl* btn100 = findCtrl(kCtrlTableZoom100)) {
    btn100->label = std::to_wstring(zoomPct) + L"%";
    btn100->checked = !g->tableFitMode && std::fabs(tm.zoom - 1.0f) < 0.02f;
  }
  ensureTableZoomFormats(tm.zoom);

  const int totalRows = (int)g->grid.size();
  const int totalCols = (int)g->colWidths.size();

  // Active selection span (for highlighting matching Excel column letters and row numbers).
  int selR1 = -1, selR2 = -1, selC1 = -1, selC2 = -1;
  if (g->selRow >= 0 && g->selCol >= 0 && g->selRow < totalRows && g->selCol < totalCols) {
    tr::CellSpan selSp = gridSpanAt(g->selRow, g->selCol);
    selR1 = g->selRow;
    selR2 = std::min(totalRows, g->selRow + std::max(1, selSp.rowspan)) - 1;
    selC1 = g->selCol;
    selC2 = std::min(totalCols, g->selCol + std::max(1, selSp.colspan)) - 1;
  }

  D2D1_RECT_F gridClip =
      D2D1::RectF(body.left, body.top, body.right - kGridSbSize, body.bottom - kGridSbSize);
  g->dc->PushAxisAlignedClip(gridClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

  // 1) Scrollable sheet cells (ALL rows 0..totalRows-1, 1-to-1 with Excel rows 1..N)
  D2D1_RECT_F dataClip =
      D2D1::RectF(body.left + kGridGutterW, body.top + kGridColHeaderH, gridClip.right,
                  gridClip.bottom);
  g->dc->PushAxisAlignedClip(dataClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

  int firstVis = 0;
  while (firstVis < totalRows && tm.rowY[firstVis + 1] < g->scrollY) ++firstVis;
  int lastVis = firstVis;
  while (lastVis < totalRows && tm.rowY[lastVis] < g->scrollY + tm.viewH) ++lastVis;
  lastVis = std::max(lastVis, std::min(firstVis + 1, totalRows));

  // Walk firstVis upward to include the topmost anchor of any vertically merged cell
  // overlapping the top of the viewport.
  if (firstVis > 0 && firstVis < (int)g->spans.size()) {
    int minAnchor = firstVis;
    for (int c = 0; c < (int)g->spans[firstVis].size(); ++c) {
      int ar = g->spans[firstVis][c].anchorRow;
      if (ar >= 0 && ar < minAnchor) minAnchor = ar;
    }
    firstVis = minAnchor;
  }

  const float originX = body.left + kGridGutterW - g->scrollX;
  const float originY = body.top + kGridColHeaderH - g->scrollY;
  bool drawSelFrame = false;
  D2D1_RECT_F selFrameRect{};

  for (int row = firstVis; row < lastVis; ++row) {
    for (int c = 0; c < totalCols; ++c) {
      tr::CellSpan span = gridSpanAt(row, c);
      if (span.anchorRow >= 0) continue;  // covered by a merged anchor cell

      int rEnd = std::min(totalRows, row + std::max(1, span.rowspan));
      int cEnd = std::min(totalCols, c + std::max(1, span.colspan));
      float x1 = originX + tm.colX[c];
      float x2 = originX + tm.colX[cEnd];
      float y1 = originY + tm.rowY[row];
      float y2 = originY + tm.rowY[rEnd];

      if (x2 < dataClip.left || x1 > dataClip.right || y2 < dataClip.top || y1 > dataClip.bottom)
        continue;

      const bool isSelected = (row == g->selRow && c == g->selCol);
      const bool isHovered = (row == g->hoverRow && c == g->hoverCol);
      if (isSelected) {
        setBrush(g->theme.accentSubtle);
        g->dc->FillRectangle(D2D1::RectF(x1, y1, x2, y2), g->brush);
        drawSelFrame = true;
        selFrameRect = D2D1::RectF(x1, y1, x2, y2);
      } else if (isHovered) {
        setBrush(g->theme.gridRowHover);
        g->dc->FillRectangle(D2D1::RectF(x1, y1, x2, y2), g->brush);
      }

      if (c < (int)g->grid[row].size() && !g->grid[row][c].empty()) {
        std::wstring text = utf8ToWide(g->grid[row][c]);
        IDWriteTextFormat* centerFmt =
            g->fmtCellZoomCenter ? g->fmtCellZoomCenter
                                 : (g->fmtCellWrapCenter ? g->fmtCellWrapCenter : g->fmtBodyCenter);
        IDWriteTextFormat* leadFmt =
            g->fmtCellZoom ? g->fmtCellZoom : (g->fmtCellWrap ? g->fmtCellWrap : g->fmtBody);
        IDWriteTextFormat* fmt = (span.colspan > 1 || span.rowspan > 1) ? centerFmt : leadFmt;
        const float cellPadX = std::clamp(7.0f * tm.zoom, 2.0f, 16.0f);
        const float cellPadY = std::clamp(2.0f * tm.zoom, 1.0f, 8.0f);
        D2D1_RECT_F textRect = D2D1::RectF(x1 + cellPadX, y1 + cellPadY, x2 - cellPadX, y2 - cellPadY);
        drawText(text, fmt, textRect, g->theme.textPrimary);
      }

      // Draw crisp outer gridlines of this anchor cell (no internal lines inside merges).
      setBrush(g->theme.gridLine);
      g->dc->DrawLine(D2D1::Point2F(x2, y1), D2D1::Point2F(x2, y2), g->brush, 1.0f);
      g->dc->DrawLine(D2D1::Point2F(x1, y2), D2D1::Point2F(x2, y2), g->brush, 1.0f);
    }
  }

  if (drawSelFrame) {
    setBrush(g->theme.accent);
    g->dc->DrawRectangle(
        D2D1::RectF(selFrameRect.left + 0.75f, selFrameRect.top + 0.75f,
                    selFrameRect.right - 0.75f, selFrameRect.bottom - 0.75f),
        g->brush, 1.5f);
  }
  g->dc->PopAxisAlignedClip();

  // 2) Left row-number gutter (1..totalRows), clipped vertically to data area
  D2D1_RECT_F gutterClip =
      D2D1::RectF(body.left, body.top + kGridColHeaderH, body.left + kGridGutterW + 1.0f,
                  gridClip.bottom);
  g->dc->PushAxisAlignedClip(gutterClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  for (int row = firstVis; row < lastVis; ++row) {
    float y1 = originY + tm.rowY[row];
    float y2 = originY + tm.rowY[row + 1];
    if (y2 < gutterClip.top || y1 > gutterClip.bottom) continue;
    const bool rowActive = (selR1 >= 0 && row >= selR1 && row <= selR2);
    setBrush(rowActive ? g->theme.accentSubtle : g->theme.gridHeaderFill);
    g->dc->FillRectangle(D2D1::RectF(body.left, y1, body.left + kGridGutterW, y2), g->brush);
    drawText(std::to_wstring(row + 1), g->fmtMicro,
             D2D1::RectF(body.left, y1, body.left + kGridGutterW, y2),
             rowActive ? g->theme.accent : g->theme.textTertiary);
    setBrush(g->theme.gridLine);
    g->dc->DrawLine(D2D1::Point2F(body.left, y2), D2D1::Point2F(body.left + kGridGutterW, y2),
                    g->brush, 1.0f);
    if (rowActive) {
      setBrush(g->theme.accent);
      g->dc->DrawLine(D2D1::Point2F(body.left + kGridGutterW - 1.0f, y1),
                      D2D1::Point2F(body.left + kGridGutterW - 1.0f, y2), g->brush, 2.0f);
    }
  }
  setBrush(g->theme.gridLine);
  g->dc->DrawLine(D2D1::Point2F(body.left + kGridGutterW, body.top + kGridColHeaderH),
                  D2D1::Point2F(body.left + kGridGutterW, gridClip.bottom), g->brush, 1.0f);
  g->dc->PopAxisAlignedClip();

  // 3) Sticky Excel-style column letter header (A, B, C, ...)
  setBrush(g->theme.gridHeaderFill);
  g->dc->FillRectangle(
      D2D1::RectF(body.left, body.top, gridClip.right, body.top + kGridColHeaderH), g->brush);

  D2D1_RECT_F colHdrClip =
      D2D1::RectF(body.left + kGridGutterW, body.top, gridClip.right, body.top + kGridColHeaderH);
  g->dc->PushAxisAlignedClip(colHdrClip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  for (int c = 0; c < totalCols; ++c) {
    float hx1 = originX + tm.colX[c];
    float hx2 = originX + tm.colX[c + 1];
    if (hx2 < colHdrClip.left || hx1 > colHdrClip.right) continue;
    const bool colActive = (selC1 >= 0 && c >= selC1 && c <= selC2);
    if (colActive) {
      setBrush(g->theme.accentSubtle);
      g->dc->FillRectangle(D2D1::RectF(hx1, body.top, hx2, body.top + kGridColHeaderH), g->brush);
    }
    drawText(excelColNameW(c), g->fmtMicro,
             D2D1::RectF(hx1, body.top, hx2, body.top + kGridColHeaderH),
             colActive ? g->theme.accent : g->theme.textSecondary);
    setBrush(g->theme.gridLine);
    g->dc->DrawLine(D2D1::Point2F(hx2, body.top), D2D1::Point2F(hx2, body.top + kGridColHeaderH),
                    g->brush, 1.0f);
    if (colActive) {
      setBrush(g->theme.accent);
      g->dc->DrawLine(D2D1::Point2F(hx1, body.top + kGridColHeaderH - 1.0f),
                      D2D1::Point2F(hx2, body.top + kGridColHeaderH - 1.0f), g->brush, 2.0f);
    }
  }
  g->dc->PopAxisAlignedClip();

  // Top-left corner cell
  setBrush(g->theme.gridHeaderFill);
  g->dc->FillRectangle(
      D2D1::RectF(body.left, body.top, body.left + kGridGutterW, body.top + kGridColHeaderH),
      g->brush);
  drawText(L"#", g->fmtMicro,
           D2D1::RectF(body.left, body.top, body.left + kGridGutterW, body.top + kGridColHeaderH),
           g->theme.textTertiary);
  setBrush(g->theme.gridLine);
  g->dc->DrawLine(D2D1::Point2F(body.left + kGridGutterW, body.top),
                  D2D1::Point2F(body.left + kGridGutterW, body.top + kGridColHeaderH), g->brush,
                  1.0f);
  g->dc->DrawLine(D2D1::Point2F(body.left, body.top + kGridColHeaderH),
                  D2D1::Point2F(gridClip.right, body.top + kGridColHeaderH), g->brush, 1.2f);

  g->dc->PopAxisAlignedClip();

  // 4) Slim Fluent Vertical Scrollbar
  g->vThumbRect = D2D1::RectF(0, 0, 0, 0);
  if (g->maxScrollY > 0.5f) {
    float trackTop = body.top + kGridColHeaderH + 2.0f;
    float trackBot = body.bottom - kGridSbSize - 2.0f;
    float trackH = std::max(1.0f, trackBot - trackTop);
    float thumbH = std::max(28.0f, trackH * (tm.viewH / (tm.viewH + g->maxScrollY)));
    float thumbY = trackTop + (trackH - thumbH) * (g->scrollY / g->maxScrollY);
    float w = (g->vThumbHot || g->vThumbDown) ? 6.0f : 4.0f;
    float cx = body.right - kGridSbSize * 0.5f;
    g->vThumbRect = D2D1::RectF(cx - w * 0.5f, thumbY, cx + w * 0.5f, thumbY + thumbH);
    fillRound(g->vThumbRect, w * 0.5f,
              (g->vThumbHot || g->vThumbDown) ? g->theme.scrollThumbHover : g->theme.scrollThumb);
  }

  // 5) Slim Fluent Horizontal Scrollbar
  g->hThumbRect = D2D1::RectF(0, 0, 0, 0);
  if (g->maxScrollX > 0.5f) {
    float trackL = body.left + kGridGutterW + 2.0f;
    float trackR = body.right - kGridSbSize - 2.0f;
    float trackW = std::max(1.0f, trackR - trackL);
    float thumbW = std::max(28.0f, trackW * (tm.viewW / (tm.viewW + g->maxScrollX)));
    float thumbX = trackL + (trackW - thumbW) * (g->scrollX / g->maxScrollX);
    float h = (g->hThumbHot || g->hThumbDown) ? 6.0f : 4.0f;
    float cy = body.bottom - kGridSbSize * 0.5f;
    g->hThumbRect = D2D1::RectF(thumbX, cy - h * 0.5f, thumbX + thumbW, cy + h * 0.5f);
    fillRound(g->hThumbRect, h * 0.5f,
              (g->hThumbHot || g->hThumbDown) ? g->theme.scrollThumbHover : g->theme.scrollThumb);
  }

  if (g->busy) {
    paintRecognitionProgress(body, true);
  }
}

void paintControls() {
  for (int i = 0; i < (int)g->controls.size(); ++i) {
    const Ctrl& c = g->controls[i];
    if (!c.visible) continue;
    const D2D1_RECT_F& r = c.rect;
    if (r.right <= r.left || r.bottom <= r.top) continue;

    if (c.kind == CtrlKind::Chip) {
      const float rad = 5.0f;
      if (!c.enabled) {
        fillRound(r, rad, g->theme.ctrlDisabled);
        strokeRound(r, rad, 1.0f, g->theme.divider);
        drawText(c.label, g->fmtCaptionWrapCenter, r, g->theme.textDisabled);
      } else if (c.checked) {
        D2D1_COLOR_F bg = c.down
                              ? g->theme.accentPressed
                              : lerpColor(g->theme.accentSubtle, g->theme.subtleHover,
                                          c.hoverAnim * 0.35f);
        fillRound(r, rad, bg);
        strokeRound(r, rad, 1.0f, c.down ? g->theme.accentPressed : g->theme.accent);
        D2D1_COLOR_F fg = c.down ? g->theme.textOnAccent : g->theme.accent;
        drawText(c.label, g->fmtCaptionWrapCenter, r, fg);
      } else {
        D2D1_COLOR_F bg = c.down ? g->theme.ctrlPressed
                                 : lerpColor(g->theme.ctrlFill, g->theme.ctrlHover, c.hoverAnim);
        fillRound(r, rad, bg);
        strokeRound(r, rad, 1.0f, g->theme.ctrlStroke);
        D2D1_COLOR_F fg = c.hot ? g->theme.textPrimary : g->theme.textSecondary;
        drawText(c.label, g->fmtCaptionWrapCenter, r, fg);
      }
      continue;
    }

    if (c.kind == CtrlKind::Toggle) {
      if (c.enabled && (c.hoverAnim > 0.005f || c.down)) {
        D2D1_COLOR_F rowBg =
            c.down ? g->theme.subtlePressed
                   : lerpColor(D2D1::ColorF(0, 0, 0, 0), g->theme.subtleHover, c.hoverAnim);
        fillRound(r, kRadiusCtrl, rowBg);
      }
      const float swW = kToggleSwitchW;
      const float swH = kToggleSwitchH;
      const float swR = r.right - kToggleSwitchPadR;
      const float swL = swR - swW;
      const float midY = (r.top + r.bottom) * 0.5f;
      const D2D1_RECT_F track = D2D1::RectF(swL, midY - swH * 0.5f, swR, midY + swH * 0.5f);

      drawText(c.label, g->fmtBody,
               D2D1::RectF(r.left + 4.0f, r.top, swL - 8.0f, r.bottom),
               c.enabled ? g->theme.textPrimary : g->theme.textDisabled);

      if (c.checked) {
        D2D1_COLOR_F tf =
            !c.enabled
                ? g->theme.ctrlDisabled
                : (c.down ? g->theme.accentPressed
                          : lerpColor(g->theme.accent, g->theme.accentHover, c.hoverAnim));
        fillRound(track, swH * 0.5f, tf);
        setBrush(c.enabled ? g->theme.textOnAccent : g->theme.textDisabled);
        g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(swR - 9.0f, midY), 5.5f, 5.5f), g->brush);
      } else {
        D2D1_COLOR_F tf =
            !c.enabled
                ? g->theme.ctrlDisabled
                : (c.down ? g->theme.ctrlPressed
                          : lerpColor(g->theme.ctrlFill, g->theme.ctrlHover, c.hoverAnim));
        fillRound(track, swH * 0.5f, tf);
        strokeRound(track, swH * 0.5f, 1.0f, g->theme.ctrlStroke);
        setBrush(!c.enabled ? g->theme.textDisabled
                            : (c.hot ? g->theme.textPrimary : g->theme.textSecondary));
        g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(swL + 9.0f, midY), 5.5f, 5.5f), g->brush);
      }
      continue;
    }

    if (c.kind == CtrlKind::Edit) {
      if (!c.captionLabel.empty()) {
        drawText(c.captionLabel, g->fmtCaption,
                 D2D1::RectF(r.left + 2.0f, r.top - 20.0f, r.right, r.top - 2.0f),
                 g->theme.textSecondary);
      }
      D2D1_COLOR_F fill = !c.enabled
                              ? g->theme.ctrlDisabled
                              : lerpColor(g->theme.ctrlFill, g->theme.ctrlHover, c.hoverAnim);
      fillRound(r, kRadiusCtrl, fill);
      strokeRound(r, kRadiusCtrl, 1.0f, c.focused ? g->theme.accent : g->theme.ctrlStroke);
      if (c.enabled && !c.focused) {
        setBrush(g->theme.ctrlStrokeBottom);
        g->dc->DrawLine(D2D1::Point2F(r.left + 4.0f, r.bottom - 0.5f),
                        D2D1::Point2F(r.right - 4.0f, r.bottom - 0.5f), g->brush, 1.0f);
      }

      const bool hasReveal = c.enabled && c.revealable && !c.text.empty();
      const float eyeW = hasReveal ? 30.0f : 0.0f;
      const float pad = 10.0f;
      const std::wstring shown = c.masked ? std::wstring(c.text.size(), L'\x25CF') : c.text;
      const size_t caret = std::min<size_t>((size_t)std::max(0, c.caret), shown.size());
      const float caretX = textWidth(shown.substr(0, caret), g->fmtBody);
      const float textW = textWidth(shown, g->fmtBody);
      const float viewW = (r.right - r.left) - 2.0f * pad - eyeW;
      const float offset =
          textW > viewW ? std::clamp(caretX - viewW + 10.0f, 0.0f, textW - viewW) : 0.0f;
      g->dc->PushAxisAlignedClip(D2D1::RectF(r.left, r.top, r.right - eyeW, r.bottom),
                                 D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
      if (c.text.empty()) {
        drawText(c.placeholder, g->fmtBody,
                 D2D1::RectF(r.left + pad, r.top, r.right - pad, r.bottom),
                 g->theme.textTertiary);
      } else {
        drawText(shown, g->fmtBody,
                 D2D1::RectF(r.left + pad - offset, r.top,
                             r.left + pad - offset + textW + 2.0f, r.bottom),
                 c.enabled ? g->theme.textPrimary : g->theme.textDisabled);
      }
      if (c.focused && g->caretPhase) {
        const float x = r.left + pad + caretX - offset;
        const float caretPad = std::min(8.0f, (r.bottom - r.top) * 0.22f);
        setBrush(g->theme.accent);
        g->dc->DrawLine(D2D1::Point2F(x, r.top + caretPad), D2D1::Point2F(x, r.bottom - caretPad),
                        g->brush, 1.0f);
      }
      g->dc->PopAxisAlignedClip();

      if (hasReveal) {
        if (c.eyeHot) {
          D2D1_COLOR_F hb = g->theme.ctrlHover;
          hb.a = std::min(1.0f, hb.a + 0.06f);
          fillRound(D2D1::RectF(r.right - 28.0f, r.top + 4.0f, r.right - 4.0f, r.bottom - 4.0f),
                    4.0f, hb);
        }
        D2D1_COLOR_F eyeCol = c.eyeHot ? g->theme.textPrimary : g->theme.textSecondary;
        drawIcon(c.masked ? IconKind::Eye : IconKind::EyeOff, r.right - 15.0f,
                 (r.top + r.bottom) * 0.5f, 15.0f, eyeCol);
      }
      continue;
    }

    if (c.kind == CtrlKind::Combo) {
      drawText(c.captionLabel, g->fmtCaption,
               D2D1::RectF(r.left + 2.0f, r.top - 20.0f, r.right, r.top - 2.0f),
               g->theme.textSecondary);

      D2D1_COLOR_F fill = !c.enabled
                              ? g->theme.ctrlDisabled
                              : (c.down ? g->theme.ctrlPressed
                                        : lerpColor(g->theme.ctrlFill, g->theme.ctrlHover, c.hoverAnim));
      fillRound(r, kRadiusCtrl, fill);
      strokeRound(r, kRadiusCtrl, 1.0f, (g->openCombo == i) ? g->theme.accent : g->theme.ctrlStroke);

      if (c.enabled && g->openCombo != i) {
        setBrush(g->theme.ctrlStrokeBottom);
        g->dc->DrawLine(D2D1::Point2F(r.left + 4.0f, r.bottom - 0.5f),
                        D2D1::Point2F(r.right - 4.0f, r.bottom - 0.5f), g->brush, 1.0f);
      }

      if (c.items && c.sel >= 0 && c.sel < c.itemCount) {
        drawText(c.items[c.sel].label, g->fmtBody,
                 D2D1::RectF(r.left + 10.0f, r.top, r.right - 28.0f, r.bottom),
                 c.enabled ? g->theme.textPrimary : g->theme.textDisabled);
      }
      drawChevronDown(r.right - 15.0f, (r.top + r.bottom) * 0.5f, 10.0f,
                      c.enabled ? g->theme.textSecondary : g->theme.textDisabled);
      continue;
    }

    D2D1_COLOR_F fill = g->theme.ctrlFill;
    D2D1_COLOR_F stroke = g->theme.ctrlStroke;
    D2D1_COLOR_F fg = c.enabled ? g->theme.textPrimary : g->theme.textDisabled;
    bool drawStroke = true;
    bool drawBottomBevel = false;

    if (c.variant == BtnVariant::Accent) {
      if (c.enabled) {
        fill = c.down ? g->theme.accentPressed
                      : lerpColor(g->theme.accent, g->theme.accentHover, c.hoverAnim);
        fg = g->theme.textOnAccent;
        stroke = D2D1::ColorF(0, 0, 0, 0.08f);
      } else {
        fill = g->theme.ctrlDisabled;
        drawStroke = false;
      }
    } else if (c.variant == BtnVariant::Danger) {
      D2D1_COLOR_F base = g->theme.errorBg;
      fill = c.down ? adjustLuminance(base, 0.90f)
                    : lerpColor(base, adjustLuminance(base, 0.95f), c.hoverAnim);
      stroke = g->theme.errorAccent;
      fg = g->theme.errorAccent;
    } else if (c.variant == BtnVariant::Subtle) {
      drawStroke = false;
      if (c.checked) {
        // Toggled-on state: accent glyph on a soft accent pill.
        fill = g->theme.accentSubtle;
        fg = c.enabled ? g->theme.accent : g->theme.textDisabled;
        if (c.hot && c.enabled) fg = g->theme.accentHover;
      } else {
        fill = c.down ? g->theme.subtlePressed
                      : lerpColor(D2D1::ColorF(0, 0, 0, 0), g->theme.subtleHover, c.hoverAnim);
        fg = c.enabled ? g->theme.textSecondary : g->theme.textDisabled;
        if (c.hot && c.enabled) fg = g->theme.textPrimary;
      }
    } else {
      fill = !c.enabled ? g->theme.ctrlDisabled
                        : (c.down ? g->theme.ctrlPressed
                                  : lerpColor(g->theme.ctrlFill, g->theme.ctrlHover, c.hoverAnim));
      drawBottomBevel = c.enabled;
    }

    if (fill.a > 0.005f) fillRound(r, kRadiusCtrl, fill);
    if (drawStroke) strokeRound(r, kRadiusCtrl, 1.0f, stroke);
    if (drawBottomBevel) {
      setBrush(g->theme.ctrlStrokeBottom);
      g->dc->DrawLine(D2D1::Point2F(r.left + 5.0f, r.bottom - 0.5f),
                      D2D1::Point2F(r.right - 5.0f, r.bottom - 0.5f), g->brush, 1.0f);
    }

    float cx = (r.left + r.right) * 0.5f;
    float cy = (r.top + r.bottom) * 0.5f;
    if (c.label.empty()) {
      drawIcon(c.icon, cx, cy, 14.5f, fg, c.checked);
      if (c.id == kCtrlCheckUpdate &&
          (!g->stagedUpdateVersion.empty() || !g->availableUpdate.version.empty())) {
        // Green dot when verified & ready to restart; accent dot when a new version is available.
        setBrush(!g->stagedUpdateVersion.empty() ? g->theme.successAccent : g->theme.accent);
        g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(r.right - 7.0f, r.top + 7.0f), 3.4f, 3.4f),
                           g->brush);
      }
    } else if (c.icon != IconKind::None) {
      const bool compact = (r.bottom - r.top <= 28.0f);
      IDWriteTextFormat* lblFmt =
          compact ? g->fmtCaption
                  : ((c.variant == BtnVariant::Accent) ? g->fmtBodyStrong : g->fmtBody);
      const float iconSz = compact ? 12.0f : 13.5f;
      const float gap = compact ? 5.0f : 6.5f;
      const float padX = compact ? 6.0f : 8.0f;
      float tw = textWidth(c.label, lblFmt);
      float maxGroupW = std::max(0.0f, (r.right - r.left) - 2.0f * padX);
      float groupW = std::min(maxGroupW, iconSz + gap + tw);
      float startX = cx - groupW * 0.5f;
      drawIcon(c.icon, startX + iconSz * 0.5f, cy, iconSz, fg);
      drawText(c.label, lblFmt,
               D2D1::RectF(startX + iconSz + gap, r.top, r.right - padX, r.bottom), fg);
    } else {
      drawText(c.label, (r.bottom - r.top <= 22.0f) ? g->fmtCaptionWrapCenter : g->fmtBodyCenter, r,
               fg);
    }
  }
}

void paintComboPopup() {
  if (g->openCombo < 0 || g->openCombo >= (int)g->controls.size()) return;
  const Ctrl& c = g->controls[g->openCombo];
  if (!c.items || c.itemCount <= 0) return;

  const float itemH = 34.0f;
  const float contentH = itemH * c.itemCount + 10.0f;
  const float maxPopH = std::max(140.0f, std::min(420.0f, g->clientDip.height - 24.0f));
  const float popH = std::min(contentH, maxPopH);
  g->comboMaxScrollY = std::max(0.0f, contentH - popH);
  g->comboScrollY = std::clamp(g->comboScrollY, 0.0f, g->comboMaxScrollY);
  const bool scrollable = (g->comboMaxScrollY > 0.5f);

  // The closed combo may ellipsize its value, but an expanded list must show every option in
  // full: widen the popup to the longest label (item insets 5 + 12 left, 8 + 5 right, plus a
  // little slack so the ellipsis trimming sign never kicks in at the exact fit).
  float popW = c.rect.right - c.rect.left;
  for (int i = 0; i < c.itemCount; ++i) {
    popW = std::max(popW, textWidth(c.items[i].label, g->fmtBodyStrong) + (scrollable ? 44.0f : 36.0f));
  }
  popW = std::min(popW, std::max(c.rect.right - c.rect.left, g->clientDip.width - 20.0f));
  float popL = c.rect.left;
  if (popL + popW > g->clientDip.width - 10.0f) popL = g->clientDip.width - 10.0f - popW;
  if (popL < 10.0f) popL = 10.0f;

  float popT = c.rect.bottom + 4.0f;
  if (popT + popH > g->clientDip.height - 10.0f) {
    float aboveT = c.rect.top - 4.0f - popH;
    popT = (aboveT >= 10.0f) ? aboveT : std::max(10.0f, g->clientDip.height - 10.0f - popH);
  }
  D2D1_RECT_F pop = D2D1::RectF(popL, popT, popL + popW, popT + popH);
  g->layout.comboPopup = pop;

  for (int k = 4; k >= 1; --k) {
    float spread = (float)k * 1.5f;
    fillRound(D2D1::RectF(pop.left - spread, pop.top - spread * 0.5f + 3.0f, pop.right + spread,
                          pop.bottom + spread + 3.0f),
              9.0f, rgba(0, 0, 0, g->dark ? 0.10f : 0.045f));
  }

  fillRound(pop, kRadiusCard, g->theme.flyoutFill);
  strokeRound(pop, kRadiusCard, 1.0f, g->theme.flyoutStroke);

  const float itemRightPad = scrollable ? 12.0f : 5.0f;
  D2D1_RECT_F clip = D2D1::RectF(pop.left + 2.0f, pop.top + 4.0f, pop.right - 2.0f, pop.bottom - 4.0f);
  g->dc->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  for (int i = 0; i < c.itemCount; ++i) {
    float topY = pop.top + 5.0f + i * itemH - g->comboScrollY;
    float botY = topY + itemH;
    if (botY < pop.top || topY > pop.bottom) continue;
    D2D1_RECT_F item = D2D1::RectF(pop.left + 5.0f, topY, pop.right - itemRightPad, botY);
    bool isSel = (i == c.sel);
    bool isHot = (i == g->hotPopupItem);
    if (isHot || isSel) {
      fillRound(item, 4.0f, isHot ? g->theme.subtleHover : g->theme.cardFillSecondary);
    }
    if (isSel) {
      fillRound(D2D1::RectF(item.left + 2.0f, item.top + 8.0f, item.left + 5.0f, item.bottom - 8.0f),
                1.5f, g->theme.accent);
    }
    drawText(c.items[i].label, isSel ? g->fmtBodyStrong : g->fmtBody,
             D2D1::RectF(item.left + 12.0f, item.top, item.right - 8.0f, item.bottom),
             g->theme.textPrimary);
  }
  g->dc->PopAxisAlignedClip();

  if (scrollable) {
    const float trackTop = pop.top + 8.0f;
    const float trackH = std::max(24.0f, popH - 16.0f);
    const float thumbH = std::max(24.0f, trackH * (popH / contentH));
    const float ratio = g->comboScrollY / std::max(1.0f, g->comboMaxScrollY);
    const float thumbY = trackTop + (trackH - thumbH) * ratio;
    fillRound(D2D1::RectF(pop.right - 7.0f, thumbY, pop.right - 3.0f, thumbY + thumbH), 2.0f,
              g->theme.textTertiary);
  }
}

void paintModalSurface(const D2D1_RECT_F& d, const D2D1_RECT_F& closeBtn, bool closeHot,
                       bool closeDown, float footerH = 0.0f, float leftRailW = 0.0f,
                       float headerH = 0.0f) {
  const bool dark = g->dark;
  // Soft calibrated scrim matching the main window's calm tonal balance.
  fillRound(D2D1::RectF(0, 0, g->clientDip.width, g->clientDip.height), 0.0f,
            g->theme.modalScrim);

  // Clean, restrained elevation shadow matching the main window's combo flyouts.
  for (int k = 5; k >= 1; --k) {
    float spread = (float)k * 1.5f;
    float yOff = 1.5f + (float)k * 1.25f;
    float alpha = (dark ? 0.036f : 0.018f) * (1.0f - (float)(k - 1) / 6.0f);
    fillRound(D2D1::RectF(d.left - spread, d.top - spread * 0.4f + yOff, d.right + spread,
                          d.bottom + spread + yOff),
              kRadiusModal + spread * 0.65f, rgba(0, 0, 0, alpha));
  }
  fillRound(D2D1::RectF(d.left - 0.5f, d.top + 1.0f, d.right + 0.5f, d.bottom + 1.5f),
            kRadiusModal + 0.5f, rgba(0, 0, 0, dark ? 0.20f : 0.07f));

  // Neutral modal card surface derived from the main page's exact palette.
  fillRound(d, kRadiusModal, g->theme.modalFill);

  const float footerTop =
      (footerH > 0.0f && footerH < (d.bottom - d.top)) ? (d.bottom - footerH) : d.bottom;

  if (leftRailW > 0.0f && leftRailW < (d.right - d.left)) {
    const float railR = d.left + leftRailW;
    g->dc->PushAxisAlignedClip(D2D1::RectF(d.left, d.top, railR, footerTop),
                               D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    fillRound(d, kRadiusModal, g->theme.modalRailFill);
    g->dc->PopAxisAlignedClip();

    setBrush(g->theme.divider);
    g->dc->DrawLine(D2D1::Point2F(railR, d.top + 1.0f), D2D1::Point2F(railR, footerTop), g->brush,
                    1.0f);
  }

  if (footerH > 0.0f && footerH < (d.bottom - d.top)) {
    g->dc->PushAxisAlignedClip(D2D1::RectF(d.left, footerTop, d.right, d.bottom),
                               D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    fillRound(d, kRadiusModal, g->theme.modalFooterFill);
    g->dc->PopAxisAlignedClip();

    setBrush(g->theme.divider);
    g->dc->DrawLine(D2D1::Point2F(d.left + 1.0f, footerTop),
                    D2D1::Point2F(d.right - 1.0f, footerTop), g->brush, 1.0f);
  }

  if (headerH > 0.0f && d.top + headerH < footerTop) {
    setBrush(g->theme.divider);
    g->dc->DrawLine(D2D1::Point2F(d.left + 1.0f, d.top + headerH),
                    D2D1::Point2F(d.right - 1.0f, d.top + headerH), g->brush, 1.0f);
  }

  // Subtle top highlight & single crisp outer border.
  setBrush(rgba(255, 255, 255, dark ? 0.05f : 0.60f));
  g->dc->DrawLine(D2D1::Point2F(d.left + kRadiusModal, d.top + 1.0f),
                  D2D1::Point2F(d.right - kRadiusModal, d.top + 1.0f), g->brush, 1.0f);
  strokeRound(d, kRadiusModal, 1.0f, g->theme.flyoutStroke);

  if (closeHot) {
    fillRound(closeBtn, kRadiusCtrl,
              closeDown ? g->theme.subtlePressed : g->theme.subtleHover);
  }
  drawIcon(IconKind::Close, (closeBtn.left + closeBtn.right) * 0.5f,
           (closeBtn.top + closeBtn.bottom) * 0.5f, 11.5f,
           closeHot ? g->theme.textPrimary : g->theme.textSecondary);
}

void paintModalButton(const D2D1_RECT_F& r, const wchar_t* label, bool accent, bool hot,
                      bool down, IconKind icon = IconKind::None, bool dangerHover = false) {
  D2D1_COLOR_F fill, stroke, fg;
  bool drawBottomBevel = false;
  if (accent) {
    fill = down ? g->theme.accentPressed : (hot ? g->theme.accentHover : g->theme.accent);
    stroke = rgba(0, 0, 0, 0.10f);
    fg = g->theme.textOnAccent;
  } else if (dangerHover && (hot || down)) {
    D2D1_COLOR_F base = g->theme.errorBg;
    fill = down ? adjustLuminance(base, 0.90f) : base;
    stroke = g->theme.errorAccent;
    fg = g->theme.errorAccent;
  } else {
    fill = down ? g->theme.ctrlPressed : (hot ? g->theme.ctrlHover : g->theme.ctrlFill);
    stroke = g->theme.ctrlStroke;
    fg = g->theme.textPrimary;
    drawBottomBevel = true;
  }
  fillRound(r, kRadiusCtrl, fill);
  strokeRound(r, kRadiusCtrl, 1.0f, stroke);
  if (drawBottomBevel) {
    setBrush(g->theme.ctrlStrokeBottom);
    g->dc->DrawLine(D2D1::Point2F(r.left + 5.0f, r.bottom - 0.5f),
                    D2D1::Point2F(r.right - 5.0f, r.bottom - 0.5f), g->brush, 1.0f);
  }
  if (icon != IconKind::None) {
    IDWriteTextFormat* lblFmt = accent ? g->fmtBodyStrong : g->fmtBody;
    const float iconSz = 13.0f;
    const float gap = 6.5f;
    const float tw = textWidth(label, lblFmt);
    const float maxGroupW = std::max(0.0f, (r.right - r.left) - 16.0f);
    const float groupW = std::min(maxGroupW, iconSz + gap + tw);
    const float cx = (r.left + r.right) * 0.5f;
    const float cy = (r.top + r.bottom) * 0.5f;
    const float startX = cx - groupW * 0.5f;
    drawIcon(icon, startX + iconSz * 0.5f, cy, iconSz, fg);
    drawText(label, lblFmt, D2D1::RectF(startX + iconSz + gap, r.top, r.right - 8.0f, r.bottom),
             fg);
  } else {
    drawText(label, g->fmtBodyCenter, r, fg);
  }
}

float paintKeycapRow(const std::vector<std::wstring>& keys, float startX, float midY,
                     float maxRight, bool accentStyle, bool dimmed) {
  float x = startX;
  const float capH = 22.0f;
  const float top = midY - capH * 0.5f;
  const float bot = midY + capH * 0.5f;
  for (size_t i = 0; i < keys.size(); ++i) {
    if (i > 0) {
      const float plusW = 14.0f;
      if (x + plusW > maxRight) break;
      drawText(L"+", g->fmtMicro, D2D1::RectF(x, top, x + plusW, bot), g->theme.textTertiary);
      x += plusW;
    }
    const std::wstring& k = keys[i];
    float kw = std::max(24.0f, textWidth(k, g->fmtMicro) + 14.0f);
    if (x + kw > maxRight) break;
    D2D1_RECT_F kr = D2D1::RectF(x, top, x + kw, bot);
    D2D1_COLOR_F bg = accentStyle ? g->theme.accentSubtle
                                  : (dimmed ? g->theme.ctrlDisabled : g->theme.ctrlFill);
    D2D1_COLOR_F bd = accentStyle ? g->theme.accent : g->theme.ctrlStroke;
    D2D1_COLOR_F fg = accentStyle ? g->theme.accent
                                  : (dimmed ? g->theme.textDisabled : g->theme.textPrimary);
    fillRound(kr, 4.5f, bg);
    strokeRound(kr, 4.5f, 1.0f, bd);
    if (!accentStyle && !dimmed) {
      setBrush(g->theme.ctrlStrokeBottom);
      g->dc->DrawLine(D2D1::Point2F(kr.left + 3.0f, kr.bottom - 0.5f),
                      D2D1::Point2F(kr.right - 3.0f, kr.bottom - 0.5f), g->brush, 1.0f);
    }
    drawText(k, g->fmtMicro, kr, fg);
    x += kw;
  }
  return x;
}

std::vector<std::wstring> hotkeyTokens(UINT mods, UINT vk) {
  std::vector<std::wstring> out;
  if (mods & MOD_CONTROL) out.push_back(L"Ctrl");
  if (mods & MOD_ALT) out.push_back(L"Alt");
  if (mods & MOD_SHIFT) out.push_back(L"Shift");
  if (mods & MOD_WIN) out.push_back(L"Win");
  if (vk != 0) {
    std::wstring key = hotkeyToString(0, vk);
    if (!key.empty()) out.push_back(key);
  }
  return out;
}

void paintCloseDialog() {
  if (!g->closeDialogOpen) return;
  const D2D1_RECT_F& dlg = g->closeDialogRect;
  const float headerH = 52.0f;
  const float footerH = 58.0f;

  paintModalSurface(dlg, g->closeDialogCloseBtn, g->closeDialogHot == 3,
                    g->closeDialogDown == 3 && g->closeDialogHot == 3, footerH, 0.0f, headerH);

  // Clean card-style header matching the main page's panel headers.
  drawIcon(IconKind::TrayMinimize, dlg.left + 30.0f, dlg.top + headerH * 0.5f, 15.0f,
           g->theme.accent);
  drawText(L"关闭表格识别工具", g->fmtDialogTitle,
           D2D1::RectF(dlg.left + 46.0f, dlg.top, dlg.right - 48.0f, dlg.top + headerH),
           g->theme.textPrimary);

  drawText(L"关闭主窗口时，是否最小化到系统托盘在后台继续运行？", g->fmtBody,
           D2D1::RectF(dlg.left + 22.0f, dlg.top + headerH + 14.0f, dlg.right - 22.0f,
                       dlg.top + headerH + 36.0f),
           g->theme.textSecondary);

  // Inline hint card using the main page's crisp card-on-surface contrast.
  const D2D1_RECT_F hintCard = D2D1::RectF(dlg.left + 22.0f, dlg.top + headerH + 46.0f,
                                           dlg.right - 22.0f, dlg.top + headerH + 84.0f);
  fillRound(hintCard, kRadiusInfoBar, g->theme.modalCardFill);
  strokeRound(hintCard, kRadiusInfoBar, 1.0f, g->theme.cardStroke);
  const float hintMidY = (hintCard.top + hintCard.bottom) * 0.5f;
  if (isGlobalHotkeyActive()) {
    const std::wstring prefix = L"后台按";
    const float pw = textWidth(prefix, g->fmtCaption);
    drawText(prefix, g->fmtCaption,
             D2D1::RectF(hintCard.left + 12.0f, hintCard.top, hintCard.left + 14.0f + pw,
                         hintCard.bottom),
             g->theme.textTertiary);
    std::vector<std::wstring> tokens =
        hotkeyTokens(g->shortcuts[kScGlobalClipboard].mods, g->shortcuts[kScGlobalClipboard].vk);
    float endX = paintKeycapRow(tokens, hintCard.left + 18.0f + pw, hintMidY,
                                hintCard.right - 120.0f, false, false);
    drawText(L"随时识别剪贴板图片", g->fmtCaption,
             D2D1::RectF(endX + 8.0f, hintCard.top, hintCard.right - 10.0f, hintCard.bottom),
             g->theme.textTertiary);
  } else {
    setBrush(g->theme.textTertiary);
    g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(hintCard.left + 16.0f, hintMidY), 2.5f, 2.5f),
                       g->brush);
    drawText(L"最小化后可右键托盘图标随时唤起或识别剪贴板图片", g->fmtCaption,
             D2D1::RectF(hintCard.left + 26.0f, hintCard.top, hintCard.right - 12.0f,
                         hintCard.bottom),
             g->theme.textTertiary);
  }

  // Footer left hint + right action buttons (Exit gets calm rest / subtle danger hover).
  drawText(L"Esc 取消", g->fmtCaption,
           D2D1::RectF(dlg.left + 22.0f, dlg.bottom - footerH, g->closeDialogExitBtn.left - 12.0f,
                       dlg.bottom),
           g->theme.textTertiary);

  paintModalButton(g->closeDialogExitBtn, L"完全退出", false, g->closeDialogHot == 2,
                   g->closeDialogDown == 2 && g->closeDialogHot == 2, IconKind::PowerExit, true);
  paintModalButton(g->closeDialogMinBtn, L"最小化到托盘", true, g->closeDialogHot == 1,
                   g->closeDialogDown == 1 && g->closeDialogHot == 1, IconKind::TrayMinimize,
                   false);
}

void paintUpdateDialog() {
  if (!g->updateDialogOpen) return;
  const D2D1_RECT_F& dlg = g->updateDialogRect;
  const float headerH = 52.0f;
  const float footerH = 58.0f;

  paintModalSurface(dlg, g->updateDialogCloseBtn, g->updateDialogHot == kUpdHitClose,
                    g->updateDialogDown == kUpdHitClose && g->updateDialogHot == kUpdHitClose,
                    footerH, 0.0f, headerH);

  // Clean card-style header matching the main page's panel headers.
  D2D1_COLOR_F badgeFg = g->theme.accent;
  IconKind badgeIcon = IconKind::GitHubUpdate;
  const wchar_t* titleText = L"检查更新";
  switch (g->updatePhase) {
    case UpdateDialogPhase::Checking:
      titleText = L"正在检查更新";
      break;
    case UpdateDialogPhase::Available:
      titleText = L"发现新版本";
      break;
    case UpdateDialogPhase::Downloading:
      titleText = L"正在下载更新";
      break;
    case UpdateDialogPhase::Ready:
      badgeFg = g->theme.successAccent;
      badgeIcon = IconKind::Check;
      titleText = L"新版本已准备就绪";
      break;
    case UpdateDialogPhase::UpToDate:
      badgeFg = g->theme.successAccent;
      badgeIcon = IconKind::Check;
      titleText = L"当前已是最新版本";
      break;
    case UpdateDialogPhase::Error:
      badgeFg = g->theme.errorAccent;
      badgeIcon = IconKind::Info;
      titleText = L"更新遇到问题";
      break;
    default:
      break;
  }

  drawIcon(badgeIcon, dlg.left + 30.0f, dlg.top + headerH * 0.5f, 15.0f, badgeFg);
  drawText(titleText, g->fmtDialogTitle,
           D2D1::RectF(dlg.left + 46.0f, dlg.top, dlg.right - 48.0f, dlg.top + headerH),
           g->theme.textPrimary);

  // Version summary card using the main page's crisp card-on-surface contrast.
  const D2D1_RECT_F verCard = D2D1::RectF(dlg.left + 22.0f, dlg.top + headerH + 14.0f,
                                          dlg.right - 22.0f, dlg.top + headerH + 70.0f);
  fillRound(verCard, kRadiusInfoBar, g->theme.modalCardFill);
  strokeRound(verCard, kRadiusInfoBar, 1.0f, g->theme.cardStroke);

  const std::wstring targetVer =
      (g->updatePhase == UpdateDialogPhase::Ready && !g->stagedUpdateVersion.empty())
          ? g->stagedUpdateVersion
          : (!g->availableUpdate.version.empty() ? utf8ToWide(g->availableUpdate.version)
                                                 : g->stagedUpdateVersion);
  const bool showTargetVer =
      !targetVer.empty() && (g->updatePhase == UpdateDialogPhase::Available ||
                             g->updatePhase == UpdateDialogPhase::Downloading ||
                             g->updatePhase == UpdateDialogPhase::Ready);

  const std::wstring variantLabel =
      !g->availableUpdate.installedVariantLabel.empty()
          ? g->availableUpdate.installedVariantLabel
          : tr::variantDisplayName(tr::detectInstalledVariant(tr::exeDir()));

  auto formatBytesW = [](long long bytes) -> std::wstring {
    if (bytes <= 0) return L"";
    wchar_t buf[32];
    if (bytes >= 1000LL * 1000 * 1000) {
      swprintf_s(buf, L"%.2f GB", (double)bytes / 1e9);
    } else if (bytes >= 1000LL * 1000) {
      swprintf_s(buf, L"%.1f MB", (double)bytes / 1e6);
    } else if (bytes >= 1000LL) {
      swprintf_s(buf, L"%.1f KB", (double)bytes / 1e3);
    } else {
      swprintf_s(buf, L"%lld B", bytes);
    }
    return buf;
  };

  if (showTargetVer) {
    const float midX = (verCard.left + verCard.right) * 0.5f;
    drawText(L"当前版本 · " + variantLabel, g->fmtCaption,
             D2D1::RectF(verCard.left + 16.0f, verCard.top + 8.0f, midX - 20.0f,
                         verCard.top + 24.0f),
             g->theme.textTertiary);
    drawText(L"v" APP_VERSION_W, g->fmtBodyStrong,
             D2D1::RectF(verCard.left + 16.0f, verCard.top + 26.0f, midX - 20.0f,
                         verCard.top + 48.0f),
             g->theme.textPrimary);

    drawText(L"→", g->fmtDialogTitle,
             D2D1::RectF(midX - 18.0f, verCard.top + 14.0f, midX + 18.0f, verCard.bottom - 14.0f),
             g->theme.textTertiary);

    const float rightColL = midX + 24.0f;
    drawText(g->updatePhase == UpdateDialogPhase::Ready ? L"已就绪版本" : L"最新版本",
             g->fmtCaption,
             D2D1::RectF(rightColL, verCard.top + 8.0f, verCard.right - 16.0f, verCard.top + 24.0f),
             g->theme.textTertiary);

    const std::wstring newVerPill = formatVersionLabel(targetVer);
    const float pillW = std::min(verCard.right - 16.0f - rightColL,
                                 std::max(64.0f, textWidth(newVerPill, g->fmtBodyStrong) + 18.0f));
    const D2D1_RECT_F pill =
        D2D1::RectF(rightColL, verCard.top + 26.0f, rightColL + pillW, verCard.top + 48.0f);
    const D2D1_COLOR_F pillBg =
        (g->updatePhase == UpdateDialogPhase::Ready) ? g->theme.successBg : g->theme.accentSubtle;
    const D2D1_COLOR_F pillFg =
        (g->updatePhase == UpdateDialogPhase::Ready) ? g->theme.successAccent : g->theme.accent;
    fillRound(pill, 4.5f, pillBg);
    drawText(newVerPill, g->fmtBodyStrong,
             D2D1::RectF(pill.left + 9.0f, pill.top, pill.right - 6.0f, pill.bottom), pillFg);
  } else {
    drawText(L"当前版本  v" APP_VERSION_W L"  ·  " + variantLabel, g->fmtBodyStrong,
             D2D1::RectF(verCard.left + 16.0f, verCard.top + 10.0f, verCard.right - 16.0f,
                         verCard.top + 30.0f),
             g->theme.textPrimary);
    const wchar_t* sub = L"更新源：GitHub Releases";
    if (g->updatePhase == UpdateDialogPhase::Checking) {
      sub = L"正在连接 GitHub Releases 检查最新版本与模型配置…";
    } else if (g->updatePhase == UpdateDialogPhase::UpToDate) {
      sub = g->updateConfigUpdated ? L"已是最新主程序，模型配置已同步更新（重启后生效）"
                                   : L"当前运行的是最新正式版本，无需更新";
    } else if (g->updatePhase == UpdateDialogPhase::Error) {
      sub = L"本次检查或下载未能完成，可重试或前往 GitHub 手动下载";
    }
    drawText(sub, g->fmtCaption,
             D2D1::RectF(verCard.left + 16.0f, verCard.top + 31.0f, verCard.right - 16.0f,
                         verCard.bottom - 8.0f),
             g->theme.textSecondary);
  }

  // Body content area
  const float bodyL = dlg.left + 22.0f;
  const float bodyR = dlg.right - 22.0f;
  const float bodyT = verCard.bottom + 14.0f;
  const float bodyB = dlg.bottom - footerH - 34.0f;

  auto paintProgressTrack = [&](float yTop, bool isIndet, float pctVal, D2D1_COLOR_F fillCol) {
    const float barH = 6.0f;
    const float barW = std::max(1.0f, bodyR - bodyL);
    fillRound(D2D1::RectF(bodyL, yTop, bodyR, yTop + barH), 3.0f,
              g->dark ? rgba(255, 255, 255, 0.10f) : rgba(0, 0, 0, 0.08f));
    if (isIndet) {
      const float segW = barW * 0.30f;
      const float t = std::fmod(g->updateSpinPhase / 360.0f, 1.0f);
      const float x1 = bodyL + (barW + segW) * t - segW;
      const float cx1 = std::max(bodyL, x1);
      const float cx2 = std::min(bodyR, x1 + segW);
      if (cx2 > cx1 + 1.0f) {
        fillRound(D2D1::RectF(cx1, yTop, cx2, yTop + barH), 3.0f, fillCol);
      }
    } else {
      const float fillW = barW * std::clamp(pctVal / 100.0f, 0.0f, 1.0f);
      if (fillW > 0.5f) {
        const float clampedW = std::min(barW, std::max(fillW, barH));
        fillRound(D2D1::RectF(bodyL, yTop, bodyL + clampedW, yTop + barH), 3.0f, fillCol);
      }
    }
  };

  if (g->updatePhase == UpdateDialogPhase::Checking) {
    drawText(L"正在获取版本清单…", g->fmtBody,
             D2D1::RectF(bodyL, bodyT, bodyR, bodyT + 20.0f), g->theme.textSecondary);
    paintProgressTrack(bodyT + 30.0f, true, 0.0f, g->theme.accent);
  } else if (g->updatePhase == UpdateDialogPhase::Available) {
    std::wstring summary;
    if (g->availableUpdate.hasDiff) {
      const std::wstring diffSz = formatBytesW(g->availableUpdate.selectedDiff.size);
      summary = L"将使用差分增量更新" + (diffSz.empty() ? L"" : (L"（约 " + diffSz + L"）")) +
                L"，仅下载变更内容并保留当前「" + variantLabel + L"」组件。";
    } else {
      const std::wstring fullSz = formatBytesW(g->availableUpdate.fullTotalSize);
      summary = L"将更新为对应版本「" + variantLabel + L"」" +
                (fullSz.empty() ? L"" : (L"（完整包约 " + fullSz + L"）")) +
                L"，通过多节点加速下载并自动校验 SHA-256（支持断点续传）。";
    }
    const std::wstring notes = g->availableUpdate.notes.empty()
                                   ? summary
                                   : (summary + L"\n" + utf8ToWide(g->availableUpdate.notes));
    drawText(notes, g->fmtCellWrap, D2D1::RectF(bodyL, bodyT, bodyR, bodyB),
             g->theme.textSecondary);
  } else if (g->updatePhase == UpdateDialogPhase::Downloading) {
    const bool cancelling = g->updateCancel.load();
    const bool isIndet = cancelling || g->updateProgressPct < 0;
    const std::wstring stageText =
        cancelling
            ? L"正在取消下载…"
            : (g->updateProgressStage.empty() ? L"正在下载更新包…" : g->updateProgressStage);
    const std::wstring pctText =
        cancelling ? L"请稍候…"
                   : (isIndet ? L"处理中…" : (std::to_wstring(g->updateProgressPct) + L"%"));
    const float pctW = textWidth(pctText, g->fmtBodyStrong) + 4.0f;
    drawText(stageText, g->fmtBody,
             D2D1::RectF(bodyL, bodyT, std::max(bodyL, bodyR - pctW - 8.0f), bodyT + 20.0f),
             g->theme.textPrimary);
    drawText(pctText, g->fmtBodyStrong,
             D2D1::RectF(bodyR - pctW, bodyT, bodyR, bodyT + 20.0f),
             cancelling ? g->theme.warnAccent
                        : (isIndet ? g->theme.textSecondary : g->theme.accent));
    paintProgressTrack(bodyT + 28.0f, isIndet, g->animUpdateProgressPct,
                       cancelling ? g->theme.warnAccent : g->theme.accent);
    drawText(L"点击「后台下载」可收起窗口继续使用，标题栏图标会同步显示进度。", g->fmtCaption,
             D2D1::RectF(bodyL, bodyT + 44.0f, bodyR, bodyT + 66.0f), g->theme.textTertiary);
  } else if (g->updatePhase == UpdateDialogPhase::Ready) {
    const D2D1_RECT_F readyBox = D2D1::RectF(bodyL, bodyT, bodyR, bodyB);
    fillRound(readyBox, kRadiusCtrl, g->theme.successBg);
    strokeRound(readyBox, kRadiusCtrl, 1.0f, g->theme.successAccent);
    drawText(L"更新包已下载并通过 SHA-256 完整性校验。点击「立即重启并更新」将自动替换程序文件并重新启动，也可选择稍后退出时更新。",
             g->fmtCellWrap,
             D2D1::RectF(readyBox.left + 12.0f, readyBox.top + 6.0f, readyBox.right - 12.0f,
                         readyBox.bottom - 6.0f),
             g->theme.textPrimary);
  } else if (g->updatePhase == UpdateDialogPhase::UpToDate) {
    drawText(L"软件与内置配置均为最新状态。你可以在「设置 → 常规」中调整启动自动检查选项。",
             g->fmtCellWrap, D2D1::RectF(bodyL, bodyT, bodyR, bodyB), g->theme.textSecondary);
  } else if (g->updatePhase == UpdateDialogPhase::Error) {
    const D2D1_RECT_F errBox = D2D1::RectF(bodyL, bodyT, bodyR, bodyB);
    fillRound(errBox, kRadiusCtrl, g->theme.errorBg);
    strokeRound(errBox, kRadiusCtrl, 1.0f, g->theme.errorAccent);
    const std::wstring errMsg =
        g->updateErrorMessage.empty() ? L"网络连接异常，请稍后重试。" : g->updateErrorMessage;
    drawText(errMsg, g->fmtCellWrap,
             D2D1::RectF(errBox.left + 12.0f, errBox.top + 6.0f, errBox.right - 12.0f,
                         errBox.bottom - 6.0f),
             g->theme.errorAccent);
  }

  // Optional GitHub release notes link
  if (g->updateDialogLinkRect.right > g->updateDialogLinkRect.left) {
    const bool linkHot = (g->updateDialogHot == kUpdHitLink);
    const wchar_t* linkText = (g->updatePhase == UpdateDialogPhase::Error)
                                  ? L"前往 GitHub Releases 手动下载 →"
                                  : L"查看 GitHub 发布说明 →";
    const D2D1_COLOR_F linkCol = linkHot ? g->theme.accentHover : g->theme.accent;
    drawText(linkText, g->fmtCaption, g->updateDialogLinkRect, linkCol);
    if (linkHot) {
      const float lw = std::min(g->updateDialogLinkRect.right - g->updateDialogLinkRect.left,
                                textWidth(linkText, g->fmtCaption));
      setBrush(linkCol);
      g->dc->DrawLine(
          D2D1::Point2F(g->updateDialogLinkRect.left, g->updateDialogLinkRect.bottom - 3.0f),
          D2D1::Point2F(g->updateDialogLinkRect.left + lw, g->updateDialogLinkRect.bottom - 3.0f),
          g->brush, 1.0f);
    }
  }

  // Footer hint & action buttons
  const wchar_t* footerHint = L"Esc 关闭";
  const wchar_t* priLabel = L"知道了";
  const wchar_t* secLabel = nullptr;
  IconKind priIcon = IconKind::None;
  bool secDanger = false;
  switch (g->updatePhase) {
    case UpdateDialogPhase::Checking:
      footerHint = L"Esc 后台继续";
      priLabel = L"后台检查";
      break;
    case UpdateDialogPhase::Available:
      footerHint = L"Esc 稍后 · Enter 下载";
      priLabel = L"立即下载更新";
      secLabel = L"稍后再说";
      priIcon = IconKind::GitHubUpdate;
      break;
    case UpdateDialogPhase::Downloading:
      footerHint = L"支持断点续传";
      priLabel = L"后台下载";
      secLabel = L"取消下载";
      secDanger = true;
      break;
    case UpdateDialogPhase::Ready:
      footerHint = L"Esc 稍后 · Enter 重启";
      priLabel = L"立即重启并更新";
      secLabel = L"退出时更新";
      priIcon = IconKind::GitHubUpdate;
      break;
    case UpdateDialogPhase::UpToDate:
      footerHint = L"Esc 关闭";
      priLabel = L"知道了";
      break;
    case UpdateDialogPhase::Error:
      footerHint = L"Esc 关闭";
      priLabel = L"重试";
      secLabel = L"关闭";
      priIcon = IconKind::Reset;
      break;
    default:
      break;
  }

  const float hintRight = (secLabel != nullptr) ? g->updateDialogSecondaryBtn.left - 12.0f
                                                : g->updateDialogPrimaryBtn.left - 12.0f;
  drawText(footerHint, g->fmtCaption,
           D2D1::RectF(dlg.left + 22.0f, dlg.bottom - footerH, hintRight, dlg.bottom),
           g->theme.textTertiary);

  if (secLabel != nullptr) {
    paintModalButton(g->updateDialogSecondaryBtn, secLabel, false,
                     g->updateDialogHot == kUpdHitSecondary,
                     g->updateDialogDown == kUpdHitSecondary &&
                         g->updateDialogHot == kUpdHitSecondary,
                     IconKind::None, secDanger);
  }
  paintModalButton(g->updateDialogPrimaryBtn, priLabel, true,
                   g->updateDialogHot == kUpdHitPrimary,
                   g->updateDialogDown == kUpdHitPrimary && g->updateDialogHot == kUpdHitPrimary,
                   priIcon, false);
}

void paintResultPopup() {
  if (!g->resultPopupOpen) return;
  const D2D1_RECT_F& d = g->popupRect;

  // Opaque fallback surface when DWM Mica / Acrylic is unavailable (e.g. Windows 10).
  if (!g->popupMicaActive) {
    setBrush(g->theme.windowFallback);
    g->dc->FillRectangle(d, g->brush);
    setBrush(g->theme.flyoutStroke);
    g->dc->DrawRectangle(D2D1::RectF(d.left + 0.5f, d.top + 0.5f, d.right - 0.5f, d.bottom - 0.5f),
                         g->brush, 1.0f);
  }

  // --- Title bar (mirrors main window's paintTitleBar motif) ---
  const float titleH = 40.0f;
  const float titleMidY = d.top + titleH * 0.5f;
  paintAppIconBadge(D2D1::RectF(d.left + 14.0f, titleMidY - 11.0f, d.left + 36.0f,
                                titleMidY + 11.0f));

  const std::wstring appTitle = L"表格识别工具";
  const D2D1_COLOR_F titleCol = g->popupActive ? g->theme.textPrimary : g->theme.textTertiary;
  const float titleL = d.left + 44.0f;
  const float titleW = textWidth(appTitle, g->fmtTitle);
  drawText(appTitle, g->fmtTitle, D2D1::RectF(titleL, d.top, titleL + titleW + 4.0f, d.top + titleH),
           titleCol);

  const std::wstring tagStr = L"快捷导出";
  const float tagW = std::max(58.0f, textWidth(tagStr, g->fmtMicro) + 18.0f);
  const float tagL = titleL + titleW + 10.0f;
  if (tagL + tagW < g->popupCloseBtn.left - 10.0f) {
    const D2D1_RECT_F tagPill =
        D2D1::RectF(tagL, titleMidY - 10.0f, tagL + tagW, titleMidY + 10.0f);
    fillRound(tagPill, 10.0f, g->theme.cardFill);
    strokeRound(tagPill, 10.0f, 1.0f, g->theme.cardStroke);
    drawText(tagStr, g->fmtMicro, tagPill, g->theme.textSecondary);
  }

  // Flush top-right caption close button matching the main window's capClose.
  {
    const D2D1_RECT_F& cb = g->popupCloseBtn;
    const bool closeHot = (g->popupHot == kExpHitClose);
    const bool closeDown = closeHot && (g->popupDown == kExpHitClose);
    if (closeHot) {
      setBrush(closeDown ? adjustLuminance(g->theme.closeHover, 0.88f) : g->theme.closeHover);
      g->dc->FillRectangle(cb, g->brush);
    }
    const D2D1_COLOR_F glyphCol = closeHot ? rgba(255, 255, 255) : titleCol;
    setBrush(glyphCol);
    const float cx = (cb.left + cb.right) * 0.5f;
    const float cy = (cb.top + cb.bottom) * 0.5f;
    g->dc->DrawLine(D2D1::Point2F(cx - 4.8f, cy - 4.8f), D2D1::Point2F(cx + 4.8f, cy + 4.8f),
                    g->brush, 1.15f, g->roundStroke);
    g->dc->DrawLine(D2D1::Point2F(cx + 4.8f, cy - 4.8f), D2D1::Point2F(cx - 4.8f, cy + 4.8f),
                    g->brush, 1.15f, g->roundStroke);
  }

  // --- Success InfoBar (matches main window's paintInfoBar) ---
  {
    const D2D1_RECT_F& r = g->popupInfoBarRect;
    fillRound(r, kRadiusInfoBar, g->theme.successBg);
    strokeRound(r, kRadiusInfoBar, 1.0f, g->theme.cardStroke);

    const float cy = (r.top + r.bottom) * 0.5f;
    const float cx = r.left + 18.0f;
    setBrush(g->theme.successAccent);
    g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 8.5f, 8.5f), g->brush);
    const D2D1_COLOR_F checkCol = g->dark ? rgba(20, 20, 20) : rgba(255, 255, 255);
    drawText(L"✓", g->fmtMicro, D2D1::RectF(cx - 8.0f, cy - 8.0f, cx + 8.0f, cy + 8.0f), checkCol);

    const std::wstring summary = L"识别完成，共提取 " + std::to_wstring(g->grid.size()) +
                                 L" 行 × " + std::to_wstring(g->colWidths.size()) + L" 列。";
    drawText(summary, g->fmtBody,
             D2D1::RectF(r.left + 34.0f, r.top, r.right - 12.0f, r.bottom), g->theme.textPrimary);
  }

  // --- Main Fluent Card hosting the 3 export options ---
  const D2D1_RECT_F& card = g->popupCardRect;
  fillRound(card, kRadiusCard, g->theme.cardFill);
  strokeRound(card, kRadiusCard, 1.0f, g->theme.cardStroke);

  drawText(L"选择导出方式", g->fmtSection,
           D2D1::RectF(card.left + 14.0f, card.top + 8.0f, card.left + 150.0f, card.top + 32.0f),
           g->theme.textPrimary);
  const std::wstring quickHint = L"点击或按 1-3 快速导出";
  const float quickHintW = textWidth(quickHint, g->fmtCaption);
  drawText(quickHint, g->fmtCaption,
           D2D1::RectF(card.right - 14.0f - quickHintW, card.top + 8.0f, card.right - 14.0f,
                       card.top + 32.0f),
           g->theme.textTertiary);
  setBrush(g->theme.divider);
  g->dc->DrawLine(D2D1::Point2F(card.left + 14.0f, card.top + 35.0f),
                  D2D1::Point2F(card.right - 14.0f, card.top + 35.0f), g->brush, 1.0f);

  for (int i = 0; i < kExportOptionCount; ++i) {
    const D2D1_RECT_F& r = g->popupOptionRects[i];
    const ExportOptionMeta& opt = kExportOptions[i];
    const bool hot = (g->popupHot == kExpHitOptionBase + i);
    const bool down = hot && (g->popupDown == kExpHitOptionBase + i);
    const bool selected = (g->popupSelected == i);

    const D2D1_COLOR_F fill =
        down ? g->theme.ctrlPressed
             : (hot ? g->theme.ctrlHover
                    : (selected ? g->theme.ctrlFill : g->theme.cardFillSecondary));
    fillRound(r, kRadiusCtrl, fill);
    strokeRound(r, kRadiusCtrl, 1.0f, g->theme.ctrlStroke);
    if (!down) {
      setBrush(g->theme.ctrlStrokeBottom);
      g->dc->DrawLine(D2D1::Point2F(r.left + 5.0f, r.bottom - 0.5f),
                      D2D1::Point2F(r.right - 5.0f, r.bottom - 0.5f), g->brush, 1.0f);
    }

    // Left Fluent accent indicator pill (matches paintComboPopup selected item motif).
    if (selected) {
      fillRound(D2D1::RectF(r.left + 3.0f, r.top + 12.0f, r.left + 6.0f, r.bottom - 12.0f), 1.5f,
                g->theme.accent);
    }

    // Clean inline icon matching the main page's sidebar action controls.
    const float midY = (r.top + r.bottom) * 0.5f;
    drawIcon(opt.icon, r.left + 24.0f, midY, 15.0f,
             (selected || hot) ? g->theme.accent : g->theme.textSecondary);

    // Right keycap badge ("1", "2", "3").
    const float keyCapW = 24.0f;
    const float keyX = r.right - 12.0f - keyCapW;
    paintKeycapRow({opt.shortcutKey}, keyX, midY, r.right - 8.0f, selected, false);

    // Two-line label & description.
    const float textL = r.left + 44.0f;
    const float textR = keyX - 10.0f;
    drawText(opt.title, selected ? g->fmtBodyStrong : g->fmtBody,
             D2D1::RectF(textL, r.top + 7.0f, textR, midY + 1.0f), g->theme.textPrimary);
    drawText(opt.subtitle, g->fmtCaption,
             D2D1::RectF(textL, midY + 1.0f, textR, r.bottom - 7.0f), g->theme.textSecondary);
  }

  // --- Bottom action strip directly on Mica (mirrors main window's sidebar action controls) ---
  drawText(L"↑↓ 切换 · Esc 关闭", g->fmtCaption,
           D2D1::RectF(d.left + 16.0f, g->popupViewBtn.top, g->popupViewBtn.left - 10.0f,
                       g->popupViewBtn.bottom),
           g->theme.textTertiary);
  paintModalButton(g->popupViewBtn, L"查看结果", false, g->popupHot == kExpHitViewResult,
                   g->popupDown == kExpHitViewResult && g->popupHot == kExpHitViewResult,
                   IconKind::Eye);
  paintModalButton(g->popupConfirmBtn, L"确认导出", true, g->popupHot == kExpHitConfirm,
                   g->popupDown == kExpHitConfirm && g->popupHot == kExpHitConfirm,
                   IconKind::Check);
}

void paintSettings() {
  if (!g->settingsOpen) return;
  const D2D1_RECT_F& d = g->settingsRect;
  const float L = d.left, T = d.top, R = d.right;
  const float navR = g->settingsNavRight;
  const float footerTop = g->settingsFooterTop;
  const float contentL = navR + 24.0f;
  const float contentR = R - 24.0f;

  paintModalSurface(d, g->settingsCloseBtn, g->settingsHot == kSetHitClose,
                    g->settingsDown == kSetHitClose && g->settingsHot == kSetHitClose, 60.0f,
                    navR - L);

  // Left navigation header & items (WinUI 3 NavigationView style).
  drawText(L"设置", g->fmtDialogTitle, D2D1::RectF(L + 22.0f, T + 16.0f, navR - 12.0f, T + 44.0f),
           g->theme.textPrimary);

  struct NavItemMeta {
    const wchar_t* label;
    IconKind icon;
  };
  constexpr NavItemMeta kNavItems[kSettingsTabCount] = {
      {L"识别与导出", IconKind::Spreadsheet},
      {L"图像增强", IconKind::Sliders},
      {L"PDF 文档", IconKind::Document},
      {L"快捷键", IconKind::Keyboard},
      {L"常规", IconKind::Settings},
  };
  for (int i = 0; i < kSettingsTabCount; ++i) {
    const D2D1_RECT_F& nr = g->settingsTabRects[i];
    const bool active = (g->settingsTab == i);
    const bool hot = (g->settingsHot == kSetHitTabBase + i);
    const bool down = hot && (g->settingsDown == kSetHitTabBase + i);
    if (active || hot) {
      D2D1_COLOR_F bg = active ? (down ? g->theme.ctrlPressed : g->theme.ctrlFill)
                               : (down ? g->theme.subtlePressed : g->theme.subtleHover);
      fillRound(nr, kRadiusCtrl, bg);
      if (active) strokeRound(nr, kRadiusCtrl, 1.0f, g->theme.cardStroke);
    }
    if (active) {
      const float midY = (nr.top + nr.bottom) * 0.5f;
      fillRound(D2D1::RectF(nr.left + 2.0f, midY - 8.5f, nr.left + 5.0f, midY + 8.5f), 1.5f,
                g->theme.accent);
    }
    const D2D1_COLOR_F fg = active ? g->theme.textPrimary
                                   : (hot ? g->theme.textPrimary : g->theme.textSecondary);
    drawIcon(kNavItems[i].icon, nr.left + 20.0f, (nr.top + nr.bottom) * 0.5f, 14.5f,
             active ? g->theme.accent : fg);
    drawText(kNavItems[i].label, active ? g->fmtBodyStrong : g->fmtBody,
             D2D1::RectF(nr.left + 36.0f, nr.top, nr.right - 8.0f, nr.bottom), fg);
  }

  // Reusable SettingsCard toggle row matching the main page's card & toggle geometry.
  auto paintToggleCard = [&](const D2D1_RECT_F& r, int hitId, const wchar_t* title,
                             const wchar_t* subtitle, bool value) {
    const bool hot = (g->settingsHot == hitId);
    const bool down = hot && (g->settingsDown == hitId);
    fillRound(r, kRadiusInfoBar,
              down ? g->theme.ctrlPressed
                   : (hot ? g->theme.ctrlHover : g->theme.modalCardFill));
    strokeRound(r, kRadiusInfoBar, 1.0f, g->theme.cardStroke);

    const float swW = kToggleSwitchW;
    const float swH = kToggleSwitchH;
    const float swR = r.right - 14.0f;
    const float swL = swR - swW;
    const float swMidY = (r.top + r.bottom) * 0.5f;
    const D2D1_RECT_F swTrack =
        D2D1::RectF(swL, swMidY - swH * 0.5f, swR, swMidY + swH * 0.5f);

    drawText(title, g->fmtBodyStrong,
             D2D1::RectF(r.left + 14.0f, r.top + 8.0f, swL - 16.0f, r.top + 28.0f),
             g->theme.textPrimary);
    drawText(subtitle, g->fmtCaption,
             D2D1::RectF(r.left + 14.0f, r.top + 29.0f, swL - 16.0f, r.bottom - 6.0f),
             g->theme.textTertiary);

    if (value) {
      fillRound(swTrack, swH * 0.5f,
                down ? g->theme.accentPressed : (hot ? g->theme.accentHover : g->theme.accent));
      setBrush(g->theme.textOnAccent);
      g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(swR - 9.0f, swMidY), 5.5f, 5.5f), g->brush);
    } else {
      fillRound(swTrack, swH * 0.5f,
                down ? g->theme.ctrlPressed : (hot ? g->theme.ctrlHover : g->theme.ctrlFill));
      strokeRound(swTrack, swH * 0.5f, 1.0f, g->theme.ctrlStroke);
      setBrush(hot ? g->theme.textPrimary : g->theme.textSecondary);
      g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(swL + 9.0f, swMidY), 5.5f, 5.5f), g->brush);
    }
  };

  // Reusable SettingsCard with 3-way segmented control matching the main page's chip motif.
  auto paintSegmentedCard = [&](const D2D1_RECT_F& card, const D2D1_RECT_F segs[3], int hitBase,
                                const wchar_t* title, const wchar_t* subtitle,
                                const wchar_t* labels[3], int selectedIdx) {
    fillRound(card, kRadiusInfoBar, g->theme.modalCardFill);
    strokeRound(card, kRadiusInfoBar, 1.0f, g->theme.cardStroke);

    const float trackL = segs[0].left - 3.0f;
    const float trackR = segs[2].right + 3.0f;
    const D2D1_RECT_F track =
        D2D1::RectF(trackL, segs[0].top - 2.0f, trackR, segs[0].bottom + 2.0f);

    drawText(title, g->fmtBodyStrong,
             D2D1::RectF(card.left + 14.0f, card.top + 10.0f, trackL - 12.0f, card.top + 30.0f),
             g->theme.textPrimary);
    drawText(subtitle, g->fmtCaption,
             D2D1::RectF(card.left + 14.0f, card.top + 32.0f, trackL - 12.0f, card.bottom - 8.0f),
             g->theme.textTertiary);

    fillRound(track, kRadiusCtrl, g->theme.segTrackFill);
    strokeRound(track, kRadiusCtrl, 1.0f, g->theme.cardStroke);

    for (int k = 0; k < 3; ++k) {
      const bool sel = (selectedIdx == k);
      const bool hot = (g->settingsHot == hitBase + k);
      const bool down = hot && (g->settingsDown == hitBase + k);
      if (sel) {
        D2D1_COLOR_F bg = down ? g->theme.accentPressed : g->theme.accentSubtle;
        fillRound(segs[k], kRadiusCtrl - 1.5f, bg);
        strokeRound(segs[k], kRadiusCtrl - 1.5f, 1.0f,
                    down ? g->theme.accentPressed : g->theme.accent);
        drawText(labels[k], g->fmtCaptionWrapCenter, segs[k],
                 down ? g->theme.textOnAccent : g->theme.accent);
      } else {
        if (hot) {
          fillRound(segs[k], kRadiusCtrl - 1.5f,
                    down ? g->theme.subtlePressed : g->theme.subtleHover);
        }
        drawText(labels[k], g->fmtCaptionWrapCenter, segs[k],
                 hot ? g->theme.textPrimary : g->theme.textSecondary);
      }
    }
  };

  if (g->settingsTab == kSettingsTabRecognition) {
    drawText(L"识别与导出", g->fmtDialogTitle,
             D2D1::RectF(contentL, T + 14.0f, R - 48.0f, T + 42.0f), g->theme.textPrimary);
    drawText(L"配置识别流程与 XLSX 导出格式；图像增强可在左侧栏一键按项开关。",
             g->fmtCaption, D2D1::RectF(contentL, T + 44.0f, contentR, T + 62.0f),
             g->theme.textTertiary);

    drawText(L"识别选项", g->fmtSection,
             D2D1::RectF(contentL, T + 72.0f, contentR, T + 92.0f), g->theme.textPrimary);
    paintToggleCard(g->settingsAutoCopyRect, kSetHitAutoCopyTsv, L"窗口内识别后自动复制 (TSV)",
                    L"在主窗口点开始识别、或导入文件后自动识别时，完成后把表格复制到剪贴板",
                    g->autoCopyTsv);
    paintToggleCard(g->settingsAutoCopyBackgroundRect, kSetHitAutoCopyTsvBackground,
                    L"后台识别后自动复制 (TSV)",
                    L"全局快捷键或托盘发起识别时，完成后自动复制并弹出托盘通知；关闭则弹出导出窗口",
                    g->autoCopyTsvBackground);
    paintToggleCard(g->settingsAutoRecognizeRect, kSetHitAutoRecognize, L"导入文件后自动识别",
                    L"粘贴截图、拖入或打开图片或 PDF 后立即开始识别，无需再点开始识别",
                    g->autoRecognize);

    drawText(L"XLSX 导出", g->fmtSection,
             D2D1::RectF(contentL, T + 294.0f, contentR, T + 314.0f), g->theme.textPrimary);
    paintToggleCard(g->settingsXlsxSmartRect, kSetHitXlsxSmartTypes, L"智能识别数值类型",
                    L"数字、百分比和金额按数值写入，保留前导零编号与长数字为文本",
                    g->xlsxSmartTypes);
    paintToggleCard(g->settingsXlsxStyleRect, kSetHitXlsxVisualStyle, L"启用表格视觉样式",
                    L"导出时自动添加细边框、浅灰加粗表头行与对齐换行", g->xlsxVisualStyle);
  } else if (g->settingsTab == kSettingsTabEnhance) {
    drawText(L"图像增强", g->fmtDialogTitle,
             D2D1::RectF(contentL, T + 14.0f, R - 48.0f, T + 42.0f), g->theme.textPrimary);
    drawText(L"可在主界面选择自动识别或预设模式；切换下方任一单项将自动进入自定义模式（腾讯云模式不适用）。",
             g->fmtCaption, D2D1::RectF(contentL, T + 44.0f, contentR, T + 62.0f),
             g->theme.textTertiary);

    drawText(L"图像预处理", g->fmtSection,
             D2D1::RectF(contentL, T + 70.0f, contentR, T + 88.0f), g->theme.textPrimary);
    paintToggleCard(g->settingsEnhanceCropRect, kSetHitEnhanceCrop, L"纯色留白裁剪",
                    L"自动裁掉四周占比 ≥ 8% 的纯色留白或壁纸，保留更高表格有效分辨率",
                    g->enhance.cropMargins);
    paintToggleCard(g->settingsEnhanceInvertRect, kSetHitEnhanceInvert, L"深色模式反色",
                    L"检测深色背景与浅色文字并反色为浅色底，适配本地 OCR 与表格模型",
                    g->enhance.invertDarkMode);
    paintToggleCard(g->settingsEnhanceDeskewRect, kSetHitEnhanceDeskew, L"轻微倾斜校正",
                    L"基于霍夫直线检测 0.6°~15° 拍摄或截图倾斜并自动旋转拉正",
                    g->enhance.deskew);
    paintToggleCard(g->settingsEnhanceWatermarkRect, kSetHitEnhanceWatermark, L"水印去除",
                    L"识别前擦除覆盖在表格上的大面积半透明水印（如页脚页码），避免水印被读成单元格文字",
                    g->enhance.removeWatermark);

    drawText(L"识别与网格增强", g->fmtSection,
             D2D1::RectF(contentL, T + 348.0f, contentR, T + 366.0f), g->theme.textPrimary);
    paintToggleCard(g->settingsEnhanceRefineRect, kSetHitEnhanceRefine, L"低置信度二次识别",
                    L"对置信度 < 0.85 的文本区域扩边、锐化并放大重识别（每图最多 24 处）",
                    g->enhance.refineLowConf);
    paintToggleCard(g->settingsEnhanceColorRulesRect, kSetHitEnhanceColorRules, L"彩色表格线检测",
                    L"额外检测浅蓝、浅绿等低对比度彩色边框，改善跨线拆分与网格重建",
                    g->enhance.colorRules);
  } else if (g->settingsTab == kSettingsTabPdf) {
    drawText(L"PDF 文档", g->fmtDialogTitle,
             D2D1::RectF(contentL, T + 14.0f, R - 48.0f, T + 42.0f), g->theme.textPrimary);
    drawText(L"配置 PDF 文本提取、跨页合并与渲染分辨率；页码范围与常用开关也可在 PDF 预览栏直接调整。",
             g->fmtCaption, D2D1::RectF(contentL, T + 44.0f, contentR, T + 62.0f),
             g->theme.textTertiary);

    drawText(L"提取与合并", g->fmtSection,
             D2D1::RectF(contentL, T + 72.0f, contentR, T + 92.0f), g->theme.textPrimary);
    paintToggleCard(g->settingsPdfTextLayerRect, kSetHitPdfTextLayer, L"优先使用电子 PDF 文本层",
                    L"电子版 PDF 直接提取原生文本层（还原全角符号与换行）；关闭则强制渲染后 OCR",
                    g->pdfOpts.textLayer);
    paintToggleCard(g->settingsPdfMergeRect, kSetHitPdfMergePages, L"自动跨页合并续表",
                    L"识别多页 PDF 时自动拼接连续页面上的同结构表格并去除重复表头",
                    g->pdfOpts.mergePages);
    paintToggleCard(g->settingsPdfStripNoiseRect, kSetHitPdfStripNoise, L"合并时过滤页眉页脚噪点",
                    L"跨页合并时自动过滤页码、打印时间戳等非表格页眉页脚行",
                    g->pdfOpts.stripPageNoise);

    drawText(L"渲染质量", g->fmtSection,
             D2D1::RectF(contentL, T + 294.0f, contentR, T + 314.0f), g->theme.textPrimary);
    const wchar_t* dpiLabels[3] = {L"150 DPI", L"200 DPI", L"300 DPI"};
    paintSegmentedCard(g->settingsPdfDpiCardRect, g->settingsPdfDpiSegRects, kSetHitPdfDpiBase,
                       L"扫描件渲染分辨率",
                       L"影响扫描版或强制 OCR 时的识别清晰度与耗时；200 DPI 适合常规 A4 账单",
                       dpiLabels, pdfDpiToSegIndex(g->pdfOpts.dpi));
  } else if (g->settingsTab == kSettingsTabShortcuts) {
    drawText(L"快捷键", g->fmtDialogTitle,
             D2D1::RectF(contentL, T + 14.0f, R - 48.0f, T + 42.0f), g->theme.textPrimary);
    drawText(L"点击输入框录制组合键；留空即关闭，设置不冲突的组合键即生效。", g->fmtCaption,
             D2D1::RectF(contentL, T + 44.0f, contentR, T + 62.0f), g->theme.textTertiary);

    auto paintShortcutRow = [&](int idx) {
      const D2D1_RECT_F& fld = g->settingsFieldRects[idx];
      const D2D1_RECT_F& clr = g->settingsClearRects[idx];
      const ShortcutBinding& sc = g->shortcuts[idx];
      const bool capturing = (g->capturingSlot == idx);
      const bool fieldHot = (g->settingsHot == kSetHitFieldBase + idx);
      const bool clearHot = (g->settingsHot == kSetHitClearBase + idx);
      const bool clearDown = clearHot && (g->settingsDown == kSetHitClearBase + idx);
      const bool globalConflict =
          (idx == kScGlobalClipboard && !sc.empty() && !g->hotkeyRegistered);

      drawText(kShortcutMeta[idx].label, g->fmtBody,
               D2D1::RectF(contentL, fld.top, fld.left - 12.0f, fld.bottom),
               g->theme.textPrimary);

      D2D1_COLOR_F fill =
          capturing ? g->theme.accentSubtle
                    : (sc.empty() ? (fieldHot ? g->theme.ctrlHover : g->theme.ctrlDisabled)
                                  : ((fieldHot || clearHot) ? g->theme.ctrlHover
                                                            : g->theme.ctrlFill));
      D2D1_COLOR_F stroke = capturing
                                ? g->theme.accent
                                : (globalConflict ? g->theme.warnAccent : g->theme.ctrlStroke);
      fillRound(fld, kRadiusCtrl, fill);
      strokeRound(fld, kRadiusCtrl, capturing ? 1.6f : 1.0f, stroke);
      if (!capturing && !sc.empty()) {
        setBrush(g->theme.ctrlStrokeBottom);
        g->dc->DrawLine(D2D1::Point2F(fld.left + 5.0f, fld.bottom - 0.5f),
                        D2D1::Point2F(fld.right - 5.0f, fld.bottom - 0.5f), g->brush, 1.0f);
      }

      const float fldMidY = (fld.top + fld.bottom) * 0.5f;
      if (capturing) {
        std::vector<std::wstring> held = hotkeyTokens(g->capturingMods, 0);
        if (!held.empty()) {
          float endX =
              paintKeycapRow(held, fld.left + 10.0f, fldMidY, fld.right - 84.0f, true, false);
          drawText(L"+ 按主键…", g->fmtCaption,
                   D2D1::RectF(endX + 6.0f, fld.top, fld.right - 10.0f, fld.bottom),
                   g->theme.accent);
        } else {
          drawText(kShortcutMeta[idx].isGlobal ? L"请按下组合键（如 Ctrl + Shift + V）…"
                                               : L"请按下快捷键（Backspace 清空）…",
                   g->fmtCaption,
                   D2D1::RectF(fld.left + 12.0f, fld.top, fld.right - 12.0f, fld.bottom),
                   g->theme.accent);
        }
      } else if (sc.empty()) {
        drawText(L"未设置（已关闭）", g->fmtCaption,
                 D2D1::RectF(fld.left + 12.0f, fld.top, fld.right - 72.0f, fld.bottom),
                 g->theme.textTertiary);
        if (fieldHot) {
          drawText(L"点击录制", g->fmtCaption,
                   D2D1::RectF(fld.right - 64.0f, fld.top, fld.right - 10.0f, fld.bottom),
                   g->theme.accent);
        }
      } else {
        std::vector<std::wstring> tokens = hotkeyTokens(sc.mods, sc.vk);
        float endX = paintKeycapRow(tokens, fld.left + 10.0f, fldMidY, clr.left - 8.0f, false,
                                    globalConflict);
        if (fieldHot && clr.left - endX > 64.0f) {
          drawText(L"点击修改", g->fmtCaption,
                   D2D1::RectF(clr.left - 62.0f, fld.top, clr.left - 6.0f, fld.bottom),
                   g->theme.accent);
        }
        if (clearHot) {
          fillRound(clr, 4.0f, clearDown ? g->theme.ctrlPressed : g->theme.ctrlFill);
        }
        float cx = (clr.left + clr.right) * 0.5f;
        float cy = (clr.top + clr.bottom) * 0.5f;
        float s = 4.0f;
        setBrush(clearHot ? g->theme.textPrimary : g->theme.textTertiary);
        g->dc->DrawLine(D2D1::Point2F(cx - s, cy - s), D2D1::Point2F(cx + s, cy + s), g->brush,
                        1.3f, g->roundStroke);
        g->dc->DrawLine(D2D1::Point2F(cx + s, cy - s), D2D1::Point2F(cx - s, cy + s), g->brush,
                        1.3f, g->roundStroke);
      }
    };

    drawText(L"全局快捷键", g->fmtSection,
             D2D1::RectF(contentL, T + 70.0f, contentL + 96.0f, T + 90.0f), g->theme.textPrimary);
    drawText(L"在任意窗口可用，支持后台托盘", g->fmtCaption,
             D2D1::RectF(contentL + 90.0f, T + 71.0f, contentR, T + 90.0f), g->theme.textTertiary);
    paintShortcutRow(kScGlobalClipboard);

    {
      D2D1_COLOR_F dotCol = g->theme.textTertiary;
      D2D1_COLOR_F txtCol = g->theme.textTertiary;
      std::wstring statusMsg;
      if (!g->hotkeyError.empty()) {
        dotCol = txtCol = g->theme.errorAccent;
        statusMsg = g->hotkeyError;
      } else if (g->capturingSlot >= 0) {
        dotCol = txtCol = g->theme.accent;
        statusMsg = L"正在录制：按下新快捷键，Esc 取消，Backspace / Delete 清空（关闭）";
      } else if (g->shortcuts[kScGlobalClipboard].empty()) {
        dotCol = txtCol = g->theme.textTertiary;
        statusMsg = L"全局快捷键已留空（已关闭）";
      } else if (g->hotkeyRegistered) {
        dotCol = g->theme.successAccent;
        txtCol = g->theme.textSecondary;
        statusMsg = L"全局快捷键已生效 — 后台运行时也可一键识别剪贴板表格";
      } else {
        dotCol = txtCol = g->theme.warnAccent;
        statusMsg = L"全局快捷键冲突（已被其他程序占用），未生效 — 请更换或清空";
      }
      const float sy = T + 142.0f;
      setBrush(dotCol);
      g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(contentL + 5.0f, sy), 3.5f, 3.5f), g->brush);
      drawText(statusMsg, g->fmtCaption,
               D2D1::RectF(contentL + 16.0f, sy - 10.0f, contentR, sy + 10.0f), txtCol);
    }

    setBrush(g->theme.divider);
    g->dc->DrawLine(D2D1::Point2F(contentL, T + 160.0f), D2D1::Point2F(contentR, T + 160.0f),
                    g->brush, 1.0f);

    drawText(L"应用内快捷键", g->fmtSection,
             D2D1::RectF(contentL, T + 170.0f, contentR, T + 190.0f), g->theme.textPrimary);
    for (int i = 1; i < kShortcutCount; ++i) {
      if (g->settingsFieldRects[i].bottom > footerTop - 6.0f) break;
      paintShortcutRow(i);
    }
  } else {
    drawText(L"常规", g->fmtDialogTitle, D2D1::RectF(contentL, T + 14.0f, R - 48.0f, T + 42.0f),
             g->theme.textPrimary);
    drawText(L"管理窗口关闭行为、界面主题、本地模型内存缓存与更新检查。", g->fmtCaption,
             D2D1::RectF(contentL, T + 44.0f, contentR, T + 62.0f), g->theme.textTertiary);

    drawText(L"窗口与外观", g->fmtSection,
             D2D1::RectF(contentL, T + 72.0f, contentR, T + 92.0f), g->theme.textPrimary);
    const wchar_t* closeLabels[3] = {L"每次询问", L"最小化托盘", L"直接退出"};
    paintSegmentedCard(g->settingsCloseCardRect, g->settingsCloseSegRects, kSetHitCloseActionBase,
                       L"点击关闭按钮时", L"控制关闭主窗口时的默认行为", closeLabels,
                       g->closeAction);
    const wchar_t* themeLabels[3] = {L"跟随系统", L"浅色", L"深色"};
    paintSegmentedCard(g->settingsThemeCardRect, g->settingsThemeSegRects, kSetHitThemeModeBase,
                       L"界面主题", L"立即生效，并同步标题栏与 Mica 背景", themeLabels,
                       g->themeMode);

    drawText(L"性能与更新", g->fmtSection,
             D2D1::RectF(contentL, T + 246.0f, contentR, T + 266.0f), g->theme.textPrimary);
    const wchar_t* cacheLabels[3] = {L"立即释放", L"5 分钟", L"常驻内存"};
    paintSegmentedCard(g->settingsCacheCardRect, g->settingsCacheSegRects, kSetHitCachePolicyBase,
                       L"本地模型缓存策略", L"控制识别完成后本地模型在内存中的保留时长",
                       cacheLabels, g->modelCachePolicy);
    paintToggleCard(g->settingsAutoUpdateRect, kSetHitAutoCheckUpdate, L"启动时自动检查更新",
                    L"启动后检查新版本并弹窗提醒（不自动下载安装包）", g->autoCheckUpdate);
  }

  const wchar_t* resetLabel =
      (g->settingsTab == kSettingsTabShortcuts) ? L"恢复默认快捷键" : L"恢复本页默认";
  paintModalButton(g->settingsResetBtn, resetLabel, false, g->settingsHot == kSetHitResetAll,
                   g->settingsDown == kSetHitResetAll && g->settingsHot == kSetHitResetAll);
  paintModalButton(g->settingsDoneBtn, L"完成", true, g->settingsHot == kSetHitDone,
                   g->settingsDown == kSetHitDone && g->settingsHot == kSetHitDone);
}

void paintInputModal() {
  if (!g->inputModal.open) return;
  const auto& m = g->inputModal;
  const D2D1_RECT_F& dlg = m.rect;
  const float headerH = 52.0f;
  const float footerH = 58.0f;

  paintModalSurface(dlg, m.closeBtn, m.hot == kInpHitClose,
                    m.down == kInpHitClose && m.hot == kInpHitClose, footerH, 0.0f, headerH);

  // Clean card-style header matching the main page's panel headers.
  drawIcon(m.headerIcon, dlg.left + 30.0f, dlg.top + headerH * 0.5f, 15.0f, g->theme.accent);
  drawText(m.title, g->fmtDialogTitle,
           D2D1::RectF(dlg.left + 46.0f, dlg.top, dlg.right - 48.0f, dlg.top + headerH),
           g->theme.textPrimary);

  // Prompt message
  drawText(m.message, g->fmtCellWrap,
           D2D1::RectF(dlg.left + 22.0f, dlg.top + headerH + 12.0f, dlg.right - 22.0f,
                       m.editRect.top - 8.0f),
           g->theme.textSecondary);

  // Fluent Edit field (mirrors main page's CtrlKind::Edit styling verbatim)
  const D2D1_RECT_F& er = m.editRect;
  const bool hasError = !m.errorMsg.empty();
  fillRound(er, kRadiusCtrl, g->theme.ctrlFill);
  strokeRound(er, kRadiusCtrl, 1.25f, hasError ? g->theme.errorAccent : g->theme.accent);

  const bool hasReveal = m.revealable && !m.text.empty();
  const float eyeW = hasReveal ? 30.0f : 0.0f;
  const float pad = 10.0f;
  const std::wstring shown = m.masked ? std::wstring(m.text.size(), L'\x25CF') : m.text;
  const size_t caret = std::min<size_t>((size_t)std::max(0, m.caret), shown.size());
  const float caretX = textWidth(shown.substr(0, caret), g->fmtBody);
  const float textW = textWidth(shown, g->fmtBody);
  const float viewW = std::max(1.0f, (er.right - er.left) - 2.0f * pad - eyeW);
  const float offset =
      textW > viewW ? std::clamp(caretX - viewW + 10.0f, 0.0f, textW - viewW) : 0.0f;

  g->dc->PushAxisAlignedClip(D2D1::RectF(er.left, er.top, er.right - eyeW, er.bottom),
                             D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  if (m.text.empty()) {
    drawText(m.placeholder, g->fmtBody,
             D2D1::RectF(er.left + pad, er.top, er.right - pad - eyeW, er.bottom),
             g->theme.textTertiary);
  } else {
    if (m.selectAll) {
      const float selR = std::min(er.right - pad - eyeW, er.left + pad - offset + textW + 2.0f);
      fillRound(D2D1::RectF(er.left + pad - 2.0f, er.top + 6.0f, selR, er.bottom - 6.0f), 3.0f,
                g->theme.accentSubtle);
    }
    drawText(shown, g->fmtBody,
             D2D1::RectF(er.left + pad - offset, er.top, er.left + pad - offset + textW + 2.0f,
                         er.bottom),
             g->theme.textPrimary);
  }
  if (g->caretPhase && !m.selectAll) {
    const float x = er.left + pad + caretX - offset;
    const float caretPad = std::min(8.0f, (er.bottom - er.top) * 0.22f);
    setBrush(g->theme.accent);
    g->dc->DrawLine(D2D1::Point2F(x, er.top + caretPad), D2D1::Point2F(x, er.bottom - caretPad),
                    g->brush, 1.0f);
  }
  g->dc->PopAxisAlignedClip();

  if (hasReveal) {
    const bool eyeHot = (m.hot == kInpHitReveal);
    if (eyeHot) {
      fillRound(m.revealRect, 4.0f,
                m.down == kInpHitReveal ? g->theme.subtlePressed : g->theme.subtleHover);
    }
    drawIcon(m.masked ? IconKind::Eye : IconKind::EyeOff,
             (m.revealRect.left + m.revealRect.right) * 0.5f,
             (m.revealRect.top + m.revealRect.bottom) * 0.5f, 15.0f,
             eyeHot ? g->theme.textPrimary : g->theme.textSecondary);
  }

  if (hasError) {
    drawText(m.errorMsg, g->fmtCaption,
             D2D1::RectF(dlg.left + 22.0f, er.bottom + 6.0f, dlg.right - 22.0f, er.bottom + 24.0f),
             g->theme.errorAccent);
  }

  // Footer hint & action buttons
  drawText(L"Esc 取消 · Enter 确认", g->fmtCaption,
           D2D1::RectF(dlg.left + 22.0f, dlg.bottom - footerH, m.secondaryBtn.left - 12.0f,
                       dlg.bottom),
           g->theme.textTertiary);
  paintModalButton(m.secondaryBtn, m.secondaryLabel.c_str(), false, m.hot == kInpHitSecondary,
                   m.down == kInpHitSecondary && m.hot == kInpHitSecondary);
  paintModalButton(m.primaryBtn, m.primaryLabel.c_str(), true, m.hot == kInpHitPrimary,
                   m.down == kInpHitPrimary && m.hot == kInpHitPrimary);
}

void paintTooltip() {
  if (g->closeDialogOpen || g->updateDialogOpen || g->settingsOpen || g->inputModal.open ||
      g->openCombo >= 0)
    return;
  if (g->hotCtrl < 0 || g->hotCtrl >= (int)g->controls.size()) return;
  const Ctrl& c = g->controls[g->hotCtrl];
  if (!c.visible || c.tooltip.empty()) return;

  const float tw = textWidth(c.tooltip, g->fmtCaption);
  const float tipW = tw + 18.0f;
  const float tipH = 26.0f;
  float cx = (c.rect.left + c.rect.right) * 0.5f;
  float left = std::clamp(cx - tipW * 0.5f, 8.0f, std::max(8.0f, g->clientDip.width - tipW - 8.0f));
  float top = c.rect.bottom + 6.0f;
  if (top + tipH > g->clientDip.height - 8.0f) top = c.rect.top - tipH - 6.0f;
  D2D1_RECT_F tr = D2D1::RectF(left, top, left + tipW, top + tipH);

  fillRound(D2D1::RectF(tr.left - 1.0f, tr.top + 2.0f, tr.right + 1.0f, tr.bottom + 3.0f), 7.0f,
            rgba(0, 0, 0, g->dark ? 0.28f : 0.10f));
  fillRound(tr, kRadiusCtrl, g->theme.flyoutFill);
  strokeRound(tr, kRadiusCtrl, 1.0f, g->theme.flyoutStroke);
  drawText(c.tooltip, g->fmtCaption,
           D2D1::RectF(tr.left + 9.0f, tr.top, tr.right - 9.0f, tr.bottom), g->theme.textPrimary);
}

void paint() {
  createDeviceResources();
  createTextFormats();
  if (!g->dc || !g->dcompDevice) return;

  RECT rc{};
  GetClientRect(g->hwnd, &rc);
  UINT pxW = (UINT)std::max<LONG>(1, rc.right - rc.left);
  UINT pxH = (UINT)std::max<LONG>(1, rc.bottom - rc.top);
  float scale = g->dpi / 96.0f;
  g->clientDip = D2D1::SizeF(pxW / scale, pxH / scale);
  layoutModals();  // keep modal geometry in sync with the actual draw size

  resizeSurface(pxW, pxH);
  if (!g->swapChain || !g->backBufferBmp) return;

  g->dc->SetTarget(g->backBufferBmp);
  g->dc->SetDpi(g->dpi, g->dpi);
  g->dc->BeginDraw();
  g->dc->SetTransform(D2D1::Matrix3x2F::Identity());

  g->dc->Clear(g->micaActive ? D2D1::ColorF(0, 0, 0, 0) : g->theme.windowFallback);

  paintTitleBar();
  paintSidebarSurface();
  paintInfoBar();
  paintPreviewCard();
  paintSplitter();
  paintTableCard();
  paintControls();
  paintComboPopup();
  paintTooltip();
  paintCloseDialog();
  paintUpdateDialog();
  paintSettings();
  paintInputModal();

  HRESULT hr = g->dc->EndDraw();
  g->dc->SetTarget(nullptr);
  if (FAILED(hr)) {
    release(g->backBufferBmp);
    release(g->swapChain);
    g->surfaceW = g->surfaceH = 0;
    g->surfaceDpi = 0.0f;
    InvalidateRect(g->hwnd, nullptr, FALSE);
    return;
  }
  g->swapChain->Present(0, 0);
}

// ---------------------------------------------------------------------------
// Hit Testing (Pure DIP Coordinates)
// ---------------------------------------------------------------------------
D2D1_POINT_2F clientPxToDip(POINT pt) {
  float scale = g->dpi / 96.0f;
  return D2D1::Point2F(pt.x / scale, pt.y / scale);
}

int hitControl(float x, float y) {
  for (int i = (int)g->controls.size() - 1; i >= 0; --i) {
    const Ctrl& c = g->controls[i];
    if (!c.visible) continue;
    if (ptInRect(c.rect, x, y)) return i;
  }
  return -1;
}

int hitPopupItem(float x, float y) {
  if (g->openCombo < 0) return -1;
  const Ctrl& c = g->controls[g->openCombo];
  const D2D1_RECT_F& pop = g->layout.comboPopup;
  if (!ptInRect(pop, x, y)) return -1;
  int idx = (int)((y - pop.top - 5.0f + g->comboScrollY) / 34.0f);
  return (idx >= 0 && idx < c.itemCount) ? idx : -1;
}

int hitCaptionButton(float x, float y) {
  if (ptInRect(g->layout.capClose, x, y)) return 3;
  if (ptInRect(g->layout.capMax, x, y)) return 2;
  if (ptInRect(g->layout.capMin, x, y)) return 1;
  return 0;
}

int hitCloseDialogButton(float x, float y) {
  if (!g->closeDialogOpen) return 0;
  if (ptInRect(g->closeDialogCloseBtn, x, y)) return 3;
  if (ptInRect(g->closeDialogExitBtn, x, y)) return 2;
  if (ptInRect(g->closeDialogMinBtn, x, y)) return 1;
  return 0;
}

int hitInputModalElement(float x, float y) {
  if (!g->inputModal.open) return kInpHitNone;
  const auto& m = g->inputModal;
  if (ptInRect(m.closeBtn, x, y)) return kInpHitClose;
  if (ptInRect(m.primaryBtn, x, y)) return kInpHitPrimary;
  if (ptInRect(m.secondaryBtn, x, y)) return kInpHitSecondary;
  if (m.revealable && !m.text.empty() && ptInRect(m.revealRect, x, y)) return kInpHitReveal;
  if (ptInRect(m.editRect, x, y)) return kInpHitEdit;
  return kInpHitNone;
}

int hitUpdateDialogElement(float x, float y) {
  if (!g->updateDialogOpen) return kUpdHitNone;
  if (ptInRect(g->updateDialogCloseBtn, x, y)) return kUpdHitClose;
  if (ptInRect(g->updateDialogPrimaryBtn, x, y)) return kUpdHitPrimary;
  if (g->updateDialogSecondaryBtn.right > g->updateDialogSecondaryBtn.left &&
      ptInRect(g->updateDialogSecondaryBtn, x, y))
    return kUpdHitSecondary;
  if (g->updateDialogLinkRect.right > g->updateDialogLinkRect.left &&
      ptInRect(g->updateDialogLinkRect, x, y))
    return kUpdHitLink;
  return kUpdHitNone;
}

int hitExportDialogElement(float x, float y) {
  if (!g->resultPopupOpen) return kExpHitNone;
  if (ptInRect(g->popupCloseBtn, x, y)) return kExpHitClose;
  if (ptInRect(g->popupConfirmBtn, x, y)) return kExpHitConfirm;
  if (ptInRect(g->popupViewBtn, x, y)) return kExpHitViewResult;
  for (int i = 0; i < kExportOptionCount; ++i) {
    if (ptInRect(g->popupOptionRects[i], x, y)) return kExpHitOptionBase + i;
  }
  return kExpHitNone;
}

int hitSettingsElement(float x, float y) {
  if (!g->settingsOpen) return kSetHitNone;
  if (ptInRect(g->settingsCloseBtn, x, y)) return kSetHitClose;
  if (ptInRect(g->settingsResetBtn, x, y)) return kSetHitResetAll;
  if (ptInRect(g->settingsDoneBtn, x, y)) return kSetHitDone;
  for (int i = 0; i < kSettingsTabCount; ++i) {
    if (ptInRect(g->settingsTabRects[i], x, y)) return kSetHitTabBase + i;
  }
  if (g->settingsTab == kSettingsTabRecognition) {
    if (ptInRect(g->settingsAutoCopyRect, x, y)) return kSetHitAutoCopyTsv;
    if (ptInRect(g->settingsAutoCopyBackgroundRect, x, y)) return kSetHitAutoCopyTsvBackground;
    if (ptInRect(g->settingsAutoRecognizeRect, x, y)) return kSetHitAutoRecognize;
    if (ptInRect(g->settingsXlsxSmartRect, x, y)) return kSetHitXlsxSmartTypes;
    if (ptInRect(g->settingsXlsxStyleRect, x, y)) return kSetHitXlsxVisualStyle;
  } else if (g->settingsTab == kSettingsTabEnhance) {
    if (ptInRect(g->settingsEnhanceCropRect, x, y)) return kSetHitEnhanceCrop;
    if (ptInRect(g->settingsEnhanceInvertRect, x, y)) return kSetHitEnhanceInvert;
    if (ptInRect(g->settingsEnhanceDeskewRect, x, y)) return kSetHitEnhanceDeskew;
    if (ptInRect(g->settingsEnhanceWatermarkRect, x, y)) return kSetHitEnhanceWatermark;
    if (ptInRect(g->settingsEnhanceRefineRect, x, y)) return kSetHitEnhanceRefine;
    if (ptInRect(g->settingsEnhanceColorRulesRect, x, y)) return kSetHitEnhanceColorRules;
  } else if (g->settingsTab == kSettingsTabPdf) {
    if (ptInRect(g->settingsPdfTextLayerRect, x, y)) return kSetHitPdfTextLayer;
    if (ptInRect(g->settingsPdfMergeRect, x, y)) return kSetHitPdfMergePages;
    if (ptInRect(g->settingsPdfStripNoiseRect, x, y)) return kSetHitPdfStripNoise;
    for (int k = 0; k < 3; ++k) {
      if (ptInRect(g->settingsPdfDpiSegRects[k], x, y)) return kSetHitPdfDpiBase + k;
    }
  } else if (g->settingsTab == kSettingsTabShortcuts) {
    for (int i = 0; i < kShortcutCount; ++i) {
      if (!g->shortcuts[i].empty() && g->capturingSlot != i &&
          ptInRect(g->settingsClearRects[i], x, y)) {
        return kSetHitClearBase + i;
      }
      if (ptInRect(g->settingsFieldRects[i], x, y)) {
        return kSetHitFieldBase + i;
      }
    }
  } else if (g->settingsTab == kSettingsTabGeneral) {
    for (int k = 0; k < 3; ++k) {
      if (ptInRect(g->settingsCloseSegRects[k], x, y)) return kSetHitCloseActionBase + k;
      if (ptInRect(g->settingsThemeSegRects[k], x, y)) return kSetHitThemeModeBase + k;
      if (ptInRect(g->settingsCacheSegRects[k], x, y)) return kSetHitCachePolicyBase + k;
    }
    if (ptInRect(g->settingsAutoUpdateRect, x, y)) return kSetHitAutoCheckUpdate;
  }
  return kSetHitNone;
}

bool hitTableCell(float x, float y, int& outRow, int& outCol) {
  if (g->busy || g->grid.empty() || g->colWidths.empty()) return false;
  const D2D1_RECT_F& body = g->layout.tableBody;
  if (x < body.left + kGridGutterW || x >= body.right - kGridSbSize ||
      y < body.top + kGridColHeaderH || y >= body.bottom - kGridSbSize) {
    return false;
  }

  TableMetrics tm = computeTableMetrics(body);
  float relX = (x - (body.left + kGridGutterW)) + g->scrollX;
  float relY = (y - (body.top + kGridColHeaderH)) + g->scrollY;

  int col = -1;
  for (size_t c = 0; c + 1 < tm.colX.size(); ++c) {
    if (relX >= tm.colX[c] && relX < tm.colX[c + 1]) {
      col = (int)c;
      break;
    }
  }
  if (col < 0) return false;

  int row = -1;
  for (size_t r = 0; r + 1 < tm.rowY.size(); ++r) {
    if (relY >= tm.rowY[r] && relY < tm.rowY[r + 1]) {
      row = (int)r;
      break;
    }
  }
  if (row < 0 || row >= (int)g->grid.size()) return false;

  // Clicking a merged cell selects its anchor, so copying always yields the content.
  tr::CellSpan s = gridSpanAt(row, col);
  if (s.anchorRow >= 0) {
    row = s.anchorRow;
    col = s.anchorCol;
  }
  outRow = row;
  outCol = col;
  return true;
}

// ---------------------------------------------------------------------------
// DWM Backdrop & Theme Management
// ---------------------------------------------------------------------------
void applyBackdrop() {
  BOOL dark = g->dark ? TRUE : FALSE;
  DwmSetWindowAttribute(g->hwnd, kDwmUseImmersiveDarkMode, &dark, sizeof(dark));
  applyPopupBackdrop();

  int corner = kCornerRound;
  DwmSetWindowAttribute(g->hwnd, kDwmWindowCornerPreference, &corner, sizeof(corner));

  // No DwmExtendFrameIntoClientArea: with the frame extended, DWM paints the system
  // caption buttons into the frame and they show through the transparent Mica client.
  int backdrop = kBackdropMica;
  HRESULT hr = DwmSetWindowAttribute(g->hwnd, kDwmSystemBackdropType, &backdrop, sizeof(backdrop));
  if (FAILED(hr)) {
    backdrop = kBackdropAcrylic;
    hr = DwmSetWindowAttribute(g->hwnd, kDwmSystemBackdropType, &backdrop, sizeof(backdrop));
  }
  g->micaActive = SUCCEEDED(hr);
}

void applyWin32DarkMenuTheme(bool dark) {
  HMODULE ux = GetModuleHandleW(L"uxtheme.dll");
  if (!ux) ux = LoadLibraryW(L"uxtheme.dll");
  if (!ux) return;
  using SetPreferredAppModeFn = int(WINAPI*)(int);
  using FlushMenuThemesFn = void(WINAPI*)();
  auto setMode =
      reinterpret_cast<SetPreferredAppModeFn>(GetProcAddress(ux, MAKEINTRESOURCEA(135)));
  auto flushMenus =
      reinterpret_cast<FlushMenuThemesFn>(GetProcAddress(ux, MAKEINTRESOURCEA(136)));
  // PreferredAppMode: 2 = ForceDark, 3 = ForceLight (Windows 10 1903+ / Windows 11).
  if (setMode) setMode(dark ? 2 : 3);
  if (flushMenus) flushMenus();
}

void applyTheme(bool followSystem) {
  if (followSystem && !g->manualThemeOverride) {
    g->dark = systemUsesDarkMode();
  }
  g->theme = buildTheme(g->dark);
  applyWin32DarkMenuTheme(g->dark);
  applyBackdrop();
  syncControlStates();
  InvalidateRect(g->hwnd, nullptr, FALSE);
  if (g->popupHwnd) InvalidateRect(g->popupHwnd, nullptr, FALSE);
}

void applyThemeMode(int mode, bool persist) {
  g->themeMode = std::clamp(mode, (int)kThemeFollowSystem, (int)kThemeDark);
  if (g->themeMode == kThemeFollowSystem) {
    g->manualThemeOverride = false;
    g->dark = systemUsesDarkMode();
  } else {
    g->manualThemeOverride = true;
    g->dark = (g->themeMode == kThemeDark);
  }
  if (g->hwnd) applyTheme(false);
  if (persist) saveHotkeySettings();
}

void updateDpi(HWND hwnd) {
  UINT dpi = GetDpiForWindow(hwnd);
  g->dpi = dpi ? (float)dpi : 96.0f;
}

// ---------------------------------------------------------------------------
// System Tray, Global Hotkey & Close Confirmation
// ---------------------------------------------------------------------------
UINT currentModifiers() {
  UINT mods = 0;
  if (GetKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
  if (GetKeyState(VK_MENU) & 0x8000) mods |= MOD_ALT;
  if (GetKeyState(VK_SHIFT) & 0x8000) mods |= MOD_SHIFT;
  if ((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000)) mods |= MOD_WIN;
  return mods;
}

// Recover the real virtual key when Windows IME intercepts WM_KEYDOWN (e.g. Ctrl+Shift+V under
// a Chinese IME arrives with wParam == VK_PROCESSKEY, which would otherwise map to "?").
UINT resolveVirtualKey(WPARAM wParam, LPARAM lParam) {
  UINT vk = (UINT)wParam;
  if (vk == VK_PROCESSKEY) {
    UINT sc = (UINT)((lParam >> 16) & 0xFF);
    if (sc != 0) {
      bool extended = (lParam & (1LL << 24)) != 0;
      UINT mapped = MapVirtualKeyW(extended ? (0xE000u | sc) : sc, MAPVK_VSC_TO_VK_EX);
      if (mapped == 0) mapped = MapVirtualKeyW(sc, MAPVK_VSC_TO_VK);
      if (mapped != 0) vk = mapped;
    }
  }
  if (vk == VK_LSHIFT || vk == VK_RSHIFT) vk = VK_SHIFT;
  if (vk == VK_LCONTROL || vk == VK_RCONTROL) vk = VK_CONTROL;
  if (vk == VK_LMENU || vk == VK_RMENU) vk = VK_MENU;
  return vk;
}

bool isModifierVk(UINT vk) {
  return vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_MENU ||
         vk == VK_LMENU || vk == VK_RMENU || vk == VK_SHIFT || vk == VK_LSHIFT ||
         vk == VK_RSHIFT || vk == VK_LWIN || vk == VK_RWIN;
}

bool isValidShortcutVk(UINT vk) {
  return vk != 0 && vk != VK_PROCESSKEY && vk != VK_PACKET && vk != 0xFF && !isModifierVk(vk);
}

std::wstring vkToName(UINT vk) {
  if (vk == 0) return L"";
  if (vk >= 'A' && vk <= 'Z') return std::wstring(1, (wchar_t)vk);
  if (vk >= '0' && vk <= '9') return std::wstring(1, (wchar_t)vk);
  if (vk >= VK_F1 && vk <= VK_F24) return L"F" + std::to_wstring(vk - VK_F1 + 1);
  if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9)
    return L"Num" + std::to_wstring(vk - VK_NUMPAD0);
  switch (vk) {
    case VK_ESCAPE: return L"Esc";
    case VK_SPACE: return L"Space";
    case VK_TAB: return L"Tab";
    case VK_RETURN: return L"Enter";
    case VK_BACK: return L"Backspace";
    case VK_LEFT: return L"←";
    case VK_RIGHT: return L"→";
    case VK_UP: return L"↑";
    case VK_DOWN: return L"↓";
    case VK_HOME: return L"Home";
    case VK_END: return L"End";
    case VK_PRIOR: return L"PgUp";
    case VK_NEXT: return L"PgDn";
    case VK_INSERT: return L"Insert";
    case VK_DELETE: return L"Delete";
    case VK_SNAPSHOT: return L"PrtSc";
    case VK_PAUSE: return L"Pause";
    case VK_MULTIPLY: return L"Num*";
    case VK_ADD: return L"Num+";
    case VK_SUBTRACT: return L"Num-";
    case VK_DECIMAL: return L"Num.";
    case VK_DIVIDE: return L"Num/";
    case VK_OEM_1: return L";";
    case VK_OEM_PLUS: return L"=";
    case VK_OEM_COMMA: return L",";
    case VK_OEM_MINUS: return L"-";
    case VK_OEM_PERIOD: return L".";
    case VK_OEM_2: return L"/";
    case VK_OEM_3: return L"`";
    case VK_OEM_4: return L"[";
    case VK_OEM_5: return L"\\";
    case VK_OEM_6: return L"]";
    case VK_OEM_7: return L"'";
    default: break;
  }
  UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
  wchar_t buf[64] = L"";
  if (sc && GetKeyNameTextW((LONG)(sc << 16), buf, ARRAYSIZE(buf)) > 0) return buf;
  return L"?";
}

std::wstring hotkeyToString(UINT mods, UINT vk) {
  std::wstring s;
  auto add = [&](const wchar_t* t) {
    if (!s.empty()) s += L" + ";
    s += t;
  };
  if (mods & MOD_CONTROL) add(L"Ctrl");
  if (mods & MOD_ALT) add(L"Alt");
  if (mods & MOD_SHIFT) add(L"Shift");
  if (mods & MOD_WIN) add(L"Win");
  std::wstring key = vkToName(vk);
  if (!key.empty()) add(key.c_str());
  return s;
}

bool isGlobalHotkeyActive() {
  return !g->shortcuts[kScGlobalClipboard].empty() && g->hotkeyRegistered;
}

// All shortcuts are stored per user under kSettingsKey (same key as the cloud token).
// Missing values fall back to kShortcutMeta defaults; empty (vk == 0) means disabled.
void loadHotkeySettings() {
  g->autoCopyTsv = false;
  g->autoCopyTsvBackground = false;
  g->autoRecognize = false;
  g->enhance = tr::EnhanceOptions{};
  g->pdfOpts = tr::PdfOptions{};
  g->xlsxSmartTypes = false;
  g->xlsxVisualStyle = false;
  g->closeAction = kCloseAsk;
  g->themeMode = kThemeFollowSystem;
  g->modelCachePolicy = kModelCacheIdle5Min;
  g->autoCheckUpdate = true;
  for (int i = 0; i < kShortcutCount; ++i) {
    g->shortcuts[i] = {kShortcutMeta[i].defaultMods, kShortcutMeta[i].defaultVk};
  }
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, KEY_READ, &key) != ERROR_SUCCESS) return;
  auto readDword = [&](const wchar_t* name, DWORD& out) -> bool {
    DWORD type = 0, size = sizeof(DWORD);
    if (RegQueryValueExW(key, name, nullptr, &type, (LPBYTE)&out, &size) == ERROR_SUCCESS &&
        type == REG_DWORD)
      return true;
    return false;
  };
  for (int i = 0; i < kShortcutCount; ++i) {
    DWORD mods = 0, vk = 0;
    bool hasMods = readDword(kShortcutMeta[i].regModsName, mods);
    bool hasVk = readDword(kShortcutMeta[i].regVkName, vk);
    if (hasMods || hasVk) {
      if (vk == 0) {
        g->shortcuts[i] = {0, 0};  // explicitly cleared (disabled)
      } else if (isValidShortcutVk(vk)) {
        g->shortcuts[i] = {mods, vk};
      }
      // Invalid persisted values (e.g. VK_PROCESSKEY from older builds) fall back to default.
    }
  }
  // Migrate legacy HotkeyEnabled == 0 into an empty global shortcut.
  DWORD legacyEn = 1;
  if (readDword(kLegacyHotkeyEnabledValue, legacyEn) && legacyEn == 0) {
    g->shortcuts[kScGlobalClipboard] = {0, 0};
  }
  DWORD v = 0;
  if (readDword(kAutoCopyTsvValue, v)) g->autoCopyTsv = (v != 0);
  // Upgrade path: the single legacy switch also governed the background flow, so seed the
  // new background switch from it once. Users can then turn the two off independently.
  g->autoCopyTsvBackground = g->autoCopyTsv;
  if (readDword(kAutoCopyTsvBackgroundValue, v)) g->autoCopyTsvBackground = (v != 0);
  if (readDword(kAutoRecognizeValue, v)) g->autoRecognize = (v != 0);
  bool hasGranularEnhance = false;
  if (readDword(kEnhanceCropMarginsValue, v)) {
    g->enhance.cropMargins = (v != 0);
    hasGranularEnhance = true;
  }
  if (readDword(kEnhanceInvertDarkModeValue, v)) {
    g->enhance.invertDarkMode = (v != 0);
    hasGranularEnhance = true;
  }
  if (readDword(kEnhanceDeskewValue, v)) {
    g->enhance.deskew = (v != 0);
    hasGranularEnhance = true;
  }
  if (readDword(kEnhanceRefineLowConfValue, v)) {
    g->enhance.refineLowConf = (v != 0);
    hasGranularEnhance = true;
  }
  if (readDword(kEnhanceColorRulesValue, v)) {
    g->enhance.colorRules = (v != 0);
    hasGranularEnhance = true;
  }
  if (readDword(kEnhanceWatermarkValue, v)) {
    g->enhance.removeWatermark = (v != 0);
    hasGranularEnhance = true;
  }
  if (readDword(kEnhanceDenoiseSharpenValue, v)) {
    g->enhance.denoiseSharpen = (v != 0);
    hasGranularEnhance = true;
  }
  // Migrate legacy single Enhance toggle into all granular options once.
  if (!hasGranularEnhance && readDword(kLegacyEnhanceValue, v) && v != 0) {
    g->enhance = tr::EnhanceOptions::allEnabled();
  }
  if (readDword(kPreprocessModeValue, v)) {
    if (v == static_cast<DWORD>(tr::PreprocessMode::Auto) ||
        v > static_cast<DWORD>(tr::PreprocessMode::LowQuality)) {
      const bool keepOrient = g->enhance.autoOrient;
      g->enhance = tr::EnhanceOptions{};
      g->enhance.autoOrient = keepOrient;
      g->enhance.mode = tr::PreprocessMode::Auto;
    } else if (v == static_cast<DWORD>(tr::PreprocessMode::Manual)) {
      g->enhance.mode = tr::PreprocessMode::Manual;
    } else {
      // Migrate legacy preset mode into explicit manual chip flags so UI stays single-source.
      g->enhance = tr::EnhanceOptions::forPreset(static_cast<tr::PreprocessMode>(v),
                                                 g->enhance.autoOrient);
      g->enhance.mode = tr::PreprocessMode::Manual;
    }
  }
  if (readDword(kXlsxSmartTypesValue, v)) g->xlsxSmartTypes = (v != 0);
  if (readDword(kXlsxVisualStyleValue, v)) g->xlsxVisualStyle = (v != 0);
  if (readDword(kCloseActionValue, v) && v <= kCloseExitDirect) g->closeAction = (int)v;
  if (readDword(kThemeModeValue, v) && v <= kThemeDark) {
    g->themeMode = (int)v;
    g->manualThemeOverride = (g->themeMode != kThemeFollowSystem);
  }
  if (readDword(kModelCachePolicyValue, v) && v <= kModelCacheKeepResident) {
    g->modelCachePolicy = (int)v;
  }
  if (readDword(kAutoCheckUpdateValue, v)) g->autoCheckUpdate = (v != 0);
  if (readDword(kTableAlgorithmValue, v) && v <= 3) {
    g->tableAlgorithm = static_cast<tr::TableAlgorithm>(v);
  }
  if (readDword(kVlmDeviceValue, v) && v <= 2) {
    g->vlmDevice = static_cast<tr::VlmDevice>(v);
  }
  if (readDword(kOcrDeviceValue, v) && v <= 2) {
    g->ocrDevice = static_cast<tr::OcrDevice>(v);
  }
  if (readDword(kPdfTextLayerValue, v)) g->pdfOpts.textLayer = (v != 0);
  if (readDword(kPdfMergePagesValue, v)) g->pdfOpts.mergePages = (v != 0);
  if (readDword(kPdfStripPageNoiseValue, v)) g->pdfOpts.stripPageNoise = (v != 0);
  if (readDword(kPdfDpiValue, v) && v >= 72 && v <= 400) g->pdfOpts.dpi = (int)v;
  RegCloseKey(key);
}

void saveHotkeySettings() {
  HKEY key = nullptr;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, nullptr, 0, KEY_WRITE, nullptr, &key,
                      nullptr) != ERROR_SUCCESS)
    return;
  auto writeDword = [&](const wchar_t* name, DWORD val) {
    RegSetValueExW(key, name, 0, REG_DWORD, (const BYTE*)&val, sizeof(val));
  };
  for (int i = 0; i < kShortcutCount; ++i) {
    writeDword(kShortcutMeta[i].regModsName, g->shortcuts[i].mods);
    writeDword(kShortcutMeta[i].regVkName, g->shortcuts[i].vk);
  }
  writeDword(kAutoCopyTsvValue, g->autoCopyTsv ? 1 : 0);
  writeDword(kAutoCopyTsvBackgroundValue, g->autoCopyTsvBackground ? 1 : 0);
  writeDword(kAutoRecognizeValue, g->autoRecognize ? 1 : 0);
  writeDword(kEnhanceCropMarginsValue, g->enhance.cropMargins ? 1 : 0);
  writeDword(kEnhanceInvertDarkModeValue, g->enhance.invertDarkMode ? 1 : 0);
  writeDword(kEnhanceDeskewValue, g->enhance.deskew ? 1 : 0);
  writeDword(kEnhanceRefineLowConfValue, g->enhance.refineLowConf ? 1 : 0);
  writeDword(kEnhanceColorRulesValue, g->enhance.colorRules ? 1 : 0);
  writeDword(kEnhanceWatermarkValue, g->enhance.removeWatermark ? 1 : 0);
  writeDword(kEnhanceDenoiseSharpenValue, g->enhance.denoiseSharpen ? 1 : 0);
  writeDword(kPreprocessModeValue, static_cast<DWORD>(g->enhance.mode));
  writeDword(kXlsxSmartTypesValue, g->xlsxSmartTypes ? 1 : 0);
  writeDword(kXlsxVisualStyleValue, g->xlsxVisualStyle ? 1 : 0);
  writeDword(kCloseActionValue, (DWORD)g->closeAction);
  writeDword(kThemeModeValue, (DWORD)g->themeMode);
  writeDword(kModelCachePolicyValue, (DWORD)g->modelCachePolicy);
  writeDword(kAutoCheckUpdateValue, g->autoCheckUpdate ? 1 : 0);
  writeDword(kTableAlgorithmValue, static_cast<DWORD>(g->tableAlgorithm));
  writeDword(kVlmDeviceValue, static_cast<DWORD>(g->vlmDevice));
  writeDword(kOcrDeviceValue, static_cast<DWORD>(g->ocrDevice));
  writeDword(kPdfTextLayerValue, g->pdfOpts.textLayer ? 1 : 0);
  writeDword(kPdfMergePagesValue, g->pdfOpts.mergePages ? 1 : 0);
  writeDword(kPdfStripPageNoiseValue, g->pdfOpts.stripPageNoise ? 1 : 0);
  writeDword(kPdfDpiValue, (DWORD)std::clamp(g->pdfOpts.dpi, 72, 400));
  // Remove legacy toggle values so the granular settings are the sole source of truth.
  RegDeleteValueW(key, kLegacyHotkeyEnabledValue);
  RegDeleteValueW(key, kLegacyEnhanceValue);
  RegCloseKey(key);
}

void applyModelCachePolicyAfterRun() {
  if (!g->hwnd) return;
  KillTimer(g->hwnd, kModelIdleTimerId);
  if (g->busy) return;
  if (g->modelCachePolicy == kModelCacheReleaseNow) {
    std::lock_guard<std::mutex> lock(g->recMutex);
    if (g->cachedRec) g->cachedRec->releaseModels();
  } else if (g->modelCachePolicy == kModelCacheIdle5Min) {
    SetTimer(g->hwnd, kModelIdleTimerId, kModelIdleReleaseMs, nullptr);
  }
}

void toggleAutoCopyTsv() {
  g->autoCopyTsv = !g->autoCopyTsv;
  saveHotkeySettings();
  syncControlStates();
  if (g->hwnd) InvalidateRect(g->hwnd, nullptr, FALSE);
}

void toggleAutoCopyTsvBackground() {
  g->autoCopyTsvBackground = !g->autoCopyTsvBackground;
  saveHotkeySettings();
  if (g->hwnd) InvalidateRect(g->hwnd, nullptr, FALSE);
}

void toggleAutoRecognize() {
  g->autoRecognize = !g->autoRecognize;
  saveHotkeySettings();
  if (g->hwnd) InvalidateRect(g->hwnd, nullptr, FALSE);
}

void clearEnhanceOptions() {
  if (!g->enhance.hasActiveModeOrFlags()) return;
  g->enhance = tr::EnhanceOptions{};
  saveHotkeySettings();
  syncControlStates();
  if (g->hwnd) InvalidateRect(g->hwnd, nullptr, FALSE);
}

void toggleAutoPreprocess() {
  const bool keepOrient = g->enhance.autoOrient;
  if (g->enhance.mode == tr::PreprocessMode::Auto) {
    g->enhance.mode = tr::PreprocessMode::Manual;
    setInfoBar(InfoSeverity::Info, L"已关闭「智能自动」，现在按下方勾选的图像增强项执行。");
  } else {
    g->enhance = tr::EnhanceOptions{};
    g->enhance.autoOrient = keepOrient;
    g->enhance.mode = tr::PreprocessMode::Auto;
    setInfoBar(InfoSeverity::Info,
               L"已开启「智能自动」：优先原图直出，仅检测到确凿画质缺陷时按需修复。");
  }
  saveHotkeySettings();
  syncControlStates();
  if (g->hwnd) InvalidateRect(g->hwnd, nullptr, FALSE);
}

void toggleEnhanceOption(bool& flag) {
  if (g->enhance.mode == tr::PreprocessMode::Auto) {
    const bool keepOrient = g->enhance.autoOrient;
    g->enhance = tr::EnhanceOptions{};
    g->enhance.autoOrient = keepOrient;
    g->enhance.mode = tr::PreprocessMode::Manual;
  }
  flag = !flag;
  g->enhance.mode = tr::PreprocessMode::Manual;
  saveHotkeySettings();
  syncControlStates();
  if (g->hwnd) InvalidateRect(g->hwnd, nullptr, FALSE);
}

// (Re)registers the configured global hotkey. Returns false only when non-empty and rejected by
// the OS (typically because another app already owns that combination).
bool applyGlobalHotkey() {
  if (g->hotkeyRegistered) {
    UnregisterHotKey(g->hwnd, kHotkeyId);
    g->hotkeyRegistered = false;
  }
  const ShortcutBinding& gh = g->shortcuts[kScGlobalClipboard];
  if (gh.empty() || gh.mods == 0) return true;
  g->hotkeyRegistered =
      RegisterHotKey(g->hwnd, kHotkeyId, gh.mods | MOD_NOREPEAT, gh.vk) != FALSE;
  return g->hotkeyRegistered;
}

void cancelShortcutCapture() {
  if (g->capturingSlot < 0) return;
  bool wasGlobal = (g->capturingSlot == kScGlobalClipboard);
  g->capturingSlot = -1;
  g->capturingMods = 0;
  g->hotkeyError.clear();
  if (wasGlobal && !g->shortcuts[kScGlobalClipboard].empty() && !g->hotkeyRegistered) {
    applyGlobalHotkey();
  }
}

void openSettings() {
  if (g->settingsOpen) return;
  closeResultPopup();
  g->closeDialogOpen = false;
  g->updateDialogOpen = false;
  g->settingsOpen = true;
  g->capturingSlot = -1;
  g->capturingMods = 0;
  g->hotkeyError.clear();
  g->settingsHot = kSetHitNone;
  g->settingsDown = kSetHitNone;
  g->openCombo = -1;
  if (g->focusEdit >= 0) {
    g->controls[g->focusEdit].focused = false;
    g->focusEdit = -1;
    KillTimer(g->hwnd, kCaretTimerId);
  }
  layoutUI();
  SetForegroundWindow(g->hwnd);
  SetFocus(g->hwnd);
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void closeSettings() {
  g->settingsOpen = false;
  cancelShortcutCapture();
  g->settingsHot = kSetHitNone;
  g->settingsDown = kSetHitNone;
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void clearShortcut(int slot) {
  if (slot < 0 || slot >= kShortcutCount) return;
  if (g->capturingSlot == kScGlobalClipboard && slot != kScGlobalClipboard) {
    cancelShortcutCapture();
  }
  g->capturingSlot = -1;
  g->capturingMods = 0;
  g->hotkeyError.clear();
  g->shortcuts[slot] = {0, 0};
  if (slot == kScGlobalClipboard) {
    applyGlobalHotkey();
    updateTrayTooltip();
  }
  saveHotkeySettings();
}

void resetAllShortcutsToDefault() {
  g->capturingSlot = -1;
  g->capturingMods = 0;
  g->hotkeyError.clear();
  for (int i = 0; i < kShortcutCount; ++i) {
    g->shortcuts[i] = {kShortcutMeta[i].defaultMods, kShortcutMeta[i].defaultVk};
  }
  bool ok = applyGlobalHotkey();
  saveHotkeySettings();
  updateTrayTooltip();
  if (!ok) {
    g->hotkeyError = L"已恢复默认；但全局快捷键 Ctrl + Win + V 已被其他程序占用，请更换或清空。";
  }
}

void resetCurrentSettingsTab() {
  if (g->settingsTab == kSettingsTabShortcuts) {
    resetAllShortcutsToDefault();
    return;
  }
  if (g->settingsTab == kSettingsTabRecognition) {
    g->autoCopyTsv = false;
    g->autoCopyTsvBackground = false;
    g->autoRecognize = false;
    g->xlsxSmartTypes = false;
    g->xlsxVisualStyle = false;
    saveHotkeySettings();
    syncControlStates();
  } else if (g->settingsTab == kSettingsTabEnhance) {
    g->enhance = tr::EnhanceOptions{};
    saveHotkeySettings();
    syncControlStates();
  } else if (g->settingsTab == kSettingsTabPdf) {
    g->pdfOpts.textLayer = true;
    g->pdfOpts.mergePages = true;
    g->pdfOpts.stripPageNoise = true;
    g->pdfOpts.dpi = 200;
    saveHotkeySettings();
    syncControlStates();
  } else if (g->settingsTab == kSettingsTabGeneral) {
    g->closeAction = kCloseAsk;
    g->modelCachePolicy = kModelCacheIdle5Min;
    g->autoCheckUpdate = true;
    applyThemeMode(kThemeFollowSystem, false);
    applyModelCachePolicyAfterRun();
    saveHotkeySettings();
  }
}

void commitCapturedShortcut(int slot, UINT mods, UINT vk) {
  if (slot < 0 || slot >= kShortcutCount) return;
  if (!isValidShortcutVk(vk)) return;

  if (kShortcutMeta[slot].isGlobal && mods == 0) {
    g->hotkeyError = L"全局快捷键请至少包含一个修饰键（Ctrl / Alt / Shift / Win）。";
    return;
  }

  // Reject conflicts with any other configured shortcut (both global and in-app).
  for (int j = 0; j < kShortcutCount; ++j) {
    if (j == slot) continue;
    if (g->shortcuts[j].matches(mods, vk)) {
      g->hotkeyError = std::wstring(L"与「") + kShortcutMeta[j].label + L"」冲突，请换一个组合。";
      return;
    }
  }

  if (kShortcutMeta[slot].isGlobal) {
    ShortcutBinding old = g->shortcuts[slot];
    g->shortcuts[slot] = {mods, vk};
    if (applyGlobalHotkey()) {
      g->hotkeyError.clear();
      g->capturingSlot = -1;
      g->capturingMods = 0;
      saveHotkeySettings();
      updateTrayTooltip();
    } else {
      // Restore previous binding in state, keep unregistered while still capturing so the user
      // can immediately try another combo without accidentally firing the old hotkey.
      g->shortcuts[slot] = old;
      g->hotkeyError = L"该快捷键已被其他程序占用，请换一个组合。";
    }
  } else {
    g->shortcuts[slot] = {mods, vk};
    g->hotkeyError.clear();
    g->capturingSlot = -1;
    g->capturingMods = 0;
    saveHotkeySettings();
  }
}

void showMainWindow() {
  if (!g->hwnd) return;
  ShowWindow(g->hwnd, IsIconic(g->hwnd) ? SW_RESTORE : SW_SHOW);
  SetForegroundWindow(g->hwnd);
}

void addTrayIcon() {
  if (g->trayAdded) return;
  NOTIFYICONDATAW& nid = g->trayIcon;
  nid.cbSize = sizeof(nid);
  nid.hWnd = g->hwnd;
  nid.uID = kTrayIconId;
  nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
  nid.uCallbackMessage = WM_APP_TRAY;
  nid.hIcon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP_ICON),
                                IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                GetSystemMetrics(SM_CYSMICON), 0);
  if (!nid.hIcon) nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
  std::wstring tip =
      isGlobalHotkeyActive()
          ? (L"表格识别工具 — " +
             hotkeyToString(g->shortcuts[kScGlobalClipboard].mods,
                            g->shortcuts[kScGlobalClipboard].vk) +
             L" 识别剪贴板图片")
          : L"表格识别工具";
  lstrcpynW(nid.szTip, tip.c_str(), ARRAYSIZE(nid.szTip));
  g->trayAdded = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
}

void updateTrayTooltip() {
  if (!g->trayAdded) return;
  NOTIFYICONDATAW& nid = g->trayIcon;
  nid.uFlags = NIF_TIP | NIF_SHOWTIP;
  std::wstring tip =
      isGlobalHotkeyActive()
          ? (L"表格识别工具 — " +
             hotkeyToString(g->shortcuts[kScGlobalClipboard].mods,
                            g->shortcuts[kScGlobalClipboard].vk) +
             L" 识别剪贴板图片")
          : L"表格识别工具";
  lstrcpynW(nid.szTip, tip.c_str(), ARRAYSIZE(nid.szTip));
  Shell_NotifyIconW(NIM_MODIFY, &nid);
}

struct UpdateCheckOutcome {
  bool manual = false;
  bool configUpdated = false;
  bool hasSoftwareUpdate = false;
  tr::SoftwareUpdateInfo softwareInfo;
  std::wstring error;  // why the check failed (empty = genuinely up to date)
};

struct UpdateProgressMsg {
  int pct = -1;
  std::wstring stage;
};

struct UpdateStageOutcome {
  bool cancelled = false;
  bool staleManifest = false;
  std::wstring stagedVersion;
  std::wstring error;
};

void openUpdateDialog(bool bringToFront) {
  closeResultPopup();
  g->closeDialogOpen = false;
  if (g->settingsOpen) closeSettings();
  g->updateDialogOpen = true;
  g->updateDialogHot = kUpdHitNone;
  g->updateDialogDown = kUpdHitNone;
  g->openCombo = -1;
  if (g->focusEdit >= 0) {
    g->controls[g->focusEdit].focused = false;
    g->focusEdit = -1;
    KillTimer(g->hwnd, kCaretTimerId);
  }
  layoutUI();
  ensureAnimTimer();
  if (bringToFront) SetForegroundWindow(g->hwnd);
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void closeUpdateDialog() {
  if (!g->updateDialogOpen) return;
  g->updateDialogOpen = false;
  g->updateDialogHot = kUpdHitNone;
  g->updateDialogDown = kUpdHitNone;
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void openReleaseNotesPage() {
  if (g_config.githubOwner.empty() || g_config.githubRepo.empty()) return;
  const bool preferAvailable =
      (g->updatePhase != UpdateDialogPhase::Ready) && !g->availableUpdate.version.empty();
  std::wstring ver = preferAvailable
                         ? utf8ToWide(g->availableUpdate.version)
                         : (!g->stagedUpdateVersion.empty()
                                ? g->stagedUpdateVersion
                                : utf8ToWide(g->availableUpdate.version));
  std::wstring tag = (preferAvailable && !g->availableUpdate.tag.empty())
                         ? utf8ToWide(g->availableUpdate.tag)
                         : L"";
  std::wstring url = L"https://github.com/" + utf8ToWide(g_config.githubOwner) + L"/" +
                     utf8ToWide(g_config.githubRepo) + L"/releases";
  if (!tag.empty()) {
    url += L"/tag/" + tag;
  } else if (!ver.empty() && ((ver[0] >= L'0' && ver[0] <= L'9') || ver[0] == L'v' || ver[0] == L'V')) {
    if (ver[0] == L'v' || ver[0] == L'V') ver.erase(ver.begin());
    url += L"/tag/v" + ver;
  } else {
    url += L"/latest";
  }
  ShellExecuteW(g->hwnd, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void triggerRestartToUpdate() {
  if (g->stagedUpdateVersion.empty()) return;
  g->relaunchAfterUpdate = true;
  g->updateDialogOpen = false;
  requestExit();
}

void startUpdateCheck(bool manual) {
  if (g->updateChecking || g->updateDownloading) {
    if (manual) {
      g->updatePhase = g->updateDownloading ? UpdateDialogPhase::Downloading
                                            : UpdateDialogPhase::Checking;
      openUpdateDialog();
    }
    return;
  }
  if (g_config.githubOwner.empty() || g_config.githubRepo.empty()) {
    if (manual) {
      g->updatePhase = UpdateDialogPhase::Error;
      g->updateErrorMessage = L"未配置 GitHub 更新源，请检查程序目录下的 config.json。";
      openUpdateDialog();
    }
    return;
  }
  if (g->updater.joinable()) g->updater.join();

  g->updateCancel = false;
  g->updateChecking = true;
  g->updateManualCheck = manual;
  g->updateErrorMessage.clear();
  if (manual || g->stagedUpdateVersion.empty()) {
    g->updatePhase = UpdateDialogPhase::Checking;
  }
  if (manual) openUpdateDialog();
  syncControlStates();
  ensureAnimTimer();

  const std::string owner = g_config.githubOwner;
  const std::string repo = g_config.githubRepo;
  const std::vector<std::string> assets = g_config.updateAssets;
  const int configVersion = g->startupConfigVersion > 0 ? g->startupConfigVersion : g_config.version;
  const int modelsVersion = g->startupModelsVersion;
  const std::wstring appDir = tr::exeDir();
  const std::string softwareManifest = g_config.softwareManifest;
  const std::string appVersion = APP_VERSION_STRING;
  const HWND targetHwnd = g->hwnd;

  g->updater = std::thread([owner, repo, assets, configVersion, modelsVersion, softwareManifest,
                            appVersion, appDir, manual, targetHwnd]() {
    auto* outcome = new UpdateCheckOutcome();
    outcome->manual = manual;

    // Check software update first (comparing against any already-staged version so a newer
    // release still surfaces instead of being masked by an older staged package).
    tr::cleanupObsoleteStagedUpdate(appDir, appVersion);
    std::string effectiveVersion = appVersion;
    if (tr::hasStagedSoftwareUpdate(appDir)) {
      const std::string stagedVer = wideToUtf8(tr::stagedSoftwareVersion(appDir));
      if (!stagedVer.empty() && tr::compareVersions(stagedVer, effectiveVersion) > 0)
        effectiveVersion = stagedVer;
    }

    std::wstring checkError;
    if (!g->updateCancel.load()) {
      tr::SoftwareUpdateInfo info;
      if (tr::checkSoftwareUpdate(owner, repo, softwareManifest, effectiveVersion, appDir,
                                  &g->updateCancel, info, checkError, appVersion)) {
        outcome->hasSoftwareUpdate = true;
        outcome->softwareInfo = std::move(info);
      }
    }

    // Refresh config.json / models.json opportunistically; do not let an optional config
    // fetch error override a successful software check or mask a software check failure.
    bool updated = false;
    std::wstring configError;
    if (!g->updateCancel.load() &&
        tr::updateConfigFromRelease(owner, repo, assets, configVersion, modelsVersion, appDir,
                                    &g->updateCancel, updated, configError) &&
        updated) {
      outcome->configUpdated = true;
    }

    if (!outcome->hasSoftwareUpdate && !checkError.empty()) {
      outcome->error = checkError;
    }
    if (!targetHwnd || !PostMessageW(targetHwnd, WM_APP_UPDATE_CHECK_DONE, 0, (LPARAM)outcome)) {
      delete outcome;
    }
  });
}

void startUpdateDownload() {
  if (g->updateChecking || g->updateDownloading) return;
  if (g->availableUpdate.version.empty()) {
    startUpdateCheck(true);
    return;
  }
  if (g->updater.joinable()) g->updater.join();

  g->updateCancel = false;
  g->updateDownloading = true;
  g->updatePhase = UpdateDialogPhase::Downloading;
  g->updateProgressPct = -1;
  g->animUpdateProgressPct = 0.0f;
  g->updateProgressStage = L"正在连接加速节点…";
  g->updateErrorMessage.clear();
  syncControlStates();
  openUpdateDialog();

  const std::string owner = g_config.githubOwner;
  const std::string repo = g_config.githubRepo;
  const tr::SoftwareUpdateInfo info = g->availableUpdate;
  const std::wstring appDir = tr::exeDir();
  const HWND targetHwnd = g->hwnd;

  g->updater = std::thread([owner, repo, info, appDir, targetHwnd]() {
    auto* outcome = new UpdateStageOutcome();
    auto progressCb = [targetHwnd](int pct, const std::wstring& stage) {
      if (!targetHwnd) return;
      auto* msg = new UpdateProgressMsg{pct, stage};
      if (!PostMessageW(targetHwnd, WM_APP_UPDATE_PROGRESS, 0, (LPARAM)msg)) delete msg;
    };
    std::wstring staged;
    std::wstring stageError;
    if (tr::downloadAndStageSoftwareUpdate(owner, repo, info, appDir, progressCb, &g->updateCancel,
                                           staged, stageError)) {
      outcome->stagedVersion = std::move(staged);
    } else if (g->updateCancel.load()) {
      outcome->cancelled = true;
    } else {
      outcome->error = stageError.empty() ? L"更新包下载或校验失败。" : stageError;
      if (outcome->error.find(L"SHA-256") != std::wstring::npos ||
          outcome->error.find(L"HTTP 404") != std::wstring::npos) {
        outcome->staleManifest = true;
      }
    }
    if (!targetHwnd || !PostMessageW(targetHwnd, WM_APP_UPDATE_STAGE_DONE, 0, (LPARAM)outcome)) {
      delete outcome;
    }
  });
}

void cancelUpdateDownload() {
  if (!g->updateDownloading || g->updateCancel.load()) return;
  g->updateCancel = true;
  g->updateProgressStage = L"正在取消下载…";
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void removeTrayIcon() {
  if (!g->trayAdded) return;
  g->trayIcon.uFlags = 0;
  Shell_NotifyIconW(NIM_DELETE, &g->trayIcon);
  g->trayAdded = false;
}

void showTrayBalloon(const std::wstring& title, const std::wstring& msg) {
  if (!g->trayAdded) return;
  // Notify when the window is hidden in the tray or minimized to the taskbar: in both states
  // the in-window progress/info bar is not visible. A normal on-screen window already shows
  // it, so a balloon there would only duplicate the info bar.
  if (g->hwnd && IsWindowVisible(g->hwnd) && !IsIconic(g->hwnd)) return;
  NOTIFYICONDATAW& nid = g->trayIcon;
  nid.uFlags = NIF_INFO;
  nid.dwInfoFlags = NIIF_INFO;
  lstrcpynW(nid.szInfoTitle, title.c_str(), ARRAYSIZE(nid.szInfoTitle));
  lstrcpynW(nid.szInfo, msg.c_str(), ARRAYSIZE(nid.szInfo));
  Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void showTrayMenu() {
  applyWin32DarkMenuTheme(g->dark);
  HMENU menu = CreatePopupMenu();
  if (!menu) return;
  AppendMenuW(menu, MF_STRING, kTrayMenuShow, L"显示主窗口");
  AppendMenuW(menu, MF_STRING, kTrayMenuSettings, L"设置…");
  AppendMenuW(menu, MF_STRING, kTrayMenuHotkey, L"识别剪贴板图片");
  AppendMenuW(menu, MF_STRING | (g->autoCopyTsvBackground ? MF_CHECKED : MF_UNCHECKED),
              kTrayMenuAutoCopyTsv, L"后台识别后自动复制表格 (TSV)");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  // Update entry reflects current update state and opens the interactive update dialog.
  std::wstring updateLabel = L"检查更新…";
  if (!g->stagedUpdateVersion.empty()) {
    updateLabel = L"新版本 " + formatVersionLabel(g->stagedUpdateVersion) + L" 已就绪（点击更新）…";
  } else if (g->updateDownloading) {
    updateLabel = L"正在下载更新 " + formatVersionLabel(utf8ToWide(g->availableUpdate.version)) + L"…";
  } else if (!g->availableUpdate.version.empty()) {
    updateLabel = L"发现新版本 " + formatVersionLabel(utf8ToWide(g->availableUpdate.version)) + L"…";
  }
  AppendMenuW(menu, MF_STRING, kTrayMenuUpdate, updateLabel.c_str());
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kTrayMenuExit, L"完全退出");
  POINT pt{};
  GetCursorPos(&pt);
  // Required so the menu dismisses when clicking elsewhere (Win32 tray-menu idiom).
  SetForegroundWindow(g->hwnd);
  TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, g->hwnd, nullptr);
  PostMessageW(g->hwnd, WM_NULL, 0, 0);
  DestroyMenu(menu);
}

void requestExit() {
  g->closeDialogOpen = false;
  g->updateDialogOpen = false;
  DestroyWindow(g->hwnd);
}

void minimizeToTray() {
  g->closeDialogOpen = false;
  g->updateDialogOpen = false;
  ShowWindow(g->hwnd, SW_HIDE);
  // Remind once per session that a staged update waits for exit (the tray menu keeps
  // showing it on every open, so repeating the balloon on each minimize would nag).
  if (!g->stagedUpdateVersion.empty() && !g->stagedUpdateReminded) {
    g->stagedUpdateReminded = true;
    showTrayBalloon(L"新版本 " + formatVersionLabel(g->stagedUpdateVersion) + L" 已就绪",
                    L"退出程序后会自动更新；也可在托盘右键菜单中查看。");
    return;
  }
  if (!g->firstTrayTipShown) {
    g->firstTrayTipShown = true;
    std::wstring balloon =
        isGlobalHotkeyActive()
            ? (L"已最小化到托盘。按 " +
               hotkeyToString(g->shortcuts[kScGlobalClipboard].mods,
                              g->shortcuts[kScGlobalClipboard].vk) +
               L" 可识别剪贴板图片。")
            : L"已最小化到托盘，右键托盘图标可随时唤起。";
    showTrayBalloon(L"表格识别工具", balloon);
  }
}

// ---------------------------------------------------------------------------
// Standalone Result Popup Window
// A separate top-level Fluent window (Mica/Acrylic + native rounded corners & shadow)
// that hosts the quick export chooser without bringing the hidden main window along.
// ---------------------------------------------------------------------------
constexpr float kPopupW = 420.0f;
constexpr float kPopupH = 372.0f;

void layoutResultPopup() {
  D2D1_RECT_F& er = g->popupRect;
  er = D2D1::RectF(0.0f, 0.0f, kPopupW, kPopupH);
  g->popupCloseBtn = D2D1::RectF(er.right - 46.0f, er.top, er.right, er.top + 38.0f);

  const float padX = 14.0f;
  g->popupInfoBarRect = D2D1::RectF(er.left + padX, er.top + 44.0f, er.right - padX, er.top + 80.0f);
  g->popupCardRect = D2D1::RectF(er.left + padX, er.top + 90.0f, er.right - padX, er.top + 310.0f);

  const float rowL = g->popupCardRect.left + 12.0f;
  const float rowR = g->popupCardRect.right - 12.0f;
  const float rowH = 50.0f;
  const float rowGap = 7.0f;
  const float rowStartY = g->popupCardRect.top + 45.0f;
  for (int i = 0; i < kExportOptionCount; ++i) {
    float top = rowStartY + (float)i * (rowH + rowGap);
    g->popupOptionRects[i] = D2D1::RectF(rowL, top, rowR, top + rowH);
  }

  const float bH = 34.0f;
  const float bW = 96.0f;
  const float bGap = 8.0f;
  const float bTop = g->popupCardRect.bottom + 12.0f;
  const float bRight = er.right - padX;
  g->popupConfirmBtn = D2D1::RectF(bRight - bW, bTop, bRight, bTop + bH);
  g->popupViewBtn =
      D2D1::RectF(g->popupConfirmBtn.left - bGap - bW, bTop, g->popupConfirmBtn.left - bGap,
                  bTop + bH);
}

D2D1_POINT_2F popupPxToDip(POINT pt) {
  float scale = g->popupSurface.dpi / 96.0f;
  return D2D1::Point2F(pt.x / scale, pt.y / scale);
}

void createCompDeviceResources(CompSurface& s) {
  if (s.dc) return;
  createDeviceResources();
  if (!g->d2dDevice || !g->dcompDevice || !g->dxgiFactory || !s.hwnd) return;
  g->d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &s.dc);
  if (!s.dc) return;
  s.dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  s.dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &s.brush);
  g->dcompDevice->CreateTargetForHwnd(s.hwnd, TRUE, &s.dcompTarget);
  g->dcompDevice->CreateVisual(&s.dcompVisual);
  if (s.dcompTarget) s.dcompTarget->SetRoot(s.dcompVisual);
}

void resizeCompSurface(CompSurface& s, UINT pxW, UINT pxH) {
  if (!s.dc || !s.dcompVisual || !g->dxgiFactory || pxW < 1 || pxH < 1) return;
  if (pxW == s.w && pxH == s.h && s.dpi == s.surfaceDpi && s.swapChain && s.bmp) return;

  s.dc->SetTarget(nullptr);
  release(s.bmp);

  if (!s.swapChain) {
    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = pxW;
    scDesc.Height = pxH;
    scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scDesc.Stereo = FALSE;
    scDesc.SampleDesc.Count = 1;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 2;
    scDesc.Scaling = DXGI_SCALING_STRETCH;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    scDesc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    if (FAILED(g->dxgiFactory->CreateSwapChainForComposition(g->dxgiDevice, &scDesc, nullptr,
                                                             &s.swapChain))) {
      return;
    }
    s.dcompVisual->SetContent(s.swapChain);
    g->dcompDevice->Commit();
  } else if (pxW != s.w || pxH != s.h) {
    if (FAILED(s.swapChain->ResizeBuffers(0, pxW, pxH, DXGI_FORMAT_B8G8R8A8_UNORM, 0))) {
      release(s.swapChain);
      s.w = s.h = 0;
      return;
    }
  }

  IDXGISurface* dxgiSurface = nullptr;
  if (SUCCEEDED(s.swapChain->GetBuffer(0, IID_PPV_ARGS(&dxgiSurface)))) {
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), s.dpi,
        s.dpi);
    s.dc->CreateBitmapFromDxgiSurface(dxgiSurface, props, &s.bmp);
    release(dxgiSurface);
  }
  if (s.bmp) {
    s.w = pxW;
    s.h = pxH;
    s.surfaceDpi = s.dpi;
  }
}

// Points the shared D2D drawing helpers (fillRound/drawText/…) at the given surface, runs the
// draw callback, then restores them. Returns false when the surface could not be drawn to.
template <typename DrawFn>
bool drawOnCompSurface(CompSurface& s, DrawFn&& draw) {
  createCompDeviceResources(s);
  if (!s.dc || !s.dcompVisual) return false;
  RECT rc{};
  GetClientRect(s.hwnd, &rc);
  UINT pxW = (UINT)std::max<LONG>(1, rc.right - rc.left);
  UINT pxH = (UINT)std::max<LONG>(1, rc.bottom - rc.top);
  resizeCompSurface(s, pxW, pxH);
  if (!s.bmp) return false;

  ID2D1DeviceContext* savedDc = g->dc;
  ID2D1SolidColorBrush* savedBrush = g->brush;
  D2D1_SIZE_F savedClient = g->clientDip;
  float savedDpi = g->dpi;
  g->dc = s.dc;
  g->brush = s.brush;
  float scale = s.dpi / 96.0f;
  g->clientDip = D2D1::SizeF(pxW / scale, pxH / scale);
  g->dpi = s.dpi;

  s.dc->SetTarget(s.bmp);
  s.dc->SetDpi(s.dpi, s.dpi);
  s.dc->BeginDraw();
  s.dc->SetTransform(D2D1::Matrix3x2F::Identity());
  s.dc->Clear(D2D1::ColorF(0, 0, 0, 0));
  draw();
  HRESULT hr = s.dc->EndDraw();
  s.dc->SetTarget(nullptr);

  g->dc = savedDc;
  g->brush = savedBrush;
  g->clientDip = savedClient;
  g->dpi = savedDpi;

  if (FAILED(hr)) {
    release(s.bmp);
    release(s.swapChain);
    s.w = s.h = 0;
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return false;
  }
  s.swapChain->Present(0, 0);
  return true;
}

void paintPopup() {
  drawOnCompSurface(g->popupSurface, [] {
    layoutResultPopup();
    paintResultPopup();
  });
}

void showResultPopupWindow() {
  if (!g->popupHwnd) return;
  g->popupSurface.dpi = (float)GetDpiForWindow(g->popupHwnd);
  if (g->popupSurface.dpi <= 0.0f) g->popupSurface.dpi = g->dpi;
  float scale = g->popupSurface.dpi / 96.0f;
  const int w = (int)std::lround(kPopupW * scale);
  const int h = (int)std::lround(kPopupH * scale);
  layoutResultPopup();

  // Center on the monitor under the cursor (or over the main window when it is visible).
  RECT anchor{};
  HMONITOR mon = nullptr;
  if (IsWindowVisible(g->hwnd) && !IsIconic(g->hwnd)) {
    GetWindowRect(g->hwnd, &anchor);
    mon = MonitorFromWindow(g->hwnd, MONITOR_DEFAULTTONEAREST);
  } else {
    POINT pt{};
    GetCursorPos(&pt);
    mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    if (GetMonitorInfoW(mon, &mi)) anchor = mi.rcWork;
  }
  MONITORINFO mi{sizeof(mi)};
  RECT work = anchor;
  if (GetMonitorInfoW(mon, &mi)) work = mi.rcWork;
  int x = work.left + ((work.right - work.left) - w) / 2;
  int y = work.top + ((work.bottom - work.top) - h) / 2;

  g->popupActive = true;
  applyPopupBackdrop();
  SetWindowPos(g->popupHwnd, HWND_TOP, x, y, w, h, SWP_SHOWWINDOW | SWP_FRAMECHANGED);
  SetForegroundWindow(g->popupHwnd);
  SetFocus(g->popupHwnd);
  InvalidateRect(g->popupHwnd, nullptr, FALSE);
}

LRESULT CALLBACK popupProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      BeginPaint(hwnd, &ps);
      paintPopup();
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_NCCALCSIZE:
      // Client area covers the whole window so DWM draws no system caption over Mica.
      return 0;
    case WM_ACTIVATE:
      g->popupActive = (LOWORD(wParam) != WA_INACTIVE);
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    case WM_SETTINGCHANGE:
      if (lParam && std::wstring(reinterpret_cast<const wchar_t*>(lParam)) == L"ImmersiveColorSet") {
        applyTheme(true);
      }
      return 0;
    case WM_DPICHANGED: {
      g->popupSurface.dpi = (float)HIWORD(wParam);
      const RECT* r = reinterpret_cast<const RECT*>(lParam);
      SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_MOUSEMOVE: {
      if (!g->popupTrackingMouse) {
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        g->popupTrackingMouse = true;
      }
      POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      D2D1_POINT_2F dp = popupPxToDip(pt);
      int h = hitExportDialogElement(dp.x, dp.y);
      bool dirty = (h != g->popupHot);
      g->popupHot = h;
      if (h >= kExpHitOptionBase && h < kExpHitOptionBase + kExportOptionCount) {
        int idx = h - kExpHitOptionBase;
        if (idx != g->popupSelected) {
          g->popupSelected = idx;
          dirty = true;
        }
      }
      if (dirty) InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_MOUSELEAVE: {
      g->popupTrackingMouse = false;
      if (g->popupHot != kExpHitNone) {
        g->popupHot = kExpHitNone;
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }
    case WM_LBUTTONDOWN: {
      POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      D2D1_POINT_2F dp = popupPxToDip(pt);
      int b = hitExportDialogElement(dp.x, dp.y);
      if (b != kExpHitNone) {
        g->popupDown = b;
        g->popupHot = b;
        if (b >= kExpHitOptionBase && b < kExpHitOptionBase + kExportOptionCount) {
          g->popupSelected = b - kExpHitOptionBase;
        }
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }
    case WM_LBUTTONUP: {
      POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      D2D1_POINT_2F dp = popupPxToDip(pt);
      int b = hitExportDialogElement(dp.x, dp.y);
      int down = g->popupDown;
      g->popupDown = kExpHitNone;
      ReleaseCapture();
      if (b != kExpHitNone && b == down) {
        if (b == kExpHitClose) {
          closeResultPopup();
        } else if (b == kExpHitViewResult) {
          closeResultPopup();
          showMainWindow();
        } else if (b == kExpHitConfirm) {
          executeExportDialogOption(g->popupSelected);
        } else if (b >= kExpHitOptionBase && b < kExpHitOptionBase + kExportOptionCount) {
          executeExportDialogOption(b - kExpHitOptionBase);
        }
      }
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_CAPTURECHANGED:
      g->popupDown = kExpHitNone;
      return 0;
    case WM_KEYDOWN: {
      if (wParam == VK_ESCAPE) {
        closeResultPopup();
      } else if (wParam == VK_UP) {
        g->popupSelected = (g->popupSelected + kExportOptionCount - 1) % kExportOptionCount;
        InvalidateRect(hwnd, nullptr, FALSE);
      } else if (wParam == VK_DOWN) {
        g->popupSelected = (g->popupSelected + 1) % kExportOptionCount;
        InvalidateRect(hwnd, nullptr, FALSE);
      } else if (wParam == VK_RETURN) {
        executeExportDialogOption(g->popupSelected);
      } else if (wParam >= '1' && wParam < (WPARAM)('1' + kExportOptionCount)) {
        executeExportDialogOption((int)(wParam - '1'));
      } else if (wParam >= VK_NUMPAD1 && wParam < (WPARAM)(VK_NUMPAD1 + kExportOptionCount)) {
        executeExportDialogOption((int)(wParam - VK_NUMPAD1));
      }
      return 0;
    }
    case WM_NCHITTEST: {
      // Any non-interactive region drags the popup; interactive buttons and option cards stay
      // in client area.
      POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      ScreenToClient(hwnd, &pt);
      D2D1_POINT_2F dp = popupPxToDip(pt);
      if (hitExportDialogElement(dp.x, dp.y) != kExpHitNone) return HTCLIENT;
      return HTCAPTION;
    }
    case WM_NCLBUTTONDBLCLK:
      return 0;  // the card body is a drag handle, not a maximize target
    case WM_SETCURSOR: {
      POINT pt{};
      GetCursorPos(&pt);
      ScreenToClient(hwnd, &pt);
      D2D1_POINT_2F dp = popupPxToDip(pt);
      SetCursor(hitExportDialogElement(dp.x, dp.y) ? LoadCursorW(nullptr, IDC_HAND)
                                                   : LoadCursorW(nullptr, IDC_ARROW));
      return TRUE;
    }
    case WM_CLOSE:
      closeResultPopup();
      return 0;
    case WM_DESTROY:
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void applyPopupBackdrop() {
  if (!g->popupHwnd) return;
  BOOL dark = g->dark ? TRUE : FALSE;
  DwmSetWindowAttribute(g->popupHwnd, kDwmUseImmersiveDarkMode, &dark, sizeof(dark));

  int corner = kCornerRound;
  DwmSetWindowAttribute(g->popupHwnd, kDwmWindowCornerPreference, &corner, sizeof(corner));

  int backdrop = kBackdropMica;
  HRESULT hr =
      DwmSetWindowAttribute(g->popupHwnd, kDwmSystemBackdropType, &backdrop, sizeof(backdrop));
  if (FAILED(hr)) {
    backdrop = kBackdropAcrylic;
    hr = DwmSetWindowAttribute(g->popupHwnd, kDwmSystemBackdropType, &backdrop, sizeof(backdrop));
  }
  g->popupMicaActive = SUCCEEDED(hr);
}

void createResultPopupWindow() {
  if (g->popupHwnd) return;
  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = popupProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kPopupClassName;
    RegisterClassExW(&wc);
    registered = true;
  }
  // Unowned top-level Fluent window: stays visible even while the main window is hidden in the
  // tray, avoids adding a second taskbar entry (WS_EX_TOOLWINDOW), and keeps WS_CAPTION so DWM
  // provides native Windows 11 rounded corners, drop shadow, and Mica/Acrylic backdrop while
  // WM_NCCALCSIZE removes the system title bar.
  g->popupHwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW, kPopupClassName,
                                 L"表格识别工具", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, 0, 0,
                                 10, 10, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!g->popupHwnd) return;
  g->popupSurface.hwnd = g->popupHwnd;
  g->popupSurface.dpi = (float)GetDpiForWindow(g->popupHwnd);
  if (g->popupSurface.dpi <= 0.0f) g->popupSurface.dpi = g->dpi;
  applyPopupBackdrop();
  SetWindowPos(g->popupHwnd, nullptr, 0, 0, 0, 0,
               SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void openCloseDialog() {
  if (g->closeDialogOpen) return;
  closeResultPopup();
  g->updateDialogOpen = false;
  g->closeDialogOpen = true;
  g->closeDialogHot = 0;
  g->closeDialogDown = 0;
  g->openCombo = -1;
  layoutUI();
  SetForegroundWindow(g->hwnd);
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void closeResultPopup() {
  if (!g->resultPopupOpen) return;
  g->resultPopupOpen = false;
  g->popupReturnToTray = false;
  g->popupHot = kExpHitNone;
  g->popupDown = kExpHitNone;
  if (g->popupHwnd) ShowWindow(g->popupHwnd, SW_HIDE);
  // Hand focus back to the main window when it is on screen; when the popup was summoned from
  // the tray and the main window is hidden, leave focus where it is.
  if (g->hwnd && IsWindowVisible(g->hwnd) && !IsIconic(g->hwnd)) SetForegroundWindow(g->hwnd);
}

void openResultPopup(bool returnToTray) {
  if (g->grid.empty()) return;
  g->closeDialogOpen = false;
  g->updateDialogOpen = false;
  if (g->settingsOpen) closeSettings();
  g->popupReturnToTray = returnToTray;
  g->popupHot = kExpHitNone;
  g->popupDown = kExpHitNone;
  g->popupSelected = 0;
  g->openCombo = -1;
  if (g->focusEdit >= 0) {
    g->controls[g->focusEdit].focused = false;
    g->focusEdit = -1;
    KillTimer(g->hwnd, kCaretTimerId);
  }
  createResultPopupWindow();
  if (!g->popupHwnd) {
    setInfoBar(InfoSeverity::Error, L"无法创建导出选项窗口，请使用工具栏中的导出按钮。");
    return;
  }
  g->resultPopupOpen = true;
  showResultPopupWindow();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void executeExportDialogOption(int idx) {
  if (idx < 0 || idx >= kExportOptionCount) return;
  const bool returnToTray = g->popupReturnToTray;
  closeResultPopup();
  switch (idx) {
    case kExportCopyTsv: {
      const bool copied = copyTableAsTsv();
      if (returnToTray) {
        ShowWindow(g->hwnd, SW_HIDE);
        if (copied)
          showTrayBalloon(L"表格已复制", L"已复制到剪贴板，可直接在 Excel / WPS 中粘贴。");
        else
          showTrayBalloon(L"复制失败", L"无法访问剪贴板。");
      }
      break;
    }
    case kExportSendWps:
      beginSendTableToWps(returnToTray);
      break;
    case kExportSaveXlsx:
      if (exportXlsxDialog() && returnToTray) {
        ShowWindow(g->hwnd, SW_HIDE);
      }
      break;
  }
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

// Convert the newest clipboard image to a table and prompt the user with the Fluent Quick
// Export modal when done. Works whether the window is shown or minimized to the tray.
void triggerClipboardToTable() {
  if (g->busy) {
    setInfoBar(InfoSeverity::Warning, L"正在识别中，请等待当前任务完成。");
    showTrayBalloon(L"正在识别", L"请等待当前任务完成后再试。");
    return;
  }
  std::wstring path, err;
  bool isTemp = false;
  if (!readClipboardImageToPath(path, isTemp, err)) {
    setInfoBar(InfoSeverity::Warning, err);
    showTrayBalloon(L"表格识别工具", err);
    return;
  }
  if (isTemp) {
    if (!g->tempClipboardFile.empty() && g->tempClipboardFile != path)
      DeleteFileW(g->tempClipboardFile.c_str());
    g->tempClipboardFile = path;
  }
  loadImageFromPath(path);
  if (g->imagePath != path) return;  // load failed; error already shown
  g->hotkeyTriggeredFromTray = (!IsWindowVisible(g->hwnd) || IsIconic(g->hwnd));
  g->showExportDialogAfterRun = true;
  startRecognition();
  if (!g->busy) {
    g->showExportDialogAfterRun = false;
    g->hotkeyTriggeredFromTray = false;
  } else {
    setInfoBar(InfoSeverity::Info,
               g->autoCopyTsvBackground ? L"正在识别剪贴板图片，完成后将自动复制表格 (TSV)…"
                              : L"正在识别剪贴板图片，完成后将弹出导出选项…");
  }
}

// ---------------------------------------------------------------------------
// Commands & Interactions
// ---------------------------------------------------------------------------
void onCommand(int id) {
  switch (id) {
    case kCtrlOpenImage:
      openImageDialog();
      break;
    case kCtrlPasteImage:
      pasteImageFromClipboard();
      break;
    case kCtrlClearImage:
      clearImage();
      break;
    case kCtrlCloudTokenSave: {
      Ctrl* edit = findCtrl(kCtrlCloudTokenEdit);
      if (!edit) break;
      if (!saveCloudToken(wideToUtf8(edit->text))) {
        setInfoBar(InfoSeverity::Error, L"Token 保存失败。");
      } else if (edit->text.empty()) {
        setInfoBar(InfoSeverity::Info, L"已清除云端 Token。");
      } else {
        setInfoBar(InfoSeverity::Success, L"云端 Token 已保存（DPAPI 加密）。");
      }
      break;
    }
    case kCtrlTencentSave: {
      Ctrl* idEdit = findCtrl(kCtrlTencentIdEdit);
      Ctrl* keyEdit = findCtrl(kCtrlTencentKeyEdit);
      const bool okId = idEdit && saveSecret(kTencentIdValue, wideToUtf8(idEdit->text));
      const bool okKey = keyEdit && saveSecret(kTencentKeyValue, wideToUtf8(keyEdit->text));
      if (!okId || !okKey) {
        setInfoBar(InfoSeverity::Error, L"腾讯云密钥保存失败。");
      } else if ((idEdit && idEdit->text.empty()) && (keyEdit && keyEdit->text.empty())) {
        setInfoBar(InfoSeverity::Info, L"已清除腾讯云密钥。");
      } else {
        setInfoBar(InfoSeverity::Success, L"腾讯云密钥已保存（DPAPI 加密）。");
      }
      break;
    }
    case kCtrlTablePrev:
    case kCtrlTableNext: {
      if (g->tables.size() > 1) {
        const int n = (int)g->tables.size();
        int next = g->activeTable + (id == kCtrlTableNext ? 1 : -1);
        next = (next % n + n) % n;
        activateTable(next);
      }
      break;
    }
    case kCtrlResetModels:
      for (Ctrl& c : g->controls) {
        if (c.kind == CtrlKind::Combo) c.sel = defaultChoiceIndex(c.items, c.itemCount);
      }
      g->tableAlgorithm = currentTableAlgorithm();
      g->vlmDevice = currentVlmDevice();
      g->ocrDevice = currentOcrDevice();
      saveHotkeySettings();
      syncControlStates();
      layoutUI();
      setInfoBar(InfoSeverity::Info, L"已恢复为推荐模型组合。");
      break;
    case kCtrlRunOrCancel:
      if (g->busy) cancelRecognition();
      else startRecognition();
      break;
    case kCtrlExportXlsx:
      exportXlsxDialog();
      break;
    case kCtrlCopyTable:
      copyTableAsTsv();
      break;
    case kCtrlSendToWps:
      beginSendTableToWps(false);
      break;
    case kCtrlZoomIn: {
      const D2D1_RECT_F& cv = g->layout.previewCanvas;
      const D2D1_RECT_F st = previewStageRect(cv);
      zoomPreviewAt(currentPreviewScale(cv) * 1.25f, (st.left + st.right) * 0.5f,
                    (st.top + st.bottom) * 0.5f);
      break;
    }
    case kCtrlZoomOut: {
      const D2D1_RECT_F& cv = g->layout.previewCanvas;
      const D2D1_RECT_F st = previewStageRect(cv);
      zoomPreviewAt(currentPreviewScale(cv) / 1.25f, (st.left + st.right) * 0.5f,
                    (st.top + st.bottom) * 0.5f);
      break;
    }
    case kCtrlZoom100: {
      const D2D1_RECT_F& cv = g->layout.previewCanvas;
      const D2D1_RECT_F st = previewStageRect(cv);
      zoomPreviewAt(1.0f, (st.left + st.right) * 0.5f, (st.top + st.bottom) * 0.5f);
      break;
    }
    case kCtrlZoomFit:
      g->previewFitMode = true;
      g->previewZoom = 1.0f;
      g->previewPanX = g->previewPanY = 0.0f;
      break;
    case kCtrlPdfPrev:
      navigatePdfPage(g->pdfCurrentPage - 1);
      break;
    case kCtrlPdfNext:
      navigatePdfPage(g->pdfCurrentPage + 1);
      break;
    case kCtrlPdfPageJump: {
      if (g->pdfPageCount > 1) {
        int target1Based = g->pdfCurrentPage + 1;
        if (promptPdfPageJumpDialog(g->hwnd, g->pdfCurrentPage + 1, g->pdfPageCount,
                                    &target1Based)) {
          navigatePdfPage(target1Based - 1);
        }
      }
      break;
    }
    case kCtrlPdfRangeCurrent: {
      if (g->pdfPageCount > 1) {
        const std::wstring curStr = std::to_wstring(g->pdfCurrentPage + 1);
        Ctrl* rangeEdit = findCtrl(kCtrlPdfRangeEdit);
        const std::wstring curText = rangeEdit ? trimWide(rangeEdit->text) : L"";
        const std::wstring nextText = (curText == curStr) ? L"" : curStr;
        if (rangeEdit) {
          rangeEdit->text = nextText;
          rangeEdit->caret = (int)rangeEdit->text.size();
        }
        g->pdfOpts.pageRange = wideToUtf8(nextText);
        syncControlStates();
      }
      break;
    }
    case kCtrlPdfChipTextLayer:
      g->pdfOpts.textLayer = !g->pdfOpts.textLayer;
      saveHotkeySettings();
      syncControlStates();
      break;
    case kCtrlPdfChipMerge:
      g->pdfOpts.mergePages = !g->pdfOpts.mergePages;
      saveHotkeySettings();
      syncControlStates();
      break;
    case kCtrlPdfChipStripNoise:
      g->pdfOpts.stripPageNoise = !g->pdfOpts.stripPageNoise;
      saveHotkeySettings();
      syncControlStates();
      break;
    case kCtrlTableZoomIn: {
      const D2D1_RECT_F& body = g->layout.tableBody;
      const float cx = (body.left + kGridGutterW + body.right - kGridSbSize) * 0.5f;
      const float cy = (body.top + kGridColHeaderH + body.bottom - kGridSbSize) * 0.5f;
      zoomTableAt(currentTableScale(body) * 1.15f, cx, cy);
      break;
    }
    case kCtrlTableZoomOut: {
      const D2D1_RECT_F& body = g->layout.tableBody;
      const float cx = (body.left + kGridGutterW + body.right - kGridSbSize) * 0.5f;
      const float cy = (body.top + kGridColHeaderH + body.bottom - kGridSbSize) * 0.5f;
      zoomTableAt(currentTableScale(body) / 1.15f, cx, cy);
      break;
    }
    case kCtrlTableZoom100: {
      const D2D1_RECT_F& body = g->layout.tableBody;
      const float cx = (body.left + kGridGutterW + body.right - kGridSbSize) * 0.5f;
      const float cy = (body.top + kGridColHeaderH + body.bottom - kGridSbSize) * 0.5f;
      zoomTableAt(1.0f, cx, cy);
      break;
    }
    case kCtrlTableZoomFit:
      if (!g->grid.empty()) {
        g->tableFitMode = true;
        g->tableZoom = computeTableFitScale(g->layout.tableBody);
        TableMetrics tm = computeTableMetrics(g->layout.tableBody);
        g->maxScrollX = tm.maxScrollX;
        g->maxScrollY = tm.maxScrollY;
        g->scrollX = 0.0f;
        g->scrollY = std::clamp(g->scrollY, 0.0f, g->maxScrollY);
      }
      break;
    case kCtrlEnhanceAuto:
      toggleAutoPreprocess();
      break;
    case kCtrlEnhanceClear:
      clearEnhanceOptions();
      break;
    case kCtrlToggleAutoCopy:
      toggleAutoCopyTsv();
      break;
    default:
      if (id >= kCtrlEnhanceChipBase && id < kCtrlEnhanceChipBase + kEnhanceItemCount) {
        toggleEnhanceOption(g->enhance.*(kEnhanceItems[id - kCtrlEnhanceChipBase].field));
      }
      break;
    case kCtrlThemeToggle:
      applyThemeMode(g->dark ? kThemeLight : kThemeDark, true);
      break;
    case kCtrlAbout:
      if (!g_config.githubOwner.empty() && !g_config.githubRepo.empty()) {
        const std::wstring url = L"https://github.com/" + utf8ToWide(g_config.githubOwner) +
                                 L"/" + utf8ToWide(g_config.githubRepo);
        ShellExecuteW(g->hwnd, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
      }
      break;
    case kCtrlCheckUpdate:
      if (g->updateDownloading) {
        g->updatePhase = UpdateDialogPhase::Downloading;
        openUpdateDialog();
      } else if (g->updateChecking) {
        g->updatePhase = UpdateDialogPhase::Checking;
        openUpdateDialog();
      } else if (!g->stagedUpdateVersion.empty()) {
        g->updatePhase = UpdateDialogPhase::Ready;
        openUpdateDialog();
      } else if (!g->availableUpdate.version.empty()) {
        g->updatePhase = UpdateDialogPhase::Available;
        openUpdateDialog();
      } else {
        startUpdateCheck(true);
      }
      break;
    case kCtrlSettings:
      openSettings();
      break;
    case kCtrlPinToggle:
      g->alwaysOnTop = !g->alwaysOnTop;
      SetWindowPos(g->hwnd, g->alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
      syncControlStates();
      break;
    case kCtrlInfoClose:
      clearInfoBar();
      break;
    case kCtrlInfoCopy:
      if (copyTextToClipboard(g->infoBar.message))
        setInfoBar(InfoSeverity::Success, L"错误信息已复制到剪贴板。");
      else
        setInfoBar(InfoSeverity::Error, L"复制失败：无法访问剪贴板。");
      break;
  }
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void onSelectComboItem(int comboIdx, int item) {
  if (comboIdx < 0 || comboIdx >= (int)g->controls.size()) return;
  Ctrl& c = g->controls[comboIdx];
  if (item < 0 || item >= c.itemCount) return;
  c.sel = item;
  if (c.id == kCtrlComboSource) {
    const std::wstring dir = c.items[item].dir;
    const bool tencent = dir.rfind(L"tencent-", 0) == 0;
    if (tencent) {
      Ctrl* idEdit = findCtrl(kCtrlTencentIdEdit);
      if (idEdit && idEdit->text.empty()) {
        idEdit->text = utf8ToWide(loadSecret(kTencentIdValue));
        if (idEdit->text.empty()) {
          const char* env = std::getenv("TENCENTCLOUD_SECRET_ID");
          if (env && *env) idEdit->text = utf8ToWide(env);
        }
        idEdit->caret = (int)idEdit->text.size();
      }
      Ctrl* keyEdit = findCtrl(kCtrlTencentKeyEdit);
      if (keyEdit && keyEdit->text.empty()) {
        keyEdit->text = utf8ToWide(loadSecret(kTencentKeyValue));
        if (keyEdit->text.empty()) {
          const char* env = std::getenv("TENCENTCLOUD_SECRET_KEY");
          if (env && *env) keyEdit->text = utf8ToWide(env);
        }
        keyEdit->caret = (int)keyEdit->text.size();
      }
      setInfoBar(InfoSeverity::Info,
                 L"腾讯云模式：图片将上传至腾讯云表格识别；请填写 SecretId / SecretKey。");
    } else if (dir != L"local") {
      if (Ctrl* edit = findCtrl(kCtrlCloudTokenEdit)) {
        if (edit->text.empty()) {
          edit->text = utf8ToWide(loadCloudToken());
          if (edit->text.empty()) {
            const char* env = std::getenv("PADDLEOCR_TOKEN");
            if (env && *env) edit->text = utf8ToWide(env);
          }
          edit->caret = (int)edit->text.size();
        }
      }
      setInfoBar(InfoSeverity::Info,
                 L"云端模式：图片将上传至百度 AI Studio；请在下方填写 Token。");
    } else {
      if (g->focusEdit >= 0) {
        g->controls[g->focusEdit].focused = false;
        g->focusEdit = -1;
        KillTimer(g->hwnd, kCaretTimerId);
      }
      setInfoBar(InfoSeverity::Info, L"已切换回本地模型。");
    }
    syncControlStates();
    layoutUI();
    InvalidateRect(g->hwnd, nullptr, FALSE);
  }
  if (c.id == kCtrlComboAlgorithm) {
    g->tableAlgorithm = dirToAlgorithm(c.items[item].dir);
    saveHotkeySettings();
    if (g->tableAlgorithm == tr::TableAlgorithm::MinerU) {
      setInfoBar(InfoSeverity::Info,
                 L"已切换至 MinerU v4.4.1 Basic 算法（PP-OCR + SLANet_plus / 有线表重建），同时支持图片与 PDF。");
    } else if (g->tableAlgorithm == tr::TableAlgorithm::MinerUStandard) {
      setInfoBar(InfoSeverity::Info,
                 L"已切换至 MinerU2.5-Pro Standard（电子 PDF 优先提取原生文本层表格，图片/扫描件走 VLM，支持 CPU/GPU）。");
    } else if (g->tableAlgorithm == tr::TableAlgorithm::MinerUAdvanced) {
      setInfoBar(InfoSeverity::Info,
                 L"已切换至 MinerU2.5-Pro Advanced（图片与 PDF 全部走 VLM 端到端识别，支持 CPU/GPU）。");
    } else {
      setInfoBar(InfoSeverity::Info, L"已切换至自研算法（PP-OCR + 单元格检测 + 网格重建）。");
    }
    syncControlStates();
    layoutUI();
    InvalidateRect(g->hwnd, nullptr, FALSE);
  }
  if (c.id == kCtrlComboVlmDevice) {
    g->vlmDevice = dirToVlmDevice(c.items[item].dir);
    saveHotkeySettings();
    if (g->vlmDevice == tr::VlmDevice::Cpu) {
      setInfoBar(InfoSeverity::Info, L"VLM 推理设备已切换为仅 CPU 模式。");
    } else if (g->vlmDevice == tr::VlmDevice::Gpu) {
      setInfoBar(InfoSeverity::Info, L"VLM 推理设备已切换为仅 GPU（CUDA / Vulkan）模式。");
    } else {
      setInfoBar(InfoSeverity::Info, L"VLM 推理设备已切换为自动模式（GPU 优先，不可用时自动回退 CPU）。");
    }
    InvalidateRect(g->hwnd, nullptr, FALSE);
  }
  if (c.id == kCtrlComboOcrDevice) {
    g->ocrDevice = dirToOcrDevice(c.items[item].dir);
    saveHotkeySettings();
    if (g->ocrDevice == tr::OcrDevice::Cpu) {
      setInfoBar(InfoSeverity::Info, L"PP-OCR / 表格模型推理设备已切换为仅 CPU 模式。");
    } else if (g->ocrDevice == tr::OcrDevice::Gpu) {
      setInfoBar(InfoSeverity::Info, L"PP-OCR / 表格模型推理设备已切换为仅 GPU（CUDA）模式。");
    } else {
      setInfoBar(InfoSeverity::Info, L"PP-OCR / 表格模型推理设备已切换为自动模式（CUDA 优先，不可用时自动回退 CPU）。");
    }
    InvalidateRect(g->hwnd, nullptr, FALSE);
  }
  if (c.id == kCtrlComboPreprocessMode) {
    const std::wstring& dir = c.items[item].dir;
    const bool keepOrient = g->enhance.autoOrient;
    if (dir == L"scan") {
      g->enhance = tr::EnhanceOptions::forPreset(tr::PreprocessMode::ScanPhoto, keepOrient);
      g->enhance.mode = tr::PreprocessMode::Manual;
      setInfoBar(InfoSeverity::Info,
                 L"已套用模板「扫描 / 拍照」（去留白 + 纠偏 + 二次精识），可直接点下方选项微调。");
    } else if (dir == L"interference") {
      g->enhance = tr::EnhanceOptions::forPreset(tr::PreprocessMode::Interference, keepOrient);
      g->enhance.mode = tr::PreprocessMode::Manual;
      setInfoBar(InfoSeverity::Info,
                 L"已套用模板「水印 / 红章」（去留白 + 去水印 + 二次精识），可直接点下方选项微调。");
    } else if (dir == L"dark") {
      g->enhance = tr::EnhanceOptions::forPreset(tr::PreprocessMode::DarkColor, keepOrient);
      g->enhance.mode = tr::PreprocessMode::Manual;
      setInfoBar(InfoSeverity::Info,
                 L"已套用模板「深色 / 彩底」（去留白 + 深色反色 + 彩色格线 + 二次精识），可直接点下方选项微调。");
    } else if (dir == L"low_quality") {
      g->enhance = tr::EnhanceOptions::forPreset(tr::PreprocessMode::LowQuality, keepOrient);
      g->enhance.mode = tr::PreprocessMode::Manual;
      setInfoBar(InfoSeverity::Info,
                 L"已套用模板「低质 / 模糊」（去噪点 + 褪色提对比 + 模糊锐化 + 纠偏 + 二次精识），可直接点下方选项微调。");
    } else if (dir == L"all") {
      g->enhance = tr::EnhanceOptions::allEnabled();
      g->enhance.autoOrient = keepOrient;
      setInfoBar(InfoSeverity::Info, L"已勾选全部 6 项图像增强开关，可直接点下方选项微调。");
    } else if (dir == L"none") {
      g->enhance = tr::EnhanceOptions{};
      g->enhance.autoOrient = keepOrient;
      setInfoBar(InfoSeverity::Info, L"已关闭全部图像增强开关（按原图默认识别）。");
    }
    saveHotkeySettings();
    syncControlStates();
    InvalidateRect(g->hwnd, nullptr, FALSE);
  }
  if (c.id == kCtrlComboDet && c.items[item].dir == L"PP-OCRv6_small_det") {
    setInfoBar(InfoSeverity::Warning, L"提示：PP-OCRv6_small_det 对小字号文本可能漏检，建议使用 medium_det。");
  }
}

// ---------------------------------------------------------------------------
// Window Procedure
// ---------------------------------------------------------------------------
LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_CREATE: {
      g->hwnd = hwnd;
      updateDpi(hwnd);
      g->dark = (g->themeMode == kThemeFollowSystem) ? systemUsesDarkMode()
                                                     : (g->themeMode == kThemeDark);
      g->theme = buildTheme(g->dark);
      createDeviceResources();
      createTextFormats();
      applyBackdrop();

      g->dropTarget = new FluentDropTarget();
      if (FAILED(RegisterDragDrop(hwnd, g->dropTarget))) {
        setInfoBar(InfoSeverity::Warning, L"拖放功能初始化失败，请改用「打开图片」按钮。");
      }

      RECT rc{};
      GetClientRect(hwnd, &rc);
      float scale = g->dpi / 96.0f;
      g->clientDip = D2D1::SizeF((rc.right - rc.left) / scale, (rc.bottom - rc.top) / scale);
      layoutUI();

      // The result popup lives in its own top-level window; create it up front (hidden) so the
      // first recognition can reveal it without a visible creation delay.
      createResultPopupWindow();

      // System tray + global hotkey (Ctrl+Win+V by default). Both stay live while the window is
      // hidden in the tray; the hotkey converts the newest clipboard image to a table.
      applyGlobalHotkey();
      addTrayIcon();
      if (!g->shortcuts[kScGlobalClipboard].empty() && !g->hotkeyRegistered) {
        setInfoBar(InfoSeverity::Warning,
                   L"全局快捷键 " +
                       hotkeyToString(g->shortcuts[kScGlobalClipboard].mods,
                                      g->shortcuts[kScGlobalClipboard].vk) +
                       L" 注册失败（可能已被其他程序占用），可在「设置 → 快捷键」中更换或清空。");
      }
      return 0;
    }

    case WM_CLOSE:
      // Never destroy directly: if a modal is open close it first, else follow closeAction.
      if (g->inputModal.open) {
        cancelInputModal();
        return 0;
      }
      if (g->settingsOpen) {
        closeSettings();
        return 0;
      }
      if (g->closeAction == kCloseMinimizeToTray) {
        minimizeToTray();
        return 0;
      }
      if (g->closeAction == kCloseExitDirect) {
        requestExit();
        return 0;
      }
      if (!g->closeDialogOpen) openCloseDialog();
      return 0;

    case WM_HOTKEY:
      if (wParam == kHotkeyId) {
        triggerClipboardToTable();
        return 0;
      }
      break;

    case WM_APP_ACTIVATE:
      // Another launch of the exe found us; surface the window (also when hidden in the tray).
      showMainWindow();
      return 0;

    case WM_APP_TRAY:
      switch (LOWORD(lParam)) {
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
          showMainWindow();
          break;
        case WM_RBUTTONUP:
        case WM_CONTEXTMENU:
          showTrayMenu();
          break;
      }
      return 0;

    case WM_COMMAND:
      switch (LOWORD(wParam)) {
        case kTrayMenuShow:
          showMainWindow();
          return 0;
        case kTrayMenuSettings:
          showMainWindow();
          openSettings();
          return 0;
        case kTrayMenuHotkey:
          triggerClipboardToTable();
          return 0;
        case kTrayMenuAutoCopyTsv:
          toggleAutoCopyTsvBackground();
          return 0;
        case kTrayMenuUpdate:
          showMainWindow();
          if (g->updateDownloading) {
            g->updatePhase = UpdateDialogPhase::Downloading;
            openUpdateDialog();
          } else if (g->updateChecking) {
            g->updatePhase = UpdateDialogPhase::Checking;
            openUpdateDialog();
          } else if (!g->stagedUpdateVersion.empty()) {
            g->updatePhase = UpdateDialogPhase::Ready;
            openUpdateDialog();
          } else if (!g->availableUpdate.version.empty()) {
            g->updatePhase = UpdateDialogPhase::Available;
            openUpdateDialog();
          } else {
            startUpdateCheck(true);
          }
          return 0;
        case kTrayMenuExit:
          requestExit();
          return 0;
      }
      break;

    case WM_GETMINMAXINFO: {
      auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
      float scale = g ? (g->dpi / 96.0f) : 1.0f;
      mmi->ptMinTrackSize.x = (LONG)(960.0f * scale);
      mmi->ptMinTrackSize.y = (LONG)(700.0f * scale);
      return 0;
    }

    case WM_ACTIVATE:
      g->windowActive = (LOWORD(wParam) != WA_INACTIVE);
      if (!g->windowActive && g->openCombo >= 0) g->openCombo = -1;
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;

    case WM_SIZE: {
      RECT rc{};
      GetClientRect(hwnd, &rc);
      float scale = g->dpi / 96.0f;
      g->clientDip = D2D1::SizeF((rc.right - rc.left) / scale, (rc.bottom - rc.top) / scale);
      g->openCombo = -1;
      layoutUI();
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_DPICHANGED: {
      updateDpi(hwnd);
      const RECT* r = reinterpret_cast<const RECT*>(lParam);
      SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
      layoutUI();
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_SETTINGCHANGE:
      if (lParam && std::wstring(reinterpret_cast<const wchar_t*>(lParam)) == L"ImmersiveColorSet") {
        applyTheme(true);
      }
      return 0;

    case WM_NCCALCSIZE: {
      // The client area covers the whole window so DWM has no frame strip to paint a
      // system caption into (it would otherwise ghost through the transparent Mica
      // background). Maximized windows are inflated past the work area by the frame,
      // so pull those edges back in.
      if (!wParam) return 0;
      if (IsZoomed(hwnd)) {
        RECT& r = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam)->rgrc[0];
        const int frameX = GetSystemMetrics(SM_CXSIZEFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
        const int frameY = GetSystemMetrics(SM_CYSIZEFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
        r.left += frameX;
        r.right -= frameX;
        r.top += frameY;
        r.bottom -= frameY;
      }
      return 0;
    }

    case WM_NCHITTEST: {
      POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      ScreenToClient(hwnd, &pt);
      D2D1_POINT_2F dp = clientPxToDip(pt);

      if (g->closeDialogOpen || g->updateDialogOpen || g->settingsOpen || g->inputModal.open)
        return HTCLIENT;  // modal: no drag / resize

      if (!IsZoomed(hwnd)) {
        const float border = 6.0f;
        bool top = dp.y < border;
        bool left = dp.x < border;
        bool right = dp.x >= g->clientDip.width - border;
        bool bottom = dp.y >= g->clientDip.height - border;
        if (top && left) return HTTOPLEFT;
        if (top && right) return HTTOPRIGHT;
        if (bottom && left) return HTBOTTOMLEFT;
        if (bottom && right) return HTBOTTOMRIGHT;
        if (top) return HTTOP;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
        if (bottom) return HTBOTTOM;
      }

      int cap = hitCaptionButton(dp.x, dp.y);
      if (cap == 2) return HTMAXBUTTON;
      if (cap != 0) return HTCLIENT;

      for (int id : {kCtrlAbout, kCtrlCheckUpdate, kCtrlSettings, kCtrlPinToggle, kCtrlThemeToggle}) {
        if (Ctrl* c = findCtrl(id)) {
          if (ptInRect(c->rect, dp.x, dp.y)) return HTCLIENT;
        }
      }
      if (dp.y < g->layout.titleBar.bottom && dp.y >= 0.0f) return HTCAPTION;
      return HTCLIENT;
    }

    case WM_NCMOUSEMOVE: {
      if (wParam == HTMAXBUTTON) {
        if (g->hotCaptionBtn != 2) {
          g->hotCaptionBtn = 2;
          InvalidateRect(hwnd, nullptr, FALSE);
        }
      } else if (g->hotCaptionBtn == 2) {
        g->hotCaptionBtn = 0;
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    case WM_NCLBUTTONDOWN:
      if (wParam == HTMAXBUTTON) return 0;
      return DefWindowProcW(hwnd, msg, wParam, lParam);

    case WM_NCLBUTTONUP:
      if (wParam == HTMAXBUTTON) {
        ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
        return 0;
      }
      return DefWindowProcW(hwnd, msg, wParam, lParam);

    case WM_NCMOUSELEAVE:
      if (g->hotCaptionBtn != 0) {
        g->hotCaptionBtn = 0;
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;

    case WM_PAINT: {
      PAINTSTRUCT ps{};
      BeginPaint(hwnd, &ps);
      paint();
      EndPaint(hwnd, &ps);
      return 0;
    }

    case WM_ERASEBKGND:
      return 1;

    case WM_TIMER:
      if (wParam == kAnimTimerId) {
        tickAnimations();
        return 0;
      }
      if (wParam == kCaretTimerId) {
        g->caretPhase = !g->caretPhase;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (wParam == kModelIdleTimerId) {
        // The worker has been joined by the time busy is false, so no run is using the
        // cached recognizer. Free its predictors and let the next run reload them.
        KillTimer(hwnd, kModelIdleTimerId);
        if (!g->busy) {
          std::lock_guard<std::mutex> lock(g->recMutex);
          if (g->cachedRec) g->cachedRec->releaseModels();
        }
        return 0;
      }
      break;

    case WM_MOUSEMOVE: {
      if (!g->trackingMouse) {
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        g->trackingMouse = true;
      }
      POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      D2D1_POINT_2F dp = clientPxToDip(pt);
      if (g->inputModal.open) {
        int h = hitInputModalElement(dp.x, dp.y);
        if (h != g->inputModal.hot) {
          g->inputModal.hot = h;
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }
      if (g->closeDialogOpen) {
        int h = hitCloseDialogButton(dp.x, dp.y);
        if (h != g->closeDialogHot) {
          g->closeDialogHot = h;
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }
      if (g->updateDialogOpen) {
        int h = hitUpdateDialogElement(dp.x, dp.y);
        if (h != g->updateDialogHot) {
          g->updateDialogHot = h;
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }
      if (g->settingsOpen) {
        int h = hitSettingsElement(dp.x, dp.y);
        if (h != g->settingsHot) {
          g->settingsHot = h;
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }
      bool dirty = false;

      if (g->splitterDragging) {
        const float leftX = g->layout.previewCard.left;
        const float rw = std::max(320.0f, (g->clientDip.width - 16.0f) - leftX);
        const float availW = std::max(1.0f, rw - 12.0f);
        g->splitRatio = std::clamp((dp.x - leftX - 6.0f) / availW, 0.25f, 0.72f);
        layoutUI();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }

      if (g->panningPreview) {
        float scale = g->dpi / 96.0f;
        g->previewPanX = g->panStartX + (pt.x - g->panStartPt.x) / scale;
        g->previewPanY = g->panStartY + (pt.y - g->panStartPt.y) / scale;
        clampPreviewPan();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }

      if (g->vThumbDown && g->maxScrollY > 0.5f) {
        const float trackTop = g->layout.tableBody.top + kGridColHeaderH + 2.0f;
        const float trackH =
            std::max(1.0f, (g->layout.tableBody.bottom - kGridSbSize - 2.0f) - trackTop);
        const float thumbH = g->vThumbRect.bottom - g->vThumbRect.top;
        float frac = (trackH > thumbH) ? ((dp.y - g->thumbDragOffset - trackTop) / (trackH - thumbH))
                                       : 0.0f;
        g->scrollY = std::clamp(frac * g->maxScrollY, 0.0f, g->maxScrollY);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }

      if (g->hThumbDown && g->maxScrollX > 0.5f) {
        const float trackL = g->layout.tableBody.left + kGridGutterW + 2.0f;
        const float trackW =
            std::max(1.0f, (g->layout.tableBody.right - kGridSbSize - 2.0f) - trackL);
        const float thumbW = g->hThumbRect.right - g->hThumbRect.left;
        float frac = (trackW > thumbW) ? ((dp.x - g->thumbDragOffset - trackL) / (trackW - thumbW))
                                       : 0.0f;
        g->scrollX = std::clamp(frac * g->maxScrollX, 0.0f, g->maxScrollX);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }

      if (g->openCombo >= 0) {
        int item = hitPopupItem(dp.x, dp.y);
        if (item != g->hotPopupItem) {
          g->hotPopupItem = item;
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }

      int cap = hitCaptionButton(dp.x, dp.y);
      if (cap != g->hotCaptionBtn) {
        g->hotCaptionBtn = cap;
        dirty = true;
      }

      bool spHot = ptInRect(g->layout.splitter, dp.x, dp.y);
      if (spHot != g->splitterHot) {
        g->splitterHot = spHot;
        dirty = true;
      }

      int ctrl = hitControl(dp.x, dp.y);
      if (ctrl != g->hotCtrl) {
        if (g->hotCtrl >= 0 && g->hotCtrl < (int)g->controls.size()) g->controls[g->hotCtrl].hot = false;
        g->hotCtrl = ctrl;
        if (g->hotCtrl >= 0) g->controls[g->hotCtrl].hot = true;
        ensureAnimTimer();
        dirty = true;
      }
      for (Ctrl& e : g->controls) {
        if (e.kind != CtrlKind::Edit) continue;
        bool eh = e.visible && e.enabled && e.revealable && !e.text.empty() &&
                  dp.x >= e.rect.right - 30.0f &&
                  dp.x <= e.rect.right && dp.y >= e.rect.top && dp.y <= e.rect.bottom;
        if (eh != e.eyeHot) {
          e.eyeHot = eh;
          dirty = true;
        }
      }

      bool vHot = ptInRect(D2D1::RectF(g->vThumbRect.left - 3, g->vThumbRect.top,
                                       g->vThumbRect.right + 3, g->vThumbRect.bottom),
                           dp.x, dp.y);
      bool hHot = ptInRect(D2D1::RectF(g->hThumbRect.left, g->hThumbRect.top - 3,
                                       g->hThumbRect.right, g->hThumbRect.bottom + 3),
                           dp.x, dp.y);
      if (vHot != g->vThumbHot || hHot != g->hThumbHot) {
        g->vThumbHot = vHot;
        g->hThumbHot = hHot;
        dirty = true;
      }

      bool dzHot = (ctrl < 0) && !g->previewBmp && !g->busy &&
                   ptInRect(g->layout.previewClickZone, dp.x, dp.y);
      if (dzHot != g->previewClickHot) {
        g->previewClickHot = dzHot;
        ensureAnimTimer();
        dirty = true;
      }

      int hRow = -1, hCol = -1;
      bool hitCell = hitTableCell(dp.x, dp.y, hRow, hCol);
      int newHoverRow = hitCell ? hRow : -1;
      int newHoverCol = hitCell ? hCol : -1;
      if (newHoverRow != g->hoverRow || newHoverCol != g->hoverCol) {
        g->hoverRow = newHoverRow;
        g->hoverCol = newHoverCol;
        dirty = true;
      }

      if (dirty) InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_MOUSELEAVE: {
      g->trackingMouse = false;
      bool dirty = false;
      if (g->inputModal.open && g->inputModal.hot != kInpHitNone) {
        g->inputModal.hot = kInpHitNone;
        dirty = true;
      }
      if (g->hotCtrl >= 0 && g->hotCtrl < (int)g->controls.size()) {
        g->controls[g->hotCtrl].hot = false;
        g->hotCtrl = -1;
        ensureAnimTimer();
        dirty = true;
      }
      for (Ctrl& e : g->controls) {
        if (e.kind == CtrlKind::Edit && e.eyeHot) {
          e.eyeHot = false;
          dirty = true;
        }
      }
      if (g->previewClickHot) {
        g->previewClickHot = false;
        ensureAnimTimer();
        dirty = true;
      }
      if (g->hotCaptionBtn != 0 || g->splitterHot || g->vThumbHot || g->hThumbHot ||
          g->hoverRow >= 0 || g->hoverCol >= 0) {
        g->hotCaptionBtn = 0;
        g->splitterHot = false;
        g->vThumbHot = false;
        g->hThumbHot = false;
        g->hoverRow = -1;
        g->hoverCol = -1;
        dirty = true;
      }
      if (dirty) InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_LBUTTONDOWN: {
      POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      D2D1_POINT_2F dp = clientPxToDip(pt);
      SetCapture(hwnd);

      if (g->inputModal.open) {
        auto& m = g->inputModal;
        int b = hitInputModalElement(dp.x, dp.y);
        if (b == kInpHitEdit) {
          m.selectAll = false;
          const std::wstring shown = m.masked ? std::wstring(m.text.size(), L'\x25CF') : m.text;
          const float eyeW = (m.revealable && !m.text.empty()) ? 30.0f : 0.0f;
          const float pad = 10.0f;
          const size_t curCaret = std::min<size_t>((size_t)std::max(0, m.caret), shown.size());
          const float curCaretX = textWidth(shown.substr(0, curCaret), g->fmtBody);
          const float textW = textWidth(shown, g->fmtBody);
          const float viewW = std::max(1.0f, (m.editRect.right - m.editRect.left) - 2.0f * pad - eyeW);
          const float scrollOff =
              textW > viewW ? std::clamp(curCaretX - viewW + 10.0f, 0.0f, textW - viewW) : 0.0f;
          const float relX = dp.x - (m.editRect.left + pad) + scrollOff;
          int bestPos = (int)shown.size();
          float bestDist = 1e9f;
          for (int k = 0; k <= (int)shown.size(); ++k) {
            float d = std::fabs(textWidth(shown.substr(0, (size_t)k), g->fmtBody) - relX);
            if (d < bestDist) {
              bestDist = d;
              bestPos = k;
            }
          }
          m.caret = bestPos;
          g->caretPhase = true;
          m.down = kInpHitEdit;
          m.hot = kInpHitEdit;
          InvalidateRect(hwnd, nullptr, FALSE);
        } else if (b != kInpHitNone) {
          m.down = b;
          m.hot = b;
          InvalidateRect(hwnd, nullptr, FALSE);
        } else if (!ptInRect(m.rect, dp.x, dp.y)) {
          cancelInputModal();
        }
        return 0;
      }
      if (g->closeDialogOpen) {
        int b = hitCloseDialogButton(dp.x, dp.y);
        if (b) {
          g->closeDialogDown = b;
          g->closeDialogHot = b;
          InvalidateRect(hwnd, nullptr, FALSE);
        } else if (!ptInRect(g->closeDialogRect, dp.x, dp.y)) {
          g->closeDialogOpen = false;
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }
      if (g->updateDialogOpen) {
        int b = hitUpdateDialogElement(dp.x, dp.y);
        if (b != kUpdHitNone) {
          g->updateDialogDown = b;
          g->updateDialogHot = b;
          InvalidateRect(hwnd, nullptr, FALSE);
        } else if (!ptInRect(g->updateDialogRect, dp.x, dp.y)) {
          closeUpdateDialog();
        }
        return 0;
      }
      if (g->settingsOpen) {
        if (!ptInRect(g->settingsRect, dp.x, dp.y)) {
          closeSettings();
          return 0;
        }
        int b = hitSettingsElement(dp.x, dp.y);
        if (b >= kSetHitFieldBase && b < kSetHitFieldBase + kShortcutCount) {
          int slot = b - kSetHitFieldBase;
          if (g->capturingSlot >= 0 && g->capturingSlot != slot) {
            cancelShortcutCapture();
          }
          g->capturingSlot = slot;
          g->capturingMods = 0;
          g->hotkeyError.clear();
          // Release the global hotkey while recording it so pressing the current combo arrives
          // as a normal key event instead of firing WM_HOTKEY.
          if (slot == kScGlobalClipboard && g->hotkeyRegistered) {
            UnregisterHotKey(hwnd, kHotkeyId);
            g->hotkeyRegistered = false;
          }
          SetFocus(hwnd);
        } else if (g->capturingSlot >= 0) {
          cancelShortcutCapture();
        }
        g->settingsDown = b;
        g->settingsHot = b;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }

      if (g->openCombo >= 0) {
        int item = hitPopupItem(dp.x, dp.y);
        if (item >= 0) {
          onSelectComboItem(g->openCombo, item);
          g->openCombo = -1;
          g->hotPopupItem = -1;
        } else if (hitControl(dp.x, dp.y) != g->openCombo) {
          g->openCombo = -1;
          g->hotPopupItem = -1;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }

      int cap = hitCaptionButton(dp.x, dp.y);
      if (cap == 3) {
        ReleaseCapture();
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        return 0;
      } else if (cap == 1) {
        ReleaseCapture();
        ShowWindow(hwnd, SW_MINIMIZE);
        return 0;
      }

      if (ptInRect(g->layout.splitter, dp.x, dp.y)) {
        g->splitterDragging = true;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }

      if (g->vThumbHot) {
        g->vThumbDown = true;
        g->thumbDragOffset = dp.y - g->vThumbRect.top;
        return 0;
      }
      if (g->hThumbHot) {
        g->hThumbDown = true;
        g->thumbDragOffset = dp.x - g->hThumbRect.left;
        return 0;
      }

      int ctrl = hitControl(dp.x, dp.y);
      if (g->focusEdit >= 0 && ctrl != g->focusEdit) {
        g->controls[g->focusEdit].focused = false;
        g->focusEdit = -1;
        KillTimer(hwnd, kCaretTimerId);
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      if (ctrl >= 0 && g->controls[ctrl].kind == CtrlKind::Edit && g->controls[ctrl].enabled) {
        Ctrl& e = g->controls[ctrl];
        if (e.revealable && !e.text.empty() && dp.x >= e.rect.right - 30.0f) {
          // Inline reveal glyph: toggle masking without stealing focus.
          e.masked = !e.masked;
          InvalidateRect(hwnd, nullptr, FALSE);
          ReleaseCapture();
          return 0;
        }
        g->focusEdit = ctrl;
        e.focused = true;
        const std::wstring shown = e.masked ? std::wstring(e.text.size(), L'\x25CF') : e.text;
        const float localX = dp.x - (e.rect.left + 10.0f);
        int best = 0;
        float bestDist = 1e9f;
        for (int k = 0; k <= (int)shown.size(); ++k) {
          float d = std::fabs(textWidth(shown.substr(0, k), g->fmtBody) - localX);
          if (d < bestDist) {
            bestDist = d;
            best = k;
          }
        }
        e.caret = best;
        g->caretPhase = true;
        SetTimer(hwnd, kCaretTimerId, 500, nullptr);
        SetFocus(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        ReleaseCapture();
        return 0;
      }
      if (ctrl >= 0 && g->controls[ctrl].enabled) {
        g->activeCtrl = ctrl;
        g->controls[ctrl].down = true;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }

      if (ptInRect(g->layout.previewCanvas, dp.x, dp.y)) {
        if (g->previewBmp) {
          if (ptInRect(g->layout.previewZoomDock, dp.x, dp.y) ||
              ptInRect(g->layout.previewPageDock, dp.x, dp.y)) {
            ReleaseCapture();
            return 0;
          }
          g->panningPreview = true;
          g->panStartPt = pt;
          g->panStartX = g->previewPanX;
          g->panStartY = g->previewPanY;
        } else if (!g->busy && ptInRect(g->layout.previewClickZone, dp.x, dp.y)) {
          ReleaseCapture();
          openImageDialog();
        }
        return 0;
      }

      int r = -1, c = -1;
      if (hitTableCell(dp.x, dp.y, r, c)) {
        g->selRow = r;
        g->selCol = c;
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }

    case WM_LBUTTONDBLCLK: {
      if (g->inputModal.open) {
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        D2D1_POINT_2F dp = clientPxToDip(pt);
        if (ptInRect(g->inputModal.editRect, dp.x, dp.y) && !g->inputModal.text.empty()) {
          g->inputModal.selectAll = true;
          g->inputModal.caret = (int)g->inputModal.text.size();
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }
      if (g->closeDialogOpen || g->updateDialogOpen || g->settingsOpen) return 0;
      POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      D2D1_POINT_2F dp = clientPxToDip(pt);
      if (ptInRect(g->layout.previewCanvas, dp.x, dp.y) && g->previewBmp) {
        if (ptInRect(g->layout.previewZoomDock, dp.x, dp.y) ||
            ptInRect(g->layout.previewPageDock, dp.x, dp.y)) return 0;
        if (g->previewFitMode) {
          float fitScale = computePreviewFitScale(g->layout.previewCanvas);
          float target = (fitScale < 0.95f) ? 1.0f : 2.0f;
          zoomPreviewAt(target, dp.x, dp.y);
          InvalidateRect(hwnd, nullptr, FALSE);
        } else {
          onCommand(kCtrlZoomFit);
        }
        return 0;
      }
      int r = -1, c = -1;
      if (hitTableCell(dp.x, dp.y, r, c) && c < (int)g->grid[r].size()) {
        std::wstring cellText = utf8ToWide(g->grid[r][c]);
        if (cellText.empty())
          setInfoBar(InfoSeverity::Info, L"该单元格为空。");
        else if (copyTextToClipboard(cellText))
          setInfoBar(InfoSeverity::Success, L"已复制单元格内容：" + cellText);
        else
          setInfoBar(InfoSeverity::Error, L"复制失败：无法访问剪贴板。");
        return 0;
      }
      return 0;
    }

    case WM_LBUTTONUP: {
      if (g->inputModal.open) {
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        D2D1_POINT_2F dp = clientPxToDip(pt);
        auto& m = g->inputModal;
        int b = hitInputModalElement(dp.x, dp.y);
        int down = m.down;
        m.down = kInpHitNone;
        ReleaseCapture();
        if (b != kInpHitNone && b == down) {
          if (b == kInpHitClose || b == kInpHitSecondary) {
            cancelInputModal();
          } else if (b == kInpHitPrimary) {
            confirmInputModal();
          } else if (b == kInpHitReveal) {
            m.masked = !m.masked;
          }
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (g->closeDialogOpen) {
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        D2D1_POINT_2F dp = clientPxToDip(pt);
        int b = hitCloseDialogButton(dp.x, dp.y);
        int down = g->closeDialogDown;
        g->closeDialogDown = 0;
        ReleaseCapture();
        if (b && b == down) {
          if (b == 1) {
            minimizeToTray();
          } else if (b == 2) {
            requestExit();
            return 0;
          } else if (b == 3) {
            g->closeDialogOpen = false;
          }
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (g->updateDialogOpen) {
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        D2D1_POINT_2F dp = clientPxToDip(pt);
        int b = hitUpdateDialogElement(dp.x, dp.y);
        int down = g->updateDialogDown;
        g->updateDialogDown = kUpdHitNone;
        ReleaseCapture();
        if (b != kUpdHitNone && b == down) {
          if (b == kUpdHitClose) {
            closeUpdateDialog();
          } else if (b == kUpdHitLink) {
            openReleaseNotesPage();
          } else if (b == kUpdHitPrimary) {
            switch (g->updatePhase) {
              case UpdateDialogPhase::Available:
                startUpdateDownload();
                break;
              case UpdateDialogPhase::Ready:
                triggerRestartToUpdate();
                return 0;
              case UpdateDialogPhase::Error:
                if (!g->availableUpdate.version.empty())
                  startUpdateDownload();
                else
                  startUpdateCheck(true);
                break;
              default:
                closeUpdateDialog();
                break;
            }
          } else if (b == kUpdHitSecondary) {
            if (g->updatePhase == UpdateDialogPhase::Downloading) {
              cancelUpdateDownload();
            } else {
              closeUpdateDialog();
            }
          }
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (g->settingsOpen) {
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        D2D1_POINT_2F dp = clientPxToDip(pt);
        int b = hitSettingsElement(dp.x, dp.y);
        int down = g->settingsDown;
        g->settingsDown = kSetHitNone;
        ReleaseCapture();
        if (b != kSetHitNone && b == down) {
          if (b >= kSetHitTabBase && b < kSetHitTabBase + kSettingsTabCount) {
            int nextTab = b - kSetHitTabBase;
            if (nextTab != g->settingsTab) {
              cancelShortcutCapture();
              g->settingsTab = nextTab;
            }
          } else if (b == kSetHitResetAll) {
            resetCurrentSettingsTab();
          } else if (b == kSetHitEnhanceCrop) {
            toggleEnhanceOption(g->enhance.cropMargins);
          } else if (b == kSetHitEnhanceInvert) {
            toggleEnhanceOption(g->enhance.invertDarkMode);
          } else if (b == kSetHitEnhanceDeskew) {
            toggleEnhanceOption(g->enhance.deskew);
          } else if (b == kSetHitEnhanceRefine) {
            toggleEnhanceOption(g->enhance.refineLowConf);
          } else if (b == kSetHitEnhanceColorRules) {
            toggleEnhanceOption(g->enhance.colorRules);
          } else if (b == kSetHitEnhanceWatermark) {
            toggleEnhanceOption(g->enhance.removeWatermark);
          } else if (b == kSetHitPdfTextLayer) {
            g->pdfOpts.textLayer = !g->pdfOpts.textLayer;
            saveHotkeySettings();
            syncControlStates();
          } else if (b == kSetHitPdfMergePages) {
            g->pdfOpts.mergePages = !g->pdfOpts.mergePages;
            saveHotkeySettings();
            syncControlStates();
          } else if (b == kSetHitPdfStripNoise) {
            g->pdfOpts.stripPageNoise = !g->pdfOpts.stripPageNoise;
            saveHotkeySettings();
            syncControlStates();
          } else if (b >= kSetHitPdfDpiBase && b < kSetHitPdfDpiBase + 3) {
            g->pdfOpts.dpi = segIndexToPdfDpi(b - kSetHitPdfDpiBase);
            saveHotkeySettings();
          } else if (b == kSetHitAutoCopyTsv) {
            toggleAutoCopyTsv();
          } else if (b == kSetHitAutoCopyTsvBackground) {
            toggleAutoCopyTsvBackground();
          } else if (b == kSetHitAutoRecognize) {
            toggleAutoRecognize();
          } else if (b == kSetHitXlsxSmartTypes) {
            g->xlsxSmartTypes = !g->xlsxSmartTypes;
            saveHotkeySettings();
          } else if (b == kSetHitXlsxVisualStyle) {
            g->xlsxVisualStyle = !g->xlsxVisualStyle;
            saveHotkeySettings();
          } else if (b == kSetHitAutoCheckUpdate) {
            g->autoCheckUpdate = !g->autoCheckUpdate;
            saveHotkeySettings();
          } else if (b >= kSetHitCloseActionBase && b < kSetHitCloseActionBase + 3) {
            g->closeAction = b - kSetHitCloseActionBase;
            saveHotkeySettings();
          } else if (b >= kSetHitThemeModeBase && b < kSetHitThemeModeBase + 3) {
            applyThemeMode(b - kSetHitThemeModeBase, true);
          } else if (b >= kSetHitCachePolicyBase && b < kSetHitCachePolicyBase + 3) {
            g->modelCachePolicy = b - kSetHitCachePolicyBase;
            saveHotkeySettings();
            applyModelCachePolicyAfterRun();
          } else if (b >= kSetHitClearBase && b < kSetHitClearBase + kShortcutCount) {
            clearShortcut(b - kSetHitClearBase);
          } else if (b == kSetHitDone || b == kSetHitClose) {
            closeSettings();
            return 0;
          }
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      int ctrl = g->activeCtrl;
      bool wasAuxDrag = g->splitterDragging || g->panningPreview || g->vThumbDown || g->hThumbDown;
      g->activeCtrl = -1;
      g->splitterDragging = false;
      g->panningPreview = false;
      g->vThumbDown = false;
      g->hThumbDown = false;
      ReleaseCapture();

      if (wasAuxDrag) {
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (ctrl >= 0 && ctrl < (int)g->controls.size()) {
        g->controls[ctrl].down = false;
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        D2D1_POINT_2F dp = clientPxToDip(pt);
        if (hitControl(dp.x, dp.y) == ctrl) {
          if (g->controls[ctrl].kind == CtrlKind::Combo) {
            g->openCombo = (g->openCombo == ctrl) ? -1 : ctrl;
            g->hotPopupItem = -1;
            g->comboScrollY = 0.0f;
            if (g->openCombo >= 0 && g->controls[ctrl].sel > 4) {
              g->comboScrollY = std::max(0.0f, (g->controls[ctrl].sel - 3) * 34.0f);
            }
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
      g->closeDialogDown = 0;
      g->popupDown = kExpHitNone;
      g->settingsDown = kSetHitNone;
      g->splitterDragging = false;
      g->panningPreview = false;
      g->vThumbDown = false;
      g->hThumbDown = false;
      for (Ctrl& c : g->controls) c.down = false;
      return 0;

    case WM_MOUSEWHEEL: {
      if (g->closeDialogOpen || g->updateDialogOpen || g->settingsOpen || g->inputModal.open)
        return 0;
      POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      ScreenToClient(hwnd, &pt);
      D2D1_POINT_2F dp = clientPxToDip(pt);
      int delta = GET_WHEEL_DELTA_WPARAM(wParam);

      if (g->openCombo >= 0 && ptInRect(g->layout.comboPopup, dp.x, dp.y)) {
        if (g->comboMaxScrollY > 0.5f) {
          float step = (delta > 0 ? -1.0f : 1.0f) * 68.0f;
          g->comboScrollY = std::clamp(g->comboScrollY + step, 0.0f, g->comboMaxScrollY);
          g->hotPopupItem = hitPopupItem(dp.x, dp.y);
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }

      if (g->previewBmp && ptInRect(g->layout.previewCanvas, dp.x, dp.y)) {
        if (g->pdfPageCount > 1 && (GetKeyState(VK_SHIFT) & 0x8000)) {
          navigatePdfPage(g->pdfCurrentPage + (delta > 0 ? -1 : 1));
          return 0;
        }
        float factor = (delta > 0) ? 1.15f : (1.0f / 1.15f);
        zoomPreviewAt(currentPreviewScale(g->layout.previewCanvas) * factor, dp.x, dp.y);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }

      if (!g->grid.empty() && ptInRect(g->layout.tableCard, dp.x, dp.y)) {
        if (!g->busy && (GetKeyState(VK_CONTROL) & 0x8000)) {
          float factor = (delta > 0) ? 1.15f : (1.0f / 1.15f);
          zoomTableAt(currentTableScale(g->layout.tableBody) * factor, dp.x, dp.y);
        } else {
          float step = (delta > 0 ? -1.0f : 1.0f) * 64.0f;
          if (GetKeyState(VK_SHIFT) & 0x8000) {
            g->scrollX = std::clamp(g->scrollX + step, 0.0f, g->maxScrollX);
          } else {
            g->scrollY = std::clamp(g->scrollY + step, 0.0f, g->maxScrollY);
          }
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      return 0;
    }

    case WM_CHAR: {
      if (g->inputModal.open) {
        auto& m = g->inputModal;
        wchar_t ch = (wchar_t)wParam;
        bool acceptChar = m.numericOnly ? (ch >= L'0' && ch <= L'9')
                                        : (ch >= 0x20 && ch != 0x7F);
        if (acceptChar) {
          if (m.selectAll) {
            m.text.clear();
            m.caret = 0;
            m.selectAll = false;
          }
          m.text.insert((size_t)std::clamp(m.caret, 0, (int)m.text.size()), 1, ch);
          m.caret = std::min((int)m.text.size(), m.caret + 1);
          if (!m.errorMsg.empty()) {
            m.errorMsg.clear();
            layoutModals();
          }
          g->caretPhase = true;
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }
      if (g->focusEdit >= 0 && g->focusEdit < (int)g->controls.size() &&
          g->controls[g->focusEdit].enabled) {
        Ctrl& e = g->controls[g->focusEdit];
        wchar_t ch = (wchar_t)wParam;
        if (e.id == kCtrlPdfRangeEdit) {
          if (ch == L'，' || ch == L'、') ch = L',';
          else if (ch == L'—' || ch == L'–' || ch == L'～' || ch == L'~') ch = L'-';
          if ((ch >= L'0' && ch <= L'9') || ch == L'-' || ch == L',' || ch == L' ') {
            e.text.insert(e.caret, 1, ch);
            e.caret++;
            g->pdfOpts.pageRange = wideToUtf8(trimWide(e.text));
            syncControlStates();
            g->caretPhase = true;
            InvalidateRect(hwnd, nullptr, FALSE);
          }
          return 0;
        }
        if (ch >= 0x20 && ch < 0x7F) {
          e.text.insert(e.caret, 1, ch);
          e.caret++;
          g->caretPhase = true;
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }
      break;
    }

    case WM_KILLFOCUS:
      if (g->focusEdit >= 0) {
        g->controls[g->focusEdit].focused = false;
        g->focusEdit = -1;
        KillTimer(hwnd, kCaretTimerId);
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      if (g->settingsOpen && g->capturingSlot >= 0) {
        cancelShortcutCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;

    case WM_KEYUP:
    case WM_SYSKEYUP: {
      if (g->settingsOpen && g->capturingSlot >= 0) {
        UINT mods = currentModifiers();
        if (mods != g->capturingMods) {
          g->capturingMods = mods;
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }
      break;
    }

    case WM_SYSKEYDOWN:
    case WM_KEYDOWN: {
      if (g->inputModal.open) {
        auto& m = g->inputModal;
        bool ctrlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (wParam == VK_ESCAPE) {
          cancelInputModal();
          return 0;
        }
        if (wParam == VK_RETURN) {
          confirmInputModal();
          return 0;
        }
        if (msg == WM_SYSKEYDOWN) return 0;
        bool edited = false;
        if (wParam == VK_BACK) {
          if (m.selectAll) {
            m.text.clear();
            m.caret = 0;
            m.selectAll = false;
            edited = true;
          } else if (m.caret > 0) {
            m.text.erase((size_t)(m.caret - 1), 1);
            m.caret--;
            edited = true;
          }
        } else if (wParam == VK_DELETE) {
          if (m.selectAll) {
            m.text.clear();
            m.caret = 0;
            m.selectAll = false;
            edited = true;
          } else if (m.caret < (int)m.text.size()) {
            m.text.erase((size_t)m.caret, 1);
            edited = true;
          }
        } else if (wParam == VK_LEFT) {
          m.selectAll = false;
          if (m.caret > 0) m.caret--;
        } else if (wParam == VK_RIGHT) {
          m.selectAll = false;
          if (m.caret < (int)m.text.size()) m.caret++;
        } else if (wParam == VK_HOME) {
          m.selectAll = false;
          m.caret = 0;
        } else if (wParam == VK_END) {
          m.selectAll = false;
          m.caret = (int)m.text.size();
        } else if (ctrlDown && wParam == 'A') {
          m.selectAll = !m.text.empty();
          m.caret = (int)m.text.size();
        } else if (ctrlDown && wParam == 'C') {
          if (!m.masked && !m.text.empty()) copyTextToClipboard(m.text);
        } else if (ctrlDown && wParam == 'V') {
          std::wstring clip;
          if (OpenClipboard(hwnd)) {
            if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
              if (auto* p = (const wchar_t*)GlobalLock(h)) {
                clip = p;
                GlobalUnlock(h);
              }
            }
            CloseClipboard();
          }
          if (!clip.empty()) {
            if (m.selectAll) {
              m.text.clear();
              m.caret = 0;
              m.selectAll = false;
            }
            for (wchar_t ch : clip) {
              bool ok = m.numericOnly ? (ch >= L'0' && ch <= L'9')
                                      : (ch >= 0x20 && ch != 0x7F);
              if (ok) {
                m.text.insert((size_t)std::clamp(m.caret, 0, (int)m.text.size()), 1, ch);
                m.caret++;
                edited = true;
              }
            }
          }
        }
        if (edited && !m.errorMsg.empty()) {
          m.errorMsg.clear();
          layoutModals();
        }
        m.caret = std::clamp(m.caret, 0, (int)m.text.size());
        g->caretPhase = true;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (g->closeDialogOpen) {
        if (wParam == VK_ESCAPE) {
          g->closeDialogOpen = false;
          InvalidateRect(hwnd, nullptr, FALSE);
        } else if (wParam == VK_RETURN) {
          minimizeToTray();
        }
        return 0;
      }
      if (g->updateDialogOpen) {
        if (wParam == VK_ESCAPE) {
          closeUpdateDialog();
        } else if (wParam == VK_RETURN) {
          if (g->updatePhase == UpdateDialogPhase::Available) {
            startUpdateDownload();
          } else if (g->updatePhase == UpdateDialogPhase::Ready) {
            triggerRestartToUpdate();
            return 0;
          } else if (g->updatePhase == UpdateDialogPhase::Error) {
            if (!g->availableUpdate.version.empty())
              startUpdateDownload();
            else
              startUpdateCheck(true);
          } else {
            closeUpdateDialog();
          }
        }
        return 0;
      }
      if (g->settingsOpen) {
        if (g->capturingSlot >= 0) {
          UINT vk = resolveVirtualKey(wParam, lParam);
          UINT mods = currentModifiers();
          if (vk == VK_ESCAPE && mods == 0) {
            cancelShortcutCapture();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
          }
          if ((vk == VK_BACK || vk == VK_DELETE) && mods == 0) {
            // Backspace/Delete leaves the shortcut empty (disabled).
            clearShortcut(g->capturingSlot);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
          }
          if (isModifierVk(vk)) {
            if (mods != g->capturingMods) {
              g->capturingMods = mods;
              InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;  // live modifier preview while waiting for the primary key
          }
          if (!isValidShortcutVk(vk)) {
            return 0;  // ignore unresolved IME/packet events
          }
          commitCapturedShortcut(g->capturingSlot, mods, vk);
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        if (wParam == VK_ESCAPE || wParam == VK_RETURN) {
          closeSettings();
          return 0;
        }
        return 0;
      }
      bool ctrlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      if (msg != WM_SYSKEYDOWN && g->focusEdit >= 0 && g->focusEdit < (int)g->controls.size() &&
          g->controls[g->focusEdit].enabled) {
        Ctrl& e = g->controls[g->focusEdit];
        bool handled = true;
        if (wParam == VK_BACK) {
          if (e.caret > 0) {
            e.text.erase(e.caret - 1, 1);
            e.caret--;
          }
        } else if (wParam == VK_DELETE) {
          if (e.caret < (int)e.text.size()) e.text.erase(e.caret, 1);
        } else if (wParam == VK_LEFT) {
          if (e.caret > 0) e.caret--;
        } else if (wParam == VK_RIGHT) {
          if (e.caret < (int)e.text.size()) e.caret++;
        } else if (wParam == VK_HOME) {
          e.caret = 0;
        } else if (wParam == VK_END) {
          e.caret = (int)e.text.size();
        } else if (wParam == VK_RETURN) {
          if (e.id == kCtrlPdfRangeEdit) {
            g->pdfOpts.pageRange = wideToUtf8(trimWide(e.text));
            e.focused = false;
            g->focusEdit = -1;
            KillTimer(hwnd, kCaretTimerId);
            syncControlStates();
          } else {
            onCommand(e.id == kCtrlTencentIdEdit || e.id == kCtrlTencentKeyEdit
                          ? kCtrlTencentSave
                          : kCtrlCloudTokenSave);
          }
        } else if (wParam == VK_ESCAPE) {
          if (e.id == kCtrlPdfRangeEdit) {
            e.text = utf8ToWide(g->pdfOpts.pageRange);
          } else if (e.id == kCtrlTencentIdEdit || e.id == kCtrlTencentKeyEdit) {
            const bool isId = e.id == kCtrlTencentIdEdit;
            e.text = utf8ToWide(loadSecret(isId ? kTencentIdValue : kTencentKeyValue));
            if (e.text.empty()) {
              const char* env =
                  std::getenv(isId ? "TENCENTCLOUD_SECRET_ID" : "TENCENTCLOUD_SECRET_KEY");
              if (env && *env) e.text = utf8ToWide(env);
            }
          } else {
            e.text = utf8ToWide(loadCloudToken());
            if (e.text.empty()) {
              const char* env = std::getenv("PADDLEOCR_TOKEN");
              if (env && *env) e.text = utf8ToWide(env);
            }
          }
          e.caret = (int)e.text.size();
          e.focused = false;
          g->focusEdit = -1;
          KillTimer(hwnd, kCaretTimerId);
          if (e.id == kCtrlPdfRangeEdit) syncControlStates();
        } else if (ctrlDown && wParam == 'V') {
          std::wstring clip;
          if (OpenClipboard(hwnd)) {
            if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
              if (auto* p = (const wchar_t*)GlobalLock(h)) {
                clip = p;
                GlobalUnlock(h);
              }
            }
            CloseClipboard();
          }
          for (wchar_t ch : clip) {
            if (ch >= 0x20 && ch < 0x7F) {
              e.text.insert(e.caret, 1, ch);
              e.caret++;
            }
          }
        } else if (ctrlDown && wParam == 'C') {
          if (!e.text.empty() && !copyTextToClipboard(e.text))
            setInfoBar(InfoSeverity::Error, L"复制失败：无法访问剪贴板。");
        } else {
          handled = false;
        }
        if (handled) {
          if (e.id == kCtrlPdfRangeEdit &&
              (wParam == VK_BACK || wParam == VK_DELETE || (ctrlDown && wParam == 'V'))) {
            g->pdfOpts.pageRange = wideToUtf8(trimWide(e.text));
            syncControlStates();
          }
          e.caret = std::clamp(e.caret, 0, (int)e.text.size());
          g->caretPhase = true;
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
      }
      UINT vk = resolveVirtualKey(wParam, lParam);
      UINT mods = currentModifiers();
      if (g->shortcuts[kScCancelOrClose].matches(mods, vk)) {
        if (g->openCombo >= 0) {
          g->openCombo = -1;
          InvalidateRect(hwnd, nullptr, FALSE);
        } else if (g->busy) {
          cancelRecognition();
        } else if (g->selRow >= 0) {
          g->selRow = g->selCol = -1;
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }
      if (g->shortcuts[kScStartRec].matches(mods, vk)) {
        if (!g->busy && !g->imagePath.empty()) startRecognition();
        return 0;
      }
      if (g->shortcuts[kScOpenImage].matches(mods, vk)) {
        if (!g->busy) openImageDialog();
        return 0;
      }
      if (g->shortcuts[kScFocusToken].matches(mods, vk)) {
        if (!g->busy) {
          for (int i = 0; i < (int)g->controls.size(); ++i) {
            Ctrl& c = g->controls[i];
            if ((c.id == kCtrlCloudTokenEdit || c.id == kCtrlTencentIdEdit) && c.visible &&
                c.enabled) {
              g->focusEdit = i;
              c.focused = true;
              c.caret = (int)c.text.size();
              g->caretPhase = true;
              SetTimer(hwnd, kCaretTimerId, 500, nullptr);
              SetFocus(hwnd);
              InvalidateRect(hwnd, nullptr, FALSE);
              break;
            }
          }
        }
        return 0;
      }
      if (g->shortcuts[kScPasteImage].matches(mods, vk)) {
        if (!g->busy) pasteImageFromClipboard();
        return 0;
      }
      if (g->shortcuts[kScExportXlsx].matches(mods, vk)) {
        if (!g->busy && !g->grid.empty()) exportXlsxDialog();
        return 0;
      }
      if (g->shortcuts[kScCopyResult].matches(mods, vk)) {
        if (!g->grid.empty()) {
          if (g->selRow >= 0 && g->selRow < (int)g->grid.size() && g->selCol >= 0 &&
              g->selCol < (int)g->grid[g->selRow].size()) {
            std::wstring text = utf8ToWide(g->grid[g->selRow][g->selCol]);
            if (text.empty())
              setInfoBar(InfoSeverity::Info, L"该单元格为空。");
            else if (copyTextToClipboard(text))
              setInfoBar(InfoSeverity::Success, L"已复制单元格内容：" + text);
            else
              setInfoBar(InfoSeverity::Error, L"复制失败：无法访问剪贴板。");
          } else {
            copyTableAsTsv();
          }
        }
        return 0;
      }
      if (mods == 0 && g->pdfPageCount > 1) {
        if (vk == VK_PRIOR || (g->grid.empty() && vk == VK_LEFT)) {
          navigatePdfPage(g->pdfCurrentPage - 1);
          return 0;
        }
        if (vk == VK_NEXT || (g->grid.empty() && vk == VK_RIGHT)) {
          navigatePdfPage(g->pdfCurrentPage + 1);
          return 0;
        }
      }
      if (!g->busy && !g->grid.empty()) {
        if ((mods == MOD_CONTROL || mods == (MOD_CONTROL | MOD_SHIFT)) &&
            (vk == VK_OEM_PLUS || vk == VK_ADD)) {
          onCommand(kCtrlTableZoomIn);
          return 0;
        }
        if (mods == MOD_CONTROL && (vk == VK_OEM_MINUS || vk == VK_SUBTRACT)) {
          onCommand(kCtrlTableZoomOut);
          return 0;
        }
        if (mods == MOD_CONTROL && (vk == '0' || vk == VK_NUMPAD0)) {
          onCommand(kCtrlTableZoom100);
          return 0;
        }
        if (mods == 0 && (vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT)) {
          const int rows = (int)g->grid.size();
          const int cols = (int)g->colWidths.size();
          if (rows > 0 && cols > 0) {
            int nr = g->selRow < 0 ? 0 : g->selRow;
            int nc = g->selCol < 0 ? 0 : g->selCol;
            if (g->selRow >= 0 && g->selCol >= 0) {
              tr::CellSpan cur = gridSpanAt(nr, nc);
              const int dr = (vk == VK_DOWN) ? 1 : (vk == VK_UP ? -1 : 0);
              const int dc = (vk == VK_RIGHT) ? 1 : (vk == VK_LEFT ? -1 : 0);
              if (dr > 0) nr = std::min(rows - 1, nr + std::max(1, cur.rowspan));
              else if (dr < 0) nr = std::max(0, nr - 1);
              if (dc > 0) nc = std::min(cols - 1, nc + std::max(1, cur.colspan));
              else if (dc < 0) nc = std::max(0, nc - 1);
              tr::CellSpan dst = gridSpanAt(nr, nc);
              if (dst.anchorRow >= 0) {
                nr = dst.anchorRow;
                nc = dst.anchorCol;
              }
            }
            g->selRow = nr;
            g->selCol = nc;
            TableMetrics tm = computeTableMetrics(g->layout.tableBody);
            if (nr + 1 < (int)tm.rowY.size() && nc + 1 < (int)tm.colX.size()) {
              const float cellTop = tm.rowY[nr];
              const float cellBot = tm.rowY[nr + 1];
              const float cellLeft = tm.colX[nc];
              const float cellRight = tm.colX[nc + 1];
              if (cellTop < g->scrollY) g->scrollY = cellTop;
              else if (cellBot > g->scrollY + tm.viewH) g->scrollY = cellBot - tm.viewH;
              if (cellLeft < g->scrollX) g->scrollX = cellLeft;
              else if (cellRight > g->scrollX + tm.viewW) g->scrollX = cellRight - tm.viewW;
              g->scrollX = std::clamp(g->scrollX, 0.0f, tm.maxScrollX);
              g->scrollY = std::clamp(g->scrollY, 0.0f, tm.maxScrollY);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
          }
        }
      }
      if (msg == WM_SYSKEYDOWN) break;  // let DefWindowProcW handle Alt+F4 / Alt+Space
      return 0;
    }

    case WM_SETCURSOR: {
      if (g->inputModal.open) {
        POINT pt{};
        GetCursorPos(&pt);
        ScreenToClient(hwnd, &pt);
        D2D1_POINT_2F dp = clientPxToDip(pt);
        int h = hitInputModalElement(dp.x, dp.y);
        LPCWSTR cur = (h == kInpHitEdit)
                          ? IDC_IBEAM
                          : (h != kInpHitNone ? IDC_HAND : IDC_ARROW);
        SetCursor(LoadCursorW(nullptr, cur));
        return TRUE;
      }
      if (g->closeDialogOpen) {
        POINT pt{};
        GetCursorPos(&pt);
        ScreenToClient(hwnd, &pt);
        D2D1_POINT_2F dp = clientPxToDip(pt);
        SetCursor(hitCloseDialogButton(dp.x, dp.y) ? LoadCursorW(nullptr, IDC_HAND)
                                                   : LoadCursorW(nullptr, IDC_ARROW));
        return TRUE;
      }
      if (g->updateDialogOpen) {
        POINT pt{};
        GetCursorPos(&pt);
        ScreenToClient(hwnd, &pt);
        D2D1_POINT_2F dp = clientPxToDip(pt);
        SetCursor(hitUpdateDialogElement(dp.x, dp.y) != kUpdHitNone
                      ? LoadCursorW(nullptr, IDC_HAND)
                      : LoadCursorW(nullptr, IDC_ARROW));
        return TRUE;
      }
      if (g->settingsOpen) {
        POINT pt{};
        GetCursorPos(&pt);
        ScreenToClient(hwnd, &pt);
        D2D1_POINT_2F dp = clientPxToDip(pt);
        SetCursor(hitSettingsElement(dp.x, dp.y) ? LoadCursorW(nullptr, IDC_HAND)
                                                 : LoadCursorW(nullptr, IDC_ARROW));
        return TRUE;
      }
      if (LOWORD(lParam) == HTCLIENT) {
        POINT pt{};
        GetCursorPos(&pt);
        ScreenToClient(hwnd, &pt);
        D2D1_POINT_2F dp = clientPxToDip(pt);
        if (g->splitterDragging || ptInRect(g->layout.splitter, dp.x, dp.y)) {
          SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
          return TRUE;
        }
        if (g->panningPreview) {
          SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
          return TRUE;
        }
        int ctrl = hitControl(dp.x, dp.y);
        if ((ctrl >= 0 && g->controls[ctrl].enabled) ||
            (!g->previewBmp && !g->busy && ptInRect(g->layout.previewClickZone, dp.x, dp.y)) ||
            (g->previewBmp && ptInRect(g->layout.previewCanvas, dp.x, dp.y) &&
             !ptInRect(g->layout.previewZoomDock, dp.x, dp.y) &&
             !ptInRect(g->layout.previewPageDock, dp.x, dp.y))) {
          SetCursor(LoadCursorW(nullptr, IDC_HAND));
          return TRUE;
        }
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return TRUE;
      }
      break;
    }

    case WM_APP_PDF_PAGE_READY: {
      std::unique_ptr<PdfPageRenderResult> res(reinterpret_cast<PdfPageRenderResult*>(lParam));
      if (g->pdfRenderWorker.joinable()) g->pdfRenderWorker.join();
      if (!res) return 0;

      if (res->gen == g->pdfRenderGen && g->pdfDoc && g->pdfPageCount > 0 &&
          res->pageIndex == g->pdfCurrentPage) {
        g->pdfLoadingPage = -1;
        if (res->ok && !res->pngBytes.empty()) {
          ID2D1Bitmap* newBmp = nullptr;
          UINT w = 0, h = 0;
          std::wstring err;
          if (decodePreviewBitmapFromMemory(res->pngBytes, &newBmp, &w, &h, &err)) {
            storePdfPageInCache(res->pageIndex, newBmp, w, h);
            release(g->previewBmp);
            g->previewBmp = newBmp;
            g->imgPixelW = w;
            g->imgPixelH = h;
            g->previewPanX = g->previewPanY = 0.0f;
            clampPreviewPan();
          } else {
            setInfoBar(InfoSeverity::Error,
                       L"PDF 第 " + std::to_wstring(res->pageIndex + 1) + L" 页预览解码失败：" +
                           (err.empty() ? L"未知错误" : err));
          }
        } else if (!res->cancelled) {
          setInfoBar(InfoSeverity::Error,
                     L"PDF 第 " + std::to_wstring(res->pageIndex + 1) + L" 页渲染失败：" +
                         (res->err.empty() ? L"未知错误" : res->err));
        }
        layoutUI();
        InvalidateRect(hwnd, nullptr, FALSE);
      } else if (g->pdfDoc && g->pdfDoc->isOpen() && g->pdfLoadingPage >= 0 &&
                 g->pdfLoadingPage == g->pdfCurrentPage) {
        startPdfPageRender(g->pdfCurrentPage);
      }
      return 0;
    }

    case WM_APP_WPS_DONE: {
      std::unique_ptr<WpsWriteResult> res(reinterpret_cast<WpsWriteResult*>(lParam));
      if (g->wpsWriter.joinable()) g->wpsWriter.join();
      g->wpsWriting = false;
      const bool returnToTray = g->wpsReturnToTray;
      g->wpsReturnToTray = false;
      syncControlStates();
      if (!res) return 0;
      if (res->ok) {
        setInfoBar(InfoSeverity::Success, L"已写入 WPS 当前工作表（含列宽）。");
        if (res->wpsHwnd) {
          ShowWindow((HWND)(INT_PTR)res->wpsHwnd, SW_RESTORE);
          SetForegroundWindow((HWND)(INT_PTR)res->wpsHwnd);
        }
        if (returnToTray) {
          ShowWindow(g->hwnd, SW_HIDE);
          showTrayBalloon(L"已写入 WPS", L"表格已写入当前 WPS 工作表（含列宽）。");
        }
      } else {
        setInfoBar(InfoSeverity::Error, L"写入 WPS 失败：" + res->error);
        if (returnToTray) showTrayBalloon(L"写入 WPS 失败", res->error);
      }
      InvalidateRect(g->hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_APP_PROGRESS: {
      std::unique_ptr<ProgressUpdate> upd(reinterpret_cast<ProgressUpdate*>(lParam));
      if (!upd || !g->busy || g->cancel.load()) return 0;
      const bool phaseChanged = (upd->phase != g->progressPhase);
      g->progressPhase = upd->phase;
      if (upd->pct < 0) {
        g->indeterminate = true;
      } else {
        const int nextPct = std::clamp(upd->pct, 0, 100);
        g->indeterminate = false;
        if (phaseChanged || (nextPct == 0 && g->animProgressPct > 50.0f)) {
          g->animProgressPct = (float)nextPct;
        }
        g->progressPct = nextPct;
      }
      if (!upd->stage.empty()) {
        if (upd->stage.find(L"已识别模式：") != std::wstring::npos ||
            upd->stage.find(L"预处理模式：") != std::wstring::npos) {
          setInfoBar(InfoSeverity::Info, upd->stage);
        }
        g->progressStage = std::move(upd->stage);
      }
      ensureAnimTimer();
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_APP_DONE: {
      auto* payload = reinterpret_cast<std::vector<tr::TableResult>*>(lParam);
      g->tables = std::move(*payload);
      delete payload;
      g->activeTable = 0;
      if (!g->tables.empty()) {
        activateTable(0);
      } else {
        g->grid.clear();
        g->spans.clear();
        g->rawColPx.clear();
        g->rawRowPx.clear();
        g->sheetLayout = tr::SheetLayout{};
      }
      g->progressPhase = ProgressPhase::None;
      g->progressPct = 100;
      g->animProgressPct = 100.0f;
      g->indeterminate = false;
      g->progressStage = g->grid.empty() ? L"未识别出表格" : L"识别完成";
      if (g->worker.joinable()) g->worker.join();
      g->busy = false;
      applyModelCachePolicyAfterRun();
      syncControlStates();
      layoutUI();
      // Front-end (in-window) runs and background hotkey/tray runs have independent
      // auto-copy switches; a run is "background" exactly when it will pop the export chooser.
      const bool backgroundRun = g->showExportDialogAfterRun;
      const bool autoCopyEnabled =
          backgroundRun ? g->autoCopyTsvBackground : g->autoCopyTsv;
      bool autoCopied = false;
      if (g->grid.empty()) {
        setInfoBar(InfoSeverity::Warning, L"识别完成，但未识别出表格内容。");
      } else {
        std::wstring modeTag;
        if (!g->tables.empty() && !g->tables[0].preprocessMode.empty()) {
          modeTag = L"（" + utf8ToWide(g->tables[0].preprocessMode) + L"）";
        }
        if (autoCopyEnabled && g->autoExportPath.empty()) {
          autoCopied = copyTableAsTsv();
          if (autoCopied) {
            std::wstring doneMsg = L"识别完成" + modeTag + L"，共 " +
                                   std::to_wstring(g->tables.size()) + L" 张表；当前 " +
                                   std::to_wstring(g->grid.size()) + L" 行 × " +
                                   std::to_wstring(g->colWidths.size()) +
                                   L" 列，已自动复制表格 (TSV)。";
            setInfoBar(InfoSeverity::Success, doneMsg);
          }
        } else {
          std::wstring doneMsg = L"识别完成" + modeTag + L"，共 " +
                                 std::to_wstring(g->tables.size()) + L" 张表；当前 " +
                                 std::to_wstring(g->grid.size()) + L" 行 × " +
                                 std::to_wstring(g->colWidths.size()) + L" 列。";
          setInfoBar(InfoSeverity::Success, doneMsg);
        }
      }
      if (!g->autoExportPath.empty()) {
        try {
          writeAllTablesXlsx(g->autoExportPath, true);
          DestroyWindow(hwnd);
        } catch (const std::exception& e) {
          setInfoBar(InfoSeverity::Error, L"自动导出失败：" + utf8ToWide(e.what()));
        }
      }
      // Global-hotkey flow: surface the export chooser as its own standalone window so it
      // never brings the main window along with it; when auto-copy TSV is enabled, stay
      // in the background and report via tray notification.
      if (g->showExportDialogAfterRun) {
        const bool fromTray = g->hotkeyTriggeredFromTray;
        g->showExportDialogAfterRun = false;
        g->hotkeyTriggeredFromTray = false;
        if (g->grid.empty()) {
          showTrayBalloon(L"表格识别工具", L"未识别出有效表格内容。");
        } else if (autoCopyEnabled) {
          if (autoCopied) {
            showTrayBalloon(L"表格已自动复制",
                            L"识别完成（" + std::to_wstring(g->grid.size()) + L" 行 × " +
                                std::to_wstring(g->colWidths.size()) +
                                L" 列），可直接 Ctrl+V 粘贴到 Excel / WPS。");
          } else {
            showTrayBalloon(L"自动复制失败", L"识别完成，但无法访问剪贴板。");
          }
        } else {
          openResultPopup(fromTray);
        }
      }
      return 0;
    }

    case WM_APP_CANCELLED: {
      if (g->worker.joinable()) g->worker.join();
      g->showExportDialogAfterRun = false;
      g->hotkeyTriggeredFromTray = false;
      g->busy = false;
      applyModelCachePolicyAfterRun();
      g->progressPhase = ProgressPhase::None;
      g->progressPct = 0;
      g->animProgressPct = 0.0f;
      g->indeterminate = false;
      g->progressStage = L"已取消";
      syncControlStates();
      setInfoBar(InfoSeverity::Info, L"已取消本次识别任务。");
      return 0;
    }

    case WM_APP_UPDATE_CHECK_DONE: {
      std::unique_ptr<UpdateCheckOutcome> outcome(reinterpret_cast<UpdateCheckOutcome*>(lParam));
      g->updateChecking = false;
      const bool manual = outcome ? outcome->manual : false;
      const bool cfgUpdated = outcome ? outcome->configUpdated : false;
      const bool hasSoftwareUpdate = outcome ? outcome->hasSoftwareUpdate : false;
      tr::SoftwareUpdateInfo info = outcome ? outcome->softwareInfo : tr::SoftwareUpdateInfo{};
      const std::wstring checkError = outcome ? outcome->error : L"";
      if (cfgUpdated) {
        g->updateConfigUpdated = true;
        tr::AppConfig latestCfg;
        if (tr::loadAppConfig(latestCfg)) g->startupConfigVersion = latestCfg.version;
        tr::ModelCatalog latestCat;
        if (tr::loadModelCatalog(latestCat)) g->startupModelsVersion = latestCat.version;
      }

      if (hasSoftwareUpdate) {
        g->availableUpdate = std::move(info);
        g->updatePhase = UpdateDialogPhase::Available;
        g->updateErrorMessage.clear();
        syncControlStates();
        const std::wstring verLabel = formatVersionLabel(utf8ToWide(g->availableUpdate.version));
        setInfoBar(InfoSeverity::Info,
                   L"发现新版本 " + verLabel + L"，点击标题栏更新图标可查看并下载。");
        showTrayBalloon(L"发现新版本 " + verLabel,
                        L"点击程序标题栏更新按钮或托盘菜单可下载并更新。");
        // Show the update dialog immediately on manual check, or on startup check when the
        // main window is visible and the user is not in another modal or active recognition.
        const bool canAutoPrompt = IsWindowVisible(hwnd) && !IsIconic(hwnd) && !g->settingsOpen &&
                                   !g->closeDialogOpen && !g->inputModal.open &&
                                   !g->resultPopupOpen && !g->busy;
        if (manual || g->updateDialogOpen || canAutoPrompt) {
          openUpdateDialog(manual || g->updateDialogOpen);
        }
      } else if (!g->stagedUpdateVersion.empty()) {
        g->availableUpdate = tr::SoftwareUpdateInfo{};
        g->updatePhase = UpdateDialogPhase::Ready;
        syncControlStates();
        if (manual || g->updateDialogOpen) openUpdateDialog();
      } else if (!checkError.empty()) {
        syncControlStates();
        if (manual || g->updateDialogOpen) {
          g->updatePhase = UpdateDialogPhase::Error;
          g->updateErrorMessage = checkError;
          openUpdateDialog();
        }
      } else {
        g->availableUpdate = tr::SoftwareUpdateInfo{};
        syncControlStates();
        if (cfgUpdated) {
          setInfoBar(InfoSeverity::Info, L"模型配置已更新，重启后生效。");
          showTrayBalloon(L"模型配置已更新", L"新的模型清单已就绪，重启后生效。");
        }
        if (manual || g->updateDialogOpen) {
          g->updatePhase = UpdateDialogPhase::UpToDate;
          openUpdateDialog();
        }
      }
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_APP_UPDATE_PROGRESS: {
      std::unique_ptr<UpdateProgressMsg> progress(reinterpret_cast<UpdateProgressMsg*>(lParam));
      if (progress && g->updateDownloading) {
        g->updateProgressPct = progress->pct;
        if (!progress->stage.empty()) g->updateProgressStage = progress->stage;
        syncControlStates();
        ensureAnimTimer();
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }

    case WM_APP_UPDATE_STAGE_DONE: {
      std::unique_ptr<UpdateStageOutcome> outcome(reinterpret_cast<UpdateStageOutcome*>(lParam));
      g->updateDownloading = false;
      const bool cancelled = outcome ? outcome->cancelled : false;
      const bool staleManifest = outcome ? outcome->staleManifest : false;
      const std::wstring staged = outcome ? outcome->stagedVersion : L"";
      const std::wstring stageError = outcome ? outcome->error : L"";

      if (!staged.empty()) {
        g->availableUpdate = tr::SoftwareUpdateInfo{};
        g->stagedUpdateVersion = staged;
        g->updatePhase = UpdateDialogPhase::Ready;
        g->updateProgressPct = 100;
        g->animUpdateProgressPct = 100.0f;
        g->updateErrorMessage.clear();
        syncControlStates();
        const std::wstring stagedLabel = formatVersionLabel(staged);
        setInfoBar(InfoSeverity::Success,
                   L"新版本 " + stagedLabel + L" 已下载并校验，可立即重启更新或退出时自动更新。");
        showTrayBalloon(L"新版本 " + stagedLabel + L" 已准备就绪",
                        L"点击标题栏更新按钮或托盘菜单可立即重启并更新。");
        if (g->updateDialogOpen) {
          layoutModals();
          InvalidateRect(hwnd, nullptr, FALSE);
        }
      } else if (cancelled) {
        g->updatePhase = !g->availableUpdate.version.empty() ? UpdateDialogPhase::Available
                                                             : UpdateDialogPhase::Idle;
        g->updateProgressPct = -1;
        g->animUpdateProgressPct = 0.0f;
        g->updateProgressStage.clear();
        syncControlStates();
        setInfoBar(InfoSeverity::Info, L"已取消更新下载（已下载分片已保留，下次可断点续传）。");
        if (g->updateDialogOpen) {
          layoutModals();
          InvalidateRect(hwnd, nullptr, FALSE);
        }
      } else {
        if (staleManifest) g->availableUpdate = tr::SoftwareUpdateInfo{};
        g->updatePhase = UpdateDialogPhase::Error;
        g->updateErrorMessage = stageError.empty() ? L"更新包下载失败，请稍后重试。" : stageError;
        syncControlStates();
        setInfoBar(InfoSeverity::Error, L"更新下载失败：" + g->updateErrorMessage);
        if (g->updateDialogOpen) {
          layoutModals();
          InvalidateRect(hwnd, nullptr, FALSE);
        }
      }
      return 0;
    }

    case WM_APP_ERROR: {
      auto* msgText = reinterpret_cast<std::string*>(lParam);
      std::wstring w = msgText ? utf8ToWide(*msgText) : L"未知错误";
      delete msgText;
      if (g->worker.joinable()) g->worker.join();
      const bool wasHotkey = g->showExportDialogAfterRun;
      g->showExportDialogAfterRun = false;
      g->hotkeyTriggeredFromTray = false;
      g->busy = false;
      applyModelCachePolicyAfterRun();
      g->progressPhase = ProgressPhase::None;
      g->progressPct = 0;
      g->animProgressPct = 0.0f;
      g->indeterminate = false;
      g->progressStage = L"识别失败";
      syncControlStates();
      setInfoBar(InfoSeverity::Error, L"识别失败：" + w);
      if (wasHotkey) showTrayBalloon(L"识别失败", w);
      return 0;
    }

    case WM_DESTROY:
      removeTrayIcon();
      if (g->hotkeyRegistered) {
        UnregisterHotKey(hwnd, kHotkeyId);
        g->hotkeyRegistered = false;
      }
      KillTimer(hwnd, kAnimTimerId);
      KillTimer(hwnd, kModelIdleTimerId);
      RevokeDragDrop(hwnd);
      if (g->dropTarget) {
        g->dropTarget->Release();
        g->dropTarget = nullptr;
      }
      if (g->popupHwnd) {
        DestroyWindow(g->popupHwnd);
        g->popupHwnd = nullptr;
      }
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------------
// Command-Line Helpers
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
  // Next to the exe, then in the repo root when the exe lives in build\. Probe with the
  // configured table-classification model (falls back to the built-in id).
  std::wstring probe = utf8ToWide(g_config.auxTableCls);
  if (probe.empty()) probe = L"PP-LCNet_x1_0_table_cls";
  for (const std::wstring& candidate : {dir + L"\\models", dir + L"\\..\\models"}) {
    if (GetFileAttributesW((candidate + L"\\" + probe + L"\\inference.json").c_str()) !=
        INVALID_FILE_ATTRIBUTES) {
      return candidate;
    }
  }
  return dir + L"\\models";
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR lpCmdLine, int nCmdShow) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  OleInitialize(nullptr);

  const std::wstring imageArg = argValue(lpCmdLine, L"--image");

  // Single instance: a second launch activates the window of the running instance — including
  // one hidden in the tray — instead of starting a duplicate process. Scripted runs (--image)
  // are exempt so batch automation can run while the GUI stays open. The mutex is intentionally
  // left open for the process lifetime; it is released by the OS when the process exits.
  if (imageArg.empty()) {
    HANDLE instanceMutex = CreateMutexW(nullptr, FALSE, L"Local\\Snap2Excel-PP-SingleInstance");
    if (instanceMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
      HWND existing = nullptr;
      for (int i = 0; i < 100 && !existing; ++i) {
        existing = FindWindowW(kClassName, nullptr);
        if (!existing) Sleep(20);  // first instance may still be creating its window
      }
      // No window means the other instance is on its way out; fall through and start normally
      // rather than leaving the user with nothing.
      if (existing) {
        // This process was just launched by the user, so it holds the foreground right; pass
        // that right to the running instance so it can raise itself out of the tray.
        DWORD pid = 0;
        GetWindowThreadProcessId(existing, &pid);
        AllowSetForegroundWindow(pid);
        PostMessageW(existing, WM_APP_ACTIVATE, 0, 0);
        CloseHandle(instanceMutex);
        return 0;
      }
    }
  }

  g = new AppState();
  loadHotkeySettings();  // persisted global-hotkey config (falls back to the defaults)

  // Effective config (downloaded copy next to the exe, else embedded). Must be loaded
  // before the window is created, since creation builds the combo controls from it.
  {
    tr::LogConfig logCfg;
    logCfg.appName = "gui";
    const std::wstring logFileArg = argValue(lpCmdLine, L"--log-file");
    if (!logFileArg.empty()) logCfg.filePath = wideToUtf8(logFileArg);
    const std::wstring logLevelArg = argValue(lpCmdLine, L"--log-level");
    if (!logLevelArg.empty()) {
      logCfg.fileLevel = tr::detail::parseLogLevel(wideToUtf8(logLevelArg), tr::LogLevel::Info);
    }
    tr::initLogger(logCfg);
  }
  const bool configLoaded = tr::loadAppConfig(g_config);
  g->modelsDir = findModelsDir(lpCmdLine);
  tr::ModelCatalog startupCatalog;
  g->startupConfigVersion = g_config.version;
  g->startupModelsVersion = tr::loadModelCatalog(startupCatalog) ? startupCatalog.version : 0;
  TR_LOG_INFO("gui", "startup version=%s config_loaded=%d config_v=%d models_v=%d models_dir=%s",
              APP_VERSION_STRING, configLoaded ? 1 : 0, g->startupConfigVersion,
              g->startupModelsVersion, wideToUtf8(g->modelsDir).c_str());

  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_DBLCLKS;
  wc.lpfnWndProc = wndProc;
  wc.hInstance = hInstance;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  // Window/taskbar icon from resources/app.rc. Explicit sizes pick the crispest frame.
  wc.hIcon = (HICON)LoadImageW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
                               GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
  wc.hIconSm = (HICON)LoadImageW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
                                 GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
  wc.hbrBackground = nullptr;
  wc.lpszClassName = kClassName;
  RegisterClassExW(&wc);

  // WS_EX_NOREDIRECTIONBITMAP: the window is composed solely from the DirectComposition
  // visual. Without it DWM keeps a GDI redirection surface that goes stale and ghosts
  // previous frames through the transparent (Mica) areas after a resize.
  HWND hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, kClassName,
                              L"表格识别工具 " APP_VERSION_W,
                              WS_OVERLAPPEDWINDOW,
                              CW_USEDEFAULT, CW_USEDEFAULT, 1360, 820, nullptr, nullptr, hInstance,
                              nullptr);
  ShowWindow(hwnd, nCmdShow);
  UpdateWindow(hwnd);
  if (!configLoaded) {
    setInfoBar(InfoSeverity::Error,
               L"内置配置读取失败，模型选项可能不可用。请重新安装，或检查程序目录下的 config.json。");
  }

  // Optional CLI automation: preload image/PDF, optionally run and export, then exit.
  if (!imageArg.empty()) {
    g->autoExportPath = argValue(lpCmdLine, L"--export");
    const std::wstring pdfPwdArg = argValue(lpCmdLine, L"--pdf-password");
    if (!pdfPwdArg.empty()) g->pdfOpts.password = wideToUtf8(pdfPwdArg);
    const std::wstring pdfPagesArg = argValue(lpCmdLine, L"--pdf-pages");
    if (!pdfPagesArg.empty()) g->pdfOpts.pageRange = wideToUtf8(pdfPagesArg);
    const std::wstring pdfDpiArg = argValue(lpCmdLine, L"--pdf-dpi");
    if (!pdfDpiArg.empty()) {
      const int d = _wtoi(pdfDpiArg.c_str());
      if (d >= 72 && d <= 400) g->pdfOpts.dpi = d;
    }
    if (argValue(lpCmdLine, L"--pdf-no-merge") == L"1") g->pdfOpts.mergePages = false;
    loadImageFromPath(imageArg, !pdfPagesArg.empty());
    std::wstring cloudArg = argValue(lpCmdLine, L"--cloud");
    if (!cloudArg.empty()) {
      initControls();
      if (Ctrl* c = findCtrl(kCtrlComboSource)) {
        for (int i = 0; i < c->itemCount; ++i) {
          if (cloudArg == c->items[i].dir) {
            c->sel = i;
            break;
          }
        }
        syncControlStates();
        layoutUI();
      }
    }
    std::wstring algoArg = argValue(lpCmdLine, L"--algorithm");
    if (!algoArg.empty()) {
      initControls();
      const std::wstring normAlgo = algorithmToDir(dirToAlgorithm(algoArg));
      if (Ctrl* c = findCtrl(kCtrlComboAlgorithm)) {
        for (int i = 0; i < c->itemCount; ++i) {
          if (normAlgo == c->items[i].dir) {
            c->sel = i;
            break;
          }
        }
        g->tableAlgorithm = currentTableAlgorithm();
        syncControlStates();
        layoutUI();
      }
    }
    if (argValue(lpCmdLine, L"--run") == L"1") startRecognition();
  }

  // Startup auto update check (also re-triggerable via the titlebar GitHub update icon).
  if (imageArg.empty() && g_config.version > 0 && !g_config.githubOwner.empty() &&
      !g_config.githubRepo.empty()) {
    tr::cleanupObsoleteStagedUpdate(tr::exeDir(), APP_VERSION_STRING);
    if (tr::hasStagedSoftwareUpdate(tr::exeDir())) {
      const std::wstring stagedVer = tr::stagedSoftwareVersion(tr::exeDir());
      if (!stagedVer.empty()) {
        g->stagedUpdateVersion = stagedVer;
        g->updatePhase = UpdateDialogPhase::Ready;
        syncControlStates();
        setInfoBar(InfoSeverity::Success,
                   L"新版本 " + formatVersionLabel(g->stagedUpdateVersion) +
                       L" 已准备就绪，点击标题栏更新图标可立即重启更新。");
      }
    }
    if (g->autoCheckUpdate) startUpdateCheck(false);
  }

  MSG msg{};
  while (GetMessageW(&msg, nullptr, 0, 0)) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  if (g->worker.joinable()) {
    g->cancel = true;
    g->worker.join();
  }
  // Stop the update download, then let a helper swap in a verified update after we exit.
  g->updateCancel = true;
  if (g->updater.joinable()) g->updater.join();
  if (imageArg.empty() && tr::hasStagedSoftwareUpdate(tr::exeDir()) &&
      !tr::applyStagedUpdateOnExit(tr::exeDir(), GetCurrentProcessId(), g->relaunchAfterUpdate)) {
    MessageBoxW(nullptr,
                L"已下载的更新无法自动安装（无法启动更新程序）。\n"
                L"请重新启动本程序，更新会在下次退出时再次尝试。",
                L"更新失败", MB_ICONERROR | MB_OK);
  }
  TR_LOG_INFO("gui", "shutdown");
  tr::shutdownLogger();
  delete g;
  g = nullptr;
  OleUninitialize();
  return 0;
}